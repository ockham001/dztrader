#include "td/td_api_pure.h"
#include "td/td_config.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <dztrader/types.h>
#include <dztrader/date_time/date_time.h>

namespace dztrader::ctp {

// ============================================================================
// td_api_pure.cpp: 纯函数实现, 不依赖 TdApi 类和 CTP 头文件
// 供单元测试直接编译 (无需链接 CTP 库)。声明见 td_api_pure.h（唯一源）。
// ============================================================================

// 纯粹的 op 应用: switch(req.op) 修改 cfg, 无副作用无 I/O。
void apply_config_op(TdConfig& cfg, const TdConfigOpReq& req) {
    switch (req.op) {
        case TdConfigOp::AddAccount: {
            AccountConfig acct;
            acct.account_id = req.params.value("account_id", "");
            // account_name 是选填展示名（契约 td-config §2.2）：留空存空串，显示时回落 account_id
            acct.account_name = req.params.value("account_name", "");
            // 关键决策: AddAccount 检查 account_id 不重复, 重复抛 std::invalid_argument。
            // account_id 为空时跳过查重 (由 validate 在持久化前拦截空 id)。
            if (!acct.account_id.empty()) {
                for (const auto& a : cfg.accounts) {
                    if (a.account_id == acct.account_id) {
                        throw std::invalid_argument(std::format(
                            "addaccount duplicate | account_id=\"{}\"", acct.account_id));
                    }
                }
            }
            // 通用层 + 柜台 ext（契约 td-config §2.1 AddAccount）：ext 为该接口类型的连接参数
            if (req.params.contains("ext")) {
                acct.ext = req.params["ext"].get<CtpAccountExt>();
            }
            acct.enabled = req.params.value("enabled", true);
            // 暂停交易（#586 / 契约 td-config §2.2）：选填，缺省 false。非 bool 由 nlohmann
            // 的强类型解码拒绝（op 路径经 `commit_config_change` 转成 OpRejected），不静默转
            // false——那会在应急时反向执行。
            acct.trading_paused = req.params.value("trading_paused", false);
            acct.risk_control_enabled = req.params.value("risk_control_enabled", false);
            // 合约字典持久化开关（#624 / 契约 td-config §2.2）：选填，缺省 false（不落库）。
            // 与 trading_paused 同一口径——非 bool 由 nlohmann 强类型解码拒绝，不静默转 false。
            acct.sync_instruments = req.params.value("sync_instruments", false);
            // 合规监测阈值（#585 / 契约 td-config §2.2）：选填，缺省全 0 = 不检查。
            if (const auto thresholds = req.params.find("compliance_thresholds");
                thresholds != req.params.end()) {
                apply_compliance_thresholds_patch(*thresholds, &acct.compliance_thresholds);
            }
            // 不读 currency_id：账户币种不属平台配置（ADR 0065），旧请求里的该键按总则 §8 忽略。
            cfg.accounts.push_back(std::move(acct));
            break;
        }
        case TdConfigOp::RemoveAccount: {
            auto id = req.params.value("account_id", "");
            auto& accts = cfg.accounts;
            accts.erase(std::remove_if(accts.begin(), accts.end(),
                                       [&](const AccountConfig& a) { return a.account_id == id; }),
                        accts.end());
            break;
        }
        case TdConfigOp::UpdateAccount: {
            auto id = req.params.value("account_id", "");
            bool found = false;
            for (auto& a : cfg.accounts) {
                if (a.account_id == id) {
                    // account_id 是不可变 key (不修改)
                    // 通用层与 ext 都是字段级 merge：未提供的字段保留旧值（契约 td-config §2.1）
                    // account_name：未提供保留旧值；显式空串 = 清空并回落 account_id（ADR 0056）
                    a.account_name = req.params.value("account_name", a.account_name);
                    a.enabled = req.params.value("enabled", a.enabled);
                    // 暂停交易（#586 / 契约 td-config §2.2）：字段级 merge，缺失保留旧值。
                    a.trading_paused = req.params.value("trading_paused", a.trading_paused);
                    a.risk_control_enabled =
                        req.params.value("risk_control_enabled", a.risk_control_enabled);
                    // 合约字典持久化开关（#624 / 契约 td-config §2.2）：字段级 merge，缺失保留
                    // 旧值（与 trading_paused 同款）。
                    a.sync_instruments = req.params.value("sync_instruments", a.sync_instruments);
                    // 合规监测阈值（#585 / 契约 td-config §2.2）：字段级补丁，缺失保留旧值。
                    if (const auto thresholds = req.params.find("compliance_thresholds");
                        thresholds != req.params.end()) {
                        apply_compliance_thresholds_patch(*thresholds, &a.compliance_thresholds);
                    }
                    // 不读 currency_id：账户币种不属平台配置（ADR 0065）
                    if (req.params.contains("ext")) {
                        const auto& ej = req.params["ext"];
                        a.ext.broker_id = ej.value("broker_id", a.ext.broker_id);
                        a.ext.product_info = ej.value("product_info", a.ext.product_info);
                        a.ext.auth_code = ej.value("auth_code", a.ext.auth_code);
                        a.ext.app_id = ej.value("app_id", a.ext.app_id);
                        a.ext.flow_dir = ej.value("flow_dir", a.ext.flow_dir);
                        // password 特殊处理: "****" 或空串时保留旧密码
                        // (避免脱敏值覆盖真实密码)
                        auto pwd = ej.value("password", "");
                        if (pwd != "****" && !pwd.empty()) {
                            a.ext.password = pwd;
                        }
                        // frontends 是数组, 若提供则整体替换, 不提供则保留
                        if (ej.contains("frontends")) {
                            a.ext.frontends = ej["frontends"].get<std::vector<BrokerFrontend>>();
                        }
                    }
                    found = true;
                    break;
                }
            }
            // 关键决策: UpdateAccount 不存在抛 std::invalid_argument
            if (!found) {
                throw std::invalid_argument(
                    std::format("updateaccount not found | account_id=\"{}\"", id));
            }
            break;
        }
        case TdConfigOp::SetAccountEnabled: {
            auto id = req.params.value("account_id", "");
            for (auto& a : cfg.accounts) {
                if (a.account_id == id) {
                    a.enabled = req.params.value("enabled", a.enabled);
                    break;
                }
            }
            break;
        }
        case TdConfigOp::SetAccountRiskControl: {
            auto id = req.params.value("account_id", "");
            for (auto& a : cfg.accounts) {
                if (a.account_id == id) {
                    a.risk_control_enabled = req.params.value("enabled", a.risk_control_enabled);
                    break;
                }
            }
            break;
        }
        case TdConfigOp::SetTradingPaused: {
            // 暂停 / 恢复交易（#586 / 契约 td-config §2.1）：合规文档 5.5.1 条的第一种手段。
            // 只改一个 bool——**不碰会话**：暂停后账户仍在线，撤单/回报/查询全部照常，这正是
            // 「只拦报单、不拦撤单」能成立的前提（断开连接会把撤单能力一起拿走）。
            //
            // 契约把两个字段都标为必填，这里**照做**（比同族的 `SetAccountEnabled` 严格）：
            // 那是个应急止损开关，「请求少拼了一个键」如果静默 no-op，调用方会以为已经暂停
            // 成功——正是 `SetProductRules` 拒绝静默缺参的同一条理由（静默 no-op 让调用方
            // 以为发出去的请求生效了）。
            const auto id_it = req.params.find("account_id");
            if (id_it == req.params.end() || !id_it->is_string() ||
                id_it->get<std::string>().empty()) {
                throw std::invalid_argument("settradingpaused missing | field=account_id");
            }
            const auto paused_it = req.params.find("paused");
            if (paused_it == req.params.end() || !paused_it->is_boolean()) {
                throw std::invalid_argument(
                    std::format("settradingpaused missing | field=paused account_id=\"{}\"",
                                id_it->get<std::string>()));
            }
            const std::string id = id_it->get<std::string>();
            const bool paused = paused_it->get<bool>();
            bool found = false;
            for (auto& a : cfg.accounts) {
                if (a.account_id == id) {
                    a.trading_paused = paused;
                    found = true;
                    break;
                }
            }
            if (!found) {
                // 契约 §7：op 目标不存在属校验失败。停不到目标却不报错，用户会以为账户已暂停。
                throw std::invalid_argument(
                    std::format("settradingpaused not found | account_id=\"{}\"", id));
            }
            break;
        }
        case TdConfigOp::SetExt: {
            // 进程级柜台特有配置的字段级补丁（契约 td-config §2.1 SetExt）：
            // 缺失字段保留旧值。
            if (req.params.contains("ext")) {
                const auto& ej = req.params["ext"];
                if (!ej.is_object()) {
                    // 非对象无法做字段级补丁；静默忽略会让调用方以为改成功了。
                    throw std::invalid_argument("setext ext must be an object");
                }
                // 已删除的 `enable_lock_mode`（ADR 0068 决策 10 / #584）不在补丁范围内：
                // 请求里带该键按总则 §8「未知字段忽略」不报错（生产路径由 `TdApi` 记 WARN，
                // 本函数是纯函数、无日志）。
                // 全局层交易规则（ADR 0068 决策 11）：复用同一条字段级补丁入口，
                // 补丁语义（缺失保留 / null 清除 / 有值覆盖）由规则层单一实现。
                if (const auto rules = ej.find("rules"); rules != ej.end()) {
                    if (rules->is_null()) {
                        cfg.ext.rules = TradingRulesLayer{};  // 清空全局层 = 回到出厂默认
                    } else {
                        apply_trading_rules_patch(&cfg.ext.rules, *rules);
                    }
                }
            }
            break;
        }
        case TdConfigOp::SetProductRules:
        case TdConfigOp::SetInstrumentRules: {
            // 品种层 / 合约层规则补丁（契约 td-config §2.1 / ADR 0068 决策 11）。
            // 两者形态完全同构，只有键字段名与目标 map 不同——因此处理逻辑只写一次。
            const bool is_product = req.op == TdConfigOp::SetProductRules;
            const char* key_field = is_product ? "product_id" : "instrument_id";
            const std::string key = req.params.value(key_field, "");
            if (key.empty()) {
                throw std::invalid_argument(
                    std::format("{} missing | field={}",
                                is_product ? "setproductrules" : "setinstrumentrules", key_field));
            }
            TradingRulesLayerMap& target = is_product ? cfg.product_rules : cfg.instrument_rules;
            const auto rules = req.params.find("rules");
            if (rules == req.params.end()) {
                // 缺 rules 无法表达任何意图：既不 patch 也不清除。静默 no-op 会让调用方
                // 以为发出去的请求生效了（前端 pending 会被 RTN 清掉，看不出没做事）。
                throw std::invalid_argument(
                    std::format("{} missing | field=rules key=\"{}\"",
                                is_product ? "setproductrules" : "setinstrumentrules", key));
            }
            if (rules->is_null()) {
                // `rules: null` = 删除该层条目（回到继承上层）。没有这条，一旦给某品种配了
                // 覆盖就永远无法撤销，只能整份配置文件手改。
                target.erase(key);
                break;
            }
            if (!rules->is_object()) {
                throw std::invalid_argument(
                    std::format("{} rules must be an object or null | key=\"{}\"",
                                is_product ? "setproductrules" : "setinstrumentrules", key));
            }
            // 先 patch 到副本、成功后才写回：`apply_trading_rules_patch` 中途抛异常时不得
            // 留下一个「改了一半」的层（配置写入的原子性从 op 内部就要成立——调用方拿到的
            // 候选配置会被丢弃，但 `apply_config_op` 也被单测直接调用，语义必须一致）。
            TradingRulesLayer patched =
                target.count(key) != 0 ? target.at(key) : TradingRulesLayer{};
            apply_trading_rules_patch(&patched, *rules);
            if (patched.empty()) {
                // 补丁把每个字段都清成「继承」后，空条目与「没配」等价：删掉，避免留一个
                // `"IF": {}` 让上报 payload 与「显式配置了空层」混淆。
                target.erase(key);
            } else {
                target[key] = std::move(patched);
            }
            break;
        }
        case TdConfigOp::SetQryIntervals: {
            // 关键决策: int_val 越界 (<=0) 抛 std::invalid_argument。
            // 部分更新: 仅校验提供的字段, 未提供的字段保留旧值。
            // ADR 0055: 唯一字段 = 查询通道最小发送间隔 (登录链与运行期资金刷新共用)。
            if (req.params.contains("qry_min_interval_ms")) {
                int v = req.params["qry_min_interval_ms"].get<int>();
                if (v <= 0) {
                    throw std::invalid_argument(
                        std::format("setqryintervals invalid | qry_min_interval_ms={}", v));
                }
                cfg.qry_min_interval_ms = v;
            }
            break;
        }
    }
}

bool parse_td_refresh_req(std::string_view payload, TdRefreshReq* out, std::string* error) {
    if (out == nullptr) {
        if (error != nullptr) *error = "null_output";
        return false;
    }
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(payload.begin(), payload.end());
    } catch (const std::exception&) {
        if (error != nullptr) *error = "invalid_json";
        return false;
    }
    if (!j.is_object()) {
        if (error != nullptr) *error = "payload_not_object";
        return false;
    }
    const auto acc = j.find("account_id");
    if (acc == j.end() || !acc->is_string() || acc->get<std::string>().empty()) {
        if (error != nullptr) *error = "invalid_account_id";
        return false;
    }
    out->account_id = acc->get<std::string>();
    out->request_id = 0;
    if (const auto rid = j.find("request_id"); rid != j.end()) {
        // 契约 td-refresh §校验：request_id 非整数 → 整帧忽略（不得静默当 0）。
        if (!rid->is_number_integer()) {
            if (error != nullptr) *error = "invalid_request_id";
            return false;
        }
        out->request_id = rid->get<int64_t>();
    }
    return true;
}

namespace {

/// 契约 td-account-ops 的 CTP 定长字段上限（可用字节数，不含 NUL）：
/// account_id 受 `TThostFtdcInvestorIDType[13]` 约束（InvestorID / UserID 登录身份），
/// 旧/新密码受 `TThostFtdcPasswordType[41]` 约束，资金密码币种受
/// `TThostFtdcCurrencyIDType[4]` 约束。超长必须拒绝、不得静默截断。
constexpr std::size_t kPasswordUpdateAccountIdMaxBytes = 12;
constexpr std::size_t kPasswordUpdatePasswordMaxBytes = 40;
constexpr std::size_t kPasswordUpdateCurrencyIdMaxBytes = 3;

}  // namespace

bool parse_td_password_update_req(std::string_view payload,
                                  TdPasswordUpdateReq* out,
                                  std::string* error) {
    const auto fail = [error](const char* reason) {
        if (error != nullptr) *error = reason;
        return false;
    };
    if (out == nullptr) {
        return fail("null_output");
    }
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(payload.begin(), payload.end());
    } catch (const std::exception&) {
        return fail("invalid_json");
    }
    if (!j.is_object()) {
        return fail("payload_not_object");
    }

    // 平台 `dztrader::platform::PasswordUpdateReq` 的 from_json 是
    // WITH_DEFAULT（缺失字段回退默认值）：此处先 显式检查必填键的存在性与 JSON
    // 类型（不依赖解码错误把缺失字段当默认值通过），成功后再由
    // 平台类型解码完成字段/键集合的唯一映射，最后在解码结果上做值域校验。
    const auto find_string = [&j](const char* key) -> const nlohmann::json* {
        const auto it = j.find(key);
        return it != j.end() && it->is_string() ? &*it : nullptr;
    };
    if (find_string("account_id") == nullptr) {
        return fail("invalid_account_id");
    }
    const nlohmann::json* password_type_json = find_string("password_type");
    if (password_type_json == nullptr) {
        return fail("invalid_password_type");
    }
    const std::string password_type = password_type_json->get<std::string>();
    if (password_type != "U" && password_type != "A") {
        return fail("invalid_password_type");
    }
    if (find_string("old_password") == nullptr) {
        return fail("invalid_old_password");
    }
    if (find_string("new_password") == nullptr) {
        return fail("invalid_new_password");
    }
    // request_id 必须是 JSON 整数（拒绝 bool / float / string），且 1..INT32_MAX。
    const auto request_id = j.find("request_id");
    if (request_id == j.end() || !request_id->is_number_integer()) {
        return fail("invalid_request_id");
    }
    if (request_id->is_number_unsigned()) {
        const uint64_t value = request_id->get<uint64_t>();
        if (value == 0 || value > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
            return fail("invalid_request_id");
        }
    } else {
        const int64_t value = request_id->get<int64_t>();
        if (value < 1 || value > std::numeric_limits<int32_t>::max()) {
            return fail("invalid_request_id");
        }
    }
    if (password_type == "A" && find_string("currency_id") == nullptr) {
        return fail("invalid_currency_id");
    }
    // "U" 忽略 currency_id（缺省/任何值不影响解析）：先擦除避免平台 from_json 对无关字段的
    // 非法类型报错；"A" 保留原值交由平台类型解码。
    nlohmann::json decoded = j;
    if (password_type == "U") {
        decoded.erase("currency_id");
    }
    platform::PasswordUpdateReq req;
    try {
        req = decoded.get<platform::PasswordUpdateReq>();
    } catch (const std::exception&) {
        // 必填字段类型已逐一预检；此分支仅作防御，不回显字段值。
        return fail("invalid_json");
    }
    if (req.account_id.empty() || req.account_id.size() > kPasswordUpdateAccountIdMaxBytes) {
        return fail("invalid_account_id");
    }
    if (req.password_type != "U" && req.password_type != "A") {
        return fail("invalid_password_type");
    }
    if (req.old_password.empty() || req.old_password.size() > kPasswordUpdatePasswordMaxBytes) {
        return fail("invalid_old_password");
    }
    if (req.new_password.empty() || req.new_password.size() > kPasswordUpdatePasswordMaxBytes) {
        return fail("invalid_new_password");
    }
    if (req.request_id < 1) {
        return fail("invalid_request_id");
    }
    if (req.password_type == "A") {
        if (req.currency_id.empty() || req.currency_id.size() > kPasswordUpdateCurrencyIdMaxBytes) {
            return fail("invalid_currency_id");
        }
    } else {
        req.currency_id.clear();
    }
    *out = std::move(req);
    return true;
}

namespace {

/// 递归判断 JSON 树中是否出现 null（契约 td-account-ops「出入金请求」：任意位置 null 拒绝）。
bool json_contains_null(const nlohmann::json& j) {
    if (j.is_null()) {
        return true;
    }
    if (j.is_object()) {
        for (auto it = j.begin(); it != j.end(); ++it) {
            if (json_contains_null(*it)) {
                return true;
            }
        }
        return false;
    }
    if (j.is_array()) {
        for (const auto& item : j) {
            if (json_contains_null(item)) {
                return true;
            }
        }
    }
    return false;
}

constexpr std::size_t kTransferAccountIdMaxBytes = 12;    // TThostFtdcAccountIDType[13]
constexpr std::size_t kTransferBankIdMaxBytes = 3;        // TThostFtdcBankIDType[4]
constexpr std::size_t kTransferBankAccountMaxBytes = 40;  // TThostFtdcBankAccountType[41]
constexpr std::size_t kTransferPasswordMaxBytes = 40;     // TThostFtdcPasswordType[41]
constexpr std::size_t kTransferCurrencyIdMaxBytes = 3;    // TThostFtdcCurrencyIDType[4]

}  // namespace

bool parse_td_transfer_req(std::string_view payload, TdTransferReq* out, std::string* error) {
    const auto fail = [error](const char* reason) {
        if (error != nullptr) *error = reason;
        return false;
    };
    if (out == nullptr) {
        return fail("null_output");
    }
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(payload.begin(), payload.end());
    } catch (const std::exception&) {
        return fail("invalid_json");
    }
    if (!j.is_object()) {
        return fail("payload_not_object");
    }

    // 显式检查必填键存在性与 JSON 类型（不依赖平台 from_json 的 WITH_DEFAULT 宽松解码）。
    const auto find_string = [&j](const char* key) -> const nlohmann::json* {
        const auto it = j.find(key);
        return it != j.end() && it->is_string() ? &*it : nullptr;
    };
    if (find_string("account_id") == nullptr) {
        return fail("invalid_account_id");
    }
    const nlohmann::json* trade_code_json = find_string("trade_code");
    if (trade_code_json == nullptr) {
        return fail("invalid_trade_code");
    }
    const std::string trade_code = trade_code_json->get<std::string>();
    if (trade_code != "202001" && trade_code != "202002") {
        return fail("invalid_trade_code");
    }
    if (find_string("bank_id") == nullptr) {
        return fail("invalid_bank_id");
    }
    if (find_string("bank_account") == nullptr) {
        return fail("invalid_bank_account");
    }
    if (find_string("bank_password") == nullptr) {
        return fail("invalid_bank_password");
    }
    if (find_string("future_password") == nullptr) {
        return fail("invalid_future_password");
    }
    if (const auto it = j.find("currency_id"); it != j.end() && !it->is_string()) {
        return fail("invalid_currency_id");
    }
    const auto trade_amount = j.find("trade_amount");
    if (trade_amount == j.end() || !trade_amount->is_number()) {
        return fail("invalid_trade_amount");
    }
    const double amount_value = trade_amount->get<double>();
    if (!std::isfinite(amount_value) || amount_value <= 0.0) {
        return fail("invalid_trade_amount");
    }
    if (const auto it = j.find("cust_type"); it != j.end()) {
        if (!it->is_number_integer()) {
            return fail("invalid_cust_type");
        }
        if (it->is_number_unsigned()) {
            const uint64_t value = it->get<uint64_t>();
            if (value > 1) {
                return fail("invalid_cust_type");
            }
        } else {
            const int64_t value = it->get<int64_t>();
            if (value < 0 || value > 1) {
                return fail("invalid_cust_type");
            }
        }
    }
    const auto request_id = j.find("request_id");
    if (request_id == j.end() || !request_id->is_number_integer()) {
        return fail("invalid_request_id");
    }
    if (request_id->is_number_unsigned()) {
        const uint64_t value = request_id->get<uint64_t>();
        if (value == 0 || value > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
            return fail("invalid_request_id");
        }
    } else {
        const int64_t value = request_id->get<int64_t>();
        if (value < 1 || value > std::numeric_limits<int32_t>::max()) {
            return fail("invalid_request_id");
        }
    }

    // 任意位置 null 一律拒绝（含未知字段/嵌套数组）；已知字段的 null 已由上方类型检查按
    // 字段专属原因码拒绝。
    if (json_contains_null(j)) {
        return fail("invalid_json");
    }

    platform::TransferReq req;
    try {
        req = j.get<platform::TransferReq>();
    } catch (const std::exception&) {
        // 必填字段类型已逐一预检；此分支仅作防御，不回显字段值。
        return fail("invalid_json");
    }
    if (req.account_id.empty() || req.account_id.size() > kTransferAccountIdMaxBytes) {
        return fail("invalid_account_id");
    }
    if (req.trade_code != "202001" && req.trade_code != "202002") {
        return fail("invalid_trade_code");
    }
    if (req.bank_id.empty() || req.bank_id.size() > kTransferBankIdMaxBytes) {
        return fail("invalid_bank_id");
    }
    if (req.bank_account.empty() || req.bank_account.size() > kTransferBankAccountMaxBytes) {
        return fail("invalid_bank_account");
    }
    if (req.bank_password.empty() || req.bank_password.size() > kTransferPasswordMaxBytes) {
        return fail("invalid_bank_password");
    }
    if (req.future_password.empty() || req.future_password.size() > kTransferPasswordMaxBytes) {
        return fail("invalid_future_password");
    }
    if (req.currency_id.empty()) {
        req.currency_id = "CNY";
    } else if (req.currency_id.size() > kTransferCurrencyIdMaxBytes) {
        return fail("invalid_currency_id");
    }
    if (req.cust_type != 0 && req.cust_type != 1) {
        return fail("invalid_cust_type");
    }
    if (req.request_id < 1) {
        return fail("invalid_request_id");
    }
    *out = std::move(req);
    return true;
}

bool parse_td_bank_balance_req(std::string_view payload,
                               TdBankBalanceReq* out,
                               std::string* error) {
    const auto fail = [error](const char* reason) {
        if (error != nullptr) *error = reason;
        return false;
    };
    if (out == nullptr) {
        return fail("null_output");
    }
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(payload.begin(), payload.end());
    } catch (const std::exception&) {
        return fail("invalid_json");
    }
    if (!j.is_object()) {
        return fail("payload_not_object");
    }

    // 显式检查必填键存在性与 JSON 类型（不依赖平台 from_json 的 WITH_DEFAULT 宽松解码）。
    const auto find_string = [&j](const char* key) -> const nlohmann::json* {
        const auto it = j.find(key);
        return it != j.end() && it->is_string() ? &*it : nullptr;
    };
    const auto request_id = j.find("request_id");
    if (request_id == j.end() || !request_id->is_number_integer()) {
        return fail("invalid_request_id");
    }
    if (request_id->is_number_unsigned()) {
        const uint64_t value = request_id->get<uint64_t>();
        if (value == 0 || value > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
            return fail("invalid_request_id");
        }
    } else {
        const int64_t value = request_id->get<int64_t>();
        if (value < 1 || value > std::numeric_limits<int32_t>::max()) {
            return fail("invalid_request_id");
        }
    }
    if (find_string("account_id") == nullptr) {
        return fail("invalid_account_id");
    }
    if (find_string("bank_id") == nullptr) {
        return fail("invalid_bank_id");
    }
    if (find_string("bank_account") == nullptr) {
        return fail("invalid_bank_account");
    }
    if (find_string("bank_password") == nullptr) {
        return fail("invalid_bank_password");
    }
    if (find_string("future_password") == nullptr) {
        return fail("invalid_future_password");
    }
    if (const auto it = j.find("currency_id"); it != j.end() && !it->is_string()) {
        return fail("invalid_currency_id");
    }
    if (const auto it = j.find("cust_type"); it != j.end()) {
        if (!it->is_number_integer()) {
            return fail("invalid_cust_type");
        }
        if (it->is_number_unsigned()) {
            if (it->get<uint64_t>() > 1) {
                return fail("invalid_cust_type");
            }
        } else {
            const int64_t value = it->get<int64_t>();
            if (value < 0 || value > 1) {
                return fail("invalid_cust_type");
            }
        }
    }

    // 任意位置 null 一律拒绝（含未知字段/嵌套数组）；已知字段的 null 已由上方类型检查按
    // 字段专属原因码拒绝。
    if (json_contains_null(j)) {
        return fail("invalid_json");
    }

    platform::BankBalanceReq req;
    try {
        req = j.get<platform::BankBalanceReq>();
    } catch (const std::exception&) {
        // 必填字段类型已逐一预检；此分支仅作防御，不回显字段值。
        return fail("invalid_json");
    }
    if (req.account_id.empty() || req.account_id.size() > kTransferAccountIdMaxBytes) {
        return fail("invalid_account_id");
    }
    if (req.bank_id.empty() || req.bank_id.size() > kTransferBankIdMaxBytes) {
        return fail("invalid_bank_id");
    }
    if (req.bank_account.empty() || req.bank_account.size() > kTransferBankAccountMaxBytes) {
        return fail("invalid_bank_account");
    }
    if (req.bank_password.empty() || req.bank_password.size() > kTransferPasswordMaxBytes) {
        return fail("invalid_bank_password");
    }
    if (req.future_password.empty() || req.future_password.size() > kTransferPasswordMaxBytes) {
        return fail("invalid_future_password");
    }
    if (req.currency_id.empty()) {
        req.currency_id = "CNY";
    } else if (req.currency_id.size() > kTransferCurrencyIdMaxBytes) {
        return fail("invalid_currency_id");
    }
    if (req.cust_type != 0 && req.cust_type != 1) {
        return fail("invalid_cust_type");
    }
    if (req.request_id < 1) {
        return fail("invalid_request_id");
    }
    *out = std::move(req);
    return true;
}

// 在 accounts 中查找 account_id 对应的账户 (纯函数, 供单元测试)。
const AccountConfig* find_current_account_in(const std::vector<AccountConfig>& accounts,
                                             const std::string& account_id) {
    if (account_id.empty()) {
        return nullptr;
    }
    for (const auto& a : accounts) {
        if (a.account_id == account_id) {
            return &a;
        }
    }
    return nullptr;
}

// 在 cfg.accounts 中查找 account_id 对应的账户 (纯函数, 供单元测试)。
// account_id 为空或未找到时返回 nullptr。Plan 接口: 接受 TdConfig 引用的便捷重载,
// 委托给 find_current_account_in(cfg.accounts, account_id)。
const AccountConfig* find_account_in(const TdConfig& cfg, const std::string& account_id) {
    return find_current_account_in(cfg.accounts, account_id);
}

// 账户级风控开关 → 有效值 (ADR 0068 决策 9 / #584)。唯一映射点：配置里找不到该账户 = false。
bool effective_risk_enabled(const TdConfig& cfg, const std::string& account_id) {
    const AccountConfig* account = find_account_in(cfg, account_id);
    return account != nullptr && account->risk_control_enabled;
}

// 账户级暂停交易开关 → 有效值（#586 / ADR 0070 决策 7）。唯一映射点：配置里找不到该账户
// = **暂停**（fail-closed）。
//
// 为什么这里与 `effective_risk_enabled` 的缺省方向相反：风控是「可选的额外拦截」，找不到
// 账户说明这条委托本来就不该被本进程处理（会被更早的归属路由拦掉），返回 false 是安全的中性
// 值；而暂停是「应急止损」，在状态不明时假定未暂停会把本该拦下的单发出去——那是本次能力
// 唯一不可接受的失败方向。代价：配置里真的缺了该账户时，`place_order` 会以「暂停」为由拒单，
// 而理由文案会让运维去查暂停开关而不是去查账户配置，这一层歧义可接受（两处都会留日志）。
bool effective_trading_paused(const TdConfig& cfg, const std::string& account_id) {
    const AccountConfig* account = find_account_in(cfg, account_id);
    return account == nullptr || account->trading_paused;
}

// 2115 查询路由: queried 为空串 = 查全部; 否则命中配置才应答 (不在配置不回, master 兜底)
bool account_query_matches(const std::vector<std::string>& configured, const std::string& queried) {
    if (queried.empty()) {
        return true;
    }
    return std::ranges::find(configured, queried) != configured.end();
}

// 2018 三态去重判定 (契约 account-status 场景 2/3): 与 write_account_status 的内联条件一致,
// 抽出纯函数供突变测试 (audit C-F1)。同态且同交易日不推; 同态但交易日变化 (日切) 必推
// (契约场景 3); Offline 恒推。
bool should_push_account_status(dztrader::AccountState last,
                                int32_t last_date,
                                dztrader::AccountState next,
                                int32_t next_date,
                                bool force) {
    return force || last != next || last_date != next_date ||
           next == dztrader::AccountState::Offline;
}

// "YYYYMMDD" -> 距纪元天数; 空串/非法回落 0 (契约: 非 Ready 或缺失交易日 = 0)。
// Date::from_string 抛异常在此消化。
int32_t epoch_day_from_yyyymmdd(const std::string& yyyymmdd) {
    if (yyyymmdd.empty()) {
        return 0;
    }
    try {
        return dztrader::Date::from_string(yyyymmdd, "%Y%m%d").days_since_epoch();
    } catch (const std::exception&) {
        return 0;  // 非法/缺失交易日回落 0 (契约 account-status)
    }
}

int32_t account_status_date(dztrader::AccountState state, const std::string& date) {
    // 契约 account-status: Ready 时 = 登录返回交易日, Offline/LoggingIn 恒 0
    if (state != dztrader::AccountState::Ready || date.empty()) {
        return 0;
    }
    return epoch_day_from_yyyymmdd(date);
}

bool session_should_be_reaped(TdState state) noexcept {
    // Idle 在 td 里只有两个来源: 从未 open (此时没有会话对象) 与连接超时后回退
    // (用户登出走 disconnect_account_by_id, 那里自己 erase)。因此判据就是 Idle。
    return state == TdState::Idle;
}

// ============================================================================
// #791 登录失败自动恢复与柜台锁号
// ============================================================================

bool td_state_is_login_failure(TdState state) noexcept {
    switch (state) {
        case TdState::AuthFailed:
        case TdState::LoginFailed:
        case TdState::SettlementConfirmFailed:
        case TdState::InstrumentsLoadFailed:
        case TdState::PositionQueryFailed:
            return true;
        case TdState::Idle:
        case TdState::Connecting:
        case TdState::Connected:
        case TdState::Authenticating:
        case TdState::Authenticated:
        case TdState::LoggingIn:
        case TdState::LoggedIn:
        case TdState::Confirming:
        case TdState::LoadingInstruments:
        case TdState::QueryingSettlement:
        case TdState::Ready:
        case TdState::Disconnected:
            return false;
    }
    return false;  // 枚举扩充时到此: 不把未知状态当失败态 (恢复不是安全的默认动作)
}

bool td_state_is_login_in_progress(TdState state) noexcept {
    // 登录链各段 (失败态之外)。Connected / Authenticated / LoggedIn 是「上一步已成功、
    // 下一步未发出」的中间态, 它们同属「链还在走」——打断它们的代价与打断认证中一样。
    switch (state) {
        case TdState::Connecting:
        case TdState::Connected:
        case TdState::Authenticating:
        case TdState::Authenticated:
        case TdState::LoggingIn:
        case TdState::LoggedIn:
        case TdState::Confirming:
        case TdState::LoadingInstruments:
        case TdState::QueryingSettlement:
            return true;
        case TdState::Idle:
        case TdState::AuthFailed:
        case TdState::LoginFailed:
        case TdState::SettlementConfirmFailed:
        case TdState::InstrumentsLoadFailed:
        case TdState::PositionQueryFailed:
        case TdState::Ready:
        case TdState::Disconnected:
            return false;
    }
    return false;
}

bool td_state_login_established(TdState state) noexcept {
    // LoggedIn 是「柜台受理了 ReqUserLogin」的状态机落点 (td_state.h 注释), 之后的链段
    // (确认/加载/查询/就绪) 都建立在这次成功登录之上。
    switch (state) {
        case TdState::LoggedIn:
        case TdState::Confirming:
        case TdState::SettlementConfirmFailed:
        case TdState::LoadingInstruments:
        case TdState::InstrumentsLoadFailed:
        case TdState::PositionQueryFailed:
        case TdState::QueryingSettlement:
        case TdState::Ready:
            return true;
        case TdState::Idle:
        case TdState::Connecting:
        case TdState::Connected:
        case TdState::Authenticating:
        case TdState::AuthFailed:
        case TdState::Authenticated:
        case TdState::LoggingIn:
        case TdState::LoginFailed:
        case TdState::Disconnected:
            return false;
    }
    return false;
}

bool td_is_login_lockout_error(int error_id) noexcept {
    return error_id == kCtpLoginForbiddenErrorId || error_id == kCtpIpForbiddenErrorId ||
           error_id == kCtpAuthIpForbiddenErrorId;
}

std::string_view td_login_lockout_reason(int error_id) noexcept {
    switch (error_id) {
        case kCtpLoginForbiddenErrorId:
            return "连续登录失败次数超限，登录被禁止";
        case kCtpIpForbiddenErrorId:
            return "登录失败次数过多，IP 被禁止登入";
        case kCtpAuthIpForbiddenErrorId:
            return "认证失败次数过多，IP 进入认证禁止列表";
        default:
            return {};
    }
}

bool TdLoginLockout::observe_login_failure(TdState state, int error_id) noexcept {
    if (locked_ || !td_state_is_login_failure(state) || !td_is_login_lockout_error(error_id)) {
        return false;
    }
    locked_ = true;
    return true;
}

bool TdLoginLockout::observe_login_established(TdState previous, TdState current) noexcept {
    if (!locked_ || !td_state_login_established(current) || td_state_login_established(previous)) {
        return false;
    }
    locked_ = false;
    return true;
}

TdSchedDecision evaluate_td_sched_decision(const AutoLoginSchedView& sched,
                                           int weekday,
                                           std::string_view hh_mm,
                                           bool has_any_session,
                                           bool has_failed_session) {
    // 正常语义逐字复用既有评估器: enabled 门控 / 交易日窗口 / 登出优先都在它内部。
    // 登出判据保持「存在会话」(不是「就绪」)——失败态会话也必须在登出时刻被清理。
    const AutoSchedAction action = evaluate_sched_action(sched, weekday, hh_mm, has_any_session);
    if (action == AutoSchedAction::Logout) {
        return TdSchedDecision::Logout;
    }
    if (action == AutoSchedAction::Login) {
        return TdSchedDecision::Login;
    }
    if (!has_any_session || !has_failed_session) {
        return TdSchedDecision::None;
    }
    // 登录时刻但已有会话: 既有评估器按「已登录」返回 None。#791 起, 若其中含失败态会话,
    // 这一分钟正是恢复窗口 (排程本身每天多个登录时刻 = 天然的重试节奏, 不另加定时器)。
    // 用 is_logged_in=false 再求一次值, 只为拿「当前分钟是否为登录时刻」——排程匹配逻辑的
    // 单一真相源在 trading_calendar.h (与 md 共享), 这里不抄第二份。
    if (evaluate_sched_action(sched, weekday, hh_mm, false) == AutoSchedAction::Login) {
        return TdSchedDecision::Recover;
    }
    return TdSchedDecision::None;
}

}  // namespace dztrader::ctp
