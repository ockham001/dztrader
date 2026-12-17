#ifndef DZTRADER_WEBUI_TESTS_TEXT_CAPTURING_SINK_H_
#define DZTRADER_WEBUI_TESTS_TEXT_CAPTURING_SINK_H_

/**
 * @file text_capturing_sink.h
 * @brief 捕获全部 spdlog 日志文本的测试 sink（#934）：controller 用例断言日志不回显密码值/整 body。
 *
 * 共享测试头：`td_transfer_controller_test` / `td_password_controller_test` /
 * `td_bank_balance_controller_test` 共用（`docs/unit-test-standard.md` §5.4 已登记）；单一实现
 * 避免多份捕获实现随 spdlog 形态漂移。
 */

#include <spdlog/details/log_msg.h>
#include <spdlog/sinks/base_sink.h>

#include <mutex>
#include <string>
#include <vector>

namespace dztrader::webui {

/// 捕获全部日志文本（`lines`）：仅用于测试断言，不参与生产。
class TextCapturingSink : public spdlog::sinks::base_sink<std::mutex> {
public:
    std::vector<std::string> lines;

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        lines.emplace_back(msg.payload.data(), msg.payload.size());
    }
    void flush_() override {}
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_TESTS_TEXT_CAPTURING_SINK_H_
