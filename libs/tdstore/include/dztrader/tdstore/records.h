/**
 * @file records.h
 * @brief td 库规范记录 (后端无关 POD; 不含 SQL/后端痕迹)
 */
#ifndef DZTRADER_TDSTORE_RECORDS_H_
#define DZTRADER_TDSTORE_RECORDS_H_

#include <cstdint>
#include <string>

namespace dztrader::tdstore {

/// 合约信息 (instruments 表 schema v2, 15 列 / ADR 0071; 语义见帧契约 instrument §4)
///
/// 本记录是表列的**平台无关表示**：14 个字段与表列一一对应；`gateway`（写入来源 td 实例名）
/// 属于平台审计信息而非合约属性，由持久化写端按入参填入（`bind_instrument(..., gateway)`），
/// 故不在此结构里。写入前的表示层约定（由写端在编码时落实，见契约 §4.1）：
/// - A 类（不可缺失）：`instrument_id`/`exchange_id`/`product_class`/`contract_size`/
///   `step_size`/`price_tick`（写端另校验 `updated_at`/`gateway`）——
///   写端拿不到合法值时**拒绝整行**，不填占位值。
/// - B 类（哨兵）：`list_date`/`last_trade_date` 是 `DzDate` 距纪元天数，`0` = NA，
///   编码时落 `1900-01-01` / `9999-12-31` 文本哨兵（绝不落 `1970-01-01`）。
/// - C 类（不适用）：`instrument_name`/`product_id`/`underlying_id` 空串 = 不适用（编码为 NULL）；
///   `option_type` 用 `DzOptionType`（0 = 非期权，编码为 NULL）；`option_strike <= 0` = 不适用。
struct InstrumentRecord {
    std::string instrument_id;    ///< 平台唯一键 (PK); 命名空间规则见契约 §5
    std::string exchange_id;      ///< 平台注册表值
    std::string instrument_name;  ///< 合约名 UTF-8 (空 = NULL)
    std::string product_class;    ///< 17 值小写蛇形 (契约 §6)
    std::string product_id;       ///< 柜台原生 ProductID (空 = NULL; 不归一化)
    double contract_size = 0;     ///< 合约乘数 (>0; A 类)
    double step_size = 1;         ///< 1 平台单位的原生量 (>0; A 类)
    double price_tick = 0;        ///< 最小变动价位 (>0; A 类)
    int32_t list_date = 0;        ///< 上市日 (DzDate; 0=NA -> 哨兵 1900-01-01)
    int32_t last_trade_date = 0;  ///< 最后交易日 (DzDate; 0=NA -> 哨兵 9999-12-31)
    int32_t option_type = 0;      ///< DZ_OPTION_*; 0=非期权 (编码为 NULL)
    double option_strike = 0;     ///< 行权价 (<=0 = 不适用 -> NULL)
    std::string underlying_id;    ///< 标的 instrument_id; 仅期权 (空 = NULL)
    int64_t updated_at = 0;       ///< epoch ms (编码为 UTC ISO8601 文本; 每次 upsert 推进)
};

}  // namespace dztrader::tdstore

#endif  // DZTRADER_TDSTORE_RECORDS_H_
