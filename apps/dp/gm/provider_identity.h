/**
 * @file provider_identity.h
 * @brief 提供商标识常量（#820）：批次头 `provider` 列与合约表 `gateway` 列的取值来源
 *
 * `gateway` 的跨来源约定见《帧契约：合约信息》§4.1 / §4.2：第三方导入写入
 * `dzdp_<provider>`（v1 = `dzdp_gm`）；批次头 `provider` 列存不带前缀的 id（`gm`）。
 * 这两个字面量只在这里写一次：`fetch` 的 `--provider` 取值域（`fetch_options.h` 的
 * `kDefaultProvider`）与 `commit` / `gc` 的批次校验都引用本文件。
 */
#ifndef DZTRADER_DP_GM_PROVIDER_IDENTITY_H_
#define DZTRADER_DP_GM_PROVIDER_IDENTITY_H_

#include <string>
#include <string_view>

namespace dztrader::dp::gm {

/// v1 唯一提供商 id（批次头 `provider` 列 / 配置键 / `--provider` 取值域）
inline constexpr std::string_view kProviderIdGm = "gm";

/// 合约表 `gateway` 列取值：`dzdp_<provider>`（契约 instrument §4.1 / §4.2；v1 = `dzdp_gm`）。
///
/// 是一个推导而不是常量表：`commit` 用本进程提供商（`kProviderIdGm`），`gc` 收敛
/// `committing` 批次时按**批次头的 provider 列**推导（批次可能由别的 dzdp_* 工具创建）。
[[nodiscard]] inline std::string provider_gateway_for(std::string_view provider_id) {
    return std::string("dzdp_").append(provider_id);
}

}  // namespace dztrader::dp::gm

#endif  // DZTRADER_DP_GM_PROVIDER_IDENTITY_H_
