#include "strategy_io_query.h"

#include <dztrader/core/path.h>

#include <charconv>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace dztrader::webui {
namespace {

bool is_ascii_digits(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    for (const char ch : text) {
        if (ch < '0' || ch > '9') {
            return false;
        }
    }
    return true;
}

/// 纯 ASCII 十进制数字 → 整数（拒绝符号 / 空白 / 小数 / 溢出；不 trim）。
template <typename T>
std::optional<T> parse_decimal(std::string_view text) {
    if (!is_ascii_digits(text)) {
        return std::nullopt;
    }
    T value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

std::string default_strategy_db_path() { return dztrader::paths::strategy_db().string(); }

}  // namespace

StrategyIoParseResult parse_strategy_io_query(std::string_view before_id_text,
                                              std::string_view limit_text) {
    StrategyIoParseResult result;
    StrategyIoQuery query;
    if (!before_id_text.empty()) {
        const auto parsed = parse_decimal<int64_t>(before_id_text);
        if (!parsed.has_value() || *parsed <= 0) {
            return result;
        }
        query.before_id = *parsed;
    }
    if (!limit_text.empty()) {
        const auto parsed = parse_decimal<int>(limit_text);
        if (!parsed.has_value() || *parsed < 1 || *parsed > kStrategyIoMaxLimit) {
            return result;
        }
        query.limit = *parsed;
    }
    result.query = std::move(query);
    return result;
}

nlohmann::json strategy_io_response_json(const platform::StrategyIoQueryResult& result) {
    if (result.availability != platform::StrategyIoAvailability::Ok) {
        // 降级体只有 available / reason 两键（契约 rest §2.9.8 / §2.14）。
        const char* reason = platform::strategy_io_reason_text(result.availability);
        return nlohmann::json{
            {"available", false},
            {"reason", reason != nullptr ? std::string(reason) : std::string("query_failed")}};
    }
    nlohmann::json items = nlohmann::json::array();
    for (const auto& record : result.items) {
        items.push_back(nlohmann::json{{"id", record.id},
                                       {"strategy_id", record.strategy_id},
                                       {"direction", record.direction},
                                       {"ts", record.ts},
                                       {"content", record.content}});
    }
    nlohmann::json next_cursor = nullptr;
    if (result.next_cursor.has_value()) {
        // 十进制整数字符串（只含数字），客户端原样回传作为下一页 before_id。
        next_cursor = std::to_string(*result.next_cursor);
    }
    return nlohmann::json{
        {"available", true}, {"items", std::move(items)}, {"next_cursor", std::move(next_cursor)}};
}

StrategyIoQueryService::StrategyIoQueryService(DbPathProvider db_path_provider)
    : db_path_provider_(db_path_provider ? std::move(db_path_provider) : DbPathProvider([] {
          return default_strategy_db_path();
      })) {}

StrategyIoQueryOutcome StrategyIoQueryService::query(const std::string& strategy_id,
                                                     const StrategyIoQuery& params) const {
    const std::filesystem::path db_path =
        db_path_provider_ ? std::filesystem::path(db_path_provider_()) : std::filesystem::path();
    const platform::StrategyIoQueryResult result = platform::query_strategy_io(
        db_path, strategy_id, params.before_id, params.limit, platform::kStrategyReadBusyTimeoutMs);
    return StrategyIoQueryOutcome{result.availability, strategy_io_response_json(result)};
}

}  // namespace dztrader::webui
