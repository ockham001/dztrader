// md_gateway_lifecycle_test: dzmd_ctp 启动快照 / 全量快照 / 关停场景（#1129）。
//
// 覆盖：run() 启动即上报的六帧 + NOTIFY_MD_STARTED、QUERY_FULL_SNAPSHOT 再触发全量快照、
// 配置帧脱敏与字段形状、DZ_FRAME_SHUTDOWN 优雅退出（释放 API）以及 external shutdown flag
// 信号兜底路径。

#include <gtest/gtest.h>

#include <chrono>
#include <string>

#include "md_api_assembly_fixture.h"

namespace dztrader::ctp {
namespace {

using test::MdApiAssemblyFixture;

class MdGatewayLifecycleTest : public MdApiAssemblyFixture {
protected:
    bool has_startup_snapshot() {
        return count_frames(DZ_FRAME_RTN_MD_CONFIG) >= 1 &&
               count_frames(DZ_FRAME_RTN_LOG_CONFIG) >= 1 &&
               count_frames(DZ_FRAME_RTN_MD_SHM_CONFIG) >= 1 &&
               count_frames(DZ_FRAME_RTN_AUTO_LOGIN) >= 1 &&
               count_frames(DZ_FRAME_RTN_MD_STATUS) >= 1 &&
               count_frames(DZ_FRAME_RTN_PROGRESS) >= 1 &&
               has_ext_inst_frame(DZ_FRAME_NOTIFY_MD_STARTED, gateway_name());
    }

    bool has_notification(const std::string& level, const std::string& substring, bool popup) {
        for (const auto& n : notify_ui_frames()) {
            if (n.value("level", std::string{}) == level &&
                n.value("message", std::string{}).find(substring) != std::string::npos &&
                n.value("popup", false) == popup) {
                return true;
            }
        }
        return false;
    }
};

TEST_F(MdGatewayLifecycleTest, StartupSnapshotEmitsAllRequiredFrames) {
    start_gateway();
    ASSERT_TRUE(wait_until([this] { return has_startup_snapshot(); }));

    const auto md_config = latest_ext_inst_json(DZ_FRAME_RTN_MD_CONFIG);
    ASSERT_TRUE(md_config.is_object());
    EXPECT_FALSE(md_config.contains("error"));
    ASSERT_TRUE(md_config.contains("brokers"));
    ASSERT_EQ(md_config["brokers"].size(), 1u);
    EXPECT_EQ(md_config["brokers"][0].value("name", std::string{}), "simnow");
    EXPECT_EQ(md_config["brokers"][0].value("broker_id", std::string{}), "9999");
    EXPECT_EQ(md_config["brokers"][0].value("account_id", std::string{}), "acc1");
    EXPECT_EQ(md_config["brokers"][0].value("password", std::string{}), "****");
    EXPECT_EQ(md_config.value("current_broker_name", std::string{}), "simnow");
    EXPECT_EQ(md_config.value("subscribe_batch_size", -1), 2);

    const auto log_config = latest_ext_inst_json(DZ_FRAME_RTN_LOG_CONFIG);
    ASSERT_TRUE(log_config.is_object());
    EXPECT_FALSE(log_config.contains("error"));
    EXPECT_EQ(log_config.value("level", std::string{}), "debug");
    EXPECT_EQ(log_config.value("flush_on", std::string{}), "info");

    const auto md_shm_config = latest_ext_inst_json(DZ_FRAME_RTN_MD_SHM_CONFIG);
    ASSERT_TRUE(md_shm_config.is_object());
    EXPECT_FALSE(md_shm_config.contains("error"));

    const auto auto_login = latest_ext_inst_json(DZ_FRAME_RTN_AUTO_LOGIN);
    ASSERT_TRUE(auto_login.is_object());
    EXPECT_FALSE(auto_login.contains("error"));
    EXPECT_FALSE(auto_login.value("enabled", true));

    const auto status = latest_md_status();
    ASSERT_TRUE(status.is_object());
    EXPECT_EQ(status.value("api_version", std::string{}), "6.7.13");
    EXPECT_EQ(status.value("sys_version", std::string{}), "");
    EXPECT_EQ(status.value("date", std::string{}), "");
    EXPECT_EQ(status.value("login_time", std::string{}), "");
    EXPECT_EQ(status.value("expected_subscribe_count", -1), 0);
    EXPECT_EQ(status.value("subscribed_count", -1), 0);
    EXPECT_TRUE(status["last_error"].is_null());

    const auto progress = latest_progress();
    ASSERT_TRUE(progress.is_object());
    EXPECT_EQ(progress.value("min", -1), 0);
    EXPECT_EQ(progress.value("max", -1), 4);
    EXPECT_EQ(progress.value("current", -1), 0);
    EXPECT_EQ(progress.value("desc", std::string{}), "未登录");
}

TEST_F(MdGatewayLifecycleTest, QueryFullSnapshotReemitsAllSnapshotFrames) {
    start_gateway();
    ASSERT_TRUE(wait_until([this] { return has_startup_snapshot(); }));
    const std::size_t before_md_config = count_frames(DZ_FRAME_RTN_MD_CONFIG);
    const std::size_t before_log_config = count_frames(DZ_FRAME_RTN_LOG_CONFIG);
    const std::size_t before_md_shm_config = count_frames(DZ_FRAME_RTN_MD_SHM_CONFIG);
    const std::size_t before_auto_login = count_frames(DZ_FRAME_RTN_AUTO_LOGIN);
    const std::size_t before_md_status = count_frames(DZ_FRAME_RTN_MD_STATUS);
    const std::size_t before_progress = count_frames(DZ_FRAME_RTN_PROGRESS);

    ASSERT_TRUE(write_query_full_snapshot());
    ASSERT_TRUE(wait_until([this, before_md_config, before_log_config, before_md_shm_config,
                            before_auto_login, before_md_status, before_progress] {
        return count_frames(DZ_FRAME_RTN_MD_CONFIG) >= before_md_config + 1 &&
               count_frames(DZ_FRAME_RTN_LOG_CONFIG) >= before_log_config + 1 &&
               count_frames(DZ_FRAME_RTN_MD_SHM_CONFIG) >= before_md_shm_config + 1 &&
               count_frames(DZ_FRAME_RTN_AUTO_LOGIN) >= before_auto_login + 1 &&
               count_frames(DZ_FRAME_RTN_MD_STATUS) >= before_md_status + 1 &&
               count_frames(DZ_FRAME_RTN_PROGRESS) >= before_progress + 1;
    }));

    EXPECT_EQ(count_frames(DZ_FRAME_RTN_MD_CONFIG), before_md_config + 1);
    EXPECT_EQ(count_frames(DZ_FRAME_RTN_LOG_CONFIG), before_log_config + 1);
    EXPECT_EQ(count_frames(DZ_FRAME_RTN_MD_SHM_CONFIG), before_md_shm_config + 1);
    EXPECT_EQ(count_frames(DZ_FRAME_RTN_AUTO_LOGIN), before_auto_login + 1);
    EXPECT_EQ(count_frames(DZ_FRAME_RTN_MD_STATUS), before_md_status + 1);
    EXPECT_EQ(count_frames(DZ_FRAME_RTN_PROGRESS), before_progress + 1);
    const auto md_config = latest_ext_inst_json(DZ_FRAME_RTN_MD_CONFIG);
    ASSERT_TRUE(md_config.is_object());
    ASSERT_EQ(md_config["brokers"].size(), 1u);
    EXPECT_EQ(md_config["brokers"][0].value("password", std::string{}), "****");
}

TEST_F(MdGatewayLifecycleTest, ShutdownFrameReleasesApiAndExits) {
    start_gateway();
    ASSERT_TRUE(connect_and_login_success());
    EXPECT_FALSE(released());

    shutdown_via_frame_and_join();
    EXPECT_TRUE(released());
    drain_frames();
    const auto progress = latest_progress();
    ASSERT_TRUE(progress.is_object());
    EXPECT_EQ(progress.value("current", -1), 0);
    EXPECT_EQ(progress.value("desc", std::string{}), "未登录");
    const auto status = latest_md_status();
    ASSERT_TRUE(status.is_object());
    EXPECT_EQ(status.value("sys_version", std::string{}), "");
    EXPECT_EQ(status.value("date", std::string{}), "");
    EXPECT_EQ(status.value("login_time", std::string{}), "");
    EXPECT_TRUE(status["last_error"].is_null());
    EXPECT_TRUE(has_notification("info", "行情已断开", false));
}

TEST_F(MdGatewayLifecycleTest, ExternalShutdownFlagStopsRunLoop) {
    start_gateway();
    ASSERT_TRUE(connect_and_wait_api_ready());
    EXPECT_FALSE(released());

    stop_run_thread();
    EXPECT_FALSE(run_exception_.load(std::memory_order_relaxed));
    EXPECT_TRUE(released());
}

}  // namespace
}  // namespace dztrader::ctp
