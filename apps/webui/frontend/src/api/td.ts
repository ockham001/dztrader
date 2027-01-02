/**
 * 交易数据 REST 端点（契约 rest §2.9）。
 *
 * ## 响应类型（#750 已收敛进 schema）
 *
 * `GET /api/td/history/days` / `GET /api/td/history/accounts` 与
 * `POST /api/td/trading_accounts/refresh_all` 的响应形状登记在
 * `schema/domain-payloads.schema.json`（`$defs`）并由 `npm run gen:types` 生成到
 * `types/generated.ts`；本文件不再手写响应类型，对外经 `@/types/api` 的
 * {@link TdHistoryDaysResponse} / {@link TdHistoryAccountsResponse} /
 * {@link TdRefreshAllResponse} 引用。
 *
 * 本文件仍手写且**不进** schema 的三类（按本仓约定）：请求/查询参数
 * （`TdOrdersQuery` / `TdTradingAccountsQuery` / `TdSettlementStatementQuery`）与
 * `text/plain` 解析后的本地三态判别联合（`TdSettlementStatement`）。
 */
import { api, ApiError, requestText } from './client'
import type { TdListQuery, TdListSortedQuery } from '@/composables/tdListStore'
import type {
  TdAccountsResponse,
  TdAddAccountBody,
  TdBatchCancelBody,
  TdBatchCancelResponse,
  TdCancelOrderBody,
  TdChangeAccountPasswordBody,
  TdChangeAccountPasswordResponse,
  TdBankBalanceBody,
  TdBankBalanceResponse,
  TdHistoryAccountsResponse,
  TdHistoryDaysResponse,
  TdOrdersResponse,
  TdPlaceOrderBody,
  TdPlaceOrderResponse,
  TdPositionsResponse,
  TdRefreshAllResponse,
  TdRiskStatsResponse,
  TdStatsResponse,
  TdTradesResponse,
  TdTradingAccountsResponse,
  TdTransferBody,
  TdTransferResponse,
  TdTransfersResponse,
  TdUpdateAccountBody,
  TdWriteOkResponse,
} from '@/types/api'

/**
 * 交易数据列表查询参数（契约 rest §2.9.2）：委托与成交**同形**，类型单源在
 * `composables/tdListStore`（列表 store 工厂的 TdListQuery），此处只转出便于调用方引用。
 *
 * - `limit`：默认 200，允许 1–1000；越界或非整数由服务端回 400，前端不做静默钳制。
 * - `cursor`：上一页的 `next_cursor`；与查询作用域（端点 + accounts + 交易日）绑定，
 *   作用域变化必须从首页开始（本 store 丢弃游标重拉，契约 webui-ws §5 第 9 条）。
 * - `date`：交易日 YYYYMMDD（#737，契约 rest §2.9.2）；缺省 = 服务端当前交易日。
 *   缺省时**不出现该键**（实时路径请求形状不变）。
 * - `accounts`：逗号分隔账户过滤；缺省 / 空串 = 全部在线账户（指定 `date` 时 = 该日全部账户）。
 */
export type TdOrdersQuery = TdSortedListQuery

/**
 * 列表查询参数 + 可选行排序（#1370 游标分页表；契约 rest §2.9.2「行排序」）：
 * 仅 `GET /api/td/orders` / `GET /api/td/trades` / `GET /api/td/transfers` 支持；持仓 / 资金端点
 * 忽略本参数（不分页、不在服务端排序范围）。
 *
 * - `sort`：服务端白名单列名（列 key → 白名单字段映射在三个 tab 的 `SORT_FIELDS` 与仪表盘委托的 `ORDER_SORT_FIELDS`（`DashboardView.vue`）；缺省 / 空串 =
 *   默认行序（请求不出现该键，既有请求形状与分页坐标不变）；未知列由服务端回 400；
 * - `dir`：`asc` / `desc`；仅在给出 `sort` 时编码（无 `sort` 时即使给了也不写该键）。
 * 类型本体单源在 `composables/tdListStore` 的 `TdListSortedQuery`（#1371 起 `setSortQuery` 也用它）。
 */
export type TdSortedListQuery = TdListSortedQuery

/**
 * 交易日选择器 / 历史账户列表的响应类型（#737，契约 rest §2.9.16）已收敛进 schema（#750）：
 * 形状见 `types/api.ts` 的 {@link TdHistoryDaysResponse} / {@link TdHistoryAccountsResponse}
 * （由 `schema/domain-payloads.schema.json` + `gen:types` 生成），本文件不再手写。
 *
 * 兼容再导出 {@link TdHistoryAccountEntry}：`@/api/td` 是该名字的**历史 import 点**（委托/成交/
 * 持仓/资金/结算 tab 与交易数据页均按 `import type { TdHistoryAccountEntry } from '@/api/td'`
 * 引入），那些文件不在本票写作用域内。定义已在 `types/api.ts`（生成物），本文件不再手写。
 * 收敛方向：后续票把那些 import 改为 `@/types/api` 后，删除本行。
 */
export type { TdHistoryAccountEntry } from '@/types/api'

/**
 * 资金端点查询参数（契约 rest §2.9.2）：端点**不分页**（`next_cursor` 恒 null，
 * `limit`/`cursor` 被忽略），因此只承载账户过滤与可选交易日。
 *
 * - `accounts`：缺省 / 空串 = 全部账户（指定 `date` 时 = 该日全部账户）；
 * - `date`：交易日 YYYYMMDD（#738，契约 rest §2.9.2/§2.9.4）：缺省 = 各账户锚点日（实时口径），
 *   给定时按该日直查交易库（历史口径，不与在线集合求交，可查已删除账户）。
 *   缺省时**不出现该键**（实时路径请求形状不变）。
 */
export interface TdTradingAccountsQuery {
  date?: string
  accounts?: string[]
}

// 「刷新全部在线账户资金」的响应计数（#738，契约 rest §2.9.11
// `POST /api/td/trading_accounts/refresh_all`）形状见 `types/api.ts` 的
// `TdRefreshAllResponse`（schema 生成，契约 rest §2.9.11），本文件不再手写。
// 语义要点（前端义务）：`skipped` 是**正常路径**（离线账户跳过，不报错），不是失败；
// `failed` 仅**部分**写帧失败时出现，仍是 200（部分生效）；响应只表示已写入事件通道，
// 不返回新鲜资金数据。

// ===== 结算单（#739，契约 rest §2.9.17 / 接口文档 §1.8）=====

/**
 * 结算单查询参数（#739）：`account_id` 必填，`date` 可选。
 *
 * - `accountId`：账户 ID（必填非空；空串由服务端判 400，前端不静默兜底）；
 * - `date`：交易日 YYYYMMDD；缺省 = 该账户最近有结算单记录的交易日的原文。
 *   交易数据页总会带页面选中的交易日，因此结算单 tab 不依赖缺省语义。
 */
export interface TdSettlementStatementQuery {
  accountId: string
  date?: string
}

/**
 * 结算单查询结果（#739）：**三态判别联合**，各自语义互斥。
 *
 * - `available`：命中，`content` = 服务端返回的 `text/plain` **原文**（不做任何解析，
 *   前端原样展示/复制）；
 * - `empty`：该账户在该交易日没有结算单（HTTP 404，正常业务态，不重试）；
 * - `degraded`：交易库不可读（HTTP 200 + JSON `{available:false, reason}`），
 *   `reason` 是契约 rest §2.9.8 的五码之一；调用方须提示原因并退避重试。
 */
export type TdSettlementStatement =
  | { kind: 'available'; content: string }
  | { kind: 'empty' }
  | { kind: 'degraded'; reason: string }

/** 从 200 JSON 降级信封 `{available:false, reason}` 取 reason（形状异常回落空串，展示层给未知原因） */
function settlementDegradedReason(body: string): string {
  try {
    const parsed = JSON.parse(body) as { reason?: unknown }
    return typeof parsed.reason === 'string' ? parsed.reason : ''
  } catch {
    return ''
  }
}

/**
 * 账户过滤参数编码（契约 rest §2.9.2：逗号分隔、每项去首尾空白、空项跳过、重复忽略）。
 * 委托/成交/持仓与资金端点共用同一份编码，避免两端各自 trim/join 出细微差异。
 */
function appendAccountsParam(search: URLSearchParams, accounts: string[] | undefined): void {
  const normalized = (accounts ?? [])
    .map(account => account.trim())
    .filter(account => account !== '')
  if (normalized.length > 0) search.set('accounts', normalized.join(','))
}

/** 把查询参数拼成 query string（省略 undefined 与空串，后端按「未给」处理） */
function toQueryString(query: TdSortedListQuery): string {
  const search = new URLSearchParams()
  if (query.limit !== undefined) search.set('limit', String(query.limit))
  if (query.cursor) search.set('cursor', query.cursor)
  // #737：交易日（条件展开——缺省时不得出现该键，实时路径请求形状与 #737 前一致）
  if (query.date) search.set('date', query.date)
  appendAccountsParam(search, query.accounts)
  // #1370：行排序（追加在既有参数之后；sort 给出时才写，dir 仅在给出 sort 时写——未给时 URL 与现状完全相同）
  if (query.sort) {
    search.set('sort', query.sort)
    if (query.dir) search.set('dir', query.dir)
  }
  const text = search.toString()
  return text ? `?${text}` : ''
}

/** 资金端点 query string：编码 date（可选，在 accounts 之前）与 accounts（端点不分页） */
function toTradingAccountsQueryString(query: TdTradingAccountsQuery): string {
  const search = new URLSearchParams()
  // #738：交易日（条件展开）——顺序与 `toQueryString` 一致：date 在 accounts 之前。
  // 缺省时不得出现该键，实时路径请求形状不变。
  if (query.date) search.set('date', query.date)
  appendAccountsParam(search, query.accounts)
  const text = search.toString()
  return text ? `?${text}` : ''
}

/**
 * 交易数据读端点（契约 rest §2.9）。
 *
 * 降级语义：交易库不可读时回 **200 + available:false**（不是 5xx），调用方必须判断
 * `available` 而不是只看 HTTP 是否成功（契约 rest §2.9.8）。
 */
export const tdApi = {
  getOrders: (query: TdOrdersQuery = {}) =>
    api.get<TdOrdersResponse>(`/api/td/orders${toQueryString(query)}`),
  /**
   * 当日成交列表（契约 rest §2.9）：与委托**同信封同分页语义**，仅路径不同
   * （query string 拼接共用 `toQueryString`，不另写一份）。
   */
  getTrades: (query: TdSortedListQuery = {}) =>
    api.get<TdTradesResponse>(`/api/td/trades${toQueryString(query)}`),
  /**
   * 转账流水（#933，契约 rest §2.9.20）：`GET /api/td/transfers`，任意已登录用户可读。
   * 与委托/成交**同信封同分页语义**，query string 编码共用 `toQueryString`（不另写一份）。
   *
   * - `date` 缺省 = 服务端当前交易日（在线 Ready 账户会话交易日最大值；无在线账户时
   *   `trading_day:null`、`items:[]`、`available:true`）；组件缺省不传 `date`；
   * - `accounts` 过滤可含已删除账户，缺省 = 全部账户；
   * - 降级同其它读端点：交易库不可读回 200 + `available:false` + `reason`（§2.9.8 五码，
   *   不读行情库故没有 `market_reason`）。
   */
  getTransfers: (query: TdSortedListQuery = {}) =>
    api.get<TdTransfersResponse>(`/api/td/transfers${toQueryString(query)}`),
  /**
   * 持仓列表（契约 rest §2.9.1/§2.9.2/§2.9.4）：信封与委托/成交**同形**，分页参数编码也与
   * 它们同源（共用 `toQueryString`）。差异在口径（不是签名）：
   * - 覆盖**仪表盘账户范围**（账户注册表 ∪ 各网关配置镜像 ∩ 已注册交易网关进程，含未登录 /
   *   网关进程未运行的账户；#792 / ADR 0079 Amend），`accounts` 过滤与该集合求交
   *   （缺省 = 全部范围账户）；委托/成交/统计仍只覆盖在线（Ready）账户；
   * - 行 `date` 是各账户**锚点日**，不是信封 `trading_day`；
   * - 行没有 `sort_key`，列表顺序 = 服务端 `(account_id, instrument_id, direction)` 升序。
   */
  getPositions: (query: TdListQuery = {}) =>
    api.get<TdPositionsResponse>(`/api/td/positions${toQueryString(query)}`),
  /**
   * 资金列表（契约 rest §2.9.1/§2.9.2/§2.9.4）：**不分页**——`next_cursor` 恒 null，
   * `limit`/`cursor` 被忽略，因此只接受 `date` 与 `accounts` 过滤。
   *
   * 两种口径（#738）：
   * - 缺省 `date` = 实时口径：仪表盘账户范围每个账户一行（含未登录 / 网关进程未运行的账户
   *   与无资金记录账户；#792 / ADR 0079 Amend），无记录行 `has_data:false` 且
   *   `date`/`seq`/资金字段全 null；行 `date` 是各账户**锚点日**。
   * - 指定 `date` = 历史口径：按该日直查交易库、不与在线集合求交（可查离线/已删除账户），
   *   只返回该日**有资金行**的账户（不生成 `has_data:false` 占位行）；行 `date` = 请求日。
   */
  getTradingAccounts: (query: TdTradingAccountsQuery = {}) =>
    api.get<TdTradingAccountsResponse>(
      `/api/td/trading_accounts${toTradingAccountsQueryString(query)}`),
  /**
   * 手动刷新单账户资金快照（契约 rest §2.9.11 / 契约 td-refresh）：写端点，
   * fire-and-forget——200 `{ok:true}` 只表示 dzweb 已把 `FRAME_TD_REFRESH_REQ` 写入事件通道，
   * **不表示查询已完成**；生效信号 = 同账户 `td_trading_account` 新 `seq`（契约 webui-ws §5 第 15 条）。
   * 预检失败由服务端返回 404/409/503（带 `code` 的机器码；当前前端提示服务端 `error` 文案，
   * `code` 供后续按码定制提示，二者都在响应体里）。
   */
  refreshTradingAccount: (accountId: string) =>
    api.post<TdWriteOkResponse>(
      `/api/td/trading_accounts/${encodeURIComponent(accountId)}/refresh`, {}),
  /**
   * 手动刷新**全部在线账户**资金快照（#738，契约 rest §2.9.11）：写端点，fire-and-forget——
   * 200 响应只表示 dzweb 已把每个在线（Ready）账户的 `FRAME_TD_REFRESH_REQ` 写入事件通道，
   * **不表示查询已完成**（离线账户跳过，不报错）。响应计数见 {@link TdRefreshAllResponse}。
   *
   * 前端调用义务（契约 §2.9.11 约束段）：**不聚合 pending、不自动重拉**——生效信号是各账户
   * 各自的 WS `td_trading_account` 新 `seq`，但历史直查页不接 WS（ADR 0079），所以点击后只
   * 展示回执，由用户自行等待数秒后手动重新查询；**不得**起定时器/轮询补拉。
   */
  refreshAllTradingAccounts: () =>
    api.post<TdRefreshAllResponse>('/api/td/trading_accounts/refresh_all', {}),
  /**
   * 手工下单（契约 rest §2.9.12，admin）：写端点，fire-and-forget——200 `{ok:true, order_id}`
   * 只表示 dzweb 已把 `FRAME_TD_ORDER_REQ` 写入事件通道，**不代表柜台已接受**。
   * 生效信号 = 同 `order_id` 的 WS `td_order_report`（契约 webui-ws §5 第 17 条：
   * 前端据此 `order_id` 设 pending，回报到达或超时后退出等待，超时不得判定为失败）。
   *
   * 预检失败的错误面（契约 rest §2.9.12 预检 1–6，前端按 `code` / HTTP 状态分支）：
   * - 403 `admin_required`（只读用户 / 非 admin）；
   * - 400（请求体字段不合法，**不带** `code`；正常情况下应在表单里被拦住）；
   * - 503（dzweb 未装配 TD 域 / 账户注册表不可用 / 写通道不可用 / 委托编号计数器不可用，
   *   均**不带** `code`）；
   * - 404 `account_not_found`、409 `gateway_not_running` / `account_offline`（带 `code`）。
   */
  placeOrder: (body: TdPlaceOrderBody) =>
    api.post<TdPlaceOrderResponse>('/api/td/orders', body),
  /**
   * 手工撤单（契约 rest §2.9.13，admin）：写端点，fire-and-forget——200 `{ok:true}` 只表示
   * dzweb 已把 `FRAME_TD_ORDER_CANCEL_REQ` 写入事件通道，**不代表柜台已接受撤单**。
   *
   * 与下单端点（§2.9.12）的三处差异：
   * - `order_id` 走**路径**，是**既有**平台编号（撤单不分配新编号）；
   * - 请求体只有路由用的 `account_id`——它**不与委托归属交叉校验**（服务端不查库）；
   * - 响应**不带** `order_id`（没有新编号可返回）。
   *
   * 生效信号 = 同 `order_id` 的 WS `td_order_report` 让它**离开可撤集合**（正常转 `Cancelled`；
   * 撤单在途被成交吃掉则转 `AllTraded`，父单部分成交后全部撤销则转终态 `PartTradedCancelled`，
   * 都表示已无未成交余量，契约 webui-ws §5 第 18 条）；
   * **无独立确认帧**（契约 td-data-sync §7）。柜台拒撤时**不推** `td_order_report`（只进消息中心），
   * 该路径只能由前端等待超时收口。
   *
   * 预检失败的错误面与下单端点**完全一致**（同一守卫实现）：403 `admin_required`；
   * 400（路径/请求体不合法，不带 `code`）；503（装配/注册表/写通道不可用，均不带 `code`）；
   * 404 `account_not_found`、409 `gateway_not_running` / `account_offline`（带 `code`）。
   */
  cancelOrder: (orderId: number, body: TdCancelOrderBody) =>
    // order_id 原样拼进路径，**不做任何数值规整**（不 trunc / 不 toFixed / 不补零）：
    // 它是平台委托编号，改一位就是另一笔单。非法值（非整数 / 非正 / 超 int64）交给服务端
    // 回 400 —— 契约 rest §2.9.13 明文规定这条路径校验，前端静默纠正反而会把「撤 A」变成
    // 「撤 B」。
    api.post<TdWriteOkResponse>(
      `/api/td/orders/${orderId}/cancel`, body),
  /**
   * 批量撤单（契约 rest §2.9.15，admin）：按条件（账户 + 可选合约）撤掉一批委托，
   * **同步返回计数**——这是唯一一个不 fire-and-forget 的交易写端点。
   *
   * 为什么要有计数：合规文档 5.5.2 条的留证物要求「已受理 n 笔 / 已跳过 m 笔」，而「跳过」
   * 的判据（leg 已终态）只在 td 进程内，dzweb 读不到（详见契约 td-order「批量撤单」）。
   *
   * 失败面：403 `admin_required`；400（请求体不合法，不带 `code`）；503（装配/注册表/
   * 写通道不可用，均不带 `code`）；404 `account_not_found`、409 `gateway_not_running` /
   * `account_offline`（带 `code`）；**502**（td 侧无会话/未就绪，不带 `code`）；
   * **504**（等不到 td 响应，不带 `code`）。
   *
   * **504 是「结果不明」**：撤单请求可能已经发出。文案只能说「未确认，请查看委托列表」，
   * **不得**自动重试——重试会对同一批委托重复发撤单请求（本端点与单笔撤单都不幂等）。
   */
  batchCancel: (body: TdBatchCancelBody) =>
    api.post<TdBatchCancelResponse>('/api/td/orders/batch_cancel', body),
  /**
   * 统计计数器（契约 rest §2.9.5）：**无参数**——stats 是全局口径（全部在线账户 + 当前交易日），
   * 不接受 accounts 过滤，也不是列表（无 limit/cursor）。降级同样是 200 + available:false
   * （reason 只有 not_ready），调用方必须判断 `available`。
   */
  getStats: () => api.get<TdStatsResponse>('/api/td/stats'),
  /**
   * 历史交易日列表（#737，契约 rest §2.9.16）：交易库中**出现过数据的交易日**，降序。
   * 交易数据页的日期选择器数据源；`trading_day` 同时给出当前交易日（统计条门控用）。
   */
  getHistoryDays: () => api.get<TdHistoryDaysResponse>('/api/td/history/days'),
  /**
   * 历史账户列表（#737，契约 rest §2.9.16）：交易库中出现过的账户（含已删除），升序。
   * 交易数据页的账户筛选选项数据源：`deleted` 标灰 + 「已删除」，`account_name` 用作展示名。
   */
  getHistoryAccounts: () => api.get<TdHistoryAccountsResponse>('/api/td/history/accounts'),
  /**
   * 合规统计（契约 rest §2.9.14 / #585 / ADR 0070 决策 3）：**无参数**——口径固定为
   * 「全部在线账户 + 当前交易日」，不接受 accounts/limit/cursor（与 §2.9.5 同口径）。
   *
   * 与 {@link tdApi.getStats} **并存且数字必然可能不同**：本端点按**柜台报文数**（一个 leg
   * 算一笔）计，getStats 按 `order_id` 父单计——一笔 AUTO 拆 3 leg 时父单 +1、报文档 +3。
   * 降级同样是 200 + `available:false`（reason 只有 `not_ready`），调用方必须判断 `available`，
   * 且 `accounts` 为空表示「没有数据」而不是「数据是 0」（契约 §2.9.14 单字段缺失/账户口径）。
   */
  getRiskStats: () => api.get<TdRiskStatsResponse>('/api/td/risk/stats'),

  // ===== 结算单（#739，契约 rest §2.9.17）=====

  /**
   * 结算单原文（#739，契约 rest §2.9.17，`GET /api/td/settlement_statements?account_id=&date=`）：
   * 命中回 `text/plain; charset=utf-8` **原文**；该日无记录回 404；交易库不可读回
   * 200 JSON `{"available":false,"reason":...}`（与其它读端点同口径）。
   *
   * 不能走 `api.get`：本端点不是 JSON 信封，`api.get` 的无条件 `resp.json()` 会把原文解析炸掉。
   * 这里用 {@link requestText} 拿原文 + Content-Type，再收敛成三态判别联合：
   * - 200 + `application/json` → 降级（绝不把 JSON 文本当结算单原文展示）；
   * - 200 + 其它（`text/plain`）→ 原文；
   * - 404 → 无记录（正常业务态，不当作错误）；
   * - 其余 HTTP/网络/超时错误照既有约定抛出 `ApiError` / `ApiTimeoutError`。
   */
  getSettlementStatement: async (
    query: TdSettlementStatementQuery,
  ): Promise<TdSettlementStatement> => {
    const search = new URLSearchParams()
    search.set('account_id', query.accountId)
    // date 条件展开：缺省时不得出现该键（服务端回落「该账户最近有记录日」）
    if (query.date) search.set('date', query.date)
    try {
      const response = await requestText(
        `/api/td/settlement_statements?${search.toString()}`)
      if (response.contentType.toLowerCase().includes('application/json')) {
        return { kind: 'degraded', reason: settlementDegradedReason(response.body) }
      }
      return { kind: 'available', content: response.body }
    } catch (e) {
      if (e instanceof ApiError && e.status === 404) return { kind: 'empty' }
      throw e
    }
  },

  // ===== 账户配置（契约 rest §2.9.7/§2.9.9）=====

  /**
   * 账户注册表（契约 rest §2.9.9）：账户配置页的**唯一账户列表来源**（跨网关全集）。
   * 任意已认证用户可读（不是 admin 专属，与其它读端点权限一致）。
   *
   * 降级语义：注册表尚不可用（dzweb 启动后未收到任何 `TD_RTN_CONFIG` 且平台库也无条目）时回
   * **200 + available:false**（reason 只有 `no_gateway_snapshot`），此时"无账户"不可信——
   * 调用方必须判断 `available`，不得把空 accounts 当作"没有账户"（契约 rest §2.9.9）。
   */
  listAccounts: () => api.get<TdAccountsResponse>('/api/td/accounts'),

  /**
   * 添加账户（契约 rest §2.9.7，admin）：`{"gateway": <网关进程名>, "account": {...}}`。
   * 200 `{ok:true}` 只表示已写入事件通道，**不代表业务已生效**——生效信号是 WS `td_rtn_config`
   *（成功推新值、失败推回滚旧值），前端 pending 以该回报清除。
   */
  addAccount: (body: TdAddAccountBody) =>
    api.post<TdWriteOkResponse>('/api/td/accounts', body),

  /**
   * 修改账户（契约 rest §2.9.7，admin）：body 为 `UpdateAccount` 的 params 子集（字段级 merge，
   * 缺失字段保留旧值，允许空对象）。**不得包含 account_id**（路径是唯一来源，出现即 400）。
   * 网关由 dzweb 按注册表从 account_id 解析，前端不传、也不写进 body。
   */
  updateAccount: (accountId: string, patch: TdUpdateAccountBody) =>
    api.put<TdWriteOkResponse>(`/api/td/accounts/${encodeURIComponent(accountId)}`, patch),

  /**
   * 删除账户（契约 rest §2.9.7，admin）：无 body（dzweb 忽略请求体）。
   * **不删除交易数据**（ADR 0045），离线账户的持仓/资金仍按锚点日可查。
   */
  removeAccount: (accountId: string) =>
    api.del<TdWriteOkResponse>(`/api/td/accounts/${encodeURIComponent(accountId)}`),

  /**
   * 修改交易账户密码（契约 rest §2.9.18，admin）：写 `FRAME_TD_PASSWORD_UPDATE_REQ`，
   * 200 `{ok:true, request_id}` 只表示已写入事件通道，不等待柜台结果；柜台结果经 WS
   * `td_password_update_rsp` 按 `account_id + request_id` 异步到达（契约 webui-ws §2.2/§5 第 21 条）。
   *
   * 预检失败面（失败不写帧）：403 `admin_required`；400（请求体非法，不带 `code`）；503
   * （装配/注册表/写通道不可用，不带 `code`）；404 `account_not_found`、409
   * `gateway_not_running` / `account_offline`（带 `code`）。暂停交易不阻止改密；
   * `password_type='U'` 请求体不带 `currency_id`，`'A'` 必须带币种。
   */
  changeAccountPassword: (accountId: string, body: TdChangeAccountPasswordBody) =>
    api.post<TdChangeAccountPasswordResponse>(
      `/api/td/accounts/${encodeURIComponent(accountId)}/password`, body),

  /**
   * 交易账户出入金（#932，契约 rest §2.9.19，admin）：写 `FRAME_TD_TRANSFER_REQ`，
   * 200 `{ok:true, request_id}` 只表示已写入事件通道，不等待柜台/银行结果；结果经 WS
   * `td_transfer_rsp`（即时失败/拒绝，仅 `error_id != 0`）与 `td_transfer_rtn`（银行最终结果）
   * 按 `account_id + request_id` 异步到达（契约 webui-ws §2.2/§5 第 22 条）。
   *
   * 预检失败面（失败保证未写帧）：403 `admin_required`；400（请求体非法，不带 `code`）；
   * 503（装配/注册表/写通道不可用，不带 `code`）；404 `account_not_found`、409
   * `gateway_not_running` / `account_offline`（带 `code`）。暂停交易不阻止出入金。
   */
  submitTransfer: (accountId: string, body: TdTransferBody) =>
    api.post<TdTransferResponse>(
      `/api/td/accounts/${encodeURIComponent(accountId)}/transfer`, body),

  /**
   * 查询银行余额（#934，契约 rest §2.9.21，admin）：写 `FRAME_TD_BANK_BALANCE_REQ`，
   * 200 `{ok:true, request_id}` 只表示已写入事件通道，不等待柜台/银行结果；结果经 WS
   * `td_bank_balance_rsp` 按 `account_id + request_id` 异步到达（契约 webui-ws §5）。
   * 每账户同时仅允许一笔在途，已有在途返回 409 `bank_balance_busy`。
   *
   * 预检失败面（失败保证未写帧）：403 `admin_required`；400（请求体非法，不带 `code`）；
   * 503（装配/注册表/写通道不可用，不带 `code`）；404 `account_not_found`、409
   * `gateway_not_running` / `account_offline` / `bank_balance_busy`（带 `code`）。
   */
  queryBankBalance: (accountId: string, body: TdBankBalanceBody) =>
    api.post<TdBankBalanceResponse>(
      `/api/td/accounts/${encodeURIComponent(accountId)}/bank-balance`, body),

  // ===== 账户会话控制（契约 rest §2.9.10 / 契约 td-connection）=====

  /**
   * 登录交易账户（admin）：→ `TD_CONNECT`（建立会话并重走完整登录链）。
   * 200 `{ok:true}` 只表示已写入事件通道，**不代表业务已生效**——生效信号是该账户的
   * `progress`（`current == max` 即 Ready）与 `td_rtn_status`（契约 td-connection）。
   */
  loginAccount: (accountId: string) =>
    api.post<TdWriteOkResponse>(`/api/td/accounts/${encodeURIComponent(accountId)}/login`),

  /**
   * 登出交易账户（admin）：→ `TD_DISCONNECT`。任意非未登录状态可发（即强制中断）；
   * 生效信号 = `progress` 回到 `current == min`（契约 td-connection）。
   */
  logoutAccount: (accountId: string) =>
    api.post<TdWriteOkResponse>(`/api/td/accounts/${encodeURIComponent(accountId)}/logout`),
}
