import { describe, it, expect, vi, afterEach, beforeEach } from 'vitest'
import {
  api,
  ApiError,
  ApiTimeoutError,
  API_TIMEOUT_MS,
  isOnLoginPage,
  redirectToLogin,
  requestText,
} from '../client'
import { clearAuthStorage } from '../authRefresh'
import { authApi } from '../auth'
import { tdAccountErrorCodeOf, tdAccountErrorStatusOf } from '@/composables/tdAccountErrors'

// 401 处理的回归线（issue #118 × #1182）：
// 1) 登录接口的 401 是凭据错误：不清会话、不跳转、不刷新，且响应体原样交给表单（否则只会显示 unauthorized）；
// 2) 非登录/刷新/登出接口 401 先静默刷新并重试一次；仅刷新 invalid（含本地无 refresh_token）或重试仍 401
//    才清会话（刷新 transient 不清会话）；清会话/重试矩阵见下方「401 刷新与重试」describe；
// 3) 跳转收口在 redirectToLogin：已在登录页时 no-op（否则「401 → 跳 /login → 重载 → 再 401」整页刷新循环）。

describe('api client 401 处理', () => {
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
    window.history.replaceState({}, '', '/')
  })

  function stub401(body: unknown = { error: 'unauthorized' }): void {
    vi.stubGlobal('fetch', vi.fn(async () => new Response(
      JSON.stringify(body),
      { status: 401, headers: { 'Content-Type': 'application/json' } },
    )))
  }

  it('登录接口 401 不清会话，并把响应体原样交给调用方', async () => {
    localStorage.setItem('jwt_token', 'token-1')
    localStorage.setItem('user_info', '{"username":"admin"}')
    const loginError = { error: 'invalid credentials', code: 'invalid_credentials' }
    stub401(loginError)

    const error = await api.post('/api/login', { username: 'admin', password: 'bad' })
      .catch((e: unknown) => e)

    expect(error).toBeInstanceOf(ApiError)
    // 契约 rest §1/§2.1: 登录错误体原样透传给调用方（error 消息 + code 机器码）
    expect((error as ApiError).body).toEqual(loginError)
    expect(localStorage.getItem('jwt_token')).toBe('token-1')
    expect(localStorage.getItem('user_info')).toBe('{"username":"admin"}')
  })

  it('其他接口 401 且本地无 refresh_token：按 invalid 清会话（跳转决策由 redirectToLogin 用例覆盖）', async () => {
    // 停在登录页：避免触发 jsdom 未实现的页面跳转
    window.history.replaceState({}, '', '/login')
    localStorage.setItem('jwt_token', 'token-1')
    localStorage.setItem('user_info', '{"username":"admin"}')
    stub401()

    await expect(api.get('/api/user/me')).rejects.toBeInstanceOf(ApiError)

    expect(localStorage.getItem('jwt_token')).toBeNull()
    expect(localStorage.getItem('user_info')).toBeNull()
  })

  it('redirectToLogin：非登录页跳转，登录页 no-op（整页刷新循环的断点）', () => {
    const navigate = vi.fn()

    redirectToLogin('/', navigate)
    expect(navigate).toHaveBeenCalledWith('/login')

    navigate.mockClear()
    redirectToLogin('/login', navigate)
    expect(navigate).not.toHaveBeenCalled()

    expect(isOnLoginPage('/login')).toBe(true)
    expect(isOnLoginPage('/monitor')).toBe(false)
  })
})

// 请求超时（#572）：全站 REST 原先没有超时，网络层挂住时 `fetch` 永不 settle，
// 任何「await 之后在 finally 复位」的 UI 都永久停在 pending。
describe('api client 请求超时', () => {
  beforeEach(() => {
    vi.useFakeTimers()
  })
  afterEach(() => {
    vi.useRealTimers()
    vi.unstubAllGlobals()
    localStorage.clear()
    window.history.replaceState({}, '', '/')
  })

  /** 永不 settle，但响应 abort 信号（模拟网络层黑洞：连接在、永远不回包）。 */
  function stubHangingFetch(): ReturnType<typeof vi.fn> {
    const fake = vi.fn((_url: string, opts?: RequestInit) => new Promise<Response>((_resolve, reject) => {
      opts?.signal?.addEventListener('abort', () => {
        const err = new Error('aborted')
        err.name = 'AbortError'
        reject(err)
      })
    }))
    vi.stubGlobal('fetch', fake)
    return fake
  }

  it('请求挂住时在默认超时后抛 ApiTimeoutError（不是 ApiError）', async () => {
    stubHangingFetch()
    const pending = api.get('/api/td/orders').catch((e: unknown) => e)

    await vi.advanceTimersByTimeAsync(API_TIMEOUT_MS)
    const error = await pending

    expect(error).toBeInstanceOf(ApiTimeoutError)
    // 关键：**不是** ApiError——否则调用方会按 HTTP 状态码分支，那是编造的状态
    expect(error).not.toBeInstanceOf(ApiError)
  })

  it('超时错误的 status 是 undefined（#557 的「结果不明」判据必须继续成立）', async () => {
    stubHangingFetch()
    const pending = api.post('/api/td/orders/1/cancel', { account_id: 'a' }).catch((e: unknown) => e)

    await vi.advanceTimersByTimeAsync(API_TIMEOUT_MS)
    const error = await pending

    // 契约 webui-ws §5 第 19 条 / orderReprice.isFrameNotWrittenStatus：
    // 「账上原封不动」只能由预检拒绝断言。超时**不得**落入那张白名单——
    // 给超时编一个 HTTP 状态码（如 408）会让它被误判成「确定未写帧」→ 允许 UI 断言
    // 原委托还挂着 → 双敞口。因此 status 必须缺失。
    expect(tdAccountErrorStatusOf(error)).toBeUndefined()
    expect(tdAccountErrorCodeOf(error)).toBeUndefined()
  })

  it('超时不触发 401 的清会话/跳转逻辑（超时不是鉴权失败）', async () => {
    window.history.replaceState({}, '', '/')
    localStorage.setItem('jwt_token', 'token-1')
    localStorage.setItem('user_info', '{"username":"admin"}')
    stubHangingFetch()

    const pending = api.get('/api/td/orders').catch((e: unknown) => e)
    await vi.advanceTimersByTimeAsync(API_TIMEOUT_MS)
    await pending

    expect(localStorage.getItem('jwt_token')).toBe('token-1')
    expect(localStorage.getItem('user_info')).toBe('{"username":"admin"}')
  })

  it('超时后 AbortController 已 abort（底层请求被真正取消，不是放任它继续跑）', async () => {
    const fetchMock = stubHangingFetch()
    const pending = api.get('/api/td/orders').catch((e: unknown) => e)

    await vi.advanceTimersByTimeAsync(API_TIMEOUT_MS)
    await pending

    const opts = fetchMock.mock.calls[0]?.[1] as RequestInit | undefined
    expect(opts?.signal).toBeDefined()
    expect((opts?.signal as AbortSignal).aborted).toBe(true)
  })

  it('正常响应不受超时影响', async () => {
    vi.stubGlobal('fetch', vi.fn(async () => new Response(
      JSON.stringify({ ok: true }),
      { status: 200, headers: { 'Content-Type': 'application/json' } },
    )))

    await expect(api.get('/api/td/orders')).resolves.toEqual({ ok: true })
  })

  it('调用点可覆盖超时（长查询如日志 tail 需要更久）', async () => {
    stubHangingFetch()
    const pending = api.get('/api/logs/tail', { timeoutMs: 60_000 }).catch((e: unknown) => e)

    // 默认超时点已过，但因为覆盖成 60s，此时仍不应超时
    await vi.advanceTimersByTimeAsync(API_TIMEOUT_MS + 1_000)
    let settled = false
    void pending.then(() => { settled = true })
    await Promise.resolve()
    expect(settled).toBe(false)

    await vi.advanceTimersByTimeAsync(60_000)
    expect(await pending).toBeInstanceOf(ApiTimeoutError)
  })

  it('响应体读取挂住时同样超时（不能只包 fetch resolve）', async () => {
    // 200 但 body 永不结束：服务端卡在写一半 / 代理缓冲异常。
    // 只把定时器包在 `fetch` 上的实现会在这里永久 pending —— 那正是本票要消灭的形态。
    // 真实 fetch 的 body reader 会在 signal abort 时以 AbortError 结束；
    // 桩必须复现这一点，否则测的就不是实现而是桩的行为。
    vi.stubGlobal('fetch', vi.fn(async (_url: string, opts?: RequestInit) => ({
      status: 200,
      ok: true,
      json: () => new Promise((_resolve, reject) => {
        opts?.signal?.addEventListener('abort', () => {
          reject(Object.assign(new Error('aborted'), { name: 'AbortError' }))
        })
      }),
    } as unknown as Response)))

    const pending = api.get('/api/td/orders').catch((e: unknown) => e)
    await vi.advanceTimersByTimeAsync(API_TIMEOUT_MS)

    expect(await pending).toBeInstanceOf(ApiTimeoutError)
  })

  it('调用方主动 abort 时不被谎报成超时', async () => {
    const controller = new AbortController()
    const fetchMock = vi.fn((_url: string, opts?: RequestInit) =>
      new Promise<Response>((_resolve, reject) => {
        opts?.signal?.addEventListener('abort', () => {
          const err = new Error('aborted')
          err.name = 'AbortError'
          reject(err)
        })
      }))
    vi.stubGlobal('fetch', fetchMock)

    const pending = api.get('/api/td/orders', { signal: controller.signal }).catch((e: unknown) => e)
    controller.abort()
    await vi.advanceTimersByTimeAsync(1)
    const error = await pending

    // 是调用方取消的，不是超时——抛 ApiTimeoutError 会对操作者谎报
    expect(error).not.toBeInstanceOf(ApiTimeoutError)
    expect((error as Error).name).toBe('AbortError')
  })

  it('进入时 signal 已 abort：同样不谎报成超时', async () => {
    const controller = new AbortController()
    controller.abort()
    vi.stubGlobal('fetch', vi.fn(() => Promise.reject(Object.assign(new Error('aborted'), { name: 'AbortError' }))))

    const error = await api.get('/api/td/orders', { signal: controller.signal }).catch((e: unknown) => e)
    expect(error).not.toBeInstanceOf(ApiTimeoutError)
  })

  it('服务端明确拒绝时仍是 ApiError（超时机制不改既有错误形状）', async () => {
    vi.stubGlobal('fetch', vi.fn(async () => new Response(
      JSON.stringify({ error: 'account offline', code: 'account_offline' }),
      { status: 409, headers: { 'Content-Type': 'application/json' } },
    )))

    const error = await api.post('/api/td/orders', {}).catch((e: unknown) => e)
    expect(error).toBeInstanceOf(ApiError)
    expect((error as ApiError).status).toBe(409)
  })
})

// 文本请求（#739）：结算单端点命中回 `text/plain` 原文，不能走无条件的 `resp.json()`。
// requestText 必须与 JSON 路径共用认证 / 超时 / 401 处理，只是响应体不解析（#739 审阅补测）。
describe('api client requestText（#739 文本响应）', () => {
  beforeEach(() => {
    vi.useFakeTimers()
  })
  afterEach(() => {
    vi.useRealTimers()
    vi.unstubAllGlobals()
    localStorage.clear()
    window.history.replaceState({}, '', '/')
  })

  it('成功：返回原文 + Content-Type，逐字保留、不做 JSON 解析', async () => {
    // body 不是 JSON（含换行/中文）：若实现误走 resp.json() 会直接失败或改写内容
    const body = '交易结算单\n账户：acc_a\n\n  期初权益：1,000,000.00\n'
    const contentType = 'text/plain; charset=utf-8'
    vi.stubGlobal('fetch', vi.fn(async () => new Response(body, {
      status: 200,
      headers: { 'Content-Type': contentType },
    })))

    const result = await requestText('/api/td/settlement_statements?account_id=acc_a')

    expect(result).toEqual({ body, contentType })
    expect(typeof result.body).toBe('string')
  })

  it('401 走既有会话失效路径（清 token/user_info）并抛 ApiError', async () => {
    // 停在登录页：避免触发 jsdom 未实现的页面跳转（与上方 401 用例同一口径）
    window.history.replaceState({}, '', '/login')
    localStorage.setItem('jwt_token', 'token-1')
    localStorage.setItem('user_info', '{"username":"admin"}')
    vi.stubGlobal('fetch', vi.fn(async () => new Response(
      JSON.stringify({ error: 'unauthorized' }),
      { status: 401, headers: { 'Content-Type': 'application/json' } },
    )))

    const error = await requestText('/api/td/settlement_statements?account_id=acc_a')
      .catch((e: unknown) => e)

    expect(error).toBeInstanceOf(ApiError)
    expect((error as ApiError).status).toBe(401)
    expect(localStorage.getItem('jwt_token')).toBeNull()
    expect(localStorage.getItem('user_info')).toBeNull()
  })

  it('响应体读取挂住时同样超时（超时定时器罩住文本解析，不只是 fetch resolve）', async () => {
    vi.stubGlobal('fetch', vi.fn(async (_url: string, opts?: RequestInit) => ({
      status: 200,
      ok: true,
      headers: new Headers({ 'Content-Type': 'text/plain; charset=utf-8' }),
      text: () => new Promise((_resolve, reject) => {
        opts?.signal?.addEventListener('abort', () => {
          reject(Object.assign(new Error('aborted'), { name: 'AbortError' }))
        })
      }),
    } as unknown as Response)))

    const pending = requestText('/api/td/settlement_statements?account_id=acc_a')
      .catch((e: unknown) => e)
    await vi.advanceTimersByTimeAsync(API_TIMEOUT_MS)

    expect(await pending).toBeInstanceOf(ApiTimeoutError)
  })
})

// 401 静默刷新与单次重试（#1182 / ADR 0094 / 契约 rest §1/§2.1/§4）：
// 除登录 / 刷新 / 登出三端点外，REST 401 先单飞刷新一次，再用新访问令牌重试原请求一次；
// 只有刷新失败（invalid）或重试仍 401 才清会话；刷新 transient 不清会话。
describe('api client 401 刷新与重试（#1182）', () => {
  afterEach(() => {
    clearAuthStorage()
    vi.unstubAllGlobals()
    localStorage.clear()
    window.history.replaceState({}, '', '/')
  })

  type FetchCall = { url: string; init?: RequestInit }

  function headerOf(init: RequestInit | undefined, name: string): string | null {
    return new Headers(init?.headers).get(name)
  }

  function jsonResp(status: number, body: unknown): Response {
    return new Response(JSON.stringify(body), {
      status,
      headers: { 'Content-Type': 'application/json' },
    })
  }

  it('401 → 刷新成功 → 用新访问令牌重试原请求（保留 method/body）成功', async () => {
    localStorage.setItem('jwt_token', 'token-old')
    localStorage.setItem('refresh_token', 'rt-old')
    const calls: FetchCall[] = []
    let orderCalls = 0
    vi.stubGlobal('fetch', vi.fn(async (url: string, init?: RequestInit) => {
      calls.push({ url, init })
      if (url === '/api/auth/refresh') {
        return jsonResp(200, { token: 'token-new', expires_in: 3600, refresh_token: 'rt-new' })
      }
      if (url === '/api/td/orders') {
        orderCalls += 1
        if (orderCalls === 1) return jsonResp(401, { error: 'invalid_token', detail: 'first' })
        return jsonResp(200, { order_id: 'o-1' })
      }
      throw new Error(`unexpected url ${url}`)
    }))

    await expect(api.post('/api/td/orders', { account_id: 'a' })).resolves.toEqual({ order_id: 'o-1' })

    expect(calls).toHaveLength(3)
    expect(calls[0].url).toBe('/api/td/orders')
    expect(calls[0].init?.method).toBe('POST')
    expect(calls[0].init?.body).toBe('{"account_id":"a"}')
    expect(headerOf(calls[0].init, 'authorization')).toBe('Bearer token-old')

    expect(calls[1].url).toBe('/api/auth/refresh')
    expect(calls[1].init?.method).toBe('POST')
    expect(headerOf(calls[1].init, 'content-type')).toContain('application/json')
    expect(headerOf(calls[1].init, 'authorization')).toBeNull()
    expect(JSON.parse(String(calls[1].init?.body))).toEqual({ refresh_token: 'rt-old' })

    expect(calls[2].url).toBe('/api/td/orders')
    expect(calls[2].init?.method).toBe('POST')
    expect(calls[2].init?.body).toBe('{"account_id":"a"}')
    expect(headerOf(calls[2].init, 'authorization')).toBe('Bearer token-new')

    expect(localStorage.getItem('jwt_token')).toBe('token-new')
    expect(localStorage.getItem('refresh_token')).toBe('rt-new')
  })

  it('刷新 401（invalid_refresh_token）→ 清 4 键、抛原请求 401（保留原 body）、不重试原请求', async () => {
    window.history.replaceState({}, '', '/login')
    localStorage.setItem('jwt_token', 'token-old')
    localStorage.setItem('refresh_token', 'rt-old')
    localStorage.setItem('user_info', '{"username":"admin"}')
    localStorage.setItem('must_change_password', '1')
    const calls: FetchCall[] = []
    vi.stubGlobal('fetch', vi.fn(async (url: string, init?: RequestInit) => {
      calls.push({ url, init })
      if (url === '/api/auth/refresh') {
        return jsonResp(401, { error: 'invalid refresh token', code: 'invalid_refresh_token' })
      }
      return jsonResp(401, { error: 'invalid_token', detail: 'first' })
    }))

    const error = await api.get('/api/td/orders').catch((e: unknown) => e)

    expect(error).toBeInstanceOf(ApiError)
    expect((error as ApiError).status).toBe(401)
    expect((error as ApiError).body).toEqual({ error: 'invalid_token', detail: 'first' })
    expect(calls.map(call => call.url)).toEqual(['/api/td/orders', '/api/auth/refresh'])
    expect(JSON.parse(String(calls[1].init?.body))).toEqual({ refresh_token: 'rt-old' })
    expect(localStorage.getItem('jwt_token')).toBeNull()
    expect(localStorage.getItem('refresh_token')).toBeNull()
    expect(localStorage.getItem('user_info')).toBeNull()
    expect(localStorage.getItem('must_change_password')).toBeNull()
  })

  it('刷新成功但重试仍 401 → 清会话并抛重试的 401；不第三次请求/不二次刷新', async () => {
    window.history.replaceState({}, '', '/login')
    localStorage.setItem('jwt_token', 'token-old')
    localStorage.setItem('refresh_token', 'rt-old')
    localStorage.setItem('user_info', '{"username":"admin"}')
    localStorage.setItem('must_change_password', '1')
    const calls: FetchCall[] = []
    let orderCalls = 0
    vi.stubGlobal('fetch', vi.fn(async (url: string, init?: RequestInit) => {
      calls.push({ url, init })
      if (url === '/api/auth/refresh') {
        return jsonResp(200, { token: 'token-new', expires_in: 3600, refresh_token: 'rt-new' })
      }
      orderCalls += 1
      return jsonResp(401, { error: orderCalls === 1 ? 'first-401' : 'retry-401' })
    }))

    const error = await api.get('/api/td/orders').catch((e: unknown) => e)

    expect(error).toBeInstanceOf(ApiError)
    expect((error as ApiError).status).toBe(401)
    expect((error as ApiError).body).toEqual({ error: 'retry-401' })
    expect(calls.map(call => call.url)).toEqual([
      '/api/td/orders',
      '/api/auth/refresh',
      '/api/td/orders',
    ])
    expect(headerOf(calls[2].init, 'authorization')).toBe('Bearer token-new')
    expect(orderCalls).toBe(2)
    expect(localStorage.getItem('jwt_token')).toBeNull()
    expect(localStorage.getItem('refresh_token')).toBeNull()
    expect(localStorage.getItem('user_info')).toBeNull()
    expect(localStorage.getItem('must_change_password')).toBeNull()
  })

  it('刷新成功但重试返回 500 → 原样抛 500、不清会话、不再刷新/重试', async () => {
    localStorage.setItem('jwt_token', 'token-old')
    localStorage.setItem('refresh_token', 'rt-old')
    localStorage.setItem('user_info', '{"username":"admin"}')
    const calls: FetchCall[] = []
    let orderCalls = 0
    vi.stubGlobal('fetch', vi.fn(async (url: string, init?: RequestInit) => {
      calls.push({ url, init })
      if (url === '/api/auth/refresh') {
        return jsonResp(200, { token: 'token-new', expires_in: 3600, refresh_token: 'rt-new' })
      }
      orderCalls += 1
      if (orderCalls === 1) return jsonResp(401, { error: 'invalid_token' })
      return jsonResp(500, { error: 'boom' })
    }))

    const error = await api.get('/api/td/orders').catch((e: unknown) => e)

    expect(error).toBeInstanceOf(ApiError)
    expect((error as ApiError).status).toBe(500)
    expect((error as ApiError).body).toEqual({ error: 'boom' })
    expect(calls.map(call => call.url)).toEqual([
      '/api/td/orders',
      '/api/auth/refresh',
      '/api/td/orders',
    ])
    expect(localStorage.getItem('jwt_token')).toBe('token-new')
    expect(localStorage.getItem('refresh_token')).toBe('rt-new')
    expect(localStorage.getItem('user_info')).toBe('{"username":"admin"}')
  })

  it('并发两个请求同时 401 → 只发一次刷新，两者各重试一次并成功', async () => {
    localStorage.setItem('jwt_token', 'token-old')
    localStorage.setItem('refresh_token', 'rt-old')
    const calls: FetchCall[] = []
    const attempts = new Map<string, number>()
    let resolveRefresh: (resp: Response) => void = () => {}
    const refreshGate = new Promise<Response>(resolve => { resolveRefresh = resolve })
    vi.stubGlobal('fetch', vi.fn(async (url: string, init?: RequestInit) => {
      calls.push({ url, init })
      if (url === '/api/auth/refresh') return await refreshGate
      const seen = (attempts.get(url) ?? 0) + 1
      attempts.set(url, seen)
      if (seen === 1) return jsonResp(401, { error: 'invalid_token' })
      return jsonResp(200, { list: url })
    }))

    const first = api.get('/api/td/orders')
    const second = api.get('/api/td/positions')
    await new Promise(resolve => setTimeout(resolve, 0))

    const refreshCalls = calls.filter(call => call.url === '/api/auth/refresh')
    expect(refreshCalls).toHaveLength(1)

    resolveRefresh(jsonResp(200, { token: 'token-new', expires_in: 3600, refresh_token: 'rt-new' }))
    await expect(Promise.all([first, second])).resolves.toEqual([
      { list: '/api/td/orders' },
      { list: '/api/td/positions' },
    ])

    expect(calls.filter(call => call.url === '/api/auth/refresh')).toHaveLength(1)
    expect(calls.filter(call => call.url === '/api/td/orders')).toHaveLength(2)
    expect(calls.filter(call => call.url === '/api/td/positions')).toHaveLength(2)
    const orderCalls = calls.filter(call => call.url === '/api/td/orders')
    const positionCalls = calls.filter(call => call.url === '/api/td/positions')
    expect(headerOf(orderCalls[0].init, 'authorization')).toBe('Bearer token-old')
    expect(headerOf(orderCalls[1].init, 'authorization')).toBe('Bearer token-new')
    expect(headerOf(positionCalls[0].init, 'authorization')).toBe('Bearer token-old')
    expect(headerOf(positionCalls[1].init, 'authorization')).toBe('Bearer token-new')
    expect(localStorage.getItem('jwt_token')).toBe('token-new')
    expect(localStorage.getItem('refresh_token')).toBe('rt-new')
  })

  it('刷新网络失败（fetch reject，transient）→ 不清会话，原请求抛首次 401，只刷新一次', async () => {
    window.history.replaceState({}, '', '/login')
    localStorage.setItem('jwt_token', 'token-old')
    localStorage.setItem('refresh_token', 'rt-old')
    localStorage.setItem('user_info', '{"username":"admin"}')
    localStorage.setItem('must_change_password', '1')
    const calls: FetchCall[] = []
    vi.stubGlobal('fetch', vi.fn(async (url: string, init?: RequestInit) => {
      calls.push({ url, init })
      if (url === '/api/auth/refresh') throw new TypeError('network down')
      return jsonResp(401, { error: 'invalid_token', detail: 'first' })
    }))

    const error = await api.get('/api/td/orders').catch((e: unknown) => e)

    expect(error).toBeInstanceOf(ApiError)
    expect((error as ApiError).status).toBe(401)
    expect((error as ApiError).body).toEqual({ error: 'invalid_token', detail: 'first' })
    expect(calls.map(call => call.url)).toEqual(['/api/td/orders', '/api/auth/refresh'])
    expect(localStorage.getItem('jwt_token')).toBe('token-old')
    expect(localStorage.getItem('refresh_token')).toBe('rt-old')
    expect(localStorage.getItem('user_info')).toBe('{"username":"admin"}')
    expect(localStorage.getItem('must_change_password')).toBe('1')
  })

  it('刷新 500（transient）→ 不清会话，原请求抛首次 401，只刷新一次', async () => {
    window.history.replaceState({}, '', '/login')
    localStorage.setItem('jwt_token', 'token-old')
    localStorage.setItem('refresh_token', 'rt-old')
    localStorage.setItem('user_info', '{"username":"admin"}')
    const calls: FetchCall[] = []
    vi.stubGlobal('fetch', vi.fn(async (url: string, init?: RequestInit) => {
      calls.push({ url, init })
      if (url === '/api/auth/refresh') return jsonResp(500, { error: 'internal' })
      return jsonResp(401, { error: 'invalid_token', detail: 'first' })
    }))

    const error = await api.get('/api/td/orders').catch((e: unknown) => e)

    expect(error).toBeInstanceOf(ApiError)
    expect((error as ApiError).status).toBe(401)
    expect((error as ApiError).body).toEqual({ error: 'invalid_token', detail: 'first' })
    expect(calls.map(call => call.url)).toEqual(['/api/td/orders', '/api/auth/refresh'])
    expect(localStorage.getItem('jwt_token')).toBe('token-old')
    expect(localStorage.getItem('refresh_token')).toBe('rt-old')
    expect(localStorage.getItem('user_info')).toBe('{"username":"admin"}')
  })

  it('/api/auth/refresh 自身 401 不递归刷新（fetch 只 1 次）', async () => {
    window.history.replaceState({}, '', '/login')
    localStorage.setItem('jwt_token', 'token-old')
    localStorage.setItem('refresh_token', 'rt-old')
    localStorage.setItem('user_info', '{"username":"admin"}')
    const fetchMock = vi.fn(async () => jsonResp(401, {
      error: 'invalid refresh token',
      code: 'invalid_refresh_token',
    }))
    vi.stubGlobal('fetch', fetchMock)

    const error = await api.post('/api/auth/refresh', { refresh_token: 'rt-old' })
      .catch((e: unknown) => e)

    expect(error).toBeInstanceOf(ApiError)
    expect((error as ApiError).status).toBe(401)
    expect((error as ApiError).body).toEqual({
      error: 'invalid refresh token',
      code: 'invalid_refresh_token',
    })
    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(localStorage.getItem('jwt_token')).toBe('token-old')
    expect(localStorage.getItem('refresh_token')).toBe('rt-old')
    expect(localStorage.getItem('user_info')).toBe('{"username":"admin"}')
  })

  it('/api/auth/logout 自身 401 不递归刷新（fetch 只 1 次）', async () => {
    window.history.replaceState({}, '', '/login')
    localStorage.setItem('jwt_token', 'token-old')
    localStorage.setItem('refresh_token', 'rt-old')
    localStorage.setItem('user_info', '{"username":"admin"}')
    const fetchMock = vi.fn(async () => jsonResp(401, {
      error: 'invalid refresh token',
      code: 'invalid_refresh_token',
    }))
    vi.stubGlobal('fetch', fetchMock)

    const error = await api.post('/api/auth/logout', { refresh_token: 'rt-old' })
      .catch((e: unknown) => e)

    expect(error).toBeInstanceOf(ApiError)
    expect((error as ApiError).status).toBe(401)
    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(localStorage.getItem('jwt_token')).toBe('token-old')
    expect(localStorage.getItem('refresh_token')).toBe('rt-old')
    expect(localStorage.getItem('user_info')).toBe('{"username":"admin"}')
  })

  it('authApi.logout：POST /api/auth/logout，请求体只含 refresh_token', async () => {
    const fetchMock = vi.fn(async (_url: string, _init?: RequestInit) => jsonResp(200, { ok: true }))
    vi.stubGlobal('fetch', fetchMock)

    await expect(authApi.logout('rt-1')).resolves.toEqual({ ok: true })

    expect(fetchMock).toHaveBeenCalledTimes(1)
    const call = fetchMock.mock.calls[0]!
    expect(call[0]).toBe('/api/auth/logout')
    expect(call[1]?.method).toBe('POST')
    expect(JSON.parse(String(call[1]?.body))).toEqual({ refresh_token: 'rt-1' })
  })

  it('requestText 401 同样走刷新并重试成功（与 JSON 同源）', async () => {
    localStorage.setItem('jwt_token', 'token-old')
    localStorage.setItem('refresh_token', 'rt-old')
    const calls: FetchCall[] = []
    let textCalls = 0
    vi.stubGlobal('fetch', vi.fn(async (url: string, init?: RequestInit) => {
      calls.push({ url, init })
      if (url === '/api/auth/refresh') {
        return jsonResp(200, { token: 'token-new', expires_in: 3600, refresh_token: 'rt-new' })
      }
      textCalls += 1
      if (textCalls === 1) return jsonResp(401, { error: 'invalid_token' })
      return new Response('结算单正文', {
        status: 200,
        headers: { 'Content-Type': 'text/plain; charset=utf-8' },
      })
    }))

    const result = await requestText('/api/td/settlement_statements?account_id=acc_a')

    expect(result).toEqual({ body: '结算单正文', contentType: 'text/plain; charset=utf-8' })
    expect(calls.map(call => call.url)).toEqual([
      '/api/td/settlement_statements?account_id=acc_a',
      '/api/auth/refresh',
      '/api/td/settlement_statements?account_id=acc_a',
    ])
    expect(headerOf(calls[2].init, 'authorization')).toBe('Bearer token-new')
    expect(localStorage.getItem('jwt_token')).toBe('token-new')
    expect(localStorage.getItem('refresh_token')).toBe('rt-new')
  })
})
