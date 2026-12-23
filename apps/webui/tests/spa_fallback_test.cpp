#include <gtest/gtest.h>
#include <dztrader/core/this_process.h>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <system_error>
#include "spa_fallback.h"

namespace {

namespace fs = std::filesystem;

using dztrader::webui::make_spa_fallback_handler;
using dztrader::webui::SpaFallbackHandler;

constexpr const char* kIndexContent = "<!DOCTYPE html><html><body>spa-index</body></html>";

class SpaFallbackTest : public ::testing::Test {
protected:
    fs::path dist_;
    fs::path not_built_;
    SpaFallbackHandler handler_;

    static fs::path unique_temp_dir(const std::string& tag) {
        // ctest -j 下同二进制各用例是独立进程，pid + random 避免互相覆盖
        std::random_device rd;
        return fs::temp_directory_path() /
               ("dz_webui_spa_fallback_test_" + tag + "_" +
                std::to_string(static_cast<uint32_t>(dztrader::this_process::pid())) + "_" +
                std::to_string(rd()));
    }

    void SetUp() override {
        dist_ = unique_temp_dir("dist");
        fs::create_directories(dist_);
        std::ofstream(dist_ / "index.html") << kIndexContent;
        not_built_ = unique_temp_dir("not_built");
        fs::create_directories(not_built_);
        handler_ = make_spa_fallback_handler(dist_);
    }

    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dist_, ec);
        fs::remove_all(not_built_, ec);
    }

    /// 同步调用 handler 并断言回调恰好一次，返回捕获的响应。
    static drogon::HttpResponsePtr invoke(const SpaFallbackHandler& handler,
                                          drogon::HttpMethod method,
                                          const std::string& path) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(method);
        req->setPath(path);
        drogon::HttpResponsePtr captured;
        int callback_calls = 0;
        handler(req, [&captured, &callback_calls](const drogon::HttpResponsePtr& resp) {
            captured = resp;
            ++callback_calls;
        });
        EXPECT_EQ(callback_calls, 1);
        EXPECT_NE(captured, nullptr);
        return captured;
    }
};

TEST_F(SpaFallbackTest, ServesIndexForNestedFrontendRoutes) {
    for (const char* path : {"/data/providers", "/data/import", "/data", "/", "/data/providers/"}) {
        SCOPED_TRACE(path);
        auto resp = invoke(handler_, drogon::Get, path);
        ASSERT_NE(resp, nullptr);
        EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
        // 夹具 index.html 远小于 200KB：drogon 1.9.12 的 newFileResponse 只在
        // useSendfile() && length > 200KB 时走 sendfile（sendfileName 非空），
        // 小文件直接读入 body —— 断言 body 为 index.html 内容等价于「回退到 index」。
        EXPECT_EQ(resp->body(), kIndexContent);
        EXPECT_NE(resp->contentTypeString().find("text/html"), std::string::npos);
    }
}

TEST_F(SpaFallbackTest, ReturnsJson404ForApiPaths) {
    for (const char* path : {"/api/unknown", "/api/unknown/deep", "/api"}) {
        SCOPED_TRACE(path);
        auto resp = invoke(handler_, drogon::Get, path);
        ASSERT_NE(resp, nullptr);
        EXPECT_EQ(resp->getStatusCode(), drogon::k404NotFound);
        EXPECT_NE(resp->contentTypeString().find("application/json"), std::string::npos);
        EXPECT_EQ(resp->body(), R"({"error":"not found"})");
        EXPECT_TRUE(resp->sendfileName().empty());
    }
    // API 分支对任意方法生效（先于非 GET 判定）
    SCOPED_TRACE("POST /api/unknown");
    auto resp = invoke(handler_, drogon::Post, "/api/unknown");
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k404NotFound);
    EXPECT_NE(resp->contentTypeString().find("application/json"), std::string::npos);
    EXPECT_EQ(resp->body(), R"({"error":"not found"})");
}

TEST_F(SpaFallbackTest, DoesNotServeIndexForAssetLikePaths) {
    for (const char* path : {"/assets/missing.js", "/missing.css", "/data/import.json"}) {
        SCOPED_TRACE(path);
        auto resp = invoke(handler_, drogon::Get, path);
        ASSERT_NE(resp, nullptr);
        EXPECT_EQ(resp->getStatusCode(), drogon::k404NotFound);
        EXPECT_TRUE(resp->sendfileName().empty());
        EXPECT_EQ(resp->body(), "not found");
        EXPECT_NE(resp->body(), kIndexContent);
        EXPECT_NE(resp->contentTypeString().find("text/plain"), std::string::npos);
    }
}

TEST_F(SpaFallbackTest, Returns404ForNonGetRequests) {
    for (drogon::HttpMethod method : {drogon::Post, drogon::Put, drogon::Delete}) {
        SCOPED_TRACE(static_cast<int>(method));
        auto resp = invoke(handler_, method, "/data/providers");
        ASSERT_NE(resp, nullptr);
        EXPECT_EQ(resp->getStatusCode(), drogon::k404NotFound);
        EXPECT_TRUE(resp->sendfileName().empty());
        EXPECT_EQ(resp->body(), "not found");
        EXPECT_NE(resp->contentTypeString().find("text/plain"), std::string::npos);
    }
}

TEST_F(SpaFallbackTest, Returns404WhenFrontendNotBuilt) {
    auto handler = make_spa_fallback_handler(not_built_);
    auto resp = invoke(handler, drogon::Get, "/data/providers");
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k404NotFound);
    EXPECT_TRUE(resp->sendfileName().empty());
    EXPECT_EQ(resp->body(), "frontend not built");
    EXPECT_NE(resp->contentTypeString().find("text/plain"), std::string::npos);
}

}  // namespace
