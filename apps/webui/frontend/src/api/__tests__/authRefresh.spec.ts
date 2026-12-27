import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import {
  LOGIN_PATH,
  REFRESH_PATH,
  LOGOUT_PATH,
  ACCESS_TOKEN_KEY,
  REFRESH_TOKEN_KEY,
  USER_INFO_KEY,
  MUST_CHANGE_PASSWORD_KEY,
  REFRESH_LEAD_MS,
  REFRESH_TIMEOUT_MS,
  isAuthEndpoint,
  isOnLoginPage,
  redirectToLogin,
  readAccessToken,
  readRefreshToken,
  decodeTokenClaims,
  proactiveRefreshDelayMs,
  storeTokenPair,
  clearAuthStorage,
  cancelProactiveRefresh,
  initAuthRefresh,
  subscribeAuthSession,
  expireSession,
  refreshAccessToken,
} from '../authRefresh'

const NOW = new Date('2026-12-27T00:00:00Z')

function encodeSegment(value: unknown): string {
  const json = JSON.stringify(value)
  return btoa(json).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '')
}

function makeJwt(payload: { iat?: number; exp?: number; [key: string]: unknown }): string {
  return `${encodeSegment({ alg: 'HS256', typ: 'JWT' })}.${encodeSegment(payload)}.sig`
}

function jsonResponse(status: number, body: unknown): Response {
  return new Response(JSON.stringify(body), {
    status,
    headers: { 'Content-Type': 'application/json' },
  })
}

function headerValue(init: RequestInit | undefined, name: string): string | null {
  return new Headers(init?.headers).get(name)
}

async function flushMicrotasks(rounds = 16): Promise<void> {
  for (let i = 0; i < rounds; i += 1) await Promise.resolve()
}

const unsubscribers: Array<() => void> = []

function onAuthSession(listener: () => void): () => void {
  const unsubscribe = subscribeAuthSession(listener)
  unsubscribers.push(unsubscribe)
  return unsubscribe
}

beforeEach(() => {
  vi.useFakeTimers()
  vi.setSystemTime(NOW)
  localStorage.clear()
  window.history.replaceState({}, '', '/')
})

afterEach(() => {
  for (const unsubscribe of unsubscribers.splice(0)) unsubscribe()
  clearAuthStorage()
  cancelProactiveRefresh()
  vi.unstubAllGlobals()
  vi.useRealTimers()
  localStorage.clear()
  window.history.replaceState({}, '', '/')
})

describe('authRefresh 常量与路径判定', () => {
  it('导出路径、存储键与时间常量', () => {
    expect(LOGIN_PATH).toBe('/api/login')
    expect(REFRESH_PATH).toBe('/api/auth/refresh')
    expect(LOGOUT_PATH).toBe('/api/auth/logout')
    expect(ACCESS_TOKEN_KEY).toBe('jwt_token')
    expect(REFRESH_TOKEN_KEY).toBe('refresh_token')
    expect(USER_INFO_KEY).toBe('user_info')
    expect(MUST_CHANGE_PASSWORD_KEY).toBe('must_change_password')
    expect(REFRESH_LEAD_MS).toBe(60_000)
    expect(REFRESH_TIMEOUT_MS).toBe(10_000)
  })

  it('isAuthEndpoint 精确匹配登录 / 刷新 / 登出三路径（去 query）', () => {
    expect(isAuthEndpoint(LOGIN_PATH)).toBe(true)
    expect(isAuthEndpoint(REFRESH_PATH)).toBe(true)
    expect(isAuthEndpoint(LOGOUT_PATH)).toBe(true)
    expect(isAuthEndpoint('/api/auth/refresh?foo=bar')).toBe(true)
    expect(isAuthEndpoint('/api/td/orders')).toBe(false)
    expect(isAuthEndpoint('/api/login/extra')).toBe(false)
    expect(isAuthEndpoint('/api/auth/refresh-other')).toBe(false)
  })

  it('redirectToLogin：非登录页跳 /login，登录页（含尾斜杠）no-op', () => {
    const navigate = vi.fn()

    redirectToLogin('/', navigate)
    expect(navigate).toHaveBeenCalledWith('/login')

    navigate.mockClear()
    redirectToLogin('/login', navigate)
    redirectToLogin('/login/', navigate)
    expect(navigate).not.toHaveBeenCalled()

    expect(isOnLoginPage('/login')).toBe(true)
    expect(isOnLoginPage('/login/')).toBe(true)
    expect(isOnLoginPage('/monitor')).toBe(false)
  })
})

describe('proactiveRefreshDelayMs', () => {
  it.each([
    [3600, 2_880_000],
    [600, 480_000],
    [300, 240_000],
    [200, 140_000],
    [120, 60_000],
    [100, 50_000],
    [60, 30_000],
  ])('ttl=%ds → %dms', (ttl, expected) => {
    expect(proactiveRefreshDelayMs(ttl)).toBe(expected)
  })
})

describe('decodeTokenClaims', () => {
  it('解码 base64url payload 的 exp / iat', () => {
    expect(decodeTokenClaims(makeJwt({ sub: 'alice', iat: 1_700_000_000, exp: 1_700_003_600 })))
      .toEqual({ exp: 1_700_003_600, iat: 1_700_000_000 })
  })

  it('payload 无 iat 时 iat 为 null', () => {
    expect(decodeTokenClaims(makeJwt({ sub: 'alice', exp: 1_700_003_600 })))
      .toEqual({ exp: 1_700_003_600, iat: null })
  })

  it('非 JWT 或坏 payload 返回 null', () => {
    expect(decodeTokenClaims('not-a-jwt')).toBeNull()
    expect(decodeTokenClaims('')).toBeNull()
    expect(decodeTokenClaims('a.!!!.c')).toBeNull()
    expect(decodeTokenClaims(`a.${encodeSegment({ sub: 'alice' })}.c`)).toBeNull()
  })
})

describe('storeTokenPair / clearAuthStorage', () => {
  it('storeTokenPair 写双令牌并通知订阅者；clearAuthStorage 清 4 键、取消定时器并通知', async () => {
    const fetchMock = vi.fn()
    vi.stubGlobal('fetch', fetchMock)
    localStorage.setItem(USER_INFO_KEY, '{"username":"admin"}')
    localStorage.setItem(MUST_CHANGE_PASSWORD_KEY, '1')
    const listener = vi.fn()
    onAuthSession(listener)

    expect(readAccessToken()).toBeNull()
    expect(readRefreshToken()).toBeNull()

    storeTokenPair({ token: 'jwt-a', expires_in: 3600, refresh_token: 'rt-a' })
    expect(localStorage.getItem(ACCESS_TOKEN_KEY)).toBe('jwt-a')
    expect(localStorage.getItem(REFRESH_TOKEN_KEY)).toBe('rt-a')
    expect(readAccessToken()).toBe('jwt-a')
    expect(readRefreshToken()).toBe('rt-a')
    expect(listener).toHaveBeenCalledTimes(1)

    clearAuthStorage()
    expect(localStorage.getItem(ACCESS_TOKEN_KEY)).toBeNull()
    expect(localStorage.getItem(REFRESH_TOKEN_KEY)).toBeNull()
    expect(localStorage.getItem(USER_INFO_KEY)).toBeNull()
    expect(localStorage.getItem(MUST_CHANGE_PASSWORD_KEY)).toBeNull()
    expect(listener).toHaveBeenCalledTimes(2)

    await vi.advanceTimersByTimeAsync(3_000_000)
    expect(fetchMock).not.toHaveBeenCalled()
  })
})

describe('主动刷新（到期前静默刷新）', () => {
  it('expires_in=3600：2879.999s 不刷新，2880s 刷新一次并写回新双令牌，随后按新 expires_in 重排', async () => {
    const calls: Array<{ url: string; init?: RequestInit }> = []
    let seq = 0
    const fetchMock = vi.fn(async (url: string, init?: RequestInit) => {
      calls.push({ url, init })
      seq += 1
      return jsonResponse(200, {
        token: `jwt-${seq + 1}`,
        expires_in: 3600,
        refresh_token: `rt-${seq + 1}`,
      })
    })
    vi.stubGlobal('fetch', fetchMock)

    storeTokenPair({ token: 'jwt-1', expires_in: 3600, refresh_token: 'rt-1' })

    await vi.advanceTimersByTimeAsync(2_879_999)
    expect(fetchMock).not.toHaveBeenCalled()

    await vi.advanceTimersByTimeAsync(1)
    await flushMicrotasks()

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(calls[0].url).toBe(REFRESH_PATH)
    expect(calls[0].init?.method).toBe('POST')
    expect(headerValue(calls[0].init, 'content-type')).toContain('application/json')
    expect(headerValue(calls[0].init, 'authorization')).toBeNull()
    expect(JSON.parse(String(calls[0].init?.body))).toEqual({ refresh_token: 'rt-1' })
    expect(localStorage.getItem(ACCESS_TOKEN_KEY)).toBe('jwt-2')
    expect(localStorage.getItem(REFRESH_TOKEN_KEY)).toBe('rt-2')

    await vi.advanceTimersByTimeAsync(2_880_000)
    await flushMicrotasks()

    expect(fetchMock).toHaveBeenCalledTimes(2)
    expect(JSON.parse(String(calls[1].init?.body))).toEqual({ refresh_token: 'rt-2' })
    expect(localStorage.getItem(ACCESS_TOKEN_KEY)).toBe('jwt-3')
    expect(localStorage.getItem(REFRESH_TOKEN_KEY)).toBe('rt-3')
  })

  it('主动刷新 401 → 清 4 键（含 user_info / must_change_password）', async () => {
    window.history.replaceState({}, '', '/login')
    localStorage.setItem(USER_INFO_KEY, '{"username":"admin"}')
    localStorage.setItem(MUST_CHANGE_PASSWORD_KEY, '1')
    const fetchMock = vi.fn(async () => jsonResponse(401, {
      error: 'invalid refresh token',
      code: 'invalid_refresh_token',
    }))
    vi.stubGlobal('fetch', fetchMock)

    storeTokenPair({ token: 'jwt-1', expires_in: 3600, refresh_token: 'rt-1' })
    await vi.advanceTimersByTimeAsync(2_880_000)
    await flushMicrotasks()

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(localStorage.getItem(ACCESS_TOKEN_KEY)).toBeNull()
    expect(localStorage.getItem(REFRESH_TOKEN_KEY)).toBeNull()
    expect(localStorage.getItem(USER_INFO_KEY)).toBeNull()
    expect(localStorage.getItem(MUST_CHANGE_PASSWORD_KEY)).toBeNull()
  })

  it('主动刷新网络异常（transient）→ 保留 4 键、不清会话、不再自动重排', async () => {
    window.history.replaceState({}, '', '/login')
    localStorage.setItem(USER_INFO_KEY, '{"username":"admin"}')
    localStorage.setItem(MUST_CHANGE_PASSWORD_KEY, '1')
    const fetchMock = vi.fn(async () => {
      throw new TypeError('network down')
    })
    vi.stubGlobal('fetch', fetchMock)

    storeTokenPair({ token: 'jwt-1', expires_in: 3600, refresh_token: 'rt-1' })
    await vi.advanceTimersByTimeAsync(2_880_000)
    await flushMicrotasks()

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(localStorage.getItem(ACCESS_TOKEN_KEY)).toBe('jwt-1')
    expect(localStorage.getItem(REFRESH_TOKEN_KEY)).toBe('rt-1')
    expect(localStorage.getItem(USER_INFO_KEY)).toBe('{"username":"admin"}')
    expect(localStorage.getItem(MUST_CHANGE_PASSWORD_KEY)).toBe('1')

    await vi.advanceTimersByTimeAsync(3_000_000)
    await flushMicrotasks()
    expect(fetchMock).toHaveBeenCalledTimes(1)
  })
})

describe('refreshAccessToken', () => {
  it('并发调用单飞：只发一次 fetch，两个调用都成功', async () => {
    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-1')
    const fetchMock = vi.fn(async () => jsonResponse(200, {
      token: 'jwt-2',
      expires_in: 3600,
      refresh_token: 'rt-2',
    }))
    vi.stubGlobal('fetch', fetchMock)

    const first = refreshAccessToken()
    const second = refreshAccessToken()
    await flushMicrotasks()

    expect(await first).toEqual({ ok: true, token: 'jwt-2' })
    expect(await second).toEqual({ ok: true, token: 'jwt-2' })
    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(localStorage.getItem(ACCESS_TOKEN_KEY)).toBe('jwt-2')
    expect(localStorage.getItem(REFRESH_TOKEN_KEY)).toBe('rt-2')
  })

  it('每次刷新都从 localStorage 重读 refresh_token（含手动改写）', async () => {
    const bodies: unknown[] = []
    let seq = 0
    let nextRefresh = 'rt-a2'
    const fetchMock = vi.fn(async (_url: string, init?: RequestInit) => {
      bodies.push(JSON.parse(String(init?.body)))
      seq += 1
      const currentRefresh = nextRefresh
      nextRefresh = `rt-a${seq + 2}`
      return jsonResponse(200, {
        token: `jwt-a${seq + 1}`,
        expires_in: 3600,
        refresh_token: currentRefresh,
      })
    })
    vi.stubGlobal('fetch', fetchMock)

    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt1')
    expect(await refreshAccessToken()).toEqual({ ok: true, token: 'jwt-a2' })
    expect(await refreshAccessToken()).toEqual({ ok: true, token: 'jwt-a3' })

    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-manual')
    expect(await refreshAccessToken()).toEqual({ ok: true, token: 'jwt-a4' })

    expect(bodies).toEqual([
      { refresh_token: 'rt1' },
      { refresh_token: 'rt-a2' },
      { refresh_token: 'rt-manual' },
    ])
  })

  it('多标签轮换竞态：首轮 401 时 refresh_token 已被其它标签更新 → 用新令牌重试一次成功', async () => {
    const bodies: unknown[] = []
    const fetchMock = vi.fn(async (_url: string, init?: RequestInit) => {
      bodies.push(JSON.parse(String(init?.body)))
      if (bodies.length === 1) {
        localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-new')
        return jsonResponse(401, { error: 'invalid refresh token', code: 'invalid_refresh_token' })
      }
      return jsonResponse(200, {
        token: 'jwt-newer',
        expires_in: 3600,
        refresh_token: 'rt-newer',
      })
    })
    vi.stubGlobal('fetch', fetchMock)

    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-old')
    expect(await refreshAccessToken()).toEqual({ ok: true, token: 'jwt-newer' })
    expect(bodies).toEqual([{ refresh_token: 'rt-old' }, { refresh_token: 'rt-new' }])
    expect(fetchMock).toHaveBeenCalledTimes(2)
    expect(localStorage.getItem(ACCESS_TOKEN_KEY)).toBe('jwt-newer')
    expect(localStorage.getItem(REFRESH_TOKEN_KEY)).toBe('rt-newer')
  })

  it('多标签竞态重试仍 401 → 清会话并返回 invalid；fetch 恰好 2 次', async () => {
    window.history.replaceState({}, '', '/login')
    localStorage.setItem(USER_INFO_KEY, '{"username":"admin"}')
    localStorage.setItem(MUST_CHANGE_PASSWORD_KEY, '1')
    const bodies: unknown[] = []
    const fetchMock = vi.fn(async (_url: string, init?: RequestInit) => {
      bodies.push(JSON.parse(String(init?.body)))
      if (bodies.length === 1) localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-new')
      return jsonResponse(401, { error: 'invalid refresh token', code: 'invalid_refresh_token' })
    })
    vi.stubGlobal('fetch', fetchMock)

    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-old')
    expect(await refreshAccessToken()).toEqual({ ok: false, reason: 'invalid' })
    expect(bodies).toEqual([{ refresh_token: 'rt-old' }, { refresh_token: 'rt-new' }])
    expect(fetchMock).toHaveBeenCalledTimes(2)
    expect(localStorage.getItem(ACCESS_TOKEN_KEY)).toBeNull()
    expect(localStorage.getItem(REFRESH_TOKEN_KEY)).toBeNull()
    expect(localStorage.getItem(USER_INFO_KEY)).toBeNull()
    expect(localStorage.getItem(MUST_CHANGE_PASSWORD_KEY)).toBeNull()
  })

  it('首轮 401 且 refresh_token 未变 → 立即 invalid，fetch 恰好 1 次', async () => {
    window.history.replaceState({}, '', '/login')
    localStorage.setItem(USER_INFO_KEY, '{"username":"admin"}')
    const fetchMock = vi.fn(async () => jsonResponse(401, {
      error: 'invalid refresh token',
      code: 'invalid_refresh_token',
    }))
    vi.stubGlobal('fetch', fetchMock)

    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-old')
    expect(await refreshAccessToken()).toEqual({ ok: false, reason: 'invalid' })
    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(localStorage.getItem(REFRESH_TOKEN_KEY)).toBeNull()
    expect(localStorage.getItem(USER_INFO_KEY)).toBeNull()
  })

  it('本地无 refresh_token → invalid 且不发 fetch', async () => {
    window.history.replaceState({}, '', '/login')
    localStorage.setItem(USER_INFO_KEY, '{"username":"admin"}')
    const fetchMock = vi.fn()
    vi.stubGlobal('fetch', fetchMock)

    expect(await refreshAccessToken()).toEqual({ ok: false, reason: 'invalid' })
    expect(fetchMock).not.toHaveBeenCalled()
    expect(localStorage.getItem(USER_INFO_KEY)).toBeNull()
  })

  it.each([
    ['token 为空', { token: '', expires_in: 3600, refresh_token: 'rt-2' }],
    ['refresh_token 缺失', { token: 'jwt-2', expires_in: 3600 }],
    ['expires_in 非正', { token: 'jwt-2', expires_in: 0, refresh_token: 'rt-2' }],
  ])('刷新 200 但响应体畸形（%s）→ transient，不清会话', async (_name, body) => {
    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-old')
    localStorage.setItem(USER_INFO_KEY, '{"username":"admin"}')
    vi.stubGlobal('fetch', vi.fn(async () => jsonResponse(200, body)))

    expect(await refreshAccessToken()).toEqual({ ok: false, reason: 'transient' })
    expect(localStorage.getItem(REFRESH_TOKEN_KEY)).toBe('rt-old')
    expect(localStorage.getItem(USER_INFO_KEY)).toBe('{"username":"admin"}')
  })

  it('刷新在飞期间会话被清（登出）→ 迟到的 200 不写回、返回 transient', async () => {
    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-old')
    let resolveFetch: (resp: Response) => void = () => {}
    vi.stubGlobal('fetch', vi.fn(() => new Promise<Response>(resolve => { resolveFetch = resolve })))

    const pending = refreshAccessToken()
    await flushMicrotasks()
    clearAuthStorage()
    resolveFetch(jsonResponse(200, {
      token: 'jwt-late',
      expires_in: 3600,
      refresh_token: 'rt-late',
    }))

    expect(await pending).toEqual({ ok: false, reason: 'transient' })
    expect(localStorage.getItem(ACCESS_TOKEN_KEY)).toBeNull()
    expect(localStorage.getItem(REFRESH_TOKEN_KEY)).toBeNull()
  })
})

describe('refreshAccessToken 超时与网络失败', () => {
  it('fetch 挂住超过 REFRESH_TIMEOUT_MS → abort 并返回 transient，不清会话', async () => {
    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-old')
    localStorage.setItem(USER_INFO_KEY, '{"username":"admin"}')
    const fetchMock = vi.fn((_url: string, init?: RequestInit) =>
      new Promise<Response>((_resolve, reject) => {
        init?.signal?.addEventListener('abort', () => {
          const err = new Error('aborted')
          err.name = 'AbortError'
          reject(err)
        })
      }))
    vi.stubGlobal('fetch', fetchMock)

    const pending = refreshAccessToken()
    let settled = false
    void pending.then(() => { settled = true })

    await vi.advanceTimersByTimeAsync(REFRESH_TIMEOUT_MS - 1)
    await flushMicrotasks()
    expect(settled).toBe(false)

    await vi.advanceTimersByTimeAsync(1)
    await flushMicrotasks()
    expect(await pending).toEqual({ ok: false, reason: 'transient' })
    expect(localStorage.getItem(REFRESH_TOKEN_KEY)).toBe('rt-old')
    expect(localStorage.getItem(USER_INFO_KEY)).toBe('{"username":"admin"}')

    const opts = fetchMock.mock.calls[0]?.[1]
    expect(opts?.signal).toBeDefined()
    expect((opts!.signal as AbortSignal).aborted).toBe(true)
  })

  it('200 响应体读取挂住也受 REFRESH_TIMEOUT_MS 罩住 → transient，不清会话', async () => {
    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-old')
    localStorage.setItem(USER_INFO_KEY, '{"username":"admin"}')
    vi.stubGlobal('fetch', vi.fn(async (_url: string, init?: RequestInit) => ({
      status: 200,
      ok: true,
      json: () => new Promise((_resolve, reject) => {
        init?.signal?.addEventListener('abort', () => {
          reject(Object.assign(new Error('aborted'), { name: 'AbortError' }))
        })
      }),
    } as unknown as Response)))

    const pending = refreshAccessToken()
    await flushMicrotasks()
    await vi.advanceTimersByTimeAsync(REFRESH_TIMEOUT_MS)
    await flushMicrotasks()

    expect(await pending).toEqual({ ok: false, reason: 'transient' })
    expect(localStorage.getItem(REFRESH_TOKEN_KEY)).toBe('rt-old')
    expect(localStorage.getItem(USER_INFO_KEY)).toBe('{"username":"admin"}')
  })
})

describe('initAuthRefresh 恢复与 storage 同步', () => {
  it('页面刷新恢复：按 JWT iat/exp 重排主动刷新，重复 init 不双触发', async () => {
    const nowSec = Math.floor(NOW.getTime() / 1000)
    localStorage.setItem(ACCESS_TOKEN_KEY, makeJwt({ iat: nowSec, exp: nowSec + 3600 }))
    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-restore')
    const calls: Array<{ url: string; init?: RequestInit }> = []
    const fetchMock = vi.fn(async (url: string, init?: RequestInit) => {
      calls.push({ url, init })
      return jsonResponse(200, {
        token: 'jwt-refreshed',
        expires_in: 3600,
        refresh_token: 'rt-refreshed',
      })
    })
    vi.stubGlobal('fetch', fetchMock)

    initAuthRefresh()
    initAuthRefresh()

    await vi.advanceTimersByTimeAsync(2_879_999)
    expect(fetchMock).not.toHaveBeenCalled()

    await vi.advanceTimersByTimeAsync(1)
    await flushMicrotasks()

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(JSON.parse(String(calls[0].init?.body))).toEqual({ refresh_token: 'rt-restore' })
    expect(localStorage.getItem(ACCESS_TOKEN_KEY)).toBe('jwt-refreshed')
    expect(localStorage.getItem(REFRESH_TOKEN_KEY)).toBe('rt-refreshed')
  })

  it('恢复时 JWT 无法解码 → 不排刷新', async () => {
    localStorage.setItem(ACCESS_TOKEN_KEY, 'not-a-jwt')
    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-1')
    const fetchMock = vi.fn()
    vi.stubGlobal('fetch', fetchMock)

    initAuthRefresh()
    await vi.advanceTimersByTimeAsync(3_600_000)
    await flushMicrotasks()

    expect(fetchMock).not.toHaveBeenCalled()
  })

  it('storage 写入新 JWT：通知订阅者并按新 JWT 重排定时器（storage 监听只注册一次）', async () => {
    const nowSec = Math.floor(NOW.getTime() / 1000)
    const oldJwt = makeJwt({ iat: nowSec - 2000, exp: nowSec + 1600 })
    const newJwt = makeJwt({ iat: nowSec, exp: nowSec + 3600 })
    localStorage.setItem(ACCESS_TOKEN_KEY, oldJwt)
    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-old')
    const calls: Array<{ url: string; init?: RequestInit }> = []
    const fetchMock = vi.fn(async (url: string, init?: RequestInit) => {
      calls.push({ url, init })
      return jsonResponse(200, {
        token: 'jwt-after-sync',
        expires_in: 3600,
        refresh_token: 'rt-after-sync',
      })
    })
    vi.stubGlobal('fetch', fetchMock)

    initAuthRefresh()
    initAuthRefresh()
    const listener = vi.fn()
    onAuthSession(listener)

    localStorage.setItem(ACCESS_TOKEN_KEY, newJwt)
    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-new')
    window.dispatchEvent(new StorageEvent('storage', { key: ACCESS_TOKEN_KEY, newValue: newJwt }))

    expect(listener).toHaveBeenCalledTimes(1)

    // 旧定时器原定 now+880s 触发；被新 JWT 重排到 now+2880s
    await vi.advanceTimersByTimeAsync(1_000_000)
    await flushMicrotasks()
    expect(fetchMock).not.toHaveBeenCalled()

    await vi.advanceTimersByTimeAsync(1_880_000)
    await flushMicrotasks()
    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(JSON.parse(String(calls[0].init?.body))).toEqual({ refresh_token: 'rt-new' })
  })

  it('storage 删除事件（key=null）→ 通知订阅者并取消旧定时器', async () => {
    const nowSec = Math.floor(NOW.getTime() / 1000)
    localStorage.setItem(ACCESS_TOKEN_KEY, makeJwt({ iat: nowSec, exp: nowSec + 3600 }))
    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-delete')
    const fetchMock = vi.fn(async () => jsonResponse(200, {
      token: 'jwt-x',
      expires_in: 3600,
      refresh_token: 'rt-x',
    }))
    vi.stubGlobal('fetch', fetchMock)

    initAuthRefresh()
    const listener = vi.fn()
    onAuthSession(listener)

    localStorage.clear()
    window.dispatchEvent(new StorageEvent('storage', { key: null }))

    expect(listener).toHaveBeenCalledTimes(1)
    await vi.advanceTimersByTimeAsync(3_000_000)
    await flushMicrotasks()
    expect(fetchMock).not.toHaveBeenCalled()
  })

  it('storage 无关键事件不通知订阅者', () => {
    const nowSec = Math.floor(NOW.getTime() / 1000)
    localStorage.setItem(ACCESS_TOKEN_KEY, makeJwt({ iat: nowSec, exp: nowSec + 3600 }))
    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-1')
    initAuthRefresh()
    const listener = vi.fn()
    onAuthSession(listener)

    localStorage.setItem('unrelated_key', 'v')
    window.dispatchEvent(new StorageEvent('storage', { key: 'unrelated_key', newValue: 'v' }))

    expect(listener).not.toHaveBeenCalled()
  })
})

describe('expireSession', () => {
  it('清 4 键并取消主动定时器（在登录页上不抛）', async () => {
    window.history.replaceState({}, '', '/login')
    localStorage.setItem(ACCESS_TOKEN_KEY, 'jwt-1')
    localStorage.setItem(REFRESH_TOKEN_KEY, 'rt-1')
    localStorage.setItem(USER_INFO_KEY, '{"username":"admin"}')
    localStorage.setItem(MUST_CHANGE_PASSWORD_KEY, '1')
    const fetchMock = vi.fn()
    vi.stubGlobal('fetch', fetchMock)
    storeTokenPair({ token: 'jwt-2', expires_in: 3600, refresh_token: 'rt-2' })

    expect(() => expireSession()).not.toThrow()
    expect(localStorage.getItem(ACCESS_TOKEN_KEY)).toBeNull()
    expect(localStorage.getItem(REFRESH_TOKEN_KEY)).toBeNull()
    expect(localStorage.getItem(USER_INFO_KEY)).toBeNull()
    expect(localStorage.getItem(MUST_CHANGE_PASSWORD_KEY)).toBeNull()

    await vi.advanceTimersByTimeAsync(3_000_000)
    await flushMicrotasks()
    expect(fetchMock).not.toHaveBeenCalled()
  })
})
