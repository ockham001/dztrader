// 数据浏览器的用户可读文案（单一真相源）：行情库不可用原因 / 删除失败码 / 删除语义提示。
//
// 契约来源：契约 rest §2.11.3（读端点的降级 reason）、§2.11.4（删除端点的真错误 code 族）、
// §2.11.5（两张表的删除语义不对称）、§4「前端义务」的数据浏览器段：
// - 删除失败必须按 `code` 展示真错误（尤其 500 `delete_failed` 的「结果未确认」，
//   不得说成已删除），不得当降级静默吞掉、不得自动重试；
// - `instruments` 的删除是尽力而为（td 下次全量同步会写回），UI 必须说清。
//
// 为什么独立成 composable 模块：store 与视图必须同源（与 `tdAccountErrors.ts` 同型）；
// 删除端点 503 的 `reason` 与读端点是同一套原因码，文案也从这里取。
// 依赖方向是 store → 本模块（单向），不反向 import store，避免循环依赖。

import { ApiError, ApiTimeoutError } from '@/api/client'
import type { DataBrowserDegradedReason } from '@/types/dataBrowser'

/**
 * 行情库不可用原因 → 用户可读中文（契约 rest §2.11.3 的 `reason` 取值）。
 *
 * 与 `composables/tdListStore` 的 `TD_DEGRADED_REASON_TEXT` 同型：只映射原因，
 * 不在这里拼「共 0 行」之类会冒充数据的文案（契约 rest §4：可用性降级不得显示 0 行）。
 */
export const DATA_BROWSER_REASON_TEXT: Record<DataBrowserDegradedReason, string> = {
  not_found: '行情库尚未建立',
  schema_mismatch: '行情库版本与当前程序不符',
  open_failed: '行情库打开失败',
  busy: '行情库繁忙',
}

/**
 * 行查询降级提示文案（`available:false` 时展示）。
 *
 * **降级 ≠ 空表**：行情库不可读时没有任何行数事实，文案只说「读不到」，
 * 不提行数、不显示表格（契约 rest §2.11.3 / §4）。
 */
export function dataBrowserDegradedText(reason: DataBrowserDegradedReason | null): string {
  const detail = reason ? DATA_BROWSER_REASON_TEXT[reason] : '未知原因'
  return `行情库不可用（${detail}），暂时无法读取数据`
}

// ===== 删除行失败文案（契约 rest §2.11.4 的 code 族 + 超时/网络）=====

/** 删除端点可能返回的机器码（契约 rest §2.11.4 错误表） */
export type DataBrowserDeleteErrorCode =
  | 'admin_required'
  | 'invalid_table'
  | 'invalid_rows'
  | 'too_many_rows'
  | 'store_unavailable'
  | 'delete_failed'

/** 403：非 admin（体验优化入口已禁用；服务端 403 是权威兜底） */
export const DATA_BROWSER_DELETE_ADMIN_TEXT = '仅管理员可删除行'

/** 400 `too_many_rows`：单次上限 1000 行（契约 rest §2.11.4） */
export const DATA_BROWSER_DELETE_TOO_MANY_TEXT = '一次最多删除 1000 行，请分批删除'

/** 400 `invalid_table` / `invalid_rows`：请求形态非法（前端组装错误或表已变更） */
export const DATA_BROWSER_DELETE_REQUEST_INVALID_TEXT = '删除请求无效，请刷新页面后重试'

/**
 * 500 `delete_failed` / 超时 / 网络失败 → **结果未确认**（契约 rest §2.11.4 / §4）。
 *
 * 绝不能说成已删除，也不能说成肯定没执行：写端点可能已提交，只能让用户刷新看真相。
 */
export const DATA_BROWSER_DELETE_UNCONFIRMED_TEXT = '删除结果未确认，请刷新后查看实际数据'

/** 401：会话失效（`api/client.ts` 已经清会话并跳登录，此处文案兜底） */
export const DATA_BROWSER_DELETE_UNAUTHORIZED_TEXT = '登录已失效，请重新登录'

/** 无 code / 未知 code 的兜底文案（不把英文 error / snake_case 码回显给用户） */
export const DATA_BROWSER_DELETE_FALLBACK_TEXT = '删除失败，请稍后重试'

/**
 * 删除端点 503 的 `reason` → 中文（契约 rest §2.11.4）。
 *
 * `busy` 在**写者档**是「15 s 写锁等待超时」（ADR 0073 决策 2），与读端点 200 ms
 * 读锁档同名不同档：直接复用「行情库繁忙」会掩盖「等了 15 秒没拿到写锁」这一事实。
 */
const DELETE_STORE_REASON_TEXT: Record<DataBrowserDegradedReason, string> = {
  not_found: DATA_BROWSER_REASON_TEXT.not_found,
  schema_mismatch: DATA_BROWSER_REASON_TEXT.schema_mismatch,
  open_failed: DATA_BROWSER_REASON_TEXT.open_failed,
  busy: '写锁等待超时（15 秒）',
}

/** 503 `store_unavailable` 文案：「删除未执行」是服务端预检结论，必须写明 */
export function dataBrowserDeleteStoreUnavailableText(reason: unknown): string {
  const known = typeof reason === 'string' &&
    Object.prototype.hasOwnProperty.call(DELETE_STORE_REASON_TEXT, reason)
  const detail = known
    ? DELETE_STORE_REASON_TEXT[reason as DataBrowserDegradedReason]
    : '原因未知'
  return `行情库不可用（${detail}），删除未执行`
}

/**
 * 删除失败码 → 用户可读文案（契约 rest §2.11.4 / §4）。
 *
 * 按 **code / 状态码**分类映射，绝不回显英文 `error` 或 snake_case code：
 * - 超时 / 网络（非 `ApiError`）→「结果未确认」（请求可能已到达服务端）；
 * - 403 / `admin_required` → 仅管理员；
 * - 400 族 → 分批 / 请求无效；
 * - 503 `store_unavailable` → 行情库不可用 + 「删除未执行」（预检拒绝，不是未知）；
 * - 500 `delete_failed` / 其它 5xx →「结果未确认」。
 */
export function dataBrowserDeleteErrorText(error: unknown): string {
  if (error instanceof ApiTimeoutError) return DATA_BROWSER_DELETE_UNCONFIRMED_TEXT
  // 网络中断没有可用响应：无法断言请求是否到达服务端 → 保守说「结果未确认」
  if (!(error instanceof ApiError)) return DATA_BROWSER_DELETE_UNCONFIRMED_TEXT
  const code = error.body?.code
  if (error.status === 401) return DATA_BROWSER_DELETE_UNAUTHORIZED_TEXT
  if (code === 'admin_required' || error.status === 403) return DATA_BROWSER_DELETE_ADMIN_TEXT
  if (code === 'too_many_rows') return DATA_BROWSER_DELETE_TOO_MANY_TEXT
  if (code === 'invalid_table' || code === 'invalid_rows') {
    return DATA_BROWSER_DELETE_REQUEST_INVALID_TEXT
  }
  if (code === 'store_unavailable' || error.status === 503) {
    return dataBrowserDeleteStoreUnavailableText(error.body?.reason)
  }
  if (code === 'delete_failed' || error.status >= 500) {
    return DATA_BROWSER_DELETE_UNCONFIRMED_TEXT
  }
  return DATA_BROWSER_DELETE_FALLBACK_TEXT
}

/**
 * 失败是否属于「结果未确认」（500 `delete_failed` / 超时 / 网络）。
 *
 * 用途：只有这一类才允许**自动刷新列表**（GET，让用户看到真相）。
 * 刷新不是重试删除——删除请求永远不自动重发（契约 rest §4）；503 是预检拒绝
 * （删除未执行，结论确定），不需要刷新。
 */
export function isDataBrowserDeleteOutcomeUnknown(error: unknown): boolean {
  if (error instanceof ApiTimeoutError) return true
  if (!(error instanceof ApiError)) return true
  const code = error.body?.code
  if (code === 'store_unavailable' || error.status === 503) return false
  if (code === 'delete_failed') return true
  return error.status >= 500
}

// ===== 删除语义提示（契约 rest §2.11.5）=====

/**
 * `instruments` 表删除的**尽力而为**提示。
 *
 * 契约 rest §2.11.5：td 下次全量同步会把这些合约 upsert 回来，UI 不得说成永久删除；
 * 三张小节表的删除相反是持久的（播种门禁按表判定，已删行不会下次启动复活）。
 *
 * 为什么按表名标注：表注册表（§2.11.2）没有承载这条语义的字段，这是契约明文指定的
 * 唯一一处语义例外；新增可浏览表默认无提示，不影响「注册表加一条即可浏览」。
 */
export const DATA_BROWSER_EPHEMERAL_DELETE_HINT =
  '删除为尽力而为：td 下次全量同步会把这些合约写回'

/** 某表是否需要在删除入口旁展示「尽力而为」提示（当前只有合约字典） */
export function dataBrowserDeleteHint(tableName: string): string {
  return tableName === 'instruments' ? DATA_BROWSER_EPHEMERAL_DELETE_HINT : ''
}
