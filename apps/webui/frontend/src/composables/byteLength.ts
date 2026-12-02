/**
 * 协议字符串的**字节上限**与 UTF-8 字节计数（唯一实现）。
 *
 * ## 为什么单独成模块
 *
 * 上限全部来自 `Dz*` 定长数组的容量减一，且都是**字节**而不是字符（中文 3 字节/字，用
 * `String.length` 判会漏）。同一个事实至少有两处消费方：
 * - `#233` 的账户表单（`TdAccountFormModal.vue`：`account_id` ≤ 31 字节）；
 * - `#554` 的下单板（`orderTicket.ts`：`account_id` 31 / `instrument_id` 87 / `strategy_id` 63）。
 *
 * 两处各写一份 `utf8Bytes` 与数字 31 时，改一处忘另一处就会出现「表单允许、端点必 400」
 * 的分裂。本模块只收**跨票共用**的条目；只被一处使用的上限（如合约代码 87、策略标识 63）
 * 仍留在各自的领域模块里，避免为了「统一」把不共用的数字搬进一个谁都要读的全局文件。
 *
 * 计数实现用 `TextEncoder`（浏览器与 Node/jsdom 均可用，`TdAccountFormModal` 自 #233 起即
 * 用同一 API）；不手写 UTF-8 编码表——那是另一个必然会漂移的实现。
 */

/** 账户 ID 上限 = `sizeof(DzAccountId) - 1`（契约 rest §2.9.7 / §2.9.12、契约 td-config §2.2） */
export const ACCOUNT_ID_MAX_BYTES = 31

/** UTF-8 字节数：长度上限是**字节**不是字符，必须按字节拦 */
export function utf8Bytes(text: string): number {
  return new TextEncoder().encode(text).length
}
