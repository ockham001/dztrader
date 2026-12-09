# ADR 0072: 交易小节查询接口与存储表示

## Status

Accepted（2026-12-05，来自 #627）

> Superseded by [ADR 0073](0073-market-db-split-and-version-policy.md)（2026-12-06，库名 `platform.db` → `market.db`、存储层
> `libs/platformstore` → `libs/marketstore`、写入方 dzweb `run_schema` → master 建库期播种）。本文其余决策继续有效，
> 逐条 supersede 范围以 ADR 0073 的 Supersedes 段为准。

Supersedes（精确到措辞；未列出的决策与句子全部保留）：
- [ADR 0018](0018-strategy-side-kline-and-trading-sessions.md) 决策 3 的查询参数措辞「策略经新 C API 按 `instrument_id` 查询（SDK 内部解析 `exchange_id + product_code`）」——改为按 `(product_id, exchange_id)` 查询；同决策「返回定长 POD 结构而非结果集」以及决策 2/4/5 全部保留。

## Context

ADR 0018 决策 2/3 定了交易小节/集合竞价放独立 `platform.db`、由新 C API 返回定长 POD；ADR 0071 决策 6 定了三张表、90 品种 + 3 交易所默认种子与「继承规则不落在小节表」。实现落在新库 `libs/platformstore`（`dzplatformstore`）：schema/种子/只读查找单源，dzweb 的 `run_schema` 建库时写入，SDK 经新 C API 只读消费。

但两处细节 ADR 0018 没有写死：C API 的查询键取什么，以及 DB 与 POD 各用什么时间单位。#627 落地时两者都需要单独拍板——它们分别决定冻结 C ABI 的参数形状，以及「用户可直接改库」这条既有承诺在 DB 里是否还成立。

## Decision

### 1. 公开 C API 键 = `(product_id, exchange_id)`，不是 `instrument_id`

`dz_db_query_trading_sessions(product_id, exchange_id, out)` 返回 `DzTradingSessionTable`（定长 POD，容量 `DZ_MAX_TRADING_SESSIONS` / `DZ_MAX_AUCTION_WINDOWS`）与四态 `DzTradingSessionStatus`；仍不返回结果集。**为什么不用 ADR 0018 决策 3 原措辞的 `instrument_id`**：

- bar_strategy 侧调 API 前已从 `instruments` 元数据同时拿到 `product_id` 与 `exchange_id`；若 API 只收 `instrument_id`，SDK 必须再回查一次 trade.db 解析两键，等于每个品种多一次跨库读。
- 查找语义已由 ADR 0071 决策 6 固定为「品种级 `product` → 交易所级 `exchange` 默认」；把它放在入参上，调用方与测试直接可见，不需要在 SDK 内复刻一份。
- 继承规则（期权继承标的、套利取腿、月均价剥 `_f` 后缀）按 #603 spec 接缝 5 在 K 线生成侧实现，需要的是原始两键而不是已解析的合约；若 API 只收 `instrument_id`，继承逻辑会被迫回流到 SDK。

### 2. DB 存墙钟秒（0..86399），POD 用交易日内秒（18:00 锚点）

`platform.db` 的 `begin_sec` / `end_sec` 是距午夜墙钟秒（端点含；夜盘跨午夜的段按源数据拆两行），SDK `bar::TradingSession` 仍是交易日内秒。DB→POD 的换算只在 SDK 加载器一处、调用 `bar::TradingTime::from_clock` 完成；`dzplatformstore` 只返回 DB 原始墙钟秒，不依赖 SDK 头。

- 依据 #627 issue 的 DDL 注释「距午夜秒数」，也是 ADR 0018 决策 2「用户可直接改库」的落实：`21:00` 存 `75600`，人能直接读、直接按墙钟时刻筛。
- 交易日内秒是 POD 语义（ADR 0031 决策 4），换算保持单一来源；若 DB 也存交易日内秒，用户改库要先套 18:00 锚点、跨午夜段还要额外编码，等于让 DB 也承载一份 SDK 语义。
- issue 的「读出来直接填表」在 POD 层成立：加载器换算并校验后逐字段填 `DzTradingSessionTable`，框架侧 `session_table_from_c` 只做容器拷贝；它不表示 DB 要存 POD 单位。

### 3. 四态加载，降级不失败

C API 返回 `Loaded` / `Missing` / `Invalid` / `SourceUnavailable`；框架逐品种按「品种级 → 交易所级默认 → 内置退化表」加载，只有 `Loaded` 用真实表，其余三态一律退化并输出诊断，**策略启动不因小节数据源失败而失败**。

- `SourceUnavailable`（`platform.db` 缺失 / 旧库无三表）是部署级降级（dzweb 还没建新库），重启策略进程才重试；`Missing` / `Invalid` 是逐品种问题，分别对应补种子/手工加行与修该行内容。
- **为什么不用两态（命中/未命中）或抛异常**：三种非命中原因的可操作性不同（部署 / 补数据 / 修数据）；抛异常会让「没装平台库」变成策略起不来；退化表是既有口径（ADR 0032），不是新增兜底。

### 4. 种子版本更新只补缺失 key

`dzplatformstore::seed_trading_sessions()` 在 dzweb 建库/启动时幂等调用：只写缺失的 `key`（主表一行 + 小节/竞价段行），已存在的 key 及其行一律不动，包括用户手工改过的值。**为什么不用「按种子内容覆盖」或迁移链**：ADR 0018 决策 2 明确用户可直接改库，覆盖会吃掉人工修正；`platform.db` 无迁移链，升级语义只能是补缺。

## Consequences

**正面**：

- `platform.db` 三表成为交易小节/竞价窗口唯一真相源；真实表命中时三条 K 线偏差消除（[bar_strategy](../components/bar_strategy.md) §5.5）
- `dzplatformstore` 单点承载 schema/种子/只读查找，dzweb 建库与 SDK 读表不会各写一份表名/列名
- 查询键与 ADR 0071 决策 6 的查找语义一致，调用方与测试直接可见；SDK 不因合约解析新增 trade.db 读

**负面 / 已知限制**：

- **冻结 C ABI 从 49 增至 50**：`api.h` / `api.cpp` 的 `dz_*` 名称集合 +1（新增 `dz_db_query_trading_sessions`），`exported_symbols.map` 白名单结构不变，`public_surface_invariants_test.cpp` 的冻结表同步；ABI 稳定性仍按 ADR 0038 的 `0.x` 不承诺
- **键是 product/exchange 而非 instrument**：不能按任意 `instrument_id` 直接查表；继承规则未实现，期权/套利/月均价按原生 `product_id` 查找，命中不了退化并记诊断（ADR 0071 决策 6）
- **两种时间单位**：改 `platform.db` 必须用墙钟秒；把 DB 值当交易日内秒会错；夜盘跨午夜是两行而不是一行负区间
- **运行期不热重载**：`platform.db` 的修改在策略进程重启后生效（数据源按部署期事实处理）
- **种子只补缺失 key**：修改内置小节不会自动更新已有行（用户可改优先），需手工改库或另做数据迁移

**文档 / 契约**：[bar_strategy](../components/bar_strategy.md) §1/§5.5/§14 与冻结 C ABI 表已同步；[dzweb](../components/dzweb.md) 补平台库建库节。不计入帧契约——`platform.db` 三表不是帧协议。

## References

- 落地：[#627](https://github.com/ockham001/dztrader/issues/627)
- 决策依据：[ADR 0018](0018-strategy-side-kline-and-trading-sessions.md) 决策 2/3、[ADR 0071](0071-instrument-schema-v2.md) 决策 6、[ADR 0031](0031-tick-bar-synthesis-component.md) 决策 4、[ADR 0032](0032-auction-window-strategy-events.md) 决策 5、[ADR 0038](0038-version-strategy-and-sdk-artifact-naming.md) 决策 7
- 继承规则设计上下文：[#603](https://github.com/ockham001/dztrader/issues/603) spec 接缝 5
- 组件文档：[bar_strategy](../components/bar_strategy.md) §5.5、[dzweb](../components/dzweb.md)
- 代码：`libs/platformstore/include/dztrader/platformstore/trading_sessions.h`、`libs/strategy_api/src/trading_sessions.cpp`、`libs/strategy_api/include/dztrader/api.h`

## Amend (#708)：播种只在建库 / 自愈新建表时发生

> 原文保留不改（AGENTS §三 ADR 纪律）。决策 4 的「调用方」已由 [ADR 0073](0073-market-db-split-and-version-policy.md) 改为 master 建库期；本段补 [#697](https://github.com/ockham001/dztrader/issues/697) 之后「只补缺失 key」的确切适用范围与触发时机。

- **函数层契约不变**：直接调用 `seed_trading_sessions()`（`libs/marketstore/include/dztrader/marketstore/trading_sessions.h`）仍只写缺失的 `key`（主表一行 + 小节/竞价段行），已存在的 `key` 及其行一律不动、包括用户手工改过的值；主表行缺失但子行残留也按「已存在」跳过。
- **建库门面已变**：master 启动期的 `ensure_market_db()` 在版本一致时逐表判定——四张表齐全即零写入（不重播、不重写 `user_version`）；缺单张只建 / 只播该表；`instruments` 自愈建表不播种。门面只在新库首次建库时调用 `seed_trading_sessions()`；自愈新建表走 `create_and_seed_trading_sessions()`（建表 + 播种同一事务，绕过「已存在 key 不动」门禁按全量播种——目标表必刚建出、必为空）。
- **Consequences 的「种子只补缺失 key」现状**：同版本既有库不会自动更新已有行、也不会补新增的内置 key；用户手删的行不复活，「删掉整张表 → 重启 master」是重新生成小节数据的唯一可靠入口。修改内置小节内容 / 新增品种或交易所默认须随 `kMarketSchemaVersion` 一起发布（旧库按既有改名重建策略全量播种）。
