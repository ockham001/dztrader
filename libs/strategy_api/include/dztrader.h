/**
 * @file dztrader.h
 * @brief dztrader 策略接口 — 综合头文件（策略便捷入口）
 *
 * 包含所有策略接口头文件：`dz_*` C ABI 函数 + C++ 类型层 + C++ 模板策略引擎。
 *
 * C 接口使用示例：
 * @code
 *   #include <dztrader.h>
 *   dztrader::Context* ctx = dz_init();
 *   if (ctx == NULL) { return; } // dz_errcode()/dz_errmsg() 报告原因
 *   dz_wait(ctx);
 *   const dztrader::FrameHeader* hdr = dz_next_event(ctx);
 *   dz_release(ctx);
 * @endcode
 *
 * C++ 引擎使用示例（见 dztrader/strategy_engine.h）：
 * @code
 *   struct MyStrategy : dztrader::StrategyBase {
 *       void on_start(dztrader::Context* ctx) override {}
 *       void on_tick(const dztrader::Tick& tick) override {}
 *   };
 *   int main() {
 *       MyStrategy s;
 *       return dztrader::run_strategy(s);
 *   }
 * @endcode
 */
#ifndef DZTRADER_H_
#define DZTRADER_H_

#include <dztrader/api.h>
#include <dztrader/strategy_base.h>
#include <dztrader/strategy_engine.h>

#endif /* DZTRADER_H_ */
