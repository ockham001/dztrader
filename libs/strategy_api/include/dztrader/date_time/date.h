#ifndef DZTRADER_DATE_TIME_DATE_H_
#define DZTRADER_DATE_TIME_DATE_H_

#include <chrono>
#include <compare>
#include <cstdint>
#include <format>
#include <ostream>
#include <stdexcept>
#include <type_traits>

#include <dztrader/data_type.h>

#include "./dt_common.h"
#include "./dt_formatter.h"
#include "./dt_parser.h"

namespace dztrader {

/**
 * @brief 日期：距纪元（1970-01-01）天数（与 `DzDate` 逐位一致）
 *
 * 与 shm 侧的纯 C 类型 `DzDate`（`int32_t`，距纪元天数）**逐位一致**且双向隐式互转，
 * 零运行时开销（ADR 0075 决策 2、9）。存储与 `days`/`months`/`years` 算术（含月末钳位）
 * 保持原样不变。
 *
 * `Date` 与 `Time` 互相不可转换、不可比较——两个不同语义的类型不得串味（ADR 0075
 * 决策 3）。这条**依赖本类声明自己的 `Date<=>Date`**：若少了它，`Time == Date` 会借道
 * 两者各自的 `operator DzDate` / `operator DzTime` 落到内建 `int == int` 上而编译通过。
 *
 * @warning 已知残留风险（ADR 0075 Consequences）：`Date` 可被隐式送到任何需要 `int32_t`
 *          的接口；类型安全只在「`Time` vs `Date` 直接互转/比较」时生效。
 */
class Date {
    using Parser = details::DateTimeParser;  ///< 解析器类型别名

public:
    constexpr Date() = default;

    /// @brief shm -> C++ 隐式构造：不校验、noexcept（承载 shm 哨兵；校验入口见 from_* 工厂）
    ///
    /// 形参类型就是 `DzDate`，语义无歧义（ADR 0075 决策 2）。
    constexpr Date(DzDate days_since_epoch) noexcept
        : duration_(days_since_epoch) {}

    /// @brief C++ -> shm 隐式转换（零开销，ADR 0075 决策 2）
    constexpr operator DzDate() const noexcept { return duration_; }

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

    friend constexpr bool operator==(const Date&, const Date&) = default;
    friend constexpr auto operator<=>(const Date&, const Date&) = default;

    // 与 DzDate 的混合比较：恰好两个重载即可覆盖全部 7 个比较运算符 × 两个方向（14 种
    // 形态）——反向 `dz < d` 由 `<=>` 的重写规则自动反转，不需要额外声明（ADR 0075 决策 3）。
    // 上面两个 Date 对 Date 的比较运算符必须保留：否则 `Time == Date` 会经两者的
    // `operator Dz*` 落到内建 `int == int` 上而编译通过、语义串味。
    friend constexpr bool operator==(const Date& lhs, DzDate rhs) noexcept {
        return lhs.duration_ == rhs;
    }

    friend constexpr std::strong_ordering operator<=>(const Date& lhs, DzDate rhs) noexcept {
        return lhs.duration_ <=> rhs;
    }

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

    // 从严护栏（ADR 0075 决策 4）：双向隐式下 `d + 5` / `d + dz` 会静默退化成内建 `int`
    // 加法。保留 `Date ± days/months/years` 与 `Date - Date`（返回 duration），其余算术
    // 全部编译期拒绝——一条 concept 约束的模板覆盖全部非 duration 类型。
    //
    // 覆盖面与 `Time` 同样宽（`+ - * / % << >> & | ^`）：ADR 决策 4 用「`Date` 同构」一句
    // 带过，逐位运算对日期同样没有意义、同样会静默退化。只封 `± DzDate` 会留下一半
    // 漏洞（`d * 2`、`d & 7` 照样编译），故按「同构 = 同一组算子」落地。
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

    // 一元运算同样会经 `operator DzDate` 静默退化成内建 `int` 运算（`Date d = -x;`）。
    // 只封接受 Date 自身的那一版，`-std::chrono::days{3}` 等真实 duration 取负不受影响。
    // `!d` 有意保留（真值化是固有残留风险，ADR 0075 Consequences 第 2 条，权威说明在
    // time.h 同名护栏处）。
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

// 「无运行时开销」的机器证明（ADR 0075 决策 9）：将来谁给 Date 加成员或虚函数，
// 这里立刻编译失败，而不是在 shm 热路径上悄悄退化。
static_assert(sizeof(Date) == sizeof(DzDate), "date must have the same size as dzdate");
static_assert(alignof(Date) == alignof(DzDate), "date must have the same alignment as dzdate");
static_assert(std::is_trivially_copyable_v<Date>, "date must be trivially copyable");
static_assert(std::is_standard_layout_v<Date>, "date must be standard layout");
static_assert(std::is_convertible_v<DzDate, Date>, "dzdate must convert to date implicitly");
static_assert(std::is_convertible_v<Date, DzDate>, "date must convert to dzdate implicitly");

}  // namespace dztrader

#endif  // DZTRADER_DATE_TIME_DATE_H_