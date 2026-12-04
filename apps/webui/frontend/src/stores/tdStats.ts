import { defineStore } from 'pinia'
import { computed, ref } from 'vue'
import { tdApi } from '@/api/td'
import { TD_UNAVAILABLE_TEXT } from '@/composables/tdOrderView'
import {
  createStatsPoll,
  __resetStatsPollSchedulerForTests,
  __setStatsPollSchedulerForTests,
  type StatsPollScheduler,
} from '@/composables/statsPolling'
import type { TdStatsDegradedReason, TdStatsValues } from '@/types/api'

/**
 * 交易数据 · 统计条 store（契约 rest §2.9.5、契约 webui-ws §2.3/§5 第 10 条）。
 *
 * 职责边界：
 * - **无 WS 推送**：统计只有 REST 基线（契约 webui-ws §5 第 7 条），按需轮询
 *   {@link TD_STATS_POLL_INTERVAL_MS}（≤1Hz，与列表批量刷新同节流，§5 第 10 条）。
 * - **降级 = 计数器未就绪**（reason 只有 `not_ready`），**不是「当日 0 委托」**：`available:false`
 *   时绝不清零 4 个值（契约 rest §2.9.5 + webui-ws §5 第 13 条：不用 0 冒充数据）。
 *   HTTP 失败同样保留旧值 + 记录 `error`。
 * - **重置触发**：日切（`trading_day` 变化）与 `data_changed{scope:"td"}` → 丢弃旧值后重拉，
 *   不混入上一交易日（契约 webui-ws §5 第 10 条）。
 * - `dispose()`：离开页面即停轮询（store 是单例，无视图时不产生请求）。
 *
 * 轮询骨架（调度 / 请求代号 / 卸载即停）与合规统计 store 共用
 * `composables/statsPolling`（#587 收敛两份同构实现）；本 store 只负责解释自己的响应。
 */

/** 轮询间隔（契约 webui-ws §5 第 10 条：统计无 WS 推送，按需轮询 REST，≤1Hz） */
export const TD_STATS_POLL_INTERVAL_MS = 1_000

/** 统计口径（纯展示切换，不发请求） */
export type TdStatsUnit = 'orders' | 'volume'

/** 测试专用：注入轮询调度器（生产路径使用默认 setTimeout） */
export function __setTdStatsSchedulerForTests(next: StatsPollScheduler): void {
  __setStatsPollSchedulerForTests(next)
}

/** 测试专用：恢复默认轮询调度器 */
export function __resetTdStatsSchedulerForTests(): void {
  __resetStatsPollSchedulerForTests()
}

/** 降级文案（统一口径；契约 rest §2.9.5 只有 not_ready 一种原因） */
const DEGRADED_TEXT = '统计暂不可用，正在自动重试'

export const useTdStatsStore = defineStore('tdStats', () => {
  /** 4 个计数器值；null = 还没成功拉过（组件显示占位，不显示 0） */
  const values = ref<TdStatsValues | null>(null)
  /** 当前交易日；null = 无在线账户（契约 rest §2.9.5 trading_day 语义同列表信封） */
  const tradingDay = ref<string | null>(null)
  /** true = 计数器已就绪；false = 降级（计数器未就绪） */
  const available = ref(true)
  /** 降级原因；非降级时为 null */
  const degradedReason = ref<TdStatsDegradedReason | null>(null)
  /** 展示口径（笔数 / 手数） */
  const unit = ref<TdStatsUnit>('orders')
  /** 是否已发起过首次请求（区分「加载中」与「还没拉过」） */
  const initialized = ref(false)
  /** HTTP 失败信息（保留旧值，不清零） */
  const error = ref<string | null>(null)

  /**
   * REST 基线轮询（共享骨架）。响应判别（契约 rest §2.9.5）：
   * - `available:true` → 写入 4 值 + 交易日。交易日变化 = 日切：响应是新一天的**完整基线**，
   *   整对象替换（计数器不是列表，没有可增量合并的行），因此不会混入上一交易日；
   * - `available:false` → 进降级态，**保留旧值**（计数器未就绪 ≠ 当日 0 委托）；
   * - HTTP 失败 → 记录 error，保留旧值与上一次 available（不清零、不编造降级原因）。
   */
  const poll = createStatsPoll({
    intervalMs: TD_STATS_POLL_INTERVAL_MS,
    fetch: () => tdApi.getStats(),
    apply(response) {
      if (response.available === false) {
        available.value = false
        degradedReason.value = response.reason
        error.value = null
        return
      }
      // 日切：旧值属于上一交易日。响应是**新一天的完整基线**，整对象替换（计数器不是列表，
      // 没有可增量合并的行），因此不会混入上一交易日的数字（契约 webui-ws §5 第 10 条）。
      available.value = true
      degradedReason.value = null
      error.value = null
      tradingDay.value = response.trading_day
      values.value = response.stats
    },
    onError(e) {
      error.value = e instanceof Error ? e.message : String(e)
    },
    onSettled() {
      initialized.value = true
    },
  })

  /** 单位文案（笔 / 手） */
  const unitLabel = computed<string>(() => (unit.value === 'orders' ? '笔' : '手'))

  /** 未成交数量（按 unit 取笔数或手数）；无值显示占位，不显示 0 */
  const unfilledText = computed<string>(() => {
    if (values.value === null) return TD_UNAVAILABLE_TEXT
    return String(unit.value === 'orders'
      ? values.value.unfilled_orders
      : values.value.unfilled_volume)
  })

  /** 总量（按 unit 取笔数或手数）；无值显示占位，不显示 0 */
  const totalText = computed<string>(() => {
    if (values.value === null) return TD_UNAVAILABLE_TEXT
    return String(unit.value === 'orders' ? values.value.total_orders : values.value.total_volume)
  })

  /** 降级提示文案（可用时为空串；统一降级提示条的唯一文案来源） */
  const degradedText = computed<string>(() => (available.value ? '' : DEGRADED_TEXT))

  /** 拉一次统计基线（`GET /api/td/stats`，无参数：stats 是全局口径） */
  async function refresh(): Promise<void> {
    await poll.refresh()
  }

  /** 页面挂载：拉一次基线 + 启动 ≤1Hz 轮询（与 OrdersTab 同型，组件自行 init/dispose） */
  async function init(): Promise<void> {
    await poll.start()
  }

  /** 切换展示口径（纯展示，不发请求） */
  function setUnit(next: TdStatsUnit): void {
    unit.value = next
  }

  /**
   * `data_changed` 分发（契约 webui-ws §2.3/§5 第 10 条）：统计无 WS 推送，本消息只负责
   * 「标记基线失效 + 立即重拉」。清空旧值（不把上一交易日/上一账户集合的数字留在屏幕），
   * 随后 `refresh()` 取新基线；未挂载（未初始化 / 已卸载）不产生流量。
   */
  async function handleDataChanged(): Promise<void> {
    if (poll.stopped || !initialized.value) return
    values.value = null
    await poll.refresh()
  }

  /** 页面卸载：停轮询与在途响应写入（离开页面后不再请求） */
  function dispose(): void {
    poll.stop()
  }

  return {
    values,
    tradingDay,
    available,
    degradedReason,
    unit,
    unitLabel,
    initialized,
    error,
    unfilledText,
    totalText,
    degradedText,
    init,
    refresh,
    setUnit,
    handleDataChanged,
    dispose,
  }
})
