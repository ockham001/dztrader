#ifndef DZTRADER_MASTER_SHM_MANAGER_H_
#define DZTRADER_MASTER_SHM_MANAGER_H_

/**
 * @file shm_manager.h
 * @brief 共享内存元数据管理。
 *
 * 创建 ChannelMeta 文件，管理订阅者列表（仅 master 写入），
 * 处理旧页面文件的定期清理，读写 event channel 控制帧。
 */

#include "config.h"
#include "process_config.h"

#include <dztrader/platform/log_config.h>
#include <dztrader/platform/logical_position.h>
#include <dztrader/platform/notify_ui.h>
#include <dztrader/platform/process.h>
#include <dztrader/platform/shm_config.h>
#include <dztrader/platform/strategy_io.h>
#include <dztrader/platform/strategy_register.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/named_semaphore.h>
#include <dztrader/shm/page_cleaner.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>

#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace dztrader::master {

class ProcessSupervisor;  // 前向声明, 避免 .h 循环 include
class StrategyIoWriter;   // 前向声明, 避免 .h 循环 include

/// md 通道运行态类别 (生命周期状态机, 契约 shm):
/// - Running: 行情进程运行中, meta 句柄持有, ready 由 NOTIFY_MD_STARTED 置位
/// - Stopped: 行情进程停止/崩溃待重启, 保留 meta 句柄与 readers 表
///   (PageCleaner 继续覆盖; 策略 reader 不关闭)
/// - Tombstone: 源已被 Remove (配置已删), 保留 meta 句柄与 readers 表,
///   文件不删除, 仅供 PageCleaner 清理旧页与同源重加复用
enum class MdChannelStatus : uint8_t {
    Running,
    Stopped,
    Tombstone,
};

/// md 通道运行态: 元数据句柄 + 生命周期状态 + 最近 page_size。
/// meta 在 Running/Stopped/Tombstone 下均持有 (契约: 停止/删除不清空 readers 表,
/// 仅物理清理 / page_size 重置时才 clear_readers 并释放)。
/// ready = 行情进程已广播 NOTIFY_MD_STARTED (通道就绪, 可接受读者接入)。
/// last_page_size 记录最近一次生效的通道 page_size, 供 tombstone/停止复用比较
/// (不能只重读 <source>.json, Remove 后文件缺失默认值会误判为变更)。
struct MdChannelState {
    std::shared_ptr<shm::ChannelMeta> meta;
    MdChannelStatus status = MdChannelStatus::Stopped;
    bool ready = false;
    uint64_t last_page_size = 0;
};

class ShmManager {
public:
    // ===== 生命周期与通道创建 =====
    /// 显式构造: 创建事件通道 + writer/reader/cleaner + 信号量, 失败抛异常 (RAII)
    /// log_config_ 在构造函数体内从 cfg_path 的 "log" section 加载 (失败用默认值自愈)
    /// shm_global: SHM 全局参数 (meta_file_size,启动后不变)
    /// cfg_path: dztraderd.json 路径 (用于 SET_LOG_CONFIG/SET_EVENT_SHM_CONFIG 持久化)
    /// cleanup_policy: 旧页清理策略 (event + 全部 md 通道共用, 双 0 不清理;
    /// 默认与旧硬编码行为一致 200/24)
    /// name: 进程名 (与 exe stem 一致, 默认 "dztraderd")
    ShmManager(const ShmGlobalConfig& shm_global,
               const std::filesystem::path& cfg_path,
               shm::CleanupPolicy cleanup_policy = shm::CleanupPolicy{.max_page_count = 200,
                                                                      .max_page_age_hours = 24},
               std::string name = "dztraderd");

    ~ShmManager() = default;

    ShmManager(const ShmManager&) = delete;
    ShmManager& operator=(const ShmManager&) = delete;
    ShmManager(ShmManager&&) = delete;
    ShmManager& operator=(ShmManager&&) = delete;

    /// 创建 md 通道元数据 (启动每个 md 进程前调用), 按 MdChannelState 状态分派:
    /// - Running (meta 持有): 幂等返回, 不重建;
    /// - Stopped/Tombstone 且 page_size 与 last_page_size 一致: 复用既有 meta 与
    ///   readers 表 (不清空, 契约 4.3);
    /// - Stopped/Tombstone 且 page_size 变更: 存在运行中绑定策略则抛异常拒绝
    ///   (契约 4.8, 错误信息列出策略 ID); 否则释放旧 meta 后 open_or_create 重置
    ///   页文件 + clear_readers (全量 clear 时机 2);
    /// - 本进程首次打开 (冷启动): clear_readers 清除上次运行残留 (时机 1)。
    /// page_size 按优先级: read_md_page_size(source_name) -> kDefaultMdPageSize
    /// (新协议不再有 UI 透传的 page_size_override)。
    /// 策略读者由 supervisor 在 spawn 前 pre_register_strategy_reader 预注册
    /// (策略 SDK 不再发 1013)。launch_child 之后应调用
    /// notify_md_channel_subscriber_update 通知行情进程刷新 spi_.writer_ 缓存。
    void create_md_channel(std::string_view source_name);

    /// 关闭 md 通道 (行情进程停止的后果, dztraderd 架构): 复位就绪标志 + 标记
    /// Stopped。不清空读者列表、不释放元数据句柄、不触碰数据文件/读取位置/
    /// page_size (策略 reader 与进程同生命周期, PageCleaner 仍需遍历该通道)。
    /// 条目保留在 md_channels_ 表示通道已配置。
    /// 由 ProcessSupervisor::on_child_exit 在 md 进程退出时调用。
    void close_md_channel(std::string_view source_name);

    /// 标记 md 通道为 tombstone (Remove 流程, 配置已删): 不删文件、不清空
    /// readers 表、不释放 meta 句柄, 仅供 PageCleaner 继续清理旧页与同源重加复用。
    /// 与 destroy_md_channel 区分: tombstone 保留文件, destroy 物理删除。
    void tombstone_md_channel(std::string_view source_name);

    /// 标记 md 通道就绪 (收到行情进程 NOTIFY_MD_STARTED 广播时调用)。
    /// 未知通道或已物理销毁通道忽略。就绪后回调 supervisor 启动该源 pending 策略。
    void mark_md_channel_ready(std::string_view source_name);

    /// 查询 md 通道状态 (供 supervisor 编排 page_size 校验/pending 启动)。
    /// 未配置返回 nullptr。
    [[nodiscard]] const MdChannelState* md_channel_state(std::string_view source_name) const;

    /// 彻底移除 md 通道 (Remove 流程, 配置已删, 永不再用): 清空读者列表 +
    /// 释放元数据句柄 + 删除通道目录 (meta.dat + 页文件) + 删除 md_channels_ 条目。
    /// 与 close_md_channel 区分: close 是停止后果保留文件待重启复用, destroy 是移除彻底删除。
    /// 删除失败 (如 Windows 文件占用) 记录告警不崩溃, 仅当同源被重新添加时重建并恢复清理。
    /// 由 ProcessSupervisor 在 Remove 流程 (on_child_exit remove 分支 /
    /// notify_removed_for_inactive) 对 md 进程调用。幂等: 条目不存在时仍尝试删除
    /// 残留目录 (进程未运行即移除场景), 重复调用安全无副作用。
    void destroy_md_channel(std::string_view source_name);

    /// 注入 ProcessSupervisor 引用 (用于 PROCESS_CONTROL 帧调用启停)
    void set_supervisor(ProcessSupervisor* supervisor);

    /// 释放所有映射（master 关闭时调用）。
    void release_all();

    /// 注入策略 I/O 写线程（master 启动期建库成功后调用；可空 = 策略库降级启动，
    /// 收到 OUTPUT_UI / UI_INPUT 帧时安全忽略）。release_all 在已注入时先做最终排空
    /// 并限时 flush 写队列，再取消清理定时器、停止写线程/关闭策略库，最后停事件线程/
    /// 释放 SHM（契约 strategy「停机与重启缺口」）。
    void set_strategy_io_writer(StrategyIoWriter* writer);

    /// 启动策略 I/O 清理维护定时器（低频维护，只向写线程投递清理命令；必须在
    /// io_context::run() 之前调用）。间隔使用当前生效的 cleanup_interval_sec；
    /// 未注入写线程时不启动（策略库降级启动保持既有行为）。
    void start_strategy_cleanup(boost::asio::io_context& ioc);

    /// 立即以当前生效配置向写线程投递一轮清理（定时器与测试触发共用；不执行 SQLite）。
    /// @return true = 已投递；false = 未注入写线程
    bool run_strategy_cleanup_once();

    /// 清理维护定时器当前是否处于已启动状态（停机 cancel+reset 后为 false）。
    [[nodiscard]] bool strategy_cleanup_timer_active() const {
        return strategy_cleanup_timer_ != nullptr;
    }

    // ===== 周期任务与事件监听 =====
    /// 启动周期任务：60s PageCleaner 清理 + event channel 信号量监听线程。
    /// 必须在 io_context::run() 之前调用。
    void start_periodic_tasks(boost::asio::io_context& ioc);

    /// 启动 event 通道维护周期任务
    /// 周期: event_shm_config_.check_interval_min 分钟
    /// 每次执行:
    ///   1. event_writer_.prefetch_pages(check_pages) - master 自己写的页预热
    ///   2. event_writer_.prefetch_for_bytes(check_bytes) - 按字节预热
    ///   3. cleaner_->cleanup() + md 通道 cleanup - 清理旧页
    ///   4. 广播 dztrader::FRAME_PRELOAD_EVENT_SHM (通知子进程预加载 event 通道)
    void start_event_shm_maintenance(boost::asio::io_context& ioc);

    /// 重新调度 event 通道维护任务 (check_interval_min 变化时调用)
    /// 不使用 cancel+wait 模式 (recycle 的 if(ec)return 会终止链), 手动重启 recycle lambda
    void reschedule_event_shm_maintenance();

    /// preload_points 时间点检查 (每分钟触发, 匹配 HH:MM 时执行额外预加载 + 广播)
    void on_event_preload_points_tick();

    /// event 通道维护 tick 实际执行体 (供 start/reschedule 共用, 避免 DRY 违规)
    void run_event_maintenance_tick();

    /// 停止 event channel 信号量监听线程（master 退出前调用）。
    void stop_event_thread();

    /// 定期清理旧页面文件（由 cleanup_timer_ 60s 触发，也可手动调）。
    void cleanup_old_pages();

    // ===== SHM 帧处理 =====
    /// 排空 event channel：批量读取已到达的帧并逐个处理（由信号量唤醒，非轮询）。
    void drain_event_channel();

    /// 处理一个 SHM 帧 (dispatch 到对应的 case)。
    /// 与 dzmd_ctp 的 MdApi::handle_frame 签名一致。
    void handle_frame(const std::byte* frame);

    /// 读取指定行情源的 page_size (从 <source_name>.json 的 shm.page_size_mb 字段)
    /// 若文件不存在、字段缺失、类型非法或值 <1, 返回 kDefaultMdPageSize
    /// (1024MB, 与 MdShmConfig 默认值一致)
    /// 若文件存在但解析失败 (malformed json), 返回 nullopt 表示失败
    /// (失败路径 C: 调用方应据此发 notify_ui 并阻止 spawn)
    std::optional<uint64_t> read_md_page_size(const std::string& source_name);

    // ===== 配置上报与进程状态 =====
    /// 推送当前日志配置 (RTN_LOG_CONFIG)
    void report_log_config();

    /// 推送当前 SHM 配置 (RTN_EVENT_SHM_CONFIG, 推送完整 EventShmConfig)
    void report_shm_config();

    /// 推送当前策略控制台保留配置 (RTN_STRATEGY_CONSOLE_CONFIG, 无 instance_id)
    void report_strategy_console_config();

    /// 推送全量策略逻辑持仓镜像 (dztrader::FRAME_RTN_LOGICAL_POSITIONS, 无 instance_id, JSON ext
    /// 帧, 契约 strategy「策略逻辑持仓镜像与同步」): 仅非零条目, 按 (strategy_id, account_id,
    /// instrument_id) 升序, 空镜像 {"positions":[]}。启动初始化与 QUERY_FULL_SNAPSHOT 响应
    /// 经 report_full_snapshot() 调用; 不随 SET_LOGICAL_POSITION 增量逐条写出 (master 不重播)。
    void report_logical_positions();

    /// 清除指定策略的全部逻辑持仓镜像条目 (契约 strategy「策略逻辑持仓镜像与同步」:
    /// 策略进程停止/崩溃/移除时清除该策略全部条目)。由 ProcessSupervisor 在子进程退出与
    /// 未运行移除兜底路径调用; 无条目时为 no-op。
    void clear_logical_positions(std::string_view strategy_id);

    /// 上报完整快照: 推送 master 自己的配置 (RTN_LOG_CONFIG + RTN_EVENT_SHM_CONFIG
    /// + RTN_STRATEGY_CONSOLE_CONFIG + RTN_LOGICAL_POSITIONS)
    /// + 遍历 supervisor_ 推送所有子进程的 ProcessStatus。
    /// 由 main.cpp 启动时和 dztrader::FRAME_QUERY_FULL_SNAPSHOT 帧触发。
    /// 与 mdctp 的 report_full_snapshot() 形成命名一致性。
    void report_full_snapshot();

    /// 写 PROCESS_STATUS 扩展帧 dztrader::FRAME_RTN_PROCESS_STATUS, 无 instance_id) 到 event
    /// channel + notify subscribers。 master 在子进程状态变化时调用
    /// (launch_child/on_child_exit/stop_single_child)。
    void write_process_status(const platform::ProcessStatus& status);

    /// td 网关退出兜底 (ADR 0058): 对镜像内该网关账户集逐账户写 Offline (gateway_name 空串 =
    /// 平台生成帧), 推完即清镜像 (镜像 = 运行中网关当前管理的账户集, td 退出后 2115 查询走
    /// master 兜底; 由 ProcessSupervisor::on_child_exit GatewayTd 分支与 remove 流程统一调用)
    void notify_td_stopped(std::string_view gateway_name);
    /// 删除该网关的账户镜像条目 (notify_td_stopped 内部调用; 公开保留供方法级测试)
    void forget_td_accounts(std::string_view gateway_name);

    /// 进程配置存储（只读访问：display_name 真相源，契约 process）
    [[nodiscard]] const ProcessConfigStore& process_config_store() const {
        return *process_config_store_;
    }
    /// 某进程当前配置中的 display_name（缺省空串；未注册返回空串）
    [[nodiscard]] std::string display_name_of(const std::string& name) const;

    /// 向 event channel 写 SHUTDOWN 帧（instance_id=target，仅匹配的进程执行）。
    void send_shutdown(std::string_view target);

    // ===== 订阅者管理 =====
    /// 通过事件通道发 UPDATE_SHM_MD_SUBSCRIBER 帧 instance_id=source_name，
    /// 通知行情进程（dzmd_ctp）刷新行情通道 writer 缓存的订阅者列表。
    /// 行情进程收到 instance_id=name_ 的帧后，调用 spi_.refresh_subscribers()（内部加自旋锁）。
    void notify_md_channel_subscriber_update(std::string_view source_name);

    /// 更新订阅者列表（仅 master 写入）。
    void update_subscribers(std::string_view channel_name,
                            const std::vector<std::string>& subscribers);

    /// 通知子进程更新订阅者列表（通过事件通道写 UPDATE_SHM_EVENT_SUBSCRIBER 帧 + notify）。
    void notify_subscriber_update();

    /// 注册子进程订阅者：add_reader + 写 UPDATE_SHM_EVENT_SUBSCRIBER 帧 + notify。
    /// name 为已构造好的订阅者名（如 "dzweb"、"stg.my_strat"，无 pid 后缀，
    /// 与子进程自身的 reader/信号量名一致，见 make_subscriber_name）。
    void register_subscriber(const std::string& name, uint64_t pid);

    /// 注销子进程订阅者：remove_reader + 写 UPDATE_SHM_EVENT_SUBSCRIBER 帧 + notify。
    /// name 为已构造好的订阅者名（如 "dzweb"、"stg.my_strat"，无 pid 后缀）。
    void unregister_subscriber(const std::string& name);

    /// 兜底清理订阅者：仅调 event_meta_->remove_reader + try/catch，
    /// **不通知子进程**（子进程已不运行，无需通知）。
    /// 与 unregister_subscriber 的差异：unregister_subscriber 是正常注销路径，
    /// 会通知子进程刷新订阅者缓存；remove_reader 是兜底清理路径。
    /// 由 ProcessSupervisor::notify_removed_for_inactive 调用。
    void remove_reader(std::string_view name);

    // ===== 行情通道读者注册（帧
    // dztrader::FRAME_REQUEST_MD_READER_REGISTER/dztrader::FRAME_REQUEST_MD_READER_UNREGISTER,
    // 任意已注册进程发起, master 持权） =====
    /// 处理 dztrader::FRAME_REQUEST_MD_READER_REGISTER：校验 subscriber 为已注册进程
    /// （任意类别，不限策略，契约 shm）与通道三条件（已配置 / 行情进程运行 /
    /// 已就绪），通过后 add_reader + 广播 UPDATE + 回 RTN_MD_READER_REGISTER(1015)
    /// 成功；失败回 RTN ok=false 且 message 必填。
    void handle_md_reader_register(const shm::FrameView& view);

    /// 处理 dztrader::FRAME_REQUEST_MD_READER_UNREGISTER：同身份校验，remove_reader
    /// （幂等）+ 广播 UPDATE + 回 RTN_MD_READER_UNREGISTER(1016)；
    /// 通道不存在/已关闭时幂等成功。
    void handle_md_reader_unregister(const shm::FrameView& view);

    /// 从全部 md 通道注销指定读者并通知对应 md 进程刷新缓存。
    /// 子进程退出时由 ProcessSupervisor::on_child_exit 调用（幂等，key 不存在为 no-op）。
    void remove_reader_from_all_md_channels(const std::string& sub_name);

    /// 重置订阅者列表：clear_readers + add_reader(master 自己) + 写 UPDATE_SHM_EVENT_SUBSCRIBER
    /// 帧。 在 master 启动创建事件通道后调用。
    void reset_subscribers();

    // ===== 访问器 =====
    /// 返回 dztraderd.json 路径 (供 ProcessSupervisor 在 on_child_exit 中
    /// 调用 remove_gateway_section 使用, 避免重复传递)
    const std::filesystem::path& config_path() const { return config_path_; }

    /// 返回 event channel writer 引用 (供 ProcessSupervisor 直接调用 frame_writer 函数)
    shm::MultiWriter& event_writer() { return event_writer_; }

    /// 返回进程名 (供 ProcessSupervisor 构造 NotifyUi 时作为 source)
    const std::string& name() const { return name_; }

    /// md 通道默认 page size (子进程配置缺失时使用, 与 MdShmConfig 默认值一致)
    static constexpr uint64_t kDefaultMdPageSize = 1024 * 1024 * 1024;

private:
    // ===== 帧分发私有方法 (handle_frame 拆分) =====
    void handle_process_control(const shm::FrameView& view);
    void handle_process_start(const platform::ProcessControlReq& req);
    void handle_process_stop(const platform::ProcessControlReq& req);
    void handle_process_remove(const platform::ProcessControlReq& req);
    void handle_set_process_config(const shm::FrameView& view);
    /// dztrader::FRAME_REQUEST_STRATEGY_REGISTER 处理（无 instance_id，第一层）。
    /// 校验策略条目、重名检查、registry+store 注册、按序推配置/状态/结果帧；
    /// 失败只回 RTN_STRATEGY_REGISTER ok=false，无其他副作用。
    void handle_strategy_register(const shm::FrameView& view);
    /// dztrader::FRAME_OUTPUT_UI / dztrader::FRAME_UI_INPUT 处理（第一层，按扩展头 data_size
    /// 取载荷； 校验边界后整段 UTF-8 清洗并纯内存入队，不在此线程执行 SQLite）。
    void handle_strategy_io_frame(const shm::FrameView& view);
    /// dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG 处理（无 instance_id，第一层）：
    /// 校验全量四字段 → 原子持久化 → 更新内存 + 重排清理定时器 → 回全量新值；
    /// 非法/持久化失败 → 旧值保留 + 日志 + NOTIFY_UI 错误 + 回全量旧值。
    void handle_set_strategy_console_config(const shm::FrameView& view);

    /// 按当前生效 cleanup_interval_sec 重排清理定时器（SET 成功后立即生效于下一次触发）。
    void reschedule_strategy_cleanup();

    /// 策略条目校验上下文（md_source 查询经 supervisor registry；configs_dir=系统配置目录）
    [[nodiscard]] platform::StrategyEntryContext strategy_entry_context() const;

    // ===== 账户状态镜像 (契约 account-status: master 兜底职责) =====
    void handle_account_status(const std::byte* frame);
    void handle_query_account_status(const std::byte* frame);
    /// dztrader::FRAME_SET_LOGICAL_POSITION 处理 (basic 帧, 无 instance_id, 第一层):
    /// 校验长度与 strategy_id, 按共享纯逻辑更新策略逻辑持仓镜像; 不写任何重播增量帧
    /// (契约 strategy「策略逻辑持仓镜像与同步」)。
    void handle_logical_position_frame(const std::byte* frame);
    /// dztrader::FRAME_ACCOUNT_STATUS payload -> 独立缓冲 (帧指针在下一次 next_frame 后失效,
    /// 不外借) td 网关名 -> 该网关管理的账户集 (dztrader::FRAME_ACCOUNT_STATUS 非空 gateway_name
    /// 帧喂入; gateway_name="" = 平台生成帧 (查询兜底/退出代推), 整帧不入镜像)
    std::unordered_map<std::string, std::set<std::string>> td_account_mirror_;

    /// master 策略逻辑持仓镜像 (唯一权威, 供 dztrader::FRAME_RTN_LOGICAL_POSITIONS 全量回帧;
    /// 不持久化、无心跳; 策略进程停止/崩溃/移除时按策略清除全部条目)
    platform::LogicalPositionStore logical_positions_;

    // ===== 配置状态 (声明在最前, 构造函数初始化列表先执行) =====
    /// 全局 meta 文件大小 (所有通道共用,启动后不变)
    uint64_t meta_file_size_ = 1 * 1024 * 1024;

    /// 旧页清理策略 (全局统一, event + 全部 md 通道共用; 双 0 不清理)
    shm::CleanupPolicy cleanup_policy_{};

    /// 不可变: event 通道 page size (字节,从 event_shm_config_.page_size_mb 换算,启动后不变)
    uint64_t event_page_size_ = 32 * 1024 * 1024;

    /// ProcessSupervisor 指针 (set_supervisor 注入, 可空)
    ProcessSupervisor* supervisor_ = nullptr;

    /// 策略 I/O 写线程指针 (set_strategy_io_writer 注入, 可空; 不持有所有权)
    StrategyIoWriter* strategy_io_writer_ = nullptr;

    /// 进程名 (与 exe stem 一致, 替代硬编码 "dztraderd")
    std::string name_;

    /// dztraderd.json 路径 (init 时保存, 用于 PROCESS_CONTROL start/stop 时
    /// 调 write_gateway_section / remove_gateway_section 持久化网关声明)
    std::filesystem::path config_path_;

    // ===== SHM 基础设施 =====
    // 声明顺序 = 析构逆序 = 依赖顺序 (writer/reader/cleaner 依赖 event_meta_)
    std::shared_ptr<shm::ChannelMeta> event_meta_;
    std::unordered_map<std::string, MdChannelState> md_channels_;

    // event channel 读写器 (RAII: 构造函数初始化列表创建, 析构自动释放)
    shm::MultiWriter event_writer_;
    shm::Reader event_reader_;
    std::unique_ptr<shm::PageCleaner> cleaner_;

    // ===== 日志配置 (依赖 event_writer_, 必须在其后声明; C++ 按声明顺序初始化) =====
    /// master 自己的日志配置 (SET_LOG_CONFIG 时更新 + 应用, RTN_LOG_CONFIG 时上报)
    dztrader::platform::LogConfig log_config_;

    /// UI 通知发送器 (依赖 name_ + event_writer_, 必须在其后声明)
    dztrader::platform::NotifyUi notify_ui_;

    // ===== event 通道 SHM 配置 (依赖 event_writer_/config_path_, 必须在其后声明) =====
    /// event 通道 SHM 配置 (SET_EVENT_SHM_CONFIG 时更新可变字段,page_size_mb 不可变)
    /// RTN 无 instance_id (契约 shm：事件通道帧头无 instance_id)
    dztrader::platform::EventShmConfig event_shm_config_;

    /// 策略控制台保留配置 (启动期加载/自愈; SET_STRATEGY_CONSOLE_CONFIG 更新; RTN 与清理使用)
    dztrader::platform::StrategyConsoleConfig strategy_console_config_;

    // ===== 进程配置存储 (依赖 event_writer_/config_path_/supervisor_, 必须在其后声明) =====
    /// 进程配置存储 (SET_PROCESS_CONFIG/RTN 处理 + dztraderd.json 持久化, 构造体内 emplace)
    std::optional<ProcessConfigStore> process_config_store_;

    /// 进程配置持久化回调：full 为 null 删除条目；否则按 category 写 dztraderd.json 段
    void persist_process_config(const std::string& name, const nlohmann::json& full);
    /// 进程配置应用回调：full 为 null 移除 registry 条目；否则以全量配置更新
    /// ProcessEntry 内存（字段规则集中实现在 ProcessRegistry::update_entry）
    void apply_process_config(const std::string& name, const nlohmann::json& full);
    /// 从 registry entries 构建全量配置 map：非策略 {args,env,restart,display_name?}；
    /// 策略输出 category/exe/kind/work_dir/md_source/enabled 等全量字段，不输出 display_name
    [[nodiscard]] nlohmann::json build_initial_config_map() const;
    /// 动态注册网关进程（PROCESS_CONTROL start 未注册目标扫描命中, 契约 process 修订）:
    /// registry 注册（persist 依赖 find_registry_entry 取 category）→ store 注册
    /// （persist 写 dztraderd.json + apply 更新 registry + 写镜像）。失败抛异常,
    /// 调用方按 StartFailed 处理。本方法不发 RTN。
    void register_dynamic_gateway(const ProcessEntry& scanned);

    // ===== 定时器与调度 =====
    std::unique_ptr<boost::asio::steady_timer> cleanup_timer_;
    boost::asio::io_context* ioc_ = nullptr;

    /// event 通道维护定时器 (周期: event_shm_config_.check_interval_min 分钟)
    std::unique_ptr<boost::asio::steady_timer> event_maintenance_timer_;

    /// preload_points 检查定时器 (每分钟触发, 检查是否匹配 HH:MM)
    std::unique_ptr<boost::asio::steady_timer> preload_points_timer_;

    /// 策略 I/O 清理维护定时器 (周期: strategy_console_config_.cleanup_interval_sec,
    /// 只向写线程投递清理命令; 停机时在 flush 之后、停止写线程之前取消)
    std::unique_ptr<boost::asio::steady_timer> strategy_cleanup_timer_;

    // ===== 事件监听线程 =====
    // event channel 信号量监听（事件驱动，非轮询）
    // event_sem_ 名 = "dztraderd.<pid>"，与 reset_subscribers 中注册的订阅者名一致，
    // writer notify_subscribers 时被唤醒
    shm::NamedSemaphore event_sem_;
    std::thread event_thread_;
    std::atomic<bool> stop_flag_{false};
};

}  // namespace dztrader::master

#endif  // DZTRADER_MASTER_SHM_MANAGER_H_
