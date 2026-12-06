# ADR 0074: 策略 SDK 数据库句柄与 schema 白名单

## Status

Accepted（2026-12-06，来自设计会话；用户逐条拍板 2026-12-06）

配套决策：[ADR 0073](0073-market-db-split-and-version-policy.md)（行情元数据拆到 `market.db`）使 SDK 需要同时访问两个库，本 ADR 定「怎么组织句柄与白名单」。**本 ADR 的两条决策与分库正交**——即使不分库，多线程句柄模型与白名单拆分也各自成立。

不 supersede [ADR 0044](0044-strategy-sdk-db-layer-privatized.md) 的决策 1/2/4（DB 层私有化、公开 API 名称与用法、查询列与 schema 单源）；决策 3 中 `dz_db_open(path)` 保留显式路径语义、`dz_db_open_default()` 固定本地库这两条被本 ADR 决策 1 取代。

## Context

[ADR 0044](0044-strategy-sdk-db-layer-privatized.md) 决策 3 把默认库入口收敛为 `dz_db_open_default()`：固定打开本地 `trade.db`、首次调用懒打开并缓存进程级入口，每次调用返回独立句柄。同时保留 `dz_db_open(const char* path)` 的显式路径语义。

[ADR 0073](0073-market-db-split-and-version-policy.md) 把行情元数据迁到 `market.db` 后，SDK 需要访问**两个**库。现状结构无法表达这一点：

- `DzDatabase` 只持有**一对** `shared_ptr<db::Database>` + `shared_ptr<db::Session>`，即「一个句柄一个库一个连接」；
- schema 白名单是一份 `db::td_schemas()`，来自 `tdstore::tables()` 投影——**一个 5 表数组**，迁移后它同时描述了住在两个库里的表；
- 查询接口形态不一致：`dz_db_query_instruments` 收 `DzDatabase*`，而 `dz_db_query_trading_sessions` **不收**（内部自己走进程级 `PlatformDbCache`）。

两个既有的线程契约决定了改造方向（`libs/strategy_api/src/db/include/dztrader/db/database.h`）：

- `db::Session`：**非线程安全；一线程一 Session**
- `db::Database`：**线程安全，进程内共享**；开放 `session(bool read_only)` 按需造连接

即「共享库入口 + 每线程一条连接」已是这层的原生形态。用户 2026-12-06 明确：**策略可能在不同线程调用查询，可以多线程每线程一个 `DzDatabase*`**。

另有三个已知缺陷需要顺手消除：

1. `PlatformDbCache` 有 `failed` **一次性闩锁**（`libs/strategy_api/src/trading_sessions.cpp`）：一旦某次打开失败，只要路径不变就**永不重试**，整进程生命周期降级，只能重启。这与 SDK 交易库侧的 `IngestDbCache`（有退避窗口、会自愈）策略不一致。
2. `dz_db_open_default()` 把「打开默认库」与「打开哪个库」耦合在一个入口里；分库后「默认库」不再唯一。
3. `IngestDbCache`（ingest 水位装载）独立于 `DzDatabase` 体系、自带退避重试——这**是有意设计**（契约 instrument §7 写明「库打开失败后按退避窗口重试」），不在本次收敛范围。

## Decision

### 1. `dz_db_open()` 去掉 `path` 参数：空句柄 + 按域懒打开

```c
DzDatabase* dz_db_open(void);          /* 无 path；返回空句柄，不打开任何库 */
bool        dz_db_close(DzDatabase*);  /* 关闭该句柄已打开的全部库 */
/* dz_db_open_default() 删除 */
```

- **空句柄语义**：`dz_db_open()` 只创建句柄、不打开任何文件。**第一次通过该句柄访问某个域时才打开对应库**（交易域 → `trade.db`，行情域 → `market.db`）。`dz_db_close()` 关闭该句柄已打开的全部库。
- **路径只由 `DZTRADER_HOME` 决定**：取消 `path` 参数即取消「调用方自带路径」这条语义。ADR 0044 决策 3 的既有不变量「同一部署内写端与读端必须指向同一文件，路径只由 `DZTRADER_HOME` 决定，运行期不提供切换」由此从「约定」变成「无从违反」。
- **为什么删 `dz_db_open_default()`**：分库后「默认库」不唯一，保留它必然要在「默认打开哪个库」上做选择，而那是调用方的语义、不是 SDK 的。**两个入口并存也违反「同一能力一套实现」**。
- **为什么用空句柄而非「立即打开两个库」**：策略常只用一个域（如只查合约元数据、或只查持仓），立即打开两个库会让另一个库的不可用/版本不符变成无关失败。懒打开把「用不到就不碰」变成结构保证。

### 2. schema 白名单拆两份，按域各一份

```cpp
db::td_schemas()      // 4 张交易表，来自 tdstore::tables()
db::market_schemas()  // instruments，来自 marketstore
```

每个打开的库只注册自己那份。

**为什么不用一份合并白名单**：白名单的语义是「**这个库**有哪些表」，合并成一份等于放弃这个约束——查 `orders` 的句柄会「合法」地去查 `instruments`，错误延后到运行时以 `no such table` 出现，而白名单本来就是为了让它在查询前以 `collection not registered` 明确失败（`libs/strategy_api/src/db/src/sqlite_driver.cpp` 的 `require_schema`）。两份白名单也让「一个连接一个库」在类型层面自洽。

### 3. 两个「行情元数据只读」查询统一收 `DzDatabase*`

| 接口 | 现在 | 改为 |
|---|---|---|
| `dz_db_query_instruments(db, instrument_id, fields)` | 收 `DzDatabase*`（指向 `trade.db`） | **签名不变**，内部改开 `market.db` |
| `dz_db_query_trading_sessions(product_id, exchange_id, out)` | **不收句柄**，内部走 `PlatformDbCache` | **增加 `DzDatabase*` 参数**，走句柄懒打开 |

- `dz_db_query_instruments` **签名零改动**是这次改造的收益：调用方（`libs/strategy_api/include/dztrader/bar_strategy/dependencies.h` 的 `load_archive_metadata`、各测试）不用改，只有内部换库。
- `dz_db_query_trading_sessions` 增收句柄，**删除 `PlatformDbCache`**：它的一次性 `failed` 闩锁在「每线程一句柄」模型下语义错误（一个线程的失败会让所有线程永久降级），而且缓存粒度应为「每句柄」而非「每进程」。
- 两个接口统一形态后，「行情元数据只读」在 API 面上是一类东西，与「账户交易数据只读」区分开。**这符合 ADR 0073 的域划分，也让将来的数据提供商接入有统一的入口形状。**

### 4. 句柄为 NULL / 参数错误时的契约不变

`db == NULL` → 返回 NULL / 错误码 `DZ_EC_INVALID_PARAM`，与 `dz_db_query_instruments` 的既有约定一致（不是 `SOURCE_UNAVAILABLE`）。**参数错误与数据源不可用是两类问题**：前者是调用方编码错误，后者是部署事实。

## Alternatives

- **保留 `dz_db_open(path)`、让调用方为每个库各开一个句柄**：路径知识泄漏到策略侧（策略要知道 `market.db` 在哪、叫什么），且与 ADR 0044 决策 3「路径只由 `DZTRADER_HOME` 决定」冲突。**否决**。
- **`dz_db_open()` 立即打开两个库**：只用一个域的策略会被另一个库的不可用牵连。**否决**，改懒打开。
- **保留一份合并白名单**：放弃「这个库有哪些表」的约束，错误延后到运行时。**否决**。
- **`dz_db_query_trading_sessions` 保持不收句柄**：与另一个行情元数据接口形态不一致，且 `PlatformDbCache` 的一次性闩锁与多线程句柄模型冲突。**否决**。
- **把 `IngestDbCache` 也并入句柄体系**：它的退避重试窗口是契约 instrument §7 明确要求的行为（「库打开失败后按退避窗口重试：窗口内视为库不可用，窗口过后重试」），并入「懒打开、失败即降级」的句柄模型会丢失重试能力。且它由 `dz_init` 内部使用、不暴露给策略。**否决**，保持独立。
- **新增 `dz_db_open_market()` 之类的按库入口**：三角入口并存，且把「哪个域对应哪个库」的知识也泄漏出去。**否决**。

## Consequences

**正面**：

- 策略侧不再持有任何数据库路径知识；「写端与读端必须指向同一文件」从约定变成无从违反
- 每线程一个句柄与 `db::Session` 的「一线程一 Session」契约天然对齐，多线程查询无需额外说明
- 白名单与库一一对应，跨域误用在 `open` 之后、查询之前就明确失败
- 顺手消除 `PlatformDbCache` 的一次性闩锁缺陷
- `dz_db_query_instruments` 签名不变，调用方零改动

**负面 / 已知限制**：

- **C ABI 变动**：`dz_db_open` 去参数、`dz_db_open_default` 删除、`dz_db_query_trading_sessions` 增参数。`public_surface_invariants_test` 只冻结**函数名**不冻结签名（扫到第一个 `(` 即丢参数），**签名变更不会让它红**——只能靠契约与编译期调用点兜。ABI 稳定性仍按 [ADR 0038](0038-version-strategy-and-sdk-artifact-naming.md) 的 `0.x` 不承诺。
- **冻结 C ABI 名称集合 -1**：`dz_db_open_default` 从 `libs/strategy_api/include/dztrader/api.h` / `libs/strategy_api/src/api.cpp` / `libs/strategy_api/exported_symbols.map` 白名单 / `public_surface_invariants_test` 的冻结表同步移除。
- **懒打开的失败是逐句柄的**：同一线程第一次查询失败后，该句柄的对应域可能处于「已尝试、失败」状态；跨线程不共享这个状态。行为比「进程级永久降级」好，但调用方需理解「重试要新开句柄或重启」。
- **`path` 参数消失后无法在测试里指向临时库**：测试需用 `DZTRADER_HOME` 指向临时目录（既有 `paths::reset_for_test()` 与各 SDK 测试夹具已是这个口径）。

**待办**：无（本 ADR 是结构收敛，不引入需要后续跟踪的迁移义务）。

## References

- 配套决策（分库本身）：[ADR 0073](0073-market-db-split-and-version-policy.md)
- 被取代的默认库入口语义：[ADR 0044](0044-strategy-sdk-db-layer-privatized.md) 决策 3
- ABI 与符号白名单：[ADR 0038](0038-version-strategy-and-sdk-artifact-naming.md)
- ingest 水位的退避重试（保持独立）：[instrument](../frame_contracts/instrument.md) §7
- 代码：`libs/strategy_api/include/dztrader/api.h`、`libs/strategy_api/src/api.cpp`、`libs/strategy_api/src/db_database.cpp`、`libs/strategy_api/src/td_schema.cpp`、`libs/strategy_api/src/trading_sessions.cpp`、`libs/strategy_api/src/db/include/dztrader/db/database.h`
