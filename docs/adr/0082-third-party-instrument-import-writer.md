# ADR 0082: 第三方合约导入（dzdp_gm）成为 market.db 第四个写入者——暂存落 platform.db

## Status

Accepted（2026-12-12，来自 #812 设计会话；用户逐条拍板 2026-12-11/12）

契约票 #813 先行，实现票 #818–#823。

扩展 [ADR 0073](0073-market-db-split-and-version-policy.md) 的写入者纪律（决策 4 的建库 / 改名重建权限、决策 6 的多写入者拆分），**不 supersede 其任何决策**：决策 2 的超时分档、决策 3 的不用 `ATTACH` 与决策 4 的「只有 master 能建库 / 改名重建」全部保留，只是 `market.db` 的写入者从 3 个（master 建库播种、td 写合约、dzweb 删行，见 [ADR 0078](0078-market-db-dzweb-delete-writer.md)）增加第 4 个（新增数据提供商工具 `dzdp_gm` 导入写合约）。
ADR 0078 决策 1 的「dzweb 只删行」边界不变（见决策 3）。**`market.db` 的写入者纪律此后以本文为准**：ADR 0073 / 0078 的写入者枚举是本文之前的形态，读者沿本文即可拿到当前全链。

## Context

`market.db` 的 `instruments`（合约字典）目前只有一个来源：CTP 交易接口登录 / 重连时的 `ReqQryInstrument` 全量查询。这个来源有三个运维无法绕开的缺口：

1. **只给在市合约**：已退市合约（如 2018 年到期、柜台早已消失的 `rb1801`）永远不会再返回，库里没有任何一行，重新登录也补不回来——历史研究无法引用它们。
2. **依赖登录**：账户长期不登录、断线、进程崩溃或断电会让合约字典缺失或停更；运维手上没有任何**绕开柜台**的受控修复手段，只能拿外部工具直接改 `market.db`——没有确认、没有审计、没有权限边界，改错也没有回滚。
3. **字段互补**：部分字段（如某些交易所的 `instrument_name`）CTP 给不全，第三方数据提供商有，运维却无法只补缺失字段而保留已有的正确值。

#812 的解法是一条**手动触发**的第三方导入通道：运维选提供商、品类、交易所与模式，系统取数并暂存、给出预览，确认后才写库。
关键约束是**这是应急 / 补历史 / 修库手段，不是采集通道**——主力来源仍是 CTP 登录时的全量 upsert。
v1 范围只有合约元数据：bar / tick 导入、股票 / 基金 / 债券品类与套利 / 组合合约都不在范围内；CLI 约定沿用既有 `argv[1]` 子命令、stderr `usage()`、文档化退出码与 `DZTRADER_HOME` 校验形态（`dz_live_cli` 先例）。
而「暂存放哪、由谁写库」必须服从本仓既有的写入者纪律：

- `market.db` 已是多写入者文件：td 写合约（ADR 0073 决策 6）、master 建库并播种小节、dzweb 删行（ADR 0078 决策 1）。
- `instruments` 的行形状只有一份定义：写端契约校验与编码在 `marketstore`（`instrument_rejection_reason` / `bind_instrument`）。
- `market.db` 无迁移链，版本不符即由 master 改名重建（ADR 0041 决策 5、ADR 0073 决策 4）。
- `gateway` 列已存在（`platform_internal`，仅审计），原本记录 td 实例名。
- `platform.db` 是 dzweb 自有库（`users` / `login_history` 等管理面表），已有「建表 + 增量 ALTER」迁移机制。

本 ADR 记录由此新增的第 4 个写入者，以及导入暂存为什么放在另一个库。

## Decision

1. **`dzdp_gm` 是数据提供商工具（C++ CLI 进程），对 `market.db` 只写 `instruments` 一张表。**
   命名前缀 `dzdp_` 与既有 `dzmd_`（行情源）、`dztd_`（交易接口）并列，语义是「数据提供商」，v1 只有掘金量化（第二家提供商自然扩展为 `dzdp_<provider>`）；它不碰三张交易小节表、不建库、不改名重建、不改 schema，遇到 `market.db` 版本不符或文件缺失只报错退出（与 dzweb / td 的「只探测不重建」同口径，ADR 0073 决策 4）。
   写入复用 `marketstore` 的**单一**写端编码 / 校验实现：写端契约校验、`product_id` 推导、郑商所三位月份规范化规则只有一份，`dzdp_gm` 只负责取数、暂存、事务边界与 CLI。
   `dzdp_*` **不是受管网关进程**：不经帧、不进 `process_config` / `process_status`，也不改 `process` 契约；它由 dzweb 按批次 spawn、生命周期与批次绑定（取数分钟级在子进程里跑，提交 / 取消是短命同步调用）。
   **理由**：多个写入者写同一份字典时，行形状必须唯一；校验或编码规则若各写一份，两个写入者迟早会写出形状不同的行。

2. **导入暂存（批次头 + 暂存行两张表）落 `platform.db`（dzweb 自有库），不落 `market.db`。**
   核心论证：`market.db` 有独立 schema 版本纪律且**无迁移链**（版本不符即改名重建），加表会把 `PRAGMA user_version` 推到 3 并触发一次改名重建——等于让现有合约字典作废、等 td 重新登录补回；`platform.db` 已有「建表 + 增量 ALTER」迁移机制，加表零风险，且完全不触碰 `market.db` 的 schema。
   补充论证：暂存是导入的一次性中间态（批次生命周期由 `gc` 回收），与行情元数据不是同一故障域 / 备份粒度，混进行情库会让「备份 / 重建行情元数据」顺带带上临时数据。
   暂存行表的列定义必须从合约表 schema 声明机械派生、启动时断言两表列集合一致，不手写两份列清单（防将来合约表加列时暂存表漂移）。

3. **不破 ADR 0078 决策 1：dzweb 对 `market.db` 仍不得 INSERT / UPDATE / 建表 / 改 schema。**
   删除仍是它在 `market.db` 的唯一写能力；导入涉及 **`market.db`** 的数据写入全部在 `dzdp_gm` 内。
   dzweb 只做「**写 `platform.db`（它自有的库）里的批次头与批次状态**、读暂存与合约表、spawn 子进程、转发结果」，不承接任何 `market.db` 写库逻辑，也不把分钟级取数拉进单 IO 线程。这是对 #812「dzweb 只读暂存」措辞的细化：那句话约束的是 `market.db` 的写入边界，而批次头必须由发起 HTTP 请求的进程创建（spawn 失败时也只有它能落 failed 供追溯）；暂存行本身由 `dzdp_gm` 写。
   `platform.db` 的两张暂存表走它自己的「建表 + 增量 ALTER」机制创建，不在本条约束面内——ADR 0078 的边界是 `market.db` 写入者纪律。

4. **写入者纪律与锁竞争口径延续 ADR 0073 / 0078：写连接 15 s 写档不变、dzweb 只读 200 ms 档不变、跨库取数不用 `ATTACH`、行情库仍只有 master 能建库 / 改名重建。**
   导入是低频 admin 操作，单事务提交、持锁有界，不新增跨进程锁协议。
   `market.db` 写入者继续增长需重新评估（与 ADR 0073 / 0078 同一判据：可能意味着把合约写入拆成独立单写者进程）。

5. **导入是应急 / 补历史 / 修库手段，不是采集通道；主力来源仍是 CTP 登录全量 upsert。**
   两模式（补缺只补空 / 哨兵字段、覆盖把提供商能提供的列全部替换）都不删行；补缺模式 `gateway` 保持原值、覆盖模式 `gateway` 改为提供商标识（v1 `dzdp_gm`），新增行在两模式都记提供商标识；`step_size` 不参与替换。
   提交是单事务，预览过期（库版本已变）拒绝提交。
   先后覆盖关系：td 全量 upsert 对在市合约永远后写者胜，导入对在市字段的改写只维持到下次 td 同步。

**为什么不用另一个方案**：

- **让 dzweb 直接写合约表**：破 ADR 0078 决策 1 的「只删行」边界，且导入逻辑（含分钟级取数）会占用 dzweb 的单 IO 线程，与契约 rest §2.9「不阻塞 IO 线程」冲突。**否决**，改由 `dzdp_gm` 子进程写。
- **让 master 代写**：master 不是请求-响应服务，没有回执帧、没有超时与幂等语义；让它代写要新增请求帧 + 回执 + 超时 / 幂等（与 ADR 0078 同一否决理由）。**否决**。
- **在 `market.db` 里加暂存表**：见决策 2 的改名重建代价——为了一个临时中间态让现有合约字典作废，代价与收益倒挂。**否决**。
- **文件系统中转暂存**：设计会话已否决——没解决「远程 dzweb 与本地写库」及并发问题，崩溃恢复 / 并发批次语义仍要自造一套。**否决**。
- **内存暂存**：取数是分钟级，进程崩溃暂存即丢、无法重试提交；而「崩溃后暂存仍在、可重新提交」是导入的明确验收要求。**否决**。

## Consequences

**正面**：

- 退市合约与断更字典有了**受控**修复路径：可预览、可取消、可审计，不必再用外部 DB 工具改库。
- 复用既有 `gateway` 列记录来源（v1 值 `dzdp_gm`），来源可追溯；不加列、不升 `market.db` schema。
- 导入不参与登录链路、不进入 td 的写入队列、不响应重连；取数失败或 CLI 崩溃只影响该批次。
- 写库毫秒级（单事务 upsert / 暂存 apply 实测远低于 1 s），无需后台写线程；分钟级耗时只在 `dzdp_gm` 子进程里，不占 dzweb 单 IO 线程。
- dzweb 在 `market.db` 的写能力仍只有删行：ADR 0078 的写入者纪律仍可一句话描述，第 4 个写入者是独立进程而非塞进 dzweb 的写逻辑。
- 暂存与行情元数据分库：行情库的重建 / 备份动作不会波及导入中间态。

**负面 / 已知限制**：

- `market.db` 写入者从 3 个变 4 个，锁竞争上限提高；当前导入是低频 admin 操作、15 s 写档余量充足，但写入者继续增长需重新评估（决策 4）。
- 导入行会被 td 下次全量同步覆盖回 CTP 值：对在市合约的覆盖只是临时效果；退市合约行 td 不会返回，可长期保留。
- 暂存与批次清理依赖 `gc`：不做回收就会在 `platform.db` 累积过期批次。
- `product_id` 重建规则的 oracle 依赖现网 CTP 原生数据：规则正确性只能靠「与库内原生值零不匹配」的参数化回归守住，不以样例归纳为准。
- 新增 `platform.db` 两张表：旧库首次启动时由既有「建表 + 增量 ALTER」机制补齐。
- **文档面待同步（实现票 #819–#823 落地时改，契约先行不提前改实现文档，先例见 ADR 0078 Consequences）**：`docs/architecture.md` 的行情库行 / 写者枚举、`docs/components/dzweb.md` 的「第 3 个写入者」「写能力只有删行」、`docs/components/dztd_ctp.md` 的「将来还有第三方数据提供商」、`PRODUCT.md` 的 `/data` 页描述此刻仍是 3 写入者 / 无导入的实现现状；`docs/frame_contracts/td-config.md` 的 `sync_instruments` 说明与 `docs/frame_contracts/README.md` 的契约地图同理。

**待办**：

1. `product_id` 推导规则先由 [#815](https://github.com/ockham001/dztrader/issues/815) 以现网 CTP 原生数据为 oracle 做参数化回归，覆盖全量零不匹配后才实现导入写入。
2. [#818](https://github.com/ockham001/dztrader/issues/818)–[#823](https://github.com/ockham001/dztrader/issues/823) 落地后删除契约里的**计划符号**标记（该标记只用于契约先行期间；符号进入代码后必须清除，否则「符号被删」会重新逃过检查）。
3. **1.0.0 上线前必须完成迁移链**（沿用 ADR 0073 Consequences 待办 1）：届时决策 2 的分库放置仍成立——故障域 / 备份粒度理由不依赖「无迁移链」，但「加表触发重建」不再是约束。

## References

- 上游设计：[#812](https://github.com/ockham001/dztrader/issues/812)（spec 全文：第三方数据导入管线）
- 本票：[#813](https://github.com/ockham001/dztrader/issues/813)（契约与 ADR 先行）
- 写入者纪律与版本策略：[ADR 0073](0073-market-db-split-and-version-policy.md)（决策 2/3/4/6、Consequences 待办 1）
- 第 3 个写入者先例：[ADR 0078](0078-market-db-dzweb-delete-writer.md)（决策 1：dzweb 只删行）
- 无迁移链：[ADR 0041](0041-sqlite-only-trade-store-schema-v1.md) 决策 5
- 帧契约：[instrument](../frame_contracts/instrument.md)（§2.1 写入者与覆盖关系、§4.2 导入写入语义、§5.1 郑商所规范化、§5.2 `product_id` 重建；由 #813 写入）、[rest](../frame_contracts/rest.md)（导入端点组；由 #813 写入）
- 术语：[GLOSSARY](../../GLOSSARY.md)（「数据提供商」「外部补数」「导入批次」由 #813 同步）
- 实现子票：[#815](https://github.com/ockham001/dztrader/issues/815)（`product_id` 规则回归）、[#818](https://github.com/ockham001/dztrader/issues/818)（导入应用核心）、[#819](https://github.com/ockham001/dztrader/issues/819)（`dzdp_gm fetch`）、[#820](https://github.com/ockham001/dztrader/issues/820)（`commit` / `discard` / `gc`）、[#821](https://github.com/ockham001/dztrader/issues/821)（导入 REST 端点）、[#822](https://github.com/ockham001/dztrader/issues/822)（提供商凭据配置）、[#823](https://github.com/ockham001/dztrader/issues/823)（前端导入向导）

## Amend (#844)：放开证券品类；旧理由被真机探针推翻；无 oracle 品类 `product_id` 写 NULL

> 本段是契约先行票 [#844](https://github.com/ockham001/dztrader/issues/844)（父 spec [#843](https://github.com/ockham001/dztrader/issues/843)）的追加。Context 段「v1 范围只有合约元数据：bar / tick 导入、股票 / 基金 / 债券品类与套利 / 组合合约都不在范围内」以及 Consequences 的「文档面待同步」记录的是本 ADR 定稿时（#812 / #813）的事实，**按 ADR 不可变规则保留原文不改**（[domain.md](../agents/domain.md)「本仓 ADR 规则」）；本段记录改了什么、为什么改。

**改了什么**

1. **证券品类进入范围**：股票（含 B 股）/ 基金（含 ETF、LOF、REITs）/ 债券（含可转债）与国债逆回购可导入；套利 / 组合合约仍不在范围内（`spread` 语义不变）。请求品类与交易所白名单、提供商目录随之扩容（契约 rest §2.12.1–§2.12.2）。
2. **提供商交易所名显式映射**：掘金 `SHSE` → 平台 `SSE`（其余同名），双向、显式，归**提供商映射层**；交易所注册表仍逐字节、未映射 fail-closed（契约 instrument §5）。
3. **品类按行判定**：提供商证券类型码（大类 + 细分两级）→ 平台 `product_class`；品类字典新增 `repo` 承载国债逆回购（17 → 18 值），逆回购不映射成 `bond`、判定不出的细分不写 `unknown`（契约 instrument §6）。
4. **无柜台原生值的品类 `product_id` 写 NULL**：`equity` / `etf` / `fund` / `bond` / `cb` / `repo` 走**正常排除**路径（不重建、写 NULL、不拒行、不计入重建失败）；期货 / 期权 / TAS 的重建规则与全量 oracle 回归一字不改（契约 instrument §5.2）。
5. **跳过与拒绝分开承载**：映射期未进暂存 = 跳过，新增批次级独立统计（按原因分类、落库、刷新后可回看，独立词表）；进暂存但落库被拒 = 拒绝，沿用既有拒绝词表。两者不合并、不复用词表（契约 rest §2.12.3）。
6. **`disabled_product_classes` 语义更换**：从「没有合约语义字段」改为「本期不覆盖 / 无对应字典值」，内容改为指数、概念板块；理由文案由服务端下发且必须与事实相符（契约 rest §2.12.1）。**国债逆回购不在此列**——它由新增字典值 `repo` 承载且可导入（本次放开的一部分），父 spec 叙述里的「回购」据此更正。

**旧理由为何不成立**

原决策把「股票 / 基金 / 债券品类不在范围内」归因于这些品类**没有合约语义字段（合约乘数、最小变动价位）**，据此认为导入只能造占位值或放宽写端校验。这个前提**未经实测**，且已被真机探针推翻：掘金的静态 + 日频接口对证券行同时提供 `price_tick` 与 `multiplier`——全量快照 **22,799** 行 `price_tick` **全部**有值，**20,895** 行日频行 `multiplier` **全部**有值（股票 / 基金乘数恒 1；股票 `price_tick` 0.01、B 股 0.001、基金 0.001；探针转记见 [dzdp_gm.md](../components/dzdp_gm.md) §9.1 与 #843 Problem Statement）。

真正挡住数据的是三处**人为边界**，不是数据缺失：

- **请求品类白名单**只有期货 / 期权两个值；
- **交易所白名单**只收国内期货六所，而提供商返回 `SHSE`、平台注册表是 `SSE`，全仓没有任何别名映射——每行在映射期被 `unsupported_exchange` 丢弃（当时 8,780 行证券数据 100% 静默丢失，且跳过计数只打在子进程 stdout，不入库、不进界面）；
- 写端要求 `product_id` 可**按规则重建并以 CTP 原生值作 oracle**，证券品类没有这个 oracle。

所以旧理由既不是「数据缺失」也不是「校验必须放宽」：正确的处理是**数据齐全就导入**，判定确定 + 数值合法 + 非虚拟合约才进，其余行**映射期跳过或落库期拒绝**，分别计入可见的跳过 / 拒绝计数、绝不静默丢弃；`product_id` 的 oracle 要求对证券品类**显式豁免**（写 NULL），而不是给它编一套没有 oracle 的编码规则。

**影响与边界（后续票）**

- 实现票：[#855](https://github.com/ockham001/dztrader/issues/855)（交易所映射 + 逐行品类 + `repo`）、[#856](https://github.com/ockham001/dztrader/issues/856)（证券 `product_id` 写 NULL + oracle 回归不变）、[#857](https://github.com/ockham001/dztrader/issues/857)（跳过统计落库 + 进界面）。
- 代码侧（写端字典清单、CTP 映射注释里的「17 值」等）由 #855 同步；组件文档 `docs/components/dzdp_gm.md` 的 §8.6 取数品类说明同理由 #855 更新——本 Amend 不提前改实现文档（沿用本 ADR Consequences「文档面待同步」的先例）。
- 本 Amend **不改变**本 ADR 的其余决策（写入者纪律、暂存落 `platform.db`、dzweb 只读 `market.db`、两模式语义、`gateway` 取值）。`product_id` 重建规则对期货 / 期权 / TAS 的判别力不因新例外削弱：全量 oracle 回归必须继续零不匹配。
