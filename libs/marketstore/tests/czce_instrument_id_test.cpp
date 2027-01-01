/**
 * @file czce_instrument_id_test.cpp
 * @brief 郑商所三位月份编码规范化：契约 §5.1 三条不变式与边界的真实行为断言（#818）
 *
 * 断言只走公开接口 `normalize_czce_instrument_id`，逐条对应《帧契约：合约信息》§5.1：
 *
 * 1. **只改已到期、且到期年 ≤ 2025 的合约**（含冻结窗口、严格早于导入日、未到期不改）；
 * 2. **年份取 `last_trade_date`（到期年）、月份取三位编码里的两位月份 01–12**；
 * 3. **期权级联同步**（看标的而非期权自身；标的改写 / 未改写 / 不可判定 / 日期缺失；
 *    变体段不参与改写）。
 *
 * 另覆盖形态门槛（非 CZCE、四位、其它位数、套利串、空格、期权缺变体段）与哨兵边界：
 * `0` / `1900-01-01`（日期缺失 -> `date_unresolvable`）、`2038-01-01` / `9999-12-31`
 * （远期「未退市 / 无限制」哨兵 -> 未到期、不改写、接受）。判定基准：导入执行日固定为
 * 2026-12-12，因此「到期年 ≤ 2025」与「严格早于导入日」两条都能用真实日期表达。
 */
#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <dztrader/types.h>           // dztrader::OptionType::Call / dztrader::OptionType::Put
#include <dztrader/date_time/date.h>  // Date（用真实日期构造 dztrader::Date 天数）
#include <dztrader/marketstore/czce_instrument_id.h>

namespace dztrader::marketstore {
namespace {

/// 导入执行日（契约 §5.1 的「严格早于导入执行日」判定基准）：2026-12-12。
constexpr std::int32_t kImportDate = dztrader::Date{2026, 12, 12}.days_since_epoch();

/// `YYYY-MM-DD` -> `dztrader::Date` 天数（用例里写日期字面量而不是魔法数字）。
constexpr std::int32_t day(int year, int month, int day_of_month) {
    return dztrader::Date{year, month, day_of_month}.days_since_epoch();
}

/// 构造一行 CZCE 期货记录（只设本函数读取的字段）。
InstrumentRecord make_future(std::string instrument_id, std::int32_t last_trade_date) {
    InstrumentRecord record;
    record.instrument_id = std::move(instrument_id);
    record.exchange_id = "CZCE";
    record.product_class = "futures";
    record.last_trade_date = last_trade_date;
    return record;
}

/// 构造一行 CZCE 期权记录（`option_type` 默认看涨；自身 `last_trade_date` 不参与判定）。
InstrumentRecord make_option(std::string instrument_id,
                             std::int32_t last_trade_date,
                             std::string underlying_id) {
    InstrumentRecord record;
    record.instrument_id = std::move(instrument_id);
    record.exchange_id = "CZCE";
    record.product_class = "option";
    record.last_trade_date = last_trade_date;
    record.option_type = static_cast<std::int32_t>(dztrader::OptionType::Call);
    record.underlying_id = std::move(underlying_id);
    return record;
}

/// 断言「原样返回、接受」（`reject_reason == nullptr`）。
void expect_kept(const CzceIdNormalization& result,
                 std::string_view instrument_id,
                 std::string_view underlying_id = {}) {
    EXPECT_FALSE(result.rewritten);
    EXPECT_EQ(result.reject_reason, nullptr);
    EXPECT_EQ(result.instrument_id, std::string(instrument_id));
    EXPECT_EQ(result.underlying_id, std::string(underlying_id));
}

/// 断言「原样返回、按原因短码拒绝」。
void expect_rejected(const CzceIdNormalization& result,
                     std::string_view instrument_id,
                     std::string_view underlying_id,
                     const char* reason) {
    EXPECT_FALSE(result.rewritten);
    ASSERT_NE(result.reject_reason, nullptr);
    EXPECT_STREQ(result.reject_reason, reason);
    EXPECT_EQ(result.instrument_id, std::string(instrument_id));
    EXPECT_EQ(result.underlying_id, std::string(underlying_id));
}

/// 断言「改写成功」（`instrument_id` 或 `underlying_id` 至少一处变化）。
void expect_rewritten(const CzceIdNormalization& result,
                      std::string_view instrument_id,
                      std::string_view underlying_id) {
    EXPECT_TRUE(result.rewritten);
    EXPECT_EQ(result.reject_reason, nullptr);
    EXPECT_EQ(result.instrument_id, std::string(instrument_id));
    EXPECT_EQ(result.underlying_id, std::string(underlying_id));
}

// ============================================================================
// 形态门槛：非 CZCE 原样返回
// ============================================================================

TEST(CzceInstrumentIdTest, NonCzceRowReturnedAsIs) {
    // 非 CZCE 行即使日期满足改写条件也原样返回（规范化只作用于郑商所标识）。
    InstrumentRecord shfe = make_future("rb2601", day(2016, 1, 14));
    shfe.exchange_id = "SHFE";
    expect_kept(normalize_czce_instrument_id(shfe, std::nullopt, kImportDate), "rb2601");

    // 非 CZCE 的三位形态期权同样不进入级联判定（标的信息缺失也不拒绝）。
    InstrumentRecord option = make_option("SR707C6100", day(2027, 6, 11), "SR707");
    option.exchange_id = "DCE";
    expect_kept(normalize_czce_instrument_id(option, std::nullopt, kImportDate), "SR707C6100",
                "SR707");
}

// ============================================================================
// 不变式 1：只改已到期、且到期年 ≤ 2025 的合约
// ============================================================================

TEST(CzceInstrumentIdTest, FuturesNotExpiredKept) {
    // 到期日在导入执行日之后 = 未到期；在市合约的 ID 逐字节直通下单报文，绝不改写。
    const InstrumentRecord record = make_future("MA701", day(2027, 1, 14));
    expect_kept(normalize_czce_instrument_id(record, std::nullopt, kImportDate), "MA701");
}

TEST(CzceInstrumentIdTest, FuturesExpiringOnImportDateKept) {
    // 契约的「已到期」是**严格早于**导入执行日：相等只能算未到期。
    const InstrumentRecord record = make_future("MA612", kImportDate);
    expect_kept(normalize_czce_instrument_id(record, std::nullopt, kImportDate), "MA612");
}

TEST(CzceInstrumentIdTest, ExpiredBeyondFreezeWindowKept) {
    // 2026-01-15 已到期，但到期年 2026 > kCzceRewriteMaxYear(2025)：冻结窗口内不改写。
    const InstrumentRecord record = make_future("MA601", day(2026, 1, 15));
    expect_kept(normalize_czce_instrument_id(record, std::nullopt, kImportDate), "MA601");
}

TEST(CzceInstrumentIdTest, ExpiredFuturesRewrittenFromLastTradeDate) {
    // MA601（最后交易日 2016-01-14）：YY = 到期年 16，月份取编码里的 01。
    expect_rewritten(normalize_czce_instrument_id(make_future("MA601", day(2016, 1, 14)),
                                                  std::nullopt, kImportDate),
                     "MA1601", "");

    // MA512（2015-12 到期）：YY = 15，月份取编码里的 12（不是取日期月份，二者一致时也一样）。
    expect_rewritten(normalize_czce_instrument_id(make_future("MA512", day(2015, 12, 16)),
                                                  std::nullopt, kImportDate),
                     "MA1512", "");
}

// ============================================================================
// 哨兵 / 空值边界（契约 §4.1 B 类 + §4.2 哨兵视为空）
// ============================================================================

TEST(CzceInstrumentIdTest, ZeroLastTradeDateIsDateUnresolvable) {
    // `dztrader::Date` 的 NA（0）= 到期年推不出，fail-closed 拒绝，不得改用 list_date 兜底。
    expect_rejected(
        normalize_czce_instrument_id(make_future("MA601", 0), std::nullopt, kImportDate), "MA601",
        "", "date_unresolvable");
}

TEST(CzceInstrumentIdTest, NotDelistedSentinelKept) {
    // 提供商侧「未退市」哨兵 2038-01-01 是远期哨兵：不满足契约 §5.1 第 1 条「严格早于导入
    // 执行日」的已到期条件 -> 按「未到期」处理、不改写、接受（若按「空值 -> 推不出」拒行，
    // 会把所有以未退市哨兵上报的**在市**合约整批拒掉；§4.2 的「哨兵视为空」是补缺语义）。
    expect_kept(normalize_czce_instrument_id(make_future("MA601", day(2038, 1, 1)), std::nullopt,
                                             kImportDate),
                "MA601");
}

TEST(CzceInstrumentIdTest, ListDateSentinelIsDateUnresolvable) {
    // 1900-01-01 是「无限制上市日」哨兵，出现在 last_trade_date 上同样按「空」处理。
    expect_rejected(normalize_czce_instrument_id(make_future("MA601", day(1900, 1, 1)),
                                                 std::nullopt, kImportDate),
                    "MA601", "", "date_unresolvable");
}

TEST(CzceInstrumentIdTest, UnlimitedLastTradeDateKept) {
    // 9999-12-31 是 last_trade_date 的「无限制」哨兵：语义是「没有最后交易日」而非日期缺失，
    // 不可能已到期 -> 不改写、接受（不得判成 date_unresolvable）。
    expect_kept(normalize_czce_instrument_id(make_future("MA601", day(9999, 12, 31)), std::nullopt,
                                             kImportDate),
                "MA601");
}

// ============================================================================
// 形态门槛：四位（已规范化）/ 其它位数 / 套利串 / 空格
// ============================================================================

TEST(CzceInstrumentIdTest, AlreadyFourDigitCodeKept) {
    // 四位月份编码已是目标形态（重复导入必须幂等）。
    expect_kept(normalize_czce_instrument_id(make_future("MA1601", day(2016, 1, 14)), std::nullopt,
                                             kImportDate),
                "MA1601");

    // 已规范化的四位期权 ID 同样原样返回（不触发级联判定）。
    expect_kept(normalize_czce_instrument_id(make_option("SR1707C6100", day(2027, 6, 11), "SR1707"),
                                             day(2017, 7, 14), kImportDate),
                "SR1707C6100", "SR1707");
}

TEST(CzceInstrumentIdTest, NonThreeDigitFormsKept) {
    const std::int32_t expired = day(2016, 1, 14);

    // 套利 / 组合串（含空格、`&`）：品种字母后不是数字，不构成三位月份编码。
    expect_kept(
        normalize_czce_instrument_id(make_future("SPD CJ&CJ", expired), std::nullopt, kImportDate),
        "SPD CJ&CJ");
    expect_kept(
        normalize_czce_instrument_id(make_future("SP rb&rb", expired), std::nullopt, kImportDate),
        "SP rb&rb");

    // 位数不是三位：2 位 / 5 位都不改写（4 位见 AlreadyFourDigitCodeKept）。
    expect_kept(
        normalize_czce_instrument_id(make_future("MA60", expired), std::nullopt, kImportDate),
        "MA60");
    expect_kept(
        normalize_czce_instrument_id(make_future("MA60123", expired), std::nullopt, kImportDate),
        "MA60123");

    // 数字段前有非法字符（空格）-> 形态不匹配，原样返回交给写端契约校验裁决。
    expect_kept(
        normalize_czce_instrument_id(make_future("MA 601", expired), std::nullopt, kImportDate),
        "MA 601");

    // 小写品种字母不是郑商所三位编码形态（编码形态是大写品种字母）。
    expect_kept(
        normalize_czce_instrument_id(make_future("ma601", expired), std::nullopt, kImportDate),
        "ma601");

    // 期货要求剩余段为空：带期权式变体段的三位形态不算「三位月份编码期货」。
    expect_kept(
        normalize_czce_instrument_id(make_future("MA601C6100", expired), std::nullopt, kImportDate),
        "MA601C6100");

    // 期权要求剩余段非空：没有变体段的三位形态不算「三位月份编码期权」。
    expect_kept(normalize_czce_instrument_id(make_option("SR707", day(2027, 6, 11), "SR707"),
                                             day(2017, 7, 14), kImportDate),
                "SR707", "SR707");

    // 判定顺序：期权 ID 形态不是三位编码时提前原样返回，不因标的信息缺失拒绝。
    expect_kept(normalize_czce_instrument_id(make_option("SR1707C6100", day(2027, 6, 11), ""),
                                             std::nullopt, kImportDate),
                "SR1707C6100", "");
}

TEST(CzceInstrumentIdTest, InvalidMonthIsDateUnresolvable) {
    // 月份段必须在 01–12：13 / 00 都推不出规范化 ID，fail-closed（不猜成下一年）。
    expect_rejected(normalize_czce_instrument_id(make_future("MA613", day(2016, 1, 14)),
                                                 std::nullopt, kImportDate),
                    "MA613", "", "date_unresolvable");
    expect_rejected(normalize_czce_instrument_id(make_future("MA600", day(2016, 1, 14)),
                                                 std::nullopt, kImportDate),
                    "MA600", "", "date_unresolvable");

    // 期权 ID 的月份段非法同样推不出（标的信息齐全也不得猜）。
    expect_rejected(
        normalize_czce_instrument_id(make_option("SR713C6100", day(2027, 6, 11), "SR707"),
                                     day(2017, 7, 14), kImportDate),
        "SR713C6100", "SR707", "date_unresolvable");
}

// ============================================================================
// 不变式 3：期权级联（判定看标的、两处同源同值、变体段不参与改写）
// ============================================================================

TEST(CzceInstrumentIdTest, OptionCascadeRewritesIdAndUnderlying) {
    // 标的 SR707 到期年 2017 ≤ 2025 且已到期 -> 期权 ID 月份段与 underlying_id 一起改。
    const InstrumentRecord record = make_option("SR707C6100", day(2027, 6, 11), "SR707");
    expect_rewritten(normalize_czce_instrument_id(record, day(2017, 7, 14), kImportDate),
                     "SR1707C6100", "SR1707");
}

TEST(CzceInstrumentIdTest, PutOptionCascadesToo) {
    // `option_type` 非 0 即期权（看跌是 -1，不是 1，也要级联）。
    InstrumentRecord record = make_option("SR707P6100", day(2027, 6, 11), "SR707");
    record.option_type = static_cast<std::int32_t>(dztrader::OptionType::Put);
    expect_rewritten(normalize_czce_instrument_id(record, day(2017, 7, 14), kImportDate),
                     "SR1707P6100", "SR1707");
}

TEST(CzceInstrumentIdTest, OptionVariantSuffixPreserved) {
    // 变体段 MSP14600 不参与改写：只换「品种字母之后紧邻的三位数字」。
    const InstrumentRecord record = make_option("CF703MSP14600", day(2017, 2, 14), "CF703");
    expect_rewritten(normalize_czce_instrument_id(record, day(2017, 3, 14), kImportDate),
                     "CF1703MSP14600", "CF1703");
}

TEST(CzceInstrumentIdTest, OptionWithMissingUnderlyingUnresolved) {
    // 标的行既不在本批暂存、也不在目标库：整行拒绝，不得用期权自身日期兜底。
    const InstrumentRecord record = make_option("SR707C6100", day(2027, 6, 11), "SR707");
    expect_rejected(normalize_czce_instrument_id(record, std::nullopt, kImportDate), "SR707C6100",
                    "SR707", "underlying_unresolved");
}

TEST(CzceInstrumentIdTest, OptionWithEmptyUnderlyingIdUnresolved) {
    // 期权行 underlying_id 为空：连「哪个标的」都不可判定 -> underlying_unresolved。
    const InstrumentRecord record = make_option("SR707C6100", day(2027, 6, 11), "");
    expect_rejected(normalize_czce_instrument_id(record, day(2017, 7, 14), kImportDate),
                    "SR707C6100", "", "underlying_unresolved");
}

TEST(CzceInstrumentIdTest, OptionWithZeroUnderlyingDateUnresolvable) {
    // 标的存在但最后交易日缺失（`<= 0`）：到期年推不出 -> date_unresolvable。
    const InstrumentRecord record = make_option("SR707C6100", day(2027, 6, 11), "SR707");
    expect_rejected(normalize_czce_instrument_id(record, 0, kImportDate), "SR707C6100", "SR707",
                    "date_unresolvable");
}

TEST(CzceInstrumentIdTest, OptionWithNotExpiredUnderlyingKept) {
    // 标的未到期 -> 期权 ID 与 underlying_id 两处都不改。
    const InstrumentRecord record = make_option("SR707C6100", day(2027, 6, 11), "SR707");
    expect_kept(normalize_czce_instrument_id(record, day(2027, 7, 14), kImportDate), "SR707C6100",
                "SR707");
}

TEST(CzceInstrumentIdTest, OptionOwnExpiryDoesNotDriveRewrite) {
    // 期权自身已到期（2016-01-14，到期年 ≤ 2025），但标的未到期 -> 不改写。
    const InstrumentRecord record = make_option("SR707C6100", day(2016, 1, 14), "SR707");
    expect_kept(normalize_czce_instrument_id(record, day(2027, 7, 14), kImportDate), "SR707C6100",
                "SR707");
}

TEST(CzceInstrumentIdTest, OptionUnderlyingBeyondFreezeWindowKept) {
    // 标的已到期但到期年 2026 > 2025：冻结窗口 -> 级联不触发（期权 ID 保持三位）。
    const InstrumentRecord record = make_option("SR707C6100", day(2027, 6, 11), "SR707");
    expect_kept(normalize_czce_instrument_id(record, day(2026, 1, 15), kImportDate), "SR707C6100",
                "SR707");
}

TEST(CzceInstrumentIdTest, OptionWithNotDelistedUnderlyingKept) {
    // 标的最后交易日是「未退市」远期哨兵 2038-01-01：与期货分支同一条规则（未到期 -> 不改写），
    // 级联不触发，也不得按「日期缺失」拒行。
    const InstrumentRecord record = make_option("SR707C6100", day(2027, 6, 11), "SR707");
    expect_kept(normalize_czce_instrument_id(record, day(2038, 1, 1), kImportDate), "SR707C6100",
                "SR707");
}

TEST(CzceInstrumentIdTest, OptionWithAlreadyNormalizedUnderlying) {
    // 标的行已被先前导入规范化成四位：标的保持原值，期权 ID 补成四位（两处同源同值）。
    const InstrumentRecord record = make_option("SR707C6100", day(2027, 6, 11), "SR1707");
    expect_rewritten(normalize_czce_instrument_id(record, day(2017, 7, 14), kImportDate),
                     "SR1707C6100", "SR1707");
}

TEST(CzceInstrumentIdTest, OptionWithMalformedUnderlyingUnresolved) {
    // 标的 ID 既不是三位编码期货形态、也不是四位规范形态：无法与标的规范化结果同源同值，
    // fail-closed 拒绝（这是契约 §5.1 第 3 条未覆盖的形态，本实现按「标的不可判定」处理）。
    const InstrumentRecord record = make_option("SR707C6100", day(2027, 6, 11), "SR-707");
    expect_rejected(normalize_czce_instrument_id(record, day(2017, 7, 14), kImportDate),
                    "SR707C6100", "SR-707", "underlying_unresolved");
}

}  // namespace
}  // namespace dztrader::marketstore
