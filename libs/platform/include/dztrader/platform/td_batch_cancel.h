#ifndef DZTRADER_PLATFORM_TD_BATCH_CANCEL_H_
#define DZTRADER_PLATFORM_TD_BATCH_CANCEL_H_

/**
 * @file td_batch_cancel.h
 * @brief 批量撤单 payload（帧 `dztrader::FRAME_TD_BATCH_CANCEL_REQ` / `_RSP`，契约 td-order
 *        「批量撤单」）：两帧均为无 `instance_id` 的 `dztrader::ExtFrameHeader` JSON ext 帧，
 *        事件通道广播，接收方按 payload `account_id` 过滤。
 *
 * 为什么需要 RSP（而不是像手工撤单那样纯 fire-and-forget）：合规文档 5.5.2 条的留证物要求
 * 「已受理 n 笔 / 已跳过 m 笔」，而「跳过」的判据（leg 已终态）只在 td 进程内
 * （`ReportFilter` 的 leg 槽状态），dzweb 读不到。没有 RSP 就只能二选一：让 dzweb 按库里
 * 的父单聚合状态自己猜（会漏掉「父单未终态但个别 leg 已终态」这个真实形态，而恰恰是它让
 * 返回值对不上），或者只回 `{ok:true}` 不给计数（达不到 §5.5.2 的留证物要求）。
 *
 * 关联键是 `request_id`：dzweb 生成、td 原样回传。**不复用 order_id**——批量撤单不涉及
 * 单一委托，且 order_id 是全局唯一的父单编号，拿它当请求标识会与委托编号空间混淆。
 *
 * 字段 schema 的真相源是契约 td-order；改动必须同步契约与
 * libs/platform/tests/td_batch_cancel_test.cpp 的 GoldenJson 断言。
 */

#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

namespace dztrader::platform {

/// 批量撤单请求（dzweb → td）。JSON key 顺序 = 字段声明顺序（GoldenJson 锁定）。
///
/// **范围按条件而非勾选**（合规文档 5.5.2 条 / 契约 td-order「批量撤单」）：不给 `order_id`
/// 数组——前端若要按勾选撤，
/// 循环调既有的单笔撤单端点（契约 rest §2.9.13）即可，不必让批量端点变成两个语义。
struct BatchCancelReq {
    /// 目标交易账户 ID（必填）：路由键 + 撤单范围（该账户的全部可撤委托）
    std::string account_id;
    /// 合约过滤（选填）：非空 = 只撤该合约的委托；空串 = 该账户全部可撤委托
    std::string instrument_id;
    /// 请求追踪 ID（必填，dzweb 生成；td 原样回传，关联 RSP）
    int64_t request_id = 0;

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(BatchCancelReq,
                                                account_id,
                                                instrument_id,
                                                request_id)
};

/// 批量撤单响应（td → dzweb）。`request_id` 原样回传以关联请求。
///
/// 两个计数的口径是**父单**（一笔逻辑委托 = 一个 `order_id`），不是 leg：用户点「批量撤单」
/// 看到的是委托列表的行，所以「已受理 3 笔」必须与列表里变灰的 3 行对得上。leg 粒度的跳过
/// 发生在 td 内部（父单下部分 leg 已终态时，只对该父单的未终态 leg 各发一次撤单请求），
/// 只要该父单**至少有一个** leg 的撤单被发出，父单就计入 `accepted`；父单**全部** leg 已终态
/// 则计入 `skipped`（正常竞态，不是错误）；父单有可撤 leg 但**一条都没发出去**（柜台拒绝
/// 发送 / 本地定位失败）计入 `failed`（要排查）。
///
/// 因此恒有 `matched == accepted + skipped + failed`，四个计数自洽可验。`leg_failed` 是
/// leg 级的失败明细，与 `failed` 不互斥：某父单 2 个 leg 中 1 个发出、1 个失败 → 计入
/// `accepted`，同时 `leg_failed = 1`。
struct BatchCancelRsp {
    /// 原样回传请求的追踪 ID
    int64_t request_id = 0;
    /// 目标交易账户 ID（原样回传，便于多账户并发时区分）
    std::string account_id;
    /// 实际生效的合约过滤（原样回传；空串 = 全账户）
    std::string instrument_id;
    /// 条件匹配到的父单总数（= accepted + skipped + failed）
    int32_t matched = 0;
    /// 已受理：至少一条撤单请求已发往柜台。等待异步 `ORDER_REPORT` 定终态。
    int32_t accepted = 0;
    /// 已跳过：该父单全部 leg 已终态（已成交 / 已撤 / 部分成交后终止），无需发送。
    int32_t skipped = 0;
    /// 发送失败：有可撤 leg 但一条撤单请求都没发出去（柜台拒绝发送 / 本地定位失败）。
    int32_t failed = 0;
    /// 发送失败的 leg 数（有可撤 leg 但 `ReqOrderAction` 返回非 0 或本地定位失败）。
    /// 与 `accepted` 不互斥：某父单 2 个 leg 中 1 个发出、1 个失败 → 计入 accepted 且
    /// leg_failed=1。
    int32_t leg_failed = 0;
    /// 非 0 = **本网关未执行**这次请求，见 error_msg。只有两种来源：
    /// - 账户已配置但无运行中会话 → `error_msg = "no_session"`；
    /// - 账户有会话但未就绪 / 活委托基准不可用 → `error_msg = "not_ready"`。
    ///
    /// 此时四个计数恒 0 且彼此自洽（`0 == 0 + 0 + 0`）。**注意**：payload 解析失败、
    /// `request_id` / `account_id` 缺失、以及 `account_id` 不属于本进程配置这三种情形
    /// **不产生 RSP**（没有可靠的关联键，或该请求属于另一个网关），只记日志。
    int32_t error_id = 0;
    /// 错误描述（UTF-8；成功为空串）。只用于日志与诊断，**不**进 REST 响应体
    /// （契约 rest §2.9.15 的 502 只带通用 `error` 文案）。
    std::string error_msg;

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(BatchCancelRsp,
                                                request_id,
                                                account_id,
                                                instrument_id,
                                                matched,
                                                accepted,
                                                skipped,
                                                failed,
                                                leg_failed,
                                                error_id,
                                                error_msg)
};

}  // namespace dztrader::platform

#endif  // DZTRADER_PLATFORM_TD_BATCH_CANCEL_H_
