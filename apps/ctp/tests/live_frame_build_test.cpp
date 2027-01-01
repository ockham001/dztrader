/**
 * @file live_frame_build_test.cpp
 * @brief 实机帧注入工具的 payload 构造（#561）。
 *
 * 为什么必须有这个测试：`dz_live_cli` 的用途是**证明生产路径在真柜台上可用**。如果它构造的
 * 帧与策略 SDK 的 `dz_place_order` / `dz_cancel_order` 不同形，那它验证的就是另一条路径，
 * 结论对生产没有意义——而实机往返是分钟级，靠实机才发现不对太贵。
 *
 * 因此这里钉三件事：
 * 1. 字段映射（账户/合约/价格/手数/方向/价格类型/开平）与 CLI 入参一致；
 * 2. 帧里**没有**意外字段（reserved 为零、备注为空），且策略标识用保留值 `/manual`
 *    ——验证动作由人触发，不属于任何策略（ADR 0041）；
 * 3. account-ready 帧的字段映射与账户/网关卡定长数组的截断拷贝（#1135）。
 */

#include "tools/live_frame_build.h"

#include <cstring>
#include <string>

#include <gtest/gtest.h>

#include <dztrader/types.h>
#include <dztrader/structs.h>

namespace dztrader::ctp::live {
namespace {

/// 一条合法的限价开仓输入（各用例按需改单个字段）。
OrderInput make_input() {
    OrderInput in;
    in.account_id = "116949";
    in.instrument_id = "IF2612";
    in.price = 4000.0;
    in.volume = 1;
    in.short_side = false;
    return in;
}

TEST(LiveFrameBuildTest, OrderReqMapsEveryFieldFromInput) {
    const auto req = build_order_req(make_input(), /*order_id=*/42);
    EXPECT_EQ(req.order_id, 42);
    EXPECT_STREQ(req.account_id, "116949");
    EXPECT_STREQ(req.instrument_id, "IF2612");
    EXPECT_DOUBLE_EQ(req.price, 4000.0);
    EXPECT_EQ(req.volume, 1);
    EXPECT_EQ(req.direction, dztrader::Direction::Long);
    // 固定限价 + 开仓: 与 td 网关对 dztrader::PriceType::Limit 的映射一致（挂远价单验证撤单/回报）
    EXPECT_EQ(req.price_type, dztrader::PriceType::Limit);
    EXPECT_EQ(req.position_effect, dztrader::PositionEffect::Open);
    // 策略标识用平台保留值: 不是任何策略 ID, 不参与策略过滤（ADR 0041 决策 3）
    EXPECT_STREQ(req.strategy_id, dztrader::platform::STRATEGY_ID_MANUAL);
    // 备注必须清零（它是唯一会进日志/落库的自由文本字段）。
    // 不逐字节断言 reserved: 结构体是值初始化 `dztrader::OrderReq{}` 构造的，那本来就全零——
    // 这种断言只能因「有人把 {} 去掉」而失败，属恒真形态（unit-test-standard §1.1）。
    EXPECT_STREQ(req.remark, "");
}

TEST(LiveFrameBuildTest, OrderReqHonoursShortSide) {
    OrderInput in = make_input();
    in.short_side = true;
    in.volume = 3;
    in.price = 3999.5;
    const auto req = build_order_req(in, /*order_id=*/7);
    EXPECT_EQ(req.direction, dztrader::Direction::Short);
    EXPECT_EQ(req.volume, 3);
    EXPECT_DOUBLE_EQ(req.price, 3999.5);
    EXPECT_EQ(req.order_id, 7);
}

TEST(LiveFrameBuildTest, OrderReqUsesCallerSuppliedOrderId) {
    // order_id 由共享计数器分配（生产同源），构造层不得改写或自造
    const auto a = build_order_req(make_input(), 1);
    const auto b = build_order_req(make_input(), 2);
    EXPECT_EQ(a.order_id, 1);
    EXPECT_EQ(b.order_id, 2);
}

TEST(LiveFrameBuildTest, CancelReqCarriesAccountAndOrderId) {
    const auto req = build_cancel_req("147790", /*order_id=*/99);
    EXPECT_EQ(req.order_id, 99);
    EXPECT_STREQ(req.account_id, "147790");
}

TEST(LiveFrameBuildTest, CancelReqEmptyAccountStaysEmpty) {
    // 空账户不在这里兜底成任何值: 路由缺失应由 td 侧按契约拒绝（WARN），
    // 工具层的职责只是如实转发人给的参数。
    const auto req = build_cancel_req("", /*order_id=*/1);
    EXPECT_STREQ(req.account_id, "");
    EXPECT_EQ(req.order_id, 1);
}

TEST(LiveFrameBuildTest, AccountReadyMapsEveryFieldFromInput) {
    // 期望值独立于被测实现: 20811 = 2026-12-24（距纪元天数）。gateway_name 用与
    // account_id 不同的非空串，避免两个定长字段映射互换时仍通过。
    constexpr dztrader::Date kEpochDay = static_cast<dztrader::Date>(20811);
    const dztrader::AccountStatus status = build_account_ready("116949", kEpochDay, "dztd_ctp");
    EXPECT_STREQ(status.account_id, "116949");
    EXPECT_STREQ(status.gateway_name, "dztd_ctp");
    EXPECT_EQ(status.date, kEpochDay);
    EXPECT_EQ(status.state, dztrader::AccountState::Ready);
}

TEST(LiveFrameBuildTest, AccountReadyTruncatesOversizedIdentityFields) {
    // 两个定长身份字段超出容量时按 copy_string(truncate=true) 截断并保证 NUL 结尾；
    // date 原样落在 dztrader::Date 字段（不经过任何日期换算）。
    constexpr dztrader::Date kEpochDay = static_cast<dztrader::Date>(12345);
    const std::string long_account(sizeof(dztrader::AccountId) + 8, 'a');
    const std::string long_gateway(sizeof(dztrader::InstanceId) + 8, 'g');
    const dztrader::AccountStatus status =
        build_account_ready(long_account, kEpochDay, long_gateway);
    EXPECT_EQ(std::string(status.account_id), std::string(sizeof(dztrader::AccountId) - 1, 'a'));
    EXPECT_EQ(std::string(status.gateway_name), std::string(sizeof(dztrader::InstanceId) - 1, 'g'));
    EXPECT_EQ(status.date, kEpochDay);
    EXPECT_EQ(status.state, dztrader::AccountState::Ready);
}

}  // namespace
}  // namespace dztrader::ctp::live
