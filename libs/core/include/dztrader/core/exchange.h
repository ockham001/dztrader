#ifndef DZTRADER_CORE_EXCHANGE_H_
#define DZTRADER_CORE_EXCHANGE_H_

/**
 * @file exchange.h
 * @brief 交易所注册表 —— 「交易所 ID」与「是否国内期货所」判定的**单一真相源**。
 *
 * 为什么必须收敛成一处（ADR 0071 决策 2）：`instruments.instrument_id` 按「国内期货交易所
 * 不加后缀、其余加 `.交易所id`」判定，该判定必须只有一份交易所列表；此前全仓唯一的交易所
 * 定义是 `apps/ctp/td/td_position.h` 里私有的 6 值枚举，接第二个柜台时无处可依。列表一分为
 * 二后，新增交易所只改一处、另一处静默走错——正是要防的形态。
 *
 * 三条硬约束（改这里之前先读）：
 * - **逐字节匹配**：`exchange_id` 不做大小写归一化、不做别名映射。CTP 内部用
 *   `InstrumentID + ExchangeID` 组合下单（ADR 0071 决策 2），值不一致会下单出错，因此
 *   `"shfe"` / `"SHFE "` 一律算「未登记」，不得被归一化命中。
 * - **fail-closed**：未登记返回 `nullptr` / `false`，不抛异常、不猜。这样新增交易所漏登记
 *   时调用方走的是「非国内期货所」分支（写端据此给 `instrument_id` 加 `.交易所id` 后缀），
 *   而不是崩溃。
 * - **新增交易所 = 本文件加一个枚举值 + `kExchangeRegistry` 加一行**（同一处，判定函数
 *   `find_exchange` / `is_cn_futures` 不用改）。别处不得再出现第二份交易所列表。
 *
 * 落 `libs/core` 且**header-only** 的理由同 `order_status.h`：纯 inline 查表、零重依赖，
 * `dzcore` 的 include 目录已被 td / dzweb 的每个目标继承，消费方不必为此新增链接依赖。
 */

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <span>
#include <string_view>

namespace dztrader {

/// 交易所标识. 与注册表行一一对应；`Unknown` 表示未登记/未识别.
///
/// 枚举名沿用 `apps/ctp/td/td_position.h` 迁移前的既有拼写（全大写），迁移时调用点与
/// 断言逐字不变——枚举值本身就是平台注册表简写，不做展示字符串用途。
enum class Exchange : int8_t {
    Unknown = 0,
    SHFE,   ///< 上海期货交易所
    INE,    ///< 上海国际能源交易中心
    CFFEX,  ///< 中国金融期货交易所
    DCE,    ///< 大连商品交易所
    CZCE,   ///< 郑州商品交易所
    GFEX,   ///< 广州期货交易所
    SSE,    ///< 上海证券交易所
    SZSE,   ///< 深圳证券交易所
    BSE,    ///< 北京证券交易所
};

/// 交易所注册表一行.
struct ExchangeInfo {
    std::string_view id;  ///< 交易所 ID；CTP 范围内与 `ExchangeID` 逐字节相同
    Exchange exchange;    ///< 枚举标识（与 id 一一对应）
    bool is_cn_futures;   ///< true = 国内期货交易所 → `instrument_id` 不加后缀
};

namespace exchange_internal {

/// 全仓唯一的交易所列表（注册表本身）. 顺序无关；行内 `exchange` 必须与 `Exchange`
/// 枚举一一对应。新增交易所只在这里加行 + 枚举加值，判定逻辑不动。
inline constexpr ExchangeInfo kExchangeRegistry[] = {
    {"SHFE", Exchange::SHFE, true},   {"INE", Exchange::INE, true},
    {"CFFEX", Exchange::CFFEX, true}, {"DCE", Exchange::DCE, true},
    {"CZCE", Exchange::CZCE, true},   {"GFEX", Exchange::GFEX, true},
    {"SSE", Exchange::SSE, false},    {"SZSE", Exchange::SZSE, false},
    {"BSE", Exchange::BSE, false},
};

/// 编译期守卫：id 与枚举都必须唯一 —— 重复 id 会让 `find_exchange` 静默只命中第一行
/// （另一行形同虚设），重复枚举会让「id ↔ 枚举」不再一一对应。加行时撞车直接编译失败。
constexpr bool registry_rows_are_unique() noexcept {
    for (std::size_t i = 0; i < std::size(kExchangeRegistry); ++i) {
        for (std::size_t j = i + 1; j < std::size(kExchangeRegistry); ++j) {
            if (kExchangeRegistry[i].id == kExchangeRegistry[j].id ||
                kExchangeRegistry[i].exchange == kExchangeRegistry[j].exchange) {
                return false;
            }
        }
    }
    return true;
}

static_assert(registry_rows_are_unique(), "exchange registry rows must be unique by id and enum");

}  // namespace exchange_internal

/// 按 `exchange_id` **逐字节**查注册表.
/// @return 注册表行指针；未登记（含空串 / 大小写不符 / 含空白 / 内嵌 NUL）返回 nullptr
inline const ExchangeInfo* find_exchange(std::string_view exchange_id) noexcept {
    for (const auto& info : exchange_internal::kExchangeRegistry) {
        // std::string_view 的相等比较按 (长度, 字节) 判定，天然逐字节、不归一化。
        if (info.id == exchange_id) {
            return &info;
        }
    }
    return nullptr;
}

/// 是否国内期货交易所.
/// @return true 仅当 `exchange_id` 已登记且该行为国内期货所；未登记返回 false（fail-closed）
inline bool is_cn_futures(std::string_view exchange_id) noexcept {
    const ExchangeInfo* info = find_exchange(exchange_id);
    return info != nullptr && info->is_cn_futures;
}

/// 全仓唯一的交易所注册表（只读视图，声明序）。
///
/// 调用方需要「按注册表遍历」（例如派生某类数据提供商可导入的国内期货所清单）时用它；
/// 任何情况下都**不得**在别处再写一份交易所 id 列表（本文件头三条硬约束）。顺序 = 注册表
/// 声明序，调用方若需要特定展示顺序，应在自己的展示层排序，而不是复制列表。
inline std::span<const ExchangeInfo> exchange_registry() noexcept {
    return exchange_internal::kExchangeRegistry;
}

}  // namespace dztrader

#endif  // DZTRADER_CORE_EXCHANGE_H_
