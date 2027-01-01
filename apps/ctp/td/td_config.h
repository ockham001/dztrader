#ifndef DZTRADER_CTP_TD_CONFIG_H_
#define DZTRADER_CTP_TD_CONFIG_H_

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/sched_common.h"
#include "td/td_compliance_stats.h"
#include "td/td_query_pacer.h"
#include "td/td_trading_rules.h"

#include <dztrader/core/json_enum.h>
#include <dztrader/platform/ctp_md_config.h>

namespace dztrader::ctp {

// 复用平台库的前置类型 (契约 md-config), 避免与 md 侧重复定义。
using BrokerFrontend = dztrader::platform::CtpBrokerFrontend;

/// 配置操作类型 (op-based 下发, 替代全量替换)。
/// 状态保护: 是否要求目标账户 Idle 见 {@link requires_idle}（契约 td-config §2.1）。
enum class TdConfigOp {
    // 进程级 op
    AddAccount,     // 添加账户 ID + 创建账户配置
    RemoveAccount,  // 移除账户 (不受状态保护: 有活跃会话时销毁会话并推 Offline)
    // 注: AddSchedule/RemoveSchedule/SetAutoLogin 已随契约 auto-login 迁移移除
    // (排程单一真相源为 SET/RTN_AUTO_LOGIN 帧, 见 td_api_scheduled.cpp)
    SetExt,           // 进程级柜台特有配置的字段级补丁 (契约 td-config §2.1)
    SetQryIntervals,  // qry_min_interval_ms (查询通道最小发送间隔, ADR 0055)

    // 三层交易规则 op (ADR 0068 决策 11): 全局层复用 SetExt 的 ext.rules 补丁;
    // 品种层与合约层各一个 op, 参数为 {product_id|instrument_id, rules}。
    // 两者都不要求 Idle: 规则只影响下一笔下单, 不碰连接参数 (ADR 0068 决策 13)。
    SetProductRules,     // 品种层规则补丁 (key = CTP ProductID)
    SetInstrumentRules,  // 合约层规则补丁 (key = CTP InstrumentID)

    // 账户级 op (仅影响该账户)
    UpdateAccount,          // 修改账户配置 (触及连接参数时需 state==Idle)
    SetAccountEnabled,      // 启用/禁用
    SetAccountRiskControl,  // 账户级风控开关
    SetTradingPaused,       // 暂停/恢复交易（合规 §5.5.1；只拦报单、不拦撤单）
    // 注: SetAccountCurrency 已删除 (ADR 0065)——账户币种不属平台配置; 资金回报自带的
    // CurrencyID 当前也**未映射** (ADR 0065 决策「不做」), 故平台内币种为未知, 不展示。
    // 该 op 从无生产方 (前端从不发), 留着会让「币种可人工指认」这一错误模型继续存在。
};

/// 基于 magic_enum 自动派生 TdConfigOp 的 JSON 序列化。
DZ_JSON_ENUM(TdConfigOp)

/// 判断 op 是否要求目标账户处于 Idle（契约 td-config §2.1 状态保护）。
/// - `RemoveAccount`：不受状态保护——删除时若有活跃会话，销毁会话并推 Offline
///   （契约 §2.1、ADR 0045 决策 5；交易数据不删）。会话销毁在编排层完成，见
///   `TdApi::apply_config_change`。
/// - `UpdateAccount`：仅当请求触及连接参数（`ext` 内任何键）时要求 Idle；只改通用层字段
///   （如 `account_name`）任意会话状态可改——展示名不是连接参数（ADR 0056 决策 3）。
/// switch 覆盖所有枚举值, 新增枚举时编译器 (-Wswitch) 会警告。
inline bool requires_idle(TdConfigOp op, const nlohmann::json& params) {
    switch (op) {
        case TdConfigOp::RemoveAccount:
            return false;
        case TdConfigOp::UpdateAccount: {
            // 通用层字段（含 `account_name` / `enabled` / `trading_paused` / `sync_instruments`）
            // 不要求 Idle：它们不是连接参数。`sync_instruments` 只决定**下一次**登录是否落库
            // （本会话的装载已经开始，改它不回溯），因此同样不要求。
            if (!params.contains("ext")) {
                return false;
            }
            const auto& ext = params["ext"];
            // 非对象按「触及连接参数」保守处理（真正的类型错误由 apply_config_op 报出）
            return !ext.is_object() || !ext.empty();
        }
        case TdConfigOp::AddAccount:
        case TdConfigOp::SetExt:
        case TdConfigOp::SetQryIntervals:
        case TdConfigOp::SetAccountEnabled:
        case TdConfigOp::SetAccountRiskControl:
        case TdConfigOp::SetTradingPaused:
        case TdConfigOp::SetProductRules:
        case TdConfigOp::SetInstrumentRules:
            return false;
    }
    return false;  // 兜底
}

/// op-based 配置请求 (dztrader::FRAME_TD_REQ_MODIFY_CONFIG 帧 payload)。
struct TdConfigOpReq {
    TdConfigOp op;
    nlohmann::json params;

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(TdConfigOpReq, op, params)
};

/// CTP 账户级 `ext`（契约 td-config §2.3）：该接口类型的连接参数。
///
/// **为什么不直接复用平台 `CtpBrokerEntry`**（同文件顶部声明「复用平台库避免重复定义」的
/// 口径，此处是有意的例外，两条理由都必须成立才分道）：
/// 1. `CtpBrokerEntry` 自带 `name`（md 侧的经纪商名，md 可配多个经纪商并切换，是它的业务
///    主键）。td 侧没有这个概念——一个 td 账户就是一个账户，账户身份是 `account_id`。强行
///    复用会把 `name` 泄进 td 配置与 `RTN_CONFIG` payload，dzweb 与前端就得忽略一个恒空的
///    字段，将来有人会以为它可以填。
/// 2. **分层是契约要求**：契约 td-config §1 规定「通用层 + 柜台 `ext`」是跨接口类型约定，
///    `ext` 的 schema 由各接口类型自己定义（§2.3）。`ext` 的键集合由契约固定
///    （`broker_id`/`password`/`product_info`/`frontends`/`auth_code`/`app_id`/`flow_dir`），
///    不完全等于 `CtpBrokerEntry` 的字段集合——复用平台类型会让「契约里的 ext schema」与
///    「平台 md 类型」两处各自演进却看起来同源。
///
/// 账户身份取通用层 `account_id`（契约 td-config §2.3 / ADR 0056）：CTP 的 `UserID`
/// （登录 / 认证）与 `InvestorID`（下单 / 撤单 / 结算确认）都用它，`ext` 里没有独立字段。
///
/// 代价（已知且接受）：平台侧给 `CtpBrokerEntry` 加连接字段时本结构不会自动跟随。这与
/// 「md 与 td 是不同接口域、字段集本就不同」一致；`BrokerFrontend` 仍然复用（见顶部
/// `using`），因为前置地址的语义两侧完全相同。
struct CtpAccountExt {
    std::string broker_id;                  // 经纪公司代码
    std::string password;                   // 登录密码 (回报中脱敏为 "****")
    std::string product_info;               // 产品信息, 可空
    std::vector<BrokerFrontend> frontends;  // 前置地址列表, 默认空
    std::string auth_code;                  // CTP 认证码, 可空
    std::string app_id;                     // CTP AppID, 可空
    std::string flow_dir;  // 默认空 = 由网关构造 paths::home()/"flow"/<进程名>/<account_id>/

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(
        CtpAccountExt, broker_id, password, product_info, frontends, auth_code, app_id, flow_dir)
};

/// 账户配置：通用层（契约 td-config §2.2）+ 柜台特有 `ext`（§2.3）。
/// 分层是跨接口类型约定：新增接口类型只换 `ext`，通用层不变（§1 双侧约定）。
struct AccountConfig {
    /// 柜台真实投资者代码（账户身份，不可变 key）：下单 / 撤单路由键、账户级 `instance_id`。
    /// 全局唯一由平台入口校验（§5），本进程只查自身重复；CTP 侧 ≤12 字节（§2.3）。
    std::string account_id;
    /// 展示名（选填）：留空 = 显示时回落 `account_id`；纯展示字段，不参与路由 / 交易库，
    /// 任何情况下不得影响交易（§2.2 / ADR 0056 决策 3/5）。
    std::string account_name;
    bool enabled = true;
    /// **暂停交易开关**（合规文档 5.5.1 条「限制账号交易权限」，#586 / ADR 0070 决策 7）。
    ///
    /// `true` = 该账户的**新报单**在 `place_order` 里本地被拒（推 `ORDER_REPORT(Rejected)`，
    /// 不写 `RISK_REJECT`——它不是风控拦截）。**只拦报单、不拦撤单**：暂停的目的是应急处置，
    /// 而应急时往往更需要撤单来降低敞口。
    ///
    /// **与 `enabled` 的区别**：`enabled=false` 拦的是**连接**（不接受新会话），本字段拦的是
    /// **报单**（会话保持在线，行情/回报/查询/撤单全部正常）。两者互相独立，均可盘中修改。
    ///
    /// 不参与三层拍平：它是账户级止损开关，不是每合约下单规则（与 `risk_control_enabled`
    /// 同属账户级输入）。默认 `false`（与 `enabled` 的默认 `true` 不同——暂停是异常态，
    /// 不能让默认值把账户关进暂停里）。
    bool trading_paused = false;
    bool risk_control_enabled = false;  // 账户级风控开关 (单层)
    /// **合约字典持久化开关**（#624 / ADR 0071 决策 5 / 契约 td-config §2.2）。
    ///
    /// `true` = 该账户登录时查询到的合约写进 `trade.db` 的 `instruments` 表；`false`（默认）
    /// = 照常查询、照常填内存合约表（下单要用），**只是不落库**。
    ///
    /// **为什么默认 false**：`instruments` 是登录时全量覆盖的字典表，而 `PersistWriter` 是
    /// **多账户共享**的——多个账户同时登录时同一 `instrument_id` 会被写 N 遍、`updated_at`
    /// 被反复刷新。通常只配一个账户为 `true`，其余作备用。
    ///
    /// 与 `trading_paused` 同属账户级输入（不进三层拍平），但**不支持盘中热改**：它决定的是
    /// 登录期装载行为，改后下一次登录生效（不要求 `Idle`，也不影响已有会话）。
    bool sync_instruments = false;
    /// 合规监测阈值（#585 / 契约 td-config §2.2）：日累计计数达到或超过阈值时弹窗预警。
    ///
    /// **账户级而非三层**：三个指标是账户级日累计（报单 / 报撤单 / 重复报单），不是每合约
    /// 下单规则，进 `TradingRulesLayer` 按品种/合约覆盖没有语义。**全部默认 0 = 不检查**
    /// （ADR 0070 决策 10）；阈值本身不受 `risk_control_enabled` 影响读取，但重复报单计数
    /// 与阈值预警在风控关闭时不执行（ADR 0070 决策 2：监测项之一的「预警」随开关）。
    ComplianceThresholds compliance_thresholds;
    // 账户币种不在这里：平台不持有账户币种（ADR 0065），且资金回报的 CurrencyID 当前未映射，
    // 故平台内币种=未知。旧配置里的 currency_id 按总则 §8 未知字段忽略；启动只解码不写回，
    // 下一次配置 op 全量 save() 时消失。
    CtpAccountExt ext;  // 该接口类型的连接参数 (interface_type = ctp)

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(AccountConfig,
                                                account_id,
                                                account_name,
                                                enabled,
                                                trading_paused,
                                                risk_control_enabled,
                                                sync_instruments,
                                                compliance_thresholds,
                                                ext)
};

/// 合规监测阈值的字段级补丁（#585；`UpdateAccount` 的 `compliance_thresholds` 子对象）。
///
/// 语义与其它账户字段一致：**缺失字段保留旧值**（契约 td-config §2.1 字段级 merge）。
/// 字段类型非法 / 超出 int32 → 抛 `std::invalid_argument`（整次配置 op 不生效）；
/// 取值范围（非负）不在这里判——由 `validate` 在落盘前判，与三层规则「校验先于落盘」同款
/// 时序（ADR 0068 决策 12）。
///
/// @throws std::invalid_argument 补丁不是对象 / 字段不是整数 / 整数超出 int32
inline void apply_compliance_thresholds_patch(const nlohmann::json& patch,
                                              ComplianceThresholds* thresholds) {
    if (!patch.is_object()) {
        throw std::invalid_argument("compliance_thresholds must be an object");
    }
    // 三个字段共用一条解码路径：类型与范围规则（`decode_trading_rules_int32`）与三层规则
    // 共用同一实现，避免「配置文件加载」与「配置补丁」两条路径各写一份而分叉（#579 的教训）。
    const auto assign = [&patch](const char* field, std::int32_t* out) {
        const auto it = patch.find(field);
        if (it == patch.end()) {
            return;
        }
        std::int32_t value = 0;
        if (const auto err = decode_trading_rules_int32(*it, field, &value)) {
            throw std::invalid_argument(*err);
        }
        *out = value;
    };
    assign("order_count", &thresholds->order_count);
    assign("order_cancel_count", &thresholds->order_cancel_count);
    assign("duplicate_count", &thresholds->duplicate_count);
}

/// CTP 进程级 `ext`（契约 td-config §2.3）：`SetExt` 的补丁目标。
///
/// `rules` 是三层交易规则的**全局层**（ADR 0068 决策 11：全局层复用进程级 `SetExt` 的
/// 字段级补丁——加字段 = 加一行 patch，零新增帧、零新增 REST 端点）。它放在 `ext` 里不是
/// 因为规则是 CTP 特有的，而是因为 `SetExt` 是本进程唯一的「进程级字段级补丁」入口；
/// 未来出现第二种交易接口类型时，这层规则应提升到通用层（登记为收敛方向，不在本票动）。
///
/// **已删除 `enable_lock_mode`**（ADR 0068 决策 10 / #584）：它的 `Lock` 模式（`Close` →
/// 反向 `Open`）与 AUTO 顺序表尾部的 `Open` 在报文上完全相同，两个开关控制同一件事。
/// 旧配置文件里的该键按总则 §8「未知字段忽略」继续可加载（不抛、不致命退出，下一次
/// `save()` 落盘时消失）；旧 `SetExt` 请求里带该键同样忽略，由 `TdApi` 记一条 WARN。
struct CtpProcessExt {
    TradingRulesLayer rules;  // 全局层交易规则（三层配置的顶层，含 AUTO 顺序表与阈值）

    // 手写 to_json/from_json（不用宏）：规则的补丁语义要求「字段缺失 = 没写」，
    // 宏生成的 to_json 会把未配置的 optional 写成 `null`，让上报 payload 出现一堆
    // 语义不同的 null（总则 §8 里 `null` 在多数位置是校验失败）。手写可省掉空字段。
    //
    // **内联**（而非放 .cpp）：`apps/master/tests/smoke` 经 header-only 的
    // `td_config_fixture.h` 构造 `TdConfig` 再交给宏 `to_json` 产出 JSON——那条路径不该为
    // 一个 JSON 转换而链接 td 实现库（夹具 header-only 是「形状漂移在构造点编译期暴露」
    // 的前提，见该头注释）。
    friend void to_json(nlohmann::json& j, const CtpProcessExt& ext) {
        j = nlohmann::json::object();
        // 规则字段为空时**不写键**：上报 payload 是配置镜像，未配置就是未配置；写 `null`
        // 会让读者以为「显式清除了某字段」（规则补丁里 `null` 是有语义的，总则 §8 默认
        // 非法）。经 ADL 的 `to_json(json&, TradingRulesLayer const&)` 复用层序列化。
        if (!ext.rules.empty()) {
            j["rules"] = trading_rules_layer_to_json(ext.rules);
        }
    }
    friend void from_json(const nlohmann::json& j, CtpProcessExt& ext) {
        if (!j.is_object()) {
            throw nlohmann::json::type_error::create(302, "ext must be an object", nullptr);
        }
        // 已删除的 `enable_lock_mode` 不再读取：未知键由本函数天然忽略（没有 validate 拦截，
        // 因为它是配置面收缩而非「配错了」，按总则 §8 静默丢弃 + 下次 save 时消失）。
        // 文件里 `rules: null` 与不写等价（空层）。
        const auto rules = j.find("rules");
        if (rules == j.end() || rules->is_null()) {
            ext.rules = TradingRulesLayer{};
        } else {
            trading_rules_layer_from_json(*rules, ext.rules);
        }
    }
};

/// TD 网关配置 (td section)。
/// 排程/自动登录已迁移契约 auto-login（SET/RTN_AUTO_LOGIN 帧，持久化到 auto_login section，
/// 由 AutoLoginConfig 管理）——本结构不再含 schedules/enable_auto_login_logout 字段。
/// **文件形态与帧 payload 同形**（契约 td-config §2.4）：通用层字段 + `ext` 分层，不做双序列化
/// ——同一事实两处定义必然漂移。代价：旧扁平格式（连接参数直接在账户对象上）不再兼容，
/// 开发期无迁移义务（契约 §6：内容非法即致命退出）。
struct TdConfig {
    int qry_min_interval_ms =
        QueryPacer::kDefaultMinGapMs;  // 查询通道最小发送间隔 (毫秒, ADR 0055)
    CtpProcessExt ext;                 // 进程级柜台特有配置 (interface_type = ctp)
    /// 品种层交易规则（三层配置的中层，key = CTP `ProductID`，契约 td-config §2.3）。
    /// 空 map 与「没配」等价。
    TradingRulesLayerMap product_rules;
    /// 合约层交易规则（三层配置的底层，key = CTP `InstrumentID`，契约 td-config §2.3）。
    TradingRulesLayerMap instrument_rules;
    std::vector<AccountConfig> accounts;

    /// 从 JSON 文件的 "td" section 加载 (与 mdctp CtpMdConfig::load 模式一致)。
    /// 契约 td-config §6 两级语义：文件/section 缺失 -> 默认值 + 自愈写回；内容非法 / 不可用
    /// （含文件存在但无法打开或读取）-> 抛异常，不得按缺失自愈覆盖原文件。
    /// 已删除的 `ext.user_id`（ADR 0056 硬切）在此按「内容非法」拒绝——未知字段本会按总则
    /// §8 忽略，但静默忽略会让旧账户以自造 id 启动而登录必失败，必须让失败可见。
    /// **旧扁平格式不在此抛**：连接参数在账户对象上、被忽略后 `ext` 为空，由 {@link validate}
    /// 拒绝（调用方对「解码失败」与「校验失败」的处理相同——记 CRITICAL 后致命退出）。
    /// @throws std::runtime_error 文件存在但无法打开/读取 / JSON 解析失败 / section 类型不符 /
    ///         含已删除的 ext.user_id
    static TdConfig load(const std::filesystem::path& path, const std::string& section = "td");

    /// 原子写入 JSON 文件的指定 section (load-modify-save, tmp + rename)。
    void save(const std::filesystem::path& path, const std::string& section = "td") const;

    /// 自愈写回默认配置（契约 td-config §6「文件/section 缺失」路径）。
    /// 写失败只记 ERROR、不阻断启动——内存里已有可用默认值。
    static void repair_file(const TdConfig& defaults,
                            const std::filesystem::path& path,
                            const std::string& section = "td");

    /// 序列化为脱敏 JSON (账户 ext.password -> "****", 用于上报到 dzweb/前端)。
    [[nodiscard]] nlohmann::json to_safe_json() const;

    /// **回滚不安全（登记）**：老版本读新文件不崩（`product_rules` / `instrument_rules` /
    /// `ext.rules` 是未知字段，按总则 §8 忽略），但老版本首次 `save()` 会整体替换 `td`
    /// section、**静默丢掉这些新键**（`json_section.h` 的 save 语义）——升级后回滚需知悉。
    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(
        TdConfig, qry_min_interval_ms, ext, product_rules, instrument_rules, accounts)
};

/// 集中校验 (与 mdctp validate 模式一致): 返回错误消息, 校验通过返回 std::nullopt。
/// 覆盖契约 td-config §7 的 td 侧规则：`account_id` 非空 / ≤12 字节 / 字符集（禁 `:`、
/// `/`、`\`、`.`，ADR 0057），`account_name` 的 trim 长度 / 控制字符 / NFC 展平唯一，
/// 以及本配置内的 id 重复。
std::optional<std::string> validate(const TdConfig& cfg);
}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_CONFIG_H_
