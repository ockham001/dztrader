#include "td/td_api.h"
#include "common/default_auto_login.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <format>
#include <limits>
#include <string_view>
#include <vector>

#include <SQLiteCpp/Database.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/core_struct.h>  // dztrader::OrderReq / dztrader::OrderCancelReq
#include <dztrader/core/path.h>         // paths::trade_db
#include <dztrader/core/string_util.h>  // copy_string
#include <dztrader/types.h>
#include <dztrader/date_time/date_time.h>  // Date::from_string ("YYYYMMDD" -> dztrader::Date)
#include <dztrader/platform/frame_codec.h>
#include <dztrader/platform/td_batch_cancel.h>  // dztrader::platform::BatchCancelReq / dztrader::platform::BatchCancelRsp
#include <dztrader/platform/td_account_ops.h>  // dztrader::platform::PasswordUpdateRsp (#931)
#include <dztrader/shm/frame_codec.h>          // decode_ext_inst_json, decode_ext_json
#include <dztrader/structs.h>
#include <dztrader/tdstore/trade_db.h>

namespace dztrader::ctp {

using namespace dztrader::shm;

namespace {

/// 停一个持久化写入者（析构与优雅退出共用）：异常只记日志、不向退出路径传播。
/// #643 起 td 有两个写入者，停法是同一个——分别传入角色名以便日志区分。
void stop_persist_writer(std::unique_ptr<PersistWriter>& writer, std::string_view role) {
    if (writer == nullptr) {
        return;
    }
    try {
        writer->stop();
    } catch (const std::exception& e) {
        SPDLOG_ERROR("{} persist writer stop failed | error=\"{}\"", role, e.what());
    } catch (...) {
        SPDLOG_ERROR("{} persist writer stop failed | error=\"unknown\"", role);
    }
}

}  // namespace

// ============================================================================
// 构造 / 析构 / set_configs
// ============================================================================

TdApi::TdApi(std::string name,
             std::filesystem::path shm_dir,
             std::shared_ptr<shm::ChannelMeta> event_meta,
             TdMpmcQueuePtr event_queue,
             std::filesystem::path flow_dir,
             std::string reader_name,
             std::filesystem::path cfg_path)
    : name_(std::move(name)),
      shm_dir_(std::move(shm_dir)),
      flow_dir_(std::move(flow_dir)),
      reader_name_(std::move(reader_name)),
      event_meta_(std::move(event_meta)),
      event_queue_(std::move(event_queue)),
      // reader/event_writer 均用 reader_name_ 注册 (与 md_api.cpp 一致, 含 pid 保证唯一):
      //   - reader: master notify_subscribers 唤醒本进程的信号量
      //   - writer: set_writer_page_index 用此 name 作 key (进程级唯一, 含 pid 避免同名进程冲突)
      reader_{shm::Reader::create(event_meta_, reader_name_)},
      event_writer_{shm::MultiWriter::create(event_meta_, reader_name_)},
      config_path_(std::move(cfg_path)),
      notify_ui_(name_, event_writer_),
      log_config_(name_, config_path_),
      auto_login_config_(name_,
                         config_path_,
                         event_writer_,
                         nlohmann::json::json_pointer("/auto_login"),
                         default_schedules_td()) {
    // 全平台共享一个 order_id 计数器 (CHANNEL_NAME_ORDER_ID; 策略与 td 同用):
    // 文件布局 shm_dir_/order_id/order_id.dat。master 建库后按 DB MAX(order_id) 播种,
    // td 只消费不建私有计数器 (ADR 0041 §6)。
    order_id_meta_ = std::make_unique<shm::OrderIdMeta>(
        shm::OrderIdMeta::open_or_create(dztrader::CHANNEL_NAME_ORDER_ID, shm_dir_));

    // 创建并打开两个 PersistWriter (#643 / ADR 0073 决策 6): 交易 / 行情各有独立队列、线程、
    // 连接，一个库的卡顿/损坏/重建不影响另一个库的写入。
    // - 交易库: $DZTRADER_HOME/db/trade.db (所有 td 网关共写, 多账户共享; master 建库/重建
    //   与 order_id 播种, td 只消费 — ADR 0041)
    // - 行情库: $DZTRADER_HOME/db/market.db (master 启动期建库并播种小节; 本写入者只写合约
    //   字典、**不建库不重建** — ADR 0073 决策 4)
    // 失败策略用生产默认值 (ADR 0042); notify 转发 notify_ui_. 所有数据成员 (含 notify_ui_)
    // 在进入 ctor 体前已构造完成, 而两个 writer 在本体内才创建/启线程, lambda 捕获 this
    // 只在 open()/Writer 线程回调时使用 —— 安全; 析构序上 ~TdApi 先 stop 两个 writer.
    const auto persist_notify = [this](dztrader::NotifyLevel level, const std::string& message,
                                       bool popup) { notify_ui_.notify(level, message, popup); };
    const auto db_path = dztrader::paths::trade_db();
    trade_persist_writer_ = std::make_unique<PersistWriter>(
        db_path.string(), name_, PersistRole::Trade, PersistPolicy{}, persist_notify);
    trade_persist_writer_->open();
    trade_persist_writer_->start_writer();

    market_persist_writer_ =
        std::make_unique<PersistWriter>(dztrader::paths::market_db().string(), name_,
                                        PersistRole::Market, PersistPolicy{}, persist_notify);
    market_persist_writer_->open();
    market_persist_writer_->start_writer();

    // 无会话拒单 seq 分配器 (#13): 首次使用按账户从 DB MAX(seq) 播种.
    // 只读连接在首次分配时按需打开 (ensure_read_db), 失败则从 1 开始并记 WARN.
    no_session_seq_.set_db_provider([this]() -> SQLite::Database* {
        ensure_read_db();
        return read_db_.get();
    });

    // ADR 0041 §6: master 启动时已按 DB MAX(order_id) 播种共享计数器；td 侧再以同一
    // MAX(order_id)+1 幂等 ensure（fetch_max，单调不减）作兜底——覆盖 master 缺席 /
    // 计数器 shm 文件丢失 / 跨机导入后计数器落后。库不可用只告警降级（库非交易真相源）。
    try {
        const int64_t db_max = dztrader::tdstore::read_max_order_id(db_path);
        const dztrader::OrderId counter_before = order_id_meta_->current();
        (void)order_id_meta_->ensure_at_least(static_cast<dztrader::OrderId>(db_max + 1));
        if (order_id_meta_->current() > counter_before) {
            SPDLOG_WARN(
                "order id counter bumped by td fallback | db_max={} counter_before={} "
                "counter_after={}",
                db_max, counter_before, order_id_meta_->current());
        }
    } catch (const std::exception& e) {
        SPDLOG_WARN("order id fallback skipped (trade db unavailable) | error=\"{}\"", e.what());
    }

    // 加载日志配置 (从 dztd_ctp.json "log" section, 失败用默认值自愈, 与 spdlog 同步)
    log_config_.load();
    // 加载自动登录/登出排程 (从 dztd_ctp.json "auto_login" section, 失败用默认值自愈)
    auto_login_config_.load();
}

TdApi::~TdApi() {
    running_ = false;
    // 1. 显式 disconnect 所有 AccountSession (CTP API Release 同步等待 SPI 线程退出)
    //    AccountSession 析构会再次 disconnect (幂等), 但显式调用确保顺序: 先停 SPI 再停
    //    PersistWriter
    for (auto& [account_id, session] : sessions_) {
        try {
            // 进程关闭清理不是用户登出：不发「已登出」通知（ADR 0080 决策 5）。
            session->disconnect(/*notify_user=*/false);
        } catch (const std::exception& e) {
            SPDLOG_ERROR("td session disconnect failed during shutdown | account={} error=\"{}\"",
                         account_id, e.what());
        } catch (...) {
            SPDLOG_ERROR("td session disconnect unknown exception during shutdown | account={}",
                         account_id);
        }
    }
    // 2. stop 两个 PersistWriter (各自 drain 残留队列 + join Writer 线程, 30s 超时则 quick_exit)
    stop_persist_writer(trade_persist_writer_, "trade");
    stop_persist_writer(market_persist_writer_, "market");
    // 3. sessions_ 析构由 unique_ptr 自动处理 (AccountSession 析构幂等 disconnect + 清理 CTP 资源)
    // 4. 清空事件队列 (此时所有 SPI 线程已退出, 无新事件)
    drain_event_queue();
}

void TdApi::set_configs(TdConfig td_cfg) {
    // 登录日装载由 AccountSession::on_rsp_user_login 在登录成功时执行
    // (契约 td-data-sync §3 / ADR 0045 决策 5); 配置阶段不做全史预扫.
    config_ = std::move(td_cfg);
}

// ============================================================================
// TD 数据同步: 登录日装载的只读连接 (契约 td-data-sync §3 / ADR 0045)
// ============================================================================

void TdApi::ensure_read_db() {
    // 独立只读连接打开同一 db 文件 ($DZTRADER_HOME/db/trade.db). 文件尚不存在 (首次启动未落库)
    // 时失败降级 (read_db_ 空), 运行期登录时按需重开.
    try {
        auto db_path = dztrader::paths::trade_db();
        if (read_db_ != nullptr) {
            return;  // 已打开
        }
        if (read_db_missing_ && !std::filesystem::exists(db_path)) {
            return;  // 上次确认文件缺失, 节流跳过重复打开
        }
        read_db_ = std::make_unique<SQLite::Database>(db_path.string(), SQLite::OPEN_READONLY);
        // 只读连接设 busy_timeout (与写端 td_persist_writer.cpp 一致, SQLiteCpp 默认 0):
        // 登录日装载在 td Writer 批量提交窗口内不得立即 SQLITE_BUSY (契约 §3).
        read_db_->exec("PRAGMA busy_timeout=5000");
        read_db_missing_ = false;
        SPDLOG_INFO("td read db opened | path={}", db_path.string());
    } catch (const std::exception& e) {
        read_db_ = nullptr;
        read_db_missing_ = true;
        SPDLOG_WARN("td read db unavailable (degraded) | error=\"{}\"", e.what());
    }
}

// ============================================================================
// 主循环 (设计 §6.3)
// ============================================================================

void TdApi::run() {
    running_ = true;
    if (!started_) {
        // 首次进入: 上报完整快照 + 广播服务启动 + (可选) 补登 + 排定自动调度定时器
        // 重入时跳过, 避免重复广播和重复排定时器
        report_full_snapshot();
        platform::write_ext_inst_raw(event_writer_, dztrader::FRAME_NOTIFY_TD_STARTED, name_);
        if (recover_) {
            try_recover_login();
        }
        schedule_auto_sched_timer();
        started_ = true;
    }
    while (running_) {
        for (;;) {
            int n = 0;
            int m = 0;
            // 批量处理 SHM 帧 (最多 32 个), 避免事件队列饿死
            for (; n < 32; ++n) {
                const auto* frame = reader_.next_frame();
                if (!frame) {
                    break;
                }
                handle_frame(frame);
            }
            // 批量处理 SPI 事件 (最多 32 个), 避免定时器饿死
            for (; m < 32; ++m) {
                TdEvent event;
                if (!event_queue_->pop(event)) {
                    break;
                }
                process_event(event);
            }
            if (n < 32 && m < 32) {
                break;  // 帧和事件都处理完, 退出内层循环
            }
        }
        // 一批事件处理完毕：把本轮内被合并的父单聚合帧推出去（#581 / ADR 0067 决策 8）。
        //
        // 位置必须在这里 —— 在**本批全部事件之后**、下一批之前。放在单条事件处理内会让
        // 「同一父单的 3 条 leg 回报落在同一批」退化成 3 帧（每处理一条就清一次队列），
        // 合并失效。放在最外层（时间片之后）则帧延迟到下一次唤醒，宽松但对撤单 pending
        // 这类依赖「回报到达即清 pending」的下游不友好。
        for (auto& [account_id, session] : sessions_) {
            if (session) {
                session->flush_pending_order_reports();
            }
        }
        if (!running_) {
            break;  // 收到 dztrader::FRAME_SHUTDOWN, 不阻塞等待
        }
        // 触发所有已到期的定时器 (自动调度 / SHM 维护 / 连接超时等)
        timer_queue_.tick();
        if (!running_) {
            break;
        }
        // 会话状态 sweep: SPI 回调 / 定时器 / 跨日登出都可能改变状态, 每轮统一检查并按需推帧
        publish_changed_states();
        // 阻塞等待事件: 有定时器时精确超时唤醒, 无定时器时无限等待
        // 唤醒源: SPI 线程 notify / master notify / (有定时器时) 超时 / 信号
        if (timer_queue_.empty()) {
            event_queue_->wait();  // 无定时器, 无限等待 (CPU=0, 等事件唤醒)
        } else {
            // next_timeout() 返回 native duration (无 uint32_t 截断),
            // NamedSemaphore::wait_for 接受 uint32_t ms, 需 cast + clamp 防溢出
            auto ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(timer_queue_.next_timeout())
                    .count();
            constexpr auto kMaxMs = static_cast<long long>(std::numeric_limits<uint32_t>::max());
            uint32_t timeout_ms =
                ms >= kMaxMs ? std::numeric_limits<uint32_t>::max() : static_cast<uint32_t>(ms);
            event_queue_->wait_for(timeout_ms);  // 精确超时唤醒
        }
        // 信号唤醒后检查外部 shutdown 标志
        if (external_shutdown_flag_ != nullptr &&
            external_shutdown_flag_->load(std::memory_order_relaxed)) {
            SPDLOG_INFO("external shutdown requested by signal");
            handle_shutdown();
        }
    }
    SPDLOG_INFO("{} run loop exited", name_);
}

void TdApi::drain_event_queue() {
    // 析构时清理队列残留事件, 防止 shutdown 与 SPI 回调竞态导致泄漏。
    // 不调用 handler (进程即将退出), 仅按 TdEventType 释放 data (data 为 nullptr 时 no-op)。
    TdEvent event;
    while (event_queue_->pop(event)) {
        event.delete_data();
    }
}

// ============================================================================
// 帧处理 / 事件 dispatch
// ============================================================================

AccountSession* TdApi::find_session(const std::string& account_id) {
    // sessions_ 简单 map 查找, 未找到返回 nullptr
    auto it = sessions_.find(account_id);
    return it != sessions_.end() ? it->second.get() : nullptr;
}

void TdApi::handle_frame(const std::byte* frame) {
    try {
        handle_frame_inner(frame);
    } catch (const std::exception& e) {
        // 外层兜底: 防御性, 理论上不应触发 (各 case 内部已处理自身异常)
        // 仅记日志, 避免异常逃逸到 run() 导致进程崩溃
        SPDLOG_ERROR("handle_frame unexpected exception | error=\"{}\"", e.what());
    } catch (...) {
        // 兜底非 std 异常, 仅记日志不崩溃
        SPDLOG_ERROR("handle_frame unexpected non-std exception");
    }
}

void TdApi::handle_frame_inner(const std::byte* frame) {
    // 设计 §4.4 帧处理模式 (与 md_api.cpp 一致), 差异见契约 td-order:
    //   - basic 广播帧: 通用控制帧不做目标匹配; TD_ORDER_REQ / TD_ORDER_CANCEL_REQ 按 payload
    //   account_id 归属路由
    //   - 含 instance_id 帧: instance_id == name_（入站定向帧全是进程级: TD_CONNECT /
    //   TD_DISCONNECT / TD_REQ_MODIFY_CONFIG / SET_LOG_CONFIG 等）；账户级帧的 instance_id
    //   是 account_id，但那些帧由本进程发出，不作为入站目标（总则 §5 / ADR 0056）
    FrameView view(frame);

    // 1. 无 instance_id 帧 (basic 帧)
    switch (view.type()) {
        case dztrader::FRAME_PRELOAD_EVENT_SHM: {
            // 广播帧: 携带 dztrader::ShmPreload payload (pages/bytes), 随机延迟后预加载 event 通道
            const auto& params = view.payload<dztrader::ShmPreload>();
            schedule_event_shm_preload(params);
            return;
        }
        case dztrader::FRAME_UPDATE_SHM_EVENT_SUBSCRIBER: {
            // 广播: 刷新 event writer 订阅者列表
            event_writer_.refresh_subscribers();
            return;
        }
        case dztrader::FRAME_QUERY_FULL_SNAPSHOT: {
            // 全量快照查询 (所有进程处理): 触发各进程上报完整快照 (配置+状态)
            report_full_snapshot();
            return;
        }
        case dztrader::FRAME_TD_QUERY_ACCOUNT_STATUS: {
            // 契约 account-status: dztrader::FRAME_TD_QUERY_ACCOUNT_STATUS basic 广播帧,
            // 空=全量应答, 指定=命中配置才应答
            handle_query_account_status(frame);
            return;
        }
        case dztrader::FRAME_TD_ORDER_REQ: {
            // 契约 td-order: basic 广播帧, 按 payload account_id 归属路由
            on_order_req(view);
            return;
        }
        case dztrader::FRAME_TD_ORDER_CANCEL_REQ: {
            // 契约 td-order: basic 广播帧, 按 payload account_id 归属路由
            on_cancel_req(view);
            return;
        }
        case dztrader::FRAME_TD_REFRESH_REQ: {
            // 契约 td-refresh：JSON ext 帧（无 instance_id，事件通道广播），按 payload account_id
            // 归属路由
            handle_refresh_req(view);
            return;
        }
        case dztrader::FRAME_TD_BATCH_CANCEL_REQ: {
            // 契约 td-order「批量撤单」：JSON ext 帧（无 instance_id），按 payload account_id
            // 归属路由
            handle_batch_cancel_req(view);
            return;
        }
        case dztrader::FRAME_TD_PASSWORD_UPDATE_REQ: {
            // 契约 td-account-ops「修改密码」：JSON ext 帧（无 instance_id），按 payload
            // account_id 归属路由（#931）
            handle_password_update_req(view);
            return;
        }
        case dztrader::FRAME_TD_TRANSFER_REQ: {
            // 契约 td-account-ops「出入金」：JSON ext 帧（无 instance_id），按 payload
            // account_id 归属路由（#932）
            handle_transfer_req(view);
            return;
        }
        case dztrader::FRAME_TD_BANK_BALANCE_REQ: {
            // 契约 td-account-ops「银行余额查询」：JSON ext 帧（无 instance_id），按 payload
            // account_id 归属路由（#934）
            handle_bank_balance_req(view);
            return;
        }
        default:
            break;
    }

    // 2. 含 instance_id 帧: 入站定向帧全部是进程级（instance_id == name_）。账户级帧
    //    （TD_RTN_STATUS / RTN_PROGRESS / NOTIFY_TD_CONNECTED / NOTIFY_TD_DISCONNECTED）的
    //    instance_id = account_id，由本进程发出，不存在「网关名:账户ID」复合键
    //    （总则 §5 / ADR 0056）。
    //    (TD_ORDER_REQ / TD_ORDER_CANCEL_REQ 属 basic 广播帧, 已在第 1 层处理, 见契约 td-order)
    std::string_view inst(view.ext_inst_id());
    if (inst != name_) {
        return;
    }

    switch (view.type()) {
        case dztrader::FRAME_TD_CONNECT: {
            connect_account(view);
            return;
        }
        case dztrader::FRAME_TD_DISCONNECT: {
            disconnect_account(view);
            return;
        }
        case dztrader::FRAME_TD_REQ_MODIFY_CONFIG: {
            // 配置 op 变更: decode TdConfigOpReq -> apply_config_change (decode 失败仅记日志 + 通知
            // UI)
            try {
                apply_config_change(decode_ext_inst_json<TdConfigOpReq>(view));
            } catch (const std::exception& e) {
                SPDLOG_WARN("td config op decode rejected | error=\"{}\"", e.what());
                // 正文纯 prose（review-checklist §2.6）：e.what() 是 `prose | k=v` 日志形态，
                // 拼进正文等于把日志行端给用户；详情留在上面那行日志里。
                notify_ui_.error("交易配置变更请求无效，已忽略");
            }
            return;
        }
        case dztrader::FRAME_SHUTDOWN: {
            // 定向: instance_id == name_, 触发优雅退出
            handle_shutdown();
            return;
        }
        case dztrader::FRAME_SET_LOG_CONFIG: {
            // 定向: instance_id == name_。payload = JSON patch。
            // 流程: decode -> set_log_config -> rtn
            // 失败: catch -> 日志 + notify_ui -> rtn (旧值)
            try {
                log_config_.set_log_config(decode_ext_inst_json<nlohmann::json>(view));
            } catch (const std::exception& e) {
                SPDLOG_ERROR("set log config failed | error=\"{}\"", e.what());
                // 同上：e.what() 带 `| k=v`，不能进用户正文。
                notify_ui_.error("日志配置更新失败，已保留原有配置");
            }
            log_config_.rtn_log_config(event_writer_);
            return;
        }
        case dztrader::FRAME_SET_AUTO_LOGIN: {
            // 定向: instance_id == name_。payload = JSON patch。
            // 流程: decode -> set_auto_login -> rtn
            // 失败: catch -> 日志 + notify_ui -> rtn (旧值)
            try {
                auto_login_config_.set_auto_login(decode_ext_inst_json<nlohmann::json>(view));
            } catch (const std::exception& e) {
                SPDLOG_ERROR("set auto login failed | error=\"{}\"", e.what());
                // 同上：e.what() 带 `| k=v`，不能进用户正文。
                notify_ui_.error("自动登录配置更新失败，已保留原有配置");
            }
            auto_login_config_.rtn_auto_login();
            return;
        }
        case dztrader::FRAME_FLUSH_LOG: {
            spdlog::default_logger()->flush();
            SPDLOG_INFO("log flushed by request");
            return;
        }
        default:
            break;
    }
}

void TdApi::process_event(TdEvent& event) {
    // 设计 §1.1 多账户路由: 按 TdEventType 路由到对应 AccountSession on_* 方法
    // - OnFrontConnected / OnFrontDisconnected: 用 td 版本 Field (含 account_id), 但
    //   AccountSession::on_front_connected / on_front_disconnected 签名非 const T&,
    //   不能用 dispatch<T> 模板, 单独走 handle_front_event 辅助
    // - 其余 td 事件: dispatch<T> 模板按 rsp->account_id 路由
    // - Unknown / 未处理类型: 兜底释放防泄漏
    switch (event.type) {
        case TdEventType::OnFrontConnected:
        case TdEventType::OnFrontDisconnected:
            handle_front_event(event);
            return;
        case TdEventType::OnRspAuthenticate:
            dispatch<OnRspAuthenticateField>(event, &AccountSession::on_rsp_authenticate);
            return;
        case TdEventType::OnTdRspUserLogin:
            dispatch<OnTdRspUserLoginField>(event, &AccountSession::on_rsp_user_login);
            return;
        case TdEventType::OnRspSettlementInfoConfirm:
            dispatch<OnRspSettlementInfoConfirmField>(event,
                                                      &AccountSession::on_rsp_settlement_confirm);
            return;
        case TdEventType::OnRspQryInstrument:
            dispatch<OnRspQryInstrumentField>(event, &AccountSession::on_rsp_qry_instrument);
            return;
        case TdEventType::OnRspQrySettlementInfo:
            dispatch<OnRspQrySettlementInfoField>(event,
                                                  &AccountSession::on_rsp_qry_settlement_info);
            return;
        case TdEventType::OnRtnOrder:
            dispatch<OnRtnOrderField>(event, &AccountSession::on_rtn_order);
            return;
        case TdEventType::OnRtnTrade:
            dispatch<OnRtnTradeField>(event, &AccountSession::on_rtn_trade);
            return;
        // C5: 补齐缺失的 SPI 事件 dispatch (AccountSession::on_* 已实现)
        case TdEventType::OnRspQryOrder:
            dispatch<OnRspQryOrderField>(event, &AccountSession::on_rsp_qry_order);
            return;
        case TdEventType::OnRspQryTradingAccount:
            dispatch<OnRspQryTradingAccountField>(event,
                                                  &AccountSession::on_rsp_qry_trading_account);
            return;
        case TdEventType::OnRspQryTransferSerial:
            dispatch<OnRspQryTransferSerialField>(event,
                                                  &AccountSession::on_rsp_qry_transfer_serial);
            return;
        case TdEventType::OnRspQryInvestorPosition:
            dispatch<OnRspQryInvestorPositionField>(event,
                                                    &AccountSession::on_rsp_qry_investor_position);
            return;
        case TdEventType::OnRspQryInvestorPositionDetail:
            dispatch<OnRspQryInvestorPositionDetailField>(
                event, &AccountSession::on_rsp_qry_investor_position_detail);
            return;
        case TdEventType::OnTdRspError:
            dispatch<OnTdRspErrorField>(event, &AccountSession::on_rsp_error);
            return;
        case TdEventType::OnRspOrderInsert:
            dispatch<OnRspOrderInsertField>(event, &AccountSession::on_rsp_order_insert);
            return;
        case TdEventType::OnRspOrderAction:
            dispatch<OnRspOrderActionField>(event, &AccountSession::on_rsp_order_action);
            return;
        case TdEventType::OnErrRtnOrderInsert:
            dispatch<OnErrRtnOrderInsertField>(event, &AccountSession::on_err_rtn_order_insert);
            return;
        case TdEventType::OnErrRtnOrderAction:
            dispatch<OnErrRtnOrderActionField>(event, &AccountSession::on_err_rtn_order_action);
            return;
        case TdEventType::OnRspFromBankToFutureByFuture:
            dispatch<OnRspFromBankToFutureByFutureField>(event, &AccountSession::on_rsp_transfer);
            return;
        case TdEventType::OnRtnFromBankToFutureByFuture:
            dispatch<OnRtnFromBankToFutureByFutureField>(event, &AccountSession::on_rtn_transfer);
            return;
        case TdEventType::OnRspFromFutureToBankByFuture:
            dispatch<OnRspFromFutureToBankByFutureField>(event,
                                                         &AccountSession::on_rsp_future_to_bank);
            return;
        case TdEventType::OnRtnFromFutureToBankByFuture:
            dispatch<OnRtnFromFutureToBankByFutureField>(event,
                                                         &AccountSession::on_rtn_future_to_bank);
            return;
        case TdEventType::OnErrRtnBankToFutureByFuture:
            dispatch<OnErrRtnBankToFutureByFutureField>(event,
                                                        &AccountSession::on_err_rtn_bank_to_future);
            return;
        case TdEventType::OnErrRtnFutureToBankByFuture:
            dispatch<OnErrRtnFutureToBankByFutureField>(event,
                                                        &AccountSession::on_err_rtn_future_to_bank);
            return;
        case TdEventType::OnRspQueryBankAccountMoneyByFuture:
            dispatch<OnRspQueryBankAccountMoneyByFutureField>(event,
                                                              &AccountSession::on_rsp_bank_balance);
            return;
        case TdEventType::OnRtnQueryBankBalanceByFuture:
            dispatch<OnRtnQueryBankBalanceByFutureField>(event,
                                                         &AccountSession::on_rtn_bank_balance);
            return;
        case TdEventType::OnErrRtnQueryBankBalanceByFuture:
            dispatch<OnErrRtnQueryBankBalanceByFutureField>(
                event, &AccountSession::on_err_rtn_bank_balance);
            return;
        // #936 银行发起/冲正 10 回调（只作外部资金变化事件源：置脏 + 通知）
        case TdEventType::OnRtnFromBankToFutureByBank:
            dispatch<OnRtnFromBankToFutureByBankField>(
                event, &AccountSession::on_rtn_bank_to_future_by_bank);
            return;
        case TdEventType::OnRtnFromFutureToBankByBank:
            dispatch<OnRtnFromFutureToBankByBankField>(
                event, &AccountSession::on_rtn_future_to_bank_by_bank);
            return;
        case TdEventType::OnRtnRepealFromBankToFutureByBank:
            dispatch<OnRtnRepealFromBankToFutureByBankField>(
                event, &AccountSession::on_rtn_repeal_bank_to_future_by_bank);
            return;
        case TdEventType::OnRtnRepealFromFutureToBankByBank:
            dispatch<OnRtnRepealFromFutureToBankByBankField>(
                event, &AccountSession::on_rtn_repeal_future_to_bank_by_bank);
            return;
        case TdEventType::OnRtnRepealFromBankToFutureByFuture:
            dispatch<OnRtnRepealFromBankToFutureByFutureField>(
                event, &AccountSession::on_rtn_repeal_bank_to_future_by_future);
            return;
        case TdEventType::OnRtnRepealFromFutureToBankByFuture:
            dispatch<OnRtnRepealFromFutureToBankByFutureField>(
                event, &AccountSession::on_rtn_repeal_future_to_bank_by_future);
            return;
        case TdEventType::OnRtnRepealFromBankToFutureByFutureManual:
            dispatch<OnRtnRepealFromBankToFutureByFutureManualField>(
                event, &AccountSession::on_rtn_repeal_bank_to_future_by_future_manual);
            return;
        case TdEventType::OnRtnRepealFromFutureToBankByFutureManual:
            dispatch<OnRtnRepealFromFutureToBankByFutureManualField>(
                event, &AccountSession::on_rtn_repeal_future_to_bank_by_future_manual);
            return;
        case TdEventType::OnErrRtnRepealBankToFutureByFutureManual:
            dispatch<OnErrRtnRepealBankToFutureByFutureManualField>(
                event, &AccountSession::on_err_rtn_repeal_bank_to_future_by_future_manual);
            return;
        case TdEventType::OnErrRtnRepealFutureToBankByFutureManual:
            dispatch<OnErrRtnRepealFutureToBankByFutureManualField>(
                event, &AccountSession::on_err_rtn_repeal_future_to_bank_by_future_manual);
            return;
        case TdEventType::OnRspUserPasswordUpdate:
            dispatch<OnRspUserPasswordUpdateField>(event,
                                                   &AccountSession::on_rsp_user_password_update);
            return;
        case TdEventType::OnRspTradingAccountPasswordUpdate:
            dispatch<OnRspTradingAccountPasswordUpdateField>(
                event, &AccountSession::on_rsp_trading_account_password_update);
            return;
        default:
            // 未处理类型 (Unknown 等) 兜底释放防泄漏
            SPDLOG_WARN("unexpected event in td | type={}", static_cast<int>(event.type));
            event.delete_data();
            return;
    }
}

void TdApi::handle_front_event(TdEvent& event) {
    // OnFrontConnected / OnFrontDisconnected 用 td 版本 Field (含 account_id)
    // AccountSession::on_front_connected() 无参数, on_front_disconnected(int reason) 非 const T&
    // 不能用 dispatch<T> 模板, 单独处理
    if (event.data == nullptr) {
        // push 端保证非 null, 这里防御性检查
        return;
    }
    std::string account_id;
    int reason = 0;
    if (event.type == TdEventType::OnFrontConnected) {
        auto* f = static_cast<OnTdFrontConnectedField*>(event.data);
        account_id = f->account_id;
    } else {
        auto* f = static_cast<OnTdFrontDisconnectedField*>(event.data);
        account_id = f->account_id;
        reason = f->reason;
    }
    auto* session = find_session(account_id);
    if (session == nullptr) {
        SPDLOG_WARN("front event for unknown account | type={} account={}",
                    magic_enum::enum_name(event.type), account_id);
        event.delete_data();
        return;
    }
    // 捕获 handler 前状态, 用于 Ready 翻转检测 (设计 §5.8 健康度广播)
    TdState before = session->state();
    try {
        if (event.type == TdEventType::OnFrontConnected) {
            session->on_front_connected();
        } else {
            session->on_front_disconnected(reason);
        }
    } catch (const dztrader::Exception& e) {
        SPDLOG_ERROR("handle front event failed | type={} account={} code={} error=\"{}\"",
                     magic_enum::enum_name(event.type), account_id, static_cast<int32_t>(e.code()),
                     e.what());
    } catch (const std::exception& e) {
        SPDLOG_ERROR("handle front event failed | type={} account={} error=\"{}\"",
                     magic_enum::enum_name(event.type), account_id, e.what());
    } catch (...) {
        SPDLOG_ERROR("handle front event failed | type={} account={} error=unknown_exception",
                     magic_enum::enum_name(event.type), account_id);
    }
    // handler 后状态: 进入/离开 Ready 时广播健康度 (设计 §5.8 per-account TdHealth 翻转)
    TdState after = session->state();
    if (before != TdState::Ready && after == TdState::Ready) {
        broadcast_health(account_id, TdHealth::Up);
    } else if (before == TdState::Ready && after != TdState::Ready) {
        broadcast_health(account_id, TdHealth::Down);
    }
    // 契约 account-status 场景 2: 前置连接/断开的三态翻转推送 (非 force, 同上)。
    // 异常不逃逸 (否则杀主循环 + 跳过尾部 delete 造成事件泄漏)
    try {
        write_account_status(account_id, account_state_of(after),
                             session->state_machine().status().date);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("account status push failed | account={} error=\"{}\"", account_id, e.what());
    } catch (...) {
        SPDLOG_ERROR("account status push failed | account={} error=unknown_exception", account_id);
    }
    event.delete_data();
}

void TdApi::handle_shutdown() {
    // 设计 §5.7 优雅退出: running_=false + disconnect 所有 AccountSession + stop PersistWriter
    // 幂等: running_ 已 false 时直接返回 (避免多次调用导致重复 disconnect/stop)
    if (!running_) {
        return;
    }
    SPDLOG_INFO("shutdown request received, exiting");
    running_ = false;
    // 1. 对每个 AccountSession 调用 disconnect() (CTP Release 同步等待 SPI 线程退出)
    //    异常不传播, 仅记日志 (符合 "宁肯乱码也不能崩溃")
    for (auto& [account_id, session] : sessions_) {
        try {
            // 进程关闭清理不是用户登出：不发「已登出」通知（ADR 0080 决策 5）。
            session->disconnect(/*notify_user=*/false);
        } catch (const std::exception& e) {
            SPDLOG_ERROR("disconnect failed on shutdown | account={} error=\"{}\"", account_id,
                         e.what());
        } catch (...) {
            SPDLOG_ERROR("disconnect unknown exception on shutdown | account={}", account_id);
        }
    }
    // 2. stop 两个 PersistWriter (各自 drain 残留队列 + join Writer 线程)
    stop_persist_writer(trade_persist_writer_, "trade");
    stop_persist_writer(market_persist_writer_, "market");
    SPDLOG_INFO("handle_shutdown completed");
}

void TdApi::connect_account(const shm::FrameView& view) {
    // 设计 §1.1: TD_CONNECT 帧的 payload 是 JSON {"account_id":"xxx"}
    // 解析 account_id 后委托给 connect_account_by_id (自动调度 / try_recover_login 共用)

    std::string account_id;
    try {
        auto j = decode_ext_inst_json<nlohmann::json>(view);
        account_id = j.value("account_id", "");
    } catch (const std::exception& e) {
        // 防御性路径: dzweb 入口已守卫, 不弹用户通知 (与 DISCONNECT 一致), 只留日志
        SPDLOG_WARN("td connect decode failed | error=\"{}\"", e.what());
        return;
    }
    if (account_id.empty()) {
        SPDLOG_WARN("td connect rejected | reason=empty_account_id");
        return;
    }
    connect_account_by_id(account_id, /*user_initiated=*/true);
}

void TdApi::connect_account_by_id(const std::string& account_id, bool user_initiated) {
    // 查 config_.accounts -> 构造 AccountSession -> open()
    // 异常不传播 (仅记日志 + 通知 UI), 符合 "宁肯乱码也不能崩溃"

    // 1. 查 config_.accounts 找 AccountConfig (用 find_account_in 纯函数)
    const auto* cfg = find_account_in(config_, account_id);
    if (cfg == nullptr) {
        SPDLOG_WARN("td connect rejected | reason=account_not_found account={}", account_id);
        if (user_initiated) {
            notify_ui_.error(std::format("未找到账户 {} 的配置", account_id));
        }
        return;
    }
    if (!cfg->enabled) {
        SPDLOG_WARN("td connect rejected | reason=account_disabled account={}", account_id);
        if (user_initiated) {
            notify_ui_.error(std::format("账户 {} 已禁用", account_id));
        }
        return;
    }

    // 2. sessions_ 已存在该 account_id 则跳过 (幂等)
    if (find_session(account_id) != nullptr) {
        SPDLOG_INFO("td connect skipped | reason=already_connected account={}", account_id);
        return;
    }

    // 3. 收集所有 enabled 前置地址 (无 enabled 时拒连, 对齐 MD)
    std::vector<std::string> front_addrs;
    for (const auto& f : cfg->ext.frontends) {
        if (f.enabled && !f.address.empty()) {
            front_addrs.push_back(f.address);
        }
    }
    if (front_addrs.empty()) {
        SPDLOG_WARN("td connect rejected | reason=no_frontends account={}", account_id);
        if (user_initiated) {
            notify_ui_.error(std::format("账户 {} 未配置交易柜台连接地址", account_id));
        }
        return;
    }

    // 4. flow_dir: cfg->ext.flow_dir 优先 (用户指定), 否则用 flow_dir_ / account_id (每账户独立)
    //    account_id 的契约字符集已排除路径分隔符与点号（ADR 0057；dzweb 入口与网关加载 /
    //    每次配置变更都经 validate() 校验），因此可直接作单级目录名。
    std::filesystem::path session_flow_dir;
    if (!cfg->ext.flow_dir.empty()) {
        session_flow_dir = cfg->ext.flow_dir;
    } else {
        session_flow_dir = flow_dir_ / account_id;
    }
    std::error_code ec;
    std::filesystem::create_directories(session_flow_dir, ec);
    if (ec) {
        SPDLOG_ERROR("td connect flow dir create failed | account={} path={} error=\"{}\"",
                     account_id, session_flow_dir.string(), ec.message());
        if (user_initiated) {
            // 正文纯 prose（review-checklist §2.6）：ec.message() 是系统错误文本，
            // 在正文里像日志字段；具体路径与错误留在上面那行日志。
            notify_ui_.error(
                std::format("账户 {} 登录所需本地目录创建失败，无法连接交易柜台", account_id));
        }
        return;
    }

    // 5. 构造 AccountSession 并 open (异常不传播, 仅记日志 + 通知 UI)
    try {
        auto session = std::make_unique<AccountSession>(
            account_id, *order_id_meta_, event_writer_,
            PersistWriters{*trade_persist_writer_, *market_persist_writer_}, event_queue_,
            timer_queue_,
            [this, account_id](dztrader::AccountState state) {
                // 契约 account-status: 会话内直调状态机的路径 (连接超时) 经统一出口推送
                write_account_status(account_id, state, "");
            },
            // 无会话拒单分配器指针: 登录日装载用 max(DB MAX, 该分配器已分配值) 抬高 seq 起点
            &no_session_seq_,
            [this, account_id](dztrader::NotifyLevel level, std::string message, bool popup) {
                // 持久化通知 (登录 flush 屏障超时 ERROR) 转发 UI; 主循环线程同步调用 (安全)
                // ADR 0080 决策 7: 带上账户维度 —— 该会话的所有通知都进消息中心，折叠指纹
                // 需要 account_id 才能把不同账户的同类消息区分开（PersistWriter 的进程级
                // 回调不带账户维度，保持 3 参）。
                notify_ui_.notify(level, std::move(message), popup, account_id);
            });
        // ADR 0056 决策 3/4 / ADR 0080 决策 5: 展示名下发给会话（通知正文用），
        // 必须在 open() 之前 —— 登录链第一次成功通知就可能用到它。
        session->set_account_display_name(cfg->account_name);
        // ADR 0055: 查询通道最小发送间隔（契约 td-config qry_min_interval_ms）
        session->set_query_min_interval(std::chrono::milliseconds(config_.qry_min_interval_ms));
        // #579: 注入本次登录要用的三层交易规则快照（拍平结果按内容去重，装载期按合约挂指针）。
        // 必须在 open() 之前 —— 登录链装载合约时要按当前快照解析每合约的规则块。
        session->set_trading_rules(make_rules_snapshot(account_id));
        // #585: 合规监测配置（风控开关有效值 + 账户级阈值）。阈值**不参与三层拍平**——
        // 三个指标是账户级日累计，不是每合约下单规则；开关与规则快照同源（effective_risk_enabled）。
        session->set_compliance_config(effective_risk_enabled(config_, account_id),
                                       cfg->compliance_thresholds);
        // #586: 暂停交易开关（合规 5.5.1）。必须在 open() 之前下发——登录成功后立刻可下单，
        // 若「下发」排在 open() 之后，登录链里任何在此窗口内发生的报单都会按旧值放行。
        // fail-closed 的保护在配置层（`effective_trading_paused`：配置里找不到该账户 = 暂停），
        // 会话成员默认值只是「配置默认值」的镜像（false）。
        session->set_trading_paused(effective_trading_paused(config_, account_id));
        // #624 / ADR 0071 决策 5: 合约字典持久化开关（契约 td-config §2.2 的
        // `sync_instruments`）。必须在 open() 之前下发 —— 登录链装载合约时就要知道该不该攒批。
        // 默认 false（配置缺失即不落库），因此这里不再有 fail-closed 保护：漏下发只会让
        // 合约表不更新，不会产生错误数据。
        session->set_sync_instruments(cfg->sync_instruments);
        // #931: U 改密成功后会话回写内存密码并调本回调同步进程内配置与磁盘（契约
        // td-account-ops）；必须在 open() 之前注入。
        session->set_login_password_sync([this, account_id](const std::string& new_password) {
            sync_account_password(account_id, new_password);
        });
        session->open(session_flow_dir.string(), front_addrs, cfg->ext.broker_id, cfg->ext.password,
                      cfg->ext.auth_code, cfg->ext.app_id);
        // 注入独立只读连接提供器: 登录日装载当日订单/成交基准 (契约 td-data-sync §3).
        // ensure_read_db 按需重开 (文件缺失时降级 -> 装载失败按登录失败处理).
        session->set_read_db_provider([this]() -> SQLite::Database* {
            ensure_read_db();
            return read_db_.get();
        });
        sessions_[account_id] = std::move(session);
        // 契约 account-status/td-status 场景 3: 新会话建立即推 LoggingIn + 首帧 RTN_TD_STATUS/
        // RTN_PROGRESS (update_status 同时写 2018 三态, 取代原先只推三态的 write_account_status)
        update_status(account_id);
        SPDLOG_INFO("td account connected | account={} fronts={}", account_id, front_addrs.size());
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td connect failed | account={} error=\"{}\"", account_id, e.what());
        if (user_initiated) {
            // 同上：e.what() 不进程正文；失败原因由账户卡片的上次失败态承载。
            notify_ui_.error("账户连接失败，请查看日志或账户卡片的上次失败原因");
        }
    }
}

void TdApi::disconnect_account(const shm::FrameView& view) {
    // 设计 §1.1: TD_DISCONNECT 帧的 payload 是 JSON {"account_id":"xxx"}
    // 解析 account_id 后委托给 disconnect_account_by_id (自动调度共用)

    std::string account_id;
    try {
        auto j = decode_ext_inst_json<nlohmann::json>(view);
        account_id = j.value("account_id", "");
    } catch (const std::exception& e) {
        SPDLOG_WARN("td disconnect decode failed | error=\"{}\"", e.what());
        return;
    }
    if (account_id.empty()) {
        SPDLOG_WARN("td disconnect rejected | reason=empty_account_id");
        return;
    }
    disconnect_account_by_id(account_id);
}

void TdApi::disconnect_account_by_id(const std::string& account_id) {
    // find_session -> disconnect() -> erase。无 session 时 no-op。
    auto* session = find_session(account_id);
    if (session == nullptr) {
        SPDLOG_INFO("td disconnect skipped | reason=no_session account={}", account_id);
        return;
    }
    try {
        // 用户主动登出入口（含跨日主动登出 / RemoveAccount 的会话销毁）：默认
        // `notify_user=true`，会话发一条「账户 X 已登出」INFO 进消息中心（ADR 0080 决策 5）。
        // 进程关闭的两处显式传 false（见 ~TdApi / handle_shutdown）。
        session->disconnect();
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td disconnect failed | account={} error=\"{}\"", account_id, e.what());
    }
    // 契约 td-connection / progress 骨架: 登出结果必须推一次终态（RTN_TD_STATUS +
    // RTN_PROGRESS current=min）再删会话, 否则前端只能等快照刷新才知道已登出。
    // 用 update_status 统一出口: 它同时写 2018 三态 (Offline 恒推分支保证必达)。
    update_status(account_id);
    // 先推终态再清缓存: 清掉重推键与三态缓存, 避免同 account_id 重连时被当成「未变化」而漏推。
    account_last_published_.erase(account_id);
    account_last_state_.erase(account_id);
    login_last_observed_state_.erase(account_id);  // #791 锁号扫描的观察历史随会话销毁
    sessions_.erase(account_id);
    SPDLOG_INFO("td account disconnected | account={}", account_id);
}

void TdApi::on_order_req(const shm::FrameView& view) {
    // 契约 td-order: TD_ORDER_REQ 是 basic 广播帧, payload = dztrader::OrderReq (memcpy 解析,
    // 避免对齐问题), 按 payload account_id 归属路由: 每个 td 网关进程读所有下单帧, 只处理
    // account_id 在本进程配置中的订单.

    // 1. 校验 frame_size 足够容纳 dztrader::FrameHeader + dztrader::OrderReq (防止截断帧误读)
    constexpr auto kMinFrameSize = sizeof(dztrader::FrameHeader) + sizeof(dztrader::OrderReq);
    if (view.frame_size() < kMinFrameSize) {
        SPDLOG_WARN("td order req rejected | reason=short_payload frame_size={} expected={}",
                    view.frame_size(), sizeof(dztrader::OrderReq));
        return;
    }
    dztrader::OrderReq req;
    std::memcpy(&req, &view.payload<dztrader::OrderReq>(), sizeof(dztrader::OrderReq));

    // 2. account_id 空 = 帧不完整, 拒绝; 不在本进程配置中 = 其他 td 网关实例的账户, 忽略
    if (req.account_id[0] == '\0') {
        SPDLOG_WARN("td order req rejected | reason=empty_account_id order_id={}", req.order_id);
        return;
    }
    if (find_account_in(config_, req.account_id) == nullptr) {
        SPDLOG_DEBUG("td order req ignored | reason=account_not_in_config account={} order_id={}",
                     req.account_id, req.order_id);
        return;
    }

    // 3. find_session, 调用 place_order
    auto* session = find_session(req.account_id);
    if (session == nullptr) {
        // 账户已配置但无运行中会话 (未连接 / 已断开): 拒单也必须分配账户级 seq 并落库/推帧
        // (#13; 契约 td-data-sync §3 "无会话拒单也必须分配账户级 seq 并落库/推帧"),
        // 否则委托列表与统计缺行, 且消费者水位看不到该事件.
        SPDLOG_WARN("td order req rejected | reason=no_session account={} order_id={}",
                    req.account_id, req.order_id);
        const std::string account_id(req.account_id);
        const auto* const cfg = find_account_in(config_, req.account_id);
        const std::string display_name =
            account_display_name(account_id, cfg != nullptr ? cfg->account_name : std::string{});
        try {
            // date/time 用本地自然日/本地秒 (无会话时无交易日可用 — 已知限制, 组件文档登记).
            const auto now = std::chrono::system_clock::now();
            const std::time_t now_time = std::chrono::system_clock::to_time_t(now);
            std::tm local{};
#ifdef _WIN32
            localtime_s(&local, &now_time);
#else
            localtime_r(&now_time, &local);
#endif
            const int32_t date = dztrader::Date::from_year_month_day(
                                     local.tm_year + 1900, local.tm_mon + 1, local.tm_mday)
                                     .days_since_epoch();
            const int32_t time = local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec;
            OrderRecord rec = build_no_session_reject(req, date, time, "账户未连接");
            // 先分配 seq 再写帧/落库: 同事件两路同值, 帧序 = seq 序 (契约 td-data-sync §2).
            rec.base.seq = no_session_seq_.next(account_id);
            platform::write_struct(event_writer_, dztrader::FRAME_ORDER_REPORT, rec.base);
            trade_persist_writer_->enqueue(PersistTask{PersistTask::Kind::Order, rec});
        } catch (const std::exception& e) {
            SPDLOG_ERROR("td no_session reject failed | account={} order_id={} error=\"{}\"",
                         account_id, req.order_id, e.what());
        }
        // 补齐无会话下单失败的 NOTIFY_UI（ADR 0098 决策 3/4；#1310）：既有 ORDER_REPORT
        // 拒绝帧与落库保持不变；本地状态校验类 popup=false 只进消息中心，payload 显式带
        // account_id（此路径没有会话侧 notify lambda 注入账户维度）。
        notify_ui_.warn(order_failed_message(display_name, account_id, req.instrument_id,
                                             req.order_id, {}, "账户未连接"),
                        /*popup=*/false, account_id);
        return;
    }
    try {
        session->place_order(req);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td place_order failed | account={} order_id={} error=\"{}\"", req.account_id,
                     req.order_id, e.what());
    }
}

void TdApi::on_cancel_req(const shm::FrameView& view) {
    // 契约 td-order: TD_ORDER_CANCEL_REQ 是 basic 广播帧, payload = dztrader::OrderCancelReq
    // (order_id + account_id), 按 payload account_id 归属路由 (与 on_order_req 相同).

    // 1. 校验 frame_size 足够容纳 dztrader::FrameHeader + dztrader::OrderCancelReq
    constexpr auto kMinFrameSize = sizeof(dztrader::FrameHeader) + sizeof(dztrader::OrderCancelReq);
    if (view.frame_size() < kMinFrameSize) {
        SPDLOG_WARN("td cancel req rejected | reason=short_payload frame_size={} expected={}",
                    view.frame_size(), sizeof(dztrader::OrderCancelReq));
        return;
    }
    dztrader::OrderCancelReq cancel_req;
    std::memcpy(&cancel_req, &view.payload<dztrader::OrderCancelReq>(),
                sizeof(dztrader::OrderCancelReq));

    // 2. account_id 空 = 帧不完整, 拒绝; 不在本进程配置中 = 其他 td 网关实例的账户, 忽略
    if (cancel_req.account_id[0] == '\0') {
        SPDLOG_WARN("td cancel req rejected | reason=empty_account_id order_id={}",
                    cancel_req.order_id);
        return;
    }
    if (find_account_in(config_, cancel_req.account_id) == nullptr) {
        SPDLOG_DEBUG("td cancel req ignored | reason=account_not_in_config account={} order_id={}",
                     cancel_req.account_id, cancel_req.order_id);
        return;
    }

    // 3. find_session, 调用 cancel_order
    auto* session = find_session(cancel_req.account_id);
    if (session == nullptr) {
        SPDLOG_WARN("td cancel req rejected | reason=no_session account={} order_id={}",
                    cancel_req.account_id, cancel_req.order_id);
        return;
    }
    try {
        // #583: 内部返回三态（全部发出 / 部分发出 / 无可撤）—— bool 会把「用户点了个已结束
        // 的单」（正常竞态）与「有 leg 没撤出去」（要排查）混成同一个 false。
        // 公开 C API 不受影响，柜台是否受理仍由 ORDER_REPORT 体现。
        const CancelOutcome outcome = session->cancel_order(cancel_req.order_id);
        switch (outcome) {
            case CancelOutcome::AllSent:
                break;  // 逐 leg 的 INFO 日志已在 cancel_order 内落
            case CancelOutcome::PartiallySent:
                SPDLOG_WARN("td cancel partially sent | account={} order_id={}",
                            cancel_req.account_id, cancel_req.order_id);
                break;
            case CancelOutcome::NothingToCancel:
                SPDLOG_INFO("td cancel has nothing to cancel | account={} order_id={}",
                            cancel_req.account_id, cancel_req.order_id);
                break;
        }
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td cancel_order failed | account={} order_id={} error=\"{}\"",
                     cancel_req.account_id, cancel_req.order_id, e.what());
    }
}

void TdApi::handle_batch_cancel_req(const shm::FrameView& view) {
    // 契约 td-order「批量撤单」：JSON ext 帧（无 instance_id，事件通道广播）。
    // 范围按**条件**（账户 + 可选合约），不是勾选的 order_id 集合——前端要按勾选撤时循环
    // 调既有单笔撤单端点即可（契约 rest §2.9.13），不必让本帧变成两个语义。
    const auto* payload = reinterpret_cast<const char*>(view.ext_payload());
    const std::string_view payload_text(payload, view.ext_payload_size());

    platform::BatchCancelReq req;
    try {
        req = nlohmann::json::parse(payload_text.begin(), payload_text.end())
                  .get<platform::BatchCancelReq>();
    } catch (const std::exception& e) {
        // 解析失败 / 字段类型不符：没有 RSP 可回（没有可靠的 request_id 与 account_id 关联
        // 键），只记 WARN。契约 td-order 的校验表明确这两种情形不产生 RSP。
        SPDLOG_WARN("td batch cancel req rejected | reason=parse_failed error=\"{}\"", e.what());
        return;
    }
    // `request_id` 是关联键：缺失 / 非正时回 RSP 也无法被 dzweb 认领，等同解析失败。
    if (req.request_id <= 0) {
        SPDLOG_WARN("td batch cancel req rejected | reason=invalid_request_id request_id={}",
                    req.request_id);
        return;
    }
    if (req.account_id.empty()) {
        SPDLOG_WARN("td batch cancel req rejected | reason=empty_account_id request_id={}",
                    req.request_id);
        return;
    }

    // 归属过滤：不在本进程配置 = 该请求属于另一个网关。**不回 RSP**——回了会让 dzweb 收到
    // 重复 RSP（每个网关各回一条），而它按 request_id 只能认领一次。
    if (find_account_in(config_, req.account_id) == nullptr) {
        SPDLOG_DEBUG("td batch cancel req ignored | reason=account_not_in_config account={}",
                     req.account_id);
        return;
    }

    platform::BatchCancelRsp rsp;
    rsp.request_id = req.request_id;
    rsp.account_id = req.account_id;
    rsp.instrument_id = req.instrument_id;

    AccountSession* session = find_session(req.account_id);
    if (session == nullptr) {
        // 账户已配置但**无运行中会话**：这是本网关对该请求的**终态答复**，必须回 RSP
        // （dzweb 在等它结束等待）。error_id 用 1（非 0 即失败；数值本身不对外，理由在
        // error_msg 与日志里）。
        rsp.error_id = 1;
        rsp.error_msg = "no_session";
        SPDLOG_WARN("td batch cancel rejected | reason=no_session account={} request_id={}",
                    req.account_id, req.request_id);
        if (!platform::write_ext_json(event_writer_, dztrader::FRAME_TD_BATCH_CANCEL_RSP, rsp)) {
            SPDLOG_ERROR("td batch cancel rsp write failed | account={} request_id={}",
                         req.account_id, req.request_id);
        }
        return;
    }

    try {
        const AccountSession::BatchCancelCounts counts =
            session->cancel_orders_batch(req.instrument_id);
        rsp.matched = counts.matched;
        rsp.accepted = counts.accepted;
        rsp.skipped = counts.skipped;
        rsp.failed = counts.failed;
        rsp.leg_failed = counts.leg_failed;
        if (!counts.executed) {
            // 没执行（未就绪 / 活委托基准不可用）：用 error_id 表达，而不是报成
            // 「matched=0 的成功」。两者对用户的意义完全不同——后者是「确实没有可撤的单」。
            // 四个计数保持 0 且彼此自洽（0 == 0 + 0 + 0）。
            rsp.error_id = 1;
            rsp.error_msg = "not_ready";
        }
    } catch (const std::exception& e) {
        // 异常不得穿过主循环：转成 RSP 的 error_id，让等待方拿到明确结果而不是超时。
        SPDLOG_ERROR("td batch cancel failed | account={} request_id={} error=\"{}\"",
                     req.account_id, req.request_id, e.what());
        rsp.error_id = 1;
        rsp.error_msg = e.what();
    }
    if (!platform::write_ext_json(event_writer_, dztrader::FRAME_TD_BATCH_CANCEL_RSP, rsp)) {
        SPDLOG_ERROR("td batch cancel rsp write failed | account={} request_id={}", req.account_id,
                     req.request_id);
    }
}

void TdApi::handle_refresh_req(const shm::FrameView& view) {
    // 契约 td-refresh: JSON ext 帧（无 instance_id），payload {account_id, request_id?}。
    // 只对 Ready 会话置脏一次；查询受账户级通道合并/限速，不保证立即发送。
    const auto* payload = reinterpret_cast<const char*>(view.ext_payload());
    const std::string_view payload_text(payload, view.ext_payload_size());
    TdRefreshReq req;
    std::string parse_error;
    if (!parse_td_refresh_req(payload_text, &req, &parse_error)) {
        SPDLOG_WARN("td refresh req rejected | reason={}", parse_error);
        return;
    }
    const std::string& account_id = req.account_id;

    if (find_account_in(config_, account_id) == nullptr) {
        // 未配置账户（本进程没有该账户）：忽略并 WARN（契约 td-refresh §校验）。
        SPDLOG_WARN("td refresh req ignored | reason=account_not_in_config account={}", account_id);
        return;
    }
    auto* session = find_session(account_id);
    if (session == nullptr) {
        SPDLOG_WARN("td refresh req ignored | reason=no_session account={}", account_id);
        return;
    }
    if (!session->request_fund_refresh()) {
        SPDLOG_WARN("td refresh req ignored | reason=not_ready account={}", account_id);
        return;
    }
    SPDLOG_INFO("td refresh req accepted | account={} request_id={}", account_id, req.request_id);
}

void TdApi::handle_password_update_req(const shm::FrameView& view) {
    // 契约 td-account-ops「修改密码」/ #931：JSON ext 帧（无 instance_id），payload schema
    // 见 platform::PasswordUpdateReq（校验规则在 parse_td_password_update_req）。
    const auto* payload = reinterpret_cast<const char*>(view.ext_payload());
    const std::string_view payload_text(payload, view.ext_payload_size());
    TdPasswordUpdateReq req;
    std::string parse_error;
    if (!parse_td_password_update_req(payload_text, &req, &parse_error)) {
        // 非法请求：只记 WARN 丢弃，不写帧、不通知；原因码不含任何密码值。
        SPDLOG_WARN("td password update req rejected | reason={}", parse_error);
        return;
    }
    const AccountConfig* cfg = find_account_in(config_, req.account_id);
    if (cfg == nullptr) {
        // 未配置账户（属于另一个网关）：只记日志丢弃，不写帧、不通知。
        SPDLOG_DEBUG(
            "td password update req ignored | reason=account_not_in_config account={} "
            "password_type={} request_id={}",
            req.account_id, req.password_type, req.request_id);
        return;
    }

    AccountSession* session = find_session(req.account_id);
    // 无会话 / 会话未就绪 / CTP 同步发送失败统一为本地失败：error_id=1 + 可读原因，
    // 不等待异步响应（无归属回调）。无会话 / 未就绪时不会调用 CTP。
    const std::string failure_reason =
        session == nullptr ? std::string("账户未就绪") : session->request_password_update(req);
    if (failure_reason.empty()) {
        return;  // 已发出，由会话的 OnRsp / OnRspError 收口 RSP 与通知
    }

    platform::PasswordUpdateRsp rsp;
    rsp.account_id = req.account_id;
    rsp.password_type = req.password_type;
    rsp.error_id = 1;
    rsp.error_msg = failure_reason;
    rsp.time = 0;
    rsp.request_id = req.request_id;
    if (!platform::write_ext_json(event_writer_, dztrader::FRAME_TD_PASSWORD_UPDATE_RSP, rsp)) {
        SPDLOG_ERROR(
            "td password update rsp write failed | account={} password_type={} request_id={}",
            req.account_id, req.password_type, req.request_id);
    }
    notify_ui_.error(
        password_update_failed_message(account_display_name(req.account_id, cfg->account_name),
                                       req.password_type, failure_reason),
        /*popup=*/false, req.account_id);
    SPDLOG_WARN(
        "td password update rejected | reason=local_failure account={} password_type={} "
        "request_id={} error_id=1",
        req.account_id, req.password_type, req.request_id);
}

void TdApi::handle_transfer_req(const shm::FrameView& view) {
    // 契约 td-account-ops「出入金」/ #932：JSON ext 帧（无 instance_id），payload schema
    // 见 platform::TransferReq（校验规则在 parse_td_transfer_req）。
    const auto* payload = reinterpret_cast<const char*>(view.ext_payload());
    const std::string_view payload_text(payload, view.ext_payload_size());
    TdTransferReq req;
    std::string parse_error;
    if (!parse_td_transfer_req(payload_text, &req, &parse_error)) {
        // 非法请求：只记 WARN 丢弃，不写帧、不通知；原因码不含任何密码值。
        SPDLOG_WARN("td transfer req rejected | reason={}", parse_error);
        return;
    }
    const AccountConfig* cfg = find_account_in(config_, req.account_id);
    if (cfg == nullptr) {
        // 未配置账户（属于另一个网关）：只记日志丢弃，不写帧、不通知。
        SPDLOG_DEBUG(
            "td transfer req ignored | reason=account_not_in_config account={} trade_code={} "
            "request_id={}",
            req.account_id, req.trade_code, req.request_id);
        return;
    }

    AccountSession* session = find_session(req.account_id);
    // 无会话 / 会话未就绪 / CTP 同步发送失败统一为本地失败：error_id=1 + 可读原因，
    // 不等待异步响应（无归属回调）。无会话 / 未就绪时不会调用 CTP。
    const std::string failure_reason =
        session == nullptr ? std::string("账户未就绪") : session->request_transfer(req);
    if (failure_reason.empty()) {
        return;  // 已发出，由会话的 OnRsp / OnRtn / OnErrRtn 收口帧与通知
    }

    platform::TransferRsp rsp;
    rsp.account_id = req.account_id;
    rsp.request_id = req.request_id;
    rsp.trade_code = req.trade_code;
    rsp.error_id = 1;
    rsp.error_msg = failure_reason;
    rsp.trade_amount = req.trade_amount;
    rsp.transfer_status.clear();
    // 本地失败无 CTP TradeTime：契约 time=-1 表示缺失/非法（0 会被误读为午夜）。
    rsp.time = -1;
    if (!platform::write_ext_json(event_writer_, dztrader::FRAME_TD_TRANSFER_RSP, rsp)) {
        SPDLOG_ERROR("td transfer rsp write failed | account={} trade_code={} request_id={}",
                     req.account_id, req.trade_code, req.request_id);
    }
    notify_ui_.error(
        transfer_failed_message(account_display_name(req.account_id, cfg->account_name),
                                req.trade_code, req.trade_amount, failure_reason),
        /*popup=*/false, req.account_id);
    SPDLOG_WARN(
        "td transfer rejected | reason=local_failure account={} trade_code={} request_id={} "
        "error_id=1",
        req.account_id, req.trade_code, req.request_id);
}

void TdApi::handle_bank_balance_req(const shm::FrameView& view) {
    // 契约 td-account-ops「银行余额查询」/ #934：JSON ext 帧（无 instance_id），payload schema
    // 见 platform::BankBalanceReq（校验规则在 parse_td_bank_balance_req）。
    const auto* payload = reinterpret_cast<const char*>(view.ext_payload());
    const std::string_view payload_text(payload, view.ext_payload_size());
    TdBankBalanceReq req;
    std::string parse_error;
    if (!parse_td_bank_balance_req(payload_text, &req, &parse_error)) {
        // 非法请求：只记 WARN 丢弃，不写帧、不通知；原因码不含任何密码值。
        SPDLOG_WARN("td bank balance req rejected | reason={}", parse_error);
        return;
    }
    if (find_account_in(config_, req.account_id) == nullptr) {
        // 未配置账户（属于另一个网关）：只记日志丢弃，不写帧、不通知。
        SPDLOG_DEBUG(
            "td bank balance req ignored | reason=account_not_in_config account={} request_id={}",
            req.account_id, req.request_id);
        return;
    }

    AccountSession* session = find_session(req.account_id);
    // 无会话 / 会话未就绪 / 已有在途 / CTP 同步发送失败统一为本地失败：error_id=1 + 可读原因，
    // 不等待异步响应（无归属回调）。不写 NOTIFY_UI，不进消息中心。
    const std::string failure_reason =
        session == nullptr ? std::string("账户未就绪") : session->request_bank_balance(req);
    if (failure_reason.empty()) {
        return;  // 已发出，由会话的 OnRsp / OnRtn / OnErrRtn 收口帧
    }

    platform::BankBalanceRsp rsp;
    rsp.request_id = req.request_id;
    rsp.account_id = req.account_id;
    rsp.bank_id = req.bank_id;
    rsp.bank_account = req.bank_account;
    rsp.currency_id = req.currency_id;
    rsp.bank_use_amount = std::nullopt;
    rsp.bank_fetch_amount = std::nullopt;
    rsp.error_id = 1;
    rsp.error_msg = failure_reason;
    rsp.time = -1;
    if (!platform::write_ext_json(event_writer_, dztrader::FRAME_TD_BANK_BALANCE_RSP, rsp)) {
        SPDLOG_ERROR("td bank balance rsp write failed | account={} request_id={}", req.account_id,
                     req.request_id);
    }
    SPDLOG_WARN(
        "td bank balance rejected | reason=local_failure account={} request_id={} error_id=1",
        req.account_id, req.request_id);
}

void TdApi::update_status(const std::string& account_id, bool publish_progress) {
    // 设计 §5.8: 推 dztrader::FRAME_TD_RTN_STATUS, payload 为 TdStatus JSON (per-account)
    // 账户级帧 instance_id = account_id（总则 §5 / ADR 0056），不用「网关名:账户ID」复合键
    auto* session = find_session(account_id);
    if (session == nullptr) {
        return;
    }
    try {
        const auto& status = session->state_machine().status();
        const ComplianceCounters& compliance = session->compliance_counters();
        // 契约 td-status §3: payload 冗余携带 account_id 供消费方定位与自校验（硬要求，
        // 空值会被前端整帧丢弃）。状态机刻意不持有 account_id（td_state.h 的设计说明:
        // per-account 实例由 AccountSession 管理），因此在本函数——唯一写帧点——补上；
        // 一次覆盖主循环 sweep / report_state / 快照三条路径（#508）。
        // 未知枚举计数与合规计数随状态帧带出 (契约 td-status §2.3), 拼接口径在
        // td_status_payload_for.
        platform::write_ext_inst_json_obj(
            event_writer_, dztrader::FRAME_TD_RTN_STATUS, account_id,
            td_status_payload_for(status, account_id, session->unknown_enum_counts(), compliance));

        if (publish_progress) {
            // 同步推送 RTN_PROGRESS（per-account, 与 RTN_TD_STATUS 的 progress 字段一致）。
            // 合规计数驱动的重推不重复推进度帧（进度没变，推它是浪费）。
            nlohmann::json prog = {{"min", status.progress_min},
                                   {"max", status.progress_max},
                                   {"current", status.progress_current}};
            if (!status.progress_desc.empty()) {
                prog["desc"] = status.progress_desc;
            }
            platform::write_ext_inst_json_obj(event_writer_, dztrader::FRAME_RTN_PROGRESS,
                                              account_id, prog);
        }

        // 契约 account-status: 2018 三态去重推送 (与 2104 同一异常保护, 异常路径一致)
        write_account_status(account_id, account_state_of(status.state), status.date);

        // 记录本次推送键: 主循环 sweep 据此只在状态字段 / 合规计数变化时重推
        // (契约 td-status §3 触发场景 1)
        account_last_published_[account_id] = td_status_publish_key(status, compliance);
    } catch (const dztrader::Exception& e) {
        SPDLOG_ERROR("update_status failed | account={} code={} error=\"{}\"", account_id,
                     static_cast<int32_t>(e.code()), e.what());
    } catch (const std::exception& e) {
        SPDLOG_ERROR("update_status failed | account={} error=\"{}\"", account_id, e.what());
    }
}

void TdApi::write_account_status(const std::string& account_id,
                                 dztrader::AccountState state,
                                 const std::string& date,
                                 bool force) {
    // 帧内交易日在此归一 (非 Ready 恒 0), 判重与写帧共用同一值
    const int32_t next_date = account_status_date(state, date);
    auto& last = account_last_state_[account_id];
    if (!should_push_account_status(last.state, last.date, state, next_date, force)) {
        return;  // 三态未翻转且交易日未变, 不重复推 (Offline 恒推, 供删账户/崩溃兜底语义)
    }
    last.state = state;
    last.date = next_date;
    dztrader::AccountStatus status{};
    dztrader::copy_string(status.account_id, account_id.c_str(), true);
    dztrader::copy_string(status.gateway_name, name_.c_str(), true);
    status.state = state;
    status.date = dztrader::Date{next_date};
    platform::write_struct(event_writer_, dztrader::FRAME_ACCOUNT_STATUS, status);
}

void TdApi::report_account_status_all() {
    for (const auto& acct : config_.accounts) {
        if (auto* session = find_session(acct.account_id); session != nullptr) {
            const auto& st = session->state_machine().status();
            write_account_status(acct.account_id,
                                 account_state_of(session->state_machine().state()), st.date,
                                 /*force=*/true);
        } else {
            write_account_status(acct.account_id, dztrader::AccountState::Offline, "",
                                 /*force=*/true);
        }
    }
}

void TdApi::handle_query_account_status(const std::byte* frame) {
    const shm::FrameView view(frame);
    constexpr auto kMin = sizeof(dztrader::FrameHeader) + sizeof(dztrader::AccountStatusReq);
    if (view.frame_size() < kMin) {
        SPDLOG_WARN("td query account status rejected | reason=short_payload frame_size={}",
                    view.frame_size());
        return;
    }
    dztrader::AccountStatusReq req;
    std::memcpy(&req, &view.payload<dztrader::AccountStatusReq>(), sizeof(req));
    std::vector<std::string> configured;
    configured.reserve(config_.accounts.size());
    for (const auto& a : config_.accounts) {
        configured.emplace_back(a.account_id);
    }
    if (!account_query_matches(configured, req.account_id)) {
        return;  // 不在本网关配置, 交 master 兜底
    }
    if (req.account_id[0] == '\0') {
        report_account_status_all();
        return;
    }
    if (auto* session = find_session(std::string(req.account_id)); session != nullptr) {
        write_account_status(std::string(req.account_id),
                             account_state_of(session->state_machine().state()),
                             session->state_machine().status().date, /*force=*/true);
    } else {
        write_account_status(std::string(req.account_id), dztrader::AccountState::Offline, "",
                             /*force=*/true);
    }
}

void TdApi::broadcast_health(const std::string& account_id, TdHealth now) {
    // 设计 §5.8: per-account 健康度翻转检测 + NOTIFY_TD_CONNECTED/DISCONNECTED 广播
    // 仅在 health 翻转时发送, 避免重复广播。账户级帧 instance_id = account_id (ADR 0056)
    auto& last = account_health_[account_id];  // 不存在则默认插入 TdHealth::Down (=0)
    if (now == last) {
        return;  // 未翻转, 不重复广播
    }
    last = now;
    try {
        if (now == TdHealth::Up) {
            platform::write_ext_inst_raw(event_writer_, dztrader::FRAME_NOTIFY_TD_CONNECTED,
                                         account_id);
        } else {
            platform::write_ext_inst_raw(event_writer_, dztrader::FRAME_NOTIFY_TD_DISCONNECTED,
                                         account_id);
        }
        SPDLOG_INFO("health broadcast | account={} health={}", account_id,
                    magic_enum::enum_name(now));
    } catch (const std::exception& e) {
        SPDLOG_ERROR("broadcast_health failed | account={} error=\"{}\"", account_id, e.what());
    }
}

void TdApi::publish_changed_states() {
    // #791: 先扫锁号标记（失败的置位 / 登录成功的清除都在这里收敛）。排程评估前
    // on_sched_timer 也会主动刷新一次 —— 主循环顺序是「事件 → tick → sweep」，同一迭代
    // 内先到的失败事件在 tick 时还没被本轮 sweep 扫到。
    update_login_lockout_marker();
    std::vector<TdSessionStatusSnapshot> snapshots;
    snapshots.reserve(sessions_.size());
    for (const auto& [account_id, session] : sessions_) {
        snapshots.push_back({account_id, td_status_publish_key(session->state_machine().status(),
                                                               session->compliance_counters())});
    }
    // 先把本轮需要推的推完, 再拆会话 —— 拆掉之后这一轮就没有它的状态可推了 (终态已在
    // disconnect_account_by_id 里推过, 见那里的注释)。
    for (const auto& account_id : publish_changed_accounts(snapshots, account_last_published_)) {
        // 只有合规计数变化时只重推状态帧（计数器在 ext 里，进度帧没变不必重推）。
        // 本次新键就在 `snapshots` 里（sessions_ 每轮重建），按账户线性找一次即可 ——
        // 不另建一份 map 复制全部键（账户数是几个，线性查找比重复拷贝 key 更省）。
        bool only_compliance = false;
        if (const auto previous = account_last_published_.find(account_id);
            previous != account_last_published_.end()) {
            const auto next = std::find_if(snapshots.begin(), snapshots.end(),
                                           [&account_id](const TdSessionStatusSnapshot& snapshot) {
                                               return snapshot.account_id == account_id;
                                           });
            only_compliance = next != snapshots.end() &&
                              td_status_only_compliance_changed(previous->second, next->key);
        }
        update_status(account_id, /*publish_progress=*/!only_compliance);
    }
    reap_terminated_sessions();
}

void TdApi::update_login_lockout_marker() {
    // #791: 柜台锁号（连续登录失败次数超限 / IP 被禁止登入 / 认证失败进入禁止列表）一旦出现，
    // 自动重试只会把账户 / IP 打得更死 —— 置进程级锁号标记，由 on_sched_timer 拦下自动登录
    // 与自动恢复（#786 拍板：停止重试的作用域是进程级）。标记放 TdApi 而不是 AccountSession：
    // 会话对象登出即销毁，而柜台锁号不会因本地登出解除（放会话里等于每次重登就忘掉，
    // 自动重试继续打柜台）。
    //
    // 检测点选在主循环 sweep 而不给 AccountSession 再加一路回调/构造参数：auth/login 失败
    // 已经把 CTP ErrorID 落在 last_error.error_id 上（契约 td-status §2.5）。注意主循环顺序是
    // 「事件批处理 → 定时器 tick（排程评估）→ 本 sweep」：同一迭代里先到的失败事件在 tick
    // 时还没被扫到，所以 on_sched_timer 在评估前也会主动调一次本函数（否则会漏出一次重试）。
    for (const auto& [account_id, session] : sessions_) {
        const TdStatus& status = session->state_machine().status();
        const int error_id = status.last_error ? status.last_error->error_id : 0;
        if (login_lockout_.observe_login_failure(status.state, error_id)) {
            SPDLOG_ERROR("td login lockout detected, auto retry stopped | account={} error_id={}",
                         account_id, error_id);
            // ERROR 级 / popup=false：只进消息中心（消息中心是必达面，ADR 0080 决策 1）。
            // 本站点不进 toast 白名单，因此无需改动契约 notify-ui 的站点表与计数；账户卡片上
            // 「上次失败：原因（时间）」由既有 last_error 承担，两处合起来是明确告知。
            notify_ui_.error(
                std::format("账户 {} 被柜台锁定（{}，错误码 {}），已停止自动登录与自动恢复；"
                            "需要人工处理：请核对登录配置并联系期货公司解除限制后再登录",
                            account_id, td_login_lockout_reason(error_id), error_id),
                /*popup=*/false, account_id);
        }
        // 登录成功（未建立 → 已建立）清除标记：柜台侧失败计数随登录成功复位。
        // 「上一次状态」用本扫描自己记的观察历史，**不用** `account_last_published_`——
        // 后者会被 report_state / 快照 / 连接等非 sweep 路径的 update_status 提前改写成
        // 当前状态，吞掉「LoggingIn → LoggedIn」这一次迁移，标记就永远清不掉。
        // 无历史记录时传当前状态 = 不构成迁移（进程刚起时无需清除任何标记）。
        const auto observed = login_last_observed_state_.find(account_id);
        const TdState previous =
            observed != login_last_observed_state_.end() ? observed->second : status.state;
        if (login_lockout_.observe_login_established(previous, status.state)) {
            SPDLOG_INFO("td login lockout cleared | account={}", account_id);
        }
        login_last_observed_state_[account_id] = status.state;
    }
}

void TdApi::reap_terminated_sessions() {
    // 连接超时 (ADR 0059 决策 7 / #495) 之后, 状态机回 Idle 但**会话对象仍在**。
    // 不拆掉它, `connect_account_by_id` 的幂等守卫 (`find_session != nullptr` → skip)
    // 会让用户点「登录」永远没反应: 会话在、状态是未登录、既不能登录 (被 skip)
    // 也不能登出 (前端在 `current == min` 禁用登出) —— 账户死锁。
    // 与 md 同形态: md 的连接超时回调直接 `disconnect()` 释放 API 回 Idle
    // (md_api_ctp.cpp 的 30s 定时器), 下次登录重建。
    //
    // 为什么不在 AccountSession::on_connect_timeout 里自毁: 那是 TimerQueue 回调栈帧内的
    // `this`, 析构等于在成员函数里 delete this。改在主循环 sweep 里做 (与跨日登出同一
    // 处置: 判定在会话内, 拆除在主循环), 顺序确定、可观察。
    //
    // 判据 = `Idle`。Idle 在 td 里只有两个来源: 从未 open (会话不存在) 与连接超时后回退
    // (用户登出走 disconnect_account_by_id, 那里自己 erase)。因此这里只会命中超时会话。
    std::vector<std::string> expired;
    for (const auto& [account_id, session] : sessions_) {
        if (session_should_be_reaped(session->state_machine().state())) {
            expired.push_back(account_id);
        }
    }
    for (const auto& account_id : expired) {
        SPDLOG_INFO("td session reaped | account={} reason=terminal_idle", account_id);
        disconnect_account_by_id(account_id);
    }
}

void TdApi::report_state() {
    // 设计 §5.8: 对所有 sessions_ 调用 update_status (用于定时上报 / QUERY_ALL 响应)
    for (const auto& [account_id, session] : sessions_) {
        (void)session;  // update_status 内部 find_session, 仅需 account_id
        update_status(account_id);
    }
}

// ============================================================================
// 自动调度 (schedule_auto_sched_timer / on_sched_timer / try_recover_login)
// 实现在 td_api_scheduled.cpp, 参考 md_api_scheduled.cpp
// ============================================================================

}  // namespace dztrader::ctp
