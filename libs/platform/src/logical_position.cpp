#include <dztrader/platform/logical_position.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <dztrader/platform/strategy_register.h>

namespace dztrader::platform {

namespace {

/// 整数或整数值浮点均接受（帧契约总则 §6「值在目标类型范围内即可」，
/// 口径同 process.h 的 detail::is_int_value）。
bool is_integer_value(const nlohmann::json& value) {
    if (value.is_number_integer()) {
        return !value.is_number_unsigned() ||
               value.get<uint64_t>() <=
                   static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
    }
    if (value.is_number_float()) {
        const double number = value.get<double>();
        return std::isfinite(number) && number == std::floor(number) &&
               number >= static_cast<double>((std::numeric_limits<int64_t>::min)()) &&
               number < std::ldexp(1.0, 63);
    }
    return false;
}

int64_t to_integer_value(const nlohmann::json& value) {
    return value.is_number_integer() ? value.get<int64_t>()
                                     : static_cast<int64_t>(value.get<double>());
}

std::optional<std::vector<LogicalPositionEntry>> fail_parse(std::string* error,
                                                            std::string message) {
    if (error != nullptr) {
        *error = std::move(message);
    }
    return std::nullopt;
}

}  // namespace

bool LogicalPositionStore::apply(std::string_view strategy_id,
                                 std::string_view account_id,
                                 std::string_view instrument_id,
                                 DzLargeVolume net_volume) {
    if (strategy_id.empty() || validate_strategy_id(strategy_id).has_value()) {
        return false;
    }
    // 通配清零：被通配的字段与 net_volume 均忽略。
    if (account_id.empty()) {
        clear_strategy(strategy_id);
        return true;
    }
    const std::string strategy(strategy_id);
    const std::string account(account_id);
    if (instrument_id.empty()) {
        const Key first{strategy, account, std::string()};
        auto it = entries_.lower_bound(first);
        while (it != entries_.end() && std::get<0>(it->first) == strategy &&
               std::get<1>(it->first) == account) {
            it = entries_.erase(it);
        }
        return true;
    }
    Key key{strategy, account, std::string(instrument_id)};
    if (net_volume == 0) {
        entries_.erase(key);
    } else {
        entries_.insert_or_assign(std::move(key), net_volume);
    }
    return true;
}

std::size_t LogicalPositionStore::clear_strategy(std::string_view strategy_id) {
    const std::string strategy(strategy_id);
    const Key first{strategy, std::string(), std::string()};
    auto it = entries_.lower_bound(first);
    std::size_t removed = 0;
    while (it != entries_.end() && std::get<0>(it->first) == strategy) {
        it = entries_.erase(it);
        ++removed;
    }
    return removed;
}

void LogicalPositionStore::clear() { entries_.clear(); }

bool LogicalPositionStore::replace_all(const std::vector<LogicalPositionEntry>& entries) {
    std::map<Key, DzLargeVolume> next;
    for (const auto& entry : entries) {
        if (validate_strategy_id(entry.strategy_id).has_value() || entry.account_id.empty() ||
            entry.instrument_id.empty() || entry.net_volume == 0) {
            return false;
        }
        Key key{entry.strategy_id, entry.account_id, entry.instrument_id};
        if (!next.emplace(std::move(key), entry.net_volume).second) {
            return false;
        }
    }
    entries_ = std::move(next);
    return true;
}

std::vector<LogicalPositionEntry> LogicalPositionStore::snapshot() const {
    std::vector<LogicalPositionEntry> result;
    result.reserve(entries_.size());
    for (const auto& [key, net_volume] : entries_) {
        if (net_volume == 0) {
            continue;  // 防御性过滤：镜像只保留非零条目
        }
        result.push_back(
            LogicalPositionEntry{std::get<0>(key), std::get<1>(key), std::get<2>(key), net_volume});
    }
    return result;
}

std::vector<LogicalPositionAggregate> LogicalPositionStore::aggregate() const {
    std::map<std::pair<std::string, std::string>, DzLargeVolume> totals;
    for (const auto& [key, net_volume] : entries_) {
        if (net_volume == 0) {
            continue;
        }
        totals[std::pair<std::string, std::string>{std::get<1>(key), std::get<2>(key)}] +=
            net_volume;
    }
    std::vector<LogicalPositionAggregate> result;
    result.reserve(totals.size());
    for (const auto& [key, total] : totals) {
        result.push_back(LogicalPositionAggregate{key.first, key.second, total});
    }
    return result;
}

std::size_t LogicalPositionStore::size() const noexcept { return entries_.size(); }

bool LogicalPositionStore::empty() const noexcept { return entries_.empty(); }

nlohmann::json logical_positions_to_json(const std::vector<LogicalPositionEntry>& entries) {
    std::map<LogicalPositionStore::Key, DzLargeVolume> sorted;
    for (const auto& entry : entries) {
        if (entry.net_volume == 0) {
            continue;  // 防御性过滤：契约载荷只含非零条目
        }
        sorted[LogicalPositionStore::Key{entry.strategy_id, entry.account_id,
                                         entry.instrument_id}] = entry.net_volume;
    }
    nlohmann::json positions = nlohmann::json::array();
    for (const auto& [key, net_volume] : sorted) {
        positions.push_back(nlohmann::json{{"strategy_id", std::get<0>(key)},
                                           {"account_id", std::get<1>(key)},
                                           {"instrument_id", std::get<2>(key)},
                                           {"net_volume", net_volume}});
    }
    return nlohmann::json{{"positions", std::move(positions)}};
}

std::optional<std::vector<LogicalPositionEntry>> parse_logical_positions_json(
    const nlohmann::json& payload, std::string* error) {
    if (!payload.is_object()) {
        return fail_parse(error, "payload must be an object");
    }
    if (!payload.contains("positions")) {
        return fail_parse(error, "missing required field: positions");
    }
    const auto& positions = payload.at("positions");
    if (!positions.is_array()) {
        return fail_parse(error, "positions must be an array");
    }
    std::map<LogicalPositionStore::Key, DzLargeVolume> entries;
    for (const auto& item : positions) {
        if (!item.is_object()) {
            return fail_parse(error, "position entry must be an object");
        }
        for (const char* field : {"strategy_id", "account_id", "instrument_id"}) {
            if (!item.contains(field)) {
                return fail_parse(error, std::string("missing required field: ") + field);
            }
            if (!item.at(field).is_string()) {
                return fail_parse(error, std::string(field) + " must be a string");
            }
        }
        if (!item.contains("net_volume")) {
            return fail_parse(error, "missing required field: net_volume");
        }
        const auto& raw_volume = item.at("net_volume");
        if (!is_integer_value(raw_volume)) {
            return fail_parse(error, "net_volume must be an integer");
        }
        const std::string strategy_id = item.at("strategy_id").get<std::string>();
        if (auto err = validate_strategy_id(strategy_id)) {
            return fail_parse(error, *err);
        }
        const std::string account_id = item.at("account_id").get<std::string>();
        if (account_id.empty()) {
            return fail_parse(error, "account_id must not be empty");
        }
        const std::string instrument_id = item.at("instrument_id").get<std::string>();
        if (instrument_id.empty()) {
            return fail_parse(error, "instrument_id must not be empty");
        }
        const DzLargeVolume net_volume = to_integer_value(raw_volume);
        if (net_volume == 0) {
            return fail_parse(error, "net_volume must not be zero");
        }
        auto key = std::make_tuple(strategy_id, account_id, instrument_id);
        if (!entries.emplace(std::move(key), net_volume).second) {
            return fail_parse(error, "duplicate logical position key");
        }
    }
    std::vector<LogicalPositionEntry> result;
    result.reserve(entries.size());
    for (const auto& [key, net_volume] : entries) {
        result.push_back(
            LogicalPositionEntry{std::get<0>(key), std::get<1>(key), std::get<2>(key), net_volume});
    }
    if (error != nullptr) {
        error->clear();
    }
    return result;
}

}  // namespace dztrader::platform
