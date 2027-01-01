/**
 * @file czce_instrument_id.h
 * @brief 郑商所三位月份编码规范化的**唯一实现**（《帧契约：合约信息》§5.1；#818）
 *
 * 规则（契约 §5.1 的三条不变式，实现逐条对应）：
 * 1. **只改已到期且到期年 ≤ 2025 的合约**：`exchange_id == "CZCE"`、`last_trade_date` 严格早于
 *    导入执行日、到期年 ≤ 冻结窗口上限（`kCzceRewriteMaxYear`）。2026 年及以后到期的合约
 *    可能已以三位 ID 存在于表内，改写会让同一合约出现两行；在市合约的 `instrument_id` 逐字节
 *    直通下单报文，改写会让单子打到不存在的合约——**这不是风格要求，是防实盘下错合约**。
 * 2. **年份取 `last_trade_date`（到期年）**，不取 `list_date`：`YY` = 到期年后两位，月份取
 *    三位编码里的两位月份（`01`–`12`）。`MA601`（2016-01-14 到期）→ `MA1601`。
 * 3. **期权级联**：期权的「已到期」判定看**标的**而非期权自身；标的被改写 → `instrument_id`
 *    的月份段与 `underlying_id` 两处一起改；标的未改写 → 两处都不改。标的判定来源由调用方
 *    按优先级解析（同批暂存标的 → 库内现有标的 → 都没有则本函数回 `underlying_unresolved`）。
 *    变体段不参与改写（`CF703MSP14600` → `CF1703MSP14600`，`underlying_id` `CF703` →
 *    `CF1703`）。
 *
 * 归属：ADR 0082 决策 1 要求「写端校验 / `product_id` 重建 / 郑商所规范化」三份规则只有
 * 一份实现，都在 `marketstore`。本函数只做**纯判定与改写**（不读库）：标的的最后交易日由
 * 调用方解析后传入，因此 数据提供商工具 取数（#819）与提交 / 预览（#820/#821）可以复用同一份规则。
 */
#ifndef DZTRADER_MARKETSTORE_CZCE_INSTRUMENT_ID_H_
#define DZTRADER_MARKETSTORE_CZCE_INSTRUMENT_ID_H_

#include <cstdint>
#include <optional>
#include <string>

#include <dztrader/marketstore/instruments.h>

namespace dztrader::marketstore {

/// 冻结窗口上限（契约 §5.1 第 1 条的「到期年 ≤ 2025」）：
/// 三位月份编码的改写只覆盖到期年不晚于该常量的合约。平台连续运行跨越一个十年回绕点之前
/// 必须重新评估此窗口（契约 §5.1「已知边界」），届时只改这一处 + 契约。
inline constexpr int32_t kCzceRewriteMaxYear = 2025;

/// 单行规范化的判定结果。
struct CzceIdNormalization {
    /// 规范化后的 `instrument_id`（未改写 = 输入的 `instrument_id` 原值）
    std::string instrument_id;
    /// 规范化后的 `underlying_id`（未改写 = 输入的 `underlying_id` 原值；非期权 = 空串/原值）
    std::string underlying_id;
    /// 是否发生了改写（`instrument_id` 或 `underlying_id` 有变化）
    bool rewritten = false;
    /// nullptr = 该行可接受；否则为拒绝原因短码（契约 rest §2.12.3 词表）：
    /// `underlying_unresolved`（期权标的不可判定）/ `date_unresolvable`（到期年推不出）
    const char* reject_reason = nullptr;
};

/// 按契约 §5.1 判定并改写一行合约标识（纯函数；不读库、不写库）。
///
/// 判定顺序：非 CZCE / 形态不是三位月份编码 → 原样返回（不可接受性不在这里断言，交给写端
/// 契约校验）；CZCE 三位编码期货 → 用自身 `last_trade_date` 判定；CZCE 三位编码期权 →
/// 用标的的最后交易日判定（见下）。到期但到期年 > `kCzceRewriteMaxYear` → 不改写、接受。
///
/// @param record 待判定行（`option_type != 0` 即期权；`last_trade_date` 为 `dztrader::Date` 天数）
/// @param underlying_last_trade_date 期权标的的最后交易日（`dztrader::Date` 天数）：
///        - `std::nullopt` = 标的不可判定（同批暂存与库内都没有）→ `underlying_unresolved`；
///        - `<= 0` = 标的行存在但最后交易日缺失 → `date_unresolvable`（不得用期权自身日期兜底）；
///        - 期货 / 非期权忽略本参数。
/// @param import_date_days 导入执行日（`dztrader::Date` 天数）：到期判定为
///        `last_trade_date` **严格早于**该日。
[[nodiscard]] CzceIdNormalization normalize_czce_instrument_id(
    const InstrumentRecord& record,
    std::optional<int32_t> underlying_last_trade_date,
    int32_t import_date_days);

}  // namespace dztrader::marketstore

#endif  // DZTRADER_MARKETSTORE_CZCE_INSTRUMENT_ID_H_
