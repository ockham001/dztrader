#ifndef DZTRADER_DATE_TIME_DATE_H_
#define DZTRADER_DATE_TIME_DATE_H_

#include <chrono>
#include <compare>
#include <cstdint>
#include <format>
#include <ostream>
#include <stdexcept>
#include <type_traits>

#include "./dt_common.h"
#include "./dt_formatter.h"
#include "./dt_parser.h"

namespace dztrader {

/**
 * @brief 日期：距纪元（1970-01-01）天数（4 字节、4 对齐，trivially copyable）
 *
 * shm/公开结构体字段直接使用本类型（ADR 0101 决策 9）；与旧 `int32_t` 布局逐位兼容，
 * 零运行时开销（ADR 0075 决策 2、9）。存储与 `days`/`months`/`years` 算术（含月末钳位）
 * 保持原样不变。
 *
 * 与 `int32_t` 之间**没有隐式转换**（ADR 0101 决策 10）：写 shm 字段直接赋值，读
 * 裸 `int32_t` / 传 C ABI 用 `days_since_epoch()` 显式取值；构造用 `Date{n}`（explicit，
 * 不校验）或校验工厂 `from_*`。`Date` 与 `Time` 互相不可转换、不可比较（类型安全，
 * ADR 0075 决策 3）。
 *
 * @warning 边界（写入文档，ADR 0101 Consequences）：`Date::INVALID = 0` 使
 *          1970-01-01 视为「未提供」——`from_year_month_day(1970, 1, 1)` /
 *          `from_string("19700101")` 得到 `is_valid() == false` 的值；`is_valid()` 为
 *          `days > 0`，1970 年以前日期在本仓无效。
 */
class Date {
    using Parser = details::DateTimeParser;  ///< 解析器类型别名

public:
    /// @brief 默认构造 = `Date::INVALID`（值 0；零初始化 POD 即「未提供」）
    constexpr Date() = default;

    /// @brief 无效日期：值 0（= 1970-01-01，全球无开市；与 POD 零初始化语义重合）
    ///
    /// 类内只声明、类外定义 `inline constexpr Date Date::INVALID{0};`（自类型在类内不完整，
    /// 不能类内初始化）；可在常量表达式使用、零运行时开销（ADR 0101 决策 10）。
    static const Date INVALID;

    /// @brief 由距纪元天数显式构造：不校验、noexcept（承载 shm 哨兵；校验入口见 from_* 工厂）
    /// @param days_since_epoch 距纪元（1970-01-01）天数
    explicit constexpr Date(int32_t days_since_epoch) noexcept
        : duration_(days_since_epoch) {}

    constexpr Date(const std::chrono::year_month_day& ymd) noexcept  // NOLINT
        : Date(static_cast<int32_t>(std::chrono::sys_days{ymd}.time_since_epoch().count())) {}

    constexpr Date(const std::chrono::year_month_weekday& ymwd)  // NOLINT
        noexcept
        : Date(static_cast<int32_t>(std::chrono::sys_days{ymwd}.time_since_epoch().count())) {}

    constexpr Date(const std::chrono::year_month_day_last& ymdl)  // NOLINT
        noexcept
        : Date(static_cast<int32_t>(std::chrono::sys_days{ymdl}.time_since_epoch().count())) {}

    constexpr Date(const std::chrono::year_month_weekday_last& ymwdl)  // NOLINT
        noexcept
        : Date(static_cast<int32_t>(std::chrono::sys_days{ymwdl}.time_since_epoch().count())) {}

    constexpr Date(std::chrono::year y, std::chrono::month m, std::chrono::day d) noexcept
        : Date(std::chrono::year_month_day{y, m, d}) {}

    constexpr Date(int32_t y, int32_t m, int32_t d) noexcept
        : Date(std::chrono::year(y), std::chrono::month(m), std::chrono::day(d)) {}

    //

    [[nodiscard]] constexpr int32_t year() const noexcept {
        return static_cast<int32_t>(year_month_day().year());
    }

    [[nodiscard]] constexpr int32_t month() const noexcept {
        return static_cast<int32_t>(static_cast<uint32_t>(year_month_day().month()));
    }

    [[nodiscard]] constexpr Weekday weekday() const noexcept {
        return static_cast<Weekday>(
            static_cast<uint32_t>(year_month_weekday().weekday().iso_encoding()));
    }

    [[nodiscard]] constexpr int32_t day() const noexcept {
        return static_cast<int32_t>(static_cast<uint32_t>(year_month_day().day()));
    }

    [[nodiscard]] constexpr std::chrono::year_month_day year_month_day() const noexcept {
        return std::chrono::year_month_day{std::chrono::sys_days{std::chrono::days{duration_}}};
    }

    [[nodiscard]] constexpr std::chrono::year_month_weekday year_month_weekday() const noexcept {
        return std::chrono::year_month_weekday{std::chrono::sys_days{std::chrono::days{duration_}}};
    }

    [[nodiscard]] constexpr int32_t days_since_epoch() const noexcept { return duration_; }

    /// @brief 有效判据：`days > 0`（`Date::INVALID`=0 与 1970 年前日期无效）
    [[nodiscard]] constexpr bool is_valid() const noexcept { return duration_ > 0; }

    template <details::ChronoDuration DurationType = std::chrono::days>
    [[nodiscard]] constexpr DurationType time_since_epoch() const noexcept {
        return std::chrono::duration_cast<DurationType>(std::chrono::days{duration_});
    }

    //

    [[nodiscard]] constexpr Date add_days(int32_t days) const noexcept {
        return Date{duration_ + days};
    }

    [[nodiscard]] constexpr Date add_months(int32_t months) const noexcept {
        return *this + std::chrono::months{months};
    }

    [[nodiscard]] constexpr Date add_years(int32_t years) const noexcept {
        return *this + std::chrono::years{years};
    }

    [[nodiscard]] constexpr int32_t days_to(const Date& d) const noexcept {
        return d.duration_ - duration_;
    }

    template <typename StringType = std::string>
    StringType to_string(std::string_view fmt = DEFAULT_FORMAT) const {
        const auto ymd = year_month_day();
        const auto ymwd = year_month_weekday();
        return details::DateTimeFormatter<StringType, std::chrono::nanoseconds>{
            .year = static_cast<int32_t>(ymd.year()),
            .month = static_cast<int32_t>(static_cast<uint32_t>(ymd.month())),
            .weekday = static_cast<int32_t>(ymwd.weekday().iso_encoding()),
            .day = static_cast<int32_t>(static_cast<uint32_t>(ymd.day())),
        }
            .format(fmt, DEFAULT_FRACTION);
    }

    //

    static Date from_string(std::string_view str, std::string_view fmt = DEFAULT_FORMAT) {
        auto fields = Parser::parse(str, fmt);
        if (!fields.year || !fields.month || !fields.day) {
            throw std::invalid_argument(std::format(
                "missing date components | year={} month={} day={}", fields.year.has_value(),
                fields.month.has_value(), fields.day.has_value()));
        }
        return Date::from_year_month_day(*fields.year, *fields.month, *fields.day);
    }

    static constexpr Date from_year_month_day(const std::chrono::year_month_day& ymd) {
        if (ymd.ok()) [[likely]] {
            return Date{ymd};
        } else [[unlikely]] {
            throw std::invalid_argument("invalid year_month_day");
        }
    }

    static constexpr Date from_year_month_day(std::chrono::year y,
                                              std::chrono::month m,
                                              std::chrono::day d) {
        if (!y.ok() || !m.ok() || !d.ok()) [[unlikely]] {
            throw std::invalid_argument("invalid year or month or day");
        }
        return from_year_month_day(std::chrono::year_month_day{y, m, d});
    }

    static constexpr Date from_year_month_day(int32_t y, int32_t m, int32_t d) {
        return from_year_month_day(std::chrono::year(y), std::chrono::month(m),
                                   std::chrono::day(d));
    }

    static constexpr Date from_year_month_weekday(const std::chrono::year_month_weekday& ymwd) {
        if (ymwd.ok()) [[likely]] {
            return Date{ymwd};
        } else [[unlikely]] {
            throw std::invalid_argument("invalid year_month_weekday");
        }
    }

    static constexpr Date from_weekday_indexed(std::chrono::year y,
                                               std::chrono::month m,
                                               std::chrono::weekday_indexed wd) {
        if (!y.ok() || !m.ok() || !wd.ok()) [[unlikely]] {
            throw std::invalid_argument("invalid year or month or weekday_indexed");
        }
        return from_year_month_weekday(std::chrono::year_month_weekday{y, m, wd});
    }

    static constexpr Date from_weekday_indexed(int32_t y, int32_t m, int32_t wd, int32_t index) {
        return from_weekday_indexed(
            std::chrono::year(y), std::chrono::month(m),
            std::chrono::weekday_indexed{std::chrono::weekday(wd), static_cast<uint32_t>(index)});
    }

    static constexpr Date from_year_month_day_last(const std::chrono::year_month_day_last& ymdl) {
        if (ymdl.ok()) [[likely]] {
            return Date{ymdl};
        } else [[unlikely]] {
            throw std::invalid_argument("invalid date");
        }
    }

    static constexpr Date from_year_month_day_last(const std::chrono::year& y,
                                                   const std::chrono::month_day_last& mdl) {
        if (!y.ok() || !mdl.ok()) [[unlikely]] {
            throw std::invalid_argument("invalid date");
        }
        return from_year_month_day_last(std::chrono::year_month_day_last{y, mdl});
    }

    static constexpr Date from_year_month_day_last(const std::chrono::year& y,
                                                   const std::chrono::month& m) {
        if (!y.ok() || !m.ok()) [[unlikely]] {
            throw std::invalid_argument("invalid date");
        }
        return from_year_month_day_last(
            std::chrono::year_month_day_last{y, std::chrono::month_day_last{m}});
    }

    static constexpr Date from_year_month_day_last(int32_t y, int32_t m) {
        return from_year_month_day_last(std::chrono::year(y), std::chrono::month(m));
    }

    static constexpr Date from_year_month_weekday_last(
        const std::chrono::year_month_weekday_last& ymdwl) {
        if (ymdwl.ok()) [[likely]] {
            return Date{ymdwl};
        } else [[unlikely]] {
            throw std::invalid_argument("invalid date");
        }
    }

    static constexpr Date from_year_month_weekday_last(const std::chrono::year& y,
                                                       const std::chrono::month& m,
                                                       const std::chrono::weekday_last& wdl) {
        if (!y.ok() || !m.ok() || !wdl.ok()) [[unlikely]] {
            throw std::invalid_argument("invalid date");
        }
        return from_year_month_weekday_last(std::chrono::year_month_weekday_last{y, m, wdl});
    }

    static constexpr Date from_year_month_weekday_last(const std::chrono::year& y,
                                                       const std::chrono::month& m,
                                                       const std::chrono::weekday& wd) {
        if (!y.ok() || !m.ok() || !wd.ok()) [[unlikely]] {
            throw std::invalid_argument("invalid date");
        }
        return from_year_month_weekday_last(
            std::chrono::year_month_weekday_last{y, m, std::chrono::weekday_last{wd}});
    }

    static constexpr Date from_year_month_weekday_last(int32_t y, int32_t m, int32_t wd) {
        return from_year_month_weekday_last(std::chrono::year(y), std::chrono::month(m),
                                            std::chrono::weekday(wd));
    }

    //

    // 比较只允许同类型（无隐式 int 转换；与 Time 互不可比较，ADR 0101 决策 10）
    friend constexpr bool operator==(const Date&, const Date&) = default;
    friend constexpr auto operator<=>(const Date&, const Date&) = default;

    constexpr Date operator+(std::chrono::days d) const noexcept {
        return Date(static_cast<int32_t>(duration_ + d.count()));
    }

    constexpr Date operator-(std::chrono::days d) const noexcept {
        return Date(static_cast<int32_t>(duration_ - d.count()));
    }

    constexpr Date& operator+=(std::chrono::days d) noexcept {
        *this = *this + d;
        return *this;
    }

    constexpr Date& operator-=(std::chrono::days d) noexcept {
        *this = *this - d;
        return *this;
    }

    constexpr std::chrono::days operator-(const Date& rhs) const noexcept {
        return std::chrono::days{duration_ - rhs.duration_};
    }

    constexpr Date operator+(std::chrono::months m) const noexcept {
        if (m.count() == 0) {
            return *this;
        }
        const auto ymd = year_month_day();
        std::chrono::year_month ym = ymd.year() / ymd.month();
        ym += m;
        auto new_ymd = ym / ymd.day();
        if (new_ymd.ok()) {
            return Date{new_ymd};
        }
        return Date{
            std::chrono::year_month_day_last{ym.year(), std::chrono::month_day_last{ym.month()}}};
    }

    constexpr Date operator-(std::chrono::months m) const noexcept {
        return *this + std::chrono::months{-m.count()};
    }

    constexpr Date& operator+=(std::chrono::months m) noexcept {
        *this = *this + m;
        return *this;
    }

    constexpr Date& operator-=(std::chrono::months m) noexcept {
        *this = *this - m;
        return *this;
    }

    constexpr Date operator+(std::chrono::years y) const noexcept {
        if (y.count() == 0) {
            return *this;
        }
        const auto ymd = year_month_day();
        std::chrono::year_month ym = ymd.year() / ymd.month();
        ym += y;
        auto new_ymd = ym / ymd.day();
        if (new_ymd.ok()) {
            return Date{new_ymd};
        }
        return Date{
            std::chrono::year_month_day_last{ym.year(), std::chrono::month_day_last{ym.month()}}};
    }

    constexpr Date operator-(std::chrono::years y) const noexcept {
        return *this + std::chrono::years{-y.count()};
    }

    constexpr Date& operator+=(std::chrono::years y) noexcept {
        *this = *this + y;
        return *this;
    }

    constexpr Date& operator-=(std::chrono::years y) noexcept {
        *this = *this - y;
        return *this;
    }

    // 从严护栏（ADR 0075 决策 4；ADR 0101 决策 10 去掉隐式转换后仍保留）：保留
    // `Date ± days/months/years` 与 `Date - Date`（返回 duration），其余算术全部编译期拒绝
    // ——一条 concept 约束的模板覆盖全部非 duration 类型（`+ - * / % << >> & | ^`）。
    // `std::ostream << Date` 是合法输出，故反向 `<<` 放行 ostream 家族。
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator+(const Date&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator+(const T&, const Date&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T> && !std::is_same_v<T, Date>)
    friend Date operator-(const Date&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T> && !std::is_same_v<T, Date>)
    friend Date operator-(const T&, const Date&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator*(const Date&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator*(const T&, const Date&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator/(const Date&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator/(const T&, const Date&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator%(const Date&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator%(const T&, const Date&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator<<(const Date&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T> &&
                 !std::is_base_of_v<std::ostream, std::remove_cvref_t<T>>)
    friend Date operator<<(const T&, const Date&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator>>(const Date&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator>>(const T&, const Date&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator&(const Date&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator&(const T&, const Date&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator|(const Date&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator|(const T&, const Date&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator^(const Date&, const T&) = delete;
    template <class T>
        requires(!details::ChronoDuration<T>)
    friend Date operator^(const T&, const Date&) = delete;

    // 一元运算护栏：只封接受 Date 自身的那一版，`-std::chrono::days{3}` 等真实 duration
    // 取负不受影响。去掉隐式 int 转换后 `!d` 也自然编译失败（无 operator bool）。
    friend Date operator-(const Date&) = delete;
    friend Date operator+(const Date&) = delete;
    friend Date operator~(const Date&) = delete;

    friend std::ostream& operator<<(std::ostream& os, const Date& date) {
        os << date.to_string();
        return os;
    }

private:
    // ---------- 静态断言（确保星期枚举与标准库一致）----------
    static_assert(std::chrono::Monday == std::chrono::weekday{Weekday::Monday});
    static_assert(std::chrono::Tuesday == std::chrono::weekday{Weekday::Tuesday});
    static_assert(std::chrono::Wednesday == std::chrono::weekday{Weekday::Wednesday});
    static_assert(std::chrono::Thursday == std::chrono::weekday{Weekday::Thursday});
    static_assert(std::chrono::Friday == std::chrono::weekday{Weekday::Friday});
    static_assert(std::chrono::Saturday == std::chrono::weekday{Weekday::Saturday});
    static_assert(std::chrono::Sunday == std::chrono::weekday{Weekday::Sunday});

    static constexpr char DEFAULT_FORMAT[] = "%Y-%m-%d";
    static constexpr int32_t DEFAULT_FRACTION = -1;

    int32_t duration_ = 0;  ///< 距离纪元（1970-01-01）的天数
};

// 类外定义类型化常量（ADR 0101 决策 10；与类内 static const 声明匹配）
inline constexpr Date Date::INVALID{0};

// 「无运行时开销」的机器证明（ADR 0075 决策 9）：将来谁给 Date 加成员或虚函数，
// 这里立刻编译失败，而不是在 shm 热路径上悄悄退化。
static_assert(sizeof(Date) == 4, "date must be 4 bytes");
static_assert(alignof(Date) == 4, "date must be 4-byte aligned");
static_assert(std::is_trivially_copyable_v<Date>, "date must be trivially copyable");
static_assert(std::is_standard_layout_v<Date>, "date must be standard layout");
// 去掉隐式转换（ADR 0101 决策 10）：双向都不允许隐式互转
static_assert(!std::is_convertible_v<int32_t, Date>, "int32_t must not convert to date implicitly");
static_assert(!std::is_convertible_v<Date, int32_t>, "date must not convert to int32_t implicitly");

}  // namespace dztrader

#endif  // DZTRADER_DATE_TIME_DATE_H_