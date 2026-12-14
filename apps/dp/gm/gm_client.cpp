/**
 * @file gm_client.cpp
 * @brief 掘金 C++ SDK 薄封装实现（#819）：两趟取数 + 错误分流 / 重试
 *
 * 提供商错误文本可能回显凭据（例如 token 被拒绝时的报文）：本文件在写 stderr /
 * `failure_json` 之前一律先过 {@link redact_token}，不把访问令牌漏进日志与批次头。
 */
#include "gm_client.h"

#include <cstdio>
#include <cstring>
#include <functional>
#include <thread>
#include <utility>

#include "gmapi.h"

namespace dztrader::dp::gm {
namespace {

/// 有界拷贝 SDK 的 `char[N]` 字段（厂商结构体不保证短于 N 的串有 NUL；越界读是 UB）
template <std::size_t N>
std::string copy_cstr(const char (&text)[N]) {
    return std::string(text, ::strnlen(text, N));
}

/// 一次提供商调用的原始结果（status==0 即成功；本地失败用 -1）
struct CallResult {
    int status = 0;
    std::string message;
};

CallResult from_status(int status, const char* message) {
    CallResult result;
    result.status = status;
    if (status != 0) {
        result.message = message != nullptr ? message : "provider returned no error message";
    }
    return result;
}

/// 自由文本脱敏：把访问令牌替换为 `<TOKEN>`。
///
/// 上游错误文案可能回显凭据；进 stderr / `failure_json` 前必须先过这里（调用方
/// `fail_batch` 还会再兜一道，但日志站点不能依赖那道兜底）。
std::string redact_token(std::string_view text, std::string_view token) {
    if (token.empty()) {
        return std::string(text);
    }
    std::string redacted(text);
    constexpr std::string_view kPlaceholder = "<TOKEN>";
    std::size_t pos = 0;
    while ((pos = redacted.find(token, pos)) != std::string::npos) {
        redacted.replace(pos, token.size(), kPlaceholder);
        pos += kPlaceholder.size();
    }
    return redacted;
}

/// 重试包装：只对偶发 / 流控类状态退避重试；其它状态立即归入失败分类。
[[nodiscard]] bool run_with_retry(const char* operation,
                                  const std::function<CallResult()>& call,
                                  std::string_view token,
                                  ProviderFailure& failure) {
    for (int attempt = 0; attempt < kProviderMaxAttempts; ++attempt) {
        if (attempt > 0) {
            const int delay_ms = kProviderRetryDelayMs[static_cast<std::size_t>(attempt - 1)];
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        }
        const CallResult result = call();
        if (result.status == 0) {
            return true;
        }
        const bool retryable = provider_status_is_retryable(result.status);
        if (!retryable || attempt + 1 >= kProviderMaxAttempts) {
            failure = classify_provider_status(result.status, redact_token(result.message, token));
            std::fprintf(stderr,
                         "error: provider call failed | operation=\"%s\" status=%d attempt=%d "
                         "retryable=%d detail=\"%s\"\n",
                         operation, result.status, attempt + 1, retryable ? 1 : 0,
                         failure.message.c_str());
            return false;
        }
        std::fprintf(stderr,
                     "warn: provider call retry | operation=\"%s\" status=%d attempt=%d "
                     "delay_ms=%d\n",
                     operation, result.status, attempt + 1,
                     kProviderRetryDelayMs[static_cast<std::size_t>(attempt)]);
    }
    failure = classify_provider_status(0, "provider retries exhausted");
    return false;
}

ProviderRow row_from_info(const SymbolInfo& info) {
    ProviderRow row;
    row.symbol = copy_cstr(info.symbol);
    row.sec_id = copy_cstr(info.sec_id);
    row.exchange = copy_cstr(info.exchange);
    row.sec_name = copy_cstr(info.sec_name);
    row.listed_date = copy_cstr(info.listed_date);
    row.delisted_date = copy_cstr(info.delisted_date);
    row.option_type = copy_cstr(info.option_type);
    row.call_or_put = copy_cstr(info.call_or_put);
    row.underlying_symbol = copy_cstr(info.underlying_symbol);
    row.price_tick = info.price_tick;
    // 行级证券类型码（#855）：逐行品类判定与虚拟合约过滤的输入，SDK 适配层只透传、不重判定
    row.sec_type1 = info.sec_type1;
    row.sec_type2 = info.sec_type2;
    row.sec_type = info.sec_type;
    row.board = info.board;
    return row;
}

ProviderRow row_from_content(const SymbolContent& content) {
    // 日频结构体按值内嵌 `info`（C++ 探针实测已填充）：静态字段从这里补齐，
    // 两趟按 `symbol` 合并时即使静态表缺该行也能构造完整记录。
    ProviderRow row = row_from_info(content.info);
    row.has_daily = true;
    row.multiplier = static_cast<double>(content.multiplier);
    row.margin_ratio = content.margin_ratio;
    row.exercise_price = content.exercise_price;
    row.trade_date = copy_cstr(content.trade_date);
    return row;
}

}  // namespace

GmClient::GmClient(std::string endpoint, std::string token)
    : endpoint_(std::move(endpoint)),
      token_(std::move(token)) {}

std::string GmClient::sdk_version() const {
    const char* version = get_version();
    std::string text = version != nullptr ? version : "";
    std::fprintf(stderr, "info: provider sdk loaded | version=\"%s\"\n", text.c_str());
    return text;
}

void GmClient::connect() const {
    set_serv_addr(endpoint_.c_str());
    set_token(token_.c_str());
    // 地址本身不是凭据，可以出现在诊断日志里；token 绝不打印
    std::fprintf(stderr, "info: provider configured | endpoint=\"%s\"\n", endpoint_.c_str());
}

bool GmClient::fetch_static(std::int64_t sec_type1,
                            const std::string& exchanges_csv,
                            std::vector<ProviderRow>& rows,
                            ProviderFailure& failure) {
    const std::function<CallResult()> call = [&]() -> CallResult {
        DataArray<SymbolInfo>* infos =
            get_symbol_infos(sec_type1, 0, exchanges_csv.c_str(), nullptr);
        if (infos == nullptr) {
            return CallResult{-1, "provider returned null static result"};
        }
        const CallResult result = from_status(infos->status(), infos->errer_msg());
        if (result.status == 0) {
            const int count = infos->count();
            rows.reserve(static_cast<std::size_t>(count > 0 ? count : 0));
            for (int i = 0; i < count; ++i) {
                rows.push_back(row_from_info(infos->at(i)));
            }
        }
        infos->release();
        return result;
    };
    return run_with_retry("static", call, token_, failure);
}

bool GmClient::fetch_daily(std::int64_t sec_type1,
                           const std::string& exchanges_csv,
                           const FetchScope& scope,
                           std::vector<ProviderRow>& rows,
                           ProviderFailure& failure) {
    // 两个范围显式分开：`Latest` 传 NULL（最新截面，含已退市）；`TradingDay` 传该交易日。
    // 停牌 / ST 过滤默认开启，**必须显式传 false/false**，否则当天停牌合约被静默漏掉
    // （#819 AC；docs/components/dzdp_gm.md §5）。
    const char* trade_date =
        scope.kind == FetchScopeKind::TradingDay ? scope.trading_day.c_str() : nullptr;
    const std::function<CallResult()> call = [&]() -> CallResult {
        DataArray<SymbolContent>* contents =
            get_symbols_by_date(sec_type1, 0, exchanges_csv.c_str(), nullptr,
                                /*skip_suspended=*/false,
                                /*skip_st=*/false, trade_date);
        if (contents == nullptr) {
            return CallResult{-1, "provider returned null daily result"};
        }
        const CallResult result = from_status(contents->status(), contents->errer_msg());
        if (result.status == 0) {
            const int count = contents->count();
            rows.reserve(static_cast<std::size_t>(count > 0 ? count : 0));
            for (int i = 0; i < count; ++i) {
                rows.push_back(row_from_content(contents->at(i)));
            }
        }
        contents->release();
        return result;
    };
    return run_with_retry(
        scope.kind == FetchScopeKind::TradingDay ? "daily_trading_day" : "daily_latest", call,
        token_, failure);
}

}  // namespace dztrader::dp::gm
