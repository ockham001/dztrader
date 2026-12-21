// 策略管理错误文案映射（契约 rest §2.14 错误表 / 契约 webui-ws §2.3）：
// 机器码（snake_case）一律转成可读中文，不把机器码当唯一文案展示；
// 503 表示请求未到达主进程（可直接重试）。
import { ApiError, ApiTimeoutError } from '@/api/client'
import type { StrategyRegisterResult } from '@/types/api'

const REGISTER_CODE_TEXT: Record<string, string> = {
  invalid_strategy_id: '策略 ID 非法',
  strategy_exists: '已存在同名策略',
  invalid_strategy_entry: '策略条目字段非法',
  entry_not_executable: '入口文件不存在或不可执行',
  md_source_not_registered: '行情源未注册',
  python_not_executable: 'Python 解释器不存在或不可执行',
  config_persist_failed: '配置持久化失败',
}

const API_CODE_TEXT: Record<string, string> = {
  ...REGISTER_CODE_TEXT,
  admin_required: '仅管理员可执行该操作',
  immutable_field: '存在不可修改字段（name / exe / kind 等不可修改）',
  strategy_not_found: '策略不存在或已被移除',
  invalid_json: '请求体不是合法 JSON',
  invalid_body: '请求参数非法',
  invalid_file_kind: '文件查看类型非法',
  file_not_registered: '未登记对应文件路径',
  file_forbidden: '无权读取该文件',
  file_not_found: '文件不存在或不可读',
  invalid_log_name: '日志文件名非法',
  log_not_found: '日志文件不存在',
  config_too_large: '配置文件过大（超过 1 MiB）',
}

/** 注册失败结果（WS strategy_register_result 或后端错误码）→ 可读中文 */
export function strategyRegisterCodeText(code: string | null | undefined): string {
  if (!code) return '策略注册失败'
  return REGISTER_CODE_TEXT[code] ?? `策略注册失败（${code}）`
}

/**
 * WS `strategy_register_result` 失败原因：优先展示后端 error 文本，
 * 缺省时按 code 映射中文说明（不得只给机器码）。
 */
export function strategyRegisterResultText(
  result: Pick<StrategyRegisterResult, 'code' | 'error'>,
): string {
  const error = typeof result.error === 'string' ? result.error.trim() : ''
  if (error) return error
  return strategyRegisterCodeText(result.code)
}

/**
 * REST 请求失败（POST /api/strategies、PATCH /api/strategies/{id}）→ 可读中文。
 * 503 = 请求未到达主进程（无 code），给固定可重试文案。
 */
export function strategyApiErrorText(error: unknown): string {
  if (error instanceof ApiTimeoutError) return '请求超时，请刷新列表确认结果'
  if (error instanceof ApiError) {
    if (error.status === 503) return '请求未到达主进程，请重试'
    const code = typeof error.body?.code === 'string' ? error.body.code : undefined
    if (code && API_CODE_TEXT[code]) return API_CODE_TEXT[code]
    const backendError = typeof error.body?.error === 'string' ? error.body.error.trim() : ''
    if (backendError) return backendError
    if (code) return `请求失败（${code}）`
    return `请求失败（HTTP ${error.status}）`
  }
  if (error instanceof Error && error.message) return error.message
  return '请求失败，请重试'
}

/** 策略列表加载失败文案 */
export function strategyLoadErrorText(error: unknown): string {
  if (error instanceof ApiError && error.status === 403) return '无权限查看策略列表'
  return '加载策略列表失败，请重试'
}
