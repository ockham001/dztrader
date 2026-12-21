#ifndef DZTRADER_WEBUI_STRATEGY_DOMAIN_SERVICE_H_
#define DZTRADER_WEBUI_STRATEGY_DOMAIN_SERVICE_H_

#include <cstdint>
#include <functional>
#include <map>
#include <string>

#include <nlohmann/json.hpp>

namespace dztrader::webui {

/// 策略注册结果领域服务（契约 process RTN_STRATEGY_REGISTER / 契约 rest §2.14 /
/// 契约 webui-ws §2.3）：
/// - 维护 request_id → 发起 POST /api/strategies 的用户映射（进程内唯一、正整数自增）；
/// - 收到 RTN_STRATEGY_REGISTER 时按 request_id 找到发起用户，经 sender 回调定向发送
///   WS strategy_register_result（`{request_id, ok, code?, error?}`）；ok=true 不带
///   code/error；未知 request_id 丢弃（WARN）。
/// 线程安全：与 REST/WS 回调同在主 IO 线程串行执行（drogon thread_num=1），不加锁。
class StrategyDomainService {
public:
    using Sender = std::function<void(const std::string& user_id, const nlohmann::json& payload)>;

    explicit StrategyDomainService(Sender sender);

    /// 分配正整数 request_id 并登记发起用户。
    int64_t create_request(const std::string& user_id);

    /// 取消登记（写帧失败时调用，避免残留 pending）。
    void cancel_request(int64_t request_id);

    /// 处理 RTN_STRATEGY_REGISTER payload，并向发起用户定向发送 strategy_register_result。
    void on_rtn_strategy_register(const nlohmann::json& payload);

private:
    Sender sender_;
    std::map<int64_t, std::string> pending_;
    int64_t next_request_id_ = 1;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_STRATEGY_DOMAIN_SERVICE_H_
