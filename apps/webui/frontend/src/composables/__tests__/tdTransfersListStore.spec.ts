import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { ref } from 'vue'
import { createTdTransfersListStore } from '../tdTransfersListStore'
import type { TdListQuery, TdListResponse, TdListScope } from '../tdListStore'
import { TD_RETRY_BASE_DELAY_MS } from '../tdListStore'
import type { TdTransferSerialRow } from '@/types/api'

/**
 * 转账流水历史列表的 REST-only 游标 store（#935；契约 rest §2.9.20）。
 * 覆盖：首屏请求形状、游标翻页、作用域/筛选变化重置游标、降级/错误/空态互斥、退避重试、
 * 请求代次守卫与 dispose 后停流量。
 */
function row(overrides: Partial<TdTransferSerialRow> = {}): TdTransferSerialRow {
  return {
    account_id: 'acc_a',
    date: '20261009',
    time: 34200,
    direction: 'in',
    amount: 1000,
    status: 'valid',
    ext: {
      trade_code: '202001',
      bank_account: '6222020200112233',
      plate_serial: 123,
      bank_serial: 'B001',
      future_serial: 456,
      error_msg: '',
    },
    ...overrides,
  }
}

function listResponse(
  items: TdTransferSerialRow[] = [],
  overrides: Partial<Extract<TdListResponse<TdTransferSerialRow>, { available: true }>> = {},
): TdListResponse<TdTransferSerialRow> {
  return {
    available: true,
    trading_day: '20261009',
    online_accounts: ['acc_a'],
    items,
    next_cursor: null,
    ...overrides,
  }
}

function deferred<T>(): { promise: Promise<T>; resolve: (value: T) => void } {
  let resolve: (value: T) => void = () => {}
  const promise = new Promise<T>(res => { resolve = res })
  return { promise, resolve }
}

function makeStore(
  scope: TdListScope = { date: '20261009', accounts: ['acc_a', 'acc_b'] },
) {
  const fetch = vi.fn<(query: TdListQuery) => Promise<TdListResponse<TdTransferSerialRow>>>()
  const scopeRef = ref<TdListScope>(scope)
  const store = createTdTransfersListStore({ fetch, scope: scopeRef })
  return { store, fetch, scopeRef }
}

describe('tdTransfersListStore · 首屏与游标分页（契约 rest §2.9.20）', () => {
  beforeEach(() => {
    vi.useFakeTimers()
    vi.resetAllMocks()
  })
  afterEach(() => {
    vi.useRealTimers()
  })

  it('首屏请求形状：limit=200 / date / accounts undefined（全选不传 accounts）', async () => {
    const { store, fetch } = makeStore()
    fetch.mockResolvedValue(listResponse([row()]))

    await store.init()

    expect(fetch).toHaveBeenCalledTimes(1)
    expect(fetch).toHaveBeenCalledWith({ limit: 200, date: '20261009', accounts: undefined })
    expect(store.rows.value).toHaveLength(1)
    expect(store.tradingDay.value).toBe('20261009')
    expect(store.loading.value).toBe(false)
    expect(store.initialized.value).toBe(true)
    expect(store.available.value).toBe(true)
    expect(store.error.value).toBeNull()
    expect(store.nextCursor.value).toBeNull()
    store.dispose()
  })

  it('游标翻页：首页无 cursor、下一页带 next_cursor、null 停止且不重复请求', async () => {
    const { store, fetch } = makeStore()
    fetch.mockResolvedValueOnce(listResponse([row({ time: 100 })], { next_cursor: 'c1' }))
    await store.init()
    expect(fetch).toHaveBeenCalledWith({ limit: 200, date: '20261009', accounts: undefined })

    fetch.mockResolvedValueOnce(listResponse([row({ time: 200 })]))
    store.prefetchIfNeeded(0)
    await vi.waitFor(() => expect(fetch).toHaveBeenCalledTimes(2))

    expect(fetch).toHaveBeenLastCalledWith({
      limit: 200,
      cursor: 'c1',
      date: '20261009',
      accounts: undefined,
    })
    expect(store.rows.value.map(item => item.time)).toEqual([100, 200])
    expect(store.nextCursor.value).toBeNull()

    // next_cursor=null 后停止：再触发预取不产生新请求
    store.prefetchIfNeeded(0)
    await Promise.resolve()
    expect(fetch).toHaveBeenCalledTimes(2)
    store.dispose()
  })

  it('同一时刻只允许一个翻页请求（loadingMore 守卫）', async () => {
    const { store, fetch } = makeStore()
    fetch.mockResolvedValueOnce(listResponse([row()], { next_cursor: 'c1' }))
    await store.init()

    const pending = deferred<TdListResponse<TdTransferSerialRow>>()
    fetch.mockReturnValueOnce(pending.promise)
    void store.loadMore()
    void store.loadMore()
    expect(store.loadingMore.value).toBe(true)
    expect(fetch).toHaveBeenCalledTimes(2)

    pending.resolve(listResponse([row({ time: 1 })]))
    await vi.waitFor(() => expect(store.loadingMore.value).toBe(false))
    expect(store.rows.value).toHaveLength(2)
    store.dispose()
  })

  it('距底部未到阈值不预取；接近底部才预取', async () => {
    const { store, fetch } = makeStore()
    const many = Array.from({ length: 100 }, (_, index) => row({ time: index }))
    fetch.mockResolvedValueOnce(listResponse(many, { next_cursor: 'c1' }))
    await store.init()

    store.prefetchIfNeeded(10)
    await Promise.resolve()
    expect(fetch).toHaveBeenCalledTimes(1)

    fetch.mockResolvedValueOnce(listResponse([]))
    store.prefetchIfNeeded(70)
    await vi.waitFor(() => expect(fetch).toHaveBeenCalledTimes(2))
    expect(fetch).toHaveBeenLastCalledWith({
      limit: 200,
      cursor: 'c1',
      date: '20261009',
      accounts: undefined,
    })
    store.dispose()
  })

  it('作用域变化（date / accounts）：丢弃旧游标、清空旧行、从首页重拉', async () => {
    const { store, fetch } = makeStore()
    fetch.mockResolvedValueOnce(listResponse([row()], { next_cursor: 'c1' }))
    await store.init()
    expect(store.nextCursor.value).toBe('c1')

    fetch.mockResolvedValueOnce(
      listResponse([row({ date: '20261008', time: 9 })], { trading_day: '20261008' }))
    await store.setScope({ date: '20261008', accounts: ['acc_a', 'acc_b'] })

    const lastQuery = fetch.mock.calls[fetch.mock.calls.length - 1]![0]
    expect(lastQuery).toEqual({ limit: 200, date: '20261008', accounts: undefined })
    expect('cursor' in lastQuery).toBe(false)
    expect(store.nextCursor.value).toBeNull()
    expect(store.rows.value.map(item => item.time)).toEqual([9])
    expect(store.tradingDay.value).toBe('20261008')
    store.dispose()
  })

  it('账户筛选 setAccountFilter / selectAllAccounts：重拉首页且参数正确', async () => {
    const { store, fetch } = makeStore()
    fetch.mockResolvedValueOnce(listResponse([row()], { next_cursor: 'c1' }))
    await store.init()

    fetch.mockResolvedValueOnce(listResponse([row({ account_id: 'acc_b' })]))
    await store.setAccountFilter(['acc_b'])
    expect(fetch).toHaveBeenLastCalledWith({
      limit: 200,
      date: '20261009',
      accounts: ['acc_b'],
    })
    expect(store.allAccountsSelected.value).toBe(false)
    expect(store.effectiveAccounts.value).toEqual(['acc_b'])
    expect(store.nextCursor.value).toBeNull()

    fetch.mockResolvedValueOnce(listResponse([row()]))
    await store.selectAllAccounts()
    expect(fetch).toHaveBeenLastCalledWith({
      limit: 200,
      date: '20261009',
      accounts: undefined,
    })
    expect(store.allAccountsSelected.value).toBe(true)
    store.dispose()
  })

  it('请求代次守卫：旧作用域的迟到响应不覆盖新作用域的数据', async () => {
    const { store, fetch } = makeStore()
    const first = deferred<TdListResponse<TdTransferSerialRow>>()
    const second = deferred<TdListResponse<TdTransferSerialRow>>()
    fetch.mockReturnValueOnce(first.promise).mockReturnValueOnce(second.promise)

    const initial = store.init()
    const switched = store.setScope({ date: '20261008', accounts: ['acc_a', 'acc_b'] })

    second.resolve(listResponse([row({ date: '20261008', time: 1 })]))
    await switched
    first.resolve(listResponse([row({ date: '20261009', time: 9 })]))
    await initial

    expect(store.rows.value.map(item => item.time)).toEqual([1])
    expect(store.loading.value).toBe(false)
    store.dispose()
  })
})

describe('tdTransfersListStore · 状态互斥与退避重试', () => {
  beforeEach(() => {
    vi.useFakeTimers()
    vi.resetAllMocks()
  })
  afterEach(() => {
    vi.useRealTimers()
  })

  it('空态：items=[] 且 available 时 isEmpty=true；首屏在途由 loading 标记（组件优先展示加载中）', async () => {
    const { store, fetch } = makeStore()
    const pending = deferred<TdListResponse<TdTransferSerialRow>>()
    fetch.mockReturnValueOnce(pending.promise)
    const loading = store.init()
    expect(store.loading.value).toBe(true)

    pending.resolve(listResponse([]))
    await loading
    expect(store.loading.value).toBe(false)
    expect(store.available.value).toBe(true)
    expect(store.error.value).toBeNull()
    expect(store.isEmpty.value).toBe(true)
    store.dispose()
  })

  it('降级（available:false）：不当作空态，展示统一降级文案，并自动退避重试', async () => {
    const { store, fetch } = makeStore()
    fetch.mockResolvedValueOnce({ available: false, reason: 'busy' })
    await store.init()

    expect(store.available.value).toBe(false)
    expect(store.degradedReason.value).toBe('busy')
    expect(store.degradedText.value).toContain('交易库繁忙')
    expect(store.error.value).toBeNull()
    expect(store.isEmpty.value).toBe(false)
    expect(store.rows.value).toEqual([])

    fetch.mockResolvedValueOnce(listResponse([row()]))
    await vi.advanceTimersByTimeAsync(TD_RETRY_BASE_DELAY_MS)
    await vi.waitFor(() => expect(fetch).toHaveBeenCalledTimes(2))
    expect(store.available.value).toBe(true)
    expect(store.degradedText.value).toBe('')
    expect(store.rows.value).toHaveLength(1)
    store.dispose()
  })

  it('错误态：error 非空、isEmpty=false、不显示降级文案，并自动退避重试', async () => {
    const { store, fetch } = makeStore()
    fetch.mockRejectedValueOnce(new Error('network down'))
    await store.init()

    expect(store.error.value).toBe('network down')
    expect(store.available.value).toBe(true)
    expect(store.degradedText.value).toBe('')
    expect(store.isEmpty.value).toBe(false)

    fetch.mockResolvedValueOnce(listResponse([row()]))
    await vi.advanceTimersByTimeAsync(TD_RETRY_BASE_DELAY_MS)
    await vi.waitFor(() => expect(fetch).toHaveBeenCalledTimes(2))
    expect(store.error.value).toBeNull()
    expect(store.rows.value).toHaveLength(1)
    store.dispose()
  })

  it('翻页降级（第二页 available:false）：进降级态、不用空态冒充，并自动退避重试首页', async () => {
    const { store, fetch } = makeStore()
    fetch.mockResolvedValueOnce(listResponse([row()], { next_cursor: 'c1' }))
    await store.init()

    fetch.mockResolvedValueOnce({ available: false, reason: 'open_failed' })
    await store.loadMore()
    expect(store.available.value).toBe(false)
    expect(store.degradedReason.value).toBe('open_failed')
    expect(store.error.value).toBeNull()
    expect(store.isEmpty.value).toBe(false)
    expect(store.nextCursor.value).toBeNull()
    expect(store.rows.value).toHaveLength(1)
    expect(store.loadingMore.value).toBe(false)

    fetch.mockResolvedValueOnce(listResponse([row()]))
    await vi.advanceTimersByTimeAsync(TD_RETRY_BASE_DELAY_MS)
    await vi.waitFor(() => expect(fetch).toHaveBeenCalledTimes(3))
    expect(store.available.value).toBe(true)
    expect(store.degradedText.value).toBe('')
    expect(store.rows.value).toHaveLength(1)
    store.dispose()
  })

  it('翻页失败（HTTP/网络错误）：error 非空、保留已加载行、isEmpty=false，并自动退避重试', async () => {
    const { store, fetch } = makeStore()
    fetch.mockResolvedValueOnce(listResponse([row()], { next_cursor: 'c1' }))
    await store.init()

    fetch.mockRejectedValueOnce(new Error('network down'))
    await store.loadMore()
    expect(store.error.value).toBe('network down')
    expect(store.available.value).toBe(true)
    expect(store.isEmpty.value).toBe(false)
    expect(store.rows.value).toHaveLength(1)
    expect(store.loadingMore.value).toBe(false)

    fetch.mockResolvedValueOnce(listResponse([row()]))
    await vi.advanceTimersByTimeAsync(TD_RETRY_BASE_DELAY_MS)
    await vi.waitFor(() => expect(fetch).toHaveBeenCalledTimes(3))
    expect(store.error.value).toBeNull()
    expect(store.rows.value).toHaveLength(1)
    store.dispose()
  })

  it('dispose 后不再请求、不再重试', async () => {
    const { store, fetch } = makeStore()
    fetch.mockResolvedValueOnce({ available: false, reason: 'not_found' })
    await store.init()
    expect(fetch).toHaveBeenCalledTimes(1)

    store.dispose()
    await vi.advanceTimersByTimeAsync(60_000)
    expect(fetch).toHaveBeenCalledTimes(1)

    // 卸载后任何入口都不再发请求
    await store.resetAndReload()
    await store.loadMore()
    store.prefetchIfNeeded(0)
    await vi.advanceTimersByTimeAsync(60_000)
    expect(fetch).toHaveBeenCalledTimes(1)
  })
})
