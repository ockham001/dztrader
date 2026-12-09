import { describe, it, expect, vi } from 'vitest'
import { ref } from 'vue'
import {
  createTdListStore,
} from '../tdListStore'
import type {
  TdListResponse,
  TdListRow,
  TdListScope,
  TdListStoreConfig,
} from '../tdListStore'

/**
 * `createTdListStore` 的预先行能力（#737 AC1）：查询作用域含 `date`、账户选项可注入、
 * 可不消费 WS 事件；并保证**实时 store 行为不变**（不传 scope / eventType 的路径与 #737 前
 * 完全一致——实时回归由 `stores/__tests__/tdOrders.spec.ts` / `tdTrades.spec.ts` 守住）。
 *
 * 本套直接测工厂（不经 Vue 组件与 Pinia）：历史列表实例是**组件局部**的工厂实例（#737 §3.2）。
 */
interface TestRow extends TdListRow {
  order_id: number
}

function row(orderId: number, date = '20261009'): TestRow {
  return {
    account_id: 'acc_a',
    date,
    order_id: orderId,
    seq: orderId,
    sort_key: `k-${String(orderId).padStart(6, '0')}`,
  }
}

function listResponse(
  items: TestRow[] = [],
  overrides: Partial<TdListResponse<TestRow>> = {},
): TdListResponse<TestRow> {
  return {
    available: true,
    trading_day: '20261009',
    online_accounts: ['acc_a'],
    items,
    next_cursor: null,
    ...overrides,
  } as TdListResponse<TestRow>
}

function deferred<T>(): { promise: Promise<T>; resolve: (value: T) => void } {
  let resolve: (value: T) => void = () => {}
  const promise = new Promise<T>(res => { resolve = res })
  return { promise, resolve }
}

/** 建一份历史形态的 store（注入 scope + 无 eventType，可被单个用例覆盖） */
function historyStore(
  scope: TdListScope = { date: '20261009', accounts: ['acc_a'] },
  overrides: Partial<TdListStoreConfig<TestRow>> = {},
) {
  const fetch = vi.fn<(query: unknown) => Promise<TdListResponse<TestRow>>>()
  const scopeRef = ref<TdListScope>(scope)
  const store = createTdListStore<TestRow>({
    fetch: fetch as unknown as TdListStoreConfig<TestRow>['fetch'],
    keyOf: item => item.order_id,
    capacity: 100,
    scope: scopeRef,
    ...overrides,
  })
  return { store, fetch, scopeRef }
}

describe('tdListStore · 查询作用域 date（#737 AC：作用域含 date）', () => {
  it('注入的 date 进入请求（limit → date → accounts 编码顺序）', async () => {
    const { store, fetch } = historyStore({ date: '20261008', accounts: [] })
    fetch.mockResolvedValue(listResponse([]))

    await store.init()

    expect(fetch).toHaveBeenCalledTimes(1)
    expect(fetch).toHaveBeenCalledWith({ limit: 200, date: '20261008', accounts: undefined })
    expect(store.queryDate.value).toBe('20261008')
    store.dispose()
  })

  it('未注入作用域：请求不含 date 键（实时路径请求形状与 #737 前一致）', async () => {
    const fetch = vi.fn()
    const store = createTdListStore<TestRow>({
      fetch: fetch as unknown as TdListStoreConfig<TestRow>['fetch'],
      eventType: 'td_order_report',
      keyOf: item => item.order_id,
      capacity: 100,
    })
    fetch.mockResolvedValue(listResponse([]))

    await store.init()

    const query = fetch.mock.calls[0][0] as Record<string, unknown>
    // 必须「没有这个键」而不是 `date: undefined`：既有请求形状断言依赖这一点
    expect('date' in query).toBe(false)
    expect(query).toEqual({ limit: 200, accounts: undefined })
    expect(store.queryDate.value).toBeNull()
    store.dispose()
  })

  it('分页请求同样带 date（loadMore 不丢作用域）', async () => {
    const { store, fetch } = historyStore({ date: '20261008', accounts: [] })
    fetch.mockResolvedValueOnce(listResponse([row(2)], { next_cursor: 'c1' }))
    await store.init()

    fetch.mockResolvedValueOnce(listResponse([row(1)]))
    store.prefetchIfNeeded(0)
    await vi.waitFor(() => expect(fetch).toHaveBeenCalledTimes(2))

    expect(fetch).toHaveBeenLastCalledWith({
      limit: 200,
      cursor: 'c1',
      date: '20261008',
      accounts: undefined,
    })
    store.dispose()
  })

  it('切换作用域后丢弃旧游标、从首页按新 date 重拉', async () => {
    const { store, fetch } = historyStore({ date: '20261009', accounts: [] })
    fetch.mockResolvedValueOnce(listResponse([row(2)], { next_cursor: 'c1' }))
    await store.init()
    expect(store.nextCursor.value).toBe('c1')

    fetch.mockResolvedValueOnce(listResponse([row(1, '20261008')]))
    await store.setScope({ date: '20261008', accounts: [] })

    expect(fetch).toHaveBeenLastCalledWith({ limit: 200, date: '20261008', accounts: undefined })
    expect(store.nextCursor.value).toBeNull()
    expect(store.rows.value.map(item => item.order_id)).toEqual([1])
    store.dispose()
  })

  it('请求代次守卫：旧作用域的迟到响应不覆盖新作用域的数据', async () => {
    // 请求 A（20261009）在途时切到 20261008（请求 B）；B 先回、A 后回。
    // 没有代次守卫时 A 的响应会把 B 的列表覆盖成旧日期——快速切日期串数据。
    const { store, fetch } = historyStore({ date: '20261009', accounts: [] })
    const first = deferred<TdListResponse<TestRow>>()
    const second = deferred<TdListResponse<TestRow>>()
    fetch.mockReturnValueOnce(first.promise).mockReturnValueOnce(second.promise)

    const initial = store.init()
    const switched = store.setScope({ date: '20261008', accounts: [] })

    second.resolve(listResponse([row(1, '20261008')]))
    await switched
    first.resolve(listResponse([row(9, '20261009')]))
    await initial

    expect(store.rows.value.map(item => item.order_id)).toEqual([1])
    expect(store.queryDate.value).toBe('20261008')
    // 迟到响应的 finally 不得提前把 loading 关掉/重新打开
    expect(store.loading.value).toBe(false)
    store.dispose()
  })

  it('在途翻页被切作用域抢占：旧响应丢弃、loadingMore 复位、随后翻页仍可发出（BLOCKING-1 回归）', async () => {
    // 回归：#737 首版 loadMore 的 finally 也按 epoch 守卫跳过复位 → 切日期/切筛选/dispose
    // 抢占在途翻页后 loadingMore 永久 true，之后 loadMore/prefetchIfNeeded 永远提前返回
    // （分页永久失效）。旧响应的**写入**仍必须被 epoch 守卫拦住，两者不能捆在一起。
    const { store, fetch } = historyStore({ date: '20261009', accounts: [] })
    fetch.mockResolvedValueOnce(listResponse([row(1, '20261009')], { next_cursor: 'c1' }))
    await store.init()

    // 第 2 页在途（可控 deferred）：此刻 loadingMore = true
    const stalePage = deferred<TdListResponse<TestRow>>()
    fetch.mockReturnValueOnce(stalePage.promise)
    store.prefetchIfNeeded(0)
    await vi.waitFor(() => expect(fetch).toHaveBeenCalledTimes(2))
    expect(store.loadingMore.value).toBe(true)

    // 第 2 页返回前切日期：新作用域首屏先到（epoch 递增），旧游标响应随后才到
    fetch.mockResolvedValueOnce(listResponse([row(5, '20261008')], { next_cursor: 'c2' }))
    await store.setScope({ date: '20261008', accounts: [] })
    expect(store.rows.value.map(item => item.order_id)).toEqual([5])

    stalePage.resolve(listResponse([row(2, '20261009')]))
    await vi.waitFor(() => expect(store.loadingMore.value).toBe(false))

    // 旧响应被丢弃：列表仍是新作用域首屏，没有被旧页行覆盖
    // （请求数 3 = 首屏 + 在途旧第 2 页 + 新作用域首屏；旧响应到达不再新增请求）
    expect(store.rows.value.map(item => item.order_id)).toEqual([5])
    expect(fetch).toHaveBeenCalledTimes(3)

    // 复位后分页恢复：下一次翻页按**新作用域的游标**正常发出并写回
    fetch.mockResolvedValueOnce(listResponse([row(4, '20261008')]))
    store.prefetchIfNeeded(0)
    await vi.waitFor(() => expect(fetch).toHaveBeenCalledTimes(4))
    expect(fetch).toHaveBeenLastCalledWith({
      limit: 200,
      cursor: 'c2',
      date: '20261008',
      accounts: undefined,
    })
    expect(store.rows.value.map(item => item.order_id)).toEqual([5, 4])
    store.dispose()
  })
})

describe('tdListStore · 账户选项可注入（#737 AC：不硬绑信封 online_accounts）', () => {
  it('注入集合成为选项全集，不依赖响应里的 online_accounts', async () => {
    const { store, fetch } = historyStore({ date: '20261008', accounts: ['hist_a', 'hist_b'] })
    // 历史模式：这些账户都离线/已删除，信封在线集合为空
    fetch.mockResolvedValue(listResponse([], { online_accounts: [], trading_day: null }))

    await store.init()

    expect(store.accountOptions.value).toEqual(['hist_a', 'hist_b'])
    expect(store.allAccountsSelected.value).toBe(true)
    // 全选 = 不传 accounts（后端缺省 = 该交易日全部账户）；请求里仍然带 date
    expect(fetch).toHaveBeenCalledWith({ limit: 200, date: '20261008', accounts: undefined })
    store.dispose()
  })

  it('注入空数组是显式「无选项」，不回落信封 online_accounts', async () => {
    const { store, fetch } = historyStore({ date: '20261008', accounts: [] })
    fetch.mockResolvedValue(listResponse([], { online_accounts: ['acc_a'] }))

    await store.init()

    expect(store.accountOptions.value).toEqual([])
    expect(store.allAccountsSelected.value).toBe(true)
    store.dispose()
  })

  it('筛选与注入全集求交（不把已删除/离线账户从集合里剔掉）', async () => {
    const { store, fetch } = historyStore({ date: '20261008', accounts: ['acc_a', 'acc_gone'] })
    fetch.mockResolvedValue(listResponse([row(1)], { online_accounts: ['acc_a'] }))
    await store.init()

    fetch.mockResolvedValue(listResponse([row(1)]))
    await store.setAccountFilter(['acc_gone'])

    expect(store.effectiveAccounts.value).toEqual(['acc_gone'])
    expect(store.allAccountsSelected.value).toBe(false)
    expect(fetch).toHaveBeenLastCalledWith({
      limit: 200,
      date: '20261008',
      accounts: ['acc_gone'],
    })
    store.dispose()
  })

  it('恢复全选提交注入全集（不是信封在线集合）', async () => {
    const { store, fetch } = historyStore({ date: '20261008', accounts: ['acc_a', 'acc_gone'] })
    fetch.mockResolvedValue(listResponse([row(1)], { online_accounts: ['acc_a'] }))
    await store.init()

    fetch.mockResolvedValue(listResponse([row(1)]))
    await store.setAccountFilter(['acc_a'])
    await store.selectAllAccounts()

    expect([...store.accountFilter.value].sort()).toEqual(['acc_a', 'acc_gone'])
    store.dispose()
  })
})

describe('tdListStore · 可不消费 WS 事件（#737 AC：历史实例不接 WS）', () => {
  it('eventType 缺省：applyRowEvent 不入队、不改列表（等批量窗口也不生效）', async () => {
    const { store, fetch } = historyStore()
    fetch.mockResolvedValue(listResponse([row(1)]))
    await store.init()

    store.applyRowEvent(row(2))
    // 计入待合并队列才会在批量窗口后改列表；历史实例直接 no-op
    await new Promise(resolve => setTimeout(resolve, 150))

    expect(fetch).toHaveBeenCalledTimes(1)
    expect(store.rows.value.map(item => item.order_id)).toEqual([1])
    store.dispose()
  })

  it('eventType 缺省：applyRecent 不重拉基线（不因 td_recent 触发任何请求）', async () => {
    const { store, fetch } = historyStore()
    fetch.mockResolvedValue(listResponse([row(1)]))
    await store.init()

    store.applyRecent({
      events: [{ type: 'td_order_report', data: row(2) as unknown as Record<string, unknown> }],
    })
    await new Promise(resolve => setTimeout(resolve, 30))

    expect(fetch).toHaveBeenCalledTimes(1)
    expect(store.rows.value.map(item => item.order_id)).toEqual([1])
    store.dispose()
  })
})
