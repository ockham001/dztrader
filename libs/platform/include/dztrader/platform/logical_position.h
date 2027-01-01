#ifndef DZTRADER_PLATFORM_LOGICAL_POSITION_H_
#define DZTRADER_PLATFORM_LOGICAL_POSITION_H_

/**
 * @file logical_position.h
 * @brief 策略逻辑持仓镜像纯逻辑（契约 strategy「策略逻辑持仓镜像与同步」）：
 *        master 接入的状态机 + 全量快照 JSON 序列化/解析；dzweb 后续接入时复用同一模块。
 *
 * 规则：非空 (strategy_id, account_id, instrument_id) 绝对赋值，net_volume == 0 删除条目；
 * account_id 为空清该策略全部条目；account_id 非空 + instrument_id 为空清该策略该账户全部条目；
 * 空/非法 strategy_id 忽略；按策略清空；按 (account_id, instrument_id) 聚合 Σ L_i；
 * 全量快照按 (strategy_id, account_id, instrument_id) 升序且只含非零条目。
 * 不持久化、无 I/O、不打日志、不做周期心跳；线程安全由调用方保证（单线程）。
 */

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <nlohmann/json.hpp>

#include <dztrader/types.h>

namespace dztrader::platform {

/// 单条策略逻辑持仓条目（契约 strategy「策略逻辑持仓镜像与同步」，
/// dztrader::FRAME_RTN_LOGICAL_POSITIONS positions[]）
struct LogicalPositionEntry {
    std::string strategy_id;
    std::string account_id;
    std::string instrument_id;
    dztrader::LargeVolume net_volume = 0;
};

/// 按 (account_id, instrument_id) 聚合的策略净仓（Σ L_i，契约 strategy）。
/// 输出键集合 = 镜像中出现的全部 (account, instrument) 键；多空相消后 Σ 为 0 的键仍输出
/// （下游行纳入判据是「任一策略在该键 net_volume != 0」，键存在性本身有语义）。
struct LogicalPositionAggregate {
    std::string account_id;
    std::string instrument_id;
    dztrader::LargeVolume net_volume = 0;
};

/// 策略逻辑持仓内存镜像（纯逻辑状态机，契约 strategy「策略逻辑持仓镜像与同步」）：
/// master 当前接入，dzweb 后续接入复用。非线程安全（调用方单线程）；无 I/O、不持久化、不打日志。
class LogicalPositionStore {
public:
    // key 顺序 = (strategy_id, account_id, instrument_id)
    using Key = std::tuple<std::string, std::string, std::string>;

    /// 应用一条 SET_LOGICAL_POSITION 的字段语义（契约 strategy）。
    /// 空/非法 strategy_id 整条忽略、镜像不变并返回 false。
    /// account_id 为空：清除该策略全部条目（instrument_id 与 net_volume 忽略）。
    /// account_id 非空、instrument_id 为空：清除该策略该账户全部条目（net_volume 忽略）。
    /// 两者均非空：绝对赋值；net_volume == 0 删除该键（不存在也无副作用），否则写入/覆盖。
    /// 通配调用忽略 net_volume 且不写入 0 条目；被接受的更新返回 true。
    bool apply(std::string_view strategy_id,
               std::string_view account_id,
               std::string_view instrument_id,
               dztrader::LargeVolume net_volume);

    /// 删除指定策略的全部条目（按精确字符串匹配，不校验 strategy_id 合法性）；
    /// 返回实际删除条数。
    std::size_t clear_strategy(std::string_view strategy_id);

    /// 清空全部条目。
    void clear();

    /// 用给定条目整体替换镜像（dzweb 后续收到全量帧时使用）：先在临时 map 校验并构造——
    /// 每条要求 strategy_id 非空且合法、account_id/instrument_id 非空、net_volume 非 0、
    /// (strategy, account, instrument) 键唯一；任一条非法或重复则返回 false 且原镜像不变。
    bool replace_all(const std::vector<LogicalPositionEntry>& entries);

    /// 全量快照：按 (strategy_id, account_id, instrument_id) 升序，只含非零条目。
    [[nodiscard]] std::vector<LogicalPositionEntry> snapshot() const;

    /// 按 (account_id, instrument_id) 聚合 Σ net_volume，按键升序；多空相消为 0 的键仍保留。
    [[nodiscard]] std::vector<LogicalPositionAggregate> aggregate() const;

    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] bool empty() const noexcept;

private:
    std::map<Key, dztrader::LargeVolume> entries_;
};

/// 序列化 dztrader::FRAME_RTN_LOGICAL_POSITIONS 全量载荷：
/// {"positions":[{"strategy_id":...,"account_id":...,"instrument_id":...,"net_volume":...}]}。
/// 序列化前过滤 net_volume == 0 的条目并按 (strategy_id, account_id, instrument_id) 升序排序。
nlohmann::json logical_positions_to_json(const std::vector<LogicalPositionEntry>& entries);

/// 严格解析并校验 dztrader::FRAME_RTN_LOGICAL_POSITIONS 载荷。
/// 未知额外字段忽略；拒绝畸形载荷、字段缺失/类型错误、空 account_id/instrument_id、
/// 空/非法 strategy_id、零值/非整数/越界 net_volume 与重复 (strategy, account, instrument) 键。
/// 失败返回 nullopt，并向 *error 写入小写英文、无句号的原因（error 可为 nullptr）；
/// 成功返回按 (strategy_id, account_id, instrument_id) 升序排序的条目。
std::optional<std::vector<LogicalPositionEntry>> parse_logical_positions_json(
    const nlohmann::json& payload, std::string* error = nullptr);

}  // namespace dztrader::platform

#endif  // DZTRADER_PLATFORM_LOGICAL_POSITION_H_
