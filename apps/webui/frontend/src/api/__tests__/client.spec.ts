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
import { tdAccountErrorCodeOf, tdAccountErrorStatusOf } from '@/composables/tdAccountErrors'

// 401 处理的三条回归线（issue #118）：
// 1) 登录接口的 401 是凭据错误：不清会话、不跳转，且响应体原样交给表单（否则只会显示 unauthorized）；
// 2) 其他接口 401 清会话；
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

  it('其他接口 401 清会话（跳转决策由 redirectToLogin 用例覆盖）', async () => {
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
