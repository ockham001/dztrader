// ProcessConfigStore 单测：镜像管理、SET 流水线、强保证、remove、RTN 帧
#include "test_util.h"

#include "process_config.h"

#include <dztrader/core/core_data_type.h>  // dztrader::FRAME_RTN_PROCESS_CONFIG (帧宏所在头)
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dztrader::master {
namespace {

nlohmann::json make_full_cfg(const std::string& display_name = "") {
    nlohmann::json cfg = {
        {"args", nlohmann::json::array()},
        {"env", nlohmann::json::object()},
        {"restart", {{"enabled", true}, {"max_attempts", 5}, {"backoff_sec", 5}}}};
    if (!display_name.empty()) {
        cfg["display_name"] = display_name;
    }
    return cfg;
}

nlohmann::json make_strategy_cfg(const std::string& exe = "/opt/strategies/alpha",
                                 const std::string& kind = "native") {
    return nlohmann::json{
        {"category", "strategy"},
        {"exe", exe},
        {"kind", kind},
        {"work_dir", "/opt/strategies"},
        {"md_source", "dzmd_ctp"},
        {"enabled", false},
        {"args", nlohmann::json::array()},
        {"env", nlohmann::json::object()},
        {"restart", {{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}}}};
}

class ProcessConfigStoreTest : public ::testing::Test {
protected:
    static constexpr uint64_t MB = 1024ULL * 1024ULL;

    struct Call {
        std::string name;
        nlohmann::json full;
    };

    std::string channel_name_;
    std::filesystem::path shm_dir_;
    std::shared_ptr<shm::ChannelMeta> meta_;
    std::optional<shm::MultiWriter> writer_;
    std::optional<shm::Reader> reader_;
    std::optional<ProcessConfigStore> store_;
    std::vector<Call> persist_calls_;
    std::vector<Call> apply_calls_;

    void SetUp() override {
        channel_name_ = "dz_test_proc_cfg_" + std::to_string(reinterpret_cast<uintptr_t>(this));
        shm_dir_ = std::filesystem::temp_directory_path() / channel_name_;
        std::filesystem::remove_all(shm_dir_);
        std::filesystem::create_directories(shm_dir_);

        shm::ChannelConfig cfg{
            .channel_name = channel_name_,
            .shm_dir = shm_dir_,
            .meta_file_size = 4 * MB,
            .page_size = 1 * MB,
            .lock_memory = false,
            .prefetch_memory = false,
        };
        meta_ = std::make_shared<shm::ChannelMeta>(shm::ChannelMeta::open_or_create(cfg));
        writer_ = shm::MultiWriter::create(meta_, "test_writer");
        reader_ = shm::Reader::create(meta_, channel_name_ + ".test_reader");
        store_.emplace(
            *writer_,
            [this](const std::string& name, const nlohmann::json& full) {
                persist_calls_.push_back({name, full});
            },
            [this](const std::string& name, const nlohmann::json& full) {
                apply_calls_.push_back({name, full});
            });
    }

    void TearDown() override {
        store_.reset();
        reader_.reset();
        writer_.reset();
        meta_.reset();
        EXPECT_TRUE(dztrader::shm::test::cleanup_channel(channel_name_, shm_dir_));
    }

    // 排空 reader，返回最后一条 RTN_PROCESS_CONFIG 帧的 payload（无则 nullopt）
    std::optional<nlohmann::json> last_rtn_payload() {
        std::optional<nlohmann::json> last;
        while (auto* frame = reader_->next_frame()) {
            shm::FrameView view(frame);
            if (view.type() == dztrader::FRAME_RTN_PROCESS_CONFIG) {
                const auto* data = reinterpret_cast<const char*>(view.ext_payload());
                last = nlohmann::json::parse(data, data + view.ext_payload_size());
            }
        }
        return last;
    }
};

TEST_F(ProcessConfigStoreTest, LoadFillsMirrorAndSkipsInvalid) {
    nlohmann::json initial = {{"dzmd_ctp", make_full_cfg("CTP行情")},
                              {"bad_entry", nlohmann::json{{"args", "not-array"}}}};
    store_->load(initial);
    ASSERT_NE(store_->find("dzmd_ctp"), nullptr);
    EXPECT_EQ((*store_->find("dzmd_ctp"))["display_name"], "CTP行情");
    EXPECT_EQ(store_->find("bad_entry"), nullptr);  // 非法条目跳过
}

TEST_F(ProcessConfigStoreTest, SetProcessConfigAppliesAndPersists) {
    store_->load({{"dzmd_ctp", make_full_cfg()}});
    nlohmann::json patch = {{"display_name", "CTP行情源"}, {"env", {{"K", "V"}}}};
    EXPECT_NO_THROW(store_->set_process_config("dzmd_ctp", patch));
    // persist/apply 各调一次，参数为 name + 全量新值
    ASSERT_EQ(persist_calls_.size(), 1u);
    ASSERT_EQ(apply_calls_.size(), 1u);
    EXPECT_EQ(persist_calls_[0].name, "dzmd_ctp");
    EXPECT_EQ(persist_calls_[0].full["display_name"], "CTP行情源");
    EXPECT_EQ(persist_calls_[0].full["env"]["K"], "V");
    EXPECT_EQ(apply_calls_[0].full["display_name"], "CTP行情源");
    // 镜像更新
    EXPECT_EQ((*store_->find("dzmd_ctp"))["display_name"], "CTP行情源");
}

TEST_F(ProcessConfigStoreTest, SetProcessConfigUnknownTargetThrows) {
    store_->load({{"dzmd_ctp", make_full_cfg()}});
    EXPECT_THROW(store_->set_process_config("not_exist", nlohmann::json{{"display_name", "x"}}),
                 std::runtime_error);
    EXPECT_TRUE(persist_calls_.empty());  // 回调未调用
    EXPECT_TRUE(apply_calls_.empty());
}

TEST_F(ProcessConfigStoreTest, SetProcessConfigInvalidPatchThrowsWithoutCallbacks) {
    store_->load({{"dzmd_ctp", make_full_cfg()}});
    EXPECT_THROW(store_->set_process_config("dzmd_ctp", nlohmann::json{{"restart", nullptr}}),
                 std::runtime_error);
    EXPECT_TRUE(persist_calls_.empty());
    EXPECT_TRUE(apply_calls_.empty());
}

TEST_F(ProcessConfigStoreTest, SetProcessConfigEmptyPatchIsNoop) {
    store_->load({{"dzmd_ctp", make_full_cfg("旧名")}});
    EXPECT_NO_THROW(store_->set_process_config("dzmd_ctp", nlohmann::json::object()));
    // 镜像不变；persist/apply 仍走（契约: 空对象无操作, 仍回 RTN 当前值）
    EXPECT_EQ((*store_->find("dzmd_ctp"))["display_name"], "旧名");
    ASSERT_EQ(persist_calls_.size(), 1u);
}

TEST_F(ProcessConfigStoreTest, SetProcessConfigPersistFailureKeepsMirror) {
    // 覆写 persist_fn 为抛异常版本
    store_->load({{"dzmd_ctp", make_full_cfg()}});
    // 直接构造第二个 store 太复杂, 改为: 记录 flag 由回调抛
    // （本用例通过替换回调实现: 重新 emplace）
    store_.reset();
    bool persist_throws = true;
    store_.emplace(
        *writer_,
        [this, &persist_throws](const std::string& name, const nlohmann::json& full) {
            persist_calls_.push_back({name, full});
            if (persist_throws) {
                throw std::runtime_error("disk full");
            }
        },
        [this](const std::string& name, const nlohmann::json& full) {
            apply_calls_.push_back({name, full});
        });
    store_->load({{"dzmd_ctp", make_full_cfg()}});
    EXPECT_THROW(store_->set_process_config("dzmd_ctp", nlohmann::json{{"display_name", "新"}}),
                 std::runtime_error);
    // 失败点钉在 persist：它必须已被调用一次（校验阶段提前抛则本断言变红）
    ASSERT_EQ(persist_calls_.size(), 1u);
    EXPECT_TRUE(apply_calls_.empty());  // apply 未调用
    // 镜像不变（display_name 未被设置——make_full_cfg() 空名时不带该字段）
    EXPECT_FALSE((*store_->find("dzmd_ctp")).contains("display_name"));
}

TEST_F(ProcessConfigStoreTest, SetProcessConfigApplyFailureKeepsMirror) {
    store_.reset();
    bool apply_throws = true;
    store_.emplace(
        *writer_,
        [this](const std::string& name, const nlohmann::json& full) {
            persist_calls_.push_back({name, full});
        },
        [this, &apply_throws](const std::string& name, const nlohmann::json& full) {
            apply_calls_.push_back({name, full});
            if (apply_throws) {
                throw std::runtime_error("apply failed");
            }
        });
    store_->load({{"dzmd_ctp", make_full_cfg()}});
    EXPECT_THROW(store_->set_process_config("dzmd_ctp", nlohmann::json{{"display_name", "新"}}),
                 std::runtime_error);
    // persist 已调用（文件已写——副作用窗口，头文件注释已声明），镜像不变
    ASSERT_EQ(persist_calls_.size(), 1u);
    EXPECT_EQ(apply_calls_.size(), 1u);
    EXPECT_FALSE((*store_->find("dzmd_ctp")).contains("display_name"));
}

TEST_F(ProcessConfigStoreTest, RemoveDeletesEntryAndCallsNull) {
    store_->load({{"dzmd_ctp", make_full_cfg()}});
    EXPECT_NO_THROW(store_->remove("dzmd_ctp"));
    EXPECT_EQ(store_->find("dzmd_ctp"), nullptr);
    ASSERT_EQ(persist_calls_.size(), 1u);
    ASSERT_EQ(apply_calls_.size(), 1u);
    EXPECT_TRUE(persist_calls_[0].full.is_null());  // null = 删除
    EXPECT_TRUE(apply_calls_[0].full.is_null());
}

TEST_F(ProcessConfigStoreTest, RemoveUnknownTargetThrows) {
    store_->load({{"dzmd_ctp", make_full_cfg()}});
    EXPECT_THROW(store_->remove("not_exist"), std::runtime_error);
    EXPECT_TRUE(persist_calls_.empty());
}

TEST_F(ProcessConfigStoreTest, RemovePersistFailureKeepsMirror) {
    store_.reset();
    store_.emplace(
        *writer_,
        [this](const std::string& name, const nlohmann::json& full) {
            persist_calls_.push_back({name, full});
            throw std::runtime_error("disk full");
        },
        [this](const std::string& name, const nlohmann::json& full) {
            apply_calls_.push_back({name, full});
        });
    store_->load({{"dzmd_ctp", make_full_cfg("旧名")}});

    EXPECT_THROW(store_->remove("dzmd_ctp"), std::runtime_error);
    // persist 已尝试且失败；apply 未调用；镜像条目保留
    ASSERT_EQ(persist_calls_.size(), 1u);
    EXPECT_TRUE(persist_calls_[0].full.is_null());
    EXPECT_TRUE(apply_calls_.empty());
    const auto* kept = store_->find("dzmd_ctp");
    ASSERT_NE(kept, nullptr);
    EXPECT_EQ((*kept)["display_name"], "旧名");
}

TEST_F(ProcessConfigStoreTest, RemoveApplyFailureKeepsMirror) {
    store_.reset();
    store_.emplace(
        *writer_,
        [this](const std::string& name, const nlohmann::json& full) {
            persist_calls_.push_back({name, full});
        },
        [this](const std::string& name, const nlohmann::json& full) {
            apply_calls_.push_back({name, full});
            throw std::runtime_error("apply failed");
        });
    store_->load({{"dzmd_ctp", make_full_cfg("旧名")}});

    EXPECT_THROW(store_->remove("dzmd_ctp"), std::runtime_error);
    ASSERT_EQ(persist_calls_.size(), 1u);
    ASSERT_EQ(apply_calls_.size(), 1u);
    EXPECT_TRUE(apply_calls_[0].full.is_null());
    // 镜像条目保留（erase 在回调之后, 异常时未执行）
    const auto* kept = store_->find("dzmd_ctp");
    ASSERT_NE(kept, nullptr);
    EXPECT_EQ((*kept)["display_name"], "旧名");
}

TEST_F(ProcessConfigStoreTest, RegisterProcessAddsEntry) {
    const auto full = make_full_cfg("新进程");
    EXPECT_NO_THROW(store_->register_process("dzmd_ctp", full));

    ASSERT_EQ(persist_calls_.size(), 1u);
    ASSERT_EQ(apply_calls_.size(), 1u);
    EXPECT_EQ(persist_calls_[0].name, "dzmd_ctp");
    EXPECT_EQ(persist_calls_[0].full["display_name"], "新进程");
    EXPECT_EQ(apply_calls_[0].full["display_name"], "新进程");
    const auto* stored = store_->find("dzmd_ctp");
    ASSERT_NE(stored, nullptr);
    EXPECT_EQ((*stored)["display_name"], "新进程");
    // 全量字段组齐全（契约 process: args/env/restart 必现）
    EXPECT_TRUE((*stored)["args"].is_array());
    EXPECT_TRUE((*stored)["env"].is_object());
    EXPECT_TRUE((*stored)["restart"].is_object());
}

TEST_F(ProcessConfigStoreTest, RegisterProcessDuplicateThrows) {
    store_->load({{"dzmd_ctp", make_full_cfg("原名")}});

    nlohmann::json dup = make_full_cfg("重复名");
    EXPECT_THROW(store_->register_process("dzmd_ctp", dup), std::runtime_error);

    // 已存在即失败：无回调、镜像保持原值
    EXPECT_TRUE(persist_calls_.empty());
    EXPECT_TRUE(apply_calls_.empty());
    const auto* kept = store_->find("dzmd_ctp");
    ASSERT_NE(kept, nullptr);
    EXPECT_EQ((*kept)["display_name"], "原名");
}

TEST_F(ProcessConfigStoreTest, RegisterProcessInvalidConfigThrows) {
    // 缺 args/env/restart 的必填字段组 → 校验失败
    nlohmann::json invalid = {{"display_name", "坏配置"}};
    EXPECT_THROW(store_->register_process("dzmd_ctp", invalid), std::runtime_error);

    EXPECT_TRUE(persist_calls_.empty());
    EXPECT_TRUE(apply_calls_.empty());
    EXPECT_EQ(store_->find("dzmd_ctp"), nullptr);
}

TEST_F(ProcessConfigStoreTest, RegisterProcessPersistFailureKeepsMirror) {
    store_.reset();
    store_.emplace(
        *writer_,
        [this](const std::string& name, const nlohmann::json& full) {
            persist_calls_.push_back({name, full});
            throw std::runtime_error("disk full");
        },
        [this](const std::string& name, const nlohmann::json& full) {
            apply_calls_.push_back({name, full});
        });

    EXPECT_THROW(store_->register_process("dzmd_ctp", make_full_cfg("新进程")), std::runtime_error);

    ASSERT_EQ(persist_calls_.size(), 1u);
    EXPECT_TRUE(apply_calls_.empty());
    EXPECT_EQ(store_->find("dzmd_ctp"), nullptr);
}

TEST_F(ProcessConfigStoreTest, RtnProcessConfigWritesFullMap) {
    nlohmann::json md = make_full_cfg("CTP行情");
    md["args"] = {"--name", "dzmd_ctp"};
    md["env"] = {{"MD_KEY", "MD_VAL"}};
    store_->load({{"dzmd_ctp", md}, {"dztd_ctp", make_full_cfg("CTP交易")}});
    store_->rtn_process_config();
    auto payload = last_rtn_payload();
    ASSERT_TRUE(payload.has_value());
    EXPECT_EQ(payload->size(), 2u);  // 全量（两个进程）

    // 契约 process: 全量角色下 args/env/restart 必须出现
    const auto& md_out = (*payload)["dzmd_ctp"];
    ASSERT_TRUE(md_out["args"].is_array());
    ASSERT_EQ(md_out["args"].size(), 2u);
    EXPECT_EQ(md_out["args"][0], "--name");
    EXPECT_EQ(md_out["args"][1], "dzmd_ctp");
    ASSERT_TRUE(md_out["env"].is_object());
    EXPECT_EQ(md_out["env"]["MD_KEY"], "MD_VAL");
    ASSERT_TRUE(md_out["restart"].is_object());
    ASSERT_TRUE(md_out["restart"].contains("enabled"));
    ASSERT_TRUE(md_out["restart"].contains("max_attempts"));
    ASSERT_TRUE(md_out["restart"].contains("backoff_sec"));
    EXPECT_EQ(md_out["restart"]["enabled"], true);
    EXPECT_EQ(md_out["restart"]["max_attempts"], 5);
    EXPECT_EQ(md_out["restart"]["backoff_sec"], 5);
    EXPECT_EQ(md_out["display_name"], "CTP行情");

    // 第二个条目同样必须携带三个必现字段组
    const auto& td_out = (*payload)["dztd_ctp"];
    EXPECT_TRUE(td_out["args"].is_array());
    EXPECT_TRUE(td_out["env"].is_object());
    ASSERT_TRUE(td_out["restart"].is_object());
    EXPECT_TRUE(td_out["restart"].contains("enabled"));
    EXPECT_TRUE(td_out["restart"].contains("max_attempts"));
    EXPECT_TRUE(td_out["restart"].contains("backoff_sec"));
    EXPECT_EQ(td_out["display_name"], "CTP交易");
}

TEST_F(ProcessConfigStoreTest, FindReturnsNullForUnknown) {
    store_->load({{"dzmd_ctp", make_full_cfg()}});
    EXPECT_EQ(store_->find("not_exist"), nullptr);
}

// load 按全量角色校验策略字段：非法策略条目跳过，合法策略条目入镜像
TEST_F(ProcessConfigStoreTest, LoadSkipsInvalidStrategyConfig) {
    nlohmann::json invalid_mismatch = make_strategy_cfg();  // native exe + kind native
    invalid_mismatch["kind"] = "python";                    // kind 与 exe 扩展名不一致
    nlohmann::json invalid_display = make_strategy_cfg();
    invalid_display["display_name"] = "策略不得有显示名";
    nlohmann::json initial = {{"alpha", make_strategy_cfg()},
                              {"bad_kind", invalid_mismatch},
                              {"bad_display", invalid_display}};
    store_->load(initial);
    ASSERT_NE(store_->find("alpha"), nullptr);
    EXPECT_EQ((*store_->find("alpha"))["category"], "strategy");
    EXPECT_EQ(store_->find("bad_kind"), nullptr);
    EXPECT_EQ(store_->find("bad_display"), nullptr);
}

// register_process 按全量角色校验策略字段：非法策略全量拒绝且无回调
TEST_F(ProcessConfigStoreTest, RegisterProcessRejectsInvalidStrategyConfig) {
    nlohmann::json invalid = make_strategy_cfg();
    invalid["exe"] = "/opt/strategies/alpha.py";  // kind=native 与 .py 不一致
    EXPECT_THROW(store_->register_process("alpha", invalid), std::runtime_error);
    EXPECT_TRUE(persist_calls_.empty());
    EXPECT_TRUE(apply_calls_.empty());
    EXPECT_EQ(store_->find("alpha"), nullptr);

    nlohmann::json invalid_python = make_strategy_cfg();
    invalid_python["python"] = "/usr/bin/python3";  // 非 python 策略不得出现 python
    EXPECT_THROW(store_->register_process("alpha", invalid_python), std::runtime_error);
    EXPECT_TRUE(persist_calls_.empty());
    EXPECT_EQ(store_->find("alpha"), nullptr);
}

// 策略条目 SET_PROCESS_CONFIG：可改字段合并入全量并持久化/应用；可选字段空串清除
TEST_F(ProcessConfigStoreTest, SetProcessConfigOnStrategyMergesFields) {
    auto initial = make_strategy_cfg();
    initial["python"] = "/usr/bin/python3";
    initial["config_path"] = "/opt/strategies/alpha/config.json";
    initial["readme_path"] = "/opt/strategies/alpha/README.md";
    initial["logs_dir"] = "/opt/strategies/alpha/logs";
    // 用 python 策略合法 fixture 覆盖（exe .py ↔ kind python）
    initial["exe"] = "/opt/strategies/alpha.py";
    initial["kind"] = "python";
    store_->load({{"alpha", initial}});
    ASSERT_NE(store_->find("alpha"), nullptr);

    const nlohmann::json patch = {
        {"args", {"--x"}},          {"md_source", "dzmd_other"},
        {"work_dir", "/opt/other"}, {"python", "/usr/bin/python3.12"},
        {"config_path", ""},        {"readme_path", ""},
        {"logs_dir", ""},
    };
    EXPECT_NO_THROW(store_->set_process_config("alpha", patch));
    ASSERT_EQ(persist_calls_.size(), 1u);
    ASSERT_EQ(apply_calls_.size(), 1u);
    const auto& full = persist_calls_[0].full;
    EXPECT_EQ(full["args"], nlohmann::json::array({"--x"}));
    EXPECT_EQ(full["md_source"], "dzmd_other");
    EXPECT_EQ(full["work_dir"], "/opt/other");
    EXPECT_EQ(full["python"], "/usr/bin/python3.12");
    EXPECT_FALSE(full.contains("config_path"));
    EXPECT_FALSE(full.contains("readme_path"));
    EXPECT_FALSE(full.contains("logs_dir"));
    // 身份字段与 enabled 保持不变
    EXPECT_EQ(full["category"], "strategy");
    EXPECT_EQ(full["exe"], "/opt/strategies/alpha.py");
    EXPECT_EQ(full["kind"], "python");
    EXPECT_EQ(full["enabled"], false);
    EXPECT_FALSE(full.contains("display_name"));
    // 镜像同步
    EXPECT_EQ((*store_->find("alpha"))["md_source"], "dzmd_other");
}

// 策略条目 SET_PROCESS_CONFIG：不可改字段逐个拒绝，无副作用（镜像/回调不变）
TEST_F(ProcessConfigStoreTest, SetProcessConfigOnStrategyRejectsImmutableFields) {
    const nlohmann::json initial = make_strategy_cfg();
    store_->load({{"alpha", initial}});
    const std::vector<std::pair<std::string, nlohmann::json>> patches = {
        {"name", "other"},  {"category", "strategy"}, {"exe", "/opt/other"},
        {"kind", "python"}, {"enabled", true},        {"display_name", "显示名"},
    };
    for (const auto& [field, value] : patches) {
        EXPECT_THROW(store_->set_process_config("alpha", nlohmann::json{{field, value}}),
                     std::runtime_error)
            << field;
    }
    EXPECT_TRUE(persist_calls_.empty());
    EXPECT_TRUE(apply_calls_.empty());
    EXPECT_EQ((*store_->find("alpha")).dump(), initial.dump());
}

// 非策略条目 SET_PROCESS_CONFIG 出现策略专用字段 → 拒绝且无副作用
TEST_F(ProcessConfigStoreTest, SetProcessConfigNonStrategyRejectsStrategyFields) {
    const auto initial = make_full_cfg();
    store_->load({{"dzmd_ctp", initial}});
    for (const auto& field : dztrader::platform::strategy_only_fields()) {
        const nlohmann::json value =
            field == "enabled" ? nlohmann::json(false) : nlohmann::json("x");
        EXPECT_THROW(store_->set_process_config("dzmd_ctp", nlohmann::json{{field, value}}),
                     std::runtime_error)
            << field;
    }
    EXPECT_TRUE(persist_calls_.empty());
    EXPECT_TRUE(apply_calls_.empty());
    EXPECT_EQ((*store_->find("dzmd_ctp")).dump(), initial.dump());
}

// 注入的策略业务校验回调：仅策略条目调用；失败抛异常且无回调/镜像不变；通过后正常持久化
TEST_F(ProcessConfigStoreTest, SetProcessConfigStrategyInvokesInjectedBusinessValidator) {
    int calls = 0;
    bool reject = true;
    store_.reset();
    store_.emplace(
        *writer_,
        [this](const std::string& name, const nlohmann::json& full) {
            persist_calls_.push_back({name, full});
        },
        [this](const std::string& name, const nlohmann::json& full) {
            apply_calls_.push_back({name, full});
        },
        [&calls, &reject](const nlohmann::json& merged,
                          const nlohmann::json&) -> std::optional<std::string> {
            ++calls;
            if (reject) {
                return "md source not registered: " + merged.value("md_source", std::string());
            }
            return std::nullopt;
        });
    const nlohmann::json strategy = make_strategy_cfg();
    store_->load({{"alpha", strategy}, {"dzmd_ctp", make_full_cfg("CTP行情")}});

    // 业务校验失败：抛 runtime_error，persist/apply 未调用，镜像不变
    EXPECT_THROW(store_->set_process_config("alpha", nlohmann::json{{"md_source", "dzmd_bad"}}),
                 std::runtime_error);
    EXPECT_EQ(calls, 1);
    EXPECT_TRUE(persist_calls_.empty());
    EXPECT_TRUE(apply_calls_.empty());
    EXPECT_EQ((*store_->find("alpha"))["md_source"], "dzmd_ctp");

    // 非策略条目不调用策略业务校验回调
    EXPECT_NO_THROW(
        store_->set_process_config("dzmd_ctp", nlohmann::json{{"display_name", "新名"}}));
    EXPECT_EQ(calls, 1);
    ASSERT_EQ(persist_calls_.size(), 1u);
    persist_calls_.clear();
    apply_calls_.clear();

    // 校验通过：合并后的全量值进入 persist/apply 与镜像
    reject = false;
    EXPECT_NO_THROW(
        store_->set_process_config("alpha", nlohmann::json{{"md_source", "dzmd_other"}}));
    EXPECT_EQ(calls, 2);
    ASSERT_EQ(persist_calls_.size(), 1u);
    ASSERT_EQ(apply_calls_.size(), 1u);
    EXPECT_EQ(persist_calls_[0].full["md_source"], "dzmd_other");
    EXPECT_EQ((*store_->find("alpha"))["md_source"], "dzmd_other");
}

// set_strategy_enabled：无 patch 仅写 enabled（persist/apply 收到全量新值，镜像同步），
// 其它字段保持不变
TEST_F(ProcessConfigStoreTest, SetStrategyEnabledWritesEnabledAndKeepsOtherFields) {
    const nlohmann::json initial = make_strategy_cfg();
    store_->load({{"alpha", initial}, {"dzmd_ctp", make_full_cfg("CTP行情")}});
    EXPECT_NO_THROW(store_->set_strategy_enabled("alpha", true));
    ASSERT_EQ(persist_calls_.size(), 1u);
    ASSERT_EQ(apply_calls_.size(), 1u);
    EXPECT_EQ(persist_calls_[0].name, "alpha");
    EXPECT_EQ(apply_calls_[0].name, "alpha");
    nlohmann::json expected = initial;
    expected["enabled"] = true;
    EXPECT_EQ(persist_calls_[0].full.dump(), expected.dump());
    EXPECT_EQ(apply_calls_[0].full.dump(), expected.dump());
    const auto* mirror = store_->find("alpha");
    ASSERT_NE(mirror, nullptr);
    EXPECT_EQ(mirror->dump(), expected.dump());
    EXPECT_EQ((*mirror)["enabled"], true);

    // false 亦走同一路径与会话全量持久化
    persist_calls_.clear();
    apply_calls_.clear();
    EXPECT_NO_THROW(store_->set_strategy_enabled("alpha", false));
    ASSERT_EQ(persist_calls_.size(), 1u);
    EXPECT_EQ(persist_calls_[0].full["enabled"], false);
    EXPECT_EQ((*store_->find("alpha"))["enabled"], false);
    // 非策略条目未被触碰
    EXPECT_EQ((*store_->find("dzmd_ctp"))["display_name"], "CTP行情");
}

// set_strategy_enabled 携带 patch：patch 与 enabled 一起合并/持久化/应用
TEST_F(ProcessConfigStoreTest, SetStrategyEnabledWithPatchMergesAtomically) {
    store_->load({{"alpha", make_strategy_cfg()}});
    const nlohmann::json patch = {{"args", {"--fast"}}, {"md_source", "dzmd_other"}};
    EXPECT_NO_THROW(store_->set_strategy_enabled("alpha", true, patch));
    ASSERT_EQ(persist_calls_.size(), 1u);
    const auto& full = persist_calls_[0].full;
    EXPECT_EQ(full["args"], nlohmann::json::array({"--fast"}));
    EXPECT_EQ(full["md_source"], "dzmd_other");
    EXPECT_EQ(full["enabled"], true);
    EXPECT_EQ(full["category"], "strategy");
    EXPECT_EQ(full["exe"], "/opt/strategies/alpha");
    EXPECT_EQ(store_->find("alpha")->dump(), full.dump());
}

// set_strategy_enabled：目标不存在 / 非策略条目 -> 抛异常且无回调/镜像不变
TEST_F(ProcessConfigStoreTest, SetStrategyEnabledRejectsUnknownAndNonStrategyTarget) {
    const nlohmann::json strategy = make_strategy_cfg();
    const nlohmann::json gateway = make_full_cfg("CTP行情");
    store_->load({{"alpha", strategy}, {"dzmd_ctp", gateway}});
    EXPECT_THROW(store_->set_strategy_enabled("not_exist", true), std::runtime_error);
    EXPECT_THROW(store_->set_strategy_enabled("dzmd_ctp", true), std::runtime_error);
    EXPECT_TRUE(persist_calls_.empty());
    EXPECT_TRUE(apply_calls_.empty());
    EXPECT_EQ(store_->find("alpha")->dump(), strategy.dump());
    EXPECT_EQ(store_->find("dzmd_ctp")->dump(), gateway.dump());
}

// set_strategy_enabled：patch 校验失败 / enabled 出现在 patch（不可改字段）-> 无副作用
TEST_F(ProcessConfigStoreTest, SetStrategyEnabledRejectsInvalidPatch) {
    const nlohmann::json initial = make_strategy_cfg();
    store_->load({{"alpha", initial}});
    EXPECT_THROW(store_->set_strategy_enabled("alpha", true, nlohmann::json{{"restart", nullptr}}),
                 std::runtime_error);
    EXPECT_THROW(store_->set_strategy_enabled("alpha", true, nlohmann::json{{"enabled", true}}),
                 std::runtime_error);
    EXPECT_THROW(store_->set_strategy_enabled("alpha", true, nlohmann::json{{"exe", "/x"}}),
                 std::runtime_error);
    EXPECT_TRUE(persist_calls_.empty());
    EXPECT_TRUE(apply_calls_.empty());
    EXPECT_EQ(store_->find("alpha")->dump(), initial.dump());
}

// set_strategy_enabled：注入的业务校验失败 -> 抛异常、persist/apply 未调用、镜像不变
TEST_F(ProcessConfigStoreTest, SetStrategyEnabledInvokesInjectedBusinessValidator) {
    int calls = 0;
    bool reject = true;
    store_.reset();
    store_.emplace(
        *writer_,
        [this](const std::string& name, const nlohmann::json& full) {
            persist_calls_.push_back({name, full});
        },
        [this](const std::string& name, const nlohmann::json& full) {
            apply_calls_.push_back({name, full});
        },
        [&calls, &reject](const nlohmann::json& merged,
                          const nlohmann::json&) -> std::optional<std::string> {
            ++calls;
            if (reject) {
                return "md source not registered: " + merged.value("md_source", std::string());
            }
            return std::nullopt;
        });
    const nlohmann::json strategy = make_strategy_cfg();
    store_->load({{"alpha", strategy}});
    EXPECT_THROW(
        store_->set_strategy_enabled("alpha", true, nlohmann::json{{"md_source", "dzmd_bad"}}),
        std::runtime_error);
    EXPECT_EQ(calls, 1);
    EXPECT_TRUE(persist_calls_.empty());
    EXPECT_TRUE(apply_calls_.empty());
    EXPECT_EQ(store_->find("alpha")->dump(), strategy.dump());

    reject = false;
    EXPECT_NO_THROW(
        store_->set_strategy_enabled("alpha", true, nlohmann::json{{"md_source", "dzmd_ok"}}));
    EXPECT_EQ(calls, 2);
    ASSERT_EQ(persist_calls_.size(), 1u);
    EXPECT_EQ(persist_calls_[0].full["md_source"], "dzmd_ok");
    EXPECT_EQ(persist_calls_[0].full["enabled"], true);
    // 无 patch 不触发业务校验（无 patch 字段可校验）
    persist_calls_.clear();
    EXPECT_NO_THROW(store_->set_strategy_enabled("alpha", false));
    EXPECT_EQ(calls, 2);
    ASSERT_EQ(persist_calls_.size(), 1u);
    EXPECT_EQ(persist_calls_[0].full["enabled"], false);
}

// set_strategy_enabled：持久化失败 / apply 失败 -> 镜像不变（强保证）
TEST_F(ProcessConfigStoreTest, SetStrategyEnabledCallbackFailureKeepsMirror) {
    const nlohmann::json initial = make_strategy_cfg();
    // persist 失败
    store_.reset();
    store_.emplace(
        *writer_,
        [this](const std::string& name, const nlohmann::json& full) {
            persist_calls_.push_back({name, full});
            throw std::runtime_error("disk full");
        },
        [this](const std::string& name, const nlohmann::json& full) {
            apply_calls_.push_back({name, full});
        });
    store_->load({{"alpha", initial}});
    EXPECT_THROW(store_->set_strategy_enabled("alpha", true), std::runtime_error);
    ASSERT_EQ(persist_calls_.size(), 1u);
    EXPECT_TRUE(apply_calls_.empty());
    EXPECT_EQ(store_->find("alpha")->dump(), initial.dump());

    // apply 失败
    persist_calls_.clear();
    apply_calls_.clear();
    store_.reset();
    store_.emplace(
        *writer_,
        [this](const std::string& name, const nlohmann::json& full) {
            persist_calls_.push_back({name, full});
        },
        [this](const std::string& name, const nlohmann::json& full) {
            apply_calls_.push_back({name, full});
            throw std::runtime_error("apply failed");
        });
    store_->load({{"alpha", initial}});
    EXPECT_THROW(store_->set_strategy_enabled("alpha", true), std::runtime_error);
    ASSERT_EQ(persist_calls_.size(), 1u);
    ASSERT_EQ(apply_calls_.size(), 1u);
    EXPECT_EQ(store_->find("alpha")->dump(), initial.dump());
}

}  // namespace
}  // namespace dztrader::master
