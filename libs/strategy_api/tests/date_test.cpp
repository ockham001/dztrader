#include "c_interop_probe.h"
#include "date_exhaustive_cases.h"

#include <dztrader/data_type.h>
#include <dztrader/date_time/date.h>
#include <dztrader/date_time/time.h>

#include <bit>
#include <chrono>
#include <compare>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <sstream>
#include <type_traits>
#include <utility>
#include <gtest/gtest.h>

using namespace dztrader;
using namespace dztrader::strategy_api::test;

// ============================================================
// 布局与零开销（ADR 0075 决策 9，#658 AC）
// ============================================================
static_assert(sizeof(Date) == sizeof(DzDate), "date must stay bit-identical to dzdate");
static_assert(alignof(Date) == alignof(DzDate), "date alignment must match dzdate");
static_assert(std::is_trivially_copyable_v<Date>, "date must be trivially copyable");
static_assert(std::is_standard_layout_v<Date>, "date must be standard layout");
static_assert(std::is_convertible_v<DzDate, Date>, "dzdate -> date must be implicit");
static_assert(std::is_convertible_v<Date, DzDate>, "date -> dzdate must be implicit");

// 两个不同语义的类型互不串味：不可转换、不可比较（ADR 0075 决策 3）。
// Date 自身保留 Date<=>Date 是这条保证的前置条件：否则两者会各自经 operator Dz* 落到
// 内建 int 比较上而编译通过。
static_assert(!std::is_convertible_v<Time, Date>);
static_assert(!std::is_convertible_v<Date, Time>);
static_assert(!CanEq<Time, Date>::value);
static_assert(!CanEq<Date, Time>::value);
static_assert(!CanLt<Time, Date>::value);
static_assert(!CanLt<Date, Time>::value);
static_assert(!CanSpaceship<Time, Date>::value);
static_assert(!CanSpaceship<Date, Time>::value);

// ============================================================
// 混合比较（ADR 0075 决策 3）
// ============================================================
static_assert(CanEq<Date, DzDate>::value);
static_assert(CanEq<DzDate, Date>::value);
static_assert(CanLt<Date, DzDate>::value);
static_assert(CanLt<DzDate, Date>::value);
static_assert(CanSpaceship<Date, DzDate>::value);
static_assert(CanSpaceship<DzDate, Date>::value);

// ============================================================
// 裸整数算术编译期拒绝；保留 days/months/years 与 Date - Date（ADR 0075 决策 4）
// ============================================================
static_assert(!CanAdd<Date, int>::value);
static_assert(!CanAdd<int, Date>::value);
static_assert(!CanAdd<Date, DzDate>::value);
static_assert(!CanAdd<Date, Date>::value);
static_assert(!CanSub<Date, int>::value);
static_assert(!CanSub<int, Date>::value);
static_assert(!CanMul<Date, int>::value);
static_assert(!CanMul<int, Date>::value);
// 位运算与除法同样封死（与 Time 同构，见 date.h 护栏注释）：只断言 `+ - *` 会让
// `d / 2`、`d & 7` 这类静默退化在护栏被误删时无人发现。
static_assert(!CanDiv<Date, int>::value);
static_assert(!CanDiv<int, Date>::value);
static_assert(!CanMod<Date, int>::value);
static_assert(!CanMod<int, Date>::value);
static_assert(!CanShl<Date, int>::value);
static_assert(!CanShl<int, Date>::value);
static_assert(!CanShr<Date, int>::value);
static_assert(!CanShr<int, Date>::value);
static_assert(!CanBand<Date, int>::value);
static_assert(!CanBand<int, Date>::value);
static_assert(!CanBor<Date, int>::value);
static_assert(!CanBor<int, Date>::value);
static_assert(!CanXor<Date, int>::value);
static_assert(!CanXor<int, Date>::value);
static_assert(CanAdd<Date, std::chrono::days>::value);
static_assert(CanAdd<Date, std::chrono::months>::value);
static_assert(CanAdd<Date, std::chrono::years>::value);
static_assert(CanSub<Date, std::chrono::days>::value);
static_assert(CanSub<Date, Date>::value);
static_assert(
    std::is_same_v<decltype(std::declval<Date>() - std::declval<Date>()), std::chrono::days>);

// 模拟 shm 帧（`DzTick` 形态）与 `bar::Bar` 的日期字段布局：Date/Time 与裸 C 类型
// 逐字节可互换（`Bar` 的时间字段是交易日内秒，不属本类型族，见 c_interop_probe.h 说明）。
static_assert(sizeof(MimicTickC) == sizeof(MimicTickCpp));
static_assert(alignof(MimicTickC) == alignof(MimicTickCpp));
static_assert(std::is_trivially_copyable_v<MimicTickCpp>);
static_assert(std::is_standard_layout_v<MimicTickCpp>);
static_assert(sizeof(MimicBarDateC) == sizeof(MimicBarDateCpp));
static_assert(alignof(MimicBarDateC) == alignof(MimicBarDateCpp));
// 「只换 date、不改 ABI」的硬证据：mimic 的 C 版照抄真实 `bar::Bar` 的字段与顺序，
// 因此两版等价就等价于「把 `Bar::date` 换成 `Date` 不需要重排」。
//
// 只比 `sizeof`/`alignof` 不够（等宽字段互换位置能骗过它们），故逐字段钉
// `offsetof` + 类型：任何一处偏移或宽度变化都会编译失败，改名则是编译期符号不存在。
// 已知盲区（有意接受）：往 7 字节尾部 padding 里塞一个更小的新字段（如 `bool`@89）不会
// 改变 sizeof/alignof 与既有偏移，这套断言抓不到——那时 `Bar` 的 ABI 也确实没变。
#define DZ_TEST_ASSERT_FIELD_LAYOUT(field)                                                   \
    static_assert(offsetof(MimicBarDateC, field) == offsetof(bar::Bar, field),               \
                  "field " #field " moved in mimic Bar layout");                             \
    static_assert(std::is_same_v<decltype(MimicBarDateC::field), decltype(bar::Bar::field)>, \
                  "field " #field " changed type in mimic Bar layout")
static_assert(sizeof(MimicBarDateC) == sizeof(bar::Bar));
static_assert(alignof(MimicBarDateC) == alignof(bar::Bar));
DZ_TEST_ASSERT_FIELD_LAYOUT(date);
DZ_TEST_ASSERT_FIELD_LAYOUT(begin_sec);
DZ_TEST_ASSERT_FIELD_LAYOUT(last_tick_sec);
DZ_TEST_ASSERT_FIELD_LAYOUT(period_sec);
DZ_TEST_ASSERT_FIELD_LAYOUT(open);
DZ_TEST_ASSERT_FIELD_LAYOUT(high);
DZ_TEST_ASSERT_FIELD_LAYOUT(low);
DZ_TEST_ASSERT_FIELD_LAYOUT(close);
DZ_TEST_ASSERT_FIELD_LAYOUT(volume);
DZ_TEST_ASSERT_FIELD_LAYOUT(turnover);
DZ_TEST_ASSERT_FIELD_LAYOUT(open_interest);
DZ_TEST_ASSERT_FIELD_LAYOUT(cum_volume);
DZ_TEST_ASSERT_FIELD_LAYOUT(cum_turnover);
DZ_TEST_ASSERT_FIELD_LAYOUT(is_final);
#undef DZ_TEST_ASSERT_FIELD_LAYOUT
// memcmp 依赖这两个性质，得钉住
static_assert(std::is_trivially_copyable_v<MimicBarDateCpp>);
static_assert(std::is_standard_layout_v<MimicBarDateCpp>);

class DateTest : public ::testing::Test {
protected:
    Date epoch_{1970, 1, 1};
    Date leap_day_{2024, 2, 29};
    Date friday_{2024, 1, 5};
};

TEST_F(DateTest, DefaultConstructorIsEpoch) {
    Date d;
    EXPECT_EQ(d.days_since_epoch(), 0);
    EXPECT_EQ(d.year(), 1970);
    EXPECT_EQ(d.month(), 1);
    EXPECT_EQ(d.day(), 1);
}

TEST_F(DateTest, ConstructorFromDaysSinceEpoch) {
    Date d1{0};
    EXPECT_EQ(d1, epoch_);
    Date d2{1};
    EXPECT_EQ(d2.day(), 2);
    Date d3{-1};
    EXPECT_EQ(d3.year(), 1969);
    EXPECT_EQ(d3.month(), 12);
    EXPECT_EQ(d3.day(), 31);
}

TEST_F(DateTest, ConstructorFromYearMonthDay) {
    auto ymd = std::chrono::year_month_day{std::chrono::year{2024}, std::chrono::month{2},
                                           std::chrono::day{29}};
    Date d(ymd);
    EXPECT_EQ(d, leap_day_);
    EXPECT_EQ(d.year(), 2024);
    EXPECT_EQ(d.month(), 2);
    EXPECT_EQ(d.day(), 29);
}

TEST_F(DateTest, ConstructorFromYearMonthWeekday) {
    auto ymwd =
        std::chrono::year_month_weekday{std::chrono::year{2024}, std::chrono::month{1},
                                        std::chrono::weekday_indexed{std::chrono::weekday{1u}, 1u}};
    Date d(ymwd);
    EXPECT_EQ(d.year(), 2024);
    EXPECT_EQ(d.month(), 1);
    EXPECT_EQ(d.day(), 1);
    EXPECT_EQ(d.weekday(), Weekday::Monday);
}

TEST_F(DateTest, ConstructorFromYearMonthDayLast) {
    auto ymdl = std::chrono::year_month_day_last{
        std::chrono::year{2024}, std::chrono::month_day_last{std::chrono::month{2}}};
    Date d(ymdl);
    EXPECT_EQ(d.day(), 29);
}

TEST_F(DateTest, ConstructorFromYearMonthWeekdayLast) {
    auto ymwdl =
        std::chrono::year_month_weekday_last{std::chrono::year{2024}, std::chrono::month{3},
                                             std::chrono::weekday_last{std::chrono::weekday{5u}}};
    Date d(ymwdl);
    EXPECT_EQ(d.month(), 3);
    EXPECT_EQ(d.day(), 29);  // 2024-03 最后一个周五；第一个周五是 3/1
    EXPECT_EQ(d.weekday(), Weekday::Friday);
}

TEST_F(DateTest, ConstructorFromIntYMD) {
    Date d{2024, 6, 15};
    EXPECT_EQ(d.year(), 2024);
    EXPECT_EQ(d.month(), 6);
    EXPECT_EQ(d.day(), 15);
}

TEST_F(DateTest, ConstructorFromChronoYMD) {
    Date d{std::chrono::year{2024}, std::chrono::month{6}, std::chrono::day{15}};
    EXPECT_EQ(d.year(), 2024);
    EXPECT_EQ(d.month(), 6);
    EXPECT_EQ(d.day(), 15);
}

TEST_F(DateTest, Accessors) {
    Date d{2024, 3, 15};
    EXPECT_EQ(d.year(), 2024);
    EXPECT_EQ(d.month(), 3);
    EXPECT_EQ(d.day(), 15);
    EXPECT_EQ(d.weekday(), Weekday::Friday);
}

TEST_F(DateTest, WeekdayAllDays) {
    EXPECT_EQ((Date{2024, 1, 1}).weekday(), Weekday::Monday);
    EXPECT_EQ((Date{2024, 1, 2}).weekday(), Weekday::Tuesday);
    EXPECT_EQ((Date{2024, 1, 3}).weekday(), Weekday::Wednesday);
    EXPECT_EQ((Date{2024, 1, 4}).weekday(), Weekday::Thursday);
    EXPECT_EQ((Date{2024, 1, 5}).weekday(), Weekday::Friday);
    EXPECT_EQ((Date{2024, 1, 6}).weekday(), Weekday::Saturday);
    EXPECT_EQ((Date{2024, 1, 7}).weekday(), Weekday::Sunday);
}

TEST_F(DateTest, DaysSinceEpoch) {
    EXPECT_EQ(epoch_.days_since_epoch(), 0);
    EXPECT_EQ((Date{1970, 1, 2}).days_since_epoch(), 1);
}

TEST_F(DateTest, TimeSinceEpoch) {
    EXPECT_EQ(epoch_.time_since_epoch<std::chrono::days>().count(), 0);
    EXPECT_EQ(epoch_.time_since_epoch<std::chrono::hours>().count(), 0);
    EXPECT_EQ((Date{1970, 1, 2}).time_since_epoch<std::chrono::days>().count(), 1);
}

TEST_F(DateTest, YearMonthDayRoundTrip) {
    auto ymd = leap_day_.year_month_day();
    Date d2(ymd);
    EXPECT_EQ(d2, leap_day_);
}

TEST_F(DateTest, YearMonthWeekdayRoundTrip) {
    auto ymwd = friday_.year_month_weekday();
    Date d2(ymwd);
    EXPECT_EQ(d2, friday_);
}

TEST_F(DateTest, AddDaysPositive) {
    auto d = epoch_.add_days(10);
    EXPECT_EQ(d.day(), 11);
}

TEST_F(DateTest, AddDaysNegative) {
    auto d = epoch_.add_days(-1);
    EXPECT_EQ(d.year(), 1969);
    EXPECT_EQ(d.month(), 12);
    EXPECT_EQ(d.day(), 31);
}

TEST_F(DateTest, AddDaysZero) {
    auto d = epoch_.add_days(0);
    EXPECT_EQ(d, epoch_);
}

TEST_F(DateTest, AddMonthsPositive) {
    Date d{2024, 1, 15};
    auto r = d.add_months(1);
    EXPECT_EQ(r.month(), 2);
    EXPECT_EQ(r.day(), 15);
}

TEST_F(DateTest, AddMonthsNegative) {
    Date d{2024, 3, 15};
    auto r = d.add_months(-1);
    EXPECT_EQ(r.month(), 2);
    EXPECT_EQ(r.day(), 15);
}

TEST_F(DateTest, AddMonthsZero) {
    auto d = epoch_.add_months(0);
    EXPECT_EQ(d, epoch_);
}

TEST_F(DateTest, AddMonthsMonthEndTruncation) {
    Date d{2024, 1, 31};
    auto r = d.add_months(1);
    EXPECT_EQ(r.month(), 2);
    EXPECT_EQ(r.day(), 29);
}

TEST_F(DateTest, AddMonthsMonthEndTruncationNonLeap) {
    Date d{2023, 1, 31};
    auto r = d.add_months(1);
    EXPECT_EQ(r.month(), 2);
    EXPECT_EQ(r.day(), 28);
}

TEST_F(DateTest, AddMonthsSubtractToFeb) {
    Date d{2024, 3, 31};
    auto r = d.add_months(-1);
    EXPECT_EQ(r.month(), 2);
    EXPECT_EQ(r.day(), 29);
}

TEST_F(DateTest, AddYearsPositive) {
    auto d = epoch_.add_years(1);
    EXPECT_EQ(d.year(), 1971);
}

TEST_F(DateTest, AddYearsNegative) {
    auto d = epoch_.add_years(-1);
    EXPECT_EQ(d.year(), 1969);
}

TEST_F(DateTest, AddYearsZero) {
    auto d = epoch_.add_years(0);
    EXPECT_EQ(d, epoch_);
}

TEST_F(DateTest, AddYearsLeapToNonLeap) {
    Date d{2024, 2, 29};
    auto r = d.add_years(1);
    EXPECT_EQ(r.month(), 2);
    EXPECT_EQ(r.day(), 28);
}

TEST_F(DateTest, DaysToPositive) {
    Date a{2024, 1, 1};
    Date b{2024, 1, 11};
    EXPECT_EQ(a.days_to(b), 10);
}

TEST_F(DateTest, DaysToNegative) {
    Date a{2024, 1, 11};
    Date b{2024, 1, 1};
    EXPECT_EQ(a.days_to(b), -10);
}

TEST_F(DateTest, DaysToZero) { EXPECT_EQ(epoch_.days_to(epoch_), 0); }

TEST_F(DateTest, OperatorPlusDays) {
    auto d = epoch_ + std::chrono::days{5};
    EXPECT_EQ(d.day(), 6);
}

TEST_F(DateTest, OperatorMinusDays) {
    auto d = epoch_ - std::chrono::days{1};
    EXPECT_EQ(d.year(), 1969);
}

TEST_F(DateTest, OperatorPlusMonthsZero) {
    auto d = epoch_ + std::chrono::months{0};
    EXPECT_EQ(d, epoch_);
}

TEST_F(DateTest, OperatorMinusMonthsZero) {
    auto d = epoch_ - std::chrono::months{0};
    EXPECT_EQ(d, epoch_);
}

TEST_F(DateTest, OperatorPlusYearsZero) {
    auto d = epoch_ + std::chrono::years{0};
    EXPECT_EQ(d, epoch_);
}

TEST_F(DateTest, OperatorMinusYearsZero) {
    auto d = epoch_ - std::chrono::years{0};
    EXPECT_EQ(d, epoch_);
}

// ========== C1 回归测试：operator+= / operator-= 完整覆盖 ==========

TEST_F(DateTest, OperatorPlusEqualDays) {
    Date d{2024, 1, 1};
    d += std::chrono::days{10};
    EXPECT_EQ(d, (Date{2024, 1, 11}));
    d += std::chrono::days{0};
    EXPECT_EQ(d, (Date{2024, 1, 11}));  // 加 0 天不变
    // 跨月边界
    Date eom{2024, 1, 31};
    eom += std::chrono::days{1};
    EXPECT_EQ(eom, (Date{2024, 2, 1}));
    // 跨年边界
    Date dec31{2024, 12, 31};
    dec31 += std::chrono::days{1};
    EXPECT_EQ(dec31, (Date{2025, 1, 1}));
}

TEST_F(DateTest, OperatorMinusEqualDays) {
    Date d{2024, 1, 11};
    d -= std::chrono::days{10};
    EXPECT_EQ(d, (Date{2024, 1, 1}));
    d -= std::chrono::days{0};
    EXPECT_EQ(d, (Date{2024, 1, 1}));  // 减 0 天不变
    // 跨月边界（向过去）
    Date bom{2024, 3, 1};
    bom -= std::chrono::days{1};
    EXPECT_EQ(bom, (Date{2024, 2, 29}));  // 2024 闰年
    // 跨年边界
    Date jan1{2025, 1, 1};
    jan1 -= std::chrono::days{1};
    EXPECT_EQ(jan1, (Date{2024, 12, 31}));
}

TEST_F(DateTest, OperatorPlusEqualMonths) {
    Date d{2024, 1, 15};
    d += std::chrono::months{1};
    EXPECT_EQ(d, (Date{2024, 2, 15}));
    d += std::chrono::months{0};
    EXPECT_EQ(d, (Date{2024, 2, 15}));  // 加 0 月不变
    // 月末截断：1/31 + 1 月 → 2/29（闰年）
    Date jan31{2024, 1, 31};
    jan31 += std::chrono::months{1};
    EXPECT_EQ(jan31, (Date{2024, 2, 29}));
    // 跨年
    Date dec15{2024, 12, 15};
    dec15 += std::chrono::months{1};
    EXPECT_EQ(dec15, (Date{2025, 1, 15}));
}

TEST_F(DateTest, OperatorMinusEqualMonths) {
    Date d{2024, 2, 15};
    d -= std::chrono::months{1};
    EXPECT_EQ(d, (Date{2024, 1, 15}));
    d -= std::chrono::months{0};
    EXPECT_EQ(d, (Date{2024, 1, 15}));  // 减 0 月不变
    // 月末截断：3/31 - 1 月 → 2/29（闰年）
    Date mar31{2024, 3, 31};
    mar31 -= std::chrono::months{1};
    EXPECT_EQ(mar31, (Date{2024, 2, 29}));
    // 跨年（向过去）
    Date jan15{2025, 1, 15};
    jan15 -= std::chrono::months{1};
    EXPECT_EQ(jan15, (Date{2024, 12, 15}));
}

TEST_F(DateTest, OperatorPlusEqualYears) {
    Date d{2024, 2, 29};
    d += std::chrono::years{1};
    // 闰日 + 1 年 → 非闰年 2/28
    EXPECT_EQ(d, (Date{2025, 2, 28}));
    d += std::chrono::years{0};
    EXPECT_EQ(d, (Date{2025, 2, 28}));  // 加 0 年不变
    // 闰日 + 4 年仍是闰日
    Date leap{2024, 2, 29};
    leap += std::chrono::years{4};
    EXPECT_EQ(leap, (Date{2028, 2, 29}));
    // 世纪边界：非闰年
    Date cent{1900, 2, 28};
    cent += std::chrono::years{1};
    EXPECT_EQ(cent, (Date{1901, 2, 28}));
}

TEST_F(DateTest, OperatorMinusEqualYears) {
    Date d{2025, 2, 28};
    d -= std::chrono::years{1};
    EXPECT_EQ(d, (Date{2024, 2, 28}));
    d -= std::chrono::years{0};
    EXPECT_EQ(d, (Date{2024, 2, 28}));  // 减 0 年不变
    // 闰日 - 4 年仍是闰日
    Date leap{2028, 2, 29};
    leap -= std::chrono::years{4};
    EXPECT_EQ(leap, (Date{2024, 2, 29}));
    // 跨世纪向过去
    Date cent{2001, 2, 28};
    cent -= std::chrono::years{1};
    EXPECT_EQ(cent, (Date{2000, 2, 28}));  // 2000 是闰年，但 2/28 不受影响
}

TEST_F(DateTest, OperatorCompoundAssignmentChained) {
    // 链式复合赋值：1/1 + 30天=1/31；1/31 + 1月=2/29（闰年截断）；2/29 + 1年=2/28
    Date d{2024, 1, 1};
    d += std::chrono::days{30};
    d += std::chrono::months{1};
    d += std::chrono::years{1};
    EXPECT_EQ(d, (Date{2025, 2, 28}));
}

TEST_F(DateTest, OperatorDateDifference) {
    Date a{2024, 1, 1};
    Date b{2024, 1, 11};
    EXPECT_EQ((b - a).count(), 10);
    EXPECT_EQ((a - b).count(), -10);
}

TEST_F(DateTest, ComparisonOperators) {
    Date a{2024, 1, 1};
    Date b{2024, 1, 2};
    EXPECT_EQ(a, a);
    EXPECT_NE(a, b);
    EXPECT_LT(a, b);
    EXPECT_LE(a, b);
    EXPECT_LE(a, a);
    EXPECT_GT(b, a);
    EXPECT_GE(b, a);
    EXPECT_GE(a, a);
}

TEST_F(DateTest, ToStringDefaultFormat) {
    Date d{2024, 3, 15};
    EXPECT_EQ(d.to_string(), "2024-03-15");
}

TEST_F(DateTest, ToStringCustomFormat) {
    Date d{2024, 3, 15};
    EXPECT_EQ(d.to_string("%F"), "2024-03-15");
    EXPECT_EQ(d.to_string("%D"), "03/15/24");
}

TEST_F(DateTest, ToStringStringTypeTemplate) {
    Date d{2024, 3, 15};
    auto s = d.to_string<std::string>();
    EXPECT_EQ(s, "2024-03-15");
}

TEST_F(DateTest, FromStringNormal) {
    auto d = Date::from_string("2024-03-15");
    EXPECT_EQ(d.year(), 2024);
    EXPECT_EQ(d.month(), 3);
    EXPECT_EQ(d.day(), 15);
}

TEST_F(DateTest, FromStringCustomFormat) {
    auto d = Date::from_string("03/15/24", "%D");
    EXPECT_EQ(d.year(), 2024);
    EXPECT_EQ(d.month(), 3);
    EXPECT_EQ(d.day(), 15);
}

TEST_F(DateTest, FromStringMissingComponents) {
    EXPECT_THROW(Date::from_string("2024-03", "%Y-%m"), std::invalid_argument);
    EXPECT_THROW(Date::from_string("2024", "%Y"), std::invalid_argument);
}

TEST_F(DateTest, FromStringInvalidDate) {
    EXPECT_THROW(Date::from_string("2024-02-30"), std::invalid_argument);
    EXPECT_THROW(Date::from_string("2024-13-01"), std::invalid_argument);
}

TEST_F(DateTest, FromYearMonthDayValid) {
    auto d = Date::from_year_month_day(std::chrono::year{2024}, std::chrono::month{2},
                                       std::chrono::day{29});
    EXPECT_EQ(d.day(), 29);
}

TEST_F(DateTest, FromYearMonthDayInvalid) {
    EXPECT_THROW(Date::from_year_month_day(std::chrono::year{2024}, std::chrono::month{2},
                                           std::chrono::day{30}),
                 std::invalid_argument);
}

TEST_F(DateTest, FromYearMonthDayInvalidParams) {
    EXPECT_THROW(Date::from_year_month_day(std::chrono::year{2024}, std::chrono::month{0},
                                           std::chrono::day{1}),
                 std::invalid_argument);
    EXPECT_THROW(Date::from_year_month_day(std::chrono::year{2024}, std::chrono::month{1},
                                           std::chrono::day{0}),
                 std::invalid_argument);
}

TEST_F(DateTest, FromYearMonthDayInt) {
    auto d = Date::from_year_month_day(2024, 6, 15);
    EXPECT_EQ(d.year(), 2024);
    EXPECT_EQ(d.month(), 6);
    EXPECT_EQ(d.day(), 15);
}

TEST_F(DateTest, FromWeekdayIndexed) {
    auto d = Date::from_weekday_indexed(2024, 1, 1, 1);
    EXPECT_EQ(d.year(), 2024);
    EXPECT_EQ(d.month(), 1);
    EXPECT_EQ(d.day(), 1);
    EXPECT_EQ(d.weekday(), Weekday::Monday);
}

TEST_F(DateTest, FromWeekdayIndexedInvalid) {
    EXPECT_THROW(Date::from_weekday_indexed(2024, 1, 9, 1), std::invalid_argument);
}

TEST_F(DateTest, FromYearMonthDayLast) {
    auto d = Date::from_year_month_day_last(2024, 2);
    EXPECT_EQ(d.day(), 29);
}

TEST_F(DateTest, FromYearMonthDayLastNonLeap) {
    auto d = Date::from_year_month_day_last(2023, 2);
    EXPECT_EQ(d.day(), 28);
}

TEST_F(DateTest, FromYearMonthDayLastInvalid) {
    EXPECT_THROW(Date::from_year_month_day_last(std::chrono::year{2024}, std::chrono::month{0}),
                 std::invalid_argument);
}

TEST_F(DateTest, FromYearMonthWeekdayLast) {
    auto d = Date::from_year_month_weekday_last(2024, 3, 5);
    EXPECT_EQ(d.month(), 3);
    EXPECT_EQ(d.day(), 29);  // 2024-03 最后一个周五；第一个周五是 3/1
    EXPECT_EQ(d.weekday(), Weekday::Friday);
}

TEST_F(DateTest, FromYearMonthWeekdayLastInvalid) {
    EXPECT_THROW(Date::from_year_month_weekday_last(2024, 0, 5), std::invalid_argument);
}

TEST_F(DateTest, OperatorStream) {
    Date d{2024, 3, 15};
    std::ostringstream oss;
    oss << d;
    EXPECT_EQ(oss.str(), "2024-03-15");
}

// 抽样版留在 fast 门禁；全量穷举见 date_exhaustive_test.cpp（slow 标签）。
TEST_F(DateTest, YearRangeSampled) {
    check_date_year_range(range_start_1980(), range_end_2100(), std::chrono::days{29});
}

TEST_F(DateTest, MonthEndTruncationSampled) {
    check_date_month_end_truncation(1980, 2100, 4, -24, 24, 3);
}

// 世纪/闰年边界 + 每月 1 日抽样（原 DISABLED_YearRange1980To2100 的 fast 覆盖）。
TEST_F(DateTest, YearRangeCenturyBoundariesAndMonthStarts) {
    const std::chrono::year_month_day boundaries[] = {
        {std::chrono::year{1980}, std::chrono::month{1}, std::chrono::day{1}},
        {std::chrono::year{2000}, std::chrono::month{2}, std::chrono::day{29}},
        {std::chrono::year{2096}, std::chrono::month{2}, std::chrono::day{29}},
        {std::chrono::year{2100}, std::chrono::month{12}, std::chrono::day{31}},
    };
    for (const auto& ymd : boundaries) {
        check_date(std::chrono::sys_days{ymd});
    }
    for (int32_t y = 1980; y <= 2100; ++y) {
        for (int32_t m = 1; m <= 12; ++m) {
            check_date(std::chrono::sys_days{std::chrono::year_month_day{
                std::chrono::year{y}, std::chrono::month{static_cast<uint32_t>(m)},
                std::chrono::day{1}}});
        }
    }
}

// 30 日月末的 ±1/±2/±13 月偏移：补齐抽样版步长 3 漏掉的 |delta| ∈ {1, 2, 13}。
TEST_F(DateTest, MonthEndTruncationAdjacentAndCrossYearOffsets) {
    check_date_month_end_truncation(2023, 2024, 1, -13, 13, 1);
}

// ============================================================
// 与 DzDate 的互转、混合比较、零开销（#658 AC）
// ============================================================

TEST_F(DateTest, ImplicitConversionBothDirections) {
    const Date d{2024, 6, 15};
    const DzDate dz = d;  // C++ -> C 隐式
    EXPECT_EQ(dz, d.days_since_epoch());
    const Date back = dz;  // C -> C++ 隐式
    EXPECT_EQ(back, d);
    // 函数传参两个方向都无需 cast，且形参类型显式钉住（见 round_trip 注释）
    EXPECT_EQ(round_trip<Date>(dz), d);
    EXPECT_EQ(round_trip<DzDate>(d), d.days_since_epoch());
}

TEST_F(DateTest, WritesIntoShmFieldWithoutCast) {
    MimicTickC c_row;
    c_row.date = Date{2024, 6, 15};  // 直接写进 DzDate 字段
    EXPECT_EQ(c_row.date, 19889);
    const Date read_back = c_row.date;  // 从 DzDate 字段直接读
    EXPECT_EQ(read_back, (Date{2024, 6, 15}));
    EXPECT_EQ(c_row.date, read_back);  // 与裸 C 值直接比较
}

TEST_F(DateTest, MixedComparisonAllForms) {
    const Date d{2024, 6, 15};
    const DzDate same = d.days_since_epoch();
    const DzDate later = same + 1;
    const DzDate earlier = same - 1;

    // 12 种形态：== != < <= > >= × 两个方向（<=> 另行断言，见下）
    EXPECT_TRUE(d == same);
    EXPECT_TRUE(same == d);
    EXPECT_FALSE(d != same);
    EXPECT_FALSE(same != d);
    EXPECT_TRUE(d < later);
    EXPECT_TRUE(later > d);
    EXPECT_TRUE(earlier < d);
    EXPECT_TRUE(d > earlier);
    EXPECT_TRUE(d <= same);
    EXPECT_TRUE(same >= d);
    EXPECT_TRUE(d >= same);
    EXPECT_TRUE(same <= d);

    // <=> 两个方向（反向由 rewritten candidate 自动反转）
    EXPECT_EQ((d <=> same), std::strong_ordering::equal);
    EXPECT_EQ((d <=> later), std::strong_ordering::less);
    EXPECT_EQ((later <=> d), std::strong_ordering::greater);
    EXPECT_EQ((same <=> d), std::strong_ordering::equal);
    EXPECT_EQ((earlier <=> d), std::strong_ordering::less);
}

TEST_F(DateTest, BitCastRoundTripIsLossless) {
    const Date d{2024, 6, 15};
    const DzDate bits = std::bit_cast<DzDate>(d);
    EXPECT_EQ(bits, d.days_since_epoch());
    EXPECT_EQ(std::bit_cast<Date>(bits), d);
    const Date sentinel{-1};
    EXPECT_EQ(std::bit_cast<DzDate>(sentinel), -1);
    EXPECT_EQ(std::bit_cast<Date>(std::bit_cast<DzDate>(sentinel)).days_since_epoch(), -1);
}

// 一元运算同样会经 `operator DzDate` 静默退化成内建 int 运算（`Date d = -x;`）。
// `!d` 有意保留——真值化是固有残留风险，权威说明见 time.h 同名护栏。
TEST_F(DateTest, UnaryOperatorsAreRejected) {
    static_assert(!CanUnaryMinus<Date>::value);
    static_assert(!CanUnaryPlus<Date>::value);
    static_assert(!CanComplement<Date>::value);
    static_assert(CanLogicalNot<Date>::value);
    // 真实 duration 的取负不受影响
    static_assert(CanUnaryMinus<std::chrono::days>::value);
    EXPECT_EQ((Date{2024, 6, 15} - std::chrono::days{15}), (Date{2024, 5, 31}));
    SUCCEED();
}

TEST_F(DateTest, MimicBarDateLayoutIsByteIdenticalToCStruct) {
    // AC 原文要「mimic `Bar` 字段布局」——`Bar` 里能用 Date 替换的字段只有 `date`；
    // 时间字段是交易日内秒（ADR 0031 决策 2），不属 `Time` 的坐标，保持裸 `int32_t` 不动。
    //
    // 必须先 memset：`Bar` 有 7 字节尾部 padding（`is_final`@88 之后），两版结构各建一个
    // **独立局部对象**时这些字节的值未指定，直接整块 memcmp 会把 padding 当字段比。
    // 实测 gcc 恰好把 padding 清零（全档位通过），clang 不清零（-O0/-O2 失败；
    // 具体 memcmp 返回值随构建变化，不写死数字）——这是可移植性缺陷，不是断言太严。
    // 先清零再比，比的就只剩「字段偏移 + 字段值」，正是要证的东西。
    MimicBarDateC c_row;
    MimicBarDateCpp cpp_row;
    std::memset(static_cast<void*>(&c_row), 0, sizeof(c_row));
    std::memset(static_cast<void*>(&cpp_row), 0, sizeof(cpp_row));

    c_row.date = Date{2024, 6, 15};
    c_row.begin_sec = 34200;
    c_row.open = 4000.5;

    cpp_row.date = Date{2024, 6, 15};
    cpp_row.begin_sec = 34200;
    cpp_row.open = 4000.5;

    EXPECT_EQ(std::memcmp(&c_row, &cpp_row, sizeof(c_row)), 0);
    EXPECT_EQ(c_row.date, cpp_row.date);
    EXPECT_EQ(cpp_row.date, (Date{2024, 6, 15}));

    // 反向：把 C 行整块搬进 C++ 行，字段语义等价
    MimicBarDateCpp copied;
    std::memset(static_cast<void*>(&copied), 0, sizeof(copied));
    std::memcpy(static_cast<void*>(&copied), &c_row, sizeof(c_row));
    EXPECT_EQ(copied.date, c_row.date);
    EXPECT_EQ(copied.begin_sec, c_row.begin_sec);
    EXPECT_EQ(copied.open, c_row.open);
}

TEST_F(DateTest, MimicTickLayoutIsByteIdenticalToCStruct) {
    MimicTickC c_row;
    c_row.date = Date{2024, 6, 15};
    c_row.time = Time{9, 30, 15};
    c_row.last_price = 4000.5;

    MimicTickCpp cpp_row;
    cpp_row.date = Date{2024, 6, 15};
    cpp_row.time = Time{9, 30, 15};
    cpp_row.last_price = 4000.5;

    EXPECT_EQ(std::memcmp(&c_row, &cpp_row, sizeof(c_row)), 0);

    // 反向：把 C 结构体整块 memcpy 到 C++ 结构体，字段语义等价
    MimicTickCpp copied{};
    // -Wclass-memaccess 认可显式转 void* 的「按字节搬运」语义，shm 互操作正是此意。
    std::memcpy(static_cast<void*>(&copied), &c_row, sizeof(c_row));
    EXPECT_EQ(copied.date, c_row.date);
    EXPECT_EQ(copied.time, c_row.time);
    EXPECT_EQ(copied.last_price, c_row.last_price);
}
