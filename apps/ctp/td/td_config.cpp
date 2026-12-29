#include "td/td_config.h"

#include <cstddef>
#include <format>
#include <fstream>
#include <optional>

#include <spdlog/spdlog.h>

#include <dztrader/core/json_section.h>
#include <dztrader/platform/account_identity.h>

namespace dztrader::ctp {

namespace {

/// CTP `TThostFtdcInvestorIDType[13]` 的可用长度：12 字节 + NUL。超长必须报错而不是
/// 静默截断——截断会把订单打到不存在的账户（ADR 0056 / 契约 td-config §2.3）。
/// 长度上限属 CTP 层自有约束（dzweb 是 31 字节，ADR 0056 决策 6）；共有字节规则
/// （字符集 / trim / 控制字符 / NFC）在 `platform::account_identity` 单一实现。
constexpr std::size_t kCtpInvestorIdMaxBytes = 12;

/// 检测旧配置里已删除的 `ext.user_id`（ADR 0056 硬切）：返回首个命中账户的 account_id。
std::optional<std::string> find_removed_user_id(const nlohmann::json& td_json) {
    if (!td_json.is_object()) {
        return std::nullopt;
    }
    const auto accounts = td_json.find("accounts");
    if (accounts == td_json.end() || !accounts->is_array()) {
        return std::nullopt;
    }
    for (const auto& acct : *accounts) {
        if (!acct.is_object()) {
            continue;
        }
        const auto ext = acct.find("ext");
        if (ext != acct.end() && ext->is_object() && ext->contains("user_id")) {
            return acct.value("account_id", std::string{});
        }
    }
    return std::nullopt;
}

}  // namespace

// --- TdConfig JSON 序列化 ---
// to_json / from_json 由 NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT 宏生成 (头文件内)
// to_safe_json 需手写: password 脱敏

nlohmann::json TdConfig::to_safe_json() const {
    nlohmann::json j = *this;  // 调用宏生成的 to_json
    // 脱敏: accounts 数组中每个账户的 ext.password 替换为 "****"（契约 td-config §2.3）
    if (j.contains("accounts") && j["accounts"].is_array()) {
        for (auto& acct : j["accounts"]) {
            if (acct.contains("ext") && acct["ext"].contains("password")) {
                acct["ext"]["password"] = "****";
            }
        }
    }
    return j;
}

// --- 文件持久化 ---

TdConfig TdConfig::load(const std::filesystem::path& path, const std::string& section) {
    // 契约 td-config §6 两级语义：
    // - 文件缺失 / section 缺失 -> 用默认值 + 修复文件（自愈，不抛异常）
    // - 内容非法 / 不可用（JSON 解析失败 / 类型不符 / 文件存在但打不开或读取失败）->
    //   抛异常，由启动方致命退出（账户连接参数是运维资产，静默回落默认值会把账户配置清空
    //   且无法与"本来就空"区分；读失败也不能当缺失自愈，否则会把原文件覆盖成默认值）
    if (!std::filesystem::exists(path)) {
        SPDLOG_WARN("td config not found, using defaults | path={}", path.string());
        TdConfig defaults;
        repair_file(defaults, path, section);
        return defaults;
    }
    nlohmann::json full;
    {
        // ifs 必须在 repair_file 之前析构：Windows 上 rename 无法替换仍被打开的文件
        std::ifstream ifs(path);
        if (!ifs) {
            throw std::runtime_error(
                std::format("td config unreadable | path={} error=\"open failed\"", path.string()));
        }
        try {
            ifs >> full;
        } catch (const nlohmann::json::parse_error& e) {
            if (ifs.bad()) {
                // 流读错误可能被解析器包装成 parse_error：按不可用处理，不写回。
                throw std::runtime_error(std::format("td config unreadable | path={} error=\"{}\"",
                                                     path.string(), e.what()));
            }
            throw std::runtime_error(std::format("td config parse failed | path={} error=\"{}\"",
                                                 path.string(), e.what()));
        } catch (const std::exception& e) {
            throw std::runtime_error(std::format("td config unreadable | path={} error=\"{}\"",
                                                 path.string(), e.what()));
        }
    }
    if (!full.is_object() || !full.contains(section)) {
        SPDLOG_WARN("td config section missing, using defaults | path={} section={}", path.string(),
                    section);
        TdConfig defaults;
        repair_file(defaults, path, section);
        return defaults;
    }
    if (const auto legacy_account = find_removed_user_id(full[section]);
        legacy_account.has_value()) {
        // ADR 0056 硬切：`ext.user_id` 已删除（CTP 的 UserID / InvestorID 都取 account_id）。
        // 按契约 §6「内容非法」致命退出——未知字段本会按总则 §8 静默忽略，但那样旧账户会以
        // 自造 id 启动、登录必失败且无从区分「本来就没配」；删掉 td section 可自愈重生成。
        throw std::runtime_error(
            std::format("td config invalid | path={} reason=\"removed field ext.user_id\" "
                        "account_id=\"{}\"",
                        path.string(), *legacy_account));
    }
    TdConfig cfg;
    try {
        cfg = full[section].get<TdConfig>();
    } catch (const std::exception& e) {
        // 类型不符（如 accounts 不是数组、数值字段给了字符串）= 内容非法，致命退出。
        // 注意：**旧扁平格式不走这条**——未知字段按总则 §8 忽略，解码成功但账户 ext 为空，
        // 由 validate() 的 `broker_id empty` 拒绝，同样致命（td_main 对两者一视同仁）。
        throw std::runtime_error(
            std::format("td config invalid | path={} error=\"{}\"", path.string(), e.what()));
    }
    SPDLOG_INFO("td config loaded | path={} accounts={}", path.string(), cfg.accounts.size());
    return cfg;
}

void TdConfig::repair_file(const TdConfig& defaults,
                           const std::filesystem::path& path,
                           const std::string& section) {
    // 自愈写文件失败不阻断启动（§6）：内存里已有可用默认值。
    try {
        defaults.save(path, section);
        SPDLOG_INFO("td config repaired | path={} section={}", path.string(), section);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td config repair failed | path={} error=\"{}\"", path.string(), e.what());
    }
}

void TdConfig::save(const std::filesystem::path& path, const std::string& section) const {
    dztrader::core::save_json_section<TdConfig>(path, section, *this);
}

// --- validate ---

std::optional<std::string> validate(const TdConfig& cfg) {
    // 每个账户的唯一性比较键（NFC(trim(account_name))；留空回落 account_id）
    std::vector<std::string> name_keys;
    name_keys.reserve(cfg.accounts.size());

    for (const auto& acct : cfg.accounts) {
        // account_id = 柜台真实投资者代码（ADR 0056）：非空、CTP 侧 ≤12 字节、ASCII 可见
        // 字符且禁 `:` 与路径分隔符 / 点号（契约 td-config §2.2 / §7、ADR 0057）；超长必须
        // 报错，禁止静默截断。
        if (acct.account_id.empty()) {
            return "account_id empty";
        }
        if (acct.account_id.size() > kCtpInvestorIdMaxBytes) {
            return std::format(
                "account_id too long | account_id=\"{}\" max_bytes={} actual_bytes={}",
                acct.account_id, kCtpInvestorIdMaxBytes, acct.account_id.size());
        }
        if (!dztrader::platform::account_id_charset_valid(acct.account_id)) {
            return std::format("account_id charset invalid | account_id=\"{}\"", acct.account_id);
        }
        // 共有字节规则（trim / 64 字节 / 控制字符 / NFC）由 platform 单一实现：dzweb 平台
        // 入口的权威校验用同一函数，两层不会漂移（ADR 0056 决策 4/6）。
        const auto name = dztrader::platform::validate_account_name(acct.account_name);
        switch (name.error) {
            case dztrader::platform::AccountNameError::None:
                break;
            case dztrader::platform::AccountNameError::TooLong:
                return std::format(
                    "account_name too long | account_id=\"{}\" max_bytes={} actual_bytes={}",
                    acct.account_id, dztrader::platform::kAccountNameMaxBytes,
                    dztrader::platform::trim_account_name(acct.account_name).size());
            case dztrader::platform::AccountNameError::ControlChar:
                return std::format("account_name invalid | account_id=\"{}\" reason=control_char",
                                   acct.account_id);
            case dztrader::platform::AccountNameError::InvalidUtf8:
                return std::format("account_name invalid | account_id=\"{}\" reason=invalid_utf8",
                                   acct.account_id);
        }
        // 「空名/非法名按 account_id 参与判定」由 platform 单一实现，dzweb 的 REST 预检与
        // 注册表比对用同一函数（ADR 0056 决策 4 的四组合）。
        name_keys.push_back(
            dztrader::platform::effective_account_name_key(acct.account_id, acct.account_name));

        // Global Constraints: 账户 ext 的连接参数非空
        if (acct.ext.broker_id.empty()) {
            return std::format("broker_id empty | account_id=\"{}\"", acct.account_id);
        }

        // 合规监测阈值（#585 / ADR 0070 决策 10）：负数没有语义（日累计计数恒 >= 0，阈值
        // 永远不会触发）。按「内容非法」拒绝而不是静默当 0 处理——「配了 -1」与「没配」
        // 必须可区分，否则用户会以为阈值生效了。
        const ComplianceThresholds& limits = acct.compliance_thresholds;
        const char* negative_field = limits.order_count < 0          ? "order_count"
                                     : limits.order_cancel_count < 0 ? "order_cancel_count"
                                     : limits.duplicate_count < 0    ? "duplicate_count"
                                                                     : nullptr;
        if (negative_field != nullptr) {
            return std::format(
                "compliance_thresholds invalid | account_id=\"{}\" field={} reason=negative",
                acct.account_id, negative_field);
        }
    }

    // 契约 td-config §5 / §7：account_id 本配置内唯一；account_name 与 account_id 展平判定
    // ——任意两个账户的 id / name 两两不等（同一账户允许 name == 自己的 id，§2.2 不做写入
    // 时规范化，因此「未设置」与「设置成和 id 一样」是两件事）。
    for (std::size_t i = 0; i < cfg.accounts.size(); ++i) {
        for (std::size_t j = i + 1; j < cfg.accounts.size(); ++j) {
            const auto& id_i = cfg.accounts[i].account_id;
            const auto& id_j = cfg.accounts[j].account_id;
            if (id_i == id_j) {
                return std::format("account_id duplicate | id=\"{}\"", id_i);
            }
            if (name_keys[i] == id_j || id_i == name_keys[j] || name_keys[i] == name_keys[j]) {
                return std::format(
                    "account_name conflict | account_id=\"{}\" other_account_id=\"{}\"", id_i,
                    id_j);
            }
        }
    }

    // 排程/自动登录校验已随契约 auto-login 迁移到 AutoLoginConfig（SET/RTN_AUTO_LOGIN 帧，
    // 持久化到 auto_login section）——td section 不再含排程字段

    if (cfg.qry_min_interval_ms <= 0) {
        return "qry_min_interval_ms must be > 0";
    }

    // 三层交易规则（ADR 0068 / 契约 td-config §7）：本层字段的静态合法性 + 键的字符集
    // 与长度。**AUTO 顺序表的四条语义规则**（非空 / 以开仓结尾 / 不重复 / 开仓不在非末尾）
    // 在 #581 落地，不在本票——此处只拒绝「结构上无法解释」的值。
    if (auto err = validate_trading_rules_layer(cfg.ext.rules)) {
        return std::format("global rules invalid | detail=\"{}\"", *err);
    }
    for (const auto& [product_id, layer] : cfg.product_rules) {
        if (auto err = validate_trading_rules_key(product_id, kMaxProductIdBytes)) {
            return std::format("product rules key invalid | key=\"{}\" detail=\"{}\"", product_id,
                               *err);
        }
        if (auto err = validate_trading_rules_layer(layer)) {
            return std::format("product rules invalid | product_id=\"{}\" reason=\"{}\"",
                               product_id, *err);
        }
        if (layer.empty()) {
            // 空层与「没配」等价：网关自己写入时不会产生它（配置 op 会删条目），文件里手写
            // 出现即「内容非法」（契约 td-config §6：内容非法致命退出），不静默当作没配。
            return std::format("product rules invalid | key=\"{}\" detail=\"empty\"", product_id);
        }
    }
    for (const auto& [instrument_id, layer] : cfg.instrument_rules) {
        if (auto err = validate_trading_rules_key(instrument_id, kMaxInstrumentIdBytes)) {
            return std::format("instrument rules key invalid | key=\"{}\" detail=\"{}\"",
                               instrument_id, *err);
        }
        if (auto err = validate_trading_rules_layer(layer)) {
            return std::format("instrument rules invalid | key=\"{}\" detail=\"{}\"", instrument_id,
                               *err);
        }
        if (layer.empty()) {
            return std::format("instrument rules invalid | key=\"{}\" detail=\"empty\"",
                               instrument_id);
        }
    }

    return std::nullopt;
}

}  // namespace dztrader::ctp
