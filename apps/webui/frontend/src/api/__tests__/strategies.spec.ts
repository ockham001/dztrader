import { describe, it, expect, vi, afterEach } from 'vitest'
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
