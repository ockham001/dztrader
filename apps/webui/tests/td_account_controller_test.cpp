/**
 * @file td_account_controller_test.cpp
 * @brief 账户注册表读端点与账户配置写端点（契约 rest §2.9.7 / §2.9.9）。
 *
 * 真 handler 直调 + 捕获响应（与 `market_source_controller_test` 同型），真 SQLite 临时库
 * （真 platform.db schema），真 SHM 通道做帧 payload 断言（`ReadyShmFixture` 模式）。
 * 断言 HTTP 语义与契约锚点：状态码、`code` 机器码、帧 `{op, params}` 形状、失败时不写帧。
 */

#include "td_account_controller.h"
#include "fake_data_change_notifier.h"
#include "fake_td_account_registry_store.h"
#include "ready_shm_fixture.h"
#include "td_account_registry.h"
#include "test_temp_dir.h"
#include "test_util.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <dztrader/core/core_data_type.h>
#include <dztrader/platform/process.h>
#include <dztrader/platform/strategy_identity.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace dztrader::webui {
namespace {

using test::ReadyShmFixture;  // 共享 SHM 夹具，见 ready_shm_fixture.h

class TdAccountControllerTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::shared_ptr<Repository> repo_;
    std::shared_ptr<TdAccountRegistry> registry_;
    std::shared_ptr<ProcessMirror> process_mirror_;
    std::shared_ptr<ShmWriter> shm_writer_;
    std::shared_ptr<TdAccountCtrl> ctrl_;
    nlohmann::json primed_gateways_ = nlohmann::json::object();

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_td_account_controller_test");
        std::filesystem::create_directories(dir_);
        // 真 platform.db（Repository ctor 跑 run_schema）——注册表持久层用真 schema。
        repo_ = std::make_shared<Repository>(dir_ / "platform.db");
        repo_->create_user("admin", "Administrator", "admin@test.com", "pass", "admin");
        repo_->create_user("regular", "Regular User", "reg@test.com", "pass", "user");
        registry_ = std::make_shared<TdAccountRegistry>(
            std::make_unique<RepositoryTdAccountRegistryStore>(*repo_));
        process_mirror_ = std::make_shared<ProcessMirror>();
        // 未就绪 writer（临时目录无 dz_shm_event 通道）→ is_ready() false
        shm_writer_ = std::make_shared<ShmWriter>(std::filesystem::temp_directory_path());
        ctrl_ = std::make_shared<TdAccountCtrl>(repo_, registry_, process_mirror_, shm_writer_);
    }

    void TearDown() override {
        ctrl_.reset();
        shm_writer_.reset();
        process_mirror_.reset();
        registry_.reset();
        repo_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    drogon::HttpRequestPtr admin_req(const std::string& body = "") {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->getAttributes()->insert("user_id", std::string("admin"));
        if (!body.empty()) {
            req->setBody(body);
        }
        return req;
    }
    drogon::HttpRequestPtr user_req(const std::string& body = "") {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->getAttributes()->insert("user_id", std::string("regular"));
        if (!body.empty()) {
            req->setBody(body);
        }
        return req;
    }

    template <typename Fn, typename... Args>
    drogon::HttpResponsePtr invoke(Fn fn, const drogon::HttpRequestPtr& req, Args&&... args) {
        drogon::HttpResponsePtr captured;
        (ctrl_.get()->*fn)(
            req, [&captured](const drogon::HttpResponsePtr& r) { captured = r; },
            std::forward<Args>(args)...);
        return captured;
    }

    static nlohmann::json parse_body(const drogon::HttpResponsePtr& resp) {
        return nlohmann::json::parse(resp->getBody());
    }

    /// 断言错误响应：状态码 + 契约 rest §1 的机器码。
    static void expect_error(const drogon::HttpResponsePtr& resp,
                             drogon::HttpStatusCode status,
                             const std::string& code) {
        ASSERT_NE(resp.get(), nullptr);
        EXPECT_EQ(resp->getStatusCode(), status);
        const auto body = parse_body(resp);
        ASSERT_TRUE(body.contains("code")) << "body=" << body.dump();
        EXPECT_EQ(body.at("code").get<std::string>(), code) << "body=" << body.dump();
    }

    /// 注入就绪 writer（配合 ReadyShmFixture 做帧断言）。
    void use_ready_shm(ReadyShmFixture& shm) {
        shm_writer_ = std::make_shared<ShmWriter>(shm.writer);
        ctrl_ = std::make_shared<TdAccountCtrl>(repo_, registry_, process_mirror_, shm_writer_);
    }

    /// 把一个交易网关置为「已注册 + Running」（预检 2 + 3 通过）。
    /// **累积**：进程配置帧是全量映射（契约 process），多次调用不能互相抹掉——
    /// 那会与"两个网关同时存在"的真实场景不符。
    void prime_gateway(const std::string& gateway) {
        primed_gateways_[gateway] = nlohmann::json{
            {"args", nlohmann::json::array()},
            {"env", nlohmann::json::object()},
            {"restart",
             nlohmann::json{{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}}}};
        process_mirror_->update_process_configs(primed_gateways_);
        dztrader::platform::ProcessStatus status;
        status.name = gateway;
        status.state = dztrader::platform::ChildState::Running;
        process_mirror_->update_status(gateway, status);
    }

    /// 模拟该网关从进程配置中消失（网关被移除，契约 process）。
    void unregister_gateways() {
        primed_gateways_ = nlohmann::json::object();
        process_mirror_->update_process_configs(primed_gateways_);
    }

    /// 把账户直接写进注册表（等价于收到一帧配置回报），不经过 HTTP。
    /// **整组**写入（契约 td-config §4：配置帧始终全量）——多次调用会互相替换，
    /// 需要多个账户时一次传入。
    void seed_account(const std::string& gateway,
                      const std::string& account_id,
                      bool enabled = true,
                      const std::string& account_name = "") {
        seed_accounts(gateway, {{account_id, enabled, account_name}});
    }

    struct SeedAccount {
        std::string account_id;
        bool enabled = true;
        std::string account_name;
    };

    void seed_accounts(const std::string& gateway, std::vector<SeedAccount> accounts) {
        std::vector<TdAccountRegistryEntry> entries;
        entries.reserve(accounts.size());
        for (const auto& account : accounts) {
            entries.push_back(TdAccountRegistryEntry{.account_id = account.account_id,
                                                     .gateway = gateway,
                                                     .account_name = account.account_name,
                                                     .enabled = account.enabled});
        }
        registry_->reconcile_gateway(gateway, entries);
    }

    /// 一条 AddAccount 的合法请求体（ext 按契约 td-config §2.3 的 CTP 形态：无 user_id）。
    static std::string add_body(const std::string& gateway,
                                const std::string& account_id,
                                const std::string& account_name = "") {
        nlohmann::json account = {{"account_id", account_id},
                                  {"enabled", true},
                                  {"risk_control_enabled", false},
                                  {"ext", {{"broker_id", "9999"}, {"password", "p"}}}};
        if (!account_name.empty()) {
            account["account_name"] = account_name;
        }
        return nlohmann::json{{"gateway", gateway}, {"account", account}}.dump();
    }
};

// ============================================================================
// GET /api/td/accounts（契约 rest §2.9.9）
// ============================================================================

TEST_F(TdAccountControllerTest, ListDegradesWhenNoSnapshotEverReceived) {
    // 未收到任何配置帧、platform.db 也未恢复出条目 → available:false + reason，**不是**空数组。
    auto resp = invoke(&TdAccountCtrl::list, user_req());
    ASSERT_NE(resp.get(), nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    EXPECT_FALSE(body.at("available").get<bool>());
    EXPECT_EQ(body.at("reason").get<std::string>(), "no_gateway_snapshot");
    EXPECT_FALSE(body.contains("accounts")) << "degraded body has only available+reason";
}

TEST_F(TdAccountControllerTest, ListIsAvailableForAuthenticatedNonAdmin) {
    // 权限：任意已认证用户（不是 admin，契约 rest §2.9.9）。
    registry_->note_config_frame_received();
    auto resp = invoke(&TdAccountCtrl::list, user_req());
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    EXPECT_TRUE(body.at("available").get<bool>());
    EXPECT_TRUE(body.at("accounts").is_array());
    EXPECT_TRUE(body.at("accounts").empty());
}

TEST_F(TdAccountControllerTest, ListReturnsRegistryEntriesSortedWithEnabledAndName) {
    seed_accounts("dztd_ctp", {{"acc_b", true, "B 账户"}, {"acc_a", false, ""}});

    auto resp = invoke(&TdAccountCtrl::list, user_req());
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    ASSERT_TRUE(body.at("available").get<bool>());
    ASSERT_EQ(body.at("accounts").size(), 2U);
    // 契约 rest §2.9.9：按 account_id 升序；account_name 空串 = 未设置（不在服务端规范化）。
    EXPECT_EQ(body.at("accounts")[0].at("account_id").get<std::string>(), "acc_a");
    EXPECT_EQ(body.at("accounts")[0].at("account_name").get<std::string>(), "");
    EXPECT_EQ(body.at("accounts")[0].at("gateway").get<std::string>(), "dztd_ctp");
    EXPECT_FALSE(body.at("accounts")[0].at("enabled").get<bool>());
    EXPECT_EQ(body.at("accounts")[1].at("account_id").get<std::string>(), "acc_b");
    EXPECT_EQ(body.at("accounts")[1].at("account_name").get<std::string>(), "B 账户");
    EXPECT_TRUE(body.at("accounts")[1].at("enabled").get<bool>());
}

TEST_F(TdAccountControllerTest, ListIsAvailableAfterRestartLoadFromPlatformDb) {
    seed_account("dztd_ctp", "acc_a");
    // 模拟重启：新注册表实例从同一个 platform.db 恢复。
    registry_ = std::make_shared<TdAccountRegistry>(
        std::make_unique<RepositoryTdAccountRegistryStore>(*repo_));
    ASSERT_EQ(registry_->load(), 1U);
    ctrl_ = std::make_shared<TdAccountCtrl>(repo_, registry_, process_mirror_, shm_writer_);

    auto resp = invoke(&TdAccountCtrl::list, user_req());
    const auto body = parse_body(resp);
    EXPECT_TRUE(body.at("available").get<bool>()) << "restored rows make the list trustworthy";
    ASSERT_EQ(body.at("accounts").size(), 1U);
    EXPECT_TRUE(body.at("accounts")[0].at("enabled").get<bool>())
        << "known degradation (rest §2.9.9): enabled is not persisted, defaults to true";
}

// ============================================================================
// POST /api/td/accounts（契约 rest §2.9.7）
// ============================================================================

TEST_F(TdAccountControllerTest, CreateAsNonAdminReturns403WithAdminRequiredCode) {
    auto resp = invoke(&TdAccountCtrl::create, user_req(add_body("dztd_ctp", "acc_a")));
    ASSERT_EQ(resp->getStatusCode(), drogon::k403Forbidden);
    const auto body = parse_body(resp);
    EXPECT_EQ(body.at("error").get<std::string>(), "admin required");
    EXPECT_EQ(body.at("code").get<std::string>(), "admin_required");
}

TEST_F(TdAccountControllerTest, CreateWithUnregisteredGatewayReturns400InvalidGateway) {
    // 形如 dztd_* 但不在进程配置里 → 预检 2 失败（不是 409，也不是 404）。
    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "acc_a")));
    ASSERT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
    const auto body = parse_body(resp);
    EXPECT_EQ(body.at("code").get<std::string>(), "invalid_gateway");
}

TEST_F(TdAccountControllerTest, CreateWithNonTdGatewayReturns400InvalidGateway) {
    prime_gateway("dzmd_ctp");
    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dzmd_ctp", "acc_a")));
    ASSERT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "invalid_gateway");
}

TEST_F(TdAccountControllerTest, CreateWithStoppedGatewayReturns409GatewayNotRunning) {
    prime_gateway("dztd_ctp");
    dztrader::platform::ProcessStatus status;
    status.name = "dztd_ctp";
    status.state = dztrader::platform::ChildState::Stopped;
    process_mirror_->update_status("dztd_ctp", status);

    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "acc_a")));
    ASSERT_EQ(resp->getStatusCode(), drogon::k409Conflict);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "gateway_not_running");
}

TEST_F(TdAccountControllerTest, CreateWithDuplicateAccountReturns409AccountExists) {
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");

    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "acc_a")));
    ASSERT_EQ(resp->getStatusCode(), drogon::k409Conflict);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "account_exists");
}

TEST_F(TdAccountControllerTest, CreateRejectsAccountOwnedByAnotherGateway) {
    // 契约 td-config §5：account_id 全局唯一（跨网关）——已禁用/离线账户同样占位。
    prime_gateway("dztd_ctp");
    prime_gateway("dztd_ctp_2");
    seed_account("dztd_ctp_2", "acc_a");

    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "acc_a")));
    ASSERT_EQ(resp->getStatusCode(), drogon::k409Conflict);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "account_exists");
}

TEST_F(TdAccountControllerTest, CreateRejectsMissingOrNonStringAccountId) {
    // 契约 rest §2.9.7 预检 4：`account_id` 非空是字段规则——缺失/类型不符与空串一样回
    // invalid_account_id（前端按 code 定位字段），不是容器形状错误。
    prime_gateway("dztd_ctp");
    for (const std::string& body :
         {nlohmann::json{{"gateway", "dztd_ctp"}, {"account", {{"enabled", true}}}}.dump(),
          nlohmann::json{{"gateway", "dztd_ctp"}, {"account", {{"account_id", 42}}}}.dump()}) {
        expect_error(invoke(&TdAccountCtrl::create, admin_req(body)), drogon::k400BadRequest,
                     "invalid_account_id");
    }
}

TEST_F(TdAccountControllerTest, CreateRejectsAccountIdLongerThan31Bytes) {
    prime_gateway("dztd_ctp");
    const std::string too_long(32, 'x');  // dztrader::AccountId 容量 32，可用 31
    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", too_long)));
    expect_error(resp, drogon::k400BadRequest, "invalid_account_id");
}

TEST_F(TdAccountControllerTest, CreateAcceptsAccountIdExactly31Bytes) {
    ReadyShmFixture shm;
    prime_gateway("dztd_ctp");
    use_ready_shm(shm);
    const std::string max_ok(31, 'x');

    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", max_ok)));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
}

TEST_F(TdAccountControllerTest, CreateRejectsEmptyAccountIdAsInvalidAccountId) {
    prime_gateway("dztd_ctp");
    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "")));
    expect_error(resp, drogon::k400BadRequest, "invalid_account_id");
}

TEST_F(TdAccountControllerTest, CreateRejectsAccountIdWithSpaceOrColon) {
    // AC4 / 契约 td-config §7：ASCII 可见字符 0x21–0x7E，禁空格、禁 `:`（复合键已取消，
    // 不让旧形态回流）；路径分隔符与点号见下一个用例（ADR 0057）。
    prime_gateway("dztd_ctp");
    for (const char* id : {"000 01", "00001:x", " 00001", "00001\t"}) {
        auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", id)));
        expect_error(resp, drogon::k400BadRequest, "invalid_account_id");
    }
}

TEST_F(TdAccountControllerTest, CreateRejectsAccountIdWithPathSeparatorOrDot) {
    // ADR 0057 / 契约 td-config §7：account_id 会被 td 网关直接当作 CTP 流文件目录名，
    // 路径分隔符与点号（`.` / `..` / Windows 尾点）一律非法。
    prime_gateway("dztd_ctp");
    for (const char* id : {"000/01", "000\\01", "000.01", "..", ".", "00001."}) {
        auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", id)));
        expect_error(resp, drogon::k400BadRequest, "invalid_account_id");
    }
}

TEST_F(TdAccountControllerTest, CreateRejectsNonAsciiAccountId) {
    prime_gateway("dztd_ctp");
    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "账户001")));
    expect_error(resp, drogon::k400BadRequest, "invalid_account_id");
}

TEST_F(TdAccountControllerTest, CreateRejectsAccountIdEqualToProcessName) {
    // AC4：账户级帧的 instance_id 就是 account_id，与进程级共用镜像键空间（general §5）。
    // 保留进程名判定来自平台唯一登记表且按 ASCII 大小写不敏感（共享 predicate）。
    prime_gateway("dztd_ctp");
    prime_gateway("dzmd_ctp");
    prime_gateway("dzweb");  // dzweb 也是进程配置条目（master 拉起）
    for (const char* process : {"dztd_ctp", "dzmd_ctp", "dzweb", "dztraderd", "DZWEB", "DzSysMon",
                                "DZTRADERD", "DZTD_CTP"}) {
        auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", process)));
        expect_error(resp, drogon::k400BadRequest, "invalid_account_id");
    }
}

TEST_F(TdAccountControllerTest, CreateRejectsEveryReservedProcessNameEntryCaseInsensitively) {
    // 遍历保留名登记表：每个条目（精确名 + 前缀 + 后缀）及其大写变体都被账户 ID 预检拒绝；
    // 新增表项自动被覆盖。`stg.` 不在保留名表内（策略 ID 允许），仍由账户字符集拒绝。
    prime_gateway("dztd_ctp");
    bool saw_entry = false;
    for (const auto& entry : dztrader::platform::kReservedProcessNames) {
        saw_entry = true;
        const std::string base(entry.name);
        std::vector<std::string> names{base};
        if (entry.match == dztrader::platform::ReservedNameMatch::Prefix) {
            names.push_back(base + "future");
        }
        for (const std::string& name : names) {
            std::string upper = name;
            for (char& c : upper) {
                if (c >= 'a' && c <= 'z') {
                    c = static_cast<char>(c - 'a' + 'A');
                }
            }
            for (const std::string& candidate : {name, upper}) {
                auto resp =
                    invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", candidate)));
                EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest) << candidate;
                EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "invalid_account_id")
                    << candidate;
            }
        }
    }
    EXPECT_TRUE(saw_entry);
}

TEST_F(TdAccountControllerTest, CreateRejectsAccountIdInReservedProcessNamespace) {
    // 契约 td-config §7 的进程名形态（`dzmd_*` / `dztd_*` / `stg.*`）：网关可动态注册，
    // 未注册的空闲名字同样要预留（两类 instance_id 共用一个镜像键空间）。
    // `stg_` 前缀预留已移除（#1005）：策略判据是 process_config 的 category=="strategy"，
    // 已注册策略 ID 由镜像命中，不再按名字前缀判定。
    prime_gateway("dztd_ctp");
    for (const char* reserved :
         {"dztd_xtp", "dzmd_future", "stg.demo", "DZTD_XTP", "Dzmd_Future"}) {
        auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", reserved)));
        expect_error(resp, drogon::k400BadRequest, "invalid_account_id");
    }
}

TEST_F(TdAccountControllerTest, CreateRejectsAccountIdEqualToRegisteredStrategyName) {
    // #1005：策略判据 = process_config 条目的 category=="strategy"，名字不必带 stg_ 前缀；
    // 已注册策略 ID（如 alpha）仍与账户级 instance_id 共用镜像键空间，必须拒绝。
    prime_gateway("dztd_ctp");
    primed_gateways_["alpha"] =
        nlohmann::json{{"category", "strategy"},
                       {"exe", "/opt/strategies/alpha"},
                       {"kind", "native"},
                       {"work_dir", "/opt/strategies"},
                       {"md_source", "dzmd_ctp"},
                       {"enabled", false},
                       {"args", nlohmann::json::array()},
                       {"env", nlohmann::json::object()},
                       {"restart", {{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}}}};
    process_mirror_->update_process_configs(primed_gateways_);
    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "alpha")));
    expect_error(resp, drogon::k400BadRequest, "invalid_account_id");
}

TEST_F(TdAccountControllerTest, CreateAcceptsUnregisteredStgDemoWithoutPrefixRejection) {
    // #1005：未注册的 `stg_demo` 不再因前缀被拒（`stg_` 前缀预留已移除）→ 真实 create 200。
    ReadyShmFixture shm;
    prime_gateway("dztd_ctp");
    use_ready_shm(shm);
    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "stg_demo")));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto cap = shm.capture_inst_frame(dztrader::FRAME_TD_REQ_MODIFY_CONFIG, "dztd_ctp");
    ASSERT_TRUE(cap.found);
    EXPECT_EQ(cap.payload.at("params").at("account_id").get<std::string>(), "stg_demo");
}

TEST_F(TdAccountControllerTest, CreateRejectsAccountNameTooLongOrWithControlChar) {
    prime_gateway("dztd_ctp");
    const std::string too_long(65, 'n');
    expect_error(invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "acc_a", too_long))),
                 drogon::k400BadRequest, "invalid_account_name");
    expect_error(
        invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "acc_b", "bad\tname"))),
        drogon::k400BadRequest, "invalid_account_name");
}

TEST_F(TdAccountControllerTest, CreateAcceptsChineseAccountNameAndForwardsIt) {
    ReadyShmFixture shm;
    prime_gateway("dztd_ctp");
    use_ready_shm(shm);

    auto resp =
        invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "acc_a", "我的主账户")));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);

    // dzweb 只校验、不改写：account_name 原值随 AddAccount params 透传给目标网关。
    const auto cap = shm.capture_inst_frame(dztrader::FRAME_TD_REQ_MODIFY_CONFIG, "dztd_ctp");
    ASSERT_TRUE(cap.found);
    EXPECT_EQ(cap.payload.at("params").at("account_name").get<std::string>(), "我的主账户");
}

TEST_F(TdAccountControllerTest, CreateRejectsNonStringAccountName) {
    prime_gateway("dztd_ctp");
    const std::string body =
        nlohmann::json{{"gateway", "dztd_ctp"},
                       {"account", {{"account_id", "acc_a"}, {"account_name", 42}}}}
            .dump();
    expect_error(invoke(&TdAccountCtrl::create, admin_req(body)), drogon::k400BadRequest,
                 "invalid_account_name");
}

TEST_F(TdAccountControllerTest, CreateRejectsDuplicateAccountName) {
    // 契约 rest §2.9.7 预检 5：名字全局唯一且与 id 展平判定。
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a", true, "主账户");

    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "acc_b", "主账户")));
    expect_error(resp, drogon::k409Conflict, "account_name_exists");
}

TEST_F(TdAccountControllerTest, CreateRejectsAccountNameEqualToOtherAccountId) {
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");

    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "acc_b", "acc_a")));
    expect_error(resp, drogon::k409Conflict, "account_name_exists");
}

TEST_F(TdAccountControllerTest, CreateRejectsAccountIdEqualToOtherAccountName) {
    // 展平判定四组合之一：新 id 撞已有账户的名字也要拒绝（交叉冲突）。
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a", true, "main");

    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "main")));
    expect_error(resp, drogon::k409Conflict, "account_name_exists");
}

TEST_F(TdAccountControllerTest, CreateRejectsAccountNameNfcEquivalentToExisting) {
    // 契约 td-config §7：NFC 规范化后字节比较——预组合 é 与 "e"+U+0301 视为同名。
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a", true, "\xC3\xA9");

    auto resp =
        invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "acc_b", "e\xCC\x81")));
    expect_error(resp, drogon::k409Conflict, "account_name_exists");
}

TEST_F(TdAccountControllerTest, CreateWithEmptyAccountNameIsAllowed) {
    // 空串 = 未设置（不算撞名）；同一请求里 account_name 显式给空串也应放行。
    ReadyShmFixture shm;
    prime_gateway("dztd_ctp");
    use_ready_shm(shm);

    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "acc_a", "")));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
}

TEST_F(TdAccountControllerTest, CreatePrecheckOrderGatewayBeforeFieldValidation) {
    // 契约 rest §2.9.7：POST 顺序 1→2→3→4→5——网关非 Running(409) 先于字段非法(400)。
    prime_gateway("dztd_ctp");
    dztrader::platform::ProcessStatus status;
    status.name = "dztd_ctp";
    status.state = dztrader::platform::ChildState::Stopped;
    process_mirror_->update_status("dztd_ctp", status);

    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "bad id")));
    expect_error(resp, drogon::k409Conflict, "gateway_not_running");
}

TEST_F(TdAccountControllerTest, CreatePrecheckOrderAccountIdBeforeAccountName) {
    // 预检 4 内部先 id 后 name：两者都非法时回 invalid_account_id（契约的顺序语义）。
    prime_gateway("dztd_ctp");
    const std::string too_long(65, 'n');
    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "bad id", too_long)));
    expect_error(resp, drogon::k400BadRequest, "invalid_account_id");
}

TEST_F(TdAccountControllerTest, CreatePrecheckOrderAccountExistsBeforeNameConflict) {
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a", true, "主账户");

    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "acc_a", "主账户")));
    expect_error(resp, drogon::k409Conflict, "account_exists");
}

TEST_F(TdAccountControllerTest, CreateRejectsNonObjectOrMissingFields) {
    prime_gateway("dztd_ctp");
    for (const char* body :
         {"[]", "{}", R"({"gateway":"dztd_ctp"})", R"({"account":{"account_id":"a"}})"}) {
        auto resp = invoke(&TdAccountCtrl::create, admin_req(body));
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest) << "body=" << body;
    }
}

TEST_F(TdAccountControllerTest, CreateReturns503WhenWriterNotReady) {
    prime_gateway("dztd_ctp");
    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "acc_a")));
    ASSERT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    // 503 = 请求未被受理（基础设施不可用），不带 §2.9.7 的预检 code。
    EXPECT_FALSE(parse_body(resp).contains("code"));
}

TEST_F(TdAccountControllerTest, CreateDispatchesAddAccountFrame) {
    ReadyShmFixture shm;
    prime_gateway("dztd_ctp");
    use_ready_shm(shm);

    auto resp = invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "acc_a")));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(parse_body(resp).at("ok").get<bool>());

    const auto cap = shm.capture_inst_frame(dztrader::FRAME_TD_REQ_MODIFY_CONFIG, "dztd_ctp");
    ASSERT_TRUE(cap.found) << "expect TD_REQ_MODIFY_CONFIG frame to dztd_ctp";
    EXPECT_EQ(cap.payload.at("op").get<std::string>(), "AddAccount");
    // params = 账户配置对象原样透传（dzweb 不解析 ext，契约 rest §2.9.7 预检 6）
    const auto& params = cap.payload.at("params");
    EXPECT_EQ(params.at("account_id").get<std::string>(), "acc_a");
    EXPECT_EQ(params.at("enabled").get<bool>(), true);
    EXPECT_EQ(params.at("ext").at("broker_id").get<std::string>(), "9999");
}

// ============================================================================
// PUT /api/td/accounts/{account_id}（契约 rest §2.9.7）
// ============================================================================

TEST_F(TdAccountControllerTest, UpdateAsNonAdminReturns403) {
    auto resp = invoke(&TdAccountCtrl::update, user_req("{}"), std::string("acc_a"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k403Forbidden);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "admin_required");
}

TEST_F(TdAccountControllerTest, UpdateUnknownAccountReturns404AccountNotFound) {
    prime_gateway("dztd_ctp");
    auto resp = invoke(&TdAccountCtrl::update, admin_req("{}"), std::string("nope"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k404NotFound);
    const auto body = parse_body(resp);
    EXPECT_EQ(body.at("error").get<std::string>(), "account not found");
    EXPECT_EQ(body.at("code").get<std::string>(), "account_not_found");
}

TEST_F(TdAccountControllerTest, UpdateResolvesGatewayFromRegistry) {
    // PUT 的 gateway 只能从注册表解析（契约 rest §2.9.7：路径不含 gateway）。
    ReadyShmFixture shm;
    prime_gateway("dztd_ctp_2");
    use_ready_shm(shm);
    seed_account("dztd_ctp_2", "acc_a");

    auto resp = invoke(&TdAccountCtrl::update, admin_req(R"({"risk_control_enabled":true})"),
                       std::string("acc_a"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);

    const auto cap = shm.capture_inst_frame(dztrader::FRAME_TD_REQ_MODIFY_CONFIG, "dztd_ctp_2");
    ASSERT_TRUE(cap.found) << "frame must go to the gateway resolved from the registry";
    EXPECT_EQ(cap.payload.at("op").get<std::string>(), "UpdateAccount");
}

TEST_F(TdAccountControllerTest, UpdateReturns400WhenGatewayRemoved) {
    // 注册表还留着账户（投影滞后于进程移除），但网关已不在进程配置里 → 预检 2 命中
    // `invalid_gateway`(400) 而非 `gateway_not_running`(409)：这是 PUT/DELETE 预检顺序
    // （admin → 注册表解析 → dztd_* → Running）的必然结果，不是缺陷。
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    unregister_gateways();  // 网关已移除
    auto resp = invoke(&TdAccountCtrl::update, admin_req("{}"), std::string("acc_a"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "invalid_gateway");
}

TEST_F(TdAccountControllerTest, UpdateRejectsAccountIdInBody) {
    // 契约 rest §2.9.7：路径是 account_id 的唯一来源，body 出现即 400。
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    auto resp = invoke(&TdAccountCtrl::update,
                       admin_req(R"({"account_id":"acc_b","risk_control_enabled":true})"),
                       std::string("acc_a"));
    EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
}

TEST_F(TdAccountControllerTest, UpdateRejectsNonObjectBody) {
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    auto resp = invoke(&TdAccountCtrl::update, admin_req("[1,2]"), std::string("acc_a"));
    EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
}

TEST_F(TdAccountControllerTest, UpdateInjectsAccountIdAndDispatchesEmptyObject) {
    // 契约 rest §2.9.7：`{}` → `{"op":"UpdateAccount","params":{"account_id":<路径>}}`。
    ReadyShmFixture shm;
    prime_gateway("dztd_ctp");
    use_ready_shm(shm);
    seed_account("dztd_ctp", "acc_a");

    auto resp = invoke(&TdAccountCtrl::update, admin_req("{}"), std::string("acc_a"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);

    const auto cap = shm.capture_inst_frame(dztrader::FRAME_TD_REQ_MODIFY_CONFIG, "dztd_ctp");
    ASSERT_TRUE(cap.found);
    EXPECT_EQ(cap.payload.at("op").get<std::string>(), "UpdateAccount");
    const nlohmann::json expected = {{"account_id", "acc_a"}};
    EXPECT_EQ(cap.payload.at("params"), expected);
}

TEST_F(TdAccountControllerTest, UpdatePassesThroughFieldsAndExtWithoutValidation) {
    // 预检 6：dzweb 不校验 ext（柜台特有字段由目标网关校验），原样透传。
    ReadyShmFixture shm;
    prime_gateway("dztd_ctp");
    use_ready_shm(shm);
    seed_account("dztd_ctp", "acc_a");

    const std::string body = R"({"enabled":false,"ext":{"password":"****","unknown_field":1}})";
    auto resp = invoke(&TdAccountCtrl::update, admin_req(body), std::string("acc_a"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);

    const auto cap = shm.capture_inst_frame(dztrader::FRAME_TD_REQ_MODIFY_CONFIG, "dztd_ctp");
    ASSERT_TRUE(cap.found);
    const auto& params = cap.payload.at("params");
    EXPECT_EQ(params.at("account_id").get<std::string>(), "acc_a");
    EXPECT_EQ(params.at("enabled").get<bool>(), false);
    EXPECT_EQ(params.at("ext").at("unknown_field").get<int>(), 1);
}

TEST_F(TdAccountControllerTest, UpdateRenamesAccountByName) {
    // 契约 rest §2.9.7：改名走 PUT，字段级 merge；dzweb 只校验唯一性并注入 account_id。
    ReadyShmFixture shm;
    prime_gateway("dztd_ctp");
    use_ready_shm(shm);
    seed_account("dztd_ctp", "acc_a", true, "旧名字");

    auto resp = invoke(&TdAccountCtrl::update, admin_req(R"({"account_name":"新名字"})"),
                       std::string("acc_a"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);

    const auto cap = shm.capture_inst_frame(dztrader::FRAME_TD_REQ_MODIFY_CONFIG, "dztd_ctp");
    ASSERT_TRUE(cap.found);
    EXPECT_EQ(cap.payload.at("op").get<std::string>(), "UpdateAccount");
    const nlohmann::json expected = {{"account_name", "新名字"}, {"account_id", "acc_a"}};
    EXPECT_EQ(cap.payload.at("params"), expected);
}

TEST_F(TdAccountControllerTest, UpdateRejectsInvalidAccountName) {
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    const std::string too_long(65, 'n');

    expect_error(
        invoke(&TdAccountCtrl::update, admin_req(nlohmann::json{{"account_name", too_long}}.dump()),
               std::string("acc_a")),
        drogon::k400BadRequest, "invalid_account_name");
    expect_error(invoke(&TdAccountCtrl::update, admin_req(R"({"account_name":"bad\nname"})"),
                        std::string("acc_a")),
                 drogon::k400BadRequest, "invalid_account_name");
    expect_error(
        invoke(&TdAccountCtrl::update, admin_req(nlohmann::json{{"account_name", 42}}.dump()),
               std::string("acc_a")),
        drogon::k400BadRequest, "invalid_account_name");
}

TEST_F(TdAccountControllerTest, UpdateRejectsNameConflictWithOtherAccountExcludingSelf) {
    prime_gateway("dztd_ctp");
    seed_accounts("dztd_ctp", {{"acc_a", true, "甲"}, {"acc_b", true, "乙"}});

    // 改成别人的名字 → 409（排除自身：改成自己当前的名字是允许的）。
    expect_error(
        invoke(&TdAccountCtrl::update, admin_req(R"({"account_name":"乙"})"), std::string("acc_a")),
        drogon::k409Conflict, "account_name_exists");
    expect_error(invoke(&TdAccountCtrl::update, admin_req(R"({"account_name":"acc_b"})"),
                        std::string("acc_a")),
                 drogon::k409Conflict, "account_name_exists");
}

TEST_F(TdAccountControllerTest, UpdateAllowsKeepingOwnNameAndOwnIdAsName) {
    // 契约 td-config §2.2：同一账户允许 name == 自己的 id；改名排除自身（旧名字不算冲突）。
    ReadyShmFixture shm;
    prime_gateway("dztd_ctp");
    use_ready_shm(shm);
    seed_account("dztd_ctp", "acc_a", true, "主账户");

    EXPECT_EQ(invoke(&TdAccountCtrl::update, admin_req(R"({"account_name":"主账户"})"),
                     std::string("acc_a"))
                  ->getStatusCode(),
              drogon::k200OK);
    EXPECT_EQ(invoke(&TdAccountCtrl::update, admin_req(R"({"account_name":"acc_a"})"),
                     std::string("acc_a"))
                  ->getStatusCode(),
              drogon::k200OK);
}

TEST_F(TdAccountControllerTest, UpdateClearsNameWithEmptyString) {
    // 显式空串 = 清空并回落 account_id（ADR 0056 决策 3），不算撞名。
    ReadyShmFixture shm;
    prime_gateway("dztd_ctp");
    use_ready_shm(shm);
    seed_account("dztd_ctp", "acc_a", true, "主账户");

    auto resp =
        invoke(&TdAccountCtrl::update, admin_req(R"({"account_name":""})"), std::string("acc_a"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto cap = shm.capture_inst_frame(dztrader::FRAME_TD_REQ_MODIFY_CONFIG, "dztd_ctp");
    ASSERT_TRUE(cap.found);
    EXPECT_EQ(cap.payload.at("params").at("account_name").get<std::string>(), "");
}

TEST_F(TdAccountControllerTest, UpdatePrecheckOrderGatewayBeforeFieldValidation) {
    // 契约 rest §2.9.7 的 PUT 顺序 1→6→2→3→4：网关非 Running(409) 先于字段非法(400)。
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    dztrader::platform::ProcessStatus status;
    status.name = "dztd_ctp";
    status.state = dztrader::platform::ChildState::Stopped;
    process_mirror_->update_status("dztd_ctp", status);
    const std::string too_long(65, 'n');

    expect_error(
        invoke(&TdAccountCtrl::update, admin_req(nlohmann::json{{"account_name", too_long}}.dump()),
               std::string("acc_a")),
        drogon::k409Conflict, "gateway_not_running");
}

// ============================================================================
// DELETE /api/td/accounts/{account_id}（契约 rest §2.9.7）
// ============================================================================

TEST_F(TdAccountControllerTest, DeleteAsNonAdminReturns403) {
    auto resp = invoke(&TdAccountCtrl::remove, user_req(), std::string("acc_a"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k403Forbidden);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "admin_required");
}

TEST_F(TdAccountControllerTest, DeleteUnknownAccountReturns404AccountNotFound) {
    prime_gateway("dztd_ctp");
    auto resp = invoke(&TdAccountCtrl::remove, admin_req(), std::string("nope"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k404NotFound);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "account_not_found");
}

TEST_F(TdAccountControllerTest, DeleteDispatchesRemoveAccountFrame) {
    ReadyShmFixture shm;
    prime_gateway("dztd_ctp");
    use_ready_shm(shm);
    seed_account("dztd_ctp", "acc_a");

    auto resp = invoke(&TdAccountCtrl::remove, admin_req(), std::string("acc_a"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(parse_body(resp).at("ok").get<bool>());

    const auto cap = shm.capture_inst_frame(dztrader::FRAME_TD_REQ_MODIFY_CONFIG, "dztd_ctp");
    ASSERT_TRUE(cap.found);
    EXPECT_EQ(cap.payload.at("op").get<std::string>(), "RemoveAccount");
    const nlohmann::json expected = {{"account_id", "acc_a"}};
    EXPECT_EQ(cap.payload.at("params"), expected);
}

TEST_F(TdAccountControllerTest, DeleteDoesNotRemoveRegistryEntryItself) {
    // 注册表是**投影**：删除以 RTN_TD_CONFIG 到达为准（reconcile 掉该账户），
    // 写端点不在本地改注册表——否则失败回滚会让 UI 显示错误的账户集合。
    ReadyShmFixture shm;
    prime_gateway("dztd_ctp");
    use_ready_shm(shm);
    seed_account("dztd_ctp", "acc_a");

    auto resp = invoke(&TdAccountCtrl::remove, admin_req(), std::string("acc_a"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(registry_->contains("acc_a"))
        << "registry is frame-driven, not write-endpoint driven";
}

TEST_F(TdAccountControllerTest, DeleteReturns503WhenWriterNotReady) {
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    auto resp = invoke(&TdAccountCtrl::remove, admin_req(), std::string("acc_a"));
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
}

TEST_F(TdAccountControllerTest, PrecheckFailureWritesNoFrame) {
    // 契约 rest §2.9.7：预检失败时不写帧（失败不能变成对网关的误操作）。
    ReadyShmFixture shm;
    prime_gateway("dztd_ctp");
    use_ready_shm(shm);
    seed_account("dztd_ctp", "acc_a");

    EXPECT_EQ(
        invoke(&TdAccountCtrl::create, admin_req(add_body("dztd_ctp", "acc_a")))->getStatusCode(),
        drogon::k409Conflict);
    EXPECT_EQ(invoke(&TdAccountCtrl::update, admin_req("{}"), std::string("nope"))->getStatusCode(),
              drogon::k404NotFound);

    const auto cap = shm.capture_inst_frame(dztrader::FRAME_TD_REQ_MODIFY_CONFIG, "dztd_ctp");
    EXPECT_FALSE(cap.found) << "rejected requests must not write any frame";
}

// ============================================================================
// POST /api/td/accounts/{account_id}/login|logout（契约 rest §2.9.10 / 契约 td-connection）
// ============================================================================

TEST_F(TdAccountControllerTest, LoginAsNonAdminReturns403) {
    auto resp = invoke(&TdAccountCtrl::login, user_req(), std::string("acc_a"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k403Forbidden);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "admin_required");
}

TEST_F(TdAccountControllerTest, LoginUnknownAccountReturns404AccountNotFound) {
    registry_->note_config_frame_received();  // 注册表可用，但账户不在其中
    auto resp = invoke(&TdAccountCtrl::login, admin_req(), std::string("nope"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k404NotFound);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "account_not_found");
}

TEST_F(TdAccountControllerTest, LoginRegistryUnavailableReturns503NoCode) {
    // 注册表降级（尚未收到任何配置帧）：无法解析归属，属请求未被受理，不带 code。
    auto resp = invoke(&TdAccountCtrl::login, admin_req(), std::string("acc_a"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    EXPECT_FALSE(parse_body(resp).contains("code"));
    EXPECT_EQ(parse_body(resp).at("error").get<std::string>(), "account registry unavailable");
}

TEST_F(TdAccountControllerTest, LoginGatewayNotRunningReturns409) {
    seed_account("dztd_ctp", "acc_a");  // 已登记，但网关进程镜像非 Running
    auto resp = invoke(&TdAccountCtrl::login, admin_req(), std::string("acc_a"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k409Conflict);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "gateway_not_running");
}

TEST_F(TdAccountControllerTest, LoginWriterNotReadyReturns503NoCode) {
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    auto resp = invoke(&TdAccountCtrl::login, admin_req(), std::string("acc_a"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    EXPECT_FALSE(parse_body(resp).contains("code"));
    EXPECT_EQ(parse_body(resp).at("error").get<std::string>(), "shm writer not available");
}

TEST_F(TdAccountControllerTest, LoginPrecheckFailureWritesNoFrame) {
    // 契约 rest §2.9.10：预检失败不写帧（失败不能变成对网关的误操作）。
    ReadyShmFixture shm;
    use_ready_shm(shm);
    registry_->note_config_frame_received();

    EXPECT_EQ(invoke(&TdAccountCtrl::login, admin_req(), std::string("nope"))->getStatusCode(),
              drogon::k404NotFound);
    EXPECT_FALSE(shm.capture_inst_frame(dztrader::FRAME_TD_CONNECT, "dztd_ctp").found);
}

TEST_F(TdAccountControllerTest, LoginDispatchesConnectFrame) {
    ReadyShmFixture shm;
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    use_ready_shm(shm);

    auto resp = invoke(&TdAccountCtrl::login, admin_req(), std::string("acc_a"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(parse_body(resp).at("ok").get<bool>());

    const auto cap = shm.capture_inst_frame(dztrader::FRAME_TD_CONNECT, "dztd_ctp");
    ASSERT_TRUE(cap.found) << "expect TD_CONNECT frame to dztd_ctp";
    EXPECT_EQ(cap.payload, (nlohmann::json{{"account_id", "acc_a"}}));
}

TEST_F(TdAccountControllerTest, LogoutDispatchesDisconnectFrame) {
    ReadyShmFixture shm;
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    use_ready_shm(shm);

    auto resp = invoke(&TdAccountCtrl::logout, admin_req(), std::string("acc_a"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);

    const auto cap = shm.capture_inst_frame(dztrader::FRAME_TD_DISCONNECT, "dztd_ctp");
    ASSERT_TRUE(cap.found) << "expect TD_DISCONNECT frame to dztd_ctp";
    EXPECT_EQ(cap.payload, (nlohmann::json{{"account_id", "acc_a"}}));
}

}  // namespace
}  // namespace dztrader::webui
