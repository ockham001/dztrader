#ifndef DZTRADER_CTP_GATEWAY_IDENTITY_H_
#define DZTRADER_CTP_GATEWAY_IDENTITY_H_

/**
 * @file gateway_identity.h
 * @brief CTP 网关实例身份与命名校验（《帧契约：general》§5；issue #1280）
 *
 * 实例身份的唯一来源是可执行文件名（去掉启动扩展名，`this_process::exe_stem()`）：
 * 实例名、配置路径、flow 目录、日志名、reader 名、信号量名与 md 通道名全部由此派生，
 * 不提供 `--name` 覆盖。启动时按契约规则校验，非法名字 fail-fast，不静默截断。
 */

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace dztrader::ctp {

/// 网关实例名有效字节上限：`dztrader::InstanceId` 容量 64 字节（含结尾 NUL）→ 63 字节。
inline constexpr std::size_t kGatewayInstanceNameMaxBytes = 63;

/// 前缀之后第一段接口标识（当前 CTP 接口类型；《帧契约：md-config》《帧契约：td-config》
/// 「接口类型识别」的 interface_type 派生）。
inline constexpr std::string_view kGatewayInterfaceSegment = "ctp";

/// 网关接口类型：决定实例名必须使用的前缀（行情 `dzmd_` / 交易 `dztd_`）。
enum class GatewayInterface : std::uint8_t {
    Md,  ///< 行情网关（前缀 dzmd_）
    Td,  ///< 交易网关（前缀 dztd_）
};

/// 网关实例名非法原因分类（启动失败日志据此指明修正方向）。
enum class GatewayNameErrorKind : std::uint8_t {
    EmptyName,                ///< 实例名为空
    InvalidPrefix,            ///< 前缀不是该网关类型要求的前缀（dzmd_ / dztd_）
    InvalidInterfaceSegment,  ///< 前缀后第一段不是 ctp（如 dztd_v769_ctp）
    EmptySuffix,              ///< `ctp_` 之后的后缀为空（如 dzmd_ctp_）
    TooLong,                  ///< 总长超过 63 字节
    InvalidSuffixCharacter,   ///< 后缀含 [A-Za-z0-9_-] 以外字符（点号/空白/路径分隔符等）
};

/// 命名校验失败结果：分类 + 可读原因（原因全英文、小写开头、无句号）。
struct GatewayNameError {
    GatewayNameErrorKind kind = GatewayNameErrorKind::EmptyName;  ///< 失败分类
    std::string message;                                          ///< 面向运维的失败原因
};

/// CTP 网关实例身份值对象：所有名称与路径都从实例名派生，单一来源。
class GatewayIdentity {
public:
    /// 校验实例名（纯函数）：合法返回 nullopt；非法返回失败分类与原因。
    /// 校验顺序：空名 → 该网关类型前缀 → 总长 ≤63 字节 → `ctp` 第一段 →
    /// （若有 `_`）非空后缀 → 后缀字符集 `[A-Za-z0-9_-]`。
    static std::optional<GatewayNameError> validate_name(std::string_view name,
                                                         GatewayInterface interface);

    /// 由可执行文件名 stem 派生实例身份及配置/flow 路径（不访问文件系统）。
    /// 合法时返回身份并把 error 置空；非法时返回 nullopt 并在 error 中给出原因，
    /// 不静默截断或回退。
    static std::optional<GatewayIdentity> derive(std::string_view exe_stem,
                                                 const std::filesystem::path& home,
                                                 GatewayInterface interface,
                                                 GatewayNameError& error);

    /// 网关接口类型（由启动路径传入，决定前缀校验）。
    GatewayInterface interface() const noexcept { return interface_; }

    /// 实例名（= 日志名 / reader 名 / 信号量名 / md 通道名）。
    const std::string& name() const noexcept { return name_; }

    /// 配置文件路径：`$DZTRADER_HOME/configs/<name>.json`。
    const std::filesystem::path& config_path() const noexcept { return config_path_; }

    /// CTP flow 目录：`$DZTRADER_HOME/flow/<name>`。
    const std::filesystem::path& flow_dir() const noexcept { return flow_dir_; }

    /// 日志 logger 名 / 日志文件名（= 实例名）。
    const std::string& logger_name() const noexcept { return name_; }

    /// event 通道 reader 名（= 实例名，与 master `make_subscriber_name` 一致）。
    const std::string& reader_name() const noexcept { return name_; }

    /// 主循环共用命名信号量名（= 实例名）。
    const std::string& semaphore_name() const noexcept { return name_; }

    /// md 行情通道名（= 实例名；master 按 `entry.name` 动态创建同名通道）。
    const std::string& md_channel_name() const noexcept { return name_; }

private:
    GatewayIdentity() = default;

    GatewayInterface interface_ = GatewayInterface::Md;
    std::string name_;
    std::filesystem::path config_path_;
    std::filesystem::path flow_dir_;
};

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_GATEWAY_IDENTITY_H_
