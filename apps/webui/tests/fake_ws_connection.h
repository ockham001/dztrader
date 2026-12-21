#ifndef DZTRADER_WEBUI_TESTS_FAKE_WS_CONNECTION_H_
#define DZTRADER_WEBUI_TESTS_FAKE_WS_CONNECTION_H_

#include <drogon/WebSocketConnection.h>
#include <trantor/net/InetAddress.h>

#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace dztrader::test {

/// 假 WS 连接：按顺序记录 send 的文本消息（`sent`）；`throw_on_send=true` 时 send 抛异常
/// （测试单连接发送失败隔离 / 连续失败退订）；`closed` 记录 shutdown/forceClose 调用。
/// drogon 的 WebSocketConnection 是纯虚接口但依赖框架，WsController 用例通过本假连接
/// 捕获发送序列（`ws_controller_td_recent_test` / `strategy_controller_test` /
/// `ws_strategy_output_test` 共用，避免三份逐字副本漂移）。
class FakeWebSocketConnection : public drogon::WebSocketConnection {
public:
    std::vector<std::string> sent;
    bool throw_on_send = false;
    bool closed = false;

    void send(const char* msg, uint64_t len, drogon::WebSocketMessageType) override {
        if (throw_on_send) {
            throw std::runtime_error("fake send failure");
        }
        sent.emplace_back(msg, static_cast<size_t>(len));
    }
    void send(std::string_view msg, drogon::WebSocketMessageType) override {
        if (throw_on_send) {
            throw std::runtime_error("fake send failure");
        }
        sent.emplace_back(msg);
    }
    void sendJson(const Json::Value&, drogon::WebSocketMessageType) override {}
    const trantor::InetAddress& localAddr() const override { return address_; }
    const trantor::InetAddress& peerAddr() const override { return address_; }
    bool connected() const override { return true; }
    bool disconnected() const override { return false; }
    void shutdown(drogon::CloseCode, const std::string&) override { closed = true; }
    void forceClose() override { closed = true; }
    void setPingMessage(const std::string&, const std::chrono::duration<double>&) override {}
    void disablePing() override {}

    trantor::InetAddress address_;
};

}  // namespace dztrader::test

#endif  // DZTRADER_WEBUI_TESTS_FAKE_WS_CONNECTION_H_
