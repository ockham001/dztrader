import { describe, it, expect } from 'vitest'
import {
  RISK_METRICS,
  parseRiskThresholdInput,
  riskMetricReached,
  riskThresholdValue,
} from '../tdRiskView'
import type { TdComplianceThresholds, TdRiskStatsCounters } from '@/types/api'

/**
 * 风控页口径纯函数（#587）。这里钉的是**业务判据**，不是布局：
 * - 五个计数器 → 三个阈值指标的合并口径；
 * - 「达到或超过」= `>=`、阈值 0 = 不检查（契约 td-config §2.2 / 合规文档 5.3.1）；
 * - 输入框解析：空串 = 0（不检查）、负值/小数/非数字拒绝（网关按内容非法整次拒绝，
 *   前端在提交前给可读原因，不静默归 0）。
 */

function counters(overrides: Partial<TdRiskStatsCounters> = {}): TdRiskStatsCounters {
  return {
    order_count: 5,
    cancel_count: 2,
    duplicate_open_count: 1,
    duplicate_close_count: 2,
    duplicate_cancel_count: 3,
    ...overrides,
  }
}

const THRESHOLDS: Required<TdComplianceThresholds> = {
  order_count: 10,
  order_cancel_count: 20,
  duplicate_count: 30,
}

describe('RISK_METRICS · 五个计数器 → 三个阈值指标', () => {
  it('三个指标的 key 与契约字段顺序一致', () => {
    expect(RISK_METRICS.map(metric => metric.key)).toEqual(['order', 'order_cancel', 'duplicate'])
    expect(RISK_METRICS.map(metric => metric.thresholdKey)).toEqual([
      'order_count', 'order_cancel_count', 'duplicate_count',
    ])
  })

  it('报单 = order_count；报撤单 = 报单 + 撤单；重复报单 = 三类重复合计', () => {
    const values = counters()
    expect(RISK_METRICS[0].count(values)).toBe(5)
    expect(RISK_METRICS[1].count(values)).toBe(7)
    expect(RISK_METRICS[2].count(values)).toBe(6)
  })
})

describe('riskThresholdValue · 缺省与非法值按 0（不检查）', () => {
  it('undefined / 空对象 → 0', () => {
    expect(riskThresholdValue(undefined, RISK_METRICS[0])).toBe(0)
    expect(riskThresholdValue(null, RISK_METRICS[0])).toBe(0)
    expect(riskThresholdValue({}, RISK_METRICS[0])).toBe(0)
  })

  it('保留显式 0 与正整数（0 = 不检查是合法值，不是「没配」）', () => {
    expect(riskThresholdValue({ order_count: 0 }, RISK_METRICS[0])).toBe(0)
    expect(riskThresholdValue({ order_count: 42 }, RISK_METRICS[0])).toBe(42)
  })

  it('类型不符 / NaN 按 0（老网关字段缺失时页面不显示 NaN）', () => {
    const broken = { order_count: Number.NaN } as TdComplianceThresholds
    expect(riskThresholdValue(broken, RISK_METRICS[0])).toBe(0)
  })
})

describe('riskMetricReached · 「达到或超过」= >=，阈值 0 = 不检查', () => {
  it('当前值 == 阈值即「已达阈值」（不是等号触发）', () => {
    expect(riskMetricReached(counters({ order_count: 10 }), THRESHOLDS, RISK_METRICS[0])).toBe(true)
  })

  it('当前值 > 阈值也是「已达阈值」', () => {
    expect(riskMetricReached(counters({ order_count: 11 }), THRESHOLDS, RISK_METRICS[0])).toBe(true)
  })

  it('当前值 < 阈值 → 未达', () => {
    expect(riskMetricReached(counters({ order_count: 9 }), THRESHOLDS, RISK_METRICS[0])).toBe(false)
  })

  it('阈值 0 = 不检查：即使当前值很大也不标记', () => {
    expect(riskMetricReached(
      counters({ order_count: 999 }),
      { order_count: 0 },
      RISK_METRICS[0],
    )).toBe(false)
  })

  it('无计数（null）→ 不标记，不伪造越限', () => {
    expect(riskMetricReached(null, THRESHOLDS, RISK_METRICS[0])).toBe(false)
    expect(riskMetricReached(undefined, THRESHOLDS, RISK_METRICS[0])).toBe(false)
  })

  it('合并指标用合并后的当前值判（报撤单阈值看报单+撤单）', () => {
    // 报单 5 + 撤单 5 = 10，达到报撤单阈值 20 的一半 → 未达；调到阈值 10 → 已达
    const values = counters({ order_count: 5, cancel_count: 5 })
    expect(riskMetricReached(values, { order_cancel_count: 20 }, RISK_METRICS[1])).toBe(false)
    expect(riskMetricReached(values, { order_cancel_count: 10 }, RISK_METRICS[1])).toBe(true)
  })
})

describe('parseRiskThresholdInput · 输入框解析（不静默归 0）', () => {
  it('空串 = 0（清空输入框的语义是「不设阈值」= 协议里的不检查值）', () => {
    expect(parseRiskThresholdInput('')).toBe(0)
    expect(parseRiskThresholdInput('   ')).toBe(0)
  })

  it('非负整数（含前后空白与前导零）', () => {
    expect(parseRiskThresholdInput('10')).toBe(10)
    expect(parseRiskThresholdInput(' 10 ')).toBe(10)
    expect(parseRiskThresholdInput('007')).toBe(7)
    expect(parseRiskThresholdInput('0')).toBe(0)
  })

  it('负值 / 小数 / 非数字 / 科学计数法 → null（由调用方显示可读错误、禁保存）', () => {
    for (const raw of ['-1', '1.5', 'abc', '1e3', '10x', '+5']) {
      expect(parseRiskThresholdInput(raw), raw).toBeNull()
    }
  })
})
