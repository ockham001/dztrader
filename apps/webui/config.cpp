#include "config.h"

#include <dztrader/io/atomic_file.h>

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <random>
#include <string_view>

namespace dztrader::webui {

WebuiConfig load_webui_config(const std::filesystem::path& json_path) {
    if (!std::filesystem::exists(json_path)) {
        throw std::runtime_error("webui config not found: " + json_path.string());
    }
    std::ifstream ifs(json_path);
    if (!ifs) {
        throw std::runtime_error("cannot open webui config: " + json_path.string());
    }
    nlohmann::json data;
    try {
        ifs >> data;
    } catch (const std::exception& e) {
        throw std::runtime_error("webui config parse failed: " + json_path.string() + " error=\"" +
                                 e.what() + "\"");
    }
    if (!data.is_object()) {
        throw std::runtime_error("webui config root must be JSON object: " + json_path.string());
    }

    WebuiConfig cfg;

    if (data.contains("server") && data["server"].is_object()) {
        const auto& server = data["server"];
        cfg.server_listen = server.value("listen", std::string{"0.0.0.0"});
        cfg.server_port = static_cast<uint16_t>(server.value("port", 8080));
    }

    if (data.contains("log") && data["log"].is_object()) {
        cfg.log_level = data["log"].value("level", std::string{"info"});
    } else {
        cfg.log_level = "info";
    }

    if (data.contains("auth") && data["auth"].is_object()) {
        const auto& auth = data["auth"];
        cfg.jwt_secret = auth.value("jwt_secret", std::string{});
        cfg.token_ttl_sec = auth.value("token_ttl_sec", 3600u);
        cfg.refresh_ttl_sec = auth.value("refresh_ttl_sec", 604800u);
    }

    if (data.contains("admin") && data["admin"].is_object()) {
        const auto& admin = data["admin"];
        cfg.admin_username = admin.value("username", std::string{"admin"});
        // password 可选：缺失时使用默认密码（弱密码，main.cpp 会打 WARN 提醒修改）
        cfg.admin_password = admin.value("password", std::string{kDefaultAdminPassword});
        cfg.admin_password_is_default = (cfg.admin_password == kDefaultAdminPassword);
    }

    if (data.contains("notify") && data["notify"].is_object()) {
        cfg.notify_cache_size = data["notify"].value("cache_size", 100u);
        // `dedup_window_sec` 已删除（#539 M1 / ADR 0064）：它从未参与折叠判定，读进来也
        // 不影响行为。旧配置文件里残留该键会被 nlohmann 静默忽略，不需要迁移。
        cfg.notify_dedup_cooldown_sec = data["notify"].value("dedup_cooldown_sec", 600);
    }

    // 策略文件工作区 / 传输配置（契约 rest §2.14 / #1315 / #1316）：缺省默认；逐字段校验
    // 整数范围（max_concurrent_transfers 1..64、transfer_timeout_sec 1..3600、
    // max_versions_per_file 0..100、version_retention_days 1..3650、audit_retention_days
    // 1..3650），非法字段回退默认并打 ERROR 日志，不抛异常、不拒绝启动；非对象段整体回退默认。
    if (data.contains("strategy_files")) {
        const auto& section = data["strategy_files"];
        if (!section.is_object()) {
            spdlog::error(
                "invalid strategy_files config section, fallback to defaults | key=strategy_files "
                "value={} fallback=defaults",
                section.dump());
        } else {
            const auto log_invalid_field = [](const char* key, const nlohmann::json& value,
                                              int fallback) {
                spdlog::error(
                    "invalid strategy_files config value, fallback to default | key={} value={} "
                    "fallback={}",
                    key, value.dump(), fallback);
            };
            const auto read_int_field = [&section, &log_invalid_field](
                                            const char* key, std::int64_t min_value,
                                            std::int64_t max_value, int fallback) -> int {
                if (!section.contains(key)) {
                    return fallback;
                }
                const auto& value = section[key];
                if (!value.is_number_integer()) {
                    log_invalid_field(key, value, fallback);
                    return fallback;
                }
                if (value.is_number_unsigned()) {
                    const auto unsigned_value = value.get<std::uint64_t>();
                    if (unsigned_value > static_cast<std::uint64_t>(max_value)) {
                        log_invalid_field(key, value, fallback);
                        return fallback;
                    }
                    const auto parsed = static_cast<std::int64_t>(unsigned_value);
                    if (parsed < min_value) {
                        log_invalid_field(key, value, fallback);
                        return fallback;
                    }
                    return static_cast<int>(parsed);
                }
                const auto parsed = value.get<std::int64_t>();
                if (parsed < min_value || parsed > max_value) {
                    log_invalid_field(key, value, fallback);
                    return fallback;
                }
                return static_cast<int>(parsed);
            };
            cfg.strategy_files.max_concurrent_transfers =
                static_cast<std::size_t>(read_int_field("max_concurrent_transfers", 1, 64, 2));
            cfg.strategy_files.transfer_timeout_sec =
                read_int_field("transfer_timeout_sec", 1, 3600, 120);
            cfg.strategy_files.max_versions_per_file =
                read_int_field("max_versions_per_file", 0, 100, 5);
            cfg.strategy_files.version_retention_days =
                read_int_field("version_retention_days", 1, 3650, 30);
            cfg.strategy_files.audit_retention_days =
                read_int_field("audit_retention_days", 1, 3650, 90);
        }
    }

    // 冷却必须大于产生侧持续故障通知间隔（td 持久化 5 分钟，ADR 0042 决策 4 / 契约
    // td-data-sync §4）；显式配置把它调回 <=5 分钟会让持续故障无法折叠（ADR 0061 / #530 M1）。
    if (cfg.notify_dedup_cooldown_sec > 0 && cfg.notify_dedup_cooldown_sec <= 300) {
        spdlog::warn(
            "notify dedup cooldown may disable sustained-failure folding | "
            "cooldown_sec={} recommended_gt=300",
            cfg.notify_dedup_cooldown_sec);
    }

    return cfg;
}

namespace {

/// 生成 32 字符随机 hex 字符串(16 字节随机数据 → 32 hex)
std::string generate_random_hex_32() {
    static constexpr const char* HEX = "0123456789abcdef";
    std::random_device rd;
    std::string result;
    result.reserve(32);
    for (int i = 0; i < 16; ++i) {
        const auto byte = static_cast<unsigned char>(rd());
        result.push_back(HEX[(byte >> 4) & 0x0F]);
        result.push_back(HEX[byte & 0x0F]);
    }
    return result;
}

/// IPv4 点分十进制字面量是否落在 127.0.0.0/8（严格四段，每段 0..255，不允许多余字符）
bool is_ipv4_loopback(std::string_view addr) {
    int part = 0;
    std::size_t i = 0;
    while (i <= addr.size()) {
        const std::size_t dot = addr.find('.', i);
        const std::string_view seg = addr.substr(i, dot == std::string_view::npos ? dot : dot - i);
        if (seg.empty() || seg.size() > 3) {
            return false;
        }
        int value = 0;
        for (const char c : seg) {
            if (c < '0' || c > '9') {
                return false;
            }
            value = value * 10 + (c - '0');
        }
        if (value > 255) {
            return false;
        }
        if (part == 0 && value != 127) {
            return false;  // 只看 127.0.0.0/8
        }
        ++part;
        if (dot == std::string_view::npos) {
            break;
        }
        i = dot + 1;
    }
    return part == 4;
}

}  // namespace

bool is_loopback_listen(const std::string& listen) {
    // 首尾空白与大小写容忍：配置文件手写 " 127.0.0.1 " / "LocalHost" 仍应识别
    std::string_view addr(listen);
    while (!addr.empty() && (addr.front() == ' ' || addr.front() == '\t')) {
        addr.remove_prefix(1);
    }
    while (!addr.empty() && (addr.back() == ' ' || addr.back() == '\t')) {
        addr.remove_suffix(1);
    }
    std::string lowered(addr);
    for (char& c : lowered) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    addr = lowered;

    // IPv6 的方括号写法语义上仍是回环地址，按回环处理
    // （注意：drogon 的 addListener 只接受裸 IP 字面量，"[::1]" 会在启动期 FATAL 退出，
    //  故配置文件应写 "::1"；本判定只回答「语义上是否仅本机可达」，不承诺 drogon 可接受）
    if (addr.size() > 2 && addr.front() == '[' && addr.back() == ']') {
        addr = addr.substr(1, addr.size() - 2);
    }
    // 注：drogon 拒绝主机名（含 localhost，启动期 FATAL），但它在语义上确实只解析到回环，
    // 故仍判为回环；配置文件应写 IP 字面量。
    if (addr == "localhost") {
        return true;
    }
    if (addr == "::1" || addr == "0:0:0:0:0:0:0:1") {
        return true;
    }
    return is_ipv4_loopback(addr);
}

void generate_default_config(const std::filesystem::path& json_path) {
    if (std::filesystem::exists(json_path)) {
        return;  // 已存在不覆盖
    }

    // 确保父目录存在
    std::error_code ec;
    std::filesystem::create_directories(json_path.parent_path(), ec);

    // JSON 无注释语法：server 段的说明以 `_comment` 键承载（加载器忽略未知键）。
    // 文案只讲风险与修改方式，不改默认值——默认 0.0.0.0 是维护者的决定（#201）。
    const nlohmann::json data = {
        {"server",
         {{"listen", "0.0.0.0"},
          {"port", 8080},
          {"_comment",
           "listen 默认为 0.0.0.0（全部网卡，局域网可访问）且无 TLS：管理面与口令、token 均为"
           "明文传输。仅在本机使用请改为 127.0.0.1；跨机访问请配合内网隔离、强口令或反向代理 "
           "TLS。listen 只接受 IP 字面量（写主机名如 localhost 会导致启动失败），且仅配置文件"
           "可改，重启生效。"}}},
        {"log", {{"level", "info"}, {"flush_on", "info"}}},
        {"auth",
         {{"jwt_secret", generate_random_hex_32()},
          {"token_ttl_sec", 3600},
          {"refresh_ttl_sec", 604800}}},
        {"admin",
         {
             {"username", "admin"}  // password 缺省: 使用默认密码 88888888, 请修改
         }},
        // 去重只有一个可配时间参数（#539 M1 / ADR 0064）：旧的 dedup_window_sec 从未参与判定
        {"notify", {{"cache_size", 100}, {"dedup_cooldown_sec", 600}}},
        // 策略文件工作区 / 传输配置（#1315 / #1316）：5 字段全部生成，与结构体默认值一致。
        {"strategy_files",
         {{"max_concurrent_transfers", 2},
          {"transfer_timeout_sec", 120},
          {"max_versions_per_file", 5},
          {"version_retention_days", 30},
          {"audit_retention_days", 90}}}};

    // 原子写（ADR 0077 共享原语）：默认配置首次生成也要避免半截文件
    dztrader::io::save_json_atomic(json_path, data);
}
}  // namespace dztrader::webui
