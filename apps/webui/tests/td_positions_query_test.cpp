/**
 * @file td_positions_query_test.cpp
 * @brief `GET /api/td/positions` 直查实现（契约 rest §2.9.1/§2.9.2/§2.9.4/§2.9.6/§2.9.8，
 *        ADR 0045/0046）。
 *
 * 测试准则（docs/unit-test-standard.md）：断言外部可观察行为——响应信封、行 JSON、
 * 账户范围、锚点日、游标分页稳定性、降级 reason 码。不断言 SQL 文本与私有成员。
 *
 * 库形态用**真 schema**（交易库 `tdstore::ensure_trade_db` / 行情库
 * `marketstore::ensure_market_db`（四张表含合约字典），见 `td_market_db_fixture.h`）：测试若与
 * schema 漂移（列名/列序变化）必须变红，而不是靠手抄 DDL 掩盖。持仓/资金行写入统一走共享
 * 夹具 `td_position_row_writer.h`（列清单的唯一实现）。
 *
 * #644 起是**双库读**：分页走交易库、`price_tick` 走行情库（两个独立只读连接，不用
 * ATTACH）。断言仍是响应体——精度字段、`market_reason`、可用性。
 */

#include "td_orders_query.h"  // kTdOrdersReadSchemaVersion（schema 版本单源守卫）
#include "td_positions_query.h"
#include "td_order_row_writer.h"
#include "td_market_db_fixture.h"
#include "td_position_row_writer.h"
#include "test_temp_dir.h"

#include <dztrader/tdstore/schema_catalog.h>
#include <dztrader/tdstore/trade_db.h>
#include <gtest/gtest.h>
#include <sqlite3.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <set>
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

class TdPositionsQueryTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::string db_path_;
    std::string market_db_path_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_td_positions_query_test");
        std::filesystem::create_directories(dir_);
        db_path_ = (dir_ / "trade.db").string();
        market_db_path_ = (dir_ / "market.db").string();
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    /// 真 schema 建两库（#644 双库读）：交易库 = tdstore 建库门面；行情库 = marketstore
    /// 建库门面（四张表含合约字典，见 `td_market_db_fixture.h`）。
    void create_db() {
        (void)dztrader::tdstore::ensure_trade_db(db_path_);
        const std::string error = dztrader::test::create_market_db(market_db_path_);
        ASSERT_TRUE(error.empty()) << error;
    }

    sqlite3* open() {
        sqlite3* db = nullptr;
        EXPECT_EQ(SQLITE_OK, sqlite3_open(db_path_.c_str(), &db));
        return db;
    }

    void insert_position(dztrader::test::TdPositionRowSeed seed) {
        const std::string error = dztrader::test::insert_td_position_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    void insert_account(dztrader::test::TdTradingAccountRowSeed seed) {
        const std::string error = dztrader::test::insert_td_trading_account_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    /// 委托（追加流表）的一行，只为证明它**不参与**锚点日。
    /// 列清单走共享夹具（`td_order_row_writer.h`）：orders 有 18 列，手抄一份会让
    /// schema 加列时这里静默写旧形状（unit-test-standard §5.4）。
    void insert_raw_order(const std::string& account_id, const std::string& date) {
        dztrader::test::TdOrderRowSeed seed;
        seed.account_id = account_id;
        seed.date = date;
        seed.order_id = 1000;
        seed.instrument_id = "rb2601";
        seed.exchange_id = "SHFE";
        seed.seq = 1;
        const std::string error = dztrader::test::insert_td_order_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    /// 合约元数据写**行情库**（#644 起合约表不再在交易库读路径上）。
    void insert_instrument(const std::string& instrument_id, double price_tick) {
        const std::string error = dztrader::test::insert_market_instrument(
            market_db_path_, {.instrument_id = instrument_id, .price_tick = price_tick});
        ASSERT_TRUE(error.empty()) << error;
    }

    TdPositionsQuery query() {
        return TdPositionsQuery({.trade = [this]() { return db_path_; },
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

    /// 以默认**仪表盘账户范围**（ACC1）与当前交易日执行查询；非法游标/参数时返回 nullopt。
    ///
    /// #792：实时路径的「账户范围」（scope）与信封 `online_accounts` 是两个独立集合，
    /// 缺省把两者设为同一集合（范围 = 在线）只覆盖「范围 ⊆ 在线」的子集；范围更宽或含离线
    /// 账户的用例用 {@link run_with_online} 显式区分两个集合。
    std::optional<nlohmann::json> run(const std::map<std::string, std::string>& raw,
                                      std::vector<std::string> scope = {"ACC1"},
                                      std::optional<std::string> day = std::string("20261009")) {
        return run_with_online(raw, scope, /*online=*/scope, day);
    }

    /// 同时指定账户范围与信封在线集合（二者不同：#792 起范围可以比在线集合宽）。
    std::optional<nlohmann::json> run_with_online(
        const std::map<std::string, std::string>& raw,
        std::vector<std::string> scope,
        std::vector<std::string> online,
        std::optional<std::string> day = std::string("20261009")) {
        const auto parsed = TdPositionsQuery::parse(params(raw));
        if (!parsed.has_value()) {
            return std::nullopt;
        }
        return query().execute(*parsed, scope, online, day);
    }

    /// 行里的 instrument 集合（顺序无关断言用）。
    static std::vector<std::string> instruments(const nlohmann::json& body) {
        std::vector<std::string> out;
        for (const auto& item : body.at("items")) {
            out.push_back(item.at("instrument_id").get<std::string>());
        }
        return out;
    }
};

// ============================================================================
// 账户范围（#792 / ADR 0079 Amend：实时 = 仪表盘账户范围——注册表 ∪ 配置镜像 ∩ 存活网关
// 进程，含未登录 / 网关未运行的账户；委托/成交/统计仍为在线（Ready）口径）
// ============================================================================

TEST_F(TdPositionsQueryTest, DashboardScopeRowsAreReturnedEvenWhenAccountIsNotOnline) {
    create_db();
    // ACC2 不在线（已登出 / 网关进程未运行），但仍在仪表盘账户范围里：库里的持仓行必须
    // 返回（#792——登出不再清行，只有删除账户才移除）。
    insert_position({.account_id = "ACC1", .instrument_id = "rb2601"});
    insert_position({.account_id = "ACC2", .instrument_id = "rb2610", .seq = 2});

    // 信封 online_accounts 仍只含真实在线账户：范围更宽不改变信封事实。
    const auto body = run_with_online({}, /*scope=*/{"ACC1", "ACC2"}, /*online=*/{"ACC1"});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE(body->at("available").get<bool>());
    std::set<std::string> accounts;
    for (const auto& item : body->at("items")) {
        accounts.insert(item.at("account_id").get<std::string>());
    }
    EXPECT_EQ(accounts, (std::set<std::string>{"ACC1", "ACC2"}))
        << "a dashboard-scope account keeps its rows even when not logged in";
    ASSERT_EQ(body->at("online_accounts").size(), 1U);
    EXPECT_EQ(body->at("online_accounts")[0].get<std::string>(), "ACC1")
        << "online_accounts must stay the Ready set, not the query scope";
}

TEST_F(TdPositionsQueryTest, DashboardScopeRowsAreListedEvenWhenNoOnlineAccounts) {
    create_db();
    // 库里只有离线账户（会话已登出）的快照行；范围由调用方给出（注册表 / 配置镜像）→
    // 行必须返回，而信封 online_accounts 为空：范围不冒充在线事实，也不从库里反推。
    insert_position({.account_id = "ACC2", .instrument_id = "rb2601"});
    insert_account({.account_id = "ACC2", .date = "20261009", .seq = 2});

    const auto body = run_with_online({}, /*scope=*/{"ACC2"}, /*online=*/{});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE(body->at("available").get<bool>());
    ASSERT_EQ(body->at("items").size(), 1U);
    EXPECT_EQ(body->at("items")[0].at("account_id").get<std::string>(), "ACC2");
    EXPECT_TRUE(body->at("online_accounts").empty());
}

TEST_F(TdPositionsQueryTest, OnlineAccountWithoutRowsStaysInEnvelopeButNotInItems) {
    create_db();
    insert_position({.account_id = "ACC1", .instrument_id = "rb2601"});
    // ACC9 刚登录、库里还没有任何行：仍在信封 online_accounts 里，但不产生持仓行。
    const auto body = run({}, /*scope=*/{"ACC1", "ACC9"});
    ASSERT_TRUE(body.has_value());
    EXPECT_EQ(body->at("online_accounts").size(), 2U);
    EXPECT_EQ(instruments(*body), std::vector<std::string>{"rb2601"});
}

TEST_F(TdPositionsQueryTest, AccountsFilterIntersectsDashboardScope) {
    create_db();
    insert_position({.account_id = "ACC1", .instrument_id = "rb2601"});
    insert_position({.account_id = "ACC2", .instrument_id = "rb2610", .seq = 2});

    // accounts 过滤与**范围**求交（契约 rest §2.9.2）：ACC2 在范围内（哪怕不在线）→ 选得
    // 出来；这正是 #792 与旧口径的分歧点（旧口径与在线集合求交 → 空列表）。
    const auto body = run({{"accounts", "ACC2"}}, /*scope=*/{"ACC1", "ACC2"});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE(body->at("available").get<bool>());
    ASSERT_EQ(body->at("items").size(), 1U);
    EXPECT_EQ(body->at("items")[0].at("account_id").get<std::string>(), "ACC2");
}

TEST_F(TdPositionsQueryTest, EnvelopeOnlineAccountsStaysReadyOnlyWhenScopeIsWider) {
    create_db();
    insert_position({.account_id = "ACC1", .instrument_id = "rb2601"});
    insert_position({.account_id = "ACC2", .instrument_id = "rb2610", .seq = 2});

    // #792 契约 §2.9.2：信封 online_accounts = 实时在线（Ready）集合，字段语义不变；
    // 范围（scope）可以更宽（ACC2 未登录）。两个集合必须分开生效。
    const auto body = run_with_online({}, /*scope=*/{"ACC1", "ACC2"}, /*online=*/{"ACC1"});
    ASSERT_TRUE(body.has_value());
    EXPECT_EQ(body->at("items").size(), 2U) << "both accounts are inside the dashboard scope";
    EXPECT_EQ(body->at("online_accounts"), nlohmann::json::array({"ACC1"}))
        << "the envelope keeps reporting Ready accounts only";
}

TEST_F(TdPositionsQueryTest, AccountsFilterCannotSelectAccountOutsideScope) {
    create_db();
    insert_position({.account_id = "ACC1", .instrument_id = "rb2601"});
    insert_position({.account_id = "ACC2", .instrument_id = "rb2610", .seq = 2});

    // accounts 过滤与范围求交：**范围外**账户即使库里有行也选不出来（#792 后范围不再
    // 等于在线集合，但「过滤不能越出范围」这一条不变）。
    const auto body = run({{"accounts", "ACC2"}}, /*scope=*/{"ACC1"});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE(body->at("available").get<bool>());
    EXPECT_TRUE(body->at("items").empty());
}

TEST_F(TdPositionsQueryTest, NoAccountsAtAllIsEmptyListNotDegraded) {
    create_db();
    const auto body = run({}, /*scope=*/{});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE(body->at("available").get<bool>());
    EXPECT_TRUE(body->at("items").empty());
    EXPECT_TRUE(body->at("next_cursor").is_null());
}

TEST_F(TdPositionsQueryTest, EmptyOnlineSetWithMalformedCursorIsRejected) {
    create_db();
    // 无在线账户 ≠ 跳过参数校验：非法 / 作用域不符的游标仍必须 400（契约 rest §2.9.2），
    // 不得静默返回空页。
    EXPECT_FALSE(run({{"cursor", "not-a-valid-cursor"}}, /*scope=*/{}).has_value());
}

TEST_F(TdPositionsQueryTest, EmptyOnlineSetStillDegradesWhenDatabaseMissing) {
    // 不建库，且无在线账户：仍要探测交易库可用性——「库不可读」不能冒充「没有数据」
    // （契约 rest §2.9.8）。
    const auto body = run({}, /*scope=*/{});
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE(body->at("available").get<bool>());
    EXPECT_EQ(body->at("reason").get<std::string>(), "not_found");
}

TEST_F(TdPositionsQueryTest, AccountsFilterNarrowsOnlineSet) {
    create_db();
    insert_position({.account_id = "ACC1", .instrument_id = "rb2601"});
    insert_position({.account_id = "ACC2", .instrument_id = "rb2601"});

    const auto body = run({{"accounts", "ACC2"}}, /*scope=*/{"ACC1", "ACC2"});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ(body->at("items").size(), 1U);
    EXPECT_EQ(body->at("items")[0].at("account_id").get<std::string>(), "ACC2");
}

TEST_F(TdPositionsQueryTest, UnknownAccountInFilterIsIgnored) {
    create_db();
    insert_position({.account_id = "ACC1", .instrument_id = "rb2601"});

    // 未知账户忽略、不报错（契约 rest §2.9.2）。
    const auto body = run({{"accounts", "ACC1,NOPE"}}, /*scope=*/{"ACC1"});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ(body->at("items").size(), 1U);
}

// ============================================================================
// 锚点日（ADR 0046：positions / trading_accounts 两张快照表的 MAX(date)）
// ============================================================================

TEST_F(TdPositionsQueryTest, AnchorDayTakesLatestSnapshotDate) {
    create_db();
    insert_position({.date = "20261008", .instrument_id = "rb2601", .seq = 1});
    insert_position({.date = "20261009", .instrument_id = "rb2601", .seq = 2});

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ(body->at("items").size(), 1U) << "anchor day must select only the latest snapshot";
    EXPECT_EQ(body->at("items")[0].at("date").get<std::string>(), "20261009");
    EXPECT_EQ(body->at("items")[0].at("seq").get<uint64_t>(), 2U);
}

TEST_F(TdPositionsQueryTest, AnchorDayIgnoresAppendOnlyTables) {
    create_db();
    // 只有 10-08 的持仓快照；但 10-09 的委托已落库（追加流先于快照查询落库的现实时序）。
    insert_position({.date = "20261008", .instrument_id = "rb2601"});
    insert_raw_order("ACC1", "20261009");

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    // 锚点日必须是 10-08（快照表），不是 10-09（追加流）——否则查询失败期会显示成空仓。
    ASSERT_EQ(body->at("items").size(), 1U);
    EXPECT_EQ(body->at("items")[0].at("date").get<std::string>(), "20261008");
}

TEST_F(TdPositionsQueryTest, FundRowAloneAdvancesAnchorDay) {
    create_db();
    insert_position({.date = "20261008", .instrument_id = "rb2601"});
    // **本用例只锁定查询层的纯口径**（锚点取两张快照表的最大值），不描述生产时序：
    // td 侧由 `on_rsp_qry_trading_account` 的 `position_query_ok_` 守卫保证资金行只在
    // 持仓查询成功后写入（ADR 0045 决策 4），所以「只有资金行推进锚点」在正常运行中
    // 不会出现——它是库被外部改写/历史遗留时的确定性行为，必须可预测而不是随机。
    insert_account({.date = "20261009"});

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    // 锚点推进到 10-09 → 10-08 的持仓行不属于锚点日 → 列表为空。
    EXPECT_TRUE(body->at("items").empty());
}

TEST_F(TdPositionsQueryTest, AccountWithNoSnapshotRowsIsOmitted) {
    create_db();
    insert_position({.account_id = "ACC1", .instrument_id = "rb2601"});
    insert_raw_order("ACC2", "20261009");  // 只有委托，无任何快照行

    const auto body = run({}, /*scope=*/{"ACC1", "ACC2"});
    ASSERT_TRUE(body.has_value());
    // ACC2 无锚点日 → 不产生行（也不会因为「无行」被误算成空仓行）。
    ASSERT_EQ(body->at("items").size(), 1U);
    EXPECT_EQ(body->at("items")[0].at("account_id").get<std::string>(), "ACC1");
}

// ============================================================================
// volume = 0 过滤（契约 rest §2.9.1 空语义）
// ============================================================================

TEST_F(TdPositionsQueryTest, ZeroVolumeRowsAreNotReturned) {
    create_db();
    insert_position(
        {.instrument_id = "rb2601", .volume = 0, .today_volume = 0, .yd_volume = 0, .seq = 5});
    insert_position({.instrument_id = "rb2610", .volume = 3, .seq = 6});

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_EQ(instruments(*body), std::vector<std::string>{"rb2610"})
        << "volume=0 is a cleared absolute state, not a position fact";
}

TEST_F(TdPositionsQueryTest, ZeroVolumeRowsDoNotConsumePageSlots) {
    create_db();
    // limit=1 + 1 行 volume=0 排在前面：过滤必须在 SQL 层，否则首页会被清零行占满。
    insert_position({.instrument_id = "rb2601", .volume = 0, .seq = 1});
    insert_position({.instrument_id = "rb2610", .volume = 3, .seq = 2});

    const auto body = run({{"limit", "1"}});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ(body->at("items").size(), 1U);
    EXPECT_EQ(body->at("items")[0].at("instrument_id").get<std::string>(), "rb2610");
    EXPECT_TRUE(body->at("next_cursor").is_null())
        << "zero-volume row must not create a second page";
}

// ============================================================================
// 行形状与派生字段（契约 rest §2.9.4 / §2.9.6）
// ============================================================================

TEST_F(TdPositionsQueryTest, RowShapeExact) {
    create_db();
    insert_instrument("rb2601", 0.5);
    insert_position({.account_id = "ACC1",
                     .date = "20261009",
                     .instrument_id = "rb2601",
                     .exchange_id = "SHFE",
                     .direction = 1,
                     .volume = 2,
                     .frozen_volume = 1,
                     .today_volume = 1,
                     .yd_volume = 1,
                     .price = 3512.35,
                     .open_price = 3510.25,
                     .seq = 1844});

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ(body->at("items").size(), 1U);
    const auto& row = body->at("items")[0];

    EXPECT_EQ(row.at("account_id").get<std::string>(), "ACC1");
    EXPECT_EQ(row.at("date").get<std::string>(), "20261009");
    EXPECT_EQ(row.at("instrument_id").get<std::string>(), "rb2601");
    EXPECT_EQ(row.at("exchange_id").get<std::string>(), "SHFE");
    EXPECT_EQ(row.at("direction").get<std::string>(), "Long");
    EXPECT_EQ(row.at("volume").get<int>(), 2);
    EXPECT_EQ(row.at("frozen_volume").get<int>(), 1);
    EXPECT_EQ(row.at("today_volume").get<int>(), 1);
    EXPECT_EQ(row.at("yd_volume").get<int>(), 1);
    EXPECT_DOUBLE_EQ(row.at("price").get<double>(), 3512.35);
    EXPECT_DOUBLE_EQ(row.at("open_price").get<double>(), 3510.25);
    EXPECT_EQ(row.at("price_decimals").get<int>(), 1) << "price_tick=0.5 → 1";
    EXPECT_EQ(row.at("seq").get<uint64_t>(), 1844U);

    // 持仓行没有 sort_key（契约 rest §2.9.4 字段表）；也绝不返回平台内部列。
    EXPECT_FALSE(row.contains("sort_key"));
    EXPECT_FALSE(row.contains("gateway"));
    EXPECT_FALSE(row.contains("ext"));
}

TEST_F(TdPositionsQueryTest, ShortAndNetDirectionsSerializedAsPascalCase) {
    create_db();
    insert_position({.instrument_id = "rb2601", .direction = -1, .seq = 1});
    insert_position({.instrument_id = "rb2610", .direction = 0, .seq = 2});

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ(body->at("items").size(), 2U);
    EXPECT_EQ(body->at("items")[0].at("direction").get<std::string>(), "Short");
    EXPECT_EQ(body->at("items")[1].at("direction").get<std::string>(), "Net");
}

TEST_F(TdPositionsQueryTest, PriceDecimalsFallBackToPriceWhenNoInstrument) {
    create_db();
    insert_position({.instrument_id = "unknown_inst", .price = 3512.35});

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ(body->at("items").size(), 1U);
    // 查不到合约 → 用价格最简十进制表示的小数位兜底（契约 rest §2.9.6）。
    EXPECT_EQ(body->at("items")[0].at("price_decimals").get<int>(), 2);
}

TEST_F(TdPositionsQueryTest, PriceDecimalsFallBackToOpenPriceWhenPositionPriceIsZero) {
    create_db();
    insert_position({.instrument_id = "unknown_inst", .price = 0.0, .open_price = 3512.35});

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ(body->at("items").size(), 1U);
    EXPECT_EQ(body->at("items")[0].at("price_decimals").get<int>(), 2);
}

// ============================================================================
// 排序与游标分页（契约 rest §2.9.2：坐标 = (account_id, instrument_id, direction) 升序）
// ============================================================================

TEST_F(TdPositionsQueryTest, OrderIsAccountThenInstrumentThenDirectionAscending) {
    create_db();
    insert_position({.account_id = "ACC2", .instrument_id = "rb2601", .direction = 1, .seq = 1});
    insert_position({.account_id = "ACC1", .instrument_id = "rb2610", .direction = 1, .seq = 2});
    insert_position({.account_id = "ACC1", .instrument_id = "rb2601", .direction = 1, .seq = 3});
    insert_position({.account_id = "ACC1", .instrument_id = "rb2601", .direction = -1, .seq = 4});

    // 两个账户都在仪表盘范围内：行序是跨账户的 (account_id, instrument_id, direction) 升序。
    const auto body = run({}, /*scope=*/{"ACC1", "ACC2"});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ(body->at("items").size(), 4U);
    // (ACC1, rb2601, -1) < (ACC1, rb2601, 1) < (ACC1, rb2610, 1) < (ACC2, rb2601, 1)
    EXPECT_EQ(body->at("items")[0].at("direction").get<std::string>(), "Short");
    EXPECT_EQ(body->at("items")[1].at("direction").get<std::string>(), "Long");
    EXPECT_EQ(body->at("items")[2].at("instrument_id").get<std::string>(), "rb2610");
    EXPECT_EQ(body->at("items")[3].at("account_id").get<std::string>(), "ACC2");
}

TEST_F(TdPositionsQueryTest, DirectionOrderFollowsStorageTextNotEnumNumericOrder) {
    // positions.direction 是 TEXT 列（schema_catalog），所以 `ORDER BY direction ASC` 走
    // 文本序：'-1' < '-128' < '0' < '1' = Short < Unknown < Net < Long。契约 rest §2.9.2
    // 已按**实际行为**写明这一点；本用例把它钉住，防止后人「按枚举数值序」改契约或改 SQL。
    create_db();
    insert_position({.instrument_id = "rb2601", .direction = 1, .seq = 1});     // Long
    insert_position({.instrument_id = "rb2601", .direction = 0, .seq = 2});     // Net
    insert_position({.instrument_id = "rb2601", .direction = -1, .seq = 3});    // Short
    insert_position({.instrument_id = "rb2601", .direction = -128, .seq = 4});  // Unknown

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    std::vector<std::string> order;
    for (const auto& item : body->at("items")) {
        order.push_back(item.at("direction").get<std::string>());
    }
    EXPECT_EQ(order, (std::vector<std::string>{"Short", "Unknown", "Net", "Long"}))
        << "text-affinity column sorts '-128' after '-1'; the contract says so explicitly";
}

TEST_F(TdPositionsQueryTest, CursorPaginatesAcrossTextVsNumericOrderDivergence) {
    // 游标分页 × 文本序的交叉面（issue #367 增量复核 minor）：默认用例只用了 direction=1，
    // 文本序与枚举数值序在这一列上恰好同序，测不出分歧。真正的分歧点是
    // Unknown("-128") 与 Short("-1")：数值序 Unknown < Short，文本序 Short < Unknown
    // （`"-1"` 是 `"-128"` 的前缀，"较短的相等前缀" 排前）。若有人把游标比较改成
    // `CAST(direction AS INTEGER)` 或按整数绑定，游标与 ORDER BY 分家 → 这两行翻页时
    // 重复或遗漏，而单页排序用例仍然全绿。
    //
    // 布局：同一 (account, instrument) 下 4 个方向，每页 1 行 → 每一对相邻行都过一次游标。
    create_db();
    insert_position({.instrument_id = "rb2601", .direction = 1, .seq = 1});     // Long
    insert_position({.instrument_id = "rb2601", .direction = 0, .seq = 2});     // Net
    insert_position({.instrument_id = "rb2601", .direction = -1, .seq = 3});    // Short
    insert_position({.instrument_id = "rb2601", .direction = -128, .seq = 4});  // Unknown

    std::vector<std::string> seen;
    std::optional<std::string> cursor;
    for (int page = 0; page < 10; ++page) {
        std::map<std::string, std::string> raw{{"limit", "1"}};
        if (cursor.has_value()) {
            raw["cursor"] = *cursor;
        }
        const auto body = run(raw);
        ASSERT_TRUE(body.has_value());
        for (const auto& item : body->at("items")) {
            seen.push_back(item.at("direction").get<std::string>());
        }
        if (body->at("next_cursor").is_null()) {
            break;
        }
        cursor = body->at("next_cursor").get<std::string>();
    }
    // 完整序列（含每页边界）：Short → Unknown 这一跳正是文本序与数值序分歧点。
    EXPECT_EQ(seen, (std::vector<std::string>{"Short", "Unknown", "Net", "Long"}))
        << "cursor comparison must use the same order as ORDER BY (text affinity), so the "
           "'-1' -> '-128' boundary must not repeat or skip a row";
}

TEST_F(TdPositionsQueryTest, CursorPaginatesWithoutGapsOrDuplicates) {
    create_db();
    for (int i = 0; i < 5; ++i) {
        insert_position(
            {.instrument_id = std::format("rb260{}", i), .seq = static_cast<uint64_t>(i + 1)});
    }

    std::vector<std::string> seen;
    std::optional<std::string> cursor;
    for (int page = 0; page < 10; ++page) {
        std::map<std::string, std::string> raw{{"limit", "2"}};
        if (cursor.has_value()) {
            raw["cursor"] = *cursor;
        }
        const auto body = run(raw);
        ASSERT_TRUE(body.has_value());
        for (const auto& item : body->at("items")) {
            seen.push_back(item.at("instrument_id").get<std::string>());
        }
        if (body->at("next_cursor").is_null()) {
            break;
        }
        cursor = body->at("next_cursor").get<std::string>();
    }
    // **精确断言完整序列**，不是「大小 == 5 且有序」——后者对「一页重复一条、另一页漏一条」
    // 仍然为真（总数对、仍有序），无法守住标题宣称的「无重复、无遗漏」。
    const std::vector<std::string> expected{"rb2600", "rb2601", "rb2602", "rb2603", "rb2604"};
    EXPECT_EQ(seen, expected) << "paging must return every row exactly once, in ascending order";
}

TEST_F(TdPositionsQueryTest, CursorFromOtherEndpointIsRejected) {
    create_db();
    insert_position({});

    // 委托端点的游标拿到持仓端点 → 作用域不符 → 400（nullopt）。
    const auto body = run({{"cursor", "31007c3063366137"}});
    EXPECT_FALSE(body.has_value());
}

TEST_F(TdPositionsQueryTest, MalformedCursorIsRejected) {
    create_db();
    insert_position({});
    const auto body = run({{"cursor", "not-a-valid-cursor"}});
    EXPECT_FALSE(body.has_value());
}

TEST_F(TdPositionsQueryTest, CursorScopeChangesWhenAnchorDayAdvances) {
    create_db();
    for (int i = 0; i < 3; ++i) {
        insert_position(
            {.instrument_id = std::format("rb260{}", i), .seq = static_cast<uint64_t>(i + 1)});
    }
    const auto first = run({{"limit", "1"}});
    ASSERT_TRUE(first.has_value());
    ASSERT_FALSE(first->at("next_cursor").is_null());
    const std::string cursor = first->at("next_cursor").get<std::string>();

    // 锚点日推进（新的完整成功查询写入次日快照）→ 作用域变化 → 旧游标必须被拒。
    sqlite3* db = open();
    ASSERT_EQ(SQLITE_OK, exec_sql(db, "UPDATE positions SET date='20261010'"));
    sqlite3_close(db);

    const auto stale = run({{"limit", "1"}, {"cursor", cursor}});
    EXPECT_FALSE(stale.has_value()) << "cursor is bound to the anchor-day scope";
}

// ============================================================================
// 降级（契约 rest §2.9.8）
// ============================================================================

// ===== 双库读（#644 / ADR 0073 决策 3/5/7）=====

TEST_F(TdPositionsQueryTest, MarketDbMissingKeepsListAvailableWithFallbackDecimals) {
    create_db();
    insert_position({.instrument_id = "rb2601", .price = 3512.35});
    std::error_code ec;
    std::filesystem::remove(market_db_path_, ec);
    ASSERT_FALSE(ec) << ec.message();

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    // 行情库不可用是精度降级、不是功能降级（ADR 0073 决策 7）
    EXPECT_TRUE(body->at("available").get<bool>());
    EXPECT_EQ(body->at("market_reason").get<std::string>(), "not_found");
    ASSERT_EQ(body->at("items").size(), 1U);
    EXPECT_EQ(body->at("items")[0].at("price_decimals").get<int>(), 2);
}

TEST_F(TdPositionsQueryTest, MissingDbDegradesToNotFound) {
    // 不建库。
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE(body->at("available").get<bool>());
    EXPECT_EQ(body->at("reason").get<std::string>(), "not_found");
    EXPECT_EQ(body->size(), 2U) << "degraded body has only available + reason";
}

TEST_F(TdPositionsQueryTest, SchemaMismatchDegradesToSchemaMismatch) {
    create_db();
    sqlite3* db = open();
    ASSERT_EQ(SQLITE_OK, exec_sql(db, "PRAGMA user_version = 999"));
    sqlite3_close(db);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE(body->at("available").get<bool>());
    EXPECT_EQ(body->at("reason").get<std::string>(), "schema_mismatch");
}

TEST_F(TdPositionsQueryTest, InvalidLimitIsRequestError) {
    create_db();
    insert_position({});
    EXPECT_FALSE(run({{"limit", "0"}}).has_value());
    EXPECT_FALSE(run({{"limit", "1001"}}).has_value());
    EXPECT_FALSE(run({{"limit", "abc"}}).has_value());
}

// ===== 历史直查：date 参数（契约 rest §2.9.1/§2.9.2）=====

TEST_F(TdPositionsQueryTest, InvalidDateIsBadRequest) {
    create_db();
    for (const char* bad : {"2026-11-03", "2026113", "20261301", "20261309", "abcd"}) {
        EXPECT_FALSE(run({{"date", bad}}).has_value()) << bad;
    }
}

TEST_F(TdPositionsQueryTest, HistoricalDateUsesRequestedDateInsteadOfAnchorDay) {
    create_db();
    // ACC1 在 20261009（锚点日）有 cu2601，在 20261008 有 rb2601。
    insert_position({.account_id = "ACC1",
                     .date = "20261009",
                     .instrument_id = "cu2601",
                     .volume = 2,
                     .seq = 2});
    insert_position({.account_id = "ACC1",
                     .date = "20261008",
                     .instrument_id = "rb2601",
                     .volume = 3,
                     .seq = 1});

    const auto body = run({{"date", "20261008"}});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["trading_day"].get<std::string>(), "20261008");
    ASSERT_EQ((*body)["items"].size(), 1U);
    EXPECT_EQ((*body)["items"][0]["date"].get<std::string>(), "20261008");
    EXPECT_EQ((*body)["items"][0]["instrument_id"].get<std::string>(), "rb2601");
    EXPECT_EQ((*body)["items"][0]["volume"].get<int>(), 3);
}

TEST_F(TdPositionsQueryTest, HistoricalDateIncludesOfflineAccountEvenWithoutOnlineAccounts) {
    create_db();
    insert_position({.account_id = "ACC_GONE",
                     .date = "20261008",
                     .instrument_id = "rb2601",
                     .volume = 4,
                     .seq = 1});

    const auto body = run({{"date", "20261008"}}, /*scope=*/{}, /*day=*/std::nullopt);
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    ASSERT_EQ((*body)["items"].size(), 1U);
    EXPECT_EQ((*body)["items"][0]["account_id"].get<std::string>(), "ACC_GONE");
}

TEST_F(TdPositionsQueryTest, HistoricalDateAccountsFilterDoesNotIntersectOnlineSet) {
    create_db();
    insert_position({.account_id = "ACC_GONE", .date = "20261008", .instrument_id = "rb2601"});
    insert_position({.account_id = "ACC1", .date = "20261008", .instrument_id = "cu2601"});

    const auto selected = run({{"date", "20261008"}, {"accounts", "ACC_GONE"}}, /*scope=*/{"ACC1"});
    ASSERT_TRUE(selected.has_value());
    ASSERT_EQ((*selected)["items"].size(), 1U);
    EXPECT_EQ((*selected)["items"][0]["account_id"].get<std::string>(), "ACC_GONE");

    const auto other = run({{"date", "20261008"}, {"accounts", "ACC1"}}, /*scope=*/{"ACC1"});
    ASSERT_TRUE(other.has_value());
    ASSERT_EQ((*other)["items"].size(), 1U);
    EXPECT_EQ((*other)["items"][0]["account_id"].get<std::string>(), "ACC1");
}

TEST_F(TdPositionsQueryTest, HistoricalDateStillFiltersZeroVolumeRows) {
    create_db();
    insert_position({.account_id = "ACC1", .date = "20261008", .volume = 0, .seq = 1});
    const auto body = run({{"date", "20261008"}});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["items"].empty());
}

TEST_F(TdPositionsQueryTest, HistoricalEmptyDayReturnsAvailableEnvelope) {
    create_db();
    const auto body = run({{"date", "20261007"}});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    EXPECT_TRUE((*body)["items"].empty());
    EXPECT_TRUE((*body)["next_cursor"].is_null());
}

TEST_F(TdPositionsQueryTest, HistoricalModeDegradesWhenDatabaseMissing) {
    const auto body = run({{"date", "20261008"}});
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["reason"].get<std::string>(), "not_found");
}

TEST_F(TdPositionsQueryTest, HistoricalCursorIsRejectedAcrossDates) {
    create_db();
    insert_position({.account_id = "ACC1", .date = "20261008", .instrument_id = "rb2601"});
    insert_position({.account_id = "ACC1", .date = "20261008", .instrument_id = "cu2601"});
    const auto first = run({{"date", "20261008"}, {"limit", "1"}});
    ASSERT_TRUE(first.has_value());
    ASSERT_EQ((*first)["items"].size(), 1U);
    const auto cursor = (*first)["next_cursor"].get<std::string>();

    const auto second = run({{"date", "20261008"}, {"limit", "1"}, {"cursor", cursor}});
    ASSERT_TRUE(second.has_value());
    ASSERT_EQ((*second)["items"].size(), 1U);

    EXPECT_FALSE(run({{"date", "20261009"}, {"limit", "1"}, {"cursor", cursor}}).has_value());
}

}  // namespace
}  // namespace dztrader::webui
