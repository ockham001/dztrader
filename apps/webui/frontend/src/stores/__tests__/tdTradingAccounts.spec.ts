import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { setActivePinia, createPinia } from 'pinia'
import { useTdTradingAccountsStore } from '../tdTradingAccounts'
// 退避口径的唯一来源是共享定时器（委托/成交/持仓/资金同一份），测试从那里取常量。
import { TD_RETRY_BASE_DELAY_MS } from '@/composables/tdListStore'
import { tdApi } from '@/api/td'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { useToastStore } from '@/stores/toast'
import type { TdState, TdStatusPayload, TdTradingAccountRow } from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: { getTradingAccounts: vi.fn(), refreshTradingAccount: vi.fn() },
}))

/**
 * 资金 store 用例（契约 rest §2.9.1/§2.9.2/§2.9.4/§2.9.8，契约 webui-ws §2.5/§5）。
 *
 * 与委托/成交/持仓的关键差异在此被逐条固定：
 * - **不分页**：单请求拿全量账户（`next_cursor` 恒 null，非 null 也不跟随）；
 * - 一笔 = 一个仪表盘账户范围内的账户（#792 / ADR 0079 Amend：含未登录 / 网关进程未运行的
 *   账户的最后快照或 `has_data:false` 占位行；信封 `online_accounts` 仍是 Ready 集合），
 *   整体替换而不是有界窗口合并；
 * - 业务键 = account_id，`has_data:false` 行是有效数据（不能被「资金字段全 null」筛掉）；
 * - 同账户 seq **严格回退** = 数据重置 → 清空重拉基线；相等 = 重复消息忽略。
 */
function account(overrides: Partial<TdTradingAccountRow> = {}): TdTradingAccountRow {
  return {
    account_id: 'acc_a',
    date: '20260808',
    has_data: true,
    balance: 100_000,
    available: 85_000,
    frozen: 0,
    commission: 12.5,
    margin: 15_000,
    withdraw_quota: 80_000,
    deposit: 0,
    withdraw: 0,
    seq: 10,
    ...overrides,
  }
}

/** 无资金记录的账户行（has_data:false；date/seq/资金字段全 null，契约 rest §2.9.4） */
function emptyAccount(overrides: Partial<TdTradingAccountRow> = {}): TdTradingAccountRow {
  return account({
    date: null,
    has_data: false,
    balance: null,
    available: null,
    frozen: null,
    commission: null,
    margin: null,
    withdraw_quota: null,
    deposit: null,
    withdraw: null,
    seq: null,
    ...overrides,
  })
}

/** 可用信封（契约 rest §2.9.2，与持仓/委托/成交同形；资金端点 next_cursor 恒 null） */
function listResponse(items: TdTradingAccountRow[], overrides: Record<string, unknown> = {}) {
  return {
    available: true as const,
    trading_day: '20260808',
    online_accounts: ['acc_a'],
    items,
    next_cursor: null,
    ...overrides,
  }
}

/**
 * 最小状态帧（状态镜像注入用）：离线判据 `isTdAccountReady` 只读 `state`，其余字段是
 * `td_status` 帧的完整结构（契约 td-status §2.1），测试用断言补齐、不造整帧。
 */
function tdStatus(state: TdState): TdStatusPayload {
  return { state } as TdStatusPayload
}

describe('useTdTradingAccountsStore · REST 基线（契约 rest §2.9.1/§2.9.2/§2.9.4）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.useFakeTimers()
    vi.resetAllMocks()
  })
  afterEach(() => {
    useTdTradingAccountsStore().dispose()
    vi.useRealTimers()
  })

  it('init 单请求拉资金基线并写入行/交易日/在线账户/聚合数', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([
      account({ account_id: 'acc_a' }),
      account({ account_id: 'acc_b', has_data: false, date: null, seq: null, balance: null }),
    ], { online_accounts: ['acc_a', 'acc_b'] }))
    const store = useTdTradingAccountsStore()

    await store.init()

    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(1)
    expect(store.rows).toHaveLength(2)
    expect(store.tradingDay).toBe('20260808')
    expect(store.onlineAccounts).toEqual(['acc_a', 'acc_b'])
    expect(store.available).toBe(true)
    expect(store.isEmpty).toBe(false)
    // 资金行数 = 仪表盘账户范围账户数（无记录账户也占一行；#792 起「在线数」由视图按
    // 状态镜像从行派生，store 只给分母）
    expect(store.totalAccounts).toBe(2)
  })

  it('行按 account_id 升序，且 has_data:false 的无记录账户不被筛掉', async () => {
    // 故意乱序返回：前端按服务端顺序归一，而不是「信任到达顺序」
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse(
      [
        account({ account_id: 'acc_b', seq: 11 }),
        emptyAccount({ account_id: 'acc_c' }),
        account({ account_id: 'acc_a', seq: 10 }),
      ],
      { online_accounts: ['acc_a', 'acc_b', 'acc_c'] }))
    const store = useTdTradingAccountsStore()

    await store.init()

    expect(store.rows.map(row => row.account_id)).toEqual(['acc_a', 'acc_b', 'acc_c'])
    const noData = store.rows[2]
    expect(noData.has_data).toBe(false)
    expect(noData.date).toBeNull()
    expect(noData.seq).toBeNull()
    expect(noData.balance).toBeNull()
  })

  it('端点不分页：即使返回非 null 的 next_cursor 也只请求一次（不无限翻页）', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(
      listResponse([account()], { next_cursor: 'should-be-ignored' }))
    const store = useTdTradingAccountsStore()

    await store.init()

    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(1)
    expect(store.rows).toHaveLength(1)
  })

  it('成功读到空基线：isEmpty=true（与降级/请求失败区分）', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([]))
    const store = useTdTradingAccountsStore()

    await store.init()

    expect(store.isEmpty).toBe(true)
    expect(store.available).toBe(true)
    expect(store.rows).toEqual([])
  })

  it('基线整体替换：REST 没返回的账户行被丢弃（不保留幽灵资金卡）', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValueOnce(listResponse([
      account({ account_id: 'acc_a' }),
      account({ account_id: 'acc_b' }),
    ]))
    const store = useTdTradingAccountsStore()
    await store.init()
    expect(store.rows).toHaveLength(2)

    vi.mocked(tdApi.getTradingAccounts).mockResolvedValueOnce(listResponse([
      account({ account_id: 'acc_a' }),
    ]))
    await store.loadBaseline()

    expect(store.rows.map(row => row.account_id)).toEqual(['acc_a'])
  })

  it('请求失败：记 error、保留已有行、不冒充「无数据」空态', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([account()]))
    const store = useTdTradingAccountsStore()
    await store.init()

    vi.mocked(tdApi.getTradingAccounts).mockRejectedValue(new Error('HTTP 500'))
    await store.loadBaseline()

    expect(store.error).toBe('HTTP 500')
    expect(store.rows).toHaveLength(1)
    expect(store.isEmpty).toBe(false)
  })
})

describe('useTdTradingAccountsStore · 绝对态 WS 合并（契约 webui-ws §5 第 8 条）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.useFakeTimers()
    vi.resetAllMocks()
  })
  afterEach(() => {
    useTdTradingAccountsStore().dispose()
    vi.useRealTimers()
  })

  async function storeWithBaseline(
    items: TdTradingAccountRow[] = [],
    overrides: Record<string, unknown> = {},
  ): Promise<ReturnType<typeof useTdTradingAccountsStore>> {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse(items, overrides))
    const store = useTdTradingAccountsStore()
    await store.init()
    return store
  }

  it('业务键 account_id 覆盖：同键 seq 大者胜', async () => {
    const store = await storeWithBaseline([account({ seq: 10, balance: 100 })])

    store.applyTradingAccountEvent(account({ seq: 12, balance: 200 }))

    expect(store.rows).toHaveLength(1)
    expect(store.rows[0].seq).toBe(12)
    expect(store.rows[0].balance).toBe(200)
  })

  it('seq 相等 = 重复消息忽略：不覆盖、不触发重拉', async () => {
    const store = await storeWithBaseline([account({ seq: 10, balance: 100 })])

    store.applyTradingAccountEvent(account({ seq: 10, balance: 999 }))
    await vi.advanceTimersByTimeAsync(0)

    expect(store.rows[0].balance).toBe(100)
    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(1)
  })

  it('新账户事件插入并按 account_id 升序排序，同时并入在线集合', async () => {
    const store = await storeWithBaseline(
      [account({ account_id: 'acc_b', seq: 10 })], { online_accounts: ['acc_b'] })

    store.applyTradingAccountEvent(account({ account_id: 'acc_a', seq: 11 }))

    expect(store.rows.map(row => row.account_id)).toEqual(['acc_a', 'acc_b'])
    expect(store.onlineAccounts).toEqual(['acc_a', 'acc_b'])
  })

  it('同账户 seq 严格回退 = 数据重置：清空并重拉基线', async () => {
    const store = await storeWithBaseline([account({ seq: 50, balance: 500 })])
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValueOnce(
      listResponse([account({ seq: 2, balance: 1 })]))

    // 回退事件（seq 5 < 已见水位 50）= 进程重启/库重置；不得把 seq 5 写进面板
    store.applyTradingAccountEvent(account({ seq: 5, balance: 99 }))
    await vi.advanceTimersByTimeAsync(0)

    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(2)
    expect(store.rows[0].seq).toBe(2)
    expect(store.rows[0].balance).toBe(1)
  })

  it('空 account_id / 缺失 seq 的事件被忽略（坏行不让 store 抛错）', async () => {
    const store = await storeWithBaseline([account({ seq: 10 })])

    store.applyTradingAccountEvent(account({ account_id: '', seq: 20 }))
    store.applyTradingAccountEvent(account({ seq: null }))
    await vi.advanceTimersByTimeAsync(0)

    expect(store.rows[0].seq).toBe(10)
    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(1)
  })

  it('降级期间 WS 事件照常合并（不丢增量）', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue({ available: false, reason: 'busy' })
    const store = useTdTradingAccountsStore()
    await store.init()

    store.applyTradingAccountEvent(account({ seq: 42, balance: 321 }))

    expect(store.rows.map(row => row.account_id)).toEqual(['acc_a'])
    expect(store.rows[0].balance).toBe(321)
    expect(store.available).toBe(false)
  })
})

describe('useTdTradingAccountsStore · 重置触发（td_recent / data_changed）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.useFakeTimers()
    vi.resetAllMocks()
  })
  afterEach(() => {
    useTdTradingAccountsStore().dispose()
    vi.useRealTimers()
  })

  async function initialized(): Promise<ReturnType<typeof useTdTradingAccountsStore>> {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([
      account({ seq: 10, balance: 100 }),
    ]))
    const store = useTdTradingAccountsStore()
    await store.init()
    return store
  }

  it('td_recent 认领 td_trading_account 事件并重拉基线（其他类型事件忽略）', async () => {
    const store = await initialized()
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValueOnce(listResponse([
      account({ seq: 12, balance: 200 }),
    ]))

    store.applyRecent({
      events: [
        { type: 'td_trading_account', data: account({ seq: 12, balance: 200 }) },
        // 委托事件不属资金 store，忽略
        { type: 'td_order_report', data: { order_id: 1 } },
      ],
    })
    await vi.advanceTimersByTimeAsync(0)

    // 契约 webui-ws §5 第 7 条：补发有界，不能替代基线 → 必须重拉
    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(2)
    expect(store.rows[0].seq).toBe(12)
    expect(store.rows[0].balance).toBe(200)
  })

  it('td_recent 先并入补发：基线重拉失败时保留增量与旧行（不丢不空屏）', async () => {
    const store = await initialized()
    vi.mocked(tdApi.getTradingAccounts).mockRejectedValueOnce(new Error('HTTP 503'))

    store.applyRecent({
      events: [{ type: 'td_trading_account', data: account({ seq: 12, balance: 200 }) }],
    })
    await vi.advanceTimersByTimeAsync(0)

    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(2)
    expect(store.error).toBe('HTTP 503')
    // 补发事件按同键 seq 大者胜并入，没有被失望的重拉清掉
    expect(store.rows[0].seq).toBe(12)
    expect(store.rows[0].balance).toBe(200)
  })

  it('td_recent 空事件（无补发）也走基线重拉并回到基线数据（#1234）', async () => {
    const store = await initialized()
    // 断线重连后建连补发环可能为空：空 events 不是「无信号」，基线仍须重拉
    store.applyRecent({ events: [] })
    await vi.advanceTimersByTimeAsync(0)

    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(2)
    expect(store.rows.map(row => row.account_id)).toEqual(['acc_a'])
    expect(store.error).toBeNull()
  })

  it('data_changed{scope:"td"} → 先清空再重拉基线', async () => {
    const store = await initialized()
    let rowsAtReloadRequest: number | null = null
    vi.mocked(tdApi.getTradingAccounts).mockImplementationOnce(async () => {
      // 请求发起时旧行必须已被清空（清空重拉，不残留旧账户集合/旧锚点日）
      rowsAtReloadRequest = store.rows.length
      return listResponse([account({ seq: 20, balance: 300 })])
    })

    await store.handleDataChanged('td')

    expect(rowsAtReloadRequest).toBe(0)
    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(2)
    expect(store.rows[0].seq).toBe(20)
  })

  it('非 td scope 不触发资金重拉', async () => {
    const store = await initialized()

    await store.handleDataChanged('market_sources')
    await vi.advanceTimersByTimeAsync(0)

    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(1)
  })

  it('未初始化时 td_recent / data_changed 不发起请求（页面未打开不产生基线流量）', async () => {
    const store = useTdTradingAccountsStore()

    store.applyRecent({ events: [{ type: 'td_trading_account', data: account() }] })
    await store.handleDataChanged('td')
    await vi.advanceTimersByTimeAsync(0)

    expect(tdApi.getTradingAccounts).not.toHaveBeenCalled()
  })
})

describe('useTdTradingAccountsStore · 降级（契约 rest §2.9.8 / webui-ws §5 第 13 条）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.useFakeTimers()
    vi.resetAllMocks()
  })
  afterEach(() => {
    useTdTradingAccountsStore().dispose()
    vi.useRealTimers()
  })

  it('available:false → 降级态 + 原因，不用 0 冒充资金数据', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue({ available: false, reason: 'not_found' })
    const store = useTdTradingAccountsStore()

    await store.init()

    expect(store.available).toBe(false)
    expect(store.degradedReason).toBe('not_found')
    expect(store.rows).toEqual([])
    expect(store.isEmpty).toBe(false)
    expect(store.degradedText).toContain('交易数据')
  })

  it('降级后按退避重试，恢复后回到可用态', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue({ available: false, reason: 'busy' })
    const store = useTdTradingAccountsStore()
    await store.init()
    expect(store.available).toBe(false)

    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([account()]))
    await vi.advanceTimersByTimeAsync(TD_RETRY_BASE_DELAY_MS)

    expect(store.available).toBe(true)
    expect(store.degradedReason).toBeNull()
    expect(store.rows).toHaveLength(1)
    expect(store.degradedText).toBe('')
  })

  it('卸载再挂载（dispose → init）后重新武装退避并从首档重试', async () => {
    // 首轮挂载即降级：重试一次后 attempt 升到 1，下一档退避 = 2×base
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue({ available: false, reason: 'busy' })
    const store = useTdTradingAccountsStore()
    await store.init()
    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(1)
    await vi.advanceTimersByTimeAsync(TD_RETRY_BASE_DELAY_MS)
    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(2)
    // 第二档是 2×base：只推进 base 不应再触发（证明 attempt 确实已递增）
    await vi.advanceTimersByTimeAsync(TD_RETRY_BASE_DELAY_MS)
    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(2)

    // 卸载再挂载：新生命周期必须重新武装定时器，并把退避档位复位到首档
    store.dispose()
    await store.init()
    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(3)
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([account({ seq: 20 })]))
    // 若沿用卸载前的档位（2×base），此处只推进 base 不会重试
    await vi.advanceTimersByTimeAsync(TD_RETRY_BASE_DELAY_MS)

    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(4)
    expect(store.available).toBe(true)
    expect(store.rows[0].seq).toBe(20)
  })

  it('dispose 清空定时器（卸载页面后不再请求）', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue({ available: false, reason: 'busy' })
    const store = useTdTradingAccountsStore()
    await store.init()

    store.dispose()
    await vi.advanceTimersByTimeAsync(TD_RETRY_BASE_DELAY_MS * 10)

    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(1)
  })

  it('dispose 后重新 init：解除停用状态并重拉基线（页面重新挂载）', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([account()]))
    const store = useTdTradingAccountsStore()
    await store.init()
    store.dispose()
    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(1)

    await store.init()

    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(2)
    expect(store.rows).toHaveLength(1)
    expect(store.initialized).toBe(true)
  })
})

// ============================================================================
// 手动刷新（契约 rest §2.9.11 / webui-ws §5 第 15 条）
// ============================================================================

describe('useTdTradingAccountsStore · 手动刷新（契约 rest §2.9.11 / webui-ws §5 第 15 条）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.useFakeTimers()
    vi.resetAllMocks()
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(
      listResponse([account()], { online_accounts: ['acc_a', 'acc_b'] }))
  })
  afterEach(() => {
    useTdTradingAccountsStore().dispose()
    vi.useRealTimers()
  })

  it('状态镜像缺失时回落信封：不在在线集合的账户不发起刷新（REST 会 409；首屏防御路径）', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(
      listResponse([account(), account({ account_id: 'acc_b' })],
        { online_accounts: ['acc_a'] }))
    const store = useTdTradingAccountsStore()
    await store.init()
    // 状态镜像未到达（首屏 / 重连快照未到）= 判据回落信封 Ready 集合（#792/#801）
    expect(useTdAccountsStore().statuses).toEqual({})
    expect(await store.refreshAccount('acc_b')).toBe(false)
    expect(tdApi.refreshTradingAccount).not.toHaveBeenCalled()
    expect(store.refreshPending.acc_b).toBeFalsy()
  })

  it('状态镜像 Ready 优先于信封：信封未刷新也发起刷新（与视图 isAccountReady / fundRefreshableAccounts 同源，#792/#801）', async () => {
    vi.mocked(tdApi.refreshTradingAccount).mockResolvedValue({ ok: true })
    // 信封是状态帧之前投递的基线：Ready 集合尚未刷新、不含 acc_a
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(
      listResponse([account()], { online_accounts: [] }))
    const store = useTdTradingAccountsStore()
    await store.init()
    // 状态帧已到达（契约 td-status §3）：acc_a = Ready → 状态镜像为准，不信过期信封
    useTdAccountsStore().statuses = { acc_a: tdStatus('Ready') }

    expect(await store.refreshAccount('acc_a')).toBe(true)
    expect(tdApi.refreshTradingAccount).toHaveBeenCalledWith('acc_a')
  })

  it('状态镜像非 Ready 优先于信封：过期信封含该账户也不发起刷新（状态帧优先）', async () => {
    vi.mocked(tdApi.refreshTradingAccount).mockResolvedValue({ ok: true })
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(
      listResponse([account()], { online_accounts: ['acc_a'] }))
    const store = useTdTradingAccountsStore()
    await store.init()
    // 刚登出（状态帧已 Idle）但信封尚未重拉：信封不得盖过更新的状态帧（#792/#801）
    useTdAccountsStore().statuses = { acc_a: tdStatus('Idle') }

    expect(await store.refreshAccount('acc_a')).toBe(false)
    expect(tdApi.refreshTradingAccount).not.toHaveBeenCalled()
    expect(store.refreshPending.acc_a).toBeFalsy()
  })

  it('成功请求保持 pending，同账户新 seq 到达后清除', async () => {
    vi.mocked(tdApi.refreshTradingAccount).mockResolvedValue({ ok: true })
    const store = useTdTradingAccountsStore()
    await store.init()

    expect(await store.refreshAccount('acc_a')).toBe(true)
    expect(tdApi.refreshTradingAccount).toHaveBeenCalledWith('acc_a')
    expect(store.refreshPending.acc_a).toBe(true)

    // 同账户新 seq = 刷新生效信号（契约 webui-ws §5 第 15 条）。
    store.applyTradingAccountEvent(account({ seq: 11 }))
    expect(store.refreshPending.acc_a).toBe(false)
  })

  it('同 seq 重复事件不清 pending（清除信号必须是 seq 前进）', async () => {
    vi.mocked(tdApi.refreshTradingAccount).mockResolvedValue({ ok: true })
    const store = useTdTradingAccountsStore()
    await store.init()
    await store.refreshAccount('acc_a')
    expect(store.refreshPending.acc_a).toBe(true)
    // 重复消息（同 seq）按幂等丢弃，不构成「新 seq」信号。
    store.applyTradingAccountEvent(account({ seq: 10 }))
    expect(store.refreshPending.acc_a).toBe(true)
  })

  it('其他账户的新事件不清本账户 pending', async () => {
    vi.mocked(tdApi.refreshTradingAccount).mockResolvedValue({ ok: true })
    const store = useTdTradingAccountsStore()
    await store.init()
    await store.refreshAccount('acc_a')
    expect(store.refreshPending.acc_a).toBe(true)
    store.applyTradingAccountEvent(account({ account_id: 'acc_b', seq: 99 }))
    expect(store.refreshPending.acc_a).toBe(true)
    expect(store.refreshPending.acc_b).toBeFalsy()
  })

  it('3s 超时清除 pending 并提示「刷新超时，稍后自动更新」', async () => {
    vi.mocked(tdApi.refreshTradingAccount).mockResolvedValue({ ok: true })
    const store = useTdTradingAccountsStore()
    const toast = useToastStore()
    await store.init()

    await store.refreshAccount('acc_a')
    expect(store.refreshPending.acc_a).toBe(true)
    vi.advanceTimersByTime(2999)
    expect(store.refreshPending.acc_a).toBe(true)
    vi.advanceTimersByTime(1)
    expect(store.refreshPending.acc_a).toBe(false)
    expect(toast.items.some(item => item.message === '刷新超时，稍后自动更新')).toBe(true)
  })

  it('请求失败立即清除 pending 并提示错误', async () => {
    vi.mocked(tdApi.refreshTradingAccount).mockRejectedValue(new Error('boom'))
    const store = useTdTradingAccountsStore()
    const toast = useToastStore()
    await store.init()

    expect(await store.refreshAccount('acc_a')).toBe(false)
    expect(store.refreshPending.acc_a).toBe(false)
    expect(toast.items.some(item => item.message === 'boom')).toBe(true)
  })

  it('data_changed 重置清空 pending（不遗留旋转图标）', async () => {
    vi.mocked(tdApi.refreshTradingAccount).mockResolvedValue({ ok: true })
    const store = useTdTradingAccountsStore()
    await store.init()
    await store.refreshAccount('acc_a')
    expect(store.refreshPending.acc_a).toBe(true)
    await store.handleDataChanged('td')
    expect(store.refreshPending.acc_a).toBeFalsy()
  })
})

// ============================================================================
// 按账户即时清除（#736 / ADR 0079 决策 2：仪表盘=实时视图，只展示在线账户；
// 账户登出 / 删除 / 会话失效后，其资金行必须立即从 store 清除，不等下一次 REST 重拉）
// ============================================================================

describe('useTdTradingAccountsStore · clearAccount 按账户即时清除（#736 / ADR 0079 决策 2）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.useFakeTimers()
    vi.resetAllMocks()
  })
  afterEach(() => {
    useTdTradingAccountsStore().dispose()
    vi.useRealTimers()
  })

  /** 两账户基线（在线集合 = 两账户） */
  async function storeWithTwoAccounts(): Promise<ReturnType<typeof useTdTradingAccountsStore>> {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse(
      [account({ account_id: 'acc_a' }), account({ account_id: 'acc_b', seq: 11 })],
      { online_accounts: ['acc_a', 'acc_b'] }))
    const store = useTdTradingAccountsStore()
    await store.init()
    return store
  }

  it('只删目标账户资金行：其它账户行、交易日与初始化/错误态不变，不触发 REST', async () => {
    const store = await storeWithTwoAccounts()

    store.clearAccount('acc_a')

    expect(store.rows.map(row => row.account_id)).toEqual(['acc_b'])
    expect(store.tradingDay).toBe('20260808')
    expect(store.initialized).toBe(true)
    expect(store.error).toBeNull()
    expect(store.isEmpty).toBe(false)
    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(1)
  })

  it('同步从 onlineAccounts 移除并清刷新 pending（超时定时器一并清掉）', async () => {
    vi.mocked(tdApi.refreshTradingAccount).mockResolvedValue({ ok: true })
    const store = await storeWithTwoAccounts()
    await store.refreshAccount('acc_a')
    expect(store.refreshPending.acc_a).toBe(true)
    expect(store.onlineAccounts).toEqual(['acc_a', 'acc_b'])

    store.clearAccount('acc_a')

    expect(store.onlineAccounts).toEqual(['acc_b'])
    expect(store.refreshPending.acc_a).toBeFalsy()
    // 3s 超时定时器必须随清除释放：越过原超时点不得再弹「刷新超时」
    vi.advanceTimersByTime(4000)
    expect(useToastStore().items.some(item => item.message === '刷新超时，稍后自动更新')).toBe(false)
  })

  it('重建 maxSeq 水位：清除后同账户首帧低 seq 不被误判成数据重置', async () => {
    const store = await storeWithTwoAccounts()
    const callsBefore = vi.mocked(tdApi.getTradingAccounts).mock.calls.length
    store.clearAccount('acc_a')

    // acc_a 原水位 seq=10；若水位未随行清除，seq=3 会触发「重置→清空重拉基线」
    store.applyTradingAccountEvent(account({ account_id: 'acc_a', seq: 3, balance: 500 }))

    expect(store.rows.some(row => row.account_id === 'acc_a' && row.seq === 3)).toBe(true)
    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(callsBefore)
  })

  it('未初始化时调用安全：不抛错、不发请求、状态保持为空', () => {
    const store = useTdTradingAccountsStore()

    expect(() => store.clearAccount('acc_a')).not.toThrow()

    expect(store.rows).toEqual([])
    expect(store.onlineAccounts).toEqual([])
    expect(store.initialized).toBe(false)
    expect(tdApi.getTradingAccounts).not.toHaveBeenCalled()
  })
})
