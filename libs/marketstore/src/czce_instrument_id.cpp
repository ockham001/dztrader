/**
 * @file czce_instrument_id.cpp
 * @brief 郑商所三位月份编码规范化的唯一实现（《帧契约：合约信息》§5.1；#818）
 *
 * 规则逐条对应契约 §5.1 的三条不变式：
 * 1. **只改已到期、且到期年在冻结窗口内的合约**：解析出的形态必须是「品种字母 + 三位数字 +
 *    剩余段」（期货要求剩余段为空、期权要求剩余段非空 = 变体标记）；`last_trade_date` 严格
 *    早于导入执行日、并且到期年 ≤ `kCzceRewriteMaxYear`（2025）。2026 年及以后到期的合约
 *    可能已以三位 ID 在表内，改写会让同一合约出现两行；在市合约的 `instrument_id` 逐字节
 *    直通下单报文，改写会让单子打到不存在的合约——这里不是风格要求，是防实盘下错合约。
 * 2. **年份取 `last_trade_date`（到期年），不取 `list_date`**：`YY` = 到期年后两位，月份取
 *    三位编码里的两位月份（第 2、3 位字符，必须在 `01`–`12`）。
 * 3. **期权级联**：期权的「已到期」判定看**标的**而非期权自身；标的被改写 → `instrument_id`
 *    的月份段与 `underlying_id` 两处一起改成同一规范化值，标的未改写 → 两处都不改。
 *    变体段不参与改写（`CF703MSP14600` → `CF1703MSP14600`）。
 *
 * 本函数是**纯判定与改写**：不读库、不写库、不写日志（拒绝原因以短码回传给调用方，
 * 由导入应用层计入拒绝并落日志）。标的的最后交易日由调用方按契约 §5.1 第 3 条的来源优先级
 * （同批暂存 → 库内现有）解析后传入，因此数据提供商工具取数（#819）与提交 / 预览
 * （#820/#821）复用同一份规则（ADR 0082 决策 1）。
 *
 * 哨兵与空值语义统一走 `instruments_internal`（与写端编码 / 导入应用共用一份实现，
 * 不另写第三套）：日期列在库里是 TEXT 哨兵、`InstrumentRecord` 里是 `dztrader::Date` 天数。
 */
#include <dztrader/marketstore/czce_instrument_id.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <dztrader/date_time/date.h>  // Date（从 dztrader::Date 天数取到期年）

#include "instruments_internal.h"  // is_empty_date_days / kLastTradeDateNaDays / kNotDelistedNaDays

namespace dztrader::marketstore {

namespace {

/// 三位月份编码的形态解析结果（契约 §5.1：`YMM` = 1 位年份 + 2 位月份）。
struct ThreeDigitForm {
    std::string_view letters;  ///< 品种字母段（大写字母，≥1 位）
    std::string_view month;    ///< 三位数字里的第 2、3 位（两位月份）
    std::string_view suffix;   ///< 数字之后的剩余段（期货为空；期权为变体标记）
};

constexpr bool is_upper_alpha(char ch) noexcept { return ch >= 'A' && ch <= 'Z'; }

constexpr bool is_ascii_digit(char ch) noexcept { return ch >= '0' && ch <= '9'; }

/// 解析「品种字母 + 三位数字 + 剩余段」形态；不是该形态返回 `std::nullopt`。
///
/// 形态门槛严格按契约 §5.1 第 1 条：数字位数**恰好三位**才算三位月份编码。四位是已规范化
/// 形态、其它位数是无编号形态、含空格 / `&` 的套利串在数字段处就断开——这些一律不匹配，
/// 由调用方原样返回（不可接受性不在这里断言，交给写端契约校验）。
///
/// 期货 / 期权对剩余段的额外要求（空 / 非空）由调用方分别校验：同一个解析结果要同时服务
/// 「三位编码期货」与「三位编码期权 + 变体段」两种形状。
std::optional<ThreeDigitForm> parse_three_digit_form(std::string_view instrument_id) noexcept {
    std::size_t letters_end = 0;
    while (letters_end < instrument_id.size() && is_upper_alpha(instrument_id[letters_end])) {
        ++letters_end;
    }
    if (letters_end == 0) {
        return std::nullopt;
    }
    const std::size_t digits_begin = letters_end;
    std::size_t digits_end = digits_begin;
    while (digits_end < instrument_id.size() && is_ascii_digit(instrument_id[digits_end])) {
        ++digits_end;
    }
    if (digits_end - digits_begin != 3) {
        return std::nullopt;
    }
    return ThreeDigitForm{instrument_id.substr(0, letters_end),
                          instrument_id.substr(digits_begin + 1, 2),
                          instrument_id.substr(digits_end)};
}

/// 已是四位月份编码形态（品种字母 + 四位数字、无剩余段）。
///
/// 用途仅限期权标的：标的行可能已被先前一次导入规范化成四位 ID（契约 §5.1 第 3 条的第 ②
/// 类来源——库内现有标的行）。它已经是目标形态，不需要再改。
bool is_four_digit_form(std::string_view instrument_id) noexcept {
    std::size_t letters_end = 0;
    while (letters_end < instrument_id.size() && is_upper_alpha(instrument_id[letters_end])) {
        ++letters_end;
    }
    if (letters_end == 0) {
        return false;
    }
    const std::size_t digits_begin = letters_end;
    std::size_t digits_end = digits_begin;
    while (digits_end < instrument_id.size() && is_ascii_digit(instrument_id[digits_end])) {
        ++digits_end;
    }
    return digits_end - digits_begin == 4 && digits_end == instrument_id.size();
}

/// 三位月份编码 -> 四位月份编码：品种字母 + 到期年后两位 + 两位月份 + 剩余段。
///
/// 契约 §5.1 第 2 条：`YY` 取 `last_trade_date` 的年份后两位（不取 `list_date`），月份取
/// 编码里的两位月份。月份数值不在 `01`–`12` 时返回 `std::nullopt`——**fail-closed，不猜**：
/// 非法月份既推不出规范化 ID，也说明该行的到期月不可解析（调用方按 `date_unresolvable`
/// 拒绝）。三位 -> 四位必然改变字符串长度，因此本函数成功即代表该字段发生了改写。
std::optional<std::string> rewrite_three_digit_id(const ThreeDigitForm& form,
                                                  std::int32_t expiry_year) {
    const int month_value = (form.month[0] - '0') * 10 + (form.month[1] - '0');
    if (month_value < 1 || month_value > 12) {
        return std::nullopt;
    }
    const std::int32_t year_in_century = expiry_year % 100;
    std::string rewritten;
    rewritten.reserve(form.letters.size() + 2 + form.month.size() + form.suffix.size());
    rewritten.append(form.letters);
    rewritten.push_back(static_cast<char>('0' + year_in_century / 10));
    rewritten.push_back(static_cast<char>('0' + year_in_century % 10));
    rewritten.append(form.month);
    rewritten.append(form.suffix);
    return rewritten;
}

/// 到期判定的三种结果（契约 §5.1 第 1 条的改写条件 + 哨兵 / 冻结窗口边界）。
enum class ExpiryVerdict : std::uint8_t {
    Rewrite,       ///< 已到期且到期年 ≤ `kCzceRewriteMaxYear`：应改写
    Keep,          ///< 未到期 / 到期年超出冻结窗口 / 无最后交易日：不改写、接受
    Unresolvable,  ///< 到期年推不出（零日期 / `1900-01-01` 错列哨兵）：按 `date_unresolvable` 拒绝
};

/// 到期判定结果；`verdict == Rewrite` 时 `expiry_year` 有效。
struct ExpiryCheck {
    ExpiryVerdict verdict = ExpiryVerdict::Keep;
    std::int32_t expiry_year = 0;
};

/// 按契约 §5.1 第 1 条判定「已到期 + 冻结窗口」，并给出改写用的到期年。
///
/// @param last_trade_date 参与判定的最后交易日（期货 = 自身；期权 = 标的，由调用方解析）
/// @param import_date_days 导入执行日（`dztrader::Date` 天数；「已到期」= 严格早于该日）
ExpiryCheck check_expiry(std::int32_t last_trade_date, std::int32_t import_date_days) noexcept {
    // 两个「无到期日 / 未退市」哨兵都不算「已到期」，必不改写、原样接受：`9999-12-31` 是
    // 平台 B 类「无限制」哨兵（契约 §4.1），`2038-01-01` 是提供商侧的「未退市」哨兵
    // （契约 §4.2）。契约 §5.1 第 1 条的改写条件要求 `last_trade_date` **严格早于**导入执行日
    // ——远期哨兵不满足该条件，因此按「未到期」处理，而不是按「到期年推不出」拒行（否则
    // 所有以未退市哨兵上报的在市合约都会被整批拒掉）。这条必须排在 is_empty_date_days()
    // 之前——`is_empty_date_days()` 把它们一并视为「空」（补缺语义），归一化语义要区分
    // 「已知无到期日」与「日期缺失」。
    if (last_trade_date == instruments_internal::kLastTradeDateNaDays ||
        last_trade_date == instruments_internal::kNotDelistedNaDays) {
        return {};
    }
    // 零日期 / `1900-01-01`（错列在最后交易日上的上市日哨兵）= 日期缺失 / 不可解析：
    // 到期年推不出 → 该行拒绝（fail-closed）。不得用 list_date、期权自身日期或别的日期兜底
    // （契约 §5.1 第 2、3 条）。
    if (instruments_internal::is_empty_date_days(last_trade_date)) {
        return {ExpiryVerdict::Unresolvable, 0};
    }
    // 契约 §5.1 第 1 条：`last_trade_date` **严格早于**导入执行日才算已到期（相等 = 未到期）。
    if (last_trade_date >= import_date_days) {
        return {};
    }
    const std::int32_t expiry_year = dztrader::Date{last_trade_date}.year();
    // 冻结窗口（契约 §5.1 第 1 条末款 + 「已知边界」）：2026 年及以后到期的合约可能已以三位
    // ID 存在于表内，改写会造成同一合约两行 / 下单打到不存在的合约。窗口上限只在本函数的
    // `kCzceRewriteMaxYear` 与契约两处维护。
    if (expiry_year > kCzceRewriteMaxYear) {
        return {};
    }
    return {ExpiryVerdict::Rewrite, expiry_year};
}

/// 原样返回（不改写、接受）：非 CZCE / 形态不是三位编码 / 未到期 / 冻结窗口。
CzceIdNormalization keep_as_is(const InstrumentRecord& record) {
    return CzceIdNormalization{record.instrument_id, record.underlying_id, false, nullptr};
}

/// 原样返回并按原因短码拒绝：拒绝行不写库，保留原值让调用方原样回显 / 记日志。
CzceIdNormalization reject(const InstrumentRecord& record, const char* reason) {
    return CzceIdNormalization{record.instrument_id, record.underlying_id, false, reason};
}

}  // namespace

CzceIdNormalization normalize_czce_instrument_id(
    const InstrumentRecord& record,
    std::optional<std::int32_t> underlying_last_trade_date,
    std::int32_t import_date_days) {
    // 契约 §5.1：规范化只作用于郑商所标识；其它交易所（含未登记交易所）原样返回。
    if (record.exchange_id != "CZCE") {
        return keep_as_is(record);
    }

    const std::optional<ThreeDigitForm> form = parse_three_digit_form(record.instrument_id);
    const bool is_option = record.option_type != 0;
    if (!form) {
        return keep_as_is(record);
    }
    // 三位月份编码的形状门槛（契约 §5.1 第 1 条期货 / 第 3 条期权）：期货的剩余段必须为空
    // （`MA601`）；期权的剩余段是变体标记、必须非空（`SR707C6100` / `CF703MSP14600`）。
    // 不满足即「形态不是三位月份编码」→ 原样返回，交给写端契约校验决定可接受性。
    if (is_option ? form->suffix.empty() : !form->suffix.empty()) {
        return keep_as_is(record);
    }

    if (!is_option) {
        // 期货：到期判定用自身 `last_trade_date`（契约 §5.1 第 1、2 条）。
        const ExpiryCheck check = check_expiry(record.last_trade_date, import_date_days);
        if (check.verdict == ExpiryVerdict::Unresolvable) {
            return reject(record, "date_unresolvable");
        }
        if (check.verdict == ExpiryVerdict::Keep) {
            return keep_as_is(record);
        }
        const std::optional<std::string> rewritten =
            rewrite_three_digit_id(*form, check.expiry_year);
        if (!rewritten.has_value()) {
            return reject(record, "date_unresolvable");
        }
        return CzceIdNormalization{*rewritten, record.underlying_id, true, nullptr};
    }

    // 期权：契约 §5.1 第 3 条「期权的已到期判定看标的而非期权自身」。标的最后交易日的
    // 解析来源（同批暂存 → 库内现有）归调用方；两种来源都没有 = 标的不可判定，整行拒绝，
    // 不得用期权自身日期兜底。
    if (record.underlying_id.empty()) {
        return reject(record, "underlying_unresolved");
    }
    if (!underlying_last_trade_date.has_value()) {
        return reject(record, "underlying_unresolved");
    }
    const ExpiryCheck check = check_expiry(*underlying_last_trade_date, import_date_days);
    if (check.verdict == ExpiryVerdict::Unresolvable) {
        return reject(record, "date_unresolvable");
    }
    if (check.verdict == ExpiryVerdict::Keep) {
        // 标的未改写 → `instrument_id` 的月份段与 `underlying_id` 两处都不改；即使期权 ID
        // 是三位形态、即使期权自身 `last_trade_date` 已到期，也不级联。
        return keep_as_is(record);
    }

    // 标的被改写：两处一起改成同一规范化值（契约 §5.1 第 3 条）。标的自身也必须是三位编码
    // 期货形态，才能用同一个到期年推出它的规范化 ID；已是四位（先前导入已规范化）则保持
    // 原值。既非三位也非四位（形态不可判定）时无法保证「两处同源同值」，fail-closed 拒绝。
    std::string normalized_underlying;
    const std::optional<ThreeDigitForm> underlying_form =
        parse_three_digit_form(record.underlying_id);
    if (underlying_form.has_value() && underlying_form->suffix.empty()) {
        const std::optional<std::string> rewritten_underlying =
            rewrite_three_digit_id(*underlying_form, check.expiry_year);
        if (!rewritten_underlying.has_value()) {
            return reject(record, "date_unresolvable");
        }
        normalized_underlying = *rewritten_underlying;
    } else if (is_four_digit_form(record.underlying_id)) {
        normalized_underlying = record.underlying_id;
    } else {
        return reject(record, "underlying_unresolved");
    }

    // 期权 ID 的月份段同样按契约 §5.1 第 2 条改写，变体段（`C6100` / `MSP14600`）原样保留。
    const std::optional<std::string> rewritten_option =
        rewrite_three_digit_id(*form, check.expiry_year);
    if (!rewritten_option.has_value()) {
        return reject(record, "date_unresolvable");
    }
    return CzceIdNormalization{*rewritten_option, normalized_underlying, true, nullptr};
}

}  // namespace dztrader::marketstore
