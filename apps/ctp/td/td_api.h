#ifndef DZTRADER_CTP_TD_API_H_
#define DZTRADER_CTP_TD_API_H_

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <magic_enum/magic_enum.hpp>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <dztrader/core/exception.h>
#include <dztrader/core/timer_queue.h>
#include <dztrader/platform/log_config.h>
#include <dztrader/platform/auto_login.h>
#include <dztrader/platform/notify_ui.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/order_id_meta.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>
#include <dztrader/structs.h>

#include "td/td_events.h"
#include "common/trading_calendar.h"
#include "td/td_account_session.h"
#include "td/td_api_pure.h"
#include "td/td_config.h"
#include "td/td_day_load.h"
#include "td/td_persist_writer.h"
#include "td/td_state.h"
#include "td/td_status_publish.h"
#include "td/td_trading_rules.h"

namespace dztrader::ctp {

// 纯函数声明唯一源是 td_api_pure.h（无 CTP 依赖，供单元测试直接编译；见该头注释）。
// 本头只 include 而不再重复声明，避免「与 td_api.h 中声明一致」的多处手工同步（#465）。

/// TdApi: CTP 交易网关进程级编排器 (设计 §1.1 多账户路由, §6.3 主循环)。
///
/// 职责:
/// - 管理多个 AccountSession (每账户一个, sessions_ map)
/// - 主循环: 处理 SHM 帧 + SPI 事件 (MPMC) + 定时器 + 信号量 wait
/// - 帧路由: basic 广播帧 (TD_ORDER_REQ 等) + 进程级 instance_id 帧 (TD_CONNECT 等)
/// - 事件 dispatch: 按 Field.account_id 路由到对应 AccountSession::on_*
/// - 配置热更新 (op-based, 副本 + 回滚): td/log 两 section
/// - 健康度广播 (per-account TdHealth 翻转检测)
/// - 自动调度 (登录/登出时间表, 复用 trading_calendar); 登录时刻对失败态会话自动执行
///   「先登出、再登录」两段式恢复 (#791); 柜台锁号后停止自动重试 (#791)
/// - 事件通道预加载 (被动, 响应 master 的 PRELOAD_EVENT_SHM 广播, 与 md 端一致)
/// - 优雅退出 (信号 / SHUTDOWN 帧)
///
/// 线程模型 (设计 §1.2):
/// - 主线程: run() 主循环, 处理帧/事件/定时器
/// - SPI 线程 (每账户 1 个 CTP 工作线程): 仅 push 事件到 event_queue_ (MPMC)
/// - PersistWriter 线程 ×2: 交易/行情各一条独立 SQLite 写入线程 (由两个写入者拥有,
///   #643 / ADR 0073 决策 6; 队列/连接/线程互不共享)
/// - 共享数据: event_writer_/reader_ (主线程), sessions_ 中各 AccountSession 的 writer 引用主线程的
/// event_writer_
///
/// 生命周期:
/// - 构造: 初始化 SHM reader/writer + OrderIdMeta + 两个 PersistWriter, 不连接 CTP
/// - run(): 首次调用时初始化 (started_ 标志) + 主循环, 直到 running_=false 或异常
/// - 析构: disconnect 所有 AccountSession + stop 两个 PersistWriter + drain 事件队列
///
/// 与 MdApi 的关键差异:
/// - 多账户: sessions_ map 持有多个 AccountSession (MdApi 单账户, 直接持有 api_/spi_)
/// - MPMC 事件队列: 多账户 SPI 线程共享 event_queue_ (MdApi 用 SPSC)
/// - 持有两个 PersistWriter (交易/行情) + OrderIdMeta (MdApi 无持久化/订单 ID)
/// - dispatch 路由到 AccountSession::on_* (MdApi dispatch 到自身 on_*)
class TdApi {
public:
    /// 构造 TdApi。
    /// @param name 网关名 (= exe_stem, 如 "dztd_ctp")
    /// @param shm_dir 事件通道 SHM 目录 (master 已创建, open_only)
    /// @param event_meta 事件通道 meta (与 master 共享)
    /// @param event_queue SPI 线程 -> 主线程的事件队列 (MPMC, 多账户共享)
    /// @param flow_dir CTP 流文件目录根 (每账户子目录 flow_dir/<account_id>/)
    /// @param reader_name 订阅者名 (与 master make_subscriber_name 一致)
    /// @param cfg_path dztd_ctp.json 路径 (用于构造 log_config_, 加载 log section)
    TdApi(std::string name,
          std::filesystem::path shm_dir,
          std::shared_ptr<shm::ChannelMeta> event_meta,
          TdMpmcQueuePtr event_queue,
          std::filesystem::path flow_dir,
          std::string reader_name,
          std::filesystem::path cfg_path);

    TdApi(const TdApi&) = delete;
    TdApi& operator=(const TdApi&) = delete;
    TdApi(TdApi&&) = delete;
    TdApi& operator=(TdApi&&) = delete;

    /// 析构: disconnect 所有 AccountSession + stop PersistWriter + drain 事件队列。
    /// AccountSession 析构内部处理 RegisterSpi(nullptr) + Release。
    ~TdApi();

    /// 主循环入口。首次调用时执行初始化 (started_ 标志), 之后循环处理帧/事件/定时器,
    /// 直到收到 dztrader::FRAME_SHUTDOWN / 外部信号 / 异常。阻塞调用。
    void run();

    /// 设置 td 配置, 必须在 run() 前调用
    /// (log_config_/auto_login_config_ 在构造函数中已加载, 不再由 set_configs 传入)
    void set_configs(TdConfig td_cfg);

    /// 设置 --recover 标志: 启动时若在会话区间内则对所有 enabled 账户补登
    void set_recover(bool r) { recover_ = r; }

    /// 设置外部 shutdown 标志指针 (由共享进程壳信号处理器置位)。
    /// 必须在 run() 前调用。
    void set_external_shutdown_flag(std::atomic<bool>* flag) { external_shutdown_flag_ = flag; }

private:
    // === 主循环 ===
    /// 处理一个 SHM 帧 (分两层: basic 帧 (广播控制帧 + TD_ORDER_REQ/CANCEL_REQ 按 payload
    /// account_id 路由) / 含 instance_id 帧检查 instance_id == name_ (进程级, 总则 §5))
    void handle_frame(const std::byte* frame);
    /// 实际帧分发逻辑 (由 handle_frame 调用, 异常由外层兜底)
    void handle_frame_inner(const std::byte* frame);
    /// 从事件队列取出一个 TdEvent, 按 TdEventType dispatch 到对应 AccountSession on_* 方法
    void process_event(TdEvent& event);
    /// 模板 dispatch: 类型擦除后按 rsp->account_id 路由到 AccountSession handler, 异常不传播
    /// (仅记日志)。 handler 是 AccountSession 的 on_*(const T&) 方法。rsp 为 nullptr 时跳过。
    template <typename T>
    void dispatch(TdEvent& event, void (AccountSession::*handler)(const T&));
    /// 处理 OnFrontConnected / OnFrontDisconnected 事件 (不能用 dispatch<T> 模板,
    /// 因 AccountSession::on_front_connected / on_front_disconnected 签名非 const T&).
    /// 从 td 版本 Field 提取 account_id, find_session 后调用对应 on_front_* 方法。
    /// session 为 null / 异常时记日志 + 释放 data (不传播异常)。
    void handle_front_event(TdEvent& event);
    /// 析构时清理队列残留事件, 防止 shutdown 与 SPI 回调竞态导致泄漏。
    /// 不调用 handler (进程即将退出), 仅按 TdEventType 释放 data。
    void drain_event_queue();
    /// 优雅退出: running_=false + disconnect 所有 AccountSession + stop PersistWriter + 保存配置
    void handle_shutdown();

    // === 账户管理 ===
    /// 处理 TD_CONNECT 帧: 解析 account_id, 查 config_.accounts 找配置, 构造 AccountSession 并
    /// open()
    void connect_account(const shm::FrameView& view);
    /// 处理 TD_DISCONNECT 帧: 解析 account_id, 调用 session->disconnect()
    void disconnect_account(const shm::FrameView& view);
    /// 按 account_id 直接连接 (TD_CONNECT 帧路径 + 自动调度 / try_recover_login 共用)。
    /// 查 config_.accounts -> 构造 AccountSession -> open()。异常不传播 (仅记日志)。
    /// @param user_initiated 用户经 dzweb 发起 (true) 时前置条件拒绝会额外发 NOTIFY_UI 错误
    ///        通知（ADR 0080 起默认只进消息中心）; 自动调度 / --recover 补登 (false) 只记
    ///        日志, 避免非用户动作刷消息中心 (对齐 md)。
    void connect_account_by_id(const std::string& account_id, bool user_initiated = false);
    /// 按 account_id 直接断开 (TD_DISCONNECT 帧路径 + 自动调度共用)。
    /// find_session -> disconnect() -> erase。无 session 时 no-op。
    void disconnect_account_by_id(const std::string& account_id);
    /// 处理 TD_ORDER_REQ 帧 (契约 td-order: basic 广播帧): 解析 payload dztrader::OrderReq,
    /// 按 account_id 归属过滤后 find_session + place_order
    void on_order_req(const shm::FrameView& view);
    /// 处理 TD_ORDER_CANCEL_REQ 帧 (契约 td-order: basic 广播帧): 解析 payload
    /// dztrader::OrderCancelReq (order_id + account_id), 按 account_id 归属过滤后 find_session +
    /// cancel_order
    void on_cancel_req(const shm::FrameView& view);
    /// 处理 TD_REFRESH_REQ 帧（契约 td-refresh: JSON ext 帧、无 instance_id）：
    /// 按 payload `account_id` 归属过滤，对 Ready 会话置脏一次（不保证立即发送）。
    void handle_refresh_req(const shm::FrameView& view);
    /// 处理 TD_BATCH_CANCEL_REQ 帧（契约 td-order「批量撤单」: JSON ext 帧、无 instance_id）。
    ///
    /// 按 payload `account_id` 归属过滤后调 `AccountSession::cancel_orders_batch`，再写
    /// `TD_BATCH_CANCEL_RSP`（原样回传 `request_id` 供 dzweb 关联）。
    ///
    /// **归属过滤与「无会话」的处置不同**（契约 td-order 的校验表）：`account_id` 不在本
    /// 进程配置 → **不回 RSP**（该请求属于另一个网关，回了会让 dzweb 收到重复 RSP）；
    /// 账户已配置但无会话 → **回带 `error_id` 的 RSP**（这是本网关对该请求的终态答复，
    /// dzweb 需要它来结束等待）。
    void handle_batch_cancel_req(const shm::FrameView& view);
    /// 处理 TD_PASSWORD_UPDATE_REQ 帧（契约 td-account-ops「修改密码」: JSON ext 帧、
    /// 无 instance_id）。按 payload `account_id` 归属：非法请求 / 未配置账户只记日志丢弃
    /// （不写帧、不通知）；已配置但无会话 / 未就绪 / 发送失败写失败 RSP（error_id=1）并
    /// 发一条 ERROR `NOTIFY_UI`；成功发送后由会话负责 OnRsp 的 RSP 与通知（#931）。
    void handle_password_update_req(const shm::FrameView& view);
    /// 处理 TD_TRANSFER_REQ 帧（契约 td-account-ops「出入金」: JSON ext 帧、无
    /// instance_id，#932）。按 payload `account_id` 归属：非法请求 / 未配置账户只记日志
    /// 丢弃（不写帧、不通知）；已配置但无会话 / 未就绪 / 发送失败写失败 RSP（error_id=1）
    /// 并发一条 ERROR `NOTIFY_UI`；成功发送后由会话负责 OnRsp / OnRtn / OnErrRtn 的帧与
    /// 通知。
    void handle_transfer_req(const shm::FrameView& view);
    /// 处理 TD_BANK_BALANCE_REQ 帧（契约 td-account-ops「银行余额查询」: JSON ext 帧、无
    /// instance_id，#934）。按 payload `account_id` 归属：非法请求 / 未配置账户只记日志
    /// 丢弃（不写帧、不通知）；已配置但无会话 / 未就绪 / 已有在途 / 发送失败写失败 RSP
    /// （error_id=1，两金额 null，time=-1），不发 `NOTIFY_UI`；成功发送后由会话负责
    /// OnRsp / OnRtn / OnErrRtn 的帧。
    void handle_bank_balance_req(const shm::FrameView& view);
    /// 在 sessions_ 中查找 account_id 对应的 AccountSession。未找到返回 nullptr。
    /// 与纯函数 find_account_in (查 config_.accounts 配置) 语义不同: 本方法查运行中的会话。
    AccountSession* find_session(const std::string& account_id);

    // === 状态/健康度 ===
    /// 推送指定账户的当前状态到 SHM (dztrader::FRAME_TD_RTN_STATUS + RTN_PROGRESS, payload 为
    /// TdStatus)
    /// @param publish_progress 是否同时推 RTN_PROGRESS。默认 true；只有「合规计数变化、
    ///   状态字段没变」时由 {@link publish_changed_states} 传 false —— 进度帧重复推是纯浪费。
    void update_status(const std::string& account_id, bool publish_progress = true);
    /// 主循环每轮的会话状态 sweep (契约 td-status §3 触发场景 1): 对比本账户上次推送键
    /// (td_status_publish_key), 有变化才调 update_status。状态转移来源分散 (SPI 回调 /
    /// 连接与登录超时定时器 / 跨日登出 / 自动调度), 统一在此收敛, 不逐个调用点补推送 (#409)。
    /// 末尾调 {@link reap_terminated_sessions} 拆除已终止的会话。
    void publish_changed_states();

    /// 拆除状态已回 `Idle` 的会话 (#495 / ADR 0059 决策 7)。
    ///
    /// 连接超时是唯一「会话还在、状态机回 Idle」的组合: 不拆掉会让下一次登录被幂等守卫
    /// 静默跳过 (既登录不了、也登不出), 账户死锁。判据与完整理由见实现处注释。
    void reap_terminated_sessions();

    /// 进程级柜台锁号标记扫描 (#791, 契约《帧契约：交易账户连接控制》「柜台锁号停止重试」)。
    ///
    /// 失败态会话的 `last_error.error_id` 命中锁号三码 (75 / 143 / 4060) 时置位并推一条
    /// ERROR 级 NOTIFY_UI (需人工处理); 会话从「未建立」迁移到「登录已建立」时清除
    /// (柜台侧失败计数随登录成功复位)。每轮 {@link publish_changed_states} 调用一次,
    /// 只在**新置位 / 新清除**时记日志与通知。
    void update_login_lockout_marker();
    /// 账户状态统一写出口 (spec §3.1): 2018 三态去重推送。
    /// 状态与该账户上次推送相同、且帧内交易日也相同时跳过; 同态但日切 (date 变化) 重推
    /// (契约场景 3)。date 为空串或 state!=READY 时帧内 date=0。
    /// force=true = 权威全量重推, 绕过去重 — snapshot/query 应答路径用 (spec §3.1 重启快照自愈)。
    void write_account_status(const std::string& account_id,
                              dztrader::AccountState state,
                              const std::string& date,
                              bool force = false);
    /// 对 config_.accounts 全量重推 (无 session=Offline; spec §3.1 配置加载即推)
    void report_account_status_all();
    /// 处理 TD_QUERY_ACCOUNT_STATUS basic 广播帧: 空=全量应答, 指定=命中配置才应答
    void handle_query_account_status(const std::byte* frame);
    /// per-account 健康度翻转检测 + 广播 (NOTIFY_TD_CONNECTED / NOTIFY_TD_DISCONNECTED)。
    /// 账户级帧 instance_id = account_id（ADR 0056）。仅在 health 翻转时发送, 避免重复。
    void broadcast_health(const std::string& account_id, TdHealth now);
    /// 对所有 sessions_ 调用 update_status (用于定时上报 / QUERY_ALL 响应)
    void report_state();
    /// 上报完整快照: 推 RTN_TD_CONFIG (脱敏) + RTN_LOG_CONFIG + 每个 session 的 RTN_TD_STATUS。
    /// 注意: tdctp 不上报 SHM 配置 (事件通道由 master 管理)。
    /// 由 run() 启动时和 dztrader::FRAME_QUERY_FULL_SNAPSHOT 帧触发
    void report_full_snapshot();
    /// 上报当前 td 配置 (脱敏): 推 RTN_TD_CONFIG
    void report_config();
    /// 上报当前日志配置: 推 RTN_LOG_CONFIG
    void report_log_config();
    /// 上报当前自动登录/登出排程: 推 RTN_AUTO_LOGIN
    void report_auto_login();

    // === TD 数据同步: 登录日装载 (契约 td-data-sync §3 / ADR 0045) ===
    /// 确保独立只读连接可用 (文件缺失时失败降级, 不抛; busy_timeout=5000).
    /// 供 AccountSession 登录日装载与无会话拒单 seq 播种共用.
    void ensure_read_db();

    // === 配置热更新 (实现在 td_api_config.cpp) ===
    /// 应用 td 配置变更 (TD_REQ_MODIFY_CONFIG): 解码 TdConfigOpReq -> 原子提交
    /// （`td_config_commit.h`：应用 -> 校验 -> 持久化 -> 内存生效 -> 拍平/拆会话）->
    /// 上报 RTN_TD_CONFIG。失败时配置与行为均保持不变。
    void apply_config_change(const TdConfigOpReq& req);
    /// 交易登录密码改密成功后同步配置（#931 / 契约 td-account-ops）：以 `config_` 为候选
    /// 更新该账户 `ext.password` → 集中校验 → `TdConfig::save` 原子落盘 → 替换 `config_`。
    /// 不调用 `report_config()`（不广播 `RTN_TD_CONFIG`）、不拍平规则、不重推状态。
    /// 落盘/校验失败：进程内 `config_` 仍保留新密码（本进程重登使用新值），磁盘保持旧值，
    /// 发一条 ERROR `NOTIFY_UI`（`account_id`、`popup=false`）；改密结果仍为成功。
    void sync_account_password(const std::string& account_id, const std::string& new_password);

    // === 三层交易规则拍平 (实现在 td_api_config.cpp, #579 / ADR 0068) ===
    /// 按当前配置与指定账户的 `risk_control_enabled` 构造一份不可变规则快照。
    /// @param account_id 目标账户（决定 `risk_enabled` 有效值）；配置里找不到时按 false
    [[nodiscard]] std::shared_ptr<const TradingRulesSnapshot> make_rules_snapshot(
        const std::string& account_id) const;
    /// 把所有活跃会话的规则快照整体替换为新拍平结果（保存成功后调用）。
    /// 会话数与规则块数记在函数内的 INFO 日志里（调用方无需关心返回值）。
    void refit_trading_rules();

    // === 自动调度 (实现在 td_api_scheduled.cpp) ===
    /// 对齐到下个分钟 25 秒排定定时器 (错峰, 避开整分钟 0 秒)。复用 trading_calendar。
    void schedule_auto_sched_timer();
    /// 自动调度定时器回调: 读 system_clock, 评估动作 (自动登录/登出/失败态恢复), 重排定时器
    void on_sched_timer();
    /// 登录时刻对失败态会话执行「先登出、再登录」两段式恢复 (#791)。
    /// 只动登录链失败态 (契约 td-status §2.2 五态); 进行中 / 就绪会话不打断。
    /// 调用方负责先判锁号标记 (置位时不恢复, 见 {@link login_lockout_}).
    /// 必须在会话对象已 erase 之后才 connect (失败态会话不拆除会被幂等守卫跳过)。
    void recover_failed_login_sessions(const std::string& hh_mm);
    /// 崩溃恢复补登 (--recover): 启动时若在会话区间内, 对所有 enabled 账户调用 connect_account
    void try_recover_login();

    // === 事件通道预加载 (实现在 td_api_scheduled.cpp, 与 md_api_scheduled.cpp 组织一致) ===
    /// 事件通道预加载: 收到 dztrader::FRAME_PRELOAD_EVENT_SHM 广播后随机延迟 0-5s 执行三件套
    void schedule_event_shm_preload(const dztrader::ShmPreload& params);
    /// 事件通道预加载定时器回调: 对 reader_ + event_writer_ 执行三件套
    void on_event_shm_timer(const dztrader::ShmPreload& params);

    // === 成员变量 ===
    std::string name_;                              ///< 网关名 (= exe_stem)
    std::filesystem::path shm_dir_;                 ///< 事件通道 SHM 目录
    std::filesystem::path flow_dir_;                ///< CTP 流文件目录根
    std::string reader_name_;                       ///< SHM 订阅者名
    std::shared_ptr<shm::ChannelMeta> event_meta_;  ///< 事件通道 meta (与 master 共享)
    TdMpmcQueuePtr event_queue_;                    ///< SPI -> 主线程事件队列 (MPMC)
    shm::Reader reader_;                            ///< 事件通道 reader (主线程)
    shm::MultiWriter event_writer_;                 ///< 事件通道 writer (主线程)
    dztrader::core::TimerQueue timer_queue_;        ///< 单线程定时器队列, 主循环 tick()

    /// 交易库写入者（六张账户交易表 → trade.db；#739 新增 settlement_statements；
    /// #933 新增 transfer_serials；进程级单例，TdApi 拥有）
    std::unique_ptr<PersistWriter> trade_persist_writer_;
    /// 行情库写入者（合约字典 → market.db；独立队列/线程/连接，#643 / ADR 0073 决策 6）
    std::unique_ptr<PersistWriter> market_persist_writer_;
    std::unique_ptr<shm::OrderIdMeta>
        order_id_meta_;  ///< 全平台共享 order_id 计数器 (CHANNEL_NAME_ORDER_ID)

    TdConfig config_;                    ///< td section 配置
    std::filesystem::path config_path_;  ///< dztd_ctp.json 路径, 用于持久化各 section
    // notify_ui_ 依赖 name_/event_writer_, 必须在其后声明 (C++ 按声明顺序初始化)
    dztrader::platform::NotifyUi notify_ui_;  ///< UI 通知发送器 (绑定 name_ + event_writer_)
    // log_config_ 依赖 name_/config_path_, 必须在其后声明 (C++ 按声明顺序初始化)
    dztrader::platform::LogConfig log_config_;  ///< log section 配置
    // auto_login_config_ 依赖 name_/config_path_/event_writer_, 必须在其后声明 (C++
    // 按声明顺序初始化)
    dztrader::platform::AutoLoginConfig
        auto_login_config_;  ///< 自动登录/登出排程 (SET/RTN_AUTO_LOGIN, 持久化到 auto_login
                             ///< section)

    /// 无会话拒单的账户级 seq 分配器 (#13): 按账户从 DB MAX(seq) 播种, 只增不减.
    /// 会话持有它的裸指针 (析构顺序上必须晚于 sessions_ 构造/销毁, 故声明在 sessions_ 之前).
    AccountSeqAllocator no_session_seq_;
    std::unordered_map<std::string, std::unique_ptr<AccountSession>>
        sessions_;                                              ///< account_id -> 会话
    std::unordered_map<std::string, TdHealth> account_health_;  ///< account_id -> 上次广播健康度
    /// 进程级柜台锁号标记 (#791): 命中锁号三码后停止自动登录与自动恢复, 跨会话保持,
    /// 登录成功后清除。判据与状态机见 td_api_pure.h 的 TdLoginLockout。
    TdLoginLockout login_lockout_;
    /// 锁号扫描自己记的「上一次观察到的会话状态」(account_id -> state; #791)。
    /// 不用 `account_last_published_` 当迁移前状态: 那个键会被 report_state / 快照 / 连接
    /// 等非 sweep 路径的 update_status 提前改写成当前状态，会吞掉「LoggingIn → LoggedIn」
    /// 这一次迁移，使锁号标记永远清不掉。
    std::unordered_map<std::string, TdState> login_last_observed_state_;
    /// 账户上次推送的三态 + 交易日 (去重缓存; 键=account_id)。
    /// 同态 READY 但交易日变化 (日切) 需重推, 故缓存含 date (契约 account-status 场景 3)。
    std::unordered_map<std::string, AccountStatusCache> account_last_state_;
    /// 账户上次推送的 TdStatus 重推键 (状态/进度/date/login_time; 键=account_id)。
    /// 主循环 publish_changed_states 用它保证「状态变化才推」; 会话删除时同步清。
    std::unordered_map<std::string, TdStatusPublishKey> account_last_published_;
    /// 独立只读连接 (同一 db 文件, 不占 PersistWriter 的 db_): 登录日装载 + 无会话拒单播种.
    /// 首次需要时打开; 打开失败 (db 尚不存在) 时置空, 运行期按需重开.
    std::unique_ptr<SQLite::Database> read_db_;
    /// 独立只读连接上次尝试打开时文件是否已存在 (失败重试节流用).
    bool read_db_missing_ = false;

    bool running_ = false;  ///< 主循环运行中
    bool started_ = false;  ///< run() 是否已完成初始化 (防重入重复广播)
    bool recover_ = false;  ///< --recover 标志: 崩溃恢复启动, 补登
    /// 外部 shutdown 标志 (由共享进程壳的信号处理器置位)。
    /// run() 主循环检查此标志, 若置位则调用 handle_shutdown() 优雅退出。
    std::atomic<bool>* external_shutdown_flag_ = nullptr;
};

// ============================================================================
// dispatch 模板实现 (头文件内, 参考 md_api.h dispatch 模式)
// 与 MdApi::dispatch 的差异: handler 是 AccountSession 方法, 需先 find_session(rsp->account_id)
// 路由 (依赖各 TD Field 结构含 account_id 字段)。
// ============================================================================

template <typename T>
void TdApi::dispatch(TdEvent& event, void (AccountSession::*handler)(const T&)) {
    auto* rsp = static_cast<T*>(event.data);
    if (rsp == nullptr) {
        // CTP 回调可能无附加数据, push 端允许 nullptr。nullptr 无需释放, 跳过 handler。
        return;
    }
    auto* session = find_session(rsp->account_id);
    if (session == nullptr) {
        SPDLOG_WARN("event for unknown account | type={} account={}",
                    magic_enum::enum_name(event.type), rsp->account_id);
        delete rsp;  // NOLINT
        return;
    }
    // 捕获 handler 前状态, 用于 Ready 翻转检测 (设计 §5.8 健康度广播)
    TdState before = session->state();
    try {
        (session->*handler)(*rsp);
    } catch (const dztrader::Exception& e) {
        SPDLOG_ERROR("dispatch failed | type={} account={} code={} error=\"{}\"",
                     magic_enum::enum_name(event.type), rsp->account_id,
                     static_cast<int32_t>(e.code()), e.what());
    } catch (const std::exception& e) {
        SPDLOG_ERROR("dispatch failed | type={} account={} error=\"{}\"",
                     magic_enum::enum_name(event.type), rsp->account_id, e.what());
    } catch (...) {
        SPDLOG_ERROR("dispatch failed | type={} account={} error=unknown_exception",
                     magic_enum::enum_name(event.type), rsp->account_id);
    }
    // handler 后状态: 进入/离开 Ready 时广播健康度 (设计 §5.8 per-account TdHealth 翻转)
    TdState after = session->state();
    if (before != TdState::Ready && after == TdState::Ready) {
        broadcast_health(rsp->account_id, TdHealth::Up);
    } else if (before == TdState::Ready && after != TdState::Ready) {
        broadcast_health(rsp->account_id, TdHealth::Down);
    }
    // 契约 account-status 场景 2: 实盘状态转移的三态翻转推送 (非 force, dedup 过滤
    // 未翻转事件; 每事件一次 map 查找, 三态翻转时恰推一次)。
    // 异常不逃逸 dispatch (bad_alloc 等否则杀主循环 + 跳过尾部 delete 造成事件泄漏)
    try {
        write_account_status(rsp->account_id, account_state_of(after),
                             session->state_machine().status().date);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("account status push failed | account={} error=\"{}\"", rsp->account_id,
                     e.what());
    } catch (...) {
        SPDLOG_ERROR("account status push failed | account={} error=unknown_exception",
                     rsp->account_id);
    }
    // Task 6 (spec §4.2 "最后一条重推"): Ready 翻转后、同 handler 返回周期内重推
    // 追加流最后一条 (原 seq 直接写帧). 与 dztrader::FRAME_ACCOUNT_STATUS Ready 广播同周期,
    // 顺序确定: 先广播 Ready (消费端拿到 DB 已稳定标记), 再重推触发帧 (带 seq 的保证到达帧).
    if (before != TdState::Ready && after == TdState::Ready) {
        session->repush_last_records();
    }
    // ADR 0049 决策 5 / 契约 td-data-sync §3 §7: handler 判定回报不能自证属于当前会话交易日,
    // 请求主动登出。登出会 erase session, 不能由 handler 自毁 —— 必须在 dispatch 用完 session
    // (健康度 / 账户状态 / 重推) 之后执行; account_id 要在 rsp 释放前拷出。走既有
    // disconnect_account_by_id 路径 (推 Offline + erase), 重登由自动调度在 login_time 触发
    // (契约 §7「代价: 交易中断至自动登录窗口重登」)。
    const bool cross_day_logout = session->take_cross_day_logout_request();
    const std::string dispatch_account_id = rsp->account_id;
    delete rsp;  // NOLINT
    if (cross_day_logout) {
        disconnect_account_by_id(dispatch_account_id);
    }
}

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_API_H_
