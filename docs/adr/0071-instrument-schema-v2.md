# ADR 0071: instruments 表 schema v2——身份规则、字段收敛与加载性能

## Status

Accepted（2026-12-04，来自 #603；用户 2026-12-03/04 逐条拍板）

**Supersedes**：
- [ADR 0041](0041-sqlite-only-trade-store-schema-v1.md) 决策 1 中「`instruments` 暂留 trade.db」的**字段设计**（仍留在 trade.db，字段重建）；决策 3 中「`instruments` 的 ext 语义」；Consequences 中「`instruments` 多柜台同名冲突本轮不处理」
- [ADR 0011](0011-instrument-info-query-model.md) 中 `product_code` / `settle_cycle` 两个字段的决定（前者改名并保留，后者删除）

其余 ADR 0041 决策（四张交易表、trade.db 单库、无迁移链）**不变**。

## Context

`instruments` 表的 28 列是 2021 年按 CTP 单柜台设计的。接入第二个柜台（XTP / 外盘 / 第三方数据商）前，逐列核查暴露五类问题，全部有实盘数据支撑（华鑫期货账户，2026-12-03 登录，29816 行）：

**① 身份规则不清。** `instrument_id` / `symbol` / `name` 三列在 CTP 下恒等（29816/29816/29816 全部相等）。`symbol` 零生产读端。更严重的是 `instrument_id` 没有跨柜台命名空间约定——撞车后果是 `ON CONFLICT (instrument_id) DO UPDATE SET 全部非键列` 的**静默覆盖**，不报错、`updated_at` 照常推进。

**② 12 个列零读端。** 逐列核查生产代码（排除写入/投影/测试）后确认无任何读取方：`symbol`、`settle_cycle`、`is_inverse`、`currency`、`base_asset`、`underlying_multiple`、`update_day`，以及契约 §8 自称「保留但不承诺、不可查询」的 `settlement_method` / `option_exercise_style` / `option_series`。其中 `settle_cycle` / `is_inverse` / `base_asset` **连 CTP 都没有对应字段**（`CThostFtdcInstrumentField` 里零字段支持，vnpy 跨柜台抽象也无），是我们硬编码 `-1` / `0` / `""` 产生的占位。

**③ `ext` 不能索引。** 用户原话「ext 字段搜索慢」。`instruments` 的核心用途全是查询（可交易范围扫描、按品种、按标的），JSON 列只能全表扫 + 运行时解析。

**④ 日期语义误导。** `delisted_date` 字面是「摘牌日」，但 CTP `ExpireDate` 实际给的是**最后交易日**——最后交易日之后还有交割期，交割完成才摘牌，而**没有任何柜台下发真正的摘牌日**。实盘 6 所 8 个合约全部验证为最后交易日（`rb2612`=交割月 15 日、`T2612`=第二个周五、`MO2612`=第三个周五、`m2701`=第 10 个交易日……），且全部落在工作日。同时两列是 INTEGER 距纪元天数，与 ADR 0041 决策 4「DB TEXT」自相矛盾。

**⑤ 合约加载 107 秒。** 实盘 `Confirming → Ready` 的合约段耗时 107.4 秒。根因不是 CTP 限速：逐行 `enqueue` + `synchronous=FULL` 下批次只有约 10 行，每批一次 fsync（约 3.6ms × 2981 次）。基准实测同样数据量单事务写入只需 0.4 秒。对照老代码（`DzTrader3...20230813`）——它在 `bIsLast` 时一次性写库，且在回调里只攒内存。

另有独立的缺口：交易小节与集合竞价数据源从未落地（ADR 0018 决策 2 定了放 `platform.db`，但库里没这张表，SDK 用单小节退化表），导致 K 线切分三条已知偏差。

## Decision

### 1. `instruments` 重建为 15 列，全部物理列，零 ext

15 列：`instrument_id`、`exchange_id`、`instrument_name`、`product_class`、`product_id`、`contract_size`、`step_size`、`price_tick`、`list_date`、`last_trade_date`、`option_type`、`option_strike`、`underlying_id`、`updated_at`、`gateway`。

**为什么不用 ext 列收纳「品种大类特有」字段**：`ext` 无法建索引，而本表的用途全是范围/过滤查询。代价是物理列从 11 增到 15（其中 4 个只对部分品种有值），但**4 个可空列远比查询慢好**。四张交易表中的 `ext` **保留不变**——它们的 ext 里是 CTP 报单标识，只在登录日装载/重放匹配时按 `order_id` 读取，从不按 ext 键做全表过滤。

**为什么删 `currency`**：现有品种全部人民币（商品/股指/国债/套利都是，含套利的双腿计价）。ADR 0065 已定平台不持有账户币种。接外盘/币圈时重新评估。

**为什么删 `settle_cycle` / `is_inverse` / `base_asset`**：三者都不是「CTP 自带的」，而是 schema 设计时的预留。真实用途分别是 A 股 T+1（交易规则非合约属性）、币圈币本位反向合约、币圈交易对 base。接币圈时重新评估——届时 `base_asset` 可能需要配套 `quote_asset` 两列。

**为什么删四个下单量**：它们是 `(合约, 当前交易日)` 的函数而非合约静态属性。实盘证据：`rb2612`（临近交割月）min=30 而 `rb2701` min=1，全库 18 行异常值**全部是 `*2612` 合约**。且 CTP 无接口可查可靠的最小下单量（`ReqQryMaxOrderVolume` 给的是最大可报量，不带开平区分）。**最小下单量校验的正确落点是 `trading_rules` 三层配置**——配置能表达「开仓最少 2 手、平仓不受限」，CTP 字段不能。

**为什么删中间日期**（`CreateDate` / `StartDelivDate` / `EndDelivDate` / `DeliveryYear` / `DeliveryMonth` / 期权行权起止 / 首次通知日）：投机平台不交割（ADR 0011 Alternatives 已明文否决建模交割日），全部零读端。

### 2. `instrument_id` 用「国内期货所不加后缀」的命名空间

国内期货交易所（`SHFE`/`DCE`/`CZCE`/`CFFEX`/`INE`/`GFEX`）**不加后缀**，覆盖其全部品种（期货 + 期权 + 套利 + 月均价期货）；其余交易所加 `.交易所id`（`600547.SSE`、`ES.CME`）。

**为什么用「交易所」而非「柜台」做命名空间**：同一合约走不同柜台是同一个合约（`contract_size` / `price_tick` 是交易所事实）。**不用 ADR 0041 原设想的「网关前缀」**（`IB.266004536`）：那会让同一合约因换柜台分裂成两行。这同时消灭了 ADR 0041 的已知限制「`instruments` 多柜台同名冲突本轮不处理」。

**判定走单一数据源的交易所注册表**（`libs/core`，每行带 `is_cn_futures` 布尔），新增交易所只改注册表一处。**写端双向守卫**：`is_cn_futures` 与 `instrument_id` 是否含 `.` 必须一致，否则 ERROR + 拒该行——因为撞车的后果是静默覆盖。

**行业佐证**：vnpy 的 `vt_symbol = f"{symbol}.{exchange.value}"` 是同一形态；XTP 交易侧证券信息结构的字段名就是 `list_date` / `last_trade_date`。

### 3. 可交易窗口两列用边界哨兵，不用 NULL

`list_date` / `last_trade_date` 均为 `TEXT NOT NULL` + `YYYY-MM-DD`，无限制分别用 `1900-01-01` / `9999-12-31`。

**为什么不用 NULL**（实测）：`NULL <= :d` 求值为 NULL，WHERE 判为不满足，会**静默漏掉**套利合约（实盘 2127 行）。改 `COALESCE` 能救但**索引失效**（SQLite 对函数包裹的列不能用普通索引）。哨兵方案实测 `EXPLAIN QUERY PLAN` 走 `SEARCH USING INDEX`。

**为什么哨兵用 `1900-01-01` 而非 `1970-01-01`**：仓库已有 `DZ_DATE_NA = 0 = 1970-01-01`（语义「日期未提供/无效」）。若 `list_date` 哨兵也用 1970-01-01，同一文本会表示两个相反语义，且都命中实盘里 `listed_date = 0` 的 2017 行套利合约。

**「无限制」是有意义的业务状态**（股票永不退市、套利合约无挂牌日），不是信息缺失——所以用哨兵；其余字段的缺失是真·不知道，用 NULL。**这与「缺失即 NULL」政策不冲突，它们针对不同类型的字段。**

### 4. `product_class` 改 TEXT（17 值），`option_type` 改 TEXT（`call`/`put`）

`product_class` 现有 16 值改小写蛇形 + 补 `swap`。**不加 `CHECK` 约束**——schema 无迁移链，加它会让「新增一个值」变成重建整个库；校验放写端。

`option_type` **DB 存字符串，C++ 代码保持 `DzOptionType` 枚举不变**（`DzOptionType` 是公开 C API 类型，改它等于改 ABI；策略侧的枚举比较是编译期常量）。`dz_db_query_instruments` **返回字符串**——列类型由 schema 声明派生，特殊处理会破坏「列类型单一源」原则。

### 5. 合约加载改「`is_last` 时一次性入队」

替代逐行 enqueue。内存上限 10 万行（约 20MB），超限分批 flush。失败路径也 flush；`generation_` 变化时清空待写队列。

**为什么不动 `synchronous=FULL`**：订单/成交的抗断电承诺（ADR 0041 A4）不该为合约表牺牲。仅靠攒批即达 107s → 0.4s（267 倍）。**也不动 `orders`/`trades` 写入路径**——它们是真正低频（实盘当日 59 条回报）。

**多账户写入去重**：`td-config` 账户配置新增 `sync_instruments`（bool，默认 false）。通常只配一个账户为 true。这不是性能考虑（攒批后多账户也只慢 1 倍多），而是避免 `updated_at` 被多账户反复刷。

### 6. 交易小节表落地 `platform.db`，三张表

`trading_sessions`（主表，`key_type = 'product' | 'exchange'`）+ `trading_session_segments`（小节，一行一段）+ `auction_windows`（竞价窗口）。

**为什么三张表而非复刻旧库的逗号分隔字符串**：旧结构不可查询（要拆开才能查「某个时刻哪些品种在交易」）、无法防重复（旧库 `wr` 就有一条重复数据）、且 `"21:00:00"` 字符串要解析。新结构的 `begin_sec`/`end_sec` **就是 SDK `TradingSession` POD 的字段**，读出来直接填表。

**股票用 `key_type='exchange'` 的交易所级默认**（`SSE`/`SZSE`/`BSE` 各一行），不逐只配置——6000+ 只股票不可能逐个写。

**继承不在本表实现**：期权继承标的、套利取腿、月均价期货剥 `_f` 后缀——全在 K 线生成侧（`bar_strategy` 构造 `TradingSessionTable` 处）。理由是小节表是「品种 → 小节」的**事实数据**，不该承载「怎么继承」的**业务规则**；且继承规则会随新合约类型增长（`_o` → `_f` 就是新发现的）。

**种子**：90 个期货品种（来源 `/mnt/nas/shared/system.db` 的 `commonAttribute`，2026-12-03 版）+ 3 个交易所默认，编译进代码，首次建库时写入。版本更新**只补缺失的 key**，已存在的不动（用户手工改的优先）。

### 7. 测试形态：全字面量 SQL 断言改结构断言

`schema_catalog_test.cpp` 的 5 条 `kExpected*UpsertSql` 常量（单条 2000+ 字符，把整条 UPSERT 逐字符钉死）改为结构断言：INSERT 列清单 == 声明列序、`:param` 与列一一对应、`ON CONFLICT` 目标 == 业务键、`DO UPDATE SET` 覆盖全部非键列。

**理由**：这些测试的价值是「防 SQL 与 schema 声明漂移」，漂移的本质是**结构**不是**字面**。结构断言失败时能直接说出「DO UPDATE SET 漏了 updated_at」。**不保留旧接口兼容。**

## Alternatives

- **保留 `ext` 收纳品种特有字段**：查询慢（JSON 不可索引），而本表用途全是查询。**否决**。
- **`instrument_id` 用网关前缀**（ADR 0041 原设想）：同一合约走不同柜台分裂成两行，且 `IB.266004536` 不可读。**否决**。
- **日期端点用 NULL + `COALESCE` 查询**：索引失效。**否决**。
- **日期端点用 `1970-01-01`**：与 `DZ_DATE_NA` 语义冲突。**否决**。
- **尾部用 `expire_date` 而非 `last_trade_date`**：CTP 只给一个字段（分不出到期与最后交易日）；「到期」对期货是交割、对期权是行权，一个词两个事件；回测真正需要的是「最后一天能交易」。**否决**。
- **四个下单量留标准列**：动态数据 + 零读端 + CTP 无可靠最小值。**否决**，改由 `trading_rules` 配置承担。
- **`synchronous=NORMAL` 提升加载速度**：会牺牲订单/成交的抗断电承诺。**否决**，改用攒批（收益更大且零风险）。
- **只写代码不落 `platform.db`（继续用内置退化表）**：三条 K 线偏差无法消除。**否决**。
- **小节数据逐只配置股票**：6000+ 行配置不可维护。**否决**，用交易所级默认。

## Consequences

**正面**：
- `instruments` 从 28 列降到 15 列，4 个查询维度有索引，`product_class` / `option_type` 人类可读
- 多柜台身份规则确定，撞车从「静默覆盖」变成「登录时可见的 ERROR」
- 合约加载 107s → 0.4s
- 交易小节数据源落地，K 线三条已知偏差可消除
- 契约 §11 两条 `TODO(ctp-verify)` 核对项结案

**负面 / 已知限制**：
- **schema v1 → v2 无迁移链**：旧库改名保留 + 重建，`instruments` 数据不保留（登录时从柜台重查）
- **`instruments` 是登录时全量覆盖的表**：任何手工修改会被下次登录覆盖。若要持久化的人工修正须引入独立覆盖层（另一个设计）
- **`instrument_name` 覆盖率低**：期货 60%（但 SHFE 5%、INE 4%），**期权 0%**。契约须写清，前端不得假设该字段总能拿到
- **CFFEX 股指期权的 `underlying_id` 表内不存在**（指向指数代码），**禁止 JOIN 假设**
- **外盘的 `expiry_date` 与 `last_trade_date` 分离能力丢失**（TAP 是两个字段），只记最后交易日
- **`min_order_volume` 校验能力暂缺**（CTP 给不出可靠值，需 `trading_rules` 配置补）
- **SDK 仍无 `product_id` 条件查询**（只能按 `instrument_id` 精确匹配）
- **`DzInstrumentId[88]` 余量仅 1 字节**（CTP 最长 80 + `.IDEALPRO` 8 = 89 会溢出；但国内期货所不加后缀，实际最长 86）

**文档 / 契约**：`instrument.md` 大改（§4/§5/§7/§8/§11）、`td-config.md` 加 `sync_instruments`、`rest.md` 的 87 字节约束需复核、新增 `platform.db` 交易小节三表（无现成契约，ADR 0018 决策 2 是依据）。

**待办**（不属本 ADR，需独立票）：`trading_rules` 加 `min_order_volume`、SDK 加 `product_id` 过滤、`instruments` 写路径共享化、WebUI 数据管理、`instruments` 人工覆盖层。

## References

- 实盘数据验证：华鑫期货账户 2026-12-03 登录，`instruments` 29816 行
- 旧系统数据源：`/mnt/nas/shared/system.db` 的 `commonAttribute`（90 品种，2026-12-03 版）
- vnpy 跨柜台抽象：`ContractData` 只有 `option_listed` / `option_expiry` 两个日期，且各网关只对 OPTION 填
- 交易小节背景：[ADR 0018](0018-strategy-side-kline-and-trading-sessions.md) 决策 2/3
- 交易库背景：[ADR 0041](0041-sqlite-only-trade-store-schema-v1.md)
