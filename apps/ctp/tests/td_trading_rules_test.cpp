/**
 * @file td_trading_rules_test.cpp
 * @brief 三层交易规则的合并语义与拍平机制（#579 / ADR 0068）。
 *
 * 本目标只测**纯逻辑**（不碰 CTP、不碰会话）：层合并、出厂默认、按内容去重的不可变规则块。
 * 会话级的「装载期挂指针 / 配置变更后整表重挂」在 `td_place_order_validation_test` 里测（那里
 * 有真合约表）；配置写入的原子性在 `td_config_commit_test` 里测。
 *
 * 为什么这个文件值得存在：本票最容易被写错的正是「层合并」——用结构体默认值表达「没写」
 * 会让品种层只配一项就把其余字段静默清零。AC 明确要求这条用**显式用例钉死**，所以每个
 * 合并方向（品种只配一项 / 显式 0 / 合约覆盖品种 / 三层都没配）各一条，且期望**手写**，
 * 不调用被测实现的其它函数生成。
 */

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "td/td_order_plan.h"
#include "td/td_trading_rules.h"

namespace dztrader::ctp {
namespace {

/// 便捷构造：把元素列表变成一层配置（顺序表已写完 = `auto_sequence` 有值）。
TradingRulesLayer layer_with_sequence(std::vector<dztrader::PositionEffect> sequence) {
    TradingRulesLayer layer;
    layer.auto_sequence = std::move(sequence);
    return layer;
}

/// 便捷构造：只配阈值的一层。
TradingRulesLayer layer_with_limits(std::optional<std::int32_t> volume,
                                    std::optional<double> value) {
    TradingRulesLayer layer;
    layer.max_order_volume = volume;
    layer.max_order_value = value;
    return layer;
}

/// 把 `AutoSequence` 还原成便于断言的 vector（断言失败信息可读）。
std::vector<dztrader::PositionEffect> sequence_of(const AutoSequence& sequence) {
    std::vector<dztrader::PositionEffect> out;
    for (std::size_t i = 0; i < sequence.size; ++i) {
        out.push_back(sequence.elements[i]);
    }
    return out;
}

/// 一个快照（默认：三层都没配、账户风控关）。
std::unique_ptr<TradingRulesSnapshot> make_snapshot(TradingRulesLayer global = {},
                                                    TradingRulesLayerMap products = {},
                                                    TradingRulesLayerMap instruments = {},
                                                    bool risk_enabled = false) {
    return std::make_unique<TradingRulesSnapshot>(std::move(global), std::move(products),
                                                  std::move(instruments), risk_enabled);
}

// ============================================================================
// 出厂默认（ADR 0069 决策 4）
// ============================================================================

TEST(TradingRulesTest, NoLayerConfiguredUsesFactoryDefaultSequence) {
    const auto snapshot = make_snapshot();
    const ResolvedRules* rules = snapshot->resolve("IF", "IF2606");
    ASSERT_NE(rules, nullptr);
    // 手写期望：[平昨, 平今, 开仓]（ADR 0069 决策 4）。
    EXPECT_EQ(sequence_of(rules->order_plan_rules.auto_sequence),
              (std::vector<dztrader::PositionEffect>{dztrader::PositionEffect::CloseYesterday,
                                                     dztrader::PositionEffect::CloseToday,
                                                     dztrader::PositionEffect::Open}));
    // 阈值默认 0 = 不检查（ADR 0068 决策 9：写错方向 = 上线即对所有账户拒单）。
    EXPECT_EQ(rules->max_order_volume, 0);
    EXPECT_EQ(rules->max_order_value, 0.0);
    EXPECT_FALSE(rules->risk_enabled);
}

TEST(TradingRulesTest, FactoryDefaultIsAValidAutoSequence) {
    // 出厂默认必须能通过规划层的顺序表校验（否则每笔 AUTO 都会以 InvalidRules 拒单，
    // 而配置界面显示「一切正常」）。
    EXPECT_TRUE(is_valid_auto_sequence(factory_default_auto_sequence()));
}

// ============================================================================
// 合并语义（本票 AC 的显式用例）
// ============================================================================

TEST(TradingRulesTest, ProductConfiguringOneFieldInheritsOtherFieldsFromGlobal) {
    // 用户场景（AC 原文）：全局配好整套规则，品种层只想改「单笔手数上限」。
    // 若用结构体默认值表达「没写」，品种层这唯一一项会把顺序表静默清零 → AUTO 全部拒单。
    TradingRulesLayer global;
    global.auto_sequence = std::vector<dztrader::PositionEffect>{
        dztrader::PositionEffect::CloseToday, dztrader::PositionEffect::Open};
    global.max_order_volume = 10;
    global.max_order_value = 2'000'000.0;

    TradingRulesLayerMap products;
    products["IF"] = layer_with_limits(5, std::nullopt);  // 只写手数上限

    const auto snapshot = make_snapshot(global, products);
    const ResolvedRules* rules = snapshot->resolve("IF", "IF2606");
    ASSERT_NE(rules, nullptr);

    // 品种层写了的手数上限生效……
    EXPECT_EQ(rules->max_order_volume, 5);
    // ……其余字段继承全局层，**不被清零**。
    EXPECT_EQ(sequence_of(rules->order_plan_rules.auto_sequence),
              (std::vector<dztrader::PositionEffect>{dztrader::PositionEffect::CloseToday,
                                                     dztrader::PositionEffect::Open}));
    EXPECT_EQ(rules->max_order_value, 2'000'000.0);
}

TEST(TradingRulesTest, InstrumentOverridesProductWhichOverridesGlobal) {
    TradingRulesLayer global;
    global.max_order_volume = 100;
    global.max_order_value = 5'000'000.0;

    TradingRulesLayerMap products;
    TradingRulesLayer product;
    product.max_order_volume = 50;  // 覆盖全局
    product.auto_sequence = std::vector<dztrader::PositionEffect>{
        // 覆盖全局（全局没配，等于补全局空位）
        dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::Open};
    products["IF"] = product;

    TradingRulesLayerMap instruments;
    TradingRulesLayer instrument;
    instrument.max_order_volume = 20;  // 覆盖品种
    instruments["IF2606"] = instrument;

    const auto snapshot = make_snapshot(global, products, instruments);
    const ResolvedRules* rules = snapshot->resolve("IF", "IF2606");
    ASSERT_NE(rules, nullptr);
    EXPECT_EQ(rules->max_order_volume, 20);          // 合约层胜出
    EXPECT_EQ(rules->max_order_value, 5'000'000.0);  // 三层都没写 → 全局
    EXPECT_EQ(sequence_of(rules->order_plan_rules.auto_sequence),
              (std::vector<dztrader::PositionEffect>{dztrader::PositionEffect::CloseYesterday,
                                                     dztrader::PositionEffect::Open}));

    // 同品种的另一个合约只受品种层与全局层影响。
    const ResolvedRules* other = snapshot->resolve("IF", "IF2612");
    ASSERT_NE(other, nullptr);
    EXPECT_EQ(other->max_order_volume, 50);
    EXPECT_EQ(sequence_of(other->order_plan_rules.auto_sequence),
              (std::vector<dztrader::PositionEffect>{dztrader::PositionEffect::CloseYesterday,
                                                     dztrader::PositionEffect::Open}));

    // 别的品种只看全局层。
    const ResolvedRules* rb = snapshot->resolve("rb", "rb2701");
    ASSERT_NE(rb, nullptr);
    EXPECT_EQ(rb->max_order_volume, 100);
    // 全局没配顺序表 → 出厂默认（不是「被品种层的表影响」）。
    EXPECT_EQ(sequence_of(rb->order_plan_rules.auto_sequence),
              (std::vector<dztrader::PositionEffect>{dztrader::PositionEffect::CloseYesterday,
                                                     dztrader::PositionEffect::CloseToday,
                                                     dztrader::PositionEffect::Open}));
}

TEST(TradingRulesTest, ExplicitZeroIsNotAbsent) {
    // 「显式配成 0」= 本层起不检查；「没配」= 继承上层。两者在类型上就是两件事
    // （optional 有值 vs 无值），这是本票「禁止用结构体默认值表达没写」的直接判据。
    TradingRulesLayer global;
    global.max_order_volume = 100;

    TradingRulesLayerMap products;
    products["IF"] = layer_with_limits(0, std::nullopt);  // 显式 0 = 该品种不检查手数

    const auto snapshot = make_snapshot(global, products);
    const ResolvedRules* rules = snapshot->resolve("IF", "IF2606");
    ASSERT_NE(rules, nullptr);
    EXPECT_EQ(rules->max_order_volume, 0) << "explicit zero must win over the inherited limit";
}

TEST(TradingRulesTest, ExplicitEmptySequenceOverridesInsteadOfFallingBackToDefault) {
    // 「写了空表」不是「没写」：它必须覆盖上层并被原样保留，让配置校验（#581）能把非法配置
    // 判出来。若这里静默回落到出厂默认，用户配的空表就成了「悄悄按默认顺序下单」。
    TradingRulesLayer global =
        layer_with_sequence({dztrader::PositionEffect::CloseToday, dztrader::PositionEffect::Open});
    TradingRulesLayerMap products;
    products["IF"].auto_sequence = std::vector<dztrader::PositionEffect>{};  // 显式空数组

    const auto snapshot = make_snapshot(global, products);
    const ResolvedRules* rules = snapshot->resolve("IF", "IF2606");
    ASSERT_NE(rules, nullptr);
    EXPECT_EQ(rules->order_plan_rules.auto_sequence.size, 0);
    // 而其它品种仍用全局层。
    EXPECT_EQ(sequence_of(snapshot->resolve("rb", "rb2701")->order_plan_rules.auto_sequence),
              (std::vector<dztrader::PositionEffect>{dztrader::PositionEffect::CloseToday,
                                                     dztrader::PositionEffect::Open}));
}

// ============================================================================
// 风控开关：账户级输入，不经三层合并（ADR 0068 决策 9）
// ============================================================================

TEST(TradingRulesTest, RiskEnabledComesFromAccountInputNotFromLayers) {
    // 本轮不引入品种级风控开关：无论三层配了什么，有效值都等于账户级 risk_control_enabled。
    // 这条钉住「不存在两个独立开关」（否则会出现「账户关、品种开」需要额外裁决的组合）。
    TradingRulesLayer global;
    global.max_order_volume = 10;
    TradingRulesLayerMap products;
    products["IF"] = layer_with_limits(1, 1.0);

    const auto enabled = make_snapshot(global, products, {}, /*risk_enabled=*/true);
    EXPECT_TRUE(enabled->resolve("IF", "IF2606")->risk_enabled);
    EXPECT_TRUE(enabled->resolve("rb", "rb2701")->risk_enabled);

    const auto disabled = make_snapshot(global, products, {}, /*risk_enabled=*/false);
    EXPECT_FALSE(disabled->resolve("IF", "IF2606")->risk_enabled);
}

// ============================================================================
// 拍平结果的性质：按内容去重 + 不可变（ADR 0068 决策 5/6）
// ============================================================================

TEST(TradingRulesTest, SameResolvedContentSharesOneImmutableBlock) {
    // 17465 个合约绝大多数解析出同一份规则。逐合约新建块会让 arena 变成 17465 份拷贝，
    // 而「换规则 = 换指针」的前提是同内容共用一个块。
    TradingRulesLayer global;
    global.max_order_volume = 10;
    const auto snapshot = make_snapshot(global);

    const ResolvedRules* a = snapshot->resolve("IF", "IF2606");
    const ResolvedRules* b = snapshot->resolve("rb", "rb2701");
    const ResolvedRules* c = snapshot->resolve("", "");  // 品种/合约都查不到
    ASSERT_NE(a, nullptr);
    EXPECT_EQ(a, b) << "instruments resolving to the same rules must share one block";
    EXPECT_EQ(a, c);
    EXPECT_EQ(snapshot->rule_block_count(), 1u);

    // 不同内容 → 不同块。
    TradingRulesLayerMap products;
    products["IF"] = layer_with_limits(3, std::nullopt);
    const auto two = make_snapshot(global, products);
    const ResolvedRules* if_rules = two->resolve("IF", "IF2606");
    const ResolvedRules* rb_rules = two->resolve("rb", "rb2701");
    EXPECT_NE(if_rules, rb_rules);
    EXPECT_EQ(two->rule_block_count(), 2u);
}

TEST(TradingRulesTest, ResolvingOtherInstrumentsDoesNotMutateExistingBlocks) {
    // 同一个 arena 里继续解析别的合约时，已发出的块不得被改写（ADR 0068 决策 6：
    // 「规则块一经生成即不可变」）。若实现是「原地填字段再返回」，这条会红。
    TradingRulesLayer global;
    global.max_order_volume = 10;
    TradingRulesLayerMap products;
    products["IF"].max_order_volume = 3;
    const auto snapshot = make_snapshot(global, products);

    const ResolvedRules* first = snapshot->resolve("IF", "IF2606");
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->max_order_volume, 3);

    // 解析一批内容不同的合约（会 intern 新块）。
    for (int i = 0; i < 5; ++i) {
        const ResolvedRules* other = snapshot->resolve("rb", "rb270" + std::to_string(i));
        ASSERT_NE(other, nullptr);
        EXPECT_EQ(other->max_order_volume, 10);
        EXPECT_NE(other, first);
    }

    EXPECT_EQ(first->max_order_volume, 3) << "an already-handed-out block must never be mutated";
}

// ============================================================================
// JSON / 补丁语义
// ============================================================================

TEST(TradingRulesLayerJsonTest, RoundTripsConfiguredFieldsAndOmitsUnsetOnes) {
    TradingRulesLayer layer;
    layer.auto_sequence = std::vector<dztrader::PositionEffect>{
        dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::Open};
    layer.max_order_volume = 7;

    const nlohmann::json j = trading_rules_layer_to_json(layer);
    // 未配置字段**不写键**（上报 payload 是配置镜像；写 null 会与补丁的 null 语义混淆）。
    EXPECT_FALSE(j.contains("max_order_value"));
    EXPECT_EQ(j["auto_sequence"], nlohmann::json::array({"CloseYesterday", "Open"}));
    EXPECT_EQ(j["max_order_volume"], 7);

    TradingRulesLayer parsed;
    trading_rules_layer_from_json(j, parsed);
    ASSERT_TRUE(parsed.auto_sequence.has_value());
    EXPECT_EQ(*parsed.auto_sequence,
              (std::vector<dztrader::PositionEffect>{dztrader::PositionEffect::CloseYesterday,
                                                     dztrader::PositionEffect::Open}));
    EXPECT_EQ(*parsed.max_order_volume, 7);
    EXPECT_FALSE(parsed.max_order_value.has_value());
}

TEST(TradingRulesLayerJsonTest, UnknownSequenceElementIsRejected) {
    // 静默丢弃会让「我配了平今」变成「没配」，而默认顺序的方向与它相反。
    TradingRulesLayer layer;
    const nlohmann::json j = {
        {"auto_sequence", nlohmann::json::array({"CloseYesterday", "Close"})}};
    EXPECT_THROW(trading_rules_layer_from_json(j, layer), nlohmann::json::exception);
}

TEST(TradingRulesLayerJsonTest, SequenceLongerThanThreeIsRejected) {
    TradingRulesLayer layer;
    const nlohmann::json j = {
        {"auto_sequence", nlohmann::json::array({"Open", "CloseToday", "CloseYesterday", "Open"})}};
    EXPECT_THROW(trading_rules_layer_from_json(j, layer), nlohmann::json::exception);
}

TEST(TradingRulesLayerJsonTest, PatchNullClearsFieldAndMissingKeepsIt) {
    TradingRulesLayer layer;
    layer.max_order_volume = 10;
    layer.max_order_value = 100.0;

    // 缺失字段保留旧值。
    apply_trading_rules_patch(&layer, nlohmann::json::object());
    EXPECT_EQ(*layer.max_order_volume, 10);
    EXPECT_EQ(*layer.max_order_value, 100.0);

    // null = 清除本层覆盖（回到继承上层）。没有这条就永远无法「改回继承」。
    apply_trading_rules_patch(&layer, nlohmann::json{{"max_order_volume", nullptr}});
    EXPECT_FALSE(layer.max_order_volume.has_value());
    EXPECT_EQ(*layer.max_order_value, 100.0);

    // 有值 = 覆盖。
    apply_trading_rules_patch(&layer,
                              nlohmann::json{{"max_order_volume", 3}, {"max_order_value", 5.5}});
    EXPECT_EQ(*layer.max_order_volume, 3);
    EXPECT_EQ(*layer.max_order_value, 5.5);
}

TEST(TradingRulesLayerJsonTest, PatchRejectsOutOfRangeIntegersWithoutJsonException) {
    // 客户端可以发任意整数。超 int32 / 超 int64 的取值必须走本层的 invalid_argument
    // （配置 op 的失败面），不能是 nlohmann 的 out_of_range 穿透到主循环。
    TradingRulesLayer layer;
    EXPECT_THROW(
        apply_trading_rules_patch(&layer, nlohmann::json{{"max_order_volume", 4294967296LL}}),
        std::invalid_argument);
    EXPECT_THROW(apply_trading_rules_patch(
                     &layer, nlohmann::json{{"max_order_volume", 18446744073709551615ULL}}),
                 std::invalid_argument);
    // 边界值本身合法。
    apply_trading_rules_patch(&layer, nlohmann::json{{"max_order_volume", 2147483647LL}});
    EXPECT_EQ(*layer.max_order_volume, 2147483647);
}

TEST(TradingRulesLayerJsonTest, PatchRejectsWrongTypes) {
    TradingRulesLayer layer;
    EXPECT_THROW(apply_trading_rules_patch(&layer, nlohmann::json::array()), std::invalid_argument);
    EXPECT_THROW(apply_trading_rules_patch(&layer, nlohmann::json{{"max_order_volume", "10"}}),
                 std::invalid_argument);
    EXPECT_THROW(apply_trading_rules_patch(&layer, nlohmann::json{{"max_order_value", "1.5"}}),
                 std::invalid_argument);
}

// ============================================================================
// 键与层校验
// ============================================================================

TEST(TradingRulesValidateTest, KeyRules) {
    EXPECT_FALSE(validate_trading_rules_key("IF", kMaxProductIdBytes).has_value());
    EXPECT_TRUE(validate_trading_rules_key("", kMaxProductIdBytes).has_value());
    EXPECT_TRUE(validate_trading_rules_key(std::string(41, 'A'), kMaxProductIdBytes).has_value());
    EXPECT_FALSE(validate_trading_rules_key(std::string(40, 'A'), kMaxProductIdBytes).has_value());
    EXPECT_TRUE(validate_trading_rules_key("IF 2606", kMaxInstrumentIdBytes).has_value());
    EXPECT_TRUE(validate_trading_rules_key("IF\t2606", kMaxInstrumentIdBytes).has_value());
}

TEST(TradingRulesValidateTest, LayerRejectsNegativeAndNonFiniteThresholds) {
    TradingRulesLayer negative_volume;
    negative_volume.max_order_volume = -1;
    EXPECT_TRUE(validate_trading_rules_layer(negative_volume).has_value());

    TradingRulesLayer negative_value;
    negative_value.max_order_value = -0.5;
    EXPECT_TRUE(validate_trading_rules_layer(negative_value).has_value());

    // NaN/inf 在比较里恒假 = 「配置看着生效却什么都没拦住」，属最难诊断的形态。
    TradingRulesLayer nan_value;
    nan_value.max_order_value = std::numeric_limits<double>::quiet_NaN();
    EXPECT_TRUE(validate_trading_rules_layer(nan_value).has_value());

    TradingRulesLayer ok;
    ok.max_order_volume = 0;  // 0 = 不检查，合法
    ok.max_order_value = 0.0;
    EXPECT_FALSE(validate_trading_rules_layer(ok).has_value());
}

TEST(TradingRulesValidateTest, AutoSequenceSemanticRulesRejectedAtConfigWriteTime) {
    // #581 / ADR 0069 决策 3：四条语义规则（非空 / 以开仓结尾 / 不重复 / 开仓不在末尾）在
    // **配置写入期**执行，复用规划层的 `is_valid_auto_sequence`（唯一真相源）。
    //
    // 为什么这条用例必须有：配置期拒绝是 `validate_trading_rules_layer` 里的一个分支，
    // 若有人把它删掉，规划层仍会 fail-closed 拒单（运行时），所有其它用例照样绿——
    // 只有本用例能证明「写入期就拒了、坏配置进不了盘」。
    const auto layer_with = [](std::vector<dztrader::PositionEffect> seq) {
        TradingRulesLayer layer;
        layer.auto_sequence = std::move(seq);
        return layer;
    };

    // 五条非法配置（票面 AC 的「五条」= 决策 3 的四条规则展开，空表与两种不以开仓结尾各算一条）：
    EXPECT_TRUE(validate_trading_rules_layer(layer_with({})).has_value())
        << "empty sequence must be rejected";
    EXPECT_TRUE(validate_trading_rules_layer(layer_with({dztrader::PositionEffect::CloseToday}))
                    .has_value())
        << "a sequence not ending with Open must be rejected";
    EXPECT_TRUE(validate_trading_rules_layer(layer_with({dztrader::PositionEffect::CloseYesterday,
                                                         dztrader::PositionEffect::CloseToday}))
                    .has_value())
        << "two close elements without a trailing Open must be rejected";
    EXPECT_TRUE(validate_trading_rules_layer(layer_with({dztrader::PositionEffect::CloseToday,
                                                         dztrader::PositionEffect::CloseToday,
                                                         dztrader::PositionEffect::Open}))
                    .has_value())
        << "duplicate elements must be rejected";
    EXPECT_TRUE(validate_trading_rules_layer(layer_with({dztrader::PositionEffect::Open,
                                                         dztrader::PositionEffect::CloseToday}))
                    .has_value())
        << "Open outside the last position must be rejected";

    // 四种合法配置 + `[开仓]`（ADR 0069 决策 3 的可执行规则允许空前缀）必须通过。
    for (const auto& legal :
         {std::vector<dztrader::PositionEffect>{dztrader::PositionEffect::Open},
          {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::Open},
          {dztrader::PositionEffect::CloseToday, dztrader::PositionEffect::Open},
          {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
           dztrader::PositionEffect::Open},
          {dztrader::PositionEffect::CloseToday, dztrader::PositionEffect::CloseYesterday,
           dztrader::PositionEffect::Open}}) {
        EXPECT_FALSE(validate_trading_rules_layer(layer_with(legal)).has_value())
            << "a legal sequence must pass config-time validation";
    }

    // 超长（> 3）同样由写入期拒绝：`AutoSequence` 是定长 3，装不下的配置不能静默截断。
    EXPECT_TRUE(validate_trading_rules_layer(layer_with({dztrader::PositionEffect::CloseYesterday,
                                                         dztrader::PositionEffect::CloseToday,
                                                         dztrader::PositionEffect::CloseYesterday,
                                                         dztrader::PositionEffect::Open}))
                    .has_value())
        << "a sequence longer than AutoSequence::kMaxElements must be rejected";
}

}  // namespace
}  // namespace dztrader::ctp
