# 帧契约：交易委托请求

本文件覆盖 `dztrader::FRAME_TD_ORDER_REQ`、`dztrader::FRAME_TD_ORDER_CANCEL_REQ`、`dztrader::FRAME_TD_BATCH_CANCEL_REQ`、`dztrader::FRAME_TD_BATCH_CANCEL_RSP` 四个帧。总则见《帧契约：通用规则》。

与事件通道其他控制/配置帧不同，下单与撤单两个帧是 **basic 帧**（仅 `dztrader::FrameHeader`，无 `instance_id` 扩展头）：发送方广播写入，交易网关按 payload 中的 `account_id` 归属路由。批量撤单的请求/响应两帧是 **JSON ext 帧**（含 `dztrader::ExtFrameHeader`，无 `instance_id`），见「批量撤单」节。

---

## 语义 / 数据流 / 路由

| 帧 | 逻辑方向 | 路由方式 |
|---|---|---|
| `dztrader::FRAME_TD_ORDER_REQ` | 策略进程 / dzweb → 所有交易网关 | 广播 + payload `account_id` 归属过滤 |
| `dztrader::FRAME_TD_ORDER_CANCEL_REQ` | 策略进程 / dzweb → 所有交易网关 | 广播 + payload `account_id` 归属过滤 |
| `dztrader::FRAME_TD_BATCH_CANCEL_REQ` | dzweb → 所有交易网关 | 广播 + payload `account_id` 归属过滤（JSON ext 帧） |
| `dztrader::FRAME_TD_BATCH_CANCEL_RSP` | 交易网关 → dzweb | 广播 + payload `account_id`（dzweb 按 `request_id` 关联） |

- **数据流**：形态 5（总则 §4.2）——发送方广播写入，交易网关按 payload `account_id` 归属自取（无 `instance_id` 路由）。
- **发送方**：策略进程（`libs/strategy_api` 的 `dz_place_order` / `dz_cancel_order`）；**dzweb 是两个帧的第二个合法发送方**——`dztrader::FRAME_TD_ORDER_REQ` 走 `POST /api/td/orders` 手工单（契约 rest §2.9.12，自 ADR 0066 起），`dztrader::FRAME_TD_ORDER_CANCEL_REQ` 走 `POST /api/td/orders/{order_id}/cancel` 手工撤单（契约 rest §2.9.13，自 #555 起）。写入后唤醒事件通道订阅者，所有进程可见。
- **dzweb 作为发送方**（手工单 / 手工撤单）：走同一 basic 帧布局，`ShmWriter` 直接写 payload 结构体。下单的 `order_id` 由跨进程共享计数器 `OrderIdMeta`（`CHANNEL_NAME_ORDER_ID`）分配——与策略进程同源，**不自建计数器**（契约 rest §2.9.12 预检 5）；撤单直接复用既有平台 `order_id`，**不分配新编号**（契约 rest §2.9.13）。dzweb 同样**不需要知道网关进程名**：按 payload `account_id` 归属路由，网关重命名 / 多实例共存不影响。策略标识缺省为保留值 `/manual`；客户端可提交 `/manual` 或按 ADR 0100 / 契约 rest §2.9.12 规则校验的策略 ID（只允许 `/manual` 为保留值，拒绝 `/external`、`/sync` 及其他 `/` 开头值；非保留值须过策略 ID 命名规则，按 ASCII 小写命中已注册策略时规范化为注册表 ID，未命中且合法可原样归属——包括运行中策略的策略 ID，那会让该策略收到它没下的回报，已知限制见 ADR 0066）；`price_type` 恒为 `dztrader::PriceType::Limit`（v1 只发限价单）。
- **接收方**：每个交易网关进程（`dztd_*`）读所有这类帧，只处理 `account_id` 存在于本进程配置 `config_.accounts` 中的请求；其余忽略（DEBUG 日志），不产生任何响应。
- **不使用** `dztrader::ExtInstFrameHeader`：网关对下单与单笔撤单两个帧一律按 basic 布局解析。批量撤单两帧用的是 `dztrader::ExtFrameHeader`（JSON ext），见「批量撤单」节。
- 发送方无需知道网关进程名：网关重命名（如 `dztd_ctp_2`）不影响策略下单；多网关实例共存时各实例按自身配置独立过滤。
- **实现注记**：保留策略标识常量（`dztrader::platform::STRATEGY_ID_EXTERNAL` / `dztrader::platform::STRATEGY_ID_MANUAL` / `dztrader::platform::STRATEGY_ID_SYNC`，定义于 `libs/platform/include/dztrader/platform/strategy_identity.h`）已随 #243 落地；`/external` 的写入已随 #245 落地（外部单且策略标识为空时落 `/external`）。帧构造（`OrderManager::on_rtn_order` / `on_rtn_trade`；`AccountSession::on_rtn_order` / `on_rtn_trade` 仅薄转发）在判定为外部单时直接写保留值，落库原样保存该值（#787 起归一前移到帧构造；#789 删除来源布尔后这是唯一写入点），所以 `ORDER_REPORT`/`TRADE_REPORT` 帧与交易库第一次就取同一个值，读端直接用列值、不做反向推导。`/manual` 自 #551 起有真实生产者（dzweb 手工下单端点；此前只有实机验证工具 `dz_live_cli` 写出）；`/sync` 仍只是定义好的保留值、无生产者——一键同步操作接入时按本契约取值，不再为来源新增列（ADR 0041 决策 3）。

## Payload

struct 引用（不抄写字段表，字段定义见 `libs/core/include/dztrader/core/core_struct.h`）：

- `TD_ORDER_REQ` → `dztrader::OrderReq`（路由字段 `account_id`）
- `TD_ORDER_CANCEL_REQ` → `dztrader::OrderCancelReq`（路由字段 `account_id`，定位字段 `order_id`）

JSON ext 帧（字段定义见 `libs/platform/include/dztrader/platform/td_batch_cancel.h`）：

- `TD_BATCH_CANCEL_REQ` → `dztrader::platform::BatchCancelReq`（路由字段 `account_id`；范围过滤 `instrument_id` 选填；关联键 `request_id` 必填）
- `TD_BATCH_CANCEL_RSP` → `dztrader::platform::BatchCancelRsp`（原样回传 `request_id` / `account_id` / `instrument_id`；父单口径计数 `matched` / `accepted` / `skipped` / `failed` + leg 级 `leg_failed`；失败 `error_id` + `error_msg`）

`TD_ORDER_REQ.position_effect` 接受 `dztrader::PositionEffect::Auto`：调用方只表达方向与手数，开平由 td 按配置解析成 1~3 条柜台报单（leg），对外仍是同一笔父单。解析规则、fail-closed 白名单与代价见「AUTO 开平解析与父单拆单」。

## 校验（仅写与总则不同的规则）

接收方校验顺序（basic 帧：下单 / 单笔撤单）：

1. `frame_size` 不足 `sizeof(dztrader::FrameHeader) + sizeof(payload struct)` → 拒绝（WARN）
2. payload `account_id` 为空串 → 拒绝（WARN）
3. `account_id` 不在本进程配置 → 忽略（DEBUG），不报错、不回报
4. 账户无运行中 session → 拒绝（WARN）

批量撤单两帧（JSON ext）的校验见「批量撤单」节的表——差异点：`account_id` 不在本进程配置时**忽略且不回 RSP**，而「账户已配置但无会话」**回带 `error_id` 的 RSP**。

## AUTO 开平解析与父单拆单（`position_effect = Auto`）

`dztrader::OrderReq.position_effect = dztrader::PositionEffect::Auto` 表示**调用方只表达方向与手数**，具体平今 / 平昨 / 开仓由 td 按配置解析（ADR 0069）。策略、dzweb、前端、`orders` 表、`dztrader::OrderReport` 帧仍然只看到**一笔逻辑委托（父单）**：`order_id` 是父单标识，拆出的柜台报单（leg）完全在 td 进程内部（ADR 0067 决策 1）。

**拆单规则**：

- 顺序表来自三层配置拍平后的结果（契约 td-config §2.3.1 的 `auto_sequence`，合并顺序合约层 > 品种层 > 全局层 > 出厂默认），出厂默认 `[平昨, 平今, 开仓]`（ADR 0069 决策 4）。
- 一笔委托最多拆 3 个 leg（平今 / 平昨 / 开仓）；全部 leg 与请求**同方向、同价格、同 `price_type`**，各有独立 `OrderRef` / `RequestID` / 撤单定位坐标（ADR 0067 决策 3）。
- **塌缩**：合约 `split_today_yd == false`（非 SHFE / INE，装载期按交易所白名单预计算）时，含平仓元素的顺序表塌缩成 `[平仓, 开仓]`；合法的「只有开仓」顺序表（空前缀）没有平仓元素，**不额外生成平仓 leg**（塌缩前后都只有一笔开仓）。不按合约在配置期校验（否则全局层无法给所有品种写同一条配置）。
- **补开仓**：顺序表必须以 `Open` 结尾，未平完的量由表尾开仓接住（卖 10 手、可平 3 手 → 平 3 + 开 7）；不存在「部分平仓后拒单」这条分支。
- **市价单 / FAK / FOK 走同一套解析**，每条 leg 继承请求的 `price_type`。
- **显式开平标志完全不经过 AUTO 规则**：`Open` / `Close` / `CloseToday` / `CloseYesterday` 直通为单 leg（ADR 0069 决策 12）；显式 `CloseToday` 发到不支持今昨的合约上仍原样发送（柜台权威语义，由柜台静默转普通平仓），本平台不拦截、不改写。
- **规划层不按可用量拒单**：仓位不足由柜台裁决或由表尾开仓接住，规划不额外拦。**AUTO 没有启用开关**（ADR 0069 决策 5）——不想用 AUTO 的调用方在策略层显式指定开平即可。

**fail-closed 本地拒单**（ADR 0069 决策 11）：下列情形 AUTO **本地拒单**（推 `ORDER_REPORT(status=Rejected)`，`remark` 原因按类别可区分；并按 ADR 0098 / 契约 notify-ui 至少产生一条 `NOTIFY_UI`，本地输入 / 状态校验类默认 `popup=false`），不退化为任何猜测行为——猜错的方向是把平仓变成开仓，凭空放大敞口：

- 组合 / 套利合约（`dztrader::ProductClass::Spread`）：不参与持仓统计，拆单会得出「全部开仓」的错误结论；
- 期权合约；
- TAS 合约；
- 未识别产品类型（含本平台已识别但 AUTO 不支持的其他类型，如现货 / 股票 / ETF，与未映射的柜台产品类型）。

此外「未识别开平枚举 / 未就绪 / 未知合约 / AUTO 顺序表非法 / 规划为空」同样本地拒单——它们是**正确性防线**（不能把错单发出去），与风控开关无关（拒单分类见契约 rest §2.9.12「拒单的两条路径」）。

**父单 `position_effect` 保留用户传入值**（ADR 0067 决策 2 / ADR 0069 Consequences）：父单行与 `dztrader::OrderReport.position_effect` 对外保留请求里的 `Auto`，**不是**某条 leg 的真实开平。leg 的真实开平属 td 内部事实，只落 `orders.ext`：多 leg 父单的 `orders.ext.legs[].effect`，以及单值兼容键 `orders.ext.leg_position_effect`（表示主 leg）——供冻结推导、重启恢复与重放使用，不对外暴露。

**代价（ADR 0069 决策 10，验收 / 排障时须知悉）**：

- 一笔 AUTO **市价单**会变成 N 笔独立市价委托，成交价可能离散（冲击成本放大）。
- **FOK 语义在拆单后失效**：FOK 是「全部成交否则撤销」。拆成 N 笔后每条 leg 各自是一次独立 FOK（CTP 侧以 IOC + `VolumeCondition=CV` + `MinVolume`=该 leg 量模拟），**整体可能只部分成交**——父单层不再有原子性；FAK 同理退化为逐 leg 独立。需要整体原子性时，调用方不应使用 AUTO 拆单（显式开平标志为单 leg，语义不变）。
- 报单流控暴露面 ×N：一笔 AUTO 单最多占 3 次报单配额，连发场景需预留柜台「频繁报单」限频余量（该限制柜台文档未定义，需实盘确认）。

**与撤单 / 聚合的关系**：撤单 = 撤该父单**全部未终态 leg**（见下一节）；父单状态 / 成交量 / 均价是 N 条 leg 的聚合结果，且同一父单在一个处理轮次内的多条 leg 变化**只推一帧** `ORDER_REPORT`（口径见契约 td-data-sync「父单聚合与同轮合并推帧」）。

## 撤单定位语义与必填字段义务（发送侧：td 网关 → 柜台）

`dztrader::FRAME_TD_ORDER_CANCEL_REQ` 只携带 `account_id` + `order_id`；网关必须把它翻译成 CTP 撤单请求
（`CThostFtdcInputOrderActionField` → `ReqOrderAction`），而定位一笔委托有**两种互斥方式**
（CTP 原文「必填*1 / 必填*2」）：

| 方式 | 定位字段 | 语义 |
|---|---|---|
| **A（优先）** | `OrderSysID` + `ExchangeID` | 与会话无关：td 重连、td 进程重启后**仍然有效** |
| **B（兜底）** | `FrontID` + `SessionID` + `OrderRef` | **会话级**字段（重连后由柜台重新分配）；只在「本会话刚提交、柜台回报未到」时用——此刻还没有 `OrderSysID`。外部单首条回报若尚无 `OrderSysID`，三元组取该回报自带的 `FrontID` / `SessionID`（原始终端会话），能否定位由柜台裁决 |

- **撤单粒度 = 该父单的全部未终态 leg**（ADR 0067 决策 5）：`order_id` 是**父单**标识，
  AUTO 拆单后一个父单对应 N 条柜台报单（leg）。网关对父单下**每条未终态 leg** 各构造一次
  `ReqOrderAction`（一次撤单请求可能产生 1~N 次柜台请求，帧字段不因此增加）；**已终态 leg
  跳过**——这是正常路径（用户点撤单时该 leg 已成交/已撤），不是错误，也不占柜台撤单流控。
  全部 leg 已终态（或订单与本平台无关）→ 网关**不发送任何请求**，属正常竞态，不产生帧。
  部分 leg 本地定位失败（回报未到且会话三元组不可用 / 定位字段缺失）不阻断其它 leg；网关内部
  区分「全部发出 / 部分发出 / 无可撤」，但**不产生独立帧**——柜台受理与否仍由 `ORDER_REPORT`
  体现（见下方「撤单结果」）。
- **选择规则**：只看定位字段——`OrderSysID` 非空即走方式 A；否则三元组齐（`FrontID` / `SessionID` /
  `OrderRef` 都有）走方式 B；两者都不可用 → 网关**本地失败**：不发柜台请求、记 ERROR（含各定位
  字段现场），**不产生 `ORDER_REPORT`**，也不产生 `NOTIFY_UI`（撤单本地失败不进消息中心；消息中心同时承接下单本地拒单等其他通知，见《帧契约：通知 UI》与 ADR 0098）。
- **按回报原样拷贝**：`OrderSysID` / `OrderRef` 必须与柜台回报的字符串**逐字节一致**（含前导空格），
  不可增减、不可重新格式化；否则柜台定位不到该笔委托。
- **必填字段义务**（两条定位方式共同的「公共必填」）：`BrokerID` / `InvestorID` / `UserID` /
  `InstrumentID` / `ExchangeID` / `ActionFlag`（撤单只支持删除）/ `OrderActionRef`（会话内递增）。
  其中 `InvestorID` 与 `UserID` 同取账户 ID（ADR 0056）；缺任一字段柜台必拒，因此网关在发送前
  本地校验：公共必填缺失同样按**本地失败**处置（不再尝试另一种定位方式，也不发半填请求）。
- **能力判据 = 有没有撤单定位信息，与委托来源无关**：撤单定位上下文**按 leg 在登记点各登记一条**也就是
  「这条 leg 的 `OrderRef` / `OrderSysID` / 公共必填字段现场」，与「谁下的单」无关。它有三个登记来源：
  **本平台下单成功**（每条 leg 各一条）、**柜台回报到达**（按回报原样登记 / 覆盖；本地单与外部单走**同一条**
  路径——外部单的首条回报同样登记其定位上下文，因此它此后可撤）、**登录日装载**
  （进程重启后从当日委托行按 leg 重建，**判据是「该行有没有定位字段」**：父单或任一 leg 的 `OrderRef` /
  `OrderSysID` 非空，不看任何来源标记）。因此**外部单（`/external`，其他交易终端下的单）与本平台单同等可撤**；
  两者都只在「两种定位方式都不可用」或「公共必填缺失」时属本地失败（只记日志，不发柜台、不回报、不进消息中心）。
  前端撤单 / 改价入口不得按来源设限（契约 rest §2.9.13 / webui-ws §5）。
- **实现注记**：定位信息怎么登记、重连后为什么仍有效、td 进程重启后从哪里重建，都属进程内
  实现，见 `docs/components/dztd_ctp.md`「交易委托与回报」与「登录日装载（重放基准）」。
  其中 `OrderRef` → `order_id` 的映射键带柜台会话维度 `(FrontID, SessionID)`（#810）：这是
  CTP 对 `OrderRef` 的唯一性作用域，也是「同账户重登 / 两套栈并存时同号委托不互相覆盖」的
  前提；它与上面「方式 B 的会话三元组」是两件事——三元组用于**撤单定位**，会话维度用于**委托
  身份区分**。
- **撤单结果**不产生独立确认帧：由既有 `ORDER_REPORT` 体现——正常是状态转 `CANCELLED`；若撤单在途时该单被成交吃掉则落成 `ALL_TRADED`；也可能转成终态 `PartTradedCancelled`（部分成交后撤销）。这些都表示已无未成交余量（状态取值见契约 rest §2.9.3；前端收口判据见契约 webui-ws §5 第 18 条），见下一节。

## 批量撤单（`dztrader::FRAME_TD_BATCH_CANCEL_REQ` / `_RSP`）

**语义**：一次请求撤掉**某账户**（可选只撤**某合约**）下的全部可撤委托，并回报「已受理 / 已跳过」的计数（合规文档 5.5.2 条；UI 留证物入口见 [ADR 0070](../adr/0070-td-compliance-risk-control.md) 决策 4）。

**这两帧是 JSON ext 帧**（`dztrader::ExtFrameHeader`，无 `instance_id`，事件通道广播，接收方按 payload `account_id` 过滤）——与同文件的 `TD_ORDER_REQ` / `TD_ORDER_CANCEL_REQ` 两个 basic 帧**布局不同**。类型层真相源见 `libs/platform/include/dztrader/platform/td_batch_cancel.h`（`dztrader::platform::BatchCancelReq` / `dztrader::platform::BatchCancelRsp`）。

| 帧 | 逻辑方向 | 路由方式 |
|---|---|---|
| `dztrader::FRAME_TD_BATCH_CANCEL_REQ` | dzweb → 所有交易网关 | 广播 + payload `account_id` 归属过滤 |
| `dztrader::FRAME_TD_BATCH_CANCEL_RSP` | 交易网关 → dzweb | 广播 + payload `account_id`（dzweb 按 `request_id` 关联请求） |

**为什么范围按条件而非勾选**：`{account_id, instrument_id?}`，`instrument_id` 缺省 = 该账户全部可撤委托。前端若要按勾选撤，循环调既有的单笔撤单端点（契约 rest §2.9.13）即可——批量端点不提供 `order_id` 数组，否则它就有了两个互不相同的语义（「按条件」与「按集合」），而后者漏掉「新出现的委托」这件事只能由调用方负责。

**为什么必须有 RSP**：合规留证物要求「已受理 n 笔 / 已跳过 m 笔」。**跳过**的判据（该 leg 已终态）只有 td 进程内知道（`ReportFilter` 的 leg 槽状态），dzweb 读不到——按库里的父单聚合状态猜会漏掉「父单未终态但个别 leg 已终态」这个真实形态。因此本帧对是**唯一**有响应帧的下单类帧；单笔撤单仍是 fire-and-forget（契约 rest §2.9.13），两者不矛盾：单笔撤单的用户看的是该行状态变化，批量撤单的用户看的是计数。

**计数口径 = 父单**（一笔逻辑委托 = 一个 `order_id`）：用户点「批量撤单」看到的是委托列表的行，「已受理 3 笔」必须与列表里变灰的 3 行对得上。leg 粒度的跳过在 td 内部进行：父单下部分 leg 已终态时，只对该父单的未终态 leg 各发一次撤单请求，只要**至少一个** leg 的撤单被发出，该父单就计入 `accepted`。恒有 `matched == accepted + skipped + failed`（四个父单口径计数自洽可验；`leg_failed` 是 leg 级失败明细，与 `accepted` 不互斥）。

三类的判据（**`skipped` 只能表示「确实没有可撤的东西」**）：

| 归类 | 判据 |
|---|---|
| `accepted` | 至少一条撤单请求已发出（柜台受理与否由 `ORDER_REPORT` 异步体现） |
| `skipped` | 没有可撤的 leg：全部已终态（含枚举与发送之间刚好终态的竞态），或本地拒单从未发出（重启后无定位字段可重建的终态行同样归这里） |
| `failed` | 有可撤 leg 但**一条都没发出去**：柜台拒绝发送、本地定位失败，**或该父单没有撤单定位上下文且无法证明其已全部终态**（`OrderRefMap` 查不到：登录日装载未重建、该行没有定位字段，且重放过滤器里没有可判定的终态聚合行）。后一种一条都没尝试，**不得**归进 `skipped`——否则用户看到「已结束，无需撤」，而那笔单可能还挂在柜台上。**反方向也成立**：已确认全部终态的父单即使没有定位上下文也归 `skipped`（典型：本地拒单从未发出、重启后无定位字段可重建）——确实没有可撤的东西，报成失败会让操作者去排查一件不存在的事 |

**必须覆盖「部分成交」状态**：`PartTraded` 的 leg 是**可撤**的（它有未成交余量），不得因「已成交过一部分」就跳过。跳过只依据终态判据（`is_terminal_order_status`，契约 rest §2.9.3 的状态集合），与成交量无关——文档二明确要求「多笔部分成交的报单」也能批量撤，比文档一的「未成交」口径更宽。

**为什么已终态 leg 必须跳过**：对已成交/已撤的单发撤单请求会被柜台拒（`on_rsp_order_action` 的 ErrorID），既白占撤单流控配额，又在消息中心制造无意义的拒绝告警。

**校验与拒绝**：前四行**不产生 RSP**（前三行连关联键都没有、回了也无从认领；第四行是别的网关的请求）；其后两行**产生 RSP** 并用 `error_id` 表达「没执行」；最后一行是正常执行。与总则 §8 一致。

| 情形 | 处置 |
|---|---|
| `frame_size` 不足 / payload 非 JSON object | 拒绝（WARN），不产生 RSP |
| `request_id` 缺失 / 非整数 / ≤ 0 | 拒绝（WARN），不产生 RSP（`request_id` 就是关联键） |
| `account_id` 为空串 | 拒绝（WARN），不产生 RSP（无法路由） |
| `account_id` 不在本进程配置 | 忽略（DEBUG）。**这是多网关共存下的正常路径**：该请求属于另一个网关 |
| 账户已配置但无运行中会话 | **产生 RSP**，`error_id != 0`（`error_msg` = `no_session`），计数全 0 |
| 账户有会话但未就绪 / 活委托基准不可用 | **产生 RSP**，`error_id != 0`（`error_msg` = `not_ready`），计数全 0 |
| `instrument_id` 有值但与任何委托都不匹配 | 正常执行：`matched = 0`（**不是**错误，见下条口径说明） |

> **`error_id != 0` 与「`matched = 0` 的成功」是两件事**：前者表示「一条都没尝试」（没执行），后者表示「真的匹配到 0 笔」（执行了、确实没有可撤的委托）。实现上由 td 侧一个 `executed` 标志区分，**不得**用 0 冒充「没有数据」（与契约 rest §2.9.8 的降级口径同源）。

> **为什么「无会话」回 RSP 而「账户不归本进程」不回**：前者是**本网关对该请求的终态答复**（dzweb 需要据此结束等待）；后者意味着「不是给我的」，回了会让 dzweb 收到重复 RSP。

**响应语义**：`accepted` 只表示**撤单请求已发出**，不表示柜台已受理——柜台侧的受理与终态仍由既有 `ORDER_REPORT` 异步体现（正常结局是父单转 `Cancelled` / `PartTradedCancelled`；在途被成交吃掉则转 `AllTraded`）。RSP 不替代 `ORDER_REPORT`，两者服务不同的观察面。

**dzweb 侧义务**：以 `request_id` 关联请求与响应；等待超时（td 进程未运行 / 帧丢失）后以超时兜底结束，**不得**把超时当成「0 笔撤单成功」。

## 时序与触发

- **响应**：无同步响应帧。下单/撤单结果由 `dztrader::FRAME_ORDER_REPORT`（含 `REJECTED` 状态）异步推送，该帧契约见《帧契约：TD 数据同步》。`ORDER_REPORT`/`TRADE_REPORT` 的 `strategy_id`：本地单由 td 网关按下单 `dztrader::OrderReq.strategy_id` 回填（td 侧 OrderRefMap 按 `dztrader::OrderId` 关联）；**外部单在帧构造时即写保留值 `/external`**，与落库取同一个值——推帧与重新拉取的 REST 基线不存在空串/有值之差，消费端不需要刷新页面（#787）。
- **来源标识（保留策略标识）**：非任何策略所下的订单在 `dztrader::StrategyId` 字段用保留值表达——外部单 `/external`、平台手工单 `/manual`、一键同步单 `/sync`（**不再用空串**）；`orders.strategy_id` 原样落库（ADR 0041）。保留值以 `/` 开头，与策略 ID 天然不冲突（策略 ID 不含路径分隔符、不以 `/` 开头）。dzweb 手工单缺省用 `/manual`，客户端可提交保留值 `/manual` 或符合策略 ID 命名规则的值（包括运行中策略的策略 ID、未命中的合法 ID 原样归属；拒绝 `/external`、`/sync` 及其他 `/` 开头值；按 ASCII 小写匹配已注册策略时规范化为注册表规范 ID；完整规则见契约 rest §2.9.12 / ADR 0100）——该字段表达**归属**而非来源，副作用见上节「dzweb 作为发送方」。
- **策略过滤**：策略 SDK 按 `strategy_id` == 本策略策略 ID 的定向过滤（契约 strategy）；保留策略标识不等于任何策略 ID，**不参与策略过滤**——一律拦截、不投递给任何策略，也不作为策略身份出现在 SDK/UI 的策略维度中。
- **拒绝行为**：`account_id` 不在本进程配置 → 静默丢弃（DEBUG 日志，不回报）；账户已配置但**当前无运行会话** → 推 `ORDER_REPORT`（`status=REJECTED`），**分配账户级 `seq` 并落库**（#13）——`seq=0` 的帧会被消费端水位当作"快照已含"静默吞掉，既送不到策略、也进不了委托列表。无会话时没有会话交易日可用，`date` / `time` 取本地自然日与本地时钟秒（已知限制）。dzweb 发出的手工单走同一套拒绝行为：**平台侧已预检在线**（契约 rest §2.9.12 预检 3），因此「无会话」窗口只可能出现在预检通过后会话恰好断开（td 仍按上句推拒单，不会静默丢单；并按 ADR 0098 / 契约 notify-ui 至少产生一条 `NOTIFY_UI`，本地输入 / 状态校验类默认 `popup=false`）。
- **触发场景**：策略主动下单/撤单，以及 dzweb 手工下单（契约 rest §2.9.12）与手工撤单（契约 rest §2.9.13）；本契约不响应 `QUERY_FULL_SNAPSHOT`。

## 镜像

- 不进 dzweb 镜像（高频业务帧，见《帧契约：通用规则》§9）。
