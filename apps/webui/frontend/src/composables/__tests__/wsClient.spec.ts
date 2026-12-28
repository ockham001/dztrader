import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { setActivePinia, createPinia } from 'pinia'

// wsClient 是模块级单例：状态（ws / 重连次数 / seq）跨用例残留，故每例 resetModules
// 后重新 import。fake timers 覆盖心跳与重连退避，测试不依赖真实时钟。

class FakeWebSocket {
  static instances: FakeWebSocket[] = []
  static OPEN = 1
  static CONNECTING = 0
  readyState = FakeWebSocket.CONNECTING
  url: string
  sent: string[] = []
  closed = false
  onopen: (() => void) | null = null
  onmessage: ((e: { data: string | Blob }) => void) | null = null
  onerror: (() => void) | null = null
  onclose: (() => void) | null = null
  constructor(url: string) {
    this.url = url
    FakeWebSocket.instances.push(this)
  }
  send(data: string): void {
    this.sent.push(data)
  }
  close(): void {
    if (this.closed) return
    this.closed = true
    this.readyState = 3
    this.onclose?.()
  }
  /** 模拟服务端/网络侧断开：不经过 manualClose 路径 */
  serverClose(): void {
    if (this.closed) return
    this.closed = true
    this.readyState = 3
    this.onclose?.()
  }
  simulateOpen(): void {
    this.readyState = FakeWebSocket.OPEN
    this.onopen?.()
  }
  simulateError(): void {
    this.onerror?.()
  }
}

vi.stubGlobal('WebSocket', FakeWebSocket as unknown as typeof WebSocket)

function jsonResponse(status: number, body: unknown): Response {
  return new Response(JSON.stringify(body), {
    status,
    headers: { 'Content-Type': 'application/json' },
  })
}

async function flushMicrotasks(rounds = 32): Promise<void> {
  for (let i = 0; i < rounds; i += 1) await Promise.resolve()
}

function setVisibilityState(state: 'visible' | 'hidden'): void {
  Object.defineProperty(document, 'visibilityState', {
    configurable: true,
    get: () => state,
  })
}

function restoreVisibilityState(): void {
  Reflect.deleteProperty(document, 'visibilityState')
}

describe('wsClient 连接生命周期与消息协议', () => {
  let loadedClient: { disconnect: () => void } | null = null
  // resetModules 后动态载入与 wsClient 同一模块图（否则 auth store 订阅的是旧
  // authRefresh 实例，刷新写回 / expireSession 不会同步到判断用的 store 实例）
  let useAuthStore!: (typeof import('@/stores/auth'))['useAuthStore']
  let useMarketSourcesStore!: (typeof import('@/stores/marketSources'))['useMarketSourcesStore']

  beforeEach(async () => {
    vi.resetModules()
    vi.useFakeTimers()
    setActivePinia(createPinia())
    // afterEach 的 unstubAllGlobals 会移除顶层 stub，须在每例前置以恢复 FakeWebSocket
    vi.stubGlobal('WebSocket', FakeWebSocket as unknown as typeof WebSocket)
    FakeWebSocket.instances = []
    localStorage.setItem('jwt_token', 'test-token')
    setVisibilityState('visible')
    // 退避默认固定基准（random=0 → 无抖动增量），精确延迟用例可复现
    vi.spyOn(Math, 'random').mockReturnValue(0)
    const marketSourcesModule = await import('@/stores/marketSources')
    useMarketSourcesStore = marketSourcesModule.useMarketSourcesStore
    const authModule = await import('@/stores/auth')
    useAuthStore = authModule.useAuthStore
    // onopen 的副作用（REST 补拉列表 / 刷新当前用户）不应触网
    vi.spyOn(useMarketSourcesStore(), 'loadSources').mockResolvedValue()
    vi.spyOn(useAuthStore(), 'refreshCurrentUser').mockResolvedValue()
  })

  afterEach(() => {
    // 解绑本模块注册的 document/window 探活监听（模块单例跨 resetModules 仍持有监听）
    loadedClient?.disconnect()
    loadedClient = null
    vi.restoreAllMocks()
    vi.useRealTimers()
    vi.unstubAllGlobals()
    localStorage.clear()
    window.history.replaceState({}, '', '/')
    restoreVisibilityState()
  })

  async function loadClient() {
    const mod = await import('@/composables/wsClient')
    loadedClient = mod
    return mod
  }

  function textMessage(ws: FakeWebSocket, message: unknown): void {
    ws.onmessage?.({ data: JSON.stringify(message) })
  }

  function authFailed(ws: FakeWebSocket): void {
    textMessage(ws, { type: 'error', payload: { message: 'auth failed' } })
  }

  const recoveryEvents: Array<{ name: string; dispatch: () => void }> = [
    {
      name: 'visibilitychange(visible)',
      dispatch: () => document.dispatchEvent(new Event('visibilitychange')),
    },
    { name: 'focus', dispatch: () => window.dispatchEvent(new Event('focus')) },
    { name: 'online', dispatch: () => window.dispatchEvent(new Event('online')) },
  ]

  it('connect 建立连接并在 onopen 后置 connected；URL 携带 JWT', async () => {
    const { useWebSocket } = await loadClient()
    const client = useWebSocket()
    expect(client.connectionState.value).toBe('disconnected')

    client.connect()
    const ws = FakeWebSocket.instances[0]!
    expect(client.connectionState.value).toBe('connecting')
    expect(ws.url).toContain('/ws?token=test-token')

    ws.simulateOpen()
    expect(client.connectionState.value).toBe('connected')
    expect(client.lastError.value).toBeNull()
    await vi.advanceTimersByTimeAsync(0)
    expect(useMarketSourcesStore().loadSources).toHaveBeenCalledTimes(1)
    expect(useAuthStore().refreshCurrentUser).toHaveBeenCalledTimes(1)
  })

  it('无 token 直接 failed 并记录错误，不创建连接', async () => {
    localStorage.removeItem('jwt_token')
    const { connect, useWebSocket } = await loadClient()
    connect()
    expect(useWebSocket().connectionState.value).toBe('failed')
    expect(useWebSocket().lastError.value).toBe('No JWT token')
    expect(FakeWebSocket.instances).toHaveLength(0)
  })

  it('onerror 记录 lastError，连接保持', async () => {
    const { connect, useWebSocket } = await loadClient()
    connect()
    FakeWebSocket.instances[0]!.simulateError()
    expect(useWebSocket().lastError.value).toBe('WebSocket error')
  })

  it('auth failed 先走共享刷新：成功后用新访问令牌立即重连，不登出、不跳登录', async () => {
    localStorage.setItem('refresh_token', 'refresh-1')
    localStorage.setItem('user_info', '{"username":"admin"}')
    const store = useAuthStore()
    store.restoreUser()
    const logoutSpy = vi.spyOn(store, 'logout')
    const calls: Array<{ url: string; init?: RequestInit }> = []
    const fetchMock = vi.fn(async (url: string, init?: RequestInit) => {
      calls.push({ url, init })
      if (url === '/api/auth/refresh') {
        return jsonResponse(200, {
          token: 'new-token',
          expires_in: 3600,
          refresh_token: 'refresh-2',
        })
      }
      if (url === '/api/auth/logout') return jsonResponse(200, { ok: true })
      throw new Error(`unexpected fetch ${url}`)
    })
    vi.stubGlobal('fetch', fetchMock)

    const { connect, useWebSocket } = await loadClient()
    connect()
    const first = FakeWebSocket.instances[0]!
    first.simulateOpen()
    authFailed(first)
    await flushMicrotasks()

    expect(calls.map(c => c.url)).toEqual(['/api/auth/refresh'])
    expect(calls[0]!.init?.method).toBe('POST')
    expect(JSON.parse(String(calls[0]!.init?.body))).toEqual({ refresh_token: 'refresh-1' })
    expect(new Headers(calls[0]!.init?.headers).get('authorization')).toBeNull()

    expect(localStorage.getItem('jwt_token')).toBe('new-token')
    expect(localStorage.getItem('refresh_token')).toBe('refresh-2')
    expect(store.token).toBe('new-token')
    expect(store.user).not.toBeNull()

    expect(first.closed).toBe(true)
    expect(FakeWebSocket.instances).toHaveLength(2)
    const reconnected = FakeWebSocket.instances[1]!
    expect(reconnected.url).toContain('/ws?token=new-token')
    expect(reconnected.url).not.toContain('test-token')
    expect(useWebSocket().connectionState.value).toBe('connecting')
    expect(useWebSocket().lastError.value).toBe('auth failed')
    expect(logoutSpy).not.toHaveBeenCalled()
    expect(window.location.pathname).toBe('/')

    reconnected.simulateOpen()
    expect(useWebSocket().connectionState.value).toBe('connected')
    expect(useWebSocket().lastError.value).toBeNull()
  })

  it('auth failed 刷新 invalid（refresh 401）：清会话并 disconnected，不重连、不 logout、不发 /api/auth/logout', async () => {
    // 停在登录页：避免触发 jsdom 未实现的页面跳转（跳转本身由共享模块用例覆盖）
    window.history.replaceState({}, '', '/login')
    localStorage.setItem('refresh_token', 'refresh-1')
    localStorage.setItem('user_info', '{"username":"admin"}')
    localStorage.setItem('must_change_password', '1')
    const store = useAuthStore()
    store.restoreUser()
    expect(store.token).toBe('test-token')
    expect(store.user).not.toBeNull()
    const logoutSpy = vi.spyOn(store, 'logout')
    const calls: Array<{ url: string; init?: RequestInit }> = []
    const fetchMock = vi.fn(async (url: string, init?: RequestInit) => {
      calls.push({ url, init })
      if (url === '/api/auth/refresh') {
        return jsonResponse(401, {
          error: 'invalid refresh token',
          code: 'invalid_refresh_token',
        })
      }
      if (url === '/api/auth/logout') return jsonResponse(200, { ok: true })
      throw new Error(`unexpected fetch ${url}`)
    })
    vi.stubGlobal('fetch', fetchMock)

    const { connect, useWebSocket } = await loadClient()
    connect()
    const ws = FakeWebSocket.instances[0]!
    ws.simulateOpen()
    authFailed(ws)
    await flushMicrotasks()

    expect(calls.map(c => c.url)).toEqual(['/api/auth/refresh'])
    expect(JSON.parse(String(calls[0]!.init?.body))).toEqual({ refresh_token: 'refresh-1' })
    expect(logoutSpy).not.toHaveBeenCalled()
    expect(localStorage.getItem('jwt_token')).toBeNull()
    expect(localStorage.getItem('refresh_token')).toBeNull()
    expect(localStorage.getItem('user_info')).toBeNull()
    expect(localStorage.getItem('must_change_password')).toBeNull()
    expect(store.token).toBeNull()
    expect(store.user).toBeNull()
    expect(useWebSocket().connectionState.value).toBe('disconnected')
    expect(useWebSocket().lastError.value).toBe('auth failed')

    await vi.advanceTimersByTimeAsync(120_000)
    expect(FakeWebSocket.instances).toHaveLength(1)
  })

  it('auth failed 且本地无 refresh_token：直接清会话，不发 fetch、不调用 logout', async () => {
    window.history.replaceState({}, '', '/login')
    localStorage.removeItem('refresh_token')
    localStorage.setItem('user_info', '{"username":"admin"}')
    const store = useAuthStore()
    store.restoreUser()
    const logoutSpy = vi.spyOn(store, 'logout')
    const fetchMock = vi.fn()
    vi.stubGlobal('fetch', fetchMock)

    const { connect, useWebSocket } = await loadClient()
    connect()
    const ws = FakeWebSocket.instances[0]!
    ws.simulateOpen()
    authFailed(ws)
    await flushMicrotasks()

    expect(fetchMock).not.toHaveBeenCalled()
    expect(logoutSpy).not.toHaveBeenCalled()
    expect(localStorage.getItem('jwt_token')).toBeNull()
    expect(localStorage.getItem('refresh_token')).toBeNull()
    expect(localStorage.getItem('user_info')).toBeNull()
    expect(store.token).toBeNull()
    expect(store.user).toBeNull()
    expect(useWebSocket().connectionState.value).toBe('disconnected')
    expect(useWebSocket().lastError.value).toBe('auth failed')

    await vi.advanceTimersByTimeAsync(120_000)
    expect(FakeWebSocket.instances).toHaveLength(1)
  })

  it('auth failed 刷新 transient（网络错误）：不清会话，按退避重连并耗尽 failed→30s 恢复', async () => {
    localStorage.setItem('refresh_token', 'refresh-1')
    localStorage.setItem('user_info', '{"username":"admin"}')
    localStorage.setItem('must_change_password', '1')
    const store = useAuthStore()
    store.restoreUser()
    const logoutSpy = vi.spyOn(store, 'logout')
    const fetchMock = vi.fn(async (_url: string) => {
      throw new TypeError('network down')
    })
    vi.stubGlobal('fetch', fetchMock)

    const { connect, useWebSocket } = await loadClient()
    connect()
    const first = FakeWebSocket.instances[0]!
    first.simulateOpen()
    authFailed(first)
    await flushMicrotasks()

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0]?.[0]).toBe('/api/auth/refresh')
    expect(logoutSpy).not.toHaveBeenCalled()
    expect(localStorage.getItem('jwt_token')).toBe('test-token')
    expect(localStorage.getItem('refresh_token')).toBe('refresh-1')
    expect(localStorage.getItem('user_info')).toBe('{"username":"admin"}')
    expect(localStorage.getItem('must_change_password')).toBe('1')
    expect(store.token).toBe('test-token')
    expect(store.user).not.toBeNull()
    expect(useWebSocket().connectionState.value).toBe('reconnecting')
    expect(FakeWebSocket.instances).toHaveLength(1)

    // 第一次退避：3s 后使用原访问令牌重连；会话仍不清
    await vi.advanceTimersByTimeAsync(2_999)
    expect(FakeWebSocket.instances).toHaveLength(1)
    await vi.advanceTimersByTimeAsync(1)
    expect(FakeWebSocket.instances).toHaveLength(2)
    let current = FakeWebSocket.instances[1]!
    expect(current.url).toContain('/ws?token=test-token')
    expect(localStorage.getItem('refresh_token')).toBe('refresh-1')
    expect(store.token).toBe('test-token')

    // 未 open 即再断线，继续退避至 5 次耗尽 → failed
    for (const delay of [6_000, 12_000, 24_000, 48_000]) {
      const countBefore = FakeWebSocket.instances.length
      current.serverClose()
      await vi.advanceTimersByTimeAsync(delay - 1)
      expect(FakeWebSocket.instances).toHaveLength(countBefore)
      await vi.advanceTimersByTimeAsync(1)
      expect(FakeWebSocket.instances).toHaveLength(countBefore + 1)
      current = FakeWebSocket.instances[countBefore]!
    }
    current.serverClose()
    expect(useWebSocket().connectionState.value).toBe('failed')
    expect(FakeWebSocket.instances).toHaveLength(6)
    expect(localStorage.getItem('refresh_token')).toBe('refresh-1')
    expect(store.token).toBe('test-token')
    expect(store.user).not.toBeNull()

    // 30s 后归零恢复，会话仍保持
    await vi.advanceTimersByTimeAsync(29_999)
    expect(FakeWebSocket.instances).toHaveLength(6)
    await vi.advanceTimersByTimeAsync(1)
    expect(FakeWebSocket.instances).toHaveLength(7)
    expect(useWebSocket().connectionState.value).toBe('connecting')
    expect(FakeWebSocket.instances[6]!.url).toContain('/ws?token=test-token')
    expect(localStorage.getItem('jwt_token')).toBe('test-token')
    expect(localStorage.getItem('refresh_token')).toBe('refresh-1')
    expect(localStorage.getItem('user_info')).toBe('{"username":"admin"}')
    expect(localStorage.getItem('must_change_password')).toBe('1')
    expect(store.token).toBe('test-token')
    expect(store.user).not.toBeNull()
    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(logoutSpy).not.toHaveBeenCalled()
  })

  it('auth failed 刷新 transient（5xx）：不清会话、不 logout，按退避重连', async () => {
    localStorage.setItem('refresh_token', 'refresh-1')
    localStorage.setItem('user_info', '{"username":"admin"}')
    const store = useAuthStore()
    store.restoreUser()
    const logoutSpy = vi.spyOn(store, 'logout')
    const fetchMock = vi.fn(async (url: string) => {
      if (url === '/api/auth/refresh') return jsonResponse(503, { error: 'service unavailable' })
      return jsonResponse(200, { ok: true })
    })
    vi.stubGlobal('fetch', fetchMock)

    const { connect, useWebSocket } = await loadClient()
    connect()
    const ws = FakeWebSocket.instances[0]!
    ws.simulateOpen()
    authFailed(ws)
    await flushMicrotasks()

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0]?.[0]).toBe('/api/auth/refresh')
    expect(logoutSpy).not.toHaveBeenCalled()
    expect(localStorage.getItem('jwt_token')).toBe('test-token')
    expect(localStorage.getItem('refresh_token')).toBe('refresh-1')
    expect(localStorage.getItem('user_info')).toBe('{"username":"admin"}')
    expect(store.token).toBe('test-token')
    expect(store.user).not.toBeNull()
    expect(useWebSocket().connectionState.value).toBe('reconnecting')

    await vi.advanceTimersByTimeAsync(3_000)
    expect(FakeWebSocket.instances).toHaveLength(2)
    expect(FakeWebSocket.instances[1]!.url).toContain('/ws?token=test-token')
    expect(localStorage.getItem('refresh_token')).toBe('refresh-1')
    expect(store.token).toBe('test-token')
  })

  it('刷新成功但重连后再次 auth failed：只刷新一次，清会话并 disconnected，不调 logout', async () => {
    window.history.replaceState({}, '', '/login')
    localStorage.setItem('refresh_token', 'refresh-1')
    localStorage.setItem('user_info', '{"username":"admin"}')
    const store = useAuthStore()
    store.restoreUser()
    const logoutSpy = vi.spyOn(store, 'logout')
    const calls: string[] = []
    const fetchMock = vi.fn(async (url: string) => {
      calls.push(url)
      if (url === '/api/auth/refresh') {
        return jsonResponse(200, {
          token: 'new-token',
          expires_in: 3600,
          refresh_token: 'refresh-2',
        })
      }
      if (url === '/api/auth/logout') return jsonResponse(200, { ok: true })
      throw new Error(`unexpected fetch ${url}`)
    })
    vi.stubGlobal('fetch', fetchMock)

    const { connect, useWebSocket } = await loadClient()
    connect()
    const first = FakeWebSocket.instances[0]!
    first.simulateOpen()
    authFailed(first)
    await flushMicrotasks()

    expect(calls).toEqual(['/api/auth/refresh'])
    expect(FakeWebSocket.instances).toHaveLength(2)
    const second = FakeWebSocket.instances[1]!
    expect(second.url).toContain('/ws?token=new-token')
    second.simulateOpen()
    expect(useWebSocket().connectionState.value).toBe('connected')

    authFailed(second)
    await flushMicrotasks()

    // 不再二次刷新；调用 expireSession 清会话并停连
    expect(calls).toEqual(['/api/auth/refresh'])
    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(logoutSpy).not.toHaveBeenCalled()
    expect(localStorage.getItem('jwt_token')).toBeNull()
    expect(localStorage.getItem('refresh_token')).toBeNull()
    expect(localStorage.getItem('user_info')).toBeNull()
    expect(store.token).toBeNull()
    expect(store.user).toBeNull()
    expect(useWebSocket().connectionState.value).toBe('disconnected')
    expect(useWebSocket().lastError.value).toBe('auth failed')

    await vi.advanceTimersByTimeAsync(60_000)
    expect(FakeWebSocket.instances).toHaveLength(2)
  })

  it('刷新成功重连后正常关闭再重连遇 auth failed：可再次刷新（标记随普通 onclose 复位）', async () => {
    localStorage.setItem('refresh_token', 'refresh-1')
    const store = useAuthStore()
    const logoutSpy = vi.spyOn(store, 'logout')
    let refreshCount = 0
    const fetchMock = vi.fn(async (url: string) => {
      if (url !== '/api/auth/refresh') return jsonResponse(200, { ok: true })
      refreshCount += 1
      return jsonResponse(200, {
        token: `token-${refreshCount}`,
        expires_in: 3600,
        refresh_token: `refresh-${refreshCount + 1}`,
      })
    })
    vi.stubGlobal('fetch', fetchMock)

    const { connect } = await loadClient()
    connect()
    const first = FakeWebSocket.instances[0]!
    first.simulateOpen()
    authFailed(first)
    await flushMicrotasks()
    expect(refreshCount).toBe(1)
    expect(FakeWebSocket.instances).toHaveLength(2)
    const second = FakeWebSocket.instances[1]!
    expect(second.url).toContain('/ws?token=token-1')
    second.simulateOpen()

    // 正常关闭（serverClose）复位「刚刷新重连」标记
    second.serverClose()
    await vi.advanceTimersByTimeAsync(3_000)
    expect(FakeWebSocket.instances).toHaveLength(3)
    const third = FakeWebSocket.instances[2]!
    expect(third.url).toContain('/ws?token=token-1')
    third.simulateOpen()

    // 新连接再次 auth failed：应重新走共享刷新，而不是直接清会话
    authFailed(third)
    await flushMicrotasks()
    expect(refreshCount).toBe(2)
    expect(localStorage.getItem('jwt_token')).toBe('token-2')
    expect(store.token).toBe('token-2')
    expect(FakeWebSocket.instances).toHaveLength(4)
    expect(FakeWebSocket.instances[3]!.url).toContain('/ws?token=token-2')
    expect(logoutSpy).not.toHaveBeenCalled()
  })

  it('普通关闭（serverClose）不清会话：退避/耗尽 failed/30s 恢复期间 4 键与 auth store 不变', async () => {
    localStorage.setItem('jwt_token', 'test-token')
    localStorage.setItem('refresh_token', 'refresh-1')
    localStorage.setItem('user_info', '{"username":"admin"}')
    localStorage.setItem('must_change_password', '1')
    const store = useAuthStore()
    store.restoreUser()
    expect(store.token).toBe('test-token')
    expect(store.user).not.toBeNull()
    const logoutSpy = vi.spyOn(store, 'logout')
    const fetchMock = vi.fn()
    vi.stubGlobal('fetch', fetchMock)

    const assertSessionIntact = (): void => {
      expect(localStorage.getItem('jwt_token')).toBe('test-token')
      expect(localStorage.getItem('refresh_token')).toBe('refresh-1')
      expect(localStorage.getItem('user_info')).toBe('{"username":"admin"}')
      expect(localStorage.getItem('must_change_password')).toBe('1')
      expect(store.token).toBe('test-token')
      expect(store.user).not.toBeNull()
    }

    const { connect, useWebSocket } = await loadClient()
    connect()
    const first = FakeWebSocket.instances[0]!
    first.simulateOpen()
    first.serverClose()
    expect(useWebSocket().connectionState.value).toBe('reconnecting')
    assertSessionIntact()

    const delays = [3_000, 6_000, 12_000, 24_000, 48_000]
    for (const delay of delays) {
      const countBefore = FakeWebSocket.instances.length
      await vi.advanceTimersByTimeAsync(delay - 1)
      expect(FakeWebSocket.instances).toHaveLength(countBefore)
      await vi.advanceTimersByTimeAsync(1)
      expect(FakeWebSocket.instances).toHaveLength(countBefore + 1)
      const latest = FakeWebSocket.instances[countBefore]!
      assertSessionIntact()
      latest.serverClose()
    }
    expect(useWebSocket().connectionState.value).toBe('failed')
    assertSessionIntact()

    await vi.advanceTimersByTimeAsync(30_000)
    expect(useWebSocket().connectionState.value).toBe('connecting')
    assertSessionIntact()
    expect(fetchMock).not.toHaveBeenCalled()
    expect(logoutSpy).not.toHaveBeenCalled()
    expect(window.location.pathname).toBe('/')
  })

  it('断线按 3s×2ⁿ 退避重连（3s → 6s）', async () => {
    const { connect, useWebSocket } = await loadClient()
    connect()
    FakeWebSocket.instances[0]!.serverClose()
    expect(useWebSocket().connectionState.value).toBe('reconnecting')
    expect(FakeWebSocket.instances).toHaveLength(1)

    await vi.advanceTimersByTimeAsync(2_999)
    expect(FakeWebSocket.instances).toHaveLength(1)  // 未到 3s 不重连
    await vi.advanceTimersByTimeAsync(1)
    expect(FakeWebSocket.instances).toHaveLength(2)

    // 第二次仍未 open 即断开 → 下一次延迟翻倍为 6s
    FakeWebSocket.instances[1]!.serverClose()
    await vi.advanceTimersByTimeAsync(5_999)
    expect(FakeWebSocket.instances).toHaveLength(2)
    await vi.advanceTimersByTimeAsync(1)
    expect(FakeWebSocket.instances).toHaveLength(3)
  })

  it('退避抖动：随机值影响延迟（0.5→3750ms，0.25→6750ms）', async () => {
    vi.mocked(Math.random).mockReturnValue(0.5)
    const { connect } = await loadClient()
    connect()
    FakeWebSocket.instances[0]!.serverClose()
    // floor(3000 * (1 + 0.5 * 0.5)) = 3750
    await vi.advanceTimersByTimeAsync(3_749)
    expect(FakeWebSocket.instances).toHaveLength(1)
    await vi.advanceTimersByTimeAsync(1)
    expect(FakeWebSocket.instances).toHaveLength(2)

    // 未 open 再断线 → 基准 6000；floor(6000 * (1 + 0.25 * 0.5)) = 6750
    vi.mocked(Math.random).mockReturnValue(0.25)
    FakeWebSocket.instances[1]!.serverClose()
    await vi.advanceTimersByTimeAsync(6_749)
    expect(FakeWebSocket.instances).toHaveLength(2)
    await vi.advanceTimersByTimeAsync(1)
    expect(FakeWebSocket.instances).toHaveLength(3)
  })

  it('抖动下仍 5 次耗尽进入 failed，30s 恢复定时器不加抖动', async () => {
    vi.mocked(Math.random).mockReturnValue(0.5)
    const { connect, useWebSocket } = await loadClient()
    connect()
    FakeWebSocket.instances[0]!.serverClose()
    // delays: floor(3000*1.25)=3750, 7500, 15000, 30000, 60000
    for (const delay of [3_750, 7_500, 15_000, 30_000, 60_000]) {
      const countBefore = FakeWebSocket.instances.length
      await vi.advanceTimersByTimeAsync(delay - 1)
      expect(FakeWebSocket.instances).toHaveLength(countBefore)
      await vi.advanceTimersByTimeAsync(1)
      expect(FakeWebSocket.instances).toHaveLength(countBefore + 1)
      FakeWebSocket.instances[countBefore]!.serverClose()
    }
    expect(useWebSocket().connectionState.value).toBe('failed')
    expect(FakeWebSocket.instances).toHaveLength(6)

    await vi.advanceTimersByTimeAsync(29_999)
    expect(FakeWebSocket.instances).toHaveLength(6)
    await vi.advanceTimersByTimeAsync(1)
    expect(FakeWebSocket.instances).toHaveLength(7)
    expect(useWebSocket().connectionState.value).toBe('connecting')
  })

  it('每次建连读取最新访问令牌：重连前修改 jwt_token，新实例 URL 用新值', async () => {
    const { connect } = await loadClient()
    connect()
    const first = FakeWebSocket.instances[0]!
    expect(first.url).toContain('/ws?token=test-token')
    first.simulateOpen()
    first.serverClose()

    localStorage.setItem('jwt_token', 'rotated-token')
    await vi.advanceTimersByTimeAsync(3_000)
    expect(FakeWebSocket.instances).toHaveLength(2)
    expect(FakeWebSocket.instances[1]!.url).toContain('/ws?token=rotated-token')
  })

  it('onopen 重置退避并再次刷新当前用户（重连成功后 refreshCurrentUser 再调用）', async () => {
    const { connect, useWebSocket } = await loadClient()
    const store = useAuthStore()
    connect()
    const first = FakeWebSocket.instances[0]!
    first.simulateOpen()
    expect(store.refreshCurrentUser).toHaveBeenCalledTimes(1)
    expect(useMarketSourcesStore().loadSources).toHaveBeenCalledTimes(1)

    first.serverClose()
    await vi.advanceTimersByTimeAsync(3_000)
    expect(FakeWebSocket.instances).toHaveLength(2)
    const second = FakeWebSocket.instances[1]!
    second.simulateOpen()
    expect(useWebSocket().connectionState.value).toBe('connected')
    expect(store.refreshCurrentUser).toHaveBeenCalledTimes(2)
    expect(useMarketSourcesStore().loadSources).toHaveBeenCalledTimes(2)

    // 退避已重置：再次断线从 3s 重新计
    second.serverClose()
    await vi.advanceTimersByTimeAsync(2_999)
    expect(FakeWebSocket.instances).toHaveLength(2)
    await vi.advanceTimersByTimeAsync(1)
    expect(FakeWebSocket.instances).toHaveLength(3)
  })

  it('onopen 触发统一数据面恢复入口：只刷新已初始化数据源、同一次连接只触发一次、重连再次触发', async () => {
    const { useWebSocket } = await loadClient()
    const { registerDataRecoverySource } = await import('@/composables/dataRecovery')
    const ready = vi.fn()
    const cold = vi.fn()
    const offReady = registerDataRecoverySource({ id: 'test-ready', isInitialized: () => true, refresh: ready })
    const offCold = registerDataRecoverySource({ id: 'test-cold', isInitialized: () => false, refresh: cold })

    const client = useWebSocket()
    client.connect()
    const first = FakeWebSocket.instances[0]!
    first.simulateOpen()
    expect(ready).toHaveBeenCalledTimes(1)
    expect(cold).not.toHaveBeenCalled()
    // 既有 onopen 行为（行情源列表、当前用户）保持
    expect(useMarketSourcesStore().loadSources).toHaveBeenCalledTimes(1)
    expect(useAuthStore().refreshCurrentUser).toHaveBeenCalledTimes(1)

    // 同一次连接只触发一次数据面恢复
    await vi.advanceTimersByTimeAsync(0)
    expect(ready).toHaveBeenCalledTimes(1)

    first.serverClose()
    await vi.advanceTimersByTimeAsync(3_000)
    const second = FakeWebSocket.instances[1]!
    second.simulateOpen()
    expect(ready).toHaveBeenCalledTimes(2)
    expect(cold).not.toHaveBeenCalled()
    offReady()
    offCold()
  })

  it('onopen 触发 /api/user/me 401：经共享刷新重试一次成功并更新 auth.user', async () => {
    localStorage.setItem('refresh_token', 'refresh-1')
    localStorage.setItem('user_info', '{"username":"stale"}')
    const store = useAuthStore()
    // 去掉 beforeEach 的 mock，走真实 refreshCurrentUser → usersApi.me() → requestParsed
    vi.mocked(store.refreshCurrentUser).mockRestore()
    store.restoreUser()
    expect(store.token).toBe('test-token')

    const calls: Array<{ url: string; init?: RequestInit }> = []
    const fetchMock = vi.fn(async (url: string, init?: RequestInit) => {
      calls.push({ url, init })
      if (url === '/api/user/me') {
        const meCalls = calls.filter(c => c.url === '/api/user/me').length
        if (meCalls === 1) return jsonResponse(401, { error: 'invalid_token' })
        return jsonResponse(200, {
          id: 1,
          username: 'admin',
          display_name: 'Admin',
          email: 'admin@example.com',
          role: 'admin',
          status: 'online',
          created_at: '2026-01-01T00:00:00Z',
        })
      }
      if (url === '/api/auth/refresh') {
        return jsonResponse(200, {
          token: 'fresh-token',
          expires_in: 3600,
          refresh_token: 'refresh-2',
        })
      }
      if (url === '/api/auth/logout') return jsonResponse(200, { ok: true })
      throw new Error(`unexpected fetch ${url}`)
    })
    vi.stubGlobal('fetch', fetchMock)

    const { connect } = await loadClient()
    connect()
    const ws = FakeWebSocket.instances[0]!
    ws.simulateOpen()
    await flushMicrotasks(128)

    expect(calls.map(c => c.url)).toEqual(['/api/user/me', '/api/auth/refresh', '/api/user/me'])
    expect(calls[0]!.init?.headers).toMatchObject({ Authorization: 'Bearer test-token' })
    expect(calls[1]!.init?.method).toBe('POST')
    expect(JSON.parse(String(calls[1]!.init?.body))).toEqual({ refresh_token: 'refresh-1' })
    expect(calls[2]!.init?.headers).toMatchObject({ Authorization: 'Bearer fresh-token' })
    expect(localStorage.getItem('jwt_token')).toBe('fresh-token')
    expect(localStorage.getItem('refresh_token')).toBe('refresh-2')
    expect(store.token).toBe('fresh-token')
    expect(store.user?.username).toBe('admin')
    expect(store.user?.display_name).toBe('Admin')
    expect(JSON.parse(localStorage.getItem('user_info') ?? 'null')).toMatchObject({ username: 'admin' })
  })

  for (const { name, dispatch } of recoveryEvents) {
    it(`${name}：未 OPEN 时立即重连（不等退避）并重置退避`, async () => {
      const { connect, useWebSocket } = await loadClient()
      connect()
      const first = FakeWebSocket.instances[0]!
      first.serverClose()
      expect(useWebSocket().connectionState.value).toBe('reconnecting')
      await vi.advanceTimersByTimeAsync(1_000)
      expect(FakeWebSocket.instances).toHaveLength(1)

      dispatch()
      expect(FakeWebSocket.instances).toHaveLength(2)
      const second = FakeWebSocket.instances[1]!
      expect(second.url).toContain('/ws?token=test-token')
      expect(useWebSocket().connectionState.value).toBe('connecting')

      // 重置退避：新连接再次断线从 3s 基准重新计
      second.serverClose()
      await vi.advanceTimersByTimeAsync(2_999)
      expect(FakeWebSocket.instances).toHaveLength(2)
      await vi.advanceTimersByTimeAsync(1)
      expect(FakeWebSocket.instances).toHaveLength(3)
    })
  }

  for (const { name, dispatch } of recoveryEvents) {
    it(`${name}：OPEN 且距上次 pong 超过 65s → 关闭旧连接并立即重连（重置退避）`, async () => {
      const { connect, useWebSocket } = await loadClient()
      connect()
      const first = FakeWebSocket.instances[0]!
      first.simulateOpen()
      await vi.advanceTimersByTimeAsync(66_000)
      // 30s / 60s 心跳已发过两次 ping，但连接仍 OPEN
      expect(first.closed).toBe(false)
      expect(first.sent.filter(m => m.includes('ping'))).toHaveLength(2)

      dispatch()
      expect(first.closed).toBe(true)
      expect(FakeWebSocket.instances).toHaveLength(2)
      expect(useWebSocket().connectionState.value).toBe('connecting')
      // 旧 onclose 回调已解绑，不会额外调度重连
      await vi.advanceTimersByTimeAsync(100)
      expect(FakeWebSocket.instances).toHaveLength(2)

      FakeWebSocket.instances[1]!.serverClose()
      await vi.advanceTimersByTimeAsync(2_999)
      expect(FakeWebSocket.instances).toHaveLength(2)
      await vi.advanceTimersByTimeAsync(1)
      expect(FakeWebSocket.instances).toHaveLength(3)
    })
  }

  for (const { name, dispatch } of recoveryEvents) {
    it(`${name}：OPEN 且心跳陈旧（>30s ≤65s）→ 立即发一次 ping，不关闭不重连`, async () => {
      const { connect, useWebSocket } = await loadClient()
      connect()
      const ws = FakeWebSocket.instances[0]!
      ws.simulateOpen()
      await vi.advanceTimersByTimeAsync(31_000)
      expect(ws.sent.filter(m => m.includes('ping'))).toHaveLength(1)  // 30s 心跳

      dispatch()
      expect(ws.sent.filter(m => m.includes('ping'))).toHaveLength(2)
      expect(JSON.parse(ws.sent[1]!)).toEqual({ type: 'ping' })
      expect(ws.closed).toBe(false)
      expect(FakeWebSocket.instances).toHaveLength(1)
      expect(useWebSocket().connectionState.value).toBe('connected')
    })
  }

  it('心跳新鲜时恢复事件不额外 ping、不重连', async () => {
    const { connect, useWebSocket } = await loadClient()
    connect()
    const ws = FakeWebSocket.instances[0]!
    ws.simulateOpen()
    await vi.advanceTimersByTimeAsync(40_000)
    expect(ws.sent.filter(m => m.includes('ping'))).toHaveLength(1)  // 30s 心跳
    textMessage(ws, { type: 'pong' })

    document.dispatchEvent(new Event('visibilitychange'))
    window.dispatchEvent(new Event('focus'))
    window.dispatchEvent(new Event('online'))

    expect(ws.sent.filter(m => m.includes('ping'))).toHaveLength(1)
    expect(ws.closed).toBe(false)
    expect(FakeWebSocket.instances).toHaveLength(1)
    expect(useWebSocket().connectionState.value).toBe('connected')
  })

  it('恢复探活阈值边界：恰好 30s 不补 ping、恰好 65s 只补 ping 不重连，超 1ms 才重连', async () => {
    const { connect } = await loadClient()
    connect()
    const ws = FakeWebSocket.instances[0]!
    ws.simulateOpen()
    // 恰好 30s：30s 心跳已发 1 次 ping，恢复事件不再额外补 ping
    await vi.advanceTimersByTimeAsync(30_000)
    expect(ws.sent.filter(m => m.includes('ping'))).toHaveLength(1)
    window.dispatchEvent(new Event('focus'))
    expect(ws.sent.filter(m => m.includes('ping'))).toHaveLength(1)

    // 恰好 65s：>30s 且 <=65s → 只补 1 次 ping，不关闭不重连
    await vi.advanceTimersByTimeAsync(35_000)
    expect(FakeWebSocket.instances).toHaveLength(1)
    window.dispatchEvent(new Event('focus'))
    expect(ws.sent.filter(m => m.includes('ping'))).toHaveLength(3)  // 30s / 60s 心跳 + 65s 补发
    expect(ws.closed).toBe(false)
    expect(FakeWebSocket.instances).toHaveLength(1)

    // 超过 65s 1ms：关闭旧连接并立即重连
    await vi.advanceTimersByTimeAsync(1)
    window.dispatchEvent(new Event('online'))
    expect(ws.closed).toBe(true)
    expect(FakeWebSocket.instances).toHaveLength(2)
  })

  it('visibilitychange 在 hidden 时忽略，转为 visible 才触发探活', async () => {
    const { connect, useWebSocket } = await loadClient()
    connect()
    const ws = FakeWebSocket.instances[0]!
    ws.simulateOpen()
    await vi.advanceTimersByTimeAsync(66_000)
    expect(ws.closed).toBe(false)

    setVisibilityState('hidden')
    document.dispatchEvent(new Event('visibilitychange'))
    expect(ws.closed).toBe(false)
    expect(FakeWebSocket.instances).toHaveLength(1)
    expect(useWebSocket().connectionState.value).toBe('connected')

    setVisibilityState('visible')
    document.dispatchEvent(new Event('visibilitychange'))
    expect(ws.closed).toBe(true)
    expect(FakeWebSocket.instances).toHaveLength(2)
    expect(useWebSocket().connectionState.value).toBe('connecting')
  })

  it('探活监听器不重复注册、disconnect 用同一 handler 解绑，再次 connect 重新绑定', async () => {
    const { connect, disconnect } = await loadClient()
    const docAdd = vi.spyOn(document, 'addEventListener')
    const docRemove = vi.spyOn(document, 'removeEventListener')
    const winAdd = vi.spyOn(window, 'addEventListener')
    const winRemove = vi.spyOn(window, 'removeEventListener')

    connect()
    const first = FakeWebSocket.instances[0]!
    first.simulateOpen()
    expect(docAdd.mock.calls.filter(call => call[0] === 'visibilitychange')).toHaveLength(1)
    expect(winAdd.mock.calls.filter(call => call[0] === 'focus')).toHaveLength(1)
    expect(winAdd.mock.calls.filter(call => call[0] === 'online')).toHaveLength(1)

    // 断线重连不叠加监听器
    first.serverClose()
    await vi.advanceTimersByTimeAsync(3_000)
    const second = FakeWebSocket.instances[1]!
    second.simulateOpen()
    expect(docAdd.mock.calls.filter(call => call[0] === 'visibilitychange')).toHaveLength(1)
    expect(winAdd.mock.calls.filter(call => call[0] === 'focus')).toHaveLength(1)
    expect(winAdd.mock.calls.filter(call => call[0] === 'online')).toHaveLength(1)

    // 单次事件只产生一次动作（心跳陈旧时只补一个 ping）
    await vi.advanceTimersByTimeAsync(31_000)
    const pingsBefore = second.sent.filter(m => m.includes('ping')).length
    window.dispatchEvent(new Event('focus'))
    expect(second.sent.filter(m => m.includes('ping'))).toHaveLength(pingsBefore + 1)

    const focusHandler = winAdd.mock.calls.find(call => call[0] === 'focus')?.[1]
    const onlineHandler = winAdd.mock.calls.find(call => call[0] === 'online')?.[1]
    const visibilityHandler = docAdd.mock.calls.find(call => call[0] === 'visibilitychange')?.[1]
    expect(typeof focusHandler).toBe('function')
    expect(typeof onlineHandler).toBe('function')
    expect(typeof visibilityHandler).toBe('function')

    disconnect()
    expect(winRemove.mock.calls.find(call => call[0] === 'focus')?.[1]).toBe(focusHandler)
    expect(winRemove.mock.calls.find(call => call[0] === 'online')?.[1]).toBe(onlineHandler)
    expect(docRemove.mock.calls.find(call => call[0] === 'visibilitychange')?.[1]).toBe(visibilityHandler)

    // disconnect 后事件不再建连 / 不再 ping
    const instancesAfterDisconnect = FakeWebSocket.instances.length
    const sentAfterDisconnect = second.sent.length
    setVisibilityState('hidden')
    document.dispatchEvent(new Event('visibilitychange'))
    setVisibilityState('visible')
    document.dispatchEvent(new Event('visibilitychange'))
    window.dispatchEvent(new Event('focus'))
    window.dispatchEvent(new Event('online'))
    expect(FakeWebSocket.instances).toHaveLength(instancesAfterDisconnect)
    expect(second.sent).toHaveLength(sentAfterDisconnect)

    // 再次 connect 重新绑定且仍只注册一次
    connect()
    const third = FakeWebSocket.instances[FakeWebSocket.instances.length - 1]!
    third.simulateOpen()
    expect(docAdd.mock.calls.filter(call => call[0] === 'visibilitychange')).toHaveLength(2)
    expect(winAdd.mock.calls.filter(call => call[0] === 'focus')).toHaveLength(2)
    expect(winAdd.mock.calls.filter(call => call[0] === 'online')).toHaveLength(2)
    await vi.advanceTimersByTimeAsync(31_000)
    const thirdPingsBefore = third.sent.filter(m => m.includes('ping')).length
    window.dispatchEvent(new Event('focus'))
    expect(third.sent.filter(m => m.includes('ping'))).toHaveLength(thirdPingsBefore + 1)
  })

  it('重连成功重置退避计数；再次断线从 3s 重新计', async () => {
    const { connect, useWebSocket } = await loadClient()
    connect()
    FakeWebSocket.instances[0]!.serverClose()
    await vi.advanceTimersByTimeAsync(3_000)
    FakeWebSocket.instances[1]!.simulateOpen()
    expect(useWebSocket().connectionState.value).toBe('connected')

    FakeWebSocket.instances[1]!.serverClose()
    await vi.advanceTimersByTimeAsync(2_999)
    expect(FakeWebSocket.instances).toHaveLength(2)
    await vi.advanceTimersByTimeAsync(1)
    expect(FakeWebSocket.instances).toHaveLength(3)
  })

  it('5 次重连耗尽进入 failed，30s 后归零重试', async () => {
    const { connect, useWebSocket } = await loadClient()
    connect()
    FakeWebSocket.instances[0]!.serverClose()

    // delays: 3s, 6s, 12s, 24s, 48s（对应 attempts 0..4）
    for (const delay of [3_000, 6_000, 12_000, 24_000, 48_000]) {
      await vi.advanceTimersByTimeAsync(delay)
      const latest = FakeWebSocket.instances[FakeWebSocket.instances.length - 1]!
      latest.serverClose()
    }
    expect(useWebSocket().connectionState.value).toBe('failed')
    expect(FakeWebSocket.instances).toHaveLength(6)  // 首连 + 5 次重连

    await vi.advanceTimersByTimeAsync(29_999)
    expect(FakeWebSocket.instances).toHaveLength(6)
    await vi.advanceTimersByTimeAsync(1)
    expect(FakeWebSocket.instances).toHaveLength(7)  // 30s 恢复重建
    expect(useWebSocket().connectionState.value).toBe('connecting')
  })

  it('手动 disconnect 不重连，状态回 disconnected', async () => {
    const { connect, disconnect, useWebSocket } = await loadClient()
    connect()
    FakeWebSocket.instances[0]!.simulateOpen()
    disconnect()
    expect(useWebSocket().connectionState.value).toBe('disconnected')

    await vi.advanceTimersByTimeAsync(120_000)
    expect(FakeWebSocket.instances).toHaveLength(1)
    expect(useWebSocket().connectionState.value).toBe('disconnected')
  })

  it('收到 pong 前持续发 ping，正常应答不关闭', async () => {
    const { connect } = await loadClient()
    connect()
    const ws = FakeWebSocket.instances[0]!
    ws.simulateOpen()

    vi.advanceTimersByTime(30_000)
    expect(ws.sent.filter(m => m.includes('ping'))).toHaveLength(1)

    textMessage(ws, { type: 'pong' })

    vi.advanceTimersByTime(30_000)
    expect(ws.sent.filter(m => m.includes('ping'))).toHaveLength(2)
    expect(ws.closed).toBe(false)
  })

  it('超过阈值未收到 pong → 主动 close（半开连接探活）', async () => {
    const { connect } = await loadClient()
    connect()
    const ws = FakeWebSocket.instances[0]!
    ws.simulateOpen()

    // lastPongAt 在 onopen=0s 重置；HEARTBEAT_STALE_MS=65s。
    // t=30s：差31s，发 ping；t=60s：差61s，仍发 ping；t=90s：差91s>65s → close
    vi.advanceTimersByTime(90_000)
    expect(ws.sent.filter(m => m.includes('ping'))).toHaveLength(2)
    expect(ws.closed).toBe(true)
  })

  it('S2C 分派：data 优先于 payload，并透传 instance_id', async () => {
    const { connect, registerHandler } = await loadClient()
    const handler = vi.fn()
    registerHandler('progress', handler)
    connect()
    const ws = FakeWebSocket.instances[0]!

    textMessage(ws, {
      type: 'progress',
      data: { min: 0, max: 1, current: 1 },
      payload: { min: 9, max: 9, current: 9 },
      instance_id: 'dzmd_ctp',
    })
    expect(handler).toHaveBeenCalledWith({ min: 0, max: 1, current: 1 }, 'dzmd_ctp')
  })

  it('S2C 分派：无 data 时回退 payload（控制消息）', async () => {
    const { connect, registerHandler } = await loadClient()
    const handler = vi.fn()
    registerHandler('data_changed', handler)
    connect()
    const ws = FakeWebSocket.instances[0]!

    textMessage(ws, { type: 'data_changed', payload: { scope: 'users' } })
    expect(handler).toHaveBeenCalledWith({ scope: 'users' }, undefined)
  })

  it('error 消息只写 lastError，不进入业务 handler；未知 type 静默忽略', async () => {
    localStorage.setItem('refresh_token', 'refresh-1')
    localStorage.setItem('user_info', '{"username":"admin"}')
    const store = useAuthStore()
    store.restoreUser()
    const logoutSpy = vi.spyOn(store, 'logout')
    const fetchMock = vi.fn()
    vi.stubGlobal('fetch', fetchMock)
    const { connect, registerHandler, useWebSocket } = await loadClient()
    const errorHandler = vi.fn()
    const unknownHandler = vi.fn()
    registerHandler('error', errorHandler)
    registerHandler('notify_ui', unknownHandler)
    connect()
    const ws = FakeWebSocket.instances[0]!
    ws.simulateOpen()

    textMessage(ws, { type: 'error', payload: { message: 'bad json' } })
    expect(useWebSocket().lastError.value).toBe('bad json')
    expect(errorHandler).not.toHaveBeenCalled()

    textMessage(ws, { type: 'error', payload: { message: 'not auth failed' } })
    expect(useWebSocket().lastError.value).toBe('not auth failed')
    await flushMicrotasks()
    // 非精确匹配的 error 不得触发刷新 / 清理会话 / 断线（防止误判成认证失效）
    expect(fetchMock).not.toHaveBeenCalled()
    expect(logoutSpy).not.toHaveBeenCalled()
    expect(localStorage.getItem('jwt_token')).toBe('test-token')
    expect(localStorage.getItem('refresh_token')).toBe('refresh-1')
    expect(store.token).toBe('test-token')
    expect(store.user).not.toBeNull()
    expect(useWebSocket().connectionState.value).toBe('connected')
    expect(FakeWebSocket.instances).toHaveLength(1)

    textMessage(ws, { type: 'not_a_real_type', data: { x: 1 } })
    expect(unknownHandler).not.toHaveBeenCalled()
  })

  it('C2S 报文形状：type/seq 递增/payload（含 td 会话控制两路）', async () => {
    const { connect, mdConnect, mdDisconnect, tdConnect, tdDisconnect, subscribeLog,
      unsubscribeLog } = await loadClient()
    connect()
    const ws = FakeWebSocket.instances[0]!
    ws.simulateOpen()

    mdConnect('dzmd_ctp')
    mdDisconnect('dzmd_ctp')
    tdConnect('account_001')
    tdDisconnect('account_001')
    subscribeLog('/logs/trade.log')
    unsubscribeLog()

    expect(ws.sent.map(raw => JSON.parse(raw))).toEqual([
      { type: 'md_connect', seq: 1, payload: { source: 'dzmd_ctp' } },
      { type: 'md_disconnect', seq: 2, payload: { source: 'dzmd_ctp' } },
      { type: 'td_connect', seq: 3, payload: { account_id: 'account_001' } },
      { type: 'td_disconnect', seq: 4, payload: { account_id: 'account_001' } },
      { type: 'subscribe_log', seq: 5, payload: { file: '/logs/trade.log' } },
      { type: 'unsubscribe_log', seq: 6 },
    ])
  })

  it('非 OPEN 状态不发送 C2S 报文', async () => {
    const { connect, mdConnect, mdDisconnect, tdConnect, tdDisconnect, subscribeLog,
      unsubscribeLog } = await loadClient()
    connect()
    const ws = FakeWebSocket.instances[0]!  // 仍 CONNECTING

    mdConnect('dzmd_ctp')
    mdDisconnect('dzmd_ctp')
    tdConnect('account_001')
    tdDisconnect('account_001')
    subscribeLog('/logs/trade.log')
    unsubscribeLog()
    expect(ws.sent).toHaveLength(0)
  })

  it('C2S 策略输出订阅报文：type/seq/payload（subscribe 带 strategy_id，unsubscribe 无 payload）', async () => {
    const {
      connect, subscribeStrategyOutput, unsubscribeStrategyOutput, useWebSocket,
    } = await loadClient()
    const client = useWebSocket()
    expect(typeof client.subscribeStrategyOutput).toBe('function')
    expect(typeof client.unsubscribeStrategyOutput).toBe('function')

    connect()
    const ws = FakeWebSocket.instances[0]!
    ws.simulateOpen()

    subscribeStrategyOutput('stg_x')
    unsubscribeStrategyOutput()

    expect(ws.sent.map(raw => JSON.parse(raw))).toEqual([
      { type: 'subscribe_strategy_output', seq: 1, payload: { strategy_id: 'stg_x' } },
      { type: 'unsubscribe_strategy_output', seq: 2 },
    ])
  })

  it('blob 消息解析失败不产生未处理拒绝', async () => {
    const { connect } = await loadClient()
    connect()
    const ws = FakeWebSocket.instances[0]!
    ws.simulateOpen()
    const warn = vi.spyOn(console, 'warn').mockImplementation(() => {})

    // 真实 Blob 实例才能通过 instanceof Blob 分支；jsdom Blob 无 text 方法，直接覆盖使其 reject
    const badBlob = new Blob(['payload'])
    badBlob.text = () => Promise.reject(new Error('decode failed'))
    ws.onmessage?.({ data: badBlob })
    await vi.advanceTimersByTimeAsync(0)
    expect(warn).toHaveBeenCalled()

    warn.mockRestore()
  })
})
