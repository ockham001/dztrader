import type { TdComplianceThresholds, TdRiskStatsCounters } from '@/types/api'

/**
 * 风控页的合规指标口径（契约 rest §2.9.14 / 契约 td-config §2.2 / ADR 0070 决策 3/8/10）。
 *
 * 三个「阈值指标」与五个「计数器」是**不同粒度**，这是页面最容易被误读的地方：
 * - 计数器（S4/S5 留证物）= 报单 / 撤单 / 重复开仓 / 重复平仓 / 重复撤单 五个独立数字；
 * - 阈值指标（S6 留证物）= 报单笔数、报撤单笔数（报单 + 撤单合并）、重复报单笔数
 *   （三类重复合计）三个。
 *
 * 纯函数集中在这里：组件只渲染，不在模板里各写一遍「>= 阈值」的判据（两处阈值判断漂移会让
 * 一处报「已达阈值」另一处不报）。
 */

/** 三个阈值指标的稳定 key（页面 data-test / 测试断言用） */
export type RiskMetricKey = 'order' | 'order_cancel' | 'duplicate'

export interface RiskMetric {
  key: RiskMetricKey
  label: string
  /** 阈值字段名（契约 td-config §2.2 `compliance_thresholds`） */
  thresholdKey: keyof TdComplianceThresholds
  /** 当前值 = 哪些计数器之和 */
  count(counters: TdRiskStatsCounters): number
}

/** 三个阈值指标（顺序 = 契约 td-config §2.2 的字段顺序 = 页面展示顺序） */
export const RISK_METRICS: readonly RiskMetric[] = [
  {
    key: 'order',
    label: '报单笔数',
    thresholdKey: 'order_count',
    count: counters => counters.order_count,
  },
  {
    key: 'order_cancel',
    label: '报撤单笔数',
    thresholdKey: 'order_cancel_count',
    count: counters => counters.order_count + counters.cancel_count,
  },
  {
    key: 'duplicate',
    label: '重复报单笔数',
    thresholdKey: 'duplicate_count',
    count: counters =>
      counters.duplicate_open_count + counters.duplicate_close_count
      + counters.duplicate_cancel_count,
  },
]

/**
 * 阈值取值：缺省 / 类型不符按 0（= 该指标不检查，契约 td-config §2.2 的默认值）。
 * 老网关的配置帧可能没有该字段，页面不得因此显示 NaN 或空白。
 */
export function riskThresholdValue(
  thresholds: TdComplianceThresholds | undefined | null,
  metric: RiskMetric,
): number {
  const raw = thresholds?.[metric.thresholdKey]
  return typeof raw === 'number' && Number.isFinite(raw) ? raw : 0
}

/**
 * 是否「已达阈值」：判据是 `>=`（合规文档「达到或超过」），且阈值 0 = 不检查（永不标记）。
 * 与 td 侧的穿越触发**不是**同一件事：td 侧只在穿越点弹一次；这里只回答「此刻是否越限」。
 */
export function riskMetricReached(
  counters: TdRiskStatsCounters | null | undefined,
  thresholds: TdComplianceThresholds | undefined | null,
  metric: RiskMetric,
): boolean {
  if (!counters) return false
  const threshold = riskThresholdValue(thresholds, metric)
  return threshold > 0 && metric.count(counters) >= threshold
}

/**
 * 解析阈值输入框：返回 null = 非法（负值 / 小数 / 非数字；契约 td-config §2.2：负值按校验
 * 失败拒绝，不静默归 0）。
 *
 * 空串按 0 处理（= 不检查）——「清空输入框」的自然语义是「不设阈值」，而 0 就是协议里的
 * 「不检查」值；把它当非法会让用户无法清掉已设的阈值。
 */
export function parseRiskThresholdInput(raw: string): number | null {
  const text = raw.trim()
  if (text === '') return 0
  if (!/^\d+$/.test(text)) return null
  const value = Number(text)
  return Number.isSafeInteger(value) ? value : null
}
