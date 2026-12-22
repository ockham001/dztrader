#ifndef DZTRADER_WEBUI_DATA_BROWSER_REGISTRY_H_
#define DZTRADER_WEBUI_DATA_BROWSER_REGISTRY_H_

/**
 * @file data_browser_registry.h
 * @brief 数据浏览器（契约 rest §2.11.2）的**可浏览表注册表**：哪些行情库表可被浏览、
 *        各自的中文标签 / 删除许可 / 空态文案，以及列元数据的声明来源。
 *
 * 单一真相源分工：
 * - **表清单与展示元数据**（表名 / 标签 / deletable / empty_hint）
 *   只在本文件声明一次；
 * - **列元数据**（列名、列序、类型、可空、业务键）不在这里抄写，直接引用
 *   `marketstore::instruments_schema()` 与 `marketstore::trading_session_schemas()` 的
 *   `dbschema::TableSchema` 声明（含 platform_internal 列）。新增可浏览表 = 注册表加一条，
 *   前端零硬编码、无需改动。
 *
 * 禁止 `PRAGMA table_info` 运行时反射：列清单必须来自编译期声明，否则声明与响应会漂移。
 *
 * 本文件只读编译期声明、**不打开行情库**：表清单端点因此没有降级体（契约 §2.11.2 无
 * `available` 字段）。
 */

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <dztrader/dbschema/table_schema.h>

namespace dztrader::webui {

/// 一个可浏览表的注册项（契约 rest §2.11.2）。
struct DataBrowserTable {
    std::string_view name;                          ///< 真实表名（与 DB Browser 对照用）
    std::string_view label;                         ///< 中文标签
    bool deletable = true;                          ///< 是否允许删除行（删除端点权威判据）
    std::string_view empty_hint;                    ///< 表为空时的说明；空 = 前端显示通用空态
    const dbschema::TableSchema* schema = nullptr;  ///< 列元数据声明（marketstore 单源）
};

/// 日期列格式（契约 rest §2.11.2 的 `format` 字段）：`date` = 值 `YYYY-MM-DD`、
/// `datetime` = 值 UTC ISO8601 `YYYY-MM-DDTHH:MM:SSZ`。缺省 = 普通列（JSON 不带 `format` 键）。
enum class DataBrowserDateFormat : std::uint8_t {
    Date,
    Datetime,
};

/// 日期列的注册表声明（契约 rest §2.11.2 `format` + §2.11.3 NA 哨兵）：
/// 唯一一份声明表同时服务表清单端点的列 JSON（`format` 键）与行查询
/// （运算符裁剪 / 比较语义 / 哨兵排除），不得在两处各自枚举日期列。
struct DataBrowserColumnFormat {
    DataBrowserDateFormat format = DataBrowserDateFormat::Date;  ///< date / datetime
    /// 该列的 NA 哨兵值（仅 `instruments.list_date` / `instruments.last_trade_date` 有；
    /// datetime 列与普通列为空）。值来自 marketstore 的按列具名函数。
    std::optional<std::string> na_sentinel;
};

/// 可浏览表注册表，顺序固定为契约声明的注册序（§2.11.2）：
/// `instruments` → `trading_sessions` → `trading_session_segments` → `auction_windows`。
[[nodiscard]] std::span<const DataBrowserTable> browsable_tables();

/// 按真实表名查注册项；`nullptr` = 不在注册表（行查询回 400 `invalid_table`）。
[[nodiscard]] const DataBrowserTable* find_browsable_table(std::string_view name);

/// 按表名 + 列名查日期列声明；`nullopt` = 普通列（表清单不带 `format` 键，行查询按
/// 底层 `ColumnType` 裁剪运算符）。表 / 列不在注册表或该列未声明日期格式时同一结果。
[[nodiscard]] std::optional<DataBrowserColumnFormat> data_browser_column_format(
    std::string_view table, std::string_view column);

/// 双引号限定 SQL 标识符（表名 / 列名只来自注册表与 `dbschema` 声明，白名单，无内部引号）。
///
/// 单一实现：行查询（`data_browser_query.cpp`）与删除行（`data_browser_delete.cpp`）的
/// SQL 构造路径共用（review-checklist §2.4「同一事实两处定义」）。
[[nodiscard]] std::string quoted_identifier(std::string_view identifier);

/// 列声明类型 → 契约 rest §2.11.2 的 `type` 字符串（`integer` / `real` / `text`）。
[[nodiscard]] std::string_view data_browser_column_type(dbschema::ColumnType type);

/// 某列是否该表业务键列（`business_key_columns()` 的成员；契约 §2.11.2 的 `primary_key`，
/// 删除的行标识由它推导）。列名不在声明内返回 false。
[[nodiscard]] bool is_business_key_column(const dbschema::TableSchema& schema,
                                          std::string_view column);

/// 表清单响应体 `{"tables":[...]}`（契约 rest §2.11.2）。只读编译期声明，不打开库。
[[nodiscard]] nlohmann::json data_browser_tables_body();

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_DATA_BROWSER_REGISTRY_H_
