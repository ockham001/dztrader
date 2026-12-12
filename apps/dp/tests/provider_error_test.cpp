/**
 * @file provider_error_test.cpp
 * @brief 提供商错误码分流 / 重试策略 / 退出码表（#819 AC：错误码分流——「超出授权范围」可
 *        重试收窄、「无数据包权限」不重试并降级标记）
 *
 * 纯函数用例，期望值来自契约 rest §2.12.3 的固定失败词表与存储层的退出码取值源
 * （`libs/marketstore/include/dztrader/marketstore/import_cli_exit_codes.h`；
 * `provider_error.h` 的 `kExit*` 是别名。本文件不复制实现逻辑）。
 */
#include "provider_error.h"

#include <string>

#include <gtest/gtest.h>

namespace {

using dztrader::dp::gm::classify_provider_status;
using dztrader::dp::gm::provider_failure_exit_code;
using dztrader::dp::gm::provider_failure_json;
using dztrader::dp::gm::provider_status_is_retryable;
using dztrader::marketstore::import_batch_failure_token;
using dztrader::marketstore::ImportBatchFailure;

TEST(ProviderErrorTest, PermissionDeniedIsNotRetryableAndDegraded) {
    // 2001 = ERR_PERMISSION_DENIED：能力缺失，不重试、降级标记（契约 no_data_permission）
    EXPECT_FALSE(provider_status_is_retryable(2001));
    const auto failure = classify_provider_status(2001, "no permission for this data package");
    EXPECT_EQ(failure.failure_class, ImportBatchFailure::NoDataPermission);
    EXPECT_FALSE(failure.retryable);
    EXPECT_EQ(std::string(import_batch_failure_token(failure.failure_class)), "no_data_permission");
    EXPECT_EQ(provider_failure_exit_code(failure.failure_class), 6);
}

TEST(ProviderErrorTest, ScopeExceededIsParameterProblem) {
    // 2002 = ERR_PAPAM_PERMISSION_DENIED：参数问题，收窄范围后可重试（契约 scope_exceeded）
    const auto failure = classify_provider_status(2002, "out of authorization window");
    EXPECT_EQ(failure.failure_class, ImportBatchFailure::ScopeExceeded);
    EXPECT_TRUE(failure.retryable);
    EXPECT_EQ(std::string(import_batch_failure_token(failure.failure_class)), "scope_exceeded");
    EXPECT_EQ(provider_failure_exit_code(failure.failure_class), 7);
    // 不在「进程内自动重试」列表：同一请求重发不会变好
    EXPECT_FALSE(provider_status_is_retryable(2002));
}

TEST(ProviderErrorTest, TransientStatusesAreRetryable) {
    for (const int status : {1022, 1023, 1026, 3001}) {
        EXPECT_TRUE(provider_status_is_retryable(status)) << status;
    }
    EXPECT_EQ(classify_provider_status(1026, "update token").failure_class,
              ImportBatchFailure::RateLimited);
    EXPECT_TRUE(classify_provider_status(1026, "update token").retryable);
    EXPECT_EQ(classify_provider_status(3001, "too fast").failure_class,
              ImportBatchFailure::RateLimited);
    // 1022（超时）归 provider_error 但可重试
    const auto timeout = classify_provider_status(1022, "timeout");
    EXPECT_EQ(timeout.failure_class, ImportBatchFailure::ProviderError);
    EXPECT_TRUE(timeout.retryable);
    EXPECT_EQ(provider_failure_exit_code(timeout.failure_class), 9);
}

TEST(ProviderErrorTest, CredentialAndEnvironmentErrors) {
    EXPECT_EQ(classify_provider_status(1000, "bad token").failure_class,
              ImportBatchFailure::InvalidCredentials);
    EXPECT_EQ(provider_failure_exit_code(ImportBatchFailure::InvalidCredentials), 5);
    EXPECT_FALSE(provider_status_is_retryable(1000));

    for (const int status : {1001, 1002, 1010}) {
        EXPECT_EQ(classify_provider_status(status, "connect").failure_class,
                  ImportBatchFailure::ProviderUnreachable)
            << status;
        EXPECT_FALSE(provider_status_is_retryable(status)) << status;
    }
    EXPECT_EQ(provider_failure_exit_code(ImportBatchFailure::ProviderUnreachable), 9);
}

TEST(ProviderErrorTest, UnknownStatusFallsBackToProviderError) {
    const auto failure = classify_provider_status(4001, "unexpected");
    EXPECT_EQ(failure.failure_class, ImportBatchFailure::ProviderError);
    EXPECT_FALSE(failure.retryable);
    EXPECT_EQ(failure.status, 4001);
    EXPECT_EQ(provider_failure_exit_code(failure.failure_class), 9);
}

TEST(ProviderErrorTest, FailureJsonCarriesContractCode) {
    const nlohmann::json json = provider_failure_json(classify_provider_status(2001, "denied"));
    EXPECT_EQ(json["code"], "no_data_permission");
    EXPECT_EQ(json["retryable"], false);
    EXPECT_EQ(json["provider_status"], 2001);
    EXPECT_EQ(json["message"], "denied");
}

TEST(ProviderErrorTest, FailureClassesMapToDocumentedExitCodes) {
    EXPECT_EQ(provider_failure_exit_code(ImportBatchFailure::InternalError), 11);
    // commit 侧的两种语义必须分开（契约 rest §2.12.4：「结果未确认」不得说成成功）
    EXPECT_EQ(provider_failure_exit_code(ImportBatchFailure::CommitRolledBack), 17);
    EXPECT_EQ(provider_failure_exit_code(ImportBatchFailure::CommitUnconfirmed), 18);
}

}  // namespace
