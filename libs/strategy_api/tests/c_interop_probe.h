/**
 * @file c_interop_probe.h
 * @brief `Date`/`Time` 值类型的编译期探针设施（显式转换拒绝项 + 4 字节位模式布局对比）
 *
 * 只服务 `time_test.cpp` 与 `date_test.cpp`（issue #658；ADR 0075 决策 2–5、9；ADR 0101
 * 决策 9、10）。
 *
 * 为什么单独成头：两处都要用同一批 detection idiom（「该表达式是否良构」）证明**应当编译
 * 失败**的拒绝项，放一份在这里两边引用同一组断言源，避免两份算子清单静默分叉。
 *
 * ADR 0101 决策 10 去掉了 `Date`/`Time` 与 `int32_t` 之间的隐式转换，这里的探测项覆盖：
 *   - `int32_t` ↔ `Date`/`Time` 两个方向都不可隐式转换、无 `operator int32_t`；
 *   - `Date` 与 `Time` 互不可转换、互不可比较（ADR 0075 决策 3）；
 *   - 一元 `-`/`+`/`~` 被删模板拒绝；无隐式 int 后 `!t` 也编译失败；
 *   - 裸整数算术与 `Time` 亚秒 duration 的拒绝项（ADR 0075 决策 4、5）。
 *
 * 本头不含 gtest 断言、不含业务语义：只提供「能否编译」的探测模板，以及两个**布局事实**
 * 模型（`MimicTickC/Cpp` 与 `MimicBarDateC/Cpp`）：C 版用 `std::int32_t` 表示线上裸字
 * （`Date`/`Time` 与 `int32_t` 逐位兼容的对照），C++ 版用 `Date`/`Time`；用例断言两者
 * `sizeof`/`alignof` 一致、可整块 `memcpy`/`memcmp` 为 0，且 C++ 版与真实
 * `dztrader::Tick`/`bar::Bar` 逐字段对齐（ADR 0101 决策 9）。
 */
#ifndef DZTRADER_STRATEGY_API_TESTS_C_INTEROP_PROBE_H_
#define DZTRADER_STRATEGY_API_TESTS_C_INTEROP_PROBE_H_

#include <dztrader/bar/types.h>
#include <dztrader/types.h>
#include <dztrader/date_time/date.h>
#include <dztrader/date_time/time.h>

#include <cstdint>
#include <type_traits>
#include <utility>

namespace dztrader::strategy_api::test {

// ============================================================
// 二元表达式良构性探测（detection idiom）
//
// 用法：`static_assert(!CanAdd<Time, int>::value)` —— 表达式不良构即 false，
// 于是「删除的运算符 / 不满足 concept 的时长」这类编译期拒绝项变成可回归断言，
// 而不是靠「不写测试」维持（ADR 0075 Consequences「测试与文档」）。
// ============================================================

template <typename L, typename R, typename = void>
struct CanAdd : std::false_type {};
template <typename L, typename R>
struct CanAdd<L, R, std::void_t<decltype(std::declval<L>() + std::declval<R>())>> : std::true_type {
};

template <typename L, typename R, typename = void>
struct CanSub : std::false_type {};
template <typename L, typename R>
struct CanSub<L, R, std::void_t<decltype(std::declval<L>() - std::declval<R>())>> : std::true_type {
};

template <typename L, typename R, typename = void>
struct CanMul : std::false_type {};
template <typename L, typename R>
struct CanMul<L, R, std::void_t<decltype(std::declval<L>() * std::declval<R>())>> : std::true_type {
};

template <typename L, typename R, typename = void>
struct CanDiv : std::false_type {};
template <typename L, typename R>
struct CanDiv<L, R, std::void_t<decltype(std::declval<L>() / std::declval<R>())>> : std::true_type {
};

template <typename L, typename R, typename = void>
struct CanMod : std::false_type {};
template <typename L, typename R>
struct CanMod<L, R, std::void_t<decltype(std::declval<L>() % std::declval<R>())>> : std::true_type {
};

template <typename L, typename R, typename = void>
struct CanShl : std::false_type {};
template <typename L, typename R>
struct CanShl<L, R, std::void_t<decltype(std::declval<L>() << std::declval<R>())>>
    : std::true_type {};

template <typename L, typename R, typename = void>
struct CanShr : std::false_type {};
template <typename L, typename R>
struct CanShr<L, R, std::void_t<decltype(std::declval<L>() >> std::declval<R>())>>
    : std::true_type {};

template <typename L, typename R, typename = void>
struct CanBand : std::false_type {};
template <typename L, typename R>
struct CanBand<L, R, std::void_t<decltype(std::declval<L>() & std::declval<R>())>>
    : std::true_type {};

template <typename L, typename R, typename = void>
struct CanBor : std::false_type {};
template <typename L, typename R>
struct CanBor<L, R, std::void_t<decltype(std::declval<L>() | std::declval<R>())>> : std::true_type {
};

template <typename L, typename R, typename = void>
struct CanXor : std::false_type {};
template <typename L, typename R>
struct CanXor<L, R, std::void_t<decltype(std::declval<L>() ^ std::declval<R>())>> : std::true_type {
};

template <typename L, typename R, typename = void>
struct CanEq : std::false_type {};
template <typename L, typename R>
struct CanEq<L, R, std::void_t<decltype(std::declval<L>() == std::declval<R>())>> : std::true_type {
};

template <typename L, typename R, typename = void>
struct CanLt : std::false_type {};
template <typename L, typename R>
struct CanLt<L, R, std::void_t<decltype(std::declval<L>() < std::declval<R>())>> : std::true_type {
};

template <typename L, typename R, typename = void>
struct CanSpaceship : std::false_type {};
template <typename L, typename R>
struct CanSpaceship<L, R, std::void_t<decltype(std::declval<L>() <=> std::declval<R>())>>
    : std::true_type {};

// ============================================================
// 一元运算良构性探测
//
// ADR 0101 决策 10 去掉隐式整数转换后，`!t` / `-t` 都自然编译失败（无 operator bool 与
// 隐式构造）；`-`/`+`/`~` 另有删模板护栏（ADR 0075 决策 4）。这一组把「取负/取正/按位
// 取反/逻辑非全部被拒」钉成可回归断言：将来谁把 `operator int32_t` 或 `operator bool`
// 加回去，`!t`/`-t` 会重新良构，这里立刻红。
// ============================================================

template <typename T, typename = void>
struct CanUnaryMinus : std::false_type {};
template <typename T>
struct CanUnaryMinus<T, std::void_t<decltype(-std::declval<T>())>> : std::true_type {};

template <typename T, typename = void>
struct CanUnaryPlus : std::false_type {};
template <typename T>
struct CanUnaryPlus<T, std::void_t<decltype(+std::declval<T>())>> : std::true_type {};

template <typename T, typename = void>
struct CanComplement : std::false_type {};
template <typename T>
struct CanComplement<T, std::void_t<decltype(~std::declval<T>())>> : std::true_type {};

template <typename T, typename = void>
struct CanLogicalNot : std::false_type {};
template <typename T>
struct CanLogicalNot<T, std::void_t<decltype(!std::declval<T>())>> : std::true_type {};

/// @brief `static_cast<std::int32_t>(x)` 是否良构：证明不存在 `operator int32_t`
///
/// ADR 0101 决策 10 去掉了双向隐式转换；若有人把 `operator int32_t()` 加回来，`static_cast`
/// 会重新可用（即使构造加 `explicit` 也挡不住显式转换），所以这一项单独钉。
template <typename T, typename = void>
struct CanStaticCastToInt32 : std::false_type {};
template <typename T>
struct CanStaticCastToInt32<T, std::void_t<decltype(static_cast<std::int32_t>(std::declval<T>()))>>
    : std::true_type {};

// ============================================================
// 模拟 shm 帧结构体的字段位置（`dztrader::Tick` 形态）
//
// 同一份字段顺序与类型宽度的两版结构：C 版用 `std::int32_t` 表示线上裸字，C++ 版用
// `Date`/`Time`。用例断言两者 `sizeof`/`alignof` 一致、可整块 `memcpy`、`memcmp` 为 0
// ——这是「`Date`/`Time` 进入 shm 结构体字段后仍与旧 `int32_t` 逐位兼容、不改布局」
// 的机器证据（`dztrader::Tick` 与 `dztrader::OrderReport`/`dztrader::TradeReport` 等帧
// 共用同一对字段类型）。
//
// `Bar` 的时间字段是 `begin_sec`/`last_tick_sec`，语义是**交易日内秒**（18:00 锚点，
// ADR 0031 决策 2），与本类型族的**墙钟秒**是两个坐标；ADR 0075 明确不改那条线，用 `Time`
// 去 mimic `Bar` 会给出误导性证据。`Bar` 的日期字段是 `dztrader::Date date`，所以 AC 的
// `Bar` 证据由 `MimicBarDateC/Cpp` 专门覆盖（C 版 `std::int32_t` 对照线上裸字），时间部分
// 由下面的 `dztrader::Tick` 形态覆盖——两者合起来才是「帧与 K 线字段都能原位承载类型化
// 日期/时间」的完整证据。
// ============================================================

struct MimicTickC {
    std::int32_t date = 0;    ///< 交易日（距纪元天数；线上裸字）
    std::int32_t time = -1;   ///< 墙钟秒（距午夜秒数；-1 = shm 侧未知哨兵）
    double last_price = 0.0;  ///< 最新价（对齐到 8 字节，与 `dztrader::Tick` 同形）
};

struct MimicTickCpp {
    Date date;
    Time time;
    double last_price = 0.0;
};

/// @brief `bar::Bar` 的字段清单照抄一份，`date` 用 `Date`（`Bar` 里唯一属本类型族的字段）。
///
/// 其余字段原样保留（含 `begin_sec`/`last_tick_sec` 这类交易日内秒，ADR 0031 决策 2 的
/// 独立坐标，语义与布局都不动）：这样 `sizeof`/`alignof`/`offsetof` 与真实 `bar::Bar` 的
/// 对比才有意义——它证明的是「`Bar::date` 是 `Date` 且不改变字段偏移与总大小」，而不是
/// 一个自造的近似结构。C 版把 `date` 换成 `std::int32_t`，对照线上裸字仍是 4 字节。
struct MimicBarDateC {
    std::int32_t date = 0;
    std::int32_t begin_sec = 0;
    std::int32_t last_tick_sec = 0;
    std::int32_t period_sec = 0;
    double open = 0.0;
    double high = 0.0;
    double low = 0.0;
    double close = 0.0;
    std::int64_t volume = 0;
    double turnover = 0.0;
    std::int64_t open_interest = 0;
    std::int64_t cum_volume = 0;
    double cum_turnover = 0.0;
    bool is_final = false;
};

struct MimicBarDateCpp {
    Date date;
    std::int32_t begin_sec = 0;
    std::int32_t last_tick_sec = 0;
    std::int32_t period_sec = 0;
    double open = 0.0;
    double high = 0.0;
    double low = 0.0;
    double close = 0.0;
    std::int64_t volume = 0;
    double turnover = 0.0;
    dztrader::LargeVolume open_interest = 0;
    std::int64_t cum_volume = 0;
    double cum_turnover = 0.0;
    bool is_final = false;
};

}  // namespace dztrader::strategy_api::test

#endif  // DZTRADER_STRATEGY_API_TESTS_C_INTEROP_PROBE_H_
