# ADR 0078: market.db 写入者纪律扩展到 dzweb 删行（数据浏览器）

## Status

Accepted（2026-12-09，来自 #695 设计会话 2026-12-08 用户逐条拍板；契约票 #696 先行，实现票 #697–#700）

扩展 [ADR 0073](0073-market-db-split-and-version-policy.md) 的写入者纪律，**不 supersede 其任何决策**：决策 2 的超时分档与决策 4 的「只有 master 能建库 / 改名重建」全部保留，只是 `market.db` 的写入者从 2 个（master 建库播种、td 写合约）增加第 3 个（dzweb 删行）。

## Context

`market.db` 承载行情元数据四张表——`instruments`（合约字典）与 `trading_sessions` / `trading_session_segments` / `auction_windows`（交易小节与集合竞价，ADR 0073 决策 1）。当前写入者 2 个：master 启动期建库并播种小节（ADR 0073 决策 4），td 的 market writer 写 `instruments`（ADR 0073 决策 6）。**dzweb 与策略 SDK 只读**：dzweb 直查 `instruments` 取 `price_tick`，SDK 经公开 C API 读取。

数据浏览器（[#695](https://github.com/ockham001/dztrader/issues/695)）要让用户浏览四张表并**删行**（清掉一行脏数据不必退出平台、用 DB Browser 手工打开 `market.db`）。今天用户仍可外部改库——那是 [ADR 0018](0018-strategy-side-kline-and-trading-sessions.md) 明确承诺的能力——但外部操作没有确认对话框、没有审计日志、没有权限边界。本特性要的是「平台内、可审计、仅 admin」的删除。

技术上已具备前提：`market.db` 用 WAL，读者不参与写者竞争（ADR 0073 实施依据实测：10 写者压力下只读连接 0 次超过 200 ms），因此 dzweb 增加一个**低频写者**不会拖慢自己的读路径。真正的约束在写者之间：SQLite 写锁库级全局，ADR 0073 实测 10 写者最坏 6.08 s、20 写者才在 15 s 档下开始失败。

## Decision

1. **允许 dzweb 直写 `market.db` 删行**，写入者从 2 个变为 3 个（master、td、dzweb）。范围严格限定为「按表声明主键删除既存行」：dzweb **不得** INSERT / UPDATE / 建表 / 改 schema / 改 PRAGMA；写能力只有 DELETE。为什么选直写而不是其他方案，见下条与「为什么不用另一个方案」。

2. **为什么不用「发命令让 master 写」**：master 不是请求 / 响应服务——它没有 REST 入口、没有回执帧、没有超时与幂等语义。让它代写要新增请求帧 + 回执帧（首次为一个 UI 管理能力引入跨进程协议），并配套超时 / 重试 / 幂等 / 「失败是确定未删还是结果未知」的区分；而删除是低频 admin 操作，不需要 master 的全局串行化。dzweb 直写保留 SQLite 事务与「实际删除行数」的同步返回，UI 能立刻知道删了几行。

3. **dzweb 仍不得建库或改名重建**（ADR 0073 决策 4 的边界不变）：库不存在 / 版本不符时，读端点按降级语义处理、删除端点回真错误；创建、播种与版本不符时「改名保留 + 新建」仍**只有 master** 能在启动期执行。理由同 ADR 0073：多写入者各自重建会改名文件，而其他进程仍持旧 inode（裂脑）。

4. **连接超时分档不变**：删除连接使用 **15 s 写档**（`sqlite3_busy_timeout`，ADR 0073 决策 2 的写者档）；dzweb **只读路径的 200 ms 档不动**——不得把只读档放大来「规避」锁等待，那会把一次真实锁故障变成单 IO 线程 15 s 卡顿（与契约 rest §2.9「不阻塞 IO 线程」冲突）。删除为单事务，单请求行数上限 1,000（契约 rest §2.11.4），持锁时间有界。删除因写锁等待超时归 `busy`（与读端「200 ms 内未取得读锁」同名不同档，契约 rest §2.11.4 已写清）。

5. **OFFSET 例外的边界**（与契约 rest §1 / §2.9.2 禁令的关系）：数据浏览页允许 `LIMIT/OFFSET` 深翻页，**只限** `market.db` 四表、只限当前量级（最大 `instruments` 生产实测 29,816 行，其余三表 93 / 343 / 153 行；3 万行档实测（WAL、2 MB cache、每请求新连接）`LIMIT 200 OFFSET 29000` = 1.11 ms、`COUNT(*)` = 0.01 ms）。§1 与 §2.9.2 的「禁止 OFFSET 深翻页」**原文不变、继续只约束交易数据列表**——该禁令的事实前提是「百万行 + 单 IO 线程 + 游标顺序分页」，本页前提不同（小表，行号定位是产品要求）。**例外不是先例**：接入 `trade.db`（百万行级）或任何超过 10 万行的表，必须另立 ADR 并改用锚点 / 游标，不得直接复用本例外。深翻页护栏：`total > 100,000` 且 100,000 ≤ `offset` < `total` 时回 400 提示先加过滤（`offset >= total` 直接回空页；今天永不触发，为将来接入大表留的护栏）。

6. **删除的语义边界**：`instruments` 的删除是**尽力而为**——td 下次全量同步会 upsert 回来；三张小节表的删除是**持久**的（依赖播种门禁逐表判定落地：四张表齐全时 master 启动零写入，已删的行不会被种子复活）。删除**不广播** `data_changed`（本期明确不做）；每次删除记审计日志（表名 / 请求行数 / 实际行数 / 操作人，WARN + INFO）。权限：读端点 = 已认证用户，删除 = 仅 admin（403 `admin_required`）；整页不是 admin-only。

**为什么不用另一个方案**：

- **「发命令让 master 写」**：需要新帧 + 回执 + 超时 / 幂等语义，为一个低频 admin 操作引入跨进程协议；且 master 目前没有任何请求-响应职责，改造面远大于一条 SQLite DELETE。**否决**。
- **不做删除，维持「外部工具改库」**：这正是本特性要解决的现状（无确认、无审计、无权限边界），产品需求不成立。ADR 0018 的「用户可直接改库」承诺不受影响，两种路径并存。**否决**。
- **让 dzweb 拥有完整写权限（增删改都做）**：本页的产品边界是「浏览 + 删行」，编辑一律用外部工具；扩大写权限会让写入者纪律失去可描述的边界。**否决**。
- **读也收窄为 admin-only**：只读浏览是运维可见性能力，与 §2.9 读端点的「已认证用户可读」同口径；只有破坏性操作需要 admin。**否决**。
- **用 `DELETE` 请求体或逐行 DELETE 路径做批量删除**：DELETE + body 会被部分代理 / 客户端丢弃，逐行路径会让批量变成 N 次写锁。改用 POST 动作端点（契约 rest §2.11.4）。**否决**。

## Consequences

**正面**：

- 用户在平台内获得可确认、可审计的删行能力，不必退出平台开 DB Browser。
- **不新增帧、不新增进程、不新增协议**：复用 SQLite 事务与既有 15 s 写档；master 保持「建库者」角色。
- 读取性能不受影响：WAL 下读者不参与写者竞争（ADR 0073 实测），dzweb 只读路径仍是 200 ms 档。

**负面 / 已知限制**：

- `market.db` 写入者从 2 个变 3 个，锁竞争上限提高；当前删除是低频 admin 操作、15 s 写档余量充足，但**写入者继续增长需重新评估**（与 ADR 0073 Consequences 同一判据：「可能意味着某类写入该拆成独立进程 + 单写入者」）。
- dzweb 的库权限面扩大：从「只读 `market.db`」变为「可删除四表行」。这是**代码纪律而非权限隔离**边界（同一 OS 用户本就能直接改库，ADR 0073 已声明分库不是安全边界）。
- 删除是粗粒度写操作：不广播 `data_changed`，其他客户端不会自动刷新（本期明确不做）。
- **文档面待同步**：`docs/architecture.md` 的数据库表与 `docs/components/dzweb.md` 的「行情库只读」表述此刻仍描述实现现状，在实现票 [#700](https://github.com/ockham001/dztrader/issues/700) 落地时同步（与 `PRODUCT.md` 占位页漂移同口径：契约先行不提前改实现文档）。`GLOSSARY.md`「行情库」词条已在本票同步标注删除例外。
- 测试责任（实现票 #700）：删除路径单测必须覆盖「按表声明推导主键（单列 + 复合键）」「非 admin 403」「删除失败是真错误、不降级」「不建库 / 不重建」「15 s 写档与 200 ms 只读档」；契约见 rest §2.11。

## References

- 上游设计：[#695](https://github.com/ockham001/dztrader/issues/695)（数据浏览器 epic）、[#696](https://github.com/ockham001/dztrader/issues/696)（本票：契约与决策）
- 库与版本纪律：[ADR 0073](0073-market-db-split-and-version-policy.md)（决策 2 超时分档、决策 4 只能 master 重建）
- 用户直接改库的承诺：[ADR 0018](0018-strategy-side-kline-and-trading-sessions.md)
- dzweb 直查数据库先例：[ADR 0043](0043-dzweb-direct-db-query-and-ws-push.md)
- 帧契约：[rest](../frame_contracts/rest.md) §2.11
