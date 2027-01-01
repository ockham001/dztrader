/**
 * @file strategy_identity_env_test.cpp
 * @brief 策略身份环境变量契约（契约 strategy 身份边界）：
 *        dztrader::Context 优先读 DZTRADER_STRATEGY_ID / DZTRADER_STRATEGY_HOME；
 *        缺省回落可执行文件 stem / 可执行文件目录（既有 C++ 策略行为不变）。
 */

#include <gtest/gtest.h>

#include <dztrader/api.h>
#include <dztrader/core/core_data_type.h>
#include <dztrader/core/env.h>
#include <dztrader/core/path.h>
#include <dztrader/core/this_process.h>
#include <dztrader/error_code.h>
#include <dztrader/shm/channel_meta.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

#include "test_temp_dir.h"

using dztrader::shm::ChannelConfig;
using dztrader::shm::ChannelMeta;

namespace {

constexpr uint64_t kMB = 1024 * 1024;

/// 预创建事件通道（名称/目录/页大小与 master ShmManager 一致），供 dz_init 打开。
void create_event_channel(const std::filesystem::path& shm_dir) {
    ChannelConfig cfg{
        .channel_name = dztrader::shm::channel_name(dztrader::CHANNEL_NAME_EVENT),
        .shm_dir = shm_dir,
        .meta_file_size = 1 * kMB,
        .page_size = 1 * kMB,
        .lock_memory = false,
        .prefetch_memory = false,
    };
    (void)ChannelMeta::open_or_create(cfg);
}

void create_md_channel(const std::filesystem::path& shm_dir) {
    ChannelConfig cfg{
        // NOLINT(temp-dir-unique): test_md 是 SDK 约定的行情通道名，其 shm_dir 每用例唯一
        .channel_name = "test_md", .shm_dir = shm_dir,   .meta_file_size = 1 * kMB,
        .page_size = 1 * kMB,      .lock_memory = false, .prefetch_memory = false,
    };
    (void)ChannelMeta::open_or_create(cfg);
}

class StrategyIdentityEnvTest : public ::testing::Test {
protected:
    void SetUp() override {
        home_ = dztrader::test::unique_temp_dir("dz_test_strategy_identity").string();
        std::filesystem::remove_all(home_);
        std::filesystem::create_directories(home_ + "/shm");
        shm_dir_ = home_ + "/shm";
        orig_home_ = dztrader::env::get("DZTRADER_HOME");
        orig_md_source_ = dztrader::env::get("DZTRADER_MD_SOURCE");
        orig_id_ = dztrader::env::get("DZTRADER_STRATEGY_ID");
        orig_strategy_home_ = dztrader::env::get("DZTRADER_STRATEGY_HOME");
        dztrader::env::set("DZTRADER_HOME", home_);
        dztrader::env::set("DZTRADER_MD_SOURCE", "test_md");
        create_event_channel(shm_dir_);
        create_md_channel(shm_dir_);
    }

    void TearDown() override {
        if (ctx_ != nullptr) {
            dz_release(ctx_);
            ctx_ = nullptr;
        }
        restore_env("DZTRADER_STRATEGY_ID", orig_id_);
        restore_env("DZTRADER_STRATEGY_HOME", orig_strategy_home_);
        restore_env("DZTRADER_HOME", orig_home_);
        restore_env("DZTRADER_MD_SOURCE", orig_md_source_);
        std::filesystem::remove_all(home_);
    }

    static void restore_env(const char* key, const std::optional<std::string>& original) {
        try {
            if (original) {
                dztrader::env::set(key, *original);
            } else if (dztrader::env::get(key)) {
                dztrader::env::unset(key);
            }
        } catch (...) {
        }
    }

    dztrader::Context* init_with_identity(const std::optional<std::string>& id,
                                          const std::optional<std::string>& strategy_home) {
        if (id) {
            dztrader::env::set("DZTRADER_STRATEGY_ID", *id);
        } else {
            restore_env("DZTRADER_STRATEGY_ID", std::nullopt);
        }
        if (strategy_home) {
            dztrader::env::set("DZTRADER_STRATEGY_HOME", *strategy_home);
        } else {
            restore_env("DZTRADER_STRATEGY_HOME", std::nullopt);
        }
        ctx_ = dz_init();
        return ctx_;
    }

    std::string home_;
    std::filesystem::path shm_dir_;
    dztrader::Context* ctx_ = nullptr;
    std::optional<std::string> orig_home_;
    std::optional<std::string> orig_md_source_;
    std::optional<std::string> orig_id_;
    std::optional<std::string> orig_strategy_home_;
};

TEST_F(StrategyIdentityEnvTest, EnvOverridesStrategyIdAndHome) {
    const auto custom_home = std::filesystem::path(home_) / "custom_strategy_home";
    dztrader::Context* ctx = init_with_identity("stg_py_env", custom_home.string());
    ASSERT_NE(ctx, nullptr) << "dz_init failed: " << dz_errmsg();
    EXPECT_STREQ(dz_strategy_id(ctx), "stg_py_env");
    constexpr char kSep = static_cast<char>(std::filesystem::path::preferred_separator);
    EXPECT_EQ(std::string(dz_strategy_home(ctx)), custom_home.string() + kSep);
}

TEST_F(StrategyIdentityEnvTest, FallbackToExeStemAndExeDirWithoutEnv) {
    dztrader::Context* ctx = init_with_identity(std::nullopt, std::nullopt);
    ASSERT_NE(ctx, nullptr) << "dz_init failed: " << dz_errmsg();
    EXPECT_STREQ(dz_strategy_id(ctx), dztrader::this_process::exe_stem().c_str());
    std::string expected_home = dztrader::this_process::exe_dir().string();
    constexpr char kSep = static_cast<char>(std::filesystem::path::preferred_separator);
    if (expected_home.empty() || expected_home.back() != kSep) {
        expected_home.push_back(kSep);
    }
    EXPECT_EQ(std::string(dz_strategy_home(ctx)), expected_home);
}

TEST_F(StrategyIdentityEnvTest, EmptyEnvValuesFallBackToExeIdentity) {
    dztrader::Context* ctx = init_with_identity("", "");
    ASSERT_NE(ctx, nullptr) << "dz_init failed: " << dz_errmsg();
    EXPECT_STREQ(dz_strategy_id(ctx), dztrader::this_process::exe_stem().c_str());
    std::string expected_home = dztrader::this_process::exe_dir().string();
    constexpr char kSep = static_cast<char>(std::filesystem::path::preferred_separator);
    if (expected_home.empty() || expected_home.back() != kSep) {
        expected_home.push_back(kSep);
    }
    EXPECT_EQ(std::string(dz_strategy_home(ctx)), expected_home);
}

TEST_F(StrategyIdentityEnvTest, HomeEnvTrailingSeparatorNotDuplicated) {
    constexpr char kSep = static_cast<char>(std::filesystem::path::preferred_separator);
    const std::string custom_home =
        (std::filesystem::path(home_) / "custom_home_with_sep").string() + kSep;
    dztrader::Context* ctx = init_with_identity("stg_py_home", custom_home);
    ASSERT_NE(ctx, nullptr) << "dz_init failed: " << dz_errmsg();
    EXPECT_STREQ(dz_strategy_id(ctx), "stg_py_home");
    EXPECT_EQ(std::string(dz_strategy_home(ctx)), custom_home);
}

}  // namespace
