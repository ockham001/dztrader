/**
 * @file instrument_import.cpp
 * @brief 第三方合约导入的应用逻辑实现（两模式写入语义 + 预览汇总；#818）
 *
 * 语义源：《帧契约：合约信息》§4.1（A/B/C 三类字段与哨兵）/ §4.2（两模式写入语义）/
 * §5.1（郑商所规范化，实现见 `czce_instrument_id.cpp`）/ §5.2（`product_id` 重建，实现见
 * `product_id.cpp`）；《帧契约：rest》§2.12.3（预览形状与拒绝原因固定词表）。
 *
 * 实现纪律：
 * - 逐行判定只有一份实现（`evaluate_row()`）：预览与提交共用，不会出现「预览说可补、提交
 *   结果不同」的语义分叉；
 * - 编码 / 校验复用 `bind_instrument()` / `instrument_rejection_reason()`（写端契约）与
 *   `instruments_internal` 的日期 / 枚举表示层（不另写第二套）；
 * - 单事务提交（`BEGIN IMMEDIATE` ... `COMMIT`）：失败回滚、异常原样抛给调用方，由调用方
 *   区分「确定失败」与「结果未确认」（契约 rest §2.12.4）。
 */
#include <dztrader/marketstore/instrument_import.h>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Exception.h>
#include <SQLiteCpp/Statement.h>

#include <dztrader/types.h>
#include <dztrader/dbschema/table_schema.h>
#include <dztrader/marketstore/czce_instrument_id.h>
#include <dztrader/marketstore/import_staging_schema.h>
#include <dztrader/marketstore/instrument_schema.h>
#include <dztrader/marketstore/product_id.h>

#include "instruments_internal.h"

namespace dztrader::marketstore {

namespace {

using dbschema::ColumnSchema;
using dbschema::ColumnType;
using dbschema::TableSchema;
using instruments_internal::is_empty_date_days;
using instruments_internal::option_type_from_text;
using instruments_internal::parse_date_days;
using instruments_internal::parse_utc_iso8601_epoch_ms;

/// 新增行在两模式都写的平台常量（契约 instrument §4：`step_size` 是平台常量，CTP 恒 1.0；
/// 导入不做替换、新增行取平台默认值）。
constexpr double kImportStepSize = 1.0;

/// `instruments` 表尾的平台内部列（`gateway`）在声明里的下标：**按列名从声明现取**，
/// 不手写数字——写死下标会在将来追加 / 移动列时静默错位，而列序的唯一真相源是
/// `instruments_schema()`（`dbschema` 的声明纪律）。
std::size_t gateway_column_index() {
    static const std::size_t index = [] {
        const auto& columns = instruments_schema().columns;
        for (std::size_t i = 0; i < columns.size(); ++i) {
            if (columns[i].name == "gateway") {
                return i;
            }
        }
        throw std::logic_error("instruments schema has no gateway column");
    }();
    return index;
}

std::string quote_identifier(std::string_view identifier) {
    std::string quoted = "\"";
    quoted += identifier;
    quoted += "\"";
    return quoted;
}

// ============================================================================
// 表示层：列 -> `InstrumentRecord` 字段（读侧唯一映射）
// ============================================================================

/// 一列原始值（`instruments` 文本/数值与 `data_import_staging` 同构，读侧先归一到这里）
struct RawCell {
    bool is_null = true;
    std::string text;
    double real = 0.0;
    std::int64_t integer = 0;
};

/// 按列声明类型读 SQLiteCpp 语句的一列
[[nodiscard]] RawCell read_cell(SQLite::Statement& stmt, int index, ColumnType type) {
    RawCell cell;
    const SQLite::Column column = stmt.getColumn(index);
    cell.is_null = column.isNull();
    if (cell.is_null) {
        return cell;
    }
    switch (type) {
        case ColumnType::Integer:
            cell.integer = column.getInt64();
            break;
        case ColumnType::Real:
            cell.real = column.getDouble();
            break;
        case ColumnType::Text:
            cell.text = column.getString();
            break;
    }
    return cell;
}

/// 按列声明类型读裸 sqlite3 语句的一列
[[nodiscard]] RawCell read_cell(sqlite3_stmt* stmt, int index, ColumnType type) {
    RawCell cell;
    if (sqlite3_column_type(stmt, index) == SQLITE_NULL) {
        return cell;
    }
    cell.is_null = false;
    switch (type) {
        case ColumnType::Integer:
            cell.integer = sqlite3_column_int64(stmt, index);
            break;
        case ColumnType::Real:
            cell.real = sqlite3_column_double(stmt, index);
            break;
        case ColumnType::Text:
            if (const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, index));
                text != nullptr) {
                cell.text = text;
            }
            break;
    }
    return cell;
}

/// 一列 -> `InstrumentRecord` 字段（写端表示层的反向；B 类文本日期解析回 `dztrader::Date`、
/// C 类 NULL -> 空串 / 0）。
///
/// 下标 = `instruments_schema()` 的**声明序**（列序的唯一真相源；建表 DDL / upsert SQL /
/// 策略投影 / 本映射全部由它排序）。本函数就是「列 → 记录字段」的映射实现，新增列时唯一
/// 需要同步的地方是这里与 `InstrumentRecord`；`default` 分支刻意静默忽略（`gateway` 是平台
/// 内部列、不属于合约属性，由调用方按 `gateway_column_index()` 单独取）。
void decode_instrument_cell(InstrumentRecord& record,
                            std::size_t index,
                            ColumnType type,
                            const RawCell& cell) {
    const auto text = [&cell]() -> std::string_view { return cell.text; };
    switch (index) {
        case 0:
            record.instrument_id = text();
            return;
        case 1:
            record.exchange_id = text();
            return;
        case 2:
            record.instrument_name = text();
            return;
        case 3:
            record.product_class = text();
            return;
        case 4:
            record.product_id = text();
            return;
        case 5:
            record.contract_size = cell.is_null ? 0.0 : cell.real;
            return;
        case 6:
            record.step_size = cell.is_null ? 0.0 : cell.real;
            return;
        case 7:
            record.price_tick = cell.is_null ? 0.0 : cell.real;
            return;
        case 8:
            record.list_date = cell.is_null ? 0 : parse_date_days(text()).value_or(0);
            return;
        case 9:
            record.last_trade_date = cell.is_null ? 0 : parse_date_days(text()).value_or(0);
            return;
        case 10:
            record.option_type = cell.is_null ? 0 : option_type_from_text(text());
            return;
        case 11:
            record.option_strike = cell.is_null ? 0.0 : cell.real;
            return;
        case 12:
            record.underlying_id = text();
            return;
        case 13:
            record.updated_at = cell.is_null ? 0 : parse_utc_iso8601_epoch_ms(text()).value_or(0);
            return;
        default:
            (void)type;
            return;
    }
}

// ============================================================================
// 读既有行（`instruments` 表）
// ============================================================================

/// 既有合约行 + `gateway`（平台内部列，模式判定与变更检测都要用）
struct ExistingRow {
    bool present = false;
    InstrumentRecord record;
    std::string gateway;
};

/// SELECT 列清单来自声明（禁止第二份列清单）
std::string select_instrument_sql() {
    const TableSchema& schema = instruments_schema();
    std::string sql = "SELECT ";
    for (std::size_t i = 0; i < schema.columns.size(); ++i) {
        if (i > 0) {
            sql += ", ";
        }
        sql += quote_identifier(schema.columns[i].name);
    }
    sql += " FROM ";
    sql += quote_identifier(schema.name);
    sql += " WHERE ";
    sql += quote_identifier(schema.columns[0].name);
    sql += " = ?";
    return sql;
}

/// 既有行读取器：一条 prepared SELECT，逐行 reset / clearBindings（批量判定时复用）
class InstrumentLoader {
public:
    explicit InstrumentLoader(SQLite::Database& db)
        : stmt_(db, select_instrument_sql()) {}

    [[nodiscard]] ExistingRow load(std::string_view instrument_id) {
        const TableSchema& schema = instruments_schema();
        stmt_.reset();
        stmt_.clearBindings();
        stmt_.bind(1, std::string(instrument_id));
        ExistingRow row;
        if (!stmt_.executeStep()) {
            return row;
        }
        row.present = true;
        for (std::size_t i = 0; i < schema.columns.size(); ++i) {
            const RawCell cell = read_cell(stmt_, static_cast<int>(i), schema.columns[i].type);
            if (i == gateway_column_index()) {
                row.gateway = cell.is_null ? std::string{} : cell.text;
                continue;
            }
            decode_instrument_cell(row.record, i, schema.columns[i].type, cell);
        }
        return row;
    }

private:
    SQLite::Statement stmt_;
};

// ============================================================================
// 暂存行集合索引（期权标的级联判定来源 ①：同批暂存行）
// ============================================================================

class StagedIndex {
public:
    explicit StagedIndex(std::span<const InstrumentRecord> rows) {
        for (const InstrumentRecord& row : rows) {
            if (!row.instrument_id.empty()) {
                index_.emplace(row.instrument_id, &row);
            }
        }
    }

    [[nodiscard]] const InstrumentRecord* find(std::string_view instrument_id) const {
        const auto it = index_.find(std::string(instrument_id));
        return it != index_.end() ? it->second : nullptr;
    }

private:
    std::unordered_map<std::string, const InstrumentRecord*> index_;
};

// ============================================================================
// 空 / 有值 判定（契约 instrument §4.1 / §4.2）
// ============================================================================

bool staged_text_present(std::string_view value) { return !value.empty(); }

bool staged_number_present(double value) { return value > 0 && std::isfinite(value); }

bool staged_date_present(std::int32_t days) { return !is_empty_date_days(days); }

bool staged_option_type_present(std::int32_t option_type) { return option_type != 0; }

bool existing_text_empty(std::string_view value) { return value.empty(); }

/// 库里 NULL 读成 0；非法值（<=0 / 非有限）与 NULL 同样按「空」处理——
/// 「字段空值判定按数据库当前状态做」，手动改库留下的坏值应可被补缺模式修掉。
bool existing_number_empty(double value) { return !(value > 0) || !std::isfinite(value); }

bool existing_date_empty(std::int32_t days) { return is_empty_date_days(days); }

bool existing_option_type_empty(std::int32_t option_type) { return option_type == 0; }

/// 写库前把 B 类日期列归一到写端哨兵编码（契约 instrument §4.2「哨兵视为空…写回时按 §4.1
/// B 类规则落库」）：任何「空」日期（0 / 三个哨兵，含提供商给的 `2038-01-01`）一律归 0，
/// 由 `bind_instrument()` 落该列的 NA 哨兵（`list_date` → `1900-01-01`、
/// `last_trade_date` → `9999-12-31`）。只作用于**实际写入**的行（新增 / 值有变化的更新）；
/// 无变化行不写库，保持库里原值。
void canonicalize_write_dates(InstrumentRecord& record) {
    if (is_empty_date_days(record.list_date)) {
        record.list_date = 0;
    }
    if (is_empty_date_days(record.last_trade_date)) {
        record.last_trade_date = 0;
    }
}

/// 报价数值的规范化比较键：NULL 与 0 等值（写端把 0 视为「不适用」/ NULL）
double canonical_number(double value) { return std::isfinite(value) && value > 0 ? value : 0.0; }

std::int32_t canonical_date(std::int32_t days) { return is_empty_date_days(days) ? 0 : days; }

std::string_view canonical_text(const std::string& value) {
    return value.empty() ? std::string_view{} : std::string_view(value);
}

// ============================================================================
// 两模式叠加（只产出候选行；是否真的变化由 `changed_columns()` 判定）
// ============================================================================

/// 补缺：只在既有字段为空 / 哨兵值时用提供商值补；`step_size` / `gateway` 不参与。
InstrumentRecord apply_fill_gaps(const InstrumentRecord& existing,
                                 const InstrumentRecord& provider) {
    InstrumentRecord result = existing;
    if (existing_text_empty(result.exchange_id) && staged_text_present(provider.exchange_id)) {
        result.exchange_id = provider.exchange_id;
    }
    if (existing_text_empty(result.instrument_name) &&
        staged_text_present(provider.instrument_name)) {
        result.instrument_name = provider.instrument_name;
    }
    if (existing_text_empty(result.product_class) && staged_text_present(provider.product_class)) {
        result.product_class = provider.product_class;
    }
    if (existing_text_empty(result.product_id) && staged_text_present(provider.product_id)) {
        result.product_id = provider.product_id;
    }
    if (existing_number_empty(result.contract_size) &&
        staged_number_present(provider.contract_size)) {
        result.contract_size = provider.contract_size;
    }
    if (existing_number_empty(result.price_tick) && staged_number_present(provider.price_tick)) {
        result.price_tick = provider.price_tick;
    }
    if (existing_date_empty(result.list_date) && staged_date_present(provider.list_date)) {
        result.list_date = provider.list_date;
    }
    if (existing_date_empty(result.last_trade_date) &&
        staged_date_present(provider.last_trade_date)) {
        result.last_trade_date = provider.last_trade_date;
    }
    if (existing_option_type_empty(result.option_type) &&
        staged_option_type_present(provider.option_type)) {
        result.option_type = provider.option_type;
    }
    if (result.option_type != 0) {
        if (canonical_number(result.option_strike) == 0.0 &&
            staged_number_present(provider.option_strike)) {
            result.option_strike = provider.option_strike;
        }
        if (existing_text_empty(result.underlying_id) &&
            staged_text_present(provider.underlying_id)) {
            result.underlying_id = provider.underlying_id;
        }
    }
    return result;
}

/// 覆盖：提供商能提供的列全部替换（值为空 / 哨兵的列视为「没提供」，保持原值——
/// 覆盖不能把已有字段清空）；`step_size` 不参与。
InstrumentRecord apply_overwrite(const InstrumentRecord& existing,
                                 const InstrumentRecord& provider) {
    InstrumentRecord result = existing;
    if (staged_text_present(provider.exchange_id)) {
        result.exchange_id = provider.exchange_id;
    }
    if (staged_text_present(provider.instrument_name)) {
        result.instrument_name = provider.instrument_name;
    }
    if (staged_text_present(provider.product_class)) {
        result.product_class = provider.product_class;
    }
    if (staged_text_present(provider.product_id)) {
        result.product_id = provider.product_id;
    }
    if (staged_number_present(provider.contract_size)) {
        result.contract_size = provider.contract_size;
    }
    if (staged_number_present(provider.price_tick)) {
        result.price_tick = provider.price_tick;
    }
    if (staged_date_present(provider.list_date)) {
        result.list_date = provider.list_date;
    }
    if (staged_date_present(provider.last_trade_date)) {
        result.last_trade_date = provider.last_trade_date;
    }
    if (staged_option_type_present(provider.option_type)) {
        result.option_type = provider.option_type;
        if (staged_number_present(provider.option_strike)) {
            result.option_strike = provider.option_strike;
        }
        if (staged_text_present(provider.underlying_id)) {
            result.underlying_id = provider.underlying_id;
        }
    }
    return result;
}

/// 逐列比较既有行与候选行，返回**实际会变化**的列名（声明序；含覆盖模式下的 `gateway`）。
///
/// 比较口径 = 写端表示层口径：NULL 与空串等值、日期哨兵与 NA 等值、非期权行的期权列不参与
/// （写端绑定会把它写成 NULL）。
std::vector<std::string_view> changed_columns(const InstrumentRecord& existing,
                                              const InstrumentRecord& candidate,
                                              bool overwrite,
                                              std::string_view existing_gateway,
                                              std::string_view provider_gateway) {
    std::vector<std::string_view> changed;
    const auto text_changed = [&changed](std::string_view name, const std::string& before,
                                         const std::string& after) {
        if (canonical_text(before) != canonical_text(after)) {
            changed.push_back(name);
        }
    };
    const auto number_changed = [&changed](std::string_view name, double before, double after) {
        if (canonical_number(before) != canonical_number(after)) {
            changed.push_back(name);
        }
    };
    text_changed("exchange_id", existing.exchange_id, candidate.exchange_id);
    text_changed("instrument_name", existing.instrument_name, candidate.instrument_name);
    text_changed("product_class", existing.product_class, candidate.product_class);
    text_changed("product_id", existing.product_id, candidate.product_id);
    number_changed("contract_size", existing.contract_size, candidate.contract_size);
    number_changed("price_tick", existing.price_tick, candidate.price_tick);
    if (canonical_date(existing.list_date) != canonical_date(candidate.list_date)) {
        changed.emplace_back("list_date");
    }
    if (canonical_date(existing.last_trade_date) != canonical_date(candidate.last_trade_date)) {
        changed.emplace_back("last_trade_date");
    }
    if (existing.option_type != candidate.option_type) {
        changed.emplace_back("option_type");
    }
    if (candidate.option_type != 0) {
        number_changed("option_strike", existing.option_strike, candidate.option_strike);
        text_changed("underlying_id", existing.underlying_id, candidate.underlying_id);
    }
    if (overwrite && existing_gateway != provider_gateway) {
        changed.emplace_back("gateway");
    }
    return changed;
}

// ============================================================================
// 拒绝原因映射（写端短码 / 规范化短码 -> 契约固定词表）
// ============================================================================

/// 写端契约短码 -> 契约 rest §2.12.3 的拒绝分类 + 可选字段名。
/// 未映射的短码说明写端新增了拒绝原因而这里没跟上——**抛异常**（不得静默归到 field_invalid）。
InstrumentImportReject reject_from_write_reason(const std::string& instrument_id,
                                                const char* reason) {
    struct Entry {
        const char* write_reason;
        InstrumentImportRejectCode code;
        const char* field;
    };
    static constexpr Entry kEntries[] = {
        {"empty_instrument_id", InstrumentImportRejectCode::FieldInvalid, "instrument_id"},
        {"instrument_id_too_long", InstrumentImportRejectCode::FieldTooLong, "instrument_id"},
        {"empty_exchange_id", InstrumentImportRejectCode::FieldInvalid, "exchange_id"},
        {"empty_product_class", InstrumentImportRejectCode::FieldInvalid, "product_class"},
        {"product_class_outside_dictionary", InstrumentImportRejectCode::FieldInvalid,
         "product_class"},
        {"invalid_contract_size", InstrumentImportRejectCode::FieldInvalid, "contract_size"},
        {"invalid_step_size", InstrumentImportRejectCode::FieldInvalid, "step_size"},
        {"invalid_price_tick", InstrumentImportRejectCode::FieldInvalid, "price_tick"},
        {"invalid_option_type", InstrumentImportRejectCode::FieldInvalid, "option_type"},
        {"invalid_updated_at", InstrumentImportRejectCode::FieldInvalid, "updated_at"},
        {"empty_gateway", InstrumentImportRejectCode::FieldInvalid, "gateway"},
        {"namespace_mismatch_cn_futures_has_suffix", InstrumentImportRejectCode::NamespaceMismatch,
         "instrument_id"},
        {"namespace_mismatch_non_cn_futures_no_suffix",
         InstrumentImportRejectCode::NamespaceMismatch, "instrument_id"},
    };
    for (const Entry& entry : kEntries) {
        if (std::strcmp(reason, entry.write_reason) == 0) {
            return InstrumentImportReject{instrument_id, entry.code, entry.field};
        }
    }
    throw std::logic_error(
        std::format("instrument import unmapped write rejection | reason={}", reason));
}

/// 郑商所规范化的拒绝短码 -> 契约固定词表（各原因不指向单一字段，`field` 留空）
InstrumentImportReject reject_from_czce(const std::string& instrument_id, const char* reason) {
    if (std::strcmp(reason, "underlying_unresolved") == 0) {
        return InstrumentImportReject{
            instrument_id, InstrumentImportRejectCode::UnderlyingUnresolved, {}};
    }
    if (std::strcmp(reason, "date_unresolvable") == 0) {
        return InstrumentImportReject{
            instrument_id, InstrumentImportRejectCode::DateUnresolvable, {}};
    }
    throw std::logic_error(
        std::format("instrument import unmapped czce rejection | reason={}", reason));
}

// ============================================================================
// 逐行判定（唯一实现：预览与提交共用）
// ============================================================================

struct RowEvaluation {
    enum class Action : std::uint8_t { Insert, Update, Unchanged, Reject } action = Action::Reject;
    InstrumentRecord record;                        ///< Insert / Update 的完整待写行
    std::string gateway;                            ///< Insert / Update 的 `gateway` 取值
    InstrumentImportReject reject;                  ///< Reject 的原因
    std::vector<std::string_view> changed_columns;  ///< Update: 实际变化的列（声明序）
};

/// 期权标的的最后交易日：来源优先级 = ① 同批暂存行里的标的行 ② 目标库现有标的行；
/// 都没有 / 标的为空 -> `std::nullopt`（由规范化函数回 `underlying_unresolved`）。
/// 只返回库内 / 暂存行里的原始值（`<=0` 表示标的行存在但最后交易日缺失，规范化回
/// `date_unresolvable`——不得用期权自身日期兜底，契约 §5.1）。
std::optional<std::int32_t> resolve_underlying_last_trade_date(std::string_view underlying_id,
                                                               const StagedIndex& staged_index,
                                                               InstrumentLoader& loader) {
    if (underlying_id.empty()) {
        return std::nullopt;
    }
    if (const InstrumentRecord* staged = staged_index.find(underlying_id); staged != nullptr) {
        return staged->last_trade_date;
    }
    const ExistingRow existing = loader.load(underlying_id);
    if (!existing.present) {
        return std::nullopt;
    }
    return existing.record.last_trade_date;
}

RowEvaluation evaluate_row(const InstrumentRecord& staged,
                           InstrumentImportMode mode,
                           std::string_view provider_gateway,
                           std::int32_t import_date_days,
                           std::int64_t now_ms,
                           const StagedIndex& staged_index,
                           InstrumentLoader& loader) {
    RowEvaluation evaluation;
    if (staged.instrument_id.empty()) {
        evaluation.reject = InstrumentImportReject{
            staged.instrument_id, InstrumentImportRejectCode::FieldInvalid, "instrument_id"};
        return evaluation;
    }

    // 1) 郑商所三位月份规范化（契约 §5.1）：期权需要先解析标的的最后交易日。
    std::optional<std::int32_t> underlying_last_trade_date;
    if (staged.exchange_id == "CZCE" && staged.option_type != 0) {
        underlying_last_trade_date =
            resolve_underlying_last_trade_date(staged.underlying_id, staged_index, loader);
    }
    const CzceIdNormalization normalization =
        normalize_czce_instrument_id(staged, underlying_last_trade_date, import_date_days);
    if (normalization.reject_reason != nullptr) {
        evaluation.reject = reject_from_czce(staged.instrument_id, normalization.reject_reason);
        return evaluation;
    }

    InstrumentRecord provider = staged;
    provider.instrument_id = normalization.instrument_id;
    provider.underlying_id = normalization.underlying_id;

    // 2) 身份守卫先于 `product_id` 重建（契约 §5 双向守卫 / §5.2）：命名空间与 ID 构造不一致
    //    是比「重建失败」更根本的数据错误，且只取决于 ID / 交易所（与两模式合并无关）。
    if (const char* reason = instrument_namespace_mismatch_reason(provider); reason != nullptr) {
        evaluation.reject = reject_from_write_reason(provider.instrument_id, reason);
        return evaluation;
    }

    // 3) `product_id` 重建（契约 §5.2）：失败即拒行；不参与重建的品类属正常排除
    //    （`spread` / `unknown` 与证券六类，不写 `product_id`、不拒行）。
    const ProductIdDerivation derivation =
        derive_product_id(provider.instrument_id, provider.exchange_id, provider.product_class);
    if (derivation.reason != nullptr) {
        if (std::strcmp(derivation.reason, "excluded_product_class") != 0) {
            evaluation.reject = InstrumentImportReject{
                provider.instrument_id, InstrumentImportRejectCode::ProductIdUnresolved,
                "product_id"};
            return evaluation;
        }
        provider.product_id.clear();
    } else {
        provider.product_id = derivation.product_id;
    }
    provider.updated_at = now_ms;  // 暂存行的 updated_at 被忽略：提交时统一推进

    const ExistingRow existing = loader.load(provider.instrument_id);
    if (!existing.present) {
        // 4a) 新增行：两模式都记提供商标识；`step_size` 取平台常量。
        InstrumentRecord record = provider;
        record.step_size = kImportStepSize;
        canonicalize_write_dates(record);
        if (const char* reason = instrument_rejection_reason(record, provider_gateway);
            reason != nullptr) {
            evaluation.reject = reject_from_write_reason(record.instrument_id, reason);
            return evaluation;
        }
        evaluation.action = RowEvaluation::Action::Insert;
        evaluation.record = std::move(record);
        evaluation.gateway = std::string(provider_gateway);
        return evaluation;
    }

    // 4b) 已存在的行：按模式叠加，再用变更检测区分「无变化」与「实际写入」。
    InstrumentRecord candidate = mode == InstrumentImportMode::FillGaps
                                     ? apply_fill_gaps(existing.record, provider)
                                     : apply_overwrite(existing.record, provider);
    const std::string gateway =
        mode == InstrumentImportMode::FillGaps ? existing.gateway : std::string(provider_gateway);
    std::vector<std::string_view> changed =
        changed_columns(existing.record, candidate, mode == InstrumentImportMode::Overwrite,
                        existing.gateway, provider_gateway);
    if (changed.empty()) {
        // 无变化行不写库、不推进 updated_at、不做写端校验（它已经是库里的行）。
        evaluation.action = RowEvaluation::Action::Unchanged;
        return evaluation;
    }
    canonicalize_write_dates(candidate);
    if (const char* reason = instrument_rejection_reason(candidate, gateway); reason != nullptr) {
        evaluation.reject = reject_from_write_reason(candidate.instrument_id, reason);
        return evaluation;
    }
    candidate.updated_at = now_ms;
    evaluation.action = RowEvaluation::Action::Update;
    evaluation.record = std::move(candidate);
    evaluation.gateway = gateway;
    evaluation.changed_columns = std::move(changed);
    return evaluation;
}

// ============================================================================
// 汇总
// ============================================================================

class SummaryBuilder {
public:
    void add(const RowEvaluation& evaluation) {
        switch (evaluation.action) {
            case RowEvaluation::Action::Insert:
                ++counts_.insert;
                return;
            case RowEvaluation::Action::Unchanged:
                ++counts_.unchanged;
                return;
            case RowEvaluation::Action::Update:
                ++counts_.fill;
                for (const std::string_view column : evaluation.changed_columns) {
                    ++fill_column_rows_[column];
                }
                return;
            case RowEvaluation::Action::Reject:
                ++counts_.reject;
                ++reject_group_rows_[{evaluation.reject.code, evaluation.reject.field}];
                if (rejects_.size() < kImportRejectDetailLimit) {
                    rejects_.push_back(evaluation.reject);
                }
                return;
        }
    }

    [[nodiscard]] InstrumentImportSummary finish() const {
        InstrumentImportSummary summary;
        summary.counts = counts_;
        // 列序按声明序输出（`fill_fields` 的顺序稳定、可复现）
        for (const ColumnSchema& column : instruments_schema().columns) {
            const auto it = fill_column_rows_.find(column.name);
            if (it != fill_column_rows_.end() && it->second > 0) {
                summary.fill_fields.push_back(
                    InstrumentImportColumnCount{std::string(column.name), it->second});
            }
        }
        for (const auto& [key, rows] : reject_group_rows_) {
            summary.reject_reasons.push_back(
                InstrumentImportRejectGroup{key.first, key.second, rows});
        }
        summary.rejects = rejects_;
        return summary;
    }

private:
    InstrumentImportCounts counts_;
    std::map<std::string_view, std::int64_t> fill_column_rows_;
    std::map<std::pair<InstrumentImportRejectCode, std::string>, std::int64_t> reject_group_rows_;
    std::vector<InstrumentImportReject> rejects_;
};

// ============================================================================
// 事务与时钟
// ============================================================================

std::int64_t now_epoch_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void begin_immediate(sqlite3* handle) {
    char* error = nullptr;
    if (sqlite3_exec(handle, "BEGIN IMMEDIATE", nullptr, nullptr, &error) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(handle);
        const std::string message = error != nullptr ? error : sqlite3_errmsg(handle);
        sqlite3_free(error);
        throw SQLite::Exception(
            std::format("instrument import begin immediate failed | error=\"{}\"", message), code);
    }
}

void commit_transaction(sqlite3* handle) {
    char* error = nullptr;
    if (sqlite3_exec(handle, "COMMIT", nullptr, nullptr, &error) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(handle);
        const std::string message = error != nullptr ? error : sqlite3_errmsg(handle);
        sqlite3_free(error);
        throw SQLite::Exception(
            std::format("instrument import commit failed | error=\"{}\"", message), code);
    }
}

void rollback_quietly(sqlite3* handle) {
    (void)sqlite3_exec(handle, "ROLLBACK", nullptr, nullptr, nullptr);
}

/// 判定一批暂存行（预览 / 提交共用；`execute` 非空时逐行执行 SQL）。
template <typename RowCallback>
InstrumentImportSummary evaluate_staged_rows(SQLite::Database& market_db,
                                             std::span<const InstrumentRecord> staged_rows,
                                             InstrumentImportMode mode,
                                             std::string_view provider_gateway,
                                             std::int32_t import_date_days,
                                             RowCallback&& on_row) {
    const std::int64_t now_ms = now_epoch_ms();
    const StagedIndex staged_index(staged_rows);
    InstrumentLoader loader(market_db);
    SummaryBuilder builder;
    for (const InstrumentRecord& staged : staged_rows) {
        const RowEvaluation evaluation = evaluate_row(
            staged, mode, provider_gateway, import_date_days, now_ms, staged_index, loader);
        builder.add(evaluation);
        on_row(evaluation);
    }
    return builder.finish();
}

}  // namespace

// ============================================================================
// 公开接口
// ============================================================================

const char* instrument_import_mode_token(InstrumentImportMode mode) noexcept {
    switch (mode) {
        case InstrumentImportMode::FillGaps:
            return "fill_gaps";
        case InstrumentImportMode::Overwrite:
            return "overwrite";
    }
    return "fill_gaps";
}

std::optional<InstrumentImportMode> instrument_import_mode_from_token(
    std::string_view token) noexcept {
    // 反函数只复用正向词表（各 token 字面量只在这里出现一次）：新增模式时两处一起改，
    // 漏一处编译器/用例会立刻发现计数不一致。
    if (token == instrument_import_mode_token(InstrumentImportMode::FillGaps)) {
        return InstrumentImportMode::FillGaps;
    }
    if (token == instrument_import_mode_token(InstrumentImportMode::Overwrite)) {
        return InstrumentImportMode::Overwrite;
    }
    return std::nullopt;
}

const char* instrument_import_reject_code_token(InstrumentImportRejectCode code) noexcept {
    switch (code) {
        case InstrumentImportRejectCode::FieldInvalid:
            return "field_invalid";
        case InstrumentImportRejectCode::FieldTooLong:
            return "field_too_long";
        case InstrumentImportRejectCode::NamespaceMismatch:
            return "namespace_mismatch";
        case InstrumentImportRejectCode::ProductIdUnresolved:
            return "product_id_unresolved";
        case InstrumentImportRejectCode::UnderlyingUnresolved:
            return "underlying_unresolved";
        case InstrumentImportRejectCode::DateUnresolvable:
            return "date_unresolvable";
    }
    return "field_invalid";
}

std::optional<InstrumentRecord> load_instrument(SQLite::Database& market_db,
                                                std::string_view instrument_id) {
    InstrumentLoader loader(market_db);
    ExistingRow row = loader.load(instrument_id);
    if (!row.present) {
        return std::nullopt;
    }
    return std::move(row.record);
}

std::vector<InstrumentRecord> load_import_staging_rows(sqlite3* platform_db,
                                                       std::int64_t batch_id) {
    std::vector<InstrumentRecord> rows;
    if (platform_db == nullptr) {
        return rows;
    }
    const TableSchema& schema = instrument_import_staging_schema();
    // 列清单来自派生声明（禁止第二份列清单）：下标 0 是批次键，其余与合约表声明同序。
    std::string sql = "SELECT ";
    for (std::size_t i = 1; i < schema.columns.size(); ++i) {
        if (i > 1) {
            sql += ", ";
        }
        sql += quote_identifier(schema.columns[i].name);
    }
    sql += " FROM ";
    sql += quote_identifier(schema.name);
    sql += " WHERE ";
    sql += quote_identifier(schema.columns[0].name);
    sql += " = ? ORDER BY ";
    sql += quote_identifier(schema.columns[1].name);

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(platform_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(
            std::format("instrument import staging select prepare failed | error=\"{}\"",
                        sqlite3_errmsg(platform_db)));
    }
    if (sqlite3_bind_int64(stmt, 1, batch_id) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw std::runtime_error(
            std::format("instrument import staging batch id bind failed | error=\"{}\"",
                        sqlite3_errmsg(platform_db)));
    }
    const TableSchema& instruments = instruments_schema();
    while (true) {
        const int step = sqlite3_step(stmt);
        if (step == SQLITE_DONE) {
            break;
        }
        if (step != SQLITE_ROW) {
            const std::string message = sqlite3_errmsg(platform_db);
            sqlite3_finalize(stmt);
            throw std::runtime_error(
                std::format("instrument import staging select failed | error=\"{}\"", message));
        }
        InstrumentRecord record;
        for (std::size_t i = 0; i < instruments.columns.size(); ++i) {
            const RawCell cell = read_cell(stmt, static_cast<int>(i), instruments.columns[i].type);
            decode_instrument_cell(record, i, instruments.columns[i].type, cell);
        }
        rows.push_back(std::move(record));
    }
    sqlite3_finalize(stmt);
    return rows;
}

std::int32_t instrument_import_today_days() noexcept {
    const auto days =
        std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now().time_since_epoch());
    return static_cast<std::int32_t>(days.count());
}

InstrumentImportSummary plan_instrument_import(SQLite::Database& market_db,
                                               std::span<const InstrumentRecord> staged_rows,
                                               InstrumentImportMode mode,
                                               std::string_view provider_gateway,
                                               std::int32_t import_date_days) {
    return evaluate_staged_rows(market_db, staged_rows, mode, provider_gateway, import_date_days,
                                [](const RowEvaluation&) {});
}

InstrumentImportSummary apply_instrument_import(SQLite::Database& market_db,
                                                std::span<const InstrumentRecord> staged_rows,
                                                InstrumentImportMode mode,
                                                std::string_view provider_gateway,
                                                std::int32_t import_date_days) {
    sqlite3* handle = market_db.getHandle();
    begin_immediate(handle);
    bool committed = false;
    try {
        SQLite::Statement upsert(market_db, dbschema::build_upsert_sql(instruments_schema()));
        const InstrumentImportSummary summary = evaluate_staged_rows(
            market_db, staged_rows, mode, provider_gateway, import_date_days,
            [&upsert](const RowEvaluation& evaluation) {
                if (evaluation.action != RowEvaluation::Action::Insert &&
                    evaluation.action != RowEvaluation::Action::Update) {
                    return;
                }
                upsert.reset();
                upsert.clearBindings();
                if (!bind_instrument(upsert, evaluation.record, evaluation.gateway)) {
                    // 逐行判定已用同一份写端契约校验过：走到这里说明两份口径失配（实现错误），
                    // 不能静默跳过——那会让「计数说写了、库里没有」。
                    throw std::logic_error(std::format(
                        "instrument import bind rejected a validated row | instrument={}",
                        evaluation.record.instrument_id));
                }
                upsert.exec();
            });
        commit_transaction(handle);
        committed = true;
        return summary;
    } catch (...) {
        if (!committed) {
            rollback_quietly(handle);
        }
        throw;
    }
}

}  // namespace dztrader::marketstore
