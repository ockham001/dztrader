/**
 * 导入向导的纯展示/判定逻辑（#823 / 契约 rest §2.12.2–§2.12.5）。
 *
 * 组件只做「渲染 + 串动作」，所有取值标签、失败分类到可操作文案的映射、状态谓词都收在
 * 这里——它是**可单测的纯函数层**，不碰网络 / DOM / Vue。两条纪律：
 *
 * 1. **机器码 → 中文文案的唯一映射点**：错误体只按 `status` / `code` 分支，不回显服务端
 *    英文原文（契约 §2.12.4 三种失败语义必须可分）。
 * 2. **展示标签不是契约**：品类 / 交易所 / 模式 / 范围的 token 以服务端目录为准，这里只
 *    提供中文展示名与说明；未登记 token 原样回显（不猜、不隐藏）。
 */
import { ApiError, ApiTimeoutError } from '@/api/client'
import type { ImportBatchStatus, ImportScope, ImportSkipCounts } from '@/types/dataImport'

/** 交易所 id → 中文名（id 真相源：`libs/core/include/dztrader/core/exchange.h` 注册表） */
const EXCHANGE_LABELS: Readonly<Record<string, string>> = {
  SHFE: '上海期货交易所',
  INE: '上海国际能源交易中心',
  CFFEX: '中国金融期货交易所',
  DCE: '大连商品交易所',
  CZCE: '郑州商品交易所',
  GFEX: '广州期货交易所',
  SSE: '上海证券交易所',
  SZSE: '深圳证券交易所',
  BSE: '北京证券交易所',
}

/** 交易所展示名：未登记的 id 原样返回（目录新增交易所时不会渲染成空白） */
export function exchangeLabel(id: string): string {
  return EXCHANGE_LABELS[id] ?? id
}

/** 品类 id → 中文名（含禁用品类：`index` / `concept` 仍要能显示名字） */
const PRODUCT_CLASS_LABELS: Readonly<Record<string, string>> = {
  futures: '期货',
  option: '期权',
  equity: '股票',
  fund: '基金',
  bond: '债券',
  index: '指数',
  concept: '概念板块',
}

/** 品类展示名：未登记 token 原样返回 */
export function productClassLabel(id: string): string {
  return PRODUCT_CLASS_LABELS[id] ?? id
}

/** 品类说明（引导用户选它做什么；禁用品类的原因来自服务端 `disabled_product_classes[].reason`） */
const PRODUCT_CLASS_DESCRIPTIONS: Readonly<Record<string, string>> = {
  futures: '导入期货合约；补历史或修库时选它。',
  option: '导入期权合约；补期权链时建议同时选期货，否则标的未入库的行会被整行拒绝。',
  equity: '导入沪 / 深 / 京股票（含 B 股）的合约信息。',
  fund: '导入上市基金（ETF / LOF / REITs）的合约信息。',
  bond: '导入债券家族的合约信息（可转债 / 国债逆回购按行级类型码落成各自品类）。',
}

/** 品类说明：未登记 token 返回空串（组件只渲染非空说明） */
export function productClassDescription(id: string): string {
  return PRODUCT_CLASS_DESCRIPTIONS[id] ?? ''
}

/**
 * 禁用品类的展示文本（契约 rest §2.12.1）。
 *
 * **只渲染服务端下发的 `reason`**：前端不得硬编码品类清单或与事实不符的说明，本地化
 * 也只能是等价翻译、不得新增断言。旧文案「没有合约语义字段」已被 #843 真机探针推翻
 * （证券行同时有 `price_tick` 与 `multiplier`），不得复活。
 */
export function disabledProductClassText(reason: string): string {
  return reason
}

/** 导入模式 id → 中文名 */
const MODE_LABELS: Readonly<Record<string, string>> = {
  fill_gaps: '补缺',
  overwrite: '覆盖',
}

/** 导入模式展示名：未登记 token 原样返回 */
export function modeLabel(id: string): string {
  return MODE_LABELS[id] ?? id
}

/**
 * 导入模式说明（契约 instrument §4.2 / #812「两个导入模式的精确语义」）。
 *
 * 两模式都不删除任何现有行；差别只有「空字段补不补」和「gateway 改不改」。
 */
const MODE_DESCRIPTIONS: Readonly<Record<string, string>> = {
  fill_gaps:
    '只把为空 / 哨兵值的字段补上，其余字段保持原样；gateway 不改，仍能看出主来源是 CTP。' +
    '库里没有的合约会新增。',
  overwrite:
    '已存在的行里，提供商能提供的列全部替换成提供商的值，gateway 也换成提供商；库里没有的合约会新增。',
}

/** 导入模式说明：未登记 token 返回空串 */
export function modeDescription(id: string): string {
  return MODE_DESCRIPTIONS[id] ?? ''
}

/** 范围形态 id → 中文名（契约 §2.12.2：两个语义**不得共用一个默认参数**） */
const SCOPE_LABELS: Readonly<Record<string, string>> = {
  latest: '全部历史合约（含已退市）',
  trading_day: '指定交易日的合约集合',
}

/** 范围形态展示名：未登记 token 原样返回（`scope.kind`） */
export function scopeKindLabel(kind: string): string {
  return SCOPE_LABELS[kind] ?? kind
}

/** 范围形态说明：两套语义分别讲清，避免「最新」被误解成「今天」 */
const SCOPE_DESCRIPTIONS: Readonly<Record<string, string>> = {
  latest:
    '提供商返回全部历史合约，包含早已退市的合约。补十年历史的字典时选它。',
  trading_day:
    '只取该交易日仍然存活的合约集合，用于精确复原某一天的市场合约构成；已退市的合约不会出现。',
}

/** 范围形态说明：未登记 token 返回空串 */
export function scopeDescription(kind: string): string {
  return SCOPE_DESCRIPTIONS[kind] ?? ''
}

/**
 * 拒绝原因分类的中文名（契约 §2.12.3 固定词表）。
 *
 * 未登记 code 原样返回——服务端词表扩展时界面不会把它当成「无原因」吞掉。
 */
const REJECT_REASON_LABELS: Readonly<Record<string, string>> = {
  field_invalid: '字段非法或缺失',
  field_too_long: '字段超长',
  namespace_mismatch: '命名空间不一致',
  product_id_unresolved: '合约代码无法重建',
  underlying_unresolved: '期权标的无法判定',
  date_unresolvable: '到期年份无法推断',
}

/** 拒绝原因展示名：未登记 code 原样返回 */
export function rejectReasonLabel(code: string): string {
  return REJECT_REASON_LABELS[code] ?? code
}

/**
 * 映射期跳过原因 → 中文名（契约 rest §2.12.3 的五码**独立固定词表**；#857）。
 *
 * 与 `REJECT_REASON_LABELS` **不共用**：跳过 = 映射期未进暂存，拒绝 = 进了暂存但落库被拒，
 * 两个事实、两个数字、两套词表（契约明确禁止合并呈现）。
 */
const SKIP_REASON_LABELS: Readonly<Record<string, string>> = {
  unsupported_exchange: '交易所未映射',
  virtual_contract: '虚拟 / 连续合约',
  unsupported_product_class: '品类无对应字典值',
  missing_instrument_id: '缺少原生代码',
  option_type_unresolved: '期权类型判定不出',
}

/** 跳过原因展示名：未登记 code 原样返回（服务端词表扩展时不会把原因吞成空白） */
export function skipReasonLabel(code: string): string {
  return SKIP_REASON_LABELS[code] ?? code
}

/** 跳过原因的固定展开顺序 = 契约词表顺序（未登记 code 追加在末尾，不丢） */
const SKIP_REASON_ORDER: readonly string[] = [
  'unsupported_exchange',
  'virtual_contract',
  'unsupported_product_class',
  'missing_instrument_id',
  'option_type_unresolved',
]

/** 一条跳过原因（界面展开的一行） */
export interface SkipReasonEntry {
  code: string
  label: string
  rows: number
}

/**
 * 跳过统计 → 按固定词表顺序展开的 `{code,label,rows}` 列表（只收行数 ≥ 1 的项）。
 *
 * 顺序不依赖服务端 JSON 的键序（JSON 对象语义无序）；未登记 code 追加在末尾而不是被过滤，
 * 避免「服务端新增原因、界面看起来什么都没有」。
 */
export function skipReasonEntries(counts: ImportSkipCounts | null | undefined): SkipReasonEntry[] {
  if (counts === null || counts === undefined) return []
  const entries: SkipReasonEntry[] = []
  const append = (code: string): void => {
    const rows = counts[code]
    if (typeof rows !== 'number' || !Number.isInteger(rows) || rows < 1) return
    entries.push({ code, label: skipReasonLabel(code), rows })
  }
  for (const code of SKIP_REASON_ORDER) append(code)
  for (const code of Object.keys(counts)) {
    if (!SKIP_REASON_ORDER.includes(code)) append(code)
  }
  return entries
}

/** 跳过总行数（0 = 没有跳过；与 `batch.skipped` 省略键同义） */
export function skipRowTotal(counts: ImportSkipCounts | null | undefined): number {
  return skipReasonEntries(counts).reduce((total, entry) => total + entry.rows, 0)
}

/** 批次状态 → 中文名（状态机见契约 §2.12.3） */
const BATCH_STATUS_LABELS: Readonly<Record<ImportBatchStatus, string>> = {
  fetching: '取数中',
  ready: '就绪',
  committing: '提交中',
  committed: '已提交',
  discarded: '已取消',
  abandoned: '已淘汰',
  failed: '失败',
}

/** 批次状态展示名：未知状态原样返回（服务端状态机扩展时不显示空白） */
export function batchStatusLabel(status: string): string {
  return BATCH_STATUS_LABELS[status as ImportBatchStatus] ?? status
}

/** 批次是否处于「正在处理中」：这类状态下前端只能轮询、不得重发写请求（契约 §2.12.4） */
export function isInFlightStatus(status: string): boolean {
  return status === 'fetching' || status === 'committing'
}

/** 日期字符串是否形如 `YYYY-MM-DD` 且是真实日历日（范围选择的前端兜底校验） */
export function isValidTradingDay(value: string): boolean {
  if (!/^\d{4}-\d{2}-\d{2}$/.test(value)) return false
  const [year, month, day] = value.split('-').map(part => Number(part))
  const date = new Date(Date.UTC(year, month - 1, day))
  return (
    date.getUTCFullYear() === year &&
    date.getUTCMonth() === month - 1 &&
    date.getUTCDate() === day
  )
}

/** 把范围选择状态拼成契约 §2.12.2 的 `scope` 对象（两个形态显式二选一） */
export function buildScope(kind: 'latest' | 'trading_day', tradingDay: string): ImportScope {
  // trading_day 时日期由调用方保证已通过 isValidTradingDay（请求体形状非法会被服务端 400）
  return kind === 'trading_day' ? { kind, date: tradingDay } : { kind: 'latest' }
}

/** 范围的一句话描述（批次回显 / 状态面板用；无值返回破折号，不猜默认值） */
export function describeScope(scope: ImportScope | null | undefined): string {
  if (scope === null || scope === undefined) return '—'
  if (scope.kind === 'trading_day') return `${scopeKindLabel('trading_day')}（${scope.date}）`
  return scopeKindLabel(scope.kind)
}

/** 服务端时间戳（UTC ISO8601）→ 本地可读时间；无法解析时原样返回（不吞成空白） */
export function formatTimestamp(iso: string): string {
  if (iso === '') return ''
  const date = new Date(iso)
  if (Number.isNaN(date.getTime())) return iso
  return date.toLocaleString('zh-CN', { hour12: false })
}

// ------------------------------------------------------------------
// 批次失败分类 → 可操作建议（契约 rest §2.12.3 `batch.failure.code`）
// ------------------------------------------------------------------

/** 失败分类的可操作建议：文案只讲「这是什么 + 下一步做什么」，不回显英文原文 */
export interface ImportFailureAdvice {
  /** 失败分类的中文名 */
  title: string
  /** 可操作建议 */
  hint: string
  /** 用户改完前提后可重新取数（其余失败重试无意义） */
  retryable: boolean
  /** 需要先修提供商凭据（向导据此指引到「数据提供商凭据」页） */
  reconfigurable: boolean
}

const FAILURE_ADVICE: Readonly<Record<string, ImportFailureAdvice>> = {
  invalid_credentials: {
    title: '提供商凭据无效',
    hint: '到「数据提供商凭据」页修正终端地址 / 访问令牌后重新取数。',
    retryable: true,
    reconfigurable: true,
  },
  provider_unreachable: {
    title: '提供商终端连不上',
    hint: '确认终端地址与网络连通性（「数据提供商凭据」页的终端地址）后重新取数。',
    retryable: true,
    reconfigurable: true,
  },
  no_data_permission: {
    title: '该账号无此数据包权限',
    hint: '重试没有意义——需要在提供商后台为该账号开通相应数据权限。',
    retryable: false,
    reconfigurable: false,
  },
  scope_exceeded: {
    title: '日期超出账号授权范围',
    hint: '这是参数问题、不是故障：把范围收窄（改选更近的交易日）后重新取数。',
    retryable: true,
    reconfigurable: false,
  },
  rate_limited: {
    title: '提供商触发流控',
    hint: '等一会儿再重新取数（重试需退避），不要连续重发。',
    retryable: true,
    reconfigurable: false,
  },
  provider_error: {
    title: '提供商侧失败',
    hint: '稍后重新取数；若持续失败，查看 dzweb 日志里取数子进程的输出。',
    retryable: true,
    reconfigurable: false,
  },
  internal_error: {
    title: '本地异常',
    hint: '查看 dzweb 日志排查（取数子进程的退出码与 stderr）。',
    retryable: true,
    reconfigurable: false,
  },
  commit_rolled_back: {
    title: '提交已回滚（合约表未改动）',
    hint: '合约表一行都没改、暂存仍在；重新预览确认后再提交。',
    retryable: true,
    reconfigurable: false,
  },
  commit_unconfirmed: {
    title: '提交结果未确认',
    hint: '不得视为成功、也不要直接重试：先核对批次状态，确认未提交后再重新预览提交。',
    retryable: false,
    reconfigurable: false,
  },
}

/** 失败分类建议：未登记 code 给保守的「看日志核对」文案（不假装知道原因） */
export function importFailureAdvice(code: string): ImportFailureAdvice {
  return FAILURE_ADVICE[code] ?? {
    title: `导入失败（${code}）`,
    hint: '查看 dzweb 日志按错误码排查。',
    retryable: true,
    reconfigurable: false,
  }
}

// ------------------------------------------------------------------
// 请求错误 → 三种失败语义（契约 rest §2.12.4 / §2.12.5）
// ------------------------------------------------------------------

/** 取错误体里的机器码（契约 §1：`{error, code?, reason?}`；没有 code 时为空串） */
function apiErrorCode(error: ApiError): string {
  const code = error.body?.code
  return typeof code === 'string' ? code : ''
}

/** 请求不可达 / 超时：写请求的结果可能未知（客户端侧没有服务端结论） */
function isUnknownOutcome(error: unknown): boolean {
  return error instanceof ApiTimeoutError || error instanceof TypeError
}

/** 创建批次的失败信息：`unknownOutcome` 表示批次可能已创建，必须先去核对列表 */
export interface CreateBatchErrorInfo {
  text: string
  hint: string
  /** 结果未知：批次可能已创建并在取数，**不要**重复创建 */
  unknownOutcome: boolean
  /** 需要先修提供商凭据 */
  providerNotConfigured: boolean
}

/** 创建批次失败文案（契约 §2.12.2 错误表） */
export function createBatchErrorInfo(error: unknown): CreateBatchErrorInfo {
  if (isUnknownOutcome(error)) {
    return {
      text: '请求超时或网络中断，无法确认批次是否已创建',
      hint: '批次可能已创建并在取数：请点「检查在途批次」核对，不要重复创建。',
      unknownOutcome: true,
      providerNotConfigured: false,
    }
  }
  if (error instanceof ApiError) {
    const code = apiErrorCode(error)
    if (error.status === 403) {
      return {
        text: '仅管理员可发起导入',
        hint: '当前账号没有发起导入的权限，请用管理员账号操作。',
        unknownOutcome: false,
        providerNotConfigured: false,
      }
    }
    if (code === 'provider_not_configured') {
      return {
        text: '数据提供商凭据未配置或不可用',
        hint: '到「数据提供商凭据」页填写终端地址与访问令牌，保存后重新取数。',
        unknownOutcome: false,
        providerNotConfigured: true,
      }
    }
    if (code === 'invalid_import_request') {
      return {
        text: '导入参数不在允许范围（品类 / 交易所 / 范围 / 模式）',
        hint: '返回上一步检查选择；若目录刚变过，请刷新页面重新读取提供商目录。',
        unknownOutcome: false,
        providerNotConfigured: false,
      }
    }
    if (code === 'provider_spawn_failed') {
      return {
        text: '取数子进程启动失败',
        hint: '批次已记为失败供追溯，合约表未改动。检查 dzdp_gm 是否随部署物安装，然后重新取数。',
        unknownOutcome: false,
        providerNotConfigured: false,
      }
    }
    if (error.status === 503) {
      return {
        text: '暂存库不可用（平台库读写出错）',
        hint: '这是服务端存储问题，不是你的参数问题；稍后重试，持续失败看 dzweb 日志。',
        unknownOutcome: false,
        providerNotConfigured: false,
      }
    }
  }
  return {
    text: '发起导入失败',
    hint: '请稍后重试；持续失败时查看 dzweb 日志。',
    unknownOutcome: false,
    providerNotConfigured: false,
  }
}

/**
 * 提交失败的语义分类（契约 §2.12.4 三种失败语义）。
 *
 * - `confirmed` = 确定失败（未写库），可按 hint 修正后重试；
 * - `unconfirmed` = 结果未确认（可能已写库），**不得声称成功、不得自动重试**；
 * - `busy` = 正在处理中，按 `poll_after_ms` 轮询详情。
 */
export type CommitErrorKind =
  | 'preview_stale'
  | 'busy'
  | 'not_found'
  | 'invalid_state'
  | 'unavailable'
  | 'admin'
  | 'not_owned'
  | 'unconfirmed'
  | 'failed'

export interface CommitErrorInfo {
  kind: CommitErrorKind
  text: string
  hint: string
  /** 需要重新拉预览（`preview_stale` 的唯一恢复路径） */
  rePreview: boolean
}

/** 提交失败文案（契约 §2.12.4 错误表逐行） */
export function commitErrorInfo(error: unknown): CommitErrorInfo {
  // 客户端超时 = 没拿到服务端结论：与 commit_unconfirmed 同语义（不得说成功、不得自动重试）
  if (isUnknownOutcome(error)) {
    return {
      kind: 'unconfirmed',
      text: '提交结果未确认',
      hint: '请求超时或网络中断，无法确认是否已写库。不要重复提交——正在刷新批次状态核对结果。',
      rePreview: false,
    }
  }
  if (error instanceof ApiError) {
    const code = apiErrorCode(error)
    // 非属主（契约 §2.12.4 的 403 `batch_not_owned`）：与「不是 admin」是两回事——属主判定
    // 先于状态机与版本校验，本次提交未执行、未写库；不得重试，也不得说成权限不足。
    if (code === 'batch_not_owned') {
      return {
        kind: 'not_owned',
        text: '该批次属于其他管理员',
        hint: '不能提交别人创建的批次（本次提交未执行、未写库）；请让创建者提交，或重新开始一次导入。',
        rePreview: false,
      }
    }
    if (error.status === 403) {
      return {
        kind: 'admin',
        text: '仅管理员可提交导入',
        hint: '当前账号没有提交权限。',
        rePreview: false,
      }
    }
    if (error.status === 404 || code === 'batch_not_found') {
      return {
        kind: 'not_found',
        text: '批次不存在',
        hint: '批次可能已被清理：请重新开始一次导入。',
        rePreview: false,
      }
    }
    if (code === 'preview_stale') {
      return {
        kind: 'preview_stale',
        text: '预览已过期：库里的合约数据在你预览之后发生了变化',
        hint: '不会自动重试提交。已为你重新拉取最新预览，请确认数字后再次提交。',
        rePreview: true,
      }
    }
    if (code === 'batch_busy') {
      return {
        kind: 'busy',
        text: '批次正在处理中',
        hint: '正在按服务端给出的间隔轮询批次状态，拿到最终结果后会显示在这里。',
        rePreview: false,
      }
    }
    if (code === 'invalid_batch_state') {
      return {
        kind: 'invalid_state',
        text: '批次当前状态不允许提交',
        hint: '批次可能已被取消或回收；请重新开始一次导入。',
        rePreview: false,
      }
    }
    if (code === 'commit_rolled_back') {
      return {
        kind: 'failed',
        text: '提交已回滚：合约表一行未改',
        hint: '暂存仍在，可重新预览后再提交。',
        rePreview: true,
      }
    }
    if (code === 'commit_unconfirmed') {
      return {
        kind: 'unconfirmed',
        text: '提交结果未确认',
        hint: '不得视为成功、也不要自动重试；正在刷新批次状态核对结果。',
        rePreview: false,
      }
    }
    if (code === 'staging_unavailable' || code === 'store_unavailable') {
      return {
        kind: 'unavailable',
        text: code === 'staging_unavailable' ? '暂存库不可用' : '行情库不可用',
        hint: '确定失败、未写库；稍后重试（按退避），持续失败看 dzweb 日志。',
        rePreview: false,
      }
    }
    // 其余 4xx：契约 §2.12.4 表里 400 `bad request`（无 code）等是**确定失败**（未写库），
    // 不得按「结果未确认」处理——那会诱导用户去核对一个根本不存在的提交。
    if (error.status >= 400 && error.status < 500) {
      return {
        kind: 'failed',
        text: '提交被拒绝（确定失败，未写库）',
        hint: '请刷新预览后重试；持续失败时查看 dzweb 日志里提交请求的错误码。',
        rePreview: false,
      }
    }
    // 其余 5xx：服务端没给出可判结论的形态按「结果未确认」处理（保守方向）
    if (error.status >= 500) {
      return {
        kind: 'unconfirmed',
        text: '提交结果未确认',
        hint: '服务端返回未知失败（可能已写库或未写库）；正在刷新批次状态核对结果。',
        rePreview: false,
      }
    }
  }
  return {
    kind: 'unconfirmed',
    text: '提交结果未确认',
    hint: '没有拿到服务端结论；正在刷新批次状态核对结果。',
    rePreview: false,
  }
}

/** 取消失败信息：`unconfirmed` 表示暂存是否清理干净未知（但合约表在任何情况下都不动） */
export interface CancelErrorInfo {
  kind: 'unconfirmed' | 'busy' | 'invalid_state' | 'not_found' | 'admin' | 'not_owned' | 'failed'
  text: string
  hint: string
}

/** 取消失败文案（契约 §2.12.5 错误表） */
export function cancelErrorInfo(error: unknown): CancelErrorInfo {
  if (isUnknownOutcome(error)) {
    return {
      kind: 'unconfirmed',
      text: '取消结果未确认',
      hint: '无法确认暂存是否清理干净；**合约表在任何情况下都未被改动**。可刷新批次状态核对。',
    }
  }
  if (error instanceof ApiError) {
    const code = apiErrorCode(error)
    // 非属主（契约 §2.12.5 的 403 `batch_not_owned`）：属主判定先于状态机，不删任何行、
    // 不 spawn 子进程；不得重试。
    if (code === 'batch_not_owned') {
      return {
        kind: 'not_owned',
        text: '该批次属于其他管理员',
        hint: '不能取消别人创建的批次（本次取消未执行；合约表在任何情况下都未被改动）。',
      }
    }
    if (error.status === 403) {
      return { kind: 'admin', text: '仅管理员可取消导入', hint: '当前账号没有取消权限。' }
    }
    if (error.status === 404 || code === 'batch_not_found') {
      return {
        kind: 'not_found',
        text: '批次不存在',
        hint: '批次可能已被清理；合约表未改动。',
      }
    }
    if (code === 'invalid_batch_state') {
      return {
        kind: 'invalid_state',
        text: '批次已提交，不能取消',
        hint: '已写入的数据不能靠取消回滚；如需修库请另开一次覆盖导入。',
      }
    }
    if (code === 'batch_busy') {
      return {
        kind: 'busy',
        text: '批次正在处理中，暂时不能取消',
        hint: '在途取数不提供中止：批次会自然进入就绪或失败，稍后再取消。',
      }
    }
    if (code === 'discard_failed') {
      return {
        kind: 'unconfirmed',
        text: '取消结果未确认',
        hint: '暂存是否清理干净未知；**合约表在任何情况下都未被改动**。可刷新批次状态核对。',
      }
    }
  }
  return {
    kind: 'failed',
    text: '取消失败',
    hint: '请稍后重试；持续失败时查看 dzweb 日志。',
  }
}

/** 轮询批次详情的失败文案（读端点；404 = 批次已被清理） */
export function pollErrorText(error: unknown): string {
  if (error instanceof ApiError && (error.status === 404 || apiErrorCode(error) === 'batch_not_found')) {
    return '批次不存在或已被清理'
  }
  if (isUnknownOutcome(error)) return '查询批次状态超时'
  return '查询批次状态失败'
}
