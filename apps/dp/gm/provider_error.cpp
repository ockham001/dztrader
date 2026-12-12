/**
 * @file provider_error.cpp
 * @brief 提供商错误码分流与退出码映射（#819）
 */
#include "provider_error.h"

namespace dztrader::dp::gm {

using marketstore::ImportBatchFailure;

bool provider_status_is_retryable(int status) noexcept {
    switch (status) {
        case 1022:  // ERR_TIMEOUT：执行超时
        case 1023:  // ERR_TOO_MANY_REQUESTS：执行过于频繁
        case 1026:  // ERR_UPDATE_ENTOKEN：更新令牌错误（偶发，#817 实测重试均成功）
        case 3001:  // ERR_SPEED_TOO_FAST：流控
            return true;
        default:
            return false;
    }
}

ProviderFailure classify_provider_status(int status, std::string_view message) {
    ProviderFailure failure;
    failure.status = status;
    failure.message = std::string(message);
    switch (status) {
        case 1000:  // ERR_INVALID_TOKEN
            failure.failure_class = ImportBatchFailure::InvalidCredentials;
            break;
        case 1001:  // ERR_CONNECT_TERM_SERV
        case 1002:  // ERR_CONNECT_HISTORY_SERV
        case 1010:  // ERR_QUERY_SERVER_ADDR_ERROR
            failure.failure_class = ImportBatchFailure::ProviderUnreachable;
            break;
        case 2001:  // ERR_PERMISSION_DENIED：用户无此数据接口权限 —— 不重试、直接降级
            failure.failure_class = ImportBatchFailure::NoDataPermission;
            break;
        case 2002:  // ERR_PAPAM_PERMISSION_DENIED：超出业务授权 —— 参数问题，收窄范围后重试
            failure.failure_class = ImportBatchFailure::ScopeExceeded;
            failure.retryable = true;
            break;
        case 1022:  // ERR_TIMEOUT（偶发）
            failure.failure_class = ImportBatchFailure::ProviderError;
            failure.retryable = true;
            break;
        case 1023:  // ERR_TOO_MANY_REQUESTS
        case 1026:  // ERR_UPDATE_ENTOKEN
        case 3001:  // ERR_SPEED_TOO_FAST
            failure.failure_class = ImportBatchFailure::RateLimited;
            failure.retryable = true;
            break;
        default:
            failure.failure_class = ImportBatchFailure::ProviderError;
            break;
    }
    return failure;
}

nlohmann::json provider_failure_json(const ProviderFailure& failure) {
    nlohmann::json json = nlohmann::json::object();
    json["code"] = marketstore::import_batch_failure_token(failure.failure_class);
    json["message"] = failure.message;
    json["retryable"] = failure.retryable;
    if (failure.status != 0) {
        json["provider_status"] = failure.status;
    }
    return json;
}

int provider_failure_exit_code(marketstore::ImportBatchFailure failure_class) noexcept {
    using marketstore::ImportBatchFailure;
    switch (failure_class) {
        case ImportBatchFailure::InvalidCredentials:
            return kExitInvalidCredentials;
        case ImportBatchFailure::ProviderUnreachable:
        case ImportBatchFailure::ProviderError:
            return kExitProviderError;
        case ImportBatchFailure::NoDataPermission:
            return kExitNoDataPermission;
        case ImportBatchFailure::ScopeExceeded:
            return kExitScopeExceeded;
        case ImportBatchFailure::RateLimited:
            return kExitProviderTransient;
        case ImportBatchFailure::InternalError:
            return kExitStaging;
        // commit 侧的两种语义必须分开（契约 rest §2.12.4：「结果未确认」不得说成成功）
        case ImportBatchFailure::CommitRolledBack:
            return kExitCommitRolledBack;
        case ImportBatchFailure::CommitUnconfirmed:
            return kExitCommitUnconfirmed;
    }
    return kExitInternal;
}

}  // namespace dztrader::dp::gm
