import { describe, it, expect } from 'vitest'
import {
  tdTransferDirectionText,
  tdTransferSerialDegradedText,
  tdTransferSerialExtText,
  tdTransferSerialRowKey,
  tdTransferStatusText,
} from '../tdTransferSerialView'
import type { TdTransferSerialRow } from '@/types/api'

/**
 * 转账流水展示纯函数（#933；契约 rest §2.9.20 / 设计 §4）。
 * 固定方向/状态中文映射（已知 + 未知值）、ext 安全取值（缺失/空白/数字 0）与降级文案来源。
 */
function row(overrides: Partial<TdTransferSerialRow> = {}): TdTransferSerialRow {
  return {
    account_id: 'account_001',
    date: '20261217',
    time: 34200,
    direction: 'in',
    amount: 1000,
    status: 'valid',
    ext: {
      trade_code: '202001',
      bank_account: '6222020200112233',
      plate_serial: 123,
      bank_serial: 'B001',
      future_serial: 456,
      error_msg: '',
    },
    ...overrides,
  }
}

describe('tdTransferDirectionText（in=入金 / out=出金 / 其余=未知）', () => {
  it('已知方向', () => {
    expect(tdTransferDirectionText('in')).toBe('入金')
    expect(tdTransferDirectionText('out')).toBe('出金')
  })

  it('unknown 与任意未知值都显示「未知」', () => {
    expect(tdTransferDirectionText('unknown')).toBe('未知')
    expect(tdTransferDirectionText('')).toBe('未知')
    expect(tdTransferDirectionText('202001')).toBe('未知')
  })
})

describe('tdTransferStatusText（valid=有效 / reversed=已冲正 / unconfirmed=未确认 / 其余=未知）', () => {
  it('已知状态', () => {
    expect(tdTransferStatusText('valid')).toBe('有效')
    expect(tdTransferStatusText('reversed')).toBe('已冲正')
    expect(tdTransferStatusText('unconfirmed')).toBe('未确认')
  })

  it('unknown 与任意未知值都显示「未知」', () => {
    expect(tdTransferStatusText('unknown')).toBe('未知')
    expect(tdTransferStatusText('')).toBe('未知')
    expect(tdTransferStatusText('1')).toBe('未知')
  })
})

describe('tdTransferSerialExtText（安全取 ext 字段，缺失/空统一 —）', () => {
  it('字符串去首尾空白', () => {
    expect(tdTransferSerialExtText(row({ ext: { bank_account: '  6222  ' } }), 'bank_account'))
      .toBe('6222')
  })

  it('数字转字符串，0 是合法值不显示占位', () => {
    expect(tdTransferSerialExtText(row({ ext: { plate_serial: 0 } }), 'plate_serial')).toBe('0')
    expect(tdTransferSerialExtText(row({ ext: { future_serial: 456 } }), 'future_serial'))
      .toBe('456')
  })

  it('缺失键 / null / 空串 / 空白串 / 非有限数 / 非对象 ext 都显示 —', () => {
    const base = row({ ext: {} })
    expect(tdTransferSerialExtText(base, 'bank_account')).toBe('—')
    expect(tdTransferSerialExtText(row({ ext: { bank_account: null } }), 'bank_account')).toBe('—')
    expect(tdTransferSerialExtText(row({ ext: { bank_account: '' } }), 'bank_account')).toBe('—')
    expect(tdTransferSerialExtText(row({ ext: { bank_account: '   ' } }), 'bank_account')).toBe('—')
    expect(tdTransferSerialExtText(row({ ext: { plate_serial: Number.NaN } }), 'plate_serial'))
      .toBe('—')
    expect(tdTransferSerialExtText(
      { ...row(), ext: null as unknown as Record<string, unknown> }, 'bank_account'))
      .toBe('—')
  })
})

describe('tdTransferSerialRowKey（稳定且能区分同一账户同日的多笔流水）', () => {
  it('同字段稳定、任一业务键字段变化 key 变化', () => {
    const base = row()
    expect(tdTransferSerialRowKey(base)).toBe(tdTransferSerialRowKey(row()))
    expect(tdTransferSerialRowKey(row({ ext: { ...base.ext, plate_serial: 124 } })))
      .not.toBe(tdTransferSerialRowKey(base))
    expect(tdTransferSerialRowKey(row({ ext: { ...base.ext, bank_serial: 'B002' } })))
      .not.toBe(tdTransferSerialRowKey(base))
    expect(tdTransferSerialRowKey(row({ date: '20261218' }))).not.toBe(tdTransferSerialRowKey(base))
  })

  it('缺 ext.trade_code 时用 direction 兜底，不抛错', () => {
    expect(tdTransferSerialRowKey(row({ direction: 'out', ext: {} })))
      .toContain('|out|')
  })
})

describe('tdTransferSerialDegradedText（复用现有原因码文案，不承诺自动重试）', () => {
  it('五个交易库降级码都有中文原因且来自 tdListStore 同一份映射', () => {
    expect(tdTransferSerialDegradedText('not_found')).toBe('交易数据暂不可用（交易库尚未建立），请稍后刷新重试')
    expect(tdTransferSerialDegradedText('schema_mismatch')).toBe('交易数据暂不可用（交易库版本与当前程序不符），请稍后刷新重试')
    expect(tdTransferSerialDegradedText('open_failed')).toBe('交易数据暂不可用（交易库打开失败），请稍后刷新重试')
    expect(tdTransferSerialDegradedText('busy')).toBe('交易数据暂不可用（交易库繁忙），请稍后刷新重试')
    expect(tdTransferSerialDegradedText('query_failed')).toBe('交易数据暂不可用（交易数据查询失败），请稍后刷新重试')
  })

  it('null / 未知原因回落「未知原因」；文案不说「正在自动重试」（本 tab 不轮询）', () => {
    const text = tdTransferSerialDegradedText(null)
    expect(text).toContain('未知原因')
    expect(text).not.toContain('正在自动重试')
  })
})
