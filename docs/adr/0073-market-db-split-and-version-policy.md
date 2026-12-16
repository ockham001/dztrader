# ADR 0073: 行情库（market.db）——行情元数据与交易数据分库

## Status

Accepted（2026-12-06，来自设计会话；用户逐条拍板 2026-12-06）

Supersedes（精确到句；未列出的决策与句子全部保留）：

- [ADR 0041](0041-sqlite-only-trade-store-schema-v1.md) 决策 1 中「`instruments` 暂留，行情域落地后迁 `market.db`」——**本 ADR 恢复该半句并落地**。该半句曾被 [ADR 0071](0071-instrument-schema-v2.md) 第 8 行 supersede（「`instruments` 与四张交易表同生命周期，不再规划迁 `market.db`」），本 ADR 再反向恢复。ADR 0071 的其余决策（15 列、身份规则、哨兵、TEXT 枚举、攒批入队）全部保留。ADR 0041 决策 1 的其余部分（`trade.db` 只存四张交易表、文件命名表）继续有效，其中 `market.db` 从「预留」转为「落地」。
- [ADR 0071](0071-instrument-schema-v2.md) 决策 6 中「交易小节表落地 `platform.db`」的**库名判定**——三张表的定义、结构、种子策略全部保留，物理落点改为 `market.db`。
- [ADR 0072](0072-trading-session-query-and-storage.md) 决策 2 的**库名**表述（`platform.db` → `market.db`；墙钟秒存储、POD 用交易日内秒、换算只在 SDK 加载器一处——全部保留）；决策 4 中 `seed_trading_sessions()`「在 dzweb 建库/启动时幂等调用」的**调用方**（改为 master 建库期，语义「只补缺失 key、已存在的不动」保留）。决策 1（C API 键取 `(product_id, exchange_id)`）与决策 3（四态加载）保留。
- [ADR 0018](0018-strategy-side-kline-and-trading-sessions.md) 决策 2 中「放独立 `platform.db`」的**库名**（改为 `market.db`）与「dzweb 写」的**写入方**（改为 master 建库期播种、td 写合约）。「用户可直接改库」「大类优先」「`td.db`、`webui.db` 都不动」全部保留。

不 supersede「无迁移链」：[ADR 0041](0041-sqlite-only-trade-store-schema-v1.md) 决策 5 对 `market.db` 同样适用，并由本 ADR 决策 4 精确化为「只有 master 能重建」。

## Context

行情域的元数据现在分散在两个库、且各自与别的东西混居：`instruments` 在 `trade.db`（与 `orders`/`trades`/`positions`/`trading_accounts` 同库），`trading_sessions` / `trading_session_segments` / `auction_windows` 在 `platform.db`（与 `users`/`login_history`/`market_sources`/`td_account_registry` 同库）。

**为什么必须分开**（按权重）：

1. **故障代价不对称。** 交易数据丢失只需重新交易，不影响继续下单与盈亏；行情元数据（合约字典、交易小节）丢失**盘中就是实打实的风险**——不知道该订阅什么、无法合成 K 线，且只能向数据提供商回补。两者不该共享故障域，也不该共享「重建/清空」的决策。
2. **多写入者需要独立的 schema 与版本纪律。** 将来会有 CTP 之外的第三方数据提供商（TqSdk / 掘金 / openctp）写入同一份合约字典；与账户交易数据同库会让「谁能写、谁是权威」说不清。
3. **域归属。** 合约字典与交易小节是行情域元数据。[ADR 0041](0041-sqlite-only-trade-store-schema-v1.md) 当初就预留了 `market.db`，本 ADR 是把当时的规划落地。
4. **外部直接读取与独立备份。** Python 侧研究可直接读行情库拿合约与小节，不必经过平台、不必接触交易数据；行情数据需要能独立备份/恢复。

**本节刻意不宣称「安全边界」**：同一 OS 用户仍可直接读 `trade.db`，分库不是访问控制。它解决的是「故障域、写入者纪律、备份粒度、默认路径」。

**约束本 ADR 全部决策的技术事实**（均经实测/代码核查，详见「实施依据」）：

- SQLite 写锁**库级全局**：写者越多单次事务等待越久（10 写者最坏 6.08 s，20 写者 15 s 超时下开始失败）。
- WAL 下**读者不参与写者竞争**：10 写者压力下只读连接 0 次超过 200 ms。
- `DELETE` 模式会让 dzweb 的 200 ms 读超时**真的失败**。
- `ATTACH` 下未限定表名按 `main` 优先解析 → 残留旧同名表会**静默读错值**；仓库现状 `ATTACH` 用法为零。
- `PRAGMA user_version` / `sqlite_master` **只反映 `main`**。
- `instruments` 的 `sync_instruments` 默认 `false` → **库与表必须存在，数据可以没有**。

## Decision

### 1. 行情元数据收敛到新库 `libs/marketstore`（`dzmarketstore`）

`market.db` 承载四张表：`instruments`（声明从 `libs/tdstore/src/schema_catalog.cpp` 搬入并从 `tdstore` 删除）+ `trading_sessions` / `trading_session_segments` / `auction_windows`（`libs/platformstore` 整个库并入后**删除**）。`InstrumentRecord`、写端契约校验（`instrument_rejection_reason` + `bind_instrument`）、`market_schemas()`、`ensure_market_db()` 一并归入。

**不用空目录 `libs/market_data`**（与将来的「行情数据 tick/K 线」进程重名）；`marketstore` 与 `tdstore`/`sysmonstore` 同族——**store 后缀表示「某个库的 schema/存储层」**。

**`platformstore` 删除而非保留**：三张表全部迁走，保留即「同一能力两套实现并存」（AGENTS §三.1）。

`platform.db` **保留**，继续承载 `users` / `login_history` / `security_config` / `ip_blacklist` / `ip_whitelist` / `market_sources` / `td_account_registry`。**`market_sources` 留在 `platform.db`**：它是 md 网关的行情源启停配置，与「数据提供商写行情元数据」是两件事，不因同名而混。

### 2. `market.db` 用 WAL；写端 15 s、读端保持 200 ms

`journal_mode=WAL`，由建库方设置一次（库级持久属性，各进程无需重复设置）。

**为什么不用 SQLite 默认的 `DELETE`**：写者对读者的阻塞会让 dzweb 的 200 ms 读超时在真实写压力下真的失败（实测 201 ms + busy 错误），或被迫把读超时放大到秒级而阻塞单 IO 线程。**「读端可以继续用 200 ms」这个前提本身就是 WAL 换来的。**

超时分档：**写连接 15000 ms**（td 两个 writer、master 建库）、**dzweb 只读 200 ms 不变**、SDK 只读 5000 ms 不变。这个不对称是刻意的——把 200 ms 提到 15 s 会让一次真正的锁故障把 dzweb 的单 IO 线程卡 15 秒，与契约 rest §2.9「不阻塞 IO 线程」直接冲突。

### 3. 跨库取数用**两个独立只读连接**，不用 `ATTACH`

dzweb 每次请求各开一个只读连接（一个 `trade.db`、一个 `market.db`）。

**为什么不用 `ATTACH`**：性能不是理由（0.242 ms vs 0.258 ms，无差别），真正理由是**正确性**——`ATTACH` 下未限定表名按 `main` 优先解析，只要 `trade.db` 残留一张旧 `instruments`，`JOIN` 就**静默读旧值**，不报错也不降级。两个独立连接下两张表在各自连接里都是裸名，物理上不可能互相遮蔽，SQL 也无需加库名前缀。附带好处：`user_version` / `sqlite_master` 的单库语义不再成为问题。

### 4. 建库与「改名重建」**只能由 master 执行**，且只在启动期

`market.db` 是多写入者文件（td 写 `instruments`、master 建库并播种小节、将来数据提供商也写）。因此 `ensure_market_db()` 只在 master 启动期调用一次，先于任何子进程；dzweb 与 td **只探测不重建**——版本不符就按各自降级语义处理，**不得自行改名重建**（多写入者各自重建会改名文件，而其他进程仍持旧 inode，即《帧契约：合约信息》§13 禁止的裂脑）。

版本不符 / `CORRUPT` / `NOTADB` → **改名保留 + 新建**（`MarketDbInitReport`，字段照 `TradeDbInitReport` 的 `status`/`previous_version`/`rebuild_reason`/`backup_path`）。这是 1.0.0 前的开发期策略，与 ADR 0041 决策 5 同口径；1.0.0 起必须改为迁移链（见 Consequences 待办 1）。**master 建库失败不阻塞启动**——平台整体起不来（td 也起不来、交易中断）的代价远大于行情元数据缺失。

**dzweb 必须同时卸掉现有职责**：`create_trading_session_schema` / `seed_trading_sessions` 现在由 `run_schema()` 调用，而 `run_schema` 有两个入口（`init_database` 与 `Repository` 构造函数，后者每次启动都会跑）——迁移后若不清除，dzweb 会继续把三张表建回 `platform.db`，形成两份数据分叉。这是本决策的**必做项**，不是可选项。

### 5. dzweb 列表查询改**两段式**，不再 `LEFT JOIN instruments`

`instruments` 迁出后同库 `JOIN` 已不可行。改为：先在 `trade.db` 完成分页（不 JOIN），再对当页出现的 `instrument_id`（≤ 分页上限）批量查 `market.db` 的 `price_tick`。查不到或 `market.db` 不可用时 `price_tick = 0.0`，落到既有 `td_price_decimals(0.0, price)` 兜底——**与现状 `LEFT JOIN` 未命中完全等价**。适用三个列表端点与 `td_query_price_tick` 单值查询。

顺带消除 JOIN 逐行回表开销。**但本决策不解决 issue [#288](https://github.com/ockham001/dztrader/issues/288)**：#288 的根因是 `IN` 列表使 `ORDER BY` 退化为 `TEMP B-TREE`（20 账户首页 66.99 ms、连续翻页 144.66 ms），与回表正交，仍需独立方案。

### 6. td 进程拆**两个独立 `PersistWriter`**，为 v2 插件化留接缝

`trade_writer`（四张交易表）+ `market_writer`（`instruments`）；`PersistTask::Kind::InstrumentBatch` 从 `trade_writer` 的 `statement_for()` **移除**（不留两套），`AccountSession` 以 `PersistWriters { trade, market }` 聚合结构接收两个引用。

**理由**（两条，**都不是**「跨文件不原子」）：

1. **`FlushSignal` 的语义是「此前全部任务已提交」、跨表合一**。登录收尾只发一个 token，拆库后它不再覆盖 `instruments` → Ready 可能在合约尚未落库时翻转。故 flush 屏障改为**两个 token 并行等待、总超时 5 s**（并行而非串行，否则最坏 10 s）。
2. **损坏处理只能按库隔离**。`handle_corruption` → `ensure_trade_db` 会把整个库改名重建；共用一套路径意味着 `market.db` 损坏会误伤 `trade.db`，反之亦然。

**明确排除一个曾是主要理由的错误论证**：`orders` 虽无列级主键，但有唯一索引 `uq_orders_key (account_id, date, order_id)`，写端生成的是 `ON CONFLICT ... DO UPDATE`（`build_upsert_sql` 在无 PK 时回退到唯一索引），实测同批重试**不产生重复行**。故「整批重试会写出重复委托行」不成立，不作为拆 writer 的依据。

**v2 接缝**：两个 writer 已是两个独立队列/线程/连接，将来把「合约写入」抽成独立进程或插件（TqSdk / 掘金 / openctp）时替换 `market_writer` 的传输层即可。**本 ADR 不定义抽象接口、不占帧号**——没有真实第二实现时的抽象是推测性设计。

### 7. 降级语义：行情库不可用是**精度降级**，不是功能降级

委托 / 成交 / 持仓列表**照常返回** `available: true`（数据在 `trade.db`，完好），只有 `price_decimals` / `avg_price_decimals` 走兜底；响应体新增**可选字段** `market_reason`（`not_found` / `schema_mismatch` / `open_failed` / `busy`）供前端轻提示。

**`TdDegradedReason` 保持交易库语义不变、不复用**：它的 description 就是「交易库读端点降级原因」，塞入行情库的值会让一个枚举承载两个库语义，运维无法判断该修哪个库。行情库用独立的 `TdMarketReason`。

顺带修正既有映射错误：`SQLITE_READONLY`(8) / `SQLITE_CANTOPEN`(14) 现在落到 `query_failed`，语义应是 `open_failed`（WAL 库在不可写目录下只读打开会以 `SQLITE_READONLY` 失败，报成「查询失败」会误导排障）。

### 8. `trade.db` 降到 4 张表，`kTdSchemaVersion` bump 到 3

`tdstore::tables()` 从 `std::array<TableSchema, 5>` 降到 4；`kTdSchemaVersion` 2 → 3；`apps/webui/td_orders_query.h` 的 `kTdOrdersReadSchemaVersion` 同步改 3，4 处 `static_assert` **保留**（它们正是「版本升了而 dzweb 忘了改」的编译期拦截）。

**前置必修，与迁移正交、独立提交**：`libs/strategy_api/src/td_schema.cpp` 的 `td_instruments_schema()` 用 `storage().schemas.back()` 取合约表 schema（依赖「`instruments` 是末项」）。表数降到 4 后 `.back()` 会**静默指向 `trading_accounts`**——编译通过、测试可能也过，运行时把账户资金表当合约表用。必须**先**改为按名查；该改动在 5 张表时行为完全等价，可作为独立验证基线。[ADR 0067](0067-td-parent-order-aggregation.md) 决策 4 记录过同一个坑。

**`trade.db` 残留的旧 `instruments` 不会自动清理**：`ensure_trade_db` 在版本一致时只做幂等 `CREATE ... IF NOT EXISTS`，不删多余表。bump 到 3 会触发一次整体重建从而清掉它；之后若再出现只能手工清理（本 ADR 不为此加代码检测）。

## Alternatives

- **三张小节表继续留在 `platform.db`，只迁 `instruments`**：行情元数据仍分散两库，`market.db` 无法作为唯一真相源，备份也要跨两个文件。**否决**。
- **`market.db` 由 dzweb 建库**（沿用今天 `platform.db` 的职责划分）：dzweb 可独立启动（api-only 调试模式）且与 td 启动次序不保证，「先于写入者存在」无法保证；且它不链接 `dztdstore`，建 `instruments` 表需新依赖。**否决**，改 master。
- **读端用 `ATTACH` 跨库 JOIN**：性能无差别，但未限定表名按 `main` 优先解析会静默读错值，须给所有 SQL 加库名前缀。用两个独立连接从结构上消除该类风险。**否决**。
- **保留 `LEFT JOIN`，把 `instruments` 用视图或临时表镜像进 `trade.db`**：双份数据与双份同步问题，且行情库不可用时视图行为更复杂。**否决**。
- **一个 writer + 两个连接 / 跨文件单事务**：`FlushSignal` 的单 token 语义被破坏，损坏处理无法按库隔离；跨文件事务在 WAL 下不原子（`COMMIT` 不报错，断电可能只有一个文件生效）。**否决**。
- **`market.db` 用 `journal_mode=DELETE`**：读端 200 ms 会真的失败，或被迫放大到秒级而阻塞单 IO 线程。**否决**。
- **`market.db` 损坏时拒绝启动、不改名**：1.0.0 前没有不可丢失的数据，改名重建在开发期更省事。**否决**（1.0.0 起重新评估）。
- **`sync_instruments` 默认改 `true` 或去掉开关**：多账户共享写入时同一合约被写 N 遍、`updated_at` 反复刷新，「只想读不想写」的账户无法表达。**否决**，保持默认 `false` + 显式开关。
- **给 `instruments` 加复合索引 `(product_class, list_date)`**：属静态数据，按大类过滤的增量场景是将来独立的新表。本版不做，也不动既有 4 个单列索引。**否决**。

## Consequences

**正面**：

- 行情元数据收敛到单一真相源，「丢失需回补 vs 丢失只需重交易」这条不对称有了物理边界
- 第三方数据提供商接入有独立的 schema 与版本纪律
- Python 侧研究与独立备份可只碰行情库、不接触交易数据
- 列表查询省掉 JOIN 逐行回表；`market.db` 不可用不影响列表可用性
- 两个 writer 是 v2「合约写入插件化」的天然接缝

**负面 / 已知限制**：

- **1.0.0 之前无迁移链**：两个库都是「版本不符即改名重建」，`instruments` 数据不保留（登录时从柜台重查）、小节种子重新播种。1.0.0 起必须改为迁移链（待办 1）。
- **`market.db` 默认是空表**：`sync_instruments` 默认 `false`，新部署下库与表存在但无合约数据；所有消费方（含将来的数据存储进程）必须能处理空表。
- **多写入者串行排队**：写锁库级全局是 SQLite 固有属性，非本方案引入。15 s 写超时是当前容纳上限，**写者数继续增长需重新评估**（可能意味着「合约写入」该拆成独立进程 + 单写入者）。
- **文档/契约面较大**：《帧契约：合约信息》§4/§7/§13、《REST》§2.9.6/§2.9.8、《td 配置》§2.2、`docs/architecture.md` 数据库章节、`GLOSSARY.md`（新增「行情库」「行情元数据」「数据提供商」，并标注与「行情 API 库」的区别——`apps/ctp/CMakeLists.txt` 用「行情库」指 `CThostFtdcMdApi`）、`docs/components/` 四份。
- **`apps/ctp/md/` 零改动**：md 进程不读任何 DB（订阅列表来自帧请求、编译单元零 DB 符号、链接闭包无 sqlite），生产锁定目录不被触发。将来的「数据存储进程」是独立新进程，也不在此目录。
- **SDK 公开面另有变动**：`dz_db_open` / `dz_db_open_default` / 白名单拆分等属独立决策，见 [ADR 0074](0074-sdk-db-handle-and-schema-whitelist.md)。

**待办**：

1. **1.0.0 上线前必须完成数据库兼容性**：所有本地 SQLite 库改为迁移链（库改名/加表/删表/加列/删列/改类型/改索引都有对应前向迁移），不允许「一升级就丢数据」。约束**不绑定具体库名与表名**。以独立跟踪票承载，本 ADR 只负责记录与指向。
2. **v2 数据提供商插件化**：把「合约写入」抽成独立进程/插件；届时 `instruments` 变多来源（联合主键/按源分行），需新 ADR。
3. **数据存储进程**（独立于本 ADR）：读「当日可交易合约」→ 订阅 → 合成 K 线 → 存储。本 ADR 已为其备好 `instruments`（含 `list_date`/`last_trade_date` 哨兵与 4 个单列索引）与三张小节表。

## 实施依据

本节记录支撑上述决策的实测数字与代码位置，供实施与后续复核使用（**不是决策内容**，数字变化不改变决策）。

- **写者竞争**（WAL + `synchronous=FULL`，每事务 200 行 upsert × 25 事务）：2 写者最坏 1.17 s / 5 写者 3.98 s / 10 写者 6.08 s / 20 写者 15 s 超时下 5·500 失败。
- **读端不受影响**（10 写者压力，`busy_timeout=200ms`）：5515 次读取，p50 0.054 ms / p99 0.221 ms / max 1.85 ms，**0 次超 200 ms**。
- **`DELETE` 模式对照**（同压测）：出现 201 ms 读延迟与 busy 错误。
- **两个连接 vs `ATTACH`**（每请求 open+close）：0.242 ms vs 0.258 ms。
- **`ATTACH` 遮蔽**：同连接同时可见 `main.instruments`（旧值 0.5）与 `market.instruments`（正确 1.0）时，未限定表名命中 `main`。
- **既有 JOIN 回表代价**（固定当日 38000 匹配行，改合约表规模）：JOIN 34.76→43.59 ms、无 JOIN 17.78→18.25 ms（差值约 17–25 ms，主体是与逐行回表相关的固定开销）。
- **现状关键位置**：`apps/ctp/td/td_config.h`（`sync_instruments` 默认 `false`）、`libs/platformstore/src/trading_sessions.cpp`（`sqlite3_busy_timeout` 在 seed 内、建表之后）、`apps/webui/db_init.cpp`（`run_schema` 调三表建表与播种）、`apps/webui/repository.cpp`（`Repository` 构造亦调 `run_schema`）、`libs/strategy_api/src/td_schema.cpp`（`schemas.back()`）。

## References

- 设计会话：2026-12-06（用户逐条拍板；`instruments` 迁出与三张小节表并库为强制项，不考虑旧接口兼容）
- 域归属与文件命名：[ADR 0041](0041-sqlite-only-trade-store-schema-v1.md) 决策 1
- `instruments` 15 列与身份规则：[ADR 0071](0071-instrument-schema-v2.md)
- 交易小节查询与存储表示：[ADR 0072](0072-trading-session-query-and-storage.md)、[ADR 0018](0018-strategy-side-kline-and-trading-sessions.md) 决策 2/3
- `schemas.back()` 的坑：[ADR 0067](0067-td-parent-order-aggregation.md) 决策 4
- SDK 公开面（本 ADR 的配套决策）：[ADR 0074](0074-sdk-db-handle-and-schema-whitelist.md)、[ADR 0044](0044-strategy-sdk-db-layer-privatized.md)、[ADR 0038](0038-version-strategy-and-sdk-artifact-naming.md)
- 持久化失败与重试语义：[ADR 0042](0042-persist-failure-backpressure-and-retry.md)
- 分页性能既有缺口（**不在本 ADR 范围**）：[#288](https://github.com/ockham001/dztrader/issues/288)
- 帧契约：[instrument](../frame_contracts/instrument.md) §4/§7/§13、[rest](../frame_contracts/rest.md) §2.9.6/§2.9.8、[td-config](../frame_contracts/td-config.md) §2.2
- 组件文档：[dztd_ctp](../components/dztd_ctp.md)、[dzweb](../components/dzweb.md)、[bar_strategy](../components/bar_strategy.md) §5.5
- 术语：[GLOSSARY](../../GLOSSARY.md)

## Amend (#708)：播种门禁的最终形态（#697）

> 原文保留不改（AGENTS §三 ADR 纪律）。Status 段的 [ADR 0072](0072-trading-session-query-and-storage.md) 条里「语义『只补缺失 key、已存在的不动』保留」现按下面两层理解；决策 4 的「只有 master 能建库 / 改名重建」与决策 2 的超时分档全部不变。

- **函数层**：`seed_trading_sessions()` 仍只补缺失的 key（已存在的 key 及其行一律不动，用户手工改的行优先）——这是直接调用方与测试的契约。
- **门面层**：master 启动期的 `ensure_market_db()` 在版本一致时改为逐表判定——四张表（`instruments` + 三张小节表）齐全即**零写入**（不开写连接、不写 `user_version`，WAL 不增长）；缺哪张只建哪张、只播该表；`instruments` 自愈建表不播种（td 全量同步写入）。dzweb 与 td 仍**只探测不重建**（决策 4 不变）。
- **后果**：同版本既有库不再补种，用户手工删掉的行不复活；「删掉整张表 → 重启 master」是重新生成小节数据的唯一可靠入口；新增 / 变更内置种子 key 必须随 `kMarketSchemaVersion` 一起发布（旧库按既有改名重建策略全量播种）。
- **本段范围限于播种门禁**：决策 2 的写入者枚举与「dzweb 只读」是 [#700](https://github.com/ockham001/dztrader/issues/700) 之前的形态；dzweb 删行带来的第 3 个写入者、15 s 写档、只读档 200 ms 不变、仍不得建库 / 重建，已由 [ADR 0078](0078-market-db-dzweb-delete-writer.md) 记录（该 ADR 明确「不 supersede 其任何决策」），写入者纪律以其为准。

## Amend (#739)

**决策 8 的 `trade.db` schema 版本 3 → 4、`tdstore::tables()` 4 → 5**：新增 `settlement_statements` 表（柜台结算单原文归档；表定义、主键与 `seq` 语义见 [ADR 0041](0041-sqlite-only-trade-store-schema-v1.md) 的 Amend (#739)），`tdstore::tables()` 回到 5 张；`apps/webui/td_orders_query.h` 的 `kTdOrdersReadSchemaVersion` 同步改 4，5 处 `static_assert` **保留**（它们正是「版本升了而 dzweb 忘了改」的编译期拦截，决策 8 的其余表述不变）。

版本 bump 直接触发 [ADR 0041](0041-sqlite-only-trade-store-schema-v1.md) 决策 5（本 ADR Status 段确认继续有效）的既有策略「版本不符 → 旧库改名保留（quarantine）+ 新建空库」：**升级后界面上的历史交易数据清空、旧 `trade.db` 文件留在 quarantine**，不做迁移、不保留旧库可读路径（1.0.0 前无迁移链，本 ADR Consequences 待办 1 不变）。该后果用户已明确批准——2026-12-09 当面拍板，issue [#739](https://github.com/ockham001/dztrader/issues/739) 拍板记录 Q24「a」（同一决定亦记在 ADR 0041 的 Amend (#739)）。

## Amend (#933)

**决策 8 的 `trade.db` schema 版本 4 → 5、`tdstore::tables()` 5 → 6**：新增 `transfer_serials` 表（银期转账流水；表定义、列清单、唯一键与 `seq` 语义见 [ADR 0041](0041-sqlite-only-trade-store-schema-v1.md) 的 Amend (#933)），`tdstore::tables()` 回到 6 张；`kTdSchemaVersion` 4 → 5；`apps/webui/td_orders_query.h` 的 `kTdOrdersReadSchemaVersion` 同步改 5，既有 `static_assert` **保留**（它们正是「版本升了而 dzweb 忘了改」的编译期拦截，决策 8 的其余表述不变）。

版本 bump 直接触发 [ADR 0041](0041-sqlite-only-trade-store-schema-v1.md) 决策 5（本 ADR Status 段确认继续有效）的既有策略「版本不符 → 旧库改名保留（quarantine）+ 新建空库」：**升级后界面上的历史交易数据清空、旧 `trade.db` 文件留在 quarantine**，不做迁移、不保留旧库可读路径（1.0.0 前无迁移链，本 ADR Consequences 待办 1 不变）。该后果用户已明确批准——2026-12-16 设计会话（spec #930，用户逐条拍板）与 issue [#933](https://github.com/ockham001/dztrader/issues/933) 拍板记录（关键决策：schema v4 → v5、旧库隔离不迁移；同一决定亦记在 ADR 0041 的 Amend (#933)）。
