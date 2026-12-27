/**
 * 前端双令牌静默刷新共享模块（#1182；ADR 0094；契约 rest §1/§2.1/§4）。
 *
 * 单一共享实现：REST 401 重试（`api/client.ts`）、auth store（`stores/auth.ts`）
 * 与 WS 重连刷新（#1183）都复用本模块，不另写第二套刷新 / 会话失效逻辑。
 *
 * 持久化键：
 * - `jwt_token`：访问令牌（HS256 JWT；到期时间从 payload 的 exp/iat 解码）
 * - `refresh_token`：刷新令牌（不透明随机串；每次刷新轮换）
 * - `user_info` / `must_change_password`：随会话一起清理
 *
 * 刷新失败分类（ADR 0094）：
 * - `invalid`：仅刷新端点回 401（`invalid_refresh_token`）或本地无 refresh_token；
 *   模块统一 `expireSession()` 清会话并跳 `/login`
 * - `transient`：网络错误、超时、5xx、其它非 2xx、200 畸形体、写回前会话已变化；
 *   **不清会话**，下次 REST 401 或 WS `auth failed` 再触发
 *
 * 多标签竞态（契约 rest §4）：每次刷新（含 401 后的二次尝试）都从 localStorage
 * 重读 `refresh_token`；401 时若发现它已被其它标签页轮换成新值，用新令牌重试一次。
 * 刷新成功写回前校验本次使用的令牌仍等于当前存储值且会话 epoch 未变，避免迟到的
 * 响应覆盖登出或新登录。
 */

export const LOGIN_PATH = '/api/login'
export const REFRESH_PATH = '/api/auth/refresh'
export const LOGOUT_PATH = '/api/auth/logout'
export const ACCESS_TOKEN_KEY = 'jwt_token'
export const REFRESH_TOKEN_KEY = 'refresh_token'
export const USER_INFO_KEY = 'user_info'
export const MUST_CHANGE_PASSWORD_KEY = 'must_change_password'
export const REFRESH_LEAD_MS = 60_000
export const REFRESH_TIMEOUT_MS = 10_000

export interface TokenPairResponse {
  token: string
  expires_in: number
  refresh_token: string
  refresh_expires_in?: number
}

export type RefreshOutcome =
  | { ok: true; token: string }
  | { ok: false; reason: 'invalid' | 'transient' }

/** 当前是否在登录页（参数化 currentPath 便于测试） */
export function isOnLoginPage(currentPath: string = window.location.pathname): boolean {
  return currentPath === '/login' || currentPath === '/login/'
}

/**
 * 会话失效后硬跳转登录页；已在登录页时 no-op。
 * 这是**唯一**的登录页跳转点：不 no-op 就会形成「请求 401 → 跳 /login → 重载 → 再 401」
 * 的整页刷新循环（issue #118）。
 */
export function redirectToLogin(
  currentPath: string = window.location.pathname,
  navigate: (url: string) => void = url => window.location.replace(url),
): void {
  if (!isOnLoginPage(currentPath)) navigate('/login')
}

/** 登录 / 刷新 / 登出三端点自身 401 不触发刷新，避免递归 */
export function isAuthEndpoint(path: string): boolean {
  const barePath = path.split('?')[0]
  return barePath === LOGIN_PATH || barePath === REFRESH_PATH || barePath === LOGOUT_PATH
}

export function readAccessToken(): string | null {
  return localStorage.getItem(ACCESS_TOKEN_KEY)
}

export function readRefreshToken(): string | null {
  return localStorage.getItem(REFRESH_TOKEN_KEY)
}

/** 二进制字符串按 UTF-8 解码（JWT payload 可能含非 ASCII 用户名） */
function utf8FromBinary(binary: string): string {
  let percent = ''
  for (let i = 0; i < binary.length; i += 1) {
    percent += `%${binary.charCodeAt(i).toString(16).padStart(2, '0')}`
  }
  return decodeURIComponent(percent)
}

/** 解码 JWT payload 的 exp / iat（秒）；非 JWT 或 payload 无法解析返回 null */
export function decodeTokenClaims(token: string): { exp: number; iat: number | null } | null {
  const parts = token.split('.')
  if (parts.length !== 3) return null
  try {
    const normalized = parts[1].replace(/-/g, '+').replace(/_/g, '/')
    const padded = normalized + '='.repeat((4 - (normalized.length % 4)) % 4)
    const binary = atob(padded)
    const parsed = JSON.parse(utf8FromBinary(binary)) as unknown
    if (!parsed || typeof parsed !== 'object') return null
    const record = parsed as Record<string, unknown>
    if (typeof record.exp !== 'number' || !Number.isFinite(record.exp)) return null
    const iat = typeof record.iat === 'number' && Number.isFinite(record.iat) ? record.iat : null
    return { exp: record.exp, iat }
  } catch {
    return null
  }
}

/**
 * 主动刷新提前量（ms）：`max(ttl * 0.5, min(ttl * 0.8, ttl - 60s))`。
 * 默认 3600s → 80%（2880s）；ttl <= 120s 时 60s 提前量会压到半数以下，用半衰期兜底
 * 避免 `token_ttl_sec` 下限 60s 触发刷新风暴（#1182）。
 */
export function proactiveRefreshDelayMs(ttlSeconds: number): number {
  const ttlMs = ttlSeconds * 1000
  return Math.max(ttlMs * 0.5, Math.min(ttlMs * 0.8, ttlMs - REFRESH_LEAD_MS))
}

const sessionListeners = new Set<() => void>()

/** 订阅会话状态变化（登录成功 / 刷新写回 / 清理 / storage 跨标签同步） */
export function subscribeAuthSession(listener: () => void): () => void {
  sessionListeners.add(listener)
  return () => {
    sessionListeners.delete(listener)
  }
}

function notifyAuthSession(): void {
  for (const listener of [...sessionListeners]) {
    try {
      listener()
    } catch {
      // 单个订阅者异常不阻断其它订阅者与刷新流程
    }
  }
}

let proactiveTimer: ReturnType<typeof setTimeout> | null = null
let sessionEpoch = 0
let inFlightRefresh: Promise<RefreshOutcome> | null = null
let storageListenerInstalled = false

export function cancelProactiveRefresh(): void {
  if (proactiveTimer !== null) {
    clearTimeout(proactiveTimer)
    proactiveTimer = null
  }
}

function scheduleProactiveRefresh(delayMs: number): void {
  cancelProactiveRefresh()
  proactiveTimer = setTimeout(() => {
    proactiveTimer = null
    void runProactiveRefresh()
  }, Math.max(0, delayMs))
}

async function runProactiveRefresh(): Promise<void> {
  // 令牌已被其它路径清理（登出 / 会话失效）时不再发起刷新
  if (!readRefreshToken()) return
  // 成功时由 storeTokenPair 重排下一次；invalid 已由模块内 expireSession；
  // transient 不重排、不清会话——下次 REST 401 或 WS auth failed 会再次触发
  await refreshAccessToken()
}

/**
 * 写入登录 / 刷新返回的双令牌：清旧定时器、按 `expires_in` 重排主动刷新并通知订阅者。
 * 每个成功写回都会推进 `sessionEpoch`，使更早开始的在飞刷新无法覆盖本次会话。
 */
export function storeTokenPair(pair: TokenPairResponse): void {
  localStorage.setItem(ACCESS_TOKEN_KEY, pair.token)
  localStorage.setItem(REFRESH_TOKEN_KEY, pair.refresh_token)
  sessionEpoch += 1
  scheduleProactiveRefresh(proactiveRefreshDelayMs(pair.expires_in))
  notifyAuthSession()
}

/** 清空本地会话（4 个键 + 取消主动刷新 + 推进 epoch + 通知订阅者）；不清 sessionStorage */
export function clearAuthStorage(): void {
  sessionEpoch += 1
  cancelProactiveRefresh()
  localStorage.removeItem(ACCESS_TOKEN_KEY)
  localStorage.removeItem(REFRESH_TOKEN_KEY)
  localStorage.removeItem(USER_INFO_KEY)
  localStorage.removeItem(MUST_CHANGE_PASSWORD_KEY)
  notifyAuthSession()
}

/** 会话失效：清理本地会话并（非登录页时）跳转 /login */
export function expireSession(): void {
  clearAuthStorage()
  redirectToLogin()
}

function scheduleFromStoredTokens(): void {
  const token = readAccessToken()
  const refreshToken = readRefreshToken()
  if (!token || !refreshToken) {
    cancelProactiveRefresh()
    return
  }
  const claims = decodeTokenClaims(token)
  if (!claims) {
    cancelProactiveRefresh()
    return
  }
  const refreshAt = claims.iat !== null
    ? claims.iat * 1000 + proactiveRefreshDelayMs(claims.exp - claims.iat)
    : claims.exp * 1000 - REFRESH_LEAD_MS
  scheduleProactiveRefresh(Math.max(0, refreshAt - Date.now()))
}

function handleStorageEvent(event: StorageEvent): void {
  if (
    event.key === null
    || event.key === ACCESS_TOKEN_KEY
    || event.key === REFRESH_TOKEN_KEY
    || event.key === USER_INFO_KEY
    || event.key === MUST_CHANGE_PASSWORD_KEY
  ) {
    scheduleFromStoredTokens()
    notifyAuthSession()
  }
}

/**
 * 启动会话恢复：幂等注册 `storage` 跨标签监听（只注册一次），并按当前 localStorage 重排主动刷新。
 * - 有 jwt_token + refresh_token：按 JWT 的 exp/iat 计算下一次刷新时点（过期则立即刷新）
 * - 无 token / 无法解码：取消定时器
 * - 其它标签页写入 4 个会话键之一（或清空 key=null）：重排并通知订阅者
 */
export function initAuthRefresh(): void {
  if (!storageListenerInstalled) {
    storageListenerInstalled = true
    window.addEventListener('storage', handleStorageEvent)
  }
  scheduleFromStoredTokens()
}

interface RefreshHttpResult {
  status: number
  body: unknown
}

/**
 * 单次刷新 HTTP 尝试：不带 Authorization，超时定时器同时罩住 fetch 与响应体读取。
 * 响应体解析失败按 body=null 返回（由调用方按 transient 处理）；超时/网络错误抛错。
 */
async function fetchRefresh(refreshToken: string): Promise<RefreshHttpResult> {
  const controller = new AbortController()
  let rejectTimeout: (reason: Error) => void = () => {}
  const timeoutPromise = new Promise<never>((_resolve, reject) => {
    rejectTimeout = reject
  })
  const timer = setTimeout(() => {
    controller.abort()
    rejectTimeout(new Error('refresh request timed out'))
  }, REFRESH_TIMEOUT_MS)

  const work = (async (): Promise<RefreshHttpResult> => {
    const resp = await fetch(REFRESH_PATH, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ refresh_token: refreshToken }),
      signal: controller.signal,
    })
    let body: unknown = null
    try {
      body = await resp.json()
    } catch {
      body = null
    }
    return { status: resp.status, body }
  })()
  // 超时由 timeoutPromise 胜出后，迟到的 work 失败不得成为未处理拒绝
  work.catch(() => {})

  try {
    return await Promise.race([work, timeoutPromise])
  } finally {
    clearTimeout(timer)
  }
}

function isTokenPairResponse(body: unknown): body is TokenPairResponse {
  if (!body || typeof body !== 'object') return false
  const record = body as Record<string, unknown>
  return (
    typeof record.token === 'string' && record.token.length > 0
    && typeof record.refresh_token === 'string' && record.refresh_token.length > 0
    && typeof record.expires_in === 'number'
    && Number.isFinite(record.expires_in)
    && record.expires_in > 0
  )
}

async function doRefreshAccessToken(): Promise<RefreshOutcome> {
  const startingEpoch = sessionEpoch
  let usedToken = readRefreshToken()
  if (!usedToken) {
    expireSession()
    return { ok: false, reason: 'invalid' }
  }

  let attempt = 0
  for (;;) {
    attempt += 1
    let result: RefreshHttpResult
    try {
      result = await fetchRefresh(usedToken)
    } catch {
      return { ok: false, reason: 'transient' }
    }

    if (result.status === 200) {
      if (!isTokenPairResponse(result.body)) {
        return { ok: false, reason: 'transient' }
      }
      // 写回前守卫：防登出 / 换会话 / 其它标签轮换后被在飞结果覆盖
      if (readRefreshToken() !== usedToken || sessionEpoch !== startingEpoch) {
        return { ok: false, reason: 'transient' }
      }
      storeTokenPair({
        token: result.body.token,
        expires_in: result.body.expires_in,
        refresh_token: result.body.refresh_token,
        refresh_expires_in: result.body.refresh_expires_in,
      })
      return { ok: true, token: result.body.token }
    }

    if (result.status === 401) {
      // 多标签轮换竞态：首轮 401 时若其它标签已把 refresh_token 换成新值，用新令牌重试一次
      if (attempt === 1) {
        const latestToken = readRefreshToken()
        if (latestToken && latestToken !== usedToken) {
          usedToken = latestToken
          continue
        }
      }
      expireSession()
      return { ok: false, reason: 'invalid' }
    }

    // 400 / 5xx / 其它非 2xx：transient，不清会话
    return { ok: false, reason: 'transient' }
  }
}

/**
 * 刷新访问令牌（单飞 + 多标签竞态）。并发调用共享同一个在飞 promise；
 * invalid 统一在模块内 `expireSession()`；transient 不清任何东西。
 */
export function refreshAccessToken(): Promise<RefreshOutcome> {
  if (inFlightRefresh) return inFlightRefresh
  const run = (async (): Promise<RefreshOutcome> => {
    try {
      return await doRefreshAccessToken()
    } finally {
      inFlightRefresh = null
    }
  })()
  inFlightRefresh = run
  return run
}
