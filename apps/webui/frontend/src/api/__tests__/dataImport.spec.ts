import { describe, it, expect, vi, afterEach } from 'vitest'
import { ApiError } from '../client'
import { dataImportApi } from '../dataImport'

// 第三方导入端点（契约 rest §2.12.2–§2.12.5）：**路径 / 方法 / JSON body / 非 2xx**。
// 这里只断言可观察的请求与解包；失败语义到文案的映射由 composables/__tests__/importWizard.spec.ts
// 覆盖，向导交互由 components/data/__tests__/ImportWizardCard.spec.ts 覆盖。
describe('dataImportApi 导入批次端点（契约 rest §2.12.2–§2.12.5）', () => {
  afterEach(() => {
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

  it('createBatch 打 POST /api/data-import/batches，body 原样序列化（scope 显式二选一）', async () => {
    const fetchMock = stubFetch({
      batch_id: 7,
      status: 'fetching',
      created_at: '2026-12-13T08:00:00Z',
      poll_after_ms: 1000,
    })

    const result = await dataImportApi.createBatch({
      provider: 'gm',
      product_classes: ['futures'],
      exchanges: ['SHFE', 'DCE'],
      scope: { kind: 'latest' },
      mode: 'fill_gaps',
    })

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0][0]).toBe('/api/data-import/batches')
    const init = fetchMock.mock.calls[0][1] as RequestInit
    expect(init.method).toBe('POST')
    expect(init.body).toBe(JSON.stringify({
      provider: 'gm',
      product_classes: ['futures'],
      exchanges: ['SHFE', 'DCE'],
      scope: { kind: 'latest' },
      mode: 'fill_gaps',
    }))
    // 202 只表示批次已创建、取数在跑：poll_after_ms 原样解包给调用方，前端不猜间隔
    expect(result.poll_after_ms).toBe(1000)
    expect(result.status).toBe('fetching')
  })

  it('createBatch 的 trading_day 范围带日期（两个形态是两个不同的 body）', async () => {
    const fetchMock = stubFetch({ batch_id: 8, status: 'fetching', created_at: '', poll_after_ms: 500 })

    await dataImportApi.createBatch({
      provider: 'gm',
      product_classes: ['option'],
      exchanges: ['CZCE'],
      scope: { kind: 'trading_day', date: '2026-12-11' },
      mode: 'overwrite',
    })

    const body = JSON.parse((fetchMock.mock.calls[0][1] as RequestInit).body as string) as {
      scope: unknown
    }
    expect(body.scope).toEqual({ kind: 'trading_day', date: '2026-12-11' })
  })

  it('listBatches 打 GET /api/data-import/batches?limit=N（恢复在途批次用）', async () => {
    const fetchMock = stubFetch({ batches: [] })

    const result = await dataImportApi.listBatches(5)

    expect(fetchMock.mock.calls[0][0]).toBe('/api/data-import/batches?limit=5')
    expect((fetchMock.mock.calls[0][1] as RequestInit).method).toBeUndefined()
    expect(result.batches).toEqual([])
  })

  it('getBatch 打 GET /api/data-import/batches/{id}，预览原样解包（ready 时才带 preview）', async () => {
    const fetchMock = stubFetch({
      batch: {
        batch_id: 7,
        provider: 'gm',
        status: 'ready',
        mode: 'fill_gaps',
        request: { product_classes: ['futures'], exchanges: ['SHFE'], scope: { kind: 'latest' } },
        created_at: '',
        updated_at: '',
        summary: null,
        failure: null,
        skipped: { virtual_contract: 659 },
      },
      preview: {
        insert: 1,
        fill: 2,
        unchanged: 3,
        reject: 4,
        fill_fields: [{ column: 'contract_size', rows: 2 }],
        reject_reasons: [{ code: 'field_invalid', field: 'price_tick', rows: 4 }],
        rejects: [{ instrument_id: 'MA601', reason: 'invalid field: price_tick' }],
        market_version: 'mv-1',
        computed_at: '2026-12-13T08:00:00Z',
      },
    })

    const result = await dataImportApi.getBatch(7)

    expect(fetchMock.mock.calls[0][0]).toBe('/api/data-import/batches/7')
    expect(result.preview?.market_version).toBe('mv-1')
    expect(result.preview?.reject_reasons[0].code).toBe('field_invalid')
    // 映射期跳过统计是 batch 级字段（契约 §2.12.3），按原样透传给界面
    expect(result.batch.skipped).toEqual({ virtual_contract: 659 })
  })

  it('commitBatch 打 POST …/commit，body 必带 market_version（契约 §2.12.4）', async () => {
    const fetchMock = stubFetch({
      batch_id: 7,
      status: 'committed',
      summary: { insert: 1, fill: 2, unchanged: 3, reject: 4 },
      committed_at: '2026-12-13T08:05:00Z',
    })

    const result = await dataImportApi.commitBatch(7, { market_version: 'mv-1' })

    expect(fetchMock.mock.calls[0][0]).toBe('/api/data-import/batches/7/commit')
    const init = fetchMock.mock.calls[0][1] as RequestInit
    expect(init.method).toBe('POST')
    expect(init.body).toBe(JSON.stringify({ market_version: 'mv-1' }))
    expect(result.status).toBe('committed')
    expect(result.summary?.unchanged).toBe(3)
  })

  it('cancelBatch 打 POST …/cancel（无 body），解包 discarded_rows', async () => {
    const fetchMock = stubFetch({ batch_id: 7, status: 'discarded', discarded_rows: 360 })

    const result = await dataImportApi.cancelBatch(7)

    expect(fetchMock.mock.calls[0][0]).toBe('/api/data-import/batches/7/cancel')
    const init = fetchMock.mock.calls[0][1] as RequestInit
    expect(init.method).toBe('POST')
    expect(init.body).toBeUndefined()
    expect(result.discarded_rows).toBe(360)
  })

  it('非 2xx 抛 ApiError 并保留 status / code（三种失败语义靠 code 区分）', async () => {
    stubFetch({ error: 'commit result unconfirmed', code: 'commit_unconfirmed' }, 504)
    const unconfirmed = await dataImportApi
      .commitBatch(7, { market_version: 'mv-1' })
      .catch((error: unknown) => error)
    expect(unconfirmed).toBeInstanceOf(ApiError)
    expect((unconfirmed as ApiError).status).toBe(504)
    expect((unconfirmed as ApiError).body).toMatchObject({ code: 'commit_unconfirmed' })

    stubFetch({ error: 'batch is being processed', code: 'batch_busy', status: 'fetching', poll_after_ms: 1000 }, 409)
    const busy = await dataImportApi.getBatch(7).catch((error: unknown) => error)
    expect(busy).toBeInstanceOf(ApiError)
    expect((busy as ApiError).body).toMatchObject({ code: 'batch_busy' })
  })
})
