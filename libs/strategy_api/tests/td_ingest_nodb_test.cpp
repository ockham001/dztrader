#include <gtest/gtest.h>

#include <dztrader/api.h>
#include <dztrader/core/env.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/writer.h>
#include <dztrader/structs.h>
#include <dztrader/tdstore/trade_db.h>

#include <filesystem>
#include <string>

#include "test_temp_dir.h"

using dztrader::shm::ChannelConfig;
using dztrader::shm::ChannelMeta;
using dztrader::shm::FrameView;
using dztrader::shm::MultiWriter;

namespace {

constexpr uint64_t kMB = 1024 * 1024;

/// 独立进程测试 (独立二进制): 无 td 库 (不建 db/trade.db) 的降级场景。
/// 与 td_ingest_wiring_test 分开: paths::home() 按进程缓存 + context_registry 进程全局,
/// 本 fixture 必须独占进程 (先设 DZTRADER_HOME 再 dz_init)。
class IngestNoDbTest : public ::testing::Test {
protected:
    std::string home_;
    dztrader::Context* ctx_ = nullptr;

    void SetUp() override {
        home_ = dztrader::test::unique_temp_dir("dz_test_strategy_ingest_nodb").string();
        std::filesystem::remove_all(home_);
        std::filesystem::create_directories(home_ + "/shm");
        dztrader::env::set("DZTRADER_HOME", home_);
        dztrader::env::set("DZTRADER_MD_SOURCE", "test_md");

        ChannelConfig cfg{
            .channel_name = dztrader::shm::channel_name(dztrader::CHANNEL_NAME_EVENT),
            .shm_dir = home_ + "/shm",
            .meta_file_size = 1 * kMB,
            .page_size = 1 * kMB,
            .lock_memory = false,
            .prefetch_memory = false,
        };
        (void)ChannelMeta::open_or_create(cfg);
        ChannelConfig mdcfg{
            // NOLINT(temp-dir-unique): test_md 是 SDK 约定的行情通道名，其 shm_dir 每用例唯一
            .channel_name = "test_md", .shm_dir = home_ + "/shm", .meta_file_size = 1 * kMB,
            .page_size = 1 * kMB,      .lock_memory = false,      .prefetch_memory = false,
        };
        (void)ChannelMeta::open_or_create(mdcfg);

        // 无 db/trade.db: 水位装载降级为不过滤全放行, dz_init 不失败。
        ctx_ = dz_init();
        ASSERT_NE(nullptr, ctx_) << "dz_init failed (no db): " << dz_errmsg();
    }

    void TearDown() override {
        dz_release(ctx_);
        std::filesystem::remove_all(home_);
    }

    std::shared_ptr<ChannelMeta> open_event_meta() {
        return std::make_shared<ChannelMeta>(ChannelMeta::open_only(
            dztrader::shm::channel_name(dztrader::CHANNEL_NAME_EVENT), home_ + "/shm"));
    }

    template <typename T>
    void emit_struct(dztrader::FrameType type, const T& payload) {
        MultiWriter writer = MultiWriter::create(open_event_meta(), "ingest_nodb_writer");
        ASSERT_TRUE(writer.write_frame(type, payload));
        writer.notify_subscribers();
    }
};

// ADR 0074 决策 1: 无参入口返回空句柄、不打开任何库——库只在句柄第一次访问某域时才打开；
// 库不存在时首次查询失败且不自动建库。旧「默认库」打开尝试计数钩子随入口删除，本用例只断言
// 可观察事实：无库部署下 `dz_init` 不失败、不建库，入口返回非空句柄（若在 open 时就打开
// trade.db，本部署无库必然失败返回 NULL）。
TEST_F(IngestNoDbTest, InitDoesNotCreateQueryDbAndOpenIsLazy) {
    // dz_init 只走 ingest 路径: 无库时水位装载降级（不失败），且不建 trade.db。
    const std::filesystem::path trade_db = std::filesystem::path(home_) / "db" / "trade.db";
    EXPECT_FALSE(std::filesystem::exists(trade_db));

    // 无参入口不要求库存在、不建文件。
    dztrader::Database* db = dz_db_open();
    ASSERT_NE(nullptr, db) << dz_errmsg();
    EXPECT_FALSE(std::filesystem::exists(trade_db));

    // 无库时首次查询: 失败（不自动建库）
    EXPECT_EQ(nullptr,
              dz_db_query_order(db, "NODB", nullptr, dztrader::Date::INVALID.days_since_epoch()));
    EXPECT_EQ(static_cast<int32_t>(dztrader::ErrorCode::DbOpenFailed), dz_errcode());
    EXPECT_FALSE(std::filesystem::exists(trade_db));
    dz_db_close(db);

    // 建库后新句柄查询成功（失败逐句柄记忆，见 db_handle_lazy_test）→ 打开确实发生在首次访问时
    (void)dztrader::tdstore::ensure_trade_db(trade_db.string());
    dztrader::Database* fresh = dz_db_open();
    ASSERT_NE(nullptr, fresh) << dz_errmsg();
    dztrader::ResultSet* rs =
        dz_db_query_order(fresh, "NODB", nullptr, dztrader::Date::INVALID.days_since_epoch());
    ASSERT_NE(nullptr, rs) << dz_errmsg();
    EXPECT_EQ(0, dz_resultset_status(rs));
    dz_resultset_close(rs);
    dz_db_close(fresh);
}

// 评审发现 4: 无水位降级 (DB 缺失全放行) — 库不存在时 dz_init 不失败, ingest 全放行,
// 仅 last_applied 防重 (seq 相同重复帧拦截), 新 seq 正常放行。
TEST_F(IngestNoDbTest, NoWatermarkDegradesToPassThrough) {
    {
        dztrader::OrderReport rpt{};
        dztrader::copy_string(rpt.account_id, "NODB", true);
        dztrader::copy_string(rpt.strategy_id, dz_strategy_id(ctx_), true);
        rpt.seq = 0;
        emit_struct(dztrader::FRAME_ORDER_REPORT, rpt);
    }
    const void* f = dz_next_event(ctx_);
    ASSERT_NE(f, nullptr);
    EXPECT_EQ(dztrader::FRAME_ORDER_REPORT, FrameView(static_cast<const std::byte*>(f)).type());
    EXPECT_EQ(0u, FrameView(static_cast<const std::byte*>(f)).payload<dztrader::OrderReport>().seq);

    // 同 seq 重复: last_applied 防重 (无水位也防重)
    {
        dztrader::OrderReport rpt{};
        dztrader::copy_string(rpt.account_id, "NODB", true);
        dztrader::copy_string(rpt.strategy_id, dz_strategy_id(ctx_), true);
        rpt.seq = 0;
        emit_struct(dztrader::FRAME_ORDER_REPORT, rpt);
    }
    EXPECT_EQ(nullptr, dz_next_event(ctx_));

    // 新 seq: 全放行
    {
        dztrader::OrderReport rpt{};
        dztrader::copy_string(rpt.account_id, "NODB", true);
        dztrader::copy_string(rpt.strategy_id, dz_strategy_id(ctx_), true);
        rpt.seq = 1;
        emit_struct(dztrader::FRAME_ORDER_REPORT, rpt);
    }
    f = dz_next_event(ctx_);
    ASSERT_NE(f, nullptr);
    EXPECT_EQ(1u, FrameView(static_cast<const std::byte*>(f)).payload<dztrader::OrderReport>().seq);

    // 多账户隔离: 他账户无快照也全放行
    {
        dztrader::OrderReport rpt{};
        dztrader::copy_string(rpt.account_id, "NODB2", true);
        dztrader::copy_string(rpt.strategy_id, dz_strategy_id(ctx_), true);
        rpt.seq = 5;
        emit_struct(dztrader::FRAME_ORDER_REPORT, rpt);
    }
    f = dz_next_event(ctx_);
    ASSERT_NE(f, nullptr);
    EXPECT_EQ(5u, FrameView(static_cast<const std::byte*>(f)).payload<dztrader::OrderReport>().seq);
}

}  // namespace
