/**
 * @file import_summary_json.h
 * @brief 导入判定 / 提交汇总 → 契约 rest §2.12.3 的 JSON 形状（唯一序列化实现）
 *
 * 汇总 `InstrumentImportSummary`（`instrument_import.h`）有两个消费面，两者必须输出**同一
 * 形状**的 JSON：
 *
 * - 数据提供商工具 `dzdp_gm commit` 的 stdout（#820）与预览（同一 `plan_instrument_import`）；
 * - dzweb 的 REST 预览 / 批次详情（#821）。
 *
 * 因此序列化只有这一份实现：各调用方各写一套字段名 / 省略规则，迟早会在「`field` 为空时
 * 省不省键」「计数用什么数字类型」这类细节上漂移。
 *
 * 同一文件承载**映射期跳过统计**（`batch.skipped`；#857）的序列化 / 解析：它是与摘要并列的
 * 另一个契约对象（五码闭合词表、无跳过时省略键），但消费面相同（CLI stdout + dzweb 落库 /
 * REST），放在一起才能保证「跳过」与「拒绝」两个词表不会被混用。
 *
 * ## 形状（键序即契约 rest §2.12.3 的声明序）
 *
 * ```
 * {"insert","fill","unchanged","reject",
 *  "fill_fields":[{"column","rows"}...],
 *  "reject_reasons":[{"code","field"?,"rows"}...],
 *  "rejects":[{"instrument_id","reason"}...]}
 * ```
 *
 * - `fill_fields` / `reject_reasons` / `rejects` **保持 summary 里的顺序**（预览原序，调用方
 *   不做二次排序）；
 * - `reject_reasons` 的 `code` 用 `instrument_import_reject_code_token()`（契约固定词表），
 *   `field` 为空串时**省略该键**（不是 `""`、不是 `null`）：契约 rest §2.12.3 把 `field` 定
 *   义为「可选，指明字段」，空字段组不指明字段；
 * - `rejects[]` 按契约 §2.12.3 的示例给 `{"instrument_id","reason"}`（`reason` 是可读文本，
 *   如 `invalid field: price_tick`）——契约只把机器码放在聚合的 `reject_reasons`，明细不给码；
 * - 四个计数用 `std::int64_t` 直接赋 `nlohmann::json`，不经 `int` 中转（30 万行级库的计数
 *   不能被 32 位截断）。
 *
 * @note 契约里的键序（`insert` 在前的声明序）在 `nlohmann::json` 的对象里不保留——它用
 *       `std::map` 存键，序列化按字母序。JSON 对象语义上无序，消费方必须按键取值，不得依赖
 *       序列化后的键顺序。字段**集合**与省略规则仍是契约形状。
 */
#ifndef DZTRADER_MARKETSTORE_IMPORT_SUMMARY_JSON_H_
#define DZTRADER_MARKETSTORE_IMPORT_SUMMARY_JSON_H_

#include <nlohmann/json.hpp>

#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>

#include <dztrader/marketstore/instrument_import.h>

namespace dztrader::marketstore {

/// 一次导入判定 / 提交汇总 → 契约 rest §2.12.3 preview/summary 形状的 JSON。
///
/// 形状（键集合）：`{"insert","fill","unchanged","reject",`
/// `"fill_fields":[{"column","rows"}...],`
/// `"reject_reasons":[{"code","field"?,"rows"}...],`
/// `"rejects":[{"instrument_id","reason"}...]}`
///
/// `reject_reasons.code` 用 `instrument_import_reject_code_token()`、`field` 为空时省略该键；
/// `rejects[].reason` 是可读文本（`<分类短语>: <field>`，契约 §2.12.3 的示例形状）；三个数组
/// 保持 `summary` 里的顺序；计数以 `std::int64_t` 直接赋值（不截断）。
///
/// @param summary 判定 / 提交汇总（纯数据；本函数不读库）
/// @return 契约形状的 JSON 对象（调用方负责 `dump()` / 落库）
[[nodiscard]] nlohmann::json instrument_import_summary_json(const InstrumentImportSummary& summary);

// ----------------------------------------------------------------------------
// 映射期跳过统计（契约 rest §2.12.3 的 `batch.skipped`；#857）
//
// 跳过 = **映射期未进暂存**（提供商行在映射阶段被剔除），与拒绝（进了暂存但落库被拒）是
// 两个事实、两个数字、两份词表。原因码是**独立固定词表**（五码闭合），与
// `instrument_import_reject_code_token()` 不共用；实现不得写入兜底 token 冒充原因。
//
// 序列化 / 解析只此一份：CLI 的 `fetch` stdout、dzweb 的落库与 REST 详情投影都走这里，
// 各写一份会在「无跳过时省不省键」「词表外 token 怎么处理」上静默漂移。
// ----------------------------------------------------------------------------

/// 跳过统计：原因码 → 行数（契约 rest §2.12.3 的 `batch.skipped` 对象）。
///
/// 键是 {@link import_skip_reason_tokens} 的五个原因码；值是该原因的行数（≥ 1 才有意义）。
using ImportSkipCounts = std::map<std::string, std::int64_t>;

/// `batch.skipped` 的原因码闭合词表（契约 rest §2.12.3，顺序即界面展开的固定顺序）。
[[nodiscard]] std::span<const std::string_view> import_skip_reason_tokens();

/// `token` 是否属于 `batch.skipped` 的闭合词表（词表外的旧兜底码 / 空串都返回 false）。
[[nodiscard]] bool is_import_skip_reason_token(std::string_view token);

/// 跳过统计 → 契约形状的 JSON 对象：只保留词表内原因且行数 ≥ 1 的项。
///
/// **空对象 = 无跳过**——调用方据此省略 `batch.skipped` 键（契约要求不写 `{}` / `null`）；
/// 这是「省略规则」的唯一判据，调用方不得自行判断 `counts.empty()`（词表外 / 0 行项也算
/// 无跳过）。
[[nodiscard]] nlohmann::json instrument_import_skipped_json(const ImportSkipCounts& counts);

/// JSON 值（CLI stdout 的 `skipped` / 库列解析后的对象）→ 跳过统计。
///
/// 非对象输入 = 无跳过；词表外键、非整数 / 非正行数一律丢弃（契约词表闭合，不猜测、不映射
/// 成兜底码）。
[[nodiscard]] ImportSkipCounts parse_instrument_import_skipped(const nlohmann::json& json);

/// 库列文本（`data_import_batches.skipped_json`）→ 跳过统计；空文本 / 非法 JSON = 无跳过。
[[nodiscard]] ImportSkipCounts instrument_import_skipped_from_text(std::string_view text);

/// 跳过统计 → 库列文本；无有效项 = 空串（调用方把空串写成 SQL NULL，而不是 `{}`）。
[[nodiscard]] std::string instrument_import_skipped_text(const ImportSkipCounts& counts);

}  // namespace dztrader::marketstore

#endif  // DZTRADER_MARKETSTORE_IMPORT_SUMMARY_JSON_H_
