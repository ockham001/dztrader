/**
 * @file instrument_import.h
 * @brief 第三方合约导入的**应用逻辑**：两模式写入语义 + 预览汇总（《帧契约：合约信息》
 *        §4.2 / §5；《帧契约：rest》§2.12.3；ADR 0082 决策 5）
 *
 * 本层是「一批待导入数据」变成「合约表里的真实改动」的全部语义实现，纯 SQLite：输入目标库
 * 连接 + 暂存行集合 + 模式，输出各计数（与预览聚合）。不碰网络、不碰 CLI、不碰 HTTP。
 *
 * ## 两模式的精确语义（契约 instrument §4.2）
 *
 * - **补缺** `FillGaps`：已存在的行仅当字段为 NULL / 空串 / 哨兵值时用提供商值补，其余保持
 *   原值；不存在的行新增；`gateway` 保持原值（新增行记提供商标识）。
 * - **覆盖** `Overwrite`：已存在的行把提供商能提供的列全部替换，其余保持原值；不存在的行
 *   新增；`gateway` 替换成提供商标识。
 * - 两模式都不删除任何行；新增行在两模式都记提供商标识；
 * - `step_size` 在两模式都不参与替换（平台常量；新增行取平台默认 `1.0`）；
 * - 哨兵视为空：`list_date` 的 `1900-01-01`、`last_trade_date` 的 `9999-12-31`、提供商给的
 *   `2038-01-01` 一律按「空」处理、可被补缺模式填充；
 * - 仅实际写入的行推进 `updated_at`（无变化行不写库）；
 * - 字段空值判定按**执行时的数据库当前状态**逐行做（不按预览时刻的快照）；
 * - 拒绝行整行跳过、计入 `reject` 并附原因短码（契约 rest §2.12.3 固定词表），不写任何列、
 *   不污染同批其它行；A 类字段拿不到合法值即拒行（不填占位值）。
 *
 * ## 规则复用（ADR 0082 决策 1：编码规则只有一份）
 *
 * - 写端契约校验 / A-B-C 类编码：复用 `instrument_rejection_reason()` / `bind_instrument()`
 *   （`instruments.h`），本层不另写一套；
 * - `product_id`：复用 `derive_product_id()`（`product_id.h`），失败即拒行
 *   （`product_id_unresolved`）；不参与重建的品类（`spread` / `unknown` 与证券六类
 *   `equity` / `etf` / `fund` / `bond` / `cb` / `repo`）属正常排除，不写 `product_id`、不拒行；
 * - 郑商所三位月份规范化：复用 `normalize_czce_instrument_id()`（`czce_instrument_id.h`）。
 *
 * @note `plan_instrument_import()` 与 `apply_instrument_import()` 走**同一个**逐行判定实现，
 *       但数据库状态语义不同：预览每行都按**当前库**判定（不落库、不缓存，契约 rest §2.12.3），
 *       提交按暂存行顺序逐行应用（后者能看见前者刚写入的行，符合「字段空值判定按执行时的数据库
 *       当前状态逐行做」）。因此仅当**同一批内两行规范化后落到同一个 `instrument_id`**（例：
 *       一条三位 `MA601` 与一条已是四位的 `MA1601`）时，提交的第二行会命中第一行的写入、计数
 *       按真实库效果给出——这种「批内自碰撞」不是预览要模拟的语义。
 */
#ifndef DZTRADER_MARKETSTORE_INSTRUMENT_IMPORT_H_
#define DZTRADER_MARKETSTORE_INSTRUMENT_IMPORT_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <sqlite3.h>

#include <dztrader/marketstore/instruments.h>

namespace SQLite {
class Database;
}  // namespace SQLite

namespace dztrader::marketstore {

/// 导入模式（契约 rest §2.12.2 的 `mode` 取值；语义见本文件头表格）
enum class InstrumentImportMode : std::uint8_t {
    FillGaps,   ///< 补缺：只补空 / 哨兵字段，`gateway` 保持原值
    Overwrite,  ///< 覆盖：提供商能提供的列全部替换，`gateway` 换成提供商标识
};

/// 契约 rest §2.12.2 的模式机器码（`fill_gaps` / `overwrite`）。
[[nodiscard]] const char* instrument_import_mode_token(InstrumentImportMode mode) noexcept;

/// 契约 rest §2.12.2 的模式机器码 → 枚举；未知 token 返回 `std::nullopt`。
///
/// 提交侧（#820 `dzdp_gm commit`）从批次头读回 `mode` 文本后走这里转枚举，不另写一份
/// token 映射：模式词表的唯一真相源仍是 `instrument_import_mode_token()`（本函数是它的
/// 反函数）。未知值由调用方判非法（契约 rest §2.12.2 的 mode 是固定枚举，不得猜测）。
[[nodiscard]] std::optional<InstrumentImportMode> instrument_import_mode_from_token(
    std::string_view token) noexcept;

/// 导入拒绝原因分类（契约 rest §2.12.3 的**固定词表**；不得自行扩码）
enum class InstrumentImportRejectCode : std::uint8_t {
    FieldInvalid,          ///< `field_invalid`：字段非法 / A 类字段缺失
    FieldTooLong,          ///< `field_too_long`：字段超长
    NamespaceMismatch,     ///< `namespace_mismatch`：命名空间与 ID 构造不一致
    ProductIdUnresolved,   ///< `product_id_unresolved`：`product_id` 无法重建
    UnderlyingUnresolved,  ///< `underlying_unresolved`：期权标的不可判定
    DateUnresolvable,      ///< `date_unresolvable`：到期年推不出
};

/// 契约 rest §2.12.3 的拒绝原因机器码。
[[nodiscard]] const char* instrument_import_reject_code_token(
    InstrumentImportRejectCode code) noexcept;

/// 一条拒绝明细（契约 rest §2.12.3 的 `preview.rejects[]`；`field` 可空 = 不指明字段）
struct InstrumentImportReject {
    std::string instrument_id;
    InstrumentImportRejectCode code = InstrumentImportRejectCode::FieldInvalid;
    std::string field;
};

/// 四个终态计数（契约 rest §2.12.3 的 `insert` / `fill` / `unchanged` / `reject`）
struct InstrumentImportCounts {
    std::int64_t insert = 0;  ///< 新增行数（两模式相同）
    std::int64_t fill = 0;    ///< 已存在行中值实际改变的行数（补缺 = 被补的行；覆盖 = 被替换的行）
    std::int64_t unchanged = 0;  ///< 已存在行中无任何变化、不写库的行数
    std::int64_t reject = 0;     ///< 整行拒绝的行数（不写任何列）
};

/// 按列聚合的行数（契约 rest §2.12.3 的 `preview.fill_fields`）
struct InstrumentImportColumnCount {
    std::string column;
    std::int64_t rows = 0;
};

/// 按分类聚合的拒绝行数（契约 rest §2.12.3 的 `preview.reject_reasons`）
struct InstrumentImportRejectGroup {
    InstrumentImportRejectCode code = InstrumentImportRejectCode::FieldInvalid;
    std::string field;
    std::int64_t rows = 0;
};

/// 拒绝明细回传上限（契约 rest §2.12.3：`rejects` 只回前 100 条，超出按分类计数看）
inline constexpr std::size_t kImportRejectDetailLimit = 100;

/// 一次判定 / 提交的汇总（预览与提交返回同一形状；契约 rest §2.12.3 的 preview 子集）
struct InstrumentImportSummary {
    InstrumentImportCounts counts;
    std::vector<InstrumentImportColumnCount> fill_fields;     ///< 只含 rows > 0 的列
    std::vector<InstrumentImportRejectGroup> reject_reasons;  ///< 只含 rows > 0 的分类
    std::vector<InstrumentImportReject> rejects;              ///< ≤ kImportRejectDetailLimit 条
};

/// **预览**：按当前合约表逐行判定并聚合，**不写库**（契约 rest §2.12.3「预览不落库、不缓存，
/// 每次读取详情时按当前合约表与暂存行重算」）。
///
/// @param market_db 已打开的行情库连接（可写或只读均可；本函数只读）
/// @param staged_rows 该批次的暂存行（平台无关表示；`updated_at` / `gateway` / `step_size`
///        字段被忽略——前两者由提交时写入，`step_size` 是平台常量不参与替换）
/// @param mode 导入模式
/// @param provider_gateway 提供商标识（`dzdp_<provider>`）：新增行与覆盖模式的 `gateway` 取值。
///        调用方必须传非空值——空值会让**本批所有会被写入的行**（新增 / 值有变化的更新）
///        按 `field_invalid`（字段 `gateway`）拒行；无变化的存量行不写库，也就不参与该校验
/// @param import_date_days 导入执行日（`dztrader::Date` 天数）：郑商所规范化「已到期」判定使用
[[nodiscard]] InstrumentImportSummary plan_instrument_import(
    SQLite::Database& market_db,
    std::span<const InstrumentRecord> staged_rows,
    InstrumentImportMode mode,
    std::string_view provider_gateway,
    std::int32_t import_date_days);

/// **提交**：把暂存行按两模式语义写进合约表，**单事务**（`BEGIN IMMEDIATE` ... `COMMIT`）。
///
/// 失败（SQL 错误 / 提交失败）时回滚并重新抛出——合约表一行不改、暂存仍在可重试
/// （契约 rest §2.12.4 / ADR 0082 决策 5）。拒绝行不写任何列，不构成事务失败。
///
/// @note 调用方**不得**在已开启的事务中调用（事务边界归本函数）；参数同
///       `plan_instrument_import()`。
/// @throws SQLite::Exception 数据库错误（已回滚）
[[nodiscard]] InstrumentImportSummary apply_instrument_import(
    SQLite::Database& market_db,
    std::span<const InstrumentRecord> staged_rows,
    InstrumentImportMode mode,
    std::string_view provider_gateway,
    std::int32_t import_date_days);

/// 读一行既有合约（未找到返回 `std::nullopt`）；列 → 字段的映射与暂存行读取共用同一份
/// 表示层约定（B 类日期 TEXT `YYYY-MM-DD` ↔ `dztrader::Date`、C 类 NULL ↔ 空/0）。
[[nodiscard]] std::optional<InstrumentRecord> load_instrument(SQLite::Database& market_db,
                                                              std::string_view instrument_id);

/// 读一个批次的全部暂存行（`platform.db` 连接，列序由 `import_staging_schema.h` 的派生声明
/// 决定）。`batch_id` 不存在时返回空集合。
///
/// 供 数据提供商工具 提交（#820）与预览（#821）共用：暂存表「列 → `InstrumentRecord` 字段」的
/// 映射只有这一份，避免两侧各写一套日期 / 空值解析。
[[nodiscard]] std::vector<InstrumentRecord> load_import_staging_rows(sqlite3* platform_db,
                                                                     std::int64_t batch_id);

/// 当前 UTC 日期（`dztrader::Date` 天数）：调用方传给 `plan` / `apply` 的 `import_date_days`
/// 默认值。
[[nodiscard]] std::int32_t instrument_import_today_days() noexcept;

}  // namespace dztrader::marketstore

#endif  // DZTRADER_MARKETSTORE_INSTRUMENT_IMPORT_H_
