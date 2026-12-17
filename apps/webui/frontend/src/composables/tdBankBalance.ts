/**
 * 银行余额查询响应（WS `td_bank_balance_rsp`）的模块级分发与早到暂存（#934；契约
 * webui-ws §2.2/§5 / 契约 td-account-ops BankBalanceRsp）。
 *
 * 分发/早到暂存骨架复用共享 {@link createWsResultHub}（`wsResultHub.ts`；与改密
 * `tdPasswordUpdate.ts`、出入金 `tdTransfer.ts` 同一实现）：`wsHandlers.ts` 是唯一注册点，
 * 收到 `td_bank_balance_rsp` 后调用 {@link notifyTdBankBalanceRsp}；出入金弹窗挂载时
 * {@link subscribeTdBankBalance}、关闭/卸载时退订，自己按 `account_id + request_id`
 * 认领属于本次查询的结果。
 *
 * 为什么还要暂存早到结果：`POST /api/td/accounts/{account_id}/bank-balance` 是写端点，
 * dzweb 写帧后立即返回 `request_id`，柜台/银行结果随后经 WS 到达；WS 帧先于 HTTP 响应
 * 到达是可能发生的竞态。这里先按 `request_id` 暂存（有界），HTTP 响应回来后由弹窗
 * `takeEarlyTdBankBalanceResult(request_id)` 认领。
 *
 * `request_id=0` 表示服务端无法关联（迟到/重复/非本请求），不进入早到暂存；是否匹配
 * 当前查询由调用方按 `account_id + request_id` 判定。回包不含、也不读取/要求任何密码字段。
 */
import { createWsResultHub } from './wsResultHub'
import { TD_UNAVAILABLE_TEXT } from './tdOrderView'
import type { TdBankBalanceRsp } from '@/types/api'

/** 发出查询后等待柜台/银行结果的上限（契约 webui-ws §5：10 秒未收到只显示未确认，不自动重试） */
export const TD_BANK_BALANCE_TIMEOUT_MS = 10_000

type TdBankBalanceListener = (rsp: TdBankBalanceRsp) => void

const listeners = new Set<TdBankBalanceListener>()

/** 订阅银行余额查询结果（弹窗打开时调用；返回退订函数，关闭/卸载时调用） */
export function subscribeTdBankBalance(listener: TdBankBalanceListener): () => void {
  listeners.add(listener)
  return () => {
    listeners.delete(listener)
  }
}

/**
 * 运行时载荷校验并归一（WS 载荷不可信：非法形状直接丢弃，不影响任何在途状态）。
 * 返回 `null` 表示非法帧；合法帧返回与 schema 同形的对象（不额外补字段）。
 *
 * 契约 BankBalanceRsp 共 10 字段，不含任何密码字段：不得要求或读取密码字段，
 * 输入即使混入也忽略，输出对象只保留契约字段。
 */
export function normalizeTdBankBalanceRsp(raw: unknown): TdBankBalanceRsp | null {
  if (!raw || typeof raw !== 'object') return null
  const r = raw as Record<string, unknown>
  if (typeof r.request_id !== 'number' || !Number.isInteger(r.request_id)) return null
  if (typeof r.account_id !== 'string' || r.account_id === '') return null
  if (typeof r.bank_id !== 'string') return null
  if (typeof r.bank_account !== 'string') return null
  if (typeof r.currency_id !== 'string') return null
  if (r.bank_use_amount !== null
    && (typeof r.bank_use_amount !== 'number' || !Number.isFinite(r.bank_use_amount))) return null
  if (r.bank_fetch_amount !== null
    && (typeof r.bank_fetch_amount !== 'number' || !Number.isFinite(r.bank_fetch_amount))) return null
  if (typeof r.error_id !== 'number' || !Number.isInteger(r.error_id)) return null
  if (typeof r.error_msg !== 'string') return null
  if (typeof r.time !== 'number' || !Number.isInteger(r.time)) return null
  return {
    request_id: r.request_id,
    account_id: r.account_id,
    bank_id: r.bank_id,
    bank_account: r.bank_account,
    currency_id: r.currency_id,
    bank_use_amount: r.bank_use_amount,
    bank_fetch_amount: r.bank_fetch_amount,
    error_id: r.error_id,
    error_msg: r.error_msg,
    time: r.time,
  }
}

const hub = createWsResultHub<TdBankBalanceRsp>(normalizeTdBankBalanceRsp, rsp => rsp.request_id)

const bridge = (rsp: TdBankBalanceRsp): void => {
  for (const listener of listeners) listener(rsp)
}

/** hub 监听器可被 `resetForTest()` 清空：每次 reset 后必须把同一稳定 bridge 重新挂回 */
function attachBridge(): void {
  hub.subscribe(bridge)
}

attachBridge()

/** 分发一条 `td_bank_balance_rsp`（`wsHandlers.ts` 的 handler 调用） */
export function notifyTdBankBalanceRsp(raw: unknown): void {
  hub.notify(raw)
}

/** 认领并删除 `request_id` 对应的早到结果；未命中/非正整数返回 `null` */
export function takeEarlyTdBankBalanceResult(requestId: number): TdBankBalanceRsp | null {
  return hub.takeEarly(requestId)
}

/** 测试专用：清空监听器与早到暂存，并重新挂回稳定 bridge（否则 reset 后分发失效） */
export function resetTdBankBalanceForTest(): void {
  listeners.clear()
  hub.resetForTest()
  attachBridge()
}

/**
 * 查询时间格式：`time` 为距午夜秒数（-1=缺失/非法）→ `HH:MM:SS`；负值/非有限值显示占位 `—`。
 * 超过 24 小时的秒数照常按小时展开（不静默回绕成当天时刻）。
 */
export function formatTdBankBalanceTime(time: number): string {
  if (!Number.isFinite(time) || time < 0) return TD_UNAVAILABLE_TEXT
  const total = Math.floor(time)
  const hours = Math.floor(total / 3600)
  const minutes = Math.floor((total % 3600) / 60)
  const seconds = total % 60
  const pad = (value: number): string => String(value).padStart(2, '0')
  return `${pad(hours)}:${pad(minutes)}:${pad(seconds)}`
}
