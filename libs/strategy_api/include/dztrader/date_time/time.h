#ifndef DZTRADER_DATE_TIME_TIME_H_
#define DZTRADER_DATE_TIME_TIME_H_

#include <chrono>
#include <compare>
#include <cstdint>
#include <ostream>
#include <type_traits>

#include "./dt_common.h"
#include "./dt_formatter.h"
#include "./dt_parser.h"

namespace dztrader {

/**
 * @brief 日内时间：距午夜秒数（墙钟秒，0..86399；4 字节、4 对齐，trivially copyable）
 *
 * shm/公开结构体字段直接使用本类型（ADR 0101 决策 9）；与旧 `int32_t` 布局逐位兼容，
 * 零运行时开销（ADR 0075 决策 2、9）。写 shm 字段直接赋值，读裸 `int32_t` / 传 C ABI 用
 * `seconds_since_midnight()` 显式取值。
 *
 * 精度口径：**秒**。亚秒能力属于通用日期时间库 `DateTime`，不在本基本类型上
 * （ADR 0075 决策 1、6）。`Time` 与 `Date` 互相不可转换、不可比较（类型安全，ADR 0075
 * 决策 3）。
 *
 * 与 `int32_t` 之间**没有隐式转换**（ADR 0101 决策 10）：构造用 `Time{n}`（explicit，
 * **不校验且 noexcept**——shm 边界必须能承载任意位模式，如 `Time::INVALID = -1`），
 * 校验职责归唯一命名工厂 `from_seconds_since_midnight()`（ADR 0075 决策 8）。
 *
 * `Time{}` 是 00:00:00（**有效**）；`Time::INVALID`（值 -1）是既有线上哨兵：`parse_ctp_time`
 * 失败、`OrderReport`/`TradeReport.time`（`Time` 字段）等 `Time` 类型站点依赖它
 * （ADR 0101 决策 10）。另有保持 `int32_t` 与 -1 契约的站点（转账/余额响应 JSON 的 `time`、
 * `TransferSerialRecord.time`、REST 行、DB 列），它们不写 `Time` 类型；bar 守卫与
 * `td_order_manager` 实时水位门按同一哨兵判定（`!is_valid()`）。
 */
class Time {
    using Parser = details::DateTimeParser;

public:
    /// @brief 默认构造 = 00:00:00（值 0，**有效**时刻）
    constexpr Time() = default;

    /// @brief 无效时间：值 -1（既有线上哨兵）
    ///
    /// 类内只声明、类外定义 `inline constexpr Time Time::INVALID{-1};`（自类型在类内不完整，
    /// 不能类内初始化）；可在常量表达式使用、零运行时开销（ADR 0101 决策 10）。
    static const Time INVALID;

    /// @brief 由距午夜秒数显式构造：**不校验**、noexcept（承载 shm 哨兵；校验入口见
    /// from_seconds_since_midnight）
    /// @param secs_since_midnight 距午夜秒数（可为任意位模式，含 -1）
    explicit constexpr Time(int32_t secs_since_midnight) noexcept
        : secs_(secs_since_midnight) {}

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

    /// @brief 有效判据：0..86399（`Time::INVALID` = -1 与越界值无效）
    [[nodiscard]] constexpr bool is_valid() const noexcept {
        return secs_ >= 0 && secs_ < SECS_PER_DAY;
    }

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
        if (!is_valid_secs(secs_since_midnight)) [[unlikely]] {
            throw std::invalid_argument("invalid time");
        }
        return Time{secs_since_midnight};
    }

    /// @brief 唯一带校验的秒值填充入口（越界抛 std::invalid_argument）
    static constexpr Time from_seconds_since_midnight(int32_t secs) {
        if (is_valid_secs(secs)) [[likely]] {
            return Time{secs};
        } else [[unlikely]] {
            throw std::invalid_argument("invalid time");
        }
    }

    // 比较只允许同类型（无隐式 int 转换；与 Date 互不可比较，ADR 0101 决策 10）
    friend constexpr bool operator==(const Time&, const Time&) = default;
    friend constexpr auto operator<=>(const Time&, const Time&) = default;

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

    // 从严护栏（ADR 0075 决策 4、5；ADR 0101 决策 10 去掉隐式转换后仍保留）：`t + 5`、
    // `t + 毫秒` 这类路径全部用 concept 约束的 delete 模板封死——一条声明覆盖全部非 duration
    // 类型，比逐个具体重载更彻底。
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

    // 一元运算护栏：只封接受 Time 自身的那一版，`-std::chrono::seconds{5}` 等真实 duration
    // 取负不受影响。去掉隐式 int 转换后 `!t` / `Time a = -t;` 均已自然编译失败（无
    // operator bool 与隐式构造）。
    friend Time operator-(const Time&) = delete;
    friend Time operator+(const Time&) = delete;
    friend Time operator~(const Time&) = delete;

    friend std::ostream& operator<<(std::ostream& os, const Time& t) { return os << t.to_string(); }

private:
    static constexpr bool is_valid(int32_t h, int32_t m, int32_t s) noexcept {
        return static_cast<uint32_t>(h) < HOURS_PER_DAY &&
               static_cast<uint32_t>(m) < MINS_PER_HOUR && static_cast<uint32_t>(s) < SECS_PER_MIN;
    }

    static constexpr bool is_valid_secs(int32_t secs_since_midnight) noexcept {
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

    int32_t secs_ = 0;  ///< 距离午夜以来的秒数（0..86399；INVALID 为 -1）
};

// 类外定义类型化常量（ADR 0101 决策 10；与类内 static const 声明匹配）
inline constexpr Time Time::INVALID{-1};

// 「无运行时开销」的机器证明（ADR 0075 决策 9）：将来谁给 Time 加成员或虚函数，
// 这里立刻编译失败，而不是在 shm 热路径上悄悄退化。
static_assert(sizeof(Time) == 4, "time must be 4 bytes");
static_assert(alignof(Time) == 4, "time must be 4-byte aligned");
static_assert(std::is_trivially_copyable_v<Time>, "time must be trivially copyable");
static_assert(std::is_standard_layout_v<Time>, "time must be standard layout");
// 去掉隐式转换（ADR 0101 决策 10）：双向都不允许隐式互转
static_assert(!std::is_convertible_v<int32_t, Time>, "int32_t must not convert to time implicitly");
static_assert(!std::is_convertible_v<Time, int32_t>, "time must not convert to int32_t implicitly");

}  // namespace dztrader

#endif  // DZTRADER_DATE_TIME_TIME_H_
