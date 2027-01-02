import { describe, it, expect, vi, afterEach } from 'vitest'
import { ApiError } from '../client'
import { strategiesApi } from '../strategies'

// 策略启停 / 移除端点（#1007）与控制台历史端点（#1010；契约 rest §2.14）：
// 断言请求方法与 URL（含路径参数编码与分页 query）；三个端点 200 {"ok":true} 只表示已写事件通道。
describe('strategiesApi 启停 / 移除端点（契约 rest §2.14）', () => {
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  function stubFetch(responseBody: unknown = { ok: true }): ReturnType<typeof vi.fn> {
    const fetchMock = vi.fn(async () => new Response(JSON.stringify(responseBody), {
      status: 200,
      headers: { 'Content-Type': 'application/json' },
    }))
    vi.stubGlobal('fetch', fetchMock)
    return fetchMock
  }

  it('start 打 POST /api/strategies/{id}/start，路径参数做 URL 编码', async () => {
    const fetchMock = stubFetch()
    await expect(strategiesApi.start('stg/a b')).resolves.toEqual({ ok: true })
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategies/stg%2Fa%20b/start')
    expect((fetchMock.mock.calls[0][1] as RequestInit).method).toBe('POST')
  })

  it('stop 打 POST /api/strategies/{id}/stop，路径参数做 URL 编码', async () => {
    const fetchMock = stubFetch()
    await expect(strategiesApi.stop('stg_demo')).resolves.toEqual({ ok: true })
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategies/stg_demo/stop')
    expect((fetchMock.mock.calls[0][1] as RequestInit).method).toBe('POST')
  })

  it('remove 打 DELETE /api/strategies/{id}，路径参数做 URL 编码', async () => {
    const fetchMock = stubFetch()
    await expect(strategiesApi.remove('stg/../x')).resolves.toEqual({ ok: true })
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategies/stg%2F..%2Fx')
    expect((fetchMock.mock.calls[0][1] as RequestInit).method).toBe('DELETE')
  })

  it('consoleIo 打 GET /api/strategies/{id}/console/io，无参数不带 query', async () => {
    const fetchMock = stubFetch({ available: true, items: [], next_cursor: null })
    await expect(strategiesApi.consoleIo('stg/a b')).resolves.toEqual({
      available: true, items: [], next_cursor: null,
    })
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategies/stg%2Fa%20b/console/io')
    expect(((fetchMock.mock.calls[0][1] as RequestInit).method ?? 'GET')).toBe('GET')
  })

  it('consoleIo 按 opts 生成 before_id / limit query（只传 limit 时不带 before_id）', async () => {
    const fetchMock = stubFetch({ available: true, items: [], next_cursor: null })
    await strategiesApi.consoleIo('stg_demo', { limit: 200 })
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategies/stg_demo/console/io?limit=200')

    await strategiesApi.consoleIo('stg_demo', { beforeId: '123', limit: 50 })
    expect(fetchMock.mock.calls[1][0])
      .toBe('/api/strategies/stg_demo/console/io?before_id=123&limit=50')

    await strategiesApi.consoleIo('stg_demo', { beforeId: 456 })
    expect(fetchMock.mock.calls[2][0])
      .toBe('/api/strategies/stg_demo/console/io?before_id=456')
  })
})

// 策略控制台保留配置端点（#1011，契约 rest §2.14「策略控制台保留配置」）：
// GET 任意已认证读镜像（未就绪 503 无 code）；PUT admin 写全量四字段（200 {"ok":true}
// 仅表示已写事件通道，生效信号是 WS strategy_console_config）。
describe('strategiesApi 保留配置端点（#1011，契约 rest §2.14）', () => {
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  const CONFIG = {
    max_rows_per_strategy: 5000,
    max_age_days: 30,
    max_total_rows: 100000,
    cleanup_interval_sec: 3600,
  }

  function stubStatus(status: number, body: unknown): ReturnType<typeof vi.fn> {
    const fetchMock = vi.fn(async () => new Response(JSON.stringify(body), {
      status,
      headers: { 'Content-Type': 'application/json' },
    }))
    vi.stubGlobal('fetch', fetchMock)
    return fetchMock
  }

  it('consoleConfig 打 GET /api/strategy-console/config 并返回全量四字段', async () => {
    const fetchMock = stubStatus(200, CONFIG)
    await expect(strategiesApi.consoleConfig()).resolves.toEqual(CONFIG)
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategy-console/config')
    expect(((fetchMock.mock.calls[0][1] as RequestInit).method ?? 'GET')).toBe('GET')
    expect((fetchMock.mock.calls[0][1] as RequestInit).body).toBeUndefined()
  })

  it('updateConsoleConfig 打 PUT /api/strategy-console/config，body 为全量四字段 JSON', async () => {
    const fetchMock = stubStatus(200, { ok: true })
    const next = { ...CONFIG, max_age_days: 7, cleanup_interval_sec: 60 }
    await expect(strategiesApi.updateConsoleConfig(next)).resolves.toEqual({ ok: true })
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategy-console/config')
    const init = fetchMock.mock.calls[0][1] as RequestInit
    expect(init.method).toBe('PUT')
    expect(JSON.parse(init.body as string)).toEqual(next)
  })

  it('consoleConfig 镜像未就绪 503 → 抛 ApiError(503)，body 无 code', async () => {
    stubStatus(503, { error: 'strategy console config not available' })
    const err = await strategiesApi.consoleConfig().catch(e => e)
    expect(err).toBeInstanceOf(ApiError)
    expect((err as ApiError).status).toBe(503)
    expect((err as ApiError).body).toEqual({ error: 'strategy console config not available' })
    expect((err as ApiError).body?.code).toBeUndefined()
  })

  it('updateConsoleConfig 非法配置 400 → 抛 ApiError 带 invalid_console_config', async () => {
    const fetchMock = stubStatus(400, { error: 'invalid console config', code: 'invalid_console_config' })
    const err = await strategiesApi.updateConsoleConfig({ ...CONFIG, max_age_days: 0 }).catch(e => e)
    expect(err).toBeInstanceOf(ApiError)
    expect((err as ApiError).status).toBe(400)
    expect((err as ApiError).body?.code).toBe('invalid_console_config')
    expect((fetchMock.mock.calls[0][1] as RequestInit).method).toBe('PUT')
  })

  it('updateConsoleConfig 非 admin 403 → 抛 ApiError 带 admin_required', async () => {
    stubStatus(403, { error: 'admin required', code: 'admin_required' })
    const err = await strategiesApi.updateConsoleConfig(CONFIG).catch(e => e)
    expect(err).toBeInstanceOf(ApiError)
    expect((err as ApiError).status).toBe(403)
    expect((err as ApiError).body?.code).toBe('admin_required')
  })
})

// 路径浏览端点（#1379，契约 rest §2.14「路径浏览」/ ADR 0102）：
// GET /api/strategies/path-browse?path=<绝对路径>（admin）；path 缺省 / 空串不带 query
// （服务端把缺省 / 空串视为默认起点），path 原样编码（含 /、\、空格）。
describe('strategiesApi 路径浏览端点（#1379，契约 rest §2.14「路径浏览」）', () => {
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  function stubFetch(responseBody: unknown): ReturnType<typeof vi.fn> {
    const fetchMock = vi.fn(async () => new Response(JSON.stringify(responseBody), {
      status: 200,
      headers: { 'Content-Type': 'application/json' },
    }))
    vi.stubGlobal('fetch', fetchMock)
    return fetchMock
  }

  const BROWSE = {
    path: '/data/strategies',
    parent: '/data',
    roots: ['/'],
    entries: [
      { name: 'stg_demo', path: '/data/strategies/stg_demo', kind: 'dir' },
      { name: 'stg_demo.py', path: '/data/strategies/stg_demo.py', kind: 'file' },
    ],
  }

  it('pathBrowse() 无参打 GET /api/strategies/path-browse（不带 query）并透传响应', async () => {
    const fetchMock = stubFetch(BROWSE)
    await expect(strategiesApi.pathBrowse()).resolves.toEqual(BROWSE)
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategies/path-browse')
    expect(((fetchMock.mock.calls[0][1] as RequestInit).method ?? 'GET')).toBe('GET')
  })

  it('pathBrowse 空串等价默认起点（不带 query）', async () => {
    const fetchMock = stubFetch(BROWSE)
    await strategiesApi.pathBrowse('')
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategies/path-browse')
  })

  it('pathBrowse(path) 对 path 做 query 编码（含 /、\\、空格）', async () => {
    const fetchMock = stubFetch(BROWSE)
    await expect(strategiesApi.pathBrowse('/data/strategies')).resolves.toEqual(BROWSE)
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategies/path-browse?path=%2Fdata%2Fstrategies')

    await strategiesApi.pathBrowse('C:\\Program Files\\stg')
    expect(fetchMock.mock.calls[1][0])
      .toBe('/api/strategies/path-browse?path=C%3A%5CProgram+Files%5Cstg')
  })

  it('pathBrowse 失败透传 ApiError（403 admin_required / 404 file_not_found）', async () => {
    const fetchMock = vi.fn()
      .mockResolvedValueOnce(new Response(JSON.stringify({ error: 'admin required', code: 'admin_required' }), {
        status: 403,
        headers: { 'Content-Type': 'application/json' },
      }))
      .mockResolvedValueOnce(new Response(JSON.stringify({ error: 'file not found', code: 'file_not_found' }), {
        status: 404,
        headers: { 'Content-Type': 'application/json' },
      }))
    vi.stubGlobal('fetch', fetchMock)
    const forbidden = await strategiesApi.pathBrowse('/data').catch(e => e)
    expect(forbidden).toBeInstanceOf(ApiError)
    expect((forbidden as ApiError).status).toBe(403)
    expect((forbidden as ApiError).body?.code).toBe('admin_required')
    const missing = await strategiesApi.pathBrowse('/no/such').catch(e => e)
    expect(missing).toBeInstanceOf(ApiError)
    expect((missing as ApiError).status).toBe(404)
    expect((missing as ApiError).body?.code).toBe('file_not_found')
  })
})
