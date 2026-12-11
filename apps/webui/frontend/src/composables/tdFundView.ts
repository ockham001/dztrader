/**
 * 资金的展示纯函数（契约 rest §2.9.4，契约 webui-ws §5 第 12/13 条）。
 *
 * 为什么单独成模块：金额格式化与出入金文案都是**纯函数**，store 与视图共用同一实现，
 * 视图里不得再写一份（同一单元格两种格式 = 同一事实两种说法）。
 *
 * 与持仓展示的差异：资金行是**每账户一行**（业务键 account_id），金额字段全为 `number|null`
 * ——`null` 表示「无记录/不可用」，必须显示占位而不是 0（契约 webui-ws §5 第 13 条）。
 *
 * #792 起「离线行」判据（`isTdAccountReady`）收在 `composables/tdAccountSession`，与状态列
 * 推导同源；数据日期列已从仪表盘移除（服务端按仪表盘账户范围返回行，行内 `date` 仍是各
 * 账户锚点日，但不再作为界面列展示）。
 */
import { TD_UNAVAILABLE_TEXT } from './tdOrderView'

/**
 * 金额显示：固定 2 位小数 + 千分位（`1234567.89` → `1,234,567.89`）。
 *
 * `null` 与**非有限值**（NaN / ±Infinity）显示占位 `—`：它们都不是资金事实，用 `0` 冒充
 * 会把「无数据」说成「余额为零」（契约 webui-ws §5 第 13 条）。
 *
 * 负号按数值符号输出；`-0` 按 `0` 显示（不是负余额）。
 */
export function formatTdMoney(value: number | null): string {
  if (value === null || !Number.isFinite(value)) return TD_UNAVAILABLE_TEXT
  const fixed = Math.abs(value).toFixed(2)
  const [integer, fraction] = fixed.split('.')
  const grouped = integer.replace(/\B(?=(\d{3})+(?!\d))/g, ',')
  return `${value < 0 ? '-' : ''}${grouped}.${fraction}`
}

/**
 * 出入金单侧文案：`null` → 占位（该段无数据）；`0` → 带符号的 `0`（当日无出入金是**真实值**，
 * 不得显示成占位）；其余按金额口径格式化（2 位小数 + 千分位）。
 */
function fundFlowText(sign: '+' | '-', value: number | null): string {
  if (value === null || !Number.isFinite(value)) return TD_UNAVAILABLE_TEXT
  if (value === 0) return `${sign}0`
  return `${sign}${formatTdMoney(value)}`
}

/**
 * 出入金文案：`入 +{deposit} / 出 -{withdraw}`（契约 rest §2.9.4 的入金/出金金额）。
 *
 * 两个金额分别格式化：任一为 `null` 时该段显示占位（不拿另一侧的数值脑补）；
 * `0` 显示 `+0` / `-0`——零是合法真实值，与「无数据」必须可区分。
 */
export function formatDepositWithdraw(deposit: number | null, withdraw: number | null): string {
  return `入 ${fundFlowText('+', deposit)} / 出 ${fundFlowText('-', withdraw)}`
}
