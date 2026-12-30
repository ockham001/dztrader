
#include <dztrader/core/path.h>
#include <dztrader/shm/channel_meta.h>

#include <memory>

#include "common/gateway_identity.h"
#include "common/gateway_process.h"
#include "md/md_api.h"

using namespace dztrader;
using namespace ctp;

int main(int argc, char* argv[]) {
    return run_gateway_process<MdApi, MdSpscQueue>(
        argc, argv, GatewayInterface::Md, "md",
        // md config 已在 MdApi 构造函数体内由 ctp_md_config_.load() 加载 (md_api.cpp), 无需外部加载
        [](const GatewayIdentity&) { return true; },
        // 构造 MdApi (内部创建 event reader/writer + md SingleWriter, 构造时加载 log_config_ 与
        // md_shm_config_)
        [](const GatewayIdentity& identity, const std::shared_ptr<shm::ChannelMeta>& event_meta,
           const std::shared_ptr<MdSpscQueue>& event_queue) {
            return std::make_unique<MdApi>(identity.name(), paths::shm(), event_meta, event_queue,
                                           identity.flow_dir(), identity.reader_name(),
                                           identity.config_path());
        });
}
