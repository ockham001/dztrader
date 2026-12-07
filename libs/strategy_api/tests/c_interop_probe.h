/**
 * @file c_interop_probe.h
 * @brief C/C++ 基本类型互转（`Time`/`Date` ↔ `DzTime`/`DzDate`）的编译期探针设施
 *
 * 只服务 `time_test.cpp` 与 `date_test.cpp`（issue #658；ADR 0075 决策 2–5、9）。
 *
 * 为什么单独成头：两处都要用同一批 detection idiom（「该表达式是否良构」）证明
 * **应当编译失败**的拒绝项与「应当可用」的互转/比较项。抄两份的话，任一份的算子清单
 * 增删都会与另一份静默分叉——`time_test` 封 `* / % << >> & | ^` 而 `date_test` 只封
 * `+ - *` 时，读者无法判断是覆盖有意收窄还是漏写。放一份在这里，两边引用同一组断言源。
 *
 * 本头不含 gtest 断言、不含任何被测语义（常量与结构布局由各用例自己给）：只提供
 * 「能否编译」的探测模板与占位结构。
 */
#ifndef DZTRADER_STRATEGY_API_TESTS_C_INTEROP_PROBE_H_
#define DZTRADER_STRATEGY_API_TESTS_C_INTEROP_PROBE_H_

#include <dztrader/data_type.h>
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
// 二元护栏挡不住一元：`Time a = -t;` 会经 `operator DzTime` 取负再隐式构造回 `Time`，
// 得到越界值（违反 0..86399 不变量）。这一组把「取负/取反/按位取反被拒」钉成可回归断言，
// 同时说明 `!t` 是有意保留的（真值化属于 ADR 0075 Consequences 的固有残留风险）。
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

/// @brief 按值往返：证明「函数传参/返回无需显式 cast」而不是只证明赋值成立。
template <typename T>
constexpr T round_trip(T value) noexcept {
    return value;
}

// ============================================================
// 模拟 shm 帧结构体的字段位置（`DzTick` 形态）
//
// 同一份字段顺序与类型宽度的两版结构：C 版用裸 C 类型，C++ 版用基本类型。
// 用例断言两者 `sizeof`/`alignof` 一致、可整块 `memcpy`、`memcmp` 为 0——这是
// 「把 shm 帧里的 `DzDate`/`DzTime` 字段换成 `Date`/`Time` 不需要重排或改 ABI」的
// 机器证据（`DzTick` 与 `DzOrderReport`/`DzTradeReport` 等帧共用同一对字段类型）。
//
// **不模拟 `Bar`**：`bar::Bar` 的时间字段是 `begin_sec`/`last_tick_sec`，语义是**交易日内秒**
// （18:00 锚点，ADR 0031 决策 2），与本类型族的**墙钟秒**是两个坐标；ADR 0075 明确不改那
// 条线，用 `Time` 去 mimic `Bar` 会给出误导性证据（#658 审查发现）。
// ============================================================

struct MimicTickC {
    DzDate date = DZ_DATE_NA;  ///< 交易日（距纪元天数）
    DzTime time = -1;          ///< 墙钟秒（距午夜秒数；-1 = shm 侧未知哨兵）
    double last_price = 0.0;   ///< 最新价（对齐到 8 字节，与 `DzTick` 同形）
};

struct MimicTickCpp {
    Date date;
    Time time;
    double last_price = 0.0;
};

}  // namespace dztrader::strategy_api::test

#endif  // DZTRADER_STRATEGY_API_TESTS_C_INTEROP_PROBE_H_
