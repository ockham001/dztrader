/**
 * @file trading_sessions_seed.cpp
 * @brief 交易小节 / 集合竞价种子数据（90 期货品种 + 3 交易所默认）
 *
 * **本文件的数据由旧系统 `system.db` 的 `commonAttribute`（2026-12-03 版）机械导出**：
 * 90 行只有 6 种「小节 + 竞价」组合，先按组合去重成 6 个模式，再列 90 行
 * `(key, exchange_id, pattern)`。交易所归属来自同库 `allSymbol.symbol` 的品种前缀映射。
 *
 * 唯一手工修正：`wr`（线材）源表 `callAuction1 = 20:59:00` 但无夜盘小节（线材已无夜盘，
 * 2021 年数据残留），按 `08:59:00` 写入并归入 day-only 模式——见
 * `trading_sessions.h` 文件头。
 *
 * 时间口径：**墙钟秒**（距午夜 0..86399，端点含）。竞价窗口由源数据 `callAuction1/2` 的
 * 整分钟展开为 `[t, t+59]`；`callAuction1 == callAuction2` 的品种去重成一个窗口。
 */
#include <dztrader/platformstore/trading_sessions.h>

namespace dztrader::platformstore {

namespace {

// ── 6 种模式（下标 = ProductPattern；时间 = 墙钟秒） ──

// NightDay: 45 品种
constexpr TimeRange kSessions_NightDay[] = {
    {75600, 82800}, {32400, 36900}, {37800, 41400}, {48600, 54000}};
constexpr TimeRange kAuctions_NightDay[] = {{32340, 32399}, {75540, 75599}};

// DayOnly: 22 品种
constexpr TimeRange kSessions_DayOnly[] = {{32400, 36900}, {37800, 41400}, {48600, 54000}};
constexpr TimeRange kAuctions_DayOnly[] = {{32340, 32399}};

// NightTo2359: 10 品种
constexpr TimeRange kSessions_NightTo2359[] = {
    {75600, 86399}, {0, 3600}, {32400, 36900}, {37800, 41400}, {48600, 54000}};
constexpr TimeRange kAuctions_NightTo2359[] = {{32340, 32399}, {75540, 75599}};

// NightTo0230: 5 品种
constexpr TimeRange kSessions_NightTo0230[] = {
    {75600, 86399}, {0, 9000}, {32400, 36900}, {37800, 41400}, {48600, 54000}};
constexpr TimeRange kAuctions_NightTo0230[] = {{32340, 32399}, {75540, 75599}};

// CffexBond: 4 品种
constexpr TimeRange kSessions_CffexBond[] = {{34200, 41400}, {46800, 54900}};
constexpr TimeRange kAuctions_CffexBond[] = {{34140, 34199}};

// CffexIndex: 4 品种
constexpr TimeRange kSessions_CffexIndex[] = {{34200, 41400}, {46800, 54000}};
constexpr TimeRange kAuctions_CffexIndex[] = {{34140, 34199}};

// 交易所默认（SSE / SZSE / BSE）：09:30–11:30 + 13:00–15:00，开盘竞价 09:15–09:25
constexpr TimeRange kSessions_ExchangeDefault[] = {{34200, 41400}, {46800, 54000}};
constexpr TimeRange kAuctions_ExchangeDefault[] = {{33300, 33900}};

constexpr SessionPattern make_pattern(std::span<const TimeRange> sessions,
                                      std::span<const TimeRange> auctions) {
    SessionPattern pattern;
    pattern.session_count = static_cast<std::int32_t>(sessions.size());
    for (std::size_t i = 0; i < sessions.size(); ++i) {
        pattern.sessions[i] = sessions[i];
    }
    pattern.auction_count = static_cast<std::int32_t>(auctions.size());
    for (std::size_t i = 0; i < auctions.size(); ++i) {
        pattern.auctions[i] = auctions[i];
    }
    return pattern;
}

constexpr SessionPattern kPatterns[] = {
    make_pattern(kSessions_NightDay, kAuctions_NightDay),
    make_pattern(kSessions_DayOnly, kAuctions_DayOnly),
    make_pattern(kSessions_NightTo2359, kAuctions_NightTo2359),
    make_pattern(kSessions_NightTo0230, kAuctions_NightTo0230),
    make_pattern(kSessions_CffexBond, kAuctions_CffexBond),
    make_pattern(kSessions_CffexIndex, kAuctions_CffexIndex),
};

constexpr ExchangeSessionSeed kExchangeSeeds[] = {
    {"SSE", make_pattern(kSessions_ExchangeDefault, kAuctions_ExchangeDefault)},
    {"SZSE", make_pattern(kSessions_ExchangeDefault, kAuctions_ExchangeDefault)},
    {"BSE", make_pattern(kSessions_ExchangeDefault, kAuctions_ExchangeDefault)},
};

constexpr ProductSessionSeed kProductSeeds[] = {
    {"rb", "SHFE", ProductPattern::NightDay},    {"hc", "SHFE", ProductPattern::NightDay},
    {"i", "DCE", ProductPattern::NightDay},      {"jm", "DCE", ProductPattern::NightDay},
    {"j", "DCE", ProductPattern::NightDay},      {"ZC", "CZCE", ProductPattern::NightDay},
    {"FG", "CZCE", ProductPattern::NightDay},    {"SF", "CZCE", ProductPattern::DayOnly},
    {"SM", "CZCE", ProductPattern::DayOnly},     {"wr", "SHFE", ProductPattern::DayOnly},
    {"cu", "SHFE", ProductPattern::NightTo2359}, {"bc", "INE", ProductPattern::NightTo2359},
    {"al", "SHFE", ProductPattern::NightTo2359}, {"ao", "SHFE", ProductPattern::NightTo2359},
    {"zn", "SHFE", ProductPattern::NightTo2359}, {"ad", "SHFE", ProductPattern::NightTo2359},
    {"pb", "SHFE", ProductPattern::NightTo2359}, {"ni", "SHFE", ProductPattern::NightTo2359},
    {"ss", "SHFE", ProductPattern::NightTo2359}, {"sn", "SHFE", ProductPattern::NightTo2359},
    {"si", "GFEX", ProductPattern::DayOnly},     {"ps", "GFEX", ProductPattern::DayOnly},
    {"lc", "GFEX", ProductPattern::DayOnly},     {"li", "GFEX", ProductPattern::DayOnly},
    {"sc", "INE", ProductPattern::NightTo0230},  {"lu", "INE", ProductPattern::NightDay},
    {"fu", "SHFE", ProductPattern::NightDay},    {"pg", "DCE", ProductPattern::NightDay},
    {"bu", "SHFE", ProductPattern::NightDay},    {"ru", "SHFE", ProductPattern::NightDay},
    {"nr", "INE", ProductPattern::NightDay},     {"br", "SHFE", ProductPattern::NightDay},
    {"PX", "CZCE", ProductPattern::NightDay},    {"TA", "CZCE", ProductPattern::NightDay},
    {"PR", "CZCE", ProductPattern::NightDay},    {"MA", "CZCE", ProductPattern::NightDay},
    {"l", "DCE", ProductPattern::NightDay},      {"pp", "DCE", ProductPattern::NightDay},
    {"v", "DCE", ProductPattern::NightDay},      {"eg", "DCE", ProductPattern::NightDay},
    {"eb", "DCE", ProductPattern::NightDay},     {"bz", "DCE", ProductPattern::NightDay},
    {"UR", "CZCE", ProductPattern::DayOnly},     {"SA", "CZCE", ProductPattern::NightDay},
    {"SH", "CZCE", ProductPattern::NightDay},    {"PF", "CZCE", ProductPattern::NightDay},
    {"sp", "SHFE", ProductPattern::NightDay},    {"bb", "DCE", ProductPattern::DayOnly},
    {"fb", "DCE", ProductPattern::DayOnly},      {"lg", "DCE", ProductPattern::NightDay},
    {"PL", "CZCE", ProductPattern::NightDay},    {"op", "SHFE", ProductPattern::NightDay},
    {"a", "DCE", ProductPattern::NightDay},      {"b", "DCE", ProductPattern::NightDay},
    {"RS", "CZCE", ProductPattern::DayOnly},     {"PK", "CZCE", ProductPattern::DayOnly},
    {"m", "DCE", ProductPattern::NightDay},      {"RM", "CZCE", ProductPattern::NightDay},
    {"y", "DCE", ProductPattern::NightDay},      {"p", "DCE", ProductPattern::NightDay},
    {"OI", "CZCE", ProductPattern::NightDay},    {"SO", "CZCE", ProductPattern::NightDay},
    {"SR", "CZCE", ProductPattern::NightDay},    {"CF", "CZCE", ProductPattern::NightDay},
    {"CY", "CZCE", ProductPattern::NightDay},    {"c", "DCE", ProductPattern::NightDay},
    {"cs", "DCE", ProductPattern::NightDay},     {"rr", "DCE", ProductPattern::NightDay},
    {"WH", "CZCE", ProductPattern::DayOnly},     {"PM", "CZCE", ProductPattern::DayOnly},
    {"RI", "CZCE", ProductPattern::DayOnly},     {"LR", "CZCE", ProductPattern::DayOnly},
    {"JR", "CZCE", ProductPattern::DayOnly},     {"jd", "DCE", ProductPattern::DayOnly},
    {"CJ", "CZCE", ProductPattern::DayOnly},     {"AP", "CZCE", ProductPattern::DayOnly},
    {"lh", "DCE", ProductPattern::DayOnly},      {"au", "SHFE", ProductPattern::NightTo0230},
    {"ag", "SHFE", ProductPattern::NightTo0230}, {"pt", "GFEX", ProductPattern::NightTo0230},
    {"pd", "GFEX", ProductPattern::NightTo0230}, {"TS", "CFFEX", ProductPattern::CffexBond},
    {"TF", "CFFEX", ProductPattern::CffexBond},  {"T", "CFFEX", ProductPattern::CffexBond},
    {"TL", "CFFEX", ProductPattern::CffexBond},  {"IF", "CFFEX", ProductPattern::CffexIndex},
    {"IH", "CFFEX", ProductPattern::CffexIndex}, {"IC", "CFFEX", ProductPattern::CffexIndex},
    {"IM", "CFFEX", ProductPattern::CffexIndex}, {"ec", "INE", ProductPattern::DayOnly},
};

}  // namespace

std::span<const SessionPattern> session_patterns() noexcept { return kPatterns; }
std::span<const ProductSessionSeed> product_seeds() noexcept { return kProductSeeds; }
std::span<const ExchangeSessionSeed> exchange_seeds() noexcept { return kExchangeSeeds; }

}  // namespace dztrader::platformstore
