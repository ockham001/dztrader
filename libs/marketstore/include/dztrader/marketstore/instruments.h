/**
 * @file instruments.h
 * @brief 合约字典记录类型 + 写端契约校验 + 行绑定（唯一真相源；ADR 0071 / ADR 0073）
 *
 * 归属：合约字典是**行情域元数据**，物理落点是行情库（`market.db`）的 `instruments` 表
 * （声明见 `instrument_schema.h`）。本文件承载写端需要的两件事，从 CTP td 的持久化代码
 * 整体迁入（#646）：
 *
 * 1. **契约校验**（`instrument_rejection_reason`）：拿不到合法值的行**整行拒绝**、不填占位值；
 * 2. **行绑定**（`bind_instrument`）：校验通过后按表示层约定写命名参数，同时负责 A/B/C
 *    三类字段的编码（`dztrader::Date` 哨兵、枚举文本、空串 -> NULL、epoch ms -> UTC ISO8601）。
 *
 * 表示层约定的语义单源是《帧契约：合约信息》§4.1 / §9；本文件是**日期与哨兵**编码的唯一实现。
 * 策略 SDK 的 `db::Row` 投影路径（`libs/strategy_api/src/td_instrument_query.cpp`）不自行编码
 * 日期与哨兵，一律调用本文件的 `instrument_format_*`（#837 收口）。期权三列（`option_type` /
 * `option_strike` / `underlying_id`）仍由该投影路径处理：`db::Row` 要「非期权 -> NULL」，而
 * 写端 `instrument_option_type_token()` 对非期权给空串，NULL 与空串不可互换，故未合并。
 *
 * 为什么校验与绑定都在存储层、而不是各 app 各一份：将来会有多个数据提供商写同一份字典
 * （TqSdk / 掘金 / openctp，ADR 0073 决策 1），拒绝原因与编码规则必须只有一份，否则两个
 * 写入者会写出形状不同的行。
 */
#ifndef DZTRADER_MARKETSTORE_INSTRUMENTS_H_
#define DZTRADER_MARKETSTORE_INSTRUMENTS_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace SQLite {
class Statement;
}  // namespace SQLite

namespace dztrader::marketstore {

/// 合约信息 (instruments 表 schema v2, 15 列 / ADR 0071; 语义见帧契约 instrument §4)
///
/// 本记录是表列的**平台无关表示**：14 个字段与表列一一对应；`gateway`（写入来源 td 实例名）
/// 属于平台审计信息而非合约属性，由持久化写端按入参填入（`bind_instrument(..., gateway)`），
/// 故不在此结构里。写入前的表示层约定（由写端在编码时落实，见契约 §4.1）：
/// - A 类（不可缺失）：`instrument_id`/`exchange_id`/`product_class`/`contract_size`/
///   `step_size`/`price_tick`（写端另校验 `updated_at`/`gateway`）——
///   写端拿不到合法值时**拒绝整行**，不填占位值。
/// - B 类（哨兵）：`list_date`/`last_trade_date` 是 `dztrader::Date` 距纪元天数，`0` = NA，
///   编码时落 `1900-01-01` / `9999-12-31` 文本哨兵（绝不落 `1970-01-01`）。
/// - C 类（不适用）：`instrument_name`/`product_id`/`underlying_id` 空串 = 不适用（编码为 NULL）；
///   `option_type` 用 `dztrader::OptionType`（0 = 非期权，编码为 NULL）；`option_strike <= 0` =
///   不适用。
struct InstrumentRecord {
    std::string instrument_id;    ///< 平台唯一键 (PK); 命名空间规则见契约 §5
    std::string exchange_id;      ///< 平台注册表值
    std::string instrument_name;  ///< 合约名 UTF-8 (空 = NULL)
    std::string product_class;    ///< 18 值小写蛇形 (契约 §6)
    std::string product_id;       ///< 柜台原生 ProductID (空 = NULL; 不归一化)
    double contract_size = 0;     ///< 合约乘数 (>0; A 类)
    double step_size = 1;         ///< 1 平台单位的原生量 (>0; A 类)
    double price_tick = 0;        ///< 最小变动价位 (>0; A 类)
    int32_t list_date = 0;        ///< 上市日 (dztrader::Date; 0=NA -> 哨兵 1900-01-01)
    int32_t last_trade_date = 0;  ///< 最后交易日 (dztrader::Date; 0=NA -> 哨兵 9999-12-31)
    int32_t option_type = 0;      ///< dztrader::OptionType; 0=非期权 (编码为 NULL)
    double option_strike = 0;     ///< 行权价 (<=0 = 不适用 -> NULL)
    std::string underlying_id;    ///< 标的 instrument_id; 仅期权 (空 = NULL)
    int64_t updated_at = 0;       ///< epoch ms (编码为 UTC ISO8601 文本; 每次 upsert 推进)
};

/// `product_class` 字典（契约 instrument §6：18 值小写蛇形）。
///
/// 这是**写端取值域校验**的唯一清单（ADR 0071 决策 4：不加 DB `CHECK`，校验放写端）。
/// CTP 映射（`td_ctp_mapping.cpp`）产出的是其 16 个现有枚举值，`swap` 是字典预留值——
/// 当前无网关产生，接外盘/掉期时使用。`repo` 是第三方导入的证券取值（国债逆回购；
/// #844 契约新增，不是 `bond`）。新增取值只改本清单即可（无需重建库）。
inline constexpr std::string_view kInstrumentProductClasses[] = {
    "futures", "option",  "equity", "index",  "forex", "spot",      "etf", "bond", "cb",
    "repo",    "warrant", "fund",   "spread", "cfd",   "perpetual", "tas", "swap", "unknown"};

/// `product_class` 是否在字典内（写端失败即拒该行，不猜不改写）。
[[nodiscard]] inline bool is_known_product_class(std::string_view product_class) noexcept {
    for (const std::string_view known : kInstrumentProductClasses) {
        if (known == product_class) {
            return true;
        }
    }
    return false;
}

/// 写端契约校验（契约 instrument §4.1 A 类 + §9）：返回 `nullptr` = 通过；否则返回拒绝原因
/// 短码（枚举式，无空格/无组合文本，日志里按 k=v 输出）。**以下顺序即检查优先级**：
///
/// `empty_instrument_id` / `instrument_id_too_long` / `empty_exchange_id` /
/// `empty_product_class` / `product_class_outside_dictionary` / `invalid_contract_size` /
/// `invalid_step_size` / `invalid_price_tick` / `invalid_option_type` / `invalid_updated_at` /
/// `empty_gateway` / `namespace_mismatch_cn_futures_has_suffix` /
/// `namespace_mismatch_non_cn_futures_no_suffix`
///
/// 身份守卫（ADR 0071 决策 2）：`instrument_id` 命名空间判定与 ID 构造必须同源——国内期货所
/// 不加后缀、其余交易所加 `.交易所id`；不一致 = 撞车风险。判定走 `libs/core` 的交易所注册表
/// （`is_cn_futures`，未登记交易所 fail-closed）。
[[nodiscard]] const char* instrument_rejection_reason(const InstrumentRecord& record,
                                                      std::string_view gateway) noexcept;

/// 身份守卫单跑（ADR 0071 决策 2）：命名空间判定与 ID 构造必须同源——国内期货所不加后缀、
/// 其余交易所加 `.交易所id`。不一致时返回对应写端短码
/// （`namespace_mismatch_cn_futures_has_suffix` / `namespace_mismatch_non_cn_futures_no_suffix`），
/// 一致返回 `nullptr`。`instrument_rejection_reason()` 内部复用本函数（判定只有一份）。
///
/// 第三方导入在**两模式合并之前**用它做一次身份级判定：ID 命名空间错误比「`product_id`
/// 重建失败」更根本，且不依赖其它字段（合并可能补齐 A 类字段，身份不在其列）。
[[nodiscard]] const char* instrument_namespace_mismatch_reason(
    const InstrumentRecord& record) noexcept;

/// `YYYY-MM-DD` 文本 → `dztrader::Date` 天数；形状或日期非法返回 `std::nullopt`。
///
/// 与写端（`bind_instrument`）共用同一份解析：数据提供商工具把提供商日期文本截成
/// `YYYY-MM-DD` 后走这里，不另写一套日期解析。
[[nodiscard]] std::optional<std::int32_t> instrument_parse_date_text(
    std::string_view text) noexcept;

/// `dztrader::Date` 天数 → `YYYY-MM-DD` 文本，**不处理哨兵**：`days <= 0` 时原样落 `1970-01-01`
/// 附近 的日期，语义上没有意义。B 类两列请改用下面按列具名的两个函数，不要自己拼哨兵。
[[nodiscard]] std::string instrument_format_date_text(std::int32_t days);

/// B 类日期列的**完整**编码（契约 instrument §4.1）：`days <=
/// 0`（`dztrader::Date::INVALID`）落该列的 「无限制」哨兵文本，否则落 `YYYY-MM-DD`——即
/// `instrument_format_date_text(days)`。
///
/// 两列哨兵不同、且**绝不可互换**（无限制上市日 ≠ 无限制最后交易日），所以按列各给一个具名
/// 函数，而不是让调用方传哨兵字符串：传错字面量不会有任何编译期或运行期提示。哨兵值本身也
/// 因此只存在于 `instruments_internal.h` 一处，写端（`bind_instrument`）与 SDK 投影路径
/// （`make_instrument_row`）共用同一条编码规则。
[[nodiscard]] std::string instrument_format_list_date_text(std::int32_t days);

/// 见上：`last_trade_date` 列的无限制哨兵是 `9999-12-31`（与 `list_date` 的不同，勿混用）。
[[nodiscard]] std::string instrument_format_last_trade_date_text(std::int32_t days);

/// 日期列「空」判定（契约 instrument §4.2「哨兵视为空」）：`days <= 0` 或
/// `1900-01-01` / `9999-12-31` / 提供商侧 `2038-01-01`——按空处理才可被补缺模式填充。
[[nodiscard]] bool instrument_date_is_na(std::int32_t days) noexcept;

/// epoch ms → UTC ISO8601（`YYYY-MM-DDTHH:MM:SSZ`）：合约 `updated_at` 与导入批次头
/// `created_at` / `updated_at` 共用的时间戳格式，只有这一份实现。
[[nodiscard]] std::string instrument_format_utc_iso8601(std::int64_t epoch_ms);

/// `option_type` 列的文本编码（契约 instrument §4：`call` / `put`；非期权 = NULL）。
///
/// 写端与读端共用这一份编码：合约表写端（`bind_instrument`）与数据提供商工具写暂存行
/// （暂存表列与合约表同形）各自手写 `"call"` / `"put"` 字面量，会在编码口径变化时静默漂移。
///
/// @return `dztrader::OptionType::Call` → `"call"`；`dztrader::OptionType::Put` → `"put"`；其余 →
/// 空串（写端落 NULL）
[[nodiscard]] std::string_view instrument_option_type_token(std::int32_t option_type) noexcept;

/// InstrumentRecord -> `instruments` upsert 命名参数（schema v2 / ADR 0071；15 列，零 ext）。
///
/// 先走 `instrument_rejection_reason()`：拒绝时记一条 ERROR 并返回 `false`，调用方必须跳过
/// 该行（不得执行 SQL）；返回 `true` 时参数已全部绑定，可 `stmt.exec()`。
///
/// 行绑定只负责列值语义（列名 = 声明里的列名），列序不敏感：SQL 由
/// `dbschema::build_upsert_sql(instruments_schema())` 从同一份声明生成。
[[nodiscard]] bool bind_instrument(SQLite::Statement& stmt,
                                   const InstrumentRecord& record,
                                   std::string_view gateway);

}  // namespace dztrader::marketstore

#endif  // DZTRADER_MARKETSTORE_INSTRUMENTS_H_
