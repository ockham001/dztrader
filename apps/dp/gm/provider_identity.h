/**
 * @file provider_identity.h
 * @brief 提供商标识常量（#820）：批次头 `provider` 列与合约表 `gateway` 列的取值来源
 *
 * `gateway` 的跨来源约定见《帧契约：合约信息》§4.1 / §4.2：第三方导入写入
 * `dzdp_<provider>`（v1 = `dzdp_gm`）；批次头 `provider` 列存不带前缀的 id（`gm`）。
 * 提供商标识 / `gateway` 推导的**取值**定义在
 * `libs/marketstore/include/dztrader/marketstore/import_staging_schema.h`（dzweb 的 REST
 * 预览也按批次头 provider 推导同一 gateway，两侧必须同一份实现）；本文件是 CLI 侧别名，
 * `fetch` 的 `--provider` 取值域与 `commit` / `gc` 的批次校验引用本文件。
 */
#ifndef DZTRADER_DP_GM_PROVIDER_IDENTITY_H_
#define DZTRADER_DP_GM_PROVIDER_IDENTITY_H_

#include <string>
#include <string_view>

#include <dztrader/marketstore/import_staging_schema.h>

namespace dztrader::dp::gm {

/// v1 唯一提供商 id（批次头 `provider` 列 / 配置键 / `--provider` 取值域）
inline constexpr std::string_view kProviderIdGm = "gm";

/// 合约表 `gateway` 列取值：`dzdp_<provider>`（契约 instrument §4.1 / §4.2；v1 = `dzdp_gm`）。
///
/// 是一个推导而不是常量表：`commit` 用本进程提供商（`kProviderIdGm`），`gc` 收敛
/// `committing` 批次时按**批次头的 provider 列**推导（批次可能由别的 dzdp_* 工具创建）。
/// 实现委托存储层（`marketstore::import_provider_gateway()`；dzweb 预览共用同一份）。
[[nodiscard]] inline std::string provider_gateway_for(std::string_view provider_id) {
    return marketstore::import_provider_gateway(provider_id);
}

}  // namespace dztrader::dp::gm

#endif  // DZTRADER_DP_GM_PROVIDER_IDENTITY_H_
