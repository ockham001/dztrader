/**
 * @file import_staging_schema.h
 * @brief `platform.db` 的导入批次头 / 暂存行两张表声明（唯一真相源；#818）
 *
 * 归属：第三方合约导入的**暂存数据模型**。语义源是《帧契约：rest》§2.12（导入端点组、
 * 批次状态机、预览形状）、《帧契约：合约信息》§4（`instruments` 15 列）与
 * [ADR 0082](../../../../../docs/adr/0082-third-party-instrument-import-writer.md)
 * 决策 2（暂存落 `platform.db`，绝不碰 `market.db` 的 schema）与决策 3
 * （`dzweb` 写批次头与状态；暂存行由数据提供商工具子进程写）。
 *
 * ## 为什么声明在存储层
 *
 * 建表方是 `dzweb`（`apps/webui/db_init.cpp`），写入方是 数据提供商工具（#819/#820）与预览读端
 * （#821）。两侧必须共用同一份表名/列名/派生规则——否则「暂存表漂移」只会在跑起来之后
 * 才暴露。放本层而不是任一 app：`dzmarketstore` 已被 `dzweb` 链入，将来的 数据提供商工具 也必然
 * 链它（ADR 0082 决策 1），而反方向（存储层依赖 app）不可接受。
 *
 * ## 列定义纪律（ADR 0082 决策 2）
 *
 * - `data_import_batches`（批次头）是手工声明的小表（契约 rest §2.12.3 的 `batch` 形状）；
 * - `data_import_staging`（暂存行）的列**不得手写**：`instrument_import_staging_schema()`
 *   以 `instruments_schema()` 为唯一真相源逐列机械派生——列名/类型/列序与合约表完全一致，
 *   只放宽「非主键列的 NOT NULL 与 DEFAULT」：提供商可能根本没给某个字段，缺失必须在暂存
 *   里能表达为 NULL（A 类字段缺失由应用层拒行，而不是在建暂存表时把提供商行挡在外面）；
 * - 建表 DDL 一律由 `dbschema::build_table_ddl()` 从声明生成（`dzweb` 建库时调它，不写
 *   第二份 DDL 字符串）；
 * - 启动断言 `assert_import_staging_schema()`：把 `platform.db` 里**真实**的暂存表列集合与
 *   派生声明逐列比对，不一致时**明确失败**（防「合约表将来加列、已部署的暂存表漂移」——
 *   这是本设计唯一的可靠入口，静默继续会让导入写出缺列 / 多列的数据）。
 */
#ifndef DZTRADER_MARKETSTORE_IMPORT_STAGING_SCHEMA_H_
#define DZTRADER_MARKETSTORE_IMPORT_STAGING_SCHEMA_H_

#include <sqlite3.h>

#include <cstdint>
#include <string>
#include <string_view>

#include <dztrader/dbschema/table_schema.h>

namespace dztrader::marketstore {

/// 导入批次头表名（`platform.db`；契约 rest §2.12 的「批次头」）
inline constexpr std::string_view kImportBatchTable = "data_import_batches";

/// 导入暂存行表名（`platform.db`；契约 rest §2.12 的「暂存行」）
inline constexpr std::string_view kImportStagingTable = "data_import_staging";

/// 暂存行表的批次键列名（两表共用的 `batch_id`；主键 = `(batch_id, instrument_id)`）
inline constexpr std::string_view kImportBatchIdColumn = "batch_id";

/// 导入批次头一行（`platform.db` 的 `data_import_batches`；契约 rest §2.12.3 的 `batch` 子集）。
///
/// 语义定义与表声明同层（#821）：dzweb 的 REST 层与 `dzdp_*` 工具都按同一份 12 列读批次头，
/// 各写一份行结构会在加列 / 改列名时静默错位。时间与 JSON 列保持库里的原始文本——格式化 /
/// 解析归调用方（本层只做存取，不解释内容）。
struct ImportBatchRow {
    std::int64_t batch_id = 0;
    std::string provider;
    std::string status;
    std::string mode;
    std::string request_json;  ///< 创建时的请求参数（契约 §2.12.2 形状）
    std::string summary_json;  ///< 空 = NULL（只有 committed 有值）
    std::string failure_json;  ///< 空 = NULL（失败分类，见契约 §2.12.3）
    std::string created_at;
    std::string updated_at;
    std::string committed_at;  ///< 空 = NULL
    /// 映射期跳过统计（`{原因码: 行数}`；#857）；空 = NULL / 无跳过。
    ///
    /// JSON 的字段集合 / 词表校验归 `import_summary_json.h`，本层只存原始文本——REST 投影
    /// 与 CLI 读取都经那一份序列化实现。
    std::string skipped_json;
    /// 批次属主（创建时的 JWT 主体；#838）。空 = 库列 NULL = CLI 直接创建 / #838 之前的
    /// 遗留批次——这类批次对 REST 不可见、不可操作（契约 rest §2.12「批次属主与可见性」）。
    /// CLI 不判属主（受信运维路径），只有 dzweb 的批次端点做属主过滤。
    std::string created_by;
};

/// 导入批次头 / 暂存行时间列的**唯一格式**：UTC ISO8601 秒级（`YYYY-MM-DDTHH:MM:SSZ`）。
///
/// 实现委托 `instrument_format_utc_iso8601()`（合约 `updated_at` 与批次头时间列同一格式）；
/// 本函数只补「取当前时刻」这一步。CLI 的 `utc_now_iso8601()` 与 dzweb 的批次头 / 预览
/// `computed_at` 都调它——三处各写一份取时刻逻辑会在秒级格式上静默漂移（#821 收敛）。
[[nodiscard]] std::string import_utc_now_iso8601();

/// `platform.db` 不可用分类 → 契约 rest §2.12 的 503 `reason` 词表（`staging_unavailable` /
/// `store_unavailable` 共用同一组词）。取值只在此处定义一次：CLI 的 stderr 诊断、dzweb 的
/// REST 503 响应体都引用它，不在各端再写一份字面量。
inline constexpr const char* kImportStoreReasonNotFound = "not_found";
inline constexpr const char* kImportStoreReasonSchemaMismatch = "schema_mismatch";
inline constexpr const char* kImportStoreReasonOpenFailed = "open_failed";
inline constexpr const char* kImportStoreReasonBusy = "busy";

/// 批次头 `provider` 列 → 合约表 `gateway` 列取值（`dzdp_<provider>`；契约 instrument §4.1/§4.2）。
///
/// 这是一个推导而不是常量表：CLI 的 `commit` 用本进程提供商、`gc` 按批次头 provider 推导，
/// dzweb 的预览按批次头 provider 推导。取值只在此处定义一次（CLI 的
/// `provider_gateway_for()` 与 dzweb 的预览共用），各写一份 `"dzdp_" + provider` 会在
/// 前缀调整时静默分裂。
[[nodiscard]] inline std::string import_provider_gateway(std::string_view provider_id) {
    std::string gateway("dzdp_");
    gateway.append(provider_id);
    return gateway;
}

/// 批次头表声明：`batch_id` 自增主键 + 提供商 + 状态 + 模式 + 请求参数 + 汇总 / 失败 +
/// 三个时间戳 + 映射期跳过统计（#857）+ 批次属主（#838）。状态与模式的取值域由契约 rest
/// §2.12 固定，本层不做 DB `CHECK`（写端校验）。
[[nodiscard]] const dbschema::TableSchema& instrument_import_batch_schema();

/// 旧库迁移：按 {@link instrument_import_batch_schema} 给物理 `data_import_batches` 补齐缺失的
/// **可空**列（`ALTER TABLE ... ADD COLUMN`；只加不删，不改既有列）。
///
/// 为什么要这一层：`CREATE TABLE IF NOT EXISTS` 不会给已存在的旧表加列，而 `skipped_json`
/// （#857）/ `created_by`（#838）是后加的——dzweb（`db_init.cpp`）与 CLI（`StagingStore::open`
/// / `open_existing`）都在建表后调本函数，否则旧库上的批次读写会静默落到「no such column」。
/// 迁移规则由声明机械派生，不在这里写第二份列清单；声明新增可空列时自动跟上。
///
/// 调用方先跑建表 DDL；表不存在或读不到时返回差异描述（明确失败，不静默 no-op——否则
/// 后续批次读写会落到「no such column」）。缺不可空列无法用 `ALTER TABLE` 安全补齐（需要
/// DEFAULT），同样返回差异描述。
///
/// @param platform_db 已打开的 `platform.db` 连接
/// @return 空串 = 成功 / 无需迁移；否则为可直接放进异常消息的差异描述
[[nodiscard]] std::string migrate_import_batch_schema(sqlite3* platform_db);

/// 暂存行表声明：`batch_id` + 从 `instruments_schema()` 机械派生的 15 列，主键
/// `(batch_id, instrument_id)`。**列清单不手写**，派生规则见本文件头。
[[nodiscard]] const dbschema::TableSchema& instrument_import_staging_schema();

/// 声明派生一致性校验：暂存表声明里「来自合约表」的列集合（名称/类型/列序）必须与
/// `instruments_schema()` 逐列一致。
///
/// @return 空串 = 一致；否则为可直接放进异常消息的差异描述（缺列/多列/类型不符/列序不符）
[[nodiscard]] std::string find_import_staging_derivation_mismatch();

/// 物理库形态校验：`platform.db` 里的 `data_import_staging` 真实列集合（`PRAGMA table_info`）
/// 必须与 `instrument_import_staging_schema()` 逐列一致（名称/类型/NOT NULL/主键/列序）。
///
/// @param platform_db 已打开的 `platform.db` 连接（调用方保证已建表）
/// @return 空串 = 一致；否则为可直接放进异常消息的差异描述
[[nodiscard]] std::string find_import_staging_schema_mismatch(sqlite3* platform_db);

/// 启动断言（`dzweb` 建库后调用）：先跑声明派生一致性，再跑物理库形态校验；任一不一致抛
/// `std::runtime_error`——**明确失败，不静默继续**（ADR 0082 决策 2）。
///
/// @throws std::runtime_error 暂存表与合约表声明漂移
void assert_import_staging_schema(sqlite3* platform_db);

}  // namespace dztrader::marketstore

#endif  // DZTRADER_MARKETSTORE_IMPORT_STAGING_SCHEMA_H_
