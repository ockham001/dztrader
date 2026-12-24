#ifndef DZTRADER_WEBUI_POSITION_MATCHING_H_
#define DZTRADER_WEBUI_POSITION_MATCHING_H_

/**
 * @file position_matching.h
 * @brief 持仓匹配纯口径模块（#1126，契约 webui-ws §2.6 / ADR 0091 决策 5）。
 *
 * 本模块只做纯计算：不读交易库、不读镜像、不加锁、不打日志。输入为实际持仓行、有快照的
 * 账户集合、`LogicalPositionService::aggregate()` 的聚合条目与仪表盘账户范围集合；输出
 * `positions[]` 条目与 `checks.stg` 检查（issues + 聚合级别），便于确定性单测。
 *
 * 口径（契约 webui-ws §2.6）：
 * - `actual_net = Σ Long.volume − Σ Short.volume + Σ Net.volume`（`volume` 含冻结、**不扣**
 *   `frozen_volume`；`Net` 行按行 `volume` 兼容计入）；`strategy_net = Σ L_i`（该键聚合
 *   `net_volume`，多策略求和）；`position_diff = strategy_net − actual_net`（正 = 需买、
 *   负 = 需卖、0 即匹配、**无容差**）；差值/净仓用 64 位整数。
 * - **行纳入**：`(account_id, instrument_id)` 只要满足「锚点日存在任一 `volume > 0` 的
 *   Long/Short/Unknown/Net 实际行」或「`aggregate()` 出现该键」就纳入，按
 *   `(account_id, instrument_id)` 升序输出。`LogicalPositionStore::aggregate()` 会输出
 *   多策略相消后净 0 的键（零条目已被 store 删除），因此「键在聚合结果中出现」等价于
 *   「任一策略在该键 `net_volume != 0`」——锁仓（多空相等、净 0）且策略全 0 的键仍纳入并
 *   判 `matched`。策略键同样按账户范围过滤（范围外 / 已删除账户不输出）。
 * - **direction 容错**：`positions.direction` 是 TEXT affinity 列——TD 写入整数
 *   `1/-1/0/-128` 会存成文本 `"1"/"-1"/"0"/"-128"`，历史/手工行可能是
 *   `"Long"/"Short"/"Net"/"Unknown"` 文本；两者都识别，其余取值视为不可识别方向。
 * - **状态边界**：
 *   - 有快照且无 Unknown/不可识别方向行：`actual_net` 为整数，`diff == 0` → `matched`，
 *     否则 `mismatched`；
 *   - `Unknown` 方向或不可识别方向的非零行：`actual_net=null`、`position_diff=null`、
 *     `status="mismatched"`、`unknown_direction=true`（不折算 0、不判 matched）；
 *   - 无快照账户（不在 `snapshot_accounts`）且策略键存在：`actual_net=null`、
 *     `position_diff=null`、`status="unknown"`（不宣称匹配）。
 * - `unknown_direction` 仅在 true 时输出（schema 可缺省）；其它条目省略该键。
 * - `checks.stg`：逐项可读 issue（`stg_position_mismatch_<account>_<instrument>` warn、
 *   `stg_position_unknown_direction_<account>_<instrument>` warn、
 *   `stg_position_unknown_<account>_<instrument>` unknown），级别由
 *   `make_system_alert_check` 聚合（任一 warn → warn；否则任一 unknown → unknown；否则
 *   normal；全部已评估项匹配、无 issue → normal）。
 */

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <dztrader/platform/logical_position.h>
#include <nlohmann/json.hpp>

#include "system_alerts_checks.h"

namespace dztrader::webui {

/// 实际持仓行（交易库 `positions` 表的锚点日 `volume > 0` 行）。
struct ActualPositionRow {
    std::string account_id;
    std::string instrument_id;
    /// 原始方向文本（`"1"` / `"-1"` / `"0"` / `"-128"` 或 `"Long"` / `"Short"` / `"Net"` /
    /// `"Unknown"`）。
    std::string direction;
    /// 持仓量（含冻结，不扣 `frozen_volume`）。
    std::int64_t volume = 0;
};

/// `positions.direction` 的语义分类。
enum class PositionDirection : std::uint8_t {
    Long,          ///< `"1"` / `"Long"`
    Short,         ///< `"-1"` / `"Short"`
    Net,           ///< `"0"` / `"Net"`
    Unknown,       ///< `"-128"` / `"Unknown"`
    Unrecognized,  ///< 其余取值（保守不匹配）
};

/// 解析 direction 原始文本（数字文本与名称文本都识别；其余 → Unrecognized）。
[[nodiscard]] PositionDirection parse_position_direction(std::string_view text);

/// `positions[].status` 取值（契约 webui-ws §2.6）。
inline constexpr const char* kPositionStatusMatched = "matched";
inline constexpr const char* kPositionStatusMismatched = "mismatched";
inline constexpr const char* kPositionStatusUnknown = "unknown";

/// `positions[]` 单个条目（契约 webui-ws §2.6 字段形状）。
struct PositionMatch {
    std::string account_id;
    std::string instrument_id;
    std::optional<std::int64_t> actual_net;  ///< nullopt = 不可判定 / 无快照
    std::int64_t strategy_net = 0;
    std::optional<std::int64_t> position_diff;  ///< nullopt = 不可判定 / 无快照
    std::string status = kPositionStatusMatched;
    bool unknown_direction = false;  ///< 仅 true 时写入 JSON
};

/// 一次匹配评估的结果：`positions`（已升序）与 `checks.stg`（issues + 聚合级别）。
struct PositionMatchingResult {
    std::vector<PositionMatch> positions;
    SystemAlertCheck stg;
};

/// 纯口径持仓匹配评估。
///
/// @param actual_rows 锚点日实际持仓行（已由数据源按 `volume > 0` 过滤；本函数仍忽略
///        `volume <= 0` 的行）
/// @param snapshot_accounts 有锚点日快照（`positions` 或 `trading_accounts` 存在锚点日）
///        的账户集合；不在其中的账户视为无快照
/// @param strategy_aggregates `LogicalPositionService::aggregate()` 的聚合条目
/// @param scope_accounts 仪表盘账户范围（范围外的实际行与策略键都过滤）
[[nodiscard]] PositionMatchingResult evaluate_position_matching(
    const std::vector<ActualPositionRow>& actual_rows,
    const std::set<std::string>& snapshot_accounts,
    const std::vector<platform::LogicalPositionAggregate>& strategy_aggregates,
    const std::vector<std::string>& scope_accounts);

/// 条目转 JSON：`{account_id, instrument_id, actual_net, strategy_net, position_diff,
/// status}`；`unknown_direction` 仅在 true 时输出。
[[nodiscard]] nlohmann::json position_match_to_json(const PositionMatch& match);

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_POSITION_MATCHING_H_
