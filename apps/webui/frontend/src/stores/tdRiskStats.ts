import { defineStore } from 'pinia'
import { computed, ref } from 'vue'
import { tdApi } from '@/api/td'
import {
  createStatsPoll,
  __resetStatsPollSchedulerForTests,
  __setStatsPollSchedulerForTests,
  type StatsPollScheduler,
} from '@/composables/statsPolling'
import type {
  TdRiskStatsAccount,
  TdRiskStatsCounters,
  TdStatsDegradedReason,
} from '@/types/api'

/**
 * 合规统计 store（契约 rest §2.9.14 / #585 / ADR 0070 决策 3 / #587）。
 *
 * 职责边界与 `stores/tdStats` **同型**（同一套轮询降级语义，骨架共用
 * `composables/statsPolling`，不复制调度代码）：
 * - **无 WS 推送**：计数虽随 `td_rtn_status.ext.compliance` 推送，但本页统一走 REST 基线轮询，
 *   避免「同一数字两个来源」在页面上不一致（契约 webui-ws §5 第 10 条：统计按需轮询，≤1Hz）。
 * - **降级 = 计数器未就绪**（reason 只有 `not_ready`），**不是「当日 0 笔」**：`available:false`
 *   时绝不清零已拉到的值（不用 0 冒充数据，契约 rest §2.9.14 + §2.9.8 精神）。
 * - **`accounts` 为空 ≠ 全 0**：契约 §2.9.14 规定「从未收到状态帧 / 老网关无计数器」的账户
 *   **不出现在 accounts 里**——「没有数据」与「数据是 0」在协议上可区分，UI 据此显示占位。
 * - **重置触发**：日切（`trading_day` 变化）与 `data_changed{scope:"td"}` → 丢弃旧值后重拉，
 *   不混入上一交易日。
 * - **生命周期由视图统一管理**：本页多张卡片共享本 store，`views/RiskView.vue` 在挂载时
 *   `init()`、卸载时 `dispose()`（若每张卡片各挂一次，后挂载者的 dispose 会停掉先挂载者的
 *   轮询——`dispose()` 是页面级语义）。
 */

/** 轮询间隔（契约 webui-ws §5 第 10 条：统计无 WS 推送，按需轮询 REST，≤1Hz；与 tdStats 同值） */
export const TD_RISK_STATS_POLL_INTERVAL_MS = 1_000

/** 测试专用：注入轮询调度器（生产路径使用默认 setTimeout） */
export function __setTdRiskStatsSchedulerForTests(next: StatsPollScheduler): void {
  __setStatsPollSchedulerForTests(next)
}

/** 测试专用：恢复默认轮询调度器 */
export function __resetTdRiskStatsSchedulerForTests(): void {
  __resetStatsPollSchedulerForTests()
}

/** 降级文案（统一口径；契约 rest §2.9.14 只有 not_ready 一种原因，与 §2.9.5 同义） */
const DEGRADED_TEXT = '合规统计暂不可用，正在自动重试'

export const useTdRiskStatsStore = defineStore('tdRiskStats', () => {
  /** 当日已有合规计数上报的在线账户（契约 §2.9.14：不含「没有数据」的账户） */
  const accounts = ref<TdRiskStatsAccount[]>([])
  /** 在线账户集合（account_id 升序；空 = 无在线账户） */
  const onlineAccounts = ref<string[]>([])
  /** 五个计数的全在线账户合计；null = 还没成功拉过（组件显示占位，不显示 0） */
  const totals = ref<TdRiskStatsCounters | null>(null)
  /** 当前交易日；null = 无在线账户（契约 §2.9.14 trading_day 语义同 §2.9.5） */
  const tradingDay = ref<string | null>(null)
  /** true = 合规计数器已就绪；false = 降级（计数器未就绪） */
  const available = ref(true)
  /** 降级原因；非降级时为 null */
  const degradedReason = ref<TdStatsDegradedReason | null>(null)
  /** 是否已发起过首次请求（区分「加载中」与「还没拉过」） */
  const initialized = ref(false)
  /** HTTP 失败信息（保留旧值，不清零） */
  const error = ref<string | null>(null)

  /**
   * REST 基线轮询（共享骨架）。响应判别（契约 rest §2.9.14）：
   * - `available:true` → 五个计数 / 账户明细 / 交易日整对象替换（计数器不是列表，没有可增量
   *   合并的行，因此不会混入上一交易日）；
   * - `available:false` → 进降级态，**保留旧值**（计数器未就绪 ≠ 当日 0 笔）；
   * - HTTP 失败 → 记录 error，保留旧值与上一次 available（不清零、不编造降级原因）。
   */
  const poll = createStatsPoll({
    intervalMs: TD_RISK_STATS_POLL_INTERVAL_MS,
    fetch: () => tdApi.getRiskStats(),
    apply(response) {
      if (response.available === false) {
        available.value = false
        degradedReason.value = response.reason
        error.value = null
        return
      }
      available.value = true
      degradedReason.value = null
      error.value = null
      tradingDay.value = response.trading_day
      onlineAccounts.value = response.online_accounts
      accounts.value = response.accounts
      totals.value = response.totals
    },
    onError(e) {
      error.value = e instanceof Error ? e.message : String(e)
    },
    onSettled() {
      initialized.value = true
    },
  })

  /** 降级提示文案（可用时为空串；统一降级提示条的唯一文案来源） */
  const degradedText = computed<string>(() => (available.value ? '' : DEGRADED_TEXT))

  /** 是否有计数器数据可展示（false = 还没拉过 / HTTP 失败且无旧值） */
  const hasData = computed<boolean>(() => totals.value !== null)

  /** 没有任何在线账户（契约 §2.9.14：trading_day 为 null 即无在线账户） */
  const noOnlineAccounts = computed<boolean>(() => onlineAccounts.value.length === 0)

  /**
   * 计数为 0 但**没有任何账户上报数据**（有在线账户、尚未收到状态帧 / 老网关无计数器）。
   * 这不是「今天 0 笔」，UI 必须显示占位而不是 0（契约 §2.9.14 账户口径）。
   */
  const awaitingAccountData = computed<boolean>(
    () => hasData.value && !noOnlineAccounts.value && accounts.value.length === 0,
  )

  /**
   * 计数可展示（三个条件缺一不可）：
   * - 未被降级（降级时保留旧值，但旧值不是当前值，不能继续展示成事实）；
   * - 已拉到过基线（`hasData`）；
   * - 账户确实上报过计数（`!awaitingAccountData`）。
   *
   * 把「能不能显示数字」的判断收敛到 store 一处：统计卡与预警卡各自重写一遍
   * `available && hasData && !awaitingAccountData`，迟早有一处漏条件（#587 审查实测）。
   */
  const countersReady = computed<boolean>(
    () => available.value && hasData.value && !awaitingAccountData.value,
  )

  /** 指定账户的合规计数；null = 该账户没有上报（无数据，不是 0） */
  function countersOf(accountId: string): TdRiskStatsAccount | null {
    return accounts.value.find(item => item.account_id === accountId) ?? null
  }

  /** 立即重拉（`data_changed` 失效或手动刷新）；未挂载时由骨架丢弃 */
  async function refresh(): Promise<void> {
    await poll.refresh()
  }

  /** 页面挂载：拉一次基线 + 启动 ≤1Hz 轮询（由 `views/RiskView.vue` 统一调用） */
  async function init(): Promise<void> {
    await poll.start()
  }

  /**
   * `data_changed` 分发（契约 webui-ws §2.3/§5 第 10 条）：合规统计同样无独立 WS 推送，
   * 本消息负责「标记基线失效 + 立即重拉」。清空旧值（不把上一交易日/上一账户集合的数字留在
   * 屏幕），随后 `refresh()` 取新基线；未挂载（未初始化 / 已卸载）不产生流量。
   */
  async function handleDataChanged(): Promise<void> {
    if (poll.stopped || !initialized.value) return
    accounts.value = []
    onlineAccounts.value = []
    totals.value = null
    await poll.refresh()
  }

  /** 页面卸载：停轮询与在途响应写入（离开页面后不再请求） */
  function dispose(): void {
    poll.stop()
  }

  return {
    accounts,
    onlineAccounts,
    totals,
    tradingDay,
    available,
    degradedReason,
    initialized,
    error,
    degradedText,
    hasData,
    countersReady,
    noOnlineAccounts,
    awaitingAccountData,
    countersOf,
    init,
    refresh,
    handleDataChanged,
    dispose,
  }
})
