/**
 * @file td_batch_cancel_controller_test.cpp
 * @brief 批量撤单 REST 端点（契约 rest §2.9.15 / 契约 td-order「批量撤单」）。
 *
 * 真 handler 直调 + 捕获响应（与本目录既有 controller 测试同型），真 SHM 通道做帧断言，
 * 真账户注册表 + 进程镜像做预检，真 platform.db 做 admin 判定。
 *
 * **本目标与 `td_cancel_order_controller_test` 的关键差异**：单笔撤单是 fire-and-forget
 * （200 即终态响应），本端点**同步等 td 的计数 RSP**。因此除了 HTTP 语义与「预检失败不写帧」，
 * 这里还要钉三件只有这一层能观察的事：
 * 1. 写出的 REQ 帧带 `request_id` / `account_id` / `instrument_id`，且与响应关联；
 * 2. RSP 到达后 HTTP 响应体是四个计数（**必须展示「已受理 n 笔 / 已跳过 m 笔」**）；
 * 3. 超时 → 504（**结果不明**，不是失败），td 报错 → 502。
 *
 * 超时用注入的假调度器驱动（`batch_cancel_service` 的 `set_timeout_scheduler`），不睡 5s。
 */

#include "td_data_controller.h"

#include "batch_cancel_service.h"
#include "fake_data_change_notifier.h"
#include "frame_router.h"
#include "ready_shm_fixture.h"
#include "repository.h"
#include "td_account_registry.h"
#include "td_domain_service.h"
#include "td_write_endpoint_fixture.h"
#include "test_temp_dir.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <dztrader/core/core_data_type.h>
#include <dztrader/platform/process.h>
#include <dztrader/platform/td_batch_cancel.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace dztrader::webui {
namespace {

using test::ReadyShmFixture;

/// 记录广播的 WsBroadcaster 假实现（域服务构造需要；本文件不断言 WS）。
class NullBroadcaster : public WsBroadcaster {
public:
    void broadcast(const std::string&, const std::string&, const nlohmann::json&) override {}
};

class TdBatchCancelControllerTest : public ::testing::Test {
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
    std::shared_ptr<TdCtrl> ctrl_;

    /// 注入的假超时调度器：用例显式触发「到点」，不睡 5s。
    std::vector<std::function<void()>> timeouts_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_td_batch_cancel_test");
        std::filesystem::create_directories(dir_);
        // 真 platform.db：is_admin 走 ControllerBase → Repository::get_user_by_username
        repo_ = std::make_shared<Repository>(dir_ / "platform.db");
        repo_->create_user("admin", "Administrator", "admin@test.com", "pass", "admin");
        repo_->create_user("regular", "Regular User", "reg@test.com", "pass", "user");

        domain_ = std::make_shared<TdDomainService>(router_, ws_, notifier_);
        domain_->batch_cancel_service().set_timeout_scheduler(
            [this](int /*delay_ms*/, std::function<void()> on_timeout) {
                timeouts_.push_back(std::move(on_timeout));
            });
        registry_ = std::make_shared<TdAccountRegistry>();
        process_mirror_ = std::make_shared<ProcessMirror>();
        shm_writer_ = std::make_shared<ShmWriter>(shm_.writer);
        rebuild_ctrl();
    }

    void TearDown() override {
        ctrl_.reset();
        shm_writer_.reset();
        process_mirror_.reset();
        registry_.reset();
        domain_.reset();
        repo_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    void rebuild_ctrl() { ctrl_ = make_ctrl(domain_); }

    /// 批量撤单端点只依赖前半段依赖（不装配委托编号计数器：批量撤单不分配 order_id）。
    std::shared_ptr<TdCtrl> make_ctrl(std::shared_ptr<TdDomainService> domain) {
        return std::make_shared<TdCtrl>(repo_, std::move(domain), /*orders=*/nullptr,
                                        /*trades=*/nullptr, /*positions=*/nullptr,
                                        /*trading_accounts=*/nullptr, registry_, process_mirror_,
                                        shm_writer_);
    }

    void prime_gateway(const std::string& gateway) {
        test::prime_td_gateway_running(*process_mirror_, gateway);
    }

    void seed_account(const std::string& gateway, const std::string& account_id) {
        test::seed_td_registry_account(*registry_, gateway, account_id);
    }

    void mark_ready(const std::string& account_id) {
        test::mark_td_account_ready(*domain_, account_id);
    }

    void prime_ready_account() {
        prime_gateway("dztd_ctp");
        seed_account("dztd_ctp", "acc_a");
        mark_ready("acc_a");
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
        ctrl_->batch_cancel(req,
                            [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
        return captured;
    }

    drogon::HttpResponsePtr invoke_admin(const nlohmann::json& body = {{"account_id", "acc_a"}}) {
        return invoke(req_with_body("admin", body));
    }

    static nlohmann::json parse_body(const drogon::HttpResponsePtr& resp) {
        return nlohmann::json::parse(resp->getBody());
    }

    /// 从真通道读第一帧 `TD_BATCH_CANCEL_REQ` 并解码 payload（JSON ext 帧，无 instance_id）。
    struct CapturedRequest {
        bool found = false;
        platform::DzBatchCancelReq payload{};
    };
    CapturedRequest capture_request_frame() {
        CapturedRequest out;
        while (const auto* raw = shm_.reader->next_frame()) {
            const shm::FrameView view(raw);
            if (view.type() != DZ_FRAME_TD_BATCH_CANCEL_REQ) {
                continue;
            }
            const auto* begin = reinterpret_cast<const char*>(view.ext_payload());
            out.payload = nlohmann::json::parse(begin, begin + view.ext_payload_size())
                              .get<platform::DzBatchCancelReq>();
            out.found = true;
            break;
        }
        return out;
    }

    /// 构造一条 td 的 RSP 并直接喂给域服务（等价 td 写完帧、监听线程解码后投递）。
    void deliver_rsp(int64_t request_id,
                     int32_t matched,
                     int32_t accepted,
                     int32_t skipped,
                     int32_t failed = 0,
                     int32_t leg_failed = 0,
                     int32_t error_id = 0) {
        platform::DzBatchCancelRsp rsp;
        rsp.request_id = request_id;
        rsp.account_id = "acc_a";
        rsp.matched = matched;
        rsp.accepted = accepted;
        rsp.skipped = skipped;
        rsp.failed = failed;
        rsp.leg_failed = leg_failed;
        rsp.error_id = error_id;
        domain_->on_batch_cancel_rsp(rsp);
    }

    /// 触发第 `index` 个已安排的超时。
    void fire_timeout(std::size_t index = 0) {
        ASSERT_LT(index, timeouts_.size()) << "no timeout was scheduled";
        timeouts_[index]();
    }
};

// ============================================================================
// 预检（失败时不写帧）
// ============================================================================

TEST_F(TdBatchCancelControllerTest, RegularUserIsForbidden) {
    prime_ready_account();
    auto resp = invoke(req_with_body("regular", nlohmann::json{{"account_id", "acc_a"}}));
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->statusCode(), drogon::k403Forbidden);
    EXPECT_EQ(parse_body(resp)["code"], "admin_required");
    EXPECT_FALSE(capture_request_frame().found) << "a rejected request must not write a frame";
}

TEST_F(TdBatchCancelControllerTest, MissingAccountIdIsBadRequest) {
    prime_ready_account();
    auto resp = invoke_admin(nlohmann::json::object());
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->statusCode(), drogon::k400BadRequest);
    EXPECT_FALSE(parse_body(resp).contains("code")) << "400 is not a machine-discriminated code";
    EXPECT_FALSE(capture_request_frame().found);
}

TEST_F(TdBatchCancelControllerTest, InvalidJsonBodyIsBadRequest) {
    prime_ready_account();
    auto resp = invoke(req_with_raw_body("admin", "{not json"));
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->statusCode(), drogon::k400BadRequest);
    EXPECT_FALSE(capture_request_frame().found);
}

TEST_F(TdBatchCancelControllerTest, NonObjectBodyIsBadRequest) {
    prime_ready_account();
    auto resp = invoke_admin(nlohmann::json::array({"acc_a"}));
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->statusCode(), drogon::k400BadRequest);
}

TEST_F(TdBatchCancelControllerTest, NonStringInstrumentIdIsBadRequest) {
    // instrument_id 选填但**类型必须对**：类型错按「请求无法解释」400，不静默忽略
    // （静默忽略会把它当成「全账户」——那正好是最危险的那种误解）。
    prime_ready_account();
    auto resp = invoke_admin(nlohmann::json{{"account_id", "acc_a"}, {"instrument_id", 123}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->statusCode(), drogon::k400BadRequest);
    EXPECT_FALSE(capture_request_frame().found);
}

TEST_F(TdBatchCancelControllerTest, OverlongInstrumentIdIsBadRequest) {
    // `DzInstrumentId` 容量 88 字节（含结尾 NUL）→ 上限 87。超长一律 400，不静默截断
    // （截断会把「撤 cu2601」变成「撤 cu260」——那是另一份合约）。
    prime_ready_account();
    auto resp = invoke_admin(
        nlohmann::json{{"account_id", "acc_a"}, {"instrument_id", std::string(88, 'x')}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->statusCode(), drogon::k400BadRequest);
    EXPECT_FALSE(capture_request_frame().found);
}

TEST_F(TdBatchCancelControllerTest, OfflineAccountIsRejected) {
    // 账户注册了、网关 Running，但账户没 Ready → 409 account_offline（与 §2.9.13 同守卫）。
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    auto resp = invoke_admin();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->statusCode(), drogon::k409Conflict);
    EXPECT_EQ(parse_body(resp)["code"], "account_offline");
    EXPECT_FALSE(capture_request_frame().found);
}

TEST_F(TdBatchCancelControllerTest, UnknownAccountIsNotFound) {
    prime_gateway("dztd_ctp");
    // 注册表**可用**但不含该账户：不标这一下的话注册表处于降级态（available:false），
    // 守卫会按「无法解析归属」回 503，而这条用例要钉的是 404。
    registry_->note_config_frame_received();
    auto resp = invoke_admin(nlohmann::json{{"account_id", "nosuch"}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->statusCode(), drogon::k404NotFound);
    EXPECT_EQ(parse_body(resp)["code"], "account_not_found");
}

TEST_F(TdBatchCancelControllerTest, DomainNotWiredIsServiceUnavailable) {
    // 装配故障（非客户端可修正）→ 503，不冒充「账户离线」。
    rebuild_ctrl();
    ctrl_ = make_ctrl(/*domain=*/nullptr);
    auto resp = invoke_admin();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->statusCode(), drogon::k503ServiceUnavailable);
    EXPECT_FALSE(parse_body(resp).contains("code"));
}

TEST_F(TdBatchCancelControllerTest, ShmWriterNotReadyIsServiceUnavailable) {
    prime_ready_account();
    shm_writer_ = std::make_shared<ShmWriter>(/*writer=*/nullptr);
    rebuild_ctrl();
    auto resp = invoke_admin();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->statusCode(), drogon::k503ServiceUnavailable);
    EXPECT_FALSE(parse_body(resp).contains("code"));
}

// ============================================================================
// 成功路径：写帧 → 等 RSP → 计数响应
// ============================================================================

TEST_F(TdBatchCancelControllerTest, DispatchesRequestAndReturnsCountsOnRsp) {
    prime_ready_account();

    drogon::HttpResponsePtr captured;
    ctrl_->batch_cancel(req_with_body("admin", nlohmann::json{{"account_id", "acc_a"}}),
                        [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
    // RSP 未到：本端点**同步等待**，因此此刻还没有响应（这是它与 fire-and-forget 端点的
    // 关键差异，也是下面各条断言的前提）。
    ASSERT_EQ(captured, nullptr)
        << "the endpoint must wait for the td counts, not answer 200 early";
    EXPECT_EQ(domain_->batch_cancel_service().pending_count(), 1u);

    const CapturedRequest sent = capture_request_frame();
    ASSERT_TRUE(sent.found) << "the batch cancel frame must be written";
    EXPECT_EQ(sent.payload.account_id, "acc_a");
    EXPECT_EQ(sent.payload.instrument_id, "") << "absent instrument_id = whole account";
    EXPECT_GT(sent.payload.request_id, 0) << "request_id is the correlation key";

    deliver_rsp(sent.payload.request_id, /*matched=*/5, /*accepted=*/3, /*skipped=*/2);

    ASSERT_NE(captured, nullptr) << "the RSP must settle the waiting REST request";
    EXPECT_EQ(captured->statusCode(), drogon::k200OK);
    const auto body = parse_body(captured);
    EXPECT_EQ(body["matched"], 5);
    EXPECT_EQ(body["accepted"], 3);
    EXPECT_EQ(body["skipped"], 2);
    EXPECT_EQ(body["failed"], 0);
    EXPECT_EQ(body["leg_failed"], 0);
    EXPECT_EQ(domain_->batch_cancel_service().pending_count(), 0u)
        << "a settled request must leave the pending table";
}

TEST_F(TdBatchCancelControllerTest, ForwardsInstrumentFilter) {
    // 按合约撤（合规文档 5.5.2 的两种范围之一）：过滤值必须原样进帧。
    prime_ready_account();
    drogon::HttpResponsePtr captured;
    ctrl_->batch_cancel(req_with_body("admin", nlohmann::json{{"account_id", "acc_a"},
                                                              {"instrument_id", "rb2601"}}),
                        [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });

    const CapturedRequest sent = capture_request_frame();
    ASSERT_TRUE(sent.found);
    EXPECT_EQ(sent.payload.instrument_id, "rb2601");
}

TEST_F(TdBatchCancelControllerTest, PartiallyTradedLegSkipIsReportedAsSkippedNotFailure) {
    // 契约 td-order 明确要求：跳过已终态 leg 是**正常路径**，`skipped` 不是失败。
    // 这条用例钉住「协议层不把它当错误」——HTTP 必须是 200 + 计数，不是 4xx/5xx。
    prime_ready_account();
    drogon::HttpResponsePtr captured;
    ctrl_->batch_cancel(req_with_body("admin", nlohmann::json{{"account_id", "acc_a"}}),
                        [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
    const CapturedRequest sent = capture_request_frame();
    ASSERT_TRUE(sent.found);

    // 2 笔部分成交可撤 + 2 笔已终态跳过（合规验收的操作形态）。
    deliver_rsp(sent.payload.request_id, /*matched=*/4, /*accepted=*/2, /*skipped=*/2);
    ASSERT_NE(captured, nullptr);
    EXPECT_EQ(captured->statusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(captured)["accepted"], 2);
    EXPECT_EQ(parse_body(captured)["skipped"], 2);
}

TEST_F(TdBatchCancelControllerTest, RspErrorIsBadGateway) {
    // td 侧明确失败（无会话 / 未就绪）→ 502（不带 code）。与 504（结果不明）分开。
    prime_ready_account();
    drogon::HttpResponsePtr captured;
    ctrl_->batch_cancel(req_with_body("admin", nlohmann::json{{"account_id", "acc_a"}}),
                        [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
    const CapturedRequest sent = capture_request_frame();
    ASSERT_TRUE(sent.found);

    deliver_rsp(sent.payload.request_id, 0, 0, 0, 0, 0, /*error_id=*/1);
    ASSERT_NE(captured, nullptr);
    EXPECT_EQ(captured->statusCode(), drogon::k502BadGateway);
    EXPECT_FALSE(parse_body(captured).contains("code"));
}

TEST_F(TdBatchCancelControllerTest, TimeoutIsGatewayTimeoutAndSettlesOnce) {
    // 504 语义：**结果不明**——请求可能已发出。前端不得自动重试（重试会对同一批委托
    // 重复发撤单请求）。这里只钉后端行为：超时兑现一次、回 504、释放在途项。
    prime_ready_account();
    drogon::HttpResponsePtr captured;
    ctrl_->batch_cancel(req_with_body("admin", nlohmann::json{{"account_id", "acc_a"}}),
                        [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
    const CapturedRequest sent = capture_request_frame();
    ASSERT_TRUE(sent.found);

    fire_timeout(0);
    ASSERT_NE(captured, nullptr);
    EXPECT_EQ(captured->statusCode(), drogon::k504GatewayTimeout);
    EXPECT_EQ(domain_->batch_cancel_service().pending_count(), 0u);

    // 迟到的 RSP：不得再改已发出的响应（否则同一请求两条响应，客户端拿到的顺序不确定）。
    auto late = captured;
    deliver_rsp(sent.payload.request_id, 9, 9, 0);
    EXPECT_EQ(late->statusCode(), drogon::k504GatewayTimeout);
}

TEST_F(TdBatchCancelControllerTest, EachRequestGetsItsOwnCorrelationId) {
    // 两笔并发（同一 IO 线程串行，但都在途）：各自拿到不同 request_id，各自的 RSP 兑现
    // 各自的回调——这是本层存在的全部理由。
    prime_ready_account();
    drogon::HttpResponsePtr first;
    drogon::HttpResponsePtr second;
    ctrl_->batch_cancel(req_with_body("admin", nlohmann::json{{"account_id", "acc_a"}}),
                        [&first](const drogon::HttpResponsePtr& resp) { first = resp; });
    const CapturedRequest req1 = capture_request_frame();
    ASSERT_TRUE(req1.found);

    ctrl_->batch_cancel(req_with_body("admin", nlohmann::json{{"account_id", "acc_a"}}),
                        [&second](const drogon::HttpResponsePtr& resp) { second = resp; });
    const CapturedRequest req2 = capture_request_frame();
    ASSERT_TRUE(req2.found);
    ASSERT_NE(req1.payload.request_id, req2.payload.request_id);

    // 后到先回：只有对应的那个回调被兑现。
    deliver_rsp(req2.payload.request_id, 7, 7, 0);
    ASSERT_NE(second, nullptr) << "the RSP must settle the request it belongs to";
    EXPECT_EQ(parse_body(second)["matched"], 7);
    EXPECT_EQ(first, nullptr) << "the other in-flight request must stay unsettled";

    deliver_rsp(req1.payload.request_id, 2, 1, 1);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(parse_body(first)["matched"], 2);
    EXPECT_EQ(parse_body(first)["skipped"], 1);
}

}  // namespace
}  // namespace dztrader::webui
