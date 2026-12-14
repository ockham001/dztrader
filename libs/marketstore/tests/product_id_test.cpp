/**
 * @file product_id_test.cpp
 * @brief `product_id` 重建规则：全量 CTP 原生数据回归 + 各编码族 / 失败路径单测（#815）
 *
 * 两类断言，都只看公开接口 `derive_product_id`：
 *
 * 1. **全量 oracle 回归**（AC 核心）：入库 fixture
 *    `tests/data/instruments_product_id_oracle.csv` 由 `scripts/export_product_id_oracle.py`
 *    从开发库 `instruments` 全表机械导出（提取时 29,444 行 / 2026-12-12），逐行以柜台原生
 *    `product_id` 为期望值断言零不匹配。oracle 是独立数据源（柜台给的列），不是本实现的
 *    派生值，因此回归对规则错误有判别力。fixture 里不参与重建的品类只有 `spread` /
 *    `unknown`（提供商不提供，按《帧契约：合约信息》§5.2 显式排除）：断言返回
 *    `excluded_product_class`（正常排除，不算失败），避免把「不该重建」与「规则解析不出」
 *    混为一谈。证券六类同样不参与重建（没有 CTP 原生值，不在 oracle 里），由下面的编码族 /
 *    失败路径单测覆盖。
 * 2. **编码族与失败路径单测**：期货带 `F` 后缀、TAS、期权带组合段、郑商所期权按看涨/看跌
 *    分别编码、CFFEX 无后缀，以及非国内期货所 / 排除品类 / 无法解析形态的显式原因短码。
 *
 * fixture 完整性由元数据自证（`source_rows` == 数据行数、`class_counts` == 逐类实际计数、
 * 表头列清单一致），防止导出丢行/换列后回归静默变绿。fixture 路径由 CMake 注入
 * （`DZ_MARKETSTORE_TEST_DATA_DIR`，见 `libs/marketstore/CMakeLists.txt`）——CI 没有
 * `.dztrader_dev/` 开发库，测试不得读它。
 */
#include <gtest/gtest.h>

#include <charconv>
#include <cstddef>
#include <format>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <dztrader/marketstore/product_id.h>

#ifndef DZ_MARKETSTORE_TEST_DATA_DIR
#error "DZ_MARKETSTORE_TEST_DATA_DIR must be defined by libs/marketstore/CMakeLists.txt"
#endif

namespace dztrader::marketstore {
namespace {

constexpr std::string_view kOracleColumns =
    "instrument_id,exchange_id,product_class,product_id,option_type";

/// 导出时的全表行数（2026-12-12 / `.dztrader_dev/db/market.db`；提取时现取，不是常量假设）。
constexpr std::size_t kOracleExportedRows = 29444;

/// 按契约 §5.2 不参与重建的品类（提供商不支持套利/组合与 EFP 场外登记）。
constexpr std::string_view kExcludedProductClasses[] = {"spread", "unknown"};

struct OracleRow {
    std::string instrument_id;
    std::string exchange_id;
    std::string product_class;
    std::string product_id;
    std::string option_type;
};

struct OracleFixture {
    std::map<std::string, std::string> metadata;
    std::vector<OracleRow> rows;
    std::string error;
};

bool is_excluded_class(std::string_view product_class) {
    for (const std::string_view excluded : kExcludedProductClasses) {
        if (excluded == product_class) {
            return true;
        }
    }
    return false;
}

bool parse_size(std::string_view text, std::size_t& value) {
    unsigned long long parsed = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, parsed);
    if (ec != std::errc{} || ptr != end) {
        return false;
    }
    value = static_cast<std::size_t>(parsed);
    return true;
}

std::vector<std::string> split(std::string_view text, char separator) {
    std::vector<std::string> parts;
    std::size_t begin = 0;
    while (true) {
        const std::size_t pos = text.find(separator, begin);
        if (pos == std::string_view::npos) {
            parts.emplace_back(text.substr(begin));
            return parts;
        }
        parts.emplace_back(text.substr(begin, pos - begin));
        begin = pos + 1;
    }
}

/// `class:count,class:count`（导出脚本按 class 名排序写出）。
bool parse_class_counts(std::string_view text, std::map<std::string, std::size_t>& counts) {
    for (const std::string& item : split(text, ',')) {
        const std::size_t colon = item.find(':');
        if (colon == std::string::npos) {
            return false;
        }
        std::size_t count = 0;
        if (!parse_size(std::string_view(item).substr(colon + 1), count)) {
            return false;
        }
        counts.emplace(item.substr(0, colon), count);
    }
    return true;
}

/// 读 fixture 并自解析；任何格式问题都落进 `error`（用例据此失败，不静默当成空表）。
OracleFixture load_oracle_fixture() {
    OracleFixture fixture;
    std::ifstream in(std::string(DZ_MARKETSTORE_TEST_DATA_DIR) +
                     "/instruments_product_id_oracle.csv");
    if (!in) {
        fixture.error = "oracle fixture not found: " DZ_MARKETSTORE_TEST_DATA_DIR
                        "/instruments_product_id_oracle.csv";
        return fixture;
    }

    bool header_seen = false;
    std::string line;
    std::size_t line_number = 0;
    while (std::getline(in, line)) {
        ++line_number;
        // Windows 检出可能把 LF 转成 CRLF：fixture 的解析不应依赖工作区换行风格。
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        if (line.front() == '#') {
            const std::string_view body = std::string_view(line).substr(1);
            const std::size_t equals = body.find('=');
            if (equals == std::string_view::npos) {
                continue;  // 首行说明文字（无 key=value）
            }
            const std::size_t key_begin = body.find_first_not_of(' ');
            fixture.metadata.emplace(std::string(body.substr(key_begin, equals - key_begin)),
                                     std::string(body.substr(equals + 1)));
            continue;
        }
        if (!header_seen) {
            if (line != kOracleColumns) {
                fixture.error =
                    std::format("unexpected fixture header at line {}: {}", line_number, line);
                return fixture;
            }
            header_seen = true;
            continue;
        }
        std::vector<std::string> fields = split(line, ',');
        if (fields.size() != 5) {
            fixture.error = std::format("expected 5 columns at line {}, got {}: {}", line_number,
                                        fields.size(), line);
            return fixture;
        }
        fixture.rows.push_back(OracleRow{.instrument_id = std::move(fields[0]),
                                         .exchange_id = std::move(fields[1]),
                                         .product_class = std::move(fields[2]),
                                         .product_id = std::move(fields[3]),
                                         .option_type = std::move(fields[4])});
    }
    if (!header_seen) {
        fixture.error = "oracle fixture has no column header";
        return fixture;
    }
    if (fixture.rows.empty()) {
        fixture.error = "oracle fixture has no data rows";
    }
    return fixture;
}

std::string join_first(const std::vector<std::string>& lines, std::size_t limit) {
    std::string joined;
    const std::size_t count = lines.size() < limit ? lines.size() : limit;
    for (std::size_t i = 0; i < count; ++i) {
        joined += lines[i];
        joined += '\n';
    }
    if (lines.size() > count) {
        joined += std::format("...（仅列前 {} 条，共 {} 条）\n", count, lines.size());
    }
    return joined;
}

/// 成功时 `reason == nullptr` 且值非空；失败时 `reason != nullptr` 且值为空。
void expect_derived(std::string_view instrument_id,
                    std::string_view exchange_id,
                    std::string_view product_class,
                    std::string_view expected) {
    const ProductIdDerivation result = derive_product_id(instrument_id, exchange_id, product_class);
    EXPECT_EQ(result.reason, nullptr)
        << instrument_id << " exchange=" << exchange_id << " class=" << product_class;
    EXPECT_EQ(result.product_id, expected) << instrument_id;
}

void expect_reason(std::string_view instrument_id,
                   std::string_view exchange_id,
                   std::string_view product_class,
                   std::string_view expected_reason) {
    const ProductIdDerivation result = derive_product_id(instrument_id, exchange_id, product_class);
    ASSERT_NE(result.reason, nullptr) << instrument_id;
    EXPECT_EQ(std::string_view(result.reason), expected_reason) << instrument_id;
    EXPECT_TRUE(result.product_id.empty()) << instrument_id;
}

class ProductIdOracleTest : public ::testing::Test {
protected:
    void SetUp() override {
        fixture_ = load_oracle_fixture();
        ASSERT_TRUE(fixture_.error.empty()) << fixture_.error;
    }

    OracleFixture fixture_;
};

}  // namespace

// ============================================================================
// 全量 oracle 回归（AC：以真实库柜台原生值为基准，全量零不匹配）
// ============================================================================

/// fixture 自身完整性：行数 = 提取时现取的 29,444、元数据与逐类计数一致、五类齐全。
/// 这条先红能区分「导出丢行/换列」与「规则推导错」——两者的处置完全不同。
TEST_F(ProductIdOracleTest, FixtureIsCompleteAndSelfConsistent) {
    EXPECT_EQ(fixture_.rows.size(), kOracleExportedRows);

    const auto source_rows = fixture_.metadata.find("source_rows");
    ASSERT_NE(source_rows, fixture_.metadata.end()) << "fixture 缺 source_rows 元数据";
    std::size_t exported_rows = 0;
    ASSERT_TRUE(parse_size(source_rows->second, exported_rows))
        << "source_rows 不是数字: " << source_rows->second;
    EXPECT_EQ(exported_rows, fixture_.rows.size())
        << "fixture 被截断/追加过：元数据的 source_rows 与实际数据行数不一致";

    const auto exported_at = fixture_.metadata.find("exported_at");
    ASSERT_NE(exported_at, fixture_.metadata.end()) << "fixture 缺 exported_at 元数据";
    EXPECT_EQ(exported_at->second.size(), std::size_t{10}) << exported_at->second;

    std::map<std::string, std::size_t> actual_counts;
    std::map<std::string, std::size_t> expected_counts;
    for (const OracleRow& row : fixture_.rows) {
        ++actual_counts[row.product_class];
    }
    const auto class_counts = fixture_.metadata.find("class_counts");
    ASSERT_NE(class_counts, fixture_.metadata.end()) << "fixture 缺 class_counts 元数据";
    ASSERT_TRUE(parse_class_counts(class_counts->second, expected_counts))
        << "class_counts 格式非法: " << class_counts->second;
    EXPECT_EQ(actual_counts, expected_counts);

    // 契约 §5.2 的两类排除品类必须在全量数据里真实存在（否则「显式排除」无从验证）。
    for (const std::string_view excluded : kExcludedProductClasses) {
        EXPECT_GT(actual_counts[std::string(excluded)], std::size_t{0}) << excluded;
    }
    EXPECT_GT(actual_counts["futures"], std::size_t{0});
    EXPECT_GT(actual_counts["option"], std::size_t{0});
    EXPECT_GT(actual_counts["tas"], std::size_t{0});
}

/// **本票的 AC 回归**：29,444 行逐行以柜台原生 `product_id` 为期望值，零不匹配。
///
/// `spread` / `unknown` 不参与解析（契约 §5.2 明确排除、不算失败），但对它们也断言
/// 「显式返回 excluded_product_class」，保证排除是**规则判定的**而不是测试静默跳过。
TEST_F(ProductIdOracleTest, EveryCtpNativeProductIdIsReproduced) {
    std::vector<std::string> mismatches;
    std::size_t matched = 0;
    std::size_t excluded = 0;
    std::size_t expected_excluded = 0;
    for (const OracleRow& row : fixture_.rows) {
        const bool excluded_class = is_excluded_class(row.product_class);
        if (excluded_class) {
            ++expected_excluded;
        }
        const ProductIdDerivation result =
            derive_product_id(row.instrument_id, row.exchange_id, row.product_class);
        if (excluded_class) {
            if (result.reason != nullptr &&
                std::string_view(result.reason) == "excluded_product_class" &&
                result.product_id.empty()) {
                ++excluded;
            } else {
                mismatches.push_back(std::format(
                    "{} exchange={} class={}：应显式排除（excluded_product_class），实际 "
                    "reason={} value={}",
                    row.instrument_id, row.exchange_id, row.product_class,
                    result.reason == nullptr ? "<none>" : result.reason, result.product_id));
            }
            continue;
        }
        if (result.reason != nullptr) {
            mismatches.push_back(std::format("{} exchange={} class={}：应重建为 {}，实际 reason={}",
                                             row.instrument_id, row.exchange_id, row.product_class,
                                             row.product_id, result.reason));
        } else if (result.product_id != row.product_id) {
            mismatches.push_back(std::format("{} exchange={} class={}：柜台原生 {}，重建 {}",
                                             row.instrument_id, row.exchange_id, row.product_class,
                                             row.product_id, result.product_id));
        } else {
            ++matched;
        }
    }

    EXPECT_TRUE(mismatches.empty()) << join_first(mismatches, 20);
    EXPECT_EQ(excluded, expected_excluded);
    EXPECT_EQ(matched, fixture_.rows.size() - expected_excluded);
}

/// 郑商所期权 `product_id` 的后缀由看涨/看跌决定；用库内 `option_type` 列做**独立交叉核对**
/// （该列不参与推导，纯 oracle 侧信息），防止「从标识解析 C/P」在组合变体上取错位置。
TEST_F(ProductIdOracleTest, CzceOptionSuffixMatchesOptionTypeColumn) {
    std::vector<std::string> mismatches;
    std::size_t checked = 0;
    for (const OracleRow& row : fixture_.rows) {
        if (row.exchange_id != "CZCE" || row.product_class != "option") {
            continue;
        }
        ++checked;
        const ProductIdDerivation result =
            derive_product_id(row.instrument_id, row.exchange_id, row.product_class);
        if (result.reason != nullptr) {
            mismatches.push_back(
                std::format("{}：应重建成功，实际 reason={}", row.instrument_id, result.reason));
            continue;
        }
        ASSERT_FALSE(result.product_id.empty());
        // 先钉住 oracle 列本身的取值域，否则「非 call 一律当 put」会让空串/未知值静默通过。
        ASSERT_TRUE(row.option_type == "call" || row.option_type == "put")
            << row.instrument_id << " option_type=" << row.option_type;
        const char suffix = result.product_id.back();
        const char expected = row.option_type == "call" ? 'C' : 'P';
        if (suffix != expected) {
            mismatches.push_back(std::format("{}：option_type={} 应得后缀 {}，实际 {}",
                                             row.instrument_id, row.option_type, expected,
                                             result.product_id));
        }
    }
    EXPECT_TRUE(mismatches.empty()) << join_first(mismatches, 20);
    EXPECT_GT(checked, std::size_t{0});
}

// ============================================================================
// 编码族单测（逐族钉住规则；样例取自真实库实测形态）
// ============================================================================

TEST(ProductIdDerivationTest, FuturesProductIdIsLeadingProductLetters) {
    // 六个国内期货所的月份数字形态（CZCE 三位月份；其余四位；规范化后的四位同样成立）。
    expect_derived("rb2701", "SHFE", "futures", "rb");
    expect_derived("l2701", "DCE", "futures", "l");
    expect_derived("MA601", "CZCE", "futures", "MA");
    expect_derived("MA1601", "CZCE", "futures", "MA");  // §5.1 规范化后仍可重建
    expect_derived("IF2612", "CFFEX", "futures", "IF");
    expect_derived("lc2612", "GFEX", "futures", "lc");
    expect_derived("sc2903", "INE", "futures", "sc");
}

TEST(ProductIdDerivationTest, DceFuturesSuffixFEncodesUnderscoreF) {
    // 开发期口头归纳漏掉的写法之一：期货带后缀（实测 `v2702F → v_f`）。
    expect_derived("v2702F", "DCE", "futures", "v_f");
    expect_derived("l2701F", "DCE", "futures", "l_f");
    expect_derived("pp2706F", "DCE", "futures", "pp_f");
}

TEST(ProductIdDerivationTest, IneTasSuffixEncodesUnderscoreTas) {
    // TAS 形态单独成品类（`product_class = tas`），后缀 `_tas`。
    expect_derived("sc2701TAS", "INE", "tas", "sc_tas");
    expect_derived("sc2703TAS", "INE", "tas", "sc_tas");
}

TEST(ProductIdDerivationTest, DceAndGfexOptionsUseProductUnderscoreO) {
    // 开发期口头归纳漏掉的写法之二：期权带组合段（实测 `c2703-MS-C-2080 → c_o`）。
    expect_derived("c2703-MS-C-2080", "DCE", "option", "c_o");
    expect_derived("a2703-MS-P-5000", "DCE", "option", "a_o");
    expect_derived("lh2701-C-12800", "DCE", "option", "lh_o");
    expect_derived("lc2702-P-160000", "GFEX", "option", "lc_o");
}

TEST(ProductIdDerivationTest, ShanghaiAndIneOptionsUseProductUnderscoreO) {
    expect_derived("cu2702C86000", "SHFE", "option", "cu_o");
    expect_derived("ru2701P21000", "SHFE", "option", "ru_o");
    expect_derived("nr2701P18200", "INE", "option", "nr_o");
    expect_derived("bc2701C100000", "INE", "option", "bc_o");
}

TEST(ProductIdDerivationTest, CzceOptionEncodesCallAndPutSeparately) {
    // 开发期口头归纳漏掉的写法之三：郑商所变体（实测 `CF703MSP14600 → CFP`）。
    expect_derived("SR707C6100", "CZCE", "option", "SRC");
    expect_derived("SR707P6100", "CZCE", "option", "SRP");
    expect_derived("CF703MSP14600", "CZCE", "option", "CFP");
    expect_derived("CF703MSC16000", "CZCE", "option", "CFC");
    expect_derived("OI703MSP9100", "CZCE", "option", "OIP");
    expect_derived("SR1707C6100", "CZCE", "option", "SRC");  // §5.1 规范化后仍可重建
}

TEST(ProductIdDerivationTest, CffexIndexOptionsHaveNoSuffix) {
    // CFFEX 期权 product_id 只有品种字母（没有 `_o` / C/P 后缀）。
    expect_derived("MO2612-C-9400", "CFFEX", "option", "MO");
    expect_derived("IO2612-P-3600", "CFFEX", "option", "IO");
    expect_derived("HO2612-C-2450", "CFFEX", "option", "HO");
}

TEST(ProductIdDerivationTest, SpreadAndEfpClassesAreExplicitlyExcluded) {
    // 契约 §5.2：提供商不支持套利/组合与 EFP 场外登记 —— 正常未解析，不是缺陷。
    expect_reason("SPD CJ705&CJ707", "CZCE", "spread", "excluded_product_class");
    expect_reason("SP rb2702&rb2703", "SHFE", "spread", "excluded_product_class");
    expect_reason("SP sc2703&sc2705", "INE", "spread", "excluded_product_class");
    expect_reason("adefp", "SHFE", "unknown", "excluded_product_class");
    expect_reason("bcefp", "INE", "unknown", "excluded_product_class");
    // 品类排除先于交易所判定（契约 §5.2）：「该品类是否参与重建」与交易所无关，排除类在
    // 非期货所上同样是正常排除——不能落成「交易所不支持」的重建失败。
    expect_reason("SP rb2702&rb2703", "SSE", "spread", "excluded_product_class");
}

TEST(ProductIdDerivationTest, SecurityClassesAreExcludedWithoutCtpNativeValue) {
    // 契约 §5.2：证券六类没有 CTP 原生值（柜台不提供这类合约），「与同合约 CTP 原生值逐字节
    // 相同」的正确性判据无从成立 -> 正常排除（写 NULL、不拒行），不是重建失败。
    // 场所覆盖提供商实际给出的三家证券交易所（SSE / SZSE / BSE）。
    expect_reason("600000.SSE", "SSE", "equity", "excluded_product_class");
    expect_reason("510300.SSE", "SSE", "etf", "excluded_product_class");
    expect_reason("161725.SZSE", "SZSE", "fund", "excluded_product_class");
    expect_reason("019547.SSE", "SSE", "bond", "excluded_product_class");
    expect_reason("113050.SSE", "SSE", "cb", "excluded_product_class");
    expect_reason("204001.SSE", "SSE", "repo", "excluded_product_class");
    expect_reason("430047.BSE", "BSE", "equity", "excluded_product_class");
    // 排除依据是「该品类没有柜台原生值」，与交易所无关：同一品类落在期货所同样不重建，
    // 否则一条错配交易所的证券行会被误判成「重建失败」。
    expect_reason("rb2701", "SHFE", "equity", "excluded_product_class");
}

TEST(ProductIdDerivationTest, UnresolvableInputsReportReasonInsteadOfSilentEmpty) {
    // 优先级：空标识 > 不参与重建的品类 > 交易所 > 其余品类 > 形态。
    expect_reason("", "SHFE", "futures", "empty_instrument_id");
    expect_reason("", "SHFE", "", "empty_instrument_id");
    expect_reason("rb2701", "SSE", "equity", "excluded_product_class");
    expect_reason("600547.SSE", "SSE", "equity", "excluded_product_class");
    expect_reason("rb2701", "shfe", "futures", "unsupported_exchange");  // 逐字节匹配，不归一化
    expect_reason("rb2701", "XYZ", "futures", "unsupported_exchange");
    expect_reason("rb2701", "", "futures", "unsupported_exchange");
    expect_reason("rb2701", "SHFE", "index", "unsupported_product_class");
    expect_reason("rb2701", "SHFE", "futuresx", "unsupported_product_class");
    // 形态不可识别：未知后缀 / 缺标记 / 缺行权价 / 带命名空间后缀 / 缺品种字母。
    expect_reason("rb2701X", "SHFE", "futures", "unrecognized_instrument_id");
    expect_reason("sc2701TAS", "INE", "futures", "unrecognized_instrument_id");
    expect_reason("sc2701", "INE", "tas", "unrecognized_instrument_id");
    expect_reason("cu2702", "SHFE", "option", "unrecognized_instrument_id");
    expect_reason("cu2702C", "SHFE", "option", "unrecognized_instrument_id");
    expect_reason("rb2701.SHFE", "SHFE", "futures", "unrecognized_instrument_id");
    expect_reason("2701", "SHFE", "futures", "unrecognized_instrument_id");
    expect_reason("rb", "SHFE", "futures", "unrecognized_instrument_id");
    // `F` / `TAS` 后缀只在实测交易所生效：其它交易所的同类形态不得被猜成 `_f` / `_tas`。
    expect_reason("v2701F", "SHFE", "futures", "unrecognized_instrument_id");
    expect_reason("rb2702TAS", "SHFE", "tas", "unrecognized_instrument_id");
    expect_reason("sc2701TAS", "DCE", "tas", "unrecognized_instrument_id");
    // 月份位宽只接受 3/4 位（郑商所三位与规范化后四位；3 位形态按通用规则也接受，不按交易所收紧）；
    // 其余位宽不猜。
    expect_reason("rb7", "SHFE", "futures", "unrecognized_instrument_id");
    expect_reason("rb27010", "SHFE", "futures", "unrecognized_instrument_id");
    expect_reason("cu27025C86000", "SHFE", "option", "unrecognized_instrument_id");
}

TEST(ProductIdDerivationTest, DecimalStrikeToleranceIsExplicit) {
    // 实测行权价全为整数；保留小数容错（交易所格式变更时不至于整族解析失败），并有用例钉住。
    expect_derived("cu2702C86000.5", "SHFE", "option", "cu_o");
    expect_derived("c2703-C-1234.5", "DCE", "option", "c_o");
    expect_reason("cu2702C.5", "SHFE", "option", "unrecognized_instrument_id");
}

}  // namespace dztrader::marketstore
