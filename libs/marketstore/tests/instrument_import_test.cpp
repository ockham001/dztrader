/**
 * @file instrument_import_test.cpp
 * @brief 第三方合约导入的应用逻辑：两模式写入语义 + 预览汇总 + 暂存行读取（#818）
 *
 * 断言口径（全部只看外部可观察量）：
 * - **真实 SQLite 临时库**：`ensure_market_db()` 建真库，不 mock SQL 层；
 * - 存量行用**既有写端表示层**（`bind_instrument()` + `dbschema::build_upsert_sql()`）写入；
 * - 断言库内容一律另开只读连接直接 SQL 查；**期望值来自契约与手写表**，不用被测实现的
 *   输出当 oracle（plan / apply 只做互相印证）。
 *
 * 语义源：《帧契约：合约信息》§4.1（A/B/C 三类字段与哨兵）/ §4.2（两模式写入语义）/
 * §5.1（郑商所三位月份规范化）/ §5.2（`product_id` 重建）；《帧契约：rest》§2.12.3
 * （预览形状、四个终态计数与拒绝原因固定词表）。
 *
 * 提供商网关在测试里统一用 `"dzdp_test"`：本层不绑定具体提供商，断言按传入的 provider 值
 * 比较即可（新增行与覆盖模式取它）。
 */
#include <gtest/gtest.h>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <dztrader/types.h>
#include <dztrader/date_time/date.h>
#include <dztrader/dbschema/table_schema.h>
#include <dztrader/marketstore/import_staging_schema.h>
#include <dztrader/marketstore/instrument_import.h>
#include <dztrader/marketstore/instrument_schema.h>
#include <dztrader/marketstore/instruments.h>
#include <dztrader/marketstore/market_db.h>

#include "test_temp_dir.h"

namespace dztrader::marketstore {
namespace {

using dztrader::test::unique_temp_dir;

/// 提供商网关（本层只把它原样写进 `gateway`，不解释内容）
constexpr std::string_view kProviderGateway = "dzdp_test";
/// 存量行的 `gateway`（td 写入路径的实例名语义；补缺模式必须保持原值）
constexpr std::string_view kExistingGateway = "dztd_legacy";
/// 导入执行日：固定值，郑商所「已到期」判定用（契约 instrument §5.1）
constexpr std::int32_t kImportDateDays = dztrader::Date{2026, 12, 12}.days_since_epoch();
/// 存量行 `updated_at` 的 epoch ms（= 2023-11-14T22:13:20Z，与「被推进」区分）
constexpr std::int64_t kExistingUpdatedAtMs = 1700000000123;
constexpr std::string_view kExistingUpdatedAtText = "2023-11-14T22:13:20Z";
/// 提供商行 `updated_at`（实现必须忽略它，提交时统一推进）
constexpr std::int64_t kProviderUpdatedAtMs = 1800000000000;

/// 一条合法期货记录（默认值 = 期货；只改关心的字段）。
InstrumentRecord make_record(std::string instrument_id) {
    InstrumentRecord record{};
    record.instrument_id = std::move(instrument_id);
    record.exchange_id = "SHFE";
    record.instrument_name = "rebar";
    record.product_class = "futures";
    record.product_id = "rb";
    record.contract_size = 10;
    record.step_size = 1;
    record.price_tick = 1;
    record.list_date = dztrader::Date{2026, 1, 19}.days_since_epoch();
    record.last_trade_date = dztrader::Date{2026, 6, 19}.days_since_epoch();
    record.updated_at = kExistingUpdatedAtMs;
    return record;
}

/// 提供商行：字段语义同 `make_record`，`updated_at` 故意取不同值（导入层忽略它）。
InstrumentRecord make_provider_record(std::string instrument_id) {
    InstrumentRecord record = make_record(std::move(instrument_id));
    record.updated_at = kProviderUpdatedAtMs;
    return record;
}

/// 一条合法的证券提供商行：命名空间后缀与证券场所对应，A 类字段齐全（静态-Only、缺乘数的
/// 证券行不属 #856 范围，由落库期 A 类校验拒行）。`product_id` 故意给提供商值——证券品类
/// 不重建，该列必须落 NULL 而不是透传。
InstrumentRecord make_security_provider_record(std::string instrument_id,
                                               std::string exchange_id,
                                               std::string product_class) {
    InstrumentRecord record = make_provider_record(std::move(instrument_id));
    record.exchange_id = std::move(exchange_id);
    record.product_class = std::move(product_class);
    record.product_id = "PROVIDER_SUPPLIED";
    record.instrument_name.clear();
    return record;
}

/// 契约 instrument §4：`updated_at` 落库形状 `YYYY-MM-DDTHH:MM:SSZ`
bool looks_like_utc_iso8601(std::string_view text) {
    if (text.size() != 20) {
        return false;
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        const bool digit_position = (i <= 3) || (i >= 5 && i <= 6) || (i >= 8 && i <= 9) ||
                                    (i >= 11 && i <= 12) || (i >= 14 && i <= 15) ||
                                    (i >= 17 && i <= 18);
        if (digit_position) {
            if (text[i] < '0' || text[i] > '9') {
                return false;
            }
        }
    }
    return text[4] == '-' && text[7] == '-' && text[10] == 'T' && text[13] == ':' &&
           text[16] == ':' && text[19] == 'Z';
}

std::int64_t fill_rows(const InstrumentImportSummary& summary, std::string_view column) {
    for (const InstrumentImportColumnCount& field : summary.fill_fields) {
        if (field.column == column) {
            return field.rows;
        }
    }
    return 0;
}

std::int64_t reject_rows(const InstrumentImportSummary& summary,
                         InstrumentImportRejectCode code,
                         std::string_view field) {
    for (const InstrumentImportRejectGroup& group : summary.reject_reasons) {
        if (group.code == code && group.field == field) {
            return group.rows;
        }
    }
    return 0;
}

const InstrumentImportReject* find_reject(const InstrumentImportSummary& summary,
                                          std::string_view instrument_id) {
    for (const InstrumentImportReject& reject : summary.rejects) {
        if (reject.instrument_id == instrument_id) {
            return &reject;
        }
    }
    return nullptr;
}

// ============================================================================
// fixture：每个用例独立临时目录 + 真实行情库
// ============================================================================

class InstrumentImportTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = unique_temp_dir("dz_instrument_import_test");
        std::filesystem::remove_all(dir_);
        std::filesystem::create_directories(dir_);
        path_ = dir_ / "market.db";
        // 真实建库门面：schema 是生产那份声明建出来的，不是测试里另抄的 DDL。
        (void)ensure_market_db(path_);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    [[nodiscard]] std::string market_path() const { return path_.string(); }

    /// 用既有写端表示层写入一行存量数据（对应真实库中已存在的合约行）。
    void seed_row(const InstrumentRecord& record,
                  std::string_view gateway = kExistingGateway) const {
        SQLite::Database db(market_path(), SQLite::OPEN_READWRITE);
        SQLite::Statement stmt(db, dbschema::build_upsert_sql(instruments_schema()));
        ASSERT_TRUE(bind_instrument(stmt, record, gateway)) << record.instrument_id;
        stmt.exec();
    }

    [[nodiscard]] int64_t count_instruments() const {
        return query_int("SELECT COUNT(*) FROM instruments");
    }

    [[nodiscard]] int64_t query_int(const std::string& sql) const {
        SQLite::Database db(market_path(), SQLite::OPEN_READONLY);
        return db.execAndGet(sql).getInt64();
    }

    [[nodiscard]] bool row_exists(std::string_view instrument_id) const {
        SQLite::Database db(market_path(), SQLite::OPEN_READONLY);
        SQLite::Statement stmt(db, "SELECT 1 FROM instruments WHERE instrument_id = ?");
        stmt.bind(1, std::string(instrument_id));
        return stmt.executeStep();
    }

    [[nodiscard]] bool column_is_null(std::string_view instrument_id,
                                      std::string_view column) const {
        SQLite::Database db(market_path(), SQLite::OPEN_READONLY);
        SQLite::Statement stmt(db, "SELECT " + std::string(column) +
                                       " IS NULL FROM instruments WHERE instrument_id = ?");
        stmt.bind(1, std::string(instrument_id));
        if (!stmt.executeStep()) {
            ADD_FAILURE() << "row not found | instrument_id=" << instrument_id;
            return false;
        }
        return stmt.getColumn(0).getInt64() == 1;
    }

    [[nodiscard]] std::string text_of(std::string_view instrument_id,
                                      std::string_view column) const {
        SQLite::Database db(market_path(), SQLite::OPEN_READONLY);
        SQLite::Statement stmt(
            db, "SELECT " + std::string(column) + " FROM instruments WHERE instrument_id = ?");
        stmt.bind(1, std::string(instrument_id));
        if (!stmt.executeStep()) {
            ADD_FAILURE() << "row not found | instrument_id=" << instrument_id;
            return {};
        }
        return stmt.getColumn(0).getString();
    }

    [[nodiscard]] double double_of(std::string_view instrument_id, std::string_view column) const {
        SQLite::Database db(market_path(), SQLite::OPEN_READONLY);
        SQLite::Statement stmt(
            db, "SELECT " + std::string(column) + " FROM instruments WHERE instrument_id = ?");
        stmt.bind(1, std::string(instrument_id));
        if (!stmt.executeStep()) {
            ADD_FAILURE() << "row not found | instrument_id=" << instrument_id;
            return 0.0;
        }
        return stmt.getColumn(0).getDouble();
    }

    /// 预览：只读连接（预览若试图写库会直接在这里抛错，比事后对比更硬）
    [[nodiscard]] InstrumentImportSummary plan_rows(
        std::span<const InstrumentRecord> rows,
        InstrumentImportMode mode,
        std::string_view gateway = kProviderGateway) const {
        SQLite::Database db(market_path(), SQLite::OPEN_READONLY);
        return plan_instrument_import(db, rows, mode, gateway, kImportDateDays);
    }

    /// 提交：独立可写连接（`apply` 自己开事务，调用方不得处于事务中）
    [[nodiscard]] InstrumentImportSummary apply_rows(
        std::span<const InstrumentRecord> rows,
        InstrumentImportMode mode,
        std::string_view gateway = kProviderGateway) const {
        SQLite::Database db(market_path(), SQLite::OPEN_READWRITE);
        return apply_instrument_import(db, rows, mode, gateway, kImportDateDays);
    }

    std::filesystem::path dir_;
    std::filesystem::path path_;
};

// ============================================================================
// 1. 补缺：只补空 / 哨兵列
// ============================================================================

TEST_F(InstrumentImportTest, FillGapsFillsOnlyEmptyAndSentinelColumns) {
    // 存量行：instrument_name / product_id 为 NULL，两个日期列是哨兵（dztrader::Date NA ->
    // 落库哨兵）， 其余列都有值（exchange / contract_size / step_size / price_tick）。
    InstrumentRecord existing = make_record("rb2701");
    existing.instrument_name.clear();
    existing.product_id.clear();
    existing.step_size = 3.5;
    existing.list_date = 0;
    existing.last_trade_date = 0;
    seed_row(existing);

    // 提供商行给出这些字段 + 不同的 exchange / 名称 / 数值：只有空列能被补。
    InstrumentRecord provider = make_provider_record("rb2701");
    provider.exchange_id = "DCE";
    provider.instrument_name = "rebar futures";
    provider.product_id = "PROVIDER_SUPPLIED";
    provider.contract_size = 99;
    provider.price_tick = 0.5;
    provider.step_size = 2;

    const std::vector<InstrumentRecord> batch{provider};
    const InstrumentImportSummary summary = apply_rows(batch, InstrumentImportMode::FillGaps);

    ASSERT_EQ(summary.counts.fill, 1);
    EXPECT_EQ(summary.counts.insert, 0);
    EXPECT_EQ(summary.counts.unchanged, 0);
    EXPECT_EQ(summary.counts.reject, 0);

    // 空列被提供商值补上（product_id 写入的是「重建值」而不是提供商原值）
    EXPECT_EQ(text_of("rb2701", "instrument_name"), "rebar futures");
    EXPECT_EQ(text_of("rb2701", "product_id"), "rb");
    EXPECT_EQ(text_of("rb2701", "list_date"), "2026-01-19");
    EXPECT_EQ(text_of("rb2701", "last_trade_date"), "2026-06-19");
    // 非空列保持原值：exchange / gateway / 数值列都不被补
    EXPECT_EQ(text_of("rb2701", "exchange_id"), "SHFE");
    EXPECT_EQ(text_of("rb2701", "gateway"), kExistingGateway);
    EXPECT_DOUBLE_EQ(double_of("rb2701", "contract_size"), 10.0);
    EXPECT_DOUBLE_EQ(double_of("rb2701", "price_tick"), 1.0);
    EXPECT_DOUBLE_EQ(double_of("rb2701", "step_size"), 3.5);
    // 实际写入的行推进 updated_at（UTC ISO8601 形状且与原值不同）
    const std::string updated_at = text_of("rb2701", "updated_at");
    EXPECT_TRUE(looks_like_utc_iso8601(updated_at)) << updated_at;
    EXPECT_NE(updated_at, kExistingUpdatedAtText);

    // 按列聚合：恰好四个被补的列，各 1 行
    EXPECT_EQ(summary.fill_fields.size(), 4u);
    EXPECT_EQ(fill_rows(summary, "instrument_name"), 1);
    EXPECT_EQ(fill_rows(summary, "product_id"), 1);
    EXPECT_EQ(fill_rows(summary, "list_date"), 1);
    EXPECT_EQ(fill_rows(summary, "last_trade_date"), 1);
    EXPECT_EQ(fill_rows(summary, "exchange_id"), 0);
    EXPECT_EQ(fill_rows(summary, "step_size"), 0);
}

// ============================================================================
// 2. 补缺：无变化行不写库
// ============================================================================

TEST_F(InstrumentImportTest, FillGapsUnchangedRowIsNotWritten) {
    // 存量行完整且与提供商行一致；只让两边 gateway 不同——补缺模式不改 gateway。
    seed_row(make_record("rb2701"));

    const std::vector<InstrumentRecord> batch{make_provider_record("rb2701")};
    const InstrumentImportSummary summary = apply_rows(batch, InstrumentImportMode::FillGaps);

    ASSERT_EQ(summary.counts.unchanged, 1);
    EXPECT_EQ(summary.counts.fill, 0);
    EXPECT_EQ(summary.counts.insert, 0);
    EXPECT_EQ(summary.counts.reject, 0);
    EXPECT_TRUE(summary.fill_fields.empty());
    EXPECT_TRUE(summary.rejects.empty());

    // 无变化行不写库：updated_at 与 gateway 都必须原封不动
    EXPECT_EQ(text_of("rb2701", "updated_at"), kExistingUpdatedAtText);
    EXPECT_EQ(text_of("rb2701", "gateway"), kExistingGateway);
    EXPECT_EQ(count_instruments(), 1);
}

// ============================================================================
// 3. 补缺：新增行的 gateway 与 step_size
// ============================================================================

TEST_F(InstrumentImportTest, FillGapsInsertUsesProviderGatewayAndPlatformStepSize) {
    InstrumentRecord provider = make_provider_record("rb2701");
    provider.step_size = 7.5;  // 平台常量：新增行必须写 1.0，不是提供商值

    const std::vector<InstrumentRecord> batch{provider};
    const InstrumentImportSummary summary = apply_rows(batch, InstrumentImportMode::FillGaps);

    ASSERT_EQ(summary.counts.insert, 1);
    EXPECT_EQ(summary.counts.fill, 0);
    EXPECT_EQ(summary.counts.unchanged, 0);
    EXPECT_EQ(summary.counts.reject, 0);
    EXPECT_EQ(count_instruments(), 1);

    EXPECT_TRUE(row_exists("rb2701"));
    EXPECT_EQ(text_of("rb2701", "gateway"), kProviderGateway);
    EXPECT_DOUBLE_EQ(double_of("rb2701", "step_size"), 1.0);
    EXPECT_DOUBLE_EQ(double_of("rb2701", "contract_size"), 10.0);
    EXPECT_EQ(text_of("rb2701", "instrument_name"), "rebar");
    // 新增行也推进 updated_at；提供商行的 updated_at 被忽略
    const std::string updated_at = text_of("rb2701", "updated_at");
    EXPECT_TRUE(looks_like_utc_iso8601(updated_at)) << updated_at;
    EXPECT_NE(updated_at, kExistingUpdatedAtText);
}

// ============================================================================
// 4. 覆盖：提供的列全替换，step_size 保持存量
// ============================================================================

TEST_F(InstrumentImportTest, OverwriteReplacesProvidedColumnsKeepsStepSize) {
    InstrumentRecord existing = make_record("rb2701");
    existing.instrument_name = "old rebar";
    existing.step_size = 7.5;  // 平台常量：覆盖模式也不参与替换
    seed_row(existing);

    InstrumentRecord provider = make_provider_record("rb2701");
    provider.instrument_name = "new rebar";
    provider.product_id = "PROVIDER_SUPPLIED";  // 被重建值替换
    provider.contract_size = 55;
    provider.price_tick = 0.25;
    provider.list_date = dztrader::Date{2026, 2, 1}.days_since_epoch();
    provider.last_trade_date = dztrader::Date{2026, 7, 1}.days_since_epoch();

    const std::vector<InstrumentRecord> batch{provider};
    const InstrumentImportSummary summary = apply_rows(batch, InstrumentImportMode::Overwrite);

    ASSERT_EQ(summary.counts.fill, 1);
    EXPECT_EQ(summary.counts.insert, 0);
    EXPECT_EQ(summary.counts.unchanged, 0);
    EXPECT_EQ(summary.counts.reject, 0);

    EXPECT_EQ(text_of("rb2701", "instrument_name"), "new rebar");
    EXPECT_EQ(text_of("rb2701", "product_id"), "rb");
    EXPECT_DOUBLE_EQ(double_of("rb2701", "contract_size"), 55.0);
    EXPECT_DOUBLE_EQ(double_of("rb2701", "price_tick"), 0.25);
    EXPECT_EQ(text_of("rb2701", "list_date"), "2026-02-01");
    EXPECT_EQ(text_of("rb2701", "last_trade_date"), "2026-07-01");
    // 覆盖模式：gateway 换成提供商标识；step_size 保持存量值
    EXPECT_EQ(text_of("rb2701", "gateway"), kProviderGateway);
    EXPECT_DOUBLE_EQ(double_of("rb2701", "step_size"), 7.5);
    // 实际写入的行推进 updated_at
    const std::string updated_at = text_of("rb2701", "updated_at");
    EXPECT_TRUE(looks_like_utc_iso8601(updated_at)) << updated_at;
    EXPECT_NE(updated_at, kExistingUpdatedAtText);

    // fill_fields：这批实际变化的 6 列（gateway 也在列），step_size 永不出现
    EXPECT_EQ(summary.fill_fields.size(), 6u);
    for (const char* column : {"instrument_name", "contract_size", "price_tick", "list_date",
                               "last_trade_date", "gateway"}) {
        EXPECT_EQ(fill_rows(summary, column), 1) << column;
    }
    EXPECT_EQ(fill_rows(summary, "step_size"), 0);
}

// ============================================================================
// 5. 覆盖：不提供的列保持原值；只 gateway 变化也算 fill
// ============================================================================

TEST_F(InstrumentImportTest, OverwriteKeepsUnprovidedColumnsAndGatewayOnlyChangeCountsAsFill) {
    seed_row(make_record("rb2701"));
    InstrumentRecord copper = make_record("cu2701");
    copper.instrument_name = "copper";
    copper.product_id = "cu";
    seed_row(copper);

    // 行 1：提供商没给 name / last_trade_date（哨兵 2038-01-01）/ contract_size——覆盖不清空。
    InstrumentRecord p1 = make_provider_record("rb2701");
    p1.instrument_name.clear();
    p1.last_trade_date = dztrader::Date{2038, 1, 1}.days_since_epoch();
    p1.contract_size = 0;
    // 行 2：除 gateway 外与存量行完全一致——设计决定：gateway 变化仍算 fill。
    InstrumentRecord p2 = make_provider_record("cu2701");
    p2.instrument_name = "copper";
    p2.product_id = "cu";

    const std::vector<InstrumentRecord> batch{p1, p2};
    const InstrumentImportSummary summary = apply_rows(batch, InstrumentImportMode::Overwrite);

    ASSERT_EQ(summary.counts.fill, 2);
    EXPECT_EQ(summary.counts.unchanged, 0);
    EXPECT_EQ(summary.counts.insert, 0);
    EXPECT_EQ(summary.counts.reject, 0);

    // 不提供的列保持存量值（覆盖模式不能把已有字段清空）
    EXPECT_EQ(text_of("rb2701", "instrument_name"), "rebar");
    EXPECT_EQ(text_of("rb2701", "last_trade_date"), "2026-06-19");
    EXPECT_DOUBLE_EQ(double_of("rb2701", "contract_size"), 10.0);
    // gateway 被替换
    EXPECT_EQ(text_of("rb2701", "gateway"), kProviderGateway);
    EXPECT_EQ(text_of("cu2701", "gateway"), kProviderGateway);

    // 两行都只因 gateway 变化：fill_fields 只有 gateway 一列、2 行
    EXPECT_EQ(summary.fill_fields.size(), 1u);
    EXPECT_EQ(fill_rows(summary, "gateway"), 2);
}

// ============================================================================
// 6. 两模式都不删行
// ============================================================================

TEST_F(InstrumentImportTest, BothModesNeverDeleteRowsOutsideBatch) {
    seed_row(make_record("rb2701"));
    InstrumentRecord copper = make_record("cu2701");
    copper.instrument_name = "copper";
    copper.product_id = "cu";
    seed_row(copper);
    const std::string copper_updated_at = text_of("cu2701", "updated_at");

    const std::vector<InstrumentRecord> batch{make_provider_record("rb2701")};

    const InstrumentImportSummary filled = apply_rows(batch, InstrumentImportMode::FillGaps);
    EXPECT_EQ(filled.counts.unchanged, 1);
    EXPECT_EQ(
        filled.counts.insert + filled.counts.fill + filled.counts.unchanged + filled.counts.reject,
        1);  // 批次外那行完全不计
    EXPECT_EQ(count_instruments(), 2);
    EXPECT_TRUE(row_exists("cu2701"));
    EXPECT_EQ(text_of("cu2701", "gateway"), kExistingGateway);
    EXPECT_EQ(text_of("cu2701", "updated_at"), copper_updated_at);

    const InstrumentImportSummary overwritten = apply_rows(batch, InstrumentImportMode::Overwrite);
    EXPECT_EQ(overwritten.counts.fill, 1);  // 仅 gateway 变化
    EXPECT_EQ(overwritten.counts.insert + overwritten.counts.fill + overwritten.counts.unchanged +
                  overwritten.counts.reject,
              1);
    EXPECT_EQ(count_instruments(), 2);
    EXPECT_TRUE(row_exists("cu2701"));
    EXPECT_EQ(text_of("cu2701", "gateway"), kExistingGateway);
    EXPECT_EQ(text_of("cu2701", "updated_at"), copper_updated_at);
}

// ============================================================================
// 7. 拒绝行整行跳过
// ============================================================================

TEST_F(InstrumentImportTest, RejectedRowsAreSkippedWholly) {
    std::vector<InstrumentRecord> batch;
    batch.push_back(make_provider_record("rb2701"));  // 新增合法
    InstrumentRecord invalid_size = make_provider_record("rb2702");
    invalid_size.contract_size = 0;  // A 类字段缺失
    batch.push_back(invalid_size);
    // 身份守卫（契约 instrument §5）：国内期货所不得带 `.交易所` 后缀。守卫在
    // `product_id` 重建之前单跑（不依赖品类 / 其它字段），这里用「不参与重建」的
    // spread 品类验证它同样生效（futures 形态见
    // SuffixedFuturesIdIsRejectedAsNamespaceMismatch）。
    InstrumentRecord namespace_bad = make_provider_record("SP rb2703&rb2704.SHFE");
    namespace_bad.product_class = "spread";
    namespace_bad.product_id = "SP";
    batch.push_back(namespace_bad);

    const InstrumentImportSummary summary = apply_rows(batch, InstrumentImportMode::FillGaps);

    ASSERT_EQ(summary.counts.reject, 2);
    EXPECT_EQ(summary.counts.insert, 1);
    EXPECT_EQ(summary.counts.fill, 0);
    EXPECT_EQ(summary.counts.unchanged, 0);

    // 合法行真的写进库；两个非法行一行都没写
    EXPECT_EQ(count_instruments(), 1);
    EXPECT_TRUE(row_exists("rb2701"));
    EXPECT_FALSE(row_exists("rb2702"));
    EXPECT_FALSE(row_exists("SP rb2703&rb2704.SHFE"));

    // 拒绝原因分类：A 类字段缺失 + 命名空间不一致
    EXPECT_EQ(reject_rows(summary, InstrumentImportRejectCode::FieldInvalid, "contract_size"), 1);
    EXPECT_EQ(reject_rows(summary, InstrumentImportRejectCode::NamespaceMismatch, "instrument_id"),
              1);
    ASSERT_EQ(summary.rejects.size(), 2u);
    const InstrumentImportReject* invalid = find_reject(summary, "rb2702");
    ASSERT_NE(invalid, nullptr);
    EXPECT_EQ(invalid->code, InstrumentImportRejectCode::FieldInvalid);
    EXPECT_EQ(invalid->field, "contract_size");
    const InstrumentImportReject* mismatch = find_reject(summary, "SP rb2703&rb2704.SHFE");
    ASSERT_NE(mismatch, nullptr);
    EXPECT_EQ(mismatch->code, InstrumentImportRejectCode::NamespaceMismatch);
    EXPECT_EQ(mismatch->field, "instrument_id");
}

// ============================================================================
// 8. 哨兵视为空
// ============================================================================

TEST_F(InstrumentImportTest, SentinelsTreatedAsEmpty) {
    // 行 1：last_trade_date 落 9999-12-31 哨兵 -> 可被提供商日期补上
    InstrumentRecord first = make_record("rb2701");
    first.last_trade_date = 0;
    seed_row(first);
    // 行 2：list_date 落 1900-01-01 哨兵；提供商给的是提供商侧哨兵 2038-01-01 -> 仍视为空，
    // 不补（无值可补）-> 无变化
    InstrumentRecord second = make_record("rb2702");
    second.list_date = 0;
    seed_row(second);

    std::vector<InstrumentRecord> batch;
    batch.push_back(make_provider_record("rb2701"));
    InstrumentRecord p2 = make_provider_record("rb2702");
    p2.list_date = dztrader::Date{2038, 1, 1}.days_since_epoch();
    batch.push_back(p2);

    const InstrumentImportSummary summary = apply_rows(batch, InstrumentImportMode::FillGaps);

    ASSERT_EQ(summary.counts.fill, 1);
    EXPECT_EQ(summary.counts.unchanged, 1);
    EXPECT_EQ(summary.counts.insert, 0);
    EXPECT_EQ(summary.counts.reject, 0);

    EXPECT_EQ(text_of("rb2701", "last_trade_date"), "2026-06-19");
    const std::string first_updated_at = text_of("rb2701", "updated_at");
    EXPECT_TRUE(looks_like_utc_iso8601(first_updated_at)) << first_updated_at;
    EXPECT_NE(first_updated_at, kExistingUpdatedAtText);

    EXPECT_EQ(text_of("rb2702", "list_date"), "1900-01-01");
    EXPECT_EQ(text_of("rb2702", "updated_at"), kExistingUpdatedAtText);

    EXPECT_EQ(summary.fill_fields.size(), 1u);
    EXPECT_EQ(fill_rows(summary, "last_trade_date"), 1);
}

// ============================================================================
// 9. 补缺：product_id 重建
// ============================================================================

TEST_F(InstrumentImportTest, FillGapsRebuildsProductIdFromInstrumentId) {
    InstrumentRecord existing = make_record("rb2701");
    existing.product_id.clear();  // NULL -> 补缺模式可填
    seed_row(existing);

    InstrumentRecord provider = make_provider_record("rb2701");
    provider.product_id = "PROVIDER_SUPPLIED";  // 必须被重建值覆盖

    const std::vector<InstrumentRecord> batch{provider};
    const InstrumentImportSummary summary = apply_rows(batch, InstrumentImportMode::FillGaps);

    ASSERT_EQ(summary.counts.fill, 1);
    EXPECT_EQ(summary.counts.unchanged, 0);
    EXPECT_EQ(summary.counts.reject, 0);
    EXPECT_EQ(text_of("rb2701", "product_id"), "rb");
    EXPECT_EQ(summary.fill_fields.size(), 1u);
    EXPECT_EQ(fill_rows(summary, "product_id"), 1);
}

// ============================================================================
// 10. product_id 无法重建 -> 拒行
// ============================================================================

TEST_F(InstrumentImportTest, UnresolvableProductIdRejectsRow) {
    InstrumentRecord provider = make_provider_record("ZZ!!");
    provider.product_id.clear();

    const std::vector<InstrumentRecord> batch{provider};
    const InstrumentImportSummary summary = apply_rows(batch, InstrumentImportMode::FillGaps);

    ASSERT_EQ(summary.counts.reject, 1);
    EXPECT_EQ(summary.counts.insert, 0);
    EXPECT_EQ(count_instruments(), 0);
    ASSERT_EQ(summary.rejects.size(), 1u);
    EXPECT_EQ(summary.rejects[0].instrument_id, "ZZ!!");
    EXPECT_EQ(summary.rejects[0].code, InstrumentImportRejectCode::ProductIdUnresolved);
    EXPECT_EQ(summary.rejects[0].field, "product_id");
    EXPECT_EQ(reject_rows(summary, InstrumentImportRejectCode::ProductIdUnresolved, "product_id"),
              1);
}

// ============================================================================
// 11. 郑商所期货三位月份规范化（新增行）
// ============================================================================

TEST_F(InstrumentImportTest, CzceFuturesNormalizationOnInsert) {
    // 已到期（到期年 2016 <= 冻结窗口 2025 且早于导入日）-> 三位月份补成四位
    InstrumentRecord expired = make_provider_record("MA601");
    expired.exchange_id = "CZCE";
    expired.product_id.clear();
    expired.list_date = dztrader::Date{2015, 12, 1}.days_since_epoch();
    expired.last_trade_date = dztrader::Date{2016, 1, 14}.days_since_epoch();
    // 未到期（到期年 2026 > 冻结窗口）-> 保持三位原生编码
    InstrumentRecord active = make_provider_record("MA701");
    active.exchange_id = "CZCE";
    active.product_id.clear();
    active.list_date = dztrader::Date{2026, 1, 5}.days_since_epoch();
    active.last_trade_date = dztrader::Date{2026, 6, 19}.days_since_epoch();

    const std::vector<InstrumentRecord> batch{expired, active};
    const InstrumentImportSummary summary = apply_rows(batch, InstrumentImportMode::FillGaps);

    ASSERT_EQ(summary.counts.insert, 2);
    EXPECT_EQ(summary.counts.reject, 0);

    EXPECT_TRUE(row_exists("MA1601"));
    EXPECT_FALSE(row_exists("MA601"));
    EXPECT_EQ(text_of("MA1601", "last_trade_date"), "2016-01-14");
    EXPECT_EQ(text_of("MA1601", "product_id"), "MA");

    EXPECT_TRUE(row_exists("MA701"));
    EXPECT_FALSE(row_exists("MA1701"));
    EXPECT_EQ(text_of("MA701", "last_trade_date"), "2026-06-19");
    EXPECT_EQ(text_of("MA701", "product_id"), "MA");
}

// ============================================================================
// 12. 郑商所期权级联（同批标的）
// ============================================================================

TEST_F(InstrumentImportTest, CzceOptionCascadeRewritesUnderlyingAndOptionId) {
    InstrumentRecord underlying = make_provider_record("SR707");
    underlying.exchange_id = "CZCE";
    underlying.product_class = "futures";
    underlying.product_id.clear();
    underlying.list_date = dztrader::Date{2016, 7, 1}.days_since_epoch();
    underlying.last_trade_date = dztrader::Date{2017, 7, 20}.days_since_epoch();

    InstrumentRecord option = make_provider_record("SR707C6100");
    option.exchange_id = "CZCE";
    option.product_class = "option";
    option.product_id.clear();
    option.instrument_name = "sugar option";
    option.list_date = dztrader::Date{2016, 7, 1}.days_since_epoch();
    option.last_trade_date = dztrader::Date{2017, 5, 15}.days_since_epoch();
    option.option_type = static_cast<std::int32_t>(dztrader::OptionType::Call);
    option.option_strike = 6100.0;
    option.underlying_id = "SR707";

    const std::vector<InstrumentRecord> batch{underlying, option};
    const InstrumentImportSummary summary = apply_rows(batch, InstrumentImportMode::FillGaps);

    ASSERT_EQ(summary.counts.insert, 2);
    EXPECT_EQ(summary.counts.reject, 0);

    // 标的被改写；期权 ID 与 underlying_id 的月份段一起改写
    EXPECT_TRUE(row_exists("SR1707"));
    EXPECT_FALSE(row_exists("SR707"));
    EXPECT_TRUE(row_exists("SR1707C6100"));
    EXPECT_FALSE(row_exists("SR707C6100"));
    EXPECT_EQ(text_of("SR1707C6100", "underlying_id"), "SR1707");
    EXPECT_EQ(text_of("SR1707C6100", "option_type"), "call");
    EXPECT_DOUBLE_EQ(double_of("SR1707C6100", "option_strike"), 6100.0);
    // product_id 按郑商所编码族重建：期货 = 品种字母；期权 = 品种字母 + C/P
    EXPECT_EQ(text_of("SR1707", "product_id"), "SR");
    EXPECT_EQ(text_of("SR1707C6100", "product_id"), "SRC");
}

// ============================================================================
// 13. 郑商所期权标的不可判定 -> 拒行
// ============================================================================

TEST_F(InstrumentImportTest, CzceOptionWithoutUnderlyingIsRejected) {
    InstrumentRecord option = make_provider_record("SR707C6100");
    option.exchange_id = "CZCE";
    option.product_class = "option";
    option.product_id.clear();
    option.last_trade_date = dztrader::Date{2017, 5, 15}.days_since_epoch();
    option.option_type = static_cast<std::int32_t>(dztrader::OptionType::Call);
    option.option_strike = 6100.0;
    option.underlying_id = "SR707";  // 本批与库内都没有这个标的

    const std::vector<InstrumentRecord> batch{option};
    const InstrumentImportSummary summary = apply_rows(batch, InstrumentImportMode::FillGaps);

    ASSERT_EQ(summary.counts.reject, 1);
    EXPECT_EQ(summary.counts.insert, 0);
    EXPECT_EQ(count_instruments(), 0);
    ASSERT_EQ(summary.rejects.size(), 1u);
    EXPECT_EQ(summary.rejects[0].instrument_id, "SR707C6100");
    EXPECT_EQ(summary.rejects[0].code, InstrumentImportRejectCode::UnderlyingUnresolved);
    EXPECT_TRUE(summary.rejects[0].field.empty());
    EXPECT_EQ(reject_rows(summary, InstrumentImportRejectCode::UnderlyingUnresolved, ""), 1);
}

// ============================================================================
// 14. 预览与提交一致，且预览不写库
// ============================================================================

TEST_F(InstrumentImportTest, PlanMatchesApplyAndDoesNotWrite) {
    InstrumentRecord existing = make_record("rb2701");
    existing.instrument_name.clear();  // 可补列：预览应报 fill=1
    seed_row(existing);

    std::vector<InstrumentRecord> batch;
    batch.push_back(make_provider_record("rb2701"));
    batch.push_back(make_provider_record("rb2702"));
    InstrumentRecord invalid = make_provider_record("rb2703");
    invalid.contract_size = 0;
    batch.push_back(invalid);

    const InstrumentImportSummary planned = plan_rows(batch, InstrumentImportMode::FillGaps);
    ASSERT_EQ(planned.counts.fill, 1);
    EXPECT_EQ(planned.counts.insert, 1);
    EXPECT_EQ(planned.counts.unchanged, 0);
    EXPECT_EQ(planned.counts.reject, 1);
    ASSERT_EQ(planned.fill_fields.size(), 1u);
    EXPECT_EQ(fill_rows(planned, "instrument_name"), 1);
    EXPECT_EQ(reject_rows(planned, InstrumentImportRejectCode::FieldInvalid, "contract_size"), 1);

    // 预览不落库：行数、可补列内容、updated_at 全部没变
    EXPECT_EQ(count_instruments(), 1);
    EXPECT_TRUE(column_is_null("rb2701", "instrument_name"));
    EXPECT_EQ(text_of("rb2701", "updated_at"), kExistingUpdatedAtText);
    EXPECT_FALSE(row_exists("rb2702"));

    // 提交：计数与预览一致（契约 rest §2.12.3：预览就是提交前按当前库重算）
    const InstrumentImportSummary applied = apply_rows(batch, InstrumentImportMode::FillGaps);
    EXPECT_EQ(applied.counts.fill, planned.counts.fill);
    EXPECT_EQ(applied.counts.insert, planned.counts.insert);
    EXPECT_EQ(applied.counts.unchanged, planned.counts.unchanged);
    EXPECT_EQ(applied.counts.reject, planned.counts.reject);
    ASSERT_EQ(applied.fill_fields.size(), planned.fill_fields.size());
    EXPECT_EQ(applied.fill_fields[0].column, planned.fill_fields[0].column);
    EXPECT_EQ(applied.fill_fields[0].rows, planned.fill_fields[0].rows);
    ASSERT_EQ(applied.reject_reasons.size(), planned.reject_reasons.size());
    EXPECT_EQ(applied.reject_reasons[0].code, planned.reject_reasons[0].code);
    EXPECT_EQ(applied.reject_reasons[0].rows, planned.reject_reasons[0].rows);

    // 库变化符合预期
    EXPECT_EQ(count_instruments(), 2);
    EXPECT_EQ(text_of("rb2701", "instrument_name"), "rebar");
    EXPECT_NE(text_of("rb2701", "updated_at"), kExistingUpdatedAtText);
    EXPECT_TRUE(row_exists("rb2702"));
    EXPECT_FALSE(row_exists("rb2703"));
}

// ============================================================================
// 15. 空批次
// ============================================================================

TEST_F(InstrumentImportTest, EmptyBatchIsAllZeroCounts) {
    seed_row(make_record("rb2701"));
    const std::vector<InstrumentRecord> empty_batch;

    const InstrumentImportSummary planned = plan_rows(empty_batch, InstrumentImportMode::FillGaps);
    EXPECT_EQ(planned.counts.insert, 0);
    EXPECT_EQ(planned.counts.fill, 0);
    EXPECT_EQ(planned.counts.unchanged, 0);
    EXPECT_EQ(planned.counts.reject, 0);
    EXPECT_TRUE(planned.fill_fields.empty());
    EXPECT_TRUE(planned.reject_reasons.empty());
    EXPECT_TRUE(planned.rejects.empty());

    const InstrumentImportSummary applied =
        apply_rows(empty_batch, InstrumentImportMode::Overwrite);
    EXPECT_EQ(applied.counts.insert, 0);
    EXPECT_EQ(applied.counts.fill, 0);
    EXPECT_EQ(applied.counts.unchanged, 0);
    EXPECT_EQ(applied.counts.reject, 0);

    // 空批次不碰库
    EXPECT_EQ(count_instruments(), 1);
    EXPECT_EQ(text_of("rb2701", "updated_at"), kExistingUpdatedAtText);
    EXPECT_EQ(text_of("rb2701", "gateway"), kExistingGateway);
}

// ============================================================================
// 16. load_import_staging_rows：暂存表 -> InstrumentRecord
// ============================================================================

TEST_F(InstrumentImportTest, LoadImportStagingRowsRoundTripAndPlan) {
    const std::filesystem::path platform_path = dir_ / "platform.db";
    SQLite::Database platform(platform_path.string(), SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
    // 建表 setup：DDL 来自派生声明（不是 oracle，只是把真实表建出来）
    platform.exec(dbschema::build_table_ddl(instrument_import_staging_schema()));

    const std::string insert_prefix = std::format(
        "INSERT INTO {} (batch_id, instrument_id, exchange_id, instrument_name, "
        "product_class, product_id, contract_size, step_size, price_tick, list_date, "
        "last_trade_date, option_type, option_strike, underlying_id, updated_at, "
        "gateway) VALUES ",
        kImportStagingTable);
    // 批次 7：两行（其中一处 C 类/B 类列是 NULL，验证读端映射）
    platform.exec(insert_prefix +
                  "(7,'rb2701','SHFE','rebar','futures',NULL,10,1,1,'2026-01-19','2026-06-19',"
                  "NULL,NULL,NULL,NULL,NULL)");
    platform.exec(insert_prefix +
                  "(7,'cu2701','SHFE',NULL,'futures',NULL,5,1,10,NULL,NULL,NULL,NULL,NULL,NULL,"
                  "NULL)");
    // 批次 8：一行，且 instrument_id 与批次 7 的一行相同（验证批次隔离）
    platform.exec(insert_prefix +
                  "(8,'rb2701','SHFE','batch eight','futures',NULL,10,1,1,'2026-01-19',"
                  "'2026-06-19',NULL,NULL,NULL,NULL,NULL)");

    const std::vector<InstrumentRecord> batch7 = load_import_staging_rows(platform.getHandle(), 7);
    ASSERT_EQ(batch7.size(), 2u);
    // 读端 ORDER BY instrument_id（声明序第 2 列）
    EXPECT_EQ(batch7[0].instrument_id, "cu2701");
    EXPECT_EQ(batch7[1].instrument_id, "rb2701");
    // 文本列原样；NULL 文本列 -> 空串
    EXPECT_EQ(batch7[1].instrument_name, "rebar");
    EXPECT_EQ(batch7[0].exchange_id, "SHFE");
    EXPECT_TRUE(batch7[0].instrument_name.empty());
    // B 类日期列：`YYYY-MM-DD` -> dztrader::Date 天数；NULL -> 0
    EXPECT_EQ(batch7[1].list_date, (dztrader::Date{2026, 1, 19}.days_since_epoch()));
    EXPECT_EQ(batch7[1].last_trade_date, (dztrader::Date{2026, 6, 19}.days_since_epoch()));
    EXPECT_EQ(batch7[0].list_date, 0);
    EXPECT_EQ(batch7[0].last_trade_date, 0);
    // C 类：NULL -> 空串 / 0
    EXPECT_TRUE(batch7[1].product_id.empty());
    EXPECT_EQ(batch7[1].option_type, 0);
    EXPECT_DOUBLE_EQ(batch7[1].option_strike, 0.0);
    EXPECT_TRUE(batch7[1].underlying_id.empty());
    EXPECT_EQ(batch7[1].updated_at, 0);

    const std::vector<InstrumentRecord> batch8 = load_import_staging_rows(platform.getHandle(), 8);
    ASSERT_EQ(batch8.size(), 1u);
    EXPECT_EQ(batch8[0].instrument_name, "batch eight");

    const std::vector<InstrumentRecord> missing =
        load_import_staging_rows(platform.getHandle(), 999);
    EXPECT_TRUE(missing.empty());

    // 读出的行直接进预览：两行都不在库内 -> insert=2、reject=0
    const InstrumentImportSummary summary = plan_rows(batch7, InstrumentImportMode::FillGaps);
    EXPECT_EQ(summary.counts.insert, 2);
    EXPECT_EQ(summary.counts.fill, 0);
    EXPECT_EQ(summary.counts.unchanged, 0);
    EXPECT_EQ(summary.counts.reject, 0);
}

// ============================================================================
// 17. 拒绝明细上限
// ============================================================================

TEST_F(InstrumentImportTest, RejectDetailCappedAtLimit) {
    constexpr int kRejectedRows = 101;
    std::vector<InstrumentRecord> batch;
    batch.reserve(kRejectedRows);
    for (int i = 0; i < kRejectedRows; ++i) {
        InstrumentRecord row = make_provider_record(std::format("rb{:04d}", i));
        row.contract_size = 0;  // 全部 A 类字段缺失 -> field_invalid/contract_size
        batch.push_back(std::move(row));
    }

    const InstrumentImportSummary summary = apply_rows(batch, InstrumentImportMode::FillGaps);

    EXPECT_EQ(summary.counts.reject, kRejectedRows);
    EXPECT_EQ(summary.counts.insert, 0);
    EXPECT_EQ(summary.rejects.size(), kImportRejectDetailLimit);
    // 汇总不受明细上限影响：分类计数仍是全量
    ASSERT_EQ(summary.reject_reasons.size(), 1u);
    EXPECT_EQ(summary.reject_reasons[0].code, InstrumentImportRejectCode::FieldInvalid);
    EXPECT_EQ(summary.reject_reasons[0].field, "contract_size");
    EXPECT_EQ(summary.reject_reasons[0].rows, kRejectedRows);
    EXPECT_EQ(count_instruments(), 0);
}

// ============================================================================
// 18. 提供商网关为空 -> 全部拒行
// ============================================================================

TEST_F(InstrumentImportTest, EmptyProviderGatewayRejectsEveryRow) {
    std::vector<InstrumentRecord> batch;
    batch.push_back(make_provider_record("rb2701"));
    batch.push_back(make_provider_record("cu2701"));

    const InstrumentImportSummary summary =
        apply_rows(batch, InstrumentImportMode::FillGaps, std::string_view{});

    ASSERT_EQ(summary.counts.reject, 2);
    EXPECT_EQ(summary.counts.insert, 0);
    EXPECT_EQ(reject_rows(summary, InstrumentImportRejectCode::FieldInvalid, "gateway"), 2);
    ASSERT_EQ(summary.rejects.size(), 2u);
    for (const InstrumentImportReject& reject : summary.rejects) {
        EXPECT_EQ(reject.code, InstrumentImportRejectCode::FieldInvalid);
        EXPECT_EQ(reject.field, "gateway");
    }
    EXPECT_EQ(count_instruments(), 0);
}

// ============================================================================
// 19. 带命名空间后缀的期货标识：重建先失败（顺序说明，见报告）
// ============================================================================

TEST_F(InstrumentImportTest, SuffixedFuturesIdIsRejectedAsNamespaceMismatch) {
    // 契约 instrument §5 的双向守卫（国内期货所不加后缀）先于 `product_id` 重建判定：
    // 带 `.SHFE` 后缀的 futures 行整行拒绝，命中契约 rest §2.12.3 的 namespace_mismatch。
    InstrumentRecord provider = make_provider_record("rb2701.SHFE");

    const std::vector<InstrumentRecord> batch{provider};
    const InstrumentImportSummary summary = apply_rows(batch, InstrumentImportMode::FillGaps);

    ASSERT_EQ(summary.counts.reject, 1);
    EXPECT_EQ(summary.counts.insert, 0);
    EXPECT_EQ(count_instruments(), 0);
    ASSERT_EQ(summary.rejects.size(), 1u);
    EXPECT_EQ(summary.rejects[0].instrument_id, "rb2701.SHFE");
    EXPECT_EQ(summary.rejects[0].code, InstrumentImportRejectCode::NamespaceMismatch);
    EXPECT_EQ(summary.rejects[0].field, "instrument_id");
    EXPECT_EQ(reject_rows(summary, InstrumentImportRejectCode::NamespaceMismatch, "instrument_id"),
              1);
}

/// 契约 instrument §4.2：哨兵视为空，「写回时按 §4.1 B 类规则落库」。新增行收到的提供商
/// 哨兵（`last_trade_date=2038-01-01` 未退市哨兵、`list_date=9999-12-31` 错列哨兵）必须在
/// 写库前归一到该列的 NA 哨兵，不得原样落库（否则库里出现「2038 到期」这种非法日期语义）。
TEST_F(InstrumentImportTest, InsertNormalizesProviderDateSentinelsToColumnNa) {
    InstrumentRecord provider = make_provider_record("rb2701");
    provider.list_date = dztrader::Date{9999, 12, 31}.days_since_epoch();
    provider.last_trade_date = dztrader::Date{2038, 1, 1}.days_since_epoch();
    const InstrumentRecord rows[] = {provider};

    const InstrumentImportSummary summary = apply_rows(rows, InstrumentImportMode::FillGaps);
    ASSERT_EQ(summary.counts.insert, 1);
    EXPECT_EQ(text_of("rb2701", "last_trade_date"), "9999-12-31");
    EXPECT_EQ(text_of("rb2701", "list_date"), "1900-01-01");
}

/// 覆盖模式对**不存在的行**同样是「新增」（两模式的新增语义一致：记提供商标识、
/// `step_size` 取平台常量、`product_id` 用重建值）。
TEST_F(InstrumentImportTest, OverwriteModeInsertsMissingRowWithProviderGateway) {
    InstrumentRecord provider = make_provider_record("cu2701");
    provider.exchange_id = "SHFE";
    provider.instrument_name = "copper";
    provider.product_class = "futures";
    provider.product_id.clear();  // 提供商不给 product_id：走重建
    const InstrumentRecord rows[] = {provider};

    const InstrumentImportSummary summary = apply_rows(rows, InstrumentImportMode::Overwrite);
    ASSERT_EQ(summary.counts.insert, 1);
    EXPECT_EQ(summary.counts.fill, 0);
    EXPECT_EQ(text_of("cu2701", "gateway"), kProviderGateway);
    EXPECT_EQ(text_of("cu2701", "product_id"), "cu");
    EXPECT_DOUBLE_EQ(double_of("cu2701", "step_size"), 1.0);
}

/// 契约 instrument §5.2：证券六类没有 CTP 原生值，走正常排除——不重建、`product_id` 写
/// NULL、不拒行。落库后按 `instrument_id` 做只读查询能查到这些行（公开读端见
/// `db_instruments_test.cpp` 的 `QueryInstrumentsFindsImportedSecurityRowWithNullProductId`）。
TEST_F(InstrumentImportTest, SecurityRowsAreInsertedWithNullProductId) {
    const std::vector<InstrumentRecord> batch{
        make_security_provider_record("600000.SSE", "SSE", "equity"),
        make_security_provider_record("159915.SZSE", "SZSE", "etf"),
        make_security_provider_record("204001.SSE", "SSE", "repo"),
    };

    const InstrumentImportSummary summary = apply_rows(batch, InstrumentImportMode::FillGaps);

    ASSERT_EQ(summary.counts.insert, 3);
    EXPECT_EQ(summary.counts.reject, 0);
    EXPECT_TRUE(summary.rejects.empty());
    EXPECT_TRUE(summary.reject_reasons.empty());
    EXPECT_EQ(count_instruments(), 3);

    // 落库成功且 product_id 为 NULL（不是提供商值，也不是占位串）。
    for (const InstrumentRecord& row : batch) {
        EXPECT_TRUE(row_exists(row.instrument_id)) << row.instrument_id;
        EXPECT_TRUE(column_is_null(row.instrument_id, "product_id")) << row.instrument_id;
        EXPECT_EQ(text_of(row.instrument_id, "product_class"), row.product_class);
        EXPECT_EQ(text_of(row.instrument_id, "exchange_id"), row.exchange_id);
    }
}

/// 契约 instrument §5.2：正常排除不属于重建失败，不进入拒绝统计；同一批里的重建失败仍按
/// `product_id_unresolved` 计数——两者在汇总里必须可区分。
TEST_F(InstrumentImportTest, NormalExclusionIsNotCountedAsRebuildFailure) {
    InstrumentRecord security = make_security_provider_record("600000.SSE", "SSE", "equity");
    InstrumentRecord unresolvable = make_provider_record("ZZ!!");  // 期货品类 + 无品种字母

    const std::vector<InstrumentRecord> batch{security, unresolvable};
    const InstrumentImportSummary summary = apply_rows(batch, InstrumentImportMode::FillGaps);

    ASSERT_EQ(summary.counts.insert, 1);
    ASSERT_EQ(summary.counts.reject, 1);
    EXPECT_TRUE(row_exists("600000.SSE"));
    EXPECT_TRUE(column_is_null("600000.SSE", "product_id"));
    EXPECT_FALSE(row_exists("ZZ!!"));

    // 唯一的拒绝明细是重建失败那行；正常排除的证券行不出现在拒绝统计里。
    ASSERT_EQ(summary.rejects.size(), 1u);
    EXPECT_EQ(summary.rejects[0].instrument_id, "ZZ!!");
    EXPECT_EQ(summary.rejects[0].code, InstrumentImportRejectCode::ProductIdUnresolved);
    EXPECT_EQ(find_reject(summary, "600000.SSE"), nullptr);
    ASSERT_EQ(summary.reject_reasons.size(), 1u);
    EXPECT_EQ(summary.reject_reasons[0].code, InstrumentImportRejectCode::ProductIdUnresolved);
    EXPECT_EQ(summary.reject_reasons[0].rows, 1);
    EXPECT_EQ(reject_rows(summary, InstrumentImportRejectCode::ProductIdUnresolved, "product_id"),
              1);
    EXPECT_EQ(summary.counts.insert + summary.counts.fill + summary.counts.unchanged +
                  summary.counts.reject,
              static_cast<std::int64_t>(batch.size()));
}

}  // namespace
}  // namespace dztrader::marketstore
