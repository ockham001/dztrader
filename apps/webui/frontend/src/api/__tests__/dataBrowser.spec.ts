import { describe, it, expect, vi, afterEach } from 'vitest'
import { ApiError, ApiTimeoutError, API_TIMEOUT_MS } from '../client'
import {
  DATA_BROWSER_DELETE_TIMEOUT_MS,
  DATA_BROWSER_PAGE_SIZE,
  dataBrowserApi,
} from '../dataBrowser'
import type {
  DataBrowserFilter,
  DataBrowserRowsAvailable,
  DataBrowserTable,
} from '@/types/dataBrowser'

// 数据浏览器端点的**路径 / query 编码 / 响应解析 / 非 2xx**（契约 rest §2.11）：
// 表清单 = GET /api/data-browser/tables；行查询 = GET /api/data-browser/tables/{table}/rows；
// 删除行 = POST /api/data-browser/tables/{table}/rows/delete（#700，仅 admin）。
// 这里只断言可观察的请求与解析结果，不 mock 业务层（store/view 行为由各自用例覆盖）。
describe('dataBrowserApi 数据浏览器端点（契约 rest §2.11）', () => {
  afterEach(() => {
    vi.useRealTimers()
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  /** 打桩 fetch 并返回 spy；默认 200 JSON */
  function stubFetch(body: unknown, status = 200): ReturnType<typeof vi.fn> {
    const fetchMock = vi.fn(async () => new Response(JSON.stringify(body), {
      status,
      headers: { 'Content-Type': 'application/json' },
    }))
    vi.stubGlobal('fetch', fetchMock)
    return fetchMock
  }

  const instrumentsTable: DataBrowserTable = {
    name: 'instruments',
    label: '合约信息',
    deletable: true,
    // 删除语义提示由注册表下发（契约 rest §2.11.2 可选字段，#707）
    delete_hint: '删除为尽力而为：td 下次全量同步会把这些合约写回',
    empty_hint: '合约字典为空——td 的 sync_instruments 未开启，登录后才会同步',
    columns: [
      { name: 'instrument_id', type: 'text', primary_key: true, not_null: true },
      { name: 'contract_size', type: 'real', primary_key: false, not_null: true },
    ],
  }

  it('tables 打 GET /api/data-browser/tables（无请求参数）', async () => {
    const fetchMock = stubFetch({ tables: [instrumentsTable] })

    const result = await dataBrowserApi.tables()

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0][0]).toBe('/api/data-browser/tables')
    expect((fetchMock.mock.calls[0][1] as RequestInit).method).toBeUndefined()  // GET 不显式写 method
    // 响应原样解析：注册表字段（含列元数据与可选 delete_hint / empty_hint）一个不少
    expect(result.tables).toHaveLength(1)
    expect(result.tables[0].label).toBe('合约信息')
    expect(result.tables[0].delete_hint).toBe('删除为尽力而为：td 下次全量同步会把这些合约写回')
    expect(result.tables[0].empty_hint).toContain('sync_instruments')
    expect(result.tables[0].columns.map(column => column.name))
      .toEqual(['instrument_id', 'contract_size'])
    expect(result.tables[0].columns[0]).toMatchObject({
      type: 'text',
      primary_key: true,
      not_null: true,
    })
  })

  it('rows 打 GET /api/data-browser/tables/{table}/rows，table 进路径且被编码', async () => {
    const fetchMock = stubFetch({ available: true, total: 0, items: [] })

    await dataBrowserApi.rows({ table: 'a b&c', offset: 0, limit: 1 })

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0][0])
      .toBe(`/api/data-browser/tables/${encodeURIComponent('a b&c')}/rows?offset=0&limit=1`)
  })

  it('rows 的 offset/limit 编码（深翻页位置原样发出，不做静默钳制）', async () => {
    const fetchMock = stubFetch({ available: true, total: 29816, items: [] })

    await dataBrowserApi.rows({ table: 'instruments', offset: 29800, limit: 50 })

    expect(fetchMock.mock.calls[0][0])
      .toBe('/api/data-browser/tables/instruments/rows?offset=29800&limit=50')
  })

  it('rows 缺省参数 = offset 0 / 契约默认页大小', async () => {
    const fetchMock = stubFetch({ available: true, total: 0, items: [] })

    await dataBrowserApi.rows({ table: 'instruments' })

    expect(fetchMock.mock.calls[0][0])
      .toBe(`/api/data-browser/tables/instruments/rows?offset=0&limit=${DATA_BROWSER_PAGE_SIZE}`)
  })

  it('rows 解析可用响应：total 与 items（NULL 保持 null）', async () => {
    stubFetch({
      available: true,
      total: 2,
      items: [
        { instrument_id: 'rb2601', contract_size: 10 },
        { instrument_id: null, contract_size: 0 },
      ],
    })

    const result = await dataBrowserApi.rows({ table: 'instruments' })

    expect(result.available).toBe(true)
    const available = result as DataBrowserRowsAvailable
    expect(available.total).toBe(2)
    expect(available.items[1].instrument_id).toBeNull()
  })

  it('rows 解析降级响应：available:false 只带 reason（不是 5xx，不抛错）', async () => {
    stubFetch({ available: false, reason: 'busy' })

    const result = await dataBrowserApi.rows({ table: 'instruments' })

    expect(result).toEqual({ available: false, reason: 'busy' })
  })

  it('非 2xx 抛 ApiError，并保留服务端 code（如 invalid_table）', async () => {
    stubFetch({ error: 'invalid table', code: 'invalid_table' }, 400)

    const error = await dataBrowserApi.rows({ table: 'nope' }).catch((caught: unknown) => caught)

    expect(error).toBeInstanceOf(ApiError)
    expect((error as ApiError).status).toBe(400)
    expect((error as ApiError).body).toEqual({ error: 'invalid table', code: 'invalid_table' })
  })

  it('tables 服务端 500 同样抛 ApiError（不是降级体）', async () => {
    stubFetch({ error: 'internal error' }, 500)

    await expect(dataBrowserApi.tables()).rejects.toBeInstanceOf(ApiError)
  })

  // ===== #699：sort / dir / filters（契约 rest §2.11.3）=====
  it('rows 带 sort/dir：query 串按 offset→limit→sort→dir 顺序编码', async () => {
    const fetchMock = stubFetch({ available: true, total: 0, items: [] })

    await dataBrowserApi.rows({
      table: 'instruments',
      offset: 0,
      limit: 50,
      sort: 'contract_size',
      dir: 'desc',
    })

    expect(fetchMock.mock.calls[0][0])
      .toBe('/api/data-browser/tables/instruments/rows?offset=0&limit=50&sort=contract_size&dir=desc')
  })

  it('rows 带 sort 未给 dir：显式按契约默认 asc 发送（不依赖后端缺省推断）', async () => {
    const fetchMock = stubFetch({ available: true, total: 0, items: [] })

    await dataBrowserApi.rows({ table: 'instruments', sort: 'instrument_id' })

    expect(fetchMock.mock.calls[0][0])
      .toBe(`/api/data-browser/tables/instruments/rows?offset=0&limit=${DATA_BROWSER_PAGE_SIZE}&sort=instrument_id&dir=asc`)
  })

  it('rows 带 filters：JSON 数组编码进 filters 参数（自动转义，解码可还原）', async () => {
    const fetchMock = stubFetch({ available: true, total: 0, items: [] })
    const filters: DataBrowserFilter[] = [
      { column: 'instrument_id', op: 'contains', value: 'rb%_' },
      { column: 'contract_size', op: 'between', value: [10, 20] },
    ]

    await dataBrowserApi.rows({ table: 'instruments', filters })

    const url = fetchMock.mock.calls[0][0] as string
    expect(url.startsWith('/api/data-browser/tables/instruments/rows?')).toBe(true)
    // JSON 结构字符必须被转义（URLSearchParams 负责；后端收到的是解码后的 JSON 文本）
    expect(url).not.toContain('[{')
    const query = new URLSearchParams(url.split('?')[1])
    expect(query.get('offset')).toBe('0')
    expect(query.get('filters')).toBe(JSON.stringify(filters))
  })

  it('rows 的 filters 保持契约 token：is_null 不带 value、between 为两端 number', async () => {
    const fetchMock = stubFetch({ available: true, total: 0, items: [] })

    await dataBrowserApi.rows({
      table: 'trading_session_segments',
      filters: [
        { column: 'begin_sec', op: 'between', value: [34200, 57600] },
        { column: 'key', op: 'is_null' },
      ],
    })

    const query = new URLSearchParams((fetchMock.mock.calls[0][0] as string).split('?')[1])
    expect(JSON.parse(query.get('filters') ?? '')).toEqual([
      { column: 'begin_sec', op: 'between', value: [34200, 57600] },
      { column: 'key', op: 'is_null' },
    ])
  })

  it('rows 未给 sort/filters 时 query 不出现 sort/dir/filters（缺省形态与 #698 一致）', async () => {
    const fetchMock = stubFetch({ available: true, total: 0, items: [] })

    await dataBrowserApi.rows({ table: 'instruments' })

    const url = fetchMock.mock.calls[0][0] as string
    expect(url).toBe(`/api/data-browser/tables/instruments/rows?offset=0&limit=${DATA_BROWSER_PAGE_SIZE}`)
    expect(url).not.toContain('sort=')
    expect(url).not.toContain('dir=')
    expect(url).not.toContain('filters=')
  })

  it('rows 空 filters 数组视为无过滤（不发 filters 参数）', async () => {
    const fetchMock = stubFetch({ available: true, total: 0, items: [] })

    await dataBrowserApi.rows({ table: 'instruments', filters: [] })

    expect(fetchMock.mock.calls[0][0])
      .toBe(`/api/data-browser/tables/instruments/rows?offset=0&limit=${DATA_BROWSER_PAGE_SIZE}`)
  })

  // ===== #700：删除行（契约 rest §2.11.4）=====

  it('rowsDelete 打 POST .../rows/delete，table 进路径且被编码，body 为 {rows}', async () => {
    const fetchMock = stubFetch({ deleted: 2 })

    const result = await dataBrowserApi.rowsDelete('a b&c', [
      { instrument_id: 'rb2601' },
      { instrument_id: 'rb2602' },
    ])

    expect(result).toEqual({ deleted: 2 })
    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0][0])
      .toBe(`/api/data-browser/tables/${encodeURIComponent('a b&c')}/rows/delete`)
    const init = fetchMock.mock.calls[0][1] as RequestInit
    expect(init.method).toBe('POST')
    expect(JSON.parse(init.body as string)).toEqual({
      rows: [{ instrument_id: 'rb2601' }, { instrument_id: 'rb2602' }],
    })
  })

  it('rowsDelete 原样发送复合主键（key + seq），不拼 SQL / 不加其它列', async () => {
    const fetchMock = stubFetch({ deleted: 1 })

    await dataBrowserApi.rowsDelete('trading_session_segments', [{ key: 'morning', seq: 2 }])

    const init = fetchMock.mock.calls[0][1] as RequestInit
    expect(JSON.parse(init.body as string)).toEqual({ rows: [{ key: 'morning', seq: 2 }] })
  })

  it('rowsDelete 覆盖超时为 20s（服务端写锁档 15s，默认 10s 不够）', async () => {
    vi.useFakeTimers()
    // 网络层黑洞：永不回包，只响应 abort 信号（与 client.spec 同型桩）
    vi.stubGlobal('fetch', vi.fn((_url: string, opts?: RequestInit) =>
      new Promise<Response>((_resolve, reject) => {
        opts?.signal?.addEventListener('abort', () => {
          const err = new Error('aborted')
          err.name = 'AbortError'
          reject(err)
        })
      })))

    const pending = dataBrowserApi
      .rowsDelete('instruments', [{ instrument_id: 'rb1' }])
      .catch((error: unknown) => error)

    // 默认 10s 已过：若没有覆盖超时，此时已经被判超时
    await vi.advanceTimersByTimeAsync(API_TIMEOUT_MS + 1_000)
    let settled = false
    void pending.then(() => { settled = true })
    for (let i = 0; i < 5; i++) await Promise.resolve()
    expect(settled).toBe(false)

    // 契约：20s（15s 写锁上限 + 余量）——到点才抛 ApiTimeoutError（不是 ApiError）
    expect(DATA_BROWSER_DELETE_TIMEOUT_MS).toBe(20_000)
    await vi.advanceTimersByTimeAsync(DATA_BROWSER_DELETE_TIMEOUT_MS)
    const error = await pending
    expect(error).toBeInstanceOf(ApiTimeoutError)
    expect(error).not.toBeInstanceOf(ApiError)
  })

  it('rowsDelete 非 2xx 透传 ApiError 与 code（delete_failed / store_unavailable 是**真错误**）', async () => {
    stubFetch({ error: 'delete failed', code: 'delete_failed' }, 500)

    const error = await dataBrowserApi
      .rowsDelete('instruments', [{ instrument_id: 'rb1' }])
      .catch((caught: unknown) => caught)

    expect(error).toBeInstanceOf(ApiError)
    expect((error as ApiError).status).toBe(500)
    expect((error as ApiError).body).toEqual({ error: 'delete failed', code: 'delete_failed' })
  })

  it('rowsDelete 503 store_unavailable 原样保留 reason（不降级成 available:false）', async () => {
    stubFetch({ error: 'market db unavailable', code: 'store_unavailable', reason: 'busy' }, 503)

    const error = await dataBrowserApi
      .rowsDelete('instruments', [{ instrument_id: 'rb1' }])
      .catch((caught: unknown) => caught)

    expect(error).toBeInstanceOf(ApiError)
    expect((error as ApiError).status).toBe(503)
    expect((error as ApiError).body).toEqual({
      error: 'market db unavailable',
      code: 'store_unavailable',
      reason: 'busy',
    })
  })
})
