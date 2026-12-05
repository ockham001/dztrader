// 交易所注册表（libs/core）: 单一真相源的内容与判定边界。
// 表内容契约见 ADR 0071 决策 2 与 issue #623 的行为要求。
//
// 注册表行的唯一性（id / 枚举不重复）由 exchange.h 的编译期 static_assert 守卫，
// 这里只断言对外行为，不依赖表的存储形态。

#include <dztrader/core/exchange.h>

#include <gtest/gtest.h>

#include <string_view>

using namespace dztrader;

namespace {

// 当前覆盖的全部交易所：id -> (枚举, is_cn_futures)。
// 后续接外盘时这是「增量补行」的清单——新增交易所时在此补一行即可（注册表本身也要补）。
constexpr struct {
    const char* id;
    Exchange exchange;
    bool is_cn_futures;
} kExpectedExchanges[] = {
    // 国内 6 个期货交易所：instrument_id 不加后缀
    {"SHFE", Exchange::SHFE, true},
    {"DCE", Exchange::DCE, true},
    {"CZCE", Exchange::CZCE, true},
    {"CFFEX", Exchange::CFFEX, true},
    {"INE", Exchange::INE, true},
    {"GFEX", Exchange::GFEX, true},
    // 沪深北 3 个股票交易所：instrument_id 加 `.交易所id` 后缀
    {"SSE", Exchange::SSE, false},
    {"SZSE", Exchange::SZSE, false},
    {"BSE", Exchange::BSE, false},
};

}  // namespace

TEST(ExchangeRegistryTest, RegisteredRowsMatchExpectedMapping) {
    for (const auto& expected : kExpectedExchanges) {
        SCOPED_TRACE(expected.id);
        const ExchangeInfo* info = find_exchange(expected.id);
        ASSERT_NE(info, nullptr);
        EXPECT_EQ(info->id, expected.id);
        EXPECT_EQ(info->exchange, expected.exchange);
        EXPECT_EQ(info->is_cn_futures, expected.is_cn_futures);
        EXPECT_EQ(is_cn_futures(expected.id), expected.is_cn_futures);
    }
}

TEST(ExchangeRegistryTest, UnregisteredIdsFailClosed) {
    for (const char* id : {"", "UNKNOWN", "NYSE", "CME", "SGE"}) {
        SCOPED_TRACE(id);
        EXPECT_EQ(find_exchange(id), nullptr);
        EXPECT_FALSE(is_cn_futures(id));
    }
}

TEST(ExchangeRegistryTest, MatchingIsByteExact) {
    // 不做大小写归一化: "shfe" / "Shfe" 都不是 "SHFE"
    EXPECT_EQ(find_exchange("shfe"), nullptr);
    EXPECT_EQ(find_exchange("Shfe"), nullptr);
    EXPECT_FALSE(is_cn_futures("shfe"));
    EXPECT_FALSE(is_cn_futures("Sse"));
    // 不做去空白: 前导/尾随空格都不是原 ID
    EXPECT_EQ(find_exchange("SHFE "), nullptr);
    EXPECT_EQ(find_exchange(" SHFE"), nullptr);
    EXPECT_FALSE(is_cn_futures("SHFE "));
    // 别名映射同样不做: "SH" 不是 SHFE
    EXPECT_EQ(find_exchange("SH"), nullptr);
    // 内嵌 NUL: 长度不同即不匹配（std::string_view 按 (长度, 字节) 比较）
    EXPECT_EQ(find_exchange(std::string_view{"SHFE\0", 5}), nullptr);
    // 正例: 逐字节相同的 ID 命中
    EXPECT_NE(find_exchange("SHFE"), nullptr);
    EXPECT_NE(find_exchange(std::string_view{"SHFE", 4}), nullptr);
}
