/**
 * @file import_summary_json.cpp
 * @brief 导入汇总 → 契约 rest §2.12.3 JSON 形状的实现（唯一序列化点）
 *
 * 逐字段显式赋值而不是依赖 initializer-list 的隐式形状推断：`{{"column", value}}` 这类
 * 写法在 nlohmann 里会按元素类型推断 object / array，字段名拼错或类型变化时可能静默变成
 * 另一种形状；本函数是契约形状的唯一序列化点，宁可多几行也要每次都是 JSON object。
 */
#include <dztrader/marketstore/import_summary_json.h>

#include <string>
#include <utility>

namespace dztrader::marketstore {

namespace {

/// 拒绝分类 / 拒绝明细共用的 `code`（+ 可选 `field`）填充：`field` 非空才写键。
void fill_reject_code_fields(nlohmann::json& target,
                             InstrumentImportRejectCode code,
                             const std::string& field) {
    target["code"] = instrument_import_reject_code_token(code);
    if (!field.empty()) {
        target["field"] = field;
    }
}

}  // namespace

nlohmann::json instrument_import_summary_json(const InstrumentImportSummary& summary) {
    nlohmann::json out = nlohmann::json::object();
    // 四个终态计数：std::int64_t 直接赋值，不经 int 中转（防 32 位截断）。
    out["insert"] = summary.counts.insert;
    out["fill"] = summary.counts.fill;
    out["unchanged"] = summary.counts.unchanged;
    out["reject"] = summary.counts.reject;

    nlohmann::json fill_fields = nlohmann::json::array();
    for (const InstrumentImportColumnCount& field : summary.fill_fields) {
        nlohmann::json item = nlohmann::json::object();
        item["column"] = field.column;
        item["rows"] = field.rows;
        fill_fields.push_back(std::move(item));
    }
    out["fill_fields"] = std::move(fill_fields);

    nlohmann::json reject_reasons = nlohmann::json::array();
    for (const InstrumentImportRejectGroup& group : summary.reject_reasons) {
        nlohmann::json item = nlohmann::json::object();
        fill_reject_code_fields(item, group.code, group.field);
        item["rows"] = group.rows;
        reject_reasons.push_back(std::move(item));
    }
    out["reject_reasons"] = std::move(reject_reasons);

    nlohmann::json rejects = nlohmann::json::array();
    for (const InstrumentImportReject& reject : summary.rejects) {
        nlohmann::json item = nlohmann::json::object();
        item["instrument_id"] = reject.instrument_id;
        fill_reject_code_fields(item, reject.code, reject.field);
        rejects.push_back(std::move(item));
    }
    out["rejects"] = std::move(rejects);
    return out;
}

}  // namespace dztrader::marketstore
