#include "c_interop_probe.h"

#include <dztrader/types.h>
#include <dztrader/date_time/time.h>
#include <dztrader/date_time/date.h>
#include <dztrader/structs.h>

#include <bit>
#include <chrono>
#include <compare>
#include <cstdint>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <gtest/gtest.h>

using namespace dztrader;
using namespace dztrader::strategy_api::test;

namespace {

// ---------------------------------------------------------------------------
// 编译期拒绝项（#656 AC）用 detection idiom 固化：删除/不存在的 API 必须让
// 表达式良构性探测变 false，这样「已移除」是可回归的，不靠「没写测试」维持。
// ---------------------------------------------------------------------------

/// 四参写法 Time{h, m, s, ms} 必须编译期拒绝（第 4 参已随亚秒能力移除）。
template <typename T, typename = void>
struct CanConstructFourArgs : std::false_type {};
template <typename T>
struct CanConstructFourArgs<T, std::void_t<decltype(T{9, 30, 0, 500})>> : std::true_type {};

template <typename T, typename = void>
struct HasMillisec : std::false_type {};
template <typename T>
struct HasMillisec<T, std::void_t<decltype(std::declval<const T&>().millisec())>> : std::true_type {
};

template <typename T, typename = void>
struct HasSubsecond : std::false_type {};
template <typename T>
struct HasSubsecond<T, std::void_t<decltype(std::declval<const T&>().subsecond())>>
    : std::true_type {};

template <typename T, typename = void>
struct HasAddMillisecs : std::false_type {};
template <typename T>
struct HasAddMillisecs<T, std::void_t<decltype(std::declval<const T&>().add_millisecs(1))>>
    : std::true_type {};

template <typename T, typename = void>
struct HasFromMillisecsSinceMidnight : std::false_type {};
template <typename T>
struct HasFromMillisecsSinceMidnight<T, std::void_t<decltype(T::from_millisecs_since_midnight(0))>>
    : std::true_type {};

template <typename T, typename = void>
struct HasMillisecsTo : std::false_type {};
template <typename T>
struct HasMillisecsTo<
    T,
    std::void_t<decltype(std::declval<const T&>().millisecs_to(std::declval<const T&>()))>>
    : std::true_type {};

template <typename T, typename = void>
struct HasToStringWithFraction : std::false_type {};
template <typename T>
struct HasToStringWithFraction<T,
                               std::void_t<decltype(std::declval<const T&>().to_string("%S", 0))>>
    : std::true_type {};

/// Time 的 duration 算术接受哪些时长：秒/分/时可用，毫秒及更细必须被约束挡住。
template <typename D, typename = void>
struct CanAddDuration : std::false_type {};
template <typename D>
struct CanAddDuration<D, std::void_t<decltype(std::declval<Time>() + std::declval<D>())>>
    : std::true_type {};

template <typename D, typename = void>
struct CanSubDuration : std::false_type {};
template <typename D>
struct CanSubDuration<D, std::void_t<decltype(std::declval<Time>() - std::declval<D>())>>
    : std::true_type {};

template <typename D, typename = void>
struct CanAddAssignDuration : std::false_type {};
template <typename D>
struct CanAddAssignDuration<D, std::void_t<decltype(std::declval<Time&>() += std::declval<D>())>>
    : std::true_type {};

template <typename D, typename = void>
struct CanSubAssignDuration : std::false_type {};
template <typename D>
struct CanSubAssignDuration<D, std::void_t<decltype(std::declval<Time&>() -= std::declval<D>())>>
    : std::true_type {};

}  // namespace

// ============================================================
// 布局与零开销（ADR 0075 决策 9、ADR 0101 决策 9/10）
// ============================================================
static_assert(sizeof(Time) == 4, "time must stay 4 bytes (bit-identical to the wire int32_t)");
static_assert(alignof(Time) == 4, "time must stay 4-byte aligned");
static_assert(std::is_trivially_copyable_v<Time>, "time must be trivially copyable");
static_assert(std::is_standard_layout_v<Time>, "time must be standard layout");
// 去掉隐式转换（ADR 0101 决策 10）：与 int32_t 双向都不允许隐式互转、无 operator int32_t。
static_assert(!std::is_convertible_v<int32_t, Time>, "int32_t -> time must not be implicit");
static_assert(!std::is_convertible_v<Time, int32_t>, "time -> int32_t must not be implicit");
static_assert(std::is_constructible_v<Time, int32_t>, "time must keep explicit int32_t ctor");
static_assert(!CanStaticCastToInt32<Time>::value, "time must not expose operator int32_t");
static_assert(std::is_nothrow_constructible_v<Time, int32_t>,
              "bare time construction must stay noexcept (shm sentinel)");
// `Time` 与 `Date` 互不可转换、互不可比较（ADR 0075 决策 3）。
static_assert(!std::is_convertible_v<Time, Date>);
static_assert(!std::is_convertible_v<Date, Time>);
static_assert(!CanEq<Time, Date>::value);
static_assert(!CanEq<Date, Time>::value);
// `Time` 与裸 int 不再可比（ADR 0101 决策 10）。
static_assert(!CanEq<Time, int>::value);
static_assert(!CanEq<int, Time>::value);
static_assert(!CanLt<Time, int>::value);
// `Time` 进入公开 shm 结构体字段（ADR 0101 决策 9）。
static_assert(std::is_same_v<decltype(dztrader::Tick::time), Time>);
static_assert(std::is_same_v<decltype(dztrader::OrderReport::time), Time>);
static_assert(std::is_same_v<decltype(dztrader::TradeReport::time), Time>);

// ============================================================
// 互转 / 混合比较 / 从严护栏的编译期断言
//
// 全部落在下面的 `TEST_F` 用例里（仓内先例 `dt_common_test.cpp` 的 ConceptsTest）：
// 断言与用例同名同址，读者不必在文件头与用例体之间来回对照；同一批 `static_assert`
// 只写一份。布局事实（ADR 0075 决策 9）例外——它们由头文件自身断言，这里再从消费方
// TU 复核一次，故保留在文件作用域。
// ============================================================

class TimeTest : public ::testing::Test {
protected:
    Time midnight_;
    Time noon_{12, 0, 0};
    Time market_open_{9, 30, 0};
    Time night_session_{21, 0, 0};
};

TEST_F(TimeTest, DefaultConstructorIsMidnight) {
    Time t;
    EXPECT_EQ(t.hour(), 0);
    EXPECT_EQ(t.minute(), 0);
    EXPECT_EQ(t.second(), 0);
    EXPECT_EQ(t.seconds_since_midnight(), 0);
}

TEST_F(TimeTest, ConstructorFromSecondsSinceMidnight) {
    Time t{0};
    EXPECT_EQ(t, midnight_);
    Time t2{86399};
    EXPECT_EQ(t2.hour(), 23);
    EXPECT_EQ(t2.minute(), 59);
    EXPECT_EQ(t2.second(), 59);
}

TEST_F(TimeTest, ConstructorFromHMS) {
    Time t{9, 30, 15};
    EXPECT_EQ(t.hour(), 9);
    EXPECT_EQ(t.minute(), 30);
    EXPECT_EQ(t.second(), 15);
    // 秒语义的唯一硬证据：内部存的就是距午夜秒数本身。
    EXPECT_EQ(t.seconds_since_midnight(), 34215);
}

TEST_F(TimeTest, ConstructorFromHMSDefaultSec) {
    Time t{9, 30};
    EXPECT_EQ(t.hour(), 9);
    EXPECT_EQ(t.minute(), 30);
    EXPECT_EQ(t.second(), 0);
    EXPECT_EQ(t.seconds_since_midnight(), 34200);
}

TEST_F(TimeTest, ConstructorFromChronoHMS) {
    Time t{std::chrono::hours{9}, std::chrono::minutes{30}, std::chrono::seconds{15}};
    EXPECT_EQ(t.hour(), 9);
    EXPECT_EQ(t.minute(), 30);
    EXPECT_EQ(t.second(), 15);
    EXPECT_EQ(t.seconds_since_midnight(), 34215);
}

TEST_F(TimeTest, ConstructorFromHhMmSs) {
    auto dur = std::chrono::hours{9} + std::chrono::minutes{30} + std::chrono::seconds{15};
    auto hms = std::chrono::hh_mm_ss{dur};
    Time t{hms};
    EXPECT_EQ(t.hour(), 9);
    EXPECT_EQ(t.minute(), 30);
    EXPECT_EQ(t.second(), 15);
}

TEST_F(TimeTest, Accessors) {
    Time t{14, 35, 45};
    EXPECT_EQ(t.hour(), 14);
    EXPECT_EQ(t.minute(), 35);
    EXPECT_EQ(t.second(), 45);
}

TEST_F(TimeTest, TimeSinceMidnight) {
    Time t{1, 30, 0};
    // 默认类型为秒；显式取毫秒是秒→毫秒无损放大，仍然可用。
    EXPECT_EQ(t.time_since_midnight().count(), 5400);
    EXPECT_EQ(t.time_since_midnight<std::chrono::seconds>().count(), 5400);
    EXPECT_EQ(t.time_since_midnight<std::chrono::milliseconds>().count(), 5400000);
    EXPECT_EQ(t.time_since_midnight<std::chrono::minutes>().count(), 90);
    EXPECT_EQ(t.time_since_midnight<std::chrono::hours>().count(), 1);
}

TEST_F(TimeTest, SecondsMinutesHoursSinceMidnight) {
    Time t{9, 30, 15};
    EXPECT_EQ(t.seconds_since_midnight(), 34215);
    EXPECT_EQ(t.minutes_since_midnight(), 570);
    EXPECT_EQ(t.hours_since_midnight(), 9);
}

TEST_F(TimeTest, AddHoursPositive) {
    auto t = market_open_.add_hours(1);
    EXPECT_EQ(t.hour(), 10);
    EXPECT_EQ(t.minute(), 30);
}

TEST_F(TimeTest, AddHoursNegative) {
    auto t = market_open_.add_hours(-1);
    EXPECT_EQ(t.hour(), 8);
    EXPECT_EQ(t.minute(), 30);
}

TEST_F(TimeTest, AddMinutes) {
    auto t = market_open_.add_minutes(30);
    EXPECT_EQ(t.hour(), 10);
    EXPECT_EQ(t.minute(), 0);
}

TEST_F(TimeTest, AddSeconds) {
    auto t = Time{9, 30, 0}.add_seconds(30);
    EXPECT_EQ(t.second(), 30);
}

TEST_F(TimeTest, WrapAroundAdd) {
    Time t{23, 0, 0};
    auto r = t.add_hours(2);
    EXPECT_EQ(r.hour(), 1);
    EXPECT_EQ(r.minute(), 0);
}

TEST_F(TimeTest, WrapAroundSubtract) {
    // 秒语义下的回卷边界：午夜前一秒回到 23:59:59。
    auto r = Time{0, 0, 0}.add_seconds(-1);
    EXPECT_EQ(r.hour(), 23);
    EXPECT_EQ(r.minute(), 59);
    EXPECT_EQ(r.second(), 59);
}

TEST_F(TimeTest, HoursToPositive) {
    Time a{9, 0, 0};
    Time b{11, 0, 0};
    EXPECT_EQ(a.hours_to(b), 2);
}

TEST_F(TimeTest, HoursToNegative) {
    Time a{11, 0, 0};
    Time b{9, 0, 0};
    EXPECT_EQ(a.hours_to(b), -2);
}

TEST_F(TimeTest, MinutesTo) {
    Time a{9, 0, 0};
    Time b{9, 30, 0};
    EXPECT_EQ(a.minutes_to(b), 30);
}

TEST_F(TimeTest, SecondsTo) {
    Time a{9, 30, 0};
    Time b{9, 30, 30};
    EXPECT_EQ(a.seconds_to(b), 30);
}

TEST_F(TimeTest, SecondsToZero) { EXPECT_EQ(midnight_.seconds_to(midnight_), 0); }

TEST_F(TimeTest, OperatorPlusDuration) {
    Time t{10, 0, 0};
    auto r = t + std::chrono::hours{2};
    EXPECT_EQ(r.hour(), 12);
}

TEST_F(TimeTest, DurationArithmeticWrapsWithinDay) {
    // 三个可用的 duration 档位都要正确跨午夜回卷，不是只有 hours 可用（#658 AC）。
    EXPECT_EQ((Time{23, 59, 59} + std::chrono::seconds{1}), (Time{0, 0, 0}));
    EXPECT_EQ((Time{23, 59, 0} + std::chrono::minutes{1}), (Time{0, 0, 0}));
    EXPECT_EQ((Time{23, 0, 0} + std::chrono::hours{2}), (Time{1, 0, 0}));
    EXPECT_EQ((Time{0, 0, 1} - std::chrono::seconds{1}), (Time{0, 0, 0}));
    EXPECT_EQ((Time{0, 0, 0} - std::chrono::seconds{1}), (Time{23, 59, 59}));
    EXPECT_EQ((Time{0, 30, 0} - std::chrono::minutes{60}), (Time{23, 30, 0}));
    EXPECT_EQ((Time{1, 0, 0} - std::chrono::hours{2}), (Time{23, 0, 0}));
    // 超过一整天仍回卷到日内
    EXPECT_EQ((Time{9, 0, 0} + std::chrono::hours{30}), (Time{15, 0, 0}));
}

TEST_F(TimeTest, OperatorMinusDuration) {
    Time t{10, 0, 0};
    auto r = t - std::chrono::hours{2};
    EXPECT_EQ(r.hour(), 8);
}

TEST_F(TimeTest, OperatorPlusAssign) {
    Time t{10, 0, 0};
    t += std::chrono::hours{2};
    EXPECT_EQ(t.hour(), 12);
}

TEST_F(TimeTest, OperatorMinusAssign) {
    Time t{10, 0, 0};
    t -= std::chrono::hours{2};
    EXPECT_EQ(t.hour(), 8);
}

TEST_F(TimeTest, OperatorTimeDifference) {
    Time a{9, 0, 0};
    Time b{10, 30, 0};
    auto diff = b - a;
    EXPECT_EQ(diff.count(), 5400);
}

TEST_F(TimeTest, ComparisonOperators) {
    Time a{9, 0, 0};
    Time b{10, 0, 0};
    EXPECT_EQ(a, a);
    EXPECT_NE(a, b);
    EXPECT_LT(a, b);
    EXPECT_LE(a, b);
    EXPECT_LE(a, a);
    EXPECT_GT(b, a);
    EXPECT_GE(b, a);
    EXPECT_GE(a, a);
}

TEST_F(TimeTest, ExplicitConstructionAndAccessors) {
    const Time t{9, 30, 15};
    const int32_t secs = t.seconds_since_midnight();
    EXPECT_EQ(secs, 34215);
    const Time back{secs};  // 显式构造（explicit，不校验）
    EXPECT_EQ(back, t);
    static_assert(std::is_constructible_v<Time, int32_t>);
    static_assert(!std::is_convertible_v<int32_t, Time>);
    SUCCEED();
}

TEST_F(TimeTest, InvalidValueAndIsValidBoundary) {
    static_assert(Time::INVALID.seconds_since_midnight() == -1);
    EXPECT_EQ(Time::INVALID.seconds_since_midnight(), -1);
    EXPECT_FALSE(Time::INVALID.is_valid());
    // `Time{}` 是 00:00:00（有效时刻）；`Time{-1}` 是 Time::INVALID。
    EXPECT_EQ(Time{}.seconds_since_midnight(), 0);
    EXPECT_TRUE(Time{}.is_valid());
    EXPECT_TRUE((Time{0}).is_valid());
    EXPECT_TRUE((Time{86399}).is_valid());
    EXPECT_FALSE((Time{-1}).is_valid());
    EXPECT_EQ((Time{-1}), Time::INVALID);
    EXPECT_FALSE((Time{-2}).is_valid());
    EXPECT_FALSE((Time{86400}).is_valid());
    // is_valid() 边界：0..86399 两端逐点核对
    for (const int32_t secs : {-2, -1, 0, 1, 86398, 86399, 86400, 86401}) {
        EXPECT_EQ((Time{secs}).is_valid(), secs >= 0 && secs <= 86399) << "secs=" << secs;
    }
}

TEST_F(TimeTest, WritesIntoShmFieldWithExplicitValue) {
    // shm 字段现在就是 `Time`（ADR 0101 决策 9）：直接赋值同类型，不再经旧 C 别名互转。
    // MimicTickCpp 是共享探针头里「shm 帧字段位置」的类型化模型（`dztrader::Tick` 的
    // (date, time, …) 前缀），与 date_test 的同名用例复用同一份布局事实。
    dztrader::Tick tick{};
    tick.time = Time{21, 0, 0};
    EXPECT_EQ(tick.time, night_session_);
    EXPECT_EQ(tick.time.seconds_since_midnight(), 75600);
    MimicTickCpp holder{};
    holder.time = tick.time;
    EXPECT_EQ(holder.time, tick.time);
    const Time read_back = holder.time;
    EXPECT_EQ(read_back, night_session_);
    // 与线上裸字逐位一致：bit_cast<int32_t> == seconds_since_midnight()
    EXPECT_EQ(std::bit_cast<int32_t>(read_back), read_back.seconds_since_midnight());
}

TEST_F(TimeTest, ComparisonOperatorsAndSpaceship) {
    // 先钉住「同类型比较存在」这件事本身（ADR 0075 决策 3）；Time 与裸 int 不可比
    // （ADR 0101 决策 10，见文件顶部 static_assert）。
    static_assert(CanEq<Time, Time>::value);
    static_assert(CanLt<Time, Time>::value);
    static_assert(CanSpaceship<Time, Time>::value);

    const Time t{9, 30, 15};
    const Time same = t;
    const Time later = t.add_seconds(1);
    const Time earlier = t.add_seconds(-1);

    // 12 种形态：== != < <= > >= × 两个方向（<=> 另行断言，见下）
    EXPECT_TRUE(t == same);
    EXPECT_TRUE(same == t);
    EXPECT_FALSE(t != same);
    EXPECT_FALSE(same != t);
    EXPECT_TRUE(t < later);
    EXPECT_TRUE(later > t);
    EXPECT_TRUE(earlier < t);
    EXPECT_TRUE(t > earlier);
    EXPECT_TRUE(t <= same);
    EXPECT_TRUE(same >= t);
    EXPECT_TRUE(t >= same);
    EXPECT_TRUE(same <= t);

    // <=> 两个方向（反向由 rewritten candidate 自动反转）
    EXPECT_EQ((t <=> same), std::strong_ordering::equal);
    EXPECT_EQ((t <=> later), std::strong_ordering::less);
    EXPECT_EQ((later <=> t), std::strong_ordering::greater);
    EXPECT_EQ((same <=> t), std::strong_ordering::equal);
    EXPECT_EQ((earlier <=> t), std::strong_ordering::less);
}

TEST_F(TimeTest, BitCastRoundTripIsLossless) {
    const Time t{9, 30, 15};
    const int32_t bits = std::bit_cast<int32_t>(t);
    EXPECT_EQ(bits, 34215);
    EXPECT_EQ(std::bit_cast<Time>(bits), t);
    // Time::INVALID（-1）是既有线上哨兵：位模式 -1 往返
    EXPECT_EQ(std::bit_cast<int32_t>(Time::INVALID), -1);
    EXPECT_EQ(std::bit_cast<Time>(-1), Time::INVALID);
    const Time sentinel{-1};
    EXPECT_EQ(std::bit_cast<int32_t>(sentinel), -1);
    EXPECT_EQ(std::bit_cast<Time>(std::bit_cast<int32_t>(sentinel)).seconds_since_midnight(), -1);
}

TEST_F(TimeTest, FromHhMmSsValid) {
    auto t = Time::from_hh_mm_ss(9, 30, 15);
    EXPECT_EQ(t.hour(), 9);
    EXPECT_EQ(t.minute(), 30);
    EXPECT_EQ(t.second(), 15);
}

TEST_F(TimeTest, FromHhMmSsInvalidHour) {
    EXPECT_THROW(Time::from_hh_mm_ss(-1, 0, 0), std::invalid_argument);
    EXPECT_THROW(Time::from_hh_mm_ss(24, 0, 0), std::invalid_argument);
}

TEST_F(TimeTest, FromHhMmSsInvalidMinute) {
    EXPECT_THROW(Time::from_hh_mm_ss(0, -1, 0), std::invalid_argument);
    EXPECT_THROW(Time::from_hh_mm_ss(0, 60, 0), std::invalid_argument);
}

TEST_F(TimeTest, FromHhMmSsInvalidSecond) {
    EXPECT_THROW(Time::from_hh_mm_ss(0, 0, -1), std::invalid_argument);
    EXPECT_THROW(Time::from_hh_mm_ss(0, 0, 60), std::invalid_argument);
}

TEST_F(TimeTest, FromHhMmSsChronoInvalid) {
    EXPECT_THROW(Time::from_hh_mm_ss(std::chrono::hours{24}, std::chrono::minutes{0}),
                 std::invalid_argument);
}

TEST_F(TimeTest, FromHhMmSsHmsInvalid) {
    auto dur = std::chrono::hours{25};
    auto hms = std::chrono::hh_mm_ss{dur};
    EXPECT_THROW(Time::from_hh_mm_ss(hms), std::invalid_argument);
}

TEST_F(TimeTest, FromSecondsSinceMidnightValid) {
    auto t = Time::from_seconds_since_midnight(0);
    EXPECT_EQ(t, midnight_);
    auto t2 = Time::from_seconds_since_midnight(86399);
    EXPECT_EQ(t2.hour(), 23);
    EXPECT_EQ(t2.second(), 59);
}

TEST_F(TimeTest, FromSecondsSinceMidnightInvalid) {
    EXPECT_THROW(Time::from_seconds_since_midnight(-1), std::invalid_argument);
    EXPECT_THROW(Time::from_seconds_since_midnight(86400), std::invalid_argument);
}

TEST_F(TimeTest, RawIntConstructionCarriesSentinelWithoutThrowing) {
    // shm 边界必须无损承载任意位模式（parse_ctp_time 的 -1 哨兵）：
    // 裸构造不校验、不抛异常；校验只归 from_seconds_since_midnight。
    Time sentinel{-1};
    EXPECT_EQ(sentinel.seconds_since_midnight(), -1);
    Time big{86'400};
    EXPECT_EQ(big.seconds_since_midnight(), 86'400);
}

TEST_F(TimeTest, RawIntConstructionIsNoexcept) {
    static_assert(std::is_nothrow_constructible_v<Time, int32_t>);
    SUCCEED();
}

TEST_F(TimeTest, ToStringDefaultFormat) {
    Time t{9, 30, 15};
    EXPECT_EQ(t.to_string(), "09:30:15");
}

TEST_F(TimeTest, ToStringCustomFormat) {
    Time t{9, 30, 15};
    EXPECT_EQ(t.to_string("%R"), "09:30");
    EXPECT_EQ(t.to_string("%T"), "09:30:15");
}

TEST_F(TimeTest, ToStringWithoutSeparators) {
    // 格式化「样式」能力与亚秒无关：无分隔符组合照常可用（#656 AC）。
    Time t{9, 30, 15};
    EXPECT_EQ(t.to_string("%H%M%S"), "093015");
}

TEST_F(TimeTest, ToStringWithLiteralSeparators) {
    Time t{9, 30, 15};
    EXPECT_EQ(t.to_string("at %H-%M-%S"), "at 09-30-15");
}

TEST_F(TimeTest, ToStringSecondIsAlwaysIntegral) {
    // fraction 形参已移除，%S 恒输出整数秒——不带小数点。
    Time t{9, 30, 15};
    EXPECT_EQ(t.to_string("%S"), "15");
    EXPECT_EQ(t.to_string("%T"), "09:30:15");
}

TEST_F(TimeTest, ToStringStringTypeTemplate) {
    Time t{9, 30, 15};
    auto s = t.to_string<std::string>();
    EXPECT_EQ(s, "09:30:15");
}

TEST_F(TimeTest, FromStringNormal) {
    auto t = Time::from_string("09:30:15");
    EXPECT_EQ(t.hour(), 9);
    EXPECT_EQ(t.minute(), 30);
    EXPECT_EQ(t.second(), 15);
}

TEST_F(TimeTest, FromStringMissingComponentsDefault) {
    auto t = Time::from_string("09:30", "%H:%M");
    EXPECT_EQ(t.hour(), 9);
    EXPECT_EQ(t.minute(), 30);
    EXPECT_EQ(t.second(), 0);
}

TEST_F(TimeTest, FromStringNoTimeComponents) {
    EXPECT_THROW(Time::from_string("2024", "%Y"), std::invalid_argument);
}

TEST_F(TimeTest, FromStringInvalidTime) {
    EXPECT_THROW(Time::from_string("25:00:00"), std::out_of_range);
}

TEST_F(TimeTest, FromStringWithFractionThrows) {
    // 秒精度类型不承载亚秒：小数部分必须显式拒绝，不能静默截断成 09:30:15。
    EXPECT_THROW(Time::from_string("09:30:15.500"), std::invalid_argument);
    EXPECT_THROW(Time::from_string("09:30:15.5"), std::invalid_argument);
}

TEST_F(TimeTest, OperatorStream) {
    Time t{9, 30, 15};
    std::ostringstream oss;
    oss << t;
    EXPECT_EQ(oss.str(), "09:30:15");
}

TEST_F(TimeTest, SecondTraversal) {
    // 全交易日遍历（86400 次迭代）: 校验 hour/minute/second 与秒数的数学关系。
    for (int32_t secs = 0; secs < 86400; ++secs) {
        Time t = Time::from_seconds_since_midnight(secs);
        EXPECT_EQ(t.hour(), secs / 3600);
        EXPECT_EQ(t.minute(), (secs % 3600) / 60);
        EXPECT_EQ(t.second(), secs % 60);
    }
}

// ---------------------------------------------------------------------------
// 编译期拒绝项（#656 AC4/A5）：亚秒 API 与四参构造必须不可用。
// ---------------------------------------------------------------------------

TEST_F(TimeTest, SubsecondApiRemoved) {
    static_assert(!CanConstructFourArgs<Time>::value);
    static_assert(!HasMillisec<Time>::value);
    static_assert(!HasSubsecond<Time>::value);
    static_assert(!HasAddMillisecs<Time>::value);
    static_assert(!HasFromMillisecsSinceMidnight<Time>::value);
    static_assert(!HasMillisecsTo<Time>::value);
    static_assert(!HasToStringWithFraction<Time>::value);
    SUCCEED();
}

// ---------------------------------------------------------------------------
// duration 算术收窄（issue #655）：秒精度的 Time 只接受秒/分/时。
// 毫秒及更细若在约束层放行、靠函数体里静默取整，是最难发现的一类错误，
// 所以四个运算符都必须在重载决议阶段就拒绝。dt_common_test 按 #656 AC
// 保持零改动，故该约束的行为证据落在这里。
// ---------------------------------------------------------------------------
TEST_F(TimeTest, DurationArithmeticAcceptsWholeSeconds) {
    static_assert(CanAddDuration<std::chrono::seconds>::value);
    static_assert(CanAddDuration<std::chrono::minutes>::value);
    static_assert(CanAddDuration<std::chrono::hours>::value);
    static_assert(CanSubDuration<std::chrono::seconds>::value);
    static_assert(CanSubDuration<std::chrono::minutes>::value);
    static_assert(CanSubDuration<std::chrono::hours>::value);
    static_assert(CanAddAssignDuration<std::chrono::seconds>::value);
    static_assert(CanAddAssignDuration<std::chrono::minutes>::value);
    static_assert(CanAddAssignDuration<std::chrono::hours>::value);
    static_assert(CanSubAssignDuration<std::chrono::seconds>::value);
    static_assert(CanSubAssignDuration<std::chrono::minutes>::value);
    static_assert(CanSubAssignDuration<std::chrono::hours>::value);
    SUCCEED();
}

TEST_F(TimeTest, DurationArithmeticRejectsSubsecond) {
    static_assert(!CanAddDuration<std::chrono::milliseconds>::value);
    static_assert(!CanAddDuration<std::chrono::microseconds>::value);
    static_assert(!CanAddDuration<std::chrono::nanoseconds>::value);
    static_assert(!CanSubDuration<std::chrono::milliseconds>::value);
    static_assert(!CanSubDuration<std::chrono::microseconds>::value);
    static_assert(!CanSubDuration<std::chrono::nanoseconds>::value);
    static_assert(!CanAddAssignDuration<std::chrono::milliseconds>::value);
    static_assert(!CanAddAssignDuration<std::chrono::microseconds>::value);
    static_assert(!CanAddAssignDuration<std::chrono::nanoseconds>::value);
    static_assert(!CanSubAssignDuration<std::chrono::milliseconds>::value);
    static_assert(!CanSubAssignDuration<std::chrono::microseconds>::value);
    static_assert(!CanSubAssignDuration<std::chrono::nanoseconds>::value);
    SUCCEED();
}

// Time - Time 仍是合法的时刻差值（返回 duration），不能被上面的收窄误伤。
TEST_F(TimeTest, TimeDifferenceYieldsDuration) {
    static_assert(std::is_same_v<decltype(std::declval<Time>() - std::declval<Time>()),
                                 std::chrono::seconds>);
    Time a{9, 0, 0};
    Time b{10, 30, 0};
    EXPECT_EQ((b - a).count(), 5400);
}

// ---------------------------------------------------------------------------
// 裸整数算术全部编译期拒绝（#658 AC）。拒绝项与上面 duration 收窄分开成组：
// 前者来自 concept 约束的 delete 模板（ADR 0075 决策 4），后者来自 WholeSecondDuration
// 约束（决策 5），失效原因不同，报错时能直接指向哪一层护栏坏了。
// ---------------------------------------------------------------------------
TEST_F(TimeTest, BareIntegerArithmeticIsRejected) {
    static_assert(!CanAdd<Time, int>::value);
    static_assert(!CanAdd<int, Time>::value);
    static_assert(!CanSub<Time, int>::value);
    static_assert(!CanSub<int, Time>::value);
    static_assert(!CanMul<Time, int>::value);
    static_assert(!CanMul<int, Time>::value);
    static_assert(!CanDiv<Time, int>::value);
    static_assert(!CanDiv<int, Time>::value);
    static_assert(!CanMod<Time, int>::value);
    static_assert(!CanMod<int, Time>::value);
    static_assert(!CanShl<Time, int>::value);
    static_assert(!CanShl<int, Time>::value);
    static_assert(!CanShr<Time, int>::value);
    static_assert(!CanShr<int, Time>::value);
    static_assert(!CanBand<Time, int>::value);
    static_assert(!CanBand<int, Time>::value);
    static_assert(!CanBor<Time, int>::value);
    static_assert(!CanBor<int, Time>::value);
    static_assert(!CanXor<Time, int>::value);
    static_assert(!CanXor<int, Time>::value);
    // 宽整型实参也被同一条模板覆盖
    static_assert(!CanAdd<Time, int64_t>::value);
    static_assert(!CanAdd<uint32_t, Time>::value);
    static_assert(!CanMul<Time, int64_t>::value);
    // Time + Time 无意义（Time - Time 合法，见 TimeDifferenceYieldsDuration）
    static_assert(!CanAdd<Time, Time>::value);
    SUCCEED();
}

// ---------------------------------------------------------------------------
// ADR 0101 决策 10 去掉隐式整数转换后，`-t` / `+t` / `~t` / `!t` 全部编译失败（无
// operator int32_t 与 operator bool）；删模板护栏仍在（ADR 0075 决策 4）。
// ---------------------------------------------------------------------------
TEST_F(TimeTest, UnaryOperatorsAreRejected) {
    static_assert(!CanUnaryMinus<Time>::value);
    static_assert(!CanUnaryPlus<Time>::value);
    static_assert(!CanComplement<Time>::value);
    static_assert(!CanLogicalNot<Time>::value);
    // 真实 duration 的取负不受影响（日内回卷靠它实现）
    static_assert(CanUnaryMinus<std::chrono::seconds>::value);
    static_assert(CanUnaryMinus<std::chrono::hours>::value);
    EXPECT_EQ((Time{0, 0, 0} - std::chrono::hours{2}), (Time{22, 0, 0}));
    SUCCEED();
}
