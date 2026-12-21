#ifndef DZTRADER_WEBUI_STRATEGY_CONSOLE_DOMAIN_SERVICE_H_
#define DZTRADER_WEBUI_STRATEGY_CONSOLE_DOMAIN_SERVICE_H_

#include "process_mirror.h"
#include "ws_broadcaster.h"

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <string>

namespace dztrader::webui {

/// 策略控制台配置领域服务（契约 process RTN_STRATEGY_CONSOLE_CONFIG / 契约 webui-ws
/// §2.1、§2.2 / 契约 rest §2.14）：
/// - 收到无 instance_id 的 RTN_STRATEGY_CONSOLE_CONFIG：将全量四字段 payload 整体覆盖到
///   dztraderd.strategy_console_config 镜像域（后到覆盖先到），并经 WsBroadcaster 广播
///   WS `strategy_console_config`（无 instance_id，所有连接，契约 webui-ws §2.2）；
/// - 非对象 payload 记 WARN 丢弃（不更新镜像、不广播）。
/// 线程安全：依赖 dzweb 固定单线程事件循环（thread_num=1），所有访问串行执行，不加锁。
class StrategyConsoleDomainService {
public:
    StrategyConsoleDomainService(ProcessMirror& process_mirror, WsBroadcaster& ws)
        : process_mirror_(process_mirror),
          ws_(ws) {}

    void on_rtn_strategy_console_config(const nlohmann::json& payload) {
        if (!payload.is_object()) {
            SPDLOG_WARN("invalid RTN_STRATEGY_CONSOLE_CONFIG payload, dropped | type={}",
                        payload.type_name());
            return;
        }
        process_mirror_.update_console_config(payload);
        ws_.broadcast("strategy_console_config", "", payload);
        SPDLOG_DEBUG("strategy_console_config pushed | fields={}", payload.size());
    }

private:
    ProcessMirror& process_mirror_;
    WsBroadcaster& ws_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_STRATEGY_CONSOLE_DOMAIN_SERVICE_H_
