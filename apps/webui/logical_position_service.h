#ifndef DZTRADER_WEBUI_LOGICAL_POSITION_SERVICE_H_
#define DZTRADER_WEBUI_LOGICAL_POSITION_SERVICE_H_

/**
 * @file logical_position_service.h
 * @brief 策略逻辑持仓本地镜像与启动全量同步屏障（#1124，契约 strategy
 *        「策略逻辑持仓镜像与同步」/「dztrader::FRAME_SET_LOGICAL_POSITION」/
 *        「dztrader::FRAME_RTN_LOGICAL_POSITIONS」）。
 *
 * dzweb 在事件监听中直接消费原始 `SET_LOGICAL_POSITION` basic 帧（与 master 共用
 * `platform::LogicalPositionStore` 纯逻辑状态机，不经 master 重播），按监听线程顺序
 * 投递 IO 线程应用；启动后先进入同步态，在收到 `dztrader::FRAME_RTN_LOGICAL_POSITIONS`
 * 全量帧前把增量按到达顺序缓冲而不生效，收到全量帧后整体替换镜像 + 按序重放 +
 * 退出同步态；等待超时每 5 秒重试既有 `QUERY_FULL_SNAPSHOT` 并继续缓冲。
 *
 * 策略退出清理：基于 `process_status` 镜像（非 Running / 已移除）清除该策略全部
 * 条目；启动同步完成后立即清理当前非 Running / 已移除策略。
 *
 * 线程语义：正常运行期状态由 IO 线程单线程访问（帧路由 poster 投递；生产主装配把重试
 * 调度回调也经 `router.poster()` 投递回该线程；REST/WS 同线程），不加锁；启动窗口
 * （`drogon::app().run()` 之前）沿用既有 `FrameRouter` 主循环兜底语义；
 * 同步态期间镜像为空且 `ready() == false`，消费方必须据 `ready()` 判定，不得把空镜像
 * 当作「无持仓」或匹配依据。不新增周期心跳、不持久化、不改策略 SDK。
 */

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <dztrader/platform/logical_position.h>
#include <nlohmann/json.hpp>

#include "process_mirror.h"

namespace dztrader::shm {
class FrameView;
}  // namespace dztrader::shm

namespace dztrader::webui {

class FrameRouter;

/// 等待全量帧超时后的重试间隔（毫秒，契约 strategy「策略逻辑持仓镜像与同步」：5 秒重试）。
inline constexpr int kLogicalPositionSyncRetryMs = 5000;

/// 策略逻辑持仓本地镜像 + 启动全量同步屏障服务。
class LogicalPositionService {
public:
    /// 查询发送回调（生产 = `ShmWriter::write_query_all()`，写既有 `QUERY_FULL_SNAPSHOT`）。
    using QuerySender = std::function<void()>;
    /// 重试调度器：`(延迟毫秒, 回调)`；生产 = IO 循环 `runAfter`，测试注入同步假实现。
    /// 空 = 不安排重试（仅测试/降级）。
    using RetryScheduler = std::function<void(int delay_ms, std::function<void()> on_retry)>;

    LogicalPositionService(ProcessMirror& process_mirror,
                           QuerySender query_sender = {},
                           RetryScheduler retry_scheduler = {});

    // Rule of Five: 含引用成员 `process_mirror_`，禁拷贝/移动
    LogicalPositionService(const LogicalPositionService&) = delete;
    LogicalPositionService& operator=(const LogicalPositionService&) = delete;
    LogicalPositionService(LogicalPositionService&&) = delete;
    LogicalPositionService& operator=(LogicalPositionService&&) = delete;
    ~LogicalPositionService() = default;

    /// 进入启动全量同步屏障的重试链（幂等）：只安排 5 秒重试，不重复发首查；
    /// 已同步或已启动过则 no-op。
    void begin_sync();

    /// 应用一条 `SET_LOGICAL_POSITION` 解码结果：空/非法 `strategy_id` 记 WARN 忽略；
    /// 未同步时按到达顺序缓冲，已同步时直接应用（覆盖/删除/通配清零由共享纯逻辑决定）。
    void on_set_logical_position(const platform::LogicalPositionEntry& entry);

    /// 处理 `dztrader::FRAME_RTN_LOGICAL_POSITIONS` 全量载荷：已同步则幂等忽略；未同步时
    /// 严格解析 → 整体替换镜像 → 按到达顺序重放缓冲 → 退出同步态 → 同步后清理。
    /// 非法载荷记 WARN 丢弃，不改变镜像/缓冲与未就绪状态。
    void on_rtn_logical_positions(const nlohmann::json& payload);

    /// 处理 `dztrader::FRAME_RTN_PROCESS_STATUS`：策略状态非 Running 时清除该策略全部条目；
    /// 解析失败记 WARN 忽略，Running 不动。不按 process_config 是否已知 gate。
    void on_process_status(const nlohmann::json& payload);

    /// 处理 `dztrader::FRAME_RTN_PROCESS_CONFIG` 全量配置映射：自行维护上一份策略 ID 集合；
    /// 条目从策略集消失时已同步立即清除、未同步记入待清理集合（同步后清理）；
    /// 重新出现的 ID 从待清理集合移除。
    void on_process_config(const nlohmann::json& full_map);

    /// 同步完成前为 false（消费方不得据空镜像宣称匹配）。
    [[nodiscard]] bool ready() const noexcept;
    [[nodiscard]] std::vector<platform::LogicalPositionEntry> snapshot() const;
    [[nodiscard]] std::vector<platform::LogicalPositionAggregate> aggregate() const;
    [[nodiscard]] std::size_t size() const noexcept;

private:
    /// 按当前 generation 安排一次 5 秒重试；回调触发时若已同步或 generation 已变则 no-op，
    /// 否则记 WARN、发查询并重新安排。
    void schedule_retry(std::uint64_t generation);
    /// 清除指定策略全部条目；清到条目时记 INFO。
    void clear_strategy(std::string_view strategy_id, std::string_view reason);
    /// 同步完成后的清理：先处理同步期间被移除的策略，再清除镜像中当前非 Running 策略
    /// （`process_status` 镜像查不到的策略不误清）。
    void after_sync_cleanup();

    ProcessMirror& process_mirror_;
    QuerySender query_sender_;
    RetryScheduler retry_scheduler_;
    platform::LogicalPositionStore store_;
    std::vector<platform::LogicalPositionEntry> pending_;
    /// 上一份 `RTN_PROCESS_CONFIG` 里的策略 ID 集合（`category == "strategy"`）。
    std::set<std::string> strategy_ids_;
    /// 同步期间从配置策略集消失的策略 ID，同步完成后清除。
    std::set<std::string> removed_while_syncing_;
    bool config_seen_ = false;
    bool sync_started_ = false;
    bool synced_ = false;
    std::uint64_t generation_ = 0;
};

/// 解析 `dztrader::FRAME_SET_LOGICAL_POSITION` 的 basic 帧（值拷贝，不保留 `FrameView`）。
/// `frame_size < sizeof(dztrader::FrameHeader) + sizeof(dztrader::LogicalPosition)` 时记 WARN
/// 并返回 nullopt；定长 char 字段按有界读取语义（以 NUL 或容量为界，不越界读相邻字段）。
std::optional<platform::LogicalPositionEntry> parse_logical_position_frame(
    const shm::FrameView& view);

/// 注册逻辑持仓两帧路由（须在事件监听启动前调用）：
/// - `dztrader::FRAME_SET_LOGICAL_POSITION`：`register_raw`，监听线程解析后经 `router.poster()`
///   投递 IO 线程应用；
/// - `dztrader::FRAME_RTN_LOGICAL_POSITIONS`：`register_json<nlohmann::json>`，无 instance_id。
void register_logical_position_routes(FrameRouter& router,
                                      std::shared_ptr<LogicalPositionService> service);

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_LOGICAL_POSITION_SERVICE_H_
