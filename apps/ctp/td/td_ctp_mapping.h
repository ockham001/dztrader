#ifndef DZTRADER_CTP_TD_CTP_MAPPING_H_
#define DZTRADER_CTP_TD_CTP_MAPPING_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include <ThostFtdcUserApiStruct.h>

#include <dztrader/core/core_struct.h>         // dztrader::OrderReq
#include <dztrader/types.h>                    // dztrader::OrderStatus/dztrader::PriceType
#include <dztrader/structs.h>                  // dztrader::TradingAccount
#include <dztrader/marketstore/instruments.h>  // marketstore::InstrumentRecord

#include "td/td_account_session_pure.h"  // CancelContext (撤单定位字段)
#include "td/td_persist_records.h"       // OrderRecord/TradeRecord (组合扩展 strategy_api POD)

namespace dztrader::ctp {

/// 拍平后的交易规则块（#579 / ADR 0068 决策 5）。合约表只存指向它的指针，不内联内容——
/// 定义见 `td/td_trading_rules.h`（本头只前向声明，避免把规则层拖进映射层的编译依赖）。
struct ResolvedRules;

/// CTP 价格类型三元组 (LimitPriceType + TimeCondition + VolumeCondition).
/// 三个字段共同决定 CTP 下单语义, 不能单独使用.
struct OrderTypeTriplet {
    char limit_price_type;  ///< 'LimitPrice' / 'AnyPrice' / 'BestPrice' 等
    char time_condition;    ///< 'GFD' / 'IOC' 等
    char volume_condition;  ///< 'AnyVolume' / 'MinVolume' / 'CV' 等
};

/// 下单时构建 CTP InputOrderField 所需的上下文.
/// OrderManager 维护 order_ref 递增序列, 转换时通过此结构传入.
struct OrderBuildContext {
    std::string account_id;   ///< 账户 ID（柜台的 InvestorID 与 UserID 同值，ADR 0056）
    int64_t order_ref = 0;    ///< CTP OrderRef (12 位数字字符串)
    int32_t request_id = 0;   ///< CTP RequestID
    std::string exchange_id;  ///< 交易所代码 (CFFEX/SHFE/...)
};

/// 撤单请求构建上下文: 账户身份 + 报单操作引用 + 请求编号.
/// 定位字段（OrderSysID / OrderRef / FrontID / SessionID / ExchangeID / InstrumentID）
/// 在 `CancelContext` 里（td_account_session_pure.h），由下单 / 回报 / 登录日装载登记.
struct CancelBuildContext {
    std::string account_id;        ///< 柜台 InvestorID 与 UserID 同值 (ADR 0056)
    std::string broker_id;         ///< 经纪商代码
    int32_t order_action_ref = 0;  ///< 报单操作引用 (会话内递增; CTP 必填)
    int32_t request_id = 0;        ///< 请求编号 (nRequestID 同值写进结构体)
};

/// 撤单定位方式 (契约 td-order「撤单定位语义」).
enum class CancelLocator : uint8_t {
    None = 0,        ///< 两条路都不可用: 本地失败, 不发请求 (调用方记 ERROR, 不静默)
    OrderSysId = 1,  ///< 方式 A: OrderSysID + ExchangeID (与会话无关, 重连/重启后仍有效)
    OrderRef = 2,    ///< 方式 B: FrontID + SessionID + OrderRef (会话级兜底)
};

/// 该上下文可用的定位方式: 方式 A 优先, 否则方式 B, 都没有 = None.
CancelLocator choose_cancel_locator(const CancelContext& ctx) noexcept;

/// 构造 CTP 撤单请求 (全部公共必填字段 + 选中的定位字段).
///
/// 公共必填 (CTP 原文): BrokerID / InvestorID / UserID / InstrumentID / ExchangeID /
/// ActionFlag / OrderActionRef。方式 A 下**不填** OrderRef / FrontID / SessionID ——
/// 那两个是会话级字段, 重连后已作废, 混进请求只会让柜台按方式 B 理解.
///
/// @return nullopt = 无可用定位方式, 或 ExchangeID / InstrumentID 缺失; 调用方本地失败并
///   记录, 不发请求 —— 半填的撤单请求只会被柜台拒绝, 还白占柜台流控配额.
std::optional<CThostFtdcInputOrderActionField> to_input_order_action_field(
    const CancelContext& ctx, const CancelBuildContext& build_ctx) noexcept;

// ============================================================================
// 账户身份字段 (ADR 0056)
// ============================================================================
// CTP 的 UserID（认证 / 登录）与 InvestorID（下单 / 撤单 / 结算确认）都取同一个账户 ID
// （柜台真实投资者代码），不再有独立的用户代码字段。集中成唯一填充入口，避免将来又拆出
// 第二个来源；超长由配置校验（≤12 字节）保证，填充层非截断模式兜底。

/// 把账户 ID 写入 CTP 身份字段（`UserID` 或 `InvestorID`）。
/// 调用点：认证 / 登录请求填 `UserID`；撤单 / 结算确认请求填 `InvestorID`。
void fill_account_id(char* field, std::size_t capacity, const std::string& account_id) noexcept;

// ============================================================================
// 纯函数: 时间/日期解析
// ============================================================================

/// 解析 CTP 时间 "HH:MM:SS" 为距午夜秒数. 失败返回 dztrader::Time::INVALID (-1).
dztrader::Time parse_ctp_time(const char* hh_mm_ss) noexcept;

/// 解析 CTP 日期 "YYYYMMDD" 为距纪元天数 (dztrader::Date). 非法/空输入返回 dztrader::Date::INVALID
/// (0).
dztrader::Date parse_ctp_date(const char* yyyymmdd) noexcept;

// ============================================================================
// 纯函数: 枚举映射
// ============================================================================

/// 未知枚举的分类标签 (日志 k=v 与状态帧 ext 计数器键名的唯一拼写来源).
/// 改动会同时改到《帧契约：交易网关状态》§2.3 的 ext 字段名, 不是随手可改的字符串.
inline constexpr const char* kUnknownCategoryOrderStatus = "unknown_order_status";
inline constexpr const char* kUnknownCategoryDirection = "unknown_direction";
inline constexpr const char* kUnknownCategoryPriceType = "unknown_price_type";
inline constexpr const char* kUnknownCategoryPositionEffect = "unknown_position_effect";

/// 一条未知枚举的取证信息 (报告方向专用): 哪一类 + 柜台原始字符.
/// `category` 是分类标签的唯一拼写来源, 落日志与状态帧计数器键名都用它.
struct UnknownEnumInfo {
    const char* category = nullptr;  ///< unknown_order_status / unknown_direction / ...
    char raw_char = '\0';            ///< 柜台原始字符 (CTP 侧枚举是 char 字面量)
};

/// 一条回报里可能同时出现多个未知枚举 (方向 + 开平 + 价格类型 + 状态), 定长收集避免
/// noexcept 路径分配. **超出容量的取证丢弃且不计数**(report_unknown_enums 的计数正是遍历
/// 本 sink): 当前 kCapacity=4 已覆盖单条回报的最坏情况 (to_order_record 最多同时产出
/// direction + position_effect + price_type + status 四条), 溢出不发生.
struct UnknownEnumSink {
    static constexpr size_t kCapacity = 4;

    UnknownEnumInfo items[kCapacity]{};
    size_t count = 0;

    /// 登记一条未知枚举 (容量满则忽略).
    void add(const char* category, char raw_char) noexcept {
        if (count < kCapacity) {
            items[count++] = UnknownEnumInfo{category, raw_char};
        }
    }

    [[nodiscard]] bool empty() const noexcept { return count == 0; }
};

/// CTP ProductClass -> dztrader::ProductClass (未知暴露为 Unknown, 不再伪装期货).
/// 注意: 商品期权是 SpotOption('6') 而非 Options('2'); TAS('7') 单列 dztrader::ProductClass::Tas
/// (#581: AUTO 对 TAS 与「未识别」的拒单原因必须可区分), EFP('5')/MI('I') 仍暴露为 UNKNOWN.
/// 会话层用它判定套利 / 组合合约 (ADR 0049 决策 6: 持仓行与成交不参与持仓统计).
int32_t product_class_from_ctp(TThostFtdcProductClassType pc) noexcept;

/// CTP OrderStatus -> dztrader::OrderStatus 映射 (设计 §12.3).
/// 未知状态返回 dztrader::OrderStatus::Unknown (不猜成任何真实状态: 猜成 SUBMITTING
/// 会让委托永久停在 非终态、冻结持仓不释放), 并把原始字符登记到 `unknown`.
dztrader::OrderStatus STATUS_CTP2VT(char ctp_status, UnknownEnumSink* unknown = nullptr) noexcept;

/// dztrader::PriceType -> CTP 价格类型三元组. 不支持的类型返回 nullopt —— **绝不兜底**:
/// 兜底等于把一张止损/询价单当普通限价单发给交易所.
/// dztrader::PriceType::Limit  -> LimitPrice + GFD + AnyVolume
/// dztrader::PriceType::Market -> AnyPrice  + IOC + AnyVolume
/// dztrader::PriceType::Fak    -> LimitPrice + IOC + MinVolume
/// dztrader::PriceType::Fok    -> LimitPrice + IOC + CV (MinVolume=VolumeTotalOriginal, 由
/// to_input_order_field 填)
///
/// **「当日有效」只允许「任何数量」**：GFD + MinVolume/CV 不是交易所支持的报单类型，
/// 会让每一笔单被拒（`79:...不被支持的报单类型`）且没有 OrderSysID（#559）。
std::optional<OrderTypeTriplet> ORDERTYPE_VT2CTP(dztrader::PriceType t) noexcept;

// ============================================================================
// 纯函数: 结构体转换
// ============================================================================

/// DZ 下单请求 -> CTP InputOrderField (设计 §12.3).
/// 不支持的 price_type / position_effect / direction 返回 nullopt —— 出账方向**绝不兜底**
/// (兜底等于把错误指令发给交易所), 由调用方本地拒单.
/// - CombOffsetFlag[0] 由 req.position_effect 映射
/// - Direction 由 req.direction 映射 (只接受 LONG/SHORT; NET 属内部持仓侧标签, 不是报单方向)
/// - OrderPriceType/TimeCondition/VolumeCondition 由 ORDERTYPE_VT2CTP 决定
/// - OrderRef 由 ctx.order_ref 转为 12 位字符串
/// - FOK 模拟: MinVolume = req.volume (配合 CV 实现"全部成交否则撤销")
/// - LimitPrice 直接拷贝 req.price (市价单时 CTP 忽略此字段)
std::optional<CThostFtdcInputOrderField> to_input_order_field(
    const dztrader::OrderReq& req, const OrderBuildContext& ctx) noexcept;

/// CTP OrderField -> OrderRecord (含 dztrader::OrderReport base + CTP 扩展字段).
/// trading_day 为 dztrader::Date (距纪元天数), 由 AccountSession 传入.
/// order_id 留 0, 由 OrderManager 查 OrderRefMap 后填到 base.order_id.
/// volume_canceled 留 0 (CThostFtdcOrderField 无此字段), OrderManager 在
/// on_rtn_order 中根据 OrderStatus 推导: CANCELLED 状态时 = volume - volume_traded.
/// 未知的方向/开平/价格类型/状态一律落成对应的 UNKNOWN 枚举, 原始字符登记到 `unknown`.
OrderRecord to_order_record(const CThostFtdcOrderField& o,
                            const std::string& account_id,
                            int32_t trading_day,
                            UnknownEnumSink* unknown = nullptr) noexcept;

/// CTP TradeField -> TradeRecord (含 dztrader::TradeReport base + 扩展字段).
/// commission 留 0（平台不查询费率，ADR 0013）.
/// 成交结算三字段（`SettlementID` / `BrokerOrderSeq` / `SequenceNo`，#802）原值透传，
/// `0` = 柜台未给；落库侧写 `trades.ext`（键名见 td_persist_records.h 的 `kTradeExt*`）.
/// 未知的开平标志落成 dztrader::PositionEffect::Unknown, 原始字符登记到 `unknown`.
TradeRecord to_trade_record(const CThostFtdcTradeField& t,
                            const std::string& account_id,
                            int32_t trading_day,
                            UnknownEnumSink* unknown = nullptr) noexcept;

/// CTP InstrumentField -> 行情库规范记录（schema v2 / ADR 0071；`updated_at` 由调用方填）.
/// - `instrument_id` 与 `underlying_id` 都按平台命名空间构造（契约 instrument §5）：国内期货所
///   不加后缀，其余交易所加 `.交易所id`；命名空间判定走 `libs/core` 交易所注册表。
/// - `product_class` 转 DB 的 18 值小写蛇形文本；`option_type` 保留 `dztrader::OptionType` 数值
///   （编码为 `call`/`put` 是写端 `bind_instrument` 的职责）。
/// - CTP 无 ListedDate 字段，用 OpenDate 映射 `list_date`；ExpireDate 映射 `last_trade_date`
///   （实盘核对为最后交易日，契约 §11 已结案；非法/空输入经 parse_ctp_date 回退
///   dztrader::Date::INVALID）。
marketstore::InstrumentRecord to_instrument_record(const CThostFtdcInstrumentField& f) noexcept;

// ============================================================================
// 合约表紧凑视图 (下单热路径, #578)
// ============================================================================

/// 单合约的静态交易规则视图: 下单热路径一次查表拿全, 无需二次查询 (#578).
///
/// 与 `marketstore::InstrumentRecord` 的分工: 后者是持久化/审计用的全字段记录 (6 个
/// std::string, 内联进合约表会撑到 ADR 0068 决策 5 实测的 3.5MB 量级); 本结构只放
/// 「下单决策真的会读」的**子集**, 由同一份 CTP 字段各自映射 (两处字段集合不同:
/// `product_code`/四个下单量只在 brief 里, `instrument_name`/日期/期权列只在 record 里)。
///
/// **尺寸预算**: `static_assert` 钉住 112B 上限 (当前实测 112B; 任何新字段都会变红)。ADR 0068 决策
/// 5 的 64B 目标是「合约元数据 + 指向不可变规则块的指针」; 本票按 #578 显式要求在元数据里补
/// `product_code` (32B)、四个下单量 (16B) 与两个 bool, 无法在不引入截断风险的前提下压成
/// 定长 char[] —— `product_code` 是品种层配置的查找键, 静默截断会让配置查不到。**规则块
/// 不内联进本结构** (#579): 只存 `const ResolvedRules*` (+8B), 指向由
/// `TradingRulesSnapshot` 按内容去重后 intern 的不可变块 —— 内联才是 ADR 实测的表膨胀来源。
struct InstrumentBrief {
    std::string exchange_id;              ///< 交易所代码 (CFFEX/SHFE/...); 报单/撤单/回报路由
    std::string product_code;             ///< 品种代码 (CTP ProductID, 如 IF/rb); 品种层配置查找键
    double price_tick = 0.0;              ///< 最小变动价位 (指令检查)
    double volume_multiple = 0.0;         ///< 合约乘数 (PositionCost -> 均价换算)
    int32_t min_limit_order_volume = 0;   ///< 限价单最小手数 (<=0 = 柜台未提供)
    int32_t max_limit_order_volume = 0;   ///< 限价单最大手数 (<=0 = 无限制)
    int32_t min_market_order_volume = 0;  ///< 市价单最小手数 (<=0 = 柜台未提供)
    int32_t max_market_order_volume = 0;  ///< 市价单最大手数 (<=0 = 无限制)
    dztrader::ProductClass product_class =
        dztrader::ProductClass::Unknown;  ///< 套利/组合判定 (ADR 0049)
    /// CTP `IsTrading != 0` 的**装载时刻快照**，不随盘中变化更新（契约 instrument §8 把
    /// `IsTrading` 归为盘中动态数据、不入静态表）。消费方不得当实时状态用。
    bool is_trading = false;
    /// 装载期预计算: 该交易所的平仓是否区分今昨 (ADR 0069 决策 6)。
    /// **下单热路径只读本字段, 零次交易所判断**; 白名单 `{SHFE, INE}` 为真, 其余
    /// (含未识别交易所) 为假 —— fail-closed, 不猜。
    bool split_today_yd = false;
    /// 该合约拍平后的交易规则块（#579 / ADR 0068 决策 5），由装载方（`AccountSession`）
    /// 在写入合约表时按当前规则快照解析并挂上；配置变更时整表重挂（换指针，不改已生成的块）。
    ///
    /// **`nullptr` = 会话尚无规则快照**（会话未初始化 / 测试夹具未注入）。消费方必须按
    /// 「无规则」处理并 fail-closed，不得解引用。
    const ResolvedRules* resolved_rules = nullptr;
};

/// 结构尺寸守卫 (#578/#579): 防止后续有人把规则块 / 大记录内联进合约表。
/// 当前实测 112B = 两个 std::string(各 32B) + 两个 double + 四个 int32 + int8 + 两个 bool
/// + `const ResolvedRules*`(8B) (对齐后; MSVC 与 libstdc++ 的 std::string 在 x64 均为 32B)。
/// **任何新字段都会让这里变红** —— 加字段前先看 ADR 0068 决策 5 的实测代价。
/// ADR 的 64B 目标未达成: `product_code`(32B, 品种层配置查找键) + 四个下单量(16B) 是 #578
/// 显式要求的热路径字段, 压成定长 char[] 会引入截断风险; 规则块自 #579 起只以指针挂入。
static_assert(sizeof(InstrumentBrief) <= 112,
              "instrument brief must stay compact: inline rule blocks belong behind a pointer");

/// CTP InstrumentField -> 合约表紧凑视图 (下单单热路径的静态规则子集).
///
/// `split_today_yd` 在本层**一次性预计算** (ADR 0069 决策 6): 判据是交易所白名单
/// `{SHFE, INE}`, 其余交易所与未识别交易所一律为假 (fail-closed, 不猜)。**刻意不用
/// `CThostFtdcInstrumentField::PositionDateType`**: 它不在 CTP 文档标注「同交易所、每日
/// 更新」的字段集里, 属柜台设置值 —— 拿它判断今昨拆分等于把交易所语义押在某家期货公司的
/// 柜台配置上 (ADR 0069 决策 6)。未识别交易所的 ERROR 由装载方 (AccountSession) 汇总记录:
/// 本函数是 noexcept 映射层, 逐行记日志会把一次登录刷成上万行。
///
/// 四个下单量为 CTP 原值直拷贝, 0 保持 0 (**不猜默认值**); 是否拦截由风控规则决定,
/// 本层只负责如实搬运。
[[nodiscard]] InstrumentBrief to_instrument_brief(const CThostFtdcInstrumentField& f) noexcept;

/// CTP TradingAccountField -> dztrader::TradingAccount.
/// trading_day 为 dztrader::Date (距纪元天数).
dztrader::TradingAccount to_dz_trading_account(const CThostFtdcTradingAccountField& a,
                                               const std::string& account_id,
                                               int32_t trading_day) noexcept;

/// CTP InvestorPositionField -> dztrader::PositionInfo (spec §4.2 2002 写端).
/// trading_day 为 dztrader::Date (距纪元天数).
/// PosiDirection: 多('2') -> LONG, 空('3') -> SHORT; 未知方向 -> dztrader::Direction::Unknown
/// 并把原始 字符登记到 `unknown` (绝不猜成多头——那会把空头写成多头, 净敞口符号反向).
/// **净持仓('1', THOST_FTDC_PD_Net) 返回 nullopt** —— 合法的 CTP 枚举, 但持仓记账只有多/空
/// 两侧 (查询聚合键 / PositionHolding / positions 唯一键; Net 是回报/展示的兼容口径);
/// 持仓查询实际按多/空返回 (ADR 0049 决策 9), 调用方跳过该行并记 WARN, 不能把它当未知方向
/// (那会作废整轮快照) 也不能归为多头 (那会凭空造持仓).
/// 持仓量取 Position (该行的当前总持仓, 含今昨; 负值坏数据夹到 0).
/// 今昨口径 (ADR 0049 / 契约 td-data-sync §3): today = TodayPosition (夹到 [0, Position]),
/// yd = Position - today; YdPosition 是交易日开始时的静态昨仓 (平昨后不减少), 不参与计算.
/// volume_multiple 为合约乘数 (CTP PositionCost 是金额, 非单价):
/// price(持仓均价) = PositionCost / (Position × volume_multiple);
/// open_price(开仓均价) = OpenCost / (Position × volume_multiple);
/// Position 或乘数 <= 0 时两价均留 0 (ADR 0092 / 契约 td-data-sync §3).
std::optional<dztrader::PositionInfo> to_dz_position(const CThostFtdcInvestorPositionField& p,
                                                     const std::string& account_id,
                                                     int32_t trading_day,
                                                     double volume_multiple,
                                                     UnknownEnumSink* unknown = nullptr) noexcept;

/// CTP TransferSerialField -> TransferSerialRecord（#933 转账流水落库行）。
///
/// - `date`：取 `TradingDay`（去 NUL/空白）；非法 8 位日历日回退 `TradeDate`；两者都非法
///   返回 nullopt（调用方 WARN 跳过该行，不使整次查询失败）。
/// - `time`：`TradeTime` 经 `parse_ctp_time`（非法/缺失 = dztrader::Time::INVALID，落库为 -1）。
/// - `direction`：`TradeCode` `202001`/`102001` → `in`，`202002`/`102002` → `out`，
///   其余 → `unknown`。
/// - `amount`：`TradeAmount`；非有限值返回 nullopt（调用方 WARN 跳过该行）。
/// - `status`：`AvailabilityFlag`（trim 取首字符）`'1'` → `valid`，`'2'` → `reversed`，
///   `'0'` → `unconfirmed`，其余 → `unknown`。
/// - `serial_key`：`trade_code|plate_serial|bank_serial|future_serial`（同设计 §1）。
/// - `ext`：CTP 原文 27 键 JSON（`ErrorMsg` 按 GBK→UTF-8），不含 `AccountID`、不含密码。
std::optional<TransferSerialRecord> to_transfer_serial_record(
    const CThostFtdcTransferSerialField& f);

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_CTP_MAPPING_H_
