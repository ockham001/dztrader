#include "td_data_controller.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

#include "td_history_query.h"
#include "td_account_scope.h"
#include "td_read_db.h"
#include "td_session_guard.h"

#include <dztrader/core/core_struct.h>
#include <dztrader/core/string_util.h>
#include <dztrader/types.h>
#include <dztrader/platform/strategy_identity.h>
#include <dztrader/platform/strategy_register.h>
#include <dztrader/platform/td_account_ops.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <sqlite3.h>

#include <utility>

namespace dztrader::webui {

namespace {

/// 契约 rest §2.9.12 请求体的**解析结果**：字段校验通过后的订单参数。
/// 枚举在这里已转成帧取值（而不是在写帧时再转），让「校验」与「构造帧」之间没有第二处
/// 字符串映射——值域与契约 §2.9.3 一致（出账方向 / 开平不接受 Unknown / Auto）。
struct TdPlaceOrderInput {
    std::string account_id;
    std::string instrument_id;
    dztrader::Direction direction = dztrader::Direction::Long;
    dztrader::PositionEffect position_effect = dztrader::PositionEffect::Open;
    double price = 0.0;
    dztrader::Volume volume = 0;
    std::string strategy_id;  ///< 缺省 /manual、空串 /external（#801）；非保留值已通过命名规则校验
};

/// 契约 rest §2.9.12 请求体解析的失败类别（ADR 0100）：区分「请求无法解释」的形状错误
/// （400 不带 code）与 `strategy_id` 语义非法（400 `invalid_strategy_id`，带 code）。
enum class TdPlaceOrderParseError : std::uint8_t {
    None,               ///< 解析成功，{@link TdPlaceOrderParseResult::input} 有效
    BadRequest,         ///< 字段缺失 / 类型不符 / 取值非法 / 超长 → 400 `bad request`
    InvalidStrategyId,  ///< `strategy_id` 保留值 / 命名规则失败 → 400 `invalid_strategy_id`
};

/// 契约 rest §2.9.12 请求体解析结果：形状错误（`BadRequest`）优先于 `strategy_id` 语义错误
/// （`InvalidStrategyId`）——全部字段校验通过之后才做 `strategy_id` 语义校验。
struct TdPlaceOrderParseResult {
    std::optional<TdPlaceOrderInput> input;  ///< 仅 `error == None` 时有值
    TdPlaceOrderParseError error = TdPlaceOrderParseError::BadRequest;
};

/// 契约 §2.9.3 的 PascalCase 出账方向 → `dztrader::Direction`。
/// 只接受 `Long` / `Short`：`Net` 是持仓侧内部标签、`Unknown` 是回报侧状态，都不能出账
/// （td 网关同样本地拒单，这里提前到 REST 层给出明确 400 而不是写一帧注定被拒的数据）。
std::optional<dztrader::Direction> parse_order_direction(std::string_view text) {
    if (text == "Long") return dztrader::Direction::Long;
    if (text == "Short") return dztrader::Direction::Short;
    return std::nullopt;
}

/// 契约 §2.9.3 的 PascalCase 开平标志 → `dztrader::PositionEffect`。
/// 只接受四个真实开平：`Auto` 与 `Unknown` 不是本端点的合法出账取值。
/// **注意与本注释的上一版区别**：td 网关自 #580 起**支持** AUTO（策略经 `TD_ORDER_REQ` 帧发
/// `Auto` 时由 td 按 AUTO 顺序表解析，ADR 0069）。这里仍拒绝它，是因为**运维态手工单 v1 只出
/// 显式开平**（ADR 0066 的端点范围），不是 td 能力缺失——别据此认为 AUTO 仍是死路径。
std::optional<dztrader::PositionEffect> parse_order_position_effect(std::string_view text) {
    if (text == "Open") return dztrader::PositionEffect::Open;
    if (text == "Close") return dztrader::PositionEffect::Close;
    if (text == "CloseToday") return dztrader::PositionEffect::CloseToday;
    if (text == "CloseYesterday") return dztrader::PositionEffect::CloseYesterday;
    return std::nullopt;
}

/// 字符串字段校验：存在、是 string、非空、≤ `capacity - 1` 字节（`Dz*` 定长数组容量）。
/// **超长一律拒绝，不静默截断**（契约 rest §2.9.12：截断会静默改掉订单归属或合约）。
std::optional<std::string> read_bounded_string(const nlohmann::json& body,
                                               const char* key,
                                               size_t max_bytes) {
    const auto it = body.find(key);
    if (it == body.end() || !it->is_string()) {
        return std::nullopt;
    }
    std::string value = it->get<std::string>();
    if (value.empty() || value.size() > max_bytes) {
        return std::nullopt;
    }
    return value;
}

/// 契约 rest §2.9.12 请求体解析（纯函数，单测直接覆盖）：形状/字段不合法 → 400 `bad request`
/// （不带 code）；`strategy_id` 语义非法 → 400 `invalid_strategy_id`（ADR 0100）。
/// `strategy_id` 选填：缺省 → 保留值
/// `/manual`（`dztrader::platform::STRATEGY_ID_MANUAL`）；显式空串 → 保留值
/// `/external`（`dztrader::platform::STRATEGY_ID_EXTERNAL`，历史空归属行改价重报，#801/#786）；非空值
/// 只允许精确 `/manual` 作为保留值，其余 `/` 开头一律 `InvalidStrategyId`，非保留值必须通过
/// `platform::validate_strategy_id`（1–63 字节 / 字符 / 分段 / Windows 设备名 / 系统保留名）。
/// 大小写匹配与规范化不在这里做（需要进程镜像；见 {@link match_registered_strategy_id}）。
TdPlaceOrderParseResult parse_place_order_body(const nlohmann::json& body) {
    if (!body.is_object()) {
        return {std::nullopt, TdPlaceOrderParseError::BadRequest};
    }
    TdPlaceOrderInput input;
    const auto account_id =
        read_bounded_string(body, "account_id", sizeof(dztrader::AccountId) - 1);
    const auto instrument_id =
        read_bounded_string(body, "instrument_id", sizeof(dztrader::InstrumentId) - 1);
    if (!account_id.has_value() || !instrument_id.has_value()) {
        return {std::nullopt, TdPlaceOrderParseError::BadRequest};
    }
    input.account_id = *account_id;
    input.instrument_id = *instrument_id;

    const auto direction_it = body.find("direction");
    const auto effect_it = body.find("position_effect");
    if (direction_it == body.end() || !direction_it->is_string() || effect_it == body.end() ||
        !effect_it->is_string()) {
        return {std::nullopt, TdPlaceOrderParseError::BadRequest};
    }
    const auto direction = parse_order_direction(direction_it->get<std::string>());
    const auto position_effect = parse_order_position_effect(effect_it->get<std::string>());
    if (!direction.has_value() || !position_effect.has_value()) {
        return {std::nullopt, TdPlaceOrderParseError::BadRequest};
    }
    input.direction = *direction;
    input.position_effect = *position_effect;

    // price：必须是有限数字（NaN / Inf 无法序列化进帧，也不是合法委托价）
    const auto price_it = body.find("price");
    if (price_it == body.end() || !price_it->is_number()) {
        return {std::nullopt, TdPlaceOrderParseError::BadRequest};
    }
    input.price = price_it->get<double>();
    if (!std::isfinite(input.price)) {
        return {std::nullopt, TdPlaceOrderParseError::BadRequest};
    }

    // volume：正整数（0 手与负数手都是废单），且不超过 `dztrader::Volume` 上限。
    // 接受数学意义上的整数（`2` 与 `2.0` 都收，`2.5` 拒）——契约说的是「正整数」，
    // 不是「JSON 整数类型」；按类型拒会让 `2.0` 这种等价写法得到莫名其妙的 400。
    const auto volume_it = body.find("volume");
    if (volume_it == body.end() || !volume_it->is_number()) {
        return {std::nullopt, TdPlaceOrderParseError::BadRequest};
    }
    const double volume_value = volume_it->get<double>();
    if (!std::isfinite(volume_value) || volume_value <= 0.0 ||
        std::floor(volume_value) != volume_value ||
        volume_value > static_cast<double>(std::numeric_limits<dztrader::Volume>::max())) {
        return {std::nullopt, TdPlaceOrderParseError::BadRequest};
    }
    input.volume = static_cast<dztrader::Volume>(volume_value);

    // strategy_id（契约 rest §2.9.12「`strategy_id` 规则」/ ADR 0100）：
    // - **缺省** → 保留值 `/manual`（手工单默认归属）；
    // - **显式空串** → 保留值 `/external`（#801/#786：空串只可能来自 #787 之前落库、无归属
    //   字段的历史行——改价重报原样透传原归属，服务端不得把它回落成手工单）；
    // - **非 string** → 形状错误 400（不带 code）；
    // - **非空手输值**：只允许精确字面 `/manual` 作为保留值（大小写敏感：`/MANUAL` 拒绝）；
    //   其余任何 `/` 开头值（`/external`、`/sync`、`/foo`、`/manual/x`）与未通过共享命名规则的
    //   值（非法字符 / 非法分段 / Windows 设备名 / 系统保留名或前缀 / 超长 >63 字节）→
    //   400 `invalid_strategy_id`（语义错误，不是形状错误）。
    const auto strategy_it = body.find("strategy_id");
    if (strategy_it == body.end()) {
        input.strategy_id = dztrader::platform::STRATEGY_ID_MANUAL;
    } else {
        if (!strategy_it->is_string()) {
            return {std::nullopt, TdPlaceOrderParseError::BadRequest};
        }
        std::string value = strategy_it->get<std::string>();
        if (value.empty()) {
            input.strategy_id = dztrader::platform::STRATEGY_ID_EXTERNAL;
        } else if (value == dztrader::platform::STRATEGY_ID_MANUAL) {
            input.strategy_id = dztrader::platform::STRATEGY_ID_MANUAL;
        } else if (value.front() == '/') {
            return {std::nullopt, TdPlaceOrderParseError::InvalidStrategyId};
        } else if (platform::validate_strategy_id(value).has_value()) {
            return {std::nullopt, TdPlaceOrderParseError::InvalidStrategyId};
        } else {
            input.strategy_id = std::move(value);
        }
    }
    return {std::move(input), TdPlaceOrderParseError::None};
}

/// 契约 rest §2.9.12「大小写匹配与规范化」（ADR 0100 决策 4）：按 ASCII 小写查重键
/// （`platform::strategy_id_lookup_key`，仅 A–Z 折叠）在进程镜像的已注册策略集合中查找，
/// 唯一命中时返回注册表规范 ID（镜像键名）；未命中 / 镜像未装配或不可用 / 非对象 /
/// 多于一个命中均返回 nullopt（调用方保持请求原样）。
/// 只认策略条目（`category=="strategy"`，`platform::is_strategy_process_config` 唯一判据），
/// 非策略进程条目不得参与匹配。**调用方必须先做语法校验**：不得因大小写命中接受非法字符。
std::optional<std::string> match_registered_strategy_id(const ProcessMirror* process_mirror,
                                                        std::string_view requested) {
    if (process_mirror == nullptr) {
        return std::nullopt;
    }
    const auto configs = process_mirror->get_all_process_configs();
    if (!configs.has_value() || !configs->is_object()) {
        return std::nullopt;
    }
    const std::string lookup_key = platform::strategy_id_lookup_key(requested);
    std::optional<std::string> matched;
    for (auto it = configs->begin(); it != configs->end(); ++it) {
        if (!platform::is_strategy_process_config(it.value())) {
            continue;
        }
        if (platform::strategy_id_lookup_key(it.key()) != lookup_key) {
            continue;
        }
        if (matched.has_value()) {
            // 多于一个命中：保持原样（既有全局大小写不敏感唯一性保证此分支不可达）
            return std::nullopt;
        }
        matched = it.key();
    }
    return matched;
}

/// 契约 rest §2.9.13 路径参数 `order_id`：平台委托编号，必须是正整数（值域 `dztrader::OrderId` =
/// int64）。只接受纯十进制数字——符号 / 空白 / 小数 / 前后缀都是「请求无法解释」→ 400；
/// 与 §2.9.12 请求体的校验口径一致（不合法不带 `code`）。
std::optional<dztrader::OrderId> parse_order_id_path(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }
    dztrader::OrderId value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value <= 0) {
        return std::nullopt;
    }
    return value;
}

/// 契约 rest §2.9.18 请求体的解析结果：字段校验通过后的改密参数。
/// 敏感字段（old_password / new_password）只存在于本结构体与待写帧中，不进日志/响应。
struct TdPasswordUpdateInput {
    std::string account_id;     ///< 路径参数（body 中的同名字段忽略）
    std::string password_type;  ///< "U"=登录密码，"A"=资金密码
    std::string old_password;   ///< 敏感
    std::string new_password;   ///< 敏感
    std::string currency_id;    ///< "A" 必填；"U" 恒为空串
};

/// 契约 rest §2.9.18 请求体解析（纯函数，单测直接覆盖）：形状/字段不合法 → nullopt（400）。
/// 容量按 CTP 定长字段：密码非空且 ≤ 40 字节（`TThostFtdcPasswordType[41]`）、币种非空且
/// ≤ 3 字节（`TThostFtdcCurrencyIDType[4]`）；超长一律拒绝，不静默截断。
/// `currency_id` 仅在 `password_type="A"` 时校验并写入（必填 string 非空且 ≤ 3 字节）；
/// `"U"` 时一律忽略（不校验类型/长度，帧内 `currency_id` 恒为空串）。
/// `account_id` 以路径参数为准（body 中的同名字段忽略）；未知字段忽略。
std::optional<TdPasswordUpdateInput> parse_password_update_body(const nlohmann::json& body,
                                                                const std::string& account_id) {
    if (!body.is_object()) {
        return std::nullopt;
    }
    TdPasswordUpdateInput input;
    input.account_id = account_id;

    const auto type_it = body.find("password_type");
    if (type_it == body.end() || !type_it->is_string()) {
        return std::nullopt;
    }
    input.password_type = type_it->get<std::string>();
    if (input.password_type != "U" && input.password_type != "A") {
        return std::nullopt;
    }

    // CTP `TThostFtdcPasswordType[41]` → 非空且 ≤ 40 字节。注意不套用 WebUI 用户口令的
    // 12 位最小长度策略（契约 rest §2.9.18 明确不适用）。
    constexpr size_t kPasswordMaxBytes = 40;
    const auto old_password = read_bounded_string(body, "old_password", kPasswordMaxBytes);
    const auto new_password = read_bounded_string(body, "new_password", kPasswordMaxBytes);
    if (!old_password.has_value() || !new_password.has_value()) {
        return std::nullopt;
    }
    input.old_password = *old_password;
    input.new_password = *new_password;

    if (input.password_type == "A") {
        // CTP `TThostFtdcCurrencyIDType[4]` → 非空且 ≤ 3 字节（资金密码改密必须传币种）。
        constexpr size_t kCurrencyMaxBytes = 3;
        const auto currency_id = read_bounded_string(body, "currency_id", kCurrencyMaxBytes);
        if (!currency_id.has_value()) {
            return std::nullopt;
        }
        input.currency_id = *currency_id;
    } else {
        input.currency_id.clear();
    }
    return input;
}

/// 契约 rest §2.9.19 请求体的解析结果：字段校验通过后的转账参数。
/// 敏感字段（bank_password / future_password）只存在于本结构体与待写帧中，不进日志/响应。
struct TdTransferInput {
    std::string account_id;       ///< 路径参数（body 中的同名字段忽略）
    std::string trade_code;       ///< "202001"=入金，"202002"=出金
    double amount = 0.0;          ///< 有限、> 0、最多两位小数
    std::string bank_id;          ///< 非空且 ≤ 3 字节
    std::string bank_account;     ///< 非空且 ≤ 40 字节
    std::string bank_password;    ///< 敏感，非空且 ≤ 40 字节
    std::string future_password;  ///< 敏感，非空且 ≤ 40 字节
    std::string currency_id;      ///< 缺省 "CNY"，给出时非空且 ≤ 3 字节
    int32_t cust_type = 0;        ///< 0=个人，1=机构（缺省 0）
};

/// 契约 rest §2.9.19 请求体解析（纯函数，单测直接覆盖）：形状/字段不合法 → nullopt（400）。
/// 容量按 CTP 定长字段：bank_id ≤ 3（`TThostFtdcBankIDType[4]`）、bank_account /
/// bank_password / future_password ≤ 40、currency_id ≤ 3（`TThostFtdcCurrencyIDType[4]`）；
/// 超长一律拒绝，不静默截断。`amount` 必须为有限数字、> 0 且最多两位小数（不截断/不舍入）。
/// `account_id` 以路径参数为准（body 中的同名字段忽略）；未知字段忽略。
std::optional<TdTransferInput> parse_transfer_body(const nlohmann::json& body,
                                                   const std::string& account_id) {
    if (!body.is_object()) {
        return std::nullopt;
    }
    TdTransferInput input;
    input.account_id = account_id;

    // direction：必填 string，"in"/"out" 映射到 CTP trade_code；其它值 400。
    const auto direction_it = body.find("direction");
    if (direction_it == body.end() || !direction_it->is_string()) {
        return std::nullopt;
    }
    const auto direction = direction_it->get<std::string>();
    if (direction == "in") {
        input.trade_code = "202001";
    } else if (direction == "out") {
        input.trade_code = "202002";
    } else {
        return std::nullopt;
    }

    // amount：必填 number（非 bool/非 string），有限且 > 0，最多两位小数。
    const auto amount_it = body.find("amount");
    if (amount_it == body.end() || !amount_it->is_number()) {
        return std::nullopt;
    }
    input.amount = amount_it->get<double>();
    if (!std::isfinite(input.amount) || input.amount <= 0.0) {
        return std::nullopt;
    }
    const double cents = input.amount * 100.0;
    if (!std::isfinite(cents) || std::fabs(cents - std::round(cents)) > 1e-9) {
        return std::nullopt;
    }

    constexpr size_t kBankIdMaxBytes = 3;
    constexpr size_t kBankAccountMaxBytes = 40;
    constexpr size_t kPasswordMaxBytes = 40;
    constexpr size_t kCurrencyMaxBytes = 3;
    const auto bank_id = read_bounded_string(body, "bank_id", kBankIdMaxBytes);
    const auto bank_account = read_bounded_string(body, "bank_account", kBankAccountMaxBytes);
    const auto bank_password = read_bounded_string(body, "bank_password", kPasswordMaxBytes);
    const auto future_password = read_bounded_string(body, "future_password", kPasswordMaxBytes);
    if (!bank_id.has_value() || !bank_account.has_value() || !bank_password.has_value() ||
        !future_password.has_value()) {
        return std::nullopt;
    }
    input.bank_id = *bank_id;
    input.bank_account = *bank_account;
    input.bank_password = *bank_password;
    input.future_password = *future_password;

    // currency_id：可选，缺省 "CNY"；给出时必须非空 string 且 ≤ 3 字节。
    const auto currency_it = body.find("currency_id");
    if (currency_it == body.end()) {
        input.currency_id = "CNY";
    } else {
        const auto currency_id = read_bounded_string(body, "currency_id", kCurrencyMaxBytes);
        if (!currency_id.has_value()) {
            return std::nullopt;
        }
        input.currency_id = *currency_id;
    }

    // cust_type：可选 JSON 整数，缺省 0，仅 0（个人）/ 1（机构）。
    const auto cust_type_it = body.find("cust_type");
    if (cust_type_it != body.end()) {
        if (!cust_type_it->is_number_integer()) {
            return std::nullopt;
        }
        if (cust_type_it->is_number_unsigned()) {
            const auto value = cust_type_it->get<uint64_t>();
            if (value > 1U) {
                return std::nullopt;
            }
            input.cust_type = static_cast<int32_t>(value);
        } else {
            const auto value = cust_type_it->get<int64_t>();
            if (value != 0 && value != 1) {
                return std::nullopt;
            }
            input.cust_type = static_cast<int32_t>(value);
        }
    }
    return input;
}

/// 契约 rest §2.9.21 请求体的解析结果：字段校验通过后的银行余额查询参数。
/// 敏感字段（bank_password / future_password）只存在于本结构体与待写帧中，不进日志/响应。
struct TdBankBalanceInput {
    std::string account_id;       ///< 路径参数（body 中的同名字段忽略）
    std::string bank_id;          ///< 非空且 ≤ 3 字节
    std::string bank_account;     ///< 非空且 ≤ 40 字节
    std::string bank_password;    ///< 敏感，非空且 ≤ 40 字节
    std::string future_password;  ///< 敏感，非空且 ≤ 40 字节
    std::string currency_id;      ///< 缺省 "CNY"，给出时非空且 ≤ 3 字节
    int32_t cust_type = 0;        ///< 0=个人，1=机构（缺省 0）
};

/// 契约 rest §2.9.21 请求体解析（纯函数，单测直接覆盖）：形状/字段不合法 → nullopt（400）。
/// 容量按 CTP 定长字段：bank_id ≤ 3（`TThostFtdcBankIDType[4]`）、bank_account /
/// bank_password / future_password ≤ 40、currency_id ≤ 3（`TThostFtdcCurrencyIDType[4]`）；
/// 超长一律拒绝，不静默截断。`account_id` 以路径参数为准（body 中的同名字段忽略）；
/// 未知字段（含 request_id / 金额 / 方向）忽略；`currency_id` 缺省 "CNY"、`cust_type`
/// 缺省 0（仅 0/1 的 JSON 整数）。错误文案与日志不回显字段值/密码。
std::optional<TdBankBalanceInput> parse_bank_balance_body(const nlohmann::json& body,
                                                          const std::string& account_id) {
    if (!body.is_object()) {
        return std::nullopt;
    }
    TdBankBalanceInput input;
    input.account_id = account_id;

    constexpr size_t kBankIdMaxBytes = 3;
    constexpr size_t kBankAccountMaxBytes = 40;
    constexpr size_t kPasswordMaxBytes = 40;
    constexpr size_t kCurrencyMaxBytes = 3;
    const auto bank_id = read_bounded_string(body, "bank_id", kBankIdMaxBytes);
    const auto bank_account = read_bounded_string(body, "bank_account", kBankAccountMaxBytes);
    const auto bank_password = read_bounded_string(body, "bank_password", kPasswordMaxBytes);
    const auto future_password = read_bounded_string(body, "future_password", kPasswordMaxBytes);
    if (!bank_id.has_value() || !bank_account.has_value() || !bank_password.has_value() ||
        !future_password.has_value()) {
        return std::nullopt;
    }
    input.bank_id = *bank_id;
    input.bank_account = *bank_account;
    input.bank_password = *bank_password;
    input.future_password = *future_password;

    // currency_id：可选，缺省 "CNY"；给出时必须非空 string 且 ≤ 3 字节。
    const auto currency_it = body.find("currency_id");
    if (currency_it == body.end()) {
        input.currency_id = "CNY";
    } else {
        const auto currency_id = read_bounded_string(body, "currency_id", kCurrencyMaxBytes);
        if (!currency_id.has_value()) {
            return std::nullopt;
        }
        input.currency_id = *currency_id;
    }

    // cust_type：可选 JSON 整数，缺省 0，仅 0（个人）/ 1（机构）。
    const auto cust_type_it = body.find("cust_type");
    if (cust_type_it != body.end()) {
        if (!cust_type_it->is_number_integer()) {
            return std::nullopt;
        }
        if (cust_type_it->is_number_unsigned()) {
            const auto value = cust_type_it->get<uint64_t>();
            if (value > 1U) {
                return std::nullopt;
            }
            input.cust_type = static_cast<int32_t>(value);
        } else {
            const auto value = cust_type_it->get<int64_t>();
            if (value != 0 && value != 1) {
                return std::nullopt;
            }
            input.cust_type = static_cast<int32_t>(value);
        }
    }
    return input;
}

// ===== 结算单归档端点（#739）：只读 `settlement_statements` 的实现 =====

/// `GET /api/td/settlement_statements` 的读库结局（三态互斥）：命中 = `content` 有值；
/// 无记录 = 两者皆空；交易库不可读 = `reason` 非空。
struct TdSettlementStatementRead {
    std::optional<std::string> content;  ///< 命中：结算单原文（UTF-8）
    const char* reason = nullptr;        ///< 非空 = 交易库不可读（§2.9.8 原因码）
};

/// 结算单归档查询 SQL：`date` 列是 TEXT "YYYYMMDD"，字典序 = 时间序（与 history/* 同一假设）。
/// 两条 SQL 的账户 / 日期全部参数绑定，**不拼接**任何请求文本。
constexpr const char* kSettlementStatementDatedSql =
    "SELECT content FROM settlement_statements WHERE account_id = ? AND date = ? LIMIT 1";
constexpr const char* kSettlementStatementLatestSql =
    "SELECT content FROM settlement_statements WHERE account_id = ?"
    " ORDER BY date DESC LIMIT 1";

/// 读一条结算单原文（#739；`settlement_statements` 由 td 归档侧写入，本端点是纯读）。
///
/// 降级与其它交易库读端点同源（`TdReadConnection` + §2.9.8 原因码）：库不存在 / 版本不符 /
/// 打开失败 / 等锁 → `reason` 非空，调用方回 200 降级体；查询期失败按
/// `td_sqlite_error_reason` 归码，不返回值伪装成「无记录」。
///
/// @param trade_db_path 交易库路径提供者（空 = 库不可用；与 history/* 共用
///        `TdOrdersQuery::db_paths().trade` 同一来源）
/// @param account_id 已校验非空的账户
/// @param date 已校验的交易日；`nullopt` = 缺省（该账户最近有记录的一日）
/// @param busy_timeout_ms 只读连接等锁上限（契约 rest §2.9：200ms）
TdSettlementStatementRead td_read_settlement_statement(
    const std::function<std::string()>& trade_db_path,
    const std::string& account_id,
    const std::optional<std::string>& date,
    int busy_timeout_ms) {
    TdSettlementStatementRead result;
    const std::string db_path = trade_db_path ? trade_db_path() : std::string();
    const TdReadConnection conn = TdReadConnection::open(db_path, busy_timeout_ms);
    if (!conn.connected()) {
        result.reason = conn.reason();
        return result;
    }
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        date.has_value() ? kSettlementStatementDatedSql : kSettlementStatementLatestSql;
    if (sqlite3_prepare_v2(conn.handle(), sql, -1, &stmt, nullptr) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(conn.handle());
        SPDLOG_WARN("td settlement statement query prepare failed | error=\"{}\"",
                    sqlite3_errmsg(conn.handle()));
        sqlite3_finalize(stmt);
        result.reason = td_sqlite_error_reason(code);
        return result;
    }
    sqlite3_bind_text(stmt, 1, account_id.c_str(), -1, SQLITE_TRANSIENT);
    if (date.has_value()) {
        sqlite3_bind_text(stmt, 2, date->c_str(), -1, SQLITE_TRANSIENT);
    }
    const int step = sqlite3_step(stmt);
    if (step == SQLITE_ROW) {
        result.content = td_column_text(stmt, 0);
    }
    sqlite3_finalize(stmt);
    if (step != SQLITE_ROW && step != SQLITE_DONE) {
        const int code = sqlite3_extended_errcode(conn.handle());
        SPDLOG_WARN("td settlement statement query step failed | error=\"{}\"",
                    sqlite3_errmsg(conn.handle()));
        result.reason = td_sqlite_error_reason(code);
    }
    return result;
}

}  // namespace

bool TdCtrl::write_channel_ready() const {
    // §2.9.11 写通道可用性的唯一谓词：装配（非空）与就绪（底层 writer 已打开）缺一不可。
    return shm_writer_ != nullptr && shm_writer_->is_ready();
}

std::vector<std::string> TdCtrl::dashboard_account_scope() const {
    // #792 / ADR 0079 Amend：持仓/资金的实时账户范围 = 交易账户页的账户范围
    // （账户注册表 ∪ 各网关配置镜像，再与已注册的交易网关进程求交）。不看启用状态、不看
    // 会话状态、不看进程是否运行——已登出 / 网关进程未运行的账户照样在范围内。
    //
    // 求交**不在请求路径上重做**：`main` 在 `RTN_PROCESS_CONFIG` 全量帧到达时已把注册表
    // 投影 `prune_gateways_not_in(dztd_*)`（契约 td-config §5），端点读到的投影就是求交后的
    // 结果。两处各判一次「网关是否已注册」= 同一事实两份定义（AGENTS §三.4），且两份的来源
    // （进程配置全量 map vs 进程镜像条目）在启动窗口里会给出不同答案。
    //
    // 范围单点在 `td_account_scope.h` 的 `td_dashboard_account_scope`（后台评估的持仓匹配
    // 同用一处）；注册表不可用时回退在线（Ready）集合（注册表不可信时空投影不能宣告
    // 「没有账户」）。信封 online_accounts 与委托/成交/统计仍走在线口径。
    // 已知限制：启动窗口里注册表可能先从 platform.db 恢复出「已移除网关」的条目，首个
    // `RTN_PROCESS_CONFIG` 全量帧 prune 并广播 `data_changed{td}` 后收敛（ADR 0079 Amend）；
    // 该窗口内交易账户页仍在等进程配置快照（展示加载态），因此不出现「一页有账户、一页没有」
    // 的稳态分歧。
    return td_dashboard_account_scope(registry_.get(), domain_->online_accounts());
}

drogon::HttpResponsePtr TdCtrl::account_online_guard_error_response(TdAccountOnlineGuard guard,
                                                                    std::string_view action,
                                                                    const std::string& account_id) {
    const auto err = td_account_online_guard_error(guard);
    if (!err.has_value()) {
        return nullptr;
    }
    // 写通道不可用是基础设施故障（ERROR），其余是客户端可修正的预检拒绝（WARN）。
    if (guard == TdAccountOnlineGuard::ChannelUnavailable) {
        SPDLOG_ERROR("{}: shm writer not available | account={}", action, account_id);
    } else {
        SPDLOG_WARN("{} | account={} reason=\"{}\"", action, account_id, err->error);
    }
    return err->code.empty()
               ? error_response(err->status, std::string(err->error))
               : error_with_code(err->status, std::string(err->error), std::string(err->code));
}

drogon::HttpResponsePtr TdCtrl::check_account_online(std::string_view account_id,
                                                     std::string_view action) {
    // 前置：domain_ 非空（三个调用点都在装配判空之后调用）。
    const auto online = domain_->online_accounts();
    const bool account_online = std::find(online.begin(), online.end(), account_id) != online.end();
    const auto guard = evaluate_td_account_online_guard(
        registry_.get(), process_mirror_.get(), account_id, account_online, write_channel_ready());
    return account_online_guard_error_response(guard, action, std::string(account_id));
}

void TdCtrl::get_orders(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    // 认证由 JWT advice 处理；读端点全部已认证用户可读全部账户（契约 rest §2.9.1）。
    if (!orders_ || !domain_) {
        // 装配缺失（测试/异常装配）：按降级而非 5xx，避免把配置问题当服务器故障
        // （契约 rest §2.9.8：读端点不上 5xx）。
        SPDLOG_WARN("td orders query not wired");
        callback(json_response(drogon::k200OK, td_degraded_body(kTdReasonQueryFailed)));
        return;
    }
    const auto parsed = TdOrdersQuery::parse(
        [&req](std::string_view key) { return req->getParameter(std::string(key)); });
    if (!parsed.has_value()) {
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    auto body =
        orders_->execute(*parsed, domain_->online_accounts(), domain_->current_trading_day());
    if (!body.has_value()) {
        // 游标非法 / 作用域不符（契约 rest §2.9.2）：必须从首页重拉，属请求错误不是降级。
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    callback(json_response(drogon::k200OK, *body));
}

void TdCtrl::get_trades(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    // 认证由 JWT advice 处理；读端点全部已认证用户可读全部账户（契约 rest §2.9.1）。
    // 与 get_orders 完全同构：参数解析/游标作用域/降级语义的唯一真相源是契约 §2.9，
    // 此处不另写规则。
    if (!trades_ || !domain_) {
        // 装配缺失（测试/异常装配）：按降级而非 5xx，避免把配置问题当服务器故障
        // （契约 rest §2.9.8：读端点不上 5xx）。
        SPDLOG_WARN("td trades query not wired");
        callback(json_response(drogon::k200OK, td_degraded_body(kTdReasonQueryFailed)));
        return;
    }
    const auto parsed = TdTradesQuery::parse(
        [&req](std::string_view key) { return req->getParameter(std::string(key)); });
    if (!parsed.has_value()) {
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    auto body =
        trades_->execute(*parsed, domain_->online_accounts(), domain_->current_trading_day());
    if (!body.has_value()) {
        // 游标非法 / 作用域不符（契约 rest §2.9.2）：必须从首页重拉，属请求错误不是降级。
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    callback(json_response(drogon::k200OK, *body));
}

void TdCtrl::get_transfers(const drogon::HttpRequestPtr& req,
                           std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    // 认证由 JWT advice 处理；读端点全部已认证用户可读全部账户（契约 rest §2.9.1/§2.9.20）。
    // 与 get_trades 同构：参数解析/游标作用域/降级语义的唯一真相源是契约 §2.9，
    // 此处不另写规则。差异：accounts 缺省 = 全部账户（不与在线集合求交）。
    if (!transfers_ || !domain_) {
        // 装配缺失（测试/异常装配）：按降级而非 5xx，避免把配置问题当服务器故障
        // （契约 rest §2.9.8：读端点不上 5xx）。
        SPDLOG_WARN("td transfers query not wired");
        callback(json_response(drogon::k200OK, td_degraded_body(kTdReasonQueryFailed)));
        return;
    }
    const auto parsed = TdTransfersQuery::parse(
        [&req](std::string_view key) { return req->getParameter(std::string(key)); });
    if (!parsed.has_value()) {
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    auto body =
        transfers_->execute(*parsed, domain_->online_accounts(), domain_->current_trading_day());
    if (!body.has_value()) {
        // 游标非法 / 作用域不符（契约 rest §2.9.2/§2.9.20）：必须从首页重拉，属请求错误
        // 不是降级。
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    callback(json_response(drogon::k200OK, *body));
}

void TdCtrl::get_positions(const drogon::HttpRequestPtr& req,
                           std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    // 认证由 JWT advice 处理；读端点全部已认证用户可读全部账户（契约 rest §2.9.1）。
    // 与 get_orders 同构（参数解析/游标作用域/降级语义的唯一真相源是契约 §2.9），
    // 差异只在查询对象与账户范围：持仓/资金的实时范围 = 仪表盘账户范围（#792：与交易
    // 账户页同源，见 dashboard_account_scope；委托/成交/统计仍为在线口径），持仓的锚点日
    // 由 TdPositionsQuery 自己从库里取（ADR 0046）。
    if (!positions_ || !domain_) {
        // 装配缺失（测试/异常装配）：按降级而非 5xx，避免把配置问题当服务器故障
        // （契约 rest §2.9.8：读端点不上 5xx）。
        SPDLOG_WARN("td positions query not wired");
        callback(json_response(drogon::k200OK, td_degraded_body(kTdReasonQueryFailed)));
        return;
    }
    const auto parsed = TdPositionsQuery::parse(
        [&req](std::string_view key) { return req->getParameter(std::string(key)); });
    if (!parsed.has_value()) {
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    // 账户范围 = 仪表盘账户范围（#792：与交易账户页同源，含已登出 / 网关进程未运行的
    // 账户）；信封 online_accounts 仍由查询对象填 Ready 集合（契约 §2.9.2 字段语义不变）。
    auto body = positions_->execute(*parsed, dashboard_account_scope(), domain_->online_accounts(),
                                    domain_->current_trading_day());
    if (!body.has_value()) {
        // 游标非法 / 作用域不符（契约 rest §2.9.2）：必须从首页重拉，属请求错误不是降级。
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    callback(json_response(drogon::k200OK, *body));
}

void TdCtrl::get_trading_accounts(const drogon::HttpRequestPtr& req,
                                  std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    // 认证由 JWT advice 处理；读端点全部已认证用户可读全部账户（契约 rest §2.9.1）。
    // 与持仓端点同型（唯一真相源是契约 §2.9），差异只在查询对象：资金**不分页**，
    // `limit`/`cursor` 被忽略（契约 §2.9.2），只有非法 `date` 是请求错误（400）。
    // 账户范围与持仓同源 = 仪表盘账户范围（#792）。
    if (!trading_accounts_ || !domain_) {
        // 装配缺失（测试/异常装配）：按降级而非 5xx，避免把配置问题当服务器故障
        // （契约 rest §2.9.8：读端点不上 5xx）。
        SPDLOG_WARN("td trading accounts query not wired");
        callback(json_response(drogon::k200OK, td_degraded_body(kTdReasonQueryFailed)));
        return;
    }
    const auto params = TdTradingAccountsQuery::parse(
        [&req](std::string_view key) { return req->getParameter(std::string(key)); });
    if (!params.has_value()) {
        // 非法 `date`（契约 rest §2.9.2）：与 limit/cursor 同档的请求错误。
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    callback(json_response(
        drogon::k200OK,
        trading_accounts_->execute(*params, dashboard_account_scope(), domain_->online_accounts(),
                                   domain_->current_trading_day())));
}

void TdCtrl::get_stats(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    // 认证由 JWT advice 处理；读端点全部已认证用户可读（契约 rest §2.9.1）。
    // 契约 rest §2.9.5：stats 口径固定为「全部在线账户 + 当前交易日」，**不接受 accounts
    // 过滤**，也没有 limit/cursor——因此本端点**忽略全部 query 参数**，不做任何校验
    // （传了也不 400）。req 只用于保持 handler 签名；显式标记未使用。
    (void)req;
    if (!domain_) {
        // 装配缺失（测试/异常装配）：按未就绪降级而非 5xx（契约 rest §2.9.8 精神）。
        SPDLOG_WARN("td stats domain not wired");
        callback(json_response(drogon::k200OK, td_degraded_body(kTdReasonNotReady)));
        return;
    }
    callback(json_response(drogon::k200OK, domain_->stats_body()));
}

// 契约 rest §2.9.14：合规统计（#585 / ADR 0070 决策 3）。
void TdCtrl::get_risk_stats(const drogon::HttpRequestPtr& req,
                            std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    // 认证由 JWT advice 处理；读端点全部已认证用户可读（契约 rest §2.9.1）。
    // 本端点忽略全部 query 参数（与 §2.9.5 同口径：口径固定为在线账户 + 当前交易日）。
    (void)req;
    if (!domain_ || !status_domain_) {
        // 装配缺失：按未就绪降级而非 5xx（契约 rest §2.9.8 精神）。
        SPDLOG_WARN("td risk stats not wired | domain={} status_domain={}", domain_ != nullptr,
                    status_domain_ != nullptr);
        callback(json_response(drogon::k200OK, td_degraded_body(kTdReasonNotReady)));
        return;
    }

    static constexpr std::array<const char*, 5> kCounterKeys = {
        "order_count", "cancel_count", "duplicate_open_count", "duplicate_close_count",
        "duplicate_cancel_count"};
    const std::vector<std::string> online = domain_->online_accounts();
    const std::optional<std::string> trading_day = domain_->current_trading_day();
    nlohmann::json accounts = nlohmann::json::array();
    std::array<std::int64_t, kCounterKeys.size()> totals{};

    for (const std::string& account_id : online) {
        const std::optional<nlohmann::json> status = status_domain_->latest_status(account_id);
        if (!status.has_value()) {
            continue;  // 从未收到状态帧：不用 0 冒充数据（前端显示占位）
        }
        // 状态帧的 `date` 是**会话交易日**（契约 td-status §2.1）：与当前交易日不一致 =
        // 上一交易日的残留帧，不能当今天的计数展示。类型不是 string 的帧按「读不懂」跳过
        // （读端点不得因坏帧 5xx，契约 rest §2.9.8 精神；不用 value() —— 键存在但类型不符时
        // 它会抛 type_error）。
        const auto date = status->find("date");
        if (date == status->end() || !date->is_string()) {
            continue;
        }
        if (!trading_day.has_value() || date->get<std::string>() != *trading_day) {
            continue;
        }
        const auto ext = status->find("ext");
        if (ext == status->end() || !ext->is_object()) {
            continue;
        }
        const auto compliance = ext->find("compliance");
        if (compliance == ext->end() || !compliance->is_object()) {
            continue;  // 老网关（无 #585 计数器）：不伪造 0
        }
        nlohmann::json item = {{"account_id", account_id}};
        for (std::size_t i = 0; i < kCounterKeys.size(); ++i) {
            const auto value = compliance->find(kCounterKeys[i]);
            // 字段缺失 / 类型不符按 0 处理（前向兼容：新老网关混跑时新增字段可能缺失），
            // 但整个 compliance 对象缺失时上面已经跳过——「没有数据」与「数据是 0」可区分。
            const std::int64_t count = (value != compliance->end() && value->is_number_integer())
                                           ? value->get<std::int64_t>()
                                           : 0;
            item[kCounterKeys[i]] = count;
            totals[i] += count;
        }
        accounts.push_back(std::move(item));
    }

    nlohmann::json totals_json = nlohmann::json::object();
    for (std::size_t i = 0; i < kCounterKeys.size(); ++i) {
        totals_json[kCounterKeys[i]] = totals[i];
    }
    callback(json_response(drogon::k200OK,
                           {{"available", true},
                            {"trading_day", trading_day.has_value() ? nlohmann::json(*trading_day)
                                                                    : nlohmann::json(nullptr)},
                            {"online_accounts", online},
                            {"accounts", std::move(accounts)},
                            {"totals", std::move(totals_json)}}));
}

// 契约 rest §2.9.16：历史直查辅助端点——有数据的交易日列表（降序）。
void TdCtrl::get_history_days(const drogon::HttpRequestPtr& req,
                              std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    // 认证由 JWT advice 处理；任意已认证用户可读（契约 rest §2.9.1/§2.9.16）。
    // 无参数：本端点忽略全部 query 参数（传了也不 400）。req 只用于保持 handler 签名。
    (void)req;
    if (!orders_) {
        // 交易库路径来源来自委托查询对象（`TdOrdersQuery::db_paths()`）：未装配 → 降级而非
        // 5xx（契约 rest §2.9.8 精神）。
        SPDLOG_WARN("td history days query not wired");
        callback(json_response(drogon::k200OK, td_degraded_body(kTdReasonQueryFailed)));
        return;
    }
    const std::optional<std::string> trading_day =
        domain_ ? domain_->current_trading_day() : std::nullopt;
    callback(json_response(drogon::k200OK,
                           td_history_days_body(orders_->db_paths().trade, trading_day)));
}

// 契约 rest §2.9.16：历史直查辅助端点——交易库中出现过的账户（升序，带 deleted/展示名）。
void TdCtrl::get_history_accounts(const drogon::HttpRequestPtr& req,
                                  std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    // 认证由 JWT advice 处理；任意已认证用户可读（契约 rest §2.9.1/§2.9.16）。
    // 无参数：忽略全部 query 参数；降级语义见 `td_history_accounts_body`。
    (void)req;
    if (!orders_) {
        SPDLOG_WARN("td history accounts query not wired");
        callback(json_response(drogon::k200OK, td_degraded_body(kTdReasonQueryFailed)));
        return;
    }
    callback(json_response(drogon::k200OK,
                           td_history_accounts_body(orders_->db_paths().trade, registry_.get())));
}

// #739：结算单归档原文（纯文本响应；契约 rest §2.9.17）。
void TdCtrl::get_settlement_statements(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    // 认证由 JWT advice 处理；读端点全部已认证用户可读（契约 rest §2.9.1）。
    if (!orders_) {
        // 交易库路径来源来自委托查询对象（与 history/* 同款）：未装配 → 降级而非 5xx
        // （契约 rest §2.9.8 精神）。
        SPDLOG_WARN("td settlement statements query not wired");
        callback(json_response(drogon::k200OK, td_degraded_body(kTdReasonQueryFailed)));
        return;
    }
    // 参数（#739 端点契约）：`account_id` 必填非空；`date` 可选，空串等价缺省，非空必须是
    // 合法 8 位日历日。日期校验复用列表端点的唯一实现（`td_parse_date_param`），不新造一套。
    const std::string account_id = req->getParameter("account_id");
    if (account_id.empty()) {
        SPDLOG_WARN("td settlement statements rejected: missing account id");
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    std::optional<std::string> date;
    if (!td_parse_date_param(req->getParameter("date"), &date)) {
        SPDLOG_WARN("td settlement statements rejected: bad date | account={}", account_id);
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    TdSettlementStatementRead read = td_read_settlement_statement(
        orders_->db_paths().trade, account_id, date, kTdReadBusyTimeoutMs);
    if (read.reason != nullptr) {
        // 交易库不可读：200 + 降级体（只有 available/reason 两键，契约 rest §2.9.8），
        // 不返回 5xx、不阻塞 IO 线程。
        SPDLOG_WARN("td settlement statements degraded | account={} reason=\"{}\"", account_id,
                    read.reason);
        callback(json_response(drogon::k200OK, td_degraded_body(read.reason)));
        return;
    }
    if (!read.content.has_value()) {
        // 库可读但没有归档行：404（「没有记录」与「库读不了」必须可区分，不能降级成 200）。
        callback(error_response(drogon::k404NotFound, "not found"));
        return;
    }
    auto resp = drogon::HttpResponse::newHttpResponse();
    // 原文是 UTF-8（会话侧已 GBK→UTF8 并拼接分片）：显式带 charset 的纯文本，不 JSON 包装、
    // 不做任何解析/结构化（#739 端点契约）。
    resp->setContentTypeString("text/plain; charset=utf-8");
    resp->setBody(std::move(*read.content));
    callback(resp);
}

// 契约 rest §2.9.11：资金手动刷新（写端点，fire-and-forget）。
void TdCtrl::refresh_trading_account(const drogon::HttpRequestPtr& req,
                                     std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                     const std::string& account_id) {
    // 认证由 JWT advice 处理；本端点权限 = 任意已认证用户（与资金读端点一致，非 admin）。
    (void)req;
    if (!domain_) {
        // 装配故障（非客户端可修正）：503，不冒充「账户离线」。
        SPDLOG_ERROR("td refresh trading account rejected: td domain not wired | account={}",
                     account_id);
        callback(error_response(drogon::k503ServiceUnavailable, "td domain unavailable"));
        return;
    }
    // 预检 2–5（§2.9.11）：账户在线守卫。唯一实现在 td_session_guard.h；调用与错误回应同样
    // 只有一份（check_account_online），与手工下单 / 手工撤单端点共用。
    if (auto err = check_account_online(account_id, "td refresh trading account rejected");
        err != nullptr) {
        callback(err);
        return;
    }
    if (!shm_writer_->write_td_refresh_req(account_id, /*request_id=*/0)) {
        SPDLOG_ERROR("td refresh trading account dispatch failed | account={}", account_id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    SPDLOG_INFO("td refresh trading account dispatched | account={}", account_id);
    callback(json_response(drogon::k200OK, nlohmann::json{{"ok", true}}));
}

// 契约 rest §2.9.11：资金批量手动刷新（写端点，fire-and-forget，全部在线账户）。
void TdCtrl::refresh_all_trading_accounts(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    // 认证由 JWT advice 处理；本端点权限 = 任意已认证用户（与单账户刷新一致，非 admin）。
    // 无路径/请求体参数：req 只用于保持 handler 签名。
    (void)req;
    if (!domain_) {
        // 装配故障（非客户端可修正）：503，不冒充「在线集合为空」的正常 200。
        SPDLOG_ERROR("td refresh all trading accounts rejected: td domain not wired");
        callback(error_response(drogon::k503ServiceUnavailable, "td domain unavailable"));
        return;
    }
    if (!write_channel_ready()) {
        // 写通道不可用（未装配，或已装配但底层未就绪）→ 503：错误体复用 §2.9.11 写通道
        // 不可用的唯一映射（与单账户入口经在线守卫的 `ChannelUnavailable` 同源），不降级为
        // 「一帧不写但 200」。
        const auto channel_error =
            td_account_online_guard_error(TdAccountOnlineGuard::ChannelUnavailable);
        SPDLOG_ERROR("td refresh all trading accounts rejected: shm writer not available");
        callback(error_response(channel_error->status, std::string(channel_error->error)));
        return;
    }
    // 写帧对象 = dzweb 在线（Ready）集合（契约 §2.9.11 全部账户入口预检 2）：在线即代表网关
    // 会话存在，因此**不做**注册表解析与网关 Running 预检；离线账户不写帧、不报错。
    const auto online = domain_->online_accounts();
    int requested = 0;
    int failed = 0;
    for (const auto& account_id : online) {
        if (shm_writer_->write_td_refresh_req(account_id, /*request_id=*/0)) {
            ++requested;
        } else {
            // 契约 §2.9.11：部分失败仍写其余帧，并对每个失败账户记 WARN。
            ++failed;
            SPDLOG_WARN("td refresh all trading accounts dispatch failed | account={}", account_id);
        }
    }
    // skipped = 已配置（账户注册表，契约 §2.9.9）但当前不在线的账户数。注册表未装配 /
    // 降级时无法知道「配置了哪些账户」，按契约 §2.9.11 响应节记为 0（不猜测）。
    int skipped = 0;
    if (registry_ != nullptr && registry_->available()) {
        for (const auto& account_id : registry_->account_ids()) {
            if (std::find(online.begin(), online.end(), account_id) == online.end()) {
                ++skipped;
            }
        }
    } else {
        SPDLOG_WARN(
            "td refresh all trading accounts skipped count unavailable: registry not ready");
    }
    // 写通道就绪时的真·写帧失败防御分支：在线集合非空但全部写帧失败 → 503 `shm write
    // failed`（一帧也没生效，契约 §2.9.11 全部账户入口预检 3 的另一半）。未就绪已在上面
    // 拦掉，因此正常路径几乎不可达，保留以防 writer 在就绪检查与写帧之间失效。防御分支：
    // 就绪通道上的写帧失败在单测里不可确定性构造，故本分支无用例覆盖，行为由契约 §2.9.11
    // 规定。在线集合为空是正常状态（没有要刷新的账户）→ 200 requested:0。
    if (!online.empty() && requested == 0) {
        SPDLOG_ERROR("td refresh all trading accounts dispatch failed | online={}", online.size());
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    nlohmann::json body{{"ok", true}, {"requested", requested}, {"skipped", skipped}};
    // `failed` 只在部分写帧失败时出现（全部成功不带该键，契约 §2.9.11 响应节）。防御分支：
    // `write_td_refresh_req` 非虚、就绪通道上的写帧失败在单测里不可确定性构造，故
    // 「部分失败 200+failed」无用例覆盖，行为由契约 §2.9.11 规定。
    if (failed > 0) {
        body["failed"] = failed;
    }
    SPDLOG_INFO("td refresh all trading accounts dispatched | requested={} skipped={} failed={}",
                requested, skipped, failed);
    callback(json_response(drogon::k200OK, body));
}

// 契约 rest §2.9.12：手工下单（写端点，fire-and-forget，仅 admin）。
void TdCtrl::place_order(const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    // 预检 1：admin（契约 rest §2.9.12；动用真实资金，仅管理员）。code 用契约登记的
    // admin_required，不用其它端点的遗留形态（rest §1 明确新代码不得以它们为先例）。
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    // 预检 2：请求体形状与字段校验（契约 rest §2.9.12 字段表）。形状错误 → 400 不带 code：
    // 这是「请求无法解释」；`strategy_id` 语义非法 → 400 `invalid_strategy_id`（ADR 0100，
    // 与 `POST /api/strategies` 同码同规则）。两类都在账户在线守卫之前拒绝：不写帧、不消耗
    // `order_id`。
    const auto parsed = parse_place_order_body(body);
    if (parsed.error == TdPlaceOrderParseError::InvalidStrategyId) {
        SPDLOG_WARN("td place order rejected: invalid strategy id");
        callback(
            error_with_code(drogon::k400BadRequest, "invalid strategy id", "invalid_strategy_id"));
        return;
    }
    if (parsed.error != TdPlaceOrderParseError::None || !parsed.input.has_value()) {
        SPDLOG_WARN("td place order rejected: bad request body");
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    // 大小写规范化（契约 rest §2.9.12「大小写匹配与规范化」/ ADR 0100 决策 4）：非保留值在
    // 解析阶段已通过共享命名规则校验，这里按 ASCII 小写匹配已注册策略集合，唯一命中则以
    // 注册表规范 ID 覆盖（帧与日志都用规范化后的 ID）；未命中 / 镜像不可用保持原样。
    // 保留值 `/manual`、`/external` 不做匹配。
    TdPlaceOrderInput input = *parsed.input;
    if (input.strategy_id != dztrader::platform::STRATEGY_ID_MANUAL &&
        input.strategy_id != dztrader::platform::STRATEGY_ID_EXTERNAL) {
        if (const auto canonical =
                match_registered_strategy_id(process_mirror_.get(), input.strategy_id);
            canonical.has_value()) {
            input.strategy_id = *canonical;
        }
    }
    if (!domain_) {
        // 装配故障（非客户端可修正）：503，不冒充「账户离线」。
        SPDLOG_ERROR("td place order rejected: td domain not wired | account={}", input.account_id);
        callback(error_response(drogon::k503ServiceUnavailable, "td domain unavailable"));
        return;
    }
    // 预检 4（§2.9.12）：账户在线守卫（与资金刷新端点**同一实现** + 同一套错误映射，
    // 契约 rest §2.9.11 与 §2.9.12 明确要求不得出现第二套判定）。
    if (auto err = check_account_online(input.account_id, "td place order rejected");
        err != nullptr) {
        callback(err);
        return;
    }
    // 预检 5：委托编号。跨进程共享计数器（master 按交易库 MAX(order_id)+1 播种）。
    // 计数器未装配即视同写通道不可用：**503，不降级到本地分配**（契约 rest §2.9.12）。
    if (!order_id_meta_) {
        SPDLOG_ERROR("td place order rejected: order id meta not available | account={}",
                     input.account_id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm writer not available"));
        return;
    }
    const dztrader::OrderId order_id = order_id_meta_->generate();

    // 帧 payload：契约 td-order 的 dztrader::OrderReq。仅发限价单（v1 只做限价，ADR 0066），
    // remark 留空（产品明确不要备注字段）。
    dztrader::OrderReq order_req{};
    order_req.order_id = order_id;
    copy_string(order_req.strategy_id, input.strategy_id.c_str(), true);
    copy_string(order_req.account_id, input.account_id.c_str(), true);
    copy_string(order_req.instrument_id, input.instrument_id.c_str(), true);
    order_req.remark[0] = '\0';
    order_req.price = input.price;
    order_req.volume = input.volume;
    order_req.direction = input.direction;
    order_req.price_type = dztrader::PriceType::Limit;
    order_req.position_effect = input.position_effect;

    // 预检 6：写帧失败 → 503（不带 code）。order_id 已消耗，不回收——计数器只增不减
    // 是既有语义（ADR 0041 §6），空洞无害。
    if (!shm_writer_->write_td_order_req(order_req)) {
        SPDLOG_ERROR("td place order dispatch failed | account={} order_id={}", input.account_id,
                     order_id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    SPDLOG_INFO(
        "td place order dispatched | account={} order_id={} instrument={} direction={} "
        "position_effect={} price={} volume={} strategy={}",
        input.account_id, order_id, input.instrument_id, static_cast<int>(input.direction),
        static_cast<int>(input.position_effect), input.price, input.volume, input.strategy_id);
    callback(json_response(drogon::k200OK, nlohmann::json{{"ok", true}, {"order_id", order_id}}));
}

// 契约 rest §2.9.13：手工撤单（写端点，fire-and-forget，仅 admin）。
void TdCtrl::cancel_order(const drogon::HttpRequestPtr& req,
                          std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                          const std::string& order_id_text) {
    // 预检 1：admin（契约 rest §2.9.13；与 §2.9.12 一致）。code 用契约登记的 admin_required。
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    // 预检 2：路径 + 请求体校验（契约 rest §2.9.13）。不合法 → 400 不带 code：
    // 这是「请求无法解释」，不是业务预检拒绝。order_id 不是合法编号时不再解析 body。
    const auto order_id = parse_order_id_path(order_id_text);
    std::optional<std::string> account_id;
    if (order_id.has_value()) {
        try {
            const auto body = nlohmann::json::parse(req->getBody());
            if (body.is_object()) {
                account_id =
                    read_bounded_string(body, "account_id", sizeof(dztrader::AccountId) - 1);
            }
        } catch (const std::exception&) {
            // 非法 JSON → account_id 保持 nullopt（400）
        }
    }
    if (!order_id.has_value() || !account_id.has_value()) {
        SPDLOG_WARN("td cancel order rejected: bad request");
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    if (!domain_) {
        // 装配故障（非客户端可修正）：503，不冒充「账户离线」。
        SPDLOG_ERROR("td cancel order rejected: td domain not wired | account={}", *account_id);
        callback(error_response(drogon::k503ServiceUnavailable, "td domain unavailable"));
        return;
    }
    // 预检 4（§2.9.13）：账户在线守卫（与资金刷新 / 手工下单**同一实现** + 同一套错误映射，
    // 契约 rest §2.9.13 明确要求不得出现第二套判定）。
    if (auto err = check_account_online(*account_id, "td cancel order rejected"); err != nullptr) {
        callback(err);
        return;
    }
    // 帧 payload：契约 td-order 的 dztrader::OrderCancelReq（既有 order_id + 路由 account_id）。
    // **不分配新编号**、不查库、不校验委托存在与归属（契约 rest §2.9.13）。
    dztrader::OrderCancelReq cancel_req{};
    cancel_req.order_id = *order_id;
    copy_string(cancel_req.account_id, account_id->c_str(), true);

    // 预检 5：写帧失败 → 503（不带 code）。
    if (!shm_writer_->write_td_order_cancel_req(cancel_req)) {
        SPDLOG_ERROR("td cancel order dispatch failed | account={} order_id={}", *account_id,
                     *order_id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    SPDLOG_INFO("td cancel order dispatched | account={} order_id={}", *account_id, *order_id);
    callback(json_response(drogon::k200OK, nlohmann::json{{"ok", true}}));
}

// 契约 rest §2.9.15：批量撤单（写端点，**同步等待计数**，仅 admin）。
void TdCtrl::batch_cancel(const drogon::HttpRequestPtr& req,
                          std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    // 预检 1：admin（与 §2.9.12/§2.9.13 一致）。
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    // 预检 2：请求体（§2.9.15 字段表）。`instrument_id` 选填——缺失 / 空串 = 全账户。
    //
    // 这里刻意**不复用** `read_bounded_string` 判空语义：那个函数把空串当不合法，而本端点
    // 的空串是合法且有语义的（「不过滤合约」）。因此 account_id 用它（非空必填），
    // instrument_id 单独处理。
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    if (!body.is_object()) {
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    const auto account_id =
        read_bounded_string(body, "account_id", sizeof(dztrader::AccountId) - 1);
    if (!account_id.has_value()) {
        SPDLOG_WARN("td batch cancel rejected: bad request body");
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    // instrument_id：缺省 → 空串（全账户）；给了就必须是合法长度（超长 → 400，不静默截断）。
    std::string instrument_id;
    if (const auto it = body.find("instrument_id"); it != body.end() && !it->is_null()) {
        if (!it->is_string()) {
            callback(error_response(drogon::k400BadRequest, "bad request"));
            return;
        }
        instrument_id = it->get<std::string>();
        if (instrument_id.size() > sizeof(dztrader::InstrumentId) - 1) {
            callback(error_response(drogon::k400BadRequest, "bad request"));
            return;
        }
    }
    // 预检 3：装配前置（与 §2.9.13 同款，非客户端可修正 → 503 不带 code）。
    if (!domain_) {
        SPDLOG_ERROR("td batch cancel rejected: td domain not wired | account={}", *account_id);
        callback(error_response(drogon::k503ServiceUnavailable, "td domain unavailable"));
        return;
    }
    // 预检 4：账户在线守卫（唯一实现 `td_session_guard.h`，与 §2.9.11–§2.9.13 同一套）。
    if (auto err = check_account_online(*account_id, "td batch cancel rejected"); err != nullptr) {
        callback(err);
        return;
    }
    // 预检 5：写通道（与写帧失败分开，语义同 §2.9.13；就绪谓词与其余写端点单源）。
    if (!write_channel_ready()) {
        callback(error_response(drogon::k503ServiceUnavailable, "shm writer not available"));
        return;
    }

    // 在途登记：先分配 request_id 再写帧。顺序不能反——写帧之后才登记的话，td 的 RSP 可能
    // 在登记之前到达（同一 IO 线程虽不会真并发，但 RSP 由监听线程投递，投递顺序无保证），
    // 那样 complete() 找不到在途项，REST 请求只能等超时。
    BatchCancelService& service = domain_->batch_cancel_service();
    const int64_t request_id = service.allocate_request_id();
    if (request_id <= 0) {
        SPDLOG_ERROR("td batch cancel rejected: request id exhausted | account={}", *account_id);
        callback(error_response(drogon::k500InternalServerError, "request id exhausted"));
        return;
    }
    if (!service.begin(request_id, [callback](BatchCancelOutcome outcome) {
            // 在 IO 线程兑现（与 REST 回调同线程，见 batch_cancel_service.h）。
            switch (outcome.kind) {
                case BatchCancelOutcome::Kind::Ok:
                    callback(json_response(drogon::k200OK,
                                           nlohmann::json{{"matched", outcome.rsp.matched},
                                                          {"accepted", outcome.rsp.accepted},
                                                          {"skipped", outcome.rsp.skipped},
                                                          {"failed", outcome.rsp.failed},
                                                          {"leg_failed", outcome.rsp.leg_failed}}));
                    return;
                case BatchCancelOutcome::Kind::Failed:
                    // td 侧明确失败（无会话 / 未就绪）：502 不带 code（§2.9.15 约束）。
                    callback(error_response(drogon::k502BadGateway, "batch cancel failed"));
                    return;
                case BatchCancelOutcome::Kind::TimedOut:
                    // **结果不明**：请求可能已写入事件通道甚至已到柜台。文案不得说「失败」，
                    // 前端也不得自动重试（§2.9.15 / §1 客户端超时规则）。
                    callback(error_response(drogon::k504GatewayTimeout,
                                            "batch cancel response timeout"));
                    return;
            }
        })) {
        // 编号冲突（编程错误，见 allocate_request_id 不会返回占用编号——此处是纵深防御）。
        callback(error_response(drogon::k500InternalServerError, "request id conflict"));
        return;
    }

    platform::BatchCancelReq batch_req;
    batch_req.account_id = *account_id;
    batch_req.instrument_id = instrument_id;
    batch_req.request_id = request_id;
    if (!shm_writer_->write_td_batch_cancel_req(batch_req)) {
        // 写失败必须立刻结束在途项（否则要等 5s 超时，用户白等）。用 `abandon` 而不是
        // `complete`：这是**本地基础设施失败**（帧确实没写出去，§2.9.15 预检 5），不是 td 的
        // 答复——走 complete 会把日志记成「td 拒绝了」，且回调会按 RSP 语义回 502 而不是 503。
        SPDLOG_ERROR("td batch cancel dispatch failed | account={} request_id={}", *account_id,
                     request_id);
        service.abandon(request_id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    SPDLOG_INFO("td batch cancel dispatched | account={} instrument={} request_id={}", *account_id,
                instrument_id, request_id);
}

// 契约 rest §2.9.18：交易账户改密（写端点，fire-and-forget，仅 admin）。
void TdCtrl::change_password(const drogon::HttpRequestPtr& req,
                             std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                             const std::string& account_id) {
    // 预检 1：admin（契约 rest §2.9.18；仅管理员）。code 用契约登记的 admin_required。
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    // 预检 2：请求体形状与字段校验（契约 rest §2.9.18 字段表）。不合法 → 400 不带 code：
    // 这是「请求无法解释」，不是业务预检拒绝。错误文案不回显字段值/密码。
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    const auto input = parse_password_update_body(body, account_id);
    if (!input.has_value()) {
        SPDLOG_WARN("td change password rejected: bad request body");
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    if (!domain_) {
        // 装配故障（非客户端可修正）：503，不冒充「账户离线」。
        SPDLOG_ERROR("td change password rejected: td domain not wired | account={}",
                     input->account_id);
        callback(error_response(drogon::k503ServiceUnavailable, "td domain unavailable"));
        return;
    }
    // 预检 4：账户在线守卫（与其余交易写端点**同一实现** + 同一套错误映射）。
    // 暂停交易（trading_paused）不阻止改密：守卫只看注册表/网关 Running/账户 Ready/写通道。
    if (auto err = check_account_online(input->account_id, "td change password rejected");
        err != nullptr) {
        callback(err);
        return;
    }
    // 预检 5：分配正整数 request_id（dzweb 侧唯一分配点）并写帧。request_id 只关联本次
    // 请求-响应，不做全局持久化；写帧失败时不回收（空洞无害）。
    const int32_t request_id = domain_->allocate_request_id();
    platform::PasswordUpdateReq password_req;
    password_req.account_id = input->account_id;
    password_req.password_type = input->password_type;
    password_req.old_password = input->old_password;
    password_req.new_password = input->new_password;
    password_req.currency_id = input->currency_id;
    password_req.request_id = request_id;
    if (!shm_writer_->write_td_password_update_req(password_req)) {
        // 写帧失败 → 503（不带 code）。日志只记非敏感字段，绝不记密码值或整 payload。
        SPDLOG_ERROR(
            "td change password dispatch failed | account={} password_type={} request_id={}",
            input->account_id, input->password_type, request_id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    // 日志只记 account_id / password_type / request_id（契约安全约束：密码值永不落日志）。
    SPDLOG_INFO("td change password dispatched | account={} password_type={} request_id={}",
                input->account_id, input->password_type, request_id);
    callback(
        json_response(drogon::k200OK, nlohmann::json{{"ok", true}, {"request_id", request_id}}));
}

// 契约 rest §2.9.19：交易账户出入金（写端点，fire-and-forget，仅 admin）。
void TdCtrl::transfer(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                      const std::string& account_id) {
    // 预检 1：admin（契约 rest §2.9.19；仅管理员）。code 用契约登记的 admin_required。
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    // 预检 2：请求体形状与字段校验（契约 rest §2.9.19 字段表）。不合法 → 400 不带 code：
    // 这是「请求无法解释」，不是业务预检拒绝。错误文案不回显字段值/密码。
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    const auto input = parse_transfer_body(body, account_id);
    if (!input.has_value()) {
        SPDLOG_WARN("td transfer rejected: bad request body");
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    if (!domain_) {
        // 装配故障（非客户端可修正）：503，不冒充「账户离线」。
        SPDLOG_ERROR("td transfer rejected: td domain not wired | account={}", input->account_id);
        callback(error_response(drogon::k503ServiceUnavailable, "td domain unavailable"));
        return;
    }
    // 预检 4：账户在线守卫（与其余交易写端点**同一实现** + 同一套错误映射）。
    // 暂停交易（trading_paused）不阻止转账：守卫只看注册表/网关 Running/账户 Ready/写通道。
    if (auto err = check_account_online(input->account_id, "td transfer rejected");
        err != nullptr) {
        callback(err);
        return;
    }
    // 预检 5：分配正整数 request_id（dzweb 侧唯一分配点）并写帧。request_id 只关联本次
    // 请求-响应，不做全局持久化；写帧失败时不回收（空洞无害）。
    const int32_t request_id = domain_->allocate_request_id();
    platform::TransferReq transfer_req;
    transfer_req.account_id = input->account_id;
    transfer_req.trade_code = input->trade_code;
    transfer_req.bank_id = input->bank_id;
    transfer_req.bank_account = input->bank_account;
    transfer_req.bank_password = input->bank_password;
    transfer_req.future_password = input->future_password;
    transfer_req.currency_id = input->currency_id;
    transfer_req.trade_amount = input->amount;
    transfer_req.cust_type = input->cust_type;
    transfer_req.request_id = request_id;
    if (!shm_writer_->write_td_transfer_req(transfer_req)) {
        // 写帧失败 → 503（不带 code）。日志只记非敏感字段，绝不记密码值或整 payload。
        SPDLOG_ERROR(
            "td transfer dispatch failed | account={} trade_code={} request_id={} amount={}",
            input->account_id, input->trade_code, request_id, input->amount);
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    // 日志只记 account_id / trade_code / request_id / amount（契约安全约束：密码值永不落日志）。
    SPDLOG_INFO("td transfer dispatched | account={} trade_code={} request_id={} amount={}",
                input->account_id, input->trade_code, request_id, input->amount);
    callback(
        json_response(drogon::k200OK, nlohmann::json{{"ok", true}, {"request_id", request_id}}));
}

// 契约 rest §2.9.21：交易账户银行余额查询（写端点，fire-and-forget，仅 admin）。
void TdCtrl::bank_balance(const drogon::HttpRequestPtr& req,
                          std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                          const std::string& account_id) {
    // 预检 1：admin（契约 rest §2.9.21；仅管理员）。code 用契约登记的 admin_required。
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    // 预检 2：请求体形状与字段校验（契约 rest §2.9.21 字段表）。不合法 → 400 不带 code：
    // 这是「请求无法解释」，不是业务预检拒绝。错误文案不回显字段值/密码。
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    const auto input = parse_bank_balance_body(body, account_id);
    if (!input.has_value()) {
        SPDLOG_WARN("td bank balance rejected: bad request body");
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    if (!domain_) {
        // 装配故障（非客户端可修正）：503，不冒充「账户离线」。
        SPDLOG_ERROR("td bank balance rejected: td domain not wired | account={}",
                     input->account_id);
        callback(error_response(drogon::k503ServiceUnavailable, "td domain unavailable"));
        return;
    }
    // 预检 4：账户在线守卫（与其余交易写端点**同一实现** + 同一套错误映射）。
    // 暂停交易（trading_paused）不阻止余额查询：守卫只看注册表/网关 Running/账户 Ready/写通道。
    if (auto err = check_account_online(input->account_id, "td bank balance rejected");
        err != nullptr) {
        callback(err);
        return;
    }
    // 预检 5：每账户单在途（契约 rest §2.9.21）。已有在途 → 409 bank_balance_busy，不写帧。
    const int32_t request_id = domain_->allocate_request_id();
    if (!domain_->begin_bank_balance_query(input->account_id, request_id)) {
        SPDLOG_WARN("td bank balance rejected: query in progress | account={} request_id={}",
                    input->account_id, request_id);
        callback(error_with_code(drogon::k409Conflict, "bank balance query in progress",
                                 "bank_balance_busy"));
        return;
    }
    // 预检 6：写帧；失败立即释放该账户在途占用并 503（不带 code）。
    platform::BankBalanceReq bank_req;
    bank_req.request_id = request_id;
    bank_req.account_id = input->account_id;
    bank_req.bank_id = input->bank_id;
    bank_req.bank_account = input->bank_account;
    bank_req.bank_password = input->bank_password;
    bank_req.future_password = input->future_password;
    bank_req.currency_id = input->currency_id;
    bank_req.cust_type = input->cust_type;
    if (!shm_writer_->write_td_bank_balance_req(bank_req)) {
        // 写帧失败 → 释放占用，避免该账户白等 10 秒超时；日志只记非敏感字段，绝不记密码值
        // 或整 payload。
        domain_->abandon_bank_balance_query(input->account_id);
        SPDLOG_ERROR("td bank balance dispatch failed | account={} request_id={} bank_id={}",
                     input->account_id, request_id, input->bank_id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    // 日志只记 account_id / request_id / bank_id（契约安全约束：密码值永不落日志）。
    SPDLOG_INFO("td bank balance dispatched | account={} request_id={} bank_id={}",
                input->account_id, request_id, input->bank_id);
    callback(
        json_response(drogon::k200OK, nlohmann::json{{"ok", true}, {"request_id", request_id}}));
}

}  // namespace dztrader::webui
