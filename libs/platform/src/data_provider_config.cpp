/**
 * @file data_provider_config.cpp
 * @brief 数据提供商凭据配置的实现（#819 `dzdp_gm` / #822 WebUI 共用的唯一读写实现）
 *
 * 实现纪律（与头文件一致，改这里前先读头文件）：
 *   - token 明文只进配置文件，不进任何日志 / 异常消息；错误消息只带路径与原因。
 *   - JSON 解析失败时不带 nlohmann 原始的「last read」片段出异常——那片段取自文件内容，
 *     损坏的 token 行会把明文前缀漏给调用方（回调可能记日志）。
 *   - 非法即失败：解析 / 类型错误抛 std::runtime_error，不静默回落默认值。
 */
#include <dztrader/io/atomic_file.h>
#include <dztrader/platform/data_provider_config.h>

#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace dztrader::platform {

// JSON 编解码刻意只在本 TU 定义（NON_INTRUSIVE）：模块外看不到 to_json / from_json，
// 就不存在「顺手 json(config) 把明文 token 带进日志 / REST 响应」这条路——对外投影只能
// 走 data_provider_config_safe_json。WITH_DEFAULT 对齐契约：缺失字段回落结构体默认值，
// 字段类型非法仍抛 type_error（由 load 捕获并转成带路径的 std::runtime_error）。
//
// 为什么不是 INTRUSIVE：INTRUSIVE 宏展开的是类内的 friend 定义，只能写在类体里，写不进
// .cpp；本模块要「头文件不暴露序列化」就只剩 NON_INTRUSIVE 这一种写法。
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
    DataProviderConfig, provider, enabled, endpoint, token)

namespace {

/// 脱敏占位符：用于自由文本里出现的明文 token 子串（错误消息兜底）
constexpr std::string_view kRedactedTokenPlaceholder = "<TOKEN>";

/// endpoint 形态：恰好一个 ':'、host 段非空且不含空白、port 段为 1–65535 的十进制数。
///
/// 不解析 IPv6 字面量（`[::1]:7001`）——v1 的掘金终端地址是 `host:port` 形态，多冒号
/// 一律判非法，宁可让用户改配置也不猜语义。
[[nodiscard]] bool is_endpoint_valid(std::string_view endpoint) noexcept {
    const std::size_t separator = endpoint.find(':');
    if (separator == std::string_view::npos) {
        return false;
    }
    if (endpoint.find(':', separator + 1) != std::string_view::npos) {
        return false;  // 多个 ':'（含 IPv6 字面量）不在 v1 支持范围内
    }
    const std::string_view host = endpoint.substr(0, separator);
    const std::string_view port_text = endpoint.substr(separator + 1);
    if (host.empty() || port_text.empty()) {
        return false;
    }
    for (const char character : host) {
        if (std::isspace(static_cast<unsigned char>(character)) != 0) {
            return false;
        }
    }
    // 逐位累加并即时判上界：拒绝符号 / 空白 / 非数字，也避免超长数字串溢出
    int port = 0;
    for (const char character : port_text) {
        if (character < '0' || character > '9') {
            return false;
        }
        port = port * 10 + (character - '0');
        if (port > 65535) {
            return false;
        }
    }
    return port >= 1;
}

/// provider 是否在 v1 已知集合内（只有掘金量化）。参数取 string_view：调用点由
/// `std::string` 隐式转成视图（函数参数的复制初始化保证该转换），本函数 noexcept 内不
/// 构造 / 比较临时 std::string。
[[nodiscard]] bool is_known_provider(std::string_view provider) noexcept {
    return provider == kDataProviderIdGm;
}

/// 配置文件字段校验（`data_provider_config_save_problem` 与
/// `data_provider_config_problem` 共用的唯一实现）。
///
/// 只判「字段本身是否合法」，**不判** enabled——停用是合法配置；取数可用性（含 enabled）
/// 由 `data_provider_config_problem` 在本函数之后追加。顺序即契约：先能力（提供商标识），
/// 再凭据完整性（令牌 → 终端地址）。
[[nodiscard]] const char* configuration_field_problem(const DataProviderConfig& config) noexcept {
    if (!is_known_provider(config.provider)) {
        return "provider_unknown";
    }
    if (config.token.empty()) {
        return "token_empty";
    }
    if (!is_endpoint_valid(config.endpoint)) {
        return "endpoint_invalid";
    }
    return nullptr;
}

/// 读文件 → 解析 → 校验根是 object。
///
/// 异常文本里**只**出现路径与稳定原因码，不出现文件内容片段：
/// nlohmann 的解析错误原文带 `last read: '...'`（取自输入），损坏的 token 行会把明文
/// 前缀漏进异常，而调用方通常会把它记进日志。故这里用 allow_exceptions=false 只判
/// discarded，原因另给短码。
[[nodiscard]] nlohmann::json read_config_document(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        throw std::runtime_error(
            std::format("data provider config unreadable | path=\"{}\"", path.string()));
    }
    const std::string text{std::istreambuf_iterator<char>(stream),
                           std::istreambuf_iterator<char>()};
    if (stream.bad()) {
        throw std::runtime_error(std::format(
            "data provider config unreadable | path=\"{}\" reason=read_error", path.string()));
    }
    const nlohmann::json document = nlohmann::json::parse(text, nullptr, false);
    if (document.is_discarded()) {
        throw std::runtime_error(std::format(
            "data provider config invalid | path=\"{}\" reason=json_parse_failed", path.string()));
    }
    if (!document.is_object()) {
        throw std::runtime_error(std::format(
            "data provider config invalid | path=\"{}\" reason=root_not_object", path.string()));
    }
    return document;
}

}  // namespace

DataProviderConfig default_data_provider_config() {
    // 默认值即结构体成员默认值（provider=gm / enabled=true / endpoint 与 token 空串），
    // 这里只做集中出口，避免调用方各自 DataProviderConfig{} 后未来默认值漂移
    return DataProviderConfig{};
}

std::filesystem::path data_provider_config_path(const std::filesystem::path& configs_dir) {
    return configs_dir / std::string(kDataProviderConfigFileName);
}

DataProviderConfig load_or_create_data_provider_config(const std::filesystem::path& path) {
    if (!std::filesystem::exists(path)) {
        // 缺失自愈（AGENTS §一.6）：先落盘默认值再返回，运维 / WebUI 随后有文件可改。
        // 落盘失败照常抛（路径错 / 无权限必须让调用方看到，不能假装有配置）。
        const DataProviderConfig config = default_data_provider_config();
        save_data_provider_config(path, config);
        return config;
    }
    const nlohmann::json document = read_config_document(path);
    try {
        return document.get<DataProviderConfig>();
    } catch (const nlohmann::json::exception& decode_error) {
        // 字段类型非法即失败（见头文件「为什么非法即失败」）。nlohmann 的类型错误文本只
        // 含期望类型与实际类型、不含字段值，因此 detail 可以安全带出
        throw std::runtime_error(
            std::format("data provider config invalid | path=\"{}\" detail=\"{}\"", path.string(),
                        decode_error.what()));
    }
}

void save_data_provider_config(const std::filesystem::path& path,
                               const DataProviderConfig& config) {
    // 父目录由调用方传入的路径决定，可能尚不存在（首次运行 / 新实例目录）
    const std::filesystem::path parent_dir = path.parent_path();
    if (!parent_dir.empty()) {
        std::error_code create_error;
        std::filesystem::create_directories(parent_dir, create_error);
        if (create_error) {
            throw std::runtime_error(
                std::format("data provider config save failed | path=\"{}\" detail=\"{}\"",
                            path.string(), create_error.message()));
        }
    }
    try {
        // 落盘走共享原语（ADR 0077）：同目录 tmp + 三步流状态检查 + rename 原子替换。
        // 消息只来自原语（路径 / 流状态），不含配置内容
        dztrader::io::save_json_atomic(path, nlohmann::json(config));
    } catch (const std::exception& write_error) {
        throw std::runtime_error(
            std::format("data provider config save failed | path=\"{}\" detail=\"{}\"",
                        path.string(), write_error.what()));
    }
}

const char* data_provider_config_problem(const DataProviderConfig& config) noexcept {
    // 顺序即契约（见头文件）：先能力问题（提供商标识 / 启用），再凭据完整性。
    // provider / 启用的判定在这里，字段校验复用 configuration_field_problem（单一实现）。
    if (!is_known_provider(config.provider)) {
        return "provider_unknown";
    }
    if (!config.enabled) {
        return "provider_disabled";
    }
    return configuration_field_problem(config);
}

const char* data_provider_config_save_problem(const DataProviderConfig& config) noexcept {
    // 保存校验不判 enabled：停用是合法配置（取数端拒绝即可，不是写不进的脏数据）
    return configuration_field_problem(config);
}

nlohmann::json data_provider_config_safe_json(const DataProviderConfig& config) {
    // 契约 rest §2.12.1：config 投影只有 token + endpoint 两个键（provider 是外层数组
    // 元素的键、enabled 不在 REST 投影内）。token 恒为脱敏占位符，明文不得离开本模块。
    return nlohmann::json{{"token", std::string(kDataProviderTokenMask)},
                          {"endpoint", config.endpoint}};
}

std::string redact_data_provider_token(std::string_view text, const DataProviderConfig& config) {
    if (config.token.empty()) {
        return std::string(text);  // 空 needle 会把全文替换成占位符，必须原样返回
    }
    const std::string_view needle(config.token);
    std::string redacted;
    redacted.reserve(text.size());
    std::size_t search_from = 0;
    while (true) {
        const std::size_t hit = text.find(needle, search_from);
        if (hit == std::string_view::npos) {
            break;
        }
        redacted.append(text.substr(search_from, hit - search_from));
        redacted.append(kRedactedTokenPlaceholder);
        search_from = hit + needle.size();
    }
    redacted.append(text.substr(search_from));
    return redacted;
}

}  // namespace dztrader::platform
