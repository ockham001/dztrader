#include "position_matching.h"

#include <format>
#include <map>
#include <string>
#include <utility>

namespace dztrader::webui {
namespace {

using PositionKey = std::pair<std::string, std::string>;

/// 同一 `(account_id, instrument_id)` 键的实际持仓累计。
struct ActualAccumulator {
    std::int64_t long_volume = 0;
    std::int64_t short_volume = 0;
    std::int64_t net_volume = 0;
    bool unknown_direction = false;
};

nlohmann::json optional_int_to_json(const std::optional<std::int64_t>& value) {
    return value.has_value() ? nlohmann::json(*value) : nlohmann::json(nullptr);
}

SystemAlertIssue mismatch_issue(const PositionMatch& match) {
    const std::int64_t actual_net = match.actual_net.value_or(0);
    const std::int64_t diff = match.position_diff.value_or(0);
    const char* side = diff > 0 ? "需买" : "需卖";
    SystemAlertIssueDetail detail;
    detail.account_id = match.account_id;
    detail.instrument_id = match.instrument_id;
    detail.actual_net = actual_net;
    detail.strategy_net = match.strategy_net;
    detail.position_diff = diff;
    return SystemAlertIssue{
        "stg_position_mismatch_" + match.account_id + "_" + match.instrument_id,
        "warn",
        std::format("账户 {} 合约 {} 持仓不匹配：实际净仓 {}，策略净仓 {}，差值 {}（{}）",
                    match.account_id, match.instrument_id, actual_net, match.strategy_net, diff,
                    side),
        std::move(detail),
    };
}

SystemAlertIssue unknown_direction_issue(const PositionMatch& match) {
    SystemAlertIssueDetail detail;
    detail.account_id = match.account_id;
    detail.instrument_id = match.instrument_id;
    detail.strategy_net = match.strategy_net;
    detail.unknown_direction = true;
    return SystemAlertIssue{
        "stg_position_unknown_direction_" + match.account_id + "_" + match.instrument_id,
        "warn",
        std::format("账户 {} 合约 {} 存在未知方向持仓，实际净仓不可判定，策略净仓 {}，差值不可判定",
                    match.account_id, match.instrument_id, match.strategy_net),
        std::move(detail),
    };
}

SystemAlertIssue unknown_position_issue(const PositionMatch& match) {
    SystemAlertIssueDetail detail;
    detail.account_id = match.account_id;
    detail.instrument_id = match.instrument_id;
    detail.strategy_net = match.strategy_net;
    return SystemAlertIssue{
        "stg_position_unknown_" + match.account_id + "_" + match.instrument_id,
        "unknown",
        std::format("账户 {} 合约 {} 无当日持仓数据，实际净仓不可判定，策略净仓 {}，差值不可判定",
                    match.account_id, match.instrument_id, match.strategy_net),
        std::move(detail),
    };
}

}  // namespace

PositionDirection parse_position_direction(std::string_view text) {
    if (text == "1" || text == "Long") {
        return PositionDirection::Long;
    }
    if (text == "-1" || text == "Short") {
        return PositionDirection::Short;
    }
    if (text == "0" || text == "Net") {
        return PositionDirection::Net;
    }
    if (text == "-128" || text == "Unknown") {
        return PositionDirection::Unknown;
    }
    return PositionDirection::Unrecognized;
}

PositionMatchingResult evaluate_position_matching(
    const std::vector<ActualPositionRow>& actual_rows,
    const std::set<std::string>& snapshot_accounts,
    const std::vector<platform::LogicalPositionAggregate>& strategy_aggregates,
    const std::vector<std::string>& scope_accounts) {
    const std::set<std::string> scope(scope_accounts.begin(), scope_accounts.end());

    std::map<PositionKey, ActualAccumulator> actual_by_key;
    for (const auto& row : actual_rows) {
        if (row.volume <= 0) {
            continue;
        }
        if (!scope.contains(row.account_id)) {
            continue;
        }
        ActualAccumulator& accumulator = actual_by_key[{row.account_id, row.instrument_id}];
        switch (parse_position_direction(row.direction)) {
            case PositionDirection::Long:
                accumulator.long_volume += row.volume;
                break;
            case PositionDirection::Short:
                accumulator.short_volume += row.volume;
                break;
            case PositionDirection::Net:
                accumulator.net_volume += row.volume;
                break;
            case PositionDirection::Unknown:
            case PositionDirection::Unrecognized:
                accumulator.unknown_direction = true;
                break;
        }
    }

    // `aggregate()` 出现该键即纳入（零和键仍输出；零条目已被 store 删除）。
    std::map<PositionKey, std::int64_t> strategy_by_key;
    for (const auto& entry : strategy_aggregates) {
        if (!scope.contains(entry.account_id)) {
            continue;
        }
        strategy_by_key[{entry.account_id, entry.instrument_id}] += entry.net_volume;
    }

    std::set<PositionKey> keys;
    for (const auto& entry : actual_by_key) {
        keys.insert(entry.first);
    }
    for (const auto& entry : strategy_by_key) {
        keys.insert(entry.first);
    }

    PositionMatchingResult result;
    std::vector<SystemAlertIssue> issues;
    for (const auto& key : keys) {
        PositionMatch match;
        match.account_id = key.first;
        match.instrument_id = key.second;
        const auto strategy_it = strategy_by_key.find(key);
        match.strategy_net = strategy_it != strategy_by_key.end() ? strategy_it->second : 0;
        const auto actual_it = actual_by_key.find(key);

        if (!snapshot_accounts.contains(key.first)) {
            // 无快照账户：不宣称匹配，实际净仓与差值不可判定。
            match.status = kPositionStatusUnknown;
        } else if (actual_it != actual_by_key.end() && actual_it->second.unknown_direction) {
            // Unknown / 不可识别方向：保守不匹配，不折算 0。
            match.status = kPositionStatusMismatched;
            match.unknown_direction = true;
        } else {
            ActualAccumulator accumulator;
            if (actual_it != actual_by_key.end()) {
                accumulator = actual_it->second;
            }
            const std::int64_t actual_net =
                accumulator.long_volume - accumulator.short_volume + accumulator.net_volume;
            const std::int64_t diff = match.strategy_net - actual_net;
            match.actual_net = actual_net;
            match.position_diff = diff;
            match.status = diff == 0 ? kPositionStatusMatched : kPositionStatusMismatched;
        }

        if (match.status == kPositionStatusMismatched) {
            issues.push_back(match.unknown_direction ? unknown_direction_issue(match)
                                                     : mismatch_issue(match));
        } else if (match.status == kPositionStatusUnknown) {
            issues.push_back(unknown_position_issue(match));
        }
        result.positions.push_back(std::move(match));
    }
    result.stg = make_system_alert_check(std::move(issues));
    return result;
}

nlohmann::json position_match_to_json(const PositionMatch& match) {
    nlohmann::json item{
        {"account_id", match.account_id},
        {"instrument_id", match.instrument_id},
        {"actual_net", optional_int_to_json(match.actual_net)},
        {"strategy_net", match.strategy_net},
        {"position_diff", optional_int_to_json(match.position_diff)},
        {"status", match.status},
    };
    if (match.unknown_direction) {
        item["unknown_direction"] = true;
    }
    return item;
}

}  // namespace dztrader::webui
