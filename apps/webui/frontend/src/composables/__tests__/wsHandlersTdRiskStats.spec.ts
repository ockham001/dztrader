import { describe, it, expect, vi, beforeEach } from 'vitest'
import { setActivePinia, createPinia } from 'pinia'

// 捕获 wsHandlers 注册的处理函数（不启动真实 WS 连接）：本套只验证
// `data_changed{scope:"td"}` 会重拉合规统计（契约 webui-ws §2.3/§5 第 10 条 / #587）。
// 父单统计的同形接线在 wsHandlersTdStats.spec.ts；两份分开是因为它们消费不同端点，
// 一处漂移不应被另一处的断言掩盖。
const registered = new Map<string, (payload: never, instanceId?: string) => void>()

vi.mock('@/composables/wsClient', () => ({
  registerHandler: (type: string, handler: (payload: never, instanceId?: string) => void) => {
    registered.set(type, handler)
  },
  useWebSocket: () => ({ connectionState: { value: 'connected' } }),
}))

vi.mock('@/api/td', () => ({
  tdApi: { getRiskStats: vi.fn() },
}))

// 模块级副作用：import 即注册（与 main.ts 的真实加载路径一致）
await import('@/composables/wsHandlers')
import { useTdRiskStatsStore, __resetTdRiskStatsSchedulerForTests } from '@/stores/tdRiskStats'

function dispatch(payload: unknown): void {
  const handler = registered.get('data_changed')
  if (!handler) throw new Error('no handler registered for data_changed')
  handler(payload as never)
}

function riskStatsResponse(tradingDay: string, orderCount: number) {
  return {
    available: true as const,
    trading_day: tradingDay,
    online_accounts: ['acc_a'],
    accounts: [{
      account_id: 'acc_a',
      order_count: orderCount,
      cancel_count: 0,
      duplicate_open_count: 0,
      duplicate_close_count: 0,
      duplicate_cancel_count: 0,
    }],
    totals: {
      order_count: orderCount,
      cancel_count: 0,
      duplicate_open_count: 0,
      duplicate_close_count: 0,
      duplicate_cancel_count: 0,
    },
  }
}

describe('wsHandlers · data_changed{scope:"td"} 重拉合规统计（#587 契约 webui-ws §2.3/§5 第 10 条）',
  () => {
    beforeEach(() => {
      setActivePinia(createPinia())
      __resetTdRiskStatsSchedulerForTests()
      vi.useFakeTimers()
      vi.resetAllMocks()
    })

    it('scope=td：合规统计 store 收到一次 handleDataChanged（无参）', () => {
      const handle = vi.spyOn(useTdRiskStatsStore(), 'handleDataChanged').mockResolvedValue()

      dispatch({ scope: 'td' })

      expect(handle).toHaveBeenCalledTimes(1)
      expect(handle).toHaveBeenCalledWith()
      vi.useRealTimers()
    })

    it('其他 scope 不触碰合规统计（只走原有分支）', () => {
      const handle = vi.spyOn(useTdRiskStatsStore(), 'handleDataChanged').mockResolvedValue()

      dispatch({ scope: 'market_sources' })

      expect(handle).not.toHaveBeenCalled()
      vi.useRealTimers()
    })

    it('重拉后写入新基线（接线真的到达 store，不只是 spy 被调用）', async () => {
      const { tdApi } = await import('@/api/td')
      vi.mocked(tdApi.getRiskStats).mockResolvedValue(riskStatsResponse('20261204', 7))
      const store = useTdRiskStatsStore()
      // 先初始化，handleDataChanged 在未挂载时不产生流量（store 语义）
      await store.init()

      vi.mocked(tdApi.getRiskStats).mockResolvedValue(riskStatsResponse('20261205', 2))
      dispatch({ scope: 'td' })
      await vi.advanceTimersByTimeAsync(0)

      expect(tdApi.getRiskStats).toHaveBeenCalledTimes(2)
      expect(store.tradingDay).toBe('20261205')
      expect(store.totals?.order_count).toBe(2)
      vi.useRealTimers()
    })
  })
