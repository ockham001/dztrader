/**
 * 策略文件工作区的纯展示/错误映射（#1313，契约 rest §2.14「策略文件工作区」/ §4）。
 *
 * 机器码（snake_case）一律映射为可读中文；只读原因按服务端枚举映射；行尾口径
 * `lf` / `crlf` / `mixed` 转成可读标签。服务端 `state` 是唯一门禁权威，本模块不推断。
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

/** 服务端只读原因枚举 → 可读中文 */
export function strategyFileReadOnlyReasonText(
  reason: StrategyWorkspaceReadOnlyReason | string | null | undefined,
): string {
  if (!reason) return ''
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
