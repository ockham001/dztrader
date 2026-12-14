/**
 * @file fetch_options.h
 * @brief `dzdp_gm fetch` 的命令行参数模型、两个取数范围的显式建模与批次请求 JSON
 *        （#819；《帧契约：rest》§2.12.2 的 request 形状）
 *
 * ## 为什么「某个交易日」与「全部历史含退市」必须是两个类型
 *
 * 提供商侧 `get_symbols_by_date` 省略 `trade_date` = **最新截面（含已退市）**，传日期 = 该日
 * 存活集合——两者语义不同，共用一个 `std::string trading_day`（空串=最新）会让「忘了传日期」
 * 静默变成全历史。因此 {@link FetchScope} 用 `kind` 显式区分，命令行上也**要求显式指定**
 * `--scope`，没有默认值（#819 AC；`docs/components/dzdp_gm.md` §3.2 / §3.3）。
 *
 * ## 纯函数约束
 *
 * 本文件及其实现不碰网络、不碰 SDK、不碰数据库：参数解析 / 请求 JSON / 品类码映射都是可单测
 * 的纯函数（GM SDK 连接层不设自动化接缝，见 #812 Testing Decisions）。
 */
#ifndef DZTRADER_DP_GM_FETCH_OPTIONS_H_
#define DZTRADER_DP_GM_FETCH_OPTIONS_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include <dztrader/marketstore/import_batch_state.h>
#include <dztrader/marketstore/instrument_import.h>

#include "provider_identity.h"

namespace dztrader::dp::gm {

/// 取数范围种类（契约 rest §2.12.2 的 `scope.kind`；**不得共用一个默认参数**）
enum class FetchScopeKind : std::uint8_t {
    Latest,      ///< 最新截面：提供商全部历史合约（含已退市），省略 `trade_date`
    TradingDay,  ///< 指定交易日的存活合约集合，`trade_date` 必填
};

/// 取数范围。`trading_day` 仅 `kind == TradingDay` 时非空（`YYYY-MM-DD`）。
struct FetchScope {
    FetchScopeKind kind = FetchScopeKind::Latest;
    std::string trading_day;

    [[nodiscard]] bool operator==(const FetchScope&) const = default;
};

/// **请求品类**（契约 rest §2.12.1 / instrument §6）：五个家族 token，驱动提供商分类码
/// `sec_type1`（取数粒度）。行级 `product_class` 由提供商映射层按行判定（#855），两者不是
/// 同一个维度——`etf` / `cb` / `repo` 是行级取值、不是请求 token。
enum class FetchProductClass : std::uint8_t {
    Futures,  ///< 期货 → 提供商分类码 1040（**不是** Python 枚举里的 4，见 dzdp_gm.md §3.1）
    Option,   ///< 期权 → 提供商分类码 1050
    Equity,   ///< 股票 → 提供商分类码 1010（含 B 股；行级细分按 `sec_type2`）
    Fund,     ///< 基金 → 提供商分类码 1020（含 ETF / LOF / REITs）
    Bond,     ///< 债券家族 → 提供商分类码 1030（含可转债与国债逆回购）
};

/// CLI 子命令参数（解析结果）。
struct FetchOptions {
    /// 默认本地看门狗秒数：GM SDK 端口不通时会在 C 层**无限等待**（dzdp_gm.md §2.1），
    /// 看门狗把「静默挂起」变成「批次停在 fetching、可重试」（#819 异常安全 AC）。
    static constexpr int kDefaultFetchTimeoutSeconds = 300;

    std::string provider = "gm";                     ///< 提供商标识（v1 只有 gm）
    std::vector<FetchProductClass> product_classes;  ///< 至少一个
    std::vector<std::string> exchanges;              ///< 平台交易所注册表值；缺省按品类派生
    FetchScope scope;                                ///< 显式二选一
    marketstore::InstrumentImportMode mode = marketstore::InstrumentImportMode::FillGaps;
    std::optional<std::int64_t> batch_id;               ///< 续跑既有批次（dzweb 创建 / 崩溃重试）
    int timeout_seconds = kDefaultFetchTimeoutSeconds;  ///< 本地看门狗；0 = 关闭

    /// 品类取值域（CLI token 与批次 request JSON 的 `product_classes` 元素）；取值定义在
    /// 存储层（`marketstore::kImportProductClass*`，dzweb 的 REST 校验共用同一份）。
    static constexpr std::string_view kProductClassFutures =
        marketstore::kImportProductClassFutures;
    static constexpr std::string_view kProductClassOption = marketstore::kImportProductClassOption;
    static constexpr std::string_view kProductClassEquity = marketstore::kImportProductClassEquity;
    static constexpr std::string_view kProductClassFund = marketstore::kImportProductClassFund;
    static constexpr std::string_view kProductClassBond = marketstore::kImportProductClassBond;

    /// 范围 token（契约 rest §2.12.2：`latest` / `trading_day`）；取值定义在存储层
    /// （`marketstore::kImportScope*`，dzweb 的 REST 校验共用同一份）。
    static constexpr std::string_view kScopeLatest = marketstore::kImportScopeLatest;
    static constexpr std::string_view kScopeTradingDay = marketstore::kImportScopeTradingDay;

    /// 默认提供商（与 `libs/platform` 配置模块的 `kDataProviderIdGm` 同值；此处不引用它，
    /// 保持 core 不依赖 platform）
    static constexpr std::string_view kDefaultProvider = kProviderIdGm;
};

/// 缺省交易所清单（`--exchange` 未给时）：**按请求品类家族派生**，从 `libs/core` 的交易所
/// 注册表取行（顺序 = 注册表声明序）——
/// - `futures` → 国内期货所（`is_cn_futures`）；
/// - `option` → **两族的并集**（商品期权在期货所，股票 / 指数期权在证券场所）；
/// - `equity` / `fund` / `bond` → 证券场所（`!is_cn_futures`：`SSE` / `SZSE` / `BSE`）；
/// - 混合请求 → 两组的并集。
///
/// 为什么按品类派生而不是一律给全 9 家：请求指定一家提供商没有该品类的场所会白跑一趟，
/// 且批次 request 里记录的交易所集合应当与本次要导的品类相符。这里刻意不写第二份交易所
/// id 列表：`libs/core/include/dztrader/core/exchange.h` 是「交易所列表 / 是否国内期货所」
/// 的单一真相源，新增交易所只改那一处。派生依赖「注册表只有期货所 / 证券场所两种」这一
/// v1 事实（`fetch_options_test` 的场所种类守卫钉住；新增第三种场所会被测试拦下）。
[[nodiscard]] std::vector<std::string> default_fetch_exchanges(
    const std::vector<FetchProductClass>& product_classes);

/// 品类 → 批次 request JSON / 日志 token
[[nodiscard]] std::string_view fetch_product_class_token(FetchProductClass product_class) noexcept;

/// 品类家族 → 提供商分类码（`sec_type1`：期货 1040 / 期权 1050 / 股票 1010 / 基金 1020 /
/// 债券 1030；五个品类码见 docs/components/dzdp_gm.md §7 的分类码全扫记录）
[[nodiscard]] std::int64_t fetch_product_class_sec_type1(FetchProductClass product_class) noexcept;

/// 交易所是否在 CLI 取值域内：平台注册表 9 家（六所 + `SSE` / `SZSE` / `BSE`；与 REST
/// 目录同集合）。
///
/// 判定走提供商映射层的显式别名表（契约 instrument §5：映射归提供商、注册表逐字节），
/// 未登记 fail-closed（不归一化、不猜）。
[[nodiscard]] bool is_supported_exchange(std::string_view exchange_id) noexcept;

/// 范围 token（`latest` / `trading_day`）
[[nodiscard]] std::string_view fetch_scope_token(const FetchScope& scope) noexcept;

/// 批次 request JSON（契约 rest §2.12.2 形状；`batch.request` 原样回显）：
/// `{"product_classes":[...],"exchanges":[...],"scope":{"kind":"latest"}}` 或
/// `{"product_classes":[...],"exchanges":[...],"scope":{"kind":"trading_day","date":"YYYY-MM-DD"}}`
[[nodiscard]] nlohmann::json fetch_request_json(const FetchOptions& options);

/// 交易所列表 → 逗号分隔串（提供商 `exchanges` 参数形态；纯函数便于单测）
///
/// **请求方向**要经显式映射换成提供商侧名称（契约 instrument §5：`SSE → SHSE`，其余同名）：
/// 目录 / CLI 收的是平台 id，掘金 SDK 只认自己的命名。未映射 = 编程错误（`parse` 阶段已
/// fail-closed），抛 `std::invalid_argument` 而不是把平台 id 原样发出去（静默 0 行更难查）。
[[nodiscard]] std::string fetch_exchanges_csv(const std::vector<std::string>& exchanges);

/// 品类列表 → 逗号分隔 token 串（日志用）
[[nodiscard]] std::string fetch_product_classes_csv(
    const std::vector<FetchProductClass>& product_classes);

/// 参数解析结果。
struct FetchOptionsParseResult {
    std::optional<FetchOptions> options;  ///< 有值 = 解析成功
    std::string error;                    ///< 非空 = 用法错误（`prose | k=v` 形态，英文小写）
    bool help = false;                    ///< 请求打印用法（`-h` / `--help`）
};

/// 解析 `fetch` 之后的参数（`argv[2..]`；不含子命令本身）。
///
/// 取值规则（全部显式，不猜）：
/// - `--product-class` 必填，可重复 / 逗号分隔；
/// - `--exchange` 可重复 / 逗号分隔，缺省 = 按请求品类家族派生（期货 / 期权 → 国内六所；
///   证券三类 → `SSE` / `SZSE` / `BSE`）；取值域 = 平台注册表 9 家；
/// - `--scope` 必填：`latest` / `trading_day`（也接受 `trading-day` 书写）；
/// - `--trade-date` 仅 `--scope trading_day` 时必填，`latest` 时出现即用法错误；
/// - `--mode` 必填：`fill_gaps` / `overwrite`（批次提交模式；取数本身不因模式不同）；
/// - `--batch-id` 可选：续跑既有批次（崩溃重试 / dzweb 创建后触发取数）；
/// - `--timeout-seconds` 可选（默认 300，0 = 关闭本地看门狗）；
/// - `--provider` 可选（默认 gm，v1 只接受 gm）。
[[nodiscard]] FetchOptionsParseResult parse_fetch_options(
    const std::vector<std::string_view>& args);

/// `fetch` 子命令用法（打 stderr；main 的顶层 usage 会引用它）
[[nodiscard]] std::string fetch_usage();

}  // namespace dztrader::dp::gm

#endif  // DZTRADER_DP_GM_FETCH_OPTIONS_H_
