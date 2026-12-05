// #623：`parse_exchange_id` 收敛到 `libs/core` 交易所注册表后的**行为等价**回归网。
//
// 为什么不并进 `td_position_test.cpp`：该文件的断言是 #623 的验收基准（断言未修改），
// 新增用例不塞进基准文件；这里只补注册表引入后才会暴露的边界——注册表比旧枚举多了
// SSE/SZSE/BSE 三个股票所，而 td 侧旧实现只认 6 个期货所，返回值映射必须逐字等价。

#include "td/td_position.h"

#include <gtest/gtest.h>

using namespace dztrader::ctp;

TEST(ParseExchangeIdRegistryTest, CnFuturesExchangesKeepLegacyMapping) {
    EXPECT_EQ(parse_exchange_id("SHFE"), Exchange::SHFE);
    EXPECT_EQ(parse_exchange_id("INE"), Exchange::INE);
    EXPECT_EQ(parse_exchange_id("CFFEX"), Exchange::CFFEX);
    EXPECT_EQ(parse_exchange_id("DCE"), Exchange::DCE);
    EXPECT_EQ(parse_exchange_id("CZCE"), Exchange::CZCE);
    EXPECT_EQ(parse_exchange_id("GFEX"), Exchange::GFEX);

    // 逐字节匹配: 大小写 / 空白 / 别名都不得被归一化命中
    EXPECT_EQ(parse_exchange_id("shfe"), Exchange::Unknown);
    EXPECT_EQ(parse_exchange_id("Shfe"), Exchange::Unknown);
    EXPECT_EQ(parse_exchange_id("SHFE "), Exchange::Unknown);
    EXPECT_EQ(parse_exchange_id(" SHFE"), Exchange::Unknown);
    EXPECT_EQ(parse_exchange_id("SH"), Exchange::Unknown);
}

TEST(ParseExchangeIdRegistryTest, RegisteredNonFuturesExchangesStayUnknownOnCtpSide) {
    // 注册表新增的股票所是给 instruments 后缀判定用的；CTP ExchangeID 只有期货所，
    // 旧实现对这些串同样返回 Unknown —— 迁移不得改变返回值映射。
    EXPECT_EQ(parse_exchange_id("SSE"), Exchange::Unknown);
    EXPECT_EQ(parse_exchange_id("SZSE"), Exchange::Unknown);
    EXPECT_EQ(parse_exchange_id("BSE"), Exchange::Unknown);
}

TEST(ParseExchangeIdRegistryTest, UnregisteredAndNullStayUnknown) {
    EXPECT_EQ(parse_exchange_id(nullptr), Exchange::Unknown);
    EXPECT_EQ(parse_exchange_id(""), Exchange::Unknown);
    EXPECT_EQ(parse_exchange_id("UNKNOWN"), Exchange::Unknown);
    EXPECT_EQ(parse_exchange_id("NYSE"), Exchange::Unknown);
    EXPECT_EQ(parse_exchange_id("CME"), Exchange::Unknown);
}

TEST(ParseExchangeIdRegistryTest, SplitTodayYdWhitelistUnchanged) {
    // ADR 0069 决策 6：平今昨拆分白名单只有 SHFE / INE，其余（含未识别）一律 false。
    EXPECT_TRUE(is_today_yd_split_exchange(Exchange::SHFE));
    EXPECT_TRUE(is_today_yd_split_exchange(Exchange::INE));
    EXPECT_FALSE(is_today_yd_split_exchange(Exchange::CFFEX));
    EXPECT_FALSE(is_today_yd_split_exchange(Exchange::DCE));
    EXPECT_FALSE(is_today_yd_split_exchange(Exchange::CZCE));
    EXPECT_FALSE(is_today_yd_split_exchange(Exchange::GFEX));
    EXPECT_FALSE(is_today_yd_split_exchange(Exchange::Unknown));
    // 注册表里的股票所即便被解析出来也不在白名单内（防御性：CTP 侧当前解析成 Unknown）
    EXPECT_FALSE(is_today_yd_split_exchange(Exchange::SSE));
}
