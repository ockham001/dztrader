# ADR 0008: TD 持仓模型——聚合查询基准 + 成交/委托增量维护

## Status

Accepted

> 已被 [ADR 0049](0049-position-pure-incremental-no-periodic-query.md)（2026-11-21，持仓纯增量、取消周期查询）部分取代：决策 4「漂移自愈：Ready 后每 `qry_position_interval_s` 重查一次」整条废止，Consequences 中「均由下轮查询（≤ 一个查询间隔，默认 60s）收敛」「周期查询单次失败不解除」随之失效。本 ADR 其余决策（聚合查询建基准、`PositionHolding` 模型、成交/委托增量、不接入明细查询）全部保留——精确范围见 ADR 0049 的 Supersedes 段。

> 另被 [ADR 0067](0067-td-parent-order-aggregation.md)（2026-12-03，父单聚合）与 [ADR 0069](0069-td-auto-offset-resolution.md)（2026-12-03，AUTO 开平解析）部分取代：决策 5 中「AUTO/父子单聚合回报留待专项」一句与末句「`DZ_POSITION_EFFECT_AUTO` 先 fail-closed 显式拒绝」废止，Consequences 中「AUTO 行为变更」与「`enable_lock_mode` 配置保持休眠，与 OffsetConverter 一并留待 AUTO/拆分专项」两条随之失效（`enable_lock_mode` 由 ADR 0068 决策 10 删除，`OffsetConverter` 由 ADR 0069 Consequences 删除；决策 5 首句「本波不接入 OffsetConverter」的当期结论随之结束）。本 ADR 其余决策与句子全部保留——精确范围见 ADR 0067 / 0069 的 Supersedes 段。

## Context

td 侧存在两套"持仓计算"的雏形：

1. **明细权威模型**（已实现未接入）：`DzPositionDetail`（公开于 `libs/strategy_api/include/dztrader/struct.h`）+ `PositionHolding::details_`，以 `ReqQryInvestorPositionDetail` 为权威、成交只调整冻结；`on_rsp_qry_investor_position_detail` 目前是 TODO 桩，`OffsetConverter` 无生产调用者。
2. **生产实际行为**：仅登录/重连时 `ReqQryInvestorPosition` 聚合查询 → `PositionMirror` diff → DZ_FRAME_POSITION_INFO 帧 + DB 重灌；**盘中成交不更新持仓**，策略 `on_position_info` 空窗到下次查询。

问题：公开结构体把 CTP 概念泄露给策略（策略只消费聚合 `DzPositionInfo`）；明细查询有额外流控与数据量成本，对冻结的今昨拆分毫无帮助（CTP 明细也没有冻结字段）；盘中持仓空窗使策略/UI 看到过期持仓；OffsetConverter 需要今昨可用量但无数据源。参考 vnpy_ctp：只用聚合查询（`Position`/`YdPosition`/`TodayPosition`/`PositionCost`），完全不用持仓明细；vnpy converter 的活动挂单重算冻结与今昨拆分语义可直接借鉴。

## Decision

1. **数据源收敛为聚合查询**：`ReqQryInvestorPosition` 建基准，成交回报增量维护今昨/量/均价，委托回报维护冻结（活动平仓挂单本地重算，今仓优先、溢出到昨）。彻底**删除** `DzPositionDetail` 与 `ReqQryInvestorPositionDetail` 全链路（事件 106、SPI override、session 桩、测试）。
2. **持仓模型内部化**：新 `PositionHolding` 位于 `apps/ctp/td/td_position.{h,cpp}`，纯 C++ 结构（非 `DZ_DECLARE_ALIGNED_STRUCT`、不进公开头/SHM），按合约维护多/空两 `PositionSide {today, yd, price, frozen_td, frozen_yd, seq}`（`volume = today + yd` 派生）+ 活动平仓挂单表。
3. **盘中实时化**：任一业务字段变化 → 账户级 `seq` → DZ_FRAME_POSITION_INFO 帧 + `Kind::Position` 增量 upsert（同 seq）；登录/补查的首个成功查询仍走 `PositionRebuild` 全量重灌。
4. **漂移自愈**：Ready 后每 `qry_position_interval_s`（默认 5 → 60）重查一次，有差异才修正；快照覆盖本地量/今昨/均价（冻结仍由本地挂单维护）。
5. **本波不接入 OffsetConverter**（保留实现与单测，不接入下单路径）；AUTO/父子单聚合回报留待专项。其中 `DZ_POSITION_EFFECT_AUTO` 先 fail-closed 显式拒绝——现默认分支映射为 OPEN，未实现时会静默开仓。

**为什么不用另一个方案（明细权威）**：策略帧只有聚合结构；平今昨拆分只需今昨可用量，聚合查询已提供；冻结今昨无论哪条链路都要本地维护；明细的逐笔成本/开仓日无消费方；活跃会话下明细需额外流控查询且随持仓笔数增长。明细方案只剩"逐笔盈亏"这一未来可能需求，YAGNI，需要时再按新需求引入。

## Alternatives

- **保留明细查询作为今昨权威**：额外 CTP 流控消耗、数据量随 lot 数增长、对冻结拆分无增益、策略不可见。**否决**。
- **纯周期轮询（vnpy 2s 风格，不做增量）**：避免增量与快照的协调成本，但盘中 2002 依赖轮询间隔且全量查询频次高；本方案保留低频轮询做自愈、增量做实时。**否决**。
- **`DzPositionDetail` 移入 ctp 内部保留**：决定聚合模型后无任何消费方，保留即死代码，违反"同一能力不并存两套实现"。**否决**。

## Consequences

- **公开 API/ABI 变更**：`struct.h` 删除 `DzPositionDetail`；SDK/网关同仓同步发版（与 ADR 0007 的整组升级约束一致）。
- **DZ_FRAME_POSITION_INFO 盘中帧量增加**：成交与冻结变化都会推绝对态帧；消费者（SDK ingest、dzweb）无需改动，契约时序更新。
- **本地方案固有近似**：查询在途窗口（请求 → is_last）的成交可能被快照覆盖；冻结为本地活动挂单推导，与 CTP 查询冻结总量不符仅 WARN 不覆盖。均由下轮查询（≤ 一个查询间隔，默认 60s）收敛，需写入契约。
- **登录重放不重复计数**：kReplay 阶段只应用委托状态（冻结），跳过成交增量；基准未建立前不应用持仓（独立就绪标志，周期查询单次失败不解除）。
- **AUTO 行为变更**：未实现的 `DZ_POSITION_EFFECT_AUTO` 由"默认映射为 OPEN"改为显式拒绝；若策略曾依赖零初始化即开仓的未定义行为，需显式改传 OPEN。
- **`enable_lock_mode` 配置保持休眠**，与 OffsetConverter 一并留待 AUTO/拆分专项。

## References

- 帧契约：[td-data-sync](../frame_contracts/td-data-sync.md)
- 组件文档：[dztd_ctp](../components/dztd_ctp.md)
- 参考实现：vnpy_ctp `gateway/ctp_gateway.py` `onRspQryInvestorPosition`；vnpy `trader/converter.py` `PositionHolding`

## Amend（#1165，2026-12-25）：冻结与平仓今昨扣减顺序改为先昨后今

**Decision 1 中「活动平仓挂单本地重算，今仓优先、溢出到昨」作废。** 2026-12-25 实盘只读取证后（见 [ADR 0049 Amend](0049-position-pure-incremental-no-periodic-query.md)），非 SHFE/INE 的平仓与冻结按交易所先开先平：昨仓先于今仓，昨仓耗尽后溢至今仓；SHFE/INE 按报单标志（普通 `Close`/`CloseYesterday` 只平昨，`CloseToday` 只平今）。本 ADR 其他决策不变。

## Amend（2026-12-26）：为逐笔成本批次重新接入内部持仓明细查询

**Decision 1 中「彻底删除 `ReqQryInvestorPositionDetail` 全链路」与「不接入明细查询」被 [ADR 0092 Amend](0092-position-open-price-and-position-price.md) 部分取代**：为消除聚合快照在昨仓部分平仓上的开仓均价近似偏差（快期 93197.5 / 93698.0 vs 聚合近似 93198.125 / 93698.5），登录基准链在聚合持仓查询成功后追加一笔内部 `ReqQryInvestorPositionDetail`（新事件 141；106 已 retired，不复用旧号）作为逐笔开仓成本批次来源。聚合查询仍是唯一登录前置与权威基准（失败仍按原决策重试/登录失败），明细为**非致命**增强：失败 / 超时 / 对账不一致回退聚合单批，不阻塞登录、不写 `last_error`。公开 `DzPositionDetail` 保持删除；本明细链不新增公开字段，`open_price` 引起的公开帧布局/ABI 变化属 ADR 0092 范围、本 Amend 不改变。明细只进 `PositionBook` 内部今/昨桶的 `PositionOpenLot` 队列。
