#include "td/td_ctp_mapping.h"
#include "td/td_config.h"

#include <cmath>
#include <cctype>
#include <cstring>
#include <limits>
#include <string>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <dztrader/date_time/date.h>
#include <dztrader/marketstore/instruments.h>  // is_known_product_class（写端字典漂移守卫）

using namespace dztrader::ctp;

namespace {

/// 辅助: 取一个固定的 trading_day (dztrader::Date 距纪元天数) 用于测试.
/// 对应 2026-07-27, 用 Date 类构造, 保证与生产转换路径一致.
constexpr int32_t kTradingDay = dztrader::Date{2026, 7, 27}.days_since_epoch();

/// 辅助: 构造一个最小可用的 CThostFtdcOrderField
CThostFtdcOrderField make_order_field() {
    CThostFtdcOrderField f{};
    std::strcpy(f.BrokerID, "9999");
    std::strcpy(f.InvestorID, "acc1");
    std::strcpy(f.InstrumentID, "IF2506");
    std::strcpy(f.OrderRef, "123");
    std::strcpy(f.OrderSysID, "EXT001");
    std::strcpy(f.ExchangeID, "CFFEX");
    f.Direction = THOST_FTDC_D_Buy;            // 买
    f.CombOffsetFlag[0] = THOST_FTDC_OF_Open;  // 开仓
    f.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    f.LimitPrice = 3900.0;
    f.VolumeTotalOriginal = 5;
    f.VolumeTraded = 2;
    f.OrderStatus = THOST_FTDC_OST_PartTradedQueueing;  // 部分成交
    std::strcpy(f.InsertTime, "09:30:45");
    std::strcpy(f.UpdateTime, "09:31:00");
    std::strcpy(f.StatusMsg, "PartTraded");
    return f;
}

/// 辅助: 构造一个最小可用的 CThostFtdcTradeField
CThostFtdcTradeField make_trade_field() {
    CThostFtdcTradeField f{};
    std::strcpy(f.BrokerID, "9999");
    std::strcpy(f.InvestorID, "acc1");
    std::strcpy(f.InstrumentID, "IF2506");
    std::strcpy(f.OrderRef, "123");
    std::strcpy(f.TradeID, "T001");
    std::strcpy(f.ExchangeID, "CFFEX");
    f.Direction = THOST_FTDC_D_Buy;
    f.OffsetFlag = THOST_FTDC_OF_Open;  // 开仓
    f.Price = 3900.0;
    f.Volume = 2;
    std::strcpy(f.TradeTime, "09:30:45");
    return f;
}

/// 辅助: 构造一个最小可用的 CThostFtdcInstrumentField
CThostFtdcInstrumentField make_instrument_field() {
    CThostFtdcInstrumentField f{};
    std::strcpy(f.InstrumentID, "IF2506");
    std::strcpy(f.ExchangeID, "CFFEX");
    std::strcpy(f.InstrumentName, "IF2506");
    std::strcpy(f.ProductID, "IF");
    f.ProductClass = THOST_FTDC_PC_Futures;
    f.VolumeMultiple = 300;
    f.PriceTick = 0.2;
    f.MinLimitOrderVolume = 1;
    f.MaxLimitOrderVolume = 500;
    f.MinMarketOrderVolume = 1;
    f.MaxMarketOrderVolume = 500;
    f.OptionsType = 0;  // 非期权
    f.StrikePrice = 0.0;
    f.IsTrading = 1;                                 // 缺省可交易 (#578 的合约表字段)
    f.PositionDateType = THOST_FTDC_PDT_UseHistory;  // 柜台设置值, 只作诊断 (#578 不用它)
    std::strcpy(f.OpenDate, "20260119");
    std::strcpy(f.ExpireDate, "20260619");
    return f;
}

/// 辅助: 构造一个最小可用的 CThostFtdcTradingAccountField
CThostFtdcTradingAccountField make_account_field() {
    CThostFtdcTradingAccountField f{};
    std::strcpy(f.AccountID, "acc1");
    f.Balance = 100000.0;
    f.Available = 80000.0;
    f.FrozenMargin = 5000.0;
    f.Commission = 100.0;
    f.CurrMargin = 15000.0;
    f.WithdrawQuota = 70000.0;
    f.Deposit = 0.0;
    f.Withdraw = 0.0;
    std::strcpy(f.TradingDay, "20260727");
    return f;
}

/// 辅助: 构造一个最小可用的 CThostFtdcInvestorPositionField
CThostFtdcInvestorPositionField make_position_field() {
    CThostFtdcInvestorPositionField f{};
    std::strcpy(f.InstrumentID, "IF2506");
    std::strcpy(f.ExchangeID, "CFFEX");
    f.PosiDirection = THOST_FTDC_PD_Long;
    f.Position = 10;      // 该行当前总持仓 (今 + 昨)
    f.TodayPosition = 6;  // 当前今仓
    f.YdPosition = 6;     // 交易日开始时静态昨仓: 今日已平昨 2 手, 静态值不随之减少
    f.LongFrozen = 2;
    f.ShortFrozen = 1;
    f.PositionCost = 39000.0;  // 10 手 @ 3900
    f.OpenCost = 38000.0;      // 10 手 @ 3800（实际开仓成本，区别于逐日盯市成本）
    std::strcpy(f.TradingDay, "20260727");
    return f;
}

/// 辅助: 构造一个 dztrader::OrderReq
dztrader::OrderReq make_order_req(dztrader::PriceType pt,
                                  dztrader::Direction dir,
                                  dztrader::PositionEffect off,
                                  int32_t volume,
                                  double price = 3900.0) {
    dztrader::OrderReq r{};
    r.order_id = 42;
    std::strcpy(r.strategy_id, "strat1");
    std::strcpy(r.account_id, "acc1");
    std::strcpy(r.instrument_id, "IF2506");
    std::strcpy(r.remark, "test");
    r.price = price;
    r.volume = volume;
    r.direction = dir;
    r.price_type = pt;
    r.position_effect = off;
    return r;
}

}  // namespace

// ============================================================================
// parse_ctp_time
// ============================================================================

TEST(ParseCtpTimeTest, ValidTime) {
    EXPECT_EQ(parse_ctp_time("09:30:00"), dztrader::Time{9 * 3600 + 30 * 60});
    EXPECT_EQ(parse_ctp_time("00:00:00"), dztrader::Time{0});
    EXPECT_EQ(parse_ctp_time("23:59:59"), dztrader::Time{23 * 3600 + 59 * 60 + 59});
    EXPECT_EQ(parse_ctp_time("15:00:00"), dztrader::Time{15 * 3600});
}

TEST(ParseCtpTimeTest, NullReturns) {
    EXPECT_EQ(parse_ctp_time(nullptr), dztrader::Time::INVALID);
    EXPECT_EQ(parse_ctp_time(""), dztrader::Time::INVALID);
}

TEST(ParseCtpTimeTest, InvalidFormat) {
    EXPECT_EQ(parse_ctp_time("abc"), dztrader::Time::INVALID);
    EXPECT_EQ(parse_ctp_time("9:30:00"), dztrader::Time::INVALID);      // 长度不足
    EXPECT_EQ(parse_ctp_time("09:30"), dztrader::Time::INVALID);        // 长度不足
    EXPECT_EQ(parse_ctp_time("09:30:00:00"), dztrader::Time::INVALID);  // 长度过长
    EXPECT_EQ(parse_ctp_time("09:30:0a"), dztrader::Time::INVALID);     // 非数字
}

TEST(ParseCtpTimeTest, OutOfRange) {
    EXPECT_EQ(parse_ctp_time("24:00:00"), dztrader::Time::INVALID);  // 小时越界
    EXPECT_EQ(parse_ctp_time("09:60:00"), dztrader::Time::INVALID);  // 分钟越界
    EXPECT_EQ(parse_ctp_time("09:30:60"), dztrader::Time::INVALID);  // 秒越界
}

// ============================================================================
// parse_ctp_date
// ============================================================================

TEST(ParseCtpDateTest, ValidDate) {
    EXPECT_EQ(parse_ctp_date("20260727"), (dztrader::Date{2026, 7, 27}));
    EXPECT_EQ(parse_ctp_date("19700101"), dztrader::Date::INVALID);  // 纪元日
    EXPECT_EQ(parse_ctp_date("20200101"), (dztrader::Date{2020, 1, 1}));
}

TEST(ParseCtpDateTest, NullReturns) {
    EXPECT_EQ(parse_ctp_date(nullptr), dztrader::Date::INVALID);
    EXPECT_EQ(parse_ctp_date(""), dztrader::Date::INVALID);
}

TEST(ParseCtpDateTest, InvalidFormat) {
    EXPECT_EQ(parse_ctp_date("abc"), dztrader::Date::INVALID);
    EXPECT_EQ(parse_ctp_date("2026072"), dztrader::Date::INVALID);    // 长度不足
    EXPECT_EQ(parse_ctp_date("202607277"), dztrader::Date::INVALID);  // 长度过长
    EXPECT_EQ(parse_ctp_date("2026072a"), dztrader::Date::INVALID);   // 非数字
}

TEST(ParseCtpDateTest, InvalidDate) {
    EXPECT_EQ(parse_ctp_date("20260230"), dztrader::Date::INVALID);  // 2 月 30 日不存在
    EXPECT_EQ(parse_ctp_date("20261301"), dztrader::Date::INVALID);  // 月份越界
    EXPECT_EQ(parse_ctp_date("20260001"), dztrader::Date::INVALID);  // 月份为 0
}

TEST(ParseCtpDateTest, EpochDayCollidesWithNa) {
    // "19700101" 解析结果 0 与 dztrader::Date::INVALID.days_since_epoch() 重合 — 设计决策: 视同 NA
    // (业务上不存在 1970 年真实交易日期, 见 dztrader::Date::INVALID.days_since_epoch() 注释)
    EXPECT_EQ(parse_ctp_date("19700101"), dztrader::Date::INVALID);
}

// ============================================================================
// STATUS_CTP2VT (设计 §12.3 状态映射)
// ============================================================================

TEST(StatusCtp2VtTest, Map) {
    EXPECT_EQ(STATUS_CTP2VT(THOST_FTDC_OST_AllTraded), dztrader::OrderStatus::AllTraded);  // '0'
    EXPECT_EQ(STATUS_CTP2VT(THOST_FTDC_OST_PartTradedQueueing),
              dztrader::OrderStatus::PartTraded);  // '1'
    EXPECT_EQ(STATUS_CTP2VT(THOST_FTDC_OST_PartTradedNotQueueing),
              dztrader::OrderStatus::PartTraded);  // '2'
    EXPECT_EQ(STATUS_CTP2VT(THOST_FTDC_OST_NoTradeQueueing),
              dztrader::OrderStatus::NotTraded);  // '3'
    EXPECT_EQ(STATUS_CTP2VT(THOST_FTDC_OST_NoTradeNotQueueing),
              dztrader::OrderStatus::Cancelled);                                            // '4'
    EXPECT_EQ(STATUS_CTP2VT(THOST_FTDC_OST_Canceled), dztrader::OrderStatus::Cancelled);    // '5'
    EXPECT_EQ(STATUS_CTP2VT(THOST_FTDC_OST_Unknown), dztrader::OrderStatus::Submitting);    // 'a'
    EXPECT_EQ(STATUS_CTP2VT(THOST_FTDC_OST_NotTouched), dztrader::OrderStatus::NotTraded);  // 'b'
    EXPECT_EQ(STATUS_CTP2VT(THOST_FTDC_OST_Touched), dztrader::OrderStatus::PartTraded);    // 'c'
}

TEST(StatusCtp2VtTest, UnknownDefault) {
    // 未知状态必须暴露为 UNKNOWN, 不得猜成 SUBMITTING:
    // 猜成「提交中」会让委托永久停在非终态, 冻结持仓不释放 (issue #367).
    UnknownEnumSink unknown;
    EXPECT_EQ(STATUS_CTP2VT('z', &unknown), dztrader::OrderStatus::Unknown);
    EXPECT_EQ(STATUS_CTP2VT('\0'), dztrader::OrderStatus::Unknown);
    EXPECT_EQ(STATUS_CTP2VT('X'), dztrader::OrderStatus::Unknown);
    // 原始码被留下作证据 (不丢「对方到底发了什么」).
    ASSERT_EQ(unknown.count, 1u);
    EXPECT_STREQ(unknown.items[0].category, kUnknownCategoryOrderStatus);
    EXPECT_EQ(unknown.items[0].raw_char, 'z');
}

TEST(StatusCtp2VtTest, KnownCodesHaveNoUnknownEvidence) {
    // 已知码路径不得登记任何未知取证 (否则计数器会被正常回报污染).
    UnknownEnumSink unknown;
    EXPECT_EQ(STATUS_CTP2VT(THOST_FTDC_OST_AllTraded, &unknown), dztrader::OrderStatus::AllTraded);
    EXPECT_EQ(STATUS_CTP2VT(THOST_FTDC_OST_Canceled, &unknown), dztrader::OrderStatus::Cancelled);
    EXPECT_TRUE(unknown.empty());
}

TEST(StatusCtp2VtTest, CounterUnknownKeepsSubmittingSemantics) {
    // 柜台自报 'a'(Unknown) 不是「我们读不懂」, 语义仍是等待下次回报 -> SUBMITTING,
    // 且不计入未知枚举计数 (两类原因不同, 处置也不同).
    UnknownEnumSink unknown;
    EXPECT_EQ(STATUS_CTP2VT(THOST_FTDC_OST_Unknown, &unknown), dztrader::OrderStatus::Submitting);
    EXPECT_TRUE(unknown.empty());
}

// ============================================================================
// ORDERTYPE_VT2CTP
// ============================================================================

TEST(OrderTypeVt2CtpTest, Limit) {
    // #559: 「当日有效」只支持「任何数量」。原实现给 GFD 配 MV(最小数量), 该组合不是
    // 交易所支持的报单类型 —— 每笔限价单都被交易所拒 (`79:...不被支持的报单类型`),
    // 委托直接落成已撤且没有 OrderSysID。实盘证据见下「逐交易所组合矩阵」。
    auto t = ORDERTYPE_VT2CTP(dztrader::PriceType::Limit);
    ASSERT_TRUE(t.has_value());
    EXPECT_EQ(t->limit_price_type, THOST_FTDC_OPT_LimitPrice);
    EXPECT_EQ(t->time_condition, THOST_FTDC_TC_GFD);
    EXPECT_EQ(t->volume_condition, THOST_FTDC_VC_AV) << "GFD does not support MV/CV";
}

TEST(OrderTypeVt2CtpTest, Market) {
    auto t = ORDERTYPE_VT2CTP(dztrader::PriceType::Market);
    ASSERT_TRUE(t.has_value());
    EXPECT_EQ(t->limit_price_type, THOST_FTDC_OPT_AnyPrice);
    EXPECT_EQ(t->time_condition, THOST_FTDC_TC_IOC);
    EXPECT_EQ(t->volume_condition, THOST_FTDC_VC_AV);
}

TEST(OrderTypeVt2CtpTest, Fak) {
    auto t = ORDERTYPE_VT2CTP(dztrader::PriceType::Fak);
    ASSERT_TRUE(t.has_value());
    EXPECT_EQ(t->limit_price_type, THOST_FTDC_OPT_LimitPrice);
    EXPECT_EQ(t->time_condition, THOST_FTDC_TC_IOC);
    EXPECT_EQ(t->volume_condition, THOST_FTDC_VC_MV);
}

TEST(OrderTypeVt2CtpTest, Fok) {
    // CTP 无 FOK 时间条件, 用 IOC + CV 模拟 (MinVolume 由 to_input_order_field 设为 volume)
    auto t = ORDERTYPE_VT2CTP(dztrader::PriceType::Fok);
    ASSERT_TRUE(t.has_value());
    EXPECT_EQ(t->limit_price_type, THOST_FTDC_OPT_LimitPrice);
    EXPECT_EQ(t->time_condition, THOST_FTDC_TC_IOC);
    EXPECT_EQ(t->volume_condition, THOST_FTDC_VC_CV);
}

/// 组合矩阵 (#559)：四种价格类型的 (TimeCondition, VolumeCondition) 组合必须落在
/// **柜台支持**的集合内。2026-12-01 在 simnow 实盘验证（同账户/同合约/同价格，只切换
/// 两个字段）：
///
/// | 组合 | SHFE | CFFEX | DCE | CZCE |
/// |---|---|---|---|---|
/// | GFD + AV | ✅ 挂住 | ✅ 挂住 | ✅ 挂住 | ✅ 挂住 |
/// | GFD + MV | ❌ 79 不被支持的报单类型 | 未测 | 未测 | 未测 |
/// | GFD + CV | ❌ 79 不被支持的报单类型 | 未测 | 未测 | 未测 |
/// | IOC + AV | ✅ | 未测 | 未测 | 未测 |
/// | IOC + MV | ✅ | 未测 | 未测 | 未测 |
/// | IOC + CV | ✅ | 未测 | 未测 | 未测 |
///
/// 由此得出**「当日有效」只允许「任何数量」**这条约束（GFD+AV 在四所全通，GFD+MV/CV
/// 在 SHFE 被拒）。本用例把它钉成表驱动断言：任何人改动映射都会红，不再靠实盘发现。
/// 命名里的 ExchangeSupported 指「这张表记录的是柜台支持性」，单测本身只观测映射输出。
TEST(OrderTypeVt2CtpTest, MappingMatchesCounterSupportedCombinationTable) {
    struct Case {
        dztrader::PriceType price_type;
        char time_condition;
        char volume_condition;
        const char* name;
    };
    // 期望值刻意写成字面量 (而非再调一次被测函数), 否则断言与实现同源、恒真.
    const Case cases[] = {
        {dztrader::PriceType::Limit, THOST_FTDC_TC_GFD, THOST_FTDC_VC_AV, "limit=gfd+av"},
        {dztrader::PriceType::Market, THOST_FTDC_TC_IOC, THOST_FTDC_VC_AV, "market=ioc+av"},
        {dztrader::PriceType::Fak, THOST_FTDC_TC_IOC, THOST_FTDC_VC_MV, "fak=ioc+mv"},
        {dztrader::PriceType::Fok, THOST_FTDC_TC_IOC, THOST_FTDC_VC_CV, "fok=ioc+cv"},
    };
    for (const auto& c : cases) {
        const auto t = ORDERTYPE_VT2CTP(c.price_type);
        ASSERT_TRUE(t.has_value()) << c.name;
        EXPECT_EQ(t->time_condition, c.time_condition) << c.name;
        EXPECT_EQ(t->volume_condition, c.volume_condition) << c.name;
        // 柜台约束 (与上表的字面量期望独立的一条不变量): 当日有效(GFD) 只允许任何数量.
        // 当前只有 LIMIT 走 GFD, 上表已钉住 AV; 这条的价值在**将来新增价格类型**时
        // 误配 GFD+MV/CV 会立刻红.
        if (t->time_condition == THOST_FTDC_TC_GFD) {
            EXPECT_EQ(t->volume_condition, THOST_FTDC_VC_AV)
                << c.name << ": GFD only supports AnyVolume (counter rejects MV/CV)";
        }
    }
}

TEST(OrderTypeVt2CtpTest, UnsupportedReturnsNullopt) {
    // STOP/RFQ 期货不支持 -> 失败. 反转旧断言「兜底返回 LimitPrice + GFD」:
    // 兜底会把止损/询价单当普通限价单发到交易所 (issue #367 最严重的一类错误).
    EXPECT_FALSE(ORDERTYPE_VT2CTP(dztrader::PriceType::Stop).has_value());
    EXPECT_FALSE(ORDERTYPE_VT2CTP(dztrader::PriceType::Rfq).has_value());
    // 未知取值同样失败, 不退化成限价.
    EXPECT_FALSE(ORDERTYPE_VT2CTP(dztrader::PriceType::Unknown).has_value());
    EXPECT_FALSE(ORDERTYPE_VT2CTP(static_cast<dztrader::PriceType>(99)).has_value());
}

// ============================================================================
// to_input_order_field
// ============================================================================

TEST(ToInputOrderFieldTest, LimitBuyOpen) {
    auto req = make_order_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                              dztrader::PositionEffect::Open, 5);
    OrderBuildContext ctx{"acc1", 123, 1, "CFFEX"};
    auto mapped = to_input_order_field(req, ctx);
    ASSERT_TRUE(mapped.has_value());
    const auto& f = *mapped;

    EXPECT_STREQ(f.InvestorID, "acc1");
    EXPECT_STREQ(f.InstrumentID, "IF2506");
    EXPECT_STREQ(f.OrderRef, "000000000123");  // 12 位补零
    EXPECT_EQ(f.Direction, THOST_FTDC_D_Buy);
    EXPECT_EQ(f.CombOffsetFlag[0], THOST_FTDC_OF_Open);
    EXPECT_EQ(f.OrderPriceType, THOST_FTDC_OPT_LimitPrice);
    EXPECT_EQ(f.TimeCondition, THOST_FTDC_TC_GFD);
    EXPECT_EQ(f.VolumeCondition, THOST_FTDC_VC_AV);  // #559: GFD 只支持任何数量
    EXPECT_EQ(f.MinVolume, 1);
    EXPECT_DOUBLE_EQ(f.LimitPrice, 3900.0);
    EXPECT_EQ(f.VolumeTotalOriginal, 5);
    EXPECT_EQ(f.RequestID, 1);
    EXPECT_STREQ(f.ExchangeID, "CFFEX");
}

TEST(ToInputOrderFieldTest, SellCloseToday) {
    auto req = make_order_req(dztrader::PriceType::Limit, dztrader::Direction::Short,
                              dztrader::PositionEffect::CloseToday, 3);
    OrderBuildContext ctx{"acc1", 999, 2, "SHFE"};
    auto mapped = to_input_order_field(req, ctx);
    ASSERT_TRUE(mapped.has_value());
    const auto& f = *mapped;

    EXPECT_EQ(f.Direction, THOST_FTDC_D_Sell);
    EXPECT_EQ(f.CombOffsetFlag[0], THOST_FTDC_OF_CloseToday);
    EXPECT_EQ(f.MinVolume, 1);
}

TEST(ToInputOrderFieldTest, BuyCloseYesterday) {
    auto req = make_order_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                              dztrader::PositionEffect::CloseYesterday, 2);
    OrderBuildContext ctx{"acc1", 1, 3, "SHFE"};
    auto mapped = to_input_order_field(req, ctx);
    ASSERT_TRUE(mapped.has_value());

    EXPECT_EQ(mapped->Direction, THOST_FTDC_D_Buy);
    EXPECT_EQ(mapped->CombOffsetFlag[0], THOST_FTDC_OF_CloseYesterday);
}

TEST(ToInputOrderFieldTest, Close) {
    auto req = make_order_req(dztrader::PriceType::Limit, dztrader::Direction::Short,
                              dztrader::PositionEffect::Close, 1);
    OrderBuildContext ctx{"acc1", 1, 4, "CFFEX"};
    auto mapped = to_input_order_field(req, ctx);
    ASSERT_TRUE(mapped.has_value());

    EXPECT_EQ(mapped->CombOffsetFlag[0], THOST_FTDC_OF_Close);
}

TEST(ToInputOrderFieldTest, FokMinVolume) {
    // FOK 模拟: MinVolume 应等于 volume
    auto req = make_order_req(dztrader::PriceType::Fok, dztrader::Direction::Long,
                              dztrader::PositionEffect::Open, 7);
    OrderBuildContext ctx{"acc1", 1, 5, "CFFEX"};
    auto mapped = to_input_order_field(req, ctx);
    ASSERT_TRUE(mapped.has_value());
    const auto& f = *mapped;

    EXPECT_EQ(f.TimeCondition, THOST_FTDC_TC_IOC);
    EXPECT_EQ(f.VolumeCondition, THOST_FTDC_VC_CV);
    EXPECT_EQ(f.MinVolume, 7);  // FOK 关键: MinVolume = VolumeTotalOriginal
    EXPECT_EQ(f.OrderPriceType, THOST_FTDC_OPT_LimitPrice);
}

TEST(ToInputOrderFieldTest, FakMinVolume) {
    // FAK: MinVolume 保持 1 (允许部分成交)
    auto req = make_order_req(dztrader::PriceType::Fak, dztrader::Direction::Long,
                              dztrader::PositionEffect::Open, 7);
    OrderBuildContext ctx{"acc1", 1, 6, "CFFEX"};
    auto mapped = to_input_order_field(req, ctx);
    ASSERT_TRUE(mapped.has_value());

    EXPECT_EQ(mapped->TimeCondition, THOST_FTDC_TC_IOC);
    EXPECT_EQ(mapped->MinVolume, 1);
}

TEST(ToInputOrderFieldTest, OrderRefFormat) {
    // OrderRef 必须 12 位补零, 边界值测试
    auto req = make_order_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                              dztrader::PositionEffect::Open, 1);

    OrderBuildContext ctx1{"acc1", 0, 0, "CFFEX"};
    auto f1 = to_input_order_field(req, ctx1);
    ASSERT_TRUE(f1.has_value());
    EXPECT_STREQ(f1->OrderRef, "000000000000");

    OrderBuildContext ctx2{"acc1", 999999999999LL, 0, "CFFEX"};
    auto f2 = to_input_order_field(req, ctx2);
    ASSERT_TRUE(f2.has_value());
    EXPECT_STREQ(f2->OrderRef, "999999999999");
}

TEST(ToInputOrderFieldTest, MarketPriceIgnored) {
    // 市价单 LimitPrice 应被忽略, 但仍拷贝 req.price
    auto req = make_order_req(dztrader::PriceType::Market, dztrader::Direction::Long,
                              dztrader::PositionEffect::Open, 1, 0.0);
    OrderBuildContext ctx{"acc1", 1, 7, "CFFEX"};
    auto mapped = to_input_order_field(req, ctx);
    ASSERT_TRUE(mapped.has_value());

    EXPECT_EQ(mapped->OrderPriceType, THOST_FTDC_OPT_AnyPrice);
    EXPECT_EQ(mapped->TimeCondition, THOST_FTDC_TC_IOC);
}

TEST(ToInputOrderFieldTest, UnsupportedPriceTypeFails) {
    // 出账方向绝不兜底: 止损/询价单不能变成普通限价单被发到交易所.
    OrderBuildContext ctx{"acc1", 1, 8, "CFFEX"};
    for (dztrader::PriceType pt :
         {dztrader::PriceType::Stop, dztrader::PriceType::Rfq, dztrader::PriceType::Unknown}) {
        auto req = make_order_req(pt, dztrader::Direction::Long, dztrader::PositionEffect::Open, 1);
        EXPECT_FALSE(to_input_order_field(req, ctx).has_value())
            << "price_type=" << static_cast<int>(pt) << " must not be mapped silently";
    }
    auto req = make_order_req(static_cast<dztrader::PriceType>(99), dztrader::Direction::Long,
                              dztrader::PositionEffect::Open, 1);
    EXPECT_FALSE(to_input_order_field(req, ctx).has_value());
}

TEST(ToInputOrderFieldTest, UnknownPositionEffectFails) {
    // 未知开平不得兜成 OPEN: 平仓单变开仓单会凭空放大敞口.
    OrderBuildContext ctx{"acc1", 1, 9, "CFFEX"};
    for (dztrader::PositionEffect pe :
         {dztrader::PositionEffect::Unknown, dztrader::PositionEffect::Auto}) {
        auto req = make_order_req(dztrader::PriceType::Limit, dztrader::Direction::Long, pe, 1);
        EXPECT_FALSE(to_input_order_field(req, ctx).has_value())
            << "position_effect=" << static_cast<int>(pe) << " must not be mapped silently";
    }
    auto req = make_order_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                              static_cast<dztrader::PositionEffect>(99), 1);
    EXPECT_FALSE(to_input_order_field(req, ctx).has_value());
}

TEST(ToInputOrderFieldTest, UnknownDirectionFails) {
    // 报单方向只有买/卖两种: 未知方向兜成 Sell 会把一张「方向读不懂」的单发给交易所.
    OrderBuildContext ctx{"acc1", 1, 10, "CFFEX"};
    for (dztrader::Direction dir : {dztrader::Direction::Unknown, dztrader::Direction::Net}) {
        auto req =
            make_order_req(dztrader::PriceType::Limit, dir, dztrader::PositionEffect::Open, 1);
        EXPECT_FALSE(to_input_order_field(req, ctx).has_value())
            << "direction=" << static_cast<int>(dir) << " must not be mapped silently";
    }
    auto req = make_order_req(dztrader::PriceType::Limit, static_cast<dztrader::Direction>(99),
                              dztrader::PositionEffect::Open, 1);
    EXPECT_FALSE(to_input_order_field(req, ctx).has_value());
}

// ============================================================================
// to_order_record
// ============================================================================

TEST(ToOrderRecordTest, BasicFields) {
    auto of = make_order_field();
    auto r = to_order_record(of, "acc1", kTradingDay);

    // base 字段
    EXPECT_EQ(r.base.order_id, 0);  // 留 0, AccountSession 后填
    EXPECT_STREQ(r.base.instrument_id, "IF2506");
    EXPECT_EQ(r.base.direction, dztrader::Direction::Long);  // CTP '0' Buy -> LONG
    EXPECT_EQ(r.base.position_effect, dztrader::PositionEffect::Open);
    EXPECT_EQ(r.base.price_type, dztrader::PriceType::Limit);  // 由 OrderPriceType 反推
    EXPECT_EQ(r.base.status, dztrader::OrderStatus::PartTraded);
    EXPECT_DOUBLE_EQ(r.base.price, 3900.0);
    EXPECT_EQ(r.base.volume, 5);
    EXPECT_EQ(r.base.volume_traded, 2);
    EXPECT_EQ(r.base.date, dztrader::Date{kTradingDay});
    EXPECT_EQ(r.base.time, dztrader::Time{9 * 3600 + 30 * 60 + 45});  // 09:30:45
    EXPECT_STREQ(r.base.account_id, "acc1");
    EXPECT_STREQ(r.base.exchange_id, "CFFEX");

    // 扩展字段
    EXPECT_STREQ(r.order_ref, "123");
    EXPECT_STREQ(r.external_order_id, "EXT001");
    EXPECT_EQ(r.volume_canceled, 0);  // 留 0, AccountSession 后推导
    EXPECT_EQ(r.error_id, 0);

    // 时间/交易日字段 (TD 数据同步去重键依赖)
    EXPECT_STREQ(r.trading_day, "20260727");
    // insert_time / update_time 的日期部分都取会话交易日; 09:30:45 = 34245 秒
    EXPECT_EQ(r.insert_time, static_cast<int64_t>(kTradingDay) * 86400 + 9 * 3600 + 30 * 60 + 45);
    // 09:31:00 = 34260 秒
    EXPECT_EQ(r.update_time, static_cast<int64_t>(kTradingDay) * 86400 + 9 * 3600 + 31 * 60);
}

TEST(ToOrderRecordTest, InsertDateIgnoredInFavorOfTradingDay) {
    // 夜盘场景: CTP InsertDate 是自然日, 与归属交易日不同 —— 会话交易日才是唯一时间锚,
    // insert_time 必须与 base.date / trading_day[9] / update_time 同源, 不采信 InsertDate.
    auto of = make_order_field();
    std::strcpy(of.InsertDate, "20260728");

    auto r = to_order_record(of, "acc1", kTradingDay);
    // insert_time 09:30:45 / update_time 09:31:00, 日期部分同为会话交易日 2026-07-27.
    // 若采信 InsertDate (2026-07-28), insert_time 会跳到次日 09:30:45, 于是
    // update_time - insert_time 变为 15 - 86400 = -86385 而非 15.
    EXPECT_EQ(r.insert_time, static_cast<int64_t>(kTradingDay) * 86400 + 9 * 3600 + 30 * 60 + 45);
    EXPECT_STREQ(r.trading_day, "20260727");
    EXPECT_EQ(r.update_time, static_cast<int64_t>(kTradingDay) * 86400 + 9 * 3600 + 31 * 60);
    EXPECT_EQ(r.update_time - r.insert_time, 15) << "insert_time 与 update_time 必须同属一个交易日";
}

TEST(ToOrderRecordTest, EmptyTimesFallBackToZero) {
    auto of = make_order_field();
    std::strcpy(of.InsertTime, "");
    std::strcpy(of.UpdateTime, "");

    auto r = to_order_record(of, "acc1", kTradingDay);
    EXPECT_EQ(r.insert_time, 0);
    EXPECT_EQ(r.update_time, 0);
}

TEST(ToOrderRecordTest, SessionCoordinatesCopiedForPersistence) {
    // #810: 柜台会话坐标必须随委托行落库，否则重启后 `OrderRefMap` 的会话维度无处恢复 ——
    // 重建出来的映射退回单键，跨会话同号立刻互相覆盖（重放时吞单 / order_sys_id 错配）。
    // 这条钉的是**源头**：`to_order_record` 不拷 `FrontID`/`SessionID` 就等于会话维度根本没进
    // 持久化链路，而且下游（`build_order_ext` / `fill_order_ext`）再正确也无从补救 ——
    // 它们各自的用例都只喂手写字段，抓不到这一处漏拷。
    auto of = make_order_field();
    of.FrontID = 1;
    of.SessionID = 5678;

    auto r = to_order_record(of, "acc1", kTradingDay);
    EXPECT_EQ(r.front_id, 1) << "a report's FrontID must reach the persisted record";
    EXPECT_EQ(r.session_id, 5678) << "a report's SessionID must reach the persisted record";

    // 柜台早期回报可能两维皆 0（未填）：原样落 0 = 「会话未知」档，不得被编造成某个会话。
    auto of_zero = make_order_field();
    auto r_zero = to_order_record(of_zero, "acc1", kTradingDay);
    EXPECT_EQ(r_zero.front_id, 0);
    EXPECT_EQ(r_zero.session_id, 0);
}

TEST(ToOrderRecordTest, SellCloseTodayMapping) {
    auto of = make_order_field();
    of.Direction = THOST_FTDC_D_Sell;
    of.CombOffsetFlag[0] = THOST_FTDC_OF_CloseToday;
    of.OrderPriceType = THOST_FTDC_OPT_AnyPrice;

    auto r = to_order_record(of, "acc1", kTradingDay);
    EXPECT_EQ(r.base.direction, dztrader::Direction::Short);
    EXPECT_EQ(r.base.position_effect, dztrader::PositionEffect::CloseToday);
    EXPECT_EQ(r.base.price_type, dztrader::PriceType::Market);
}

TEST(ToOrderRecordTest, SellCloseYesterdayMapping) {
    auto of = make_order_field();
    of.Direction = THOST_FTDC_D_Sell;
    of.CombOffsetFlag[0] = THOST_FTDC_OF_CloseYesterday;

    auto r = to_order_record(of, "acc1", kTradingDay);
    EXPECT_EQ(r.base.direction, dztrader::Direction::Short);
    EXPECT_EQ(r.base.position_effect, dztrader::PositionEffect::CloseYesterday);
}

TEST(ToOrderRecordTest, CloseMapping) {
    // CTP 通用平仓 (THOST_FTDC_OF_Close) -> DZ CLOSE (非 CLOSE_TODAY/CLOSE_YESTDAY)
    auto of = make_order_field();
    of.Direction = THOST_FTDC_D_Sell;
    of.CombOffsetFlag[0] = THOST_FTDC_OF_Close;

    auto r = to_order_record(of, "acc1", kTradingDay);
    EXPECT_EQ(r.base.direction, dztrader::Direction::Short);
    EXPECT_EQ(r.base.position_effect, dztrader::PositionEffect::Close);
}

TEST(ToOrderRecordTest, StatusAllTraded) {
    auto of = make_order_field();
    of.OrderStatus = THOST_FTDC_OST_AllTraded;
    of.VolumeTraded = 5;

    auto r = to_order_record(of, "acc1", kTradingDay);
    EXPECT_EQ(r.base.status, dztrader::OrderStatus::AllTraded);
}

TEST(ToOrderRecordTest, StatusCancelled) {
    auto of = make_order_field();
    of.OrderStatus = THOST_FTDC_OST_Canceled;
    of.VolumeTraded = 1;
    of.VolumeTotalOriginal = 5;

    auto r = to_order_record(of, "acc1", kTradingDay);
    EXPECT_EQ(r.base.status, dztrader::OrderStatus::Cancelled);
    // volume_canceled 留 0, 由 AccountSession 推导 (= volume - volume_traded = 4)
    EXPECT_EQ(r.volume_canceled, 0);
}

TEST(ToOrderRecordTest, NullTime) {
    auto of = make_order_field();
    std::strcpy(of.InsertTime, "");

    auto r = to_order_record(of, "acc1", kTradingDay);
    EXPECT_EQ(r.base.time, dztrader::Time::INVALID);  // 解析失败
}

TEST(ToOrderRecordTest, PriceTypeFak) {
    auto of = make_order_field();
    // CTP 没有专门的 FAK 标志, 由 LimitPrice + IOC + MV 推断
    of.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    of.TimeCondition = THOST_FTDC_TC_IOC;
    of.VolumeCondition = THOST_FTDC_VC_MV;

    auto r = to_order_record(of, "acc1", kTradingDay);
    // 当前实现: OrderPriceType 优先, 反推为 LIMIT
    // (FAK/FOK 在 OrderRecord 中无独立字段, AccountSession 不依赖此区分)
    EXPECT_EQ(r.base.price_type, dztrader::PriceType::Limit);
}

TEST(ToOrderRecordTest, UnknownStatusBecomesUnknown) {
    // 反转旧行为: 未知状态不得兜成 SUBMITTING (委托永久停非终态, 冻结不释放).
    auto of = make_order_field();
    of.OrderStatus = 'Z';

    UnknownEnumSink unknown;
    auto r = to_order_record(of, "acc1", kTradingDay, &unknown);
    EXPECT_EQ(r.base.status, dztrader::OrderStatus::Unknown);
    ASSERT_EQ(unknown.count, 1u);
    EXPECT_STREQ(unknown.items[0].category, kUnknownCategoryOrderStatus);
    EXPECT_EQ(unknown.items[0].raw_char, 'Z');
}

TEST(ToOrderRecordTest, UnknownOffsetBecomesUnknown) {
    auto of = make_order_field();
    of.CombOffsetFlag[0] = 'Z';

    UnknownEnumSink unknown;
    auto r = to_order_record(of, "acc1", kTradingDay, &unknown);
    EXPECT_EQ(r.base.position_effect, dztrader::PositionEffect::Unknown);
    ASSERT_EQ(unknown.count, 1u);
    EXPECT_STREQ(unknown.items[0].category, kUnknownCategoryPositionEffect);
}

TEST(ToOrderRecordTest, UnknownPriceTypeBecomesUnknown) {
    // 反转旧行为: 未知 OrderPriceType 不得兜成 LIMIT.
    auto of = make_order_field();
    of.OrderPriceType = 'Z';

    UnknownEnumSink unknown;
    auto r = to_order_record(of, "acc1", kTradingDay, &unknown);
    EXPECT_EQ(r.base.price_type, dztrader::PriceType::Unknown);
    ASSERT_EQ(unknown.count, 1u);
    EXPECT_STREQ(unknown.items[0].category, kUnknownCategoryPriceType);
    EXPECT_EQ(unknown.items[0].raw_char, 'Z');
}

TEST(ToOrderRecordTest, KnownCodesHaveNoUnknownEvidence) {
    auto of = make_order_field();
    UnknownEnumSink unknown;
    auto r = to_order_record(of, "acc1", kTradingDay, &unknown);
    EXPECT_EQ(r.base.position_effect, dztrader::PositionEffect::Open);
    EXPECT_EQ(r.base.price_type, dztrader::PriceType::Limit);
    EXPECT_EQ(r.base.status, dztrader::OrderStatus::PartTraded);
    EXPECT_TRUE(unknown.empty());
}

TEST(ToOrderRecordTest, UnknownDirectionBecomesUnknown) {
    // 回报方向只有买/卖两种: 读不懂的方向不得猜成 SHORT (净敞口符号会反向).
    auto of = make_order_field();
    of.Direction = 'Z';

    UnknownEnumSink unknown;
    auto r = to_order_record(of, "acc1", kTradingDay, &unknown);
    EXPECT_EQ(r.base.direction, dztrader::Direction::Unknown);
    ASSERT_EQ(unknown.count, 1u);
    EXPECT_STREQ(unknown.items[0].category, kUnknownCategoryDirection);
    EXPECT_EQ(unknown.items[0].raw_char, 'Z');
}

// ============================================================================
// to_trade_record
// ============================================================================

TEST(ToTradeRecordTest, BasicFields) {
    auto tf = make_trade_field();
    auto r = to_trade_record(tf, "acc1", kTradingDay);

    // base 字段
    EXPECT_EQ(r.base.order_id, 0);  // 留 0, AccountSession 后填
    EXPECT_STREQ(r.base.instrument_id, "IF2506");
    EXPECT_DOUBLE_EQ(r.base.price, 3900.0);
    EXPECT_EQ(r.base.volume, 2);
    EXPECT_EQ(r.base.direction, dztrader::Direction::Long);
    EXPECT_EQ(r.base.position_effect, dztrader::PositionEffect::Open);
    EXPECT_EQ(r.base.date, dztrader::Date{kTradingDay});
    EXPECT_EQ(r.base.time, dztrader::Time{9 * 3600 + 30 * 60 + 45});  // 09:30:45
    EXPECT_STREQ(r.base.account_id, "acc1");
    EXPECT_STREQ(r.base.exchange_id, "CFFEX");
    EXPECT_STREQ(r.base.trade_id, "T001");

    // 扩展字段 (schema v1 只有 trading_day 文本列; 无 time/date/commission 派生字段)
    EXPECT_STREQ(r.trading_day, "20260727");
}

// #802: 成交结算三字段 —— 柜台侧定位一笔成交需要「与交易所组合」，TradeID 单独不够，
// 因此把 CThostFtdcTradeField 的 SettlementID / BrokerOrderSeq / SequenceNo 原值带进
// TradeRecord（落库侧写 trades.ext）。字段名出处 = third_party/ctp 的
// ThostFtdcUserApiStruct.h `struct CThostFtdcTradeField`（linux / windows 两份一致）。
TEST(ToTradeRecordTest, SettlementFieldsMappedFromTradeField) {
    auto tf = make_trade_field();
    tf.SettlementID = 9021;  // 结算编号
    tf.BrokerOrderSeq = 77;  // 经纪公司报单编号
    tf.SequenceNo = 123456;  // 序号

    auto r = to_trade_record(tf, "acc1", kTradingDay);
    EXPECT_EQ(r.settlement_id, 9021);
    EXPECT_EQ(r.broker_order_seq, 77);
    EXPECT_EQ(r.sequence_no, 123456);
}

TEST(ToTradeRecordTest, SellCloseYesterdayMapping) {
    auto tf = make_trade_field();
    tf.Direction = THOST_FTDC_D_Sell;
    tf.OffsetFlag = THOST_FTDC_OF_CloseYesterday;

    auto r = to_trade_record(tf, "acc1", kTradingDay);
    EXPECT_EQ(r.base.direction, dztrader::Direction::Short);
    EXPECT_EQ(r.base.position_effect, dztrader::PositionEffect::CloseYesterday);
}

TEST(ToTradeRecordTest, SellCloseMapping) {
    auto tf = make_trade_field();
    tf.Direction = THOST_FTDC_D_Sell;
    tf.OffsetFlag = THOST_FTDC_OF_Close;

    auto r = to_trade_record(tf, "acc1", kTradingDay);
    EXPECT_EQ(r.base.direction, dztrader::Direction::Short);
    EXPECT_EQ(r.base.position_effect, dztrader::PositionEffect::Close);
}

TEST(ToTradeRecordTest, BuyCloseTodayMapping) {
    auto tf = make_trade_field();
    tf.Direction = THOST_FTDC_D_Buy;
    tf.OffsetFlag = THOST_FTDC_OF_CloseToday;

    auto r = to_trade_record(tf, "acc1", kTradingDay);
    EXPECT_EQ(r.base.direction, dztrader::Direction::Long);
    EXPECT_EQ(r.base.position_effect, dztrader::PositionEffect::CloseToday);
}

TEST(ToTradeRecordTest, UnknownOffsetBecomesUnknownNotOpen) {
    // 反转旧行为: 未知开平标志不得兜成 OPEN —— 平仓成交记成开仓会让持仓凭空放大.
    auto tf = make_trade_field();
    tf.OffsetFlag = 'Z';

    UnknownEnumSink unknown;
    auto r = to_trade_record(tf, "acc1", kTradingDay, &unknown);
    EXPECT_EQ(r.base.position_effect, dztrader::PositionEffect::Unknown);
    ASSERT_EQ(unknown.count, 1u);
    EXPECT_STREQ(unknown.items[0].category, kUnknownCategoryPositionEffect);
    EXPECT_EQ(unknown.items[0].raw_char, 'Z');
}

TEST(ToTradeRecordTest, UnknownDirectionBecomesUnknown) {
    // 成交方向同理: 未知方向不得猜成 SHORT.
    auto tf = make_trade_field();
    tf.Direction = 'Z';

    UnknownEnumSink unknown;
    auto r = to_trade_record(tf, "acc1", kTradingDay, &unknown);
    EXPECT_EQ(r.base.direction, dztrader::Direction::Unknown);
    ASSERT_EQ(unknown.count, 1u);
    EXPECT_STREQ(unknown.items[0].category, kUnknownCategoryDirection);
    EXPECT_EQ(unknown.items[0].raw_char, 'Z');
}

TEST(ToTradeRecordTest, KnownOffsetHasNoUnknownEvidence) {
    auto tf = make_trade_field();
    UnknownEnumSink unknown;
    auto r = to_trade_record(tf, "acc1", kTradingDay, &unknown);
    EXPECT_EQ(r.base.position_effect, dztrader::PositionEffect::Open);
    EXPECT_TRUE(unknown.empty());
}

// ============================================================================
// to_instrument_record（schema v2 / ADR 0071）
// ============================================================================

TEST(ToInstrumentRecordTest, Futures) {
    auto f = make_instrument_field();
    const auto r = to_instrument_record(f);

    // CFFEX 是国内期货所 -> instrument_id 不加后缀（契约 instrument §5）
    EXPECT_EQ(r.instrument_id, "IF2506");
    EXPECT_EQ(r.exchange_id, "CFFEX");
    EXPECT_EQ(r.instrument_name, "IF2506");
    EXPECT_EQ(r.product_class, "futures");
    EXPECT_EQ(r.product_id, "IF");
    EXPECT_DOUBLE_EQ(r.contract_size, 300);
    EXPECT_DOUBLE_EQ(r.step_size, 1.0);
    EXPECT_DOUBLE_EQ(r.price_tick, 0.2);
    EXPECT_EQ(r.list_date, parse_ctp_date("20260119").days_since_epoch());  // OpenDate
    EXPECT_EQ(r.last_trade_date,
              parse_ctp_date("20260619").days_since_epoch());  // ExpireDate = 最后交易日
    EXPECT_EQ(r.option_type, 0);                               // 非期权
    EXPECT_DOUBLE_EQ(r.option_strike, 0.0);
    EXPECT_TRUE(r.underlying_id.empty());
    EXPECT_EQ(r.updated_at, 0);  // 由调用方填 epoch ms
}

TEST(ToInstrumentRecordTest, NonCnFuturesExchangeGetsSuffix) {
    // SSE 在注册表内但非国内期货所 -> `.交易所id` 后缀（契约 instrument §5）
    auto f = make_instrument_field();
    std::strcpy(f.InstrumentID, "600547");
    std::strcpy(f.ExchangeID, "SSE");
    EXPECT_EQ(to_instrument_record(f).instrument_id, "600547.SSE");
}

TEST(ToInstrumentRecordTest, UnregisteredExchangeFallsBackToSuffix) {
    // 未登记交易所 fail-closed：is_cn_futures 返回 false -> 按「其余交易所」加后缀，
    // 不崩溃、不猜成国内期货所。
    auto f = make_instrument_field();
    std::strcpy(f.InstrumentID, "xx2701");
    std::strcpy(f.ExchangeID, "NEWEX");
    EXPECT_EQ(to_instrument_record(f).instrument_id, "xx2701.NEWEX");
}

TEST(ToInstrumentRecordTest, OptionCall) {
    auto f = make_instrument_field();
    std::strcpy(f.InstrumentID, "SR509C4800");
    std::strcpy(f.InstrumentName, "SR509C4800");
    f.ProductClass = THOST_FTDC_PC_Options;  // 场内期权 (fixture 缺省 Futures)
    f.OptionsType = THOST_FTDC_CP_CallOptions;
    f.StrikePrice = 4800.0;
    std::strcpy(f.UnderlyingInstrID, "SR509");

    const auto r = to_instrument_record(f);
    EXPECT_EQ(r.product_class, "option");
    EXPECT_EQ(r.option_type,
              static_cast<int32_t>(dztrader::OptionType::Call));  // 1（DB 文本由写端 bind 转）
    EXPECT_DOUBLE_EQ(r.option_strike, 4800.0);
    EXPECT_EQ(r.underlying_id, "SR509");
}

TEST(ToInstrumentRecordTest, OptionPut) {
    auto f = make_instrument_field();
    std::strcpy(f.InstrumentID, "SR509P4800");
    f.OptionsType = THOST_FTDC_CP_PutOptions;
    f.StrikePrice = 4800.0;

    const auto r = to_instrument_record(f);
    EXPECT_EQ(r.option_type, static_cast<int32_t>(dztrader::OptionType::Put));  // -1
    EXPECT_DOUBLE_EQ(r.option_strike, 4800.0);
}

TEST(ToInstrumentRecordTest, UnknownProductNotFutures) {
    // 未识别 ProductClass 暴露为字典兜底值 unknown (不猜测成期货)
    auto f = make_instrument_field();
    f.ProductClass = static_cast<TThostFtdcProductClassType>('Z');

    EXPECT_EQ(to_instrument_record(f).product_class, "unknown");
}

TEST(ToInstrumentRecordTest, SpotOptionIsOption) {
    // 商品期权 ProductClass=SpotOption('6') 非 Options('2') — 漏映射则全部
    // 商品期权变 unknown (v1 时代 default 兜底 'F' 蒙混, v2 必须显式映射)
    auto f = make_instrument_field();
    std::strcpy(f.InstrumentID, "sr509C4800");
    f.ProductClass = THOST_FTDC_PC_SpotOption;
    f.OptionsType = THOST_FTDC_CP_CallOptions;
    f.StrikePrice = 4800.0;
    std::strcpy(f.UnderlyingInstrID, "SR509");

    const auto r = to_instrument_record(f);
    EXPECT_EQ(r.product_class, "option");
    EXPECT_EQ(r.option_type, static_cast<int32_t>(dztrader::OptionType::Call));
}

TEST(ToInstrumentRecordTest, CombinationMapsToSpread) {
    // 《帧契约：合约信息》§6: CTP Combination -> spread
    auto f = make_instrument_field();
    f.ProductClass = THOST_FTDC_PC_Combination;
    EXPECT_EQ(to_instrument_record(f).product_class, "spread");
}

TEST(ToInstrumentRecordTest, SpotMapsToSpot) {
    // 《帧契约：合约信息》§6: CTP Spot -> spot
    auto f = make_instrument_field();
    f.ProductClass = THOST_FTDC_PC_Spot;
    EXPECT_EQ(to_instrument_record(f).product_class, "spot");
}

TEST(ToInstrumentRecordTest, TasMapsToTas) {
    // TAS 单列（ADR 0069 决策 11：AUTO 拒单原因要与「未识别」可区分）
    auto f = make_instrument_field();
    f.ProductClass = THOST_FTDC_PC_TAS;
    EXPECT_EQ(to_instrument_record(f).product_class, "tas");
}

/// 漂移守卫：CTP 映射产出的 `product_class` 必须能被写端取值域接受（契约 §6 的 18 值字典）。
/// 两份清单（映射枚举 → 文本 / 写端字典）若不一致，合法柜台数据会在写端被整批拒行。
TEST(ToInstrumentRecordTest, ProductClassTextIsAcceptedByWriteEndDictionary) {
    const TThostFtdcProductClassType kProductClasses[] = {
        THOST_FTDC_PC_Futures,
        THOST_FTDC_PC_Options,
        THOST_FTDC_PC_SpotOption,
        THOST_FTDC_PC_Combination,
        THOST_FTDC_PC_Spot,
        THOST_FTDC_PC_TAS,
        static_cast<TThostFtdcProductClassType>('Z'),
    };
    for (const TThostFtdcProductClassType product_class : kProductClasses) {
        auto f = make_instrument_field();
        f.ProductClass = product_class;
        EXPECT_TRUE(
            dztrader::marketstore::is_known_product_class(to_instrument_record(f).product_class))
            << "product_class raw=" << product_class;
    }
}

TEST(ToInstrumentRecordTest, EmptyDateIsNa) {
    // CTP 字段为空 -> dztrader::Date::INVALID.days_since_epoch()(0)，写端再落文本哨兵（绝不落
    // 1970-01-01）
    auto f = make_instrument_field();
    std::strcpy(f.OpenDate, "");
    std::strcpy(f.ExpireDate, "");

    const auto r = to_instrument_record(f);
    EXPECT_EQ(r.list_date, dztrader::Date::INVALID.days_since_epoch());
    EXPECT_EQ(r.last_trade_date, dztrader::Date::INVALID.days_since_epoch());
}

TEST(ToInstrumentRecordTest, NameIsUtf8) {
    // "沪" 的 GBK 字节. CTP SDK 在 Windows 与 Linux 上返回的都是 GBK
    // （Linux 实测见 #512：ErrorMsg 同样为 GBK；InstrumentName 走同一个 to_utf8_from_gbk）。
    const std::string gbk = std::string("\xBB\xA6", 2);
    auto f = make_instrument_field();
    std::strcpy(f.InstrumentName, gbk.c_str());

    const auto r = to_instrument_record(f);
    // 期望值硬编码且不经 to_utf8_from_gbk, 转换被改坏时两个平台都会红.
    EXPECT_EQ(r.instrument_name, std::string("\xE6\xB2\xAA", 3));  // GBK "沪" -> UTF-8 "沪"
}

TEST(ToInstrumentRecordTest, ProductIdAndUnderlyingId) {
    auto f = make_instrument_field();
    std::strcpy(f.ProductID, "rb");
    std::strcpy(f.UnderlyingInstrID, "rb2612");

    const auto r = to_instrument_record(f);
    EXPECT_EQ(r.product_id, "rb");
    // 国内期货所标的保持裸码（不加后缀）；「非期权行 underlying_id 必为 NULL」是写端
    // bind 的约束，映射层只负责平台命名空间。
    EXPECT_EQ(r.underlying_id, "rb2612");
}

TEST(ToInstrumentRecordTest, UnderlyingIdUsesPlatformNamespace) {
    // 契约 §5：underlying_id 也是平台 instrument_id——非国内期货所的标的需要加后缀，
    // 否则接这些市场的期权链会 JOIN 不到标的。
    auto f = make_instrument_field();
    std::strcpy(f.InstrumentID, "10004638");
    std::strcpy(f.ExchangeID, "SSE");
    f.ProductClass = THOST_FTDC_PC_SpotOption;
    f.OptionsType = THOST_FTDC_CP_CallOptions;
    std::strcpy(f.UnderlyingInstrID, "510050");

    const auto r = to_instrument_record(f);
    EXPECT_EQ(r.instrument_id, "10004638.SSE");
    EXPECT_EQ(r.underlying_id, "510050.SSE");
}

// ============================================================================
// to_instrument_brief (#578: 合约表扩字段)
// ============================================================================

TEST(ToInstrumentBriefTest, MapsEveryHotPathField) {
    // 字段映射对照 CThostFtdcInstrumentField (third_party/ctp/*/ThostFtdcUserApiStruct.h):
    // ProductID -> product_code, Min/MaxLimitOrderVolume + Min/MaxMarketOrderVolume ->
    // 四个下单量, IsTrading -> is_trading, PriceTick/VolumeMultiple -> 同名 double。
    auto f = make_instrument_field();
    std::strcpy(f.InstrumentID, "rb2701");
    std::strcpy(f.ExchangeID, "SHFE");
    std::strcpy(f.ProductID, "rb");
    f.VolumeMultiple = 10;
    f.PriceTick = 1.0;
    f.MinLimitOrderVolume = 2;
    f.MaxLimitOrderVolume = 500;
    f.MinMarketOrderVolume = 3;
    f.MaxMarketOrderVolume = 600;
    f.IsTrading = 1;

    const InstrumentBrief b = to_instrument_brief(f);

    EXPECT_EQ(b.exchange_id, "SHFE");
    EXPECT_EQ(b.product_code, "rb");
    EXPECT_DOUBLE_EQ(b.price_tick, 1.0);
    EXPECT_DOUBLE_EQ(b.volume_multiple, 10);
    EXPECT_EQ(b.min_limit_order_volume, 2);
    EXPECT_EQ(b.max_limit_order_volume, 500);
    EXPECT_EQ(b.min_market_order_volume, 3);
    EXPECT_EQ(b.max_market_order_volume, 600);
    EXPECT_EQ(b.product_class, dztrader::ProductClass::Futures);
    EXPECT_TRUE(b.is_trading);
    EXPECT_TRUE(b.split_today_yd) << "SHFE is in the today/yd split whitelist";
}

TEST(ToInstrumentBriefTest, SplitTodayYdIsExchangeWhitelistOnly) {
    // ADR 0069 决策 6: split_today_yd = (ExchangeID ∈ {SHFE, INE}), 白名单而非「排除其余」。
    // 未识别交易所按不支持处理 (false), 不靠「不认识就当普通交易所」猜。
    struct Case {
        const char* exchange_id;
        bool split;
    };
    const Case cases[] = {
        {"SHFE", true},  {"INE", true},   {"CFFEX", false}, {"DCE", false},
        {"CZCE", false}, {"GFEX", false}, {"XYZ", false},   {"", false},
    };
    for (const auto& c : cases) {
        auto f = make_instrument_field();
        std::strcpy(f.ExchangeID, c.exchange_id);
        EXPECT_EQ(to_instrument_brief(f).split_today_yd, c.split) << "exchange=" << c.exchange_id;
    }
}

TEST(ToInstrumentBriefTest, SplitTodayYdDoesNotTrustPositionDateType) {
    // ADR 0069 决策 6: PositionDateType 不在 CTP 文档「同交易所、每日更新」的字段集里,
    // 属柜台设置值。两侧都取与交易所白名单**相反**的值: 若有人把判据写成 PositionDateType,
    // 这两条断言会同时翻 —— 这正是本用例存在的意义。
    auto shfe = make_instrument_field();
    std::strcpy(shfe.ExchangeID, "SHFE");
    shfe.PositionDateType = THOST_FTDC_PDT_NoUseHistory;  // 柜台声称不区分今昨
    EXPECT_TRUE(to_instrument_brief(shfe).split_today_yd);

    auto cffex = make_instrument_field();
    std::strcpy(cffex.ExchangeID, "CFFEX");
    cffex.PositionDateType = THOST_FTDC_PDT_UseHistory;  // 柜台声称区分今昨
    EXPECT_FALSE(to_instrument_brief(cffex).split_today_yd);
}

TEST(ToInstrumentBriefTest, ZeroOrderVolumesStayZero) {
    // 实测生产库 (.dztrader_dev/db/trade.db, 17465 条) 有柜台把市价单最小/最大量给 0
    // (= 未提供/无限制)。映射层只搬运不猜默认值 —— 猜 1 会在风控打开后误拒合法委托。
    auto f = make_instrument_field();
    f.MinLimitOrderVolume = 0;
    f.MaxLimitOrderVolume = 0;
    f.MinMarketOrderVolume = 0;
    f.MaxMarketOrderVolume = 0;
    f.IsTrading = 0;

    const InstrumentBrief b = to_instrument_brief(f);

    EXPECT_EQ(b.min_limit_order_volume, 0);
    EXPECT_EQ(b.max_limit_order_volume, 0);
    EXPECT_EQ(b.min_market_order_volume, 0);
    EXPECT_EQ(b.max_market_order_volume, 0);
    EXPECT_FALSE(b.is_trading) << "CTP IsTrading == 0 means not tradable";
}

TEST(ToInstrumentBriefTest, OptionAndCombinationProductClass) {
    // product_class 与 to_instrument_record 同源: AUTO 的 fail-closed 白名单靠它判定
    // (ADR 0069 决策 11), 两张表若漂移会出现「持久化记录是期权、合约表当期货拆单」。
    auto f = make_instrument_field();
    f.ProductClass = THOST_FTDC_PC_Options;
    EXPECT_EQ(to_instrument_brief(f).product_class, dztrader::ProductClass::Option);
    f.ProductClass = THOST_FTDC_PC_Combination;
    EXPECT_EQ(to_instrument_brief(f).product_class, dztrader::ProductClass::Spread);
    f.ProductClass = static_cast<TThostFtdcProductClassType>('Z');
    EXPECT_EQ(to_instrument_brief(f).product_class, dztrader::ProductClass::Unknown);
}

TEST(ToInstrumentBriefTest, SharedFieldsMatchInstrumentRecord) {
    // 两份映射（持久化记录 `to_instrument_record` / 合约表视图 `to_instrument_brief`）对同一
    // CTP 字段必须给出相同结论。两条链各自维护（record 还要 GBK 转码 name，不适合互相派生），
    // 因此用交叉用例钉住漂移：任何一边单独改字段赋值，这里都会红。
    auto f = make_instrument_field();
    std::strcpy(f.ExchangeID, "SHFE");
    std::strcpy(f.ProductID, "rb");
    f.PriceTick = 1.0;
    f.VolumeMultiple = 10;
    f.MinLimitOrderVolume = 2;
    f.MaxLimitOrderVolume = 500;
    f.MinMarketOrderVolume = 3;
    f.MaxMarketOrderVolume = 600;
    f.ProductClass = THOST_FTDC_PC_Options;

    const dztrader::marketstore::InstrumentRecord record = to_instrument_record(f);
    const InstrumentBrief brief = to_instrument_brief(f);

    EXPECT_EQ(brief.exchange_id, record.exchange_id);
    EXPECT_EQ(brief.product_code, record.product_id);
    EXPECT_DOUBLE_EQ(brief.price_tick, record.price_tick);
    EXPECT_DOUBLE_EQ(brief.volume_multiple, record.contract_size);
    EXPECT_EQ(static_cast<int32_t>(brief.product_class),
              static_cast<int32_t>(dztrader::ProductClass::Option));
    EXPECT_EQ(record.product_class, "option");
    EXPECT_EQ(brief.min_limit_order_volume, f.MinLimitOrderVolume);
    EXPECT_EQ(brief.max_limit_order_volume, f.MaxLimitOrderVolume);
    EXPECT_EQ(brief.min_market_order_volume, f.MinMarketOrderVolume);
    EXPECT_EQ(brief.max_market_order_volume, f.MaxMarketOrderVolume);
}

// ============================================================================
// to_dz_trading_account
// ============================================================================

TEST(ToDzTradingAccountTest, BasicFields) {
    auto af = make_account_field();
    auto a = to_dz_trading_account(af, "acc1", kTradingDay);

    EXPECT_STREQ(a.account_id, "acc1");
    EXPECT_DOUBLE_EQ(a.balance, 100000.0);
    EXPECT_DOUBLE_EQ(a.available, 80000.0);
    EXPECT_DOUBLE_EQ(a.frozen, 5000.0);  // CTP FrozenMargin -> DZ frozen
    EXPECT_DOUBLE_EQ(a.commission, 100.0);
    EXPECT_DOUBLE_EQ(a.margin, 15000.0);  // CTP CurrMargin -> DZ margin
    EXPECT_DOUBLE_EQ(a.withdraw_quota, 70000.0);
    EXPECT_DOUBLE_EQ(a.deposit, 0.0);
    EXPECT_DOUBLE_EQ(a.withdraw, 0.0);
    EXPECT_EQ(a.date, dztrader::Date{kTradingDay});
}

// ============================================================================
// to_dz_position
// ============================================================================

TEST(ToDzPositionTest, LongPositionMapsFields) {
    auto pf = make_position_field();
    auto p = to_dz_position(pf, "acc1", kTradingDay, 1.0).value();

    EXPECT_STREQ(p.instrument_id, "IF2506");
    EXPECT_STREQ(p.exchange_id, "CFFEX");
    EXPECT_STREQ(p.account_id, "acc1");
    EXPECT_EQ(p.direction, dztrader::Direction::Long);
    EXPECT_EQ(p.volume, 10);
    EXPECT_EQ(p.frozen_volume, 3);           // LongFrozen(2) + ShortFrozen(1)
    EXPECT_DOUBLE_EQ(p.price, 3900.0);       // PositionCost / (Position * 1.0)
    EXPECT_DOUBLE_EQ(p.open_price, 3800.0);  // OpenCost / (Position * 1.0)
    EXPECT_EQ(p.today_volume, 6);            // TodayPosition
    EXPECT_EQ(p.yd_volume, 4);               // Position - TodayPosition (不是静态 YdPosition=6)
    EXPECT_EQ(p.date, dztrader::Date{kTradingDay});
}

TEST(ToDzPositionTest, StaticYdPositionIsNotCurrentYesterdayVolume) {
    // YdPosition 是交易日开始时的静态昨仓, 平昨后不减少. 当前昨仓 = Position - TodayPosition.
    // 夹具历史: 开盘昨仓 6, 盘中开 6 手今仓、平昨 2 手 → 当前今 6 / 昨 4 / 总 10.
    auto pf = make_position_field();
    auto p = to_dz_position(pf, "acc1", kTradingDay, 1.0).value();
    ASSERT_EQ(pf.YdPosition, 6);  // 静态值仍是 6, 不能当作当前昨仓
    EXPECT_EQ(p.yd_volume, 4);
    EXPECT_EQ(p.today_volume, 6);

    // 静态值本身变化不影响当前今昨拆分 (只由 Position / TodayPosition 决定).
    pf.YdPosition = 2;
    auto p2 = to_dz_position(pf, "acc1", kTradingDay, 1.0).value();
    EXPECT_EQ(p2.yd_volume, 4);
    EXPECT_EQ(p2.today_volume, 6);
}

TEST(ToDzPositionTest, ShfeTodayRowMapsAllVolumeToToday) {
    // SHFE/INE 今仓行: Position = 今天, TodayPosition = 今天, YdPosition = 0 → yd = 0.
    auto pf = make_position_field();
    std::strcpy(pf.ExchangeID, "SHFE");
    pf.Position = 6;
    pf.TodayPosition = 6;
    pf.YdPosition = 0;
    auto p = to_dz_position(pf, "acc1", kTradingDay, 1.0).value();
    EXPECT_EQ(p.volume, 6);
    EXPECT_EQ(p.today_volume, 6);
    EXPECT_EQ(p.yd_volume, 0);
}

TEST(ToDzPositionTest, ShfeYesterdayRowMapsAllVolumeToYesterday) {
    // SHFE/INE 昨仓行: Position = 剩余昨仓, TodayPosition = 0; YdPosition 是开盘静态昨仓,
    // 已平掉的昨仓不减少它 → today = 0, yd = 剩余昨仓 (不是 YdPosition).
    auto pf = make_position_field();
    std::strcpy(pf.ExchangeID, "SHFE");
    pf.Position = 3;  // 剩余昨仓 3
    pf.TodayPosition = 0;
    pf.YdPosition = 5;  // 开盘静态昨仓 5: 今日已平昨 2 手
    auto p = to_dz_position(pf, "acc1", kTradingDay, 1.0).value();
    EXPECT_EQ(p.volume, 3);
    EXPECT_EQ(p.today_volume, 0);
    EXPECT_EQ(p.yd_volume, 3);  // 旧口径会答 YdPosition=5
}

TEST(ToDzPositionTest, TodayPositionOutOfRangeIsClamped) {
    // 柜台坏数据: TodayPosition > Position 时 today 夹到 [0, Position], yd 由减法派生必 >= 0.
    auto pf = make_position_field();
    pf.Position = 5;
    pf.TodayPosition = 8;
    auto p = to_dz_position(pf, "acc1", kTradingDay, 1.0).value();
    EXPECT_EQ(p.volume, 5);
    EXPECT_EQ(p.today_volume, 5);
    EXPECT_EQ(p.yd_volume, 0);
    EXPECT_GE(p.today_volume, 0);
    EXPECT_GE(p.yd_volume, 0);

    // 另一侧越界同样夹取: 负 TodayPosition → today = 0, 全部计入昨仓.
    pf.TodayPosition = -3;
    auto p2 = to_dz_position(pf, "acc1", kTradingDay, 1.0).value();
    EXPECT_EQ(p2.volume, 5);
    EXPECT_EQ(p2.today_volume, 0);
    EXPECT_EQ(p2.yd_volume, 5);
}

TEST(ToDzPositionTest, VolumeMultipleScalesAveragePrice) {
    // PositionCost / OpenCost 都是金额: 两套均价 = 金额 / (持仓量 × 合约乘数)
    auto pf = make_position_field();
    auto p = to_dz_position(pf, "acc1", kTradingDay, 300.0).value();
    EXPECT_DOUBLE_EQ(p.price, 13.0);                   // 39000 / (10 * 300)
    EXPECT_DOUBLE_EQ(p.open_price, 38000.0 / 3000.0);  // 38000 / (10 * 300)
}

TEST(ToDzPositionTest, ShortPositionMapsDirection) {
    auto pf = make_position_field();
    pf.PosiDirection = THOST_FTDC_PD_Short;
    auto p = to_dz_position(pf, "acc1", kTradingDay, 1.0).value();
    EXPECT_EQ(p.direction, dztrader::Direction::Short);
}

TEST(ToDzPositionTest, NetPositionIsSkippedInsteadOfForcedLong) {
    // 净持仓('1') 是 CTP 文档定义的合法枚举, 但持仓查询实际按多/空返回 (ADR 0049 决策 9):
    // 返回 nullopt 由会话跳过该行 + WARN. 既不得归为多头 (凭空造持仓), 也不得登记成
    // 未知方向 (那会作废整轮快照, 进而让账户登录不上).
    auto pf = make_position_field();
    pf.PosiDirection = THOST_FTDC_PD_Net;

    UnknownEnumSink unknown;
    EXPECT_FALSE(to_dz_position(pf, "acc1", kTradingDay, 1.0, &unknown).has_value());
    EXPECT_TRUE(unknown.empty()) << "net direction is a legal enum, not unknown evidence";
}

TEST(ToDzPositionTest, ZeroPositionHasZeroPrice) {
    auto pf = make_position_field();
    pf.Position = 0;
    pf.PositionCost = 39000.0;
    auto p = to_dz_position(pf, "acc1", kTradingDay, 1.0).value();
    EXPECT_EQ(p.volume, 0);
    EXPECT_DOUBLE_EQ(p.price, 0.0);  // 避免除零
    EXPECT_DOUBLE_EQ(p.open_price, 0.0);
    // Position=0 时 TodayPosition 一并夹到 [0, 0]: 旧口径的负今仓 (today = -YdPosition) 是 bug.
    EXPECT_EQ(p.today_volume, 0);
    EXPECT_EQ(p.yd_volume, 0);
}

TEST(ToDzPositionTest, UnknownPosiDirectionBecomesUnknown) {
    // 反转旧行为: 未知方向不得兜成 LONG —— 空头被记成多头会让净敞口符号反向.
    auto pf = make_position_field();
    pf.PosiDirection = 'Z';

    UnknownEnumSink unknown;
    const auto p = to_dz_position(pf, "acc1", kTradingDay, 1.0, &unknown);
    ASSERT_TRUE(p.has_value());
    EXPECT_EQ(p->direction, dztrader::Direction::Unknown);
    ASSERT_EQ(unknown.count, 1u);
    EXPECT_STREQ(unknown.items[0].category, kUnknownCategoryDirection);
    EXPECT_EQ(unknown.items[0].raw_char, 'Z');
}

TEST(ToDzPositionTest, KnownDirectionsHaveNoUnknownEvidence) {
    UnknownEnumSink unknown;
    auto long_field = make_position_field();  // 缺省 Long('2')
    const auto long_pos = to_dz_position(long_field, "acc1", kTradingDay, 1.0, &unknown);
    ASSERT_TRUE(long_pos.has_value());
    EXPECT_EQ(long_pos->direction, dztrader::Direction::Long);

    auto short_field = make_position_field();
    short_field.PosiDirection = THOST_FTDC_PD_Short;
    const auto short_pos = to_dz_position(short_field, "acc1", kTradingDay, 1.0, &unknown);
    ASSERT_TRUE(short_pos.has_value());
    EXPECT_EQ(short_pos->direction, dztrader::Direction::Short);
    EXPECT_TRUE(unknown.empty());
}

// ============================================================================
// 账户身份字段 (ADR 0056): CTP 的 UserID 与 InvestorID 都取 account_id
// ============================================================================

/// 契约 td-config §2.3 / ADR 0056 决策 1-2：构造配置 → 账户 ID 经唯一填充入口
/// `fill_account_id` 填进认证 / 登录（UserID）与撤单 / 结算确认（InvestorID），证明两处
/// 同源（不再有独立的 user_id 字段）；下单路径的 InvestorID 同为该入口（ToInputOrderField）。
TEST(TdAccountIdentityTest, UserIdAndInvestorIdBothUseAccountId) {
    TdConfig cfg;
    AccountConfig acct;
    acct.account_id = "00001";
    cfg.accounts.push_back(acct);
    const std::string& account_id = cfg.accounts[0].account_id;

    CThostFtdcReqAuthenticateField auth{};
    CThostFtdcReqUserLoginField login{};
    CThostFtdcInputOrderActionField action{};
    CThostFtdcSettlementInfoConfirmField settle{};
    fill_account_id(auth.UserID, sizeof(auth.UserID), account_id);
    fill_account_id(login.UserID, sizeof(login.UserID), account_id);
    fill_account_id(action.InvestorID, sizeof(action.InvestorID), account_id);
    fill_account_id(settle.InvestorID, sizeof(settle.InvestorID), account_id);

    EXPECT_STREQ(auth.UserID, "00001");
    EXPECT_STREQ(login.UserID, "00001");
    EXPECT_STREQ(action.InvestorID, "00001");
    EXPECT_STREQ(settle.InvestorID, "00001");
}

/// 契约 td-config §2.3：超长必须报错而不是静默截断——填充层兜底为空串（柜台会拒绝），
/// 绝不截断成一个可能存在的其他账户。
TEST(TdAccountIdentityTest, OverlongAccountIdFillsEmptyInsteadOfTruncating) {
    CThostFtdcInputOrderActionField action{};
    fill_account_id(action.InvestorID, sizeof(action.InvestorID), "1234567890123");  // 13 字节
    EXPECT_STREQ(action.InvestorID, "");
}

// ============================================================================
// 撤单请求构造 (#553 / 契约 td-order「撤单定位语义」)
//
// 缺陷背景: `cancel_order()` 原先用 `FrontID + SessionID + OrderRef` 三元组定位 (前两者
// 是会话级字段, 重连后作废), 且缺 `UserID` / `InstrumentID` / `ExchangeID` /
// `OrderActionRef` 四个必填字段 —— **全仓没有任何测试断言过这些字段**, 所以缺陷一直在而
// 门禁全绿。本组把「构造出的请求长什么样」钉成契约: 方式 A 优先、方式 B 兜底、都没有则
// 本地失败 (返回空, 不发请求).
// ============================================================================

namespace {

/// 已拿到柜台回报的委托: 方式 A 的定位字段齐全 (OrderSysID 按回报原样, 含前导空格).
CancelContext cancel_ctx_with_sys_id() {
    return CancelContext{.order_ref = "000000000001",
                         .order_sys_id = "    900001",
                         .exchange_id = "CFFEX",
                         .instrument_id = "IF2506",
                         .front_id = 0,
                         .session_id = 0};
}

/// 刚提交、回报未到的委托: 只有方式 B 的定位字段.
CancelContext cancel_ctx_with_order_ref() {
    return CancelContext{.order_ref = "000000000002",
                         .order_sys_id = {},
                         .exchange_id = "SHFE",
                         .instrument_id = "rb2510",
                         .front_id = 5,
                         .session_id = 1234};
}

CancelBuildContext cancel_build_ctx() {
    CancelBuildContext b;
    b.account_id = "1000001";
    b.broker_id = "9999";
    b.order_action_ref = 7;
    b.request_id = 9;
    return b;
}

}  // namespace

TEST(ChooseCancelLocatorTest, PrefersOrderSysIdOverSessionTriple) {
    // 两个定位方式的字段同时齐: 必须选与会话无关的方式 A (#553 缺陷 A 的修法).
    CancelContext ctx = cancel_ctx_with_sys_id();
    ctx.front_id = 11;  // 旧会话值: 即便存在也不得让方式 B 抢先
    ctx.session_id = 222;
    EXPECT_EQ(choose_cancel_locator(ctx), CancelLocator::OrderSysId);
}

TEST(ChooseCancelLocatorTest, FallsBackToOrderRefWithoutOrderSysId) {
    EXPECT_EQ(choose_cancel_locator(cancel_ctx_with_order_ref()), CancelLocator::OrderRef);
}

TEST(ChooseCancelLocatorTest, OrderRefNeedsFrontAndSessionId) {
    // 方式 B 三个字段缺一不可 (CTP 原文), 缺了就退化成 None -> 本地失败.
    CancelContext no_front = cancel_ctx_with_order_ref();
    no_front.front_id = 0;
    EXPECT_EQ(choose_cancel_locator(no_front), CancelLocator::None);
    CancelContext no_session = cancel_ctx_with_order_ref();
    no_session.session_id = 0;
    EXPECT_EQ(choose_cancel_locator(no_session), CancelLocator::None);
    CancelContext no_ref = cancel_ctx_with_order_ref();
    no_ref.order_ref.clear();
    EXPECT_EQ(choose_cancel_locator(no_ref), CancelLocator::None);
}

TEST(ToInputOrderActionFieldTest, MethodAFillsAllRequiredFieldsAndOmitsSessionTriple) {
    const auto f = to_input_order_action_field(cancel_ctx_with_sys_id(), cancel_build_ctx());
    ASSERT_TRUE(f.has_value());
    // 公共必填 (CTP 原文): BrokerID / InvestorID / UserID / InstrumentID / ExchangeID /
    // ActionFlag / OrderActionRef
    EXPECT_STREQ(f->BrokerID, "9999");
    EXPECT_STREQ(f->InvestorID, "1000001");
    EXPECT_STREQ(f->UserID, "1000001") << "UserID was missing before #553";
    EXPECT_STREQ(f->InstrumentID, "IF2506");
    EXPECT_STREQ(f->ExchangeID, "CFFEX");
    EXPECT_EQ(f->ActionFlag, THOST_FTDC_AF_Delete);
    EXPECT_EQ(f->OrderActionRef, 7);
    EXPECT_EQ(f->RequestID, 9);
    // 方式 A 定位字段: OrderSysID 原样 (含空格)
    EXPECT_STREQ(f->OrderSysID, "    900001");
    // 会话级字段不得混进方式 A 的请求 (重连后已作废)
    EXPECT_STREQ(f->OrderRef, "");
    EXPECT_EQ(f->FrontID, 0);
    EXPECT_EQ(f->SessionID, 0);
}

TEST(ToInputOrderActionFieldTest, MethodBFillsOrderRefFrontAndSessionId) {
    const auto f = to_input_order_action_field(cancel_ctx_with_order_ref(), cancel_build_ctx());
    ASSERT_TRUE(f.has_value());
    EXPECT_STREQ(f->BrokerID, "9999");
    EXPECT_STREQ(f->InvestorID, "1000001");
    EXPECT_STREQ(f->UserID, "1000001");
    EXPECT_STREQ(f->InstrumentID, "rb2510");
    EXPECT_STREQ(f->ExchangeID, "SHFE");
    EXPECT_EQ(f->ActionFlag, THOST_FTDC_AF_Delete);
    EXPECT_EQ(f->OrderActionRef, 7);
    // 方式 B 定位字段
    EXPECT_STREQ(f->OrderRef, "000000000002");
    EXPECT_EQ(f->FrontID, 5);
    EXPECT_EQ(f->SessionID, 1234);
    EXPECT_STREQ(f->OrderSysID, "");
}

TEST(ToInputOrderActionFieldTest, FailsWithoutAnyLocator) {
    // 回报未到 (无 OrderSysID) 且会话三元组不齐: 本地失败, 不发半填请求.
    CancelContext ctx = cancel_ctx_with_order_ref();
    ctx.front_id = 0;
    ctx.session_id = 0;
    EXPECT_FALSE(to_input_order_action_field(ctx, cancel_build_ctx()).has_value());
}

TEST(ToInputOrderActionFieldTest, FailsWhenCommonRequiredFieldsMissing) {
    // ExchangeID / InstrumentID 是两条定位方式共同的必填字段, 缺了柜台必拒.
    CancelContext no_exchange = cancel_ctx_with_sys_id();
    no_exchange.exchange_id.clear();
    EXPECT_FALSE(to_input_order_action_field(no_exchange, cancel_build_ctx()).has_value());

    CancelContext no_instrument = cancel_ctx_with_sys_id();
    no_instrument.instrument_id.clear();
    EXPECT_FALSE(to_input_order_action_field(no_instrument, cancel_build_ctx()).has_value());
}

// ============================================================================
// to_transfer_serial_record (#933): CTP TransferSerialField -> 转账流水记录
// ============================================================================

namespace {

template <std::size_t N>
void copy_ts_text(char (&dst)[N], const char* src) {
    std::memset(dst, 0, N);
    const std::size_t len = std::strlen(src);
    const std::size_t count = len < (N - 1) ? len : (N - 1);
    std::memcpy(dst, src, count);
    dst[count] = '\0';
}

CThostFtdcTransferSerialField make_transfer_serial_field() {
    CThostFtdcTransferSerialField f{};
    f.PlateSerial = 123;
    copy_ts_text(f.TradeDate, "20261009");
    copy_ts_text(f.TradingDay, "20261009");
    copy_ts_text(f.TradeTime, "09:30:45");
    copy_ts_text(f.TradeCode, "202001");
    f.SessionID = 7;
    copy_ts_text(f.BankID, "0001");
    copy_ts_text(f.BankBranchID, "0000");
    f.BankAccType = '1';
    copy_ts_text(f.BankAccount, "6222000011112222");
    copy_ts_text(f.BankSerial, "BS0001");
    copy_ts_text(f.BrokerID, "9999");
    copy_ts_text(f.BrokerBranchID, "0000");
    f.FutureAccType = '1';
    copy_ts_text(f.InvestorID, "acc1");
    f.FutureSerial = 456;
    f.IdCardType = '0';
    copy_ts_text(f.IdentifiedCardNo, "ID123");
    copy_ts_text(f.CurrencyID, "CNY");
    f.TradeAmount = 12345.67;
    f.CustFee = 1.5;
    f.BrokerFee = 2.5;
    f.AvailabilityFlag = '1';
    copy_ts_text(f.OperatorCode, "OP01");
    copy_ts_text(f.BankNewAccount, "6222000033334444");
    f.ErrorID = 0;
    copy_ts_text(f.ErrorMsg, "ok");
    return f;
}

}  // namespace

TEST(ToTransferSerialRecordTest, MapsDirectionFromTradeCode) {
    auto f = make_transfer_serial_field();
    copy_ts_text(f.TradeCode, "202001");
    EXPECT_EQ(to_transfer_serial_record(f)->direction, "in");
    copy_ts_text(f.TradeCode, "102001");
    EXPECT_EQ(to_transfer_serial_record(f)->direction, "in");
    copy_ts_text(f.TradeCode, "202002");
    EXPECT_EQ(to_transfer_serial_record(f)->direction, "out");
    copy_ts_text(f.TradeCode, "102002");
    EXPECT_EQ(to_transfer_serial_record(f)->direction, "out");
    copy_ts_text(f.TradeCode, "202003");
    EXPECT_EQ(to_transfer_serial_record(f)->direction, "unknown");
    copy_ts_text(f.TradeCode, "");
    EXPECT_EQ(to_transfer_serial_record(f)->direction, "unknown");
}

TEST(ToTransferSerialRecordTest, MapsStatusFromAvailabilityFlag) {
    auto f = make_transfer_serial_field();
    f.AvailabilityFlag = '1';
    EXPECT_EQ(to_transfer_serial_record(f)->status, "valid");
    f.AvailabilityFlag = '2';
    EXPECT_EQ(to_transfer_serial_record(f)->status, "reversed");
    f.AvailabilityFlag = '0';
    EXPECT_EQ(to_transfer_serial_record(f)->status, "unconfirmed");
    f.AvailabilityFlag = '9';
    EXPECT_EQ(to_transfer_serial_record(f)->status, "unknown");
    f.AvailabilityFlag = '\0';
    EXPECT_EQ(to_transfer_serial_record(f)->status, "unknown");
}

TEST(ToTransferSerialRecordTest, ParsesTimeAndKeepsMinusOneForInvalid) {
    auto f = make_transfer_serial_field();
    copy_ts_text(f.TradeTime, "09:30:45");
    EXPECT_EQ(to_transfer_serial_record(f)->time, 9 * 3600 + 30 * 60 + 45);
    copy_ts_text(f.TradeTime, "00:00:00");
    EXPECT_EQ(to_transfer_serial_record(f)->time, 0);
    copy_ts_text(f.TradeTime, "99:99:99");
    EXPECT_EQ(to_transfer_serial_record(f)->time, -1);
    copy_ts_text(f.TradeTime, "");
    EXPECT_EQ(to_transfer_serial_record(f)->time, -1);
}

TEST(ToTransferSerialRecordTest, DateFallsBackToTradeDateThenRejects) {
    auto f = make_transfer_serial_field();
    copy_ts_text(f.TradingDay, "20261009");
    copy_ts_text(f.TradeDate, "20261008");
    auto rec = to_transfer_serial_record(f);
    ASSERT_TRUE(rec.has_value());
    EXPECT_STREQ(rec->date, "20261009");

    // TradingDay 非日历日（20260231）→ 回退 TradeDate。
    copy_ts_text(f.TradingDay, "20260231");
    copy_ts_text(f.TradeDate, "20261008");
    rec = to_transfer_serial_record(f);
    ASSERT_TRUE(rec.has_value());
    EXPECT_STREQ(rec->date, "20261008");

    // TradingDay 空 → 回退 TradeDate。
    copy_ts_text(f.TradingDay, "");
    copy_ts_text(f.TradeDate, "20261009");
    rec = to_transfer_serial_record(f);
    ASSERT_TRUE(rec.has_value());
    EXPECT_STREQ(rec->date, "20261009");

    // 两者都非法 → nullopt（调用方 WARN 跳过该行）。
    copy_ts_text(f.TradingDay, "bad");
    copy_ts_text(f.TradeDate, "20261340");
    EXPECT_FALSE(to_transfer_serial_record(f).has_value());
}

TEST(ToTransferSerialRecordTest, NonFiniteAmountRejected) {
    auto f = make_transfer_serial_field();
    f.TradeAmount = std::numeric_limits<double>::quiet_NaN();
    EXPECT_FALSE(to_transfer_serial_record(f).has_value());
    f.TradeAmount = std::numeric_limits<double>::infinity();
    EXPECT_FALSE(to_transfer_serial_record(f).has_value());
}

TEST(ToTransferSerialRecordTest, BuildsSerialKeyFromRawFields) {
    auto f = make_transfer_serial_field();
    f.PlateSerial = 123;
    f.FutureSerial = 456;
    copy_ts_text(f.TradeCode, "202001");
    copy_ts_text(f.BankSerial, "BS0001");
    EXPECT_EQ(to_transfer_serial_record(f)->serial_key, "202001|123|BS0001|456");

    // 首尾空白被 trim（CTP 定长数组可能带尾随空格）。
    copy_ts_text(f.TradeCode, "202002");
    copy_ts_text(f.BankSerial, " BS0099 ");
    EXPECT_EQ(to_transfer_serial_record(f)->serial_key, "202002|123|BS0099|456");
}

TEST(ToTransferSerialRecordTest, ExtHasAll27LiteralKeysAndNoPassword) {
    auto f = make_transfer_serial_field();
    copy_ts_text(f.TradeCode, "202001");
    copy_ts_text(f.TradingDay, "20261009");
    copy_ts_text(f.TradeTime, "09:30:45");
    copy_ts_text(f.TradeDate, "20261008");
    f.AvailabilityFlag = '2';
    f.TradeAmount = 1000.25;
    f.PlateSerial = 9;
    f.SessionID = 8;
    f.FutureSerial = 7;
    f.ErrorID = 0;
    copy_ts_text(f.ErrorMsg, "");
    const auto rec = to_transfer_serial_record(f);
    ASSERT_TRUE(rec.has_value());
    const nlohmann::json ext = nlohmann::json::parse(rec->ext);

    const std::vector<std::string> keys{
        "plate_serial",     "trade_date",         "trading_day",       "trade_time",
        "trade_code",       "session_id",         "bank_id",           "bank_branch_id",
        "bank_acc_type",    "bank_account",       "bank_serial",       "broker_id",
        "broker_branch_id", "future_acc_type",    "investor_id",       "future_serial",
        "id_card_type",     "identified_card_no", "currency_id",       "trade_amount",
        "cust_fee",         "broker_fee",         "availability_flag", "operator_code",
        "bank_new_account", "error_id",           "error_msg"};
    ASSERT_EQ(keys.size(), 27u);
    for (const auto& key : keys) {
        EXPECT_TRUE(ext.contains(key)) << "missing ext key " << key;
    }
    EXPECT_EQ(ext.size(), 27u) << "ext must contain exactly the 27 documented keys";
    for (const auto& [key, value] : ext.items()) {
        const std::string lower = [&key] {
            std::string s = key;
            for (auto& c : s) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return s;
        }();
        EXPECT_EQ(lower.find("password"), std::string::npos) << "password key leaked: " << key;
    }

    // 数值字段为 JSON number，映射列原文保留。
    EXPECT_TRUE(ext.at("plate_serial").is_number_integer());
    EXPECT_EQ(ext.at("plate_serial").get<int>(), 9);
    EXPECT_TRUE(ext.at("session_id").is_number_integer());
    EXPECT_EQ(ext.at("session_id").get<int>(), 8);
    EXPECT_TRUE(ext.at("future_serial").is_number_integer());
    EXPECT_EQ(ext.at("future_serial").get<int>(), 7);
    EXPECT_TRUE(ext.at("error_id").is_number_integer());
    EXPECT_TRUE(ext.at("trade_amount").is_number_float());
    EXPECT_DOUBLE_EQ(ext.at("trade_amount").get<double>(), 1000.25);
    EXPECT_TRUE(ext.at("cust_fee").is_number_float());
    EXPECT_DOUBLE_EQ(ext.at("cust_fee").get<double>(), 1.5);
    EXPECT_TRUE(ext.at("broker_fee").is_number_float());

    // 原始值保留（trade_code / availability_flag / trading_day / trade_time）。
    EXPECT_EQ(ext.at("trade_code").get<std::string>(), "202001");
    EXPECT_EQ(ext.at("availability_flag").get<std::string>(), "2");
    EXPECT_EQ(ext.at("trading_day").get<std::string>(), "20261009");
    EXPECT_EQ(ext.at("trade_time").get<std::string>(), "09:30:45");
    EXPECT_EQ(ext.at("trade_date").get<std::string>(), "20261008");
    EXPECT_EQ(ext.at("error_msg").get<std::string>(), "");
    EXPECT_FALSE(ext.contains("account_id")) << "AccountID is carried by the public column";
    EXPECT_FALSE(ext.contains("long_customer_name"));
}
