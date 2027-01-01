#ifndef DZTRADER_STRATEGY_API_TESTS_BAR_TEST_DATA_H_
#define DZTRADER_STRATEGY_API_TESTS_BAR_TEST_DATA_H_

#include <dztrader/bar/types.h>
#include <dztrader/structs.h>

#include <algorithm>
#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

namespace dztrader::strategy_api::test {

/// @brief 09:00 的交易日内秒
inline constexpr int32_t TSEC_09_00 = 54000;
/// @brief 15:00 的交易日内秒
inline constexpr int32_t TSEC_15_00 = 75600;
/// @brief 夜盘小节（21:00）的交易日内秒
inline constexpr int32_t TSEC_21_00 = 10800;
/// @brief 夜盘小节结束（次日 02:30）的交易日内秒
inline constexpr int32_t TSEC_02_30 = 30600;
/// @brief 早盘小节开始（09:30）的交易日内秒
inline constexpr int32_t TSEC_09_30 = 55800;
/// @brief 早盘小节结束（11:30）的交易日内秒
inline constexpr int32_t TSEC_11_30 = 63000;
/// @brief 午盘小节开始（13:00）的交易日内秒
inline constexpr int32_t TSEC_13_00 = 68400;
/// @brief 10:00 的交易日内秒
inline constexpr int32_t TSEC_10_00 = 57600;
/// @brief 10:15 的交易日内秒
inline constexpr int32_t TSEC_10_15 = 58500;
/// @brief 10:30 的交易日内秒
inline constexpr int32_t TSEC_10_30 = 59400;
/// @brief 11:00 的交易日内秒
inline constexpr int32_t TSEC_11_00 = 61200;
/// @brief 13:30 的交易日内秒
inline constexpr int32_t TSEC_13_30 = 70200;

/// @brief tick→bar 测试默认交易日
inline constexpr dztrader::Date TRADING_DAY{20000};

/// @brief 构造一笔 tick→bar 测试用行情快照
inline dztrader::Tick make_tick(dztrader::Time clock,
                                double last_price,
                                dztrader::Volume volume,
                                double turnover,
                                dztrader::LargeVolume open_interest,
                                dztrader::Date date = TRADING_DAY) {
    dztrader::Tick tick{};
    tick.date = date;
    tick.time = clock;
    tick.last_price = last_price;
    tick.volume = volume;
    tick.turnover = turnover;
    tick.open_interest = open_interest;
    return tick;
}

/// @brief 测试工厂便捷重载：墙钟秒数（0..86399）显式构造成 `dztrader::Time`
///
/// 公开头已去掉 `int32_t` 的隐式转换（ADR 0101 决策 10）；测试里大量字面量墙钟秒
/// （`9 * 3600 + 30`）经此重载统一在构造点显式 `Time{...}`，不改变任何行为。
inline dztrader::Tick make_tick(int32_t clock_secs,
                                double last_price,
                                dztrader::Volume volume,
                                double turnover,
                                dztrader::LargeVolume open_interest,
                                dztrader::Date date = TRADING_DAY) {
    return make_tick(dztrader::Time{clock_secs}, last_price, volume, turnover, open_interest, date);
}

/// @brief 构造一笔日线测试用行情快照（当日累计 OHLC 由调用方给出）
inline dztrader::Tick make_daily_tick(dztrader::Time clock,
                                      double open_price,
                                      double highest_price,
                                      double lowest_price,
                                      double last_price,
                                      dztrader::Volume volume,
                                      double turnover,
                                      dztrader::LargeVolume open_interest,
                                      dztrader::Date date = TRADING_DAY) {
    dztrader::Tick tick = make_tick(clock, last_price, volume, turnover, open_interest, date);
    tick.open_price = open_price;
    tick.highest_price = highest_price;
    tick.lowest_price = lowest_price;
    return tick;
}

/// @brief 测试工厂便捷重载：墙钟秒数（0..86399）显式构造成 `dztrader::Time`
inline dztrader::Tick make_daily_tick(int32_t clock_secs,
                                      double open_price,
                                      double highest_price,
                                      double lowest_price,
                                      double last_price,
                                      dztrader::Volume volume,
                                      double turnover,
                                      dztrader::LargeVolume open_interest,
                                      dztrader::Date date = TRADING_DAY) {
    return make_daily_tick(dztrader::Time{clock_secs}, open_price, highest_price, lowest_price,
                           last_price, volume, turnover, open_interest, date);
}

/// @brief 一次 bar 事件的通知类型
enum class EventKind { Open, Update, Close };

/// @brief sink 收到的一次 bar 事件（携带该时刻的 bar 快照与触发 tick 的竞价相位）
struct BarEvent {
    EventKind kind;
    dztrader::bar::Bar bar;
    bool is_auction = false;  ///< 触发本次回调的 tick 是否处于 Open 竞价窗口
};

/// @brief 记录完整事件序列的手写 fake sink（仓库零 GMock）
class RecordingSink {
public:
    void on_bar_open(const dztrader::bar::Bar& bar, bool is_auction) {
        events.push_back({EventKind::Open, bar, is_auction});
    }
    void on_bar_update(const dztrader::bar::Bar& bar, bool is_auction) {
        events.push_back({EventKind::Update, bar, is_auction});
    }
    void on_bar_close(const dztrader::bar::Bar& bar, bool is_auction) {
        events.push_back({EventKind::Close, bar, is_auction});
    }

    std::vector<BarEvent> events;
};

/// @brief 断言两根 bar 的全部公开字段一致
inline void expect_bar_equal(const dztrader::bar::Bar& actual, const dztrader::bar::Bar& expected) {
    EXPECT_EQ(actual.date, expected.date);
    EXPECT_EQ(actual.begin_sec, expected.begin_sec);
    EXPECT_EQ(actual.last_tick_sec, expected.last_tick_sec);
    EXPECT_EQ(actual.period_sec, expected.period_sec);
    EXPECT_DOUBLE_EQ(actual.open, expected.open);
    EXPECT_DOUBLE_EQ(actual.high, expected.high);
    EXPECT_DOUBLE_EQ(actual.low, expected.low);
    EXPECT_DOUBLE_EQ(actual.close, expected.close);
    EXPECT_EQ(actual.volume, expected.volume);
    EXPECT_DOUBLE_EQ(actual.turnover, expected.turnover);
    EXPECT_EQ(actual.open_interest, expected.open_interest);
    EXPECT_EQ(actual.cum_volume, expected.cum_volume);
    EXPECT_DOUBLE_EQ(actual.cum_turnover, expected.cum_turnover);
    EXPECT_EQ(actual.is_final, expected.is_final);
}

/// @brief 收集完整 bar 序列：已收 bar 按 close 事件顺序，末尾补当前形成中 bar
///
/// builder 类型模板化：日内容与日线 builder 都有 has_current_bar() / current_bar()，
/// 差分测试与多周期矩阵测试共用同一实现（避免两份逐字重复的收集器）。
template <class Builder>
std::vector<dztrader::bar::Bar> emitted_bars(const RecordingSink& sink, const Builder& builder) {
    std::vector<dztrader::bar::Bar> bars;
    for (const BarEvent& event : sink.events) {
        if (event.kind == EventKind::Close) {
            bars.push_back(event.bar);
        }
    }
    if (builder.has_current_bar()) {
        bars.push_back(builder.current_bar());
    }
    return bars;
}

/// @brief 统计某一类 bar 事件的通知次数
inline int count_events(const RecordingSink& sink, EventKind kind) {
    return static_cast<int>(
        std::count_if(sink.events.begin(), sink.events.end(),
                      [kind](const BarEvent& event) { return event.kind == kind; }));
}

/// @brief 最后一类 bar 事件携带的 bar（不存在返回 nullptr）
inline const dztrader::bar::Bar* last_event_bar(const RecordingSink& sink, EventKind kind) {
    for (auto it = sink.events.rbegin(); it != sink.events.rend(); ++it) {
        if (it->kind == kind) {
            return &it->bar;
        }
    }
    return nullptr;
}

/// @brief 单小节当日盘表（09:00–15:00），tick→bar 测试的公共合法表
inline constexpr dztrader::TradingSessionTable day_session_table() {
    dztrader::TradingSessionTable table{};
    table.session_count = 1;
    table.sessions[0] = dztrader::TradingSession{TSEC_09_00, TSEC_15_00};
    return table;
}

/// @brief 日盘三段小节表：09:00–10:15、10:30–11:30、13:30–15:00
///
/// 早盘休息 10:15–10:30 落在 1 小时桶 10:00–11:00 内部，用于验证「跨休息拼根」：
/// 休息前后的 tick 进入同一根 1 小时 bar，不按小节切根。
inline constexpr dztrader::TradingSessionTable day_break_session_table() {
    dztrader::TradingSessionTable table{};
    table.session_count = 3;
    table.sessions[0] = dztrader::TradingSession{TSEC_09_00, TSEC_10_15};
    table.sessions[1] = dztrader::TradingSession{TSEC_10_30, TSEC_11_30};
    table.sessions[2] = dztrader::TradingSession{TSEC_13_30, TSEC_15_00};
    return table;
}

/// @brief 夜盘 + 日盘多小节表：21:00–次日 02:30、09:30–11:30、13:00–15:00
///
/// 夜盘跨午夜且早于日盘（18:00 锚点下夜盘 tsec 更小），两个日盘小节之间存在
/// 11:30–13:00 的休息时段。
inline constexpr dztrader::TradingSessionTable commodity_session_table() {
    dztrader::TradingSessionTable table{};
    table.session_count = 3;
    table.sessions[0] = dztrader::TradingSession{TSEC_21_00, TSEC_02_30};
    table.sessions[1] = dztrader::TradingSession{TSEC_09_30, TSEC_11_30};
    table.sessions[2] = dztrader::TradingSession{TSEC_13_00, TSEC_15_00};
    return table;
}

/// @brief 单小节日盘表 + 开盘竞价窗口 08:59:00–08:59:59（目标小节 0 的首桶 09:00）
inline constexpr dztrader::TradingSessionTable day_auction_session_table() {
    dztrader::TradingSessionTable table = day_session_table();
    table.auction_count = 1;
    table.auctions[0] =
        dztrader::AuctionWindow{dztrader::AuctionKind::Open, 0, TSEC_09_00 - 60, TSEC_09_00 - 1};
    return table;
}

/// @brief 商品多小节表 + 三个竞价窗口，长度不同：
///        夜盘开盘 20:59:30–20:59:59（30 秒，归 21:00 首桶）、
///        早盘开盘 09:28:30–09:29:59（90 秒，归 09:30 首桶）、
///        午盘收盘 14:58:00–15:00:00（120 秒，按普通 tick 处理、含小节末端）
inline constexpr dztrader::TradingSessionTable commodity_auction_session_table() {
    dztrader::TradingSessionTable table = commodity_session_table();
    table.auction_count = 3;
    table.auctions[0] =
        dztrader::AuctionWindow{dztrader::AuctionKind::Open, 0, TSEC_21_00 - 30, TSEC_21_00 - 1};
    table.auctions[1] =
        dztrader::AuctionWindow{dztrader::AuctionKind::Open, 1, TSEC_09_30 - 90, TSEC_09_30 - 1};
    table.auctions[2] =
        dztrader::AuctionWindow{dztrader::AuctionKind::Close, 2, TSEC_15_00 - 120, TSEC_15_00};
    return table;
}

/// @brief 竞价窗口与前一小节重叠的表：11:00–11:29 是午盘（13:00）开盘竞价窗口，
///        同时落在早盘小节 09:00–11:30 内，用于验证「窗口命中优先于 session 判定」
inline constexpr dztrader::TradingSessionTable overlapping_auction_session_table() {
    dztrader::TradingSessionTable table{};
    table.session_count = 2;
    table.sessions[0] = dztrader::TradingSession{TSEC_09_00, TSEC_11_30};
    table.sessions[1] = dztrader::TradingSession{TSEC_13_00, TSEC_15_00};
    table.auction_count = 1;
    table.auctions[0] =
        dztrader::AuctionWindow{dztrader::AuctionKind::Open, 1, TSEC_11_00, TSEC_11_30 - 60};
    return table;
}

/// @brief 日盘三段小节表 + 10:30 小节的开盘竞价窗口 10:16:00–10:16:59
///
/// 粗周期（1 小时）下该窗口的目标桶 floor(10:30 / 1h) = 10:00，与 10:00–10:15 小节
/// 的 tick 同桶（拼根），用于验证「目标桶已有场内 tick 时不覆盖已公开 O/H/L」。
inline constexpr dztrader::TradingSessionTable day_break_auction_session_table() {
    dztrader::TradingSessionTable table = day_break_session_table();
    table.auction_count = 1;
    table.auctions[0] =
        dztrader::AuctionWindow{dztrader::AuctionKind::Open, 1, TSEC_10_15 + 60, TSEC_10_15 + 119};
    return table;
}

}  // namespace dztrader::strategy_api::test

#endif  // DZTRADER_STRATEGY_API_TESTS_BAR_TEST_DATA_H_
