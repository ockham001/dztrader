# ADR 0067: 父单聚合——`order_id` 是一笔逻辑委托，柜台 leg 完全在 td 内部

## Status

Accepted（2026-12-03，来自 #575；用户 2026-12-02 逐条拍板）

Supersedes（精确到句）：

- [ADR 0008](0008-td-position-model.md) 决策 5 中「AUTO/父子单聚合回报留待专项」一句——本 ADR（与 0069）就是该专项的实现形态；
- [ADR 0008](0008-td-position-model.md) Consequences 中「`enable_lock_mode` 配置保持休眠，与 OffsetConverter 一并留待 AUTO/拆分专项」——该专项即本次，`enable_lock_mode` 的处置见 [ADR 0068](0068-trading-rules-tiered-config.md) 决策 10。

## Context

AUTO 开平解析要把一笔委托拆成最多 3 笔柜台报单（平今 / 平昨 / 开仓），因为 `CombOffsetFlag[0]` 每笔只能填一个开平位。随之而来的问题是 `order_id` 标识什么。

仓内既有的唯一性假设全部建立在「1 个 `order_id` = 1 笔柜台报单」上：`orders` 表 `UNIQUE(account_id, date, order_id)` 且 upsert 走 `ON CONFLICT DO UPDATE`（`schema_catalog.cpp:44`）；契约《帧契约：WebUI / WS》§5 第 8 条「同键 `seq` 大者胜」会丢弃 N-1 条同键帧；前端委托列表按 `order_id` 做 Map upsert；下单 pending 是 `order_id` 单值闩；撤单定位是 `id_to_ctx_` 单槽（`td_account_session_pure.h:84`）。

而策略侧诉求相反——用户原话（2026-12-02）：

> 我们柜台内部下单的时候，就一个 orderid，这个 id 内部可能包含多个实际的委托单，但是我们至少对于策略部分，我们都用一个 orderid 来操作

即拆几笔是 td 的职责，不是调用方的。`trades` 表已经给出本仓的正确范式：`UNIQUE(account_id, date, exchange_id, trade_id)` 里 **`order_id` 不在唯一键中**（`schema_catalog.cpp:75`），N 笔成交天然挂在 1 个 `order_id` 下共存。

## Decision

1. **`order_id` 语义钉死为「一笔逻辑委托（父单）」**：策略、dzweb、前端、`orders` 表、`DzOrderReport` 帧只看到一条。拆出的柜台报单（leg）完全在 td 进程内部。

2. **帧布局不变**（`DzOrderReport` 不加字段、不动 `reserved[4]`、`sizeof` 不变，冻结字段表不红），只改 payload 语义：`volume` = 原始委托量，`volume_traded` = Σ leg 成交，`avg_price` = 加权均价，`status` = 聚合状态。

3. **每个 leg 独立持有全部柜台身份**：独立 `OrderRef`（CTP 要求会话内唯一且递增，共用会被拒错误码 22）、独立 `RequestID`、独立撤单定位坐标、独立冻结节。`active_orders_` 以 `order_ref` 为键（`td_position.h:149`）**已经是 per-leg 形状，不改**——冻结的唯一真相源仍是「每 leg 一条活动委托记录」。

4. **leg 明细只存一处：`orders.ext` 的 leg 数组**。现有单值 `order_ref` / `order_sys_id` 键继续表示主 leg（向后兼容），新增数组键存全部 leg 的 `{order_ref, order_sys_id, effect, volume, volume_traded}`。登录日装载按数组重建**全部** leg 的撤单坐标与冻结记录（现 `td_day_load` 每单只建 1 条，必须改为每 leg 一条）。

   **为什么不新增 `order_legs` 表**：`orders.ext` 是已存在的 TEXT JSON 列，键常量已集中（`td_persist_records.h:14`），老版本读端逐键 `find` + 类型检查 + `try/catch`，未知键取零值不崩。而新增表要动 `tdstore::tables()` 的 `std::array<TableSchema, 5>`（`schema_catalog.cpp:351`）——`libs/tdstore/tests/schema_catalog_test.cpp:227`、`libs/tdstore/tests/trade_db_test.cpp:83` 等多处断言表数 == 5 会红；`td_instruments_schema()` 用 `schemas.back()` 取合约表（`td_schema.cpp:80`），把新表追加到末尾会**静默把 `order_legs` 当成 instruments schema**；新表还会经 `td_schemas()` 自动进策略 SDK 的 `Database::open` 白名单，等于对策略可见却无查询 API。四笔代价换同一份事实，不换。

5. **撤单 = 撤该父单的全部未终态 leg**：已终态 leg 跳过（正常路径，非错误）。`AccountSession::cancel_order` 内部返回值由 `bool` 改三态（全部发出 / 部分发出 / 无可撤）；**公开 C API `dz_cancel_order` 不动，仍是 `bool`**——它表达「帧是否写入事件通道」，与柜台受理无关。

6. **聚合状态是转移函数，不是纯状态集合映射**。输入 = N 个 leg 的状态 **+ leg 委托量 + 父单当前状态**；父单一旦进入终态即**终态吸收**，后续 leg 回报不得把父单拉回非终态（重放路径必须受此约束）。三条硬规则：
   - 满成判据用 **Σ成交 vs Σ leg 委托量**，不用父单量——部分 leg 根本未发出（被本地前置校验拦下的量）时，父单 `volume` 仍大于 Σ leg 量，用父单量比会把「全成」错判成「部分成交后终止」。
   - `REJECTED` **只来自本地拒单路径**（`reject_order`），**不作为 leg 状态融合的输出**：CTP 拒单走 `OrderSubmitStatus`/`OnErrRtnOrderInsert`，不进 `OrderStatus` 状态机，融合函数的定义域里没有「被拒」这个 leg 状态。
   - 「全部 leg 终态且 Σ成交 < Σ leg 委托量」→ 新增枚举 `DZ_ORDER_PART_TRADED_CANCELLED`（加在枚举末尾，不复用现有数值）。

7. **终态判据收敛为单一真相源**。仓内现有**三份**语义集合（两份终态、一份其补集）：`td_position.cpp:77`（`is_terminal_order_status`）、`td_report_filter.cpp:81`（`active_orders`）、`apps/webui/td_stats.cpp:19`（`kUnfilledStatuses`，极性相反）。新增枚举值必须同时进前两处、并确认不进第三处，否则冻结会在重启/重放/统计三路中某一路复活。收敛方式：由 `tdstore` 或共享头提供一份 status 分类函数，两侧都不再自列常量。

8. **同一父单的多条 leg 变化在一个处理轮次内合并成一次推帧**。逐次推帧会让帧量变成拆单前的 N 倍，而下游每帧 JSON 构造+dump 的成本远高于 td 侧写帧（实测 2439 ns/帧 vs 42.6 ns）。合并键 = 父单 `order_id`。

9. **重放过滤器必须 leg 感知**。`ReportFilter` 现按 `order_id` 单槽比对 `{update_time, volume_traded, volume_canceled, status}`，且 `update_time` 回退即 `kSkip`（`td_report_filter.cpp:41`）。父单聚合后，后到 leg 的 `UpdateTime` 可能早于先前 leg 的，直接按父单维度比较会**吞掉**该 leg 的回报。修法：基准按 leg（`order_ref`）比对，再重算聚合并按 `seq` 推帧。

**为什么不用另外三个方案**：

- **(A) 一个 `order_id` 推 N 条 `ORDER_REPORT`**：正面违反 `orders` 唯一键（leg 互相 `ON CONFLICT DO UPDATE` 覆盖，静默丢数据）与「同键 `seq` 大者胜」（契约明文丢弃 N-1 条）；前端 Map 丢行、`pending` 首个回报即清。改动面约 20 文件 / 3 契约，且永久堵死 leg 级撤单。
- **(B) N 笔报单各一个 `order_id`，父单只在 td 内部**：改动量最小，但把拆单复杂度推给不了解持仓的策略层，与用户原话直接冲突。
- **(C) 扩 `DzOrderReport` 加 `parent_order_id` / `child_index`**：付了 (A) 的全部 DB/前端代价，再付帧 ABI 代价（`DzOrderId` 是 int64，`reserved[4]` 装不下，`sizeof` 必变），只换来「帧里看得出父子」这点便利。

**(A)/(C) 的真正代价不是文件数，而是让「`order_id` 是什么」在同一套契约里出现两种互斥含义**——此后每一处「同键合并」都要重新裁决。这是不可逆的语义污染。

**`'2'` 的处置与本 ADR 解耦**：新枚举值在本 ADR 只用于**父单聚合展示**（零敞口风险）。把 CTP `'2'`（`PartTradedNotQueueing`）改判为终态**不在本 ADR**——CTP 文档从未声明它是终态，其自身 FAK 序列终点是 `'5'`，而现状（当非终态）= 多冻 = 挡下单，改错方向 = 提前释放冻结 = 超平。待实盘验证后再定（见 0069 Consequences）。

## Consequences

- **`orders` 表、前端、REST、dzweb 转发、统计水位（`order_id > known_max`）全部零改动** —— 它们对父单聚合天然正确。
- **不新增表 ⇒ 不 bump `kTdSchemaVersion`**。bump 会触发 `trade_db.cpp:217` 的改名重建，多实例下任一旧版本号实例启动即丢弃当日数据。新键走 `orders.ext`，DDL 零改动。
- **策略拿不到 leg 级开平明细**，且本轮**没有 leg 查询 API**（SDK 只有 order/trade/position/trading_account/instruments/bar 六个查询函数）。「我这笔平今成了没有」只能靠 DB 工具读 `orders.ext`。要做进策略可见面，另开票新增查询接口。
- **报单流控暴露面 ×N**：一笔 AUTO 单最多占 3 次报单配额。连发是否触发柜台「频繁报单」限制未定义，需实盘确认；这是 AUTO 的直接成本，接受。
- **新增 `DZ_ORDER_PART_TRADED_CANCELLED` 触及 7 处枚举清单**，必须同一次提交改完：3 份语义集合（决策 7）+ `apps/webui/td_row_json.cpp:83` 序列化 switch + `domain-payloads.schema.json` 的 `TdOrderStatus` enum（改 schema 后**重新生成** `generated.ts`，不手改）+ 契约 `rest.md` §2.9.3 状态清单 + 前端 `orderCancel.ts` 的可撤判据（新值属终态，必须进「不可撤」分支，否则默认分支会说「无法识别」）。
- **CTP `'2'` 的单腿映射仍待验证**（`td_ctp_mapping.cpp:113` 现状映射为非终态 `PART_TRADED`）。验证方法：FAK 小额部分成交，记录完整 `OnRtnOrder` 序列末帧是 `'2'` 还是 `'5'`，以及 `'2'` 之后是否还有帧。

## References

- 帧契约：[td-order](../frame_contracts/td-order.md)、[td-data-sync](../frame_contracts/td-data-sync.md)、[rest](../frame_contracts/rest.md) §2.9、[webui-ws](../frame_contracts/webui-ws.md) §5
- 相关 ADR：[0008](0008-td-position-model.md)（被本 ADR supersede 延后结论）、[0045](0045-trading-account-identity-lifecycle-and-accuracy.md)（登录日装载）、[0049](0049-position-pure-incremental-no-periodic-query.md)（持仓模型）、[0068](0068-trading-rules-tiered-config.md)（三层配置——`enable_lock_mode` 由 AUTO 顺序表取代）、[0069](0069-td-auto-offset-resolution.md)（AUTO 解析，本 ADR 的上游）、[0070](0070-td-compliance-risk-control.md)（合规风控；决策 3 的「按 leg 计数」在本 ADR 的 leg 模型上成立）
- 落地：[#574](https://github.com/ockham001/dztrader/issues/574)
