/**
 * @file table_schema.h
 * @brief 平台自有 SQLite 库的**表声明 + DDL/upsert SQL 机械生成**（通用基础设施）
 *
 * 一个存储层（`dztdstore` / `dzmarketstore` / 将来的其它库）用它把「表有哪些列、哪些
 * 索引、业务键是什么」写成纯数据声明，再由本层机械生成：
 *
 * - 建库 DDL（`build_table_ddl` / `build_schema_ddl`）；
 * - 幂等 upsert SQL（`build_upsert_sql`，命名参数 `:<列名>`）；
 * - 策略可见列 / 业务键列（`strategy_visible_columns` / `business_key_columns`）。
 *
 * ## 为什么单独成库（而不是留在任一 store 层）
 *
 * `instruments` 的声明从 `dztdstore` 迁入 `dzmarketstore`（ADR 0073 决策 1）后，两个存储层
 * 需要**同一套**声明类型与生成逻辑：留在 `dztdstore` 会让行情存储层反向依赖交易存储层，
 * 各抄一份则违反 AGENTS §三.1（同一能力两套实现）。本层因此比两个 store 层更低：
 * **零第三方依赖、零库依赖**（纯 `std::` 字符串与 `std::span`），谁都可以链它。
 *
 * ## 与策略 SDK 的关系
 *
 * 策略 SDK 的 schema 投影（`libs/strategy_api/src/td_schema.cpp`，编入 SDK 目标）把各存储层
 * 的表声明机械投影成 `db::ResourceSchema`，不另立列清单（ADR 0044 决策 2/4）；依赖方向是
 * SDK 源码 → 本层。本层**刻意不依赖** SDK 私有 DB 层（`dzsdkdb`）的端口/驱动类型：反向
 * 依赖会让平台进程重新背上端口依赖，正是 ADR 0044 决策 1 要消除的形态。
 *
 * ## 声明纪律
 *
 * - 列序 = 建表列序 = 端口侧 `db::Row` 的位置序：**不要在中间插列**，追加在表尾；
 * - 平台内部列（诊断/持久化用，不进策略可见投影）必须声明在表尾——`strategy_visible_columns()`
 *   以「可见列是声明序的一段前缀」实现（span 直接指向声明，不复制、不另立清单）；
 * - 业务键单源：列级 PRIMARY KEY 优先（按列声明序），否则唯一索引列（按索引声明序）。
 *   upsert 冲突目标与业务唯一键共用这一份声明，禁止第二份列清单。
 */
#ifndef DZTRADER_DBSCHEMA_TABLE_SCHEMA_H_
#define DZTRADER_DBSCHEMA_TABLE_SCHEMA_H_

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace dztrader::dbschema {

/// 列存储类型（SQLite 亲和性）
enum class ColumnType : uint8_t { Integer, Real, Text };

/// 表列声明。`default_sql` 为 DDL 中的 DEFAULT 表达式原文（空 = 无默认值）。
struct ColumnSchema {
    std::string_view name;
    ColumnType type = ColumnType::Text;
    bool not_null = false;
    bool primary_key = false;
    std::string_view default_sql;
    /// 平台内部列：诊断/持久化用，**不进策略可见投影**（ADR 0044 决策 2 的 `gateway`/`ext`）。
    /// 作为列声明的一部分单源表达，避免"哪些列不对外"在 SDK 侧另立第二份清单。
    bool platform_internal = false;
};

/// 索引声明（`unique = true` 表达业务唯一键；字段序敏感）
struct IndexSchema {
    std::string_view name;
    std::span<const std::string_view> columns;
    bool unique = false;
};

/// 表达式索引声明（列无法表达；DDL 由 `sql` 原文建）
struct ExpressionIndexSchema {
    std::string_view name;
    std::string_view sql;  ///< 完整 `CREATE INDEX ...` 语句（含 IF NOT EXISTS）
};

/// 表声明：列序 = 建表列序 = 端口侧 `db::Row` 的位置序
struct TableSchema {
    std::string_view name;
    std::span<const ColumnSchema> columns;
    std::span<const IndexSchema> indexes;
    std::span<const ExpressionIndexSchema> expression_indexes;
};

/// 单表建表 + 建索引 + 表达式索引 DDL（幂等 `IF NOT EXISTS`）。
///
/// 供「只建其中一张表」的调用方使用（建库门面逐表拼接、测试单独建表）；
/// 建表语句只有这一处生成逻辑，禁止手写第二份 DDL。
[[nodiscard]] std::string build_table_ddl(const TableSchema& table);

/// 一组表的 DDL（序 = 入参序；建库唯一入口的机械拼接）。
[[nodiscard]] std::string build_schema_ddl(std::span<const TableSchema> tables);

/// 某表对策略可见的列（`platform_internal == false`，声明序）；C API 投影的唯一依据
[[nodiscard]] std::span<const ColumnSchema> strategy_visible_columns(const TableSchema& table);

/// 表业务键列：列级 PRIMARY KEY 优先（按列声明序），否则唯一索引列（按索引声明序）；
/// 无键返回空 span。upsert 冲突目标与业务唯一键共用同一份声明（禁止第二份列清单）。
[[nodiscard]] std::span<const std::string_view> business_key_columns(const TableSchema& table);

/// 幂等 upsert SQL（命名参数 `:<列名>`，标识符双引号）：
/// `INSERT INTO t (cols) VALUES (:cols) ON CONFLICT (键列) DO UPDATE SET 非键列=excluded.非键列`。
/// 无业务键时退化为纯 INSERT（当前平台声明的表都有键）。
[[nodiscard]] std::string build_upsert_sql(const TableSchema& table);

}  // namespace dztrader::dbschema

#endif  // DZTRADER_DBSCHEMA_TABLE_SCHEMA_H_
