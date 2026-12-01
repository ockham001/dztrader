#ifndef DZTRADER_CTP_TD_CTP_MAPPING_H_
#define DZTRADER_CTP_TD_CTP_MAPPING_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include <ThostFtdcUserApiStruct.h>

#include <dztrader/core/core_struct.h>  // DzOrderReq
#include <dztrader/data_type.h>         // DzOrderStatus/DzPriceType
#include <dztrader/struct.h>            // DzTradingAccount
#include <dztrader/tdstore/records.h>   // tdstore::InstrumentRecord

#include "td/td_account_session_pure.h"  // CancelContext (撤单定位字段)
#include "td/td_persist_records.h"       // OrderRecord/TradeRecord (组合扩展 strategy_api POD)

namespace dztrader::ctp {

/// CTP 价格类型三元组 (LimitPriceType + TimeCondition + VolumeCondition).
/// 三个字段共同决定 CTP 下单语义, 不能单独使用.
struct OrderTypeTriplet {
    char limit_price_type;  ///< 'LimitPrice' / 'AnyPrice' / 'BestPrice' 等
    char time_condition;    ///< 'GFD' / 'IOC' 等
    char volume_condition;  ///< 'AnyVolume' / 'MinVolume' / 'CV' 等
};

/// 下单时构建 CTP InputOrderField 所需的上下文.
/// AccountSession 维护 order_ref 递增序列, 转换时通过此结构传入.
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

/// 解析 CTP 时间 "HH:MM:SS" 为距午夜秒数. 失败返回 -1.
int32_t parse_ctp_time(const char* hh_mm_ss) noexcept;

/// 解析 CTP 日期 "YYYYMMDD" 为距纪元天数 (DzDate). 非法/空输入返回 DZ_DATE_NA (0).
int32_t parse_ctp_date(const char* yyyymmdd) noexcept;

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

/// CTP ProductClass -> DZ_PRODUCT_* (未知暴露为 UNKNOWN, 不再伪装期货).
/// 注意: 商品期权是 SpotOption('6') 而非 Options('2'); EFP('5')/TAS('7')/MI('I') 暴露为 UNKNOWN.
/// 会话层用它判定套利 / 组合合约 (ADR 0049 决策 6: 持仓行与成交不参与持仓统计).
int32_t product_class_from_ctp(TThostFtdcProductClassType pc) noexcept;

/// CTP OrderStatus -> DzOrderStatus 映射 (设计 §12.3).
/// 未知状态返回 DZ_ORDER_UNKNOWN (不猜成任何真实状态: 猜成 SUBMITTING 会让委托永久停在
/// 非终态、冻结持仓不释放), 并把原始字符登记到 `unknown`.
DzOrderStatus STATUS_CTP2VT(char ctp_status, UnknownEnumSink* unknown = nullptr) noexcept;

/// DzPriceType -> CTP 价格类型三元组. 不支持的类型返回 nullopt —— **绝不兜底**:
/// 兜底等于把一张止损/询价单当普通限价单发给交易所.
/// DZ_PRICE_LIMIT  -> LimitPrice + GFD + AnyVolume
/// DZ_PRICE_MARKET -> AnyPrice  + IOC + AnyVolume
/// DZ_PRICE_FAK    -> LimitPrice + IOC + MinVolume
/// DZ_PRICE_FOK    -> LimitPrice + IOC + CV (MinVolume=VolumeTotalOriginal, 由 to_input_order_field
/// 填)
///
/// **「当日有效」只允许「任何数量」**：GFD + MinVolume/CV 不是交易所支持的报单类型，
/// 会让每一笔单被拒（`79:...不被支持的报单类型`）且没有 OrderSysID（#559）。
std::optional<OrderTypeTriplet> ORDERTYPE_VT2CTP(DzPriceType t) noexcept;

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
    const DzOrderReq& req, const OrderBuildContext& ctx) noexcept;

/// CTP OrderField -> OrderRecord (含 DzOrderReport base + CTP 扩展字段).
/// trading_day 为 DzDate (距纪元天数), 由 AccountSession 传入.
/// order_id 留 0, 由 AccountSession 查 OrderRefMap 后填到 base.order_id.
/// is_external 留 0, 由 AccountSession 根据 OrderRefMap 命中情况覆写.
/// volume_canceled 留 0 (CThostFtdcOrderField 无此字段), AccountSession 在
/// on_rtn_order 中根据 OrderStatus 推导: CANCELLED 状态时 = volume - volume_traded.
/// 未知的方向/开平/价格类型/状态一律落成对应的 UNKNOWN 枚举, 原始字符登记到 `unknown`.
OrderRecord to_order_record(const CThostFtdcOrderField& o,
                            const std::string& account_id,
                            int32_t trading_day,
                            UnknownEnumSink* unknown = nullptr) noexcept;

/// CTP TradeField -> TradeRecord (含 DzTradeReport base + 扩展字段).
/// commission 留 0（平台不查询费率，ADR 0013）.
/// 未知的开平标志落成 DZ_POSITION_EFFECT_UNKNOWN, 原始字符登记到 `unknown`.
TradeRecord to_trade_record(const CThostFtdcTradeField& t,
                            const std::string& account_id,
                            int32_t trading_day,
                            UnknownEnumSink* unknown = nullptr) noexcept;

/// CTP InstrumentField -> tdstore 规范记录 (name 转 UTF-8; update_day/updated_at 由调用方填).
/// CTP 无 ListedDate 字段, 用 OpenDate (上市日) 映射到 listed_date; ExpireDate 映射到
/// delisted_date (非法/空输入经 parse_ctp_date 回退为 DZ_DATE_NA).
tdstore::InstrumentRecord to_instrument_record(const CThostFtdcInstrumentField& f,
                                               const std::string& update_day) noexcept;

/// CTP TradingAccountField -> DzTradingAccount.
/// trading_day 为 DzDate (距纪元天数).
DzTradingAccount to_dz_trading_account(const CThostFtdcTradingAccountField& a,
                                       const std::string& account_id,
                                       int32_t trading_day) noexcept;

/// CTP InvestorPositionField -> DzPositionInfo (spec §4.2 2002 写端).
/// trading_day 为 DzDate (距纪元天数).
/// PosiDirection: 多('2') -> LONG, 空('3') -> SHORT; 未知方向 -> DZ_DIRECTION_UNKNOWN 并把原始
/// 字符登记到 `unknown` (绝不猜成多头——那会把空头写成多头, 净敞口符号反向).
/// **净持仓('1', THOST_FTDC_PD_Net) 返回 nullopt** —— 合法的 CTP 枚举, 但持仓记账只有多/空
/// 两侧 (查询聚合键 / PositionHolding / positions 唯一键; Net 是回报/展示的兼容口径);
/// 持仓查询实际按多/空返回 (ADR 0049 决策 9), 调用方跳过该行并记 WARN, 不能把它当未知方向
/// (那会作废整轮快照) 也不能归为多头 (那会凭空造持仓).
/// 持仓量取 Position (该行的当前总持仓, 含今昨; 负值坏数据夹到 0).
/// 今昨口径 (ADR 0049 / 契约 td-data-sync §3): today = TodayPosition (夹到 [0, Position]),
/// yd = Position - today; YdPosition 是交易日开始时的静态昨仓 (平昨后不减少), 不参与计算.
/// volume_multiple 为合约乘数 (CTP PositionCost 是金额, 非单价):
/// 均价 = PositionCost / (Position × volume_multiple); Position 或乘数 <= 0 时留 0.
std::optional<DzPositionInfo> to_dz_position(const CThostFtdcInvestorPositionField& p,
                                             const std::string& account_id,
                                             int32_t trading_day,
                                             double volume_multiple,
                                             UnknownEnumSink* unknown = nullptr) noexcept;

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_CTP_MAPPING_H_
