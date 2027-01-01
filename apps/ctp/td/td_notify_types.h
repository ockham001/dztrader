#ifndef DZTRADER_CTP_TD_NOTIFY_TYPES_H_
#define DZTRADER_CTP_TD_NOTIFY_TYPES_H_

#include <functional>
#include <string>

#include <dztrader/types.h>  // dztrader::NotifyLevel

namespace dztrader::ctp {

/// td 进程内 UI 通知回调（与 platform::NotifyUi 的 error/warn/info 同参）。
/// 唯一类型真相源：持久化失败分级（PersistWriter）、登录 flush 屏障超时
/// （run_flush_barrier）、账户会话通知（AccountSession）都别名到本类型，禁止各自
/// 重复定义同签名的 std::function。
///
/// 线程约定由调用方声明：PersistWriter 可能从 Writer 线程或 enqueue 调用线程触发，
/// 实现方须线程安全；登录收尾/账户会话路径在 TdApi 主循环线程同步调用。
///
/// **账户维度不在本签名里**（`account_id`）：会话级通知的账户维度由 `TdApi` 构造
/// `AccountSession` 时传入的 lambda 捕获 `account_id`，再作为 `NotifyUi::notify` 的第 4 实参
/// 写进 payload（契约 notify-ui 可选字段，参与 dzweb 折叠指纹——ADR 0080 决策 7）。
/// 进程级回调（PersistWriter 的持久化失败）不带该维度，与账户无关。
using TdNotifyFn =
    std::function<void(dztrader::NotifyLevel level, const std::string& message, bool popup)>;

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_NOTIFY_TYPES_H_
