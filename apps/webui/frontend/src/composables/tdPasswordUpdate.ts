/**
 * 交易账户改密响应（WS `td_password_update_rsp`）的模块级分发与早到暂存（#931）。
 *
 * 模式与下单板回报转发（`useOrderTicket`）同型：`wsHandlers.ts` 是唯一注册点，收到
 * `td_password_update_rsp` 后调用 {@link notifyTdPasswordUpdate}；改密弹窗挂载时
 * {@link subscribeTdPasswordUpdate}、卸载时退订，自己按 `account_id + request_id`
 * 认领属于本次请求的结果（契约 webui-ws §5 第 21 条）。
 *
 * ## 为什么还要暂存早到结果
 *
 * `POST /api/td/accounts/{account_id}/password` 是 fire-and-forget：dzweb 写帧后立即返回
 * `request_id`，柜台结果随后经 WS 到达。但 WS 帧先于 HTTP 响应到达是可能发生的竞态——
 * 此时弹窗还不知道 `request_id`，无法按它认领。这里先按 `request_id` 暂存（有界），
 * HTTP 响应回来后由弹窗 `takeEarlyTdPasswordResult(request_id)` 认领。
 *
 * `request_id=0` 表示服务端无法关联（迟到/重复/非本请求），不进入早到暂存；是否匹配
 * 当前请求由调用方按 `account_id + request_id` 判定。`notify_ui` 是纯通知帧，永不接入
 * 本模块，也不作为 pending 清除信号（契约 webui-ws §5 第 21 条）。
 */
import type { TdPasswordUpdateRsp } from '@/types/api'

/** 发出请求后等待柜台改密结果的上限（契约 webui-ws §5 第 21 条：10 秒未收到只显示未确认，不自动重试） */
export const TD_PASSWORD_UPDATE_TIMEOUT_MS = 10_000

/** 早到暂存上限：每条约 6 个短字段，仅防异常流量下无界增长（正常同时最多一条在途请求） */
const EARLY_RESULTS_LIMIT = 16

type TdPasswordUpdateListener = (rsp: TdPasswordUpdateRsp) => void

const listeners = new Set<TdPasswordUpdateListener>()
const earlyResults = new Map<number, TdPasswordUpdateRsp>()

/** 订阅改密结果（弹窗 `onMounted` 调用；返回退订函数，`onBeforeUnmount` 调用） */
export function subscribeTdPasswordUpdate(listener: TdPasswordUpdateListener): () => void {
  listeners.add(listener)
  return () => {
    listeners.delete(listener)
  }
}

/**
 * 运行时载荷校验并归一（WS 载荷不可信：非法形状直接丢弃，不影响任何在途状态）。
 * 返回 `null` 表示非法帧；合法帧返回与 schema 同形的对象（不额外补字段）。
 */
function normalizeTdPasswordUpdateRsp(raw: unknown): TdPasswordUpdateRsp | null {
  if (!raw || typeof raw !== 'object') return null
  const r = raw as Record<string, unknown>
  if (typeof r.account_id !== 'string' || r.account_id === '') return null
  if (r.password_type !== 'U' && r.password_type !== 'A') return null
  if (typeof r.error_id !== 'number' || !Number.isInteger(r.error_id)) return null
  if (typeof r.error_msg !== 'string') return null
  if (typeof r.time !== 'number' || !Number.isInteger(r.time)) return null
  if (typeof r.request_id !== 'number' || !Number.isInteger(r.request_id)) return null
  return {
    account_id: r.account_id,
    password_type: r.password_type,
    error_id: r.error_id,
    error_msg: r.error_msg,
    time: r.time,
    request_id: r.request_id,
  }
}

/**
 * 分发一条 `td_password_update_rsp`（`wsHandlers.ts` 的 handler 调用）。
 *
 * 不筛选、不判归属：每个监听器自己按 `account_id + request_id` 决定是否认领
 * （与 `notifyOrderTicketReport` 同一分工）。`request_id > 0` 的合法帧同步记入早到暂存。
 */
export function notifyTdPasswordUpdate(raw: unknown): void {
  const rsp = normalizeTdPasswordUpdateRsp(raw)
  if (rsp === null) return
  if (rsp.request_id > 0) {
    earlyResults.set(rsp.request_id, rsp)
    while (earlyResults.size > EARLY_RESULTS_LIMIT) {
      const oldest = earlyResults.keys().next().value
      if (oldest === undefined) break
      earlyResults.delete(oldest)
    }
  }
  for (const listener of listeners) listener(rsp)
}

/** 认领并删除 `request_id` 对应的早到结果；未命中返回 `null`（仅正整数可查询） */
export function takeEarlyTdPasswordResult(requestId: number): TdPasswordUpdateRsp | null {
  if (!Number.isInteger(requestId) || requestId <= 0) return null
  const rsp = earlyResults.get(requestId)
  if (rsp === undefined) return null
  earlyResults.delete(requestId)
  return rsp
}

/** 测试专用：清空监听器与早到暂存（模块级单例会跨用例泄漏） */
export function resetTdPasswordUpdateForTest(): void {
  listeners.clear()
  earlyResults.clear()
}
