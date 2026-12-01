/**
 * @file td_place_order_controller_test.cpp
 * @brief 手工下单 REST 端点（契约 rest §2.9.12 / 契约 td-order）。
 *
 * 真 handler 直调 + 捕获响应（与 `td_refresh_controller_test` 同型），真 SHM 通道做帧断言，
 * 真账户注册表 + 进程镜像做预检，真 `OrderIdMeta`（跨进程共享计数器）做编号断言，
 * 真 platform.db 做 admin 判定。
 *
 * 断言 HTTP 语义（200/400/403/404/409/503）、**帧 payload 与请求逐字段一致**、编号来自共享
 * 计数器（不是本地自增），以及预检失败时一帧不写。
 */

#include "td_data_controller.h"

#include "fake_data_change_notifier.h"
#include "frame_router.h"
#include "ready_shm_fixture.h"
#include "repository.h"
#include "td_account_registry.h"
#include "td_domain_service.h"
#include "test_temp_dir.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <dztrader/core/core_data_type.h>
#include <dztrader/core/core_struct.h>
#include <dztrader/platform/process.h>
#include <dztrader/shm/order_id_meta.h>
#include <dztrader/struct.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace dztrader::webui {
namespace {

using test::ReadyShmFixture;

/// 记录广播的 WsBroadcaster 假实现（域服务构造需要；本文件不断言 WS）。
class NullBroadcaster : public WsBroadcaster {
public:
    void broadcast(const std::string&, const std::string&, const nlohmann::json&) override {}
};

class TdPlaceOrderControllerTest : public ::testing::Test {
protected:
    ReadyShmFixture shm_;
    std::filesystem::path dir_;
    FrameRouter router_{[](std::function<void()> f) { f(); }};
    NullBroadcaster ws_;
    FakeDataChangeNotifier notifier_;
    std::shared_ptr<Repository> repo_;
    std::shared_ptr<TdDomainService> domain_;
    std::shared_ptr<TdAccountRegistry> registry_;
    std::shared_ptr<ProcessMirror> process_mirror_;
    std::shared_ptr<ShmWriter> shm_writer_;
    std::shared_ptr<shm::OrderIdMeta> order_id_meta_;
    std::shared_ptr<TdCtrl> ctrl_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_td_place_order_test");
        std::filesystem::create_directories(dir_);
        // 真 platform.db：is_admin 走 ControllerBase → Repository::get_user_by_username
        repo_ = std::make_shared<Repository>(dir_ / "platform.db");
        repo_->create_user("admin", "Administrator", "admin@test.com", "pass", "admin");
        repo_->create_user("regular", "Regular User", "reg@test.com", "pass", "user");

        domain_ = std::make_shared<TdDomainService>(router_, ws_, notifier_);
        registry_ = std::make_shared<TdAccountRegistry>();
        process_mirror_ = std::make_shared<ProcessMirror>();
        // 共享计数器建在 fixture 的 shm 目录下（与生产同形态，名字唯一化避免并行互踩）
        order_id_meta_ = std::make_shared<shm::OrderIdMeta>(
            shm::OrderIdMeta::open_or_create("dz_place_order_test_order_id", dir_ / "shm"));
        shm_writer_ = std::make_shared<ShmWriter>(shm_.writer);
        rebuild_ctrl();
    }

    void TearDown() override {
        ctrl_.reset();
        order_id_meta_.reset();
        shm_writer_.reset();
        process_mirror_.reset();
        registry_.reset();
        domain_.reset();
        repo_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    void rebuild_ctrl() {
        ctrl_ = std::make_shared<TdCtrl>(repo_, domain_, /*orders=*/nullptr, /*trades=*/nullptr,
                                         /*positions=*/nullptr, /*trading_accounts=*/nullptr,
                                         registry_, process_mirror_, shm_writer_, order_id_meta_);
    }

    /// 目标网关注册 + Running（契约 rest §2.9.12 预检 3）。
    void prime_gateway(const std::string& gateway) {
        nlohmann::json configs = nlohmann::json::object();
        configs[gateway] = nlohmann::json{
            {"args", nlohmann::json::array()},
            {"env", nlohmann::json::object()},
            {"restart",
             nlohmann::json{{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}}}};
        process_mirror_->update_process_configs(configs);
        dztrader::platform::ProcessStatus status;
        status.name = gateway;
        status.state = dztrader::platform::ChildState::Running;
        process_mirror_->update_status(gateway, status);
    }

    /// 账户写进注册表（等价收到配置帧，契约 td-config §5）。
    void seed_account(const std::string& gateway, const std::string& account_id) {
        registry_->reconcile_gateway(gateway, {TdAccountRegistryEntry{.account_id = account_id,
                                                                      .gateway = gateway,
                                                                      .account_name = "",
                                                                      .enabled = true}});
        registry_->note_config_frame_received();
    }

    /// 账户 Ready（在线集合来源，契约 rest §2.9.1）。
    void mark_ready(const std::string& account_id) {
        DzAccountStatus status{};
        dztrader::copy_string(status.account_id, account_id.c_str(), true);
        status.state = DZ_ACCOUNT_READY;
        status.date = 20735;
        domain_->on_account_status(status);
    }

    /// 全部预检通过的场景（成功路径的基线）。
    void prime_ready_account() {
        prime_gateway("dztd_ctp");
        seed_account("dztd_ctp", "acc_a");
        mark_ready("acc_a");
    }

    /// 合法的限价开仓单（字段级用例在此基础上改一个字段）。
    static nlohmann::json valid_body() {
        return nlohmann::json{{"account_id", "acc_a"}, {"instrument_id", "rb2601"},
                              {"direction", "Long"},   {"position_effect", "Open"},
                              {"price", 3512.5},       {"volume", 2}};
    }

    drogon::HttpRequestPtr req_with_body(const std::string& user, const nlohmann::json& body) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->getAttributes()->insert("user_id", user);
        req->setBody(body.dump());
        return req;
    }

    drogon::HttpRequestPtr req_with_raw_body(const std::string& user, const std::string& body) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->getAttributes()->insert("user_id", user);
        req->setBody(body);
        return req;
    }

    drogon::HttpResponsePtr invoke(const drogon::HttpRequestPtr& req) {
        drogon::HttpResponsePtr captured;
        ctrl_->place_order(req,
                           [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
        return captured;
    }

    static nlohmann::json parse_body(const drogon::HttpResponsePtr& resp) {
        return nlohmann::json::parse(resp->getBody());
    }

    /// 从真通道读第一帧 `TD_ORDER_REQ` 并解码 payload（basic 帧，无 instance_id）。
    struct CapturedOrder {
        bool found = false;
        DzOrderReq payload{};
    };
    CapturedOrder capture_order_frame() {
        CapturedOrder out;
        while (const auto* raw = shm_.reader->next_frame()) {
            const shm::FrameView view(raw);
            if (view.type() != DZ_FRAME_TD_ORDER_REQ) {
                continue;
            }
            EXPECT_GE(view.frame_size(), sizeof(DzFrameHeader) + sizeof(DzOrderReq));
            std::memcpy(&out.payload, &view.payload<DzOrderReq>(), sizeof(DzOrderReq));
            out.found = true;
            break;
        }
        return out;
    }
};

// ============================================================================
// 成功路径：200 + order_id + 帧 payload 与请求逐字段一致
// ============================================================================

TEST_F(TdPlaceOrderControllerTest, DispatchesOrderFrameAndReturnsOrderId) {
    prime_ready_account();

    auto resp = invoke(req_with_body("admin", valid_body()));

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    EXPECT_TRUE(body.at("ok").get<bool>());
    ASSERT_TRUE(body.contains("order_id"));
    const auto order_id = body.at("order_id").get<DzOrderId>();
    EXPECT_GE(order_id, 0);

    // 契约 td-order：basic 帧，payload = DzOrderReq，字段与请求一致。
    const auto frame = capture_order_frame();
    ASSERT_TRUE(frame.found);
    EXPECT_EQ(frame.payload.order_id, order_id);
    EXPECT_STREQ(frame.payload.account_id, "acc_a");
    EXPECT_STREQ(frame.payload.instrument_id, "rb2601");
    EXPECT_EQ(frame.payload.direction, DZ_DIRECTION_LONG);
    EXPECT_EQ(frame.payload.position_effect, DZ_POSITION_EFFECT_OPEN);
    EXPECT_EQ(frame.payload.price_type, DZ_PRICE_LIMIT);
    EXPECT_DOUBLE_EQ(frame.payload.price, 3512.5);
    EXPECT_EQ(frame.payload.volume, 2);
    // 缺省策略标识 → 保留值 /manual（契约 rest §2.9.12）
    EXPECT_STREQ(frame.payload.strategy_id, DZ_STRATEGY_ID_MANUAL);
    // 备注不映射（产品明确不要备注字段）
    EXPECT_STREQ(frame.payload.remark, "");
}

TEST_F(TdPlaceOrderControllerTest, ExplicitStrategyIdIsWrittenVerbatim) {
    prime_ready_account();
    auto body = valid_body();
    body["strategy_id"] = "stg_demo";

    auto resp = invoke(req_with_body("admin", body));

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto frame = capture_order_frame();
    ASSERT_TRUE(frame.found);
    EXPECT_STREQ(frame.payload.strategy_id, "stg_demo");
}

TEST_F(TdPlaceOrderControllerTest, EmptyStrategyIdFallsBackToManual) {
    prime_ready_account();
    auto body = valid_body();
    body["strategy_id"] = "";

    auto resp = invoke(req_with_body("admin", body));

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto frame = capture_order_frame();
    ASSERT_TRUE(frame.found);
    EXPECT_STREQ(frame.payload.strategy_id, DZ_STRATEGY_ID_MANUAL);
}

TEST_F(TdPlaceOrderControllerTest, ShortAndCloseVariantsMapToFrameEnums) {
    prime_ready_account();
    auto body = valid_body();
    body["direction"] = "Short";
    body["position_effect"] = "CloseToday";

    auto resp = invoke(req_with_body("admin", body));

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto frame = capture_order_frame();
    ASSERT_TRUE(frame.found);
    EXPECT_EQ(frame.payload.direction, DZ_DIRECTION_SHORT);
    EXPECT_EQ(frame.payload.position_effect, DZ_POSITION_EFFECT_CLOSE_TODAY);
}

// 契约 rest §2.9.12 预检 4：order_id 来自跨进程共享计数器（不是本地自增）。
// 断言方式：预先 bump 计数器，端点取到的编号必须 >= 该值且随后计数器前进。
TEST_F(TdPlaceOrderControllerTest, OrderIdComesFromSharedCounter) {
    prime_ready_account();
    // 模拟「历史上已有 10000 笔委托」：计数器被播种到 10001
    (void)order_id_meta_->ensure_at_least(10001);

    auto resp = invoke(req_with_body("admin", valid_body()));

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto order_id = parse_body(resp).at("order_id").get<DzOrderId>();
    EXPECT_GE(order_id, 10001);
    // 计数器已被本次 generate 推进（下一个值更大），证明用的是共享计数器而非本地自增
    EXPECT_GT(order_id_meta_->current(), order_id);
}

TEST_F(TdPlaceOrderControllerTest, ConsecutiveOrdersGetDistinctAscendingIds) {
    prime_ready_account();

    const auto first =
        parse_body(invoke(req_with_body("admin", valid_body()))).at("order_id").get<DzOrderId>();
    const auto second =
        parse_body(invoke(req_with_body("admin", valid_body()))).at("order_id").get<DzOrderId>();

    EXPECT_LT(first, second);
}

// ============================================================================
// 403：仅 admin（契约 rest §2.9.12 预检 1）
// ============================================================================

TEST_F(TdPlaceOrderControllerTest, NonAdminReturns403AndWritesNoFrame) {
    prime_ready_account();

    auto resp = invoke(req_with_body("regular", valid_body()));

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k403Forbidden);
    const auto body = parse_body(resp);
    EXPECT_EQ(body.at("error").get<std::string>(), "admin required");
    EXPECT_EQ(body.at("code").get<std::string>(), "admin_required");
    EXPECT_FALSE(shm_.has_any_frame());
}

// ============================================================================
// 400：请求体形状与字段校验（契约 rest §2.9.12 预检 2），不带 code
// ============================================================================

TEST_F(TdPlaceOrderControllerTest, InvalidJsonReturns400) {
    prime_ready_account();

    auto resp = invoke(req_with_raw_body("admin", "{not json"));

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
    EXPECT_EQ(parse_body(resp).at("error").get<std::string>(), "bad request");
    EXPECT_FALSE(parse_body(resp).contains("code"));
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdPlaceOrderControllerTest, NonObjectBodyReturns400) {
    prime_ready_account();

    auto resp = invoke(req_with_raw_body("admin", "[1,2,3]"));

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdPlaceOrderControllerTest, MissingRequiredFieldReturns400) {
    prime_ready_account();
    const char* fields[] = {"account_id",      "instrument_id", "direction",
                            "position_effect", "price",         "volume"};
    for (const char* field : fields) {
        auto body = valid_body();
        body.erase(field);
        auto resp = invoke(req_with_body("admin", body));
        ASSERT_NE(resp, nullptr) << "field=" << field;
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest) << "field=" << field;
        EXPECT_FALSE(shm_.has_any_frame()) << "field=" << field;
    }
}

TEST_F(TdPlaceOrderControllerTest, UnknownEnumValuesReturn400) {
    prime_ready_account();
    // 出账方向不接受 Net / Unknown；开平不接受 Auto / Unknown（td 侧同样硬拒，
    // 契约 rest §2.9.12 要求 REST 层就挡掉，不写注定被拒的数据）
    const std::pair<const char*, const char*> invalid_values[] = {
        {"direction", "Net"},        {"direction", "Unknown"},       {"direction", "long"},
        {"position_effect", "Auto"}, {"position_effect", "Unknown"},
    };
    for (const auto& [field, value] : invalid_values) {
        auto body = valid_body();
        body[field] = value;
        auto resp = invoke(req_with_body("admin", body));
        ASSERT_NE(resp, nullptr) << "field=" << field << " value=" << value;
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest)
            << "field=" << field << " value=" << value;
        EXPECT_FALSE(shm_.has_any_frame()) << "field=" << field << " value=" << value;
    }
}

TEST_F(TdPlaceOrderControllerTest, NonPositiveVolumeReturns400) {
    prime_ready_account();
    for (const int volume : {0, -1}) {
        auto body = valid_body();
        body["volume"] = volume;
        auto resp = invoke(req_with_body("admin", body));
        ASSERT_NE(resp, nullptr) << "volume=" << volume;
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest) << "volume=" << volume;
        EXPECT_FALSE(shm_.has_any_frame());
    }
}

// 契约说的是「正整数」，不是「JSON 整数类型」：`2.0` 等价于 `2` 必须收；
// `2.5` 不是整数手数，必须拒（不能靠 static_cast 静默截成 2 手）。
TEST_F(TdPlaceOrderControllerTest, FractionalVolumeReturns400ButIntegralFloatAccepted) {
    prime_ready_account();

    auto fractional = valid_body();
    fractional["volume"] = 2.5;
    auto bad = invoke(req_with_body("admin", fractional));
    ASSERT_NE(bad, nullptr);
    EXPECT_EQ(bad->getStatusCode(), drogon::k400BadRequest);
    EXPECT_FALSE(shm_.has_any_frame());

    auto integral_float = valid_body();
    integral_float["volume"] = 3.0;
    auto ok = invoke(req_with_body("admin", integral_float));
    ASSERT_NE(ok, nullptr);
    EXPECT_EQ(ok->getStatusCode(), drogon::k200OK);
    const auto frame = capture_order_frame();
    ASSERT_TRUE(frame.found);
    EXPECT_EQ(frame.payload.volume, 3);
}

TEST_F(TdPlaceOrderControllerTest, NonFinitePriceReturns400) {
    prime_ready_account();
    // price 必须是有限数字：字符串 / 布尔都不接受（NaN 无法用合法 JSON 表达，
    // 故只测类型不符这一可构造的分支）
    for (const auto& bad_price : {nlohmann::json("3512.5"), nlohmann::json(true)}) {
        auto body = valid_body();
        body["price"] = bad_price;
        auto resp = invoke(req_with_body("admin", body));
        ASSERT_NE(resp, nullptr) << "price=" << bad_price.dump();
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest) << "price=" << bad_price.dump();
        EXPECT_FALSE(shm_.has_any_frame());
    }
}

TEST_F(TdPlaceOrderControllerTest, OverlongStringsReturn400WithoutTruncation) {
    prime_ready_account();
    // 超出 DzInstrumentId（88）/ DzStrategyId（64）/ DzAccountId（32）容量 → 400，
    // **不得静默截断**（截断会静默改掉合约或订单归属）
    const std::pair<const char*, std::string> cases[] = {
        {"instrument_id", std::string(sizeof(DzInstrumentId), 'x')},
        {"strategy_id", std::string(sizeof(DzStrategyId), 'x')},
        {"account_id", std::string(sizeof(DzAccountId), 'x')},
    };
    for (const auto& [field, value] : cases) {
        auto body = valid_body();
        body[field] = value;
        auto resp = invoke(req_with_body("admin", body));
        ASSERT_NE(resp, nullptr) << "field=" << field;
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest) << "field=" << field;
        EXPECT_FALSE(shm_.has_any_frame()) << "field=" << field;
    }
}

// ============================================================================
// 404 / 409 / 503：账户在线守卫（与资金刷新端点同一实现与同一套错误码）
// ============================================================================

TEST_F(TdPlaceOrderControllerTest, UnknownAccountReturns404AndWritesNoFrame) {
    prime_gateway("dztd_ctp");
    registry_->note_config_frame_received();  // 注册表可用但不含该账户

    auto resp = invoke(req_with_body("admin", valid_body()));

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k404NotFound);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "account_not_found");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdPlaceOrderControllerTest, GatewayNotRunningReturns409AndWritesNoFrame) {
    seed_account("dztd_ctp", "acc_a");
    mark_ready("acc_a");
    // 不 prime_gateway：进程镜像里没有 Running 状态

    auto resp = invoke(req_with_body("admin", valid_body()));

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k409Conflict);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "gateway_not_running");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdPlaceOrderControllerTest, OfflineAccountReturns409AndWritesNoFrame) {
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    // 不 mark_ready：账户未 Ready

    auto resp = invoke(req_with_body("admin", valid_body()));

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k409Conflict);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "account_offline");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdPlaceOrderControllerTest, DegradedRegistryReturns503) {
    prime_gateway("dztd_ctp");
    // 注册表未收到任何配置帧（available=false）→ 503，不因「查不到」误判 404

    auto resp = invoke(req_with_body("admin", valid_body()));

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    EXPECT_EQ(parse_body(resp).at("error").get<std::string>(), "account registry unavailable");
    EXPECT_FALSE(parse_body(resp).contains("code"));
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdPlaceOrderControllerTest, ShmWriterNotReadyReturns503) {
    prime_ready_account();
    // 未就绪 writer（nullptr 底层 MultiWriter）→ is_ready() false
    shm_writer_ = std::make_shared<ShmWriter>(std::shared_ptr<shm::MultiWriter>());
    rebuild_ctrl();

    auto resp = invoke(req_with_body("admin", valid_body()));

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    EXPECT_EQ(parse_body(resp).at("error").get<std::string>(), "shm writer not available");
    EXPECT_FALSE(parse_body(resp).contains("code"));
    EXPECT_FALSE(shm_.has_any_frame());
}

// 契约 rest §2.9.12 预检 4：计数器未装配 → 503，**不降级本地分配、不写帧**。
TEST_F(TdPlaceOrderControllerTest, MissingOrderIdMetaReturns503AndWritesNoFrame) {
    prime_ready_account();
    order_id_meta_.reset();
    rebuild_ctrl();

    auto resp = invoke(req_with_body("admin", valid_body()));

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    EXPECT_EQ(parse_body(resp).at("error").get<std::string>(), "shm writer not available");
    EXPECT_FALSE(shm_.has_any_frame());
}

// 预检顺序：admin 先于请求体校验（非 admin + 坏 body → 403 而不是 400）
TEST_F(TdPlaceOrderControllerTest, AdminPrecedesBodyValidation) {
    prime_ready_account();

    auto resp = invoke(req_with_raw_body("regular", "{not json"));

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k403Forbidden);
    EXPECT_FALSE(shm_.has_any_frame());
}

// 预检顺序：请求体校验先于账户守卫（坏 body + 未登记账户 → 400 而不是 404）
TEST_F(TdPlaceOrderControllerTest, BodyValidationPrecedesAccountGuard) {
    prime_gateway("dztd_ctp");
    registry_->note_config_frame_received();
    auto body = valid_body();
    body.erase("volume");

    auto resp = invoke(req_with_body("admin", body));

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
    EXPECT_FALSE(shm_.has_any_frame());
}

}  // namespace
}  // namespace dztrader::webui
