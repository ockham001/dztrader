# ADR 0092: 持仓同时保留持仓均价与开仓均价（帧字段、交易库列与计算口径）

## Status

Accepted（2026-12-25，用户拍板：两个都要，能算就都加上）

## Context

dztrader 的持仓行原先只有一个 `price`，按 CTP `PositionCost` 换算，契约语义是**持仓均价**（逐日盯市成本价）：昨仓按昨结算价、今仓按开仓价，每日结算后旧仓的显示价会随结算价变化。

用户对照快期发现该列与快期的「开仓均价」不一致。快期同时提供两列：**开仓均价**（CTP `OpenCost` 换算，实际未平仓开仓成本，不随每日结算漂移）与**持仓均价**（CTP `PositionCost` 换算）。以 2026-12-25 夜盘快期截图与 `trade.db` 对照，快期两列分别对齐 `OpenCost` 与 `PositionCost`；其中 `a2701` 空 3 手自 12-11 起未交易，dztrader 的 `price` 逐日从 5155 漂到 5052，快期持仓均价也是 5052，开仓均价仍是 5155。

进一步核对发现，dztrader 原有日内增量实现还有独立缺陷：开仓只做成交量加权，**平仓只减量、不改成本**，`price` 仅在持仓归零时清零。于是含日内开平的持仓连「持仓均价」也不等于柜台值（`jm2701` 空显示 1535.1068，快期持仓均价/开仓均价均为 1545.5；`cu2701` 空显示 95241.3333，快期持仓均价为 95200、开仓均价为 93698）。

CTP 的 `CThostFtdcInvestorPositionField` 同时提供 `PositionCost`（持仓成本）与 `OpenCost`（开仓成本），以及 `PreSettlementPrice`；登录快照只提供每方向的聚合金额，不提供开仓批次明细（本仓未接入 `ReqQryInvestorPositionDetail`）。

用户最终选择：**开仓均价与持仓均价都要展示**；两者在 dztrader 侧均可计算（登录快照金额 + 日内成交流水按先开先平维护成本桶）。

## Decision

1. **字段与语义**：`DzPositionInfo` 新增 `double open_price`（紧邻 `price`）；`price` 继续表示**持仓均价**，`open_price` 表示**开仓均价**。交易库 `positions` 表新增 `open_price REAL` 列（列序在 `price` 之后），schema 版本 `kTdSchemaVersion` 5 → 6（无迁移链：旧库按既有规则改名保留后新建空库）。
2. **查询快照**：登录/重连的持仓查询按今/昨两桶分别保留成本：
   - `position_price`（持仓均价）= 桶内 `PositionCost / (量 × 合约乘数)`；
   - `open_price`（开仓均价）= 桶内 `OpenCost / (量 × 合约乘数)`。
   - SHFE/INE 查询本身分今/昨行，逐行归桶；非 SHFE/INE 单行同时含今昨仓时，用 `PreSettlementPrice` 拆分：今仓持仓成本 = `PositionCost − 昨仓量 × PreSettlementPrice × 合约乘数`，今仓开仓成本取同值，昨仓开仓成本 = `OpenCost − 今仓成本`；`PreSettlementPrice` 无效或拆分出现负值时，两桶分别按量比例分摊（降级，不把聚合均价当作精确值）。
3. **日内增量**：每方向维护今/昨两个成本批次队列，每个批次记录 `(volume, open_price, position_price)`：
   - 开仓成交追加到今仓队列头尾，两价均用成交价；
   - 平仓成交先按与今昨扣减相同的顺序确定扣减桶（SHFE/INE 按 `CloseToday`/`CloseYesterday`/普通平仓标志；其余交易所昨仓先于今仓），再从桶**队头**按先开先平扣减量，并同时扣除该批次对应的两套成本；
   - 每次操作后两价都按**剩余批次**的加权成本重算；总持仓归零时两价清零；
   - 任一业务字段（`volume` / `today_volume` / `yd_volume` / `frozen_volume` / `price` / `open_price`）变化即取新 `seq` 推 `POSITION_INFO` 并单行 upsert。
4. **读取与展示**：REST/WS 持仓行新增必填字段 `open_price`（double 全精度），`price` 保持持仓均价；`price_decimals` 同时用于两个价格的显示小数位。前端仪表盘持仓详情列与交易数据页持仓表同时展示两列。
5. **为什么不用另外两个方案**：
   - 只把 `price` 改成开仓均价、砍掉持仓均价：用户明确要两者都看，且快期两者并存，砍掉会让盯市成本不可见；
   - 只保留持仓均价并修平仓成本：隔夜仓仍会与快期开仓均价不同，回答不了这次对照问题；
   - 由 dzweb/前端从 `trades` 重算开仓均价：缺少昨仓开仓成本基准（只有登录快照的 `OpenCost` 能给），且历史 `trades` 不覆盖建库前持仓。

## Consequences

- **公开帧布局变化**：`DzPositionInfo` 增大且字段偏移变化；td / SDK / dzweb 需同仓重编译，旧二进制不混跑（与 ADR 0007 的 ABI 约束同型）。
- **交易库 schema v5 → v6**：新增 `open_price` 列；升级后旧 `trade.db` 按既有规则改名保留、新建空库，历史持仓行不再回填（本仓 1.0.0 前无迁移链）。
- **修复既有偏差**：`jm2701` / `cu2701` 等含日内开平的持仓，持仓均价不再残留已平仓成本；新增 `open_price` 后隔夜仓的开仓均价不再随每日结算价漂移。
- **已知限制（昨仓部分平仓）**：登录快照只给每方向昨仓的聚合 `OpenCost`，没有逐笔开仓批次；对昨仓做**部分**平仓时，只能按桶内均价扣减，若昨仓原本由多笔不同开仓价组成，开仓均价可能与逐笔批次口径有微小差异（需接入 `ReqQryInvestorPositionDetail` 才能完全消除）；持仓均价不受此限（昨仓成本基准统一为昨结算价）。同一会话内新建的今仓批次保留逐笔队列，先开先平可精确复现快期。
- **兼容/降级**：`OpenCost` 不可用或合约乘数缺失时 `open_price` 写 0（表示不可用，不伪造）；行情库不可用时 `price_decimals` 仍按既有规则用 `price`（持仓均价）兜底。
- 文档同步：`td-data-sync` §3/§7、`rest` §2.9.4/§2.9.6、`webui-ws` §2.5、`GLOSSARY`、`dztd_ctp`、`dzweb` 与前端类型。

## References

- CTP `CThostFtdcInvestorPositionField`（`PositionCost` / `OpenCost` / `PreSettlementPrice`）与本仓 `third_party/ctp/linux/ThostFtdcUserApiStruct.h`
- 既有持仓模型：[ADR 0008](0008-td-position-model.md)、[ADR 0049](0049-position-pure-incremental-no-periodic-query.md) 及其 Amend (#1165)
- 交易库 schema：[ADR 0041](0041-sqlite-only-trade-store-schema-v1.md)、[ADR 0073](0073-market-db-split-and-version-policy.md)
- 相关 issue：#278（持仓均价对照审查）

## Amend（2026-12-26）：登录基准追加持仓明细查询，消除昨仓部分平仓的聚合近似偏差

**Consequences 中「已知限制（昨仓部分平仓）」改为仅适用于明细不可用时的回退路径**：上一会话遗留的开仓均价偏差（cu2701 快期 93197.5 / 93698.0 vs 聚合近似 93198.125 / 93698.5）根因已核实——聚合快照只有每方向昨仓的聚合 `OpenCost`，本地对昨仓部分平仓只能按桶内均价扣减；快期口径为逐笔批次先开先平（本仓 `trade.db` 实际成交按 FIFO 重建与快期完全一致）。

补充决策：

1. **登录基准链追加 `ReqQryInvestorPositionDetail`**：仅当聚合快照含持仓时，在聚合 `is_last` 成功收口后、资金查询之前以同一账户查询通道发送一笔明细查询（独立 request_id，最小发送间隔沿用 QueryPacer，10s 看门狗）。新增内部事件 `EventType::OnRspQryInvestorPositionDetail = 141`（106 已 retired，不复用旧号），SPI → `OnRspQryInvestorPositionDetailField` → `AccountSession` → `LoginFlow` → `PositionBook`；**本明细链本身不新增公开字段、不恢复公开 `DzPositionDetail`**；`open_price` 新增导致的公开帧/ABI 变化仍按本 ADR Decision 1 / Consequences 执行（见 `docs/frame_contracts/td-data-sync.md` §7）。
2. **明细为 best-effort 非致命增强**：明细发送被拒 / 超时 / `OnRspError` / 分片带错 / 行不合法（未知方向、非法开仓日期、交易日不符、非正开仓价、重复 key）/ 与聚合对账不一致（今昨量、今仓开仓与持仓成本、昨仓开仓成本）时，WARN 留证并回退聚合单批；不写 `last_error`、不改变登录状态、不占聚合持仓查询重试预算、不阻塞资金查询与 Ready。空明细（`is_last` 无行）等价于明细缺失，回退聚合。
3. **逐笔批次建桶**：对账成功时按 `OpenDate` 分今/昨桶（`OpenDate == 会话交易日` 为今，否则昨），按 `OpenDate` + `TradeID` 数值序（同日以 TradeID，不返回开仓时刻）排序作为先开先平队头；昨仓每笔 `position_price` 取聚合昨仓成本价（昨结算价），今仓取开仓价；`Volume` 按 CTP 语义为平仓后剩余手数，0 行忽略。`pre_settlement_price` / `PositionCost` / `OpenCost` 仍以聚合快照为准。
4. **ADR 0008 部分取代**：其 Decision 1「彻底删除 `ReqQryInvestorPositionDetail` 全链路」在内部逐笔成本批次用途上由本 Amend 取代（仍不恢复公开 `DzPositionDetail`）；聚合查询仍是唯一登录前置基准。见 [ADR 0008 Amend](0008-td-position-model.md)。
5. **契约与文档同步**：《帧契约：TD 数据同步》§3/§4、组件文档 `dztd_ctp` 同步上述链路、对账、降级与已知边界。
6. **`price_decimals` 兜底优先级**：持仓行的持仓均价与开仓均价共用同一 `price_decimals`；行情库 `price_tick` 不可用时，兜底取价优先 `price`（持仓均价），`price == 0` 时回退 `open_price`（开仓均价）。契约 rest §2.9.6 同步。
