/**
 * @file product_id.h
 * @brief 从合约标识重建柜台原生 `product_id` 的纯函数规则（#815；《帧契约：合约信息》§5.2）
 *
 * 归属：`product_id` 是**编码约定**而不是某家数据提供商的私有逻辑，所以与写端契约校验同放
 * 存储层（`instruments.h` 旁边）——将来第二家提供商写同一份合约字典时复用这一份规则，避免
 * 「拒绝原因与编码规则各一套」写出形状不同的行（ADR 0073 决策 1）。
 *
 * 本文件只做**重建**：不读库、不写库、无全局状态、不依赖任何 API 帧。输入是
 * `(instrument_id, exchange_id, product_class)`，输出是柜台原生 `product_id`，或者
 * 「为什么不能重建」的原因短码（枚举式，无空格，可直接进 `reason=` 日志）。
 *
 * ## 规则来源与正确性判据
 * 规则不是口头归纳出来的：以现网 CTP 原生数据（`instruments.product_id`）为 oracle 做**全量
 * 参数化回归**，逐行零不匹配（`tests/product_id_test.cpp` + 入库 fixture
 * `tests/data/instruments_product_id_oracle.csv`，由 `scripts/export_product_id_oracle.py`
 * 机械导出）。将来交易所改编码格式时重新导出 fixture 会让回归立刻失败——**规则调整以该回归
 * 为准，不以样例归纳为准**（《帧契约：合约信息》§5.2）。
 *
 * ## 覆盖的编码族（全部有真实数据实证；`L` = 标识开头的连续字母段 = 品种字母）
 * | 品类 | 交易所 | 标识形态（`L` 之后） | 重建值 |
 * |------|--------|----------------------|--------|
 * | `futures` | 全部国内期货所 | 月份数字（3 或 4 位，规范化前后均可） | `L` |
 * | `futures` | DCE（实测） | 月份数字 + `F` 后缀（`v2702F`） | `L + "_f"` |
 * | `tas` | INE（实测） | 月份数字 + `TAS` 后缀（`sc2701TAS`） | `L + "_tas"` |
 * | `option` | CFFEX | `月份-C-行权价`（如 `MO2612-C-9400`） | `L`（**无**后缀） |
 * | `option` | CZCE | 月份 +（可选变体字母）+ `C`/`P` + 行权价（`SR707C6100` / `CF703MSP14600`） |
 * `L + "C"`（看涨）/ `L + "P"`（看跌） | | `option` | DCE / GFEX |
 * `月份-（变体-）C/P-行权价`（`c2703-MS-C-2080`） | `L + "_o"` | | `option` | SHFE / INE |
 * `月份C/P行权价`（`cu2702C86000`） | `L + "_o"` |
 *
 * `spread` / `unknown` 按契约**显式排除**（提供商不支持套利/组合与 EFP 场外登记，这两类不出现在
 * 第三方导入范围里），返回 `excluded_product_class` 而**不是**失败：它们与「写错规则导致解析
 * 不出」必须可区分。看涨/看跌标记对 CZCE 从标识自身解析（`option_type` 列不参与本函数——契约
 * §5.2 约定的输入只有三元组）；回归里用库内 `option_type` 列做独立交叉核对。
 */
#ifndef DZTRADER_MARKETSTORE_PRODUCT_ID_H_
#define DZTRADER_MARKETSTORE_PRODUCT_ID_H_

#include <string>
#include <string_view>

namespace dztrader::marketstore {

/// 重建成功与否的可判定结果。
///
/// 不变式：`reason == nullptr` ⇔ `product_id` 非空（成功）；`reason != nullptr` 时
/// `product_id` 必为空——调用方不得把「空值」当成功，也不得静默跳过失败行。
struct ProductIdDerivation {
    std::string product_id;        ///< 重建的柜台原生 product_id（成功时非空）
    const char* reason = nullptr;  ///< nullptr = 成功；否则为下面的原因短码
};

/// 失败原因短码（`ProductIdDerivation::reason` 的取值，判定优先级即下列顺序）：
///
/// - `empty_instrument_id`：`instrument_id` 为空；
/// - `unsupported_exchange`：`exchange_id` 未登记或不是国内期货交易所（规则只有国内期货所的
///   实测依据；未登记 fail-closed，不猜）；
/// - `excluded_product_class`：品类按契约不参与重建（`spread` / `unknown`，**正常排除**）；
/// - `unsupported_product_class`：字典内其它品类（`equity` / `index` 等）——国内期货所上不应
///   出现，属调用方给错输入；
/// - `unrecognized_instrument_id`：标识形态不在已知编码族内（含未知后缀、缺看涨/看跌标记、
///   缺行权价、带命名空间后缀等）。**新编码形态必须显式落在这里**，不得被宽松规则猜成某个
///   值——回归失败 + 本短码是补规则的唯一入口。
[[nodiscard]] ProductIdDerivation derive_product_id(std::string_view instrument_id,
                                                    std::string_view exchange_id,
                                                    std::string_view product_class);

}  // namespace dztrader::marketstore

#endif  // DZTRADER_MARKETSTORE_PRODUCT_ID_H_
