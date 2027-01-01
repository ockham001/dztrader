/**
 * @file strategy_base.h
 * @brief 策略空默认实现 - 各回调签名速查与可选基类
 *
 * 仅实现部分回调的策略可继承它补齐默认空实现; 引擎
 * (dztrader/strategy_engine.h) 按鸭子类型接入, 继承与否不影响任何行为。
 * 注意: 继承本类的策略, 引擎启动自检行的可选回调探测恒为 yes
 * (基类提供了全部空实现), 拼写错误的 override 由编译器 override 检查兜底。
 */
#ifndef DZTRADER_STRATEGY_BASE_H_
#define DZTRADER_STRATEGY_BASE_H_

#include <dztrader/api.h>
#include <dztrader/types.h>
#include <dztrader/error_code.h>
#include <dztrader/structs.h>

#include <string_view>

namespace dztrader {

class StrategyBase {
public:
    virtual ~StrategyBase() = default;

    virtual void on_start(dztrader::Context* ctx) { (void)ctx; }
    virtual void on_stop() {}
    virtual void on_tick(const dztrader::Tick& tick) { (void)tick; }
    virtual void on_trade_report(const dztrader::TradeReport& trade_report) { (void)trade_report; }
    virtual void on_order_report(const dztrader::OrderReport& order_report) { (void)order_report; }
    virtual void on_position_info(const dztrader::PositionInfo& position_info) {
        (void)position_info;
    }
    virtual void on_trading_account(const dztrader::TradingAccount& account) { (void)account; }
    virtual void on_schedule(const dztrader::ScheduleEvent& timer_event) { (void)timer_event; }
    virtual void on_ui_input(std::string_view data) { (void)data; }
    virtual void on_account_status(const dztrader::AccountStatus& status) { (void)status; }
    virtual void on_error(dztrader::ErrorCode errcode, std::string_view message) {
        (void)errcode;
        (void)message;
    }
};

}  // namespace dztrader

#endif /* DZTRADER_STRATEGY_BASE_H_ */
