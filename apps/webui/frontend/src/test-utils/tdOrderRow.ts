/**
 * 委托行夹具（契约 rest §2.9.3 的 `TdOrderRow` 形状）。
 *
 * 撤单对话框（#556）与改价编排（#557）的测试都要造「一笔委托」，两处各写一份 `row()` 迟早
 * 只在一处跟上契约字段变更。字段默认值取一条**最常见**的未成交限价单（`/manual`、`NotTraded`、
 * 未成交），调用方用 `overrides` 收敛到要断言的那一面——每个用例只显式交代它关心的事实。
 */
import type { TdOrderRow } from '@/types/api'

export function makeTdOrderRow(overrides: Partial<TdOrderRow> = {}): TdOrderRow {
  const orderId = overrides.order_id ?? 42
  return {
    account_id: 'acc_a',
    date: '20260808',
    order_id: orderId,
    strategy_id: '/manual',
    instrument_id: 'rb2601',
    exchange_id: 'SHFE',
    direction: 'Long',
    position_effect: 'Open',
    price_type: 'Limit',
    status: 'NotTraded',
    price: 3512.5,
    volume: 3,
    volume_traded: 0,
    remark: '',
    time: 32400,
    avg_price: null,
    price_decimals: 1,
    avg_price_decimals: 3,
    seq: 1,
    sort_key: `k-${String(orderId).padStart(6, '0')}`,
    ...overrides,
  }
}
