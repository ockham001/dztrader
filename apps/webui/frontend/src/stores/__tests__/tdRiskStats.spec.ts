import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { setActivePinia, createPinia } from 'pinia'
import {
  TD_RISK_STATS_POLL_INTERVAL_MS,
  __resetTdRiskStatsSchedulerForTests,
  __setTdRiskStatsSchedulerForTests,
  useTdRiskStatsStore,
} from '../tdRiskStats'
import { tdApi } from '@/api/td'
import type { TdRiskStatsCounters } from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: { getRiskStats: vi.fn() },
}))

/** 五值夹具：期望值全部来自契约 rest §2.9.14 口径手算，不与被测实现互相推导 */
function counters(overrides: Partial<TdRiskStatsCounters> = {}): TdRiskStatsCounters {
  return {
    order_count: 5,
    cancel_count: 2,
    duplicate_open_count: 1,
    duplicate_close_count: 0,
    duplicate_cancel_count: 0,
    ...overrides,
  }
}

/** 可用信封（契约 rest §2.9.14） */
function riskResponse(overrides: Record<string, unknown> = {}) {
  return {
    available: true as const,
    trading_day: '20261204',
    online_accounts: ['acc_a'],
    accounts: [{ account_id: 'acc_a', ...counters() }],
    totals: counters(),
    ...overrides,
  }
}

/**
 * 可控轮询调度器：记录回调与延迟，由测试显式 tick。
 * 与受测常量解耦——轮询间隔用 spec 的字面量语义（≤1Hz）在「注入调度器承接轮询」用例里判，
 * 而不是用被测常量自证。
 */
function controllableScheduler(): {
  scheduler: { set: (cb: () => void, delayMs: number) => unknown; clear: (h: unknown) => void }
  callbacks: Array<() => void>
  delays: number[]
  cleared: unknown[]
} {
  const callbacks: Array<() => void> = []
  const delays: number[] = []
  const cleared: unknown[] = []
  return {
    callbacks,
    delays,
    cleared,
    scheduler: {
      set: (callback, delayMs) => {
        callbacks.push(callback)
        delays.push(delayMs)
        return callbacks.length
      },
      clear: (handle) => { cleared.push(handle) },
    },
  }
}

describe('useTdRiskStatsStore · REST 基线与轮询（契约 rest §2.9.14 / webui-ws §5 第 10 条）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    __resetTdRiskStatsSchedulerForTests()
    vi.useFakeTimers()
    vi.resetAllMocks()
  })
  afterEach(() => {
    vi.useRealTimers()
    __resetTdRiskStatsSchedulerForTests()
  })

  it('init 拉一次基线并写入五值/账户明细/交易日', async () => {
    vi.mocked(tdApi.getRiskStats).mockResolvedValue(riskResponse())
    const store = useTdRiskStatsStore()

    await store.init()

    expect(tdApi.getRiskStats).toHaveBeenCalledTimes(1)
    expect(tdApi.getRiskStats).toHaveBeenCalledWith()
    expect(store.totals).toEqual(counters())
    expect(store.accounts).toHaveLength(1)
    expect(store.accounts[0].account_id).toBe('acc_a')
    expect(store.onlineAccounts).toEqual(['acc_a'])
    expect(store.tradingDay).toBe('20261204')
    expect(store.available).toBe(true)
    expect(store.degradedReason).toBeNull()
    expect(store.initialized).toBe(true)
    expect(store.error).toBeNull()
    expect(store.hasData).toBe(true)
    expect(store.noOnlineAccounts).toBe(false)
    expect(store.awaitingAccountData).toBe(false)
  })

  it('init 后按注入调度器的间隔反复轮询（≤1Hz，不依赖真实定时器）', async () => {
    const { scheduler, callbacks, delays } = controllableScheduler()
    __setTdRiskStatsSchedulerForTests(scheduler)
    vi.mocked(tdApi.getRiskStats).mockResolvedValue(riskResponse())
    const store = useTdRiskStatsStore()

    await store.init()
    expect(callbacks).toHaveLength(1)
    // 契约 webui-ws §5 第 10 条：与列表批量刷新同节流 ≤1Hz
    expect(delays[0]).toBe(1_000)

    vi.mocked(tdApi.getRiskStats).mockResolvedValueOnce(riskResponse({
      totals: counters({ order_count: 9, cancel_count: 4 }),
    }))
    callbacks[0]()
    await vi.advanceTimersByTimeAsync(0)

    expect(tdApi.getRiskStats).toHaveBeenCalledTimes(2)
    expect(store.totals?.order_count).toBe(9)
    expect(store.totals?.cancel_count).toBe(4)
    // 每次轮询后重新排下一次（单句柄，不叠加）
    expect(callbacks).toHaveLength(2)
  })

  it('轮询间隔常量 = 1s（契约 webui-ws §5 第 10 条「≤1Hz」的落地值）', () => {
    expect(TD_RISK_STATS_POLL_INTERVAL_MS).toBe(1_000)
  })

  it('重叠请求：晚到的旧响应不覆盖新基线（日切后不把上一交易日写回）', async () => {
    const pending: Array<(value: unknown) => void> = []
    vi.mocked(tdApi.getRiskStats).mockImplementation(() => new Promise((resolve) => {
      pending.push(resolve as (value: unknown) => void)
    }) as never)
    const store = useTdRiskStatsStore()

    const slow = store.refresh() // 旧基线（20261204）
    const fresh = store.refresh() // 日切后的新基线（20261205）

    pending[1](riskResponse({
      trading_day: '20261205',
      totals: counters({ order_count: 2, cancel_count: 0 }),
    }))
    await fresh
    expect(store.tradingDay).toBe('20261205')
    expect(store.totals?.order_count).toBe(2)

    // 旧请求晚到：不得覆盖已写入的新基线
    pending[0](riskResponse())
    await slow
    expect(store.tradingDay).toBe('20261205')
    expect(store.totals?.order_count).toBe(2)
    store.dispose()
  })

  it('dispose 停轮询：离开页面后不再请求', async () => {
    vi.mocked(tdApi.getRiskStats).mockResolvedValue(riskResponse())
    const store = useTdRiskStatsStore()
    await store.init()
    expect(tdApi.getRiskStats).toHaveBeenCalledTimes(1)

    store.dispose()
    await vi.advanceTimersByTimeAsync(60_000)

    expect(tdApi.getRiskStats).toHaveBeenCalledTimes(1)
  })

  it('dispose 后在途响应被丢弃（不写已卸载的 store）', async () => {
    let resolve: (value: unknown) => void = () => {}
    vi.mocked(tdApi.getRiskStats).mockImplementation(() => new Promise((r) => {
      resolve = r as (value: unknown) => void
    }) as never)
    const store = useTdRiskStatsStore()
    const inFlight = store.refresh()
    store.dispose()
    resolve(riskResponse())
    await inFlight
    expect(store.totals).toBeNull()
  })
})

describe('useTdRiskStatsStore · 降级与「没有数据」语义（契约 rest §2.9.14 / §2.9.8）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    __resetTdRiskStatsSchedulerForTests()
    vi.useFakeTimers()
    vi.resetAllMocks()
  })
  afterEach(() => {
    vi.useRealTimers()
    __resetTdRiskStatsSchedulerForTests()
  })

  it('available:false = 降级：保留旧值，不清零、不伪造 0', async () => {
    vi.mocked(tdApi.getRiskStats).mockResolvedValueOnce(riskResponse())
    const store = useTdRiskStatsStore()
    await store.init()
    expect(store.totals?.order_count).toBe(5)

    vi.mocked(tdApi.getRiskStats).mockResolvedValueOnce({
      available: false as const,
      reason: 'not_ready' as const,
    })
    await store.refresh()

    expect(store.available).toBe(false)
    expect(store.degradedReason).toBe('not_ready')
    // 计数器未就绪 ≠ 当日 0 笔：旧值必须保留（契约 webui-ws §5 第 13 条）
    expect(store.totals?.order_count).toBe(5)
    expect(store.accounts).toHaveLength(1)
    expect(store.degradedText).toContain('暂不可用')
    store.dispose()
  })

  it('HTTP 失败：记录 error 且保留旧值与可用性（不编造降级原因）', async () => {
    vi.mocked(tdApi.getRiskStats).mockResolvedValueOnce(riskResponse())
    const store = useTdRiskStatsStore()
    await store.init()

    vi.mocked(tdApi.getRiskStats).mockRejectedValueOnce(new Error('boom'))
    await store.refresh()

    expect(store.error).toBe('boom')
    expect(store.available).toBe(true)
    expect(store.totals?.order_count).toBe(5)
    store.dispose()
  })

  it('老网关/无状态帧：accounts 为空时不是「0 笔」而是等待数据（awaitingAccountData）', async () => {
    // 契约 §2.9.14：从未收到状态帧的账户不出现在 accounts 里——totals 是 0 但不可展示为事实
    vi.mocked(tdApi.getRiskStats).mockResolvedValue(riskResponse({
      online_accounts: ['acc_a'],
      accounts: [],
      totals: counters({
        order_count: 0, cancel_count: 0, duplicate_open_count: 0,
        duplicate_close_count: 0, duplicate_cancel_count: 0,
      }),
    }))
    const store = useTdRiskStatsStore()
    await store.init()

    expect(store.hasData).toBe(true)
    expect(store.noOnlineAccounts).toBe(false)
    expect(store.awaitingAccountData).toBe(true)
    expect(store.countersOf('acc_a')).toBeNull()
    store.dispose()
  })

  it('无在线账户：trading_day 为 null、noOnlineAccounts 为 true', async () => {
    vi.mocked(tdApi.getRiskStats).mockResolvedValue(riskResponse({
      trading_day: null,
      online_accounts: [],
      accounts: [],
      totals: counters({
        order_count: 0, cancel_count: 0, duplicate_open_count: 0,
        duplicate_close_count: 0, duplicate_cancel_count: 0,
      }),
    }))
    const store = useTdRiskStatsStore()
    await store.init()

    expect(store.tradingDay).toBeNull()
    expect(store.noOnlineAccounts).toBe(true)
    expect(store.awaitingAccountData).toBe(false)
    store.dispose()
  })

  it('countersOf 按账户取计数（无该账户 = null，不伪造 0）', async () => {
    vi.mocked(tdApi.getRiskStats).mockResolvedValue(riskResponse({
      online_accounts: ['acc_a', 'acc_b'],
      accounts: [
        { account_id: 'acc_a', ...counters({ order_count: 3 }) },
        { account_id: 'acc_b', ...counters({ order_count: 1, cancel_count: 1 }) },
      ],
    }))
    const store = useTdRiskStatsStore()
    await store.init()

    expect(store.countersOf('acc_a')?.order_count).toBe(3)
    expect(store.countersOf('acc_b')?.cancel_count).toBe(1)
    expect(store.countersOf('acc_missing')).toBeNull()
    store.dispose()
  })
})

describe('useTdRiskStatsStore · data_changed 失效重拉（契约 webui-ws §2.3/§5 第 10 条）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    __resetTdRiskStatsSchedulerForTests()
    vi.useFakeTimers()
    vi.resetAllMocks()
  })
  afterEach(() => {
    vi.useRealTimers()
    __resetTdRiskStatsSchedulerForTests()
  })

  it('未初始化（页面未挂载）不产生流量', async () => {
    vi.mocked(tdApi.getRiskStats).mockResolvedValue(riskResponse())
    const store = useTdRiskStatsStore()
    await store.handleDataChanged()
    expect(tdApi.getRiskStats).not.toHaveBeenCalled()
  })

  it('初始化后清空旧值并立即重拉（不把上一交易日数字留在屏幕）', async () => {
    vi.mocked(tdApi.getRiskStats).mockResolvedValueOnce(riskResponse())
    const store = useTdRiskStatsStore()
    await store.init()

    vi.mocked(tdApi.getRiskStats).mockResolvedValueOnce(riskResponse({
      trading_day: '20261205',
      totals: counters({ order_count: 0, cancel_count: 0 }),
    }))
    await store.handleDataChanged()

    expect(tdApi.getRiskStats).toHaveBeenCalledTimes(2)
    expect(store.tradingDay).toBe('20261205')
    expect(store.totals?.order_count).toBe(0)
    store.dispose()
  })

  it('dispose 后 data_changed 不产生流量', async () => {
    vi.mocked(tdApi.getRiskStats).mockResolvedValue(riskResponse())
    const store = useTdRiskStatsStore()
    await store.init()
    store.dispose()

    await store.handleDataChanged()
    expect(tdApi.getRiskStats).toHaveBeenCalledTimes(1)
  })
})
