# ADR 0071: instruments 表 schema v2——身份规则、字段收敛与加载性能

## Status

Accepted（2026-12-04，来自 #603；用户 2026-12-03/04 逐条拍板）

> 决策 1 中「`instruments` 与四张交易表同生命周期」的结论已由 [ADR 0073](0073-market-db-split-and-version-policy.md)
> supersede（2026-12-06：表改住 `market.db`、schema 声明归 `libs/marketstore`，随 #646 落地）。15 列声明、身份规则、
> 哨兵、TEXT 枚举、攒批入队等其余决策继续有效。

Supersedes（精确到句；未列出的决策与句子全部保留）：
- [ADR 0041](0041-sqlite-only-trade-store-schema-v1.md) 决策 1 中「`instruments` 暂留，行情域落地后迁 `market.db`」的**后半句**（本 ADR 起 `instruments` 与四张交易表同生命周期，不再规划迁 `market.db`）；决策 3 的通用 `ext` 规则**本会波及 `instruments`**（该表实际从未引入 `ext`，本 ADR 明确保持零 `ext`）；决策 4 中 DB 日期表示层 `YYYYMMDD` **对 `instruments` 两列的适用**（改 TEXT `YYYY-MM-DD`；四张交易表的 `date` 列不受影响）；Consequences 中「`instruments` 多柜台同名冲突本轮不处理」
- [ADR 0011](0011-instrument-info-query-model.md) 中 `product_code`（改名 `product_id` 并保留）与 `settle_cycle`（删除）两个字段的决定；决策 3 中 `listed_date` / `delisted_date` 两列的命名与 INTEGER 类型（改 `list_date` / `last_trade_date` + TEXT）

其余 ADR 0041 / 0011 的决策与句子全部保留（含四张交易表、trade.db 单库、无迁移链、`instruments` 主键 `(instrument_id)`）。

## Context

`instruments` 表的 28 列是按 CTP 单柜台设计的（本仓 `schema_catalog.cpp` 首提交 2026-09-18，列集承自旧系统——旧库 `allSymbol` 最早 `createdAt` 为 2021-07-07）。接入第二个柜台（XTP / 外盘 / 第三方数据商）前，逐列核查暴露五类问题，全部有实盘数据支撑（华鑫期货账户，2026-12-03 登录，29816 行）：

**① 身份规则不清。** `symbol` 恒等于 `instrument_id`（29816/29816），零生产读端；`name` 仅 28269 行回退为 `instrument_id`，另 1547 行有真实中文名（`au2612`→`黄金2612`）——即三列并非恒等。更严重的是 `instrument_id` 没有跨柜台命名空间约定——撞车后果是 `ON CONFLICT (instrument_id) DO UPDATE SET 全部非键列` 的**静默覆盖**，不报错、`updated_at` 照常推进。

**② 10 个列零读端。** 逐列核查生产代码（排除写入/投影/测试）后确认无任何读取方：`symbol`、`settle_cycle`、`is_inverse`、`currency`、`base_asset`、`underlying_multiple`、`update_day`，以及《帧契约：合约信息》§8 自称「保留但不承诺、不可查询」的 `settlement_method` / `option_exercise_style` / `option_series`。其中 `settle_cycle` / `is_inverse` / `base_asset` **连 CTP 都没有对应字段**（`CThostFtdcInstrumentField` 里零字段支持，vnpy 跨柜台抽象也无），是我们硬编码 `-1` / `0` / `""` 产生的占位。另有四个下单量是动态数据（决策 1 另述），合计删除 14 列。

**③ `ext` 不能索引。** 用户原话「ext 字段搜索慢」。`instruments` 的核心用途全是查询（可交易范围扫描、按品种、按标的合约），JSON 列只能全表扫 + 运行时解析。

**④ 日期语义误导。** `delisted_date` 字面是「摘牌日」，但 CTP `ExpireDate` 实际给的是**最后交易日**——最后交易日之后还有交割期，交割完成才摘牌，而**没有任何柜台下发真正的摘牌日**。实盘 6 所 8 个合约全部验证为最后交易日（`rb2612`=交割月 15 日、`T2612`=第二个周五、`MO2612`=第三个周五、`m2701`=第 10 个交易日……），且全部落在工作日。同时两列是 INTEGER 距纪元天数，与 ADR 0041 决策 4「DB TEXT」自相矛盾。

**⑤ 合约加载 107 秒。** 实盘 `Confirming → Ready` 的合约段耗时 107.4 秒。根因不是 CTP 限速：逐行 `enqueue` + `synchronous=FULL` 下批次只有约 10 行，每批一次 fsync；29816 行按每行约 3.6ms 的 fsync 成本摊算即 107.3 秒（等价于 2981 批 × 约 36ms）。基准实测同样数据量单事务写入只需 0.4 秒。对照旧系统（仓库外，2023-08-13 版）——它在 `bIsLast` 时一次性写库，且在回调里只攒内存。

另有独立的缺口：交易小节与集合竞价数据源从未落地（ADR 0018 决策 2 定了放 `platform.db`，但库里没这张表，SDK 用单小节退化表），导致 K 线切分三条已知偏差。

## Decision

### 1. `instruments` 重建为 15 列，全部物理列，零 ext

15 列：`instrument_id`、`exchange_id`、`instrument_name`、`product_class`、`product_id`、`contract_size`、`step_size`、`price_tick`、`list_date`、`last_trade_date`、`option_type`、`option_strike`、`underlying_id`、`updated_at`、`gateway`。其中 `gateway` 是新增的平台内部列，须带 `platform_internal = true` 标记才会被排除出策略可见投影（现有 4 张交易表的 `gateway`/`ext` 已如此标注）——漏标会让 15 列全进投影。


删除的 14 列各有理由：`currency`（现有品种全人民币，ADR 0065 已定平台不持有账户币种，接外盘时重评）；`settle_cycle` / `is_inverse` / `base_asset`（**CTP 无对应字段**，是设计预留，真实用途分别是 A 股 T+1、币圈反向合约、币圈交易对 base）；四个下单量（是 `(合约, 交易日)` 的函数而非静态属性——`rb2612` min=30 而 `rb2701` min=1，全库 18 行异常**全是 `*2612`**；且 CTP 无可靠的最小值接口，校验的正确落点是 `trading_rules` 配置）；中间日期（投机平台不交割，ADR 0011 Alternatives 已否决）。

### 2. `instrument_id` 用「国内期货所不加后缀」的命名空间

国内期货交易所（`SHFE`/`DCE`/`CZCE`/`CFFEX`/`INE`/`GFEX`）**不加后缀**，覆盖其全部品种（期货 + 期权 + 套利 + 月均价期货）；其余交易所加 `.交易所id`（`600547.SSE`、`ES.CME`）。

用「交易所」而非「柜台」做命名空间：同一合约走不同柜台是同一个合约（`contract_size`/`price_tick` 是交易所事实）；不用《帧契约：合约信息》§5 现设想的「网关段前缀」（`IB.266004536`）——那会让同一合约因换柜台分裂成两行。判定走**单一数据源的交易所注册表**（`libs/core`，每行带 `is_cn_futures`），新增交易所只改一处；**写端双向守卫**：`is_cn_futures` 与 `instrument_id` 是否含 `.` 必须一致，否则 ERROR + 拒该行（撞车后果是静默覆盖）。佐证：vnpy 的 `vt_symbol = f"{symbol}.{exchange.value}"` 同形。

### 3. 可交易窗口两列用边界哨兵，不用 NULL

`list_date` / `last_trade_date` 均为 `TEXT NOT NULL` + `YYYY-MM-DD`，无限制分别用 `1900-01-01` / `9999-12-31`。不用 NULL：会让区间查询静默漏 2017 行无挂牌日的套利合约，`COALESCE` 则索引失效；不用 `1970-01-01`：与 `DZ_DATE_NA` 语义冲突。「无限制」是有意义的业务状态（股票永不退市、套利无挂牌日）而非信息缺失，故用哨兵；其余字段的缺失是真·不知道，用 NULL。

### 4. `product_class` 改 TEXT（17 值），`option_type` 改 TEXT（`call`/`put`）

`product_class` 代码里定义 16 个 `DZ_PRODUCT_*`（0–15，含 `unknown`/`tas`；实盘出现 4 个）改小写蛇形 + 补 `swap` 共 17 值。**不加 `CHECK` 约束**——schema 无迁移链，加它会让「新增一个值」变成重建整个库；校验放写端。

`option_type` **DB 存字符串，C++ 代码保持 `DzOptionType` 枚举不变**（`DzOptionType` 是公开 C API 类型，改它等于改 ABI；策略侧的枚举比较是编译期常量）。`dz_db_query_instruments` **返回字符串**——列类型由 schema 声明派生，特殊处理会破坏「列类型单一源」原则。

### 5. 合约加载改「`is_last` 时一次性入队」

替代逐行 enqueue：`is_last` 一次性入队，内存上限 10 万行（约 20MB），超限分批 flush；失败路径也 flush；`generation_` 变化时清空待写队列。不动 `synchronous=FULL`（[ADR 0012](0012-unified-td-db-and-abstraction.md) 决策 2 的抗断电承诺不为合约表牺牲），也不动 `orders`/`trades` 路径（真低频：实盘当日 59 条回报）。多账户去重由 `td-config` 新增的 `sync_instruments`（bool，默认 false，通常只配一个账户）承担，避免 `updated_at` 被反复刷。




### 6. 交易小节表落地 `platform.db`，三张表

`trading_sessions`（主表，`key_type = 'product' | 'exchange'`）+ `trading_session_segments`（小节，一行一段）+ `auction_windows`（竞价窗口）。

**三张表而非逗号分隔字符串**：旧结构不可查询、无法防重复（旧库有重复行：`classID=473` 的 `OI`/`SO` 两条）、时间要字符串解析；`begin_sec`/`end_sec` 就是 SDK `TradingSession` POD 的字段。**股票用交易所级默认**（`SSE`/`SZSE`/`BSE` 各一行，6000+ 只不逐只配）。**继承不在本表实现**：期权继承标的、套利取腿、月均价剥离 `_f` 后缀，全在 K 线生成侧——小节表是事实数据，不该承载业务规则，且继承规则会随新合约类型增长。

**种子**：90 个期货品种（来源 `/mnt/nas/shared/system.db` 的 `commonAttribute`，2026-12-03 版）+ 3 个交易所默认，编译进代码，首次建库时写入。版本更新**只补缺失的 key**，已存在的不动（用户手工改的优先）。

### 7. 测试形态：全字面量 SQL 断言改结构断言

`libs/tdstore/tests/schema_catalog_test.cpp` 的 5 条 `kExpected*UpsertSql` 常量（单条 2000+ 字符，把整条 UPSERT 逐字符钉死）改为结构断言：INSERT 列清单 == 声明列序、`:param` 与列一一对应、`ON CONFLICT` 目标 == 业务键、`DO UPDATE SET` 覆盖全部非键列。

**理由**：这些测试的价值是「防 SQL 与 schema 声明漂移」，漂移的本质是**结构**不是**字面**。结构断言失败时能直接说出「DO UPDATE SET 漏了 updated_at」。**不保留旧接口兼容。**

## Alternatives

- **保留 `ext` 收纳品种特有字段**：查询慢（JSON 不可索引），而本表用途全是查询。**否决**。
- **`instrument_id` 用网关段前缀**（《帧契约：合约信息》§5 现设想）：同一合约走不同柜台分裂成两行，且 `IB.266004536` 不可读。**否决**。
- **日期端点用 NULL + `COALESCE` 查询**：索引失效。**否决**。
- **日期端点用 `1970-01-01`**：与 `DZ_DATE_NA` 语义冲突。**否决**。
- **尾部用 `expire_date` 而非 `last_trade_date`**：CTP 只给一个字段（分不出到期与最后交易日）；「到期」对期货是交割、对期权是行权，一个词两个事件；回测真正需要的是「最后一天能交易」。**否决**。
- **四个下单量留标准列**：动态数据 + 零读端 + CTP 无可靠最小值。**否决**，改由 `trading_rules` 配置承担。
- **`synchronous=NORMAL` 提升加载速度**：会牺牲订单/成交的抗断电承诺。**否决**，改用攒批（收益更大且零风险）。
- **只写代码不落 `platform.db`（继续用内置退化表）**：三条 K 线偏差无法消除。**否决**。
- **小节数据逐只配置股票**：6000+ 行配置不可维护。**否决**，用交易所级默认。
- **复刻旧库的逗号分隔字符串小节表**：不可查询（要拆开才能按时刻筛）、无法防重复（旧库有重复行：`classID=473` 的 `OI`/`SO`）、时间要字符串解析。**否决**。

## Consequences

**正面**：
- `instruments` 从 28 列降到 15 列，4 个查询维度有索引，`product_class` / `option_type` 人类可读
- 多柜台身份规则确定，撞车从「静默覆盖」变成「登录时可见的 ERROR」
- 合约加载 107s → 0.4s
- 交易小节数据源落地，K 线三条已知偏差可消除
- 《帧契约：合约信息》§11 的 2、3 两条 `TODO(ctp-verify)` 核对项结案

**负面 / 已知限制**：
- **schema v1 → v2 无迁移链**：旧库改名保留 + 重建，`instruments` 数据不保留（登录时从柜台重查）
- **`instruments` 是登录时全量覆盖的表**：任何手工修改会被下次登录覆盖。若要持久化的人工修正须引入独立覆盖层（另一个设计）
- **`instrument_name` 覆盖率低且按交易所极不均衡**（纯期货 353/885 = 40%）：CFFEX / DCE / GFEX **100%**，**CZCE 0/247 = 0%**，SHFE 17/239 = 7%，INE 4/67 = 6%；**期权 0/26776**。契约须写清，前端不得假设该字段总能拿到
- **CFFEX 股指期权的 `underlying_id` 表内不存在**（指向指数代码），**禁止 JOIN 假设**
- **外盘的 `expiry_date` 与 `last_trade_date` 分离能力丢失**（TAP 是两个字段），只记最后交易日
- **`min_order_volume` 校验能力暂缺**（CTP 给不出可靠值，需 `trading_rules` 配置补）
- **SDK 仍无 `product_id` 条件查询**（只能按 `instrument_id` 精确匹配）
- **`DzInstrumentId[88]` 可用 87 字节**：CTP 类型上限 `char[81]`（≤80 字符），对不加后缀的国内期货所余量充足（实盘最长 18 字节）；但「80 + `.IDEALPRO` 9 = 89」的极端组合会溢出——写端须拒单而非截断

**文档 / 契约**：《帧契约：合约信息》§4/§5/§7/§8/§11 大改；《帧契约：td 配置》§2.2 加 `sync_instruments`；《帧契约：REST》§2.9.12 的 `instrument_id ≤ 87 字节` 需复核；新增 `platform.db` 交易小节三表（无现成契约，[ADR 0018](0018-strategy-side-kline-and-trading-sessions.md) 决策 2 是依据）。

**待办**（不属本 ADR，需独立票）：`trading_rules` 加 `min_order_volume`、SDK 加 `product_id` 过滤、`instruments` 写路径共享化、WebUI 数据管理、`instruments` 人工覆盖层。

## References

- 落地：[#603](https://github.com/ockham001/dztrader/issues/603)
- 帧契约：[instrument](../frame_contracts/instrument.md) §4/§5/§7/§8/§11、[td-config](../frame_contracts/td-config.md) §2.2、[rest](../frame_contracts/rest.md) §2.9.12
- 实盘数据验证：华鑫期货账户 2026-12-03 登录，`instruments` 29816 行
- 旧系统数据源：`/mnt/nas/shared/system.db` 的 `commonAttribute`（90 品种，2026-12-03 版）
- vnpy 跨柜台抽象：`ContractData` 只有 `option_listed` / `option_expiry` 两个日期，且各网关只对 OPTION 填
- 交易小节背景：[ADR 0018](0018-strategy-side-kline-and-trading-sessions.md) 决策 2/3
- 交易库背景：[ADR 0041](0041-sqlite-only-trade-store-schema-v1.md)

## Amend (#708)：播种只在建库 / 自愈新建表时发生

> 原文保留不改（AGENTS §三 ADR 纪律）。本段记录 [#697](https://github.com/ockham001/dztrader/issues/697) 落地后的实际语义；决策 6 的其余内容（三张表、6 个 `SessionPattern`、90 品种 + 3 交易所默认、继承规则不落表）继续有效。

决策 6 的「**种子**」句分两层理解：

- **函数层契约不变**：直接调用 `seed_trading_sessions()`（`libs/marketstore/include/dztrader/marketstore/trading_sessions.h`）仍「只补缺失的 key」——已存在的 `key` 一律不动、用户手工改的行优先。当前仓库内只有新库首次建库路径（`libs/marketstore/src/market_db.cpp`）与直接调用它的测试走这条契约。
- **建库门面已变**：master 启动期的 `ensure_market_db()` 在版本一致时逐表判定——四张表（`instruments` + 三张小节表）齐全即**零写入**（不开写连接、不写 `user_version`，WAL 不增长）；缺哪张只建哪张、只播该表的种子（新表必为空，按全量播种）；`instruments` 自愈建表但**不播种**（它是 td 全量同步写入的数据表，不是种子表）。自愈新建表另走 `create_and_seed_trading_sessions()`（建表 + 播种同一事务），不经过上面的函数层契约。
- **后果**：同版本既有库不再有任何补种路径——用户手工删掉的小节行**不会**在下次启动复活；只有整张表缺失才重建并重新播种，「删掉整张表 → 重启 master」是重新生成小节数据的唯一可靠入口。
- **新增 / 变更内置种子 key 必须随 `kMarketSchemaVersion` 一起发布**（旧库按既有改名重建策略全量播种），同版本既有库不会自动补齐。

依据：测试 `CompleteDbRepeatStartIsZeroWrite`、`MissingSingleSessionTableIsRebuiltAndSeededAlone`、`MissingInstrumentsTableInCurrentVersionDbIsSelfHealed`、`ExistingDbKeepsUserEditsAndDoesNotResurrectDeletedRows`（`libs/marketstore/tests/market_db_test.cpp`）。

## Amend (#837)：`instruments` 写路径共享化已了结

> 原文保留不改（AGENTS §三 ADR 纪律）。本段记录「待办」清单里 `instruments` 写路径共享化一项的落地结果；其余待办（`trading_rules` 加 `min_order_volume`、SDK 加 `product_id` 过滤、WebUI 数据管理、`instruments` 人工覆盖层）继续有效。

决策 3 把表示层编码放在写端时，策略 SDK 的 `db::Row` 投影路径（`libs/strategy_api/src/td_instrument_query.cpp`）另留了一份同形的哨兵/日期编码——待办里的「共享化」指的就是这一处收敛。

- **已收敛**：`make_instrument_row` 不再自持哨兵字面量与日期格式化，一律调 `marketstore` 公开面（`instrument_format_list_date_text` / `instrument_format_last_trade_date_text` / `instrument_format_utc_iso8601`），与写端 `bind_instrument` 同源。哨兵值本身仍只存在于 `libs/marketstore/src/instruments_internal.h` 一处。
- **公开面按列具名、不暴露哨兵字符串**：B 类两列的「无限制」哨兵不同且不可互换（`list_date` = `1900-01-01`、`last_trade_date` = `9999-12-31`），若只公开 `days <= 0` 落「给定哨兵」的通用函数，调用方仍要各自持有字面量，等于把同形实现从一份变成 N 份。因此新增的是两个按列具名的编码函数，哨兵选择留在本库内。
- **行为无变化**：`td_instrument_query_test.cpp` 的两条用例（`MakeInstrumentRowMatchesSchemaOrder`、`MakeInstrumentRowOptionAndDateSentinels`，期望值取自契约而非实现）零改动通过——收敛前后编出的 15 列值逐字节相同。
- **范围只含日期/哨兵**：期权三列（`option_type` / `option_strike` / `underlying_id`）仍在投影路径自行处理，**没有**并入写端。原因不是遗漏：`db::Row` 需要「非期权 -> NULL」，而写端的 `instrument_option_type_token()` 对非期权返回空串——NULL 与空串在列约束上不可互换，合并会改变行为。本 ADR 决策 4 要求 `option_type` 存 `call`/`put` 文本这一层是一致的，两者只是「缺失值怎么表达」不同（写端有 NOT NULL 约束兜底，投影路径要还原成 SQL NULL）。

依据：[#837](https://github.com/ockham001/dztrader/issues/837)；全量实现点枚举与该票的人工范围标注见该 issue 的评论（范围内仅 `td_instrument_query.cpp` 一处）。

## Amend (#844)：`product_class` 字典 17 → 18 值（新增 `repo`）

> 决策 4 的「改小写蛇形 + 补 `swap` 共 17 值」记录的是 schema v2 定稿时的取值域快照，**保留原文不改**（ADR 不可变）。取值域的当前真相源是《帧契约：合约信息》§6；本段只记录本次追加。

- **新增 `repo`（国债逆回购）**：第三方导入放开证券品类后，国债逆回购（`GC001` / `R001` 等）有明确语义但原字典无取值；#844 起字典为 **18 值**，写端清单 `kInstrumentProductClasses`（`libs/marketstore/include/dztrader/marketstore/instruments.h`）由 #855 同步增加一项（本票为契约先行，代码清单此刻仍是 17 项）。逆回购不得写 `bond`、判定不出的细分不得写 `unknown`（契约 instrument §6）。
- **决策 4 的其余结论不变**：`product_class` 仍是 TEXT、**不加**数据库 `CHECK` 约束（增一个取值不触发重建），校验仍在写端；`option_type` 的 `call` / `put` 文本表示不变。
- **C++ 枚举不扩**：`DzProductClass` 保持 16 值（0–15，已含 `equity` / `etf` / `fund` / `bond` / `cb` / `index` 等证券类，缺 `swap` 与 `repo`）；`repo` 属第三方导入取值，不要求扩公开 C API 枚举。写端取值域以字典清单为准，不是该枚举（契约 instrument §6）。
- **依据**：本次契约与 ADR 变更由 [#844](https://github.com/ockham001/dztrader/issues/844) 落地，证券品类放开的整体理由与三处人为边界见 [ADR 0082](0082-third-party-instrument-import-writer.md) 的 `## Amend (#844)`。
