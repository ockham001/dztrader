#ifndef DZTRADER_DATE_TIME_TIME_H_
#define DZTRADER_DATE_TIME_TIME_H_

#include <chrono>
#include <compare>
#include <cstdint>
#include <ostream>
#include <type_traits>

#include <dztrader/data_type.h>

#include "./dt_common.h"
#include "./dt_formatter.h"
#include "./dt_parser.h"

namespace dztrader {

/**
 * @brief 日内时间：距午夜秒数（墙钟秒，0..86399）
 *
 * 与 shm 侧的纯 C 类型 `DzTime`（`int32_t`，距午夜秒数）**逐位一致**且双向隐式互转，
 * 因此「从 shm 读出直接赋值」「算好时间直接写回 shm 字段」「和 C 层的值直接比较」全部
 * 零摩擦；互转在 `-O2` 下是纯寄存器搬运（ADR 0075 决策 2、9）。
 *
 * 精度口径：**秒**。亚秒能力属于通用日期时间库 `DateTime`，不在本基本类型上
 * （ADR 0075 决策 1、6）。`Time` 与 `Date` 互相不可转换、不可比较（类型安全，ADR 0075
 * 决策 3）。
 *
 * 裸 `DzTime` 构造**不校验且 noexcept**：shm 边界必须能承载任意位模式（如
 * `parse_ctp_time` 的哨兵 `-1`），校验职责归唯一命名工厂 `from_seconds_since_midnight()`
 * （ADR 0075 决策 8）。
 *
 * @warning 已知残留风险（无法用类型系统消灭，见 ADR 0075 Consequences）：
 *          `std::chrono::milliseconds{t}` 会把秒值静默当毫秒；`if (t)`、`int i = t;` 合法
 *          ——双向隐式的固有代价。
 */
class Time {
    using Parser = details::DateTimeParser;

public:
    constexpr Time() = default;

    /// @brief shm -> C++ 隐式构造：不校验、noexcept（承载 shm 哨兵；校验入口见
    /// from_seconds_since_midnight）
    ///
    /// 形参类型就是 `DzTime`，语义无歧义：这是「默认赋值 / 函数传参 / 写回 shm 字段」零摩擦
    /// 的唯一实现方式（ADR 0075 决策 2）。
    constexpr Time(DzTime secs_since_midnight) noexcept
        : secs_(secs_since_midnight) {}

    /// @brief C++ -> shm 隐式转换（零开销，ADR 0075 决策 2）
    constexpr operator DzTime() const noexcept { return secs_; }

    /// @brief 时/分/秒构造（不校验，如需校验用 from_hh_mm_ss）
    constexpr Time(int32_t h, int32_t m, int32_t s = 0) noexcept
        : secs_{static_cast<int32_t>((static_cast<int64_t>(h) * SECS_PER_HOUR) +
                                     (static_cast<int64_t>(m) * SECS_PER_MIN) + s)} {}

    /// @brief chrono 时/分/秒构造（不校验，如需校验用 from_hh_mm_ss）
    constexpr Time(std::chrono::hours h,
                   std::chrono::minutes m,
                   std::chrono::seconds s = std::chrono::seconds{0}) noexcept
        : Time(static_cast<int32_t>(h.count()),
               static_cast<int32_t>(m.count()),
               static_cast<int32_t>(s.count())) {}

    /// @brief 由 hh_mm_ss 构造（亚秒精度的时长编译期拒绝）
    template <class Rep, class Period>
        requires(std::ratio_less_equal_v<std::ratio<1>, Period>)
    constexpr Time(  // NOLINT
        const std::chrono::hh_mm_ss<std::chrono::duration<Rep, Period>>& hms) noexcept
        : secs_{static_cast<int32_t>(
              std::chrono::duration_cast<std::chrono::seconds>(hms.to_duration()).count())} {}

    //

    [[nodiscard]] constexpr int32_t hour() const noexcept { return secs_ / SECS_PER_HOUR; }

    [[nodiscard]] constexpr int32_t minute() const noexcept {
        return (secs_ % SECS_PER_HOUR) / SECS_PER_MIN;
    }

    [[nodiscard]] constexpr int32_t second() const noexcept { return secs_ % SECS_PER_MIN; }

    //

    template <details::CoarseTimeDuration DurationType = std::chrono::seconds>
    [[nodiscard]] constexpr DurationType time_since_midnight() const noexcept {
        return std::chrono::duration_cast<DurationType>(std::chrono::seconds{secs_});
    }

    /// @brief 距午夜秒数（命名与 DateTime 的同名访问器一致）
    [[nodiscard]] constexpr int32_t seconds_since_midnight() const noexcept { return secs_; }

    [[nodiscard]] constexpr int32_t minutes_since_midnight() const noexcept {
        return secs_ / SECS_PER_MIN;
    }

    [[nodiscard]] constexpr int32_t hours_since_midnight() const noexcept {
        return secs_ / SECS_PER_HOUR;
    }

    //

    [[nodiscard]] constexpr Time add_hours(int32_t h) const noexcept {
        return (*this) + std::chrono::hours{h};
    }

    [[nodiscard]] constexpr Time add_minutes(int32_t m) const noexcept {
        return (*this) + std::chrono::minutes{m};
    }

    [[nodiscard]] constexpr Time add_seconds(int32_t s) const noexcept {
        return (*this) + std::chrono::seconds{s};
    }

    [[nodiscard]] constexpr int32_t hours_to(const Time& other) const noexcept {
        return seconds_to(other) / SECS_PER_HOUR;
    }

    [[nodiscard]] constexpr int32_t minutes_to(const Time& other) const noexcept {
        return seconds_to(other) / SECS_PER_MIN;
    }

    [[nodiscard]] constexpr int32_t seconds_to(const Time& other) const noexcept {
        return other.secs_ - secs_;
    }

    /// @brief 按格式串输出（`%S` 恒输出整数秒；亚秒格式化请用 DateTime）
    template <typename StringType = std::string>
    [[nodiscard]] StringType to_string(std::string_view fmt = DEFAULT_FORMAT) const {
        // 秒精度类型没有子秒分量：subsecond 保持 nullopt，%S/%T 恒输出整数秒。
        using Formatter = details::DateTimeFormatter<StringType, std::chrono::nanoseconds>;
        return Formatter{.hour = hour(), .minute = minute(), .second = second()}.format(
            fmt, NO_FRACTION);
    }

    //

    /**
     * @brief 按格式串解析（只接受整秒；带小数部分抛 std::invalid_argument）
     * @throw std::invalid_argument 格式串/输入不匹配、缺时间分量，或输入含小数秒
     * @throw std::out_of_range 时/分/秒越界
     */
    static Time from_string(std::string_view str, std::string_view fmt = DEFAULT_FORMAT) {
        auto fields = Parser::parse(str, fmt);
        // 秒精度类型不承载亚秒：小数部分必须显式拒绝，不能静默截断
        if (fields.subsecond) {
            throw std::invalid_argument("time fraction is not supported");
        }
        // 至少有一个时间分量（时、分、秒）被解析
        if (!fields.hour && !fields.minute && !fields.second) {
            throw std::invalid_argument("no time components provided");
        }
        Parser::check_hh_mm_ss(fields);

        return Time::from_hh_mm_ss(fields.hour.value_or(std::chrono::hours{0}),
                                   fields.minute.value_or(std::chrono::minutes{0}),
                                   fields.second.value_or(std::chrono::seconds{0}));
    }

    /// @brief 校验后的时/分/秒构造（越界抛 std::invalid_argument）
    static constexpr Time from_hh_mm_ss(int32_t h, int32_t m, int32_t s = 0) {
        if (is_valid(h, m, s)) [[likely]] {
            return {h, m, s};
        } else [[unlikely]] {
            throw std::invalid_argument("invalid time");
        }
    }

    /// @brief 校验后的 chrono 时/分/秒构造（越界抛 std::invalid_argument）
    static constexpr Time from_hh_mm_ss(std::chrono::hours h,
                                        std::chrono::minutes m,
                                        std::chrono::seconds s = std::chrono::seconds{0}) {
        return from_hh_mm_ss(static_cast<int32_t>(h.count()), static_cast<int32_t>(m.count()),
                             static_cast<int32_t>(s.count()));
    }

    /// @brief 校验后的 hh_mm_ss 构造（亚秒精度的时长编译期拒绝；越界抛 std::invalid_argument）
    template <class Rep, class Period>
        requires(std::ratio_less_equal_v<std::ratio<1>, Period>)
    static constexpr Time from_hh_mm_ss(
        const std::chrono::hh_mm_ss<std::chrono::duration<Rep, Period>>& hms) {
        const int32_t secs_since_midnight = static_cast<int32_t>(
            std::chrono::duration_cast<std::chrono::seconds>(hms.to_duration()).count());
        if (!is_valid(secs_since_midnight)) [[unlikely]] {
            throw std::invalid_argument("invalid time");
        }
        return Time{secs_since_midnight};
    }

    /// @brief 唯一带校验的秒值填充入口（越界抛 std::invalid_argument）
    static constexpr Time from_seconds_since_midnight(int32_t secs) {
        if (is_valid(secs)) [[likely]] {
            return Time{secs};
        } else [[unlikely]] {
            throw std::invalid_argument("invalid time");
        }
    }

    friend constexpr bool operator==(const Time&, const Time&) = default;
    friend constexpr auto operator<=>(const Time&, const Time&) = default;

    // 与 DzTime 的混合比较：恰好两个重载即可覆盖全部 7 个比较运算符 × 两个方向（14 种
    // 形态）——反向 `dz < t` 由 `<=>` 的重写规则自动反转，不需要额外声明（ADR 0075 决策 3）。
    // 双向隐式下若没有这两个，`t == dz` 会在内建 `int == int` 与 `Time == Time` 之间二义。
    friend constexpr bool operator==(const Time& lhs, DzTime rhs) noexcept {
        return lhs.secs_ == rhs;
    }

    friend constexpr std::strong_ordering operator<=>(const Time& lhs, DzTime rhs) noexcept {
        return lhs.secs_ <=> rhs;
    }

    template <details::WholeSecondDuration DurationType>
    constexpr Time operator+(const DurationType& duration) const noexcept {
        const std::chrono::seconds total = std::chrono::seconds{secs_} + duration;
        const auto days = std::chrono::floor<std::chrono::days>(total);
        const std::chrono::seconds new_dur = total - days;
        return Time{static_cast<int32_t>(new_dur.count())};
    }

    template <details::WholeSecondDuration DurationType>
    constexpr Time operator-(const DurationType& duration) const noexcept {
        return (*this) + (-duration);
    }

    template <details::WholeSecondDuration DurationType>
    constexpr Time& operator+=(const DurationType& duration) noexcept {
        *this = *this + duration;
        return *this;
    }

    template <details::WholeSecondDuration DurationType>
    constexpr Time& operator-=(const DurationType& duration) noexcept {
        *this = *this - duration;
        return *this;
    }

    /// @brief 两个时刻的差值（显式 duration；默认秒）
    template <details::CoarseTimeDuration DurationType = std::chrono::seconds>
    constexpr DurationType operator-(const Time& rhs) const noexcept {
        return std::chrono::duration_cast<DurationType>(std::chrono::seconds{secs_ - rhs.secs_});
    }

    // 从严护栏（ADR 0075 决策 4、5）：双向隐式下 `t + 5` 会静默退化成内建 `int` 加法、
    // 绕过日内回卷；秒精度类型加毫秒只能靠静默取整。这些路径全部用 concept 约束的 delete
    // 模板封死——一条声明覆盖全部非 duration 类型，比逐个具体重载更彻底（后者要 20+ 条
    // 声明，且 `int64_t` / `uint32_t` 实参仍会漏）。
    //
    // 例外两处：
    // 1) `Time - Time` 是合法差值（返回 duration，见上方 operator-）。`Time` 出现左右任一侧
    //    都可能命中它，故两个方向的 `-` 模板都加 `!is_same_v<T, Time>`；
    // 2) `std::ostream << Time` 是合法输出，故反向 `<<` 放行 ostream 家族。
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator+(const Time&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator+(const T&, const Time&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T> && !std::is_same_v<T, Time>)
    friend Time operator-(const Time&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T> && !std::is_same_v<T, Time>)
    friend Time operator-(const T&, const Time&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator*(const Time&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator*(const T&, const Time&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator/(const Time&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator/(const T&, const Time&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator%(const Time&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator%(const T&, const Time&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator<<(const Time&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T> &&
                 !std::is_base_of_v<std::ostream, std::remove_cvref_t<T>>)
    friend Time operator<<(const T&, const Time&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator>>(const Time&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator>>(const T&, const Time&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator&(const Time&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator&(const T&, const Time&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator|(const Time&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator|(const T&, const Time&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator^(const Time&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Time operator^(const T&, const Time&) = delete;

    // 一元运算同样会经 `operator DzTime` 静默退化成内建 `int` 运算，且比二元更隐蔽：
    // `Time a = -t;` 先取 `-34200` 再隐式构造回 `Time`，得到一个**越界**的 `Time`（违反
    // 本类型的 0..86399 不变量，把 ADR 0075 决策 8「只有 shm 承载坏位模式」的前提破掉）。
    // 只封接受 Time 自身的那一版，`-std::chrono::seconds{5}` 等真实 duration 取负不受影响。
    // `!t` 有意保留：真值化是双向隐式的固有残留风险（ADR 0075 Consequences 第 2 条）。
    // 这是本仓对该残留风险的唯一详述处，`Date` 与两个测试文件只引用不重述。
    friend Time operator-(const Time&) = delete;
    friend Time operator+(const Time&) = delete;
    friend Time operator~(const Time&) = delete;

    friend std::ostream& operator<<(std::ostream& os, const Time& t) { return os << t.to_string(); }

private:
    static constexpr bool is_valid(int32_t h, int32_t m, int32_t s) noexcept {
        return static_cast<uint32_t>(h) < HOURS_PER_DAY &&
               static_cast<uint32_t>(m) < MINS_PER_HOUR && static_cast<uint32_t>(s) < SECS_PER_MIN;
    }

    static constexpr bool is_valid(int32_t secs_since_midnight) noexcept {
        return secs_since_midnight >= 0 && secs_since_midnight < SECS_PER_DAY;
    }

    static constexpr char DEFAULT_FORMAT[] = "%H:%M:%S";

    /// 不输出小数位：格式化器里 fraction<=0 表示「%S/%T 只给整数秒」。
    static constexpr int32_t NO_FRACTION = 0;

    static constexpr int32_t HOURS_PER_DAY = 24;
    static constexpr int32_t SECS_PER_MIN = std::chrono::minutes::period::num;
    static constexpr int32_t SECS_PER_HOUR = std::chrono::hours::period::num;
    static constexpr int32_t SECS_PER_DAY = std::chrono::days::period::num;

    static constexpr int32_t MINS_PER_HOUR =
        std::ratio_divide<std::chrono::hours::period, std::chrono::minutes::period>::num;

    int32_t secs_ = 0;  ///< 距离午夜以来的秒数（语义同 DzTime）
};

// 「无运行时开销」的机器证明（ADR 0075 决策 9）：将来谁给 Time 加成员或虚函数，
// 这里立刻编译失败，而不是在 shm 热路径上悄悄退化。
static_assert(sizeof(Time) == sizeof(DzTime), "time must have the same size as dztime");
static_assert(alignof(Time) == alignof(DzTime), "time must have the same alignment as dztime");
static_assert(std::is_trivially_copyable_v<Time>, "time must be trivially copyable");
static_assert(std::is_standard_layout_v<Time>, "time must be standard layout");
static_assert(std::is_convertible_v<DzTime, Time>, "dztime must convert to time implicitly");
static_assert(std::is_convertible_v<Time, DzTime>, "time must convert to dztime implicitly");

}  // namespace dztrader

#endif  // DZTRADER_DATE_TIME_TIME_H_
