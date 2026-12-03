#ifndef DZTRADER_CTP_TESTS_INSTRUMENT_ROW_FIXTURE_H_
#define DZTRADER_CTP_TESTS_INSTRUMENT_ROW_FIXTURE_H_

// CTP 合约查询响应行（`OnRspQryInstrumentField`）的唯一构造入口（#578）。
//
// 为什么共享：`td_position_lifecycle_test` 与 `td_place_order_validation_test` 都要给会话
// 喂「合约查询数据行」（未登录会话里数据行照样写进合约表，只有 `is_last` 才要求
// LoadingInstruments 状态）。两份内联夹具曾各自维护字段集，#578 给合约表扩字段时只加宽了
// 其中一份 —— 这正是 unit-test-standard §5.4 要消灭的漂移形态（#409 / #551 先例）。
//
// **用法约束**：
// - 只构造**数据行**（`is_last = false`）。带 `rsp_info` / `is_last` 的收口行由各用例改写
//   返回值（`is_last = true` 等），不塞进本头。
// - `request_id` 必须与会话在途查询 id 一致（未登录会话为 0），否则整条响应被丢弃，
//   断言退化成恒真陷阱。

#include <cstdint>
#include <cstring>
#include <string>

#include <ThostFtdcUserApiStruct.h>

#include "td/td_events.h"  // OnRspQryInstrumentField

namespace dztrader::ctp::test {

/// 一条合约查询数据行的字段种子。只填用例关心的字段，其余取「普通期货合约」的典型值。
struct InstrumentRowSeed {
    std::string instrument;  ///< InstrumentID
    std::string exchange_id = "CFFEX";
    std::string product_id;       ///< 显式品种代码（CTP ProductID）；空 = 同 instrument
    std::string instrument_name;  ///< 显式合约名；空 = 同 instrument
    char product_class = THOST_FTDC_PC_Futures;
    double price_tick = 0.2;
    int32_t volume_multiple = 300;
    int32_t min_limit_order_volume = 1;
    int32_t max_limit_order_volume = 500;
    int32_t min_market_order_volume = 1;
    int32_t max_market_order_volume = 500;
    int is_trading = 1;  ///< CTP TThostFtdcBoolType（1 = 当前可交易）
    /// 柜台设置值，只作诊断（#578 起 `split_today_yd` 的判据是交易所白名单，不看它）。
    char position_date_type = THOST_FTDC_PDT_UseHistory;
    int request_id = 0;  ///< 必须与会话在途查询 id 一致
    std::string account_id = "acc1";
};

/// 构造一条合约查询数据行（`is_last = false`）。
inline OnRspQryInstrumentField make_instrument_row(const InstrumentRowSeed& seed) {
    OnRspQryInstrumentField f{};
    CThostFtdcInstrumentField inst{};
    const std::string& product_id = seed.product_id.empty() ? seed.instrument : seed.product_id;
    const std::string& name = seed.instrument_name.empty() ? seed.instrument : seed.instrument_name;
    std::strcpy(inst.InstrumentID, seed.instrument.c_str());
    std::strcpy(inst.ExchangeID, seed.exchange_id.c_str());
    std::strcpy(inst.InstrumentName, name.c_str());
    std::strcpy(inst.ProductID, product_id.c_str());
    inst.ProductClass = seed.product_class;
    inst.PriceTick = seed.price_tick;
    inst.VolumeMultiple = seed.volume_multiple;
    inst.MinLimitOrderVolume = seed.min_limit_order_volume;
    inst.MaxLimitOrderVolume = seed.max_limit_order_volume;
    inst.MinMarketOrderVolume = seed.min_market_order_volume;
    inst.MaxMarketOrderVolume = seed.max_market_order_volume;
    inst.IsTrading = seed.is_trading;
    inst.PositionDateType = seed.position_date_type;
    f.instrument = inst;
    f.is_last = false;
    f.request_id = seed.request_id;
    f.account_id = seed.account_id;
    return f;
}

}  // namespace dztrader::ctp::test

#endif  // DZTRADER_CTP_TESTS_INSTRUMENT_ROW_FIXTURE_H_
