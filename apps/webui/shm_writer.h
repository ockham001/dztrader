#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <dztrader/core/core_struct.h>  // dztrader::OrderReq / dztrader::OrderCancelReq（basic 帧 payload）
#include <dztrader/platform/td_batch_cancel.h>  // dztrader::platform::BatchCancelReq（JSON ext 帧 payload）
#include <dztrader/platform/td_account_ops.h>  // dztrader::platform::PasswordUpdateReq（JSON ext 帧 payload）
#include <dztrader/shm/writer.h>
#include <dztrader/platform/process.h>

namespace dztrader::webui {

/// 封装 SHM 事件通道写入，提供业务语义化接口
/// 返回值约定分两组：
///   - bool 返回的 write_* (write_md_connect / write_md_disconnect / write_td_connect /
///     write_td_disconnect / write_process_control / write_td_modify_config /
///     write_set_process_config / write_strategy_register_req / write_ui_input)：
///     true = 已写入并唤醒事件通道
///     (契约 rest §1)，调用方必须检查返回值，false 时映射 503
///   - void 返回的 write_* (write_query_all / write_md_set_config / write_set_auto_login /
///     write_set_md_shm_config)：fire-and-forget，写入失败由内部 catch 记日志，真正失败由
///     RTN_* 异步推送纠正 (guard 前置拦截 is_ready 保证就绪性)
class ShmWriter {
public:
    /// 按 shm_dir 打开事件通道并自建 writer（测试/独立使用；通道不存在时降级）
    explicit ShmWriter(const std::filesystem::path& shm_dir);

    /// 注入外部共享 writer（生产路径）：与 ControlDomainService 刷新的是同一实例，
    /// 保证 UPDATE_SHM_EVENT_SUBSCRIBER 后写帧能 notify 到新订阅者
    explicit ShmWriter(std::shared_ptr<shm::MultiWriter> event_writer);

    /// 写入 md_connect 控制帧。返回 true = 已写入事件通道（契约 rest：响应 ok
    /// 表示已受理，非业务结果）
    bool write_md_connect(const std::string& source);
    /// 写入 md_disconnect 控制帧。返回 true = 已写入事件通道
    bool write_md_disconnect(const std::string& source);

    /// 写 `dztrader::FRAME_UI_INPUT` 帧（契约 strategy dztrader::FRAME_UI_INPUT / rest
    /// §2.14「控制台输入」）： ext_inst 帧，`instance_id`=策略 ID，payload=content
    /// 原样字节（`data_size=content.size()`）， 内容不解析、不按换行拆分、不截断。 返回 true =
    /// 已写入并唤醒事件通道（调用方映射 503，写失败不回显）
    bool write_ui_input(const std::string& strategy_id, const std::string& content);

    /// 控制台输入（`dztrader::FRAME_UI_INPUT`）单页可写 payload 上限（契约 strategy「页大小约束与
    /// 单页截断」/ rest §2.14「控制台输入」）：就绪 writer 按 `event_writer_->page_size()` 经
    /// `io::strategy_io_max_payload` 计算（`min(1 MiB, 页大小 − 帧头开销)`）；未就绪返回硬上限
    /// `io::kStrategyIoPayloadHardCap`（供 REST 在 writer 未就绪前判 400 `input_too_long`）。
    std::size_t max_ui_input_payload() const;

    /// 发送 REQUEST_PROCESS_CONTROL 帧 dztrader::FRAME_REQUEST_PROCESS_CONTROL, 无 instance_id)
    /// action: platform::ProcessAction 枚举 (Start/Stop/Remove)
    /// target: 进程名 (如 "dzmd_ctp")
    /// config: 配置 patch, 仅 action=Start 有效 (如 {"display_name": ...}); nullopt 表示不携带
    /// 返回 true = 已写入事件通道
    bool write_process_control(platform::ProcessAction action,
                               const std::string& target,
                               std::optional<nlohmann::json> config = std::nullopt);

    /// 发送 SET_PROCESS_CONFIG 帧 dztrader::FRAME_SET_PROCESS_CONFIG, 无 instance_id)
    /// target: 进程名 (如 "dzmd_ctp") 或策略 ID
    /// config: 配置 patch (RFC 7386 语义: 出现字段覆盖, 缺失字段保留)
    /// 返回 true = 已写入并唤醒事件通道 (不表示已生效; 生效信号 = RTN_PROCESS_CONFIG)
    bool write_set_process_config(const std::string& target, const nlohmann::json& config);

    /// 发送 REQUEST_STRATEGY_REGISTER 帧 dztrader::FRAME_REQUEST_STRATEGY_REGISTER, 无 instance_id
    /// (契约 process / rest §2.14): payload `{"request_id": id, "strategy": <原始策略条目对象>}`
    /// 返回 true = 已写入事件通道 (不表示注册成功; 结果 = 异步 RTN_STRATEGY_REGISTER)
    bool write_strategy_register_req(int64_t request_id, const nlohmann::json& strategy);

    /// 发送 SET_STRATEGY_CONSOLE_CONFIG 帧 dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG, 无
    /// instance_id (契约 process / rest §2.14): payload 为全量四字段对象
    /// `{max_rows_per_strategy, max_age_days, max_total_rows, cleanup_interval_sec}`。
    /// 返回 true = 已写入事件通道 (不表示已生效; 生效信号 = RTN_STRATEGY_CONSOLE_CONFIG
    /// → WS strategy_console_config)
    bool write_set_strategy_console_config(const nlohmann::json& payload);

    /// 写 QUERY_FULL_SNAPSHOT 帧 (无 instance_id; master 响应配置+进程状态, 子进程响应各自配置)
    void write_query_all();

    /// 写 SET_MD_CONFIG 帧 (op-based 配置下发到 dzmd_ctp)
    /// source: 目标行情源名 (如 "dzmd_ctp")
    /// op_req_json: MdConfigOpReq 序列化后的 JSON ({op, params})
    void write_md_set_config(const std::string& source, const nlohmann::json& op_req_json);

    /// 写 SET_AUTO_LOGIN 帧 (契约 auto-login: 自动登录/登出排程, 定向到目标网关)
    /// source: 目标网关进程名 (如 "dzmd_ctp")
    /// payload: AutoLoginConfig JSON——REST 层为全量提交 {enabled, schedules};
    ///           帧层遵循契约 auto-login 增量 patch 语义（schedules 出现时整体覆盖）
    void write_set_auto_login(const std::string& source, const nlohmann::json& payload);

    /// 写 SET_MD_SHM_CONFIG 帧 (契约 shm: SHM 行情通道配置, 定向到目标行情进程)
    /// source: 目标行情源名 (如 "dzmd_ctp")
    /// payload: ShmConfig 子集 (RFC 7386 递归合并; preload_points 内 key 值 null=删除;
    ///           page_size_mb 网关端跳过——透传无害, 由网关忽略)
    void write_set_md_shm_config(const std::string& source, const nlohmann::json& payload);

    /// 写 SET_EVENT_SHM_CONFIG 帧 (契约 shm: 事件通道 SHM 配置, 无 instance_id,
    /// 定向 master; payload 为 RFC 7386 合并 patch, page_size_mb 由 master 跳过)
    /// 最终状态由 WS event_shm_config 推送 (RTN_EVENT_SHM_CONFIG) 决定
    void write_set_event_shm_config(const nlohmann::json& payload);

    /// 写 SET_SYSMON_CONFIG 帧 (契约 sysmon §3: 系统监控运行期配置, 定向到 dzsysmon;
    /// payload 为 RFC 7386 合并 patch, 任意位置 null 由 dzsysmon 判为非法)
    /// 最终状态由 WS sysmon_config 推送 (RTN_SYSMON_CONFIG 全量回推) 决定
    void write_set_sysmon_config(const nlohmann::json& payload);

    /// 写 QUERY_SYSMON_CLOCK 帧 (契约 sysmon §1.1: 手动触发一次时钟探测, 形态 3 单向
    /// 下行动作帧、空 payload、无 RTN; 定向到固定实例 dzsysmon)
    /// 响应仅表示"已写事件通道", 生效信号是随后的 WS sysmon_snapshot (clock 域更新);
    /// 限流由 dzsysmon 侧权威判定, 被拒绝时无错误反馈
    void write_query_sysmon_clock();

    /// 写 TD_REQ_MODIFY_CONFIG 帧 (契约 td-config §3: 交易网关配置写请求, op-based)
    /// gateway: 目标交易网关进程名 (如 "dztd_ctp")
    /// op_req_json: 契约 td-config §3 的 {op, params}——dzweb 不解析柜台特有字段,
    ///              只做账户唯一性等平台级预检 (契约 td-config §5 / rest §2.9.7)
    /// 返回 true = 已写入事件通道 (与 bool 组其余方法同约定, 调用方负责映射 503)
    /// 生效信号 = RTN_TD_CONFIG (契约 td-config §4): 成功推新值, 失败推回滚旧值
    bool write_td_modify_config(const std::string& gateway, const nlohmann::json& op_req_json);

    /// 写入 TD_CONNECT 控制帧（契约 td-connection：交易账户登录）。
    /// gateway: 目标交易网关进程名（帧头 instance_id）；account_id: 目标账户 ID（payload）。
    /// 返回 true = 已写入事件通道（契约 rest §2.9.10：响应 ok 只表示已受理，业务结果由
    /// 该账户的 progress / td_status 表达）
    bool write_td_connect(const std::string& gateway, const std::string& account_id);

    /// 写入 TD_DISCONNECT 控制帧（契约 td-connection：交易账户登出，任意状态可发 = 强制中断）。
    /// 返回 true = 已写入事件通道
    bool write_td_disconnect(const std::string& gateway, const std::string& account_id);

    /// 写 `dztrader::FRAME_TD_REFRESH_REQ`（契约 td-refresh）：JSON ext 帧、**无 instance_id**
    /// （事件通道广播，td 按 payload `account_id` 过滤）；payload `{account_id, request_id}`。
    /// 返回 true = 已写入事件通道（不表示查询已完成；生效信号 = 新 `TRADING_ACCOUNT` 帧）。
    bool write_td_refresh_req(const std::string& account_id, int64_t request_id);

    /// 写下单请求帧 `dztrader::FRAME_TD_ORDER_REQ`（契约 td-order / rest §2.9.12）：basic 帧、
    /// **无 instance_id**（事件通道广播，td 网关按 payload `account_id` 归属过滤）。
    /// req 由调用方填满（含已分配的 `order_id`）；本方法只负责写帧 + 唤醒订阅者。
    /// 返回 true = 已写入事件通道（不表示柜台已接受；结果 = 异步 `ORDER_REPORT`）。
    bool write_td_order_req(const dztrader::OrderReq& req);

    /// 写撤单请求帧 `dztrader::FRAME_TD_ORDER_CANCEL_REQ`（契约 td-order / rest §2.9.13）：basic
    /// 帧、
    /// **无 instance_id**（事件通道广播，td 网关按 payload `account_id` 归属过滤）。
    /// req 只含**既有**平台 `order_id` + `account_id`；本方法不分配编号、不查委托。
    /// 返回 true = 已写入事件通道（不表示柜台已接受撤单；结果 = 异步 `ORDER_REPORT` 转已撤，
    /// 无独立确认帧）。
    bool write_td_order_cancel_req(const dztrader::OrderCancelReq& req);

    /// 写批量撤单请求帧 `dztrader::FRAME_TD_BATCH_CANCEL_REQ`（契约 td-order「批量撤单」/ rest
    /// §2.9.15）：JSON ext 帧、**无 instance_id**（事件通道广播，td 按 payload `account_id`
    /// 归属过滤）。`request_id` 由调用方生成（关联 RSP 键）。
    /// 返回 true = 已写入事件通道（不表示撤单已受理；计数经 `dztrader::FRAME_TD_BATCH_CANCEL_RSP`
    /// 异步回来，见 `BatchCancelService`）。
    bool write_td_batch_cancel_req(const platform::BatchCancelReq& req);

    /// 写改密请求帧 `dztrader::FRAME_TD_PASSWORD_UPDATE_REQ`（契约 td-account-ops / rest
    /// §2.9.18）： JSON ext 帧、**无 instance_id**（事件通道广播，td 按 payload `account_id`
    /// 归属过滤）。 `request_id` 由调用方分配（关联异步
    /// `dztrader::FRAME_TD_PASSWORD_UPDATE_RSP`）。 敏感字段（旧/新密码）只经本帧在 SHM
    /// 内明文传输：本方法及日志**不输出密码值与整 payload**；失败/异常记 ERROR 返回 false。 返回
    /// true = 已写入事件通道（不表示柜台已受理；结果 = 异步 RSP）。
    bool write_td_password_update_req(const platform::PasswordUpdateReq& req);

    /// 写转账请求帧 `dztrader::FRAME_TD_TRANSFER_REQ`（契约 td-account-ops / rest §2.9.19）：
    /// JSON ext 帧、**无 instance_id**（事件通道广播，td 按 payload `account_id` 归属过滤）。
    /// `request_id` 由调用方分配（关联异步 `dztrader::FRAME_TD_TRANSFER_RSP` /
    /// `dztrader::FRAME_TD_TRANSFER_RTN`）。
    /// 敏感字段（bank_password / future_password）只经本帧在 SHM 内明文传输：本方法及
    /// 日志**不输出密码值与整 payload**；失败/异常记 ERROR 返回 false。
    /// 返回 true = 已写入事件通道（不表示银行已受理；结果 = 异步 RSP/RTN）。
    bool write_td_transfer_req(const platform::TransferReq& req);

    /// 写银行余额查询请求帧 `dztrader::FRAME_TD_BANK_BALANCE_REQ`（契约 td-account-ops /
    /// rest §2.9.21）：JSON ext 帧、**无 instance_id**（事件通道广播，td 按 payload
    /// `account_id` 归属过滤）。`request_id` 由调用方分配（关联异步
    /// `dztrader::FRAME_TD_BANK_BALANCE_RSP`）。
    /// 敏感字段（bank_password / future_password）只经本帧在 SHM 内明文传输：本方法及
    /// 日志**不输出密码值与整 payload**；失败/异常记 ERROR 返回 false。
    /// 返回 true = 已写入事件通道（不表示柜台已受理；结果 = 异步 RSP）。
    bool write_td_bank_balance_req(const platform::BankBalanceReq& req);

    bool is_ready() const { return event_writer_ != nullptr; }

private:
    std::shared_ptr<shm::MultiWriter> event_writer_;
};

}  // namespace dztrader::webui
