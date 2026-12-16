/**
 * 交易账户出入金响应（WS `td_transfer_rsp` / `td_transfer_rtn`）的模块级分发与早到暂存（#932）。
 *
 * 模式与改密分发（`tdPasswordUpdate.ts`）同型：`wsHandlers.ts` 是唯一注册点，收到
 * `td_transfer_rsp` / `td_transfer_rtn` 后分别调用 {@link notifyTdTransferRsp} /
 * {@link notifyTdTransferRtn}；出入金弹窗挂载时 {@link subscribeTdTransfer}、关闭/卸载时退订，
 * 自己按 `account_id + request_id` 认领属于本次请求的结果（契约 webui-ws §5 第 22 条）。
 *
 * ## 为什么还要暂存早到结果
 *
 * `POST /api/td/accounts/{account_id}/transfer` 是写端点：dzweb 写帧后立即返回 `request_id`，
 * 柜台/银行结果随后经 WS 到达。但 WS 帧先于 HTTP 响应到达是可能发生的竞态——此时弹窗还不知道
 * `request_id`，无法按它认领。这里先按 `request_id` 暂存（有界），HTTP 响应回来后由弹窗
 * `takeEarlyTdTransferResult(request_id)` 认领。同一 `request_id` 的 rsp 与 rtn 分槽保存
 * （RTN 是最终结果，RSP 只承载即时失败）。
 *
 * `request_id=0` 表示服务端无法关联（迟到/重复/非本请求），不进入早到暂存；是否匹配
 * 当前请求由调用方按 `account_id + request_id` 判定。`notify_ui` 是纯通知帧，永不接入
 * 本模块，也不作为 pending 清除信号（契约 webui-ws §5 第 22 条）。
 */
import { useAuthStore } from '@/stores/auth'
import type { TdTransferRsp } from '@/types/api'

/** 发出请求后等待柜台/银行最终结果（RTN）的上限（契约 webui-ws §5 第 22 条：30 秒未收到只显示未确认，不自动重试） */
export const TD_TRANSFER_RTN_TIMEOUT_MS = 30_000

/** 早到暂存上限：每条约 8 个短字段，仅防异常流量下无界增长（正常同时最多一条在途请求） */
const EARLY_RESULTS_LIMIT = 16

export type TdTransferResultKind = 'rsp' | 'rtn'

/** 一条已归一的分发结果：`kind` 区分即时失败通道（rsp）与银行最终结果（rtn） */
export interface TdTransferResult {
  kind: TdTransferResultKind
  rsp: TdTransferRsp
}

/** 早到暂存条目（同一 request_id 的 rsp / rtn 分槽；两者可并存，由调用方优先认领 rtn） */
export interface TdEarlyTransferResult {
  rsp?: TdTransferRsp
  rtn?: TdTransferRsp
}

type TdTransferListener = (result: TdTransferResult) => void

const listeners = new Set<TdTransferListener>()
const earlyResults = new Map<number, TdEarlyTransferResult>()

/** 订阅出入金结果（弹窗打开时调用；返回退订函数，关闭/卸载时调用） */
export function subscribeTdTransfer(listener: TdTransferListener): () => void {
  listeners.add(listener)
  return () => {
    listeners.delete(listener)
  }
}

/**
 * 运行时载荷校验并归一（WS 载荷不可信：非法形状直接丢弃，不影响任何在途状态）。
 * 返回 `null` 表示非法帧；合法帧返回与 schema 同形的对象（不额外补字段）。
 *
 * 契约 `TransferRsp` 已删除 `bank_balance`：不得要求或读取它（旧帧即使携带也忽略），
 * 输出对象只保留契约八字段。
 */
export function normalizeTdTransferRsp(raw: unknown): TdTransferRsp | null {
  if (!raw || typeof raw !== 'object') return null
  const r = raw as Record<string, unknown>
  if (typeof r.account_id !== 'string' || r.account_id === '') return null
  if (typeof r.request_id !== 'number' || !Number.isInteger(r.request_id)) return null
  if (typeof r.trade_code !== 'string') return null
  if (typeof r.error_id !== 'number' || !Number.isInteger(r.error_id)) return null
  if (typeof r.error_msg !== 'string') return null
  if (typeof r.trade_amount !== 'number' || !Number.isFinite(r.trade_amount)) return null
  if (typeof r.transfer_status !== 'string') return null
  if (typeof r.time !== 'number' || !Number.isInteger(r.time)) return null
  return {
    account_id: r.account_id,
    request_id: r.request_id,
    trade_code: r.trade_code,
    error_id: r.error_id,
    error_msg: r.error_msg,
    trade_amount: r.trade_amount,
    transfer_status: r.transfer_status,
    time: r.time,
  }
}

/** 记入早到暂存（有界 FIFO；request_id=0/负数不入暂存） */
function storeEarly(kind: TdTransferResultKind, rsp: TdTransferRsp): void {
  if (rsp.request_id <= 0) return
  const existing = earlyResults.get(rsp.request_id)
  if (existing !== undefined) {
    if (kind === 'rsp') existing.rsp = rsp
    else existing.rtn = rsp
    return
  }
  while (earlyResults.size >= EARLY_RESULTS_LIMIT) {
    const oldest = earlyResults.keys().next().value
    if (oldest === undefined) break
    earlyResults.delete(oldest)
  }
  const entry: TdEarlyTransferResult = {}
  if (kind === 'rsp') entry.rsp = rsp
  else entry.rtn = rsp
  earlyResults.set(rsp.request_id, entry)
}

function notify(kind: TdTransferResultKind, raw: unknown): void {
  const rsp = normalizeTdTransferRsp(raw)
  if (rsp === null) return
  storeEarly(kind, rsp)
  for (const listener of listeners) listener({ kind, rsp })
}

/** 分发一条 `td_transfer_rsp`（即时失败/拒绝通道；`wsHandlers.ts` 的 handler 调用） */
export function notifyTdTransferRsp(raw: unknown): void {
  notify('rsp', raw)
}

/** 分发一条 `td_transfer_rtn`（银行权威最终结果；`wsHandlers.ts` 的 handler 调用） */
export function notifyTdTransferRtn(raw: unknown): void {
  notify('rtn', raw)
}

/** 认领并删除 `request_id` 对应的早到结果；未命中返回 `null`（仅正整数可查询） */
export function takeEarlyTdTransferResult(requestId: number): TdEarlyTransferResult | null {
  if (!Number.isInteger(requestId) || requestId <= 0) return null
  const entry = earlyResults.get(requestId)
  if (entry === undefined) return null
  earlyResults.delete(requestId)
  return entry
}

/** 测试专用：清空监听器与早到暂存（模块级单例会跨用例泄漏） */
export function resetTdTransferForTest(): void {
  listeners.clear()
  earlyResults.clear()
}

// ===== 非敏感记忆（localStorage，按用户 + 账户隔离）=====

/** 非敏感记忆的 localStorage 键前缀（值按 account_id 分条，见 {@link TdTransferBankMemory}） */
export const TD_TRANSFER_BANK_STORAGE_KEY = 'dztrader:td-transfer-bank:v1'

/** 只保存四项非敏感字段；任何密码字段永不写入 localStorage */
export interface TdTransferBankMemory {
  bank_id: string
  bank_account: string
  currency_id: string
  cust_type: 0 | 1
}

/** 解析当前用户 id：显式参数优先，否则取 auth store 的 `user.id`（未登录 / 未恢复时为 null） */
function resolveUserId(userId: number | string | null | undefined): number | string | null {
  if (userId !== undefined) return userId
  return useAuthStore().user?.id ?? null
}

/**
 * 出入金非敏感记忆的 localStorage 键：已识别用户 →
 * `dztrader:td-transfer-bank:v1:<user_id>`；用户身份未知 → 无后缀键
 * （与 `tableColumnStateSync.ts` 的用户命名空间先例一致；0 是合法用户 id）。
 */
export function tdTransferBankStorageKey(userId?: number | string | null): string {
  const id = resolveUserId(userId)
  return id === null || id === '' ? TD_TRANSFER_BANK_STORAGE_KEY : `${TD_TRANSFER_BANK_STORAGE_KEY}:${id}`
}

function storageOrNull(): Storage | null {
  try {
    return typeof localStorage === 'undefined' ? null : localStorage
  } catch {
    return null
  }
}

function readAllEntries(storage: Storage, key: string): Record<string, unknown> {
  try {
    const raw = storage.getItem(key)
    if (raw === null || raw === '') return {}
    const parsed: unknown = JSON.parse(raw)
    if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) return {}
    return parsed as Record<string, unknown>
  } catch {
    return {}
  }
}

function validMemory(value: unknown): TdTransferBankMemory | null {
  if (!value || typeof value !== 'object' || Array.isArray(value)) return null
  const v = value as Record<string, unknown>
  if (typeof v.bank_id !== 'string' || typeof v.bank_account !== 'string') return null
  if (typeof v.currency_id !== 'string') return null
  if (v.cust_type !== 0 && v.cust_type !== 1) return null
  return {
    bank_id: v.bank_id,
    bank_account: v.bank_account,
    currency_id: v.currency_id,
    cust_type: v.cust_type,
  }
}

/** 读取指定账户的非敏感记忆；无记录/形状非法/存储不可用时返回 `null` */
export function readTdTransferBankMemory(
  accountId: string,
  userId?: number | string | null,
): TdTransferBankMemory | null {
  if (accountId === '') return null
  const storage = storageOrNull()
  if (storage === null) return null
  const all = readAllEntries(storage, tdTransferBankStorageKey(userId))
  return validMemory(all[accountId])
}

/** 写入指定账户的非敏感记忆（只写四项；写前重读并只替换当前账户条目） */
export function writeTdTransferBankMemory(
  accountId: string,
  memory: TdTransferBankMemory,
  userId?: number | string | null,
): void {
  if (accountId === '') return
  const storage = storageOrNull()
  if (storage === null) return
  const key = tdTransferBankStorageKey(userId)
  const all = readAllEntries(storage, key)
  all[accountId] = {
    bank_id: memory.bank_id,
    bank_account: memory.bank_account,
    currency_id: memory.currency_id,
    cust_type: memory.cust_type,
  }
  try {
    storage.setItem(key, JSON.stringify(all))
  } catch {
    // 存储不可用/配额满：非敏感记忆是便利功能，静默忽略（绝不落密码、不打日志）
  }
}
