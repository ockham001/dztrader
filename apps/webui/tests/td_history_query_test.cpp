/**
 * @file td_history_query_test.cpp
 * @brief 历史直查辅助端点（契约 rest §2.9.16）：`GET /api/td/history/days` 与
 *        `GET /api/td/history/accounts` 的读实现。
 *
 * 断言外部可观察行为：响应形状 / 排序 / 去重 / 降级原因码，不断言 SQL 文本与私有实现。
 * 库形态用真 schema（`tdstore::ensure_trade_db`），行写入统一走共享夹具
 * （`td_order_row_writer.h` / `td_trade_row_writer.h` / `td_position_row_writer.h` /
 * `td_transfer_serial_row_writer.h`）。
 * 账户注册表用纯内存 `TdAccountRegistry`（无持久层）：`note_config_frame_received()` 置
 * 「已收到配置帧」，`reconcile_gateway()` 造条目——与 §2.9.9 的可用性判定同源。
 */

#include "td_history_query.h"

#include "td_account_registry.h"
#include "td_order_row_writer.h"
#include "td_orders_query.h"
#include "td_position_row_writer.h"
#include "td_trade_row_writer.h"
#include "td_transfer_serial_row_writer.h"
#include "test_temp_dir.h"

#include <dztrader/tdstore/schema_catalog.h>
#include <dztrader/tdstore/trade_db.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace dztrader::webui {
namespace {

// dzweb 生产链接不引入 dztdstore（只读库）：schema 版本耦合由本测试守卫（同 td_*_query_test）。
static_assert(kTdOrdersReadSchemaVersion == dztrader::tdstore::kTdSchemaVersion,
              "dzweb read schema version drifted from tdstore::kTdSchemaVersion");

class TdHistoryQueryTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::string db_path_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_td_history_query_test");
        std::filesystem::create_directories(dir_);
        db_path_ = (dir_ / "trade.db").string();
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    void create_db() { (void)dztrader::tdstore::ensure_trade_db(db_path_); }

    void exec_sql(const std::string& sql) {
        sqlite3* db = nullptr;
        ASSERT_EQ(SQLITE_OK, sqlite3_open(db_path_.c_str(), &db));
        char* err = nullptr;
        if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
            const std::string message = err != nullptr ? err : sqlite3_errmsg(db);
            sqlite3_free(err);
            sqlite3_close(db);
            ADD_FAILURE() << "sqlite3_exec failed: " << message;
            return;
        }
        sqlite3_close(db);
    }

    void insert_order(const std::string& account_id, const std::string& date) {
        dztrader::test::TdOrderRowSeed seed;
        seed.account_id = account_id;
        seed.date = date;
        seed.order_id = 1;
        const std::string error = dztrader::test::insert_td_order_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    void insert_trade(const std::string& account_id, const std::string& date) {
        dztrader::test::TdTradeRowSeed seed;
        seed.account_id = account_id;
        seed.date = date;
        seed.trade_id = "T1";
        const std::string error = dztrader::test::insert_td_trade_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    void insert_position(const std::string& account_id, const std::string& date) {
        dztrader::test::TdPositionRowSeed seed;
        seed.account_id = account_id;
        seed.date = date;
        const std::string error = dztrader::test::insert_td_position_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    void insert_account(const std::string& account_id, const std::string& date) {
        dztrader::test::TdTradingAccountRowSeed seed;
        seed.account_id = account_id;
        seed.date = date;
        const std::string error = dztrader::test::insert_td_trading_account_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    void insert_transfer(const std::string& account_id, const std::string& date) {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.account_id = account_id;
        seed.date = date;
        const std::string error = dztrader::test::insert_td_transfer_serial_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    std::function<std::string()> db_path() {
        return [this]() { return db_path_; };
    }

    nlohmann::json days(const std::optional<std::string>& trading_day = std::string("20261009")) {
        return td_history_days_body(db_path(), trading_day, 200);
    }

    nlohmann::json accounts(const TdAccountRegistry* registry) {
        return td_history_accounts_body(db_path(), registry, 200);
    }

    static std::vector<std::string> strings_of(const nlohmann::json& array) {
        std::vector<std::string> out;
        for (const auto& value : array) {
            out.push_back(value.get<std::string>());
        }
        return out;
    }
};

// ===== GET /api/td/history/days =====

TEST_F(TdHistoryQueryTest, DaysAreUnionOfFiveTablesDistinctAndDescending) {
    create_db();
    // 五表各放不同日期 + 一笔重复（orders 与 trading_accounts 都有 20261009）。
    insert_order("ACC1", "20261009");
    insert_trade("ACC1", "20261008");
    insert_position("ACC1", "20261007");
    insert_account("ACC1", "20261009");
    insert_transfer("ACC1", "20261006");

    const auto body = days();
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_EQ(body["trading_day"].get<std::string>(), "20261009");
    EXPECT_EQ(strings_of(body["days"]),
              (std::vector<std::string>{"20261009", "20261008", "20261007", "20261006"}));
}

TEST_F(TdHistoryQueryTest, DaysIncludeTradingDayWithOnlyTransferRows) {
    create_db();
    // 该交易日只有转账流水（orders / trades / positions / trading_accounts 均无该日）。
    insert_order("ACC1", "20261009");
    insert_transfer("ACC1", "20261005");

    const auto body = days();
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_EQ(strings_of(body["days"]), (std::vector<std::string>{"20261009", "20261005"}));
}

TEST_F(TdHistoryQueryTest, DaysOfEmptyDatabaseAreAvailableAndEmpty) {
    create_db();
    const auto body = days(/*trading_day=*/std::nullopt);
    EXPECT_TRUE(body["available"].get<bool>());  // 库可读 = 不是降级
    EXPECT_TRUE(body["trading_day"].is_null());
    EXPECT_TRUE(body["days"].is_array());
    EXPECT_TRUE(body["days"].empty());
}

TEST_F(TdHistoryQueryTest, DaysDegradeWhenDatabaseMissing) {
    // 未建库：200 + available:false + not_found（只有两键，无 days）。
    const auto body = days();
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "not_found");
    EXPECT_FALSE(body.contains("days"));
    EXPECT_FALSE(body.contains("trading_day"));
}

TEST_F(TdHistoryQueryTest, DaysDegradeOnSchemaVersionMismatch) {
    create_db();
    exec_sql("PRAGMA user_version = 99");
    const auto body = days();
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "schema_mismatch");
}

// ===== GET /api/td/history/accounts =====

TEST_F(TdHistoryQueryTest, AccountsAreUnionOfFiveTablesDistinctAndAscending) {
    create_db();
    insert_order("ACC2", "20261009");
    insert_trade("ACC1", "20261008");
    insert_position("ACC3", "20261007");
    insert_account("ACC1", "20261009");
    insert_transfer("ACC4", "20261006");

    // registry 已就绪但为空：全部账户都算「不在注册表」→ deleted:true（可用性判定见下）。
    TdAccountRegistry registry;
    registry.note_config_frame_received();
    const auto body = accounts(&registry);
    EXPECT_TRUE(body["available"].get<bool>());
    const auto ids = std::invoke([&body] {
        std::vector<std::string> out;
        for (const auto& entry : body["accounts"]) {
            out.push_back(entry["account_id"].get<std::string>());
        }
        return out;
    });
    EXPECT_EQ(ids, (std::vector<std::string>{"ACC1", "ACC2", "ACC3", "ACC4"}));
}

TEST_F(TdHistoryQueryTest, AccountsIncludeDeletedAccountSeenOnlyInTransfers) {
    create_db();
    insert_order("ACC1", "20261009");
    // 只在转账流水表出现的已删除账户（注册表已就绪但无该条目）→ 仍须被列出且 deleted:true。
    insert_transfer("ACC_GONE", "20261005");

    TdAccountRegistry registry;
    registry.note_config_frame_received();
    ASSERT_TRUE(registry.reconcile_gateway("dztd_ctp", {{.account_id = "ACC1",
                                                         .gateway = "dztd_ctp",
                                                         .account_name = "主账户",
                                                         .enabled = true}}));

    const auto body = accounts(&registry);
    EXPECT_TRUE(body["available"].get<bool>());
    ASSERT_EQ(body["accounts"].size(), 2U);
    EXPECT_EQ(body["accounts"][0]["account_id"].get<std::string>(), "ACC1");
    EXPECT_FALSE(body["accounts"][0]["deleted"].get<bool>());
    EXPECT_EQ(body["accounts"][1]["account_id"].get<std::string>(), "ACC_GONE");
    EXPECT_EQ(body["accounts"][1]["account_name"].get<std::string>(), "");
    EXPECT_TRUE(body["accounts"][1]["deleted"].get<bool>());
}

TEST_F(TdHistoryQueryTest, AccountsWithOnlyTransferRowsStillDegradeWithoutRegistry) {
    create_db();
    insert_transfer("ACC_GONE", "20261005");
    // 注册表未装配：不得把只有转账流水的账户伪造为 deleted:false，整体降级。
    const auto body = accounts(/*registry=*/nullptr);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "no_gateway_snapshot");
    EXPECT_FALSE(body.contains("accounts"));
}

TEST_F(TdHistoryQueryTest, AccountsCarryRegistryNameAndDeletedFlag) {
    create_db();
    insert_order("ACC1", "20261009");
    insert_trade("ACC_GONE", "20261008");

    TdAccountRegistry registry;
    registry.note_config_frame_received();
    ASSERT_TRUE(registry.reconcile_gateway("dztd_ctp", {{.account_id = "ACC1",
                                                         .gateway = "dztd_ctp",
                                                         .account_name = "主账户",
                                                         .enabled = true}}));

    const auto body = accounts(&registry);
    EXPECT_TRUE(body["available"].get<bool>());
    ASSERT_EQ(body["accounts"].size(), 2U);
    // 升序：ACC1 < ACC_GONE。
    EXPECT_EQ(body["accounts"][0]["account_id"].get<std::string>(), "ACC1");
    EXPECT_EQ(body["accounts"][0]["account_name"].get<std::string>(), "主账户");
    EXPECT_FALSE(body["accounts"][0]["deleted"].get<bool>());
    // 已删除账户：不在注册表 → deleted:true；展示名空串由前端回落 account_id（§2.9.9）。
    EXPECT_EQ(body["accounts"][1]["account_id"].get<std::string>(), "ACC_GONE");
    EXPECT_EQ(body["accounts"][1]["account_name"].get<std::string>(), "");
    EXPECT_TRUE(body["accounts"][1]["deleted"].get<bool>());
}

TEST_F(TdHistoryQueryTest, AccountsDegradeWhenRegistryIsNotWired) {
    create_db();
    insert_order("ACC1", "20261009");
    // registry == nullptr：`deleted` 不可信 → 降级，不伪造 deleted:false。
    const auto body = accounts(/*registry=*/nullptr);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "no_gateway_snapshot");
    EXPECT_FALSE(body.contains("accounts"));
}

TEST_F(TdHistoryQueryTest, AccountsDegradeWhenRegistryIsNotReady) {
    create_db();
    insert_order("ACC1", "20261009");
    // 已装配但未收到配置帧 / 未恢复条目：available()==false → 同一原因码。
    TdAccountRegistry registry;
    const auto body = accounts(&registry);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "no_gateway_snapshot");
}

TEST_F(TdHistoryQueryTest, AccountsOfEmptyDatabaseAreAvailableAndEmpty) {
    create_db();
    TdAccountRegistry registry;
    registry.note_config_frame_received();
    const auto body = accounts(&registry);
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_TRUE(body["accounts"].is_array());
    EXPECT_TRUE(body["accounts"].empty());
}

TEST_F(TdHistoryQueryTest, AccountsDegradeWhenDatabaseMissing) {
    TdAccountRegistry registry;
    registry.note_config_frame_received();
    // 交易库不可读优先于注册表语义 → §2.9.8 五码。
    const auto body = accounts(&registry);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "not_found");
}

}  // namespace
}  // namespace dztrader::webui
