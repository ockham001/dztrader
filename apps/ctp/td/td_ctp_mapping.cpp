#include "td/td_ctp_mapping.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <string_view>

#include <nlohmann/json.hpp>

#include <dztrader/core/encoding.h>     // to_utf8_from_gbk
#include <dztrader/core/exchange.h>     // is_cn_futures（instrument_id 命名空间判定）
#include <dztrader/core/string_util.h>  // copy_string
#include <dztrader/date_time/date.h>    // Date

#include "td/td_position.h"  // parse_exchange_id (拆单交易所白名单, #578)

namespace dztrader::ctp {

// ============================================================================
// 内部辅助: CTP 字符串 -> DZ 字段 (带截断保护)
// ============================================================================

namespace {

/// 安全拷贝 CTP 字符串到 DZ 字段. 源为空指针时写空串.
template <size_t N>
void copy_to_dz(char (&dest)[N], const char* src) noexcept {
    copy_string(dest, src, /*truncate=*/true);
}

}  // namespace

// ============================================================================
// 账户身份字段 (ADR 0056)
// ============================================================================

void fill_account_id(char* field, std::size_t capacity, const std::string& account_id) noexcept {
    // 非截断模式：容量由配置校验（account_id ≤12 字节）保证；万一越界写空串让柜台拒绝
    // 登录 / 撤单，而不是截断成一个可能存在的其他账户（ADR 0056 / 契约 td-config §2.3）。
    (void)copy_string(field, capacity, account_id.c_str(), /*truncate=*/false);
}

// ============================================================================
// parse_ctp_time: "HH:MM:SS" -> 距午夜秒数 (dztrader::Time)
// ============================================================================

dztrader::Time parse_ctp_time(const char* hh_mm_ss) noexcept {
    if (hh_mm_ss == nullptr || hh_mm_ss[0] == '\0') {
        return dztrader::Time::INVALID;
    }
    // 严格 "HH:MM:SS" 格式, 长度必须 8
    if (std::strlen(hh_mm_ss) != 8) {
        return dztrader::Time::INVALID;
    }
    if (hh_mm_ss[2] != ':' || hh_mm_ss[5] != ':') {
        return dztrader::Time::INVALID;
    }
    for (int i : {0, 1, 3, 4, 6, 7}) {
        if (hh_mm_ss[i] < '0' || hh_mm_ss[i] > '9') {
            return dztrader::Time::INVALID;
        }
    }

    int32_t hh = (hh_mm_ss[0] - '0') * 10 + (hh_mm_ss[1] - '0');
    int32_t mm = (hh_mm_ss[3] - '0') * 10 + (hh_mm_ss[4] - '0');
    int32_t ss = (hh_mm_ss[6] - '0') * 10 + (hh_mm_ss[7] - '0');

    if (hh >= 24 || mm >= 60 || ss >= 60) {
        return dztrader::Time::INVALID;
    }
    return dztrader::Time{hh * 3600 + mm * 60 + ss};
}

// ============================================================================
// parse_ctp_date: "YYYYMMDD" -> 距纪元天数 (dztrader::Date)
// 哨兵: dztrader::Date::INVALID (0) 表示无效/未提供 (POD 零初始化即 NA, 安全缺省)。
// 注意: "19700101" 合法解析结果也是 0, 与哨兵重合 — 业务上不存在 1970 年真实交易日期,
// 该输入视同 NA 是设计决策而非缺陷 (见 date.h Date::INVALID 注释)。
// 注意 parse_ctp_time 仍以 Time::INVALID(-1) 为哨兵 (0 秒是合法值), 两者语义独立, 勿统一。
// ============================================================================

dztrader::Date parse_ctp_date(const char* yyyymmdd) noexcept {
    if (yyyymmdd == nullptr || yyyymmdd[0] == '\0') {
        return dztrader::Date::INVALID;
    }
    if (std::strlen(yyyymmdd) != 8) {
        return dztrader::Date::INVALID;
    }
    for (int i = 0; i < 8; ++i) {
        if (yyyymmdd[i] < '0' || yyyymmdd[i] > '9') {
            return dztrader::Date::INVALID;
        }
    }

    int32_t y = (yyyymmdd[0] - '0') * 1000 + (yyyymmdd[1] - '0') * 100 + (yyyymmdd[2] - '0') * 10 +
                (yyyymmdd[3] - '0');
    int32_t m = (yyyymmdd[4] - '0') * 10 + (yyyymmdd[5] - '0');
    int32_t d = (yyyymmdd[6] - '0') * 10 + (yyyymmdd[7] - '0');

    // Date::from_year_month_day 会校验 y/m/d 范围, 失败抛异常
    try {
        return Date::from_year_month_day(y, m, d);
    } catch (...) {
        return dztrader::Date::INVALID;
    }
}

// ============================================================================
// STATUS_CTP2VT: CTP OrderStatus -> dztrader::OrderStatus
// ============================================================================

dztrader::OrderStatus STATUS_CTP2VT(char ctp_status, UnknownEnumSink* unknown) noexcept {
    switch (ctp_status) {
        case THOST_FTDC_OST_AllTraded:
            return dztrader::OrderStatus::AllTraded;  // '0'
        case THOST_FTDC_OST_PartTradedQueueing:
            return dztrader::OrderStatus::PartTraded;  // '1'
        case THOST_FTDC_OST_PartTradedNotQueueing:
            return dztrader::OrderStatus::PartTraded;  // '2'
        case THOST_FTDC_OST_NoTradeQueueing:
            return dztrader::OrderStatus::NotTraded;  // '3'
        case THOST_FTDC_OST_NoTradeNotQueueing:
            return dztrader::OrderStatus::Cancelled;  // '4'
        case THOST_FTDC_OST_Canceled:
            return dztrader::OrderStatus::Cancelled;  // '5'
        case THOST_FTDC_OST_NotTouched:
            return dztrader::OrderStatus::NotTraded;  // 'b'
        case THOST_FTDC_OST_Touched:
            return dztrader::OrderStatus::PartTraded;  // 'c'
        case THOST_FTDC_OST_Unknown:
            return dztrader::OrderStatus::Submitting;  // 'a' 柜台自报「未知」, 语义即等待下次回报
        default:
            // 编译期防线对本函数无效 (CTP 侧是 char 字面量, -Wswitch 永不生效),
            // 只能运行期暴露: 返回 UNKNOWN 交给调用方上报, 绝不猜成某个真实状态.
            if (unknown != nullptr) {
                unknown->add(kUnknownCategoryOrderStatus, ctp_status);
            }
            return dztrader::OrderStatus::Unknown;
    }
}

// ============================================================================
// ORDERTYPE_VT2CTP: dztrader::PriceType -> CTP 价格类型三元组
// ============================================================================

std::optional<OrderTypeTriplet> ORDERTYPE_VT2CTP(dztrader::PriceType t) noexcept {
    OrderTypeTriplet r{};
    switch (t) {
        case dztrader::PriceType::Limit:
            // GFD 只支持「任何数量」(#559): 「当日有效 + 最小数量(MV)」不是交易所支持的
            // 组合, 会让每一笔限价单被交易所拒绝 (`79:已撤单报单被拒绝SHFE:不被支持的报单
            // 类型`), 委托直接落成已撤、且没有 OrderSysID.
            // 实盘证据 (2026-12-01 simnow): GFD+AV / GFD+MV / GFD+CV / IOC+AV / IOC+MV /
            // IOC+CV 六种组合在 SHFE 上逐一试过, 只有 GFD+MV 与 GFD+CV 被拒; GFD+AV 另在
            // CFFEX / DCE / CZCE 上确认可挂. 详见 td_ctp_mapping_test 的组合矩阵用例.
            r.limit_price_type = THOST_FTDC_OPT_LimitPrice;
            r.time_condition = THOST_FTDC_TC_GFD;
            r.volume_condition = THOST_FTDC_VC_AV;  // 任何数量 (允许部分成交)
            break;
        case dztrader::PriceType::Market:
            r.limit_price_type = THOST_FTDC_OPT_AnyPrice;
            r.time_condition = THOST_FTDC_TC_IOC;
            r.volume_condition = THOST_FTDC_VC_AV;
            break;
        case dztrader::PriceType::Fak:
            // FAK = 立即成交剩余撤销: IOC + 最小数量 (MinVolume 配合 to_input_order_field 设 1)
            r.limit_price_type = THOST_FTDC_OPT_LimitPrice;
            r.time_condition = THOST_FTDC_TC_IOC;
            r.volume_condition = THOST_FTDC_VC_MV;
            break;
        case dztrader::PriceType::Fok:
            // CTP 无 FOK 时间条件, 用 IOC + CV(全部数量) + MinVolume=VolumeTotalOriginal 模拟
            r.limit_price_type = THOST_FTDC_OPT_LimitPrice;
            r.time_condition = THOST_FTDC_TC_IOC;
            r.volume_condition = THOST_FTDC_VC_CV;
            break;
        default:
            // STOP/RFQ 及任何未知类型: 期货不支持 -> 失败, 由调用方本地拒单.
            // 兜底成限价会把止损单当普通限价单发到交易所 (最严重的一类错误).
            return std::nullopt;
    }
    return r;
}

// ============================================================================
// to_input_order_field: dztrader::OrderReq + ctx -> CThostFtdcInputOrderField
// ============================================================================

std::optional<CThostFtdcInputOrderField> to_input_order_field(
    const dztrader::OrderReq& req, const OrderBuildContext& ctx) noexcept {
    CThostFtdcInputOrderField f{};

    // 标识字段（InvestorID 与 UserID 同源，统一走 fill_account_id，见文件顶部账户身份段）
    fill_account_id(f.InvestorID, sizeof(f.InvestorID), ctx.account_id);
    copy_to_dz(f.InstrumentID, req.instrument_id);
    copy_to_dz(f.ExchangeID, ctx.exchange_id.c_str());

    // OrderRef: 12 位补零 (CTP TThostFtdcOrderRefType[13], 末位留给 null)
    std::snprintf(f.OrderRef, sizeof(f.OrderRef), "%012lld", static_cast<long long>(ctx.order_ref));

    f.RequestID = ctx.request_id;

    // 买卖方向: DZ LONG(1) -> CTP Buy('0'), DZ SHORT(-1) -> CTP Sell('1').
    // 其余取值 (含 NET/UNKNOWN) 返回失败: 报单方向只有买/卖两种, 兜成 Sell 会把一张
    // 「方向读不懂」的单当成卖单发给交易所. 由调用方本地拒单.
    switch (req.direction) {
        case dztrader::Direction::Long:
            f.Direction = THOST_FTDC_D_Buy;
            break;
        case dztrader::Direction::Short:
            f.Direction = THOST_FTDC_D_Sell;
            break;
        default:
            return std::nullopt;
    }

    // 开平标志: CombOffsetFlag[0]. 未知开平不得兜成 Open —— 那会把平仓单变成开仓单,
    // 凭空放大敞口; 返回失败由调用方本地拒单.
    switch (req.position_effect) {
        case dztrader::PositionEffect::Open:
            f.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
            break;
        case dztrader::PositionEffect::Close:
            f.CombOffsetFlag[0] = THOST_FTDC_OF_Close;
            break;
        case dztrader::PositionEffect::CloseToday:
            f.CombOffsetFlag[0] = THOST_FTDC_OF_CloseToday;
            break;
        case dztrader::PositionEffect::CloseYesterday:
            f.CombOffsetFlag[0] = THOST_FTDC_OF_CloseYesterday;
            break;
        default:
            return std::nullopt;
    }

    // 价格类型三元组 (不支持的类型同样返回失败)
    const auto triplet = ORDERTYPE_VT2CTP(req.price_type);
    if (!triplet.has_value()) {
        return std::nullopt;
    }
    f.OrderPriceType = triplet->limit_price_type;
    f.TimeCondition = triplet->time_condition;
    f.VolumeCondition = triplet->volume_condition;

    // 价格 + 数量
    f.LimitPrice = req.price;
    f.VolumeTotalOriginal = req.volume;

    // MinVolume: FOK 用 volume 模拟"全部成交否则撤销"; FAK 需 1 (最小数量);
    // AV (限价/市价) 下该字段无意义, 填 1 —— 实盘验证无害 (#559).
    if (req.price_type == dztrader::PriceType::Fok) {
        f.MinVolume = req.volume;
    } else {
        f.MinVolume = 1;
    }

    // 默认值: 投机套保标志, 触发条件, 强平原因等
    f.CombHedgeFlag[0] = THOST_FTDC_HF_Speculation;
    f.ContingentCondition = THOST_FTDC_CC_Immediately;
    f.ForceCloseReason = THOST_FTDC_FCC_NotForceClose;
    f.IsAutoSuspend = 0;
    f.UserForceClose = 0;

    return f;
}

// ============================================================================
// 撤单请求: CancelContext + CancelBuildContext -> CThostFtdcInputOrderActionField
// (#553 / 契约 td-order「撤单定位语义」)
// ============================================================================

CancelLocator choose_cancel_locator(const CancelContext& ctx) noexcept {
    // 方式 A (优先): 订单编号 + 交易所, 与会话无关 —— 重连 / 进程重启后仍然有效.
    if (!ctx.order_sys_id.empty()) {
        return CancelLocator::OrderSysId;
    }
    // 方式 B (兜底): 报单引用 + 前置/会话编号. 三个都齐才算可用 (拆开缺一个柜台就拒).
    if (!ctx.order_ref.empty() && ctx.front_id != 0 && ctx.session_id != 0) {
        return CancelLocator::OrderRef;
    }
    return CancelLocator::None;
}

std::optional<CThostFtdcInputOrderActionField> to_input_order_action_field(
    const CancelContext& ctx, const CancelBuildContext& build_ctx) noexcept {
    // 公共必填字段 (两条定位方式都要): 缺任何一个柜台都会拒, 本地先失败并记录,
    // 不发半填请求 (省柜台流控配额, 也让失败原因留在本地日志而不是柜台错误串里).
    if (ctx.exchange_id.empty() || ctx.instrument_id.empty()) {
        return std::nullopt;
    }
    const CancelLocator locator = choose_cancel_locator(ctx);
    if (locator == CancelLocator::None) {
        return std::nullopt;
    }

    CThostFtdcInputOrderActionField f{};
    fill_account_id(f.InvestorID, sizeof(f.InvestorID), build_ctx.account_id);
    fill_account_id(f.UserID, sizeof(f.UserID), build_ctx.account_id);
    copy_to_dz(f.BrokerID, build_ctx.broker_id.c_str());
    copy_to_dz(f.InstrumentID, ctx.instrument_id.c_str());
    copy_to_dz(f.ExchangeID, ctx.exchange_id.c_str());
    f.ActionFlag = THOST_FTDC_AF_Delete;  // CTP 撤单只支持删除 (不支持改价/激活/挂起)
    f.OrderActionRef = build_ctx.order_action_ref;
    f.RequestID = build_ctx.request_id;

    if (locator == CancelLocator::OrderSysId) {
        // 方式 A: OrderSysID 按回报**原样**拷贝 (含空格, 契约"不可增减"), 不重新格式化.
        copy_to_dz(f.OrderSysID, ctx.order_sys_id.c_str());
        // OrderRef / FrontID / SessionID 保持 0: 会话级值不得混进方式 A 的请求.
    } else {
        copy_to_dz(f.OrderRef, ctx.order_ref.c_str());
        f.FrontID = ctx.front_id;
        f.SessionID = ctx.session_id;
    }
    return f;
}

// ============================================================================
// to_order_record: CTP OrderField -> OrderRecord
// ============================================================================

OrderRecord to_order_record(const CThostFtdcOrderField& o,
                            const std::string& account_id,
                            int32_t trading_day,
                            UnknownEnumSink* unknown) noexcept {
    OrderRecord r{};

    // ---- base (dztrader::OrderReport) ----
    r.base.order_id = 0;  // 留 0, OrderManager 查 OrderRefMap 后填
    // strategy_id 留空, OrderManager 后填
    copy_to_dz(r.base.instrument_id, o.InstrumentID);
    copy_to_dz(r.base.account_id, account_id.c_str());
    copy_to_dz(r.base.exchange_id, o.ExchangeID);

    // 买卖方向: 未知方向不得猜成 SHORT (那会把一张卖单谎报成买单, 净敞口符号反向).
    // 编译期防线对本函数无效 (CTP 侧是 char 字面量, -Wswitch 永不生效), 只能运行期暴露.
    switch (o.Direction) {
        case THOST_FTDC_D_Buy:
            r.base.direction = dztrader::Direction::Long;
            break;
        case THOST_FTDC_D_Sell:
            r.base.direction = dztrader::Direction::Short;
            break;
        default:
            if (unknown != nullptr) {
                unknown->add(kUnknownCategoryDirection, o.Direction);
            }
            r.base.direction = dztrader::Direction::Unknown;
            break;
    }

    // 开平标志 (CombOffsetFlag[0]). 未知值不得兜成 OPEN (平仓成交记成开仓会放大敞口).
    switch (o.CombOffsetFlag[0]) {
        case THOST_FTDC_OF_Open:
            r.base.position_effect = dztrader::PositionEffect::Open;
            break;
        case THOST_FTDC_OF_Close:
            r.base.position_effect = dztrader::PositionEffect::Close;
            break;
        case THOST_FTDC_OF_CloseToday:
            r.base.position_effect = dztrader::PositionEffect::CloseToday;
            break;
        case THOST_FTDC_OF_CloseYesterday:
            r.base.position_effect = dztrader::PositionEffect::CloseYesterday;
            break;
        default:
            if (unknown != nullptr) {
                unknown->add(kUnknownCategoryPositionEffect, o.CombOffsetFlag[0]);
            }
            r.base.position_effect = dztrader::PositionEffect::Unknown;
            break;
    }

    // 价格类型: 由 OrderPriceType 反推 (FAK/FOK 在 OrderField 中无独立标志, 一律归为 LIMIT)
    switch (o.OrderPriceType) {
        case THOST_FTDC_OPT_AnyPrice:
            r.base.price_type = dztrader::PriceType::Market;
            break;
        case THOST_FTDC_OPT_LimitPrice:
            r.base.price_type = dztrader::PriceType::Limit;
            break;
        default:
            if (unknown != nullptr) {
                unknown->add(kUnknownCategoryPriceType, o.OrderPriceType);
            }
            r.base.price_type = dztrader::PriceType::Unknown;
            break;
    }

    r.base.status = STATUS_CTP2VT(o.OrderStatus, unknown);
    r.base.price = o.LimitPrice;
    r.base.volume = o.VolumeTotalOriginal;
    r.base.volume_traded = o.VolumeTraded;
    r.base.date = dztrader::Date{trading_day};
    r.base.time = parse_ctp_time(o.InsertTime);

    // ---- CTP 扩展字段 ----
    copy_to_dz(r.order_ref, o.OrderRef);
    copy_to_dz(r.external_order_id, o.OrderSysID);
    // #810: 柜台会话坐标随委托行落库（`orders.ext` 的 front_id / session_id）。映射键的
    // 会话维度只能从库里恢复 —— 不落这两个字段，重启后重建出来的映射就没有会话维度，
    // 跨会话同号立刻退回互相覆盖。0 = 柜台未填（早期回报），按「会话未知」落库（不写键）。
    r.front_id = o.FrontID;
    r.session_id = o.SessionID;
    r.volume_canceled = 0;  // 留 0, OrderManager 在 on_rtn_order 中推导
    r.error_id = 0;         // OnRtnOrder 不带 ErrorID, 留 0; 拒单场景由 OnErrRtnOrderInsert 填

    // trading_day[9]: "YYYYMMDD" 文本 (SQL 列, 从 dztrader::Date 距纪元天数转换)
    // Date 的 year/month/day 均为 constexpr noexcept, 安全用于 noexcept 函数
    {
        dztrader::Date d{trading_day};
        auto* end = std::format_to_n(r.trading_day, sizeof(r.trading_day) - 1, "{:04d}{:02d}{:02d}",
                                     d.year(), d.month(), d.day())
                        .out;
        *end = '\0';
    }

    // insert_time / update_time: epoch seconds = 交易日 * 86400 + HH:MM:SS 秒数
    // 日期部分一律取会话交易日 (trading_day 参数), 不用 CTP 自带的自然日字段:
    // 夜盘 (21:00 起) 的 InsertDate 是自然日 D, 但整笔委托归属交易日 D+1, 用 InsertDate
    // 会让同一行的 insert_time 与 update_time 分属两天. 会话交易日只有登录响应一个来源
    // (见 AccountSession::on_rsp_user_login), 这里与 base.date / trading_day[9] 同源.
    int64_t day_secs = static_cast<int64_t>(trading_day) * 86400;
    int32_t insert_secs = parse_ctp_time(o.InsertTime).seconds_since_midnight();
    int32_t update_secs = parse_ctp_time(o.UpdateTime).seconds_since_midnight();
    r.insert_time = (insert_secs >= 0) ? day_secs + insert_secs : 0;
    r.update_time = (update_secs >= 0) ? day_secs + update_secs : 0;

    return r;
}

// ============================================================================
// to_trade_record: CTP TradeField -> TradeRecord
// ============================================================================

TradeRecord to_trade_record(const CThostFtdcTradeField& t,
                            const std::string& account_id,
                            int32_t trading_day,
                            UnknownEnumSink* unknown) noexcept {
    TradeRecord r{};

    // ---- base (dztrader::TradeReport) ----
    r.base.order_id = 0;  // 留 0, OrderManager 后填
    copy_to_dz(r.base.instrument_id, t.InstrumentID);
    copy_to_dz(r.base.account_id, account_id.c_str());
    copy_to_dz(r.base.exchange_id, t.ExchangeID);
    copy_to_dz(r.base.trade_id, t.TradeID);

    // 买卖方向: 未知方向不得猜成 SHORT (同 to_order_record, 净敞口符号不得反向).
    switch (t.Direction) {
        case THOST_FTDC_D_Buy:
            r.base.direction = dztrader::Direction::Long;
            break;
        case THOST_FTDC_D_Sell:
            r.base.direction = dztrader::Direction::Short;
            break;
        default:
            if (unknown != nullptr) {
                unknown->add(kUnknownCategoryDirection, t.Direction);
            }
            r.base.direction = dztrader::Direction::Unknown;
            break;
    }
    // 未知开平标志不得兜成 OPEN: 平仓成交记成开仓会让持仓凭空放大.
    switch (t.OffsetFlag) {
        case THOST_FTDC_OF_Open:
            r.base.position_effect = dztrader::PositionEffect::Open;
            break;
        case THOST_FTDC_OF_Close:
            r.base.position_effect = dztrader::PositionEffect::Close;
            break;
        case THOST_FTDC_OF_CloseToday:
            r.base.position_effect = dztrader::PositionEffect::CloseToday;
            break;
        case THOST_FTDC_OF_CloseYesterday:
            r.base.position_effect = dztrader::PositionEffect::CloseYesterday;
            break;
        default:
            if (unknown != nullptr) {
                unknown->add(kUnknownCategoryPositionEffect, t.OffsetFlag);
            }
            r.base.position_effect = dztrader::PositionEffect::Unknown;
            break;
    }

    r.base.price = t.Price;
    r.base.volume = t.Volume;
    r.base.date = dztrader::Date{trading_day};
    r.base.time = parse_ctp_time(t.TradeTime);

    // ---- CTP 扩展字段 ----
    // 成交结算三字段（#802）：TradeID 单独不足以定位一笔成交（柜台侧结算需与交易所组合）。
    // 字段名/类型取自 CThostFtdcTradeField 的 SettlementID / BrokerOrderSeq / SequenceNo，
    // 原值透传——0 表示柜台未给，落库侧按「缺省不写键」处理。
    r.settlement_id = t.SettlementID;
    r.broker_order_seq = t.BrokerOrderSeq;
    r.sequence_no = t.SequenceNo;

    // trading_day[9]: "YYYYMMDD" 文本 (SQL 列, 从 dztrader::Date 距纪元天数转换)
    {
        dztrader::Date d{trading_day};
        auto* end = std::format_to_n(r.trading_day, sizeof(r.trading_day) - 1, "{:04d}{:02d}{:02d}",
                                     d.year(), d.month(), d.day())
                        .out;
        *end = '\0';
    }

    return r;
}

// ============================================================================
// to_instrument_record: CTP InstrumentField -> marketstore::InstrumentRecord
// ============================================================================

namespace {

/// CTP OptionsType -> dztrader::OptionType (0=非期权).
/// 这里刻意保持 `default -> 0` 而不是引入「未知」取值, 理由（#367 审查 F11 复核结论）:
/// - CTP 只定义了两个取值 (CallOptions '1' / PutOptions '2'); **非期权合约（绝大多数）**
///   的 OptionsType 本就既不是 '1' 也不是 '2', 返回 0 对它们是正确答案而不是兜底猜测.
/// - `dztrader::OptionType` 只有 PUT(-1)/CALL(1), 0 是契约与 DB 列明文的「非期权」, 没有第三个合法
///   取值可用; 新增 UNKNOWN 要同时改策略可见头文件、DB 表示、契约与前端, 属独立票.
/// - 信息不会丢失: 是否期权由 `product_class`（option）独立表达, 读端不会因为
///   option_type=0 就把一张期权当成期货.
int32_t option_type_from_ctp(TThostFtdcOptionsTypeType type) noexcept {
    switch (type) {
        case THOST_FTDC_CP_CallOptions:
            return static_cast<int32_t>(dztrader::OptionType::Call);  // 1
        case THOST_FTDC_CP_PutOptions:
            return static_cast<int32_t>(dztrader::OptionType::Put);  // -1
        default:
            return 0;  // 非期权
    }
}

/// `dztrader::ProductClass` -> DB `product_class` 文本（契约 instrument §6 的 18 值小写蛇形）。
/// C++ 枚举当前只能产生 16 个值；`swap` 是字典预留值（当前无网关产生），写端取值域校验
/// 认它，但不从任何枚举映射出来。
std::string product_class_text(dztrader::ProductClass product_class) {
    switch (product_class) {
        case dztrader::ProductClass::Futures:
            return "futures";
        case dztrader::ProductClass::Option:
            return "option";
        case dztrader::ProductClass::Perpetual:
            return "perpetual";
        case dztrader::ProductClass::Spread:
            return "spread";
        case dztrader::ProductClass::Equity:
            return "equity";
        case dztrader::ProductClass::Etf:
            return "etf";
        case dztrader::ProductClass::Fund:
            return "fund";
        case dztrader::ProductClass::Bond:
            return "bond";
        case dztrader::ProductClass::Cb:
            return "cb";
        case dztrader::ProductClass::Warrant:
            return "warrant";
        case dztrader::ProductClass::Index:
            return "index";
        case dztrader::ProductClass::Forex:
            return "forex";
        case dztrader::ProductClass::Spot:
            return "spot";
        case dztrader::ProductClass::Cfd:
            return "cfd";
        case dztrader::ProductClass::Tas:
            return "tas";
        case dztrader::ProductClass::Unknown:
            return "unknown";
    }
    // 未知枚举值按字典兜底值 unknown（数据质量由写端取值域校验兜底，不在此处猜测）。
    return "unknown";
}

/// 平台 `instrument_id`（契约 instrument §5）：国内期货交易所（`libs/core` 注册表判定）
/// **不加后缀**，其余交易所加 `.交易所id`。命名空间用「交易所」而非「柜台」——同一合约走
/// 不同柜台是同一个合约（`contract_size`/`price_tick` 是交易所事实）。
std::string platform_instrument_id(std::string_view native_id, std::string_view exchange_id) {
    if (dztrader::is_cn_futures(exchange_id)) {
        return std::string(native_id);
    }
    std::string id(native_id);
    id += ".";
    id += exchange_id;
    return id;
}

}  // namespace

int32_t product_class_from_ctp(TThostFtdcProductClassType pc) noexcept {
    switch (pc) {
        case THOST_FTDC_PC_Futures:
            return static_cast<int32_t>(dztrader::ProductClass::Futures);
        case THOST_FTDC_PC_Options:
            return static_cast<int32_t>(dztrader::ProductClass::Option);
        case THOST_FTDC_PC_SpotOption:
            return static_cast<int32_t>(dztrader::ProductClass::Option);
        case THOST_FTDC_PC_Combination:
            return static_cast<int32_t>(dztrader::ProductClass::Spread);
        case THOST_FTDC_PC_Spot:
            return static_cast<int32_t>(dztrader::ProductClass::Spot);
        case THOST_FTDC_PC_TAS:
            // #581 / ADR 0069 决策 11: TAS 单列, 不与「未识别」混成一个原因 ——
            // AUTO 的拒单原因必须能区分「认识但不支持自动拆」与「读不懂这是什么合约」。
            return static_cast<int32_t>(dztrader::ProductClass::Tas);
        default:
            return static_cast<int32_t>(dztrader::ProductClass::Unknown);
    }
}

marketstore::InstrumentRecord to_instrument_record(const CThostFtdcInstrumentField& f) noexcept {
    marketstore::InstrumentRecord r{};
    r.instrument_id = platform_instrument_id(f.InstrumentID, f.ExchangeID);
    r.exchange_id = f.ExchangeID;
    r.instrument_name = dztrader::to_utf8_from_gbk(f.InstrumentName);
    r.product_class = product_class_text(
        static_cast<dztrader::ProductClass>(product_class_from_ctp(f.ProductClass)));
    r.product_id = f.ProductID;
    r.contract_size = static_cast<double>(f.VolumeMultiple);
    r.step_size = 1.0;  // CTP: 1 手 = 1 原生单位
    r.price_tick = f.PriceTick;
    r.list_date = parse_ctp_date(f.OpenDate).days_since_epoch();
    // CTP 只给一个到期字段 ExpireDate，实盘核对为**最后交易日**（契约 §11 已结案）；
    // 真正的摘牌日在最后交易日之后、没有任何柜台下发。
    r.last_trade_date = parse_ctp_date(f.ExpireDate).days_since_epoch();
    r.option_type = option_type_from_ctp(f.OptionsType);
    r.option_strike = f.StrikePrice;
    // 标的也用平台命名空间（契约 §5：underlying_id 是平台 instrument_id，商品期权要能与
    // 标的期货 JOIN）。柜台未给（非期权/字段空）时保持空 -> 写端落 NULL。
    if (f.UnderlyingInstrID[0] != '\0') {
        r.underlying_id = platform_instrument_id(f.UnderlyingInstrID, f.ExchangeID);
    }
    // r.updated_at 由调用方置 epoch ms（编码为 UTC ISO8601 是写端 bind 的职责）
    return r;
}

// ============================================================================
// to_instrument_brief: CTP InstrumentField -> 合约表紧凑视图 (#578)
// ============================================================================

InstrumentBrief to_instrument_brief(const CThostFtdcInstrumentField& f) noexcept {
    InstrumentBrief b{};
    b.exchange_id = f.ExchangeID;
    b.product_code = f.ProductID;
    b.price_tick = f.PriceTick;
    b.volume_multiple = static_cast<double>(f.VolumeMultiple);
    // 四个字段一一对应 (对照 ThostFtdcUserApiStruct.h 的 CThostFtdcInstrumentField):
    // Min/MaxLimitOrderVolume = 限价单最小/最大下单量, Min/MaxMarketOrderVolume = 市价单。
    // 0 原样保留 (实测生产库有 195/981 条市价单最小/最大量为 0 = 柜台未提供/无限制),
    // 本层不猜默认值 —— 是否拦截由风控规则决定。
    b.min_limit_order_volume = f.MinLimitOrderVolume;
    b.max_limit_order_volume = f.MaxLimitOrderVolume;
    b.min_market_order_volume = f.MinMarketOrderVolume;
    b.max_market_order_volume = f.MaxMarketOrderVolume;
    b.product_class = static_cast<dztrader::ProductClass>(product_class_from_ctp(f.ProductClass));
    b.is_trading = f.IsTrading != 0;  // CTP TThostFtdcBoolType: 1 = 当前可交易
    // ADR 0069 决策 6: 交易所能力在装载时算一次; 下单路径只读这个 bool。
    // 白名单谓词在 td_position.h 单一真相源, 与本地持仓扣减共用 (避免两处硬写漂移)。
    b.split_today_yd = is_today_yd_split_exchange(parse_exchange_id(f.ExchangeID));
    return b;
}

// ============================================================================
// to_dz_trading_account: CTP TradingAccountField -> dztrader::TradingAccount
// ============================================================================

dztrader::TradingAccount to_dz_trading_account(const CThostFtdcTradingAccountField& a,
                                               const std::string& account_id,
                                               int32_t trading_day) noexcept {
    dztrader::TradingAccount r{};

    copy_to_dz(r.account_id, account_id.c_str());
    r.balance = a.Balance;
    r.available = a.Available;
    r.frozen = a.FrozenMargin;  // CTP FrozenMargin -> DZ frozen
    r.commission = a.Commission;
    r.margin = a.CurrMargin;  // CTP CurrMargin -> DZ margin
    r.withdraw_quota = a.WithdrawQuota;
    r.deposit = a.Deposit;
    r.withdraw = a.Withdraw;
    r.date = dztrader::Date{trading_day};

    return r;
}

// ============================================================================
// to_dz_position: CTP InvestorPositionField -> dztrader::PositionInfo
// ============================================================================

std::optional<dztrader::PositionInfo> to_dz_position(const CThostFtdcInvestorPositionField& p,
                                                     const std::string& account_id,
                                                     int32_t trading_day,
                                                     double volume_multiple,
                                                     UnknownEnumSink* unknown) noexcept {
    dztrader::PositionInfo r{};

    copy_to_dz(r.instrument_id, p.InstrumentID);
    copy_to_dz(r.exchange_id, p.ExchangeID);
    copy_to_dz(r.account_id, account_id.c_str());

    // 持仓方向: 多('2') -> LONG, 空('3') -> SHORT.
    // 净持仓('1') 返回 nullopt: 它是 CTP 文档定义的合法枚举, 但持仓记账只有多/空两侧
    // (查询聚合键 / PositionHolding / positions 唯一键; Net 是回报/展示的兼容口径), 且持仓
    // 查询实际按多/空返回 (ADR 0049 决策 9) —— 跳过该行 + 由会话记 WARN. 不能归为多头
    // (凭空造持仓), 也不能走未知方向分支 (合法枚举不该让整轮快照作废 → 账户登录不上).
    // 真正读不懂的码返回 UNKNOWN —— 兜成 LONG 会把空头写成多头, 净敞口符号反向.
    switch (p.PosiDirection) {
        case THOST_FTDC_PD_Short:
            r.direction = dztrader::Direction::Short;
            break;
        case THOST_FTDC_PD_Long:
            r.direction = dztrader::Direction::Long;
            break;
        case THOST_FTDC_PD_Net:
            return std::nullopt;
        default:
            if (unknown != nullptr) {
                unknown->add(kUnknownCategoryDirection, p.PosiDirection);
            }
            r.direction = dztrader::Direction::Unknown;
            break;
    }

    // 持仓量: CTP 持仓查询响应中 Position 为该行的当前总持仓 (含今昨), 映射到 DZ 总持仓.
    // 负值是坏数据 (CTP 量字段非负), 夹到 0: 保证下面的 today + yd == volume 且两者非负.
    const int64_t volume = std::max<int64_t>(0, p.Position);
    r.volume = volume;
    // 冻结量: 多/空冻结合并 (DZ 单值)
    r.frozen_volume = static_cast<int64_t>(p.LongFrozen) + static_cast<int64_t>(p.ShortFrozen);
    // 两套均价均无直接单价字段，金额除以总持仓与合约乘数；持仓/乘数 <= 0 时留 0
    // (防除零, 缺合约表降级)。PositionCost = 持仓成本（逐日盯市成本价），
    // OpenCost = 开仓成本（实际未平仓开仓成本，ADR 0092 / 契约 td-data-sync §3）。
    if (p.Position > 0 && volume_multiple > 0) {
        const double denominator = static_cast<double>(p.Position) * volume_multiple;
        r.price = p.PositionCost / denominator;
        r.open_price = p.OpenCost / denominator;
    }
    // 今昨口径 (ADR 0049 / 契约 td-data-sync §3): 今仓 = TodayPosition, 昨仓 = Position - 今仓.
    //
    // 为什么不用 YdPosition: 它是交易日开始时的**静态**昨仓, 平昨后不减少, 不是当前昨仓.
    // 反例 (知乎《CTP 程序化交易入门系列之十二: 持仓的查询与更新(上)》a2101 例):
    // Position=26 / TodayPosition=25 / YdPosition=14 —— 当前昨仓 = 26-25 = 1 手,
    // 用 YdPosition 会算成 14 手.
    //
    // 三种形态均成立 (ADR 0049 决策 4):
    // - 非 SHFE/INE 单行: Position=今+昨, TodayPosition=今 → 减出来是昨
    // - SHFE/INE 今仓行: Position=今天, TodayPosition=今天 → yd=0
    // - SHFE/INE 昨仓行: Position=剩余昨, TodayPosition=0 → today=0, yd=剩余昨
    //
    // 异常数据 (TodayPosition 越界 = 柜台坏数据): today 夹到 [0, Position], yd 由减法派生
    // 故必 >= 0. 映射层保持纯函数, 异常 WARN 由调用方 (查询聚合层) 记.
    const int64_t today_volume = std::clamp<int64_t>(p.TodayPosition, 0, volume);
    r.today_volume = today_volume;
    r.yd_volume = volume - today_volume;
    r.date = dztrader::Date{trading_day};

    return r;
}

// ============================================================================
// to_transfer_serial_record: CTP TransferSerialField -> TransferSerialRecord (#933)
// ============================================================================

namespace {

/// CTP 定长字符数组 -> std::string（按 NUL 截断并去掉首尾空白，含 NUL/空白）。
template <std::size_t N>
std::string trim_ctp_string(const char (&field)[N]) {
    std::size_t len = 0;
    while (len < N && field[len] != '\0') {
        ++len;
    }
    auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    std::size_t begin = 0;
    while (begin < len && is_space(field[begin])) {
        ++begin;
    }
    std::size_t end = len;
    while (end > begin && is_space(field[end - 1])) {
        --end;
    }
    return std::string(field + begin, end - begin);
}

/// 单个 CTP char 枚举字段（非数组，如 AvailabilityFlag/BankAccType）-> 去空白后的首字符。
char single_ctp_char(char field) noexcept {
    if (field == ' ' || field == '\t' || field == '\r' || field == '\n') {
        return '\0';
    }
    return field;
}

/// 单字符字段 -> ext 字符串（空字符 = 空串）。
std::string single_ctp_char_string(char field) {
    const char c = single_ctp_char(field);
    return c == '\0' ? std::string() : std::string(1, c);
}

/// 8 位日历日文本是否合法 YYYYMMDD（parse_ctp_date 非 dztrader::Date::INVALID 即合法）。
bool is_valid_8digit_date(const std::string& text) noexcept {
    return text.size() == 8 && parse_ctp_date(text.c_str()) != dztrader::Date::INVALID;
}

/// TradeCode -> direction（in / out / unknown；#933 设计 §1）。
std::string transfer_direction_from_trade_code(const std::string& trade_code) {
    if (trade_code == "202001" || trade_code == "102001") {
        return "in";
    }
    if (trade_code == "202002" || trade_code == "102002") {
        return "out";
    }
    return "unknown";
}

/// AvailabilityFlag（首字符）-> status（valid / reversed / unconfirmed / unknown；#933 设计 §1）。
std::string transfer_status_from_availability(char flag) {
    switch (single_ctp_char(flag)) {
        case '1':
            return "valid";
        case '2':
            return "reversed";
        case '0':
            return "unconfirmed";
        default:
            return "unknown";
    }
}

}  // namespace

std::optional<TransferSerialRecord> to_transfer_serial_record(
    const CThostFtdcTransferSerialField& f) {
    // date: TradingDay 优先，非法回退 TradeDate，两者都非法则跳过该行。
    std::string date = trim_ctp_string(f.TradingDay);
    if (!is_valid_8digit_date(date)) {
        date = trim_ctp_string(f.TradeDate);
    }
    if (!is_valid_8digit_date(date)) {
        return std::nullopt;
    }
    // amount: 非有限值（NaN/Inf）跳过该行（JSON number 与业务语义都不接受）。
    if (!std::isfinite(f.TradeAmount)) {
        return std::nullopt;
    }

    TransferSerialRecord rec{};
    copy_string(rec.date, date.c_str(), /*truncate=*/true);
    rec.time = parse_ctp_time(f.TradeTime).seconds_since_midnight();
    rec.direction = transfer_direction_from_trade_code(trim_ctp_string(f.TradeCode));
    rec.amount = f.TradeAmount;
    rec.status = transfer_status_from_availability(f.AvailabilityFlag);

    const std::string trade_code = trim_ctp_string(f.TradeCode);
    const std::string bank_serial = trim_ctp_string(f.BankSerial);
    rec.serial_key = trade_code + "|" + std::to_string(f.PlateSerial) + "|" + bank_serial + "|" +
                     std::to_string(f.FutureSerial);

    // ext: CTP 原文 27 键（设计 §1；`AccountID` 已由公共列承载，不进 ext；绝不含密码）。
    // 键名逐字面写出：docs/frame_contracts/rest.md 的 ext 键表以代码字面为符号真相源。
    nlohmann::json ext = nlohmann::json::object();
    ext["plate_serial"] = f.PlateSerial;
    ext["trade_date"] = trim_ctp_string(f.TradeDate);
    ext["trading_day"] = trim_ctp_string(f.TradingDay);
    ext["trade_time"] = trim_ctp_string(f.TradeTime);
    ext["trade_code"] = trade_code;
    ext["session_id"] = f.SessionID;
    ext["bank_id"] = trim_ctp_string(f.BankID);
    ext["bank_branch_id"] = trim_ctp_string(f.BankBranchID);
    ext["bank_acc_type"] = single_ctp_char_string(f.BankAccType);
    ext["bank_account"] = trim_ctp_string(f.BankAccount);
    ext["bank_serial"] = bank_serial;
    ext["broker_id"] = trim_ctp_string(f.BrokerID);
    ext["broker_branch_id"] = trim_ctp_string(f.BrokerBranchID);
    ext["future_acc_type"] = single_ctp_char_string(f.FutureAccType);
    ext["investor_id"] = trim_ctp_string(f.InvestorID);
    ext["future_serial"] = f.FutureSerial;
    ext["id_card_type"] = single_ctp_char_string(f.IdCardType);
    ext["identified_card_no"] = trim_ctp_string(f.IdentifiedCardNo);
    ext["currency_id"] = trim_ctp_string(f.CurrencyID);
    ext["trade_amount"] = f.TradeAmount;
    ext["cust_fee"] = f.CustFee;
    ext["broker_fee"] = f.BrokerFee;
    ext["availability_flag"] = single_ctp_char_string(f.AvailabilityFlag);
    ext["operator_code"] = trim_ctp_string(f.OperatorCode);
    ext["bank_new_account"] = trim_ctp_string(f.BankNewAccount);
    ext["error_id"] = f.ErrorID;
    ext["error_msg"] = dztrader::to_utf8_from_gbk(trim_ctp_string(f.ErrorMsg));
    rec.ext = ext.dump();
    return rec;
}

}  // namespace dztrader::ctp
