#include "td/td_persist_rows.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <SQLiteCpp/Statement.h>

namespace dztrader::ctp {

namespace {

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
    // #810: 主 leg 的柜台会话坐标。CTP 的 OrderRef 唯一性作用域是 (FrontID, SessionID)，
    // 映射键必须带这两维才能让「同 OrderRef、不同会话」两笔委托互不覆盖；重启后映射只能
    // 从这里恢复会话维度。0 = 未记录（历史行 / 柜台未填）→ 不写键，读端取 0 即「会话未知」。
    if (r.front_id != 0) {
        ext[kOrderLegExtFrontId] = r.front_id;
    }
    if (r.session_id != 0) {
        ext[kOrderLegExtSessionId] = r.session_id;
    }
    // #580: 父单语义与 leg 真实开平不同时（仅 AUTO 父单）才写这条。显式标志两者相同，
    // 多写一个键是纯冗余——未写（= 0 = AUTO 哨兵）时读端回落到 base.position_effect。
    if (r.leg_position_effect != static_cast<int8_t>(dztrader::PositionEffect::Auto)) {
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
            // #810: 该 leg 自己的会话坐标（0 = 未记录，不写键）。
            if (leg.front_id != 0) {
                item[kOrderLegExtFrontId] = leg.front_id;
            }
            if (leg.session_id != 0) {
                item[kOrderLegExtSessionId] = leg.session_id;
            }
            legs.push_back(std::move(item));
        }
        ext[kOrderExtLegs] = std::move(legs);
    }
    return ext.dump();
}

/// 成交的柜台扩展 JSON（#802）：CTP 成交结算三字段。
///
/// 为什么只写这三个：`TradeID` 单独不足以定位一笔成交——柜台侧结算要与交易所组合，这
/// 三个字段才是结算定位键（#786 Out of Scope 明示的后续票）。加在**既有的** ext 列，
/// 不新增列、不升 schema 版本（ADR 0041 决策 3：柜台差异进 ext，不为单个柜台加列）。
///
/// 空值口径：三字段都是 CTP `int`，`0` = 柜台未给（回调未填时结构体保持零初始化）→
/// **不写键**，与 `orders.ext` 的「缺省值不写键」同一惯例；读端缺键取 0，因此「未给」与
/// 「0」等价。三个键彼此独立判断（柜台可能只给其中一部分）。
std::string build_trade_ext(const TradeRecord& r) {
    nlohmann::json ext = nlohmann::json::object();
    if (r.settlement_id != 0) {
        ext[kTradeExtSettlementId] = r.settlement_id;
    }
    if (r.broker_order_seq != 0) {
        ext[kTradeExtBrokerOrderSeq] = r.broker_order_seq;
    }
    if (r.sequence_no != 0) {
        ext[kTradeExtSequenceNo] = r.sequence_no;
    }
    return ext.dump();
}

}  // namespace

void bind_order(SQLite::Statement& stmt, const OrderRecord& r, std::string_view gateway) {
    stmt.bind(":account_id", std::string(r.base.account_id));
    stmt.bind(":date", std::string(r.trading_day));
    stmt.bind(":order_id", static_cast<int64_t>(r.base.order_id));
    // 归属列原样落库：外部单的 `/external` 已由帧构造写好（#789 起落库侧不再做归一）。
    stmt.bind(":strategy_id", std::string(r.base.strategy_id));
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
    stmt.bind(":time", static_cast<int64_t>(r.base.time.seconds_since_midnight()));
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
    // 同 bind_order：成交行的归属也原样落库，外部单的保留值由帧构造保证。
    stmt.bind(":strategy_id", std::string(r.base.strategy_id));
    stmt.bind(":instrument_id", std::string(r.base.instrument_id));
    stmt.bind(":exchange_id", std::string(r.base.exchange_id));
    stmt.bind(":direction", static_cast<int64_t>(r.base.direction));
    stmt.bind(":position_effect", static_cast<int64_t>(r.base.position_effect));
    stmt.bind(":price", r.base.price);
    stmt.bind(":volume", static_cast<int64_t>(r.base.volume));
    stmt.bind(":time", static_cast<int64_t>(r.base.time.seconds_since_midnight()));
    stmt.bind(":seq", static_cast<int64_t>(r.base.seq));
    stmt.bind(":gateway", std::string(gateway));
    stmt.bind(":ext", build_trade_ext(r));  // #802: 成交结算三字段（空值不写键）
}

void bind_position(SQLite::Statement& stmt,
                   const dztrader::PositionInfo& r,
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
    stmt.bind(":open_price", r.open_price);
    stmt.bind(":seq", static_cast<int64_t>(r.seq));
    stmt.bind(":gateway", std::string(gateway));
    stmt.bind(":ext", std::string("{}"));  // ext: 暂无柜台扩展字段
}

void bind_trading_account(SQLite::Statement& stmt,
                          const dztrader::TradingAccount& r,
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

void bind_settlement_statement(SQLite::Statement& stmt,
                               const SettlementStatementRecord& r,
                               std::string_view account_id,
                               std::string_view gateway) {
    stmt.bind(":account_id", std::string(account_id));
    stmt.bind(":date", std::string(r.date));
    stmt.bind(":content", r.content);
    stmt.bind(":seq", static_cast<int64_t>(r.seq));
    stmt.bind(":gateway", std::string(gateway));
    stmt.bind(":ext", r.ext);
}

void bind_transfer_serial(SQLite::Statement& stmt,
                          const TransferSerialRecord& r,
                          std::string_view account_id,
                          std::string_view gateway) {
    stmt.bind(":account_id", std::string(account_id));
    stmt.bind(":date", std::string(r.date));
    stmt.bind(":time", static_cast<int64_t>(r.time));
    stmt.bind(":direction", r.direction);
    stmt.bind(":amount", r.amount);
    stmt.bind(":status", r.status);
    stmt.bind(":serial_key", r.serial_key);
    stmt.bind(":gateway", std::string(gateway));
    stmt.bind(":ext", r.ext);
}

}  // namespace dztrader::ctp
