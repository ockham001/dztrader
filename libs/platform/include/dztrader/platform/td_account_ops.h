#ifndef DZTRADER_PLATFORM_TD_ACCOUNT_OPS_H_
#define DZTRADER_PLATFORM_TD_ACCOUNT_OPS_H_

// 出入金、改密与银行余额查询 payload（帧 dztrader::FRAME_TD_TRANSFER_REQ /
// dztrader::FRAME_TD_TRANSFER_RSP / dztrader::FRAME_TD_TRANSFER_RTN /
// dztrader::FRAME_TD_PASSWORD_UPDATE_REQ / dztrader::FRAME_TD_PASSWORD_UPDATE_RSP /
// dztrader::FRAME_TD_BANK_BALANCE_REQ / dztrader::FRAME_TD_BANK_BALANCE_RSP，契约 td-account-ops）:
// 七帧均为无 instance_id 的 dztrader::ExtFrameHeader JSON ext 帧，事件通道广播，接收方按 payload
// account_id 过滤。
//
// 字段 schema 的真相源是契约 td-account-ops；改动必须同步契约与
// libs/platform/tests/td_account_ops_test.cpp 的 GoldenJson 断言。
//
// 安全约束（契约"安全约束"节）: bank_password / future_password / old_password / new_password
// 在 SHM 内明文传输；各进程禁止将 payload 原文落日志，禁止 WS/REST 回显。
// RSP/RTN 结构体不含任何密码字段（银行余额查询响应同样不含任何密码字段）。

#include <cstdint>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace dztrader::platform {

/// 出入金请求（dzweb → td）。JSON key 顺序 = 字段声明顺序（GoldenJson 锁定）。
///
/// `trade_code` 只允许 `"202001"`（入金，银行→期货）与 `"202002"`（出金，期货→银行）；
/// 旧 `"204002"`（银行余额查询）已从转账协议删除（ADR 0087 决策 3；独立余额查询帧在
/// #934 落地）。`request_id` 为 dzweb 分配的正整数（int32），RSP/RTN 原样回填。
struct TransferReq {
    /// 目标交易账户 ID（必填）
    std::string account_id;
    /// CTP 交易代码（必填）: "202001"=银行→期货, "202002"=期货→银行
    std::string trade_code;
    /// 银行代码
    std::string bank_id;
    /// 银行账号
    std::string bank_account;
    /// 银行密码（敏感）
    std::string bank_password;
    /// 期货资金密码（敏感）
    std::string future_password;
    /// 币种，如 "CNY"
    std::string currency_id;
    /// 金额（必填）
    double trade_amount = 0.0;
    /// 0=个人，1=机构
    int32_t cust_type = 0;
    /// 请求追踪 ID（必填，正整数；RSP/RTN 原样回填）
    int32_t request_id = 0;

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(TransferReq,
                                                account_id,
                                                trade_code,
                                                bank_id,
                                                bank_account,
                                                bank_password,
                                                future_password,
                                                currency_id,
                                                trade_amount,
                                                cust_type,
                                                request_id)
};

/// 出入金响应：dztrader::FRAME_TD_TRANSFER_RSP（即时失败/拒绝通道，OnRsp/OnErrRtn/td 本地拒绝）
/// 与 dztrader::FRAME_TD_TRANSFER_RTN（OnRtn 银行权威最终结果）共用本 schema。
///
/// 语义（ADR 0087 决策 1）：RSP 只在 `error_id != 0` 时写（成功不写 RSP）；RTN 是银行最终
/// 结果，`error_id != 0` 或 `transfer_status == "1"` 为失败/被冲正，其余 `error_id == 0`
/// 视为成功。旧 `bank_balance` 字段已删除（ADR 0087 决策 3；银行余额查询另立独立帧）。
/// `request_id` 回填请求的平台编号；无法唯一关联时为 0（不误清前端 pending）。
struct TransferRsp {
    /// 目标交易账户 ID
    std::string account_id;
    /// 原样回填请求的平台追踪 ID（正整数；无法关联时为 0）
    int32_t request_id = 0;
    /// 原样回传请求的交易代码
    std::string trade_code;
    /// 0=成功；非 0 为 CTP 错误码（td 本地失败固定为 1）
    int32_t error_id = 0;
    /// 错误描述（UTF-8；成功为空串）
    std::string error_msg;
    /// 金额
    double trade_amount = 0.0;
    /// CTP TransferStatus 原始单字符；空串=CTP 未返回（'\0'）
    std::string transfer_status;
    /// 距午夜秒数；-1=CTP TradeTime 缺失/非法，0=午夜
    int32_t time = 0;

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(TransferRsp,
                                                account_id,
                                                request_id,
                                                trade_code,
                                                error_id,
                                                error_msg,
                                                trade_amount,
                                                transfer_status,
                                                time)
};

/// 修改密码请求（dzweb → td）
///
/// 契约 td-account-ops：`currency_id` 在 `password_type="A"` 时必填非空、在 `"U"` 时忽略
/// （可缺省或空串）；`request_id` 为调用方追踪 ID（正整数），RSP 按 CTP `nRequestID`
/// 映射回填同一值。敏感字段（旧/新密码）只经本帧在 SHM 内明文传输，禁止落日志/通知/WS/REST。
struct PasswordUpdateReq {
    /// 目标交易账户 ID（必填）
    std::string account_id;
    /// "U"=登录密码，"A"=资金密码（必填）
    std::string password_type;
    /// 旧密码（敏感，必填）
    std::string old_password;
    /// 新密码（敏感，必填）
    std::string new_password;
    /// 币种：`"A"` 时必填非空（CTP 资金密码修改要求）；`"U"` 时忽略/空
    std::string currency_id;
    /// 调用方追踪 ID（正整数；RSP 原样回填）
    int32_t request_id = 0;

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(PasswordUpdateReq,
                                                account_id,
                                                password_type,
                                                old_password,
                                                new_password,
                                                currency_id,
                                                request_id)
};

/// 修改密码响应（td → dzweb）；无异步 RTN，本 RSP 是改密结果的单次定音
/// （`error_id==0` 成功、非 0 失败）；任何密码字段都不出现在 RSP 中（契约安全约束）。
struct PasswordUpdateRsp {
    /// 目标交易账户 ID
    std::string account_id;
    /// 原样回传："U"=登录密码，"A"=资金密码
    std::string password_type;
    /// 0=成功；非 0 为 CTP 错误码（本地失败固定为 1）
    int32_t error_id = 0;
    /// 错误描述（UTF-8；成功为空串）
    std::string error_msg;
    /// CTP 无时间字段，恒 0
    int32_t time = 0;
    /// 原样回填请求的调用方追踪 ID（正整数；未知/迟到响应为 0，不清前端 pending）
    int32_t request_id = 0;

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(
        PasswordUpdateRsp, account_id, password_type, error_id, error_msg, time, request_id)
};

/// 银行余额查询请求（dzweb → td；帧 `dztrader::FRAME_TD_BANK_BALANCE_REQ` = 1046，契约
/// td-account-ops）。
///
/// JSON key 顺序 = 字段声明顺序（GoldenJson 锁定）。`bank_password` / `future_password`
/// 为敏感字段，只在 SHM 帧内明文传输；各进程禁止落日志 / REST / WS 回显。
/// `currency_id` 可缺省，缺省/空串按 `"CNY"`；`cust_type` 可选（0=个人缺省，1=机构）。
struct BankBalanceReq {
    /// 请求追踪 ID（必填，正整数 1..INT32_MAX；RSP 原样回填）
    int32_t request_id = 0;
    /// 目标交易账户 ID（必填）
    std::string account_id;
    /// 银行代码（必填）
    std::string bank_id;
    /// 银行账号（必填）
    std::string bank_account;
    /// 银行密码（敏感，必填）
    std::string bank_password;
    /// 期货资金密码（敏感，必填）
    std::string future_password;
    /// 币种（可选，缺省/空串按 "CNY"）
    std::string currency_id;
    /// 0=个人，1=机构
    int32_t cust_type = 0;

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(BankBalanceReq,
                                                request_id,
                                                account_id,
                                                bank_id,
                                                bank_account,
                                                bank_password,
                                                future_password,
                                                currency_id,
                                                cust_type)
};

/// 银行余额查询响应（td → dzweb；帧 `dztrader::FRAME_TD_BANK_BALANCE_RSP` = 1047）。
///
/// 单次定音：同一请求只写一次本帧（成功来自 `OnRtnQueryBankBalanceByFuture` 的银行可用/可取
/// 金额；`OnRsp*`/`OnErrRtn*` 错误与本地发送失败写非 0 `error_id` 的失败结果）。成功时
/// `error_id == 0` 且两金额为数值；失败时两金额为 null 并给 `error_id`/`error_msg`。
/// 任何密码字段都不出现在本结构中（契约安全约束）；`request_id` 无法唯一关联时为 0。
struct BankBalanceRsp {
    /// 原样回填请求的平台追踪 ID（正整数；无法关联时为 0，不误清前端 pending）
    int32_t request_id = 0;
    /// 目标交易账户 ID
    std::string account_id;
    /// 银行代码
    std::string bank_id;
    /// 银行账号
    std::string bank_account;
    /// 币种
    std::string currency_id;
    /// 银行可用金额（number 或 null：失败 / CTP 未给出时为 null）
    std::optional<double> bank_use_amount;
    /// 银行可取金额（number 或 null：失败 / CTP 未给出时为 null）
    std::optional<double> bank_fetch_amount;
    /// 0=成功；非 0 为 CTP 错误码（td 本地失败固定为 1）
    int32_t error_id = 0;
    /// 错误描述（UTF-8；成功为空串）
    std::string error_msg;
    /// 查询时间：距午夜秒数；-1=未知/无 CTP 时间字段，0=午夜
    int32_t time = 0;
};

// 手写序列化（同 sysmon.h SysmonVolumeInfo 先例）：两金额字段为 number 或 null，
// 不得省略；缺失字段/整体 null 解码回退默认值（与其它 WITH_DEFAULT 结构同口径），
// 类型不符仍抛 type_error（handler 必须显式校验必填字段）。
inline void to_json(nlohmann::json& j, const BankBalanceRsp& v) {
    j = nlohmann::json{
        {"request_id", v.request_id},
        {"account_id", v.account_id},
        {"bank_id", v.bank_id},
        {"bank_account", v.bank_account},
        {"currency_id", v.currency_id},
        {"bank_use_amount", v.bank_use_amount.has_value() ? nlohmann::json(*v.bank_use_amount)
                                                          : nlohmann::json(nullptr)},
        {"bank_fetch_amount", v.bank_fetch_amount.has_value() ? nlohmann::json(*v.bank_fetch_amount)
                                                              : nlohmann::json(nullptr)},
        {"error_id", v.error_id},
        {"error_msg", v.error_msg},
        {"time", v.time},
    };
}

inline void from_json(const nlohmann::json& j, BankBalanceRsp& v) {
    const BankBalanceRsp d{};
    v.request_id = j.value("request_id", d.request_id);
    v.account_id = j.value("account_id", d.account_id);
    v.bank_id = j.value("bank_id", d.bank_id);
    v.bank_account = j.value("bank_account", d.bank_account);
    v.currency_id = j.value("currency_id", d.currency_id);
    const nlohmann::json null_value = nullptr;
    const nlohmann::json use_raw = j.value("bank_use_amount", null_value);
    v.bank_use_amount =
        use_raw.is_null() ? std::nullopt : std::optional<double>(use_raw.get<double>());
    const nlohmann::json fetch_raw = j.value("bank_fetch_amount", null_value);
    v.bank_fetch_amount =
        fetch_raw.is_null() ? std::nullopt : std::optional<double>(fetch_raw.get<double>());
    v.error_id = j.value("error_id", d.error_id);
    v.error_msg = j.value("error_msg", d.error_msg);
    v.time = j.value("time", d.time);
}

// from_json 一律 WITH_DEFAULT（缺字段回退默认值、整体 null 解码为全默认结构，不抛错）；
// 契约"校验"节要求接线时 handler 显式校验必填字段，不得依赖解码错误。宏在各结构体内。

}  // namespace dztrader::platform

#endif  // DZTRADER_PLATFORM_TD_ACCOUNT_OPS_H_
