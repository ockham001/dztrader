/**
 * 下单板的**纯函数层**（#554；契约 rest §2.9.12、契约 td-order、契约 webui-ws §5 第 17 条）。
 *
 * 全部是无状态纯函数：平仓预填、字段校验、账户可用性、提交按钮的动作摘要、提交失败文案、
 * 合约/策略候选与交易所推断。组件只负责渲染与把用户输入拼成 `OrderTicketDraft`，所有判定都在
 * 这里——这样预填规则（净持仓正/负/0/锁仓）、非法输入（空价格、小数手数、非法策略 ID）这类
 * 只在特定数据下复现的分支都能在 jsdom 里逐条断言。
 *
 * ## 与用户 8080 验收反馈的关系（2026-12-01）
 *
 * 用户验收后收敛了表单信息密度：账户下拉**同时列出不可用账户**（禁用项 + 原因）、去掉平昨/
 * 价格小数位/持仓截面等解释性文字与只读区块，最新价/对手盘/涨跌停只留**占位**（本系统未接入
 * 行情）。因此本模块不再有「持仓截面展示」「小数位参考」「平昨提示」相关函数——被删的能力
 * 不是遗漏，是用户当场拍板去掉的（见 issue #554 的验收反馈评论）。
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
 * 前端只挡**字段自身可判定**的错误（空、格式、字节上限、策略 ID 命名规则、正整数），不复制柜台的业务校验：
 * 不做 tick / 最小变动价位 / 涨跌停校验，不做今昨可平量校验，未知合约也照样提交——
 * 这些全部由柜台裁决（被拒经 `td_order_report` 的 `Rejected` 回报呈现）。
 */
import type {
  TdDirection,
  TdOrderRow,
  TdPlaceOrderBody,
  TdPositionEffect,
  TdPositionRow,
} from '@/types/api'
import type { ProgressView } from '@/stores/progress'
import { ACCOUNT_ID_MAX_BYTES, utf8Bytes } from './byteLength'
import { processCategory } from './processNaming'
import { tdPositionEffectText } from './tdOrderView'
import { tdSessionState, type TdSessionState } from './tdAccountSession'
import { ApiTimeoutError } from '@/api/client'
import { tdAccountErrorCodeOf, tdAccountErrorStatusOf } from './tdAccountErrors'
import {
  MANUAL_STRATEGY_ID,
  resolveManualOrderStrategyId,
  strategyIdUnmatchedNotice,
  validateStrategyIdReason,
} from './strategyIdRule'

/**
 * 手工单默认策略标识（契约 td-order「来源标识」；`DZ_STRATEGY_ID_MANUAL` 的前端对照）。
 * 服务端只对「缺省」（请求体不含该键）回落同一保留值；显式空串按历史空归属行归一为
 * `/external`（#801/#786）。下单板在提交前就把空值归一为 `/manual`（#1309）。
 * 策略 ID 规则的唯一前端真相源在 `strategyIdRule`，这里重导出以保持既有导入路径。
 */
export { MANUAL_STRATEGY_ID, STRATEGY_ID_MAX_BYTES } from './strategyIdRule'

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
//
// `account_id` 的 31 字节与 `utf8Bytes` 与账户表单（#233）是同一事实，单源在
// `composables/byteLength`；其余上限只服务本端点，留在这里。

/** 合约代码上限 = `sizeof(DzInstrumentId) - 1` */
export const INSTRUMENT_ID_MAX_BYTES = 87
/**
 * 手数上限 = `DzVolume`（int32 正上限）。
 * 与后端 `parse_place_order_body` 的 `numeric_limits<DzVolume>::max()` 同源；
 * 前端提前拦住，避免一个必然 400 的请求走一趟网络。
 */
export const VOLUME_MAX = 2_147_483_647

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
 * `ready_account_ids` 是当前就绪账户集合：下拉会把未就绪账户也列出来（禁用项 + 原因，
 * 用户 8080 验收要求），但提交前仍必须拦住「选中一个不可用账户」的路径——否则用户会拿到
 * 一个服务器 409 而不是表单里的说明。账号可用性本身由 {@link orderTicketAccountAvailability}
 * 判定（同一事实只有一处）。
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
  const strategyReason = validateStrategyIdReason(strategy)
  if (strategyReason !== '') return strategyReason
  return ''
}

/**
 * 成交方向词：`买入` / `卖出`（票面示例「买入开仓 3 手」）。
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

/**
 * 草稿 → 请求体（wire 类型即 `types/api.TdPlaceOrderBody`，不另立一份结构化副本：两份定义
 * 会被 TS 的结构化类型掩盖漂移，而这份对象直接上线到 REST 端点）。
 *
 * **只在 {@link orderTicketValidationError} 返回空串后调用**：解析失败时抛异常而不是静默
 * 塞 0（把非法价格当 0 报给柜台等于凭空造一笔废单）。
 *
 * 策略 ID 规范化（契约 rest §2.9.12「大小写匹配与规范化」；ADR 0100）：空串 / 纯空白归一为
 * `/manual`；非保留合法值按 ASCII 小写唯一命中 `registered_strategy_ids` 时提交注册表规范 ID，
 * 未命中或非法值 `trim()` 后原样。省略第二个参数时未命中一律原样（向后兼容既有调用）。
 */
export function toPlaceOrderBody(
  draft: OrderTicketDraft,
  registered_strategy_ids: readonly string[] = [],
): TdPlaceOrderBody {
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
    strategy_id: resolveManualOrderStrategyId(strategy, registered_strategy_ids),
  }
}

/**
 * 下单板策略 ID 即时提示（契约 rest §4 / 契约 webui-ws §5 第 27 条）：
 * 合法但未匹配已注册策略时返回精确文本 `未匹配到已注册策略，将按原样归属`；
 * `/manual`、空值、已匹配（含大小写变体命中）与非法值返回空串（非法值由校验行提示）。
 */
export function orderTicketStrategyNotice(
  draft_or_raw: Pick<OrderTicketDraft, 'strategy_id'> | string,
  registered_strategy_ids: readonly string[] = [],
): string {
  const raw = typeof draft_or_raw === 'string' ? draft_or_raw : draft_or_raw.strategy_id
  return strategyIdUnmatchedNotice(raw.trim(), registered_strategy_ids)
}

// ===== 账户下拉（就绪账户可选；未就绪账户一并列出并标原因，禁用不可选）=====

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

// ===== 候选来源（合约 / 交易所 / 运行中策略）=====

/** 合约候选（#554 AC：持仓与委托中出现过的合约，去重后按名字升序给出） */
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

/**
 * 合约所属交易所（展示用，与 K 线终端「合约 + 交易所」并排的信息位一致）。
 *
 * 本系统不提供行情，交易所只能从该合约**已有的行**推断（持仓行优先、委托行兜底）；
 * 手输一个从未出现过的合约时返回 null，界面显示占位「—」，不猜（猜错会让用户按错误的
 * 交易所语义理解平今/平昨）。开平语义最终仍由柜台裁决，不依赖这个展示值。
 */
export function orderTicketExchangeFor(
  instrumentId: string,
  positions: readonly TdPositionRow[],
  orders: readonly TdOrderRow[],
): string | null {
  const instrument = instrumentId.trim()
  if (instrument === '') return null
  for (const row of positions) {
    if (row.instrument_id === instrument && row.exchange_id !== '') return row.exchange_id
  }
  for (const row of orders) {
    if (row.instrument_id === instrument && row.exchange_id !== '') return row.exchange_id
  }
  return null
}

/** 进程状态帧里本模块关心的两个字段（结构类型，避免纯函数层依赖 process store 的类型图） */
export interface TicketProcessStatusLike {
  name: string
  state: string
}

/**
 * 运行中策略候选（#554 AC：策略标识输入框提供运行中策略作为候选）。
 *
 * 来源是进程状态镜像与 process_config 镜像：策略条目以 process_config 的
 * `category == "strategy"` 为唯一判据（契约 process ProcessConfig，#1005；策略 ID = 进程条目
 * name），不按进程名前缀判定（`stg.<name>` 只是内部通道身份），因此进程名就是可填进策略
 * 标识的名字。
 * 只取 `Running`：未运行/崩溃的进程名填进去只会让一笔真实委托「归属」给一个不存在的策略。
 */
export function orderTicketStrategyCandidates(
  statuses: Readonly<Record<string, TicketProcessStatusLike>>,
  configs: Readonly<Record<string, unknown>>,
): string[] {
  const names: string[] = []
  for (const status of Object.values(statuses)) {
    if (status.state !== 'Running') continue
    if (processCategory(status.name, configs[status.name]) !== 'strategy') continue
    names.push(status.name)
  }
  return names.sort()
}

// ===== 提交与回报文案（契约 webui-ws §5 第 17 条）=====

/**
 * 等待回报的兜底超时（契约 webui-ws §5 第 1 条建议值 5s）。
 *
 * 超时只退出**等待态**并提示未确认，不清空表单、不重发请求、不把这一单说成失败——
 * 请求已经写入事件通道，柜台结果可能只是晚到（契约 webui-ws §5 第 17 条）。
 */
export const ORDER_TICKET_REPORT_TIMEOUT_MS = 5_000

/** 回报超时的提示（走 toast：面板不再有常驻状态行，见 issue #554 验收反馈） */
export const ORDER_TICKET_REPORT_TIMEOUT_TEXT = '委托回报未到，稍后在委托列表确认'

/**
 * 拒单回报的用户可读文案；**非拒单返回空串**（不打扰：等待态自行退出，委托列表是权威）。
 *
 * 文案按契约 rest §2.9.12「前端无法区分柜台拒单与网关本地拒单」：只说「委托被拒：<remark
 * 原因>」，不标注拒单来源，也不得只盯消息中心（本地拒单不进消息中心）。
 */
export function orderTicketRejectedText(row: TdOrderRow): string {
  if (row.status !== 'Rejected') return ''
  const reason = row.remark.trim()
  return `委托被拒：${reason === '' ? '柜台未给出原因' : reason}`
}

/**
 * 提交失败的**可读原因**（#554 AC：权限 / 账户离线 / 网关未运行 / 通道不可用时给可读原因）。
 *
 * 分支只认契约 rest §1 登记的 `code`（禁止解析 `error` 文本）与 HTTP 状态码：
 * - `admin_required`（403）/ `account_not_found`（404）/ `gateway_not_running`（409）/
 *   `account_offline`（409）/ `invalid_strategy_id`（400）是预检拒绝；
 * - `password_change_required`（403）是强制改密门禁（契约 rest §1），与权限无关——不单列
 *   就会落进「需要管理员权限」这条错误结论；
 * - 400 是请求无法解释（本应在表单里被拦住，走到这里说明前后端校验漂移）；
 * - 503 是基础设施不可用（装配 / 注册表 / 写通道 / 委托编号计数器，均不带 `code`）。
 */
export function orderTicketPlaceErrorText(error: unknown): string {
  // 提取器复用 `tdAccountErrors` 的既有实现（运行时不可信的任意 Error → code / status），
  // 不在本模块重写一份 `error.body?.code` 的形状假设。
  const code = tdAccountErrorCodeOf(error)
  const status = tdAccountErrorStatusOf(error)
  if (code === 'admin_required') return '需要管理员权限才能下单'
  // 强制改密门禁（契约 rest §1）：被重置口令的账户在改密前所有接口 403，与权限无关
  if (code === 'password_change_required') return '需要先完成强制修改密码'
  if (code === 'account_not_found') return '交易账户不存在（可能已被删除）'
  if (code === 'gateway_not_running') return '交易网关未运行'
  if (code === 'account_offline') return '交易账户未就绪（未登录或离线）'
  // 策略 ID 非法（400 `invalid_strategy_id`，契约 rest §2.9.12 / §4、webui-ws §5 第 27 条）：
  // 预检拒绝，按 code 单列，必须先于通用 `status === 400` 分支。
  if (code === 'invalid_strategy_id') return '策略ID 非法，请检查后重新提交'
  // **超时单独一档**（#572）：与撤单同一理由——请求已发出，服务端可能已经受理这笔单。
  // 说成「提交失败」会让操作者再下一笔，变成两笔真实委托。
  if (error instanceof ApiTimeoutError) {
    return '下单请求未返回结果，账上状态不确定，请到委托列表确认后再决定'
  }
  if (status === undefined) return '提交失败：无法连接服务'
  switch (status) {
    case 400: return '请求参数不合法（已阻止，请检查表单）'
    case 401: return '登录状态已失效，请重新登录'
    case 403: return '需要管理员权限才能下单'
    case 404: return '交易账户不存在（可能已被删除）'
    case 409: return '交易账户当前不可下单'
    case 503: return '交易通道不可用（服务未能写入事件通道）'
    default: return `提交失败（HTTP ${status}）`
  }
}
