#include "td/td_persist_rows.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <SQLiteCpp/Statement.h>

#include <dztrader/core/exchange.h>   // is_cn_futures（instrument_id 命名空间守卫）
#include <dztrader/data_type.h>       // DZ_OPTION_*
#include <dztrader/date_time/date.h>  // Date（DzDate -> YYYY-MM-DD）
#include <dztrader/tdstore/records.h>

namespace dztrader::ctp {

namespace {

/// 外部单/手工单/同步单用保留策略标识表达（不再有 is_external 列；ADR 0041 §1）。
std::string order_strategy_id(const OrderRecord& r) {
    if (r.is_external != 0 && r.base.strategy_id[0] == '\0') {
        return std::string(DZ_STRATEGY_ID_EXTERNAL);
    }
    return std::string(r.base.strategy_id);
}

/// CTP 扩展字段 -> ext JSON（ADR 0041 §1：柜台差异不进列；登录日装载/重放过滤读 ext）。
std::string build_order_ext(const OrderRecord& r) {
    nlohmann::json ext = nlohmann::json::object();
    if (r.order_ref[0] != '\0') {
        ext[kOrderExtOrderRef] = std::string(r.order_ref);
    }
    if (r.external_order_id[0] != '\0') {
        ext[kOrderExtOrderSysId] = std::string(r.external_order_id);
    }
    if (r.volume_canceled != 0) {
        ext[kOrderExtVolumeCanceled] = r.volume_canceled;
    }
    if (r.update_time != 0) {
        ext[kOrderExtUpdateTime] = r.update_time;
    }
    if (r.error_id != 0) {
        ext[kOrderExtErrorId] = r.error_id;
    }
    if (r.error_msg[0] != '\0') {
        ext[kOrderExtErrorMessage] = std::string(r.error_msg);
    }
    // #580: 父单语义与 leg 真实开平不同时（仅 AUTO 父单）才写这条。显式标志两者相同，
    // 多写一个键是纯冗余——未写（= 0 = AUTO 哨兵）时读端回落到 base.position_effect。
    if (r.leg_position_effect != DZ_POSITION_EFFECT_AUTO) {
        ext[kOrderExtLegPositionEffect] = static_cast<int>(r.leg_position_effect);
    }
    // #583 / ADR 0067 决策 4: 多 leg 父单把**全部 leg** 写进数组（单值键只够主 leg）。
    // 单 leg 父单不写：单值键已是该 leg 的完整身份，数组是纯冗余（老读端也少一份要忽略的键）。
    if (r.legs.size() > 1) {
        nlohmann::json legs = nlohmann::json::array();
        for (const OrderLegRecord& leg : r.legs) {
            nlohmann::json item = nlohmann::json::object();
            if (leg.order_ref[0] != '\0') {
                item[kOrderLegExtOrderRef] = std::string(leg.order_ref);
            }
            if (leg.external_order_id[0] != '\0') {
                item[kOrderLegExtOrderSysId] = std::string(leg.external_order_id);
            }
            // effect / status 一律写：没写 = 未知，读端无法区分「默认值」与「真值」。
            item[kOrderLegExtPositionEffect] = static_cast<int>(leg.position_effect);
            item[kOrderLegExtStatus] = static_cast<int>(leg.status);
            item[kOrderLegExtVolume] = leg.volume;
            item[kOrderLegExtVolumeTraded] = leg.volume_traded;
            if (leg.volume_canceled != 0) {
                item[kOrderLegExtVolumeCanceled] = leg.volume_canceled;
            }
            if (leg.time != 0) {
                item[kOrderLegExtTime] = leg.time;
            }
            if (leg.insert_time != 0) {
                item[kOrderLegExtInsertTime] = leg.insert_time;
            }
            if (leg.update_time != 0) {
                item[kOrderLegExtUpdateTime] = leg.update_time;
            }
            legs.push_back(std::move(item));
        }
        ext[kOrderExtLegs] = std::move(legs);
    }
    return ext.dump();
}

}  // namespace

void bind_order(SQLite::Statement& stmt, const OrderRecord& r, std::string_view gateway) {
    stmt.bind(":account_id", std::string(r.base.account_id));
    stmt.bind(":date", std::string(r.trading_day));
    stmt.bind(":order_id", static_cast<int64_t>(r.base.order_id));
    stmt.bind(":strategy_id", order_strategy_id(r));
    stmt.bind(":instrument_id", std::string(r.base.instrument_id));
    stmt.bind(":exchange_id", std::string(r.base.exchange_id));
    stmt.bind(":direction", static_cast<int64_t>(r.base.direction));
    stmt.bind(":position_effect", static_cast<int64_t>(r.base.position_effect));
    stmt.bind(":price_type", static_cast<int64_t>(r.base.price_type));
    stmt.bind(":status", static_cast<int64_t>(r.base.status));
    stmt.bind(":price", r.base.price);
    stmt.bind(":volume", static_cast<int64_t>(r.base.volume));
    stmt.bind(":volume_traded", static_cast<int64_t>(r.base.volume_traded));
    stmt.bind(":remark", std::string(r.base.remark));
    stmt.bind(":time", static_cast<int64_t>(r.base.time));
    stmt.bind(":avg_price", r.base.avg_price);
    stmt.bind(":seq", static_cast<int64_t>(r.base.seq));
    stmt.bind(":gateway", std::string(gateway));
    stmt.bind(":ext", build_order_ext(r));
}

void bind_trade(SQLite::Statement& stmt, const TradeRecord& r, std::string_view gateway) {
    stmt.bind(":account_id", std::string(r.base.account_id));
    stmt.bind(":date", std::string(r.trading_day));
    stmt.bind(":trade_id", std::string(r.base.trade_id));
    stmt.bind(":order_id", static_cast<int64_t>(r.base.order_id));
    stmt.bind(":strategy_id", std::string(r.base.strategy_id));
    stmt.bind(":instrument_id", std::string(r.base.instrument_id));
    stmt.bind(":exchange_id", std::string(r.base.exchange_id));
    stmt.bind(":direction", static_cast<int64_t>(r.base.direction));
    stmt.bind(":position_effect", static_cast<int64_t>(r.base.position_effect));
    stmt.bind(":price", r.base.price);
    stmt.bind(":volume", static_cast<int64_t>(r.base.volume));
    stmt.bind(":time", static_cast<int64_t>(r.base.time));
    stmt.bind(":seq", static_cast<int64_t>(r.base.seq));
    stmt.bind(":gateway", std::string(gateway));
    stmt.bind(":ext", std::string("{}"));  // ext: CTP 无逐笔扩展
}

void bind_position(SQLite::Statement& stmt,
                   const DzPositionInfo& r,
                   std::string_view date,
                   std::string_view gateway) {
    stmt.bind(":account_id", std::string(r.account_id));
    stmt.bind(":date", std::string(date));
    stmt.bind(":instrument_id", std::string(r.instrument_id));
    stmt.bind(":exchange_id", std::string(r.exchange_id));
    stmt.bind(":direction", static_cast<int64_t>(r.direction));
    stmt.bind(":volume", r.volume);
    stmt.bind(":frozen_volume", r.frozen_volume);
    stmt.bind(":today_volume", r.today_volume);
    stmt.bind(":yd_volume", r.yd_volume);
    stmt.bind(":price", r.price);
    stmt.bind(":seq", static_cast<int64_t>(r.seq));
    stmt.bind(":gateway", std::string(gateway));
    stmt.bind(":ext", std::string("{}"));  // ext: 暂无柜台扩展字段
}

void bind_trading_account(SQLite::Statement& stmt,
                          const DzTradingAccount& r,
                          std::string_view date,
                          std::string_view gateway) {
    stmt.bind(":account_id", std::string(r.account_id));
    stmt.bind(":date", std::string(date));
    stmt.bind(":balance", r.balance);
    stmt.bind(":available", r.available);
    stmt.bind(":frozen", r.frozen);
    stmt.bind(":commission", r.commission);
    stmt.bind(":margin", r.margin);
    stmt.bind(":withdraw_quota", r.withdraw_quota);
    stmt.bind(":deposit", r.deposit);
    stmt.bind(":withdraw", r.withdraw);
    stmt.bind(":seq", static_cast<int64_t>(r.seq));
    stmt.bind(":gateway", std::string(gateway));
    stmt.bind(":ext", std::string("{}"));  // ext: 暂无柜台扩展字段
}

namespace {

/// `DzInstrumentId` 容量 88 字节，可用 87（含 NUL 之外）；超长写端拒行而不截断
/// （截断会改掉订单归属的合约，ADR 0071 Consequences）。
constexpr std::size_t kMaxInstrumentIdBytes = 87;

/// B 类哨兵（契约 instrument §4.1）：`DzDate` 的 NA（<=0）绝不落 1970-01-01。
constexpr std::string_view kListDateNa = "1900-01-01";
constexpr std::string_view kLastTradeDateNa = "9999-12-31";

std::string format_date_dash(int32_t days) {
    dztrader::Date d{days};
    return std::format("{:04d}-{:02d}-{:02d}", d.year(), d.month(), d.day());
}

std::string date_text_or_sentinel(int32_t days, std::string_view sentinel) {
    if (days <= 0) {
        return std::string(sentinel);
    }
    return format_date_dash(days);
}

/// epoch ms -> UTC ISO8601（`YYYY-MM-DDTHH:MM:SSZ`；契约 §4 的 `updated_at` 表示）。
std::string format_utc_iso8601(int64_t epoch_ms) {
    const std::time_t seconds = static_cast<std::time_t>(epoch_ms / 1000);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &seconds);
#else
    gmtime_r(&seconds, &tm);
#endif
    return std::format("{:04d}-{:02d}-{:02d}T{:02d}:{:02d}:{:02d}Z", tm.tm_year + 1900,
                       tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

/// 写端契约校验（契约 instrument §4.1 A 类 + §9）：返回空 = 通过；非空 = 拒绝原因短码
/// （枚举式，无空格/无组合文本，日志里按 k=v 输出）。顺序即检查优先级。
const char* instrument_rejection_reason(const tdstore::InstrumentRecord& r,
                                        std::string_view gateway) noexcept {
    if (r.instrument_id.empty()) {
        return "empty_instrument_id";
    }
    if (r.instrument_id.size() > kMaxInstrumentIdBytes) {
        return "instrument_id_too_long";
    }
    if (r.exchange_id.empty()) {
        return "empty_exchange_id";
    }
    if (r.product_class.empty()) {
        return "empty_product_class";
    }
    if (!is_known_product_class(r.product_class)) {
        return "product_class_outside_dictionary";
    }
    if (!(r.contract_size > 0) || !std::isfinite(r.contract_size)) {
        return "invalid_contract_size";
    }
    if (!(r.step_size > 0) || !std::isfinite(r.step_size)) {
        return "invalid_step_size";
    }
    if (!(r.price_tick > 0) || !std::isfinite(r.price_tick)) {
        return "invalid_price_tick";
    }
    if (r.option_type != 0 && r.option_type != DZ_OPTION_CALL && r.option_type != DZ_OPTION_PUT) {
        return "invalid_option_type";
    }
    if (r.updated_at <= 0) {
        return "invalid_updated_at";
    }
    if (gateway.empty()) {
        return "empty_gateway";
    }
    // 身份守卫（ADR 0071 决策 2）：命名空间判定与 ID 构造必须同源，不一致 = 撞车风险。
    const bool has_suffix = r.instrument_id.find('.') != std::string::npos;
    const bool cn_futures = dztrader::is_cn_futures(r.exchange_id);
    if (cn_futures && has_suffix) {
        return "namespace_mismatch_cn_futures_has_suffix";
    }
    if (!cn_futures && !has_suffix) {
        return "namespace_mismatch_non_cn_futures_no_suffix";
    }
    return nullptr;
}

}  // namespace

bool bind_instrument(SQLite::Statement& stmt,
                     const tdstore::InstrumentRecord& r,
                     std::string_view gateway) {
    if (const char* reason = instrument_rejection_reason(r, gateway)) {
        // 每行一条 ERROR：拒绝是数据质量事件，静默跳过会让「合约表少了行」无从追查。
        // 身份守卫漏注册交易所时（前缀/后缀一致性被破坏）这里也是唯一的可观察出口。
        SPDLOG_ERROR("instrument row rejected | instrument={} exchange={} reason={}",
                     r.instrument_id, r.exchange_id, reason);
        return false;
    }

    const bool is_option = r.option_type != 0;
    stmt.bind(":instrument_id", r.instrument_id);
    stmt.bind(":exchange_id", r.exchange_id);
    if (r.instrument_name.empty()) {
        stmt.bind(":instrument_name");  // C 类：空串 = 不适用 -> NULL（禁止空串）
    } else {
        stmt.bind(":instrument_name", r.instrument_name);
    }
    stmt.bind(":product_class", r.product_class);
    if (r.product_id.empty()) {
        stmt.bind(":product_id");  // C 类：NULL
    } else {
        stmt.bind(":product_id", r.product_id);
    }
    stmt.bind(":contract_size", r.contract_size);
    stmt.bind(":step_size", r.step_size);
    stmt.bind(":price_tick", r.price_tick);
    stmt.bind(":list_date", date_text_or_sentinel(r.list_date, kListDateNa));
    stmt.bind(":last_trade_date", date_text_or_sentinel(r.last_trade_date, kLastTradeDateNa));
    if (!is_option) {
        // 非期权行的三个期权列恒 NULL（柜台给值也丢弃，契约 §4.1/§9）。
        stmt.bind(":option_type");
        stmt.bind(":option_strike");
        stmt.bind(":underlying_id");
    } else {
        stmt.bind(":option_type", std::string(r.option_type == DZ_OPTION_CALL ? "call" : "put"));
        if (r.option_strike > 0) {
            stmt.bind(":option_strike", r.option_strike);
        } else {
            stmt.bind(":option_strike");  // C 类：无值 -> NULL
        }
        if (r.underlying_id.empty()) {
            stmt.bind(":underlying_id");  // C 类：NULL
        } else {
            stmt.bind(":underlying_id", r.underlying_id);
        }
    }
    stmt.bind(":updated_at", format_utc_iso8601(r.updated_at));
    stmt.bind(":gateway", std::string(gateway));
    return true;
}

}  // namespace dztrader::ctp
