import { describe, it, expect } from 'vitest'
import {
  formatDepositWithdraw,
  formatTdMoney,
} from '../tdFundView'

/**
 * 资金展示纯函数（契约 rest §2.9.4，契约 webui-ws §5 第 12/13 条）。
 *
 * 这里固定的是「无数据不是 0」的展示口径：
 * - 金额固定 2 位小数 + 千分位；null / 非有限值显示占位 `—`；
 * - 出入金两侧分别格式化，0 是真实值（显示 0）而不是占位。
 * 离线行判据收在 `tdAccountSession.spec.ts`（isTdAccountReady，#792），数据日期列已移除。
 */
describe('formatTdMoney（金额：2 位小数 + 千分位，null 用占位）', () => {
  it('千分位与固定 2 位小数', () => {
    expect(formatTdMoney(1_234_567.89)).toBe('1,234,567.89')
    expect(formatTdMoney(1000)).toBe('1,000.00')
    expect(formatTdMoney(1234.5)).toBe('1,234.50')
    expect(formatTdMoney(0.5)).toBe('0.50')
  })

  it('第三位小数四舍五入（toFixed 口径）', () => {
    expect(formatTdMoney(1234.567)).toBe('1,234.57')
    expect(formatTdMoney(0.004)).toBe('0.00')
  })

  it('0 是合法真实值，显示 0.00 而不是占位', () => {
    expect(formatTdMoney(0)).toBe('0.00')
  })

  it('负金额保留负号并按千分位格式化', () => {
    expect(formatTdMoney(-1234.5)).toBe('-1,234.50')
  })

  it('null / NaN / Infinity 显示占位（不得用 0 冒充无数据）', () => {
    expect(formatTdMoney(null)).toBe('—')
    expect(formatTdMoney(Number.NaN)).toBe('—')
    expect(formatTdMoney(Number.POSITIVE_INFINITY)).toBe('—')
    expect(formatTdMoney(Number.NEGATIVE_INFINITY)).toBe('—')
  })
})

describe('formatDepositWithdraw（出入金：入 +X / 出 -Y）', () => {
  it('两侧都有金额时按「入 +… / 出 -…」拼接', () => {
    expect(formatDepositWithdraw(50_000, 1234.5)).toBe('入 +50,000.00 / 出 -1,234.50')
  })

  it('0 显示为 0 而不是占位（当日无出入金是真实值）', () => {
    expect(formatDepositWithdraw(0, 0)).toBe('入 +0 / 出 -0')
  })

  it('任一为 null 时该段显示占位', () => {
    expect(formatDepositWithdraw(null, 1234.5)).toBe('入 — / 出 -1,234.50')
    expect(formatDepositWithdraw(1000, null)).toBe('入 +1,000.00 / 出 —')
    expect(formatDepositWithdraw(null, null)).toBe('入 — / 出 —')
  })
})
