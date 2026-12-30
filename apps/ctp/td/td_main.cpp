
#include <dztrader/core/path.h>
#include <dztrader/shm/channel_meta.h>
#include <spdlog/spdlog.h>

#include <exception>
#include <memory>
#include <utility>

#include "common/gateway_identity.h"
#include "common/gateway_process.h"
#include "td/td_api.h"
#include "td/td_config.h"

using namespace dztrader;
using namespace ctp;

int main(int argc, char* argv[]) {
    // 加载 td section（契约 td-config §6：文件/section 缺失自愈，内容非法致命退出）;
    // prepare 在日志之后、event 通道之前执行, 非法配置仍在打开事件通道前致命退出
    TdConfig td_cfg;
    return run_gateway_process<TdApi, TdMpmcQueue>(
        argc, argv, GatewayInterface::Td, "td",
        [&td_cfg](const GatewayIdentity& identity) {
            try {
                td_cfg = TdConfig::load(identity.config_path(), "td");
            } catch (const std::exception& e) {
                SPDLOG_CRITICAL(
                    "config invalid, refusing to start | path={} error=\"{}\" advice=\"fix "
                    "or delete the file; account config will not be silently reset\"",
                    identity.config_path().string(), e.what());
                return false;
            }
            if (auto err = validate(td_cfg)) {
                SPDLOG_CRITICAL(
                    "td config validate failed, refusing to start | path={} error=\"{}\"",
                    identity.config_path().string(), *err);
                return false;
            }
            return true;
        },
        // 构造 TdApi (内部创建 event reader/writer + OrderIdMeta + PersistWriter, 构造时加载
        // log_config_) 并在工厂内应用配置闭包
        [&td_cfg](const GatewayIdentity& identity,
                  const std::shared_ptr<shm::ChannelMeta>& event_meta,
                  const std::shared_ptr<TdMpmcQueue>& event_queue) {
            auto api = std::make_unique<TdApi>(identity.name(), paths::shm(), event_meta,
                                               event_queue, identity.flow_dir(),
                                               identity.reader_name(), identity.config_path());
            api->set_configs(std::move(td_cfg));
            return api;
        });
}
