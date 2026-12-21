// 策略管理错误文案映射（契约 rest §2.14 错误表 / 契约 webui-ws §2.3）：
// 机器码（snake_case）一律转成可读中文，不把机器码当唯一文案展示；
// 503 表示请求未到达主进程（可直接重试）。
import { ApiError, ApiTimeoutError } from '@/api/client'
import { strategyStateDisplay } from '@/composables/strategyState'
import type { StrategyItem, StrategyRegisterResult } from '@/types/api'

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
  strategy_running: '策略运行中，停止后才能编辑配置',
  restart_pending: '策略崩溃后挂起重启中，暂不可编辑配置',
  etag_mismatch: '配置已被其他会话修改，请重新加载后再保存',
  invalid_config_syntax: '配置语法错误',
  unsupported_config_format: '不支持的配置格式（仅支持 JSON / TOML / INI / YAML / TXT，XML 不支持）',
  invalid_console_config: '保留配置非法（四项均须为正整数）',
  input_too_long: '输入内容超过单页上限（1 MiB），未发送',
  strategy_not_running: '策略未在运行，无法发送输入',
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

/** 行 / 列（契约 rest §2.14：1 起始）；缺失或非正数返回 null */
function configErrorPosition(value: unknown): number | null {
  if (typeof value !== 'number' || !Number.isFinite(value) || value < 1) return null
  return Math.trunc(value)
}

/** 语法错误合成文案：行 / 列（可选）+ 后端可读原因（error 文本） */
function configSyntaxErrorText(body: ApiError['body']): string {
  const reason = typeof body?.error === 'string' ? body.error.trim() : ''
  const line = configErrorPosition(body?.line)
  const column = configErrorPosition(body?.column)
  let location = ''
  if (line !== null && column !== null) location = `第 ${line} 行第 ${column} 列`
  else if (line !== null) location = `第 ${line} 行`
  else if (column !== null) location = `第 ${column} 列`
  if (location) return reason ? `语法错误：${location} — ${reason}` : `语法错误：${location}`
  if (reason) return `语法错误：${reason}`
  return API_CODE_TEXT.invalid_config_syntax
}

/**
 * 策略配置保存（PUT /api/strategies/{id}/config，契约 rest §2.14「配置保存」/ 错误表）失败文案：
 * - 409 按 code 区分：strategy_running / restart_pending / etag_mismatch；
 * - 400 invalid_config_syntax：尽量展示后端 line / column（1 起始）与可读原因；
 * - 413 config_too_large、400 unsupported_config_format 与其余码走 strategyApiErrorText。
 */
export function strategyConfigSaveErrorText(error: unknown): string {
  if (error instanceof ApiTimeoutError) return '请求超时，请刷新配置确认是否已保存'
  if (error instanceof ApiError) {
    const code = typeof error.body?.code === 'string' ? error.body.code : undefined
    if (code === 'invalid_config_syntax') return configSyntaxErrorText(error.body)
  }
  return strategyApiErrorText(error)
}

/**
 * 配置不可编辑原因（契约 rest §4 / §2.14 错误表口径）：
 * Running / 挂起重启复用 API_CODE_TEXT 的 409 code 文案，与保存被拒文案单源；
 * Starting / Stopping / enabled=true+Stopped / 兜底文案也只在此定义一次。
 */
export function strategyConfigDisabledReason(
  strategy: Pick<StrategyItem, 'enabled' | 'state' | 'restart_pending'> | null,
): string {
  if (!strategy) return '当前状态不可编辑配置'
  if (strategy.restart_pending === true) return API_CODE_TEXT.restart_pending
  if (strategy.state === 'Running') return API_CODE_TEXT.strategy_running
  if (strategy.state === 'Starting') return '策略启动中，暂不可编辑配置'
  if (strategy.state === 'Stopping') return '策略停止中，暂不可编辑配置'
  if (strategy.enabled === true && strategy.state === 'Stopped') {
    return '策略期望运行但当前已停止，暂不可编辑配置'
  }
  return '当前状态不可编辑配置'
}

/** 策略列表加载失败文案 */
export function strategyLoadErrorText(error: unknown): string {
  if (error instanceof ApiError && error.status === 403) return '无权限查看策略列表'
  return '加载策略列表失败，请重试'
}

// ===== 策略控制台历史（#1010，契约 rest §2.14「控制台历史」）=====
const CONSOLE_IO_REASON_TEXT: Record<string, string> = {
  not_found: '策略库不存在或尚未建立',
  schema_mismatch: '策略库版本不匹配',
  open_failed: '策略库打开失败',
  busy: '策略库繁忙，请稍后重试',
  query_failed: '策略历史查询失败',
}

/** 控制台历史降级原因（available:false 的 reason）→ 可读中文（不得只显示机器码） */
export function strategyConsoleIoReasonText(reason: string | null | undefined): string {
  if (!reason) return '控制台历史暂不可用'
  return CONSOLE_IO_REASON_TEXT[reason] ?? `控制台历史暂不可用（${reason}）`
}

/**
 * 控制台历史请求失败 → 可读中文：超时单列，其余复用 `strategyApiErrorText` 口径
 * （404 strategy_not_found / 403 admin_required / 400 invalid_body 等统一映射）。
 */
export function strategyConsoleIoErrorText(error: unknown): string {
  if (error instanceof ApiTimeoutError) return '请求超时，请稍后重试'
  return strategyApiErrorText(error)
}

// ===== 策略控制台实时输出（#1012，契约 webui-ws §2.3 strategy_output_unsubscribed）=====
const STRATEGY_OUTPUT_UNSUBSCRIBED_REASON_TEXT: Record<string, string> = {
  'send failures': '实时输出推送连续发送失败，已停止订阅',
  strategy_removed: '策略已被移除，实时输出已停止',
}

/**
 * 服务端主动退订策略输出原因（`strategy_output_unsubscribed.reason`）→ 可读中文；
 * 空 / 未知原因走兜底文案，不得只展示机器码原文。
 */
export function strategyOutputUnsubscribedReasonText(reason: string | null | undefined): string {
  if (!reason) return '实时输出已停止'
  return STRATEGY_OUTPUT_UNSUBSCRIBED_REASON_TEXT[reason] ?? '实时输出已停止'
}

// ===== 策略控制台保留配置（#1011，契约 rest §2.14「策略控制台保留配置」）=====
/**
 * 保留配置读取（GET /api/strategy-console/config）失败 → 可读中文：
 * 503 = 镜像未就绪（契约 §2.8 先例，无 code），给固定可重试文案；
 * 超时单列；其余复用 `strategyApiErrorText` 口径。
 */
export function strategyConsoleConfigLoadErrorText(error: unknown): string {
  if (error instanceof ApiTimeoutError) return '读取保留配置超时，请重试'
  if (error instanceof ApiError && error.status === 503) return '保留配置尚未就绪，请稍后重试'
  return strategyApiErrorText(error)
}

/**
 * 保留配置保存（PUT /api/strategy-console/config）失败 → 可读中文：
 * 400 invalid_console_config / 403 admin_required / 503 等统一映射；
 * 超时单列（请求结果不明，提示刷新确认）。
 */
export function strategyConsoleConfigSaveErrorText(error: unknown): string {
  if (error instanceof ApiTimeoutError) return '保存请求超时，请刷新保留配置确认是否已生效'
  return strategyApiErrorText(error)
}

// ===== 策略控制台输入（#1013，契约 rest §2.14「控制台输入」/ §4）=====
/**
 * 控制台输入（POST /api/strategies/{id}/console/input）失败 → 可读中文：
 * - 超时单列：写端点超时 = 结果未确认（输入是否已送达未知），文案不得说已失败、不得自动重试；
 * - 403 admin_required / 409 strategy_not_running / 400 input_too_long / 503 等复用统一映射。
 */
export function strategyConsoleInputErrorText(error: unknown): string {
  if (error instanceof ApiTimeoutError) {
    return '发送超时，输入是否送达未确认，请查看回显或历史确认'
  }
  return strategyApiErrorText(error)
}

/**
 * 控制台输入禁用原因（契约 rest §4 / §2.14「控制台输入」）：
 * - 仅 `state=Running && enabled=true` 可用（返回 ''）；
 * - 策略状态缺失 → 明确原因（不静默禁用）；
 * - 非 Running（含 status 映射）复用 `strategyStateDisplay` 的文本标签，不另抄映射表；
 * - 禁用原因必须是可见中文，不得只靠颜色或只给机器码。
 */
export function strategyConsoleInputDisabledReason(
  strategy: Pick<StrategyItem, 'enabled' | 'state' | 'restart_pending'> | null | undefined,
): string {
  if (!strategy) return '未获取到策略状态，暂不可发送输入'
  if (strategy.state === 'Running') {
    if (strategy.enabled === true) return ''
    return '策略未启用（enabled=false），暂不可发送输入'
  }
  const stateText = strategyStateDisplay(
    strategy.state,
    strategy.enabled === true,
    strategy.restart_pending === true,
  ).text
  return `策略当前${stateText}，无法发送输入`
}
