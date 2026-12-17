// 交易账户配置写端点的失败码 → 用户可读文案（单一真相源）。
//
// 契约来源：契约 rest §2.9.7 预检清单 + §2.9.7 响应段。写端点失败体为
// `{"error": <human message>, "code": <snake_case code>}`：
// `error` 是英文人类可读消息（排障用），`code` 是机器码、也是前端**唯一**的分支依据
// （不解析 `error` 文本，也**不回显**英文消息给用户——与登录页 loginErrors.ts 同一口径）。
//
// code 全集（契约 rest §2.9.7 预检 1–6，与 HTTP 状态无关地按 code 映射，避免状态码与语义漂移）：
//   admin_required        403  非 admin 角色
//   invalid_gateway       400  目标网关不是已注册的 dztd_* 进程
//   gateway_not_running   409  目标网关当前不是 Running
//   invalid_account_id    400  account_id 非法（空 / > 31 字节 / 字符集 / 与进程名冲突）
//   invalid_account_name  400  account_name 非法（trim 后 > 64 字节 / 控制字符）
//   account_exists        409  account_id 已在注册表（任何网关，含已禁用/离线）
//   account_name_exists   409  account_name 与既有账户的 id 或 name 冲突（展平判定，ADR 0056）
//   account_not_found     404  注册表无该 account_id（PUT/DELETE）
//   account_offline       409  账户不在线（非 Ready；契约 rest §2.9.11–§2.9.13/§2.9.18 复用账户在线守卫）
//
// 为什么本模块是 composable 目录下的独立模块：账户配置页与 store 的失败提示必须同源，
// 与 `loginErrors.ts` / `marketSourceView.ts` 等既有跨 store 文案模块保持同一组织方式。

export type TdAccountErrorCode =
  | 'admin_required'
  | 'invalid_gateway'
  | 'gateway_not_running'
  | 'invalid_account_id'
  | 'invalid_account_name'
  | 'account_exists'
  | 'account_name_exists'
  | 'account_not_found'
  | 'account_offline'

/** 机器码 → 中文文案（契约 rest §2.9.7） */
export const TD_ACCOUNT_ERROR_TEXT: Record<TdAccountErrorCode, string> = {
  admin_required: '需要管理员权限才能修改交易账户',
  invalid_gateway: '目标交易接口不存在或未注册',
  gateway_not_running: '目标交易接口未运行，请先启动进程',
  invalid_account_id: '账户 ID 不合法：仅限可见 ASCII 字符（不含空格、冒号、点号与路径分隔符），最多 31 字节，且不能与已有进程名相同',
  invalid_account_name: '账户名称不合法：最多 64 字节，且不能包含控制字符',
  account_exists: '该账户 ID 已被占用（可能属于其它交易接口），请换一个账户 ID',
  account_name_exists: '该账户名称已被占用（与其它账户的账户 ID 或账户名称冲突），请换一个名称',
  account_not_found: '账户不存在（可能已被删除或未同步），请刷新后重试',
  account_offline: '交易账户未就绪（未登录或离线）',
}

/** 通用失败兜底文案（无 code / 未知 code / HTTP 层失败） */
export const TD_ACCOUNT_ERROR_FALLBACK = '交易账户操作失败'
/** HTTP 层失败（网络/服务不可达，无响应体）文案 */
export const TD_ACCOUNT_NETWORK_ERROR_TEXT = '无法连接服务器，请检查网络后重试'

/**
 * **请求超时**文案（#572）——与 {@link TD_ACCOUNT_NETWORK_ERROR_TEXT} 分开。
 *
 * 为什么不能共用：`status === undefined` 原先只意味着「没连上」，重试是安全的。加了
 * 请求超时之后，它也意味着「连上了、一直没回」——请求**可能已到达服务端并被受理**
 * （账户配置写、会话控制都是写端点）。此时说「无法连接服务器，请检查网络后重试」
 * 是在断言「肯定没发生」，会诱导用户重做一次可能已经生效的写操作。
 */
export const TD_ACCOUNT_REQUEST_TIMEOUT_TEXT =
  '请求超时，未收到服务响应；操作可能已被受理，请稍后刷新列表确认' 

/**
 * 预检之外的「基础设施失败」文案（服务端有响应但不带 code）。
 *
 * 具体形态：dzweb 写事件通道失败回 **503 且不带 code**（契约 rest §2.9.7 的预检 code 族之外，
 * 属"请求未被受理"）。这类失败**不能**说成"无法连接服务器"（服务端明明回应了），也不能
 * 套用任何预检码文案（会误导用户去改账户 ID / 权限）。
 */
export function tdAccountServerErrorText(status: number | undefined): string {
  if (status === 503) return '交易接口服务暂不可用（事件通道未就绪），请稍后重试'
  if (status === 401) return '登录已失效，请重新登录'
  if (status === 403) return TD_ACCOUNT_ERROR_TEXT.admin_required
  return TD_ACCOUNT_ERROR_FALLBACK
}

/**
 * 失败码 → 用户可读文案；未知/非法码统一兜底文案（绝不回显 snake_case 或英文 error）。
 * @param code 后端错误体的 `code` 字段（运行时不可信，故入参为 unknown）
 */
export function tdAccountErrorText(code: unknown): string {
  if (typeof code === 'string' && Object.prototype.hasOwnProperty.call(TD_ACCOUNT_ERROR_TEXT, code)) {
    return TD_ACCOUNT_ERROR_TEXT[code as TdAccountErrorCode]
  }
  return TD_ACCOUNT_ERROR_FALLBACK
}

/**
 * 从运行时错误对象取出机器码（`ApiError.body.code`）。
 *
 * store 侧捕获的是任意 Error，不能假定形状：非 `ApiError`（网络中断等）返回 undefined，
 * 由调用方回落到 {@link TD_ACCOUNT_NETWORK_ERROR_TEXT}（无 HTTP 响应）
 * 或 {@link tdAccountServerErrorText}（有响应但不带 code，如 503）。
 */
export function tdAccountErrorCodeOf(error: unknown): string | undefined {
  const body = (error as { body?: { code?: unknown } } | null | undefined)?.body
  const code = body?.code
  return typeof code === 'string' ? code : undefined
}

/**
 * 从运行时错误对象取出 HTTP 状态码（`ApiError.status`）。
 * 非 `ApiError`（网络中断/超时）没有状态码 → undefined，据此区分「服务端拒绝」与「没连上」。
 */
export function tdAccountErrorStatusOf(error: unknown): number | undefined {
  const status = (error as { status?: unknown } | null | undefined)?.status
  return typeof status === 'number' && Number.isFinite(status) ? status : undefined
}

/**
 * 出入金失败文案（契约 webui-ws §5 第 22 条）：优先非空 `error_msg`，为空时用带错误码的中文兜底。
 * 调用方须先做敏感值过滤（`error_msg` 不得携带本次提交的密码值；命中时传空串回落兜底）。
 */
export function tdTransferErrorText(errorMsg: string, errorId: number): string {
  const msg = errorMsg.trim()
  return msg !== '' ? msg : `转账失败（错误码 ${errorId}）`
}

/**
 * 出入金被冲正文案（契约 webui-ws §5 第 22 条：`transfer_status == "1"` 为被冲正）：
 * 原因取 `error_msg` 或带错误码的中文兜底，并明确标注「被冲正」。
 */
export function tdTransferReversalText(errorMsg: string, errorId: number): string {
  const msg = errorMsg.trim()
  return msg !== '' ? `转账被冲正：${msg}` : `转账被冲正（错误码 ${errorId}）`
}

/**
 * 银行余额查询失败文案（#934，契约 td-account-ops / webui-ws §5）：优先非空 `error_msg`，
 * 为空时用带错误码的中文兜底。调用方须先做敏感值过滤（`error_msg` 不得携带本次密码值；
 * 命中时传空串回落兜底）。
 */
export function tdBankBalanceErrorText(errorMsg: string, errorId: number): string {
  const msg = errorMsg.trim()
  return msg !== '' ? msg : `银行余额查询失败（错误码 ${errorId}）`
}

/**
 * 银行余额查询 REST 预检/传输失败 → 中文原因（#934，契约 rest §2.9.21）：
 * `code` 优先（`bank_balance_busy` / `admin_required` 等，不展示机器码原文），其次按 HTTP
 * 状态给文案；无响应体/网络失败回落 {@link TD_ACCOUNT_NETWORK_ERROR_TEXT}。
 * 调用方遇到请求超时/无状态无 code 的网络错误须走「结果未确认」分支，不走本映射。
 */
export function tdBankBalanceRestErrorText(error: unknown): string {
  const code = tdAccountErrorCodeOf(error)
  if (code !== undefined) {
    if (code === 'bank_balance_busy') return '已有银行余额查询在途，请稍后重试'
    if (code === 'admin_required') return '需要管理员权限才能查询银行余额'
    return tdAccountErrorText(code)
  }
  const status = tdAccountErrorStatusOf(error)
  if (status === 400) return '银行余额查询请求不合法，请检查输入'
  if (status === 401) return '登录已失效，请重新登录'
  if (status === 403) return '需要管理员权限才能查询银行余额'
  if (status === 503) return tdAccountServerErrorText(503)
  if (status !== undefined) return tdAccountServerErrorText(status)
  return TD_ACCOUNT_NETWORK_ERROR_TEXT
}
