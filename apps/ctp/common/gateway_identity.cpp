#include "common/gateway_identity.h"

#include <dztrader/process/reserved_process_names.h>

#include <string>
#include <utility>

namespace dztrader::ctp {
namespace {

/// 后缀允许字符集 `[A-Za-z0-9_-]`（拒绝点号、空白与路径分隔符）。
constexpr bool is_suffix_char(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '-';
}

/// 从平台保留进程名登记表（libs/process）取该网关类型的前缀，避免第二处前缀字面量。
std::string_view gateway_prefix_for(GatewayInterface interface) noexcept {
    const auto kind = interface == GatewayInterface::Md ? process::ProcessKind::GatewayMd
                                                        : process::ProcessKind::GatewayTd;
    for (const auto& entry : process::kReservedProcessNames) {
        if (entry.match == process::ReservedNameMatch::Prefix && entry.kind == kind) {
            return entry.name;
        }
    }
    return {};
}

std::optional<GatewayNameError> reject(GatewayNameErrorKind kind, std::string message) {
    return GatewayNameError{kind, std::move(message)};
}

}  // namespace

std::optional<GatewayNameError> GatewayIdentity::validate_name(std::string_view name,
                                                               GatewayInterface interface) {
    if (name.empty()) {
        return reject(GatewayNameErrorKind::EmptyName,
                      "gateway instance name is empty; executable stem must be "
                      "dzmd_ctp[_suffix] or dztd_ctp[_suffix]");
    }
    const std::string_view prefix = gateway_prefix_for(interface);
    if (prefix.empty() || !name.starts_with(prefix)) {
        return reject(GatewayNameErrorKind::InvalidPrefix,
                      "gateway instance name prefix must be " + std::string(prefix));
    }
    if (name.size() > kGatewayInstanceNameMaxBytes) {
        return reject(GatewayNameErrorKind::TooLong,
                      "gateway instance name is too long (" + std::to_string(name.size()) +
                          " bytes, limit " + std::to_string(kGatewayInstanceNameMaxBytes) + ")");
    }
    const std::string_view tail = name.substr(prefix.size());
    const std::size_t underscore = tail.find('_');
    const std::string_view segment =
        underscore == std::string_view::npos ? tail : tail.substr(0, underscore);
    if (segment != kGatewayInterfaceSegment) {
        return reject(GatewayNameErrorKind::InvalidInterfaceSegment,
                      "gateway instance name first segment after the prefix must be " +
                          std::string(kGatewayInterfaceSegment));
    }
    if (underscore == std::string_view::npos) {
        // 形如 dzmd_ctp / dztd_ctp：合法的无后缀形态。
        return std::nullopt;
    }
    const std::string_view suffix = tail.substr(underscore + 1);
    if (suffix.empty()) {
        return reject(GatewayNameErrorKind::EmptySuffix, "gateway instance name suffix after " +
                                                             std::string(kGatewayInterfaceSegment) +
                                                             "_ must not be empty");
    }
    for (const char c : suffix) {
        if (!is_suffix_char(c)) {
            return reject(GatewayNameErrorKind::InvalidSuffixCharacter,
                          "gateway instance name suffix contains invalid character; only "
                          "[A-Za-z0-9_-] allowed (dots, whitespace and path separators are "
                          "rejected)");
        }
    }
    return std::nullopt;
}

std::optional<GatewayIdentity> GatewayIdentity::derive(std::string_view exe_stem,
                                                       const std::filesystem::path& home,
                                                       GatewayInterface interface,
                                                       GatewayNameError& error) {
    if (auto invalid = validate_name(exe_stem, interface)) {
        error = std::move(*invalid);
        return std::nullopt;
    }
    error = GatewayNameError{};
    GatewayIdentity identity;
    identity.interface_ = interface;
    identity.name_ = std::string(exe_stem);
    identity.config_path_ = home / "configs" / (identity.name_ + ".json");
    identity.flow_dir_ = home / "flow" / identity.name_;
    return identity;
}

}  // namespace dztrader::ctp
