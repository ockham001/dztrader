/**
 * @file td_instrument_query.h
 * @brief 合约记录 <-> `db::Row` 编解码 + instruments 查询/写入实现
 *
 * SDK 私有（不在 `strategy_api_headers` 的公开 include 面内）：把
 * `marketstore::InstrumentRecord`（平台声明，`libs/marketstore/include/dztrader/marketstore/
 * instruments.h`；#646 起合约字典归行情存储层）编解码到 SDK 私有 DB 层的 `db::Row`，并按列
 * 投影查询。列名/列序单源来自行情库的表声明（经 `td_schema.h` 投影）：**查询与投影路径不
 * 持有列清单**；`make_instrument_row` 是唯一按声明序的位置编码（既有实现），其列序由
 * `MakeInstrumentRowMatchesSchemaOrder` 锁定。
 *
 * 编码的表示层约定与行情存储层的写端 `bind_instrument` 同口径（帧契约 instrument §4.1）：
 * A 类缺失值由调用方保证合法、B 类 NA 落文本哨兵、C 类空串/`<=0` 落 NULL、
 * `option_type` 由 `dztrader::OptionType` 编码为 `call`/`put`、`updated_at` 编码为 UTC ISO8601。
 * **日期与哨兵编码一律调 marketstore 公开面**（`instrument_format_list_date_text` /
 * `instrument_format_last_trade_date_text` / `instrument_format_utc_iso8601`）：本文件不持有
 * 哨兵字面量、不另写日期格式化（#837 收口，ADR 0071 的「写路径共享化」待办已了结）。
 * 期权三列仍在本文件处理，因为 `db::Row` 要的是「非期权 -> NULL」而写端的
 * `instrument_option_type_token()` 给的是空串，两者语义不同（NULL 与空串在列约束上不可互换）。
 */
#ifndef DZTRADER_STRATEGY_API_TD_INSTRUMENT_QUERY_H_
#define DZTRADER_STRATEGY_API_TD_INSTRUMENT_QUERY_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <dztrader/db/database.h>
#include <dztrader/marketstore/instruments.h>
#include <dztrader/structs.h>

namespace dztrader::strategy_api_internal {

/// NULL 值
[[nodiscard]] dztrader::db::Value null_value();

/// 字符串字段（char 数组 -> std::string，显式避免 const char* -> bool 误选）
[[nodiscard]] dztrader::db::Value to_value(std::string_view text);
[[nodiscard]] dztrader::db::Value to_value(int32_t value);
[[nodiscard]] dztrader::db::Value to_value(int64_t value);
[[nodiscard]] dztrader::db::Value to_value(double value);
[[nodiscard]] dztrader::db::Value to_value(char value);  ///< 枚举字符 -> int64 字符码（保持现状）

/// 按 schema 声明序把一个合约记录编成一 `db::Row`（`gateway` = 写入来源 td 实例名）。
[[nodiscard]] db::Row make_instrument_row(const marketstore::InstrumentRecord& record,
                                          std::string_view gateway);

void upsert_instruments(dztrader::db::Session& session,
                        std::span<const marketstore::InstrumentRecord> records,
                        std::string_view gateway);

/// 按列投影查询（列序 = `fields` 请求序；空 = schema 全列，声明序）
dztrader::db::QueryResult query_instruments(dztrader::db::Session& session,
                                            std::string_view instrument_id,
                                            std::span<const std::string> fields);

/// dz_db_query_instruments fields 为空时返回的承诺列 (契约 instrument §7, 声明序共 14 列；
/// `gateway` 是平台内部列，不承诺)。C 边界显式传承诺列, 保持结果列序/列名与声明一致。
[[nodiscard]] const std::vector<std::string>& instrument_promised_fields();

}  // namespace dztrader::strategy_api_internal

#endif  // DZTRADER_STRATEGY_API_TD_INSTRUMENT_QUERY_H_
