# 帧契约：交易委托请求

本文件覆盖 `DZ_FRAME_TD_ORDER_REQ`、`DZ_FRAME_TD_ORDER_CANCEL_REQ` 两个帧。总则见《帧契约：通用规则》。

与事件通道其他控制/配置帧不同，这两个帧是 **basic 帧**（仅 `DzFrameHeader`，无 `instance_id` 扩展头）：发送方广播写入，交易网关按 payload 中的 `account_id` 归属路由。

---

## 语义 / 数据流 / 路由

| 帧 | 逻辑方向 | 路由方式 |
|---|---|---|
| `DZ_FRAME_TD_ORDER_REQ` | 策略进程 / dzweb → 所有交易网关 | 广播 + payload `account_id` 归属过滤 |
| `DZ_FRAME_TD_ORDER_CANCEL_REQ` | 策略进程 / dzweb → 所有交易网关 | 广播 + payload `account_id` 归属过滤 |

- **数据流**：形态 5（总则 §4.2）——发送方广播写入，交易网关按 payload `account_id` 归属自取（无 `instance_id` 路由）。
- **发送方**：策略进程（`libs/strategy_api` 的 `dz_place_order` / `dz_cancel_order`）；**dzweb 是两个帧的第二个合法发送方**——`DZ_FRAME_TD_ORDER_REQ` 走 `POST /api/td/orders` 手工单（契约 rest §2.9.12，自 ADR 0066 起），`DZ_FRAME_TD_ORDER_CANCEL_REQ` 走 `POST /api/td/orders/{order_id}/cancel` 手工撤单（契约 rest §2.9.13，自 #555 起）。写入后唤醒事件通道订阅者，所有进程可见。
- **dzweb 作为发送方**（手工单 / 手工撤单）：走同一 basic 帧布局，`ShmWriter` 直接写 payload 结构体。下单的 `order_id` 由跨进程共享计数器 `OrderIdMeta`（`CHANNEL_NAME_ORDER_ID`）分配——与策略进程同源，**不自建计数器**（契约 rest §2.9.12 预检 5）；撤单直接复用既有平台 `order_id`，**不分配新编号**（契约 rest §2.9.13）。dzweb 同样**不需要知道网关进程名**：按 payload `account_id` 归属路由，网关重命名 / 多实例共存不影响。策略标识缺省为保留值 `/manual`（下单板可改写为任意文本，包括运行中策略名——那会让该策略收到它没下的回报，已知限制见 ADR 0066）；`price_type` 恒为 `DZ_PRICE_LIMIT`（v1 只发限价单）。
- **接收方**：每个交易网关进程（`dztd_*`）读所有这类帧，只处理 `account_id` 存在于本进程配置 `config_.accounts` 中的请求；其余忽略（DEBUG 日志），不产生任何响应。
- **不使用** `DzExtInstFrameHeader`：网关对这两个帧一律按 basic 布局解析。
- 发送方无需知道网关进程名：网关重命名（如 `dztd_ctp_2`）不影响策略下单；多网关实例共存时各实例按自身配置独立过滤。
- **实现注记**：`DzStrategyId` 保留值常量（`DZ_STRATEGY_ID_EXTERNAL` / `DZ_STRATEGY_ID_MANUAL` / `DZ_STRATEGY_ID_SYNC`）已随 #243 落地；`/external` 的写入与回读已随 #245 落地（`apps/ctp/td/td_persist_rows.cpp` 的 `order_strategy_id` 在外部单且策略标识为空时落 `/external`，`td_day_load.cpp` 反向由该值恢复 `is_external`）。`/manual` 自 #551 起有真实生产者（dzweb 手工下单端点；此前只有实机验证工具 `dz_live_cli` 写出）；`/sync` 仍只是定义好的保留值、无生产者——一键同步操作接入时按本契约取值，不再新增 `is_external` 之类的列（ADR 0041 决策 1）。

## Payload

struct 引用（不抄写字段表，字段定义见 `libs/core/include/dztrader/core/core_struct.h`）：

- `TD_ORDER_REQ` → `DzOrderReq`（路由字段 `account_id`）
- `TD_ORDER_CANCEL_REQ` → `DzOrderCancelReq`（路由字段 `account_id`，定位字段 `order_id`）

## 校验（仅写与总则不同的规则）

接收方校验顺序：

1. `frame_size` 不足 `sizeof(DzFrameHeader) + sizeof(payload struct)` → 拒绝（WARN）
2. payload `account_id` 为空串 → 拒绝（WARN）
3. `account_id` 不在本进程配置 → 忽略（DEBUG），不报错、不回报
4. 账户无运行中 session → 拒绝（WARN）

## 撤单定位语义与必填字段义务（发送侧：td 网关 → 柜台）

`DZ_FRAME_TD_ORDER_CANCEL_REQ` 只携带 `account_id` + `order_id`；网关必须把它翻译成 CTP 撤单请求
（`CThostFtdcInputOrderActionField` → `ReqOrderAction`），而定位一笔委托有**两种互斥方式**
（CTP 原文「必填*1 / 必填*2」）：

| 方式 | 定位字段 | 语义 |
|---|---|---|
| **A（优先）** | `OrderSysID` + `ExchangeID` | 与会话无关：td 重连、td 进程重启后**仍然有效** |
| **B（兜底）** | `FrontID` + `SessionID` + `OrderRef` | **会话级**字段（重连后由柜台重新分配）；只在「本会话刚提交、柜台回报未到」时用——此刻还没有 `OrderSysID` |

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
  字段现场），**不产生 `ORDER_REPORT`**，也不进消息中心（消息中心只承接柜台侧拒绝，见《帧契约：
  通知 UI》）。
- **按回报原样拷贝**：`OrderSysID` / `OrderRef` 必须与柜台回报的字符串**逐字节一致**（含前导空格），
  不可增减、不可重新格式化；否则柜台定位不到该笔委托。
- **必填字段义务**（两条定位方式共同的「公共必填」）：`BrokerID` / `InvestorID` / `UserID` /
  `InstrumentID` / `ExchangeID` / `ActionFlag`（撤单只支持删除）/ `OrderActionRef`（会话内递增）。
  其中 `InvestorID` 与 `UserID` 同取账户 ID（ADR 0056）；缺任一字段柜台必拒，因此网关在发送前
  本地校验：公共必填缺失同样按**本地失败**处置（不再尝试另一种定位方式，也不发半填请求）。
- **只有本平台发出的委托可撤**：撤单定位上下文**按 leg 在下单成功时各登记一条**，并由**登录日装载**
  从当日委托行按 leg 重建（重建时跳过 `is_external=1` 的行）。因此**外部单（`/external`，其他交易终端下的单）不可撤**——与未知编号同属本地失败（只记日志，不发柜台、不回报、不进消息中心）。这是产品边界（ADR 0066），本契约不要求补外部单撤单能力；前端不得为外部单提供撤单入口（契约 rest §2.9.13 / webui-ws §5）。
- **实现注记**：定位信息怎么登记、重连后为什么仍有效、td 进程重启后从哪里重建，都属进程内
  实现，见 `docs/components/dztd_ctp.md`「交易委托与回报」与「登录日装载（重放基准）」。
- **撤单结果**不产生独立确认帧：由既有 `ORDER_REPORT` 体现——正常是状态转 `CANCELLED`；若撤单在途时该单被成交吃掉则落成 `ALL_TRADED`；也可能转成终态 `PartTradedCancelled`（部分成交后撤销）。这些都表示已无未成交余量（状态取值见契约 rest §2.9.3；前端收口判据见契约 webui-ws §5 第 18 条），见下一节。

## 时序与触发

- **响应**：无同步响应帧。下单/撤单结果由 `DZ_FRAME_ORDER_REPORT`（含 `REJECTED` 状态）异步推送，该帧契约见《帧契约：TD 数据同步》。`ORDER_REPORT`/`TRADE_REPORT` 的 `strategy_id` 由 td 网关按下单 `DzOrderReq.strategy_id` 回填（td 侧 OrderRefMap 按 `DzOrderId` 关联）。
- **来源标识（保留策略标识）**：非任何策略所下的订单用 `DzStrategyId` 保留值表达——外部单 `/external`、平台手工单 `/manual`、一键同步单 `/sync`（**不再用空串**）；`orders.strategy_id` 原样落库（ADR 0041）。保留值以 `/` 开头，与策略可执行文件名天然不冲突（策略名不允许以 `/` 开头）。dzweb 手工单缺省用 `/manual`，但**允许客户端改写为任意文本**（包括运行中策略名）——该字段表达**归属**而非来源，副作用见上节「dzweb 作为发送方」。
- **策略过滤**：策略 SDK 按 `strategy_id` == 本策略裸名的定向过滤（契约 strategy）；保留策略标识不等于任何策略名，**不参与策略过滤**——一律拦截、不投递给任何策略，也不作为策略身份出现在 SDK/UI 的策略维度中。
- **拒绝行为**：`account_id` 不在本进程配置 → 静默丢弃（DEBUG 日志，不回报）；账户已配置但**当前无运行会话** → 推 `ORDER_REPORT`（`status=REJECTED`），**分配账户级 `seq` 并落库**（#13）——`seq=0` 的帧会被消费端水位当作"快照已含"静默吞掉，既送不到策略、也进不了委托列表。无会话时没有会话交易日可用，`date` / `time` 取本地自然日与本地时钟秒（已知限制）。dzweb 发出的手工单走同一套拒绝行为：**平台侧已预检在线**（契约 rest §2.9.12 预检 3），因此「无会话」窗口只可能出现在预检通过后会话恰好断开（td 仍按上句推拒单，不会静默丢单）。
- **触发场景**：策略主动下单/撤单，以及 dzweb 手工下单（契约 rest §2.9.12）与手工撤单（契约 rest §2.9.13）；本契约不响应 `QUERY_FULL_SNAPSHOT`。

## 镜像

- 不进 dzweb 镜像（高频业务帧，见《帧契约：通用规则》§9）。
