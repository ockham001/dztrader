// 交易所注册表（libs/core）: 单一真相源的内容与判定边界。
// 表内容契约见 ADR 0071 决策 2 与 issue #623 的行为要求。

#include <dztrader/core/exchange.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <iterator>
#include <string>
#include <string_view>

using namespace dztrader;

namespace {

// 国内 6 个期货交易所: is_cn_futures 必须为 true（instrument_id 不加后缀）
constexpr const char* kCnFuturesIds[] = {"SHFE", "DCE", "CZCE", "CFFEX", "INE", "GFEX"};

// 沪深北三个股票交易所: 已登记但 is_cn_futures 必须为 false（instrument_id 加后缀）
constexpr const char* kStockExchangeIds[] = {"SSE", "SZSE", "BSE"};

}  // namespace

TEST(ExchangeRegistryTest, CnFuturesExchangesAreRegisteredAndFlagged) {
    for (const char* id : kCnFuturesIds) {
        SCOPED_TRACE(id);
        const ExchangeInfo* info = find_exchange(id);
        ASSERT_NE(info, nullptr);
        EXPECT_EQ(info->id, id);
        EXPECT_TRUE(info->is_cn_futures);
        EXPECT_TRUE(is_cn_futures(id));
    }
}

TEST(ExchangeRegistryTest, StockExchangesAreRegisteredButNotCnFutures) {
    for (const char* id : kStockExchangeIds) {
        SCOPED_TRACE(id);
        const ExchangeInfo* info = find_exchange(id);
        ASSERT_NE(info, nullptr);
        EXPECT_EQ(info->id, id);
        EXPECT_FALSE(info->is_cn_futures);
        EXPECT_FALSE(is_cn_futures(id));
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

TEST(ExchangeRegistryTest, RegisteredIdsMapToDistinctEnumValues) {
    const struct {
        const char* id;
        Exchange expected;
    } kCases[] = {
        {"SHFE", Exchange::SHFE}, {"INE", Exchange::INE},   {"CFFEX", Exchange::CFFEX},
        {"DCE", Exchange::DCE},   {"CZCE", Exchange::CZCE}, {"GFEX", Exchange::GFEX},
        {"SSE", Exchange::SSE},   {"SZSE", Exchange::SZSE}, {"BSE", Exchange::BSE},
    };
    for (const auto& c : kCases) {
        SCOPED_TRACE(c.id);
        const ExchangeInfo* info = find_exchange(c.id);
        ASSERT_NE(info, nullptr);
        EXPECT_EQ(info->exchange, c.expected);
    }
}

TEST(ExchangeRegistryTest, RegistryRowsAreUnique) {
    // 注册表是单一真相源：重复 id 会让 find_exchange 静默只命中第一行（另一行形同虚设），
    // 重复枚举会让「id ↔ 枚举」不再一一对应。两者都必须在加行时就红。
    const auto& rows = exchange_internal::kExchangeRegistry;
    for (std::size_t i = 0; i < std::size(rows); ++i) {
        for (std::size_t j = i + 1; j < std::size(rows); ++j) {
            SCOPED_TRACE(static_cast<std::string>(rows[i].id) + " vs " +
                         static_cast<std::string>(rows[j].id));
            EXPECT_NE(rows[i].id, rows[j].id);
            EXPECT_NE(rows[i].exchange, rows[j].exchange);
        }
    }
}
