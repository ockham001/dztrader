#ifndef DZTRADER_WEBUI_STRATEGY_IO_QUERY_H_
#define DZTRADER_WEBUI_STRATEGY_IO_QUERY_H_

/**
 * @file strategy_io_query.h
 * @brief 策略控制台历史只读查询（契约 rest §2.14「控制台历史」，issue #1010）。
 *
 * 薄封装，便于单测 / 注入策略库路径：
 * - 参数解析（纯函数）：`before_id` 可选正整数、`limit` 可选默认 200（1–1000）；
 *   非空值必须是纯 ASCII 十进制数字（`std::from_chars` 拒绝符号 / 空白 / 小数 / 溢出），
 *   空串等价缺省；非法 → 控制器回 400 `invalid_body`。
 * - 查询：每次请求调用 `platform::query_strategy_io`（只读、不重建库、200ms 等锁）；
 * - 响应组装：可用 → `{"available":true,"items":[...],"next_cursor":<string|null>}`；
 *   降级 → 仅 `{"available":false,"reason":"<五码之一>"}`（契约 rest §2.9.8 / §2.14）。
 */

#include <dztrader/platform/strategy_io.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace dztrader::webui {

/// `limit` 缺省值与上限（契约 rest §2.14）。
inline constexpr int kStrategyIoDefaultLimit = 200;
inline constexpr int kStrategyIoMaxLimit = 1000;

/// 已校验的控制台历史查询参数。
struct StrategyIoQuery {
    std::optional<int64_t> before_id;  ///< 缺省 = 最新一页；给了则条件恒为 `id < before_id`
    int limit = kStrategyIoDefaultLimit;
};

/// 参数解析结果：`query` 无值表示应回 400 `invalid_body`（不查询）。
struct StrategyIoParseResult {
    std::optional<StrategyIoQuery> query;
};

/**
 * @brief 解析 `before_id` / `limit` 的原始 query 参数文本。
 *
 * 空串等价缺省（沿用仓内 query 参数惯例）；非空值必须是纯 ASCII 十进制数字，且
 * `before_id` > 0（int64 范围内）、`limit` ∈ [1, 1000]。不 trim：前后空白同样非法。
 */
[[nodiscard]] StrategyIoParseResult parse_strategy_io_query(std::string_view before_id_text,
                                                            std::string_view limit_text);

/// 组装 200 响应体（纯函数）：可用 → available/items/next_cursor；降级 → 仅 available/reason。
[[nodiscard]] nlohmann::json strategy_io_response_json(
    const platform::StrategyIoQueryResult& result);

/// 查询结果：可用性供控制器判别（日志 / 后续分支），body 即 200 响应体。
struct StrategyIoQueryOutcome {
    platform::StrategyIoAvailability availability = platform::StrategyIoAvailability::Ok;
    nlohmann::json body;
};

/// 只读查询服务：注入 DB 路径提供者，每次请求独立只读查询并组装响应体。
class StrategyIoQueryService {
public:
    /// 策略库路径提供者；缺省使用 `paths::strategy_db()`。
    using DbPathProvider = std::function<std::string()>;

    /// @param db_path_provider 策略库路径提供者（测试注入临时路径；空 = 默认路径）
    explicit StrategyIoQueryService(DbPathProvider db_path_provider = {});

    /**
     * @brief 按策略 ID 与已校验参数查询控制台历史并组装 200 响应体。
     *
     * 降级时返回 `{"available":false,"reason":...}`，不抛异常、不重建库。
     */
    [[nodiscard]] StrategyIoQueryOutcome query(const std::string& strategy_id,
                                               const StrategyIoQuery& params) const;

private:
    DbPathProvider db_path_provider_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_STRATEGY_IO_QUERY_H_
