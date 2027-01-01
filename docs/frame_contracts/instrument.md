# 帧契约：合约信息

本契约规定合约信息的**查询化通路**。

合约静态数据**不再走帧推送**：`DZ_FRAME_TD_INSTRUMENT` 与 `DzInstrumentInfo`/`DzInstrumentLeg`/`DzInstrumentExt`/`DzInstrumentTickTier`
已全链路删除、帧号释放（ADR 0011）；静态数据一律经**行情库（`market.db`）** `instruments` 表查询（`dz_db_query_instruments`）。
类型层真相源：`libs/marketstore/include/dztrader/marketstore/instruments.h`（`InstrumentRecord`，写端契约/行绑定）、
`libs/marketstore/include/dztrader/marketstore/instrument_schema.h`（`instruments_schema()` 声明；`instruments` 表 15 列随 [ADR 0071](../adr/0071-instrument-schema-v2.md) 重建，归属行情存储层随 #646 落地）。总则见《帧契约：通用规则》。

**实现注记**：交易库文件名（`trade.db`）、平台自有 schema 声明与 master 建库/重建已随 #244 落地（旧 v5 迁移链删除）；`instruments` 表 15 列重建随 #626 落地（schema v2，ADR 0071）；数据库句柄懒打开（#252 起）、SDK DB 层私有化（`libs/strategy_api/src/db/`）与四类 `dz_db_query_*` 的 `date` 参数已随 #252 落地（当前平台侧不再依赖公共 DB 端口），公开面收口为唯一无参入口 `dz_db_open()` 随 #649 落地（ADR 0074 决策 1）。**`instruments` 表自 #646 起住在行情库（`market.db`）、不再属于交易库**：schema 声明/写端契约/建库门面归 `libs/marketstore`（`dzmarketstore`），`market.db` 由 master 启动期建库（#642，ADR 0073）。

## 1. 覆盖帧

本契约**无帧**：合约信息不走帧通路（历史帧 `DZ_FRAME_TD_INSTRUMENT`/`DZ_FRAME_TD_QUERY_INSTRUMENT` 均已删除、号释放，见 ADR 0011/0014）。

## 2. 语义 / 数据流 / 路由

**数据流**（无帧通路；数据在行情库，经 DB 查询）：

```
登录（含重连重登）:  td 全量查合约 ─→ marketstore 落库行情库 market.db 的 instruments 表   （不再广播合约帧）
第三方导入（手动）:  数据提供商工具 ─→ 暂存（platform.db）──预览/确认──→ marketstore 同一套写端规则写同一张表
读数据:              策略 dz_db_query_instruments(db, instrument_id, fields)
                      └─ SDK 内部 DB 层 → marketstore 投影查询 → dztrader::ResultSet
```

- **前端入口**：本契约的合约数据只有 DB 查询通路，无帧、无读 REST/WS 入口。唯一相关的前端入口是「数据管理」的第三方导入子页（`/data/import`）的端点组（管理面写路径，仅 admin，见契约 rest §2.12）；它不涉及帧、不改变本契约的查询语义。

### 2.1 写入者与覆盖关系

行情库 `market.db` 有**四个写入者**（ADR 0073 / 0078 / [ADR 0082](../adr/0082-third-party-instrument-import-writer.md)）；其中写 `instruments` 表的是三个（master 只建库、播种交易小节，不写本表）：

| 写入者 | 写什么 | 对同键行的覆盖语义 |
|---|---|---|
| td 行情写入者（`dztd_*`） | 登录/重连后全量 upsert **在市**合约 | 整行 upsert（同键覆盖），`gateway` = td 实例名 |
| dzweb | 数据浏览器的 admin 删行（ADR 0078） | 只删不改 |
| 数据提供商工具（`dzdp_*`，v1 `dzdp_gm`） | 手动导入批次提交（ADR 0082） | 整行 upsert，字段与 `gateway` 按 §4.2 两模式决定 |

- **先后次序是「最后写入者胜」**（同键整行 upsert，无字段级时间戳）。td 全量同步只返回当前在市合约，因此：退市合约行不会被 td 触碰（导入补进来的历史行可长期保留）；**在市合约被导入改写后，下次 td 全量同步会把它覆盖回柜台值（含 `gateway`）**——导入对在市字段的效果只维持到该次同步。这是「自有数据为主、第三方只做修补」的物理体现，不是缺陷。
- 四个写入者之间**没有跨进程锁协议**：写锁由 SQLite 库级串行 + 各写者 15 s 写档（ADR 0073 决策 2）；导入是低频 admin 操作、单事务提交、持锁有界（ADR 0082 决策 4）。

## 3. Payload

本契约无帧（无 payload）。

## 4. instruments 表字段（15 列）

真相源：`libs/marketstore/include/dztrader/marketstore/instruments.h`（`InstrumentRecord`）与
`libs/marketstore/include/dztrader/marketstore/instrument_schema.h`（`instruments_schema()` 声明；行情库 schema 版本号
（SQLite `PRAGMA` 的 user_version）为 **2**；**无迁移链**——版本不符即旧库改名重建、旧 dev 库直接丢弃，
ADR 0073 决策 4 / [ADR 0071](../adr/0071-instrument-schema-v2.md)）。
15 列全部为物理列、**零 `ext`**；其中 `gateway` 是平台内部列（`platform_internal`），承诺列 **14 个**（§7）。

| 列 | SQLite 类型 | 约束 | 来源与填值 |
|---|---|---|---|
| `instrument_id` | TEXT | PK、NOT NULL | 平台唯一键；命名空间规则见 §5 |
| `exchange_id` | TEXT | NOT NULL | 平台注册表值。CTP 写入 = 柜台 `ExchangeID` 原样（逐字节相同；下单依赖）；第三方导入 = 提供商交易所名经显式映射得到（§5）。 |
| `instrument_name` | TEXT | NULL | 柜台 `InstrumentName`（落库前 GBK→UTF-8）；无值 = NULL（禁止空串） |
| `product_class` | TEXT | NOT NULL | 18 值小写蛇形（§6）；写端校验取值域 |
| `product_id` | TEXT | NULL | 柜台原生 `ProductID` 原样存（不归一化；套利是复合串）；第三方导入按 §5.2 重建，**无 CTP 原生值可作 oracle 的品类写 NULL**；无值 = NULL |
| `contract_size` | REAL | NOT NULL | 柜台 `VolumeMultiple`（合约乘数，>0；写端拒绝非法行） |
| `step_size` | REAL | NOT NULL | 1 平台单位对应的原生数量（CTP 恒 1.0；>0） |
| `price_tick` | REAL | NOT NULL | 柜台 `PriceTick`（>0；写端拒绝非法行） |
| `list_date` | TEXT | NOT NULL | `YYYY-MM-DD`；无限制 = `1900-01-01` |
| `last_trade_date` | TEXT | NOT NULL | `YYYY-MM-DD`；无限制 = `9999-12-31` |
| `option_type` | TEXT | NULL | 仅期权：`call` / `put`；非期权 = NULL |
| `option_strike` | REAL | NULL | 仅期权：行权价；非期权/无值 = NULL |
| `underlying_id` | TEXT | NULL | 仅期权：标的 `instrument_id`（§5）；非期权 = NULL |
| `updated_at` | TEXT | NOT NULL、DEFAULT `strftime('%Y-%m-%dT%H:%M:%SZ','now')` | UTC ISO8601（`YYYY-MM-DDTHH:MM:SSZ`）；每次 upsert 推进 |
| `gateway` | TEXT | NOT NULL、platform_internal | 写入来源标识：CTP 写入取 td 实例名（`dztd_*`，与 `ACCOUNT_STATUS.gateway_name` 同义）；第三方导入取数据提供商工具名（`dzdp_<provider>`，v1 为 `dzdp_gm`）。仅审计，见 §2.1 |

列序 = 声明序 = `dz_db_query_instruments` 空 `fields` 的返回列序（末列 `gateway` 平台内部、不返回，§7）。

### 4.1 NULL / 空串 / 哨兵三分法

三类字段三种处理，**不得混用**：

- **A 类（不可缺失）**：`instrument_id`、`exchange_id`、`product_class`、`contract_size`、`step_size`、
  `price_tick`、`updated_at`、`gateway` —— `NOT NULL` 且**无哨兵**。写端拿不到值（空串、`<= 0`、取值域外等）
  时**拒绝该行并记 ERROR**，不填 0/空串：`price_tick` 缺失会让风控静默跳过校验、`contract_size` 缺失会让
  持仓均价静默变 0，比拒绝写入危险。
- **B 类（无限制但有业务含义）**：`list_date`（无限制哨兵 `1900-01-01`）、`last_trade_date`（无限制哨兵
  `9999-12-31`）—— `TEXT NOT NULL` + `YYYY-MM-DD`。**不用 NULL**：`NULL <= :d` 会静默漏掉无挂牌日的套利合约，
  `COALESCE` 则索引失效；**不用 `1970-01-01`**：与 `dztrader::Date::INVALID`（= 0）语义冲突。
  写端把无效日期（`dztrader::Date::INVALID`，0）落到上述哨兵；`list_date` = 柜台 `OpenDate`（**不保证是交易日**），
  `last_trade_date` = 柜台 `ExpireDate`（= 最后交易日，核对项 §11 已结案）。
- **C 类（不适用）**：`instrument_name`、`product_id`、`option_type`、`option_strike`、`underlying_id` ——
  `NULL`，**禁止空串**（柜台返回 `""` → 存 NULL；非期权行的三个期权列恒 NULL）。

`updated_at` 为 UTC ISO8601 文本（秒级），**非严格单调**：同一秒或系统时钟回拨时可能相等/回退；仅供观测
（观测点，§10），**不作排序依据**（行序以 `instrument_id` 为准，§7）。

### 4.2 第三方导入的写入语义

第三方导入（ADR 0082）把一批已暂存的提供商行按两种模式应用到本表；`instrument_id` 是匹配键，**两种模式都不删除任何行**：

| 模式 | 已存在的行 | 不存在的行 | `gateway` |
|---|---|---|---|
| **补缺** | 仅当字段为 NULL 或哨兵值（§4.1）时用提供商值补，其余字段保持原值 | 新增 | 保持原值；新增行 = 提供商标识 |
| **覆盖** | 提供商能提供的列全部替换 | 新增 | 替换成提供商标识 |

- 两模式的差别只有两点：空字段补不补（补缺只补空、覆盖全换）与 `gateway` 改不改。**新增行在两模式都记提供商标识**（`dzdp_<provider>`，v1 `dzdp_gm`）；只有实际写入的行推进 `updated_at`，无变化行不写库。
- **`step_size` 在两模式都不参与替换**：它是平台常量（CTP 恒 1.0，§6），任何一方都不该覆盖它。
- **哨兵视为空**：`list_date` 的 `1900-01-01`、`last_trade_date` 的 `9999-12-31`、提供商给出的 `2038-01-01` 一律按「空」处理、可被补缺模式填充；写回时按 §4.1 B 类规则落库。
- **字段空值判定按导入执行时的数据库当前状态逐行做**，不按预览时刻的快照假设：预览携带库版本，提交前比对，版本不符则拒绝提交并要求重新预览（契约 rest §2.12）。
- **拒绝行整行跳过**并计入拒绝计数（附拒绝原因分类），不参与任何字段写入、不污染同批其它行；A 类字段拿不到合法值即拒行（§9），不填占位值。
- `product_id` 与郑商所三位编码规范化只在**导入写入路径**上执行（§5.1 / §5.2）：`product_id` 用重建值（新增行直接写；补缺模式对已有行的 NULL 值填；覆盖模式整列替换）；**无 CTP 原生值可作 oracle 的证券品类不重建、写 NULL（§5.2）**；`instrument_id` / `underlying_id` 按 §5.1 规范化。td 写入路径不重建、不改写任何 ID。

## 5. 身份规则

`instrument_id` 是平台全局唯一键，订单/持仓/行情/合约等所有数据以它引用。**命名空间规则**：
国内期货交易所（`SHFE`/`DCE`/`CZCE`/`CFFEX`/`INE`/`GFEX`，覆盖其**全部品种**：期货 + 期权 + 套利 +
月均价期货）**不加后缀**；其余交易所加 `.交易所id` 后缀（`600547.SSE`、`ES.CME`）。

**提供商交易所名 → 平台 id 是导入路径的显式映射**：第三方数据提供商使用自己的交易所命名（掘金 v1：
`SHSE` 对应平台 `SSE`，其余同名）。这个对应关系由**提供商映射层**维护、**双向**（请求方向：平台 id →
提供商名；响应方向：提供商名 → 平台 id），**不在交易所注册表里**——注册表仍只做逐字节匹配，未登记 /
未映射的名称仍 fail-closed：导入路径计入跳过（原因码 `unsupported_exchange`，契约 rest §2.12.3），
不归一化、不猜、不为提供商新增注册表行。这不改变「台账不归一化」的立场，只是承认提供商有自己的命名事实。

| 字段 | 语义 | 规则 |
|------|------|------|
| `instrument_id` | 平台唯一键 | 国内期货所 = 柜台原生代码（`rb2601`/`MA601`；**郑商所已到期合约在导入时按 §5.1 规范化，不再等于柜台原生码**）；其余 = `<原生代码>.<exchange_id>`。唯一性由 PK 保证（同键重复回报按覆盖语义 upsert）。 |
| `exchange_id` | 交易场所代码 | 平台注册表值（`libs/core/include/dztrader/core/exchange.h` 是「交易所列表 / 是否国内期货所」的**单一真相源**），逐字节与柜台一致（CTP 用 `InstrumentID + ExchangeID` 组合下单）；第三方导入经提供商交易所名显式映射（见上）得到，值仍必须是注册表值；未登记 / 未映射 fail-closed（不归一化、不猜）。 |
| `product_id` | 品种代码 | 柜台原生 `ProductID` 原样存（套利是 `SP rb&rb` 这类复合串）；第三方导入按 §5.2 规则重建，重建值必须与同合约的 CTP 原生值逐字节相同；无 CTP 原生值可作 oracle 的品类（证券品类）不重建、写 NULL；无值 = NULL。 |
| `instrument_name` | 合约名 | 柜台给的合约名（GBK→UTF-8）；无值 = NULL。覆盖率因柜台与交易所而异，**前端不得假设总能拿到**。 |

- **命名空间用「交易所」而非「柜台」**：同一合约走不同柜台是同一个合约（`contract_size`/`price_tick` 是交易所事实）。
- **写端双向守卫**：`is_cn_futures(exchange_id)` 与「`instrument_id` 是否含 `.`」必须一致，否则 ERROR + 拒该行
  （不一致意味着命名空间判定与 ID 构造走了两套依据，撞车后果是静默覆盖）。`dztrader::InstrumentId` 容量 88 字节
  （可用 87）：超过 87 字节的 ID 写端拒行，**不截断**。
- **禁止从 `instrument_id` 反向解析场所原生代码**（如剥离后缀恢复柜台 `InstrumentID`）：后缀仅为跨柜台唯一性约定，不是语法规则。
- **`underlying_id`**：仅期权有值，**与 `instrument_id` 同一命名空间规则**（§5 首段；标的也可能落在
  非国内期货所，如沪深 ETF 期权标的）。期货/股票等行即使柜台给了品种代码也**必须为 NULL**。
  - **商品期权**：值为标的**期货合约**的 `instrument_id`（表内存在、可 JOIN）。
  - **CFFEX 股指期权**：值为**指数代码**（`MO2612`/`IO2612`/`HO2612`），该代码不对应可交易合约、表内**不存在**，
    **禁止 JOIN 假设**（实盘 764 行全如此）。

### 5.1 郑商所三位月份编码的规范化

郑商所（`CZCE`）期货与期权合约标识用**三位月份编码**（`YMM`：1 位年份 + 2 位月份，如 `MA601` = 某个十年的 1 月），年份每十年回绕一次；`instruments` 主键是裸 `instrument_id`，导入十年前的退市合约会与在位三位编码撞主键。规则：把符合条件的三位编码补成四位（`YMM` → `YYMM`）。**三条不变式必须同时成立**：

1. **只改已到期、且到期年在冻结窗口内的合约。** 改写条件（全部满足才改写）：

   - `exchange_id` = `CZCE`；
   - 标识是「品种字母 + 三位数字」形态（期货）；期权按其标的判定（见第 3 条）；
   - `last_trade_date` **严格早于导入执行日**（已到期）；
   - `last_trade_date` 的年份 **≤ 2025**。

   末一条是当前部署窗口的冻结边界：CTP 字典里的在市合约（2026/2027 到期）全部是三位**原生**编码，2026 年及以后到期的合约可能已以三位 ID 存在于表内，改写它们会让同一合约出现两行。**在市合约的 `instrument_id` 逐字节直通下单与撤单报文**（网关没有剥后缀动作），任何改写都会让单子打到不存在的合约——这条不是风格要求，是防止实盘下错合约。

2. **年份取 `last_trade_date`（到期年），不取 `list_date`。** 三位编码缺少世纪/十年位，必须由真实到期年还原：`YY` = `last_trade_date` 的年份后两位，月份取编码里的两位月份（`01`–`12`）。跨年挂牌的合约（如 12 月挂牌、次年到期）按挂牌年会差一年。例：`MA601`（`last_trade_date` = 2016-01-14）→ `MA1601`；`MA512`（2015-12）→ `MA1512`。`list_date` **不参与**年份推导。

3. **期权级联同步。** 期权行（`option_type` 非 NULL）的 `underlying_id` 与 `instrument_id` 内嵌的标的月份段，必须与其标的合约的规范化结果**同源同值**：

   - 标的被改写 → 两处一起改为标的的规范化 ID：`SR707C6100` → `SR1707C6100`，`underlying_id` `SR707` → `SR1707`；
   - 标的未改写 → 两处都不改（`underlying_id` 与期权 ID 内嵌段保持三位原生形态）；
   - **标的判定来源（按优先级）**：① 同批暂存行里的标的行；② 目标库 `instruments` 里现有的标的行。两者都没有 → **该期权行整行拒绝**（计入拒绝，原因代码 underlying_unresolved，见契约 rest §2.12.3）——只导入期权品类且标的行既不在本批也不在库内时，级联无法判定，**不得用期权自身日期兜底**；两个来源都按 `underlying_id` 的**原值逐字节**匹配，**不做**未规范化的三位原生标识与四位规范化 ID 的等价查询（不剥补年份段、不按十年窗口猜年份）；
   - **改写位置**：月份段是「品种字母之后紧邻的三位数字」；期权 ID 在月份段之后可能还有变体标记，变体标记不参与改写（`CF703MSP14600` → `CF1703MSP14600`，`underlying_id` `CF703` → `CF1703`）；
   - **期权的「已到期」判定看标的而非期权自身**：标的满足第 1 条全部条件才级联改写；期权可能比标的早到期、跨年，月份段标识的是标的合约，期权的年份**不按期权自身 `last_trade_date` 推导**；
   - 改写后期权 ID 与 `underlying_id` 必须互相一致、且都能 JOIN 到同一标的行。

- **跨批次约束（显式）：标的会被第 1 条改写的退市期权链，必须与其标的同批导入。** 这类链的标的行必须在**同一批次**的暂存里（来源 ① 命中）。标的若曾由本导入路径的先前批次入库，其 `instrument_id` 已规范化成四位，后续批次按三位原生 `underlying_id` 命中不了该标的行 → 整条期权链按 fail-closed 拒 `underlying_unresolved`。该 fail-closed 是**契约语义**（拒绝给未规范化标识与规范化 ID 建立隐式别名），不是实现偏差。
- **跨批次复用是显式扩展点（需另立契约）。** 三位原生编码缺十年位，退市合约与在市合约的原生编码可能同形（十年回绕），等价判定既要补窗口、又要多义消歧，猜错会把期权挂到错误标的上。要让「标的先入库、后续批次再补退市期权链」合法化，必须先在来源 ② 上补候选解析规则（等价判定 + 多义消歧）并完成契约修订；修订落地前来源 ② 保持逐字节匹配，实现不得先行放宽。

- 规范化**只作用于第三方导入写入路径**：td 写入路径不改写任何 ID（td 只写在市合约，本就不满足条件）；两条路径共用 `marketstore` 的同一份规则实现（ADR 0082 决策 1）。
- **已知边界**：年份窗口（到期年 ≤ 2025）是当前部署窗口的冻结边界。平台连续运行跨越一个十年回绕点（例如 2036 年前后出现新的三位编码窗口）之前必须重新评估此窗口，否则旧三位 ID 会与新合约再次撞主键。

### 5.2 `product_id` 的重建（第三方导入）

`product_id` 的契约语义是「柜台原生值，**或**按规则重建值」：

- **CTP 写入路径**：原样存柜台 `ProductID`（不归一化；套利为 `SP rb&rb` 这类复合串）。
- **第三方导入路径**：提供商不提供与 CTP 同形状的 `ProductID`，写入者从 `(instrument_id, exchange_id, product_class)` **重建**。重建值必须与**同合约的 CTP 原生值逐字节相同**——它是同一事实的可替换表示，不是「另一种合法写法」；否则同一品种会因来源不同分裂成两个品种代码，按 `product_id` 的筛选与期权链 JOIN 随之失真。
- **判定依据（正确性只有这一条判据）**：以现网 CTP 原生数据为 oracle 做参数化回归——重建值必须与库内原生值**零不匹配**。规则调整以该回归为准，不以样例归纳为准（口头归纳的规则在近 3 万行真实数据上出现过数百行无法解析，属已实测风险）。
- **不参与重建的两类**：`spread` 与 `unknown`（提供商不支持套利/组合，EFP 等也不提供）。这两类不出现在导入范围里，规则不覆盖它们属正常，不算缺口。
- **证券品类不重建、写 NULL（无 oracle）**：`equity` / `etf` / `fund` / `bond` / `cb` / `repo` 不存在
  CTP 原生值——柜台不提供这类合约，`(instrument_id, exchange_id, product_class)` 没有可比对的柜台事实，
  正确性判据（与同合约 CTP 原生值逐字节相同）无法成立。因此这六类走**正常排除**路径：不重建、`product_id`
  写 NULL、**不拒行、不计入重建失败**。性质与上一条 `spread` / `unknown` 相同（规则不覆盖它们属正常，
  不算缺口），区别只是输出形态：它们是合法证券行、要入库，而 `spread` / `unknown` 不出现在导入范围。
  **不得**为证券品类另立一套编码规则：没有 oracle 的编码等于把未校验的规则写进库，与「逐字节相同」的
  判据直接冲突；也**不得**填占位串冒充品种代码。
- 规则实现归属 `marketstore`（与写端校验同层）：`product_id` 是编码规则、不是某个提供商的私有逻辑，将来第二家提供商复用同一份规则。**重建失败 = 该行拒绝**（计入拒绝计数并附原因），不写 NULL 占位；**正常排除**（上两条）不属于重建失败，不进入拒绝统计。
  实现上有两处**同名不同通道**的 `unsupported_product_class`：重建函数内部的（表示该品类不参与重建，导入层落成拒绝码 `product_id_unresolved`）与契约 rest §2.12.3 的**跳过**原因码。证券品类必须走「正常排除」分支，不得落成重建失败。

## 6. 数量语义与字典

平台单位全帧整数（`dztrader::Volume` = int32 手数语义）：

- **平台单位**：期货/期权 = 手/张，证券 = 股，币圈 = `stepSize` 粒度。下单/持仓帧全部整数。
- **原生数量换算仅发生在网关边界**（网关把 `dztrader::OrderReq.volume`（平台单位）换算为场所原生数量，反之把场所
  回报归一到平台单位），策略核心路径不做任何浮点换算。
- 换算基准为 `step_size`（1 平台单位对应的原生数量；CTP 恒 1）。网关侧换算约定：`step_size <= 0` 视为 1；
  原生→平台方向**向下取整到 step 网格**（浮点商误差容差 1e-9）。工具实现见 `libs/core/include/dztrader/instrument_util.h`。
- `contract_size`（合约乘数）**仅用于** PnL/名义价值浮点运算，不参与数量换算。

**`product_class` 字典（DB 存 TEXT，18 值小写蛇形）**：
`futures`、`option`、`equity`、`index`、`forex`、`spot`、`etf`、`bond`、`cb`、`repo`、`warrant`、`fund`、
`spread`、`cfd`、`perpetual`、`tas`、`swap`、`unknown`。

- **写端校验取值域**；无法归类时填 `unknown`，**不得**以猜测的品种类型替代。
- **`repo` 承载国债逆回购**（如 `GC001` / `R001`）：**不是** `bond`——逆回购与债券共享交易所与代码形态，
  但交易方向、计息与到期规则不同；按品类筛选时不得把逆回购混入债券集合。
- **提供商类型码 → 字典值的映射归属提供商映射层**（不在本契约的 CTP 映射表里）：本字典是 `product_class`
  取值域的**唯一真相源**；CTP 侧映射见下。第三方提供商有自己的证券类型码（掘金为 `sec_type1` 大类 +
  sec_type2 / sec_type 细分两级），到本字典的映射属于 `dztrader::dp::<provider>`（v1 掘金为
  `apps/dp/gm/provider_mapping`）：映射依据是提供商事实，第二家提供商换一份，取值域不变。判定**按行、
  同时用大类与细分**（同一大类下语义不同：股票大类含 B 股，基金大类含 ETF / LOF / REITs，债券大类含
  可转债与国债逆回购）；**判定不出的细分跳过**（映射期不进暂存，原因码 `unsupported_product_class`，
  不进拒绝计数；不写 `unknown`，`unknown` 只留给真正无法归类的行）。
  具体类型码与实测依据见 `docs/components/dzdp_gm.md`。
- **不加数据库 `CHECK` 约束**（[ADR 0071](../adr/0071-instrument-schema-v2.md) 决策 4）：schema 无迁移链，加 `CHECK`
  会让「新增一个取值」变成重建整个库；校验放写端。
- 公开类型层 `dztrader::ProductClass`（`enum class`，`libs/strategy_api/include/dztrader/types.h`）保持不变，是
  CTP 网关「分类枚举 → 文本」映射的来源；它共 **16 个取值**（0–15，已含 `equity` / `etf` / `fund` / `bond` /
  `cb` / `index` 等证券类），比本字典少 `swap` 与 `repo`——**写端取值域以本字典清单为准**
  （`marketstore` 的 `kInstrumentProductClasses`），不是该枚举：新增字典值只改清单，无需重建库，也不要求
  扩公开类型层的 `dztrader::ProductClass` 枚举。`swap` 目前无网关产生，是给外盘/掉期预留的字典值；`repo` 是第三方导入的证券取值。
- CTP 映射（`apps/ctp/td/td_ctp_mapping.cpp`）：`Futures`→`futures`、`Options`/`SpotOption`→`option`、
  `Combination`→`spread`、`Spot`→`spot`、`TAS`→`tas`、其余（EFP/MI 等）→`unknown`。

**`option_type` 两层表示**（[ADR 0071](../adr/0071-instrument-schema-v2.md) 决策 4）：

- **DB 存 `call` / `put`**（非期权行 NULL，§4.1）。
- **公开类型层 `dztrader::OptionType` 枚举不变**：`dztrader::OptionType::Call`(1) / `dztrader::OptionType::Put`(-1) 是 `enum class` 公开类型，改它等于改公开类型契约。
- **转换点只有写端**（枚举 → 字符串）；`dz_db_query_instruments` 返回字符串——列类型由 schema 声明派生
  （TEXT→`dztrader::ColumnType::String`），特判会破坏「列类型单一源」原则。

## 7. DB 查询语义（`dz_db_query_instruments`）

签名（`libs/strategy_api/include/dztrader/api.h`）：

```cpp
dztrader::ResultSet* dz_db_query_instruments(dztrader::Database* db, const char* instrument_id, const char* fields);
```

`db` 为 `dz_db_open()` 返回的数据库句柄（无参：路径只由 `DZTRADER_HOME` 决定，ADR 0074 决策 1；
每次调用返回独立句柄、按域懒打开）；合约查询内部访问**行情库** `<DZTRADER_HOME>/db/market.db`
（ADR 0073），**只读打开**，库不存在时首次查询失败、不自动建库。"懒"指策略查询句柄：
`dz_init` 装载 ingest 水位时仍会按 ingest 的懒打开路径只读访问一次交易库（失败即降级不过滤），
这是 ingest 的既有语义，不是策略查询句柄提前打开。交易库固定本地
SQLite，`database.json` 不再承担交易数据后端选择（其交易段失效）。SDK 内部 ingest（水位装载/断档回补）在
库打开失败后按退避窗口（默认 1s）重试：窗口内视为库不可用（降级不过滤、不再发起连接），窗口过后重试。
查询走 SDK 私有实现（`libs/strategy_api/src/td_instrument_query.cpp`）→ SDK 私有 DB 层，结果映射为
`dztrader::ResultSet`。列名/列序单源是**行情存储层**的表声明
`libs/marketstore/include/dztrader/marketstore/instrument_schema.h`（#646 起合约表不再属于交易存储层），
SDK 侧只做投影（ADR 0044 决策 2/4）。

| 参数 | 语义 |
|------|------|
| `db` | NULL/无效句柄 → 返回 NULL，`dz_errcode()` = `dztrader::ErrorCode::InvalidParam` |
| `instrument_id` | NULL/`""` = 全部行；否则按 `instrument_id` **精确匹配**（无前缀/模糊匹配） |
| `fields` | NULL/`""` = 全部 **14 个承诺列**（**声明序**，见下）；否则逗号分隔列名，逐项去首尾空格/tab、空项跳过（`"a,,b"` 等价 `"a,b"`） |

返回语义：

- 返回列**顺序 = 请求顺序**；`fields` 为空时列序 = 承诺列声明序（下表顺序）。
- 行序 = `instrument_id` **升序**（`ORDER BY instrument_id`）。
- 未知列名（含已删除列、平台内部列 `gateway`）或**重复**列名 → 返回 NULL，`dz_errcode()` = `dztrader::ErrorCode::InvalidParam`
  （错误消息含具体列名）。
- 无匹配行 = 空结果集（非错误）：`dz_resultset_status` = 0、0 行，列元信息仍按请求填充（0 行可遍历列名/类型）。
- 列类型映射：TEXT→`dztrader::ColumnType::String`、INTEGER→`dztrader::ColumnType::Int64`、REAL→`dztrader::ColumnType::Float64`。
  `option_type` 因此是 `dztrader::ColumnType::String`（`"call"`/`"put"`），**不是** INT64。
- **NULL 列用 `dz_resultset_is_null()` 判定**（§4.1 C 类）：非期权行的 `option_type`/`option_strike`/`underlying_id`、
  上游未给值的 `instrument_name`/`product_id` 都是 SQL NULL，**不是空串**；读端不得把两者混淆。
- 结果集由策略负责 `dz_resultset_close` 释放；遍历/取值 API 见 `api.h`。
- 仅投影 `instruments` 表承诺列（14 个）；`gateway` 是平台内部列，请求它 → `dztrader::ErrorCode::InvalidParam`。

**查询量级提示**：全表查询（`instrument_id` 为 NULL/空串）在万级行下约 10²ms / 10¹MB 量级（含全部 14 列）；
建议按 `instrument_id` 精确查询或仅请求必需 `fields`（合约表为登录期全量 upsert，行数随在役合约增长）。

`fields` 白名单（声明序，共 14；与 `strategy_api_internal::instrument_promised_fields()` 一致，`libs/strategy_api/src/td_instrument_query.h`——SDK 私有实现头，不属公开 include 面）：

`instrument_id`, `exchange_id`, `instrument_name`, `product_class`, `product_id`, `contract_size`,
`step_size`, `price_tick`, `list_date`, `last_trade_date`, `option_type`, `option_strike`, `underlying_id`,
`updated_at`。

**可交易窗口查询**（一条 SQL，传今天即「当前可交易」）：

```sql
WHERE list_date <= :d AND last_trade_date >= :d
```

`list_date` / `last_trade_date` 均为 `YYYY-MM-DD` 文本，字典序即日期序；`(list_date)` 有索引。4 个索引分别为
`list_date`（可交易范围扫描）、`product_id`（按品种）、`underlying_id`（期权链）、`product_class`（按大类过滤）；
**不建** `exchange_id` 索引（取值选择性太低）。

标准用法：

```cpp
dztrader::ResultSet* rs = dz_db_query_instruments(db, instrument_id, "instrument_id,contract_size,price_tick");
```

## 8. 不采纳字段（防反复）

每行都写明**重新评估条件**——没有条件就不要重开（[ADR 0071](../adr/0071-instrument-schema-v2.md) 决策 1）。

| 字段 | 去向/理由 | 重新评估条件 |
|------|-----------|--------------|
| `ext`（JSON 扩展列） | 不采纳：`instruments` 的核心用途全是查询（可交易范围扫描、按品种、按标的），JSON 列不可索引（ADR 0071 决策 1） | 出现「无法物理列化、但必须按值过滤/排序」的合约属性时（能索引的查询不允许塞 JSON） |
| `symbol` | 删除：恒等于柜台 `InstrumentID`（实盘 29816/29816）且零读端；跨柜台唯一性由 §5 的命名空间承担 | 出现「平台 `instrument_id` ≠ 柜台原生码」且**读端需要原生码**的柜台/协议（发单需不需要原生码由网关边界自持，不构成回填理由） |
| `settle_cycle` / `is_inverse` / `base_asset` | 删除：CTP **无对应字段**的预留设计（真实用途分别是 A 股 T+1、币圈反向合约、币圈交易对 base） | 接入对应市场时（A 股 / 币圈反向合约 / 币圈交易对），按新 ADR 重新设计字段与语义；不得恢复 28 列时代的 `-1/0/""` 占位 |
| `currency` | 删除：现有品种全人民币，且平台不持有账户币种（[ADR 0065](../adr/0065-account-currency-not-platform-config.md)）、CTP 无币种字段 | 接入真实多币种柜台（外盘 / 加密）且「跟随账户本币」重新具备数据源时；按新 ADR 设计与账户币种的关系 |
| 四个下单量（`min_limit_order_volume` / `max_limit_order_volume` / `min_market_order_volume` / `max_market_order_volume`） | 删除：是 `(合约, 交易日)` 的函数而非静态属性（实盘 `rb2612` min=30 而 `rb2701` min=1，全库 18 行异常全是 `*2612`），且 CTP 无可靠的最小值接口；正确落点是交易规则配置（另开票） | 交易规则配置的「最小下单量」项落地后，若柜台仍提供**可靠且随交易日变化**的最小/最大下单量接口，再评估是否需要单独的动态数据源（仍不应进静态合约表） |
| `underlying_multiple` | 删除：实盘恒 1.0、无语义（§11 核对项 2 结案） | 接入的市场/柜台里该字段不恒 1.0 且参与保证金/盈亏/名义价值计算时 |
| `update_day` | 删除：合约字典落库日不是合约属性；`updated_at` 已承担观测点 | 需要「最近一次成功登录装载日」（而非写库时刻）作为对账/审计字段时；优先评估独立的数据同步水位表，不回填静态合约表 |
| `settlement_method` / `option_exercise_style` / `option_series` | 删除：契约历史上的「保留但不承诺、不可查询」列，全仓零消费方 | 对应功能（结算方式判定 / 期权行权方式 / 期权系列）真正落地时按新设计加列并同步契约，不恢复「保留但不承诺」的占位形态 |
| 中间日期（`StartDelivDate` / `EndDelivDate` / `DeliveryYear` / `DeliveryMonth` / `CreateDate` / 期权行权起止 / 首次通知日等） | 投机平台不交割；可交易窗口由 `list_date`/`last_trade_date` 覆盖（[ADR 0011](../adr/0011-instrument-info-query-model.md) Alternatives） | 平台扩展交割/行权/仓单业务时（届时是业务建模，不是「顺手补日期列」） |
| `MaxMarginSideAlgorithm`、`CombinationType`、`ExchangeInstID` | 无消费方 | 出现组合保证金算法、组合类型路由或交易所合约码的**真实消费方**时 |
| `InstLifePhase` / `IsTrading` | 盘中动态数据，不入静态表 | 需要盘中的合约状态快照时，走既有动态数据通路（帧/内存），不回填静态合约表 |
| `PositionType` / `PositionDateType` | 柜台设置值，**不作交易正确性判据**；今昨拆分能力由交易所白名单预计算成 `split_today_yd`（ADR 0069 决策 6） | 柜台设置值被证实是某交易所的**正确性判据**（不是提示值）时，按 ADR 0069 的判据来源重新拍板 |
| `LongMarginRatio` / `ShortMarginRatio` | 费率数据，不入合约表（费率能力已删除，ADR 0013） | 费率/保证金能力恢复时，作为独立数据域设计，不混入合约静态表 |

## 9. 校验（仅写与总则不同的规则）

- **写端义务（td 与第三方导入共用；差异见末两条）**：
  - **A 类拒绝**：§4.1 A 类任一字段拿不到合法值 → ERROR + **拒该行**（不入库），不填占位值。
  - **身份守卫**：`is_cn_futures(exchange_id)` 与「`instrument_id` 是否含 `.`」不一致 → ERROR + 拒该行；
    `instrument_id` 超过 87 字节 → 拒该行（不截断）。
  - **取值域**：`product_class` 必须是 §6 的 18 值之一（含 `unknown` 兜底，不猜测）；`option_type` 由
    `dztrader::OptionType` 映射（`call`/`put`/NULL）。
  - **期权语义**：非期权行的 `option_type` / `option_strike` / `underlying_id` 一律 NULL（柜台给值也丢弃）。
  - **哨兵**：`dztrader::Date` 的 `dztrader::Date::INVALID`（0）落到 §4.1 B 类哨兵（**绝不落 `1970-01-01`**）；C 类空串 → NULL。
  - **文本**：`instrument_name` 落库前 GBK→UTF-8；`updated_at` 写 UTC ISO8601；每次 upsert 推进 `updated_at`。
  - **拒绝粒度差异**：td 拒行 = 该行不入库并记 ERROR；第三方导入拒行 = 整行跳过 + 计入拒绝计数并附原因，不中断整批、不污染同批其它行（§4.2）。
  - **导入专用规则**：`instrument_id` / `underlying_id` 先按 §5.1 规范化；`product_id` 按 §5.2 重建（证券品类写 NULL、不重建）；`gateway` 按 §4.2 两模式取 td 实例名或提供商标识。
- **读端（策略）义务**：合约数据一律经 `dz_db_query_instruments`（不解析任何合约结构体）；NULL 与空串用
  `dz_resultset_is_null()` 区分；不得假设 `underlying_id` 一定能在表内 JOIN 到行（§5）。

## 10. 时序与触发

- **更新节奏**：合约数据在**账户登录/重连**时全量查询并 upsert（见下条），另有一条**手动触发**的第三方导入路径（见末条）；数据一律经
  `dz_db_query_instruments` 读取，完成观测点 = 目标行 `updated_at` 推进（重新查询可见）。
- **登录链路全量落库**：账户登录（含重连重登）在结算确认后全量 `ReqQryInstrument`，回报经 marketstore upsert
  行情库（同键覆盖、`updated_at` 每次推进）；`is_last` 时整批入队（#624 / ADR 0071 决策 5）。合约批次由 td 的
  **行情写入者**独立落库（独立队列/线程/连接，#643 / ADR 0073 决策 6），与六张交易表的写入者分开（#739 起含结算单归档表、#933 起含转账流水表）。查询完成或失败
  驱动账户状态机（契约 account-status）。
- **第三方导入（手动触发）**：admin 在「数据管理」的第三方导入子页（`/data/import`）发起导入，批次提交时由数据提供商工具**单事务**写入本表（两模式语义见 §4.2、写入者次序见 §2.1）。它不参与登录链路、不进入 td 的写入队列、不响应重连；批次状态机、端点与失败语义见契约 rest §2.12，完成后经既有通知通道推一条汇总通知。
- **不响应** `QUERY_FULL_SNAPSHOT`（合约信息无快照协议；数据在库中随时可查）。

## 11. 已知边界与核对项

1. `instrument_id` 的命名空间与后缀规则见 §5；`symbol` 列已随 schema v2 删除（原生代码只存在于网关与柜台
   交互层，不再落库）。
2. **已结案（#626）**：CTP `ExpireDate` = 最后交易日（实盘 rb/IF/IO/m/SR/si + 1 期权、6 所 8 合约全部验证为
   最后交易日且落在工作日）。列名因此取 `last_trade_date`；**没有任何柜台下发真正的摘牌日**。
3. **已结案（#626）**：`UnderlyingMultiple` 实盘恒 1.0、无语义，列已删除（§8）。
4. 平今昨拆分由 AUTO 顺序表在 td 内解析（ADR 0069）；旧的独立拆分实现已删除（#581），无并行能力。
5. SDK `.so` 分发形态的 PIC 缺口（独立待办）。
6. 旧 dev 库清理：旧 `db/td.db`（含旧 schema 与按 td 进程分库的旧文件）**直接丢弃**，无迁移链（ADR 0041）；
   交易库 `db/trade.db` 与行情库 `db/market.db` 都由主进程（master）启动期建库；改名重建的权限按库分档——行情库
   只有 master 能重建，交易库 master 建库 + td 侧幂等兜底（见 §13）。子进程打开失败时等待重试或降级。
   `instruments` 表随 #646 迁出交易库后，交易库残留的旧同名表不会自动清理——`trade.db` 的 schema 版本升到 3
   时触发一次整体重建从而清掉它（ADR 0073 决策 8）。
   清理旧网关库：`rm -f $DZTRADER_HOME/flow/*/*.db`（仅旧网关库 `.db`；`$DZTRADER_HOME/flow/<gw>/`
   下 CTP 流文件不动——不确定时先 `ls` 确认）。
7. 第 2、3 条原为 `TODO(ctp-verify)` 代码标记，已随 #626 结案并移除（`grep -rn "TODO(ctp-verify)" apps libs` 应为空）。

## 12. 镜像

本契约无帧（历史帧 `DZ_FRAME_TD_INSTRUMENT`/`DZ_FRAME_TD_QUERY_INSTRUMENT` 均已释放，见 ADR 0011/0014），无镜像内容。

## 13. 运维约束

本契约的数据住在**行情库**（`$DZTRADER_HOME/db/market.db`），与**交易库**（`db/trade.db`）是两个文件、两条
独立的故障域（ADR 0073）。下面是**双库口径**的运维约束——凡是同时提到两个库的条目，两库各自成立，不因另一个
库健康而豁免。

- **进程运行中禁止删除/替换/还原覆盖 `db/market.db` 或 `db/trade.db`**（`rm`、`mv` 覆盖、从备份 `cp` 回滚等）：
  写连接持有旧 inode 继续写已被替换的文件，而新读者打开的是新路径文件，两侧看到不同数据（裂脑），无自动收敛机制。
  清库/还原/备份回滚必须停全部 td、数据提供商工具（导入提交在写库）与策略进程后操作；有在途导入批次时先等它结束或取消。**行情库是多写入者文件**（td 写合约字典、master 建库并播种
  交易小节、dzweb 删行、数据提供商工具导入写合约——四个写入者，ADR 0073 / 0078 / 0082），裂脑的代价比交易库更高。
- **两个库都由 master 在启动期创建；改名重建的权限分档**：
  - **行情库：只有 master 能改名重建。** 它是多写入者文件（td 写合约、master 播种小节、dzweb 删行、数据提供商
    工具导入写合约），任一写入者各自改名重建会让其他进程仍持旧 inode，即上一条的裂脑。dzweb 与 td 的行情侧**只探测不重建**
    ——版本不符/文件缺失就按各自降级语义处理、等 master 重建后重连。数据提供商工具**不建库、不改名重建、不改 schema**，
    遇版本不符/文件缺失只报错退出（ADR 0082 决策 1）。
  - **交易库：建库归 master，td 侧有幂等兜底。** 缺失即补建、版本不符/坏库改名保留后新建（ADR 0041 决策 5 /
    ADR 0042 决策 3）——交易库只有一个写入者（td 交易写入者），没有多写入者裂脑问题。
  - 两者都**不阻塞启动**：master 建库失败只记 ERROR 继续——平台整体起不来的代价远大于行情元数据缺失。
- **建库与升级次序**：两个库都**无迁移链**（1.0.0 之前）；版本不符/文件损坏时由 master 启动时把旧库改名保留并新建
  （`instruments` 数据不保留，登录时从柜台重查；旧 dev 库直接丢弃，ADR 0041 决策 5 / ADR 0073 决策 4）。当前版本：
  行情库 `PRAGMA user_version` = 2（三张交易小节表 + `instruments`）、交易库 = 6（只剩六张账户交易表，
  #739 新增 `settlement_statements`、#933 新增 `transfer_serials`、ADR 0092 在 `positions` 新增 `open_price`）。
  升级须先停全部 td、数据提供商工具与策略进程，再启动新版本（master 先建库/重建，再启动 td、数据提供商工具与策略）。
- **两个库之间不得有跨库事务**：SQLite 的事务是单文件语义，跨文件 `COMMIT` 不原子（断电可能只有一个文件生效，
  且不报错）。行情元数据与账户交易数据的一致性靠**各自库内的领域不变量**保证，不靠跨库原子性——写端本就是
  两个独立的 `PersistWriter`（ADR 0073 决策 6）。
- **跨库取数用独立连接，不用 `ATTACH`**：`ATTACH` 下未限定表名按 `main` 优先解析，交易库残留旧同名 `instruments`
  时会静默读到旧值，不报错也不降级。dzweb 的列表读路径因此每请求各开一条只读连接（ADR 0073 决策 3）；
  策略 SDK 经句柄的按域懒打开同样一个域一条连接（ADR 0074 决策 1）。
- **新旧 td 不得混跑**：schema v1 → v2（`instruments` 15 列）与本次分库（交易库 v2 → v3、行情库从无到 v2）
  都无兼容义务——旧版进程与新版进程对库版本号/表结构/文件位置的预期不同，混跑会产生不可信结果；升级必须先停
  旧进程再启新进程。
- **行情库默认是空表**：`sync_instruments` 默认 `false`（契约 td-config §2.2），新部署下 `market.db` 的库与表
  一定存在、`instruments` 数据可以没有。所有消费方（含将来的数据存储进程）必须能处理空表，不得假设有数据。
