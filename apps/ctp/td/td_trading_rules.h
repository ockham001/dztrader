#ifndef DZTRADER_CTP_TD_TRADING_RULES_H_
#define DZTRADER_CTP_TD_TRADING_RULES_H_

/**
 * @file td_trading_rules.h
 * @brief 交易规则的三层配置与拍平（#579 / ADR 0068）。
 *
 * 三层，**去掉账户层**：全局（进程级一份，落在 `TdConfig::ext.rules`）→ 品种（CTP
 * `ProductID`，如 `IF`）→ 合约（`InstrumentID`，如 `IF2606`）。账户层多余——合约表与持仓表
 * 本来就是 per-`AccountSession` 的，一个 `AccountSession` = 一个账户，账户覆盖全局自动成立。
 *
 * 三条硬约束（违反会产出「能编译、测试也过、运行时静默出错」的东西）：
 * 1. **每层每字段用 `std::optional<T>` 表达「没写」vs「写了」**。禁止用结构体默认值表达
 *    「没写」——那会让品种层只配一项就把其余字段静默清零、覆盖上层（本票 AC 的显式用例）。
 *    因此「显式配成 0」与「没配」在类型上就是两件事：`max_order_volume = 0` 是「不检查」，
 *    `nullopt` 是「继承上层」。
 * 2. **配置变更时一次性拍平**成每合约一份的扁平结果（{@link ResolvedRules}），下单热路径
 *    零次额外查找、零次 optional 判断。
 * 3. **扁平结果用指针间接、规则块一经生成即不可变**（ADR 0068 决策 5/6）：合约表实测
 *    17465 条，把规则块内联进 `InstrumentBrief` 会让随机工作集下的 `find` 变慢、表膨胀到
 *    两倍量级。{@link TradingRulesSnapshot} 内部按内容去重，配置变更时整体替换指针——这样
 *    「拍平期间下单」看到的永远是完整的一份旧规则或新规则，不会看到半合并状态。
 *
 * **与 `OrderPlanRules` 的关系**（#576 登记的收敛方向）：{@link ResolvedRules} **内嵌**
 * `OrderPlanRules`，不另立一份 AUTO 顺序表定义。同一规则两处定义必然漂移。
 *
 * **消费方**：AUTO 顺序表自 #580 起由 `place_order` → `plan_order` 真实消费（下单热路径一次
 * 指针解引用取全）；`risk_enabled` 与两个阈值自 #584 起由 `place_order` → `check_order_risk`
 * 消费（`RiskContext` 一次填全，风控层不再查表）。
 *
 * **AUTO 顺序表的语义校验在配置写入期执行**（#581 落地）：四条规则（非空 / 以开仓结尾 /
 * 不重复 / 开仓不在非末尾）的唯一实现是 `is_valid_auto_sequence`（`td_order_plan.h`），
 * `validate_trading_rules_layer` **复用**它而非另写一套判定。任一非法 → 整次配置 op 不生效
 * （ADR 0068 决策 12：校验先于落盘，失败即 `ValidateRejected`，内存与磁盘都不变）。
 * 规划层也调用同一个函数做防御性 fail-closed（非法表在运行时只会拆出错单）。
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include <dztrader/types.h>  // dztrader::PositionEffect

#include "td/td_order_plan.h"  // AutoSequence / OrderPlanRules（内嵌，勿重复定义）

namespace dztrader::ctp {

// ============================================================================
// 一层的规则补丁（每字段 optional = 「没写」vs「写了」）
// ============================================================================

/// 一层交易规则配置。三层（全局 / 品种 / 合约）同构，合并时**逐字段**取下层有值者。
///
/// 字段语义：
/// - `auto_sequence`：AUTO 开平顺序表。**未写 = 继承上层**；写了空数组 = 显式配成空表
///   （非法配置，由 `validate_trading_rules_layer` 在写入期拒绝，本层如实保留以便校验能看见）。
/// - `max_order_volume`：单笔手数上限，`0` = 不检查（消费方 `check_order_risk` 的
///   `RiskContext::max_order_volume`）。注意「显式配 0」与「没配」是**两件不同的事**：
///   前者表示「本层起不检查」，后者表示「继承上层」。
/// - `max_order_value`：单笔金额上限（`volume × price × volume_multiple`），`0` = 不检查。
///   **必须是 `double`**（ADR 0068 Consequences）：`IF` 100 手 × 4000 点 × 300 = 1.2 亿，
///   用 `int32_t` 是静默溢出。
///
/// **JSON 形态**（契约 td-config §2.3）：字段缺失 = 没写；字段值为 `null` = **清除本层该
/// 字段的覆盖**（回到继承，总则 §8「`null` 默认非法」的显式例外，仅规则补丁支持）——
/// 没有这条就永远无法把某字段「改回继承」，只能删整层。
struct TradingRulesLayer {
    std::optional<std::vector<dztrader::PositionEffect>> auto_sequence;
    std::optional<std::int32_t> max_order_volume;
    std::optional<double> max_order_value;

    /// 逐字段相等（配置前后对比用：判断「拍平的输入是否变了」比按 op 猜参数形态可靠）。
    [[nodiscard]] bool operator==(const TradingRulesLayer&) const = default;

    /// 「本层是否什么都没配」。空层与「没写该层」等价，序列化为 `{}`。
    [[nodiscard]] bool empty() const noexcept {
        return !auto_sequence.has_value() && !max_order_volume.has_value() &&
               !max_order_value.has_value();
    }
};

/// 品种层 / 合约层规则表的类型（key = `ProductID` / `InstrumentID`）。
/// 用 `std::map` 而非 `unordered_map`：键顺序即 JSON 输出顺序，语义无差别但持久化与上报
/// 可复现（配置 diff 不因哈希顺序抖动）。
using TradingRulesLayerMap = std::map<std::string, TradingRulesLayer>;

/// AUTO 顺序表的元素名（JSON 用，与 `apps/webui/td_row_json.cpp` 的开平名字一致）。
/// 顺序表只允许这三种元素（ADR 0069 决策 1），因此 `Close` 不在此列。
[[nodiscard]] inline const char* auto_sequence_element_name(
    dztrader::PositionEffect effect) noexcept {
    switch (effect) {
        case dztrader::PositionEffect::Open:
            return "Open";
        case dztrader::PositionEffect::CloseToday:
            return "CloseToday";
        case dztrader::PositionEffect::CloseYesterday:
            return "CloseYesterday";
        default:
            // 顺序表只允许三种元素（ADR 0069 决策 1）；其余取值不该出现在配置里，由写入口径
            // 拒绝。返回空名让异常可见 —— 把非法值显示成 "Close" 会让人以为配置是对的。
            return "";
    }
}

/// 解析 AUTO 顺序表元素名。未知名字返回 `false`（**不猜**：静默回退成某个开平等于改写
/// 交易意图）。
[[nodiscard]] inline bool parse_auto_sequence_element(std::string_view name,
                                                      dztrader::PositionEffect* out) noexcept {
    if (name == "Open") {
        *out = dztrader::PositionEffect::Open;
        return true;
    }
    if (name == "CloseToday") {
        *out = dztrader::PositionEffect::CloseToday;
        return true;
    }
    if (name == "CloseYesterday") {
        *out = dztrader::PositionEffect::CloseYesterday;
        return true;
    }
    return false;
}

/// 把一层规则写进 JSON（**省略未配置的字段**，不写 `null`——上报 payload 是配置镜像，
/// 不是补丁；补丁的 `null` 语义只用于请求方向）。
///
/// 内联（而非 .cpp）：`apps/master/tests/smoke` 通过 header-only 的
/// `td_config_fixture.h` 构造 `TdConfig` 再交给宏 `to_json`，那条路径不该为了一个 JSON
/// 转换而链接 td 的实现库（夹具的 header-only 性质是它能在构造点编译期暴露形状漂移的前提）。
[[nodiscard]] inline nlohmann::json trading_rules_layer_to_json(const TradingRulesLayer& layer) {
    nlohmann::json j = nlohmann::json::object();
    if (layer.auto_sequence.has_value()) {
        nlohmann::json seq = nlohmann::json::array();
        for (const dztrader::PositionEffect effect : *layer.auto_sequence) {
            const char* name = auto_sequence_element_name(effect);
            if (name[0] == '\0') {
                // 只可能来自代码缺陷（写入口径已拒绝非法元素）：写进上报 payload 会让
                // 前端看到空字符串并据此展示「顺序表里有空项」，比直接暴露更糟。
                continue;
            }
            seq.push_back(name);
        }
        j["auto_sequence"] = std::move(seq);
    }
    if (layer.max_order_volume.has_value()) {
        j["max_order_volume"] = *layer.max_order_volume;
    }
    if (layer.max_order_value.has_value()) {
        j["max_order_value"] = *layer.max_order_value;
    }
    return j;
}

/// 单个阈值字段的取值解码——**文件加载与配置补丁共用这一份范围规则**。
///
/// 为什么必须共用：`get<std::int32_t>()` 对超界整数抛的是 `nlohmann::json::out_of_range`
/// （`json::exception`），不是本层契约的 `std::invalid_argument`；两份实现一旦分叉，配置
/// 补丁那条路径就会把异常放出主循环，而文件加载那条看起来一切正常。
///
/// @param value 已确认非 `null` 的字段值
/// @param field 字段名（错误消息用）
/// @param out 解码结果（成功时写）
/// @return 错误消息；`nullopt` = 合法
[[nodiscard]] inline std::optional<std::string> decode_trading_rules_int32(
    const nlohmann::json& value, const char* field, std::int32_t* out) {
    if (!value.is_number_integer()) {
        return std::format("{} must be an integer", field);
    }
    // **先分有无符号**：`get<std::int64_t>()` 对超出 int64 的无符号值同样抛 out_of_range
    // （json.exception.out_of_range.401），那会绕过本层的失败面。nlohmann 的
    // `is_number_integer()` 对 `number_unsigned` 也返回 true，因此不能只靠它判。
    if (value.is_number_unsigned()) {
        const std::uint64_t raw = value.get<std::uint64_t>();
        if (raw > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
            return std::format("{} out of range | value={}", field, raw);
        }
        *out = static_cast<std::int32_t>(raw);
        return std::nullopt;
    }
    const std::int64_t raw = value.get<std::int64_t>();
    if (raw < std::numeric_limits<std::int32_t>::min() ||
        raw > std::numeric_limits<std::int32_t>::max()) {
        return std::format("{} out of range | value={}", field, raw);
    }
    *out = static_cast<std::int32_t>(raw);
    return std::nullopt;
}

/// 金额阈值的取值解码（`double`：`volume × price × multiple` 会超 int32，见层结构注释）。
[[nodiscard]] inline std::optional<std::string> decode_trading_rules_double(
    const nlohmann::json& value, const char* field, double* out) {
    if (!value.is_number()) {
        return std::format("{} must be a number", field);
    }
    *out = value.get<double>();
    return std::nullopt;
}

/// 从 JSON 对象读取一层规则（**用于配置文件加载**：任何非法值/类型抛
/// `nlohmann::json::exception`，由 `TdConfig::load` 按「内容非法」致命退出）。
/// 缺失字段 = 没写；`null` = 清除（在文件里等价于没写）。
inline void trading_rules_layer_from_json(const nlohmann::json& j, TradingRulesLayer& layer) {
    if (!j.is_object()) {
        throw nlohmann::json::type_error::create(302, "trading rules layer must be an object",
                                                 nullptr);
    }
    if (const auto it = j.find("auto_sequence"); it != j.end()) {
        if (it->is_null()) {
            layer.auto_sequence.reset();
        } else {
            if (!it->is_array()) {
                throw nlohmann::json::type_error::create(
                    302, "auto_sequence must be an array of element names", nullptr);
            }
            std::vector<dztrader::PositionEffect> sequence;
            sequence.reserve(it->size());
            for (const auto& element : *it) {
                if (!element.is_string()) {
                    throw nlohmann::json::type_error::create(
                        302, "auto_sequence element must be a string", nullptr);
                }
                dztrader::PositionEffect effect = dztrader::PositionEffect::Unknown;
                if (!parse_auto_sequence_element(element.get_ref<const std::string&>(), &effect)) {
                    // 未知元素名 = 配置非法。静默丢弃会让「我配了平今」变成「没配」，而
                    // 交易顺序的默认值方向与之相反（ADR 0069 决策 4）。
                    throw nlohmann::json::other_error::create(
                        501,
                        std::format("auto_sequence element invalid | name=\"{}\"",
                                    element.get_ref<const std::string&>()),
                        nullptr);
                }
                sequence.push_back(effect);
            }
            if (sequence.size() > AutoSequence::kMaxElements) {
                throw nlohmann::json::other_error::create(501, "auto_sequence too long", nullptr);
            }
            layer.auto_sequence = std::move(sequence);
        }
    }
    if (const auto it = j.find("max_order_volume"); it != j.end()) {
        if (it->is_null()) {
            layer.max_order_volume.reset();
        } else {
            std::int32_t volume = 0;
            if (auto err = decode_trading_rules_int32(*it, "max_order_volume", &volume)) {
                throw nlohmann::json::other_error::create(501, *err, nullptr);
            }
            layer.max_order_volume = volume;
        }
    }
    if (const auto it = j.find("max_order_value"); it != j.end()) {
        if (it->is_null()) {
            layer.max_order_value.reset();
        } else {
            double value = 0.0;
            if (auto err = decode_trading_rules_double(*it, "max_order_value", &value)) {
                throw nlohmann::json::other_error::create(501, *err, nullptr);
            }
            layer.max_order_value = value;
        }
    }
}

/// nlohmann ADL 接缝：让 `std::map<std::string, TradingRulesLayer>` 这类容器字段
/// （`TdConfig::product_rules` / `instrument_rules`）能被宏生成的序列化直接使用。
/// 与上面两个具名函数是同一份实现，不构成第二套。
inline void to_json(nlohmann::json& j, const TradingRulesLayer& layer) {
    j = trading_rules_layer_to_json(layer);
}
inline void from_json(const nlohmann::json& j, TradingRulesLayer& layer) {
    trading_rules_layer_from_json(j, layer);
}

/// 把一个增量补丁应用到一层（**用于配置 op**：违反「整次不生效」的即抛
/// `std::invalid_argument`）。
///
/// 补丁语义（契约 td-config §2.1 的 `rules` 子对象）：
/// - 字段缺失 = 保留旧值；
/// - 字段为 `null` = 清除该字段的本层覆盖（回到继承上层）；
/// - 字段有值 = 覆盖。
///
/// @throws std::invalid_argument 补丁不是对象 / 字段类型不符 / 顺序表元素名非法或超过
///   `AutoSequence::kMaxElements`。**取值范围**（负数、非有限值）不在这里判——它在
///   {@link validate_trading_rules_layer} 里判，与「校验先于落盘」的时序一致。
void apply_trading_rules_patch(TradingRulesLayer* layer, const nlohmann::json& patch);

/// 品种 / 合约键的长度上限（CTP `TThostFtdcProductIDType[41]` /
/// `TThostFtdcInstrumentIDType[81]` 的可用长度，去掉 NUL）。
inline constexpr std::size_t kMaxProductIdBytes = 40;
inline constexpr std::size_t kMaxInstrumentIdBytes = 80;

/// 品种 / 合约键的静态校验（非空 / 不超上限 / ASCII 可见字符 `0x21..0x7e`）。
/// 返回 `nullopt` = 合法；否则为简短原因——**不含 `k=v`**，由调用方放进 `detail="..."` 里
/// （原因里再嵌一层 `| k=v` 会让日志字段切分歧义）。
///
/// **为什么校验而不是静默丢弃**：丢一条规则会让某个品种悄悄回到全局默认顺序，而用户在
/// 配置里明明写了——这是最难诊断的一类漂移。
[[nodiscard]] std::optional<std::string> validate_trading_rules_key(std::string_view key,
                                                                    std::size_t max_bytes);

/// 一层规则的静态校验（配置落盘前调用；返回错误消息 = 不通过）。
/// 覆盖阈值非负有限、品种/合约键合法、顺序表元素名合法，以及 **AUTO 顺序表的四条语义规则**
/// （非空 / 以开仓结尾 / 不重复 / 开仓不在非末尾，#581）。语义规则复用
/// `is_valid_auto_sequence`（唯一真相源）。任一不通过 → 整次配置 op 不生效。
[[nodiscard]] std::optional<std::string> validate_trading_rules_layer(
    const TradingRulesLayer& layer);

// ============================================================================
// 出厂默认
// ============================================================================

/// 出厂默认 AUTO 顺序表 `[平昨, 平今, 开仓]`（ADR 0069 决策 4）。
///
/// **为什么默认值在配置层而不在规划层**（`td_order_plan.h` 的 `OrderPlanRules` 注释）：
/// 规划层看到空表只能拒单，替调用方猜一个默认顺序会把配置缺陷静默变成交易行为。默认值
/// 属「配置三层都未写」的合并结果，因此由本层在拍平时给出。
///
/// 默认方向与交易所实际「先开先平」的扣减方向一致（ADR 0069 决策 4）；股指等平今显著更贵
/// 的品种用品种层覆盖成 `[平昨, 开仓]` 即可。
[[nodiscard]] AutoSequence factory_default_auto_sequence() noexcept;

// ============================================================================
// 拍平结果（不可变规则块）
// ============================================================================

/// 一个合约拍平后的完整交易规则（下单热路径一次指针解引用拿全）。
///
/// **一经生成即不可变**（ADR 0068 决策 6）：`TradingRulesSnapshot` 只 intern 新块，从不修改
/// 已生成的块；配置变更时整体替换指针。因此并发场景下（本进程是单线程主循环，规则只为
/// 将来可能出现的工作线程预留这条性质）读者看到的永远是完整的一份。
///
/// 结构尺寸受 `static_assert` 守卫：它会被每个合约（实测 17465 条）间接引用，膨胀直接反映
/// 到 arena 内存与 cache 压力上。
struct ResolvedRules {
    /// 下单规划规则（#576）：**内嵌**而非另立一份 AUTO 顺序表定义。
    OrderPlanRules order_plan_rules;
    /// 风控开关的**有效值**（ADR 0068 决策 9）：账户级 `risk_control_enabled` 是「输入」，
    /// 这里是「拍平后的有效值」。本轮不引入品种级风控开关，因此它不参与三层合并。
    /// 消费方是 `OrderManager::place_order`（填 `RiskContext::enabled`，#584）。
    bool risk_enabled = false;
    /// 单笔手数上限，`0` = 不检查。消费方是 `check_order_risk`（#584）。
    std::int32_t max_order_volume = 0;
    /// 单笔金额上限（`volume × price × volume_multiple`），`0` = 不检查。消费方是
    /// `check_order_risk`（#584）。`double` 而非 `int32_t`：见
    /// `TradingRulesLayer::max_order_value`。
    double max_order_value = 0.0;
};

/// **默认值 = 不检查，判据编译期可查**（ADR 0068 决策 9）：把「未配置」映射成非零阈值或
/// 默认开启风控，上线即对所有账户拒单，而没有可调 UI 能修（可调 UI 在 #587 才建）。
/// 这三条 `static_assert` 是那条决策的机器判据——改默认值会在这里编译失败，不靠注释约束。
static_assert(!ResolvedRules{}.risk_enabled, "risk interception must default to disabled");
static_assert(ResolvedRules{}.max_order_volume == 0,
              "unconfigured volume limit must mean no check");
static_assert(ResolvedRules{}.max_order_value == 0.0,
              "unconfigured value limit must mean no check");

/// 规则块尺寸守卫：拍平结果是「每合约一个指针」的目标，块本身必须小。
/// 当前实测 24B（`OrderPlanRules` 4B + bool + int32 + double，按 8 对齐）。
/// 未来加字段时先看 ADR 0068 决策 5 的实测代价，再决定是否仍适合按内容去重 intern。
static_assert(sizeof(ResolvedRules) <= 32,
              "resolved rule block must stay small: it is interned per distinct rule set");

// ============================================================================
// 不可变规则块 arena（按内容去重）
// ============================================================================

/// 规则块 arena：相同内容的规则只保留一份，返回稳定指针。
///
/// **为什么要去重**：一次拍平要给 17465 个合约挂指针，但绝大多数合约解析出的是同一份规则
/// （全局层）。逐合约新建块会让 arena 变成 17465 × 块大小（约 420KB/账户）且毫无信息量；
/// 按内容去重后块数 = 实际出现的不同规则组合数（通常 1~几十）。
///
/// 指针稳定性：块存在 `std::deque` 里（push_back 不搬移既有元素），因此已发出的指针在
/// arena 生命周期内恒有效。
///
/// 线程安全：**非线程安全**。本进程的配置变更与下单在同一线程（`TdApi::run` 单事件循环），
/// 只有一条写入路径。
class RulesArena {
public:
    /// 返回内容等价块的稳定指针（首次出现时存入新块）。
    [[nodiscard]] const ResolvedRules* intern(const ResolvedRules& rules);

    /// 已 intern 的不同规则块数（日志/测试用：拍平实际产生的规则组合数）。
    [[nodiscard]] std::size_t size() const noexcept { return blocks_.size(); }

private:
    /// 去重键：显式列出参与比较的字段（**不比较结构体字节**——padding 未定义，逐字节比较
    /// 会把内容相同的块判成不同）。
    struct Key {
        std::array<dztrader::PositionEffect, AutoSequence::kMaxElements> elements{};
        std::uint8_t size = 0;
        bool risk_enabled = false;
        std::int32_t max_order_volume = 0;
        double max_order_value = 0.0;

        [[nodiscard]] bool operator==(const Key& other) const noexcept;
    };
    struct KeyHash {
        [[nodiscard]] std::size_t operator()(const Key& key) const noexcept;
    };

    static Key make_key(const ResolvedRules& rules) noexcept;

    std::deque<ResolvedRules> blocks_;
    std::unordered_map<Key, const ResolvedRules*, KeyHash> index_;
};

// ============================================================================
// 不可变规则快照（= 一次拍平的结果：三层配置 + 账户风控输入）
// ============================================================================

/// 交易规则快照：一份配置在某个账户上「拍平」后的只读视图。
///
/// 生命周期与所有权：`TdApi` 在配置保存成功后重建快照并**整体替换**每个会话持有的
/// `shared_ptr`；会话把指针挂到合约表上。因此「替换」是原子的（换指针），且旧快照在最后
/// 一个持有者释放前一直有效——正在处理的那笔下单读到的是完整的一份。
///
/// **账户维度**：`risk_enabled` 来自该账户的 `risk_control_enabled`，因此每个
/// `AccountSession` 各持一份快照（三层规则部分完全相同，重复解析的代价是配置变更时的几次
/// map 查找，可忽略）。
class TradingRulesSnapshot {
public:
    /// @param global 全局层（= `TdConfig::ext.rules`）
    /// @param products 品种层（key = `ProductID`）
    /// @param instruments 合约层（key = `InstrumentID`）
    /// @param account_risk_enabled 该账户的 `risk_control_enabled`（风控开关的输入）
    TradingRulesSnapshot(TradingRulesLayer global,
                         TradingRulesLayerMap products,
                         TradingRulesLayerMap instruments,
                         bool account_risk_enabled);

    /// 按合约解析出扁平规则（`ProductID` 用于品种层查找，`InstrumentID` 用于合约层查找）。
    ///
    /// 合并顺序：合约层 > 品种层 > 全局层 > 出厂默认（仅 AUTO 顺序表有出厂默认；阈值与
    /// 风控开关的默认分别是 `0`（不检查）与账户输入）。
    ///
    /// 结果按内容去重后返回稳定指针；同一快照内内容相同的合约拿到同一个指针。
    [[nodiscard]] const ResolvedRules* resolve(std::string_view product_code,
                                               std::string_view instrument_id) const;

    /// 本次拍平产生的不同规则块数（诊断/测试用）。
    [[nodiscard]] std::size_t rule_block_count() const noexcept { return arena_.size(); }

    /// 全局层（测试与诊断用；合并语义的可见入口）。
    [[nodiscard]] const TradingRulesLayer& global_layer() const noexcept { return global_; }

private:
    TradingRulesLayer global_;
    TradingRulesLayerMap products_;
    TradingRulesLayerMap instruments_;
    bool account_risk_enabled_ = false;
    /// `resolve` 是 const 但需要缓存（同一个快照内内容相同的合约共用一块）：arena 是
    /// 逻辑上的「只增不改」容器，因此 `mutable` 不破坏快照的不可变性。
    mutable RulesArena arena_;
};

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_TRADING_RULES_H_
