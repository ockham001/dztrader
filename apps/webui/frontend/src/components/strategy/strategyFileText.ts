/**
 * 策略文件工作区的纯展示/错误映射（#1313 只读；#1314 保存错误与只读原因兜底；
 * 契约 rest §2.14「策略文件工作区」/ §4）。
 *
 * 机器码（snake_case）一律映射为可读中文；只读原因按服务端枚举映射；行尾口径
 * `lf` / `crlf` / `mixed` 转成可读标签。服务端 `state` / `editable` 是唯一门禁权威，
 * 本模块不推断。
 */
import { ApiError, ApiTimeoutError } from '@/api/client'
import type {
  StrategyWorkspaceEntry,
  StrategyWorkspaceReadOnlyReason,
} from '@/types/api'

/** 日志只读视图的尾部字节数（契约：约 256 KiB，按行对齐） */
export const STRATEGY_LOG_TAIL_BYTES = 256 * 1024

const READ_ONLY_REASON_TEXT: Record<StrategyWorkspaceReadOnlyReason, string> = {
  state_protected: '策略运行中，只读',
  binary: '二进制文件',
  too_large: '超过 1 MiB，只读截断',
  entry_exe: '入口可执行文件',
  not_text: '非文本文件',
}

/** 服务端只读原因枚举 → 可读中文；缺失（editable!==true 无 reason）时用调用方兜底文案 */
export function strategyFileReadOnlyReasonText(
  reason: StrategyWorkspaceReadOnlyReason | string | null | undefined,
  fallback = '',
): string {
  if (!reason) return fallback
  return READ_ONLY_REASON_TEXT[reason as StrategyWorkspaceReadOnlyReason] ?? '当前文件只读'
}

/** 文件树 / 详情展示的类型文本文案 */
export function strategyFileTypeText(
  entry: Pick<StrategyWorkspaceEntry, 'type'> | null | undefined,
): string {
  if (!entry) return ''
  if (entry.type === 'directory') return '目录'
  if (entry.type === 'symlink') return '符号链接'
  return '文件'
}

/** 行尾口径 → 可读标签（`lf` → `LF`；`mixed` → 混合） */
export function strategyLineEndingText(value: string | null | undefined): string {
  if (value === 'lf') return 'LF'
  if (value === 'crlf') return 'CRLF'
  if (value === 'mixed') return '混合'
  return value ?? ''
}

/** mtime 展示：服务端返回 ISO 8601 UTC，原样显示（缺失用占位） */
export function formatStrategyFileMtime(mtime: string | null | undefined): string {
  return typeof mtime === 'string' && mtime.length > 0 ? mtime : '—'
}

/** 根相对 POSIX 路径的 basename（下载文件名 / 标签兜底） */
export function strategyFileBaseName(path: string | null | undefined): string {
  if (typeof path !== 'string' || path.length === 0) return ''
  const normalized = path.replace(/\\/g, '/')
  const slash = normalized.lastIndexOf('/')
  return slash >= 0 ? normalized.slice(slash + 1) : normalized
}

const WORKSPACE_CODE_TEXT: Record<string, string> = {
  admin_required: '仅管理员可访问策略文件',
  strategy_not_found: '策略不存在或已被移除',
  invalid_path: '路径非法',
  file_forbidden: '无权访问该文件',
  not_text_file: '非文本文件，无法预览',
  invalid_file_kind: '文件查看类型非法',
  file_not_registered: '未登记对应文件路径',
  file_not_found: '文件不存在或不可读',
  invalid_log_name: '日志文件名非法',
  log_not_found: '日志文件不存在',
  config_too_large: '配置文件过大（超过 1 MiB）',
  range_not_satisfiable: '下载范围无效（文件可能已变化）',
  invalid_body: '请求参数非法',
  invalid_json: '请求体不是合法 JSON',
  strategy_read_only: '策略运行或受保护状态，只读',
  confirmation_required: '【需确认】该操作涉及受保护文件，需要确认后才能继续',
  file_exists: '目标已存在，请更换路径或名称',
  file_busy: '文件正被其他操作占用，请稍后重试',
  too_many_transfers: '并发传输过多，请稍后重试',
  file_too_large: '文件过大（上传上限 4 MiB）',
}

/**
 * 工作区 REST 失败 → 可读中文（按 `code` 分类；超时单列；不把机器码作为唯一文案）。
 */
export function strategyFileErrorText(error: unknown): string {
  if (error instanceof ApiTimeoutError) return '请求超时，请稍后重试'
  if (error instanceof ApiError) {
    const code = typeof error.body?.code === 'string' ? error.body.code : ''
    if (code && WORKSPACE_CODE_TEXT[code]) return WORKSPACE_CODE_TEXT[code]
    if (error.status === 403) return '无权访问该文件'
    if (error.status === 404) return '文件不存在或不可读'
    if (error.status === 401) return '登录已失效，请重新登录'
    if (error.status === 503) return '服务暂不可用，请稍后重试'
    return `请求失败（HTTP ${error.status}）`
  }
  return '请求失败，请重试'
}

// ===== 保存错误映射（#1314，契约 rest §2.14「策略文件工作区」/ §4）=====
const SAVE_CODE_TEXT: Record<string, string> = {
  ...WORKSPACE_CODE_TEXT,
  strategy_running: '策略运行中，暂不可保存',
  restart_pending: '策略崩溃后挂起重启中，暂不可保存',
  etag_mismatch: '文件已被其他会话修改，请选择比较、重新加载或放弃',
  invalid_text_content: '文本内容非法（不能包含 NUL 字符）',
  file_too_large: '文件过大（超过 1 MiB）',
  file_write_failed: '文件写入失败，请重试',
  unsupported_config_format: '不支持的配置格式（仅支持 JSON / TOML / INI / YAML / TXT，XML 不支持）',
}

/** 行 / 列（契约 rest §2.14：1 起始）；缺失或非正数返回 null */
function saveErrorPosition(value: unknown): number | null {
  if (typeof value !== 'number' || !Number.isFinite(value) || value < 1) return null
  return Math.trunc(value)
}

/** 语法错误合成文案：行 / 列（可选，1 起始）+ 后端可读原因（error 文本） */
function configSyntaxSaveErrorText(body: ApiError['body']): string {
  const reason = typeof body?.error === 'string' ? body.error.trim() : ''
  const line = saveErrorPosition(body?.line)
  const column = saveErrorPosition(body?.column)
  let location = ''
  if (line !== null && column !== null) location = `第 ${line} 行第 ${column} 列`
  else if (line !== null) location = `第 ${line} 行`
  else if (column !== null) location = `第 ${column} 列`
  if (location) return reason ? `语法错误：${location} — ${reason}` : `语法错误：${location}`
  if (reason) return `语法错误：${reason}`
  return '配置语法错误'
}

/**
 * 保存（`PUT .../files/content` 与 `PUT .../config`）失败 → 可读中文：
 * - 409 `strategy_running` / `restart_pending` / `strategy_read_only` 与 413 大小分类映射；
 * - 400 `invalid_config_syntax` 展示「第 X 行第 Y 列」+ 后端 error 文本；
 * - 500 无 code 的 `config write failed` 与带 code 的 `file_write_failed` 分别提示；
 * - 不把机器码作为唯一文案；其余回落 `strategyFileErrorText`。
 */
export function strategyFileSaveErrorText(error: unknown): string {
  if (error instanceof ApiTimeoutError) return '保存请求超时，请刷新文件确认是否已保存'
  if (error instanceof ApiError) {
    const code = typeof error.body?.code === 'string' ? error.body.code.trim() : ''
    if (code === 'invalid_config_syntax') return configSyntaxSaveErrorText(error.body)
    if (code && SAVE_CODE_TEXT[code]) return SAVE_CODE_TEXT[code]
    if (!code && error.status === 500 && typeof error.body?.error === 'string'
      && error.body.error.trim().toLowerCase() === 'config write failed') {
      return '配置写入失败，请重试'
    }
    return strategyFileErrorText(error)
  }
  return '保存失败，请重试'
}

// ===== 文件管理操作错误映射（#1315，契约 rest §2.14「策略文件工作区」/ 错误表）=====
export type StrategyFileOperationErrorContext = 'general' | 'save' | 'upload'

const OPERATION_CODE_TEXT: Record<string, string> = {
  ...SAVE_CODE_TEXT,
  invalid_path: '路径非法（不能使用绝对路径、.. 或系统保留名）',
}

const OPERATION_FILE_TOO_LARGE_TEXT: Record<StrategyFileOperationErrorContext, string> = {
  general: '文件过大（上传上限 4 MiB，文本保存上限 1 MiB）',
  upload: '文件过大（超过 4 MiB）',
  save: '文件过大（超过 1 MiB）',
}

/**
 * 文件管理写操作（新建 / 上传 / 移动 / 删除）失败 → 可读中文（#1315）：
 * - `confirmation_required` / `file_exists` / `file_busy` / `too_many_transfers` /
 *   `strategy_read_only` / `invalid_path` / `file_forbidden` / `not_text_file` /
 *   `invalid_body` 等按 code 映射；
 * - `file_too_large` 按上下文区分上传上限 4 MiB 与文本保存上限 1 MiB；
 * - 超时、无 code 500 `config write failed` 单列；其余回落 `strategyFileErrorText`；
 * - 不把机器码作为唯一文案。
 */
export function strategyFileOperationErrorText(
  error: unknown,
  context: StrategyFileOperationErrorContext = 'general',
): string {
  if (error instanceof ApiTimeoutError) return '请求超时，请稍后重试'
  if (error instanceof ApiError) {
    const code = typeof error.body?.code === 'string' ? error.body.code.trim() : ''
    if (code === 'file_too_large') return OPERATION_FILE_TOO_LARGE_TEXT[context]
    if (code && OPERATION_CODE_TEXT[code]) return OPERATION_CODE_TEXT[code]
    if (!code && error.status === 500 && typeof error.body?.error === 'string'
      && error.body.error.trim().toLowerCase() === 'config write failed') {
      return '配置写入失败，请重试'
    }
    if (error.status === 500) return '服务端错误，操作未完成，请稍后重试'
    return strategyFileErrorText(error)
  }
  return '操作失败，请重试'
}

// ===== 操作记录 / 回收站历史展示文案（#1316，契约 rest §2.14）=====
const BACKUP_KIND_TEXT: Record<string, string> = {
  version: '版本快照',
  trash: '回收站',
}

const BACKUP_STATE_TEXT: Record<string, string> = {
  active: '可恢复',
  restored: '已恢复',
  purged: '已清理',
}

const AUDIT_ACTION_TEXT: Record<string, string> = {
  save: '保存',
  upload: '上传',
  download: '下载',
  create: '新建',
  delete: '删除',
  move: '移动',
  rename: '重命名',
  restore: '恢复',
}

const AUDIT_RESULT_TEXT: Record<string, string> = {
  ok: '成功',
  failed: '失败',
}

const AUDIT_REASON_TEXT: Record<string, string> = {
  invalid_path: '路径非法',
  file_forbidden: '无权访问',
  file_not_found: '文件不存在',
  strategy_read_only: '只读状态',
  confirmation_required: '需要确认',
  file_exists: '目标已存在',
  file_busy: '文件被占用',
  etag_mismatch: '版本冲突',
  file_too_large: '文件过大',
  config_too_large: '配置过大',
  invalid_config_syntax: '配置语法错误',
  unsupported_config_format: '不支持的配置格式',
  write_failed: '写入失败',
  file_write_failed: '写入失败',
  invalid_body: '请求参数非法',
  invalid_json: '请求数据非法',
  invalid_file_kind: '文件类型非法',
  restart_pending: '等待重启，暂不可写',
  strategy_running: '策略运行中，暂不可写',
  not_text_file: '不是文本文件',
  invalid_text_content: '文本内容非法',
  file_not_registered: '登记文件不存在',
  invalid_log_name: '日志名非法',
  log_not_found: '日志不存在',
  timeout: '传输超时',
  internal_error: '服务端错误',
  backup_lookup_failed: '备份查询失败',
  backup_corrupt: '备份损坏',
  backup_missing: '备份文件缺失',
  backup_not_active: '备份不可恢复',
  backup_failed: '备份失败',
  too_many_transfers: '并发传输过多',
  range_not_satisfiable: '下载范围无效',
}

/** 备份类别 → 可读中文（`version` → 版本快照 / `trash` → 回收站） */
export function strategyFileBackupKindText(kind: string | null | undefined): string {
  if (!kind) return ''
  return BACKUP_KIND_TEXT[kind] ?? kind
}

/** 备份状态 → 可读中文（`active` → 可恢复 / `restored` → 已恢复 / `purged` → 已清理） */
export function strategyFileBackupStateText(state: string | null | undefined): string {
  if (!state) return ''
  return BACKUP_STATE_TEXT[state] ?? state
}

/** 审计动作 → 可读中文（未知动作原样展示） */
export function strategyFileAuditActionText(action: string | null | undefined): string {
  if (!action) return ''
  return AUDIT_ACTION_TEXT[action] ?? action
}

/** 审计结果 → 可读中文（`ok` → 成功 / `failed` → 失败） */
export function strategyFileAuditResultText(result: string | null | undefined): string {
  if (!result) return ''
  return AUDIT_RESULT_TEXT[result] ?? result
}

/** 审计失败原因码 → 可读中文（未知原因原样展示） */
export function strategyFileAuditReasonText(reason: string | null | undefined): string {
  if (!reason) return ''
  return AUDIT_REASON_TEXT[reason] ?? reason
}

/** sha256 展示缩写（保留前缀并在 title 中提供完整值） */
export function strategyFileShortSha(sha: string | null | undefined): string {
  if (typeof sha !== 'string' || sha.length === 0) return '—'
  return sha.length > 16 ? `${sha.slice(0, 12)}…` : sha
}
