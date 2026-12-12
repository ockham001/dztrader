/**
 * @file gm_client.h
 * @brief 掘金 C++ SDK 的薄封装：连接 + 两趟取数 + 错误分流 / 重试（#819）
 *
 * ## 调用形态（docs/components/dzdp_gm.md §4，全部由 #817 真机探针与 C++ 探针实测）
 *
 * - 无需 `Strategy::run()`：`set_serv_addr()` + `set_token()` 后直接调自由函数；
 * - 静态字段：`get_symbol_infos(sec_type1, 0, exchanges, NULL)` → `SymbolInfo`（含已退市）；
 * - 日频字段：`get_symbols_by_date(sec_type1, 0, exchanges, NULL, false, false, trade_date)`
 *   → `SymbolContent`（`multiplier` / `margin_ratio` / `exercise_price` + 按值内嵌 `info`）；
 * - 停牌 / ST 过滤默认开启，**必须显式传 false/false**，否则当日停牌合约被静默漏掉；
 * - 错误用 `status()` / `errer_msg()` 读；集合用 `release()` 释放（**不能 delete**）。
 *
 * ## 重试纪律（#819 AC）
 *
 * 只对偶发 / 流控类状态（1022 / 1023 / 1026 / 3001）做进程内退避重试（1 s / 2 s，最多 3 次）。
 * `2001`（无数据包权限）**不重试**；`2002`（超出业务授权）是参数问题，也不进程内重试——
 * 两者由 {@link classify_provider_status} 分流成 `no_data_permission` / `scope_exceeded`，
 * 交用户收窄范围后重发。
 */
#ifndef DZTRADER_DP_GM_GM_CLIENT_H_
#define DZTRADER_DP_GM_GM_CLIENT_H_

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "fetch_options.h"
#include "provider_error.h"
#include "provider_mapping.h"

namespace dztrader::dp::gm {

/// 掘金提供商连接（薄封装；构造只保存参数，不建立网络连接）。
class GmClient {
public:
    /// @param endpoint 终端地址 `host:port`（`set_serv_addr` 的入参；SDK 由 host 推导数据端口）
    /// @param token 终端访问令牌（只经内存传递，绝不打印）
    GmClient(std::string endpoint, std::string token);

    GmClient(const GmClient&) = delete;
    GmClient& operator=(const GmClient&) = delete;

    /// SDK 版本（`get_version()` 是**纯本地**函数：返回 3.9.10 不代表终端连通，
    /// 端口不通时数据调用在 C 层无限等待，见 dzdp_gm.md §2.1）
    [[nodiscard]] std::string sdk_version() const;

    /// 认证：`set_serv_addr` + `set_token`（不返回错误；真实连通性由第一次数据调用暴露）
    void connect() const;

    /// **第一趟**：静态字段（`SymbolInfo`），全部历史含已退市。
    ///
    /// @param rows 成功后填满（与 `symbol` 一一对应；不做去重 / 过滤）
    /// @return true = 成功；false = `failure` 有值（已按错误码分流，重试已用尽）
    [[nodiscard]] bool fetch_static(std::int64_t sec_type1,
                                    const std::string& exchanges_csv,
                                    std::vector<ProviderRow>& rows,
                                    ProviderFailure& failure);

    /// **第二趟**：日频字段（`SymbolContent`），含合约乘数 / 保证金率 / 行权价。
    ///
    /// @param scope `Latest` → 省略 `trade_date`（最新截面，含已退市）；
    ///              `TradingDay` → 传该交易日（该日存活集合）。**两个范围不共用默认参数**。
    [[nodiscard]] bool fetch_daily(std::int64_t sec_type1,
                                   const std::string& exchanges_csv,
                                   const FetchScope& scope,
                                   std::vector<ProviderRow>& rows,
                                   ProviderFailure& failure);

private:
    std::string endpoint_;
    std::string token_;
};

}  // namespace dztrader::dp::gm

#endif  // DZTRADER_DP_GM_GM_CLIENT_H_
