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

// ============================================================================
// 按账户即时清行（#749 / ADR 0079 决策 2 补全面）
// 登出 / 删除 / 会话失效后，残留行必须立即消失——不等 `data_changed{scope:"td"}` → reset。
// 清行不是基线重置：不宣告空态、不触发重拉、不作废在途响应（写回处过滤）。
// ============================================================================

/** 两账户行（默认 acc_a 两行、acc_b 一行，sort_key 与 order_id 对齐便于断言顺序） */
function twoAccountRow(orderId: number, accountId: string, seq = orderId, date = '20261009'): TestRow {
  return {
    account_id: accountId,
    date,
    order_id: orderId,
    seq,
    sort_key: `k-${String(orderId).padStart(6, '0')}`,
  }
}

/** 实时形态的 store（不注入 scope、消费 WS 事件：与委托/成交 store 同形） */
function realtimeStore() {
  const fetch = vi.fn<(query: unknown) => Promise<TdListResponse<TestRow>>>()
  const store = createTdListStore<TestRow>({
    fetch: fetch as unknown as TdListStoreConfig<TestRow>['fetch'],
    eventType: 'td_order_report',
    keyOf: item => item.order_id,
    capacity: 100,
  })
  return { store, fetch }
}

describe('tdListStore · clearAccount 按账户即时清行（#749 / ADR 0079 决策 2）', () => {
  it('只清目标账户的行：其它账户行、交易日、初始化/错误态不变，且不触发 REST', async () => {
    const { store, fetch } = realtimeStore()
    fetch.mockResolvedValue(listResponse([
      twoAccountRow(3, 'acc_a'),
      twoAccountRow(2, 'acc_b'),
      twoAccountRow(1, 'acc_a'),
    ], { trading_day: '20261009', online_accounts: ['acc_a', 'acc_b'] }))
    await store.init()
    expect(store.rows.value.map(item => item.order_id)).toEqual([3, 2, 1])

    store.clearAccount('acc_a')

    expect(store.rows.value.map(item => `${item.account_id}/${item.order_id}`)).toEqual(['acc_b/2'])
    expect(store.tradingDay.value).toBe('20261009')
    expect(store.initialized.value).toBe(true)
    expect(store.error.value).toBeNull()
    expect(store.isEmpty.value).toBe(false)
    // 清行不制造基线流量（下一次基线由既有重置触发负责）
    expect(fetch).toHaveBeenCalledTimes(1)
    store.dispose()
  })

  it('onlineAccounts / accountFilter 同步收窄，筛选状态机不被破坏', async () => {
    const { store, fetch } = realtimeStore()
    fetch.mockResolvedValue(listResponse([
      twoAccountRow(2, 'acc_a'),
      twoAccountRow(1, 'acc_b'),
    ], { online_accounts: ['acc_a', 'acc_b'] }))
    await store.init()
    expect(store.onlineAccounts.value).toEqual(['acc_a', 'acc_b'])
    expect([...store.accountFilter.value]).toEqual(['acc_a', 'acc_b'])

    store.clearAccount('acc_a')

    expect(store.onlineAccounts.value).toEqual(['acc_b'])
    expect(store.accountFilter.value.has('acc_a')).toBe(false)
    expect([...store.accountFilter.value]).toEqual(['acc_b'])
    // 未改过筛选 = 全选：有效账户收敛到剩余全集（不会变成「全选空集」）
    expect(store.effectiveAccounts.value).toEqual(['acc_b'])
    expect(store.allAccountsSelected.value).toBe(true)
    store.dispose()
  })

  it('清行后 isEmpty 仍按 available && error === null && rows.length === 0 计算（不宣告空态）', async () => {
    const { store, fetch } = realtimeStore()
    // 降级态：清行不得把降级改写成「无数据」
    fetch.mockResolvedValue({ available: false, reason: 'busy' })
    await store.init()
    store.clearAccount('acc_a')
    expect(store.available.value).toBe(false)
    expect(store.isEmpty.value).toBe(false)

    // 可用但请求失败态：error 非 null 同样不是「无数据」
    const failed = realtimeStore()
    failed.fetch.mockRejectedValue(new Error('boom'))
    await failed.store.init()
    failed.store.clearAccount('acc_a')
    expect(failed.store.error.value).toBe('boom')
    expect(failed.store.isEmpty.value).toBe(false)

    // 只有「可用 + 无错误 + 已无行」三条件同时成立才是空态；清空最后一个账户后该条件自然成立
    const healthy = realtimeStore()
    healthy.fetch.mockResolvedValue(listResponse([twoAccountRow(1, 'acc_a')]))
    await healthy.store.init()
    expect(healthy.store.isEmpty.value).toBe(false)
    healthy.store.clearAccount('acc_a')
    expect(healthy.store.available.value).toBe(true)
    expect(healthy.store.error.value).toBeNull()
    expect(healthy.store.isEmpty.value).toBe(true)
    store.dispose()
    failed.store.dispose()
    healthy.store.dispose()
  })

  it('水位被清：重登后小 seq 的新业务键不触发「数据重置→整表重拉」', async () => {
    const { store, fetch } = realtimeStore()
    fetch.mockResolvedValue(listResponse([
      twoAccountRow(2, 'acc_a', 20),
      twoAccountRow(1, 'acc_b', 20),
    ], { online_accounts: ['acc_a', 'acc_b'] }))
    await store.init()
    const callsBefore = fetch.mock.calls.length

    store.clearAccount('acc_a')
    // acc_a 原水位 20；若水位未清，seq=3 的新业务键会被判成 seq 回退 → 清空并重拉基线
    store.applyRowEvent(twoAccountRow(3, 'acc_a', 3))
    // 等 10Hz 批量窗口把增量写进列表（本仓口径：vi.waitFor，不用墙钟 sleep）
    await vi.waitFor(() => expect(
      store.rows.value.some(item => item.account_id === 'acc_a' && item.order_id === 3)).toBe(true))

    expect(fetch).toHaveBeenCalledTimes(callsBefore)
    store.dispose()
  })

  it('空串 no-op：不抛错、不改任何状态', async () => {
    const { store, fetch } = realtimeStore()
    fetch.mockResolvedValue(listResponse([twoAccountRow(1, 'acc_a')]))
    await store.init()
    const snapshot = JSON.stringify({
      rows: store.rows.value,
      online: store.onlineAccounts.value,
      filter: [...store.accountFilter.value],
    })

    expect(() => store.clearAccount('')).not.toThrow()

    expect(JSON.stringify({
      rows: store.rows.value,
      online: store.onlineAccounts.value,
      filter: [...store.accountFilter.value],
    })).toBe(snapshot)
    expect(fetch).toHaveBeenCalledTimes(1)
    store.dispose()
  })

  it('幂等：对已清除的账户重复调用不改变状态、不报错', async () => {
    const { store, fetch } = realtimeStore()
    fetch.mockResolvedValue(listResponse([twoAccountRow(1, 'acc_a')]))
    await store.init()
    store.clearAccount('acc_a')
    const snapshot = JSON.stringify({ rows: store.rows.value, online: store.onlineAccounts.value })

    store.clearAccount('acc_a')

    expect(JSON.stringify({ rows: store.rows.value, online: store.onlineAccounts.value })).toBe(snapshot)
    store.dispose()
  })

  it('未初始化时调用安全（不抛错、不发请求），已入队的 WS 增量也不写回', async () => {
    const { store, fetch } = realtimeStore()
    // dispose 之前已入队但尚未批量刷新的增量：清行后不得在批量 flush 时写回
    store.applyRowEvent(twoAccountRow(1, 'acc_a'))
    store.applyRowEvent(twoAccountRow(2, 'acc_b'))

    expect(() => store.clearAccount('acc_a')).not.toThrow()
    // 等批量窗口刷一次：acc_a 已入队的增量被清掉、acc_b 的正常写回
    await vi.waitFor(() => expect(
      store.rows.value.map(item => `${item.account_id}/${item.order_id}`)).toEqual(['acc_b/2']))

    expect(store.initialized.value).toBe(false)
    expect(fetch).not.toHaveBeenCalled()
    store.dispose()
  })

  it('清除之后到达的 WS 增量照常写回（新事实，不误伤重登后的新行）', async () => {
    const { store, fetch } = realtimeStore()
    fetch.mockResolvedValue(listResponse([twoAccountRow(1, 'acc_a')]))
    await store.init()

    store.clearAccount('acc_a')
    store.applyRowEvent(twoAccountRow(9, 'acc_a', 30))
    // 只有「清除前发出的响应」才是陈旧快照；清除后的增量不是——否则重登后的新行会被吃掉
    await vi.waitFor(() => expect(
      store.rows.value.map(item => `${item.account_id}/${item.order_id}`)).toEqual(['acc_a/9']))

    expect(fetch).toHaveBeenCalledTimes(1)
    store.dispose()
  })

  it('在途首页响应返回后被清账户的行不复活（清除前发出的陈旧快照）', async () => {
    const { store, fetch } = realtimeStore()
    const inflight = deferred<TdListResponse<TestRow>>()
    fetch.mockReturnValueOnce(inflight.promise)

    const initial = store.init()
    // 首页响应在途时账户离开在线集合（登出 / 删 / 会话失效）
    store.clearAccount('acc_a')
    inflight.resolve(listResponse([
      twoAccountRow(2, 'acc_a'),
      twoAccountRow(1, 'acc_b'),
    ], { online_accounts: ['acc_a', 'acc_b'] }))
    await initial

    expect(store.rows.value.map(item => `${item.account_id}/${item.order_id}`)).toEqual(['acc_b/1'])
    // 在线集合也不得把已清除账户塞回来
    expect(store.onlineAccounts.value).toEqual(['acc_b'])
    store.dispose()
  })

  it('在途翻页响应返回后被清账户的行不复活', async () => {
    const { store, fetch } = realtimeStore()
    fetch.mockResolvedValueOnce(listResponse([twoAccountRow(1, 'acc_b')], { next_cursor: 'c1' }))
    await store.init()

    const stalePage = deferred<TdListResponse<TestRow>>()
    fetch.mockReturnValueOnce(stalePage.promise)
    store.prefetchIfNeeded(0)
    await vi.waitFor(() => expect(fetch).toHaveBeenCalledTimes(2))

    store.clearAccount('acc_a')
    stalePage.resolve(listResponse([twoAccountRow(2, 'acc_a')]))
    await vi.waitFor(() => expect(store.loadingMore.value).toBe(false))

    expect(store.rows.value.map(item => `${item.account_id}/${item.order_id}`)).toEqual(['acc_b/1'])
    store.dispose()
  })

  it('清除之后发出的基线响应重新列出该账户 = 已回到在线集合（重登）→ 行照常写回', async () => {
    const { store, fetch } = realtimeStore()
    fetch.mockResolvedValueOnce(listResponse([twoAccountRow(1, 'acc_a')]))
    await store.init()
    store.clearAccount('acc_a')
    expect(store.rows.value).toEqual([])

    // 重登后由既有重置触发（data_changed / td_recent / 页面挂载）重拉基线
    fetch.mockResolvedValueOnce(listResponse([
      twoAccountRow(2, 'acc_a', 40),
      twoAccountRow(3, 'acc_b', 41),
    ], { online_accounts: ['acc_a', 'acc_b'] }))
    await store.resetAndReload()

    expect(store.rows.value.map(item => `${item.account_id}/${item.order_id}`)).toEqual(['acc_b/3', 'acc_a/2'])
    expect(store.onlineAccounts.value).toEqual(['acc_a', 'acc_b'])
    store.dispose()
  })

  it('清行不递增请求代次：在途响应照常写回其它账户的行（清行不是作用域切换）', async () => {
    const { store, fetch } = realtimeStore()
    const inflight = deferred<TdListResponse<TestRow>>()
    fetch.mockReturnValueOnce(inflight.promise)

    const initial = store.init()
    store.clearAccount('acc_a')
    inflight.resolve(listResponse([twoAccountRow(1, 'acc_b')]))
    await initial

    expect(store.rows.value.map(item => `${item.account_id}/${item.order_id}`)).toEqual(['acc_b/1'])
    // 代次未变 → finally 正常收尾（未被当作旧作用域丢弃）
    expect(store.initialized.value).toBe(true)
    expect(store.loading.value).toBe(false)
    store.dispose()
  })
})

// ===== #1370：preserveOrder（服务端排序页保持响应源顺序；缺省 false 保持旧 sort_key 降序合并）=====
describe('tdListStore · preserveOrder 服务端排序合并（#1370）', () => {
  it('preserveOrder: () => true：首屏与翻页按源顺序合并，不被 sort_key 重排', async () => {
    const { store, fetch } = historyStore(
      { date: '20261009', accounts: ['acc_a'] },
      { preserveOrder: () => true },
    )
    // 服务端按 sort 返回顺序 [2, 1]；sort_key 却是升序（按默认降序合并会重排成 [1, 2]）
    fetch.mockResolvedValueOnce(listResponse([
      { ...row(2), sort_key: 'k-000001' },
      { ...row(1), sort_key: 'k-000002' },
    ], { next_cursor: 'c1' }))
    await store.init()
    expect(store.rows.value.map(item => item.order_id)).toEqual([2, 1])

    // 翻页行 sort_key 更大仍按 incoming 顺序追加在已加载行之后
    fetch.mockResolvedValueOnce(listResponse([
      { ...row(4), sort_key: 'k-000009' },
      { ...row(3), sort_key: 'k-000008' },
    ]))
    store.prefetchIfNeeded(0)
    await vi.waitFor(() => expect(fetch).toHaveBeenCalledTimes(2))
    expect(store.rows.value.map(item => item.order_id)).toEqual([2, 1, 4, 3])
    store.dispose()
  })

  it('preserveOrder 缺省（false）：维持既有 sort_key 降序合并', async () => {
    const { store, fetch } = historyStore()
    fetch.mockResolvedValueOnce(listResponse([row(1), row(2)]))
    await store.init()
    // row(1)/row(2) 的 sort_key 是 k-000001/k-000002 → 默认降序 [2, 1]
    expect(store.rows.value.map(item => item.order_id)).toEqual([2, 1])
    store.dispose()
  })

  it('preserveOrder 动态开关：排序激活保留源顺序；取消排序后回默认 sort_key 合并', async () => {
    const sorted = ref(true)
    const { store, fetch } = historyStore(
      { date: '20261009', accounts: ['acc_a'] },
      { preserveOrder: () => sorted.value },
    )
    fetch.mockResolvedValueOnce(listResponse([
      { ...row(1), sort_key: 'k-000001' },
      { ...row(2), sort_key: 'k-000002' },
    ]))
    await store.init()
    expect(store.rows.value.map(item => item.order_id)).toEqual([1, 2])

    // 取消排序（新首页请求不带 sort/dir）：回默认 sort_key 降序合并
    sorted.value = false
    fetch.mockResolvedValueOnce(listResponse([
      { ...row(1), sort_key: 'b' },
      { ...row(2), sort_key: 'a' },
      { ...row(3), sort_key: 'c' },
    ]))
    await store.resetAndReload()
    expect(store.rows.value.map(item => item.order_id)).toEqual([3, 1, 2])
    store.dispose()
  })
})

// ===== #1371：仪表盘委托实时 store 的服务端排序查询参数（setSortQuery）=====
describe('tdListStore · 服务端排序查询参数 setSortQuery（#1371）', () => {
  it('缺省不设排序：请求不出现 sort / dir 键；设置后首屏与翻页请求携带 sort/dir', async () => {
    const { store, fetch } = historyStore({ date: '20261009', accounts: ['acc_a'] })
    fetch.mockResolvedValueOnce(listResponse([row(2), row(1)], { next_cursor: 'c1' }))
    await store.init()
    const first = fetch.mock.calls[0][0] as Record<string, unknown>
    expect('sort' in first).toBe(false)
    expect('dir' in first).toBe(false)
    expect(first).toEqual({ limit: 200, date: '20261009', accounts: undefined })

    // 预置排序（不重拉）：下一次首页 / 翻页请求带 sort / dir
    await store.setSortQuery({ sort: 'time', dir: 'asc' }, { reload: false })
    expect(fetch).toHaveBeenCalledTimes(1)
    fetch.mockResolvedValueOnce(listResponse([row(1)], { next_cursor: 'c2' }))
    await store.resetAndReload()
    expect(fetch).toHaveBeenLastCalledWith({
      limit: 200, date: '20261009', accounts: undefined, sort: 'time', dir: 'asc',
    })
    fetch.mockResolvedValueOnce(listResponse([row(4)]))
    store.prefetchIfNeeded(0)
    await vi.waitFor(() => expect(fetch).toHaveBeenCalledTimes(3))
    expect(fetch).toHaveBeenLastCalledWith({
      limit: 200, cursor: 'c2', date: '20261009', accounts: undefined, sort: 'time', dir: 'asc',
    })
    store.dispose()
  })

  it('排序切换 = 新查询作用域：setSortQuery 默认清旧行、丢游标从首页重拉；取消排序后请求不带 sort/dir', async () => {
    const { store, fetch } = historyStore({ date: '20261009', accounts: ['acc_a'] })
    fetch.mockResolvedValueOnce(listResponse([row(2), row(1)], { next_cursor: 'c1' }))
    await store.init()
    expect(store.nextCursor.value).toBe('c1')

    fetch.mockResolvedValueOnce(listResponse([row(1), row(3)]))
    await store.setSortQuery({ sort: 'status', dir: 'desc' })
    expect(fetch).toHaveBeenCalledTimes(2)
    expect(fetch).toHaveBeenLastCalledWith({
      limit: 200, date: '20261009', accounts: undefined, sort: 'status', dir: 'desc',
    })
    expect(store.nextCursor.value).toBeNull()
    expect(store.rows.value.map(item => item.order_id)).toEqual([3, 1])

    // 取消排序：回默认请求（无 sort/dir 键）
    fetch.mockResolvedValueOnce(listResponse([row(2), row(1)]))
    await store.setSortQuery({})
    const query = fetch.mock.calls[fetch.mock.calls.length - 1]![0] as Record<string, unknown>
    expect('sort' in query).toBe(false)
    expect('dir' in query).toBe(false)
    expect(store.rows.value.map(item => item.order_id)).toEqual([2, 1])
    store.dispose()
  })

  it('规范化：无 sort 的 dir 被忽略；同值不重复重拉；reload:false 只改状态', async () => {
    const { store, fetch } = historyStore({ date: '20261009', accounts: ['acc_a'] })
    fetch.mockResolvedValue(listResponse([row(1)]))
    await store.init()
    expect(fetch).toHaveBeenCalledTimes(1)

    await store.setSortQuery({ dir: 'desc' }, { reload: false })
    fetch.mockResolvedValueOnce(listResponse([row(1)]))
    await store.resetAndReload()
    const noSort = fetch.mock.calls[fetch.mock.calls.length - 1]![0] as Record<string, unknown>
    expect('sort' in noSort).toBe(false)
    expect('dir' in noSort).toBe(false)
    expect(fetch).toHaveBeenCalledTimes(2)

    await store.setSortQuery({ sort: 'price', dir: 'asc' }, { reload: false })
    expect(fetch).toHaveBeenCalledTimes(2)
    await store.setSortQuery({ sort: 'price', dir: 'asc' })
    expect(fetch).toHaveBeenCalledTimes(2)
    fetch.mockResolvedValueOnce(listResponse([row(2)]))
    await store.setSortQuery({ sort: 'price', dir: 'desc' })
    expect(fetch).toHaveBeenCalledTimes(3)
    expect(fetch).toHaveBeenLastCalledWith({
      limit: 200, date: '20261009', accounts: undefined, sort: 'price', dir: 'desc',
    })
    store.dispose()
  })

  it('实时实例（无 scope）同样透传 sort/dir（仪表盘委托实时 store 的窗口请求）', async () => {
    const fetch = vi.fn()
    const store = createTdListStore<TestRow>({
      fetch: fetch as unknown as TdListStoreConfig<TestRow>['fetch'],
      eventType: 'td_order_report',
      keyOf: item => item.order_id,
      capacity: 100,
    })
    fetch.mockResolvedValue(listResponse([row(1)]))
    await store.setSortQuery({ sort: 'time', dir: 'desc' }, { reload: false })
    await store.init()
    expect(fetch).toHaveBeenCalledWith({
      limit: 200, accounts: undefined, sort: 'time', dir: 'desc',
    })
    store.dispose()
  })
})
