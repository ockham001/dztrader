#ifndef DZTRADER_PLATFORM_TD_ACCOUNT_OPS_H_
#define DZTRADER_PLATFORM_TD_ACCOUNT_OPS_H_

// 出入金与改密 payload（帧 DZ_FRAME_TD_TRANSFER_REQ / DZ_FRAME_TD_TRANSFER_RSP /
// DZ_FRAME_TD_TRANSFER_RTN / DZ_FRAME_TD_PASSWORD_UPDATE_REQ / DZ_FRAME_TD_PASSWORD_UPDATE_RSP，
// 契约 td-account-ops）: 五帧均为无 instance_id 的 DzExtFrameHeader JSON ext 帧，
// 事件通道广播，接收方按 payload account_id 过滤。
//
// 字段 schema 的真相源是契约 td-account-ops；改动必须同步契约与
// libs/platform/tests/td_account_ops_test.cpp 的 GoldenJson 断言。
//
// 安全约束（契约"安全约束"节）: bank_password / future_password / old_password / new_password
// 在 SHM 内明文传输；各进程禁止将 payload 原文落日志，禁止 WS/REST 回显。
// RSP/RTN 结构体不含任何密码字段。

#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

namespace dztrader::platform {

/// 出入金请求（dzweb → td）。JSON key 顺序 = 字段声明顺序（GoldenJson 锁定）。
///
/// `trade_code` 只允许 `"202001"`（入金，银行→期货）与 `"202002"`（出金，期货→银行）；
/// 旧 `"204002"`（银行余额查询）已从转账协议删除（ADR 0087 决策 3；独立余额查询帧在
/// #934 落地）。`request_id` 为 dzweb 分配的正整数（int32），RSP/RTN 原样回填。
struct DzTransferReq {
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

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(DzTransferReq,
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

/// 出入金响应：DZ_FRAME_TD_TRANSFER_RSP（即时失败/拒绝通道，OnRsp/OnErrRtn/td 本地拒绝）
/// 与 DZ_FRAME_TD_TRANSFER_RTN（OnRtn 银行权威最终结果）共用本 schema。
///
/// 语义（ADR 0087 决策 1）：RSP 只在 `error_id != 0` 时写（成功不写 RSP）；RTN 是银行最终
/// 结果，`error_id != 0` 或 `transfer_status == "1"` 为失败/被冲正，其余 `error_id == 0`
/// 视为成功。旧 `bank_balance` 字段已删除（ADR 0087 决策 3；银行余额查询另立独立帧）。
/// `request_id` 回填请求的平台编号；无法唯一关联时为 0（不误清前端 pending）。
struct DzTransferRsp {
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

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(DzTransferRsp,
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
struct DzPasswordUpdateReq {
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

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(DzPasswordUpdateReq,
                                                account_id,
                                                password_type,
                                                old_password,
                                                new_password,
                                                currency_id,
                                                request_id)
};

/// 修改密码响应（td → dzweb）；无异步 RTN，本 RSP 是改密结果的单次定音
/// （`error_id==0` 成功、非 0 失败）；任何密码字段都不出现在 RSP 中（契约安全约束）。
struct DzPasswordUpdateRsp {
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
        DzPasswordUpdateRsp, account_id, password_type, error_id, error_msg, time, request_id)
};

// from_json 一律 WITH_DEFAULT（缺字段回退默认值、整体 null 解码为全默认结构，不抛错）；
// 契约"校验"节要求接线时 handler 显式校验必填字段，不得依赖解码错误。宏在各结构体内。

}  // namespace dztrader::platform

#endif  // DZTRADER_PLATFORM_TD_ACCOUNT_OPS_H_
