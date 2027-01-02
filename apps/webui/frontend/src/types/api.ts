// 契约单源生成的 WS 领域类型：由 schema → generated.ts 提供，此处 import 提供本地绑定（供
// LogContent 等内部引用）并转发对外；勿在此手写重复定义（避免与生成物同名冲突）
import type { BrokerFrontend, BrokerEntry, LogLine, MdConfigPayload, MdRtnConfigPayload, MdRtnStatusPayload } from './generated'
export type { BrokerFrontend, BrokerEntry, LogLine, MdConfigPayload, MdRtnConfigPayload, MdRtnStatusPayload }
import type {
  ProcessState, ProcessRestartPolicy, StrategyProcessConfig,
} from './generated'
// 交易数据行/信封（契约 rest §2.9.2/§2.9.3/§2.9.8）：委托 + 成交行与两组响应信封同为生成物，
// 前端不得手写重复类型。
import type {
  TdDirection, TdPositionEffect, TdPriceType, TdOrderStatus, TdDegradedReason, TdMarketReason,
  TdOrderRow, TdTradeRow, TdPositionRow, TdOrderListResponse, TdOrderDegradedResponse,
  TdRecentPayload, TdRecentEvent,
  TdTradeListResponse, TdTradeDegradedResponse,
  TdTransferSerialRow, TdTransferListResponse, TdTransferDegradedResponse,
  TdPositionListResponse, TdPositionDegradedResponse,
  TdTradingAccountRow, TdTradingAccountListResponse, TdTradingAccountDegradedResponse,
  TdStatsDegradedReason, TdStatsValues, TdStatsAvailable, TdStatsDegraded,
  TdRiskStatsCounters, TdRiskStatsAccount, TdRiskStatsAvailable, TdRiskStatsDegraded,
  TdComplianceThresholds,
  TdCtpFrontend, TdCtpAccountExt, TdAccountConfig, TdConfigPayload,
  TdConfigAccountList, TdAccountsDegradedReason, TdAccountsListResponse, TdAccountsDegradedResponse,
  TdState, TdStatusPayload, TdPasswordType, TdPasswordUpdateRsp, TdTransferRsp, TdBankBalanceRsp,
  TdHistoryDaysAvailable, TdHistoryDaysDegraded, TdHistoryAccountEntry,
  TdHistoryAccountsAvailable, TdHistoryAccountsDegraded, TdRefreshAllResponse,
} from './generated'
export type {
  TdDirection, TdPositionEffect, TdPriceType, TdOrderStatus, TdDegradedReason, TdMarketReason,
  TdOrderRow, TdTradeRow, TdPositionRow, TdOrderListResponse, TdOrderDegradedResponse,
  TdRecentPayload, TdRecentEvent,
  TdTradeListResponse, TdTradeDegradedResponse,
  TdTransferSerialRow, TdTransferListResponse, TdTransferDegradedResponse,
  TdPositionListResponse, TdPositionDegradedResponse,
  TdTradingAccountRow, TdTradingAccountListResponse, TdTradingAccountDegradedResponse,
  TdStatsDegradedReason, TdStatsValues, TdStatsAvailable, TdStatsDegraded,
  TdRiskStatsCounters, TdRiskStatsAccount, TdRiskStatsAvailable, TdRiskStatsDegraded,
  TdComplianceThresholds,
  TdCtpFrontend, TdCtpAccountExt, TdAccountConfig, TdConfigPayload,
  TdConfigAccountList, TdAccountsDegradedReason, TdAccountsListResponse, TdAccountsDegradedResponse,
  TdState, TdStatusPayload, TdPasswordType, TdPasswordUpdateRsp, TdTransferRsp, TdBankBalanceRsp,
  TdHistoryDaysAvailable, TdHistoryDaysDegraded, TdHistoryAccountEntry,
  TdHistoryAccountsAvailable, TdHistoryAccountsDegraded, TdRefreshAllResponse,
}

/**
 * `GET /api/td/orders` 的响应：可用信封与降级信封共用 `available` 判别位
 * （契约 rest §2.9.2/§2.9.8）。降级时响应**只有** available 与 reason —— 缺少 items 等字段是
 * 契约规定，不是缺字段错误。
 *
 * 生成物把 `available` 声明为 `boolean`（契约就是 bool），这里用交叉类型把它收窄成字面量，
 * 从而得到真正的判别联合：`response.available === false` 后可直接读 `reason`，=== true 分支
 * 里 `items` / `next_cursor` 均可用，无需 as 断言。
 *
 * 可用分支另有**可选**字段 `market_reason`（契约 rest §2.9.8）：行情库不可用只降精度，
 * `price_decimals` 走价格兜底；它不是降级——`available` 仍是 true，列表照常渲染，只多一条轻提示。
 */
export type TdOrdersResponse =
  | (TdOrderListResponse & { available: true })
  | (TdOrderDegradedResponse & { available: false })

/**
 * `GET /api/td/trades` 的响应：与 `TdOrdersResponse` **同形同写法**（契约 rest §2.9.2/
 * §2.9.8）——可用信封与降级信封共用 `available` 判别位，降级时响应只有 available 与 reason。
 *
 * 生成物把 `available` 声明为 `boolean`（契约就是 bool），这里用交叉类型收窄成字面量，
 * 从而得到真正的判别联合：`available === false` 后可读 `reason`，=== true 分支里
 * `items` / `next_cursor` / `trading_day` 均可用，无需 as 断言。
 */
export type TdTradesResponse =
  | (TdTradeListResponse & { available: true })
  | (TdTradeDegradedResponse & { available: false })

/**
 * `GET /api/td/transfers` 的响应（#933，契约 rest §2.9.20）：与 `TdOrdersResponse` /
 * `TdTradesResponse` **同形同写法**——可用信封与降级信封共用 `available` 判别位，降级时
 * 响应只有 available 与 reason（交易库 §2.9.8 五码；不读行情库，故没有 `market_reason`）。
 *
 * 生成物把 `available` 声明为 `boolean`（契约就是 bool），这里用交叉类型收窄成字面量，
 * 从而得到真正的判别联合：`available === false` 后可读 `reason`，=== true 分支里
 * `items` / `trading_day` / `next_cursor` 均可用，无需 as 断言。
 */
export type TdTransfersResponse =
  | (TdTransferListResponse & { available: true })
  | (TdTransferDegradedResponse & { available: false })

/**
 * `GET /api/td/stats` 的响应：可用信封与降级信封共用 `available` 判别位（契约 rest §2.9.5）。
 * 降级时响应**只有** available 与 reason（reason 只有 `not_ready`：计数器尚未完成首次成功重算）
 * —— 缺少 trading_day / online_accounts / stats 是契约规定，不是缺字段错误。
 *
 * 与 `TdOrdersResponse` 同一写法：生成物把 `available` 声明为 `boolean`（契约就是 bool），
 * 这里用交叉类型收窄成字面量，从而得到真正的判别联合：`response.available === false` 后
 * 可直接读 `reason`，=== true 分支里 `stats` / `trading_day` 均可用，无需 as 断言。
 */
export type TdStatsResponse =
  | (TdStatsAvailable & { available: true })
  | (TdStatsDegraded & { available: false })

/**
 * `GET /api/td/risk/stats` 的响应（契约 rest §2.9.14 / #585 / ADR 0070 决策 3）。
 *
 * 与 `TdStatsResponse` 同一判别位写法（降级 = `available:false` + `reason:"not_ready"`，只有
 * available 与 reason）。差异在口径：
 * - 计数单位是**柜台报文数**（一个 leg 算一笔），与 §2.9.5 的父单口径 `total_orders` 并存且
 *   必然不同（一笔 AUTO 拆 3 leg：`total_orders` +1、这里的 `order_count` +3）；
 * - `accounts` 只含**当日已有状态帧**的在线账户——从未收到状态帧、或老网关没有
 *   `ext.compliance` 的账户**不出现**（「没有数据」与「数据是 0」在协议上可区分，前端据此
 *   显示占位而不是 0）。
 */
export type TdRiskStatsResponse =
  | (TdRiskStatsAvailable & { available: true })
  | (TdRiskStatsDegraded & { available: false })

/**
 * `GET /api/td/positions` 的响应：与 `TdOrdersResponse` / `TdTradesResponse` **同形同写法**
 * （契约 rest §2.9.2/§2.9.8）——可用信封与降级信封共用 `available` 判别位，降级时响应只有
 * available 与 reason。
 *
 * 持仓与委托/成交的差异**不在信封**，在 items 的内容与时间锚：items 是绝对态持仓行
 * （无 sort_key），覆盖**仪表盘账户范围**（账户注册表 ∪ 各网关配置镜像 ∩ 已注册交易网关
 * 进程，含未登录 / 网关进程未运行的账户；#792 / ADR 0079 Amend），行 `date` 是各账户
 * 锚点日而非 trading_day（契约 rest §2.9.1/§2.9.4）。委托/成交仍只覆盖在线（Ready）账户。
 */
export type TdPositionsResponse =
  | (TdPositionListResponse & { available: true })
  | (TdPositionDegradedResponse & { available: false })

/**
 * `GET /api/td/trading_accounts` 的响应：与 `TdPositionsResponse` **同形同写法**（契约 rest
 * §2.9.2/§2.9.8）——可用信封与降级信封共用 `available` 判别位，降级时响应只有 available 与 reason。
 *
 * 资金与委托/成交/持仓的差异不在信封：端点**不分页**（`next_cursor` 恒 null、`limit`/`cursor`
 * 被忽略，契约 rest §2.9.2），items 覆盖**仪表盘账户范围**（账户注册表 ∪ 各网关配置镜像 ∩
 * 已注册交易网关进程，含未登录 / 网关进程未运行的账户，每个账户一行；无资金记录账户
 * `has_data:false`；#792 / ADR 0079 Amend）。行内 `date` 是各账户锚点日、
 * `has_data:false` 时资金字段全 null（契约 rest §2.9.4）。
 */
export type TdTradingAccountsResponse =
  | (TdTradingAccountListResponse & { available: true })
  | (TdTradingAccountDegradedResponse & { available: false })

/**
 * `GET /api/td/accounts` 的响应（契约 rest §2.9.9）：账户配置页的**唯一账户列表来源**。
 *
 * 与其它交易列表同一判别位写法：`available === false` 是**降级**（dzweb 启动后尚未收到任何
 * `TD_RTN_CONFIG`，reason 只有 `no_gateway_snapshot`），响应只有 available 与 reason。
 *
 * **降级 ≠ 空列表**：`available:false` 时"无账户"是不可信的（与"确实没有账户"不可区分），
 * 前端必须展示降级提示，绝不能把 accounts 当空数组（契约 rest §2.9.9）。
 */
export type TdAccountsResponse =
  | (TdAccountsListResponse & { available: true })
  | (TdAccountsDegradedResponse & { available: false })

/**
 * `GET /api/td/history/days` 的响应（#737/#750，契约 rest §2.9.16）：交易数据页单日历史视图的
 * 交易日选择器数据源——交易库中**出现过数据的交易日**，去重、**降序**。
 *
 * 与其它交易列表同一判别位写法：生成物把 `available` 声明为 `boolean`（契约就是 bool），
 * 这里用交叉类型收窄成字面量，从而得到真正的判别联合——`available === false` 后可读 `reason`，
 * `=== true` 分支里 `days` / `trading_day` 均可用，无需 as 断言。
 *
 * **降级 ≠ 没有历史数据**：`available:false` 时 `days` 不存在（只有 available 与 reason），
 * 调用方不得把空数组当作「没有历史数据」；降级原因只有交易库 §2.9.8 五码
 * （本端点不受账户注册表状态影响）。
 */
export type TdHistoryDaysResponse =
  | (TdHistoryDaysAvailable & { available: true })
  | (TdHistoryDaysDegraded & { available: false })

/**
 * `GET /api/td/history/accounts` 的响应（#737/#750，契约 rest §2.9.16）：交易数据页账户筛选的
 * 选项数据源——交易库中出现过的账户（含已删除），去重、按 `account_id` **升序**。
 *
 * 与 `TdHistoryDaysResponse` **同形同写法**（`available` 收窄成字面量得到判别联合）。
 *
 * 与 days 端点唯一的差异在降级原因集合：除交易库 §2.9.8 五码外，多一个 `no_gateway_snapshot`
 * （账户注册表尚未装配/降级，契约 rest §2.9.9）——此时「不在注册表」不等于「已删除」，
 * 契约要求整体降级而不是伪造 `deleted`，因此前端必须展示降级提示，不得把 `accounts` 当空数组。
 */
export type TdHistoryAccountsResponse =
  | (TdHistoryAccountsAvailable & { available: true })
  | (TdHistoryAccountsDegraded & { available: false })

/**
 * `POST /api/td/accounts` 请求体（契约 rest §2.9.7）：`gateway` 为目标交易网关进程名，
 * `account` 为契约 td-config §2.2 的账户配置（`account_id` 必填；`ext` 由目标网关按接口类型校验）。
 */
export interface TdAddAccountBody {
  gateway: string
  account: TdAccountConfig
}

/**
 * `PUT /api/td/accounts/{account_id}` 请求体（契约 rest §2.9.7）：契约 td-config §2.1
 * `UpdateAccount` 的 params 子集（字段级 merge，缺失字段保留旧值）。
 *
 * **不得包含 `account_id`**——路径是唯一来源，出现即 400（因此类型上就不给该字段）。
 * 允许空对象 `{}`（dzweb 转发前以路径值注入 `params.account_id`）。
 *
 * 改名走这里：`account_name` 是纯展示字段（ADR 0056），不要求账户 `Idle`，
 * 任何会话状态下都可提交（契约 td-config §2.1 状态保护只作用于连接参数）。
 */
export interface TdUpdateAccountBody {
  /** 展示名（空串 = 清空并回落 account_id；ADR 0056 决策 3） */
  account_name?: string
  enabled?: boolean
  /**
   * **暂停 / 恢复交易**（合规 5.5.1 / #586 / 契约 td-config §2.2）。
   *
   * 走 `UpdateAccount` 而非契约 td-config §2.1 的独立 `SetTradingPaused` op：REST 契约把
   * 账户级通用字段的写归入 `PUT /api/td/accounts/{id}`（§2.9.7 body = UpdateAccount 的
   * params 子集），与 `enabled` 同一条路径。**该字段不受 Idle 状态保护**（不触及 `ext`），
   * 因此盘中可改、立即对下一笔生效。
   */
  trading_paused?: boolean
  risk_control_enabled?: boolean
  /**
   * **合约字典持久化开关**（#624 / ADR 0071 决策 5 / 契约 td-config §2.2），默认 `false`。
   *
   * `true` = 该账户登录时查询到的合约写进 `trade.db` 的 `instruments` 表；`false` = 照常
   * 查询、照常填内存合约表（下单要用），只是不落库。`instruments` 是全量覆盖的字典表，
   * `PersistWriter` 多账户共享——多账户同时登录时同一合约会被写 N 遍、`updated_at` 被反复
   * 刷新，因此通常**只配一个账户为 `true`**。
   *
   * 与 `trading_paused` 同样**不受 Idle 状态保护**（不触及 `ext`）；但它决定的是登录期装载
   * 行为，改后**下一次登录生效**，不影响已有会话。
   */
  sync_instruments?: boolean
  /**
   * **合规监测阈值**（合规 5.2.2 / 5.2.3 / 5.3.1；契约 td-config §2.2 / #585 / ADR 0070 决策 8/10）。
   *
   * 三个 int，各自默认 0 = 该指标不检查，且必须 ≥ 0（负值由网关按校验失败拒绝，不静默归 0）。
   * 日累计计数达到或**超过**阈值时经 `NOTIFY_UI` 弹窗预警（**不拒单**）；同一账户当日同一
   * 指标只在「上一笔 < 阈值 ≤ 这一笔」的穿越点弹一次（本质上是 td 侧状态，前端不重算）。
   *
   * 与 `risk_control_enabled` 的关系：阈值是配置，**预警受风控开关控制**（关闭时不弹），
   * 而报撤单统计不受开关影响、永远在跑。
   */
  compliance_thresholds?: TdComplianceThresholds
  /** 账户级 ext（字段级 merge；`password` 缺失/空串/`"****"` 保留旧值） */
  ext?: Partial<TdCtpAccountExt>
}

/** 写端点成功响应（契约 rest §2.9.7）：仅表示已写入事件通道，**不代表业务已生效** */
export interface TdWriteOkResponse {
  ok: boolean
}

/**
 * `POST /api/td/accounts/{account_id}/password` 请求体（契约 rest §2.9.18 / 契约 td-account-ops）：
 * - `password_type='U'` 修改交易登录密码，成功后当前会话保持在线、下次登录/断线重连使用新密码；
 * - `password_type='A'` 修改资金密码，必须带 `currency_id`（默认 CNY 由表单传入），不影响登录会话；
 * - **不套用** WebUI 用户口令的 12 位最小长度策略（契约 rest §2.9.18 只要求非空且 ≤ 40 字节）。
 */
export interface TdChangeAccountPasswordBody {
  password_type: TdPasswordType
  old_password: string
  new_password: string
  /** `password_type='A'` 时必填（非空且 ≤ 3 字节）；`'U'` 时不发送（服务端忽略） */
  currency_id?: string
}

/**
 * `POST /api/td/accounts/{account_id}/password` 成功响应（契约 rest §2.9.18）：
 * `200 {ok:true, request_id}` 只表示已写入事件通道，不代表柜台已受理；结果经 WS
 * `td_password_update_rsp`（同 `account_id` + 同 `request_id`）异步到达（契约 webui-ws §5 第 21 条）。
 */
export interface TdChangeAccountPasswordResponse {
  ok: boolean
  /** dzweb 进程内唯一正整数；前端据此把随后到达的改密结果关联到本次请求 */
  request_id: number
}

/** 出入金方向（契约 rest §2.9.19 / 契约 td-account-ops）：in=入金（银行→期货），out=出金（期货→银行） */
export type TdTransferDirection = 'in' | 'out'

/**
 * `POST /api/td/accounts/{account_id}/transfer` 请求体（契约 rest §2.9.19 / 契约 td-account-ops
 * TransferReq）：
 * - `direction` → 服务端映射 `trade_code`（`in`→`202001`、`out`→`202002`）；
 * - `amount` 有限 number 且 > 0、最多两位小数；
 * - 字符串字段按协议字节上限校验（bank_id ≤ 3、bank_account ≤ 40、bank_password/future_password
 *   ≤ 40、currency_id ≤ 3），服务端不截断；
 * - 密码字段（`bank_password`/`future_password`）只在 SHM 帧内传输，不得落日志/响应/本地存储。
 */
export interface TdTransferBody {
  direction: TdTransferDirection
  amount: number
  bank_id: string
  bank_account: string
  bank_password: string
  future_password: string
  /** 币种；缺省 CNY；给出时须非空且 ≤ 3 字节 */
  currency_id?: string
  /** 0=个人（缺省），1=机构 */
  cust_type?: 0 | 1
}

/**
 * `POST /api/td/accounts/{account_id}/transfer` 成功响应（契约 rest §2.9.19）：
 * `200 {ok:true, request_id}` 只表示已写入事件通道，不等待柜台/银行结果；结果经 WS
 * `td_transfer_rsp` / `td_transfer_rtn`（同 `account_id` + 同 `request_id`，契约 webui-ws §5
 * 第 22 条）异步到达。
 */
export interface TdTransferResponse {
  ok: true
  /** dzweb 进程内唯一正整数；前端据此把随后到达的出入金结果关联到本次请求 */
  request_id: number
}

/**
 * `POST /api/td/accounts/{account_id}/bank-balance` 请求体（#934，契约 rest §2.9.21 /
 * 契约 td-account-ops BankBalanceReq）：使用当前表单银行字段发起，无金额/方向字段。
 * - 字符串字段按协议字节上限校验（bank_id ≤ 3、bank_account ≤ 40、bank_password/future_password
 *   ≤ 40、currency_id ≤ 3），服务端不截断；
 * - 密码字段（`bank_password`/`future_password`）只在 SHM 帧内传输，不得落日志/响应/本地存储。
 */
export interface TdBankBalanceBody {
  bank_id: string
  bank_account: string
  bank_password: string
  future_password: string
  /** 币种；缺省 CNY；给出时须非空且 ≤ 3 字节 */
  currency_id?: string
  /** 0=个人（缺省），1=机构 */
  cust_type?: 0 | 1
}

/**
 * `POST /api/td/accounts/{account_id}/bank-balance` 成功响应（#934，契约 rest §2.9.21）：
 * `200 {ok:true, request_id}` 只表示已写入事件通道，不等待柜台/银行结果；结果经 WS
 * `td_bank_balance_rsp`（同 `account_id` + 同 `request_id`，契约 webui-ws §5）异步到达。
 */
export interface TdBankBalanceResponse {
  ok: true
  /** dzweb 进程内唯一正整数；前端据此把随后到达的银行余额结果关联到本次查询 */
  request_id: number
}

/**
 * `POST /api/td/orders` 请求体（契约 rest §2.9.12）：**运维态手工限价单**。
 *
 * 端点只发限价单（`price_type` 恒为 `PriceType::Limit`），因此这里没有 `price_type` 字段——
 * 契约明确它「不接受客户端指定」，市价单不在手工单范围内（ADR 0066）。
 *
 * - `direction` 只允许 `Long` / `Short`（`Net` / `Unknown` 不是出账方向）；
 * - `position_effect` 只允许四个真实开平（本端点不接受 `Auto`：运维态手工单 v1 只出显式开平，
 *   ADR 0066；td 网关自 #580 起对策略侧的 AUTO 已支持，不是能力缺失。`Unknown` 非法）；
 * - 字符串字段超长服务端一律 400（不静默截断），前端提交前按字节校验；
 * - `strategy_id` 表达**归属**而非来源：缺省由服务端回落保留值 `/manual`；显式空串
 *   （#787 之前落库、无归属字段的历史行在改价重报时原样透传）由服务端归一为 `/external`
 *   （#801/#786：不回落成手工单）。手输只允许 `/manual` 作为保留值，其他 `/` 开头值拒绝
 *   （`/external`、`/sync` 等）；非保留值须通过策略 ID 命名规则（1–63 字节，仅 ASCII
 *   字母 / 数字 / `_` / `-` / `.`，`.` 分段且段首尾字母数字，首段不得是 Windows 设备名，
 *   不得等于或命中系统保留进程名 / 前缀 `dztraderd`/`dzweb`/`dzsysmon`/`dzmd_`/`dztd_`；
 *   ADR 0100）；合法但未注册的 ID 可原样归属，按 ASCII 小写唯一命中已注册策略时规范化为
 *   注册表规范 ID；副作用见契约 §2.9.12「约束」。
 */
export interface TdPlaceOrderBody {
  account_id: string
  instrument_id: string
  direction: 'Long' | 'Short'
  position_effect: 'Open' | 'Close' | 'CloseToday' | 'CloseYesterday'
  /** 委托价：有限数字（不做 tick / 涨跌停校验，由柜台裁决） */
  price: number
  /** 手数：正整数（≤ `Volume` 上限） */
  volume: number
  strategy_id?: string
}

/**
 * `POST /api/td/orders` 成功响应（契约 rest §2.9.12）：`200 {"ok":true,"order_id":<编号>}`。
 *
 * 响应**只表示已写入事件通道**，不代表柜台已接受；接受/拒绝都经 WS `td_order_report`
 * 异步到达（前端以该 `order_id` 关联 pending，契约 webui-ws §5 第 17 条）。
 */
export interface TdPlaceOrderResponse {
  ok: boolean
  /** 平台分配的委托编号（全局唯一；前端据此把随后到达的回报与本次提交关联） */
  order_id: number
}

/**
 * `POST /api/td/orders/{order_id}/cancel` 请求体（契约 rest §2.9.13）：**只有** `account_id`，
 * 用作帧的路由与归属键。`order_id` 在路径里（既有平台编号，不分配新编号），因此不出现在 body。
 *
 * 服务端**不与委托归属交叉校验**这个账户（不查库）：未知/错配由 td 网关本地失败处置，
 * 可观察结果就是「没有回报」——前端靠等待超时收口（契约 rest §2.9.13「未知委托编号」）。
 */
export interface TdCancelOrderBody {
  account_id: string
}

/**
 * `POST /api/td/orders/batch_cancel` 请求体（契约 rest §2.9.15）。
 *
 * 范围**按条件**而非勾选的编号集合（合规文档 5.5.2 条；UI 留证入口见 ADR 0070 决策 4）：
 * 按账户，可选按合约。要按勾选撤时
 * 循环调 `cancelOrder`（§2.9.13）即可。
 */
export interface TdBatchCancelBody {
  account_id: string
  /** 合约过滤；缺省 / 空串 = 该账户全部可撤委托 */
  instrument_id?: string
}

/**
 * `POST /api/td/orders/batch_cancel` 成功响应（契约 rest §2.9.15）。
 *
 * **计数口径 = 父单**（与委托列表的行一一对应），与 §2.9.14 合规统计的**报文数**口径不同
 * （ADR 0070 决策 3 的两口径并存，UI 必须标注）。恒有 `matched == accepted + skipped + failed`。
 *
 * `accepted` **不等于已撤**：只表示撤单请求已发往柜台，终态仍由 `td_order_report` 异步到达。
 */
export interface TdBatchCancelResponse {
  /** 条件匹配到的父单总数 */
  matched: number
  /** 已受理：至少一条撤单请求已发往柜台（等 `td_order_report` 定终态） */
  accepted: number
  /** 已跳过：该父单全部 leg 已终态，无需发送（**正常路径**，不是失败） */
  skipped: number
  /** 发送失败：有可撤 leg 但一条都没发出去 */
  failed: number
  /** 发送失败的 leg 数（与 `accepted` 不互斥） */
  leg_failed: number
}

// ===== Authentication =====
export interface LoginRequest {
  username: string
  password: string
}

// ===== System Info =====
/**
 * 后端进程自述（GET /api/system/info，契约 rest §2.1，免认证）
 * - `process_name`：dzweb 可执行文件名（不含扩展名），用于前端比对 logger 名禁用自我 tail
 * - `version`：工程版本串（`VERSION_STRING`，单一真相源根 CMakeLists.txt 的 project(VERSION)），
 *   「关于」页显示此值，前端不得硬编码版本（#207 A3）
 */
export interface SystemInfo {
  process_name: string
  version: string
}

/**
 * 默认口令告警载荷（契约 rest §2.1 / webui-ws §2.3）。
 * `message` 是后端给出的**完整中文文案**（唯一真相源 `apps/webui/config.h` 的
 * `kDefaultPasswordWarningMessage`）；前端直接展示，不得自行拼接或硬编码（#202）。
 */
export interface DefaultPasswordWarning {
  message: string
}

export interface LoginResponse {
  token: string
  expires_in: number
  /** 刷新令牌明文（高熵不透明随机串，不经 JWT；后端只存 SHA-256 哈希，契约 rest §2.1） */
  refresh_token: string
  /** 刷新令牌有效期（秒） */
  refresh_expires_in: number
  user: User
  /** 非 null = 仍在用系统默认管理员口令且未确认告警；文案由后端下发 */
  default_password_warning?: DefaultPasswordWarning | null
  /** true = 管理员重置过口令，登录后必须先改密（契约 rest §1「强制改密」） */
  must_change_password?: boolean
}

/**
 * POST /api/login 失败错误体（契约 rest §1/§2.1）：
 * `{"error": <human message>, "code": <snake_case machine code>}`。
 * - `error`：人类可读消息（全站唯一语义，小写英文）。**不展示给用户**——登录页只按 `code`
 *   映射中文，英文消息仅用于日志/排障。
 * - `code`：机器码，前端**唯一**分支依据，取值见 composables/loginErrors.ts 的
 *   LOGIN_ERROR_TEXT（invalid_credentials / account_disabled / ip_banned / account_locked）。
 *   可选：400 bad request（契约 rest §1）是通用失败、**不带 `code`**，同样属于本类型覆盖的
 *   「登录失败」响应；缺失时前端统一回落「登录失败」。
 * - `locked_until`：仅 account_locked / 423 携带，**绝对 Unix 秒级时间戳**（与 User.locked_until 同语义），
 *   剩余分钟须按 locked_until - now 计算，不得解释为剩余秒数。
 */
export interface LoginError {
  error: string
  code?: string
  locked_until?: number
}

// ===== User =====
export interface User {
  id: number
  username: string
  display_name: string
  email: string
  role: 'admin' | 'user'
  status: 'online' | 'offline' | 'disabled' | 'locked'
  locked_until?: number
  last_login_at?: string
  last_login_ip?: string
  created_at: string
}

export interface UserListResponse {
  users: User[]
  total: number
}

// ===== Security =====
export interface SecurityConfig {
  login_lockout_enabled: boolean
  access_mode: 'auto' | 'whitelist' | 'blacklist'
  max_failed_attempts: number
  lockout_duration_sec: number
}

export interface IpEntry {
  id: number
  ip: string
  reason?: string
  source?: string
  created_at: string
}

export interface LoginHistoryEntry {
  id: number
  username: string
  ip: string
  device?: string
  user_agent?: string
  success: boolean
  created_at: string
  reason?: string
}

export interface LoginHistoryResponse {
  entries: LoginHistoryEntry[]
  total: number
}

// ===== Market Sources =====
export interface MarketSource {
  id: number
  source_type: string
  source_name: string
  display_name: string
  ui_card: string
  is_added: boolean
  auto_login: boolean
  created_at: string
  updated_at: string
}

export interface Schedule {
  id: number
  source_id: number
  login_time: string
  logout_time: string
}

// BrokerFrontend / BrokerEntry 已由契约单源（generated）提供，见文件顶部转发

// ===== Log Monitoring =====
export type LogLevel = 'trace' | 'debug' | 'info' | 'warning' | 'error' | 'critical' | 'off'

export interface LogFile {
  name: string
  logger: string
  size: number
  mtime: string
  path: string
}

// LogLine 已由契约单源（generated）提供，见文件顶部转发

export interface LogContent {
  lines: LogLine[]
  total: number
}

export interface LogStats {
  by_level: Record<string, number>
  total: number
  timespan: string
}

export interface LogAggregate {
  msg_pattern: string
  count: number
  first_ts: string
  last_ts: string
  samples: string[]
}

export interface TimelineBucket {
  ts: string
  counts: Record<string, number>
}

export interface LogProcess {
  name: string
  type: string
  level: string
}

export interface SetLevelResult {
  name: string
  ok: boolean
  old: string | null
  new: string
}

export interface FlushResult {
  name: string
  ok: boolean
}

// ===== Process Control =====
// 进程状态/事件/状态载荷由契约单源生成（schema/domain-payloads.schema.json → src/types/generated.ts），
// 此处仅转发，勿手写重复定义（避免与生成物同名冲突）
export type {
  ProcessState, ProcessEvent, ProcessStatusPayload,
  ProcessRestartPolicy, StrategyCategory, StrategyKind,
  StrategyProcessConfig, NonStrategyProcessConfig, ProcessConfig, ProcessConfigPayload,
} from './generated'
// 策略注册结果（契约 webui-ws §2.3 / 契约 rest §2.14）：WS strategy_register_result 载荷
export type { StrategyRegisterResult } from './generated'
// 策略控制台保留配置（契约 process「strategy_console 配置段」/ 契约 webui-ws §2.1/§2.2 /
// 契约 rest §2.14）：WS strategy_console_config 镜像载荷与 GET/PUT /api/strategy-console/config 同形
export type { StrategyConsoleConfig } from './generated'

// ===== 策略管理（契约 rest §2.14）=====
/**
 * 自动重启策略别名（契约 process ProcessConfig.restart）：生成类型 ProcessRestartPolicy，
 * 三个子字段缺一不可（enabled / max_attempts / backoff_sec）。
 */
export type StrategyRestartPolicy = ProcessRestartPolicy

/**
 * `GET /api/strategies` 列表条目：ProcessConfig 策略字段 + 实时状态字段
 * （契约 rest §2.14；列表含全部已注册策略，含 enabled=false）。
 * 配置字段直接继承生成的 StrategyProcessConfig（category / kind / restart 等与契约单源一致），
 * 状态字段取 process_status 镜像。
 */
export interface StrategyItem extends StrategyProcessConfig {
  name: string
  state: ProcessState
  pid: number
  restart_pending: boolean
  message: string
}

/**
 * `POST /api/strategies` 请求体（契约 rest §2.14：策略 ID 与 kind 由 exe 派生，
 * 不接受 name / kind / enabled / category / display_name）。
 */
export interface StrategyCreateBody {
  exe: string
  md_source: string
  work_dir?: string
  args?: string[]
  env?: Record<string, string>
  restart?: StrategyRestartPolicy
  python?: string
  config_path?: string
  readme_path?: string
  logs_dir?: string
}

/**
 * `PATCH /api/strategies/{id}` 增量 patch（RFC 7386 / 契约 rest §2.14）：
 * 只允许可改字段；不可改字段 name/exe/kind/enabled/category/display_name 一律不下发。
 * 可选路径与 python 传空串表示清除。
 */
export interface StrategyPatchBody {
  args?: string[]
  env?: Record<string, string | null>
  restart?: StrategyRestartPolicy
  md_source?: string
  work_dir?: string
  python?: string
  config_path?: string
  readme_path?: string
  logs_dir?: string
}

/**
 * 路径浏览条目类型（#1379，契约 rest §2.14「路径浏览」/ ADR 0102）：
 * `file` = 普通文件；`dir` = 目录（符号链接按目标类型归类）。
 */
export type StrategyPathBrowseEntryKind = 'file' | 'dir'

/** 路径浏览条目（契约 rest §2.14「路径浏览」）：`path` 为绝对路径 */
export interface StrategyPathBrowseEntry {
  name: string
  path: string
  kind: StrategyPathBrowseEntryKind
}

/**
 * `GET /api/strategies/path-browse?path=<绝对路径>` 响应（#1379，契约 rest §2.14「路径浏览」）：
 * - `path`：当前目录绝对路径；Windows 缺省起点（未选盘）为 null；
 * - `parent`：上级绝对路径；根 / 盘符根 / `path:null` 时为 null；
 * - `roots`：POSIX `["/"]`；Windows 本机存在的盘符根（如 `C:\`，字母升序）；
 * - `entries`：目录全部条目（含隐藏项、无过滤 / 黑名单），按 `name` 升序。
 */
export interface StrategyPathBrowseResponse {
  path: string | null
  parent: string | null
  roots: string[]
  entries: StrategyPathBrowseEntry[]
}

/** `GET /api/strategies/{id}/file?kind=...` 的只读文件类别（契约 rest §2.14） */
export type StrategyFileKind = 'entry_source' | 'config' | 'readme'

/**
 * `GET /api/strategies/{id}/file?kind=...` 响应（契约 rest §2.14）：
 * 单次读取上限 1 MiB，超限截断并 `truncated=true`；`kind=config` 带 `etag`（超出返回 413 不截断）。
 */
export interface StrategyFileResponse {
  content: string
  truncated: boolean
  etag?: string
}

/**
 * `PUT /api/strategies/{id}/config` 请求体（契约 rest §2.14「配置保存」）：
 * 保存内容 + 最近一次读取 / 保存响应返回的 `etag`（乐观并发）。
 */
export interface StrategyConfigSaveBody {
  content: string
  etag: string
}

/**
 * `PUT /api/strategies/{id}/config` 响应（契约 rest §2.14「配置保存」）：
 * 200 `{"ok":true, "etag": <新 etag>}`；后续保存必须携带新 etag。
 */
export interface StrategyConfigSaveResponse {
  ok: true
  etag: string
}

/** `GET /api/strategies/{id}/logs` 列表项（`mtime` 与 `/api/logs/files` 同口径） */
export interface StrategyLogItem {
  name: string
  size: number
  mtime: string
}

/** `GET /api/strategies/{id}/logs` 响应（按 `name` 升序；无 `.log` 文件时 `items` 为空数组） */
export interface StrategyLogsResponse {
  items: StrategyLogItem[]
}

/**
 * `GET /api/strategies/{id}/logs/content?name=...` 响应（契约 rest §2.14「日志」）：
 * 默认只读文件尾部约 256 KiB（按行对齐），`truncated` 表示是否省略了更早内容；
 * `offset` / `length` / `size` 为新增字段（保留对旧响应的兼容，均按可选读取）。
 */
export interface StrategyLogContentResponse {
  content: string
  truncated: boolean
  offset?: number
  length?: number
  size?: number
}

// ===== 策略文件工作区（#1313，契约 rest §2.14「策略文件工作区」；ADR 0099）=====
/** 策略文件工作区当前状态（服务端权威）：`read_only` = 运行 / 受保护态；`writable` = 可写态 */
export type StrategyWorkspaceState = 'read_only' | 'writable'

/** 固定快捷入口 key（`entry_source` 恒有；仅已登记项出现） */
export type StrategyWorkspaceShortcutKey = 'entry_source' | 'config' | 'readme' | 'logs'

/** 快捷入口类型：文件 / 日志目录（根外 logs_dir 没有根相对 path） */
export type StrategyWorkspaceShortcutKind = 'file' | 'log_dir'

/** 工作区固定快捷入口（`path` 仅根内条目提供；根外快捷入口不返回绝对路径） */
export interface StrategyWorkspaceShortcut {
  key: StrategyWorkspaceShortcutKey
  label: string
  kind: StrategyWorkspaceShortcutKind
  in_root: boolean
  path?: string
  registered: boolean
}

export type StrategyWorkspaceEntryType = 'file' | 'directory' | 'symlink'

/** 只读原因（可编辑时不出现；服务端权威） */
export type StrategyWorkspaceReadOnlyReason =
  'state_protected' | 'binary' | 'too_large' | 'entry_exe' | 'not_text'

/** 工作区目录项 / 文件元数据（`GET .../files` 的 entries 与 `stat` 共用形状） */
export interface StrategyWorkspaceEntry {
  name: string
  path: string
  type: StrategyWorkspaceEntryType
  size?: number
  /** ISO 8601 UTC（与日志 / `/api/logs/files` 同口径） */
  mtime?: string
  text?: boolean
  binary?: boolean
  is_log?: boolean
  registered?: boolean
  executable?: boolean
  editable?: boolean
  read_only_reason?: StrategyWorkspaceReadOnlyReason
}

/** 文本行尾口径（契约 rest §2.14：`lf` / `crlf` / `mixed`） */
export type StrategyLineEnding = 'lf' | 'crlf' | 'mixed'

/** `GET .../files/stat?path=` 响应：entry + 文本时 `etag` / `encoding` / `line_ending` */
export interface StrategyWorkspaceStatResponse extends StrategyWorkspaceEntry {
  etag?: string
  encoding?: 'utf-8'
  line_ending?: StrategyLineEnding
}

/** 旧快捷入口 `GET .../file/stat?kind=` 响应（与工作区 stat 同形） */
export type StrategyFileStatResponse = StrategyWorkspaceStatResponse

export type StrategyWorkspaceContentMode = 'full' | 'segment' | 'tail'

/** `GET .../files/content` 响应（契约 rest §2.14「策略文件工作区」） */
export interface StrategyWorkspaceContentResponse {
  content: string
  mode: StrategyWorkspaceContentMode
  offset: number
  length: number
  size: number
  truncated: boolean
  etag: string
  encoding: 'utf-8'
  line_ending: StrategyLineEnding
}

/**
 * `PUT /api/strategies/{id}/files/content` 请求体（#1314，契约 rest §2.14「策略文件工作区」）：
 * 保存已有文本文件：根相对 `path` + 最新内容 + 最近读取 / 保存返回的 `etag`（乐观并发）；
 * `confirm` 用于受保护登记路径 / 日志确认（保留契约形状）。
 */
export interface StrategyWorkspaceSaveBody {
  path: string
  content: string
  etag: string
  confirm?: boolean
}

/**
 * `PUT /api/strategies/{id}/files/content` 响应（#1314，契约 rest §2.14「策略文件工作区」）：
 * 200 `{"ok":true, "etag": <新 etag>}`；后续保存必须携带新 etag。
 */
export interface StrategyWorkspaceSaveResponse {
  ok: true
  etag: string
}

/**
 * `POST /api/strategies/{id}/files/create` 请求体（#1315，契约 rest §2.14「策略文件工作区」）：
 * 新建空文件或目录（两态皆可；仅新建，目标已存在 409 `file_exists`）。
 */
export interface StrategyWorkspaceCreateBody {
  path: string
  kind: 'file' | 'directory'
}

/** `POST .../files/create` 响应：201 `{"ok":true, "path": <根相对路径>}` */
export interface StrategyWorkspaceCreateResponse {
  ok: true
  path: string
}

/**
 * `POST .../files/upload?path=&confirm=0|1` 响应（#1315）：
 * 新目标 201 `{"ok":true,"replaced":false,"etag"?}`；替换 200 `{"ok":true,"replaced":true,"etag"?}`；
 * `etag` 仅文本目标存在（二进制为空）。
 */
export interface StrategyWorkspaceUploadResponse {
  ok: true
  replaced: boolean
  etag?: string
}

/** `POST .../files/rename` 请求体（#1380）：根相对 `path` + 新单段文件名 `name`（不含目录分隔符）；受保护路径需 `confirm:true` */
export interface StrategyWorkspaceRenameBody {
  path: string
  name: string
  confirm?: boolean
}

/** `POST .../files/rename` 响应：200 `{"ok":true,"path": <新根相对路径>}` */
export interface StrategyWorkspaceRenameResponse {
  ok: true
  path: string
}

/** `POST .../files/delete` 请求体（#1315）：受保护 / 破坏性操作需 `confirm:true` */
export interface StrategyWorkspaceDeleteBody {
  path: string
  confirm?: boolean
}

/** `POST .../files/delete` 响应：200 `{"ok":true}`（删除完成后由后续票补充备份元数据） */
export interface StrategyWorkspaceDeleteResponse {
  ok: true
}

/** `GET .../files?path=&show_hidden=0|1` 响应（根目录 / 子目录列表） */
export interface StrategyWorkspaceListResponse {
  path: string
  state: StrategyWorkspaceState
  shortcuts: StrategyWorkspaceShortcut[]
  entries: StrategyWorkspaceEntry[]
}

// ===== 策略文件工作区：操作记录 / 回收站历史 / 恢复（#1316，契约 rest §2.14）=====
/** 备份条目类别：`version` = 覆盖 / 保存前的版本快照；`trash` = 删除进回收站 */
export type StrategyFileBackupKind = 'version' | 'trash'

/** 备份条目状态：`active` 可恢复；`restored` 已恢复；`purged` 已清理 */
export type StrategyFileBackupState = 'active' | 'restored' | 'purged'

/** 审计动作（契约 rest §2.14：save / upload / download / create / delete / move / rename / restore） */
export type StrategyFileAuditAction =
  'save' | 'upload' | 'download' | 'create' | 'delete' | 'move' | 'rename' | 'restore'

/** `GET .../files/trash` 列表项（按 `id` 倒序；时间戳为 epoch 毫秒） */
export interface StrategyWorkspaceTrashItem {
  id: number
  kind: StrategyFileBackupKind
  original_path: string
  size: number
  sha256: string
  actor: string
  action: string
  reason?: string
  created_at: number
  expires_at?: number
  state: StrategyFileBackupState
}

/** `GET .../files/trash` 响应：`{"items": [...]}` */
export interface StrategyWorkspaceTrashResponse {
  items: StrategyWorkspaceTrashItem[]
}

/** `POST .../files/restore` 请求体：`target` 可省略（缺省恢复原路径） */
export interface StrategyWorkspaceRestoreBody {
  backup_id: number
  target?: string
}

/** `POST .../files/restore` 响应：200 `{"ok":true, "path": <恢复后的路径 / 审计标签>}` */
export interface StrategyWorkspaceRestoreResponse {
  ok: true
  path: string
}

/** `GET .../files/audit` 列表项（按 `id` 倒序；`size` / `sha256` 可为 null） */
export interface StrategyWorkspaceAuditItem {
  id: number
  ts: number
  actor: string
  action: StrategyFileAuditAction | string
  path: string
  size: number | null
  sha256: string | null
  result: 'ok' | 'failed'
  reason?: string
}

/** `GET .../files/audit?before_id=&limit=` 响应：`next_cursor` 为下一页 `before_id` 或 null */
export interface StrategyWorkspaceAuditResponse {
  items: StrategyWorkspaceAuditItem[]
  next_cursor: string | null
}

// ===== 策略控制台历史（#1010，契约 rest §2.14「控制台历史」）=====
/** I/O 历史方向：in = 策略输入，out = 策略输出 */
export type StrategyConsoleIoDirection = 'in' | 'out'

/** 单条策略 I/O 历史记录（`id` 单调递增；`ts` 为 UTC epoch 毫秒；`content` 为完整原文） */
export interface StrategyConsoleIoItem {
  id: number
  strategy_id: string
  direction: StrategyConsoleIoDirection
  ts: number
  content: string
}

/** 策略库降级原因（契约 rest §2.14；与 §2.9.8 五码同口径） */
export type StrategyConsoleIoDegradedReason =
  'not_found' | 'schema_mismatch' | 'open_failed' | 'busy' | 'query_failed'

/** 可用响应：`items` 按 `id` 倒序（最新在前），`next_cursor` 为下一页 `before_id` 或 null */
export interface StrategyConsoleIoAvailableResponse {
  available: true
  items: StrategyConsoleIoItem[]
  next_cursor: string | null
}

/** 降级空态响应（策略库缺失 / 版本不符 / 损坏 / 读失败；不重建库、不返回 5xx） */
export interface StrategyConsoleIoUnavailableResponse {
  available: false
  reason: StrategyConsoleIoDegradedReason
}

/** `GET /api/strategies/{id}/console/io` 响应联合（契约 rest §2.14） */
export type StrategyConsoleIoResponse =
  | StrategyConsoleIoAvailableResponse
  | StrategyConsoleIoUnavailableResponse

// ===== 策略控制台输入（#1013，契约 rest §2.14「控制台输入」）=====
/**
 * `POST /api/strategies/{id}/console/input` 请求体（admin）：
 * `content` 原样发送（不 trim、不按换行拆分、不截断）；超单页上限 1 MiB → 400 `input_too_long`。
 */
export interface StrategyConsoleInputBody {
  content: string
}

// MdConfigPayload / MdRtnConfigPayload / MdRtnStatusPayload 已由契约单源（generated）提供，见文件顶部转发

// ===== 系统设置 =====
// 注: 事件通道配置展示/编辑复用 types/mirror.ts 的 ShmConfigView (契约 shm), 不在 api.ts 重复定义
export interface MasterSettingsView {
  single_stop_timeout_sec: number
  cleanup_max_page_count: number
  cleanup_max_page_age_hours: number
  meta_file_size: number
}

export interface WebuiSettingsView {
  server_listen: string
  server_port: number
  token_ttl_sec: number
  refresh_ttl_sec: number
  jwt_secret_set: boolean
  notify_cache_size: number
}

export interface WebuiSettingsUpdateBody {
  token_ttl_sec?: number
  refresh_ttl_sec?: number
  notify_cache_size?: number
}

// ===== 系统监控历史查询（《帧契约：系统监控》§6.1、契约 rest §2.8）=====
// 历史查询走 REST（dzweb 只读打开历史库），不是 WS 领域消息，故类型定义在此而非
// schema/domain-payloads.schema.json（后者只承载 WS 领域载荷）。

/** 历史查询的桶层级（`auto` 由服务端按范围宽度选择，回显实际层级） */
export type SysmonHistoryLevel = 'auto' | 'raw' | 'minute'

/** 历史查询的不可用原因码（与 libs/sysmonstore 的 HistoryAvailability 一一对应） */
export type SysmonHistoryUnavailableReason = 'not_found' | 'schema_mismatch' | 'open_failed'

/** 历史查询的标记 kind（《帧契约：系统监控》§6.1.4） */
export type SysmonHistoryMarkKind = 'sample_gap' | 'restart' | 'clock_jump' | 'unmarked'

/** 一个历史桶的聚合量；该指标在该桶内无有效样本时四值与 n 全为 null（不得用 0 冒充） */
export interface SysmonHistoryPoint {
  ts: number
  min: number | null
  max: number | null
  avg: number | null
  last: number | null
  n: number | null
}

/** 一条历史序列（本版本恒 1 条；数组形状保留以便将来多维度叠加是 additive 扩展） */
export interface SysmonHistorySeries {
  dimension: string
  points: SysmonHistoryPoint[]
}

/** 一条历史标记（事实清单，供图上标记与 tooltip 文案） */
export interface SysmonHistoryMark {
  ts: number
  kind: SysmonHistoryMarkKind
  detail: string
}

/** 序列内一段不连续区间（缺口底纹）；kind 解释原因，unmarked = 缺了但没标记 */
export interface SysmonHistoryGap {
  from: number
  to: number
  kind: SysmonHistoryMarkKind
}

/** 历史库可用时的响应（available=true） */
export interface SysmonHistoryAvailable {
  available: true
  level: Exclude<SysmonHistoryLevel, 'auto'>
  metric: string
  from: number
  to: number
  /** 桶宽（秒）；范围内无任何桶时为 null（无桶即无桶宽，不得猜一个值） */
  interval_sec: number | null
  /** true = 因 max_points 上限窗口前移，from 是实际返回首点的桶时刻 */
  truncated: boolean
  series: SysmonHistorySeries[]
  marks: SysmonHistoryMark[]
  gaps: SysmonHistoryGap[]
}

/** 历史库不可用时的降级响应（available=false；不含任何数据字段） */
export interface SysmonHistoryUnavailable {
  available: false
  reason: SysmonHistoryUnavailableReason
}

export type SysmonHistoryResponse = SysmonHistoryAvailable | SysmonHistoryUnavailable

/** 历史查询参数（《帧契约：系统监控》§6.1；除 metric 外均可选） */
export interface SysmonHistoryQueryParams {
  metric?: string
  /** 维度指标必填、标量指标必须省略 */
  dimension?: string
  from?: number
  to?: number
  level?: SysmonHistoryLevel
  max_points?: number
}
