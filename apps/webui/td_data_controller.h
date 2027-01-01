#ifndef DZTRADER_WEBUI_TD_DATA_CONTROLLER_H_
#define DZTRADER_WEBUI_TD_DATA_CONTROLLER_H_

#include <drogon/HttpController.h>

#include <dztrader/shm/order_id_meta.h>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "controller_base.h"
#include "repository.h"
#include "td_account_registry.h"
#include "td_domain_service.h"
#include "td_orders_query.h"
#include "td_positions_query.h"
#include "td_trading_accounts_query.h"
#include "td_transfers_query.h"

#include "process_mirror.h"
#include "shm_writer.h"
#include "td_session_guard.h"
#include "td_status_domain_service.h"
#include "td_trades_query.h"

namespace dztrader::webui {

/// 交易数据 REST（契约 rest §2.9）：委托列表 `GET /api/td/orders` + 成交列表
/// `GET /api/td/trades` + 持仓列表 `GET /api/td/positions` + 资金列表
/// `GET /api/td/trading_accounts` + 统计 `GET /api/td/stats` + 合规统计
/// `GET /api/td/risk/stats`。
///
/// 委托/成交/持仓/资金四个**实时列表**（ADR 0079 决策 2、契约 rest §2.9.1）：
/// - 委托/成交 = 在线（Ready）账户 + 当前交易日（由 `TdDomainService` 解析）；
/// - 持仓/资金 = **仪表盘账户范围** + 各账户锚点日（锚点日由查询对象自己从库里取，
///   ADR 0046）。#792 / ADR 0079 Amend：账户范围与交易账户页完全同源——账户注册表 ∪ 各网关
///   配置镜像，再与已注册的交易网关进程求交，**不看启用状态、不看会话状态、不看进程是否
///   运行**（已登出 / 网关进程未运行的账户照样返回）。范围由
///   {@link dashboard_account_scope} 单点决定；信封 `online_accounts` 仍是 Ready 集合
///   （契约 §2.9.2：字段语义不变）。登出不再清行、删除账户才移除（#792）。
/// - 历史数据一律由交易数据页按交易日直查（ADR 0079 决策 1/3）。记录一律只读直查交易库
///   （ADR 0043），不读镜像、不走帧。降级（§2.9.8）由查询对象返回 200 + `available:false`，
///   controller 不加自己的错误码。
///
/// 统计（§2.9.5）：读 dzweb 内存计数器（`TdDomainService::stats_body()`），不直查库、
/// 不接受 `accounts` 过滤；未装配 / 未就绪 → 200 `{"available":false,"reason":"not_ready"}`。
///
/// 合规统计（§2.9.14）：读 `td_status` 镜像里的 `ext.compliance`——它同样是**进程内状态
/// 计数器**（td 会话内维护，库里没有独立表），因此与「记录一律直查交易库」不矛盾：
/// ADR 0043 禁止的是保留委托/成交等**记录镜像**；计数器是允许持有的状态（ADR 0070
/// 决策 3：合规计数按报文数、与 §2.9.5 的父单计数器并存），而 `td_status` 镜像是既有
/// WS 状态通道（契约 td-status §3），不是新增记录镜像。
///
/// 历史直查辅助端点（契约 rest §2.9.16）：`GET /api/td/history/days`（交易库中有数据的交易日，
/// 降序）与 `GET /api/td/history/accounts`（交易库中出现过的账户，升序，带 `deleted` /
/// 展示名）。二者纯只读、无请求参数、不依赖在线集合与行情库，供交易数据页的历史视图使用。
///
/// 结算单归档（#739 新增；契约 rest §2.9.17）：`GET /api/td/settlement_statements`
/// 返回该账户某交易日（缺省 = 该账户最近有记录的一日）的结算单原文（纯文本
/// `text/plain; charset=utf-8`）；无记录 → 404，交易库不可读 → §2.9.8 降级体。
/// 只读交易库、不读行情库、不返回 5xx。
///
/// 写端点：`POST /api/td/trading_accounts/{account_id}/refresh`（§2.9.11，任意已认证用户）
/// 读注册表 + 进程镜像做预检，`POST /api/td/trading_accounts/refresh_all`（同节）则对全部
/// 在线账户逐个下发、离线账户跳过；两者都经 `ShmWriter` 写 `dztrader::FRAME_TD_REFRESH_REQ`
/// （fire-and-forget）；
/// `POST /api/td/orders`（§2.9.12，仅 admin）同一套账户在线预检，再从跨进程共享计数器取
/// `order_id` 并经 `ShmWriter` 写 `dztrader::FRAME_TD_ORDER_REQ`（basic 帧，契约 td-order）；
/// `POST /api/td/orders/{order_id}/cancel`（§2.9.13，仅 admin）同一套账户在线预检，写
/// `dztrader::FRAME_TD_ORDER_CANCEL_REQ`（basic 帧，复用既有 `order_id`，不分配编号）。
/// `POST /api/td/accounts/{account_id}/password`（§2.9.18，仅 admin）同一套账户在线预检，
/// 分配正整数 `request_id` 并经 `ShmWriter` 写 `dztrader::FRAME_TD_PASSWORD_UPDATE_REQ`
/// （JSON ext 帧，契约 td-account-ops；结果经 WS `td_password_update_rsp` 异步到达）。
/// `POST /api/td/accounts/{account_id}/transfer`（§2.9.19，仅 admin）同一套账户在线预检，
/// 分配正整数 `request_id` 并经 `ShmWriter` 写 `dztrader::FRAME_TD_TRANSFER_REQ`
/// （JSON ext 帧，契约 td-account-ops；结果经 WS `td_transfer_rsp` / `td_transfer_rtn`
/// 异步到达）。
/// `POST /api/td/accounts/{account_id}/bank-balance`（§2.9.21，仅 admin）同一套账户在线预检，
/// 每账户单在途（已有在途 → 409 `bank_balance_busy`），分配正整数 `request_id` 并经
/// `ShmWriter` 写 `dztrader::FRAME_TD_BANK_BALANCE_REQ`（JSON ext 帧，契约 td-account-ops；结果经
/// WS `td_bank_balance_rsp` 异步到达；在途占用由 RSP 或 10 秒超时清除）。
///
/// 线程：drogon 固定单 IO 线程且查询为同步只读 + 200ms busy_timeout（§2.9），
/// 与 SysmonCtrl 的历史查询同型；无共享可变状态。
class TdCtrl : public drogon::HttpController<TdCtrl, false>, public ControllerBase {
public:
    /// @param repo 用户数据源（认证在 JWT advice 层；读端点不做角色判断）
    /// @param domain TD 数据域服务（在线账户集合 / 当前交易日 / 统计计数器）
    /// @param orders 委托列表只读查询
    /// @param trades 成交列表只读查询
    /// @param positions 持仓列表只读查询
    /// @param trading_accounts 资金列表只读查询（不分页，契约 rest §2.9.2）
    /// @param registry 账户注册表（写端点的网关/账户解析与账户在线守卫；**同时是持仓/资金
    ///        实时列表的账户范围来源**——#792 起读它的（已被 `main` 按已注册网关 prune 的）
    ///        投影，与交易账户页同源）。nullptr = 未装配 → 该范围回退到在线（Ready）集合
    ///        （与注册表不可用时同一降级口径）
    /// @param process_mirror 进程镜像（写端点预检：网关是否已注册且 Running；手工下单
    ///        `strategy_id` 大小写规范化：按 ASCII 小写匹配 `category=="strategy"` 的已注册
    ///        策略条目并取注册表规范 ID，未命中 / 未装配 / 不可用保持原样，见
    ///        {@link place_order}；**不参与**持仓/资金的范围判定——网关移除时由 `main`
    ///        prune 注册表投影，见 {@link dashboard_account_scope}）。nullptr = 未装配 →
    ///        写端点预检降级
    /// @param shm_writer 事件通道写入（刷新端点写 `TD_REFRESH_REQ`、下单端点写
    ///        `TD_ORDER_REQ`、撤单端点写 `TD_ORDER_CANCEL_REQ`、批量撤单写
    ///        `TD_BATCH_CANCEL_REQ`、改密端点写 `TD_PASSWORD_UPDATE_REQ`、转账端点写
    ///        `TD_TRANSFER_REQ`、银行余额查询端点写 `TD_BANK_BALANCE_REQ`；nullptr = 未装配
    ///        → 503）
    /// @param order_id_meta 跨进程共享委托编号计数器（下单端点分配 `order_id`；nullptr =
    ///        未装配/打开失败 → 下单端点 503 `shm writer not available`，**不降级本地分配**）
    /// @param status_domain 交易网关细状态领域服务（合规统计端点读 `td_status` 镜像里的
    ///        `ext.compliance`，契约 td-status §2.3 / rest §2.9.14；nullptr = 未装配 →
    ///        该端点返回 200 `not_ready` 降级，与 `/api/td/stats` 同语义）
    /// @param transfers 转账流水只读查询（`GET /api/td/transfers`，契约 rest §2.9.20；
    ///        nullptr = 未装配 → 该端点返回 200 `{"available":false,"reason":"query_failed"}`
    ///        降级，与 `get_trades` 同口径）
    TdCtrl(std::shared_ptr<Repository> repo,
           std::shared_ptr<TdDomainService> domain,
           std::shared_ptr<TdOrdersQuery> orders,
           std::shared_ptr<TdTradesQuery> trades,
           std::shared_ptr<TdPositionsQuery> positions,
           std::shared_ptr<TdTradingAccountsQuery> trading_accounts,
           std::shared_ptr<TdAccountRegistry> registry = nullptr,
           std::shared_ptr<ProcessMirror> process_mirror = nullptr,
           std::shared_ptr<ShmWriter> shm_writer = nullptr,
           std::shared_ptr<shm::OrderIdMeta> order_id_meta = nullptr,
           std::shared_ptr<TdStatusDomainService> status_domain = nullptr,
           std::shared_ptr<TdTransfersQuery> transfers = nullptr)
        : ControllerBase(std::move(repo)),
          domain_(std::move(domain)),
          orders_(std::move(orders)),
          trades_(std::move(trades)),
          positions_(std::move(positions)),
          trading_accounts_(std::move(trading_accounts)),
          registry_(std::move(registry)),
          process_mirror_(std::move(process_mirror)),
          shm_writer_(std::move(shm_writer)),
          order_id_meta_(std::move(order_id_meta)),
          status_domain_(std::move(status_domain)),
          transfers_(std::move(transfers)) {}

    METHOD_LIST_BEGIN
    ADD_METHOD_TO(TdCtrl::get_orders, "/api/td/orders", drogon::Get);
    ADD_METHOD_TO(TdCtrl::get_trades, "/api/td/trades", drogon::Get);
    ADD_METHOD_TO(TdCtrl::get_transfers, "/api/td/transfers", drogon::Get);
    ADD_METHOD_TO(TdCtrl::get_positions, "/api/td/positions", drogon::Get);
    ADD_METHOD_TO(TdCtrl::get_trading_accounts, "/api/td/trading_accounts", drogon::Get);
    ADD_METHOD_TO(TdCtrl::get_stats, "/api/td/stats", drogon::Get);
    ADD_METHOD_TO(TdCtrl::get_risk_stats, "/api/td/risk/stats", drogon::Get);
    ADD_METHOD_TO(TdCtrl::get_history_days, "/api/td/history/days", drogon::Get);
    ADD_METHOD_TO(TdCtrl::get_history_accounts, "/api/td/history/accounts", drogon::Get);
    ADD_METHOD_TO(TdCtrl::get_settlement_statements, "/api/td/settlement_statements", drogon::Get);
    ADD_METHOD_TO(TdCtrl::refresh_trading_account,
                  "/api/td/trading_accounts/{1}/refresh",
                  drogon::Post);
    ADD_METHOD_TO(TdCtrl::refresh_all_trading_accounts,
                  "/api/td/trading_accounts/refresh_all",
                  drogon::Post);
    ADD_METHOD_TO(TdCtrl::place_order, "/api/td/orders", drogon::Post);
    ADD_METHOD_TO(TdCtrl::cancel_order, "/api/td/orders/{1}/cancel", drogon::Post);
    ADD_METHOD_TO(TdCtrl::batch_cancel, "/api/td/orders/batch_cancel", drogon::Post);
    ADD_METHOD_TO(TdCtrl::change_password, "/api/td/accounts/{1}/password", drogon::Post);
    ADD_METHOD_TO(TdCtrl::transfer, "/api/td/accounts/{1}/transfer", drogon::Post);
    ADD_METHOD_TO(TdCtrl::bank_balance, "/api/td/accounts/{1}/bank-balance", drogon::Post);
    METHOD_LIST_END

    /// GET `/api/td/orders`：参数 `limit`（默认 200，1..1000）、`cursor`、`accounts`（逗号）。
    /// 参数非法 / 游标非法或作用域不符 → 400 `{"error":"bad request"}`；
    /// 列表可用/降级 → 200（降级体 `{"available":false,"reason":<code>}`，契约 §2.9.8）。
    void get_orders(const drogon::HttpRequestPtr& req,
                    std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// GET `/api/td/trades`：参数与 `get_orders` 完全同构（`limit`/`cursor`/`accounts`）。
    /// 参数非法 / 游标非法或作用域不符 → 400 `{"error":"bad request"}`；
    /// 列表可用/降级 → 200（降级体 `{"available":false,"reason":<code>}`，契约 §2.9.8）。
    void get_trades(const drogon::HttpRequestPtr& req,
                    std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// GET `/api/td/transfers`（契约 rest §2.9.20）：转账流水列表。
    /// 参数 `limit`/`cursor`/`accounts`/`date` 与 `get_trades` 同构；`accounts` 缺省 =
    /// 全部账户（含离线/已删除），不与在线集合求交；缺省 `date` = 当前交易日（无在线账户
    /// 时 `trading_day:null` + 空 items，仍探测交易库可用性）；指定 `date` = 该日历史直查。
    /// 参数非法 / 游标非法或作用域不符 → 400 `{"error":"bad request"}`；
    /// 列表可用/降级 → 200（降级体契约 §2.9.8，无 `market_reason`——不读行情库）。
    void get_transfers(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// GET `/api/td/positions`：参数与 `get_orders` 同构（`limit`/`cursor`/`accounts`）、
    /// 缺省 `date` 时账户范围 = **仪表盘账户范围**（#792：与交易账户页同源，见
    /// {@link dashboard_account_scope}；委托/成交/统计仍为在线口径），游标坐标是
    /// `(account_id, instrument_id, direction)` 升序（契约 §2.9.1/§2.9.2）。
    /// 参数非法 / 游标非法或作用域不符 → 400；列表可用/降级 → 200（契约 §2.9.8）。
    void get_positions(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// GET `/api/td/trading_accounts`：**只接受 `accounts` 与可选 `date`**（`limit`/`cursor`
    /// 被忽略，契约 §2.9.2：资金不分页、`next_cursor` 恒 null）；缺省 `date` 时账户范围 =
    /// **仪表盘账户范围**（同 {@link dashboard_account_scope}，含未登录 / 网关未运行账户），
    /// 按各账户锚点日取行，无记录账户返回 `has_data:false` 占位行（契约 §2.9.4）；指定
    /// `date` 时按该交易日直查、不与任何集合求交、只返回该日有行的账户。参数非法（含
    /// `date`）→ 400；可用/降级 → 200（§2.9.8）。
    void get_trading_accounts(const drogon::HttpRequestPtr& req,
                              std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// GET `/api/td/stats`：**忽略全部 query 参数**（stats 不接受 accounts/limit/cursor，
    /// 契约 §2.9.5；传了也不 400）。未装配 / 未就绪 → 200 `not_ready`，不返回 5xx
    /// （§2.9.8 精神）。
    void get_stats(const drogon::HttpRequestPtr& req,
                   std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// GET `/api/td/risk/stats`（契约 rest §2.9.14 / ADR 0070 决策 3）：合规统计。
    ///
    /// 口径 = **在线（Ready）账户 + 该账户最近一帧状态里的当日合规计数**（按柜台报文数
    /// 计，一个 leg 算一笔），与 `/api/td/stats` 的父单口径 `total_orders` **并存不复用**：
    /// 两个数字不同是正常的，UI 必须标注口径（ADR 0070 决策 3）。
    ///
    /// 数据源是 `TdStatusDomainService` 的 `td_status` 镜像（td 在每笔报/撤单后重推状态帧，
    /// 计数在 `ext.compliance`）；**不查库**——计数是进程内状态，库里没有独立表。
    /// 账户状态帧的 `date` 与当前交易日不一致（上一交易日残留）→ 不计入，避免把昨天的
    /// 计数当成今天的。没有状态帧 / 老网关无该字段的账户**不出现在 `accounts` 里**，
    /// 不用 0 冒充数据（前端据此显示占位）。
    ///
    /// 未装配 domain / status_domain → 200 `{"available":false,"reason":"not_ready"}`。
    void get_risk_stats(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// GET `/api/td/history/days`（契约 rest §2.9.16）：交易库中有数据的交易日列表（降序）。
    ///
    /// 无请求参数、不读行情库、不走 WS；`trading_day` = 当前交易日（§2.9.1，无在线账户 null）。
    /// 交易库不可读 → 200 降级（§2.9.8 五码）；库可读但无数据 → `available:true` + 空数组。
    /// 装配缺失（`orders_` 未注入，交易库路径来源缺失）→ 200 `query_failed` 降级，不 5xx。
    void get_history_days(const drogon::HttpRequestPtr& req,
                          std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// GET `/api/td/history/accounts`（契约 rest §2.9.16）：交易库中出现过的账户（升序），
    /// 带 `deleted`（不在账户注册表 = 已删除）与展示名（注册表有则给、无则空串由前端回落）。
    ///
    /// 降级：交易库不可读 → §2.9.8 五码；注册表未装配 / 不可用 → `no_gateway_snapshot`
    /// （此时 `deleted` 不可信，不伪造空数组或 `deleted:false`）。
    void get_history_accounts(const drogon::HttpRequestPtr& req,
                              std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// GET `/api/td/settlement_statements`（#739 新增；契约 rest §2.9.17）：结算单归档原文。
    ///
    /// 参数：`account_id` 必填非空（缺失 / 空串 → 400 `{"error":"bad request"}`）；
    /// `date` 可选，空串等价缺省，非空必须是合法 8 位日历日（否则同样 400）。
    /// 缺省 `date` = 该账户最近有结算单记录的交易日的原文（`ORDER BY date DESC LIMIT 1`）；
    /// 指定 `date` 时按 `(account_id, date)` 精确取行（参数绑定，不拼 SQL）。
    ///
    /// 命中 → 200 `text/plain; charset=utf-8` + 原文（不 JSON 包装、不解析、不结构化）；
    /// 该账户无记录 → 404 `{"error":"not found"}`（库可读，不是降级）；
    /// 交易库不可读 → 200 降级体（只有 available/reason 两键，§2.9.8 五码）。
    /// `orders_` 未装配（交易库路径来源缺失）→ 200 `query_failed` 降级，不 5xx。
    void get_settlement_statements(const drogon::HttpRequestPtr& req,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// POST `/api/td/trading_accounts/{account_id}/refresh`（契约 rest §2.9.11）：
    /// 手动刷新单账户资金快照（任意已认证用户，非 admin）→ `dztrader::FRAME_TD_REFRESH_REQ`。
    /// 预检：注册表解析（404）→ 网关已注册且 Running（409）→ 账户在线 Ready（409）
    /// → 写通道（503）；预检失败不写帧。200 `{"ok":true}` 只表示已写入事件通道。
    void refresh_trading_account(const drogon::HttpRequestPtr& req,
                                 std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                 const std::string& account_id);

    /// POST `/api/td/trading_accounts/refresh_all`（契约 rest §2.9.11）：手动刷新**全部在线
    /// （Ready）账户**的资金快照（任意已认证用户，非 admin）→ 每个在线账户各写一帧
    /// `dztrader::FRAME_TD_REFRESH_REQ`（payload 带该账户 `account_id`，`request_id` 固定 0，
    /// fire-and-forget）。
    ///
    /// 预检：domain 装配（503 `td domain unavailable`）→ 写通道不可用（未装配或未就绪）→
    /// 503 `shm writer not available`。**不做**注册表解析与网关 Running 预检：写帧对象 =
    /// dzweb 在线集合，在线即代表网关会话存在（同节「全部账户入口」预检 2）；离线账户不写
    /// 帧、不报错。
    ///
    /// 响应：200 `{"ok":true,"requested":N,"skipped":M}`——`requested` = 写帧成功数、
    /// `skipped` = 注册表已配置但不在线的账户数（注册表不可用 → 0，不猜测）；部分写帧失败
    /// 仍 200 并附 `failed`；在线集合非空但全部写帧失败 → 503 `shm write failed`；在线集合
    /// 为空 → 200 `requested:0`。响应只表示已写入事件通道，不返回资金数据、不等待查询完成。
    void refresh_all_trading_accounts(
        const drogon::HttpRequestPtr& req,
        std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// POST `/api/td/orders`（契约 rest §2.9.12）：手工下单（**仅 admin**），只发限价单。
    /// body `{account_id, instrument_id, direction, position_effect, price, volume,
    /// strategy_id?}`。`strategy_id` 规则见契约 rest §2.9.12「`strategy_id` 规则」与
    /// ADR 0100：缺省 → 保留值 `/manual`（`dztrader::platform::STRATEGY_ID_MANUAL`）；显式空串 →
    /// 保留值
    /// `/external`（`dztrader::platform::STRATEGY_ID_EXTERNAL`，历史空归属行改价重报原样透传，#801）；
    /// 非空输入只允许精确 `/manual` 作为保留值（大小写敏感，拒绝 `/external`、`/sync`
    /// 及其他任何 `/` 开头值），其余必须通过共享策略 ID 命名规则
    /// （`platform::validate_strategy_id`：1–63 字节 / 字符 / 分段 / Windows 设备名 /
    /// 系统保留名或前缀）。语义非法 → 400 `{"error":"invalid strategy id",
    /// "code":"invalid_strategy_id"}`；非 string 属请求体形状错误（400 `bad request`
    /// 不带 code）；形状错误优先于 `strategy_id` 语义错误。非保留合法值按 ASCII 小写
    /// 匹配进程镜像的已注册策略（`category=="strategy"`，`platform::is_strategy_process_config`
    /// 唯一判据），唯一命中时以注册表规范 ID 写入帧与日志，未命中保持原样；规范化前已
    /// 完成语法校验，不会因大小写命中接受非法字符；保留值不做匹配。
    /// 预检：admin(403 `admin_required`) → body/字段与 `strategy_id` 语义（400 /
    /// 400+`invalid_strategy_id`）→ 装配(503 `td domain unavailable`) → 账户在线守卫
    /// （404/409/503，与刷新端点同一实现）→ 委托编号分配（`order_id_meta_` 未装配 →
    /// 503 `shm writer not available`，不分配）→ 写帧(503 `shm write failed`)。预检 1–5
    /// 失败不写帧且不消耗 `order_id`；写帧失败时 `order_id` 已消耗、不回收（计数器只增不减，
    /// 空洞无害）。成功 200 `{"ok":true,"order_id":…}` 只表示已写入事件通道，柜台接受 / 拒绝
    /// 经 WS `td_order_report` 异步到达。
    void place_order(const drogon::HttpRequestPtr& req,
                     std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// POST `/api/td/orders/{order_id}/cancel`（契约 rest §2.9.13）：手工撤单（**仅 admin**）。
    /// 路径 `order_id` = 既有平台委托编号（正整数，不分配新编号）；body `{account_id}`。
    /// 预检：admin(403 `admin_required`) → 路径/body(400) → 账户在线守卫（404/409/503，与
    /// 下单/刷新端点同一实现）→ 写帧(503)。成功 200 `{"ok":true}` 只表示已写入事件通道，
    /// 结果经 WS `td_order_report` 状态转已撤异步到达（**无独立确认帧**）；不查库、不校验
    /// 委托存在与归属（未知编号与没有撤单定位上下文的委托由 td 本地失败，
    /// 契约 §2.9.13「不可撤 / 未知委托编号」）。
    void cancel_order(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                      const std::string& order_id);

    /// POST `/api/td/orders/batch_cancel`（契约 rest §2.9.15）：批量撤单（**仅 admin**）。
    ///
    /// body `{account_id, instrument_id?}`——范围**按条件**（账户 + 可选合约）而非勾选的
    /// 编号集合（合规文档 5.5.2 条；UI 留证入口见 ADR 0070 决策 4）；`instrument_id`
    /// 缺省/空串 = 该账户全部可撤委托。
    ///
    /// **与相邻写端点的形态差异**（重要）：本端点**同步等待** td 的计数响应
    /// （`dztrader::FRAME_TD_BATCH_CANCEL_RSP`），不是 fire-and-forget。原因是留证物要求
    /// 「已受理 n 笔 / 已跳过 m 笔」，而「跳过」的判据只在 td 进程内（leg 终态的唯一真相源）。
    /// 因此在途登记 + 超时兜底在 `BatchCancelService`（经 `domain_` 取）。
    ///
    /// 预检：admin(403 `admin_required`) → body(400) → 装配(503) → 账户在线守卫
    /// （404/409/503，与下单/撤单端点同一实现）→ 写帧(503)。
    /// 响应：200 `{matched, accepted, skipped, failed, leg_failed}`；
    /// RSP 带 error_id → 502；等不到 RSP → 504（**结果不明**，前端不得自动重试）。
    void batch_cancel(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// POST `/api/td/accounts/{account_id}/password`（契约 rest §2.9.18）：交易账户改密
    /// （**仅 admin**），写 `dztrader::FRAME_TD_PASSWORD_UPDATE_REQ`（契约 td-account-ops）。
    ///
    /// 请求体 `{password_type, old_password, new_password, currency_id?}`：
    /// - `password_type` ∈ {`"U"`, `"A"`}；`old_password`/`new_password` 必填、非空且
    ///   ≤ 40 字节（CTP `TThostFtdcPasswordType[41]`）；**不套用** WebUI 用户口令的 12 位
    ///   最小长度策略。`"A"` 时 `currency_id` 必填、非空且 ≤ 3 字节
    ///   （`TThostFtdcCurrencyIDType[4]`）；`"U"` 时忽略（帧内恒为空串）。未知字段忽略；
    ///   不写账户币种配置。超长一律 400，不静默截断。
    /// - 密码值不进日志、响应体与错误文案。
    ///
    /// 预检（失败不写帧）：admin(403 `admin_required`) → 请求体(400 `bad request` 不带
    /// code) → 装配(503 `td domain unavailable`) → 账户在线守卫（404/409/503，与其余写端点
    /// 同一实现；`trading_paused` 不阻止改密）→ 分配正整数 `request_id` → 写帧(503
    /// `shm write failed`)。成功 200 `{"ok":true,"request_id":N}` 只表示已写入事件通道；
    /// 柜台结果经 WS `td_password_update_rsp` 异步到达（按 `request_id` 关联）。
    void change_password(const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                         const std::string& account_id);

    /// POST `/api/td/accounts/{account_id}/transfer`（契约 rest §2.9.19）：交易账户出入金
    /// （**仅 admin**），写 `dztrader::FRAME_TD_TRANSFER_REQ`（契约 td-account-ops）。
    ///
    /// 请求体 `{direction, amount, bank_id, bank_account, bank_password, future_password,
    /// currency_id?, cust_type?}`：
    /// - `direction` ∈ {`"in"`(入金), `"out"`(出金)} → 帧 `trade_code` = `"202001"` / `"202002"`；
    /// - `amount` 必须为有限数字且 > 0、最多两位小数（不静默截断/舍入）；
    /// - `bank_id` 非空且 ≤ 3 字节（`TThostFtdcBankIDType[4]`）；`bank_account` /
    ///   `bank_password` / `future_password` 非空且 ≤ 40 字节；
    /// - `currency_id` 可选，缺省 `"CNY"`，给出时必须非空且 ≤ 3 字节
    ///   （`TThostFtdcCurrencyIDType[4]`）；`cust_type` 可选，缺省 0，仅 0（个人）/ 1（机构），
    ///   必须为 JSON 整数。未知字段忽略；路径 `account_id` 为准（body 同名忽略）；超长一律
    ///   400，不静默截断。
    /// - 密码值不进日志、响应体与错误文案。
    ///
    /// 预检（失败不写帧）：admin(403 `admin_required`) → 请求体(400 `bad request` 不带
    /// code) → 装配(503 `td domain unavailable`) → 账户在线守卫（404/409/503，与其余写端点
    /// 同一实现；`trading_paused` 不阻止转账）→ 分配正整数 `request_id` → 写帧(503
    /// `shm write failed`)。成功 200 `{"ok":true,"request_id":N}` 只表示已写入事件通道；
    /// 银行结果经 WS `td_transfer_rsp`（失败通道）/ `td_transfer_rtn`（银行最终结果）异步到达。
    void transfer(const drogon::HttpRequestPtr& req,
                  std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                  const std::string& account_id);

    /// POST `/api/td/accounts/{account_id}/bank-balance`（契约 rest §2.9.21）：交易账户
    /// 银行余额查询（**仅 admin**），写 `dztrader::FRAME_TD_BANK_BALANCE_REQ`（契约
    /// td-account-ops）。
    ///
    /// 请求体 `{bank_id, bank_account, bank_password, future_password, currency_id?,
    /// cust_type?}`（无金额/方向字段）：
    /// - `bank_id` 非空且 ≤ 3 字节（`TThostFtdcBankIDType[4]`）；`bank_account` /
    ///   `bank_password` / `future_password` 非空且 ≤ 40 字节；
    /// - `currency_id` 可选，缺省 `"CNY"`，给出时必须非空且 ≤ 3 字节
    ///   （`TThostFtdcCurrencyIDType[4]`）；`cust_type` 可选，缺省 0，仅 0（个人）/ 1（机构），
    ///   必须为 JSON 整数。未知字段（含 `account_id`/`request_id`/金额/方向）忽略；路径
    ///   `account_id` 为准；超长一律 400，不静默截断。
    /// - 密码值不进日志、响应体与错误文案。
    ///
    /// 预检（失败不写帧）：admin(403 `admin_required`) → 请求体(400 `bad request` 不带
    /// code) → 装配(503 `td domain unavailable`) → 账户在线守卫（404/409/503，与其余写端点
    /// 同一实现；`trading_paused` 不阻止查询）→ 每账户单在途（已有在途 → 409
    /// `{"error":"bank balance query in progress","code":"bank_balance_busy"}`）→ 分配正整数
    /// `request_id` → 写帧（失败释放在途占用并 503 `shm write failed`）。成功 200
    /// `{"ok":true,"request_id":N}` 只表示已写入事件通道；柜台结果经 WS `td_bank_balance_rsp`
    /// 异步到达（按 `request_id` 关联）。在途占用仅由该账户的 RSP（`request_id` 与在途值匹配；
    /// `request_id=0` 的无法关联结果不清占用）或 10 秒超时清除。
    void bank_balance(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                      const std::string& account_id);

private:
    /// **持仓/资金实时列表账户范围的唯一决定点**（#792 / ADR 0079 Amend：与交易账户页
    /// 完全同源）。
    ///
    /// 口径 = 账户注册表 ∪ 各网关配置镜像，再与**已注册的交易网关进程**求交——三者由注册表
    /// 投影一次给出：`TdConfigDomainService` 按 `RTN_TD_CONFIG` 整网关 reconcile，
    /// `main` 在 `RTN_PROCESS_CONFIG` 到达时 `prune_gateways_not_in(dztd_*)`（存在即可，
    /// **不看 state 是否 Running**）。端点只读该投影，**不在请求路径上重做求交**（同一事实
    /// 两份定义；两份来源在启动窗口里会给出不同答案）。不看启用状态、不看会话状态、不看进程
    /// 是否运行——已登出 / 网关进程未运行的账户照样在范围内。
    ///
    /// 注册表不可用（未装配 / 未收到配置帧且启动恢复为空）→ 回退在线（Ready）集合：不拿
    /// 不可信的空投影宣告「没有账户」，与交易账户页的降级口径一致。
    ///
    /// @return account_id 升序（`entries()` 本身有序 → 结果有序、无重复）
    [[nodiscard]] std::vector<std::string> dashboard_account_scope() const;

    /// 写通道是否可用：`ShmWriter` 已装配**且**底层 writer 已打开（`is_ready()`）。
    ///
    /// **单源条件**：§2.9.11 单账户入口（作为账户在线守卫的 `writer_ready` 入参，经
    /// {@link check_account_online}）与全部账户入口（写通道不可用 → 503）共用同一谓词，
    /// 避免同一判定在 handler 里出现第三份；错误体仍由 `td_account_online_guard_error` 单源给出。
    [[nodiscard]] bool write_channel_ready() const;

    /// 账户在线守卫失败 → 记日志 + 构造错误响应（状态码 / `error` / 可选 `code`）。
    /// **唯一实现**：各交易写端点（§2.9.11–§2.9.13 / §2.9.15 / §2.9.18 / §2.9.19）共用，
    /// 各写一份会让日志级别与错误体迟早分叉（守卫本身共用还不够，回应也要共用）。
    /// @param action 日志 prose 前缀（如 `td place order rejected`），保持各端点可辨识
    /// @param account_id 日志上下文
    /// @return nullptr = 守卫通过（无可回应）
    static drogon::HttpResponsePtr account_online_guard_error_response(
        TdAccountOnlineGuard guard, std::string_view action, const std::string& account_id);

    /// 账户在线守卫的**调用 + 失败回应**（各交易写端点共用）：返回 nullptr = 通过。
    /// 把「查在线集合 → 纯函数判定 → 错误映射」串在这里，避免各 handler 各抄一遍同形块
    /// （守卫本身与错误映射的唯一实现在 `td_session_guard.h`）。
    /// 前置：`domain_` 非空（调用方先判装配）。
    /// @param action 日志 prose 前缀（如 `td cancel order rejected`），保持各端点可辨识
    drogon::HttpResponsePtr check_account_online(std::string_view account_id,
                                                 std::string_view action);

    std::shared_ptr<TdDomainService> domain_;
    std::shared_ptr<TdOrdersQuery> orders_;
    std::shared_ptr<TdTradesQuery> trades_;
    std::shared_ptr<TdPositionsQuery> positions_;
    std::shared_ptr<TdTradingAccountsQuery> trading_accounts_;
    /// 账户注册表：写端点预检 + **持仓/资金实时范围来源**（{@link dashboard_account_scope}）。
    std::shared_ptr<TdAccountRegistry> registry_;
    /// 进程镜像：写端点 Running 预检（不参与持仓/资金范围判定）。
    std::shared_ptr<ProcessMirror> process_mirror_;
    std::shared_ptr<ShmWriter> shm_writer_;
    std::shared_ptr<shm::OrderIdMeta> order_id_meta_;
    /// 细状态领域服务（合规统计端点读 td_status 镜像；见 ctor 注释）。
    std::shared_ptr<TdStatusDomainService> status_domain_;
    /// 转账流水只读查询（`GET /api/td/transfers`，契约 rest §2.9.20）。
    std::shared_ptr<TdTransfersQuery> transfers_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_TD_DATA_CONTROLLER_H_
