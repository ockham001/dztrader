/**
 * 转账流水（当日流水）的展示纯函数（#933；契约 rest §2.9.20）。
 *
 * 为什么单独成模块：方向/状态中文映射、ext 安全取值、行稳定 key 都是**纯函数**，
 * 组件与单测共用同一实现，视图中不得再写一份。
 *
 * 口径（契约 rest §2.9.20 / 设计 §4）：
 * - `direction`：`in`=入金、`out`=出金，其余（含 `unknown` 与未来未知值）=未知；
 * - `status`：`valid`=有效、`reversed`=已冲正、`unconfirmed`=未确认，其余=未知；
 * - `ext` 缺失键/空串/空白/非有限数统一显示占位 `—`，不用 0 冒充（0 是合法流水号/金额）；
 * - 降级原因文案只从 `tdListStore.TD_DEGRADED_REASON_TEXT` 取，不另造一份原因码映射。
 */
import type { TdDegradedReason, TdTransferSerialRow } from '@/types/api'
import { TD_DEGRADED_REASON_TEXT } from './tdListStore'
import { TD_UNAVAILABLE_TEXT } from './tdOrderView'

/** 转账方向文案（契约 rest §2.9.20：in / out / unknown） */
export function tdTransferDirectionText(direction: string): string {
  switch (direction) {
    case 'in': return '入金'
    case 'out': return '出金'
    default: return '未知'
  }
}

/** 转账流水状态文案（契约 rest §2.9.20：valid / reversed / unconfirmed / unknown） */
export function tdTransferStatusText(status: string): string {
  switch (status) {
    case 'valid': return '有效'
    case 'reversed': return '已冲正'
    case 'unconfirmed': return '未确认'
    default: return '未知'
  }
}

/**
 * 安全读取 `ext` 中的展示字段：字符串去首尾空白、数字转字符串（0 是合法值，不显示占位）。
 * 缺失 / null / 空白串 / 非有限数 / 其它类型一律 `—`。
 */
export function tdTransferSerialExtText(row: TdTransferSerialRow, key: string): string {
  const ext = row.ext
  if (ext === null || typeof ext !== 'object') return TD_UNAVAILABLE_TEXT
  const value = (ext as Record<string, unknown>)[key]
  if (typeof value === 'string') {
    const trimmed = value.trim()
    return trimmed !== '' ? trimmed : TD_UNAVAILABLE_TEXT
  }
  if (typeof value === 'number') {
    return Number.isFinite(value) ? String(value) : TD_UNAVAILABLE_TEXT
  }
  return TD_UNAVAILABLE_TEXT
}

/**
 * 行稳定 key：REST 不返回 `serial_key`，这里按与库内唯一键同源的字段拼出展示 key
 * （`account_id|date|trade_code|plate_serial|bank_serial|future_serial`）。
 * `ext.trade_code` 缺失时用 `direction` 兜底（仅用于 Vue 列表渲染 key，不用于业务合并）。
 */
export function tdTransferSerialRowKey(row: TdTransferSerialRow): string {
  const ext = (row.ext !== null && typeof row.ext === 'object')
    ? row.ext as Record<string, unknown>
    : {}
  const part = (value: unknown): string => (
    typeof value === 'string' || typeof value === 'number' ? String(value) : ''
  )
  return [
    row.account_id,
    row.date,
    part(ext.trade_code) || row.direction,
    part(ext.plate_serial),
    part(ext.bank_serial),
    part(ext.future_serial),
  ].join('|')
}

/**
 * 降级提示文案（契约 rest §2.9.8/§2.9.20）。
 *
 * 复用 `TD_DEGRADED_REASON_TEXT` 的原因码中文（单一真相源），但**不复用** `tdDegradedText`
 * 的完整句子：那句结尾是「正在自动重试」，本 tab 是纯 REST 直查、**不轮询/不自动重试**
 * （只能手动「刷新」/重试），照抄会承诺一个不会发生的行为。
 */
export function tdTransferSerialDegradedText(reason: TdDegradedReason | null): string {
  const known = reason !== null
    && Object.prototype.hasOwnProperty.call(TD_DEGRADED_REASON_TEXT, reason)
  const detail = known ? TD_DEGRADED_REASON_TEXT[reason as TdDegradedReason] : '未知原因'
  return `交易数据暂不可用（${detail}），请稍后刷新重试`
}
