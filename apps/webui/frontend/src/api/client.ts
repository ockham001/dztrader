import {
  expireSession,
  isAuthEndpoint,
  readAccessToken,
  refreshAccessToken,
} from './authRefresh'

// 登录页判定与跳转的唯一实现在共享刷新模块（#1182）；保留 re-export 兼容既有 import
export { isOnLoginPage, redirectToLogin } from './authRefresh'

const BASE_URL = ''  // Same-origin, no baseURL needed

/**
 * 统一请求超时（#572）。
 *
 * 为什么必须有：浏览器的 `fetch` 在**网络层真的挂住**时（连接被黑洞、代理不响应、
 * Wi-Fi 切换）不会自行失败，Promise 一直 pending。而全站每个操作都是
 * `await api.xxx()` 之后在 `finally` 里复位 pending 标志——那一步就永远不执行，
 * UI 永久停在 pending 态（#556 撤单对话框实测：撤单/改价两个按钮永久禁用）。
 *
 * 10s 的依据：dzweb 是本地/内网服务，正常响应在毫秒级。
 * **例外**：日志的全文件扫描端点（stats / aggregate / timeline）在服务端做无界扫描，
 * 7×24 运行下可能远超 10s——它们在 `api/logs.ts` 用 `timeoutMs` 显式放宽
 * （{@link RequestOptions}），不要以为默认值对一切都够。
 */
export const API_TIMEOUT_MS = 10_000

/** 单次请求的可选项（在 `RequestInit` 之上只加超时覆盖） */
export interface RequestOptions extends RequestInit {
  /** 覆盖本次请求的超时（ms）；不传用 {@link API_TIMEOUT_MS} */
  timeoutMs?: number
}

export interface ApiErrorBody {
  error: string
  [key: string]: unknown
}

export class ApiError extends Error {
  constructor(public status: number, public body: ApiErrorBody | null) {
    super(body?.error || `HTTP ${status}`)
    this.name = 'ApiError'
  }
}

/**
 * 请求超时（#572）：与 {@link ApiError} **刻意分开**，且**不带数字 `status`**。
 *
 * 这不是风格问题，是安全要求。契约 webui-ws §5 第 19 条 / `orderReprice.isFrameNotWrittenStatus`
 * 的对账判据是：
 *
 * > 「账上原封不动」只能由**预检拒绝**断言（400/401/403/404/409/503，契约 rest §2.9.13
 * > 预检 1–5 明文不写帧）；网络中断与 5xx 一律只说「结果不明」。
 *
 * 超时的请求**可能已经到达服务端**（写端点尤其：下单/撤单可能已被受理）。若给它编一个
 * HTTP 状态码——哪怕是语义上很接近的 408——它会落进那张白名单，UI 就能据此断言
 * 「原委托还挂着」，操作者照此重下 → **双敞口**。
 *
 * 因此超时错误**没有 `status` 字段**：`tdAccountErrorStatusOf()` 对它自然返回 `undefined`，
 * 所有按状态码分支的代码都会落进「结果不明」这一保守分支。这是唯一正确的形状。
 */
export class ApiTimeoutError extends Error {
  /** 本次请求等待了多久才被判超时（ms），只用于提示与日志，不参与分支判定 */
  constructor(public readonly timeoutMs: number) {
    // message 是**开发者诊断用**的英文串（日志/异常栈）。用户可见文案一律由调用点的
    // 错误映射给出（如 orderCancelErrorText / orderTicketPlaceErrorText /
    // TD_ACCOUNT_REQUEST_TIMEOUT_TEXT）——那里必须说「结果不明」，不能直接回显这句。
    super(`request timed out after ${timeoutMs}ms`)
    this.name = 'ApiTimeoutError'
  }
}

/** 解析错误响应体；非 JSON 时返回 null（由调用方回退到默认文案） */
async function parse_error_body(resp: Response): Promise<ApiErrorBody | null> {
  try {
    return await resp.json() as ApiErrorBody
  } catch {
    return null
  }
}

type AttemptOutcome<T> =
  | { ok: true; value: T }
  | { ok: false; status: 401; body: ApiErrorBody | null }

/**
 * 单次请求尝试（#1182 从 `requestParsed` 抽出的内核）：认证头每轮都从
 * `readAccessToken()` 重读（刷新后的重试拿到新令牌）；超时（含响应体读取）与非 2xx
 * 语义保持不变；401 作为结果返回给外层决定刷新 / 重试 / 透传。
 *
 * 解析必须收进这个函数而不是返回 `Response` 之后再由调用方执行：超时定时器要罩住
 * **响应体读取**（见下方注释），先返回 `Response` 会把读取放到 `finally` 之后，等于漏罩。
 * JSON 请求与文本请求（{@link requestText}）的唯一差异就是这一步。
 */
async function performFetch<T>(
  path: string,
  options: RequestOptions,
  parse: (resp: Response) => Promise<T> | T,
): Promise<AttemptOutcome<T>> {
  const token = readAccessToken()
  const headers: Record<string, string> = {
    'Content-Type': 'application/json',
    ...(options.headers as Record<string, string> | undefined),
  }
  if (token) {
    headers['Authorization'] = `Bearer ${token}`
  }

  const { timeoutMs = API_TIMEOUT_MS, ...init } = options
  const controller = new AbortController()
  /**
   * 本次判定**是否由我们的定时器触发**。
   *
   * 不能只看 `controller.signal.aborted`：调用方传的 `signal` 触发 abort 时它同样是 true，
   * 那时抛 `ApiTimeoutError("timed out")` 是对操作者的谎报（他没超时，是他自己取消的）。
   */
  let timedOut = false
  const timeoutError = new ApiTimeoutError(timeoutMs)

  // 超时与调用方 signal 合并：任一 abort 都取消底层请求。
  const externalSignal = init.signal
  const onExternalAbort = (): void => controller.abort()
  if (externalSignal) {
    if (externalSignal.aborted) controller.abort()
    else externalSignal.addEventListener('abort', onExternalAbort)
  }

  // **定时器必须覆盖响应体读取**，不能只覆盖 `fetch` resolve。
  // 只包 fetch 时，一个 200 但 body 永不结束的响应（服务端卡在写一半、代理缓冲异常）
  // 会让 `resp.json()` 永久 pending——而那正是本票要消灭的「UI 永久 pending」，
  // 只是换了个位置（实测：60s 虚拟时间后仍未 settle）。因此 abort/timer 的生命周期
  // 罩住整个请求（含 body 解析），在最外层 finally 统一清理。
  const timer = setTimeout(() => {
    timedOut = true
    controller.abort()
  }, timeoutMs)

  try {
    const resp = await fetch(`${BASE_URL}${path}`, { ...init, headers, signal: controller.signal })

    if (resp.status === 401) {
      // 401 的响应体是凭据错误（契约 rest §1/§2.1：{"error": <message>, "code": <machine code>}），
      // 必须原样交给调用方按 `code` 分支处理，否则登录表单只能看到笼统的 unauthorized。
      // 是否刷新 / 清会话由外层 requestParsed 按端点与刷新结果决定（#1182）。
      const body = await parse_error_body(resp)
      // 响应体读取期间若超时，超时不得被当作 HTTP 401（契约 rest §1「客户端请求超时」）
      if (timedOut) throw timeoutError
      return { ok: false, status: 401, body }
    }

    if (!resp.ok) {
      const body = await parse_error_body(resp)
      if (timedOut) throw timeoutError
      throw new ApiError(resp.status, body)
    }

    return { ok: true, value: await parse(resp) }
  } catch (error) {
    // 自己的超时已 abort 过：把底层各种 abort 形态（`AbortError` / `AbortSignal` 取消）
    // 统一成有语义的 ApiTimeoutError，否则调用点只会看到 "The operation was aborted"。
    if (timedOut) throw timeoutError
    // 调用方主动取消：原样透出 AbortError（不是超时，不得谎报）
    throw error
  } finally {
    clearTimeout(timer)
    externalSignal?.removeEventListener('abort', onExternalAbort)
  }
}

/**
 * 统一请求入口（#1182 重构）：首次 401 时——
 * - 登录 / 刷新 / 登出端点自身 401 不刷新、不清会话、不跳转，直接抛 `ApiError(401, body)`
 * - 其它路径先单飞调用 `refreshAccessToken()`：
 *   - 刷新失败（invalid 已由共享模块清会话并跳 /login；transient 不清）：抛首次 401
 *   - 刷新成功：用新访问令牌重试原请求**一次**；重试仍 401 → `expireSession()` 并抛重试的
 *     `ApiError(401, body)`；重试其它失败（5xx / 超时 / abort）原样抛、不再刷新
 * - 非 401 错误原样抛；每条请求最多 2 次原请求 + 1 次刷新（不无限重试）
 */
async function requestParsed<T>(
  path: string,
  options: RequestOptions,
  parse: (resp: Response) => Promise<T> | T,
): Promise<T> {
  const first = await performFetch(path, options, parse)
  if (first.ok) return first.value

  const firstBody = first.body ?? { error: 'unauthorized' }
  if (isAuthEndpoint(path)) {
    throw new ApiError(401, firstBody)
  }

  const outcome = await refreshAccessToken()
  if (!outcome.ok) {
    throw new ApiError(401, firstBody)
  }

  const retry = await performFetch(path, options, parse)
  if (retry.ok) return retry.value

  expireSession()
  throw new ApiError(401, retry.body ?? { error: 'unauthorized' })
}

/** 解析 JSON 响应体（204 No Content 返回 undefined，与既有 `api.*` 语义一致） */
function parseJsonResponse<T>(resp: Response): Promise<T> | T {
  if (resp.status === 204) return undefined as T
  return resp.json() as Promise<T>
}

/** JSON 响应请求（`api.*` 的唯一底层入口；响应体按 JSON 解析） */
async function request<T>(
  path: string,
  options: RequestOptions = {}
): Promise<T> {
  return requestParsed(path, options, parseJsonResponse<T>)
}

/**
 * 文本响应（#739）：{@link requestText} 的返回形状。
 *
 * 与 JSON 请求共用认证头、超时（含响应体读取）、401 刷新重试与非 2xx 错误处理；唯一差异是
 * 响应体不解析。`contentType` 让调用方能区分同一 200 下的「纯文本原文」与「降级 JSON 信封」
 * （结算单端点即如此：命中 = `text/plain`，交易库不可读 = `application/json`）。
 */
export interface TextResponse {
  /** 响应体原文（不做任何解析/结构化） */
  body: string
  /** 响应头 `Content-Type` 原值；缺失时为空串（调用方自行按前缀判断） */
  contentType: string
}

/**
 * 文本请求（#739 新增）：认证/超时/401 处理与 JSON 请求完全同源，响应体按原文返回。
 *
 * 为什么不能复用 `api.get`：它无条件 `resp.json()`（见 {@link parseJsonResponse}），
 * 对 `text/plain` 响应会把原文扔进 JSON 解析器直接报错。
 */
export function requestText(
  path: string,
  options: RequestOptions = {},
): Promise<TextResponse> {
  return requestParsed(path, options, async resp => ({
    body: await resp.text(),
    contentType: resp.headers.get('content-type') ?? '',
  }))
}

/**
 * 二进制响应（#1313 策略文件工作区下载）：认证头、超时（含响应体读取）、401 单飞刷新
 * 重试与非 2xx `ApiError` 语义与 JSON / 文本请求同源，唯一差异是响应体按 Blob 返回。
 */
export function requestBlob(
  path: string,
  options: RequestOptions = {},
): Promise<Blob> {
  return requestParsed(path, options, resp => resp.blob())
}

/**
 * 原始字节请求（#1315 策略文件工作区上传）：认证头、超时（含响应体读取）、401 单飞刷新
 * 重试与非 2xx `ApiError` 语义与 JSON / 文本 / Blob 请求同源，响应体仍按 JSON 解析；
 * 唯一差异是请求体按原始字节原样发送（不经 JSON / base64），`Content-Type` 固定
 * `application/octet-stream`（调用方显式覆盖也在其上合并）。
 */
export function requestRaw<T>(
  path: string,
  body: Blob | ArrayBuffer | Uint8Array,
  options: RequestOptions = {},
): Promise<T> {
  return requestParsed<T>(path, {
    ...options,
    method: options.method ?? 'POST',
    body: body as unknown as BodyInit,
    headers: {
      'Content-Type': 'application/octet-stream',
      ...(options.headers as Record<string, string> | undefined),
    },
  }, parseJsonResponse<T>)
}

export const api = {
  get: <T>(path: string, options?: RequestOptions) => request<T>(path, options),
  post: <T>(path: string, body?: unknown, options?: RequestOptions) =>
    request<T>(path, { ...options, method: 'POST', body: body ? JSON.stringify(body) : undefined }),
  postRaw: <T>(path: string, body: Blob | ArrayBuffer | Uint8Array, options?: RequestOptions) =>
    requestRaw<T>(path, body, options),
  put: <T>(path: string, body?: unknown, options?: RequestOptions) =>
    request<T>(path, { ...options, method: 'PUT', body: body ? JSON.stringify(body) : undefined }),
  del: <T>(path: string, body?: unknown, options?: RequestOptions) =>
    request<T>(path, { ...options, method: 'DELETE', body: body ? JSON.stringify(body) : undefined }),
  patch: <T>(path: string, body?: unknown, options?: RequestOptions) =>
    request<T>(path, { ...options, method: 'PATCH', body: body ? JSON.stringify(body) : undefined }),
}
