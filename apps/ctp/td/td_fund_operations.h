#ifndef DZTRADER_CTP_TD_FUND_OPERATIONS_H_
#define DZTRADER_CTP_TD_FUND_OPERATIONS_H_

// FundOperations: 账户会话的资金操作职责（#974 / ADR 0089 决策 1/2/3）。
//
// 职责:
// - 改密 / 出入金 / 银行余额查询的请求构造、发送与在途表
// - 银行发起 / 冲正回调的请求校验、去重与通知
// - 三组 64 条 FIFO 终态去重（出入金 / 银行余额 / 银行事件）
// - 银行余额查询 10 秒超时定时器
// - 结果帧写出、通知文案（经纯函数）与密码脱敏 / 登录密码回写回调
//
// 组合根（AccountSession）保留全部公开方法与 CTP 回调适配器，把事件转发到本组件，
// 并在转发后用 `take_query_dirty()` 消费资金事件引发的查询置脏意图。

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <ThostFtdcTraderApi.h>

#include <dztrader/core/timer_queue.h>
#include <dztrader/platform/td_account_ops.h>
#include <dztrader/shm/writer.h>

#include "td/td_notify_types.h"
#include "td/td_state.h"

namespace dztrader::ctp {

/// 账户会话的资金操作组件（普通具体类；无虚接口、无 AccountSession 回指、无事件总线）。
class FundOperations {
public:
    /// 组合根注入的跨域依赖（ADR 0089 决策 3：引用/指针，全部由 AccountSession 持有并传入）。
    struct Dependencies {
        const std::string& account_id;
        /// 配置原值（经纯函数 account_display_name 归一）
        const std::string& account_display_name;
        const std::string& broker_id;
        std::string& login_password;  ///< 会话内存登录密码（U 改密成功回写，登录链读同一串）
        const int32_t& trading_day;
        const int32_t& session_session_id;
        int32_t& request_id;  ///< 会话级 CTP nRequestID 递增计数器
        const uint64_t& generation;
        const std::shared_ptr<void>& alive_token;  ///< 定时器弱引用存活性来源
        CThostFtdcTraderApi*& api;                 ///< 会话当前 API（open/disconnect 会改）
        shm::MultiWriter& event_writer;
        dztrader::core::TimerQueue& timer_queue;
        const TdStateMachine& state_machine;
        const TdNotifyFn& notify;  ///< 既有通知缝沿用（td_notify_types.h），空 = 仅日志
    };
    /// 资金事件引发的查询置脏意图；组合根调用 take_query_dirty() 后按既有顺序置脏查询通道。
    struct QueryDirtyFlags {
        bool fund_refresh = false;
        bool transfer_serials = false;
    };

    explicit FundOperations(Dependencies deps);

    // 公开业务/直调入口（AccountSession 转发调用）
    [[nodiscard]] std::string request_password_update(const platform::PasswordUpdateReq& req);
    [[nodiscard]] std::string request_transfer(const platform::TransferReq& req);
    [[nodiscard]] std::string request_bank_balance(const platform::BankBalanceReq& req);
    void set_login_password_sync(std::function<void(const std::string&)> cb);
    /// OnRspFromBankToFuture / OnRspFromFutureToBank 共用收口（#932）。
    void handle_transfer_rsp(std::string_view expected_trade_code,
                             int ctp_request_id,
                             const std::optional<CThostFtdcRspInfoField>& rsp_info);
    /// OnErrRtnBankToFuture / OnErrRtnFutureToBank 共用收口（#932）。
    void handle_transfer_err_rtn(std::string_view expected_trade_code,
                                 const std::optional<CThostFtdcReqTransferField>& req_transfer,
                                 const std::optional<CThostFtdcRspInfoField>& rsp_info);
    /// OnRtnFromBankToFuture / OnRtnFromFutureToBank 共用收口（#932）：
    /// 关联 → 去重 → 写 `dztrader::FRAME_TD_TRANSFER_RTN` + 置脏刷新 + 结果通知。
    void handle_transfer_rtn(const CThostFtdcRspTransferField& rsp_transfer);
    /// OnRspUserPasswordUpdate / OnRspTradingAccountPasswordUpdate 共用收口（#931）：
    /// 按 `nRequestID` 查在途表；未命中（迟到 / 重复 / 非本会话）只记 WARN 并返回（不写
    /// RSP、不通知、不改会话/配置）。命中则回填平台 `request_id` 与类型、erase 后交统一出口。
    void handle_password_update_rsp(std::string_view expected_password_type,
                                    int ctp_request_id,
                                    const std::optional<CThostFtdcRspInfoField>& rsp_info);
    void handle_rsp_bank_balance(int ctp_request_id,
                                 const std::optional<CThostFtdcReqQueryAccountField>& req,
                                 const std::optional<CThostFtdcRspInfoField>& rsp_info);
    void handle_rtn_bank_balance(const CThostFtdcNotifyQueryAccountField& notify);
    void handle_err_rtn_bank_balance(const std::optional<CThostFtdcReqQueryAccountField>& req,
                                     const std::optional<CThostFtdcRspInfoField>& rsp_info);
    // === OnRspError 收口（#968：从 on_rsp_error 拆出的命名辅助） ===
    /// OnRspError 命中在途银行余额项时收口；返回 true = 已消费（调用方 return）。
    [[nodiscard]] bool handle_bank_balance_rsp_error(
        int ctp_request_id, const std::optional<CThostFtdcRspInfoField>& rsp_info);
    /// OnRspError 命中在途出入金项时收口；返回 true = 已消费（调用方 return）。
    [[nodiscard]] bool handle_transfer_rsp_error(
        int ctp_request_id, const std::optional<CThostFtdcRspInfoField>& rsp_info);
    /// OnRspError 命中在途改密项时收口；返回 true = 已消费（调用方 return）。
    [[nodiscard]] bool handle_password_update_rsp_error(
        int ctp_request_id, const std::optional<CThostFtdcRspInfoField>& rsp_info);
    /// 银行发起转账回调公用收口（#936，2 个回调共用）：去重 → 置脏资金刷新 + 转账流水重查 →
    /// 一条通知（成功 INFO / 失败 ERROR / 已被冲正 WARN）→ 日志。
    /// @param event_name 回调名（去重键与日志用）
    /// @param direction_trade_code 回调名决定的方向业务码（"202001" 入金 / "202002" 出金）
    void on_bank_transfer_rtn(std::string_view event_name,
                              std::string_view direction_trade_code,
                              const CThostFtdcRspTransferField& rsp_transfer);
    /// 冲正结果回调公用收口（#936，6 个回调共用）：去重 → 置脏 → 一条通知（成功 WARN /
    /// 失败 ERROR）→ 日志。
    void on_bank_repeal_rtn(std::string_view event_name,
                            std::string_view direction_trade_code,
                            const CThostFtdcRspRepealField& rsp_repeal);
    /// 手工冲正错误回报公用收口（#936，2 个回调共用）：去重 → 置脏 → 一条 ERROR 通知 → 日志。
    void on_bank_manual_repeal_err(std::string_view event_name,
                                   std::string_view direction_trade_code,
                                   const std::optional<CThostFtdcReqRepealField>& req_repeal,
                                   const std::optional<CThostFtdcRspInfoField>& rsp_info);
    void expire_bank_balance_timeout_for_test();
    /// 断线/登出：取消银行余额定时器并清空三张在途表与三组去重集合（原 reset_account_op_state）。
    void reset_state();
    /// 取出并清空本组件记录的查询置脏意图。
    [[nodiscard]] QueryDirtyFlags take_query_dirty() noexcept;

private:
    /// 有界终态去重键集合（#932 / #934 / #936 共用）：保留最近 `kMaxKeys`（64）条键及其
    /// FIFO 顺序；重复键返回 false 且不改动集合，新键登记并在超出上限时驱逐最旧键。
    struct BoundedKeySet {
        static constexpr std::size_t kMaxKeys = 64;

        /// 尝试登记 key：已存在返回 false（重复）；新键登记并驱逐超出上限的最旧键，返回 true。
        [[nodiscard]] bool insert(const std::string& key) {
            if (keys.contains(key)) {
                return false;
            }
            order.push_back(key);
            keys.insert(key);
            while (order.size() > kMaxKeys) {
                keys.erase(order.front());
                order.pop_front();
            }
            return true;
        }

        /// 清空全部已登记键（断线/登出）。
        void clear() {
            order.clear();
            keys.clear();
        }

        std::deque<std::string> order;
        std::unordered_set<std::string> keys;
    };

    /// 改密在途项（#931）：按键 = CTP `nRequestID`。`generation` 用于兜底拒绝跨会话代际的
    /// 迟到响应（断线/重连时在途表已清空，此字段是纵深防御）。
    struct PendingPasswordUpdate {
        int32_t platform_request_id = 0;  ///< 平台请求 `request_id`（RSP 原样回填）
        std::string password_type;        ///< "U" / "A"
        std::string old_password;         ///< 旧密码（仅失败原因脱敏用，不得落日志）
        /// 新密码（U 成功回写会话内存 + 失败原因脱敏用，不得落日志/通知/RSP 明文）
        std::string new_password;
        uint64_t generation = 0;  ///< 发起时的 `generation_`
    };

    /// 出入金在途项（#932）：键 = CTP `nRequestID`。`generation` 用于拒绝跨会话代际的迟到
    /// 响应（断线/重连时在途表已清空，此字段是纵深防御）。
    struct PendingTransfer {
        int32_t platform_request_id = 0;  ///< 平台请求 `request_id`（RSP/RTN 原样回填）
        std::string trade_code;           ///< "202001" 入金 / "202002" 出金
        double trade_amount = 0.0;        ///< 金额
        std::string bank_id;              ///< 业务键回退用
        std::string bank_account;         ///< 业务键回退用
        std::string currency_id;          ///< 业务键回退用
        int32_t cust_type = 0;            ///< 业务键回退用（0 个人 / 1 机构）
        /// 仅用于对柜台 ErrorMsg 做失败原因脱敏（#932 R1）；不得落日志 / 帧。
        std::string bank_password;
        std::string future_password;
        uint64_t generation = 0;  ///< 发起时的 `generation_`
    };

    /// 出入金业务键（#932）：RTN / ErrRtn 无 `RequestID` 回显时的关联回退维度。
    struct TransferBusinessKey {
        std::string trade_code;
        double trade_amount = 0.0;
        std::string bank_id;
        std::string bank_account;
        std::string currency_id;
        int32_t cust_type = 0;
    };

    /// 银行余额查询在途项（#934）：键 = CTP `nRequestID`。`generation` 用于拒绝跨会话
    /// 代际的迟到响应（断线/重连时在途表已清空，此字段是纵深防御）。
    struct PendingBankBalance {
        int32_t platform_request_id = 0;  ///< 平台请求 `request_id`（RSP 原样回填）
        std::string bank_id;              ///< 业务键 / RSP 回填
        std::string bank_account;         ///< 业务键 / RSP 回填
        std::string currency_id;          ///< 业务键 / RSP 回填（归一后的币种）
        int32_t cust_type = 0;            ///< 业务键（0 个人 / 1 机构）
        /// 仅用于对柜台 ErrorMsg 做失败原因脱敏（#934）；不得落日志 / 帧。
        std::string bank_password;
        std::string future_password;
        uint64_t generation = 0;  ///< 发起时的 `generation_`
    };

    /// 银行余额查询业务键（#934）：OnRtn / OnErrRtn 无 `RequestID` 回显时的关联回退维度。
    struct BankBalanceBusinessKey {
        std::string bank_id;
        std::string bank_account;
        std::string currency_id;
        int32_t cust_type = -1;
    };

    /// 账户展示名（ADR 0056 决策 3/4）：`account_display_name_` trim 后非空则用它，
    /// 空则回落 `account_id_`。只给通知正文用，不参与路由 / 交易库 / 状态机。
    [[nodiscard]] std::string display_name() const;

    /// 改密结果统一出口（#931）：写 `dztrader::FRAME_TD_PASSWORD_UPDATE_RSP` → U 成功回写会话内存
    /// 密码并同步配置 → 发一条结果 `NOTIFY_UI`（成功 INFO / 失败 ERROR，popup=false）。
    /// @param pending 已从在途表取出的在途项
    /// @param error_id 0 = 成功；非 0 = 失败（CTP ErrorID 或本地兜底 1）
    /// @param error_msg 失败原因（UTF-8，可为空；成功时传空串）
    void handle_password_update_result(const PendingPasswordUpdate& pending,
                                       int error_id,
                                       const std::string& error_msg);

    /// 终态去重（#932）：键已见过返回 true 并丢弃（不写帧/不通知/不改在途）；否则登记并
    /// 保留最近 64 条已结算键。`dedup_request_id` 传 `resolve_transfer_pending` 解析出的
    /// `platform_request_id`（唯一命中在途时 = 平台编号；未解析到/歧义时为 0），不得传 CTP
    /// 原始回显（回显 0 的连续两笔合法请求会被误判重复）。
    [[nodiscard]] bool transfer_result_is_duplicate(int32_t dedup_request_id,
                                                    std::string_view trade_code,
                                                    double trade_amount,
                                                    int error_id,
                                                    std::string_view transfer_status,
                                                    int32_t time);

    /// 出入金在途关联（#932）：回显 `RequestID` 优先（在途表按 platform_request_id 唯一
    /// 命中 → 回填并返回在途键；无在途项但回显 > 0 → 仍以回显为 request_id，返回 0），
    /// 否则按业务键唯一匹配回退；歧义/无匹配 → request_id=0 且返回 0（不清理在途）。
    [[nodiscard]] int resolve_transfer_pending(const TransferBusinessKey& keys,
                                               int32_t echoed_request_id,
                                               int32_t* platform_request_id);
    /// 从在途表删除指定键（幂等）。
    void erase_transfer_pending(int ctp_request_id);

    /// 出入金统一失败出口（#932）：写 `dztrader::FRAME_TD_TRANSFER_RSP` → 置脏资金刷新 → 发一条
    /// ERROR `NOTIFY_UI`（popup=false）。异常不逃逸。
    void emit_transfer_failure(int32_t platform_request_id,
                               std::string_view trade_code,
                               double trade_amount,
                               int error_id,
                               const std::string& error_msg);

    /// 银行余额查询结果去重（#934）：已见过返回 true；否则登记并保留最近 64 条。
    /// `request_id > 0` 以平台编号为键；`request_id == 0` 用内容键。
    [[nodiscard]] bool bank_balance_result_is_duplicate(int32_t dedup_request_id,
                                                        std::string_view bank_id,
                                                        std::string_view bank_account,
                                                        int error_id,
                                                        std::optional<double> bank_use_amount,
                                                        std::optional<double> bank_fetch_amount,
                                                        int32_t time);

    /// 银行余额查询在途关联（#934）：回显 `RequestID > 0` 直接作为 request_id（在途命中
    /// 平台号则一并返回清理键）；否则按业务键唯一匹配回退；歧义/无匹配 → 0（不清理在途）。
    [[nodiscard]] int resolve_bank_balance_pending(const BankBalanceBusinessKey& keys,
                                                   int32_t echoed_request_id,
                                                   int32_t* platform_request_id);

    /// 银行余额查询统一写帧出口（#934）：写 `dztrader::FRAME_TD_BANK_BALANCE_RSP` 一次。
    /// 不落库、不刷新资金、不发通知。
    void emit_bank_balance_rsp(int32_t platform_request_id,
                               std::string_view bank_id,
                               std::string_view bank_account,
                               std::string_view currency_id,
                               int error_id,
                               const std::string& error_msg,
                               std::optional<double> bank_use_amount,
                               std::optional<double> bank_fetch_amount,
                               int32_t time);
    /// 10 秒超时收口（#934）：只清在途并记 WARN，不写帧。
    void on_bank_balance_timeout(int ctp_request_id);
    /// 取消银行余额查询超时定时器（幂等）。
    void cancel_bank_balance_timer();

    /// 银行发起/冲正事件去重（#936）：键已见过返回 true（重复只记日志丢弃，不置脏/不通知）；
    /// 否则登记并保留最近 64 条业务键（FIFO）。
    [[nodiscard]] bool bank_event_is_duplicate(const std::string& key);
    /// 银行发起/冲正公共通知出口（#936）：`notify_` 非空时调用一次（popup=false），
    /// 异常不逃逸；通知与去重不依赖 Ready。
    void notify_bank_event(dztrader::NotifyLevel level,
                           const std::string& message,
                           std::string_view event_name);

    // === 注入依赖（成员名保持与原 AccountSession 字段一致以便逐字搬移函数体） ===
    const std::string& account_id_;
    const std::string& account_display_name_;
    const std::string& broker_id_;
    std::string& password_;  ///< 会话内存登录密码（U 改密成功回写，登录链读同一串）
    const int32_t& trading_day_;
    const int32_t& session_session_id_;
    int32_t& request_id_;  ///< 会话级 CTP nRequestID 递增计数器
    const uint64_t& generation_;
    const std::shared_ptr<void>& alive_token_;
    CThostFtdcTraderApi*& api_;
    shm::MultiWriter& event_writer_;
    dztrader::core::TimerQueue& timer_queue_;
    const TdStateMachine& state_machine_;
    const TdNotifyFn& notify_;

    // === 自有状态（原样搬移） ===
    /// 改密在途表（#931）：key = CTP `nRequestID`。收到对应终态 OnRsp / OnRspError 后 erase；
    /// `disconnect()` 与 `on_front_disconnected()` 清空（断线后迟到的响应不回写会话/配置）。
    std::unordered_map<int, PendingPasswordUpdate> password_pending_;
    /// 出入金在途表（#932）：key = CTP `nRequestID`；断线/重连与改密同在途清理处清空。
    std::unordered_map<int, PendingTransfer> transfer_pending_;
    /// 出入金终态去重（#932）：保留最近 64 条已结算键及其 FIFO 顺序。
    BoundedKeySet transfer_settled_;
    /// 银行余额查询在途表（#934）：key = CTP `nRequestID`；每账户同时在途至多一笔。
    std::unordered_map<int, PendingBankBalance> bank_balance_pending_;
    /// 银行余额查询终态去重（#934）：保留最近 64 条已结算键及其 FIFO 顺序。
    BoundedKeySet bank_balance_settled_;
    /// 银行发起/冲正事件去重（#936）：保留最近 64 条业务键及其 FIFO 顺序。
    BoundedKeySet bank_event_settled_;
    /// 银行余额查询 10 秒超时定时器 id（0 = 无挂起）。
    dztrader::core::TimerQueue::TimerId bank_balance_timer_id_ = 0;
    /// 登录密码回写回调（#931；空 = 不回调）：
    /// `TdApi::connect_account_by_id` 注入 `sync_account_password(account_id, new_password)`。
    std::function<void(const std::string&)> login_password_sync_;
    /// 资金事件引发的查询置脏意图（组合根 drain 后置脏查询通道）。
    QueryDirtyFlags query_dirty_;
};

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_FUND_OPERATIONS_H_
