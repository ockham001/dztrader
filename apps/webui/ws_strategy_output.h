#ifndef DZTRADER_WEBUI_WS_STRATEGY_OUTPUT_H_
#define DZTRADER_WEBUI_WS_STRATEGY_OUTPUT_H_

#include <dztrader/shm/frame_view.h>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace dztrader::webui {

/// 策略输出帧（dztrader::FRAME_OUTPUT_UI）解析结果：instance_id = 来源策略 ID，content = 文本。
struct StrategyOutputFrame {
    std::string strategy_id;
    std::string content;
};

/// 解析 dztrader::FRAME_OUTPUT_UI 帧（契约 strategy / webui-ws §2.3/§3）。
/// 帧边界与 instance_id（64 字节内 NUL 终止且非空）校验复用共享实现
/// `dztrader::io::check_ext_inst_frame`（`dztrader/io/ext_inst_frame.h`，与主进程同一口径）；
/// 畸形帧记 WARN 并返回 nullopt。
/// content 经 platform::sanitize_utf8_replace 处理（非法 UTF-8 → U+FFFD），完整原文不截断。
std::optional<StrategyOutputFrame> parse_output_ui_frame(const shm::FrameView& view);

/// 策略输出订阅管理（契约 webui-ws §3 subscribe_strategy_output/unsubscribe_strategy_output、
/// §2.3 strategy_output/strategy_output_unsubscribed）。从 WsController 提取：连接身份为
/// 不透明 key，发送走注入回调；WsController 负责连接生命周期与协议路由。
/// 单连接至多订阅一个策略（再次订阅替换旧订阅，切换目标不推退订通知、重置失败计数）。
/// 线程安全：依赖 dzweb 单 IO 线程串行（drogon thread_num=1），不加锁。
class StrategyOutputSubscriptionManager {
public:
    /// 单连接消息发送回调；返回 false 表示发送失败（计入连续失败数）。
    using SendFn = std::function<bool(const std::string& message)>;

    static constexpr int kMaxSendFailures = 3;  ///< 连续发送失败自动退订阈值（契约 §2.3）
    static constexpr const char* kReasonSendFailures = "send failures";
    static constexpr const char* kReasonStrategyRemoved = "strategy_removed";

    /// 处理 subscribe_strategy_output：校验（admin、strategy_id 非空、策略在镜像中存在）→
    /// 替换该连接旧订阅 → 回 subscribe_strategy_output_ack。校验失败回 error（带 seq），
    /// 不建立订阅、保留旧订阅。
    /// @param conn_key        连接身份（不透明，仅作 key）
    /// @param strategy_id     payload.strategy_id
    /// @param seq             消息 seq（ack/error 回填）
    /// @param is_admin        当前连接是否管理员
    /// @param strategy_exists 目标策略是否存在于进程配置镜像（管理员且 category=="strategy"）
    /// @param send            发送回调
    /// @return true = 订阅已建立
    bool handle_subscribe(const void* conn_key,
                          const std::string& strategy_id,
                          uint64_t seq,
                          bool is_admin,
                          bool strategy_exists,
                          const SendFn& send);

    /// 处理 unsubscribe_strategy_output：清除该连接订阅并回 unsubscribe_strategy_output_ack。
    void handle_unsubscribe(const void* conn_key, uint64_t seq, const SendFn& send);

    /// 连接关闭：丢弃该连接订阅（无 ack）。
    void drop(const void* conn_key);

    /// 是否仍有任意订阅。
    bool has_subscriptions() const { return !subscriptions_.empty(); }

    /// 向恰好订阅 strategy_id 的所有连接发送 strategy_output（direction="out"）。
    /// 成功发送该连接 fail_count=0；失败 ++fail_count，连续 kMaxSendFailures 次失败时
    /// 记 WARN、清除该订阅并尽力发送 strategy_output_unsubscribed{reason:"send failures"}。
    /// @return 发送成功的连接数（可观测/测试用）
    int publish_output(const std::string& strategy_id, int64_t ts, const std::string& content);

    /// 向恰好订阅 strategy_id 的所有连接发送控制台输入回显 strategy_output
    /// （direction="in"，契约 webui-ws §2.3）：与 publish_output 共用订阅集合、失败计数与
    /// 连续失败自动退订口径（同一连接连续 3 次失败即退订，不因 direction 分离计数）。
    /// @return 发送成功的连接数（可观测/测试用）
    int publish_input_echo(const std::string& strategy_id, int64_t ts, const std::string& content);

    /// RTN_PROCESS_CONFIG 全量映射到达：payload 非对象直接忽略；订阅策略不在 full_map
    /// 或条目非策略（判据复用 platform::is_strategy_process_config）→ 尽力发送
    /// strategy_output_unsubscribed{reason:"strategy_removed"} 并清除该订阅；其余保持。
    void on_process_config_updated(const nlohmann::json& full_map);

private:
    /// publish_output / publish_input_echo 共用实现（仅 direction 不同）：只发订阅该策略的
    /// 连接，其他连接零输出；发送成功重置 fail_count，连续 kMaxSendFailures 次失败自动退订。
    int publish(const std::string& strategy_id,
                const char* direction,
                int64_t ts,
                const std::string& content);

    struct Subscription {
        std::string strategy_id;
        int fail_count = 0;
        SendFn send;
    };

    std::map<const void*, Subscription> subscriptions_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_WS_STRATEGY_OUTPUT_H_
