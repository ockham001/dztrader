/**
 * @file trading_session_schema.cpp
 * @brief 交易小节三表的 `dbschema::TableSchema` 声明实现（唯一真相源）
 *
 * 纯数据声明：列序 = 建表列序 = SDK 侧 `db::Row` 的位置序。建表 DDL、upsert SQL 与策略
 * 可见列都由这份声明机械生成，任何一方都不得另写第二份列清单（AGENTS §三.2）。
 *
 * **列定义与 `#650` 之前的建表 DDL 逐字一致**（表名/列名/类型/可空/主键/默认值）：
 * 已发布部署的库形状不变，本文件只是把那份形状从 DDL 原文搬进声明。
 */
#include <dztrader/marketstore/trading_session_schema.h>

#include <array>
#include <string_view>

#include <dztrader/marketstore/trading_sessions.h>  // 表名字面量的唯一来源

namespace dztrader::marketstore {

namespace {

using dbschema::ColumnSchema;
using dbschema::ColumnType;
using dbschema::TableSchema;

/// UTC ISO8601 默认值（手工 INSERT 不写该列时由 DB 生成；ADR 0018「用户可直接改库」）
constexpr std::string_view kUtcNowSql = "(strftime('%Y-%m-%dT%H:%M:%SZ','now'))";

// ============================================================================
// trading_sessions：小节主表（key = 品种代码 或 交易所代码）
// ============================================================================
constexpr ColumnSchema kTradingSessionsColumns[] = {
    {"key", ColumnType::Text, true, true, ""},
    {"key_type", ColumnType::Text, true, false, ""},
    {"exchange_id", ColumnType::Text, false, false, ""},
    {"created_at", ColumnType::Text, true, false, kUtcNowSql},
    {"updated_at", ColumnType::Text, true, false, kUtcNowSql},
};

// ============================================================================
// trading_session_segments：一行一段交易小节（seq = 交易日内顺序，夜盘在前）
// ============================================================================
constexpr ColumnSchema kTradingSessionSegmentsColumns[] = {
    {"key", ColumnType::Text, true, true, ""},
    {"seq", ColumnType::Integer, true, true, ""},
    {"begin_sec", ColumnType::Integer, true, false, ""},
    {"end_sec", ColumnType::Integer, true, false, ""},
};

// ============================================================================
// auction_windows：一行一个集合竞价窗口（kind = 'open' / 'close'）
// ============================================================================
constexpr ColumnSchema kAuctionWindowsColumns[] = {
    {"key", ColumnType::Text, true, true, ""},
    {"seq", ColumnType::Integer, true, true, ""},
    {"kind", ColumnType::Text, true, false, ""},
    {"begin_sec", ColumnType::Integer, true, false, ""},
    {"end_sec", ColumnType::Integer, true, false, ""},
};

// 三张表都按主键访问，无第二访问路径，因此没有额外索引（与既有 DDL 一致）。

constexpr TableSchema kTradingSessions = {
    .name = kTradingSessionsTable,
    .columns = std::span<const ColumnSchema>(kTradingSessionsColumns),
    .indexes = {},
    .expression_indexes = {},
};

constexpr TableSchema kTradingSessionSegments = {
    .name = kTradingSessionSegmentsTable,
    .columns = std::span<const ColumnSchema>(kTradingSessionSegmentsColumns),
    .indexes = {},
    .expression_indexes = {},
};

constexpr TableSchema kAuctionWindows = {
    .name = kAuctionWindowsTable,
    .columns = std::span<const ColumnSchema>(kAuctionWindowsColumns),
    .indexes = {},
    .expression_indexes = {},
};

constexpr std::array<TableSchema, 3> kTradingSessionTables = {
    kTradingSessions,
    kTradingSessionSegments,
    kAuctionWindows,
};

}  // namespace

std::span<const dbschema::TableSchema> trading_session_schemas() {
    return std::span<const TableSchema>(kTradingSessionTables);
}

}  // namespace dztrader::marketstore
