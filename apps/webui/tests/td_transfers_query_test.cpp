/**
 * @file td_transfers_query_test.cpp
 * @brief `GET /api/td/transfers` 直查实现（契约 rest §2.9.20 / §2.9.2 / §2.9.8）。
 *
 * 测试准则（docs/unit-test-standard.md）：断言外部可观察行为——响应信封、行 JSON、
 * 游标分页的稳定性、降级 reason 码。不断言 SQL 文本与私有成员。
 *
 * 库形态用**真 schema**（交易库 `tdstore::ensure_trade_db`）：测试若与 schema 漂移
 * （列名/列序变化）必须变红，而不是靠手抄 DDL 掩盖。转账流水行写入统一走共享夹具
 * `td_transfer_serial_row_writer.h`（列清单的唯一实现）。
 *
 * 本端点**只读交易库**：不建、不读行情库；用例把行情库路径指向不存在/损坏文件，
 * 断言响应仍 `available:true` 且不出现 `market_reason`。
 */

#include "td_orders_query.h"  // kTdOrdersReadSchemaVersion（schema 版本单源守卫）
#include "td_transfers_query.h"
#include "td_transfer_serial_row_writer.h"
#include "test_temp_dir.h"

#include <dztrader/tdstore/schema_catalog.h>
#include <dztrader/tdstore/trade_db.h>
#include <gtest/gtest.h>
#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace dztrader::webui {
namespace {

// dzweb 生产链接不引入 dztdstore（只读库，不需要建库/门面），schema 版本的耦合由这里守：
// `kTdOrdersReadSchemaVersion` 与建库单源声明不一致时本文件编不过，而不是运行时静默降级。
static_assert(kTdOrdersReadSchemaVersion == dztrader::tdstore::kTdSchemaVersion,
              "dzweb read schema version drifted from tdstore::kTdSchemaVersion");

int exec_sql(sqlite3* db, const char* sql) {
    char* err = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        const std::string message = err != nullptr ? err : sqlite3_errmsg(db);
        sqlite3_free(err);
        ADD_FAILURE() << "sqlite3_exec failed: " << message << " | sql=" << sql;
    }
    return rc;
}

class TdTransfersQueryTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::string db_path_;
    std::string market_db_path_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_td_transfers_query_test");
        std::filesystem::create_directories(dir_);
        db_path_ = (dir_ / "trade.db").string();
        market_db_path_ = (dir_ / "market.db").string();
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    /// 真 schema 建交易库（不建行情库：本端点不读它）。
    void create_db() { (void)dztrader::tdstore::ensure_trade_db(db_path_); }

    sqlite3* open() {
        sqlite3* db = nullptr;
        EXPECT_EQ(SQLITE_OK, sqlite3_open(db_path_.c_str(), &db));
        return db;
    }

    void insert_transfer(dztrader::test::TdTransferSerialRowSeed seed) {
        const std::string error = dztrader::test::insert_td_transfer_serial_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    TdTransfersQuery query() {
        return TdTransfersQuery({.trade = [this]() { return db_path_; },
                                 .market = [this]() { return market_db_path_; }},
                                200);
    }

    static std::function<std::string(std::string_view)> params(
        std::map<std::string, std::string> values) {
        return [values = std::move(values)](std::string_view key) -> std::string {
            auto it = values.find(std::string(key));
            return it == values.end() ? std::string{} : it->second;
        };
    }

    /// 以默认在线集合（ACC1/ACC2）与交易日执行查询；非法游标/参数时返回 nullopt。
    std::optional<nlohmann::json> run(const std::map<std::string, std::string>& raw,
                                      std::vector<std::string> online = {"ACC1", "ACC2"},
                                      std::optional<std::string> day = std::string("20261009")) {
        const auto parsed = TdTransfersQuery::parse(params(raw));
        if (!parsed.has_value()) {
            return std::nullopt;
        }
        return query().execute(*parsed, online, day);
    }
};

// ===== 信封与空语义（契约 rest §2.9.20/§2.9.2）=====

TEST_F(TdTransfersQueryTest, EmptyDatabaseReturnsAvailableEnvelopeWithNoItems) {
    create_db();
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["trading_day"].get<std::string>(), "20261009");
    EXPECT_TRUE((*body)["online_accounts"].is_array());
    EXPECT_EQ((*body)["online_accounts"].size(), 2U);
    EXPECT_TRUE((*body)["items"].is_array());
    EXPECT_TRUE((*body)["items"].empty());
    EXPECT_TRUE((*body)["next_cursor"].is_null());
}

TEST_F(TdTransfersQueryTest, NoOnlineAccountsYieldsNullTradingDayAndEmptyItems) {
    create_db();
    insert_transfer({});
    const auto body = run({}, /*online=*/{}, /*day=*/std::nullopt);
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    EXPECT_TRUE((*body)["trading_day"].is_null());
    EXPECT_TRUE((*body)["online_accounts"].empty());
    EXPECT_TRUE((*body)["items"].empty());
    EXPECT_TRUE((*body)["next_cursor"].is_null());
}

TEST_F(TdTransfersQueryTest, NoOnlineAccountsStillReportsDegradationWhenDatabaseUnreadable) {
    // 无在线账户但库不存在：必须降级（不能拿空 items 冒充「今天没数据」，契约 §2.9.8）
    const auto body = run({}, /*online=*/{}, /*day=*/std::nullopt);
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["reason"].get<std::string>(), "not_found");
    EXPECT_FALSE((*body).contains("items"));
}

TEST_F(TdTransfersQueryTest, HistoricalQueryWorksWithoutOnlineAccounts) {
    create_db();
    dztrader::test::TdTransferSerialRowSeed seed;
    seed.account_id = "ACC_GONE";
    seed.date = "20261008";
    insert_transfer(seed);

    const auto body = run({{"date", "20261008"}}, /*online=*/{}, /*day=*/std::nullopt);
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["trading_day"].get<std::string>(), "20261008");
    EXPECT_TRUE((*body)["online_accounts"].empty());
    ASSERT_EQ((*body)["items"].size(), 1U);
    EXPECT_EQ((*body)["items"][0]["account_id"].get<std::string>(), "ACC_GONE");
}

// ===== 行 schema 与字段（契约 rest §2.9.20）=====

TEST_F(TdTransfersQueryTest, RowCarriesContractFieldsAndNoInternalColumns) {
    create_db();
    dztrader::test::TdTransferSerialRowSeed seed;
    seed.account_id = "ACC1";
    seed.date = "20261009";
    seed.time = 34200;
    seed.direction = "out";
    seed.amount = 12345.67;
    seed.status = "reversed";
    seed.serial_key = "202002|999|B999|888";
    seed.gateway = "dztd_ctp";
    seed.ext = R"({"bank_account":"6222020200112233445","plate_serial":123})";
    insert_transfer(seed);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ((*body)["items"].size(), 1U);
    const auto& row = (*body)["items"][0];
    EXPECT_EQ(row.size(), 7U);
    EXPECT_EQ(row["account_id"].get<std::string>(), "ACC1");
    EXPECT_EQ(row["date"].get<std::string>(), "20261009");
    EXPECT_EQ(row["time"].get<int>(), 34200);
    EXPECT_EQ(row["direction"].get<std::string>(), "out");
    EXPECT_TRUE(row["amount"].is_number_float());
    EXPECT_DOUBLE_EQ(row["amount"].get<double>(), 12345.67);
    EXPECT_EQ(row["status"].get<std::string>(), "reversed");
    EXPECT_TRUE(row["ext"].is_object());
    EXPECT_EQ(row["ext"]["bank_account"].get<std::string>(), "6222020200112233445");
    EXPECT_EQ(row["ext"]["plate_serial"].get<int>(), 123);
    // 契约 §2.9.20：不返回 gateway/serial_key/内部排序键/seq
    for (const char* key : {"gateway", "serial_key", "sort_key", "seq"}) {
        EXPECT_FALSE(row.contains(key)) << key;
    }
    const std::string dumped = body->dump();
    EXPECT_EQ(dumped.find("202002|999|B999|888"), std::string::npos);
    EXPECT_EQ(dumped.find("dztd_ctp"), std::string::npos);
}

TEST_F(TdTransfersQueryTest, TimeMinusOneIsReturnedAsIs) {
    create_db();
    dztrader::test::TdTransferSerialRowSeed seed;
    seed.time = -1;
    insert_transfer(seed);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ((*body)["items"].size(), 1U);
    EXPECT_EQ((*body)["items"][0]["time"].get<int>(), -1);
}

// ===== ext 容错与安全（契约 rest §2.9.20）=====

TEST_F(TdTransfersQueryTest, ExtPreservesTwentySevenKeysAndTypes) {
    create_db();
    const nlohmann::json ext = {
        {"plate_serial", 123},
        {"trade_date", "20261009"},
        {"trading_day", "20261009"},
        {"trade_time", "09:30:00"},
        {"trade_code", "202001"},
        {"session_id", 42},
        {"bank_id", "ICBC"},
        {"bank_branch_id", "0001"},
        {"bank_acc_type", "1"},
        {"bank_account", "6222020200112233445"},
        {"bank_serial", "B202610090001"},
        {"broker_id", "9999"},
        {"broker_branch_id", "0002"},
        {"future_acc_type", "1"},
        {"investor_id", "00001"},
        {"future_serial", 456},
        {"id_card_type", "0"},
        {"identified_card_no", "110101199001010000"},
        {"currency_id", "CNY"},
        {"trade_amount", 10000.5},
        {"cust_fee", 1.25},
        {"broker_fee", 0.75},
        {"availability_flag", "1"},
        {"operator_code", "OP01"},
        {"bank_new_account", "6222020200112233446"},
        {"error_id", 0},
        {"error_msg", ""},
    };
    ASSERT_EQ(ext.size(), 27U);
    dztrader::test::TdTransferSerialRowSeed seed;
    seed.ext = ext.dump();
    insert_transfer(seed);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ((*body)["items"].size(), 1U);
    const auto& out = (*body)["items"][0]["ext"];
    ASSERT_TRUE(out.is_object());
    EXPECT_EQ(out.size(), 27U);
    EXPECT_EQ(out["plate_serial"].get<int>(), 123);
    EXPECT_EQ(out["session_id"].get<int>(), 42);
    EXPECT_EQ(out["future_serial"].get<int>(), 456);
    EXPECT_EQ(out["error_id"].get<int>(), 0);
    EXPECT_EQ(out["bank_account"].get<std::string>(), "6222020200112233445");
    EXPECT_EQ(out["bank_serial"].get<std::string>(), "B202610090001");
    EXPECT_EQ(out["currency_id"].get<std::string>(), "CNY");
    EXPECT_EQ(out["trade_amount"].get<double>(), 10000.5);
    EXPECT_EQ(out["cust_fee"].get<double>(), 1.25);
    EXPECT_EQ(out["availability_flag"].get<std::string>(), "1");
    EXPECT_EQ(out["error_msg"].get<std::string>(), "");
}

TEST_F(TdTransfersQueryTest, InvalidExtJsonBecomesEmptyObject) {
    create_db();
    dztrader::test::TdTransferSerialRowSeed seed;
    seed.ext = "{not valid json";
    insert_transfer(seed);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ((*body)["items"].size(), 1U);
    EXPECT_TRUE((*body)["items"][0]["ext"].is_object());
    EXPECT_TRUE((*body)["items"][0]["ext"].empty());
}

TEST_F(TdTransfersQueryTest, NonObjectExtJsonBecomesEmptyObject) {
    create_db();
    dztrader::test::TdTransferSerialRowSeed array_seed;
    array_seed.serial_key = "K1";
    array_seed.ext = "[1,2,3]";
    insert_transfer(array_seed);
    dztrader::test::TdTransferSerialRowSeed number_seed;
    number_seed.serial_key = "K2";
    number_seed.ext = "42";
    insert_transfer(number_seed);
    dztrader::test::TdTransferSerialRowSeed string_seed;
    string_seed.serial_key = "K3";
    string_seed.ext = "\"text\"";
    insert_transfer(string_seed);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ((*body)["items"].size(), 3U);
    for (const auto& row : (*body)["items"]) {
        EXPECT_TRUE(row["ext"].is_object());
        EXPECT_TRUE(row["ext"].empty());
    }
}

TEST_F(TdTransfersQueryTest, ExtPasswordKeysAreStrippedAndOtherKeysKept) {
    create_db();
    dztrader::test::TdTransferSerialRowSeed seed;
    seed.ext = R"({"bank_account":"6222","bank_password":"secret-bank",)"
               R"("future_password":"secret-future","Password":"secret-mixed",)"
               R"("nested":{"user_password":"secret-nested","keep":"ok"},)"
               R"("list":[{"apiPassword":"secret-list","x":1}]})";
    insert_transfer(seed);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ((*body)["items"].size(), 1U);
    const auto& ext = (*body)["items"][0]["ext"];
    ASSERT_TRUE(ext.is_object());
    EXPECT_EQ(ext["bank_account"].get<std::string>(), "6222");
    EXPECT_FALSE(ext.contains("bank_password"));
    EXPECT_FALSE(ext.contains("future_password"));
    EXPECT_FALSE(ext.contains("Password"));
    EXPECT_EQ(ext["nested"]["keep"].get<std::string>(), "ok");
    EXPECT_FALSE(ext["nested"].contains("user_password"));
    EXPECT_EQ(ext["list"][0]["x"].get<int>(), 1);
    EXPECT_FALSE(ext["list"][0].contains("apiPassword"));
    std::string lowered = body->dump();
    for (char& ch : lowered) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    EXPECT_EQ(lowered.find("password"), std::string::npos);
    EXPECT_EQ(body->dump().find("secret-"), std::string::npos);
}

// ===== 排序（契约 rest §2.9.20：18:00 锚点 + account_id + serial_key 降序）=====

TEST_F(TdTransfersQueryTest, OrderedByTimeAnchorDescendingIncludingNightSessionAndMinusOne) {
    create_db();
    // 锚点 = (time + 21600) % 86400：
    //   09:00 = 32400 → 54000
    //   01:00 =  3600 → 25200
    //    -1         → 21599
    //   23:00 = 82800 → 18000
    //   21:00 = 75600 → 10800
    const auto add = [this](const std::string& key, int time) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.serial_key = key;
        seed.time = time;
        insert_transfer(seed);
    };
    add("k_09", 32400);
    add("k_01", 3600);
    add("k_neg1", -1);
    add("k_23", 82800);
    add("k_21", 75600);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    const auto& items = (*body)["items"];
    ASSERT_EQ(items.size(), 5U);
    EXPECT_EQ(items[0]["time"].get<int>(), 32400);
    EXPECT_EQ(items[1]["time"].get<int>(), 3600);
    EXPECT_EQ(items[2]["time"].get<int>(), -1);
    EXPECT_EQ(items[3]["time"].get<int>(), 82800);
    EXPECT_EQ(items[4]["time"].get<int>(), 75600);
}

TEST_F(TdTransfersQueryTest, SameAnchorBreaksTieByAccountThenSerialKeyDescending) {
    create_db();
    const auto add = [this](const std::string& account, const std::string& key, double amount) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.account_id = account;
        seed.serial_key = key;
        seed.time = 32400;
        // serial_key 不对外返回，用唯一金额回标每行对应的 key（K2 > K1）。
        seed.amount = amount;
        insert_transfer(seed);
    };
    // 乱序插入；期望降序：ACC2/K2, ACC2/K1, ACC1/K2, ACC1/K1
    add("ACC1", "K1", 101.0);
    add("ACC2", "K1", 201.0);
    add("ACC1", "K2", 102.0);
    add("ACC2", "K2", 202.0);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    const auto& items = (*body)["items"];
    ASSERT_EQ(items.size(), 4U);
    const std::vector<std::pair<std::string, double>> expected = {
        {"ACC2", 202.0}, {"ACC2", 201.0}, {"ACC1", 102.0}, {"ACC1", 101.0}};
    for (size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(items[i]["account_id"].get<std::string>(), expected[i].first) << i;
        EXPECT_DOUBLE_EQ(items[i]["amount"].get<double>(), expected[i].second) << i;
    }
}

TEST_F(TdTransfersQueryTest, CrossAccountSameSecondAndSameSerialKeyIsStable) {
    create_db();
    const auto add = [this](const std::string& account, const std::string& key) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.account_id = account;
        seed.serial_key = key;
        seed.time = 32400;
        // serial_key 不对外返回，用 ext.bank_serial 作为可观测标识验证同账户两行的先后。
        seed.ext = nlohmann::json{{"bank_serial", key}}.dump();
        insert_transfer(seed);
    };
    add("ACC1", "same-key");
    add("ACC2", "same-key");
    add("ACC1", "other-key");
    add("ACC2", "other-key");

    std::vector<std::pair<std::string, std::string>> seen;
    std::string cursor;
    for (int page = 0; page < 6; ++page) {
        std::map<std::string, std::string> raw;
        raw["limit"] = "1";
        if (!cursor.empty()) {
            raw["cursor"] = cursor;
        }
        const auto body = run(raw);
        ASSERT_TRUE(body.has_value()) << "page " << page;
        const auto& items = (*body)["items"];
        ASSERT_LE(items.size(), 1U);
        for (const auto& row : items) {
            seen.emplace_back(row["account_id"].get<std::string>(),
                              row["ext"]["bank_serial"].get<std::string>());
        }
        if ((*body)["next_cursor"].is_null()) {
            break;
        }
        cursor = (*body)["next_cursor"].get<std::string>();
    }
    // 排序 = anchor DESC → account_id DESC → serial_key DESC；"same-key" > "other-key"，
    // 故顺序为 ACC2/same-key, ACC2/other-key, ACC1/same-key, ACC1/other-key。
    const std::vector<std::pair<std::string, std::string>> expected = {
        {"ACC2", "same-key"}, {"ACC2", "other-key"}, {"ACC1", "same-key"}, {"ACC1", "other-key"}};
    EXPECT_EQ(seen, expected);
}

// ===== 分页（契约 rest §2.9.20/§2.9.2：默认 200、上限 1000、禁 OFFSET、不重不漏）=====

TEST_F(TdTransfersQueryTest, DefaultLimitIsTwoHundredRows) {
    create_db();
    for (int32_t i = 0; i < 205; ++i) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.serial_key = std::format("K{:04d}", i);
        seed.time = 32400 + i;
        insert_transfer(seed);
    }
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_EQ((*body)["items"].size(), 200U);
    EXPECT_TRUE((*body)["next_cursor"].is_string());
}

TEST_F(TdTransfersQueryTest, CursorPaginationIsStableAndLossless) {
    create_db();
    constexpr int kTotal = 25;
    for (int32_t i = 0; i < kTotal; ++i) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.serial_key = std::format("K{:04d}", i);
        // 同秒 → 由 serial_key 破并列，覆盖游标第三坐标段
        seed.time = 32400;
        seed.amount = static_cast<double>(i);
        insert_transfer(seed);
    }

    std::vector<double> seen_amounts;
    std::string cursor;
    for (int page = 0; page < 10; ++page) {
        std::map<std::string, std::string> raw;
        raw["limit"] = "10";
        if (!cursor.empty()) {
            raw["cursor"] = cursor;
        }
        const auto body = run(raw);
        ASSERT_TRUE(body.has_value()) << "page " << page;
        EXPECT_TRUE((*body)["available"].get<bool>());
        const auto& items = (*body)["items"];
        for (const auto& row : items) {
            seen_amounts.push_back(row["amount"].get<double>());
        }
        if ((*body)["next_cursor"].is_null()) {
            break;
        }
        cursor = (*body)["next_cursor"].get<std::string>();
    }
    ASSERT_EQ(seen_amounts.size(), static_cast<size_t>(kTotal));
    // K0024 降序到 K0000 → 金额 24.0 降序到 0.0
    for (int32_t i = 0; i < kTotal; ++i) {
        EXPECT_DOUBLE_EQ(seen_amounts[static_cast<size_t>(i)], static_cast<double>(kTotal - 1 - i));
    }
}

TEST_F(TdTransfersQueryTest, ExactPageSizeHasNoNextCursor) {
    create_db();
    for (int32_t i = 0; i < 2; ++i) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.serial_key = std::format("K{}", i);
        insert_transfer(seed);
    }
    const auto body = run({{"limit", "2"}});
    ASSERT_TRUE(body.has_value());
    EXPECT_EQ((*body)["items"].size(), 2U);
    EXPECT_TRUE((*body)["next_cursor"].is_null());
}

TEST_F(TdTransfersQueryTest, PaginationWithLimitTwoRebuildsFullOrder) {
    create_db();
    for (int32_t i = 0; i < 5; ++i) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.serial_key = std::format("K{}", i);
        seed.time = 32400 + i * 60;
        insert_transfer(seed);
    }
    const auto full = run({});
    ASSERT_TRUE(full.has_value());
    ASSERT_EQ((*full)["items"].size(), 5U);

    std::vector<int> times;
    std::string cursor;
    for (int page = 0; page < 5; ++page) {
        std::map<std::string, std::string> raw;
        raw["limit"] = "2";
        if (!cursor.empty()) {
            raw["cursor"] = cursor;
        }
        const auto body = run(raw);
        ASSERT_TRUE(body.has_value()) << "page " << page;
        for (const auto& row : (*body)["items"]) {
            times.push_back(row["time"].get<int>());
        }
        if ((*body)["next_cursor"].is_null()) {
            break;
        }
        cursor = (*body)["next_cursor"].get<std::string>();
    }
    ASSERT_EQ(times.size(), 5U);
    for (size_t i = 0; i < times.size(); ++i) {
        EXPECT_EQ(times[i], (*full)["items"][i]["time"].get<int>()) << i;
    }
}

// ===== 参数校验与游标作用域（契约 rest §2.9.20/§2.9.2）=====

TEST_F(TdTransfersQueryTest, LimitOutOfRangeOrNonNumericIsBadRequest) {
    create_db();
    for (const char* bad : {"0", "1001", "-1", "abc", "12abc"}) {
        EXPECT_FALSE(run({{"limit", bad}}).has_value()) << bad;
    }
    EXPECT_TRUE(run({{"limit", "1"}}).has_value());
    EXPECT_TRUE(run({{"limit", "1000"}}).has_value());
}

TEST_F(TdTransfersQueryTest, InvalidDateIsBadRequest) {
    create_db();
    for (const char* bad : {"2026-11-03", "2026113", "20261301", "20261309", "abcd"}) {
        EXPECT_FALSE(run({{"date", bad}}).has_value()) << bad;
    }
}

TEST_F(TdTransfersQueryTest, EmptyDateIsDefaultMode) {
    create_db();
    dztrader::test::TdTransferSerialRowSeed seed;
    seed.date = "20261009";
    insert_transfer(seed);
    const auto body = run({{"date", ""}});
    ASSERT_TRUE(body.has_value());
    EXPECT_EQ((*body)["trading_day"].get<std::string>(), "20261009");
    EXPECT_EQ((*body)["items"].size(), 1U);
}

TEST_F(TdTransfersQueryTest, CursorBoundToScopeAccountsAndTradingDay) {
    create_db();
    for (int32_t i = 0; i < 5; ++i) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.serial_key = std::format("K{}", i);
        seed.time = 32400 + i;
        insert_transfer(seed);
    }
    const auto first = run({{"limit", "2"}});
    ASSERT_TRUE(first.has_value());
    const auto cursor = (*first)["next_cursor"].get<std::string>();

    // 作用域不符（accounts 变化）→ 400（nullopt）
    EXPECT_FALSE(run({{"limit", "2"}, {"cursor", cursor}, {"accounts", "ACC1"}}).has_value());
    // 作用域不符（交易日变化）→ 400
    EXPECT_FALSE(
        run({{"limit", "2"}, {"cursor", cursor}}, {"ACC1", "ACC2"}, std::string("20261010"))
            .has_value());
    // 另一端点（成交）的作用域指纹不同 → 转账流水端点拒绝（端点参与作用域）
    const uint64_t trades_scope =
        td_cursor_scope("GET /api/td/trades", {}, std::string_view("20261009"));
    const std::string trades_cursor = td_encode_cursor(trades_scope,
                                                       "54000|41434331\x1f"
                                                       "53484645\x1f"
                                                       "31");
    EXPECT_FALSE(run({{"limit", "2"}, {"cursor", trades_cursor}}).has_value());
    // 同一作用域 → 正常续页
    const auto second = run({{"limit", "2"}, {"cursor", cursor}});
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ((*second)["items"].size(), 2U);
}

TEST_F(TdTransfersQueryTest, CursorWithoutCurrentTradingDayIsBadRequest) {
    create_db();
    for (int i = 0; i < 2; ++i) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.serial_key = std::format("K{}", i);
        seed.time = 32400 + i;
        insert_transfer(seed);
    }
    const auto first = run({{"limit", "1"}}, {"ACC1"}, std::string("20261009"));
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE((*first)["next_cursor"].is_string());
    const auto cursor = (*first)["next_cursor"].get<std::string>();
    // 同一游标 + 当前交易日 → 正常续页
    const auto second =
        run({{"limit", "1"}, {"cursor", cursor}}, {"ACC1"}, std::string("20261009"));
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ((*second)["items"].size(), 1U);
    // 无当前交易日（无在线账户）→ 无游标作用域 → 400（校验在空列表早退之前）
    const auto body =
        run({{"limit", "1"}, {"cursor", cursor}}, /*online=*/{}, /*day=*/std::nullopt);
    EXPECT_FALSE(body.has_value());
}

TEST_F(TdTransfersQueryTest, HistoricalCursorIsRejectedAcrossDatesAndModes) {
    create_db();
    for (int i = 0; i < 3; ++i) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.date = "20261008";
        seed.serial_key = std::format("K{}", i);
        seed.time = 32400 + i;
        insert_transfer(seed);
    }
    const auto first = run({{"date", "20261008"}, {"limit", "2"}});
    ASSERT_TRUE(first.has_value());
    ASSERT_EQ((*first)["items"].size(), 2U);
    const auto cursor = (*first)["next_cursor"].get<std::string>();

    const auto second = run({{"date", "20261008"}, {"limit", "2"}, {"cursor", cursor}});
    ASSERT_TRUE(second.has_value());
    ASSERT_EQ((*second)["items"].size(), 1U);
    EXPECT_EQ((*second)["trading_day"].get<std::string>(), "20261008");

    // 跨日期 → 400
    EXPECT_FALSE(run({{"date", "20261009"}, {"limit", "2"}, {"cursor", cursor}}).has_value());
    // 历史模式游标拿到缺省模式 → 400
    EXPECT_FALSE(run({{"limit", "2"}, {"cursor", cursor}}).has_value());
    // 缺省模式游标拿到显式同日历史模式 → 400（h\x1f 前缀隔离）
    dztrader::test::TdTransferSerialRowSeed today;
    today.date = "20261009";
    for (int i = 0; i < 3; ++i) {
        today.serial_key = std::format("T{}", i);
        today.time = 32400 + i;
        insert_transfer(today);
    }
    const auto real_first = run({{"limit", "2"}});
    ASSERT_TRUE(real_first.has_value());
    ASSERT_TRUE((*real_first)["next_cursor"].is_string());
    const auto default_cursor = (*real_first)["next_cursor"].get<std::string>();
    EXPECT_FALSE(
        run({{"date", "20261009"}, {"limit", "2"}, {"cursor", default_cursor}}).has_value());
}

TEST_F(TdTransfersQueryTest, MalformedCursorIsBadRequest) {
    create_db();
    EXPECT_FALSE(run({{"cursor", "not-a-cursor"}}).has_value());
    EXPECT_FALSE(run({{"cursor", "deadbeef"}}).has_value());
    // 合法外层 hex 但坐标段被破坏 → 400
    const std::string broken = td_hex_encode("1|0000000000000001|bad-coord");
    EXPECT_TRUE(TdTransfersQuery::parse(params({{"cursor", broken}})).has_value());
    EXPECT_FALSE(run({{"cursor", broken}}).has_value());
    // 作用域正确但坐标段非法 → 400
    const uint64_t scope =
        td_cursor_scope("GET /api/td/transfers", {}, std::string_view("20261009"));
    const std::string bad_coord = td_encode_cursor(scope, "54000|zz");
    EXPECT_FALSE(run({{"cursor", bad_coord}}).has_value());
    const std::string missing_sep = td_encode_cursor(scope, "54000|41434331");
    EXPECT_FALSE(run({{"cursor", missing_sep}}).has_value());
    const std::string bad_anchor = td_encode_cursor(scope,
                                                    "54x00|41434331\x1f"
                                                    "4b31");
    EXPECT_FALSE(run({{"cursor", bad_anchor}}).has_value());
}

// ===== 账户范围（契约 rest §2.9.20：缺省全部账户，不与在线集合求交）=====

TEST_F(TdTransfersQueryTest, DefaultDateAccountsFilterIncludesOfflineAndDeletedAccounts) {
    create_db();
    dztrader::test::TdTransferSerialRowSeed live;
    live.account_id = "ACC1";
    live.serial_key = "K1";
    live.time = 32400;
    insert_transfer(live);
    dztrader::test::TdTransferSerialRowSeed gone;
    gone.account_id = "ACC_GONE";
    gone.serial_key = "K2";
    gone.time = 32401;
    insert_transfer(gone);

    // 缺省 accounts = 全部账户（含不在在线集合的已删除/离线账户）
    const auto all = run({});
    ASSERT_TRUE(all.has_value());
    ASSERT_EQ((*all)["items"].size(), 2U);
    EXPECT_EQ((*all)["items"][0]["account_id"].get<std::string>(), "ACC_GONE");
    EXPECT_EQ((*all)["items"][1]["account_id"].get<std::string>(), "ACC1");

    // 显式 accounts 过滤非在线账户 → 照常返回
    const auto selected = run({{"accounts", "ACC_GONE"}});
    ASSERT_TRUE(selected.has_value());
    ASSERT_EQ((*selected)["items"].size(), 1U);
    EXPECT_EQ((*selected)["items"][0]["account_id"].get<std::string>(), "ACC_GONE");
}

TEST_F(TdTransfersQueryTest, HistoricalDateEchoesRequestedDayAndKeepsLiveOnlineSet) {
    create_db();
    dztrader::test::TdTransferSerialRowSeed seed;
    seed.account_id = "ACC9";
    seed.date = "20261008";
    insert_transfer(seed);

    const auto body = run({{"date", "20261008"}}, /*online=*/{"ACC1"});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["trading_day"].get<std::string>(), "20261008");
    EXPECT_EQ((*body)["online_accounts"], nlohmann::json::array({"ACC1"}));
    ASSERT_EQ((*body)["items"].size(), 1U);
    EXPECT_EQ((*body)["items"][0]["account_id"].get<std::string>(), "ACC9");

    const auto other = run({{"date", "20261008"}, {"accounts", "ACC1"}}, /*online=*/{"ACC1"});
    ASSERT_TRUE(other.has_value());
    EXPECT_TRUE((*other)["items"].empty());
}

TEST_F(TdTransfersQueryTest, DefaultPathUsesCurrentTradingDayOnly) {
    create_db();
    dztrader::test::TdTransferSerialRowSeed previous;
    previous.date = "20261008";
    previous.serial_key = "K1";
    insert_transfer(previous);
    dztrader::test::TdTransferSerialRowSeed current;
    current.date = "20261009";
    current.serial_key = "K2";
    insert_transfer(current);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ((*body)["items"].size(), 1U);
    EXPECT_EQ((*body)["items"][0]["date"].get<std::string>(), "20261009");

    const auto historical = run({{"date", "20261008"}});
    ASSERT_TRUE(historical.has_value());
    ASSERT_EQ((*historical)["items"].size(), 1U);
    EXPECT_EQ((*historical)["items"][0]["date"].get<std::string>(), "20261008");
}

TEST_F(TdTransfersQueryTest, HistoricalEmptyDayReturnsAvailableEnvelope) {
    create_db();
    const auto body = run({{"date", "20261007"}}, /*online=*/{}, /*day=*/std::nullopt);
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["trading_day"].get<std::string>(), "20261007");
    EXPECT_TRUE((*body)["items"].empty());
    EXPECT_TRUE((*body)["next_cursor"].is_null());
}

// ===== 降级（契约 rest §2.9.20/§2.9.8：200 + available:false + reason，不 5xx）=====

TEST_F(TdTransfersQueryTest, DegradesWhenDatabaseMissing) {
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["reason"].get<std::string>(), "not_found");
    EXPECT_FALSE((*body).contains("items"));
    EXPECT_FALSE((*body).contains("next_cursor"));
    EXPECT_FALSE((*body).contains("trading_day"));
    EXPECT_FALSE((*body).contains("online_accounts"));
    EXPECT_FALSE((*body).contains("market_reason"));
}

TEST_F(TdTransfersQueryTest, HistoricalModeDegradesWhenDatabaseMissing) {
    const auto body = run({{"date", "20261008"}});
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["reason"].get<std::string>(), "not_found");
}

TEST_F(TdTransfersQueryTest, DegradesOnSchemaVersionMismatch) {
    create_db();
    {
        sqlite3* db = open();
        // v4 旧库（无 transfer_serials）：必须判 schema_mismatch，而不是 query_failed
        EXPECT_EQ(SQLITE_OK, exec_sql(db, "PRAGMA user_version=4"));
        sqlite3_close(db);
    }
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["reason"].get<std::string>(), "schema_mismatch");
}

TEST_F(TdTransfersQueryTest, DegradesOnNonSqliteFile) {
    std::ofstream out(db_path_, std::ios::binary);
    ASSERT_TRUE(out.good());
    out << "this is definitely not a sqlite database file";
    out.close();

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["reason"].get<std::string>(), "open_failed");
}

TEST_F(TdTransfersQueryTest, DegradesWhenReadLockCannotBeAcquired) {
    create_db();
    // 生产库是 WAL（写不影响读），读锁竞争只出现在回滚日志模式下：先把库切回 DELETE，
    // 再用另一连接持 EXCLUSIVE，只读连接在 200ms busy_timeout 内拿不到读锁 → reason=busy。
    {
        sqlite3* setup = open();
        EXPECT_EQ(SQLITE_OK, exec_sql(setup, "PRAGMA journal_mode=DELETE"));
        sqlite3_close(setup);
    }
    sqlite3* locker = nullptr;
    ASSERT_EQ(SQLITE_OK,
              sqlite3_open_v2(db_path_.c_str(), &locker, SQLITE_OPEN_READWRITE, nullptr));
    ASSERT_EQ(SQLITE_OK, exec_sql(locker, "BEGIN EXCLUSIVE"));

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["reason"].get<std::string>(), "busy");

    EXPECT_EQ(SQLITE_OK, exec_sql(locker, "ROLLBACK"));
    sqlite3_close(locker);
}

TEST_F(TdTransfersQueryTest, DegradesOnQueryFailure) {
    create_db();
    {
        sqlite3* db = open();
        // 版本仍是当前值，但表缺失 → 查询执行失败（不是 schema 版本问题）
        EXPECT_EQ(SQLITE_OK, exec_sql(db, "DROP TABLE transfer_serials"));
        sqlite3_close(db);
    }
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["reason"].get<std::string>(), "query_failed");
}

// ===== 不读行情库（契约 rest §2.9.20：无 market_reason）=====

TEST_F(TdTransfersQueryTest, DoesNotReadMarketDbAndNeverEmitsMarketReason) {
    create_db();
    dztrader::test::TdTransferSerialRowSeed seed;
    insert_transfer(seed);
    // 行情库路径指向损坏的非 SQLite 文件：若实现误读行情库会触发降级或 market_reason。
    {
        std::ofstream out(market_db_path_, std::ios::binary);
        ASSERT_TRUE(out.good());
        out << "corrupted market db";
        out.close();
    }
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    EXPECT_FALSE((*body).contains("market_reason"));
    ASSERT_EQ((*body)["items"].size(), 1U);
}

// ===== 行排序 sort / dir（契约 rest §2.9.2/§2.9.20）=====

TEST_F(TdTransfersQueryTest, SortWhitelistAcceptsColumnsAndAllTwentySevenExtKeys) {
    create_db();
    const std::vector<std::string> columns = {"account_id", "time", "direction", "amount",
                                              "status"};
    for (const auto& key : columns) {
        EXPECT_TRUE(TdTransfersQuery::parse(params({{"sort", key}})).has_value()) << key;
        EXPECT_TRUE(TdTransfersQuery::parse(params({{"sort", " " + key + " "}})).has_value())
            << key;
        EXPECT_TRUE(TdTransfersQuery::parse(params({{"sort", key}, {"dir", "asc"}})).has_value())
            << key;
        EXPECT_TRUE(TdTransfersQuery::parse(params({{"sort", key}, {"dir", "desc"}})).has_value())
            << key;
    }
    const std::vector<std::string> ext_keys = {
        "plate_serial",     "trade_date",         "trading_day",       "trade_time",
        "trade_code",       "session_id",         "bank_id",           "bank_branch_id",
        "bank_acc_type",    "bank_account",       "bank_serial",       "broker_id",
        "broker_branch_id", "future_acc_type",    "investor_id",       "future_serial",
        "id_card_type",     "identified_card_no", "currency_id",       "trade_amount",
        "cust_fee",         "broker_fee",         "availability_flag", "operator_code",
        "bank_new_account", "error_id",           "error_msg"};
    ASSERT_EQ(ext_keys.size(), 27U);
    for (const auto& key : ext_keys) {
        const std::string sort = "ext." + key;
        EXPECT_TRUE(TdTransfersQuery::parse(params({{"sort", sort}})).has_value()) << sort;
        EXPECT_TRUE(TdTransfersQuery::parse(params({{"sort", " " + sort + " "}})).has_value())
            << sort;
        EXPECT_TRUE(TdTransfersQuery::parse(params({{"sort", sort}, {"dir", "desc"}})).has_value())
            << sort;
    }
}

TEST_F(TdTransfersQueryTest, UnknownExtOrInternalFieldsAreBadRequest) {
    create_db();
    for (const char* key : {"serial_key", "gateway", "date", "seq", "sort_key", "ext", "ext.",
                            "ext.password", "ext.unknown", "ext.PlateSerial", "ext.plate_serial2",
                            "plate_serial", "Amount", "ext.bank_account.extra"}) {
        EXPECT_FALSE(TdTransfersQuery::parse(params({{"sort", key}})).has_value()) << key;
    }
}

TEST_F(TdTransfersQueryTest, InvalidDirIsBadRequestEvenWithoutSort) {
    create_db();
    for (const char* dir : {"ascx", "ASC", "Asc", "descending", "up", "0", " asc x"}) {
        EXPECT_FALSE(TdTransfersQuery::parse(params({{"dir", dir}})).has_value()) << dir;
        EXPECT_FALSE(
            TdTransfersQuery::parse(params({{"sort", "amount"}, {"dir", dir}})).has_value())
            << dir;
    }
    EXPECT_TRUE(TdTransfersQuery::parse(params({{"dir", "desc"}})).has_value());
    EXPECT_TRUE(TdTransfersQuery::parse(params({{"sort", ""}, {"dir", "desc"}})).has_value());
    EXPECT_TRUE(TdTransfersQuery::parse(params({{"sort", "   "}, {"dir", " desc "}})).has_value());
}

TEST_F(TdTransfersQueryTest, DirWithoutSortKeepsDefaultOrderAndCursor) {
    create_db();
    for (int i = 0; i < 3; ++i) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.serial_key = std::format("K{}", i + 1);
        seed.time = 32400 + i;
        insert_transfer(seed);
    }
    const auto base = run({{"limit", "1"}});
    ASSERT_TRUE(base.has_value());
    const auto with_dir = run({{"limit", "1"}, {"dir", "desc"}});
    ASSERT_TRUE(with_dir.has_value());
    const auto empty_sort = run({{"limit", "1"}, {"sort", ""}, {"dir", "desc"}});
    ASSERT_TRUE(empty_sort.has_value());
    const auto blank_sort = run({{"limit", "1"}, {"sort", "   "}, {"dir", "desc"}});
    ASSERT_TRUE(blank_sort.has_value());
    EXPECT_EQ(*with_dir, *base);
    EXPECT_EQ(*empty_sort, *base);
    EXPECT_EQ(*blank_sort, *base);
}

TEST_F(TdTransfersQueryTest, SortByAmountUsesNumericOrderWithAccountAndSerialTieBreakAscending) {
    create_db();
    struct Row {
        std::string account_id;
        std::string serial_key;
        std::string tag;
        double amount;
    };
    for (const Row& row : {Row{"ACC1", "K1", "K1", 5.0}, Row{"ACC1", "K2", "K2", 5.0},
                           Row{"ACC2", "K1", "ACC2K1", 5.0}, Row{"ACC1", "K3", "K3", 2.0},
                           Row{"ACC2", "K2", "ACC2K2", 10.0}}) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.account_id = row.account_id;
        seed.serial_key = row.serial_key;
        seed.amount = row.amount;
        seed.time = 32400;
        seed.ext = nlohmann::json{{"bank_serial", row.tag}}.dump();
        insert_transfer(seed);
    }
    const auto tags_of = [](const nlohmann::json& body) {
        std::vector<std::string> tags;
        for (const auto& item : body["items"]) {
            tags.push_back(item["ext"].value("bank_serial", ""));
        }
        return tags;
    };
    const auto asc = run({{"sort", "amount"}, {"dir", "asc"}});
    ASSERT_TRUE(asc.has_value());
    // 金额数值序；同值 tie-break = (account_id, serial_key) 恒升序。
    EXPECT_EQ(tags_of(*asc), (std::vector<std::string>{"K3", "K1", "K2", "ACC2K1", "ACC2K2"}));
    const auto desc = run({{"sort", "amount"}, {"dir", "desc"}});
    ASSERT_TRUE(desc.has_value());
    EXPECT_EQ(tags_of(*desc), (std::vector<std::string>{"ACC2K2", "K1", "K2", "ACC2K1", "K3"}));
    // 缺省 dir = asc
    const auto default_dir = run({{"sort", "amount"}});
    ASSERT_TRUE(default_dir.has_value());
    EXPECT_EQ(*default_dir, *asc);
}

TEST_F(TdTransfersQueryTest, SortByAccountIdUsesUtf8ByteOrder) {
    create_db();
    for (const char* account : {"ACC1", "ACC10", "ACC2"}) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.account_id = account;
        seed.serial_key = "K1";
        seed.time = 32400;
        seed.ext = nlohmann::json{{"bank_serial", account}}.dump();
        insert_transfer(seed);
    }
    const auto tags_of = [](const nlohmann::json& body) {
        std::vector<std::string> tags;
        for (const auto& item : body["items"]) {
            tags.push_back(item["ext"].value("bank_serial", ""));
        }
        return tags;
    };
    const auto asc = run({{"sort", "account_id"}, {"dir", "asc"}});
    ASSERT_TRUE(asc.has_value());
    EXPECT_EQ(tags_of(*asc), (std::vector<std::string>{"ACC1", "ACC10", "ACC2"}));
    const auto desc = run({{"sort", "account_id"}, {"dir", "desc"}});
    ASSERT_TRUE(desc.has_value());
    EXPECT_EQ(tags_of(*desc), (std::vector<std::string>{"ACC2", "ACC10", "ACC1"}));
}

TEST_F(TdTransfersQueryTest, SortByDirectionUsesDefinitionOrderWithUnknownLast) {
    create_db();
    struct Row {
        std::string serial_key;
        std::string direction;
    };
    for (const Row& row : {Row{"K1", "in"}, Row{"K2", "out"}, Row{"K3", "unknown"},
                           Row{"K4", "weird"}, Row{"K5", "in"}, Row{"K6", "out"}}) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.serial_key = row.serial_key;
        seed.direction = row.direction;
        seed.time = 32400;
        seed.ext = nlohmann::json{{"bank_serial", row.serial_key}}.dump();
        insert_transfer(seed);
    }
    const auto tags_of = [](const nlohmann::json& body) {
        std::vector<std::string> tags;
        for (const auto& item : body["items"]) {
            tags.push_back(item["ext"].value("bank_serial", ""));
        }
        return tags;
    };
    const auto asc = run({{"sort", "direction"}, {"dir", "asc"}});
    ASSERT_TRUE(asc.has_value());
    // 定义序 in -> out -> unknown/其它；同 rank 按 (account_id, serial_key) 升序。
    EXPECT_EQ(tags_of(*asc), (std::vector<std::string>{"K1", "K5", "K2", "K6", "K3", "K4"}));
    const auto desc = run({{"sort", "direction"}, {"dir", "desc"}});
    ASSERT_TRUE(desc.has_value());
    EXPECT_EQ(tags_of(*desc), (std::vector<std::string>{"K3", "K4", "K2", "K6", "K1", "K5"}));
}

TEST_F(TdTransfersQueryTest, SortByStatusUsesDefinitionOrderWithUnknownLast) {
    create_db();
    struct Row {
        std::string serial_key;
        std::string status;
    };
    for (const Row& row : {Row{"K1", "valid"}, Row{"K2", "reversed"}, Row{"K3", "unconfirmed"},
                           Row{"K4", "unknown"}, Row{"K5", "weird"}, Row{"K6", "valid"}}) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.serial_key = row.serial_key;
        seed.status = row.status;
        seed.time = 32400;
        seed.ext = nlohmann::json{{"bank_serial", row.serial_key}}.dump();
        insert_transfer(seed);
    }
    const auto tags_of = [](const nlohmann::json& body) {
        std::vector<std::string> tags;
        for (const auto& item : body["items"]) {
            tags.push_back(item["ext"].value("bank_serial", ""));
        }
        return tags;
    };
    const auto asc = run({{"sort", "status"}, {"dir", "asc"}});
    ASSERT_TRUE(asc.has_value());
    EXPECT_EQ(tags_of(*asc), (std::vector<std::string>{"K1", "K6", "K2", "K3", "K4", "K5"}));
    const auto desc = run({{"sort", "status"}, {"dir", "desc"}});
    ASSERT_TRUE(desc.has_value());
    EXPECT_EQ(tags_of(*desc), (std::vector<std::string>{"K4", "K5", "K3", "K2", "K1", "K6"}));
}

TEST_F(TdTransfersQueryTest, SortByTimeUsesIntradaySecondsWithMinusOneFirstAndNightBeforeMidnight) {
    create_db();
    const std::vector<std::pair<std::string, int>> rows = {
        {"K1", 32400}, {"K2", 75600}, {"K3", 3600}, {"K4", -1}};
    for (const auto& [serial_key, time] : rows) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.serial_key = serial_key;
        seed.time = time;
        seed.ext = nlohmann::json{{"bank_serial", serial_key}}.dump();
        insert_transfer(seed);
    }
    const auto tags_of = [](const nlohmann::json& body) {
        std::vector<std::string> tags;
        for (const auto& item : body["items"]) {
            tags.push_back(item["ext"].value("bank_serial", ""));
        }
        return tags;
    };
    const auto asc = run({{"sort", "time"}, {"dir", "asc"}});
    ASSERT_TRUE(asc.has_value());
    EXPECT_EQ(tags_of(*asc), (std::vector<std::string>{"K4", "K2", "K3", "K1"}));
    const auto desc = run({{"sort", "time"}, {"dir", "desc"}});
    ASSERT_TRUE(desc.has_value());
    EXPECT_EQ(tags_of(*desc), (std::vector<std::string>{"K1", "K3", "K2", "K4"}));
}

TEST_F(TdTransfersQueryTest, EveryExtWhitelistKeySortsByItsDeclaredType) {
    create_db();
    const std::vector<std::string> numeric_keys = {"plate_serial", "session_id", "future_serial",
                                                   "trade_amount", "cust_fee",   "broker_fee",
                                                   "error_id"};
    const std::vector<std::string> text_keys = {
        "trade_date",        "trading_day",    "trade_time",         "trade_code",
        "bank_id",           "bank_branch_id", "bank_acc_type",      "bank_account",
        "bank_serial",       "broker_id",      "broker_branch_id",   "future_acc_type",
        "investor_id",       "id_card_type",   "identified_card_no", "currency_id",
        "availability_flag", "operator_code",  "bank_new_account",   "error_msg"};
    ASSERT_EQ(numeric_keys.size() + text_keys.size(), 27U);
    const auto check_key = [this](const std::string& key, nlohmann::json low, nlohmann::json high) {
        {
            sqlite3* db = open();
            ASSERT_NE(db, nullptr);
            EXPECT_EQ(SQLITE_OK, exec_sql(db, "DELETE FROM transfer_serials"));
            sqlite3_close(db);
        }
        for (const std::pair<std::string, nlohmann::json>& row :
             {std::pair<std::string, nlohmann::json>{"K1", high},
              std::pair<std::string, nlohmann::json>{"K2", low}}) {
            dztrader::test::TdTransferSerialRowSeed seed;
            seed.serial_key = row.first;
            seed.time = 32400;
            nlohmann::json ext = nlohmann::json::object();
            ext[key] = row.second;
            seed.ext = ext.dump();
            insert_transfer(seed);
        }
        const auto asc = run({{"sort", "ext." + key}, {"dir", "asc"}});
        ASSERT_TRUE(asc.has_value()) << key;
        ASSERT_EQ((*asc)["items"].size(), 2U) << key;
        EXPECT_EQ((*asc)["items"][0]["ext"][key], low) << key;
        EXPECT_EQ((*asc)["items"][1]["ext"][key], high) << key;
        const auto desc = run({{"sort", "ext." + key}, {"dir", "desc"}});
        ASSERT_TRUE(desc.has_value()) << key;
        ASSERT_EQ((*desc)["items"].size(), 2U) << key;
        EXPECT_EQ((*desc)["items"][0]["ext"][key], high) << key;
        EXPECT_EQ((*desc)["items"][1]["ext"][key], low) << key;
    };
    for (const auto& key : numeric_keys) {
        check_key(key, 2, 10);
    }
    for (const auto& key : text_keys) {
        check_key(key, "a", "b");
    }
}

TEST_F(TdTransfersQueryTest, ExtSortTreatsMissingEmptyNullAndMalformedJsonAsNullValues) {
    create_db();
    struct Row {
        std::string serial_key;
        std::string ext;
    };
    const std::vector<Row> rows = {
        {"K1", R"({"plate_serial":10,"bank_serial":"K1"})"},
        {"K2", R"({"plate_serial":2,"bank_serial":"K2"})"},
        {"K3", R"({"bank_serial":"K3"})"},
        {"K4", R"({"plate_serial":"","bank_serial":"K4"})"},
        {"K5", "not json"},
        {"K6", R"({"plate_serial":null,"bank_serial":"K6"})"},
        {"K7", R"({"plate_serial":2,"bank_serial":"K7"})"},
        {"K8", "[1,2,3]"},
    };
    for (const Row& row : rows) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.serial_key = row.serial_key;
        seed.time = 32400;
        seed.ext = row.ext;
        insert_transfer(seed);
    }
    const auto tags_of = [](const nlohmann::json& body) {
        std::vector<std::string> tags;
        for (const auto& item : body["items"]) {
            tags.push_back(item["ext"].value("bank_serial", ""));
        }
        return tags;
    };
    const auto asc = run({{"sort", "ext.plate_serial"}, {"dir", "asc"}});
    ASSERT_TRUE(asc.has_value());
    ASSERT_EQ((*asc)["items"].size(), 8U);
    // 缺键 / 空串 / null / 非法 JSON / 非对象 → 空值；升序空值最前，tie = (account, serial) 升序。
    EXPECT_EQ(tags_of(*asc),
              (std::vector<std::string>{"K3", "K4", "", "K6", "", "K2", "K7", "K1"}));
    const auto desc = run({{"sort", "ext.plate_serial"}, {"dir", "desc"}});
    ASSERT_TRUE(desc.has_value());
    EXPECT_EQ(tags_of(*desc),
              (std::vector<std::string>{"K1", "K2", "K7", "K3", "K4", "", "K6", ""}));

    // 行 JSON 的 ext 不随排序改变。
    const auto base = run({});
    ASSERT_TRUE(base.has_value());
    std::map<std::string, nlohmann::json> base_ext;
    for (const auto& item : (*base)["items"]) {
        const std::string tag = item["ext"].value("bank_serial", "");
        if (!tag.empty()) {
            base_ext[tag] = item["ext"];
        }
    }
    for (const auto& item : (*asc)["items"]) {
        const std::string tag = item["ext"].value("bank_serial", "");
        if (!tag.empty()) {
            EXPECT_EQ(item["ext"], base_ext[tag]) << tag;
        }
    }
}

TEST_F(TdTransfersQueryTest, ExtTextKeyUsesUtf8ByteOrderAndEmptyStringIsNull) {
    create_db();
    struct Row {
        std::string serial_key;
        std::string ext;
    };
    const std::vector<Row> rows = {
        {"K1", R"({"bank_serial":"B2"})"},
        {"K2", R"({"bank_serial":"B10"})"},
        {"K3", R"({"bank_serial":""})"},
        {"K4", "{}"},
    };
    for (const Row& row : rows) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.serial_key = row.serial_key;
        seed.time = 32400;
        seed.ext = row.ext;
        insert_transfer(seed);
    }
    const auto values_of = [](const nlohmann::json& body) {
        std::vector<std::string> values;
        for (const auto& item : body["items"]) {
            values.push_back(item["ext"].value("bank_serial", "<missing>"));
        }
        return values;
    };
    const auto asc = run({{"sort", "ext.bank_serial"}, {"dir", "asc"}});
    ASSERT_TRUE(asc.has_value());
    EXPECT_EQ(values_of(*asc), (std::vector<std::string>{"", "<missing>", "B10", "B2"}));
    const auto desc = run({{"sort", "ext.bank_serial"}, {"dir", "desc"}});
    ASSERT_TRUE(desc.has_value());
    EXPECT_EQ(values_of(*desc), (std::vector<std::string>{"B2", "B10", "", "<missing>"}));
}

TEST_F(TdTransfersQueryTest, SortPaginationAscDescIsLosslessWithExtNullsTiesAndMalformedJson) {
    create_db();
    struct Row {
        std::string serial_key;
        std::string ext;
    };
    const std::vector<Row> rows = {
        {"K1", R"({"plate_serial":10,"bank_serial":"K1"})"},
        {"K2", R"({"plate_serial":2,"bank_serial":"K2"})"},
        {"K3", R"({"plate_serial":2,"bank_serial":"K3"})"},
        {"K4", R"({"bank_serial":"K4"})"},
        {"K5", R"({"plate_serial":"","bank_serial":"K5"})"},
        {"K6", "not json"},
        {"K7", R"({"plate_serial":10,"bank_serial":"K7"})"},
        {"K8", R"({"plate_serial":2,"bank_serial":"K8"})"},
    };
    for (const Row& row : rows) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.serial_key = row.serial_key;
        seed.time = 32400;
        seed.ext = row.ext;
        insert_transfer(seed);
    }
    const auto collect = [this](std::map<std::string, std::string> raw) {
        std::vector<std::string> tags;
        std::optional<std::string> cursor;
        int pages = 0;
        while (true) {
            raw["limit"] = "2";
            if (cursor.has_value()) {
                raw["cursor"] = *cursor;
            }
            const auto body = run(raw);
            if (!body.has_value()) {
                ADD_FAILURE() << "page failed";
                break;
            }
            for (const auto& item : (*body)["items"]) {
                tags.push_back(item["ext"].value("bank_serial", ""));
            }
            ++pages;
            if ((*body)["next_cursor"].is_null()) {
                break;
            }
            cursor = (*body)["next_cursor"].get<std::string>();
            if (pages > 20) {
                ADD_FAILURE() << "runaway pagination";
                break;
            }
        }
        EXPECT_EQ(pages, 4) << "8 rows with limit 2 must take 4 pages";
        return tags;
    };
    const auto asc = collect({{"sort", "ext.plate_serial"}, {"dir", "asc"}});
    EXPECT_EQ(asc, (std::vector<std::string>{"K4", "K5", "", "K2", "K3", "K8", "K1", "K7"}));
    const auto desc = collect({{"sort", "ext.plate_serial"}, {"dir", "desc"}});
    EXPECT_EQ(desc, (std::vector<std::string>{"K1", "K7", "K2", "K3", "K8", "K4", "K5", ""}));
}

TEST_F(TdTransfersQueryTest, CursorScopeIncludesSortAndDirection) {
    create_db();
    for (int i = 0; i < 3; ++i) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.serial_key = std::format("K{}", i + 1);
        seed.amount = 10.0 * (i + 1);
        seed.time = 32400 + i;
        insert_transfer(seed);
    }
    const auto first = run({{"sort", "amount"}, {"dir", "asc"}, {"limit", "1"}});
    ASSERT_TRUE(first.has_value());
    ASSERT_FALSE((*first)["next_cursor"].is_null());
    const auto cursor = (*first)["next_cursor"].get<std::string>();

    EXPECT_TRUE(
        run({{"sort", "amount"}, {"dir", "asc"}, {"limit", "1"}, {"cursor", cursor}}).has_value());
    EXPECT_FALSE(
        run({{"sort", "amount"}, {"dir", "desc"}, {"limit", "1"}, {"cursor", cursor}}).has_value());
    EXPECT_FALSE(
        run({{"sort", "time"}, {"dir", "asc"}, {"limit", "1"}, {"cursor", cursor}}).has_value());
    EXPECT_FALSE(
        run({{"sort", "ext.plate_serial"}, {"dir", "asc"}, {"limit", "1"}, {"cursor", cursor}})
            .has_value());
    EXPECT_FALSE(run({{"limit", "1"}, {"cursor", cursor}}).has_value());

    const auto default_first = run({{"limit", "1"}});
    ASSERT_TRUE(default_first.has_value());
    const auto default_cursor = (*default_first)["next_cursor"].get<std::string>();
    EXPECT_FALSE(
        run({{"sort", "amount"}, {"dir", "asc"}, {"limit", "1"}, {"cursor", default_cursor}})
            .has_value());

    const auto implicit_asc = run({{"sort", "amount"}, {"limit", "1"}});
    ASSERT_TRUE(implicit_asc.has_value());
    const auto implicit_cursor = (*implicit_asc)["next_cursor"].get<std::string>();
    EXPECT_TRUE(
        run({{"sort", "amount"}, {"dir", "asc"}, {"limit", "1"}, {"cursor", implicit_cursor}})
            .has_value());
    EXPECT_FALSE(
        run({{"sort", "amount"}, {"dir", "desc"}, {"limit", "1"}, {"cursor", implicit_cursor}})
            .has_value());
}

TEST_F(TdTransfersQueryTest, HistoricalModeSortScopeIncludesDateAndSort) {
    create_db();
    for (int i = 0; i < 3; ++i) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.date = "20261008";
        seed.serial_key = std::format("K{}", i + 1);
        seed.amount = 10.0 * (i + 1);
        seed.time = 32400 + i;
        insert_transfer(seed);
    }
    const auto first =
        run({{"date", "20261008"}, {"sort", "amount"}, {"dir", "asc"}, {"limit", "1"}});
    ASSERT_TRUE(first.has_value());
    const auto cursor = (*first)["next_cursor"].get<std::string>();
    EXPECT_TRUE(run({{"date", "20261008"},
                     {"sort", "amount"},
                     {"dir", "asc"},
                     {"limit", "1"},
                     {"cursor", cursor}})
                    .has_value());
    EXPECT_FALSE(run({{"date", "20261008"},
                      {"sort", "amount"},
                      {"dir", "desc"},
                      {"limit", "1"},
                      {"cursor", cursor}})
                     .has_value());
    EXPECT_FALSE(run({{"date", "20261009"},
                      {"sort", "amount"},
                      {"dir", "asc"},
                      {"limit", "1"},
                      {"cursor", cursor}})
                     .has_value());
    EXPECT_FALSE(
        run({{"sort", "amount"}, {"dir", "asc"}, {"limit", "1"}, {"cursor", cursor}}).has_value());
}

}  // namespace
}  // namespace dztrader::webui
