/**
 * 下单板的**纯函数层**（#554；契约 rest §2.9.12、契约 td-order、契约 webui-ws §5 第 17 条）。
 *
 * 全部是无状态纯函数：平仓预填、字段校验、账户可用性、提交按钮的动作摘要、上期所/能源中心
 * 的「平仓等同平昨」提示、提交失败文案、候选来源与价格小数位。组件只负责渲染与把用户输入
 * 拼成 `OrderTicketDraft`，所有判定都在这里——这样预填规则（净持仓正/负/0/锁仓）、非法输入
 * （空价格、小数手数、超长策略标识）这类只在特定数据下复现的分支都能在 jsdom 里逐条断言。
 *
 * ## 为什么草稿里价格/手数是 string
 *
 * 输入框里能打出来的就是字符串：`'1.'`、`'  '`、`'01'`。把解析提前到 `v-model.number`
 * 会让「用户正在输入的中间态」与「合法值」不可区分（`1.` 变成 1、`abc` 变成空串），
 * 校验就无从解释用户到底错在哪。所以草稿保持原样，**提交前**才由
 * {@link toPlaceOrderBody} 一次性解析成契约要求的 number。
 *
 * ## 与后端校验的分工（契约 rest §2.9.12「约束」）
 *
 * 前端只挡**字段自身可判定**的错误（空、格式、字节上限、正整数），不复制柜台的业务校验：
 * 不做 tick / 最小变动价位 / 涨跌停校验，不做今昨可平量校验，未知合约也照样提交——
 * 这些全部由柜台裁决（被拒经 `td_order_report` 的 `Rejected` 回报呈现）。
 */
import { ApiError } from '@/api/client'
import type { TdDirection, TdOrderRow, TdPositionEffect, TdPositionRow } from '@/types/api'
import type { ProgressView } from '@/stores/progress'
import { processCategory } from './processNaming'
import { tdOrderStatusText, tdPositionEffectText } from './tdOrderView'
import { tdSessionState, type TdSessionState } from './tdAccountSession'

/**
 * 手工单默认策略标识（契约 td-order「来源标识」；`DZ_STRATEGY_ID_MANUAL` 的前端对照）。
 * 服务端对「缺失 / 空串」回落同一保留值，前端显式填它只是为了让用户在提交前看得见归属。
 */
export const MANUAL_STRATEGY_ID = '/manual'

/** 出账方向：只有 Long / Short 能报单（契约 rest §2.9.12 请求体；`Net`/`Unknown` 不是出账方向） */
export type TicketDirection = Extract<TdDirection, 'Long' | 'Short'>

/** 开平标志：只接受四个真实开平（契约 rest §2.9.12 明确**不接受** `Auto` / `Unknown`） */
export type TicketPositionEffect =
  Extract<TdPositionEffect, 'Open' | 'Close' | 'CloseToday' | 'CloseYesterday'>

/** 表单草稿（字段全部为字符串，理由见文件头） */
export interface OrderTicketDraft {
  account_id: string
  instrument_id: string
  direction: TicketDirection
  position_effect: TicketPositionEffect
  price: string
  volume: string
  strategy_id: string
}

/** 空表（空白下单板 / 净持仓为 0 的退化态共用；方向买、开平开仓） */
export function emptyOrderTicketDraft(): OrderTicketDraft {
  return {
    account_id: '',
    instrument_id: '',
    direction: 'Long',
    position_effect: 'Open',
    price: '',
    volume: '',
    strategy_id: MANUAL_STRATEGY_ID,
  }
}

/** 平仓预填的输入：持仓面板一行 = 一个 (账户, 合约) 分组，净仓已由 `groupPositionRows` 轧差 */
export interface PositionPrefillInput {
  account_id: string
  instrument_id: string
  /** 账户净仓（多 − 空；正为多、负为空、零为平/锁仓） */
  net_volume: number
}

/**
 * 双击持仓行的**平仓预填**（#554 AC；#549 spec「双击持仓行是快速平仓的便捷路径」）。
 *
 * 规则（四条，票面逐字）：
 * 1. 方向 = 净持仓**反向**（多仓 → 卖、空仓 → 买）；
 * 2. 手数 = 净持仓**绝对值**；
 * 3. 开平 = **平仓**，价格**留空**（系统不提供行情，绝不替用户猜价）；
 * 4. 净持仓为 **0**（含多空锁仓轧差为零）→ 退化为新建单：方向买、手数 1、开平开仓。
 *
 * **只填表、不提交**：预填只是把值放进表单，提交仍是用户点按钮的独立动作（票面明确）。
 *
 * 净仓为 0 的锁仓情形按其字面退化：锁仓时既有多仓又有空仓，「平仓」单本身无法表达要平哪一边，
 * 猜测任一边都会凭空产生敞口——退化成一笔开仓单，把决定权交回用户。
 */
export function closePrefillFromPosition(input: PositionPrefillInput): OrderTicketDraft {
  const base = emptyOrderTicketDraft()
  const draft: OrderTicketDraft = {
    ...base,
    account_id: input.account_id,
    instrument_id: input.instrument_id,
  }
  if (!Number.isFinite(input.net_volume) || input.net_volume === 0) {
    // 退化：方向买、手数 1、开平开仓（价格仍留空）
    return { ...draft, direction: 'Long', position_effect: 'Open', volume: '1' }
  }
  if (input.net_volume > 0) {
    return {
      ...draft,
      direction: 'Short',
      position_effect: 'Close',
      volume: String(input.net_volume),
    }
  }
  return {
    ...draft,
    direction: 'Long',
    position_effect: 'Close',
    volume: String(-input.net_volume),
  }
}

// ===== 字节上限（契约 rest §2.9.12 请求体：超长一律 400，不静默截断）=====

/** 账户 ID 上限 = `sizeof(DzAccountId) - 1` */
export const ACCOUNT_ID_MAX_BYTES = 31
/** 合约代码上限 = `sizeof(DzInstrumentId) - 1` */
export const INSTRUMENT_ID_MAX_BYTES = 87
/** 策略标识上限 = `sizeof(DzStrategyId) - 1` */
export const STRATEGY_ID_MAX_BYTES = 63
/**
 * 手数上限 = `DzVolume`（int32 正上限）。
 * 与后端 `parse_place_order_body` 的 `numeric_limits<DzVolume>::max()` 同源；
 * 前端提前拦住，避免一个必然 400 的请求走一趟网络。
 */
export const VOLUME_MAX = 2_147_483_647

/** UTF-8 字节数：上限是**字节**不是字符（中文策略名 3 字节/字） */
export function utf8Bytes(text: string): number {
  return new TextEncoder().encode(text).length
}

/** 解析委托价格：只接受十进制正数（接收 `' 3512.5 '`，拒绝 `'1e3'` / `'.5'` / `'1.'` / `'-1'`） */
export function parseTicketPrice(raw: string): number | null {
  const text = raw.trim()
  if (!/^\d+(?:\.\d+)?$/.test(text)) return null
  const value = Number(text)
  if (!Number.isFinite(value) || value <= 0) return null
  return value
}

/** 解析手数：正整数（接收 `'01'`，拒绝 `'1.5'` / `'-1'` / `'0'` / `'1e3'`） */
export function parseTicketVolume(raw: string): number | null {
  const text = raw.trim()
  if (!/^\d+$/.test(text)) return null
  const value = Number(text)
  if (!Number.isSafeInteger(value) || value <= 0 || value > VOLUME_MAX) return null
  return value
}

/**
 * 表单校验：返回**第一条**不合法原因（空串 = 可提交）。
 *
 * `ready_account_ids` 是当前就绪账户集合：账户下拉只列就绪账户（#554 AC），预填进来的账户
 * 可能已经离线/被停用，必须在提交前再问一次——否则用户会拿到一个服务器 409 而不是表单里
 * 的说明。账号可用性本身由 {@link orderTicketAccountAvailability} 判定（同一事实只有一处）。
 */
export function orderTicketValidationError(
  draft: OrderTicketDraft,
  ready_account_ids: readonly string[],
): string {
  const accountId = draft.account_id.trim()
  if (accountId === '') return '请选择交易账户'
  if (!ready_account_ids.includes(accountId)) return '所选交易账户当前不可下单，请重新选择'
  if (utf8Bytes(accountId) > ACCOUNT_ID_MAX_BYTES) {
    return `账户 ID 不能超过 ${ACCOUNT_ID_MAX_BYTES} 字节`
  }

  const instrument = draft.instrument_id.trim()
  if (instrument === '') return '请填写合约代码'
  if (utf8Bytes(instrument) > INSTRUMENT_ID_MAX_BYTES) {
    return `合约代码不能超过 ${INSTRUMENT_ID_MAX_BYTES} 字节（当前 ${utf8Bytes(instrument)}）`
  }

  const priceText = draft.price.trim()
  if (priceText === '') return '请填写委托价格'
  if (parseTicketPrice(priceText) === null) return '委托价格格式不正确：请输入大于 0 的十进制数字'

  const volumeText = draft.volume.trim()
  if (volumeText === '') return '请填写手数'
  if (!/^\d+$/.test(volumeText)) return '手数必须是正整数'
  if (parseTicketVolume(volumeText) === null) {
    return Number(volumeText) === 0 ? '手数必须是正整数' : `手数不能超过 ${VOLUME_MAX}`
  }

  const strategy = draft.strategy_id.trim()
  if (utf8Bytes(strategy) > STRATEGY_ID_MAX_BYTES) {
    return `策略标识不能超过 ${STRATEGY_ID_MAX_BYTES} 字节（当前 ${utf8Bytes(strategy)}）`
  }
  return ''
}

/**
 * 下单动作里的方向词：`买入` / `卖出`（票面示例「买入开仓 3 手」）。
 *
 * 刻意**不**复用 `tdOrderView.tdDirectionText`（那里返回表格列标签「买 / 卖」）：列标签与
 * 动作短语是两个语义，合并会让委托表的「买」列某天变成「买入」。开平词直接复用
 * `tdPositionEffectText`——它产出的是「开仓 / 平仓 / 平今 / 平昨」，两种语境下都成立。
 */
export function orderTicketDirectionText(direction: TicketDirection): string {
  return direction === 'Long' ? '买入' : '卖出'
}

/**
 * 提交按钮文案 = 这一单的**动作摘要**（#554 拍板：无二次确认弹窗，按钮文案承担核对）。
 *
 * 例：`买入开仓 3 手`。手数还没填/不合法时退化成 `买入开仓（手数待填）`——按钮同时是
 * disabled 的，读者能从文案看出缺的是哪一项，而不是面对一个没有解释的灰按钮。
 */
export function orderTicketActionSummary(draft: OrderTicketDraft): string {
  const action = `${orderTicketDirectionText(draft.direction)}${tdPositionEffectText(draft.position_effect)}`
  const volume = parseTicketVolume(draft.volume)
  return volume === null ? `${action}（手数待填）` : `${action} ${volume} 手`
}

/** 提交请求体（契约 rest §2.9.12）：字段去首尾空白；策略标识空串回落 `/manual` */
export interface PlaceOrderBody {
  account_id: string
  instrument_id: string
  direction: TicketDirection
  position_effect: TicketPositionEffect
  price: number
  volume: number
  strategy_id: string
}

/**
 * 草稿 → 请求体。**只在 {@link orderTicketValidationError} 返回空串后调用**：解析失败时
 * 抛异常而不是静默塞 0（把非法价格当 0 报给柜台等于凭空造一笔废单）。
 */
export function toPlaceOrderBody(draft: OrderTicketDraft): PlaceOrderBody {
  const price = parseTicketPrice(draft.price)
  const volume = parseTicketVolume(draft.volume)
  if (price === null) throw new Error('invalid order ticket price')
  if (volume === null) throw new Error('invalid order ticket volume')
  const strategy = draft.strategy_id.trim()
  return {
    account_id: draft.account_id.trim(),
    instrument_id: draft.instrument_id.trim(),
    direction: draft.direction,
    position_effect: draft.position_effect,
    price,
    volume,
    strategy_id: strategy === '' ? MANUAL_STRATEGY_ID : strategy,
  }
}

// ===== 账户下拉（#554 AC：只列 Ready 账户；不可用账户给出原因）=====

/**
 * 账户可用性判定的输入：结构类型而非 `TdAccountRow`，避免纯函数层被 store 的类型图绑住
 * （与 `tdAccountSession.TdAccountStatusRow` 同一手法）。
 */
export interface TicketAccountRowLike {
  account_id: string
  gatewayRunning: boolean
  enabled: boolean
  isFailed: boolean
  progress: ProgressView | null
  status: { state?: string } | null
}

/** 账户可用性：`usable` = 可下单；不可用时 `reason` 是一句可直接展示的原因 */
export interface TicketAccountAvailability {
  usable: boolean
  reason: string
}

/**
 * 账户能否下单 + 原因（#554 AC）。
 *
 * 判定顺序即**根因顺序**（先因后果，读者按第一条就能行动）：
 * 1. 网关进程没跑 → 先启动网关进程（进程没跑不可能有可用会话）；
 * 2. 账户被停用 → 先去账户配置启用它；
 * 3. 会话未就绪 → 用 `tdSessionState` 的唯一实现（进度优先、状态帧兜底，契约 progress /
 *    td-status），区分未登录 / 登录中 / 登录失败。
 *
 * 不复用 `tdAccountStatusView`：那个函数产出的是**状态徽章的渲染数据**（文案是
 * 「已登录 / 未登录 / 未启动」，且 `failed` 与 `idleText` 的语义绑在 StatusIndicator 上），
 * 下单板要的是「能不能下单 + 为什么不能」的判定。两者共享的是底层 `tdSessionState`，不是文案。
 */
export function orderTicketAccountAvailability(
  row: TicketAccountRowLike,
): TicketAccountAvailability {
  if (!row.gatewayRunning) return { usable: false, reason: '交易网关未运行' }
  if (!row.enabled) return { usable: false, reason: '账户已停用' }
  const state: TdSessionState = tdSessionState(row)
  if (state === 'ready') return { usable: true, reason: '' }
  if (state === 'forming') {
    return { usable: false, reason: row.isFailed ? '登录失败' : '登录中' }
  }
  return { usable: false, reason: '未登录' }
}

// ===== 持仓截面（打开时/点刷新时拉一次，不订阅推送）=====

/** 单方向持仓明细（展示用；口径同 `tdPositionView.TdPositionSide`） */
export interface TicketPositionSide {
  volume: number
  today_volume: number
  yd_volume: number
  frozen_volume: number
  price: number
  price_decimals: number
}

/** 选定 (账户, 合约) 的持仓截面（快照的展示形态） */
export interface TicketPositionView {
  exchange_id: string
  /** 多空今仓合计：大于 0 时「平仓」在上期所/能源中心会被柜台当成平昨而拒（见下方提示） */
  today_volume: number
  long: TicketPositionSide | null
  short: TicketPositionSide | null
  /** 价格小数位参考（取自该合约的持仓行；无持仓时由委托行兜底，见 `orderTicketPriceDecimals`） */
  price_decimals: number
}

function toTicketSide(row: TdPositionRow): TicketPositionSide {
  return {
    volume: row.volume,
    today_volume: row.today_volume,
    yd_volume: row.yd_volume,
    frozen_volume: row.frozen_volume,
    price: row.price,
    price_decimals: row.price_decimals,
  }
}

/** 同方向出现多行时取 `seq` 较大者（与持仓合并规则一致：`seq` 大者胜） */
function newerRow(current: TdPositionRow | undefined, candidate: TdPositionRow): TdPositionRow {
  if (current === undefined || candidate.seq > current.seq) return candidate
  return current
}

/**
 * 从持仓快照里取选定 (账户, 合约) 的截面；快照内没有该组合 → null（=「该账户此合约无持仓」，
 * 不是「数据不可用」——后者是快照本身没拉到，由调用方的降级文案表达）。
 */
export function orderTicketPositionView(
  rows: readonly TdPositionRow[],
  accountId: string,
  instrumentId: string,
): TicketPositionView | null {
  let long: TdPositionRow | undefined
  let short: TdPositionRow | undefined
  let first: TdPositionRow | undefined
  for (const row of rows) {
    if (row.account_id !== accountId || row.instrument_id !== instrumentId) continue
    if (first === undefined) first = row
    if (row.direction === 'Long') long = newerRow(long, row)
    else if (row.direction === 'Short') short = newerRow(short, row)
  }
  if (first === undefined) return null
  // 今仓合计只统计多/空明细；`Net`/`Unknown` 方向行不计入（契约 rest §2.9.3：
  // 未知值不得映射到其他取值，猜成任一边都会凭空造出今天的可平量）
  const todayVolume = (long?.today_volume ?? 0) + (short?.today_volume ?? 0)
  return {
    exchange_id: first.exchange_id,
    today_volume: todayVolume,
    long: long === undefined ? null : toTicketSide(long),
    short: short === undefined ? null : toTicketSide(short),
    price_decimals: (long ?? short ?? first).price_decimals,
  }
}

/**
 * 「平仓等同平昨」适用的交易所（上期所 SHFE / 能源中心 INE）。
 * 依据：这两个交易所区分平今/平昨，而 CTP 的「平仓」标志在它们那里等价于平昨；
 * 今仓必须先平今。其余交易所（如郑商所/大商所）的「平仓」在 CTP 语义下即可平今。
 */
export const CLOSE_EQUALS_CLOSE_YESTERDAY_EXCHANGES: readonly string[] = ['SHFE', 'INE']

/** 开平旁的那句说明（#554 AC 逐字；**只说明，不自动改写用户选择**） */
export const CLOSE_EQUALS_CLOSE_YESTERDAY_HINT = '该交易所的平仓等同平昨，今仓需改为平今'

/**
 * 是否显示「平仓等同平昨」说明：该合约属上期所/能源中心 **且** 快照里今仓 > 0。
 *
 * 只说明不改写（#554 票面硬约束）：CTP 的平今/平昨语义因交易所而异，自动改写会让用户
 * 以为系统替他做了决定；被拒时柜台原因会经 `td_order_report.remark` 呈现。
 */
export function shouldWarnCloseEqualsCloseYesterday(view: TicketPositionView | null): boolean {
  if (view === null) return false
  if (view.today_volume <= 0) return false
  return CLOSE_EQUALS_CLOSE_YESTERDAY_EXCHANGES.includes(view.exchange_id)
}

/**
 * 价格小数位参考（#554 AC「价格旁显示该合约价格小数位作参考」）。
 *
 * 本系统不提供行情，唯一能拿到的精度来源就是该合约**已有的行**：持仓行优先（当前仓的
 * 均价精度），委托行兜底（当天报过的单）。两者都没有 → null（不猜、不硬编码交易所精度）。
 */
export function orderTicketPriceDecimals(
  instrumentId: string,
  positions: readonly TdPositionRow[],
  orders: readonly TdOrderRow[],
): number | null {
  for (const row of positions) {
    if (row.instrument_id === instrumentId) return row.price_decimals
  }
  for (const row of orders) {
    if (row.instrument_id === instrumentId) return row.price_decimals
  }
  return null
}

/** 合约候选（#554 AC：持仓与委托中出现过的合约；契约 webui-ws §5 第 12 条的口径来源） */
export function orderTicketInstrumentCandidates(
  positions: readonly TdPositionRow[],
  orders: readonly TdOrderRow[],
): string[] {
  const seen = new Set<string>()
  for (const row of positions) {
    if (row.instrument_id !== '') seen.add(row.instrument_id)
  }
  for (const row of orders) {
    if (row.instrument_id !== '') seen.add(row.instrument_id)
  }
  return [...seen].sort()
}

/** 进程状态帧里本模块关心的两个字段（结构类型，避免纯函数层依赖 process store 的类型图） */
export interface TicketProcessStatusLike {
  name: string
  state: string
}

/**
 * 运行中策略候选（#554 AC：策略标识输入框提供运行中策略作为候选）。
 *
 * 来源是进程状态镜像：策略进程启动时以**裸策略名**注册（`processNaming` 的 `stg_*` 类别，
 * 与 `dz_strategy_id` = 策略 exe stem 同源），因此进程名就是可填进策略标识的名字。
 * 只取 `Running`：未运行/崩溃的进程名填进去只会让一笔真实委托「归属」给一个不存在的策略。
 */
export function orderTicketStrategyCandidates(
  statuses: Readonly<Record<string, TicketProcessStatusLike>>,
): string[] {
  const names: string[] = []
  for (const status of Object.values(statuses)) {
    if (status.state !== 'Running') continue
    if (processCategory(status.name) !== 'strategy') continue
    names.push(status.name)
  }
  return names.sort()
}

// ===== 提交与回报文案（契约 webui-ws §5 第 17 条）=====

/** 回报未到时的兜底提示（票面：超时**不得**判定下单失败，请求已写入事件通道） */
export const ORDER_TICKET_REPORT_TIMEOUT_TEXT = '委托回报未到，稍后在委托列表确认'

/**
 * 等待回报的兜底超时（契约 webui-ws §5 第 1 条建议值 5s）。
 *
 * 超时只退出**等待态**并提示未确认，不清空表单、不重发请求、不把这一单说成失败——
 * 请求已经写入事件通道，柜台结果可能只是晚到（契约 webui-ws §5 第 17 条）。
 */
export const ORDER_TICKET_REPORT_TIMEOUT_MS = 5_000

/** 下单请求已发出、等待柜台回报时的说明（user story 35：请求成功要有即时反馈） */
export function orderTicketSubmittedText(orderId: number): string {
  return `已提交，委托编号 ${orderId}（等待回报…）`
}

/**
 * 收到该 `order_id` 的回报后的说明。
 *
 * 拒单文案按契约 rest §2.9.12「前端无法区分柜台拒单与网关本地拒单」：只说「委托被拒：
 * <remark 原因>」，不标注拒单来源，也不得只盯消息中心（本地拒单不进消息中心）。
 */
export function orderTicketReportText(row: TdOrderRow): string {
  if (row.status === 'Rejected') {
    const reason = row.remark.trim()
    return `委托被拒：${reason === '' ? '柜台未给出原因' : reason}`
  }
  return `已收到回报：${tdOrderStatusText(row.status)}（委托编号 ${row.order_id}）`
}

/**
 * 提交失败的**可读原因**（#554 AC：权限 / 账户离线 / 网关未运行 / 通道不可用时给可读原因）。
 *
 * 分支只认契约 rest §1 登记的 `code`（禁止解析 `error` 文本）与 HTTP 状态码：
 * - `admin_required`（403）/ `account_not_found`（404）/ `gateway_not_running`（409）/
 *   `account_offline`（409）是预检拒绝；
 * - 400 是请求无法解释（本应在表单里被拦住，走到这里说明前后端校验漂移）；
 * - 503 是基础设施不可用（装配 / 注册表 / 写通道 / 委托编号计数器，均不带 `code`）。
 */
export function orderTicketPlaceErrorText(error: unknown): string {
  if (error instanceof ApiError) {
    const code = typeof error.body?.code === 'string' ? error.body.code : ''
    if (code === 'admin_required') return '需要管理员权限才能下单'
    if (code === 'account_not_found') return '交易账户不存在（可能已被删除）'
    if (code === 'gateway_not_running') return '交易网关未运行'
    if (code === 'account_offline') return '交易账户未就绪（未登录或离线）'
    switch (error.status) {
      case 400: return '请求参数不合法（已阻止，请检查表单）'
      case 401: return '登录状态已失效，请重新登录'
      case 403: return '需要管理员权限才能下单'
      case 404: return '交易账户不存在（可能已被删除）'
      case 409: return '交易账户当前不可下单'
      case 503: return '交易通道不可用（服务未能写入事件通道）'
      default: return `提交失败（HTTP ${error.status}）`
    }
  }
  return '提交失败：无法连接服务'
}

/**
 * 持仓截面时间戳（#554 AC「标注截至 HH:MM:SS」）。
 *
 * 这是**拉取完成的那一刻**，不是交易库的数据日期——票面要求读者知道这份截面有多新。
 * 用本地时钟（用户看到的 HH:MM:SS 与自己的表一致）；不做时区转换，与 `formatTdTime` 同口径。
 */
export function orderTicketSnapshotLabel(at: Date): string {
  const pad = (value: number): string => String(value).padStart(2, '0')
  return `截至 ${pad(at.getHours())}:${pad(at.getMinutes())}:${pad(at.getSeconds())}`
}
