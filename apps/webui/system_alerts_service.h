#ifndef DZTRADER_WEBUI_SYSTEM_ALERTS_SERVICE_H_
#define DZTRADER_WEBUI_SYSTEM_ALERTS_SERVICE_H_

/**
 * @file system_alerts_service.h
 * @brief dzweb 后台评估服务：`system_alerts` 镜像域 + WS 全量广播 + 评估调度 +
 *        登录窗口检查 + 持仓匹配 + 状态跃迁消息中心（#1125 / #1126，契约 webui-ws §2.6 /
 *        ADR 0091）。
 *
 * 职责（全部在 dzweb 计算，前端只消费、不重算）：
 * - 维护固定实例 `dztraderd` 的 `system_alerts` 镜像域（进连接 `snapshot`）并广播同名 WS
 *   全量消息（`instance_id` 为空，契约 webui-ws §2.2）；**不新增 REST 端点**；
 * - 调度：触发源（见 {@link is_system_alerts_trigger_frame}）任一触发重置同一个 5 秒滑动
 *   去抖；30 秒周期兜底保证至少一次评估；启动后尽快完成首轮评估；全部在 IO 线程串行执行；
 *   时钟与定时器可注入（{@link SystemAlertsOptions}）；
 * - 每次评估产出完整替换载荷：`evaluated_at`（Unix 毫秒）/`positions_ready`/可选
 *   `positions_reason`/`checks.{md,td,stg}`/`positions`；相对最近一次已发布载荷（忽略
 *   `evaluated_at`）内容变化时才更新镜像并广播；无变化不重复广播，镜像保持最近一次已发布
 *   载荷（`snapshot` 可恢复）；
 * - 持仓匹配（#1126）：逻辑持仓镜像未就绪 → `positions_ready=false`、`positions_reason=
 *   logical_positions_not_ready`、`positions=[]`、STG unknown（不查交易库）；逻辑就绪但
 *   交易库不可读/查询失败 → `positions_ready=false`、`positions_reason=trade_db_unavailable`、
 *   `positions=[]`、STG unknown（不伪造 0 或匹配）；就绪且交易库可读 → 真实 `positions`
 *   （纯口径见 `position_matching.h`）与 `checks.stg`（逐项 issues + 聚合级别），并省略
 *   `positions_reason`；数据源只读交易库（`position_matching_source.h`，ADR 0043 不建镜像）；
 * - 状态跃迁：检查键 `md`/`td`/`stg` 的检查级别从非异常（`normal`/`unknown`/未见）变为
 *   `warn` 时，经既有 `notify_ui` 管线写一条（`source=dzweb`、`level=warning`、
 *   `popup=false`、当前 Unix 秒 `timestamp`、按《帧契约：UI 通知》文案规范的中文摘要：
 *   TD/MD 登录失败与登录未就绪按固定顺序聚合、STG 账户列表与合约总数聚合、无旧前缀与
 *   引导语），同一事件额外写一条结构化 WARN 日志（英文 `prose | k=v`，含全部 warn 级
 *   issue 细节；不写中文通知正文）；连续 `warn` 不重复，恢复后再次进入 `warn` 可再写，
 *   `unknown` 跃迁不写，不弹 toast、不改既有进程通知口径。
 *
 * 线程语义：正常运行期状态只在 IO 线程访问（`router.poster()` 投递的触发、定时器回调
 * 也经 poster 回到 IO 线程；生产主装配的调度器已包 `router.poster()`），不加锁；启动窗口
 * （`drogon::app().run()` 之前）沿用既有 `FrameRouter` 主循环兜底语义。
 */

#include "mirror_store.h"
#include "system_alerts_checks.h"
#include "ws_broadcaster.h"

#include <dztrader/core/core_data_type.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace dztrader::webui {

class FrameRouter;
class LogicalPositionService;
class ProcessMirror;
class TdAccountRegistry;

/// 5 秒滑动去抖：任一触发重置同一个去抖定时器（契约 webui-ws §2.6 / ADR 0091 决策 4）。
inline constexpr int kSystemAlertsDebounceMs = 5000;
/// 30 秒周期兜底：无触发时保证至少一次评估。
inline constexpr int kSystemAlertsFallbackMs = 30000;
/// `positions_ready=false` 原因码（短机器码，契约 webui-ws §2.6）：
/// 逻辑持仓镜像未完成启动同步（此时不查交易库）。
inline constexpr const char* kPositionsReasonLogicalNotReady = "logical_positions_not_ready";
/// `positions_ready=false` 原因码：逻辑持仓已就绪但交易库不可读/查询失败（路径未配置 /
/// 不存在 / schema 不符 / 打开失败 / 繁忙 / 查询失败）。
inline constexpr const char* kPositionsReasonTradeDbUnavailable = "trade_db_unavailable";
/// `checks.stg` 降级 issue key：逻辑持仓镜像未完成启动同步。
inline constexpr const char* kStgIssueLogicalNotReady = "stg_logical_positions_not_ready";
/// `checks.stg` 降级 issue key：交易库不可读（文本含具体原因，不伪造匹配）。
inline constexpr const char* kStgIssueTradeDbUnavailable = "stg_trade_db_unavailable";

/// 后台评估服务可注入的时钟/定时器/通知/在线账户依赖（全部可空，测试注入假实现）。
struct SystemAlertsOptions {
    /// 当前 Unix 毫秒（`evaluated_at`、通知 `timestamp`、登录窗口本地时间均由此派生）。
    /// 空 = `system_clock` 当前时间。
    using Clock = std::function<std::int64_t()>;
    /// 定时调度器：`(延迟毫秒, 到期回调)`。生产实现投到 IO 线程的 `runAfter` 并包
    /// `router.poster()`（与 `LogicalPositionService::RetryScheduler` 同款）；测试注入假实现。
    /// 空 = 不安排任何定时器。
    using TimerScheduler = std::function<void(int delay_ms, std::function<void()> on_fire)>;
    /// 消息中心通知出口：payload 交既有 `NotifyDomainService::on_notify_ui`（缓存 + WS 广播）。
    /// 空 = 不发通知（跃迁记账仍执行）。
    using NotifySink = std::function<void(const nlohmann::json& payload)>;
    /// 在线（Ready）账户集合提供者（`TdDomainService::online_accounts()`）；空 = 无集合信号。
    using OnlineAccountsProvider = std::function<std::vector<std::string>()>;
    /// 交易库绝对路径提供者（`main` 注入既有 `trade_db_path_cb`）；空或返回空串 =
    /// 交易库路径未配置（降级 `trade_db_unavailable`）。
    using TradeDbPathProvider = std::function<std::string()>;

    Clock clock;
    TimerScheduler timer;
    NotifySink notify;
    OnlineAccountsProvider online_accounts;
    TradeDbPathProvider trade_db_path;
};

/// dzweb 后台评估服务（`system_alerts` 镜像/WS、调度、登录窗口检查、跃迁通知）。
class SystemAlertsService {
public:
    /// @param mirror 共享镜像（写 `dztraderd.system_alerts`；读 `progress` / `td_status` 等）
    /// @param process_mirror 进程镜像视图（读 `auto_login` / `md_status` / `process_config`）
    /// @param td_accounts 账户注册表（TD 网关与启用账户集合）
    /// @param logical_positions 策略逻辑持仓镜像（`ready()` 判 STG 降级；`aggregate()`
    ///        提供策略净仓聚合条目）
    /// @param ws 广播薄接口（WsController 实现；`system_alerts` 消息 `instance_id` 为空）
    /// @param options 可注入时钟/定时器/通知/在线账户/交易库路径（见
    ///        {@link SystemAlertsOptions}）
    SystemAlertsService(MirrorStore& mirror,
                        ProcessMirror& process_mirror,
                        TdAccountRegistry& td_accounts,
                        LogicalPositionService& logical_positions,
                        WsBroadcaster& ws,
                        SystemAlertsOptions options = {});

    // 含引用成员，禁拷贝/移动
    SystemAlertsService(const SystemAlertsService&) = delete;
    SystemAlertsService& operator=(const SystemAlertsService&) = delete;
    SystemAlertsService(SystemAlertsService&&) = delete;
    SystemAlertsService& operator=(SystemAlertsService&&) = delete;
    ~SystemAlertsService() = default;

    /// 启动调度（幂等）：安排尽快首轮评估（0ms 定时器）与 30 秒周期兜底。
    /// 无定时器（降级/测试未注入）时为 no-op（测试可直调 {@link evaluate_now}）。
    void start();

    /// 任一触发源调用：重置同一个 5 秒滑动去抖（每次调用都会让此前安排的去抖回调失效，
    /// 到期时若期间没有新触发才执行评估）。可任意频率调用。
    void touch();

    /// 立即执行一次完整评估：产出载荷 → 内容变化时更新镜像并广播 → 检查级别跃迁写通知。
    /// 仅在 IO 线程/单线程调用（测试直接调用等价于定时器到期）。
    void evaluate_now();

    /// 最近一次已发布载荷（无则 `nullopt`；内容无变化时不更新，保持最近已发布载荷）。
    [[nodiscard]] const std::optional<nlohmann::json>& last_published() const noexcept {
        return last_published_;
    }

    /// 已执行的完整评估次数（测试/诊断用；每次 evaluate_now 递增）。
    [[nodiscard]] std::uint64_t evaluation_count() const noexcept { return evaluation_count_; }

private:
    /// 完整评估结果（用于一次评估内的发布与跃迁，避免重复计算）。
    struct Evaluation {
        nlohmann::json payload;
        SystemAlertCheck md;
        SystemAlertCheck td;
        SystemAlertCheck stg;
    };

    /// 组装一次完整评估（读取当前镜像；不改状态）。
    [[nodiscard]] Evaluation build_evaluation(std::int64_t now_ms) const;
    /// 收集 MD 网关输入（网关集合 = process_config 的 `dzmd_*` ∪ 含 auto_login/
    /// md_status/progress 域的 `dzmd_*` 实例）。
    [[nodiscard]] std::vector<MdLoginCheckInput> collect_md_inputs() const;
    /// 收集 TD 网关输入（网关集合 = process_config 的 `dztd_*` ∪ 含 auto_login/td_config
    /// 域的 `dztd_*` 实例 ∪ 注册表网关；账户 = 注册表该网关全部账户含 enabled 标记）。
    [[nodiscard]] std::vector<TdLoginCheckInput> collect_td_inputs() const;
    /// 按当前时钟组载荷（`evaluated_at` 取现在）。
    [[nodiscard]] std::int64_t now_ms() const;
    /// 安排下一次 30 秒兜底定时器（回调评估后重新安排）。
    void schedule_fallback();

    MirrorStore& mirror_;
    ProcessMirror& process_mirror_;
    TdAccountRegistry& td_accounts_;
    LogicalPositionService& logical_positions_;
    WsBroadcaster& ws_;
    SystemAlertsOptions options_;

    bool started_ = false;
    /// 去抖代数：每次 touch 递增，旧定时器回调到期时发现代数不符即 no-op。
    std::uint64_t debounce_generation_ = 0;
    /// 已执行的完整评估次数（测试/诊断用）。
    std::uint64_t evaluation_count_ = 0;
    /// 最近一次已发布载荷（内容变化才更新）。
    std::optional<nlohmann::json> last_published_;
    /// 上一轮评估的各项检查级别（未评估/未见 = 空串）；用于跃迁判定。
    std::string previous_md_level_;
    std::string previous_td_level_;
    std::string previous_stg_level_;
};

/// 判断帧类型是否为 system_alerts 评估触发源（契约 webui-ws §2.6 / ADR 0091 决策 4）：
/// - 委托/成交/持仓/资金变化：ORDER_REPORT / TRADE_REPORT / POSITION_INFO / TRADING_ACCOUNT；
/// - 账户登录状态变化：ACCOUNT_STATUS；
/// - 策略逻辑持仓变化：SET_LOGICAL_POSITION / RTN_LOGICAL_POSITIONS；
/// - 进程配置/状态变化（含策略增删启停崩溃与网关进程）：RTN_PROCESS_CONFIG /
///   RTN_PROCESS_STATUS；
/// - auto_login：RTN_AUTO_LOGIN；
/// - MD 状态变化：RTN_MD_STATUS / RTN_PROGRESS（登录就绪与失败态）；
/// - TD 状态变化：TD_RTN_CONFIG（启用账户集合）/ TD_RTN_STATUS（账户细状态）。
[[nodiscard]] bool is_system_alerts_trigger_frame(dztrader::FrameType type);

/// 在 `FrameRouter` 上挂评估触发观察者（`FrameRouter::add_observer`）：
/// 不替换/不覆盖既有每帧唯一 handler（单 handler 帧路由不变），仅追加只读观察者；
/// 收到触发帧后经 `router.poster()` 投递到 IO 线程调用 `service->touch()`。
/// 须在事件监听启动前调用；`service` 生命周期须覆盖监听线程与 IO 循环。
void register_system_alerts_triggers(FrameRouter& router,
                                     std::shared_ptr<SystemAlertsService> service);

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_SYSTEM_ALERTS_SERVICE_H_
