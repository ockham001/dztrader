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

}  // namespace dztrader::marketstore

#endif  // DZTRADER_MARKETSTORE_IMPORT_SUMMARY_JSON_H_
