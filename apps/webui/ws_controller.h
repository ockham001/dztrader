#ifndef DZTRADER_WEBUI_WS_CONTROLLER_H_
#define DZTRADER_WEBUI_WS_CONTROLLER_H_

#include <drogon/WebSocketController.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>
#include <dztrader/platform/log_config.h>
#include <unordered_map>
#include <string>
#include <functional>
#include <memory>
#include "config.h"
#include "repository.h"
#include "mirror_store.h"
#include "process_mirror.h"
#include "ws_broadcaster.h"
#include "data_change_notifier.h"
#include "md_control_domain_service.h"
#include "td_control_domain_service.h"
#include "ws_log_tail.h"
#include "ws_strategy_output.h"

namespace dztrader::webui {

/// 提供数据变更通知/踢人能力（实现 DataChangeNotifier 薄接口）：
/// 各业务 controller 构造时注入自身引用（取代原全局函数指针 g_broadcast_data_changed /
/// g_kick_user）
class WsController : public drogon::WebSocketController<WsController, false>,
                     public WsBroadcaster,
                     public DataChangeNotifier {
public:
    WsController(WebuiConfig cfg,
                 std::shared_ptr<Repository> repo,
                 std::shared_ptr<shm::MultiWriter> event_writer,
                 std::shared_ptr<dztrader::platform::LogConfig> self_log,
                 MirrorStore& mirror,
                 MdControlDomainService& md_control,
                 TdControlDomainService& td_control,
                 ProcessMirror& process_mirror);
    ~WsController() = default;

    // 禁止拷贝/移动（引用成员）
    WsController(const WsController&) = delete;
    WsController& operator=(const WsController&) = delete;
    WsController(WsController&&) = delete;
    WsController& operator=(WsController&&) = delete;

    WS_PATH_LIST_BEGIN
    WS_PATH_ADD("/ws");
    WS_PATH_LIST_END

    void handleNewConnection(const drogon::HttpRequestPtr&,
                             const drogon::WebSocketConnectionPtr&) override;
    void handleNewMessage(const drogon::WebSocketConnectionPtr&,
                          std::string&&,
                          const drogon::WebSocketMessageType&) override;
    void handleConnectionClosed(const drogon::WebSocketConnectionPtr&) override;

    /// 日志 tail 轮询回调（500ms 惰性定时器：首个日志订阅建立时启动，无订阅时取消）
    void on_timer();

    /// 数据变更广播：通知所有连接某 scope 的数据已变更，前端收到后 REST 刷新
    void broadcast_data_changed(const std::string& scope) override;

    /// 强制断开指定用户的所有 WS 连接（用户被删除/禁用时调用）
    void kick_user(const std::string& username) override;

    /// 实现 WsBroadcaster 薄接口：广播一帧 WS 消息（委托给私有 broadcast_frame）
    void broadcast(const std::string& type,
                   const std::string& instance_id,
                   const nlohmann::json& data) override {
        broadcast_frame(type, instance_id, data);
    }

    /// 设置建连补发（`td_recent`）载荷提供者（契约 webui-ws §1/§2.5）。
    ///
    /// 鉴权成功建连后、`snapshot` 之后定向发送一次 `{"type":"td_recent","payload":<provider()>}`。
    /// provider 为空 = 交易数据域服务未装配（如 API-only 模式）→ 不发送。
    /// 由 main 在构造 TdDomainService 后注入（`[domain]{ return domain->recent_events(); }`）。
    void set_td_recent_provider(std::function<nlohmann::json()> provider) {
        td_recent_provider_ = std::move(provider);
    }

    /// 向指定用户名的全部已连接 WS 连接定向发送一条控制消息
    /// （`{"type": type, "payload": payload}`，契约 webui-ws §2.3）：同用户多连接都收到、
    /// 不发给其他用户、不广播；单连接异常 catch + WARN，不影响其他连接。
    void send_to_user(const std::string& username,
                      const std::string& type,
                      const nlohmann::json& payload);

    /// 转发一条策略输出（dztrader::FRAME_OUTPUT_UI，契约 webui-ws §2.3）：ts 取当前 UTC epoch
    /// 毫秒， 只发给订阅该策略的连接（strategy_output，direction="out"）。
    void forward_strategy_output(const std::string& strategy_id, const std::string& content);

    /// 回显一条已受理的控制台输入（契约 rest §2.14「控制台输入」/ webui-ws §2.3）：
    /// ts 取当前 UTC epoch 毫秒（dzweb 接受输入的时刻），只发给订阅该策略的连接
    /// （strategy_output，direction="in"），非订阅连接零输出。
    void forward_strategy_input_echo(const std::string& strategy_id, const std::string& content);

    /// RTN_PROCESS_CONFIG 全量映射到达：策略被移除/条目非策略时向订阅连接推送
    /// strategy_output_unsubscribed{reason:"strategy_removed"} 并清除订阅。
    void on_rtn_process_config(const nlohmann::json& payload);

private:
    WebuiConfig cfg_;
    std::shared_ptr<Repository> repo_;
    std::shared_ptr<shm::MultiWriter> event_writer_;
    /// dzweb 自身日志配置（直调源）
    std::shared_ptr<dztrader::platform::LogConfig> self_log_;

    /// 状态镜像（根 json）：instance_id -> { 领域 -> payload }
    /// 快照/增量读写均由 MirrorStore 承担（领域服务更新 + 连接快照推送）
    MirrorStore& mirror_;

    /// 出方向行情控制领域服务：md_connect/md_disconnect/query_md_subscriptions
    /// （P2 任务③：三个 C2S 分支下沉到服务，WsController 仅负责连接/鉴权/会话/routing）
    MdControlDomainService& md_control_;

    /// 出方向交易账户会话控制领域服务：td_connect/td_disconnect（契约 td-connection，
    /// 账户级寻址：payload account_id → 注册表解析网关）
    TdControlDomainService& td_control_;

    /// 进程配置镜像（校验 subscribe_strategy_output 目标是否为镜像中的策略条目）
    ProcessMirror& process_mirror_;

    /// 单连接会话状态（日志 tail 订阅由 LogTailManager 按连接身份维护）
    struct Session {
        std::string user_id;
        bool is_admin = false;  // 连接时按 DB 角色缓存（admin 角色控制消息预检）
    };
    std::unordered_map<drogon::WebSocketConnectionPtr, Session> sessions_;

    /// 日志 tail 订阅/轮询状态机（不依赖 drogon 连接对象，可单测）
    LogTailManager log_tail_;

    /// 策略输出订阅状态机（不依赖 drogon 连接对象，可单测）
    StrategyOutputSubscriptionManager strategy_output_;

    /// 日志 tail 惰性定时器（用户裁决：接受 tail 期间 500ms 轮询；无订阅时关闭）
    static constexpr double kLogTailIntervalSec = 0.5;
    trantor::TimerId log_tail_timer_{};
    bool log_tail_timer_active_ = false;
    /// 连接所在的 IO 循环（threadNum=1 时即 drogon::app().getIOLoop(0)）：
    /// 定时器注册到该循环，使 on_timer/poll_log_tail 与 WS 回调同线程串行，
    /// 消除 sessions_ / log_tail_timer_active_ 的跨线程竞争（惰性缓存，见 start_log_tail_timer）
    trantor::EventLoop* io_loop_ = nullptr;

    /// 首个日志订阅建立时启动 tail 轮询定时器（幂等）
    void start_log_tail_timer();

    /// 无任何日志订阅时取消 tail 轮询定时器（幂等；仍有订阅则不动）
    void stop_log_tail_timer_if_idle();

    /// 处理 JSON 控制消息
    void handle_control_message(const drogon::WebSocketConnectionPtr&, const nlohmann::json& msg);

    /// 轮询订阅的日志文件，推送新增行
    void poll_log_tail();

    /// 向所有已连接 WS 客户端广播一条消息（吞掉单连接异常，避免一个坏连接中断广播）
    void broadcast_to_all(const std::string& msg);

    /// 构建并广播一帧 WS 消息（instance_id 为空时不携带该字段）
    void broadcast_frame(const std::string& type,
                         const std::string& instance_id,
                         const nlohmann::json& data);

    /// 建连补发（`td_recent`）载荷提供者（契约 webui-ws §1/§2.5）；空 = 不发送。
    std::function<nlohmann::json()> td_recent_provider_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_WS_CONTROLLER_H_
