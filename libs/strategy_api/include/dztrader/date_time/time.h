#ifndef DZTRADER_DATE_TIME_TIME_H_
#define DZTRADER_DATE_TIME_TIME_H_

#include <chrono>
#include <cstdint>

#include "./dt_common.h"
#include "./dt_formatter.h"
#include "./dt_parser.h"

namespace dztrader {

/**
 * @brief 日内时间：距午夜秒数（墙钟秒，0..86399）
 *
 * 精度口径是**秒**，与 shm 侧的 `DzTime` 同语义；亚秒能力属于通用日期时间库
 * `DateTime`，不在本基本类型上（issue #655）。与 `DzTime` 的双向隐式互转属于后续票
 * （#658），本类型当前不提供。
 *
 * 裸 `int32_t` 构造**不校验且 noexcept**：shm 边界必须能承载任意位模式（如
 * `parse_ctp_time` 的哨兵 `-1`），校验职责归唯一命名工厂
 * `from_seconds_since_midnight()`。
 */
class Time {
    using Parser = details::DateTimeParser;

public:
    constexpr Time() = default;

    /// @brief 裸秒值构造：不校验、noexcept（承载 shm 哨兵；校验入口见
    /// from_seconds_since_midnight）
    constexpr explicit Time(int32_t secs_since_midnight) noexcept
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
}  // namespace dztrader

#endif  // DZTRADER_DATE_TIME_TIME_H_
