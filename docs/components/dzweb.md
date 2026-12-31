# dzweb 组件架构（webui 后端）

> 本文是 dzweb 进程级组件页，与 `dztraderd.md` / `dzmd_ctp.md` / `dztd_ctp.md` 对称。
> 线程模型与帧处理归属以本文 + [帧契约](../frame_contracts/README.md) 为准；前端规范见 ADR 0005。

## 技术栈

C++20 · drogon（HTTP/WS）· nlohmann/json · msgpack-cxx · 自研 shm 库。前端 Vue3（`frontend/`）。

## 线程模型（经用户确认锁定，见 ADR 0005）

| # | 线程 | 职责 | 锚点 |
|---|---|---|---|
| ① | SHM 监听线程 | 阻塞在 NamedSemaphore；醒来后读帧 → 解码/分发（json 帧解码在本线程，handler 投递②；raw 帧入口在本线程、领域服务内部再投递②）；驱动预加载定时器 tick；60s 上报 reader 页索引 | `event_monitor.cpp` |
| ② | 网络 IO 线程 | 运行期**全部** REST/WS 回调、全部业务逻辑、MultiWriter 全部写操作（E1 修复确立；例外见③与启动序列）、日志 tail 惰性定时器（500ms，非独立线程） | `setThreadNum(1)`，main.cpp |
| ③ | drogon 主循环线程 | 框架占位：acceptor 宿主 + 启动窗口兜底投递（FIFO 保证早于 startListening 执行完，零连接期）；另：启动序列中 `write_query_all` 经 ShmWriter 写帧发生在主线程（监听已启动、run() 未开始，零连接期） | main.cpp `app().run()` |

全链路无轮询、无业务锁（单 IO 线程天然串行）。**前提约束：`setThreadNum(1)` 不可调大**——
refresh_subscribers / 预加载 writer 半边等 MultiWriter 操作的串行性均依赖单 IO 线程。

## 对象所有权矩阵

| 对象 | 独占线程 | 说明 |
|---|---|---|
| `shm::Reader`（dzevent） | 监听线程① | next_frame / release_old_pages / 预加载 reader 半边 |
| `shm::MultiWriter`（dzevent, 名 "dzweb"） | IO 线程② | ShmWriter 写控制帧、领域服务 RTN、refresh_subscribers、预加载 writer 半边 |
| MirrorStore / ProcessMirror / sessions_ | IO 线程② | 单写者 store |
| `SystemAlertsService` 状态 | IO 线程② | 定时器与触发经 `router.poster()` 回投②，单线程串行访问；每次评估在②同步只读交易库（独立 `TdReadConnection`，200ms busy_timeout），不写库、不建持仓镜像 |
| `position_matching` / `position_matching_source` | IO 线程②（评估内同步调用） | 纯口径无状态、无锁、无日志；数据源每次调用独立只读连接 |
| `td_dashboard_account_scope` | REST 请求线程（`TdCtrl::dashboard_account_scope`）/ IO 线程②（评估内） | 只读注册表/在线集合，无状态、无锁 |
| `FrameRouter` observers_ | 监听线程①（main 启动前注册、之后只读） | 既有 handler 分发后回调帧类型；只投递 touch 到②，不在①改服务状态 |

## 事件通道数据流

```
master ──写帧+notify──> dzevent ──①读帧──> FrameRouter.dispatch
    ├─ register_json 帧: ①解码 -> 投递②执行 handler（镜像更新/WS 推送/notify_ui 写帧）
    ├─ register_raw 帧:   ①入口 -> 领域服务内部投递②执行实际动作
    │                     （例外: PRELOAD_EVENT_SHM 的 reader 半边有意留在①，见下节）
    ├─ add_observer 只读观察者: ①在既有单 handler 之后收到帧类型（不替换 handler）
    │                           → system_alerts 触发经 poster 投② touch（见 #1125 节）
    └─ PRELOAD_EVENT_SHM: ①解析 -> 随机延迟后 reader 半边就地 + writer 半边投②（见下节）
dzweb REST ──> ShmWriter ──写控制帧──> dzevent ──> master/子进程（均在②）
```

## 事件通道预加载（PRELOAD_EVENT_SHM 被动响应）

实现：`event_preloader.h/.cpp`（`EventChannelPreloader`），方法名对齐 `md_api_scheduled.cpp`。
master 是唯一发起方（周期 `check_interval_min` tick / `preload_points` 时间点匹配，见
`apps/master/shm_manager_maintenance.cpp`）；dzweb 与 dzmd/dztd 同为被动接收方。

```
① 收广播(PRELOAD_EVENT_SHM, payload=DzShmPreload{bytes,pages,reserved})
     └─ random_jitter(0,5s) 后挂入本地 TimerQueue（tag="event_shm_maint"，重调度自动替换）
① 定时到期 on_event_shm_timer:
     ├─ reader 半边就地: pages/bytes prefetch -> release_old_pages
     └─ writer 半边 queueInLoop -> ② maintain_writer_shm:
            pages/bytes prefetch -> close_old_pages
```

- params 全零时跳过 prefetch 但照常 release/touch/close（上报页索引 + 防 swap）
- api-only 模式（通道缺失）：调度直接 no-op
- 两半无共享状态、无顺序要求；writer 半边与写帧同线程串行，PagePool 无需加锁
- 替换合并语义由 core::TimerQueue 的 schedule_after_replace 保证（libs/core 单测覆盖）
- 与 md/td 的实现差异：错误包容为两段独立 try——reader 半边抛异常不阻断 writer 半边维护
  （md/td 是单一 try 包两半，reader 抛则 writer 跳过）；此差异系双线程拆分的自然结果，属有意为之

## 系统监控历史查询（#79）

历史查询**不走帧、不读镜像**：`dzweb` 以只读连接直接打开 `$DZTRADER_HOME/db/sysmon.db`，经 REST
`GET /api/sysmon/history` 提供（契约 sysmon §6.1、契约 rest §2.8）。`dzsysmon` 是唯一写者，`dzweb`
只读——两侧共用 `libs/sysmonstore`（schema 与行编解码的唯一真相源，ADR 0033）。

- **线程**：REST 回调在 ② 网络 IO 线程（单线程串行），每次请求新建只读连接、请求结束即关闭。
  `HistoryReader` 非线程安全，因此不缓存跨请求连接。
- **降级**：库缺失 / schema 版本不符 / 文件损坏一律 `200 + {"available":false,"reason":...}`，
  不抛、不 5xx、不返回伪造数据（三种 reason 与 `HistoryAvailability` 一一对应）。
- **不动实时链路**：历史端点不写 `MirrorStore`、不广播 WS、不发帧；前端历史视图也不订阅 WS，
  因此切换视图不影响 WS 连接与实时快照镜像。
- 实现分层（查询语义在共享模块、HTTP 装配在 `sysmon_history_service`）见
  [dzsysmon.md](dzsysmon.md) 的「历史查询」节——查询语义由 schema 形状决定，属共享模块，
  不是 dzweb 的私有逻辑。

## 数据库（五库并列）

dzweb 与五个本地 SQLite 库打交道，各有明确职责与故障域（[ADR 0073](../adr/0073-market-db-split-and-version-policy.md)、[ADR 0090](../adr/0090-strategy-management-and-strategy-library.md)）：

| 库 | 文件 | dzweb 的角色 | 建库方 |
|---|---|---|---|
| 平台库 | `db/platform.db` | 读写（用户/安全/刷新令牌/行情源配置/账户注册表镜像/第三方导入批次头与暂存行/按用户偏好/策略文件审计与备份元数据） | dzweb（`db_init.cpp` 的 `run_schema`） |
| 交易库 | `db/trade.db` | **只读**直查（委托/成交/持仓/资金/结算单/转账流水六表） | master 启动期 |
| 行情库 | `db/market.db` | **只读 + 可删行**（取 `price_tick`；数据浏览器整表浏览 #698、admin 按主键删行 #700，ADR 0078）；第三方导入的批量写由 `dzdp_*` 子进程执行（#819–#821，ADR 0082），dzweb 不直写 | master 启动期 |
| 历史库 | `db/sysmon.db` | **只读**（系统监控历史曲线） | dzsysmon |
| 策略库 | `db/strategy.db` | **只读**（策略控制台历史 `strategy_io`，`GET /api/strategies/{id}/console/io`）；不建库、不重建 | master 启动期 |

### 平台库（platform.db）建库

dzweb 启动时由 `db_init.cpp` 的 `run_schema` 建 `$DZTRADER_HOME/db/platform.db`，承载 `users` / `login_history` /
`security_config` / `ip_blacklist` / `ip_whitelist` / `market_sources` / `td_account_registry`，以及第三方导入的
`data_import_batches` / `data_import_staging` 两表（#818；表声明与暂存行列派生在
`libs/marketstore/include/dztrader/marketstore/import_staging_schema.h`，建表 DDL 从声明机械生成，启动时断言物理表形态与声明一致）。另有策略文件审计与备份元数据两表 strategy_file_audit / strategy_file_backups（#1303 契约落盘；表形态见下）。
另有按用户偏好表 `user_preferences`（#859，契约 rest §2.13 / ADR 0084；`user_id` / `pref_key` / `value_json` /
`version` / `updated_at`，主键 `(user_id, pref_key)`；表声明在 `apps/webui/user_preference_schema.h`，DDL 由
`dbschema::build_schema_ddl` 机械生成）——`user_id` 的语义是 **JWT 主体**（当前实现 = 用户名），不是 `users.id`。
另有刷新令牌表（#1181，ADR 0094；服务端只存刷新令牌 SHA-256 哈希、永不明文落库）：启动时以 `CREATE TABLE IF NOT EXISTS` 幂等建表，字段 token_hash（主键）/ username / token_version / expires_at（绝对 Unix 秒）/ created_at / revoked_at（可空）/ replaced_by（可空），并在 username 上建索引 idx_refresh_tokens_username；表形态如下：

```sql
CREATE TABLE IF NOT EXISTS refresh_tokens (
  token_hash TEXT PRIMARY KEY,
  username TEXT NOT NULL,
  token_version INTEGER NOT NULL,
  expires_at INTEGER NOT NULL,
  created_at INTEGER NOT NULL,
  revoked_at INTEGER,
  replaced_by TEXT
);
CREATE INDEX IF NOT EXISTS idx_refresh_tokens_username ON refresh_tokens(username);
```

服务端刷新校验条件：行存在、revoked_at 为空（未吊销）、expires_at 大于当前时间（未过期）、行 token_version 等于该用户当前 `token_version`、用户存在且状态不是 disabled；任一不满足按刷新失败处理。失效联动：改密 / 管理员重置 / 禁用 / 角色变更（至少 admin→非 admin）/ 登出使 `users.token_version` 自增或吊销刷新行而令其失效；删除用户时清理其刷新令牌行（`Repository::delete_user`）。
批次头 12 列含映射期跳过统计承载列 `skipped_json`（#857，可空）与批次属主列 `created_by`（#838，
可空）；`CREATE TABLE IF NOT EXISTS` 不会给已存在的旧库加列，`run_schema` 在建表后调
`marketstore::migrate_import_batch_schema()` 按声明补列。

**策略文件审计与备份元数据（#1303 契约落盘；表与读写在 #1316 落地）**：`platform.db` 新增两张表（`db_init.cpp` 启动时幂等建表，不属于交易库 schema 版本）：

- strategy_file_audit：id（INTEGER PRIMARY KEY AUTOINCREMENT）、ts、actor、strategy_id、path、action、size、sha256、result、reason；索引 (strategy_id, ts) 与 (ts)；action ∈ save / upload / download / create / delete / move / rename / restore，result ∈ ok / failed；失败也记录，纯浏览 / 预览不记录，不存文件内容；path 在根内用根相对路径，根外快捷入口用 `kind:<key>` 或 `logs:<name>`；默认保留 90 天（可配），工作区提供「操作记录」查看。
- strategy_file_backups：id、strategy_id、kind（version / trash）、original_path、backup_path、size、sha256、actor、action、reason、created_at、expires_at、state（active / restored / purged）、restored_at；索引 (strategy_id, created_at) 与 (state, expires_at)。

备份内容落独立备份区 `$DZTRADER_HOME/strategy_file_backups/<strategy_id>/<backup_id>`（独立于 work_dir 与 db；文件名只用 backup_id，不拼接用户路径）；默认保留最近 5 版 / 30 天（可配）；过期 / 超量清理在 worker 线程低频执行，先删文件再改 / 删元数据（或标 purged）；恢复先校验 sha256 与状态。`webui.json` 新增 strategy_files 配置段：max_versions_per_file（默认 5，0=不留版本）、version_retention_days（默认 30）、audit_retention_days（默认 90）随 #1316 落地；max_concurrent_transfers（默认 2，合法 1..64）、transfer_timeout_sec（默认 120，合法 1..3600）已随 #1315 落地（非法值回退默认并打 ERROR 日志，不拒绝启动）；不暴露到 `/api/settings/webui` 写入面。两表表名 / 字段与 3 个留存配置键当前树尚未实现（契约 rest §2.14 以 pending-symbol 标注；实现票 #1316）。

> **交易小节/集合竞价三表已不在这里**（ADR 0073 决策 4）：它们连同 90 个期货品种 + `SSE`/`SZSE`/`BSE` 三个交易所
> 默认种子一起搬到**行情库** `market.db`，改由 master 启动期的 `marketstore::ensure_market_db()` 建库并写入。
> 种子只在建库 / 自愈新建表时写入：四张表齐全时 master 启动对 `market.db` **零写入**（#697，
> 不重播、不重写 `user_version`），用户手工删掉的小节行不会复活；只有整张表缺失才重建并
> 重新播种。已存在的行（含用户手工修改）一律不动。
> dzweb 曾有两条入口（`init_database` 与 `Repository` 构造函数）会调三表建表与播种，**已删除**——否则 dzweb 会
> 继续把三张表建回 `platform.db`，与 `market.db` 形成两份数据分叉。

**dzweb 不建交易库与行情库**：两个库都由 master 启动期统一建库、且只有 master 能「版本不符就改名重建」
（ADR 0073 决策 4）。dzweb 只探测、按各自降级语义处理，**不得自行改名重建**——它是多读者之一，改名会让其他进程
持有旧 inode（裂脑）。

**dzweb 对行情库的直接写能力只有数据浏览器的删行（#700，ADR 0078）**：dzweb 由此成为 `market.db` 的第 3 个写者
（master 建库播种、td 写合约、dzweb 删行）。第三方导入（#821）的批量写**不**走 dzweb 的写逻辑——它由 dzweb
spawn 的独立 `dzdp_*` 子进程执行（ADR 0082 决策 1/3），dzweb 只写 `platform.db` 的批次头与状态，第 4 个写入者是
独立进程。写能力严格限定为「按表声明业务键 DELETE 既存行」——**不** INSERT /
UPDATE / 建表 / 改 schema / 改 PRAGMA；写连接走 **15 s 写档** `busy_timeout`（ADR 0073 决策 2 的写者档，只读路径
的 200 ms 档不动），单事务、单请求行数上限 1000；库不存在 / 版本不符时删除回真错误 503，**不建库、不改名重建**
（边界与只读路径同一条）。删除不广播 `data_changed`（契约 rest §2.11 的已知例外，其他客户端不会自动刷新）。

## 数据浏览（#698 / #699 / #700 / #707，契约 rest §2.11）

`/data` 页的数据浏览器：**可浏览表注册表**驱动，直查行情库四张平台自有表（`instruments` +
`trading_sessions` / `trading_session_segments` / `auction_windows`），不新增任何帧。写能力**只有删行**
（#700，仅 admin）——不做单元格编辑、新增行、导出与 SQL 窗口，编辑一律用外部工具。

- **注册表**（`apps/webui/data_browser_registry.{h,cpp}`）：表名 / 中文标签 / `deletable` / 空态文案
  在 dzweb 声明一次；**列元数据不抄写**，直接取
  `marketstore::instruments_schema()` 与 `marketstore::trading_session_schemas()` 的
  `dbschema::ColumnSchema` 声明（列序 = 声明序，含平台内部列），
  主键标记用 `dbschema::business_key_columns()`；可浏览表注册表另行补充日期列的 `format` 声明
  （`instruments.list_date` / `last_trade_date` 为 `date`，`instruments.updated_at` 与
  `trading_sessions.created_at` / `updated_at` 为 `datetime`）。
  不用 `PRAGMA table_info` 反射——前端零硬编码表名与列清单。
  为此 `dzweb_obj` **PRIVATE** 链接 `dzmarketstore`（只取声明与类型，不调用建库门面）。
- **两个 GET 端点**（`GET /api/data-browser/tables`、`GET /api/data-browser/tables/{table}/rows`）：
  任意已认证用户（认证在 JWT advice 层）。行查询每请求独立只读连接，复用
  `td_read_db.{h,cpp}` 的 `TdReadConnection::open_market`（200 ms busy 档 + `user_version` 校验 +
  `not_found` / `schema_mismatch` / `open_failed` / `busy` 原因码），库不可用回 200
  `{"available":false,"reason":...}`，与「表为空」（`available:true,total:0`）严格区分。
- **OFFSET 深翻页是本节例外**（契约 rest §2.11.1）：桌面宽窗用行号随机定位（滚动条映射 `total` 行号），
  窄屏（`max-width: 1024px` 或 `max-height: 600px`）用 offset 顺序分页，两者都允许 `LIMIT/OFFSET`；
  深翻页护栏（`total > 100,000 && 100,000 ≤ offset < total` → 400
  `deep_offset_forbidden`）与 5 s 查询中止（504 `query_timeout`）已就位，今天量级永不触发。
- **过滤与排序**（#699，契约 rest §2.11.3）：行查询支持 `sort` / `dir` 服务端排序（`ORDER BY`
  `<sort 列或业务键> <dir>`，末尾**恒追加**业务键升序 tie-break，分页无重复无遗漏）与 `filters`
  （URL 编码 JSON 数组，多列条件按 AND 叠加、同一列最多一条；缺省或空数组 = 无过滤）。运算符按
  列类型裁剪：文本列 6 个 `contains` / `eq` / `ne` / `begins` / `ends` / `is_null`（SQLite `LIKE`
  语义、ASCII 大小写不敏感，用户输入的 `%` / `_` 按字面量转义）；数值列 7 个 `eq` / `ne` / `gt` /
  `ge` / `lt` / `le` / `between`（闭区间）；声明了 `format` 的日期列仅 3 个 `ge` / `le` / `between`
  （value 为 `YYYY-MM-DD`，`date` 按文本序比较，`datetime` 按 UTC 日界展开为 `T00:00:00Z` /
  `T23:59:59Z`，`between` 为闭区间；按被筛日期列带任一日期边界时排除该列哨兵：筛 `list_date`
  排除 `1900-01-01`，筛 `last_trade_date` 排除 `9999-12-31`；无日期条件时照常返回）。`COUNT(*)` 与分页**共用同一 WHERE**，`total` 与 items
  同源；非法列名、运算符与列类型不符、value 类型不符 → 400 `{"error":"bad request"}`（无 code）。
  排序/过滤变更时仍由 5 s 中止回 504 `query_timeout`，前端提示「排序太慢，请先加过滤」。
- **日期筛选与窄屏顺序加载（设计定稿）**：日期列由前端按列元数据 `format` 渲染「起始 / 结束」两行输入
  （不再有运算符下拉）：两端空=无日期条件、单端空=只看一端（`ge` / `le`）、两端都有=`between`；
  `updated_at` 等 `datetime` 列输入按 UTC 日界（终点含全天），UTC 语义由占位符 `YYYY-MM-DD（UTC）` 与输入框 `title` / `aria-label`（含「结束含当天全天」）承担，**不再要求过滤行内单独可见的 UTC 提示行**；日期列仍为起始 / 结束上下两个输入；全部过滤控件（下拉框、单值输入、日期输入）统一 24px 高，普通单值输入不再被拉伸，只有 `between` 横向范围容器内两输入均分宽度，无日期列的表输入框同样 24px 不塌缩（过滤行内容高约 61px）；起始 > 结束前端阻止、后端
  400 兜底（#1229 契约前置 / spec #1228；实现票 #1230 已落地）。窄屏（与布局同条件 `max-width: 1024px` 或 `max-height: 600px`）改为顺序分页：首屏
  `offset=0`，随后以已加载行数为 `offset` 追加下一页（每页 `limit=200`）；页面级滚动，距底约一屏
  自动加载，底部显式「加载更多」按钮（加载中禁用、失败可重试、全部加载完显示「已全部加载」），
  显示「已加载 X / 共 N 行」，过滤 / 排序 / 删除后重置回第一页；加载更多不清空已选行。桌面宽窗保留
  随机定位虚拟滚动。
- **删除行**（#700，契约 rest §2.11.4）：`POST /api/data-browser/tables/{table}/rows/delete`（POST 动作端点，
  不逐行发请求），body `{"rows":[{业务键列: 值}, ...]}`。**仅 admin**（非 admin → 403
  `{"error":"admin required","code":"admin_required"}`；读端点权限不变），行标识由后端从表声明的
  `dbschema::business_key_columns()` 推导 `WHERE`（`instruments` 单列 `instrument_id`；小节三表 `key` 或
  `key + seq`）——前端不拼 SQL 条件。单次 ≤ 1000 行（超限 400 `too_many_rows`）、单事务；响应
  `{"deleted":<int>}`（可小于请求数、可为 0，0 不是错误；同一业务键重复只发生一次）。错误**全部是真错误**
  （403 / 400 `invalid_table` / 400 `invalid_rows` / 400 `too_many_rows` / 503 `store_unavailable` + `reason` /
  500 `delete_failed`），**不**返回 `{"available":false}` 降级体——「删了」与「以为删了」后果不同。
  写连接用 **15 s 写档**（ADR 0073 决策 2 / ADR 0078 决策 4），`open` 不带 `SQLITE_OPEN_CREATE`，库不存在 /
  版本不符只回 503、不建库不重建。每次删除记审计日志（请求 WARN + 成功 INFO，含表名 / 请求行数 / 实际删除数 /
  操作人），**不广播** `data_changed`。删除语义不对称：`instruments` 是尽力而为（td 下次同步会 upsert 回来），
  三张小节表是持久的（#697 播种门禁：四表齐全时 master 启动零写入，被删行不复活）；这两条是契约
  §2.11.5 的事实，但**自 #734 起不再有 UI 载体**——删除确认框只展示中性通用提示（不声称「不可撤销」，
  对 `instruments` 不成立），前端也不按表名硬编码逐表文案。

## 第三方导入（#819–#823，契约 rest §2.12）

数据管理子页 `/data/import` 的「第三方导入」把数据提供商（v1 掘金量化 `gm`）的合约元数据拉进暂存、预览、再提交或取消（#846 起从 `/data` 拆出、独立整页）。
它是**应急 / 补历史 / 修库**手段，不是采集通道（主力合约来源仍是 CTP 登录同步，ADR 0082 决策 5）。
`#821` 交付批次 REST 切片（**REST-only**：用 curl 就能走完整个流程）；`#822` 交付提供商配置的读写端点与
提供商凭据子页（#846 起独立整页 `/data/providers`）；`#823` 交付分步导入向导（#846 起独立整页
`/data/import`；提供商 / 品类 / 交易所 / 范围 / 模式 / 预览 → 提交或
取消，含刷新 / 离开路由后恢复在途批次；前端 `ImportWizardCard.vue`，后端接缝复用前两票，不改 REST 语义）；
`#852` 把向导做成**整页形态**：桌面 / 平板左侧竖向步骤条 + 正文 + 底部「上一步 / 下一步」，手机（<768）
顶部「第 N / 6 步」+ 正文 + 底部**固定**主按钮（窄屏不做横向步骤条）。提交成功后前端回 `/data`，本次批次
四计数以**常驻行内文本**展示（不弹 toast，ADR 0080 决策 4；跨路由结果由 `stores/dataImport` 承载，内存态
不持久化——明细在消息中心通知里），取消 / 失败原因留在向导页面板可回看。向导第 1 步的提供商状态与凭据页
共用 `DATA_PROVIDER_STATUS_META` 三档文案（`configured` / `unconfigured` / `corrupt`），配置损坏时展示
服务端 `config_error` 原文并禁用「下一步」。

- **端点组**（`apps/webui/data_import_controller.h` / `apps/webui/data_import_controller.cpp`，契约 rest §2.12）：
  `GET /api/data-import/providers`（提供商目录 + 当前配置，**仅 admin**）、
  `PUT /api/data-import/providers/{provider}`（写配置，**仅 admin**）、
  `POST /api/data-import/batches`（创建并触发取数，202）、`GET /api/data-import/batches`（最近批次，倒序）、
  `GET /api/data-import/batches/{id}`（批次详情；`ready` 时附带按当前库重算的预览）、
  `POST …/{id}/commit`、`POST …/{id}/cancel`。批次写端点仅 admin（`403 admin_required`）、批次读端点
  已认证即可**但只覆盖本人创建的批次**；**配置读端点也仅 admin**（返回凭据的脱敏投影）。沿用「JWT
  advice 全局鉴权 + handler 内判 admin」的既有模式，不另起鉴权。
- **批次属主与可见性**（#838，契约 §2.12「批次属主与可见性」）：批次头 `data_import_batches.created_by`
  （可空 TEXT，旧库由 `migrate_import_batch_schema()` 自动补列）记创建时的 JWT 主体。`GET /batches`
  只返回**本人**批次（limit 在属主过滤之后生效，不泄露他人批次 ID）；详情 / 提交 / 取消对非属主一律
  403 `batch_not_owned`，且**判定先于状态机、版本比对、预览重算与未确认核对**（非属主拿不到状态 /
  预览，也不会触发子进程）。**v1 无接管**（不因超时 / 同为 admin / 批次在途过久而转移属主）。CLI 直接
  创建的批次 `created_by=NULL`，对 REST 不可见、不可操作（CLI 自身不判属主）；旧库既有批次迁移后
  同样为空——暂存由 gc 回收、批次头行保留，对 REST 永久失效（不影响合约表）。前端向导恢复在途批次直接用
  `GET /batches` 的返回值，服务端过滤后不再做本地过滤（`ImportWizardCard.vue` 的
  `resumeInFlightBatch` 只看列表首条在途批次）。
- **提供商配置**（#822，契约 §2.12.1）：存储是独立配置文件 `configs/dzdp_gm.json`（明文 token、缺失时
  自愈生成默认值、仓库无模板），读写 / 校验 / 脱敏的唯一实现在
  `libs/platform/include/dztrader/platform/data_provider_config.h`（既 #819 `dzdp_gm` 读端复用，dzweb 不另写解析）。
  - GET 响应 `providers[]` = 目录字段 + 三档 `status`（`configured` / `unconfigured` / `corrupt`）+ 脱敏
    `config`（`{"token":"****","endpoint":"…"}` 或 null）+ `config_error` + `sdk_version`（dzweb 不链接
    提供商 SDK，恒 null；排查时看子进程 stdout）；token 明文绝不出现在任何响应里。**「配置损坏」与
    「未配置」是两个状态**：配置文件存在但读失败 / 解析失败 → 该条目 `status:"corrupt"` 且
    `config_error` 保留原因（配置文件路径 + 解析 / 字段类型错误说明，不含 token），**不**静默回落默认值；读端点
    不再因此整条 500——整页仍可用于查看目录与定位原因，只有服务端装配错误等端点级失败才走 500。
  - 凭据子页（#851）按服务端目录**逐行**渲染（行 = 名称 + 状态 + 展开箭头）：展开后编辑该提供商的终端
    地址与令牌，令牌默认显示服务端下发的脱敏占位符（前端不硬编码，占位符真相源在服务端）；保存结果
    以行内常驻文案呈现、不弹 toast；目录为空与目录读取失败分别渲染空态 / 错误态（空目录不是错误）。
  - PUT 字段级 merge、缺失字段保留旧值；`token` 缺失 / 空串 / `"****"` = 保留旧值（与交易接口密码占位符同
    口径，`kDataProviderTokenMask` 单源在配置模块）。保存只做基本校验（provider 在目录、token 非空、
    endpoint `host:port` 形态）**不做连通性探测**（要真连终端且消耗配额；连通性错误在取数时暴露）；
    非法 provider → 400 `invalid_provider`，类型 / 长度 / 值非法 → 400 无 code `bad request`，读写失败 →
    500 `provider_config_failed`（确定失败，原子写保证旧配置不变）。配置在下一次取数子进程启动时生效，
    无需重启 dzweb。`enabled` 只存在于配置文件（取数端据此拒绝），**不在** REST 投影内、本页不可停用
    ——契约 §2.12.1 的 `config` 只有 `token` / `endpoint` 两键（要经 UI 启停须先改契约）。
  - GET 的「非法」只到 schema 级：无法解析 / 字段类型非法的文件 → `status:"corrupt"`；**值级**非法
    （如 endpoint 形态不对但仍是字符串）原样投影、由 PUT 校验拦截——否则页面会陷入「读失败 → 没有
    表单可修正」的死路。PUT 遇到既有配置文件不可读 / 非法时仍回 500（确定失败：旧文件保持原样，
    不用默认值覆盖运维资产）。
- **写入边界**（ADR 0082 决策 3）：dzweb 只写 `platform.db` 的批次头 / 状态（`data_import_store.h`）；
  `market.db` 的写库全在 `dzdp_gm` 子进程里（fetch 写暂存、commit 应用、discard 清暂存、gc 回收）。dzweb 用
  **`platform.db` 里的批次行**做状态机（`fetching → ready → committing → committed`，终态 `discarded` /
  `abandoned` / `failed`），非法迁移回 400 `invalid_batch_state`，进行中回 409 `batch_busy`（带 `status` +
  `poll_after_ms`）。
- **跳过统计随批次落库并进详情投影**（#857，契约 §2.12.3）：取数成功回调里解析 `dzdp_gm fetch` stdout 的
  `skipped`（五码闭合词表，与拒绝词表不共用），经 `marketstore::parse_instrument_import_skipped()` 校验后写
  `data_import_batches.skipped_json`（CLI 也写同一列，服务端再覆盖写一次使这条链路独立成立）；详情
  `batch.skipped` 由 `instrument_import_skipped_from_text()` 投影，**无跳过时省略该键**（不写 `{}` / `null`）。
  这是「暂存 0 行」时分清「跳过导致」与「提供商没有数据」的唯一依据，界面不得把两种都说成无数据。
- **预览在进程内算**（不 spawn、不解析 CLI 输出）：直接调 `libs/marketstore` 的
  `plan_instrument_import()` 与 `market_version_token()`（#818/#820 的唯一实现），因此 REST 预览与 CLI
  `commit --preview` 的计数 / 令牌不可能漂移。预览不落库，每次读详情重算（3 万行量级百毫秒级），
  `market_version` 令牌提交时原样带回；dzweb 提交前重算并与请求令牌比对，不符回 409 `preview_stale`
  （确定失败、未写库），恢复路径就是重新 GET 详情拿新令牌。
- **命令编排**走 #816 的 `ProcessRunner`（专用线程跑子进程、结果投递回 IO 线程，不阻塞单 IO 线程）；取数 runner
  超时 10 分钟（**大于** CLI 自己的 300 s 本地看门狗——CLI 到点直接退出、不写库，批次停在 `fetching`；dzweb
  在完成回调里按退出码 10 归类为 `provider_unreachable` 并置 `failed`，供追溯与重试）；commit / discard 的 runner
  超时 2 分钟，读详情时的 gc 核对 1 分钟。子进程可执行文件是 dzweb 同级 `dzdp_gm/` 子目录里的 `dzdp_gm`
  （GM SDK 伴生库必须一进程一目录）。创建批次时**先落批次头、再做可执行文件存在性预检**：预检失败回 502
  `provider_spawn_failed`，且批次行置 `failed` 供追溯（契约 §2.12.2 的确定失败语义）。
- **三种失败语义**（契约 §2.12.4，`data_import_service.cpp` 是唯一判定处）：「确定失败」（400 / 404 /
  409 `preview_stale` / 500 `commit_rolled_back` / 503 不可用）、「结果未确认」（504 / 500
  `commit_unconfirmed`——**不得说成功、不得自动重试**）、「正在处理中」（409 `batch_busy`）。子进程退出码到
  HTTP 的映射只引用 `libs/marketstore/include/dztrader/marketstore/import_cli_exit_codes.h`（唯一码表，CLI 侧 `provider_error.h` 别名引用）。
- **未确认批次的收敛**：子进程超时 / 被杀 / 退出码不可判时，dzweb 先给仍处 `committing` 的批次补记
  `failure.code=commit_unconfirmed`（CLI 在这些路径上来不及写分类；契约 §2.12.3「结果未确认时也会有值」）；
  `committing` + 该码的批次在下一次读详情时由 dzweb spawn
  `dzdp_gm gc --batch-id N --committing-stale-seconds 0` 核对结果（复用 #820 的唯一收敛实现，不在 dzweb 里复制
  「重算 plan → 判定已提交/未提交」规则），回读后返回；核对失败仍是未确认。
- **降级不冒充成功**：暂存不可用回 503 `staging_unavailable`、行情库不可用回 503 `store_unavailable`（都带
  `reason`），批次不存在回 404 `batch_not_found`；**不**返回 0 行 / 空预览冒充空结果。
- **审计**：创建 / 提交 / 取消都记日志——成功记 INFO（批次号、提供商、模式、操作人、各计数），失败记
  WARN / ERROR（同一组字段 + 机器码 / 原因码；400 无 code 的请求体错误在日志侧记 `bad_request` 归类词）；
  成功不广播 `data_changed`（同数据浏览器删行的已知例外，契约 §2.11）。
- **共享定义只有一份**：批次头行结构 / 时间格式助手 / 暂存库 503 reason 词表 / `provider → dzdp_<provider>`
  推导都在 `libs/marketstore`（`import_staging_schema.h`、`import_batch_state.h`），CLI 侧
  （`apps/dp/gm/staging_store.h`、`provider_identity.h`、`fetch_options.h`）以别名的形式引用——两侧各写一份
  会在改列 / 改码时静默分裂。

## 交易数据读路径（#246/#247/#248/#249/#250，ADR 0043）

交易记录（委托 / 成交 / 持仓 / 资金）**不进 `MirrorStore`、不做记录镜像**：

- **REST 直查两库（不 `ATTACH`、不 JOIN）**：`GET /api/td/*`（契约 rest §2.9）每请求新建只读连接、`busy_timeout=200ms`、请求结束即关闭；游标分页（默认 200 / 上限 1000，禁 OFFSET 深翻页）。三个列表端点（委托 / 成交 / 持仓）还要取 `price_tick` 算价格小数位，因此**再开一条独立的行情库只读连接**（#644，ADR 0073 决策 3）。**不用 `ATTACH`**：它下未限定表名按 `main` 优先解析，交易库残留旧同名 `instruments` 时会静默读旧值、不报错也不降级；两个独立连接下两张表在各自连接里都是裸名，物理上不可能互相遮蔽（性能不是理由——实测每请求差异在噪声内）。查询是**两段式**：先在交易库完成分页（不 JOIN），再对当页出现的合约（≤ 分页上限）批量查行情库的最小变动价位；取不到或行情库不可用时该值按 0 处理，落到既有的「按价格自身小数位」兜底。连接与 schema 探测只实现一份（`apps/webui/td_read_db.{h,cpp}`，两个库共用同一套「打开 + 版本校验」实现，差别只在期望版本与原因码集合），全部列表端点与统计重算共用；列表参数解析 / 游标（`apps/webui/td_list_query.{h,cpp}`）与行形状 / 派生字段（`apps/webui/td_row_json.{h,cpp}`）同样各只有一份——**委托、成交、持仓与资金共用同一套**，成交、持仓与资金不另写一份。
- **两类降级、两套原因码**：交易库不可用 = **功能降级**（`200 + {"available":false,"reason":...}`，不 5xx、不阻塞单 IO 线程（②））；行情库不可用 = **精度降级**（列表照常 `available:true`，只多一个可选字段 `market_reason`）。两套 reason **不复用**：一个枚举承载两个库的语义会让运维分不清该修哪个库（契约 rest §2.9.8）。行情库原因码没有 `query_failed`——查询失败只让精度走兜底。
- **契约要求除端点差异外只写一份的实现**（#249 抽出，资金端点 #250 共用）：锚点日在 `apps/webui/td_account_scope.{h,cpp}`——**锚点日 = 该账户 `positions` 与 `trading_accounts` 两张快照表的 `MAX(date)`**（ADR 0046；追加流表不参与，否则「查询失败」会被显示成「空仓」）。锚点日取行的 `(account_id, date)` 条件与绑定由同文件的 `td_anchor_pairs` / `td_bind_anchor_pairs` 生成（持仓与资金共用，禁止两份同形 SQL）。**账户范围不在该文件里**：#736 起持仓/资金与委托/成交/统计同属实时列表，账户集合由调用方（`TdCtrl`）传入；#792 / ADR 0079 Amend 起持仓/资金的范围改为**仪表盘账户范围**（账户注册表 ∪ 各网关配置镜像 ∩ 已注册交易网关进程，含未登录 / 网关进程未运行的账户），委托/成交/统计仍为在线集合；原先「在线 ∪ 账户注册表 ∪ 四表 `account_id`」三源并集已删除（唯一调用方就是这两个实时列表端点），离线账户的历史数据由交易数据页按交易日直查（历史查询入口随 #737 落地；ADR 0079 决策 1/3）。
- **持仓 / 资金端点的时间锚与在线口径**（ADR 0079 Amend #792 / 契约 rest §2.9.1）：持仓/资金按各账户**锚点日**取行；委托/成交是「在线账户 + 当前交易日 + 18:00 时间锚」。持仓游标坐标 `(account_id, instrument_id, direction)` 升序，`volume=0` 的行在 SQL 层过滤（清零帧是库内残留、不是持仓事实）；资金端点**不分页**（`next_cursor` 恒 null、`limit`/`cursor` 被忽略），**仪表盘账户范围的每个账户一行**（无资金记录的账户返回 `has_data:false` 占位行，`date`/`seq`/资金字段全 null——不用 0 或更早日期的旧行冒充锚点日数据，契约 rest §2.9.4）。两行都没有 `sort_key`（表无 `time` 列）。
- **WS 只推增量**：委托事件 `td_order_report`、成交事件 `td_trade_report`、持仓事件 `td_position_info` 与资金事件 `td_trading_account`（帧转发，payload = 契约 rest §2.9.3 / §2.9.4 的行，与 REST 同 schema），以及建连补发 `td_recent`（每在线账户最近 300 条，**同一环容纳四类事件**、按入环先后从旧到新）；记录基线一律由 REST 拉取，`snapshot` 不含交易记录（契约 webui-ws §2.5）。持仓行自 ADR 0092 起同时带 `price`（持仓均价）与 `open_price`（开仓均价），两者共用服务端按 `price_tick` 派生的 `price_decimals`；dzweb 只透传与派生，不重算均值。
- **域内只保留三样状态 + 统计计数器**（`apps/webui/td_domain_service.{h,cpp}`）：在线（`ACCOUNT_STATUS` Ready）账户集合与每账户 `date`、WS 建连补发环、日切感知，外加统计计数器（下节）。Ready/Offline 翻转、日切（`date` 变化）、在线集合变化 → 广播 `data_changed{scope:"td"}` 让前端清空重拉。
- **前端列表行为只有一份实现**：`apps/webui/frontend/src/composables/tdListStore.ts` 的 `createTdListStore`（REST 基线 + 游标预取 + WS 增量 10Hz 批量合并 + 有界窗口 + 重置触发 + 降级退避 + 按账户即时清行），委托（`stores/tdOrders`）与成交（`stores/tdTrades`）是它的两份配置而非两份实现。**持仓不走该工厂**：它是绝对态（按业务键覆盖、无 `sort_key` 排序插入），工厂的合并算法依赖 `sort_key`；持仓 store 因此另写一份（`stores/tdPositions`）。**共用的是降级行为的两块唯一实现**：统一降级文案 `tdDegradedText` 与退避重试定时器 `createTdRetryTimer`（`tdRetryDelay` 定退避口径）——两个 store 各写一份退避会出现同一时刻两个面板用不同节奏重试；**不共用的**是合并算法（持仓是绝对态、无 `sort_key`，语义不兼容）。**按账户即时清行**（`clearAccount`；ADR 0079 决策 2 补全面 #749；#792 / Amend 拆分入口）：账户**登出 / 会话失效**（Ready → 非 Ready）时，前端经 `stores/tdAccounts` 的 `clearOnlineOnlyAccountRows` 立即移除该账户的**委托 / 成交**行（在线口径，未登录即清空）；**持仓 / 资金行保留**并转为离线样式（`dashboard-row--offline`，判据 `composables/tdAccountSession.isTdAccountReady`——状态镜像优先、REST 信封兜底）。只有**删除账户**才经 `clearAccountRows` 清除四个实时 store（持仓 / 资金 / 委托 / 成交）的残留行——删除是账户从「仪表盘账户范围」消失的唯一动作。两者都不等 `data_changed{scope:"td"}` 的 reset + 重拉（后者仍作兜底）；清行不是基线重置——不宣告空态、不触发重拉，清除**之前**发出的在途响应在写回处过滤，不会把刚移除的行挂回来。
- **前端持仓 / 资金 store**（#249/#250）：两者都是绝对态（按业务键覆盖、无 `sort_key` 排序插入），不走 `createTdListStore`；持仓（`stores/tdPositions`）与资金（`stores/tdTradingAccounts`）各一份 store。**共用的是降级行为的两块唯一实现**：统一降级文案 `tdDegradedText` 与退避重试定时器 `createTdRetryTimer`（`tdRetryDelay` 定退避口径；`dispose()` 卸载停用、`init()` → `reset()` 重新武装）——各写一份退避会出现同一时刻两个面板用不同节奏重试；**不共用的**是合并算法（各自业务键与行形状不同）与 `loadBaseline`（持仓要翻完全部分页、资金是单请求，分页语义不同，抽成同一生命周期反而要参数化行形状与信封解析）。
- **列定制（#854 / #858 / #859，契约 rest §4）**：交易数据页的列状态收敛成一个**可序列化对象**（`apps/webui/frontend/src/composables/useTableColumnState.ts`：`version` / `order` / `visible` / `widths`），**一次读写、一处版本号**；localStorage 键 `dztrader:table-column-state:v1`（#859 起按用户命名空间为 `…:v1:<user_id>`，`<user_id>` = 前端 `auth.user.id`；未识别用户回退无后缀键）下按页面标识（`trading-data:<tab>`）分条，写前重读、只替换当前页面（各 tab 用 `v-show` 同时挂载，否则后保存的实例会覆盖别人的状态）。**旧列宽实现（`useTdListColumnWidths`）与它的迁移代码在 #858 一并退役**：交易数据页只有这一套列持久化，不再读也不再写旧键。`dztrader:data-browser:column-widths:v1` 旧全局列宽键已随 #1178 退役（ADR 0095）：数据浏览器迁入全站共享列宽引擎的本地模式，页面标识 `data-browser:<表名>`、覆盖值按用户隔离写入同一 `dztrader:table-column-state:v1:<user_id>` 本地键的页条（`widths` 只留本地、不跨设备同步），旧键不读不写、不迁移旧数据；旧数据浏览器专用列宽实现（`useTableColumnWidths` 与旧全局键持久化 / 重置路径）已删除，不再作为第二套并存实现。列的稳定身份 = `TdListColumn.key`；**未知列忽略、新增列回落默认顺序与默认可见性**是规范化函数的显式规则（`normalizeTableColumnState`）。`hiddenBelow: 'md'` 是**窄屏默认隐藏的渲染规则**（按 `useBreakpoint` 的 md 档计算，不写进持久化），因此手机上存出的可见集不会同步成桌面的偏好；**交易数据页五表的账户 ID 列取消 `hiddenBelow`**（#1229 前置口径；#1233 已落地），任何宽度都默认显示「账户名称」+「账户 ID」两列。表格数据行仍是逐列硬编码，列顺序靠 flex `order` 实现（DOM 不重排），导出恒为全列、顺序跟随生效顺序。入口是工具条「列」按钮（`TdExportToolbar` 的 opt-in prop，结算单不显示）→ `components/trading/TdColumnSettingsDialog.vue`（复用 `Modal`；每行 = 复选框 + 列名 + 上移 / 下移），「恢复默认」直接执行并以 toast 动作按钮提供撤销，「重置列宽」清空 `widths`。**交易数据页五张表（委托 / 成交 / 持仓 / 资金 / 转账流水）全部接入同一入口与同一面板**，每表差异只有 `pageId` / `COLUMNS` / `EXPORT_CELLS`（列宽截断 `title` 判定由 `tdListTab.ts` 的 `createTdCellTitle` 五表共用）；「恢复默认」的 toast 撤销胶水也只有一份（`tdListTab.ts` 的 `useTdColumnSettings`）。**仪表盘委托 / 资金两表也接入同一列状态机制与同一面板**（#1122；页面标识 `dashboard:orders` / `dashboard:funds`，`DashboardView.vue` 列定义数据驱动）：表头与数据行 DOM 顺序即生效顺序（不用 flex `order` 重排）、两处共用同一份列宽（`columnStyleOf` / `cellStyle`），隐藏列不渲染；仪表盘两表无导出，面板引导文案经 `TdColumnSettingsDialog` 的可选 `intro` prop 传入不含导出承诺的文案；「操作」列仅 `canCancel`（admin）时进入可用列集合（`useTableColumnState` 的 `columns` 接受响应式来源，角色变化时按规范化收敛）。**#1175 起资金 / 委托两表接入共享列宽引擎**（`DashboardView.vue` 传 `loadedRows` / `cellText`）：默认宽度按内容（表头 + 已加载行最宽值 + 显式 minWidth；列类型不参与）测量、超 640 省略 + `title`、拖拽 / 键盘覆盖 64–1200、双击手柄只清该列覆盖回到自适应；列元数据 `defaultVisible` 也在默认状态 / 规范化中生效（`useTableColumnState` 引擎化；交易数据页五表 #1176 起也同样接入按行测宽 / 省略 / title / 双击重置，见下「已落地」）。**仪表盘持仓表列定制（#1177；ADR 0095；页面标识 `dashboard:positions`）**：去掉「详情」勾选，13 个可调列 = 「账户」列 + 12 个多空持仓列进入共享「列」对话框（显隐、上移/下移、恢复默认、重置列宽），默认顺序账户在前、随后多 6 列与空 6 列；12 个多空列在列元数据声明 `defaultVisible=false` 默认隐藏、账户列默认可见；固定核心列（合约代码、持仓差值、账户净仓、策略净仓及将来动态策略列）与管理员「操作」列不进对话框、不可隐藏/排序，可调 13 列始终渲染在固定核心列之后与操作列之前（顺序只在 13 列内部生效）；只同步 order/visible，列宽本地；未改动前默认只显示固定核心列 + 账户列；「隐藏匹配行」、账户筛选、聚合计数、双击/Enter 打开下单板、管理员操作列（桌面精细指针隐藏、触摸显示）与空态 colspan 按可见列数计算并保底 1 均保留。八张数据密集表（仪表盘持仓/资金/委托、交易数据页委托/成交/持仓/资金/转账流水）保留「列」设置对话框；其余原生表格只接入列宽（本地模式，无列设置对话框、不新增显隐/排序；共享引擎与八表 #1175–#1177、数据浏览器 #1178、交易与策略面原生表 #1179、管理与监控面原生表 #1180 均已落地）。
  **#859 跨设备同步（顺序 / 显隐跟人走，列宽留本地；ADR 0084）**：交易数据页五表注入 `composables/tableColumnStateSync.ts` 的 `createSyncedTableColumnStateAdapter()`（仪表盘委托 / 资金两表 #1122 起已注入同一适配器；仪表盘持仓表 #1177 起已注入同一适配器）——本地层仍组合既有的 `createTableColumnStateAdapter`（`read` 同步返回本地状态作首帧兜底），远端通过服务端偏好键 `table-column-state`（`GET/PUT /api/user/preferences/{key}`，契约 rest §2.13）读写。`write` 先本地再上行，**只上行 `order` / `visible`**（服务端对页面对象里的 `widths` 回 400）；上行失败只记诊断日志，不回滚本地、不弹提示（最后写入赢）。加载时远端 `GET` 到达后经 `hydrate(raw)` 注入（唯一注入出口，仍过 `normalizeTableColumnState`）：服务端有该页面条目时以服务端为准，无条目时保留本地；远端到达前用户已改过顺序 / 显隐的，不被远端覆盖。服务端结构版本与本地不符时按「无状态」回落默认，不做猜测迁移。跨设备语义是「另一台设备改的，下次加载生效」，不承诺实时、不做冲突提示。
  **全站列宽规则（ADR 0095，契约 rest §4；一份共享引擎；#1175 引擎与仪表盘两表、#1176 交易数据页五表、#1177 仪表盘持仓表、#1178 数据浏览器、#1179 交易与策略面原生表、#1180 管理与监控面原生表、#1231 固定核心列宽度与冻结列偏移、#1232 委托 / 资金固定核心首列与显示统一、#1275 列宽纯内容驱动与类型基线退役已落地）**：全站所有真正的表格共用一份列宽引擎——纯函数测量（浏览器 canvas 测宽、无 canvas 环境用确定性估算回落）+ composable + 共享拖拽/重置 UI。默认列宽 = `clamp(ceil(max(表头宽 + extraHeaderWidth, 已加载行该列最宽值, 显式 minWidth) + 水平内边距), 64, 640px)`（虚拟表只按已加载行集合、不按可见行，避免滚动抖动）；列类型 `kind` 只作列元数据保留、不参与默认宽 / 最小宽计算；显式 `minWidth` 是唯一列最小宽来源（缺省 0），无行数据时只按表头 + 显式 `minWidth`；测量字体按列实际渲染字体同源：列元数据 `cellFont` 可覆盖调用方 `cellFont` 与引擎默认（#1304：仪表盘三表固定核心首列按 500 15px 测宽，其余列按 400 15px），自适应测宽与截断 `title` 判定使用同一字体；超过 640px 封顶 640px，单元格省略号截断并悬停 `title` 显示全文；保留横向滚动容器与首列 sticky。拖拽列边界或键盘微调产生覆盖（范围 64–1200px，步长 16px），覆盖优先于自适应且不随新数据变化；双击列边界或「重置列宽」清除覆盖回到自适应；覆盖只存浏览器本地、按用户隔离（沿用 `dztrader:table-column-state:v1:<user_id>` 本地键与「未知列忽略、新增列回落默认顺序 / 默认可见性」规范化）、不跨设备同步（`widths` 不进同步上行，服务端拒绝）。表头复选框 / 行选择列等工具列固定窄宽、不参与自适应与拖拽；带输入控件或复合渲染的列声明显式 `minWidth` 或把真实占位计入测宽；固定核心列（持仓合约代码 / 持仓差值 / 账户净仓 / 策略净仓、委托合约、资金账户）纳入共享列宽引擎（自适应 / 覆盖 / 重置），但仍不进入列设置、不可隐藏 / 排序（持仓 4 核心列与 `useTableColumnState` 的 `fixedCoreColumns` 接口已由 #1231 落地；委托合约 / 资金账户已由 #1232 落地）；非表格行列表（消息中心、日志查看器、仪表盘行情/策略/消息面板）与纯文本结算单不纳入；不引入第三方表格库、不做长文本换行（虚拟表行高维持 36px）。新表接入只声明 pageId 与列元数据（key / label / 类型元数据 kind / 显式 minWidth / 固定宽 / 默认可见）；`TdColumnSettingsDialog` / `useTableColumnState` 仍只用于八张数据密集表。列元数据 `defaultVisible` 缺省 true；默认状态与规范化按它决定新列 / 缺失列可见性，持久化已有 `visible` 优先、未知列忽略、不做旧数据迁移（详见契约 rest §4）。
  **已落地（#1175 / #1176 / #1177 / #1178 / #1179 / #1180）**：共享引擎落在 `columnWidthEngine.ts`（纯函数：`adaptiveColumnWidth` / `computeAdaptiveColumnWidths` / `resolveColumnWidth` / `columnTextTruncated` / `clampAdaptiveColumnWidth` / `clampColumnWidthOverride` / `estimateTextWidth` 与常量，另有 `NATIVE_TABLE_HEADER_FONT` / `NATIVE_TABLE_CELL_HORIZONTAL_PADDING` / `DASHBOARD_CORE_COLUMN_CELL_FONT`（#1304 核心首列 500 字重）；测量函数可注入，浏览器 canvas 测宽、jsdom 确定性估算回落；`horizontalPadding` 可覆盖默认 24px 内边距）、`useColumnWidths.ts`（拖拽 / 键盘 / 单列与全部重置 / 自适应 computed 的受控 composable，可传 `headerFont` / `cellFont` / `horizontalPadding`）、`components/shared/ColumnResizeHandle.vue`（共享拖拽 / 键盘 / 双击重置手柄）、`components/shared/TableTextCell.vue`（单元格省略号容器：给内层 `.ds-table__cell-text` 注入 `max-width = 列宽 − 内边距`，缺省内边距 24px，`horizontalPadding` prop 可传 20px（原生 `.ds-table`，#1179）；table-layout: auto 下压住 nowrap 文本的 min-content 才真正封顶 / 省略；`title` 全文由调用方按截断判定挂 td）与 `components.css` 的 `.ds-col-resizer` 样式；列元数据 `defaultVisible` 与 `useTableColumnState` 引擎化（覆盖 64–1200、缺省宽度公式、固定宽列 `fixedWidth` 忽略并丢弃覆盖）已落地；仪表盘资金 / 委托两表（`DashboardView.vue`）已接入按已加载行内容测宽、超 640 省略 + `title`、拖拽 / 键盘覆盖与双击手柄重置（`loadedRows` / `cellText` 与模板逐字一致；状态文案与 `StatusIndicator` 共用 `statusIndicatorText.ts`，合约列测量计入状态图标占位）；交易数据页五表（委托 `OrdersTab` / 成交 `TradesTab` / 持仓 `PositionsTab` / 资金 `FundsTab` / 转账流水 `TransfersTab`）在 #1176 接入共享列宽引擎：`useTableColumnState` 传 `loadedRows`（完整已加载行、非可见行）与 `cellText`（复用各自 `EXPORT_CELLS`，与模板 / 导出逐字一致），默认宽度按内容（表头 + 已加载行最宽值 + 显式 minWidth，列类型不参与）测宽、夹 64–640px（表头 11px / 500、单元格 12px / 400 = `TRADING_COLUMN_CELL_FONT`，与 `.td-*` 行 `--body-sm-font-size` 一致，经 `cellFont` 传入引擎）；超 640 的数据单元格省略号 + 截断时 `title` 全文（未截断不给 title；判定由 `tdListTab.ts` 的 `createTdCellTitle` 五表共用，并与测宽同用 12px 单元格字体；合约列截断 title 保留既有 `合约 · 交易所` 复合信息）；表头列宽手柄统一换用共享 `ColumnResizeHandle`（拖拽 / 键盘 64–1200、双击回自适应）；行首选择列固定 24px、不参与自适应 / 拖拽 / 列设置；数据浏览器（`views/DataView.vue`）在 #1178 接入共享列宽引擎本地模式：`dataBrowserColumnWidths.ts` 重建为 `useDataBrowserColumnWidths`（复用 `useColumnWidths` + 共享纯函数 + 共享列状态本地存储 / 规范化；`tableColumnStateSync.ts` 的 `createUserScopedTableColumnStateAdapter` 提供按用户命名空间的本地适配器），默认宽度按内容（表头 + 已加载行最宽值 + 显式 minWidth，列类型不参与）实测并夹 64–640px（表头 11px / 500、单元格 12px / 400 = `TRADING_COLUMN_CELL_FONT`；`primary_key` 主键徽标额外 +28px 计入表头），超 640 省略号 + 截断时 `title` 全文（与测宽同字体判定、未截断不给 title）；拖拽 / 键盘覆盖 64–1200px、双击列边界或「重置列宽」回自适应；覆盖按用户隔离写入 `dztrader:table-column-state:v1:<user_id>` 的 `data-browser:<表名>` 页条（`widths` 只留本地、不跨设备同步；未知列忽略、新列回落默认）；旧全局键 `dztrader:data-browser:column-widths:v1` 与旧 `useTableColumnWidths` / 旧全局键持久化与重置路径退役、不迁移；不新增列显隐 / 排序（列仍按 API 元数据顺序渲染）；表头手柄换用共享 `ColumnResizeHandle`；数据行为 flex 行（单元格显式 px 宽 + 省略号），不使用 `TableTextCell`；首列选择列固定、筛选控件与横滚 / 排序 / 过滤 / 批量删行 / 日期筛选 / 窄屏顺序加载行为保留；仪表盘持仓表列定制在 #1177 落地（`dashboard:positions`，13 个可调列 = 账户 + 12 个多空持仓列，12 多空列 `defaultVisible=false` 默认隐藏、账户列默认可见；固定核心列与管理员「操作」列不进对话框、不可隐藏 / 排序；列宽接入共享引擎，`loadedRows` = 完整已加载持仓行、`cellText` 与模板逐字一致；顺序 / 显隐跨设备同步、列宽本地）；交易与策略面其余原生表格在 #1179 接入共享列宽引擎本地模式：新增 `useNativeTableColumnWidths` 组合式函数（复用共享纯函数 + `useColumnWidths` + `createUserScopedTableColumnStateAdapter` 按用户命名空间的本地页条；只接列宽、无列设置对话框、不新增显隐 / 排序），表头 13px / 500（`NATIVE_TABLE_HEADER_FONT`）、单元格 15px / 400，单元格水平内边距 20px（`NATIVE_TABLE_CELL_HORIZONTAL_PADDING`，`--spacer-8` = 10px×2；`TableTextCell` 的 `max-width = 列宽 − 20` 与 `cellTitle` 截断判定同源）；表宽按内容（scoped `width: max-content; min-width: 0`，窄表右侧留空、宽表在横向滚动容器内滚动）；策略页策略表 `strategy:list`（操作列 fixedWidth 420，仅管理员）、交易账户卡片账户表 `trading-accounts:interface-accounts`（操作 360 固定；账户名称 minWidth 200、状态 160、交易日 88、登录时间 72）、出入金「当日流水」表 `trading-accounts:transfer-serials`（11px 表头 / 单元格字体局部常量，9 列全部可调）、行情源前置表 `market-sources:frontends`（启用 60 / 操作 90 固定、地址 minWidth 260 带输入控件）、风控 `RiskPausePanel`（账户 minWidth 160、会话状态、暂停交易 minWidth 220、强制登出 120 固定）、`RiskStatsPanel`（账户 + 5 个数值列）与 `RiskThresholdPanel` 两张表（阈值设置 `risk:threshold-inputs`：指标 / 阈值 minWidth 180 / 生效值；越限预警 `risk:threshold-alerts`：指标 / 当前值 / 阈值 / 状态）；文本单元格 `TableTextCell` + 截断时 `title` 全文（与测宽同字体 / 内边距判定）、拖拽 / 键盘覆盖 64–1200、双击列边界回自适应、覆盖按用户隔离写入本地键对应 pageId 页条（只留本地、不上行）；既有策略启停 / 编辑 / 控制台、交易账户操作与弹窗、流水刷新与状态互斥、行情源增删改、风控开关 / 保存 / 越限 / 暂停 / 登出行为保留；管理与监控面其余原生表格在 #1180 接入共享列宽引擎本地模式：系统监控时钟服务器表（`monitor:clock-servers`，`views/MonitorView.vue`；非 `.ds-table` 自定义表，局部 11px 字体常量——表头 400 sans，单元格按列混合（主机名 mono 500、数值 metric、状态 sans），测宽按宿主行头实际字体 mono 500 并计入「采用」chip 占位；20px 水平内边距、新增横向滚动容器 `.monitor-view__clock-scroll`；列 = 服务器（`minWidth 170`） / 状态 / 偏差 / 误差界 / RTT / Stratum，6 列全可调；行头主机名用 `TableTextCell` + 截断 `title`（命中时返回真实全文），「采用」chip 留在文本容器外、由 flex 与主机名同行且不收缩；窄屏 RTT / Stratum / 误差界隐藏规则保留）、用户管理四表（`user-management:users` / `user-management:blacklist` / `user-management:whitelist` / `user-management:login-history`，`views/UserManagementView.vue`）：用户表列 = 用户名（`minWidth 200`，24px 头像 + 12px gap 计入测宽，头像 + 用户名 / 邮箱双行 `TableTextCell` + 逐行省略 CSS）/ 显示名称 / 角色 / 状态 / 最后登录 / 操作（`fixedWidth 160`，5 个图标按钮，不参与自适应与拖拽），黑名单 / 白名单两表列 = IP 地址（15px 等宽 `<code>`，两表 `cellFont` 按 15px 等宽传入） / 添加方式 / 备注 / 添加时间 / 操作（`fixedWidth 80`）且各以独立 pageId 持久化（tab 切换不串台），登录历史列 = 用户（`minWidth 140`，基础 `.ds-avatar` 32px + 10px 间距计入测宽，头像 + 用户名）、时间、IP 地址、设备/浏览器、状态、失败原因（6 列全可调），沿用 `.um-history-scroll` 横向滚动容器与无限滚动哨兵；日志分析错误聚合表（`logs:error-aggregate`，`components/logs/LogAnalysisTab.vue`）列 = 错误模板 / 次数 / 首次时间 / 末次时间 / 操作（`fixedWidth 120`，查看样本 / 收起按钮），错误模板与时间列 12px 等宽字体经局部 `cellFont` 传入（次数列实际 15px 默认字体，按表头 / 内容定宽、下限 64px）、`TableTextCell` 省略 + 截断 `title`，样本展开行保留；日志级别控制表（`logs:level-control`，`components/logs/LogLevelControlTab.vue`）列 = 进程名 / 类型 / 当前级别 / 操作（`fixedWidth 320`，Dropdown + Flush + 等待态，不参与自适应与拖拽；真实浏览器最长状态 warning（含圆点）+「设置中...」内容 280.43px + 内边距 20px ≈ 300.43px），空态 `colspan` 与逐进程改级别 / Flush 交互保留；表头 13px / 500（`NATIVE_TABLE_HEADER_FONT`）、单元格 15px / 400、水平内边距 20px（`NATIVE_TABLE_CELL_HORIZONTAL_PADDING`）；头像 / chip 占位与等宽字体差计入测宽，截断 `title` 与测宽同源（引擎默认列宽对小数测宽向上取整，避免未截断却挂 title）；既有筛选 / 排序 / 编辑 / 删除 / 复制等交互保留。至此全站原生表格列宽（本地模式）已全部落地（#1179 交易与策略面、#1180 管理与监控面）；八张数据密集表的列显隐 / 排序对话框不进本机制。
  **仪表盘三表列模型与固定核心列（#1229 / spec #1228；#1231 已落地持仓表两列冻结 / 固定核心列列宽与共享机制，委托 / 资金表固定核心首列与显示统一已由 #1232 落地；#1305 已落地差值图标 `warning-fill` 实心警示三角）**：持仓 / 资金 / 委托三表的「账户」列只保留一列，值显示账户名称（空回落账户 ID，悬停 `title` 显示账户 ID），不新增账户 ID / 账户名称列；委托表「账户」列改为显示账户名称。持仓表冻结前两列「合约代码」「持仓差值」（第二列 `left` 动态跟随首列当前渲染宽度，不写死像素），表头行层叠高于冻结数据格（表头行 > 冻结 td，冻结表头格在表头上下文内最高）；不匹配图标位于持仓差值列、为内置 `warning-fill` 实心警示三角（12px、位于差值左侧、警示色保留；差值涨跌色 / 警示色 / `title` 保留）。委托表「合约」、资金表「账户」为固定核心首列（不进列设置、不可隐藏 / 排序、冻结），两表其余可调列不再动态首列冻结；委托状态图标留在合约格；委托「均价」列去掉单独加深。三表首列维持强调字体（500 + 首列强调色），其余数据格统一 400 字重与同一文字色；表头字重、买卖红绿、差值涨跌、警示色、状态标签、离线 / 撤单 / 废单 / 未知 / 占位 / 合成行弱化等语义样式保留。固定核心列（持仓合约代码 / 持仓差值 / 账户净仓 / 策略净仓、委托合约、资金账户）纳入共享列宽引擎（自适应 64–640px、超长省略 + `title`、拖拽 / 键盘覆盖 64–1200px、重置列宽），仍不进入列设置、不可隐藏 / 排序；列宽覆盖只存浏览器本地、不上行 `widths`。持仓 4 个固定核心列由 #1231 落地：核心列经 `useTableColumnState` 的 `fixedCoreColumns` 选项只进 `widths`（不进 order/visible/列设置），冻结偏移由 `composables/frozenColumns.ts` 的 `frozenColumnOffsets` / `frozenColumnOffsetStyle` 注入 `--frozen-column-offset`（CSS `.frozen` 用 `left: var(--frozen-column-offset, 0)`、`box-sizing: border-box` 使声明宽度等于渲染宽度）；委托 / 资金表对应部分由 #1232 落地：核心列 key 为 `orderContract` / `fundAccount`（旧偏好中的 `contract` / `account` 键按未知列忽略规则丢弃），只进本地 `widths`（不进 order/visible/列设置，不上行）、带 `frozen` 与可拖拽 / 键盘覆盖 / 重置；两表水平内边距与共享引擎 24px 对齐（`--spacer-10` ×2）；不再动态冻结首列（粗指针解除规则与「操作列排首位双冻结」特例已移除）；委托「账户」列显示账户名称（`title` 为账户 ID）、「均价」列去掉 `cell-inherit` 单独加深、状态图标留在合约格；空态 `colspan` 按核心首列 + 可见可调列计算。仪表盘面板作用域内的 `.ds-table` 使用 `border-collapse: separate; border-spacing: 0`（#1304；全局 `.ds-table` 仍为 `collapse`）：表头底线由单元格自身 `border-bottom` 承担，在静止 / 纵向滚动 / 横向滚动 / 空表 / 单行 / 冻结与非冻结列下可见，不改表头高、行高、列宽与表宽；三表固定核心首列（持仓合约代码 / 委托合约 / 资金账户）的实际 500 字重按 500 15px 测宽；其中持仓合约代码 / 委托合约的截断 `title` 判定与该测宽字体同源（资金账户的 `title` 恒为账户 ID）；共享 `ColumnResizeHandle` 的悬停 `title` / 可访问名说明「双击恢复自动列宽」，双击无覆盖列仍为 no-op。
- **已知限制**：`td_recent` 有界（300 条/账户，四类事件共享），dzweb 重启后为空——记录基线以 REST 为准，补发只是收敛窗口内的加速；帧可能先于库提交到达（异步持久化），同一记录由前端按 `seq` 合并（契约 webui-ws §5）。持仓/资金帧只在账户 Ready 之后转发——登录查询阶段（Ready 前）产生的快照帧不进补发环，前端靠 Ready 后的 REST 基线拿到同一批数据；资金快照由 td 按事件 / UI 手动刷新更新（ADR 0055；刷新入口见契约 rest §2.9.11 / 契约 webui-ws §5 第 15 条），经既有 `td_trading_account` 推送，dzweb 不参与查询调度。
- **转账流水端点（#933）**：`GET /api/td/transfers`（契约 rest §2.9.20）落在 `apps/webui/td_transfers_query.{h,cpp}`（`TdTransfersQuery`，照 `TdTradesQuery` 分层复用 `td_list_query` / `td_read_db`）与 `TdCtrl::get_transfers` 路由；**任意已认证用户**只读直查交易库 `transfer_serials`（不做 admin 判断）。参数：`date`（可选 `YYYYMMDD`；空串缺省；非法 / 非日历日 → 400）、`accounts`（同 rest §2.9.2，支持已删除账户）、`cursor`、`limit`（默认 200，1–1000）。缺省 `date` = 当前交易日（在线 Ready 账户会话交易日最大值；无在线账户 = null 且 `items=[]`、`available:true`，仍探测交易库可用性），指定 `date` = 该日历史直查；`accounts` 缺省 = 全部账户（**不与在线集合 / 仪表盘账户范围求交**）。行 = `account_id` / `date` / `time` / `direction` / `amount` / `status` / `ext`；`ext` 非法 JSON 或非对象 → `{}`，解析后删除键名 lower 含 `password` 的键；不返回 `gateway` / `serial_key` / 内部排序键 / `seq`。排序 `((time + 21600) % 86400)` 降序、同锚点 `account_id` 降序、再按稳定业务键降序；游标坐标 = (交易日内秒锚点, account_id, 稳定业务键)，作用域 = 端点 + accounts + 日期口径（无当前交易日带 `cursor` → 400），禁止 OFFSET。交易库不可用 → 200 `available:false` 五码（与其它读端点共用同一套探测 / 降级实现），**不读行情库**（无 `market_reason`）、不注册 WS、不发帧、不写镜像。`apps/webui/td_orders_query.h` 的 `kTdOrdersReadSchemaVersion` 随表升为 5（与 `tdstore::kTdSchemaVersion` 同型 `static_assert` 守卫）。历史 days / accounts 并集已纳入 `transfer_serials`（#935，见下）。
- **历史 days / accounts 五表并集（#935）**：`apps/webui/td_list_query.cpp` 的 `kHistoryDaysSql` / `kHistoryAccountsSql` 在 `orders` / `trades` / `positions` / `trading_accounts` 之外 `UNION SELECT date/account_id FROM transfer_serials`；只有转账流水的交易日 / 账户也能在交易数据页被选到；`accounts` 的 `deleted` / `account_name` 仍按账户注册表标注，注册表不可用整体 `no_gateway_snapshot` 降级（不伪造 `deleted`）。测试 `apps/webui/tests/td_history_query_test.cpp`（真库五表并集 / 转账独有交易日 / 只在转账流水出现的已删除账户 / 注册表降级）。
- **前端「转账流水」tab（#935）**：`TradingDataView.vue` 的 `TAB_DEFS` 追加第 6 项（key `transfers` / label `转账流水` / dataTest `td-tab-transfers`），组件 `components/trading/TransfersTab.vue` 纯 REST 直查 `GET /api/td/transfers`（`date` = 页面选中交易日、`accounts` = 账户筛选，全选缺省），不注册 WS；本地 REST-only 游标列表 store `composables/tdTransfersListStore.ts`（复用 `createTdRetryTimer` / `tdDegradedText` / `tdListEffectiveAccounts` / `tdListAllAccountsSelected`；因流水行无 `seq` / `sort_key` 不套 `createTdListStore`，与持仓同一先例）；交易日 / 账户筛选变化丢游标从首页重拉；列不含交易日列，列 = 时间 / 账户名称 / 账户 ID / 方向 / 金额 / 状态 / 银行账号 / 平台流水号 / 银行流水号 / 期货流水号 / 错误信息等（`ext` 安全取值，界面与导出不含密码字段）；复用列状态对象（pageId `trading-data:transfers`）、`TdColumnSettingsDialog`、`TdExportToolbar` / `useTableExport` / `collectPagedRows`、`TdAccountCell` / `TdAccountDetailDialog`；加载 / 空 / 失败 / 降级与既有数据页同型；测试 `TransfersTab.spec.ts` / `tdTransfersListStore.spec.ts` / `TradingDataView.spec.ts`。
- **结算单原文端点（#739）**：`GET /api/td/settlement_statements?account_id=&date=`（契约 rest §2.9.17）直查交易库 `settlement_statements`（td 登录收尾归档的柜台原文）。`account_id` 必填、`date` 可选（缺省 = 该账户最近有记录交易日）；命中 **`200` `text/plain; charset=utf-8` 原样返回全文**（不解析、不结构化、不 trim），无记录 **404** `{"error":"not found"}`，交易库不可读 → **200** `{"available":false,"reason":...}`（§2.9.8 五码，与其它读端点共用同一套探测 / 降级实现），不返回 5xx、不阻塞单 IO 线程。该端点**不读行情库**（无价格字段、不出现 `market_reason`）、不发帧、不写镜像；交易数据页结算单 tab 复用页面交易日 + tab 内单账户选择，等宽展示 + 复制（ADR 0079 决策 4：历史视图不接 WS）。

- **手动刷新（ADR 0055）**：`POST /api/td/trading_accounts/{account_id}/refresh` 写 `DZ_FRAME_TD_REFRESH_REQ`（契约 rest §2.9.11 / td-refresh）；dzweb 只做预检与写帧，不查库、不返回数据；结果经 WS `td_trading_account` 到达。
- **资金全部刷新（#738，ADR 0055 Amend）**：`POST /api/td/trading_accounts/refresh_all` 对**全部在线（`Ready`）账户**逐个写同一 `DZ_FRAME_TD_REFRESH_REQ`（**不新增帧**、td 侧不改——`handle_refresh_req` 按 payload `account_id` 归属过滤），离线账户跳过不报错。无路径/请求体参数，因此**不做**注册表解析与网关 Running 预检（写帧对象 = dzweb 在线集合）；写通道不可用 → 503 `shm writer not available`。响应 `{ok, requested, skipped[, failed]}`：`skipped` = 账户注册表里已配置但当前离线的账户数（注册表不可用时为 0，不猜测）；部分写帧失败仍 200 并带 `failed` + 逐账户 WARN，在线集合非空但全部失败 → 503 `shm write failed`。dzweb 同样只写帧、不查库、不返回数据；`refresh_all` 批量入口只在交易数据页资金 tab、且仅所选交易日 = 当前交易日时可用（契约 rest §2.9.11）；仪表盘资金面板标题行的「刷新全部在线账户」是独立前端入口——对仪表盘账户范围内在线账户逐个调用单账户刷新端点（契约 webui-ws §5 第 15 条）。
- **手工下单（ADR 0066 / #551）**：`POST /api/td/orders` 写 `DZ_FRAME_TD_ORDER_REQ`（basic 帧，payload `DzOrderReq`，契约 rest §2.9.12 / td-order）。这是 dzweb 作为**第二个合法报单发送方**（此前只有策略进程）——按 payload `account_id` 归属路由，不需要知道网关进程名。`order_id` 由跨进程共享计数器 `shm::OrderIdMeta`（`CHANNEL_NAME_ORDER_ID`，master 启动按交易库 `MAX(order_id)+1` 播种）分配，dzweb 只 `generate()`、不自建计数器（主进程 `main.cpp` 与策略 SDK 同一份计数器实例）。预检与资金刷新共用一个纯函数守卫（`td_session_guard.h` 的 `evaluate_td_account_online_guard`：注册表 → 网关已注册且 Running → 账户在线 → 写通道就绪），错误码与刷新端点完全一致——**不存在第二套判定**。响应只表示已写入事件通道，柜台接受/拒绝都经 WS `td_order_report` 异步到达并落交易库；dzweb 不等待、不查库、不返回委托行。
- **手工撤单（ADR 0066 / #555）**：`POST /api/td/orders/{order_id}/cancel` 写 `DZ_FRAME_TD_ORDER_CANCEL_REQ`（basic 帧，payload `DzOrderCancelReq`，契约 rest §2.9.13 / td-order）。`order_id` 复用下单响应分配的既有平台编号，**不分配新编号**；`account_id` 只用于路由与预检。预检与下单/刷新共用同一守卫（同一 `evaluate_td_account_online_guard` + 同一错误映射，`TdCtrl::check_account_online` 是三个写端点共用的调用+回应实现）。dzweb **不查交易库、不校验委托存在/归属/状态**——不可撤与未知编号由 td 侧本地失败（只记日志，无回报、不进消息中心），因此响应 200 只表示已写入事件通道，结果由原 `order_id` 的 `ORDER_REPORT` 体现——正常转 `Cancelled`，在途成交则转 `AllTraded`，父单部分成交后全部 leg 结束则转终态 `PartTradedCancelled`（这三者都表示已无未成交余量；无独立确认帧，契约 td-data-sync §7、webui-ws §5 第 18 条）；无撤单定位上下文的委托（未知编号、从未收到回报的外部单等）同样静默。

- **批量撤单（#586 / 合规 §5.5.2）**：`POST /api/td/orders/batch_cancel` 写 `DZ_FRAME_TD_BATCH_CANCEL_REQ`（**JSON ext 帧**，payload `DzBatchCancelReq`，契约 rest §2.9.15 / td-order「批量撤单」）。**这是 dzweb 第一个同步等待响应的写端点**——其余写端点都是 fire-and-forget（200 = 已写帧，生效看 WS）。原因：留证物要求「已受理 n 笔 / 已跳过 m 笔」，而「跳过」的判据只在 td 进程内（`ReportFilter` 的 leg 终态），dzweb 读不到。因此新增 `BatchCancelService`（`apps/webui/batch_cancel_service.{h,cpp}`）做请求-响应关联：
  - 在途表 `request_id → 回调`，**只在 IO 线程访问**（REST 回调、`TD_BATCH_CANCEL_RSP` 的 `register_json` handler、超时定时器三者都投在 `getIOLoop(0)`；`main.cpp` 的 `set_timeout_scheduler` 用 `io_loop->runAfter`）。单 IO 线程（`setThreadNum(1)`）是这条无锁假设的前提。
  - **分配即预留**：`allocate_request_id` 把编号放进 `reserved_`，否则「连续两次 allocate 再各自 begin」会拿到同一个号，后者的 RSP 会兑现前者的回调。
  - 超时 `kBatchCancelRspTimeoutMs = 5s`（**小于**客户端 10s 超时，否则前端先超时、服务端后回 504 落在一个已断开的连接上）→ 504（**结果不明**：请求可能已发出，前端不得自动重试）；RSP `error_id != 0` → 502（td 明确说没执行）；本地写帧失败 → `abandon` 释放编号后回 503（**不能走 `complete`**，那会把本地基础设施失败记成「td 拒绝了」）。
  - 预检与三个写端点共用同一守卫（`TdCtrl::check_account_online`）；`instrument_id` 缺省/空串/`null` = 全账户。

### 统计计数器（#247，契约 rest §2.9.5）

「未成交 / 总」统计是 dzweb 的**内存计数器**，不直查库、不进记录镜像、无 WS 推送：

- **口径固定**（唯一真相源是契约 rest §2.9.5）：`total_orders` / `total_volume` = 当前交易日**全部**在线账户委托（含撤单、废单，与未过滤委托列表行数一致）；`unfilled_orders` / `unfilled_volume` = `Submitting` / `NotTraded` / `PartTraded` 的笔数与剩余量（`volume - volume_traded`）。stats 不接受 `accounts` 过滤。
- **重算 = 全量重算**（`apps/webui/td_stats_query.{h,cpp}`）：**单只读事务**内取聚合 4 值 + 活动（未成交）委托 + 每账户四表 `MAX(seq)` 水位 + orders 表 `MAX(order_id)` 水位（与 `MAX(seq)` 同一条 GROUP BY，不增加查询次数），全部同一快照。触发点：`TdStatsQuery` 注入后立即一次、账户 `Ready`、在线集合变化（含 Offline 下线）、日切。**无周期对账**（ADR 0050）。
- **增量 = `ORDER_REPORT`**（`apps/webui/td_stats.{h,cpp}`）：计数器保留「活动委托小表」（= 当日活跃挂单数，有界）+ 每账户两条水位——**`seq` 重放守卫**（四表 `MAX(seq)`，仅重算写入、增量永不推进；它是计数器内部去重，**不是** SDK ingest 那种记录水位，契约 td-data-sync §2 第 4 条）与 **`order_id` 首见判据**（orders 表 `MAX(order_id)`，重算从 DB 建立、真新委托帧推进；ADR 0050）。帧先按 `seq ≤ 水位` 跳过重放（登录「重推最后一条」用原 seq，安全性来自契约 td-data-sync §2 的 seq **前缀不变量**）；随后按首见判据：`order_id > max_order_id` ⇒ 真新委托，否则 ⇒ 见过的委托（状态迁移 / 成交均价刷新帧），只按活动表做剩余量差量，重复应用幂等。
- **为什么不做全量镜像**：未成交集合有界且状态单向（终态不回退），活动表只承担「未成交口径」的增减；**「是否首见」改由 `order_id` 单调水位判定**，不再由活动表推断（ADR 0043 决策 1/4 的有界原则保留，首见判据见 ADR 0050）。终态委托仍可能收到均价刷新帧（成交均价变化 + 新 seq，#248）；按活动表推断会把它计成新委托，水位判据从源头消除这次多计。
- **降级**：唯一降级是计数器未就绪 → `200 {"available":false,"reason":"not_ready"}`（契约 rest §2.9.5）。计数器就绪后交易库短暂不可读**不降级**——内存计数器仍有效，重算失败只保持旧值（与 §2.9.8 的列表降级区分）。
- **异步持久化窗口**：帧先于库提交到达时，计数器可能短暂领先已提交数据；持久化追上后一致（无周期对账，也不需要）。**刷新帧的条件是「该笔成交使均价变化且委托行已在基准中」**（#248，见 `dztd_ctp.md`「成交均价」），因此「部分成交后撤单仍有后续成交」或「终态后迟到的成交」会触发它——该帧由 `order_id` 水位识别为见过委托，不影响 4 值（ADR 0050）。
- **前端**：无 WS 推送，按需轮询（≤1Hz，契约 webui-ws §5 第 10 条）；`data_changed{scope:"td"}` 与日切后清空重拉，降级时展示统一提示而不用 0 冒充数据。

## 交易账户配置与注册表（#251）

交易网关的**配置**与**账户级细状态**是**镜像域**（与交易记录相反）：`td_config` / `td_status`
进 `snapshot`、由增量消息更新，前端基线 = `snapshot` + 增量推送，不需要额外 REST 基线拉取。

| 项 | 帧 / WS | 镜像 domain 与 key | 对应契约 |
|---|---|---|---|
| 网关配置 | `TD_RTN_CONFIG` → WS `td_rtn_config` | `td_config`，key = 网关进程名（如 `dztd_ctp`），payload 整体透传（dzweb 不改写 `ext`） | td-config §2.4/§4/§8、webui-ws §2.1/§2.2 |
| 账户细状态 | `TD_RTN_STATUS` → WS `td_rtn_status` | `td_status`，key = **账户 ID**（如 `00001`），一个帧一个账户 | td-status §2.1/§3、webui-ws §2.1/§2.2 |

- **领域服务**：`apps/webui/td_config_domain_service.h` / `td_status_domain_service.h`，形态与
  `md_config_domain_service.h` / `md_status_domain_service.h` 同型（镜像 + 广播，无额外状态）。
  md 侧把 `source` 内嵌在 payload 且 `instance_id` 为空；td 侧按契约用 `instance_id` 承载归属
  （配置 = 网关进程名，账户级状态 = **账户 ID**，ADR 0056），payload 原样透传。
- **账户级镜像清理**（ADR 0056 决策 8，`apps/webui/td_account_mirror_cleanup.h`）：
  `td_status` 与账户级 `progress` 的 key 是账户 ID，**不含进程名**，因此
  `ProcessMirror::mark_stale(网关名)` 那类按进程名的清理路径覆盖不到它们。网关停止 / 崩溃
  （`RTN_PROCESS_STATUS` 的 `Stopped`/`Crashed`）与网关被移除（`RTN_PROCESS_CONFIG` 条目消失，
  **在 `prune_gateways_not_in()` 之前**）时，dzweb 用注册表反查该网关账户集，逐个
  `mirror_.erase(account_id, "td_status"/"progress")`；注册表降级时放弃清理（宁残留不猜）。
  账户从配置帧消失（reconcile 后不再在注册表里）时同样清掉。清理本身不产生新 WS 消息——
  webui-ws §2.2 是登记制且没有「删除镜像条目」的形状；网关状态/配置变化另有
  `process_status` / `process_config` 广播（前端据此把该网关的账户行判为离线/消失），
  确有条目被清时调用方再广播 `data_changed{scope:"td"}`（账户基线失效口径）让前端重拉。
- **`interface_type` 派生**：账户级帧的 `instance_id` 是账户 ID，本身不含接口类型，必须先用
  注册表解析出归属网关再派生（td-status §1）。后端只负责提供映射与透传（payload 原样广播，
  不改写 `ext`），派生点在前端解析层：用 `GET /api/td/accounts` 的 `account_id → gateway`
  派生（该端点即 td-status §1 所称的「查账户注册表」，契约 rest §2.9.9）；注册表未命中
  （账户已删 / 注册表降级）时回落配置镜像 `td_config`（唯一包含该账户的网关，契约
  webui-ws §2.2），两者都未命中才按已收到的 `ext` 原样使用，不猜。
- **账户注册表**（`apps/webui/td_account_registry.{h,cpp}`，契约 td-config §5 / rest §2.9.9）：
  `account_id → {gateway, account_name, enabled}` 的平台侧**投影**，`account_id` 全局唯一（跨网关，
  ADR 0045 / ADR 0056）。它同时是**账户显示名的服务端权威来源**（`account_name` 不进交易推送帧、
  不进交易库）；前端解析层在本端点 + `td_rtn_config` 配置镜像上建映射（配置镜像整值覆盖注册表，
  改名即时生效；契约 webui-ws §5 第 16 条）。
  - **内存优先 + platform.db 尽力持久化**（表 `td_account_registry`：`account_id` / `gateway` /
    `account_name` 三列，`account_name` 由加列迁移补上）：写失败只记 ERROR、不抛、不阻塞账户
    操作；启动加载失败则从空开始、随各网关配置回报重建（已知降级：最多少覆盖一个网关）。
    DB 恢复的旧行 `account_name` 为空串，前端回落 `account_id`。
  - **帧为权威，整组 reconcile**：`RTN_TD_CONFIG` 到达即按网关整组替换（先清该网关旧条目再
    重建），**只读通用层** `account_id` / `account_name` / `enabled`，不读 `ext`。帧 schema 异常（缺
    `accounts` 数组）只置「已收到过配置帧」标志、不 reconcile——用空集合 reconcile 会把该
    网关账户从 UI 抹掉。
  - **`enabled` 不持久化**（契约 rest §2.9.9 已知降级）：重启后从 DB 恢复的条目 `enabled`
    未知 → 回 `true`（不把账户误标为禁用），该网关配置帧到达后 reconcile 出真实值。
  - **`available` 判定**：收到过配置帧 **或** 启动加载恢复出条目即可用；两者皆否时
    `GET /api/td/accounts` 回 `available:false` + `reason:"no_gateway_snapshot"`——此时
    「无账户」不可信（与「确实没有账户」不可区分），前端不得当空列表。
  - **网关移除清理**：main 的 `RTN_PROCESS_CONFIG` handler 在全量进程配置帧的条目消失时调用
    `prune_gateways_not_in()`，只对 `dztd_*` 生效，**同时清 platform.db 该网关行**（否则重启
    后又被加载回来）；账户集合变化时广播 `data_changed{scope:"td"}`。
- **REST**（契约 rest §2.9.7/§2.9.9，`apps/webui/td_account_controller.{h,cpp}`）：
  - `GET /api/td/accounts`：账户注册表全集（**任意已认证用户**，不是 admin——与全部交易读端点
    权限一致）。账户配置页的**唯一账户列表来源**：跨网关账户全集 + 唯一性预检需要
    `account_id → gateway`，单网关的配置镜像拼不出来。
  - `POST` / `PUT /{account_id}` / `DELETE /{account_id}`（admin）：写
    `TD_REQ_MODIFY_CONFIG`（`ShmWriter::write_td_modify_config`），响应 `200 {"ok":true}`
    **只表示已写入事件通道**，生效以 `RTN_TD_CONFIG` 为准（成功推新值、失败推回滚旧值）。
  - **预检与机器码**（错误体 `{"error","code"}`，契约 rest §1 形状；`account_id` 字符集与
    `account_name` 的 trim/64 字节/控制字符/NFC 规则与 td 网关自检共用
    `libs/platform` 的 `platform::account_identity` 单一实现，长度上限按层各自判定）：
    - POST：admin(403 `admin_required`) → 网关是进程配置中的 `dztd_*`(400 `invalid_gateway`)
      → Running(409 `gateway_not_running`) → 通用层字段校验（id 长度/字符集/进程名冲突
      400 `invalid_account_id`；名称长度/控制字符 400 `invalid_account_name`）→
      注册表查重（**任何**网关含已禁用/离线）(409 `account_exists`；名称展平冲突
      409 `account_name_exists`)。
    - PUT/DELETE：admin(403 `admin_required`) → 注册表解析 `account_id → gateway`
      (404 `account_not_found`) → `dztd_*`(400 `invalid_gateway`) → Running(409
      `gateway_not_running`)。**顺序与 POST 不同是有意的**：PUT/DELETE 的 gateway 只能从注册表
      解析，契约 §2.9.7 的字面顺序在这两个方法上不可机械照搬。
    - **503 不属于 §2.9.7 的预检 code 族**：事件通道不可用 / 写帧失败时回通用失败体
      `{"error":"shm writer not available"|"shm write failed"}`、**不带 `code`**——那是"请求
      未被受理"（基础设施不可用），不是预检失败。
  - **写端点不改注册表**：删除/新增以 `RTN_TD_CONFIG` 到达为准（reconcile），否则网关拒绝时的
    回滚会让 UI 显示错误的账户集合。
- **会话控制（登录 / 登出）**（#409，契约 td-connection / ADR 0051）：
  `TdControlDomainService`（`apps/webui/td_control_domain_service.h`）承载 WS
  `td_connect`/`td_disconnect`；REST `POST /api/td/accounts/{account_id}/login|logout` 由
  `td_account_controller` 实现。两者共用 `apps/webui/td_session_guard.h` 的守卫（admin →
  账户注册表解析网关 → 目标网关 Running → 写通道可用），写 `TD_CONNECT`/`TD_DISCONNECT`
  （`ShmWriter::write_td_connect/write_td_disconnect`；`instance_id` = 网关名、payload
  `{"account_id": …}`）。无 RTN：结果经 `progress`（契约 progress 网关会话进度骨架）与
  `td_rtn_status` 体现，ack / HTTP 200 只表示已写入事件通道。登录失败不在同一次登录链内
  自动重试（#406）；#791 起自动登录排程在下一个登录时刻对失败态自动执行「先登出再登录」，
  柜台锁号三码（75 / 143 / 4060）命中则停止自动恢复、需人工处理（契约 td-connection）；
  前端恢复路径 = 先登出、再登录。失败原因持久化（`td-status.last_error`）见 #427。

### 交易账户改密（#931；契约 rest §2.9.18 / webui-ws §2.2/§5 第 21 条 / td-account-ops）

- **REST**：`POST /api/td/accounts/{account_id}/password` 落在 `apps/webui/td_data_controller.{h,cpp}`（`TdCtrl`）。预检顺序：admin(403 `admin_required`) → body 校验（400 `bad request`，无 code）→ `td domain` 装配(503) → 账户在线守卫（复用 `td_session_guard.h`：注册表降级 503、404 `account_not_found`、409 `gateway_not_running` / `account_offline`、写通道 503）→ 分配正整数 `request_id`（`TdDomainService::allocate_request_id()`）→ `ShmWriter::write_td_password_update_req` 写 `TD_PASSWORD_UPDATE_REQ`（失败 503 `shm write failed`）。预检失败不写帧；200 `{"ok":true,"request_id":N}` 只表示已写入事件通道、不等待柜台结果。body 字段：`password_type` `"U"`/`"A"`、`old_password`/`new_password` 非空且 ≤ 40 字节、`"A"` 时 `currency_id` 非空且 ≤ 3 字节（`"U"` 忽略并写空串）；**不套用 WebUI 用户口令的 12 位策略**；暂停交易不阻止改密。日志/响应不含密码。
- **WS**：`TdDomainService::register_handlers` 以 `register_json<DzPasswordUpdateRsp>(DZ_FRAME_TD_PASSWORD_UPDATE_RSP, false, ...)` 接收并 `on_password_update_rsp` 经 `WsBroadcaster::broadcast("td_password_update_rsp", "", json(rsp))` 广播；帧转发、非镜像域、不进 `snapshot`/`td_recent`/`data_changed`、不按在线账户过滤、不含任何密码字段。
- **前端**：交易账户行共享「更多」菜单（`components/shared/MoreMenu.vue`，行内入口 `TdInterfaceCard.vue` 的 `td-more-<account_id>`）→「修改密码」弹窗（`components/trading/TdAccountPasswordDialog.vue`）：仅 admin 且网关 Running、账户 Ready 可用并给不可用原因（暂停交易不阻止）；弹窗切换交易登录密码/资金密码，字段旧/新/确认新密码（`type=password`、label 配对）与资金密码币种（默认 `CNY` 可编辑）、提交前二次确认与影响提示、提交中禁用、成功清空敏感字段并显示常驻结果、失败 `error_msg` 优先并在缺失时用含错误码的中文兜底、10 秒未确认只显示未确认且不自动重试；`composables/tdPasswordUpdate.ts` 按 `request_id` 匹配 `td_password_update_rsp`（`request_id=0`/未匹配/重复/迟到不修改 pending/终态；支持 WS 早于 HTTP 响应到达的早到暂存），`notify_ui` 永不清 pending；密码永不回显、不保存、不进日志/通知/WS/REST/本地存储。类型与入口：`api/td.ts` 的 `changeAccountPassword`、`types/api.ts` 的 `TdChangeAccountPasswordBody`/`TdChangeAccountPasswordResponse`、schema `TdPasswordUpdateRsp` 生成物、`types/ws.ts` 的 `WsDataByType['td_password_update_rsp']`；预检 `code`（含 `account_offline`）中文映射在 `composables/tdAccountErrors.ts`。
- **测试**：`td_password_controller_test`（admin/字段校验/预检顺序/request_id 与帧 payload/不写帧/无密码泄漏）、`td_domain_service_test`（`td_password_update_rsp` 广播与不入补环/不改镜像）、`shm_writer_test`（帧写入与未就绪）、前端 Vitest 覆盖菜单键盘/弹窗/WS 关联/超时/无 12 位规则/敏感字段不落盘。

### 交易账户出入金（#932 / #933；契约 rest §2.9.19 / §2.9.20 / webui-ws §2.2/§5 第 22 条 / td-account-ops）

- **REST**：`POST /api/td/accounts/{account_id}/transfer` 落在 `apps/webui/td_data_controller.{h,cpp}`（`TdCtrl`）。预检顺序：admin(403 `admin_required`) → body 校验（400 `bad request`，无 code）→ `td domain` 装配(503) → 账户在线守卫（复用 `td_session_guard.h`：注册表降级 503、404 `account_not_found`、409 `gateway_not_running` / `account_offline`、写通道 503）→ 分配正整数 `request_id`（`TdDomainService::allocate_request_id()`）→ `ShmWriter::write_td_transfer_req` 写 `TD_TRANSFER_REQ`（失败 503 `shm write failed`）。预检失败不写帧；200 `{"ok":true,"request_id":N}` 只表示已写入事件通道、不等待柜台/银行结果。body 字段：`direction` `"in"`/`"out"`（→ `trade_code` `"202001"`/`"202002"`）、`amount` 有限且 > 0、最多两位小数、`bank_id` 非空且 ≤ 3 字节、`bank_account`/`bank_password`/`future_password` 非空且 ≤ 40 字节、`currency_id` 缺省 `CNY` 且给出时非空 ≤ 3 字节、`cust_type` 0/1 缺省 0；**暂停交易不阻止出入金**；日志/响应不含密码。
- **WS**：`TdDomainService::register_handlers` 分别注册 `DZ_FRAME_TD_TRANSFER_RSP` / `DZ_FRAME_TD_TRANSFER_RTN`（`DzTransferRsp`），经 `WsBroadcaster::broadcast` 原样转发 `td_transfer_rsp` / `td_transfer_rtn`；帧转发、非镜像域、不进 `snapshot`/`td_recent`/`data_changed`、不按在线账户过滤、不含 `bank_balance` 与任何密码字段。
- **前端**：交易账户行共享「更多」菜单（`components/shared/MoreMenu.vue`，行内入口 `TdInterfaceCard.vue`）→「出入金」弹窗（`components/trading/TdAccountTransferDialog.vue`）：仅 admin 且网关 Running、账户 Ready 可用并给不可用原因（暂停交易不阻止）；顶部切换「入金 / 出金 / 当日流水」三块（默认入金，中性选中态；选「当日流水」显示流水面板，重新打开弹窗回到入金），字段金额/银行代码/银行账号/银行密码/资金密码/币种（默认 `CNY` 可编辑）/客户类型（个人默认/机构），基本校验（必填、金额 > 0 且最多两位小数）不校验可取上限/柜台规则，提交前二次确认摘要，提交中禁用，常驻等待态（不把 HTTP 200 当到账），RSP 失败立即失败、RTN 更新成功/失败/被冲正终态，30 秒未确认只显示「结果未确认，请到转账流水/资金面板核对」且不自动重试/不自动关闭，迟到匹配 RTN 仍可更新当前弹窗终态；`composables/tdTransfer.ts` 按 `account_id + request_id` 关联 `td_transfer_rsp`/`td_transfer_rtn`（`request_id=0`/未匹配/重复/迟到不误改终态，支持 WS 早于 HTTP 响应到达的早到暂存）；`notify_ui` 永不清 pending；非敏感字段（银行代码、银行账号、币种、客户类型）按当前用户 + 账户写 localStorage 用户隔离键（如 `dztrader:td-transfer-bank:v1:<user_id>`），重开回填、切换账户不串数据；银行密码/资金密码永不回显、不保存、不进日志/通知/WS/REST，成功提交或关闭清空。**「当日流水」tab（#933）**：新子组件 `TdTransferSerialTab.vue`（`accountId` + 可选账户名 props，自身管理状态，不注册 WS）——切到该 tab 加载 `tdApi.getTransfers({ accounts: [accountId] })`（`date` 缺省 = 服务端当前交易日），提供手动「刷新」；请求代次守卫；加载中 / 空（无流水）/ 失败（含重试）/ 降级（`available:false`，复用统一降级文案）**互斥展示**，不用 0 冒充无数据；列 = 时间（`formatTdTime`，`-1` 显示 —）、方向（入金/出金/未知）、金额（`formatTdMoney`）、状态（有效/已冲正/未确认/未知）、银行账号（`ext.bank_account`）、平台流水号（`ext.plate_serial`）、银行流水号（`ext.bank_serial`）、期货流水号（`ext.future_serial`）、错误信息（`ext.error_msg`，空显示 —）；方向 / 状态中文映射与纯函数放 `composables/tdTransferSerialView.ts`；不新增一级导航 / 路由 / 仪表盘面板，不改变入金 / 出金提交与结果行为。类型与入口：`api/td.ts` 的出入金与 `getTransfers` 调用、`types/api.ts` 的 body/response 与 `TdTransfersResponse`（`available:true` 信封 + `available:false` 降级联合）、`types/ws.ts` 的 `WsDataByType['td_transfer_rsp' | 'td_transfer_rtn']`；预检 `code` 中文映射复用 `composables/tdAccountErrors.ts`。
- **测试**：`td_transfer_controller_test`（admin/字段校验/预检顺序/request_id 与帧 payload/不写帧/无密码泄漏）、`td_domain_service_test`（`td_transfer_rsp`/`td_transfer_rtn` 广播与不入补环/不改镜像）、`shm_writer_test`（帧写入与未就绪）、`td_transfers_query_test`（排序 / 锚点 / 同秒并列 / 跨账户 / 分页 / 游标作用域 / 非法参数 / accounts 过滤含已删除 / 降级五码 / `ext` 容错与密码键过滤 / 不返回内部列）、`td_data_controller_test` 增 `GET /api/td/transfers` handler 用例（直调 handler：200 信封与行 / 参数非法 400 / 游标作用域 / 库缺与未装配降级 / 日期缺省递推 / 已删除账户；鉴权由 `main.cpp` 全局 JWT advice 承担，无单测）；前端 Vitest（`TdTransferSerialTab.spec.ts` 与 `tdTransferSerialView` 用例：加载 / 空 / 失败重试 / 降级 / 刷新 / 列渲染 / -1 时间 / 未知枚举，及弹窗三项切换、默认入金、不新增 WS 订阅、既有提交与结果行为不变）、既有 Vitest 覆盖菜单/弹窗/二次确认/WS 关联/30 秒未确认与迟到更新/敏感字段不落盘；#935 更新 `td_history_query_test`（真库五表并集含 `transfer_serials`）与前端 `TransfersTab.spec.ts` / `tdTransfersListStore.spec.ts` / `TradingDataView.spec.ts`（TAB_DEFS 第 6 项、筛选重置游标、分页、导出、WS 未注册）。

### 银行余额查询（#934；契约 rest §2.9.21 / webui-ws §2.2/§5 第 23 条 / td-account-ops）

- **REST**：`POST /api/td/accounts/{account_id}/bank-balance` 落在 `apps/webui/td_data_controller.{h,cpp}`（`TdCtrl`）。预检顺序：admin(403 `admin_required`) → body 校验（400 `bad request`，无 code）→ `td domain` 装配(503) → 账户在线守卫（复用 `td_session_guard.h`：注册表降级 503、404 `account_not_found`、409 `gateway_not_running` / `account_offline`、写通道 503）→ 每账户单在途（已有在途 409 `bank_balance_busy`，body `{"error":"bank balance query in progress","code":"bank_balance_busy"}`）→ 分配正整数 `request_id`（`TdDomainService::allocate_request_id()`）→ `TdDomainService::begin_bank_balance_query` 登记在途（10 秒超时调度，`main.cpp` 注入 IO 线程调度器、测试注入假调度器）→ `ShmWriter::write_td_bank_balance_req` 写 `TD_BANK_BALANCE_REQ`（失败 503 `shm write failed` 并经 `TdDomainService::abandon_bank_balance_query` 释放占用）。预检失败不写帧；200 `{"ok":true,"request_id":N}` 只表示已写入事件通道、不等待柜台结果。body 字段：`bank_id` 非空且 ≤ 3 字节、`bank_account`/`bank_password`/`future_password` 非空且 ≤ 40 字节、`currency_id` 缺省 `CNY` 且给出时非空 ≤ 3 字节、`cust_type` 0/1 缺省 0，无金额/方向字段；`account_id` 以路径为准；**暂停交易不阻止银行余额查询**；日志/响应不含密码，结果不落库、不进消息中心、不触发资金刷新。
- **WS**：`TdDomainService::register_handlers` 注册 `DZ_FRAME_TD_BANK_BALANCE_RSP`（`DzBankBalanceRsp`）→ `on_bank_balance_rsp` 清理在途并经 `WsBroadcaster::broadcast("td_bank_balance_rsp", "", json(rsp))` 原样转发；帧转发、非镜像域、不进 `snapshot`/`td_recent`/`data_changed`、不按在线账户过滤、不含任何密码字段；10 秒超时只清在途、不写帧（前端显示未确认）。
- **前端**：入口在 `components/trading/TdAccountTransferDialog.vue` 的入金 / 出金表单内「查询银行余额」按钮（不新增独立 tab / 页面 / 路由 / 面板 / 持久化）；用当前表单银行字段发起，查询中禁用并显示状态，成功展示银行可用金额、银行可取金额与查询时间，失败优先 `error_msg`、空时带 `error_id` 的中文兜底，10 秒未确认只显示未确认且不自动重试，字段变化清空旧结果；`composables/tdBankBalance.ts` 按 `account_id + request_id` 关联 `td_bank_balance_rsp`（`request_id=0`/未匹配/重复/迟到不误改当前状态，支持 WS 早于 HTTP 响应到达的早到暂存）；密码永不回显、不保存、不进日志/通知/WS/REST/本地存储，非敏感银行字段沿用现有用户隔离键。类型与入口：`api/td.ts` 的 `queryBankBalance`、`types/api.ts` 的 `TdBankBalanceBody`/`TdBankBalanceResponse`、schema `TdBankBalanceRsp` 生成物、`types/ws.ts` 的 `WsDataByType['td_bank_balance_rsp']`；预检 `code`（含 `bank_balance_busy`）中文映射在 `composables/tdAccountErrors.ts`。
- **测试**：`td_bank_balance_controller_test`（admin/字段校验/预检顺序/409 `bank_balance_busy`/request_id 与帧 payload/不写帧/`request_id=0` 不释放、匹配与超时释放占用/写失败释放占用/无密码泄漏）、`td_domain_service_test`（`td_bank_balance_rsp` 广播成功/失败 payload、`request_id=0` 原样转发且不清在途、匹配清理在途、10 秒超时、不入补环/不改镜像）、`shm_writer_test`（`DZ_FRAME_TD_BANK_BALANCE_REQ` 写入与未就绪）、前端 Vitest（`TdAccountTransferDialog` 余额按钮与 `tdBankBalance` 用例：两表单按钮、查询中禁用、成功/失败/未确认、字段变化清空、`request_id=0`/未知/重复/迟到、密码不落盘、无障碍）。

## 交易接口进程生命周期（#438/#440，ADR 0053 / 契约 rest §2.10）

交易账户页的一级对象是**交易接口**（td 网关进程，`dztd_*`）：进程可零账户存在与运行，账户是接口内部配置项（契约 td-config §6）；接口的添加 / 启动 / 停止 / 移除由页面显式管理，与行情源页同构。**不新增列表端点**——卡片列表从 WS `process_config` / `process_status` 的 `dztd_*` 条目派生（契约 rest §4）。无帧协议变更：全部动作复用 `REQUEST_PROCESS_CONTROL{Start|Stop|Remove}`（契约 process），master 侧动态注册 / Remove 均为现成能力。

| 端点 | 权限 | 语义与生效信号 |
|---|---|---|
| `GET /api/td/gateways/available` | 任意已认证用户 | 扫描 App Root 的 `dztd_*` exe，叠加进程配置镜像（`added`）与进程状态（`running`）；`display_name` 取镜像配置值、未注册回退进程名；按 `name` 升序 |
| `POST /api/td/gateways/{name}/start` | admin | 添加/启动（body 可选 `display_name`）→ `REQUEST_PROCESS_CONTROL{Start}`；生效 = WS `process_config` + `process_status` |
| `POST /api/td/gateways/{name}/stop` | admin | 瞬时停止，不是持久期望态 → `{Stop}`；生效 = WS `process_status` |
| `DELETE /api/td/gateways/{name}` | admin | 停止进程 + 删除进程配置条目（`dztraderd.json` 的 `td.<name>` 段）→ `{Remove}`；生效 = `process_config` 条目消失（移除完成的权威信号） |

- **实现**：`apps/webui/td_gateway_controller.{h,cpp}`（`main.cpp` 注册）。与行情源控制器共用同一条写帧调用（`ShmWriter::write_process_control`）与 Start 配置 patch 规则（`controller_base.h` 的 `process_start_config_patch`：`display_name` 非空才下发），不复制第二套实现；`dztd_` 前缀谓词与 `td_session_guard.h` 的 `is_td_gateway_name` 单一实现。
- **Start 动态注册**（契约 process）：目标未注册时 master 实时扫描 App Root，命中网关 exe 才注册（registry + 写 `dztraderd.json` 对应段 + store 镜像），随后应用 `display_name` patch 并启动；已 Running 时幂等回 `StartSucceeded`；spawn 失败推 `Crashed` 但保留配置。添加交易接口因此不需要重启 master。
- **移除是持久下线**：`Remove` 删除进程配置条目（`dztraderd.json` 的 td 段）——master 重启时按配置无差别拉起，条目已删即不再拉起。「停止但保留」不存在：`stop` 是瞬时态，未运行时由页面「启动进程」恢复，不得以删除重加代替恢复。
- **移除 guard**（唯一权威在服务端）：该网关在账户注册表里仍有任意账户（含禁用 / 离线）→ 409 `{"error":"gateway has accounts","code":"gateway_has_accounts"}`，必须先删空账户；注册表降级（`available:false`，无法确认是否为空）→ 503 `{"error":"account registry unavailable"}`（不带 `code`），**不得在无法确认时移除接口**。理由：账户配置持久化在接口自身文件（契约 td-config §6），带账户移除会让账户在重新添加时复活，且期间出现 `account_id` 全局唯一校验窗口（ADR 0045）。
- **错误码**：`admin_required`(403) / `invalid_gateway`(400，含未注册且 App Root 扫不到同名 exe) / `gateway_not_found`(404，`stop` / `DELETE` 对未注册目标；Remove 不幂等) / `gateway_has_accounts`(409) / 写通道不可用 503（不带 `code`，同 §2.9.7）。响应 `200 {"ok":true}` **只表示已写入事件通道**，成败以 WS 帧为准。
- **账户写入前置不变**：`POST/PUT/DELETE /api/td/accounts*` 仍要求目标网关已注册且 Running（契约 rest §2.9.7）。接口非 Running（启动中 / 崩溃重启窗口 / 重启耗尽 / spawn 失败 / 关机中）时账户写操作禁用并给出原因，页面提供「启动进程」恢复；接口可零账户存在与运行。
- **测试**：端点 / 预检顺序 / guard / available 扫描单测在 `apps/webui/tests/td_gateway_controller_test.cpp`；跨进程 E2E 在 `apps/master/tests/smoke/smoke_test.cpp` 的 `SmokeTdLifecycleTest`（动态 start → `process_config` 条目 + Running → 加账户 `RTN_TD_CONFIG` 与注册表可见 → 带账户 DELETE 回 409 → 删账户 → DELETE 移除 → master 重启不再拉起）。
- **已知边界**：移除 guard 基于注册表**投影**判定，预检通过与 `Remove` 下发之间的并发 `AddAccount` 仍可能让账户复活（契约 rest §2.10「投影窗口」，ADR 0045 同源已知限制）；接口有账户且 exe 丢失时无法从 UI 删除（需修复部署或手工改配置）。

## 策略管理（#1006 / #1007，契约 rest §2.14 / webui-ws §2.2 / §2.3）

策略页数据源为 `process_config` / `process_status` 镜像（不新建真相源）；策略判据唯一为条目 `category=="strategy"`（`platform::is_strategy_process_config`）。列表与状态对登录用户开放，写操作与内容读取仅 admin。

**策略列表镜像投影（#1229 / ADR 0096；实现票 #1234）**：`GET /api/strategies` 是 `process_config` / `process_status` 镜像的 REST 投影；前端策略列表以镜像到达即视为对应数据就绪（配置 / 状态镜像到达即可渲染），并清除与之矛盾的旧 REST 错误——一次列表请求失败不得遮住已恢复的镜像数据；重连后仍补拉一次 `GET /api/strategies` 作刷新与无 WS 兜底，策略卡片错误态提供「重试」；镜像与 REST 字段口径不变。

| 端点 | 权限 | 语义 |
|---|---|---|
| `GET /api/strategies` | 任意已认证 | 返回全部策略条目（含 `enabled=false`）的元数据 + 实时状态（`state`/`pid`/`restart_pending`/`message`），按 `name` 升序；200 `{"items":[...]}`；策略条目不输出 `display_name` |
| `POST /api/strategies` | admin | 预检顺序：403 `admin_required` → 400 `invalid_json` → 400 `invalid_body` → `platform::validate_strategy_register_entry` 400（`invalid_strategy_id` / `invalid_strategy_entry` / `entry_not_executable` / `md_source_not_registered` / `python_not_executable`）→ 镜像重名 409 `strategy_exists` → 写通道未就绪 503（无 `code`）→ 分配 `request_id` 写 `REQUEST_STRATEGY_REGISTER` 失败 503 `shm write failed`（无 `code`，取消 pending）→ 202 `{"request_id":<int>}`（**仅表示已写事件通道**） |
| `PATCH /api/strategies/{id}` | admin | 预检顺序：403 → 404 `strategy_not_found` → 400 `invalid_json` / `invalid_body` → 不可改字段 `name`/`exe`/`kind`/`enabled`/`category`/`display_name` 400 `immutable_field` → 503（无 `code`）→ 写 `SET_PROCESS_CONFIG`（其余格式/业务校验由 master 执行）→ 200 `{"ok":true}`（仅表示已写通道，生效信号 = WS `process_config` 全量） |
| `POST /api/strategies/{id}/start` | admin | 403 → 404 `strategy_not_found` → 503（无 `code`）→ 写 `REQUEST_PROCESS_CONTROL{Start,target=策略 ID}` → 200 `{"ok":true}`（仅写通道；受理即 `enabled=true` 并持久化，结果经 `RTN_PROCESS_CONFIG` / `RTN_PROCESS_STATUS` → WS `process_status`） |
| `POST /api/strategies/{id}/stop` | admin | 同上（`Stop`）；受理即 `enabled=false` 并持久化 |
| `DELETE /api/strategies/{id}` | admin | 同上（`Remove`）；停止运行中进程并只删配置条目（不删磁盘文件），条目从 WS `process_config` 消失为完成权威信号 |

- **注册结果 WS**：`RTN_STRATEGY_REGISTER` 经 `apps/webui/strategy_domain_service.{h,cpp}` 按 `request_id` 关联发起 `POST /api/strategies` 的用户，由 `WsController::send_to_user` 定向发 `strategy_register_result {request_id, ok, code?, error?}`（发给该用户全部已连接 WS，同用户多连接都收到；不广播、不写镜像、不进 `snapshot`）；`ok=true` 时 `code`/`error` 缺失，成功后的配置/状态刷新由先到的 `process_config` / `process_status` 全量推送完成；`ok=false` 的 `code` 取契约 process 失败码（含 `config_persist_failed`）。
- **镜像预检保守偏差**：dzweb 的 `POST` 预检以镜像中名称以 `dzmd_` 开头的非策略条目判定 `md_source` 已注册；权威校验在 master（`strategy_entry_context()`），非 `dzmd_` 前缀的自定义行情源名会在预检被拒（已知保守偏差，见 #1006 issue 评论）。
- **实现**：`apps/webui/strategy_controller.{h,cpp}`（list/create/patch/dispatch_process_control；`is_strategy_target` 限定策略类别、`strategy_status_state` 统一缺省 `Stopped`）；`apps/webui/strategy_domain_service.{h,cpp}`（request_id→user_id 映射）；`apps/webui/shm_writer.{h,cpp}`（`write_strategy_register_req` / `write_process_control` / `write_set_process_config`）；`apps/webui/main.cpp` 注册 `RTN_STRATEGY_REGISTER` 帧路由（`on_rtn_strategy_register`）。前端：`stores/strategies.ts` 镜像与 pending 结算（仅匹配 `request_id` 的 WS 结果清除 pending；PATCH 200 显示「已提交，等待配置生效」）、`views/StrategyView.vue`（列表/添加/编辑元数据/启停/移除，非管理员只读）、`views/DashboardView.vue`（#1007：策略面板只展示 `enabled=true` 条目、只读、显示崩溃原因、双击/Enter 打开控制台入口，移除演示数据与 `strategyNames`）、`composables/wsHandlers.ts` 注册 `strategy_register_result`。
- **策略 ID 派生与添加 / 编辑表单（设计定稿）**：策略 ID 与 `kind` 由入口 `exe` 文件名派生（规则见契约 process `DZ_FRAME_REQUEST_STRATEGY_REGISTER`；`.py` 大小写不敏感 → python，其余 native），`dztraderd.json` 的 `strategy` 数组与 `POST /api/strategies` / `REQUEST_STRATEGY_REGISTER.strategy` 均不再接受 `name` / `kind`（出现即 `invalid_strategy_entry`）；旧配置出现这两个字段即拒绝加载，不留兼容层。表单无策略 ID / 类型输入（编辑弹窗只读展示派生策略 ID 与类型展示值，见下「列名与类型展示标签」）；`strategyIdFromExe.ts` 预填实现退役。Python 解释器仅 `.py` 显示；行情源为已注册 `dzmd_*` 下拉（运行中 / 未运行状态、未运行可选并警告、编辑保留未注册旧值并警告）；重启策略为标准控件（复选框「崩溃后自动重启」（默认关）+ 最大重启次数（开启时 ≥1，默认 3）+ 退避基数秒（默认 5），提交显式三字段）；`args` / `env` 保持 JSON 文本域。
- **手工单策略 ID 校验与大小写规范化（#1309 已落地，ADR 0100，契约 rest §2.9.12）**：实现落点为 `apps/webui/td_data_controller.cpp` 的 `parse_place_order_body` / `TdCtrl::place_order`（测试 `apps/webui/tests/td_place_order_controller_test.cpp`；已注册策略播种 helper 在 `apps/webui/tests/td_write_endpoint_fixture.h`）；前端规则镜像在 `apps/webui/frontend/src/composables/strategyIdRule.ts`（`orderTicket.ts` 校验 / 规范化 / 未匹配提示 / `invalid_strategy_id` 错误映射，`OrderTicketPanel.vue` 注册集合接入与 `data-test="order-ticket-strategy-notice"` 提示行；测试 `orderTicket.spec.ts` / `OrderTicketPanel.spec.ts`）；`POST /api/td/orders` 的 `strategy_id` 选填——字段缺省 → `/manual`；显式空串 → `/external`（仅作 #787 之前落库、无归属字段的历史空归属行改价重报透传，不来自下单板；下单板空值归一为 `/manual`）。非空手输值只允许 `/manual` 作为保留值；拒绝 `/external`、`/sync` 及其他任何 `/` 开头的值。非保留值必须通过策略 ID 命名规则（与注册同源：1–63 字节 ASCII 字母/数字/`_`/`-`/`.`，`.` 分段且段首尾字母数字、禁止连续 `..` / 首尾 `.`、禁止 Windows 设备名首段、禁止系统保留进程名/前缀；`stg.` 开头按普通合法策略 ID 处理）；前端按同一规则即时提示，后端作为权威拒绝非法值（400 `invalid_strategy_id`）。合法非保留值先按 ASCII 小写（仅 A–Z 折叠）在已注册策略集合中查找：唯一命中则以注册表规范 ID 写入订单请求/帧/落库/回报；未命中且语法合法则允许原样归属，并在下单板显示「未匹配到已注册策略，将按原样归属」；不得因大小写命中接受非法字符。唯一性查重（配置加载/注册/REST 预检/落盘匹配）继续按 ASCII 小写不敏感；运行态查询、帧 `instance_id`、SDK 回报过滤继续精确字节比较；历史行不回改、不提供历史候选。改价重报沿用原委托归属：历史 `/external` 行（含 #787 之前的显式空串行）以显式空串携带、服务端归一为 `/external`，`/manual` 原样发送，不发送字面 `/external`（`apps/webui/frontend/src/composables/orderReprice.ts` 的 `toRepriceOrderBody`；测试 `orderReprice.spec.ts` / `CancelOrderDialog.reprice.spec.ts`）。
- **列名与类型展示标签（#1306 已落地，ADR 0100，契约 rest §4）**：仪表盘委托表「来源」、交易数据页委托/成交「策略」、撤单对话框「策略」、导出表头与下单板字段统一改为「策略ID」；策略页名称列与编辑弹窗的只读策略 ID 字段同为「策略ID」；策略类型列与编辑弹窗只读类型展示 `native` →「二进制可执行文件」、`python` →「Python 脚本」（API / 数据库字段名仍为 strategy_id / native / python，列 key 仍为 `source` / `strategy`，已持久化的列顺序 / 显隐 / 列宽不迁移）；通知抽屉中表示通知进程的「来源」保留原语义不改；导出 CSV/TSV 表头直接取列元数据 `label`（`tableExport.ts` 不写第二份中文表头）。下单板默认 / 重新打开 / 空值提交均发 `/manual`；候选只列运行中策略 ID，不提供历史策略候选；允许手输任意合法策略 ID（含未注册 / 未运行）并在输入时即时提示。
- **测试**：`apps/webui/tests/strategy_controller_test.cpp`（策略列表排序与字段过滤、注册 202/预检/409/写帧失败、PATCH 不可改字段、start/stop/remove 权限与 503 两态）；前端 Vitest（`StrategyView.spec.ts`、`wsHandlersStrategyRegister.spec.ts`、`strategies.spec.ts`、`DashboardView.spec.ts`；#1306 标签字面量：`StrategyView.spec.ts` 类型展示值与名称列、`OrdersTab.spec.ts` / `TradesTab.spec.ts` 表头 / 列设置 / CSV / TSV 导出、`DashboardView.spec.ts` 委托列标签与列宽 oracle、`OrderTicketPanel.spec.ts` 字段标签、`CancelOrderDialog.spec.ts` 信息项标签）。

## 策略文件、日志与简介只读、配置在线编辑（#1008 / #1009，契约 rest §2.14）

策略页为管理员提供源码 / 配置（可在线编辑）/ 简介 / 日志四个查看入口（非管理员不渲染入口，服务端仍按 admin 校验回 403 `admin_required`）；不做实时 tail，主进程转发的策略标准输出 / 错误仍留在主进程日志作为兜底。

**现状（#1313 已落地；ADR 0099）**：旧 520px「查看内容」只读 `Modal`（`StrategyContentViewer.vue` 的四标签界面）已随 #1313 退役并删除，由下节「策略文件工作区」取代（策略页管理员行操作「查看内容」改为打开工作区浮窗）；旧 `?kind=` / `/logs` 端点保留并在工作区中映射为固定快捷入口（同一实现），新增 `/file/stat`、`/file/download`、`/logs/download` 变体；`PUT /config` 保存端点与 `components/strategy/StrategyConfigEditor.vue` 保留，并已随 #1314 接入工作区文本编辑（配置目标与工作区 `PUT .../files/content` 共用保存核心）。下方旧端点、常量与配置在线编辑实现事实保留（已按 #1313 更新：`/file` 二进制 400 `not_text_file`、`/logs/content` 尾部 256 KiB 行对齐并附 `offset/length/size`）。

| 端点 | 权限 | 语义 |
|---|---|---|
| `GET /api/strategies/{id}/file?kind=entry_source\|config\|readme` | admin | 只读登记路径：`exe` / `config_path` / `readme_path`（相对路径按 `work_dir` 解析，缺 `work_dir` 用 `exe` 父目录）；200 `{"content","truncated","etag"?}`，`kind=config` 带 etag（mtime+size+内容派生）；单次 1 MiB，非 config 超限截断 `truncated:true`（UTF-8 边界对齐），config 超限 413 `config_too_large` 不截断；二进制（含 native exe）→ 400 `not_text_file` |
| `GET /api/strategies/{id}/file/stat?kind=entry_source\|config\|readme` | admin | 登记文件元数据（与工作区 `stat` 同形 entry；文本附 `etag` / `encoding` / `line_ending`；根外快捷入口不返回绝对路径） |
| `GET /api/strategies/{id}/file/download?kind=entry_source\|config\|readme` | admin | 登记文件原始字节流式下载（与工作区 download 同头与单段 `Range` 语义；缺失 404 `file_not_found`） |
| `PUT /api/strategies/{id}/config` | admin | 受控保存策略配置：body `{"content","etag"}`；可编辑条件（仅 `enabled=false && state=Stopped` 或 `state=Crashed && restart_pending=false`）+ etag 乐观并发 + 大小/格式/语法校验通过后原子写（同目录临时文件 + rename），200 `{"ok":true,"etag":<新 etag>}` |
| `GET /api/strategies/{id}/logs` | admin | 列出登记 `logs_dir` 下 `*.log` 普通文件（`symlink_status` 排除符号链接），按 `name` 升序，200 `{"items":[{"name","size","mtime"}]}`（mtime 与 `/api/logs/files` 同口径） |
| `GET /api/strategies/{id}/logs/content?name=<file>` | admin | 读取指定 `*.log` 尾部约 256 KiB（按行对齐）：200 `{"content","truncated","offset","length","size"}`；`name` 非 `*.log` / 含分隔符 / `.` / `..` → 400 `invalid_log_name`；缺失 404 `log_not_found` |
| `GET /api/strategies/{id}/logs/download?name=<file>` | admin | 日志原始字节流式下载（与工作区 download 同头与单段 `Range` 语义；缺失 404 `log_not_found`） |

- **配置在线编辑**（#1009）：预检顺序为 admin 403 `admin_required` → 策略目标 404 `strategy_not_found` → body 400 `invalid_json` / `invalid_body`（对象且 `content` / `etag` 均为 string）→ 未登记 404 `file_not_registered` / 路径禁止 403 `file_forbidden` → 读取既有配置（>1 MiB 413 `config_too_large`、不可读 404 `file_not_found`）→ 可编辑条件 409（`restart_pending=true` 优先回 `restart_pending`；其余不可编辑——`state ∈ {Starting,Running,Stopping}` 或 `enabled=true && state=Stopped`——回 `strategy_running`）→ etag 不匹配 409 `etag_mismatch` → 新内容校验（>1 MiB 413 `config_too_large` → 扩展名 400 `unsupported_config_format` → 语法 400 `invalid_config_syntax`，能定位时附 1 起始 `line` / `column` 与可读 `error` 文本）→ 原子写。可编辑判定用进程镜像权威字段（`enabled`、`state`、`restart_pending`，缺状态条目按 `Stopped`）；任何校验失败都不落盘。格式：`.json`（nlohmann-json）、`.toml`（toml11）、`.ini`（内置轻量语法校验）、`.yaml` / `.yml`（`yaml-cpp`，Conan 依赖 `yaml-cpp/0.9.0`）、`.txt`（严格 UTF-8 + 拒绝 NUL 与非文本 C0 控制字节）；`.xml` 与未知 / 无扩展名拒绝。写盘复用 SDK 公共头 `dztrader/io/atomic_file.h` 的 `save_text_atomic`（ADR 0077：同目录临时文件 + 三步流状态检查 + rename，不创建父目录、不做 fsync）；写盘 IO 失败或写后读回 etag 失败均回 500 `{"error":"config write failed"}`（无 code；前者旧文件保持原样，后者新内容已落盘）；新 etag 在写后读回并用 `derive_strategy_file_etag`（mtime+size+内容 FNV-1a）派生，与后续 GET 同口径。`apps/webui/main.cpp` 将 drogon `client_max_body_size` 调到 4 MiB（默认 1 MiB），使 1 MiB 内容 + JSON 转义开销可进入 handler 并由其返回带 `code` 的 413，而不是被传输层 413 拦截。实现集中在 `apps/webui/strategy_config.{h,cpp}`（校验器 / 可编辑判定 / 原子写委托共享原语）与 `apps/webui/strategy_controller.cpp`。
- **实现**：`apps/webui/strategy_controller.{h,cpp}` + `apps/webui/strategy_files.{h,cpp}`（读取 / 未登记与禁止判定 / 1 MiB 与截断 / etag 派生集中于此，读取 / etag / 路径边界同时供 #1009 保存复用）；路径规范化、`..` 与禁止目标判定复用 `libs/platform/include/dztrader/platform/strategy_register.h` 的单一实现（`normalize_strategy_path` / `path_within` / `validate_strategy_path_field` / `is_system_config_path`），日志 mtime 格式化与 `LogService` 共用。预检顺序：`/file` 与 `/logs` 为 admin 403 `admin_required` → 策略目标 404 `strategy_not_found` → `kind` 400 `invalid_file_kind` / `logs_dir` 未登记 404 `file_not_registered` → 路径禁止 403 `file_forbidden` → 不存在 404 `file_not_found`；`/logs/content` 为 admin 403 → 策略目标 404 → `logs_dir` 未登记 404 `file_not_registered` → `name` 400 `invalid_log_name` → `logs_dir` 禁止 403 → 目标越界 / 系统配置 403 → 不存在 404 `log_not_found`。
- **路径边界**：只接受策略条目登记的路径（前端只传策略 ID 与 kind，不传路径）；登记原始串含 `..` 成分 → 403；规范化（解析符号链接，含悬空链接链）后落在系统配置目录 `dztraderd.json` / `webui.json` / `paths::configs()` 内 → 403（即使旧配置已登记或缺文件）；`config` / `readme` / 日志目标指向入口文件本身 → 403；日志目标规范化后越出 `logs_dir`（含符号链接逃逸）→ 403。安全读取用 `open`+`fstat`（Windows `_wopen`+`_fstat64`）确认已打开句柄是普通文件且 POSIX 的 dev/ino 与打开前一致（目标未被替换）。
- **前端**：`StrategyView.vue` 管理员行操作「查看内容」改为打开策略文件工作区浮窗（`openStrategyFileWorkspace(item.name)`；旧 `StrategyContentViewer.vue` 已随 #1313 删除，不保留第二套可编辑 UI）。`StrategyConfigEditor.vue`（懒加载 CodeMirror 6 编辑器，语言包经 `strategyFileLanguages.ts` 动态加载、未知类型 plaintext）已随 #1314 接入工作区文本编辑：配置保存校验（可编辑条件 / etag / 语法错误展示 / `PUT /config` 调用）与工作区保存错误映射（`components/strategy/strategyFileText.ts` 的 `strategyFileSaveErrorText`）分别在各自模块；`strategyErrors.ts` 继续服务策略页/控制台既有文案（共享码文案待后续收敛），SafeMarkdown 渲染沿用 `SafeMarkdown.vue`。
- **测试**：`apps/webui/tests/strategy_controller_test.cpp`（三条只读端点预检顺序、登记路径 / `..` / 符号链接 / 系统配置 / 入口文件拒绝、1 MiB 截断与 config 413、etag 稳定与变化、日志列表排序与过滤、POSIX 符号链接逃逸；配置保存的 409 code / etag / 格式语法 / 大小 / 原子写）；`apps/webui/tests/strategy_config_test.cpp`（校验器、可编辑判定、原子写纯函数）；前端 Vitest（`StrategyView.spec.ts`、`components/strategy/__tests__`、`composables/__tests__/markdown.spec.ts`、`strategyErrors.spec.ts`，含非管理员入口不可见、配置编辑 / 禁用原因 / 冲突重载 / 语法错误展示、Markdown 原始 HTML 转义与危险协议拒绝、手动刷新与截断提示）。

### 策略文件工作区（ADR 0099；只读版本 #1313、文本编辑 / 保存 / ETag 冲突 #1314、文件管理与传输隔离 #1315 已落地；审计 / 回收站 / 版本恢复 #1316 待落地）

**现状（#1313 只读浏览 / 预览 / 下载、#1314 文本编辑 / 显式保存 / ETag 冲突、#1315 文件管理与传输隔离已落地；审计 / 回收站 / 版本恢复 #1316 仍为契约目标口径）**

- **已交付（#1313）**：后端只读端点 `GET /api/strategies/{id}/files`（列目录 `{path,state,shortcuts,entries}`）、`/files/stat`（entry + 文本 `etag`/`encoding`/`line_ending`）、`/files/content`（`mode:"full"\|"segment"\|"tail"`、`offset`/`length`/`size`/`truncated`/`etag`/`encoding`/`line_ending`；日志缺省尾部 256 KiB 行对齐、非日志缺省前 1 MiB 截断、显式 `offset`/`limit` 分段并按 UTF-8 字符边界对齐、`tail` 仅日志 1..1048576）、`/files/download`（流式 + 单段 `Range` 200/206 + `Content-Range`；非法/多段/越界 416 JSON `range_not_satisfiable`；头 `Content-Type: application/octet-stream`、`Content-Disposition: attachment; filename*=UTF-8''<percent-encoded>`、`X-Content-Type-Options: nosniff`、`Accept-Ranges: bytes`）；旧快捷入口同实现映射 `GET /file`（二进制 400 `not_text_file`、config >1 MiB 413 `config_too_large`、非 config >1 MiB 截断）、新增 `/file/stat`、`/file/download`，`/logs` 保持、`/logs/content` 改尾部 256 KiB 行对齐并附 `offset`/`length`/`size`、新增 `/logs/download`。预检顺序 admin 403 `admin_required` → 策略目标 404 `strategy_not_found` → 查询形状 400 `invalid_body` → 路径 400 `invalid_path` / 403 `file_forbidden` → 目标 404 `file_not_found` / `log_not_found` → 类型/大小 400 `not_text_file` / 413 `config_too_large` / 416 `range_not_satisfiable`。实现集中在 `apps/webui/strategy_files.{h,cpp}`（共用 open+fstat 读取 `OpenedRegularFile`、路径校验/containment/符号链接/系统数据目录判定、文本/二进制嗅探、行尾检测、UTF-8 边界对齐、日志尾部行对齐、Range 解析、percent-encode、etag 派生、probe/segment/tail 读取）与 `apps/webui/strategy_controller.{h,cpp}`（状态机 `read_only`/`writable`、shortcuts、entry 组装与下载响应）。`read_only_reason` 取值与优先级：目录/symlink `not_text` → 普通文件 `entry_exe` → `binary` → `too_large` → `state_protected` → 可编辑不出现。前端已落地 `useStrategyFileWorkspace.ts`（`targetStrategyId`/`isOpen`/单实例/独立 scope `dzstrategyfiles` + 按用户前缀 `dzstrategyfiles:<user>`、默认 880×640、最小 480×360、reset）、App 顶层 `components/layout/StrategyFileHost.vue`（仅 admin、标题 `策略文件工作区 · <策略ID>`、复用 `FloatingWindow` 的 `resizable` + `maximizable`（opt-in 最大化/还原，策略控制台不开启）+ `minSize`、关闭清空目标、切换策略重置）、`components/strategy/StrategyFileWorkspace.vue`（左侧「已登记快捷入口」固定分组 + 根目录文件树：懒加载/展开折叠/缓存/刷新/过滤/隐藏切换/`explorer-*` 图标/大小/mtime/`BIN`/`LOG`/`registered` 标记/只读原因；右侧多标签只读预览）、`StrategyFilePreview.vue`（路径走 `files/stat` + `files/content`/`files/download`，快捷入口走 `file/stat` + `file` + `file/download` 与 `logs`/`logs/content`/`logs/download`；Markdown 用 `SafeMarkdown`；二进制仅元数据 + 下载且不请求 content（native exe 无乱码）；>1 MiB 截断提示 + 下载；日志尾部 + 手动刷新 + 下载；错误按 code 映射与重试；请求竞态丢弃）、`StrategyCodeViewer.vue`（只读 CodeMirror 6）+ `strategyFileLanguages.ts`（扩展名/shebang 识别 python/cpp/c/json/yaml/toml/ini/markdown/shell/plaintext，语言包仅在该模块动态 import 按需懒加载）、`strategyFileIcons.ts` / `strategyFileText.ts` / `strategyFileDownload.ts` / `strategyFileFallbacks.ts`、`api/strategies.ts`（`files/filesStat/filesContent/filesDownload/fileStat/fileDownload/logsDownload`）+ `api/client.ts` 的 `requestBlob`（401 刷新重试与 `ApiError` 语义同源）、`types/api.ts` 工作区类型；`App.vue` 挂载宿主、`StrategyView.vue`「查看内容」改为 `openStrategyFileWorkspace(item.name)`；旧 `StrategyContentViewer.vue` 与其 spec 删除，`StrategyConfigEditor.vue` 已随 #1314 接入工作区文本编辑。测试：`apps/webui/tests/strategy_files_test.cpp`（18 例纯函数/共用读取）+ `strategy_controller_test.cpp`（新增 13 例只读端点 + 更新日志尾部期望）；前端新增 `StrategyFileHost.spec.ts`、`StrategyFileWorkspace.spec.ts`、`StrategyFilePreview.spec.ts`、`StrategyCodeViewer.spec.ts`、`strategyFileApi.spec.ts`、`strategyFileLanguages.spec.ts`、`strategyFileText.spec.ts`、`strategyFileIcons.spec.ts`、`useStrategyFileWorkspace.spec.ts`，更新 `FloatingWindow.spec.ts`、`floatingWindow.spec.ts`、`useFloatingWindow.spec.ts`、`StrategyView.spec.ts`、`iconNames.spec.ts`。

- **已交付（#1314）**：后端 `PUT /api/strategies/{id}/files/content`（保存已有文本）：预检顺序 admin 403 `admin_required` → 策略目标 404 `strategy_not_found` → body 400 `invalid_json` / `invalid_body`（对象且 `path` / `content` / `etag` 为 string；#1314 时可选 `confirm` 仅校验 bool，确认门禁已随 #1315 落地）→ 路径 400 `invalid_path` / 403 `file_forbidden` / 404 `file_not_found` → 目录 / 非普通文件 400 `not_text_file` → 入口 exe 403 `file_forbidden` → 配置目标复用共享配置保存核心 `save_registered_config_content`（既有配置 >1 MiB → 413 `config_too_large`、不可读 → 404 `file_not_found` → 配置门禁 409 `restart_pending`（优先）/ `strategy_running` → 409 `etag_mismatch` → 校验 400 `invalid_config_syntax`（附 1 起始 `line`/`column` 与 `error`）/ `unsupported_config_format` / 413 `config_too_large` → 原子写失败 500 `{"error":"config write failed"}` 无 code）→ 非配置目标：`probe_strategy_regular_file` → 二进制 400 `not_text_file` → 既有文件 >1 MiB 413 `file_too_large`（只读，不得按截断视图写小）→ 409 `strategy_read_only`（可写态门禁）→ 409 `etag_mismatch` → 新内容 >1 MiB 413 `file_too_large` → 400 `invalid_text_content`（含 NUL）→ 原子写（失败 500 `{"error":"file write failed","code":"file_write_failed"}`）→ 200 `{"ok":true,"etag":<新 etag>}`。`PUT /config` 与工作区配置目标共用 `save_registered_config_content`（可编辑门禁 / etag / 校验 / 原子写唯一实现）且 HTTP 映射共用 `StrategyCtrl::make_config_save_response`；原配置专用原子写函数改名并通用化为 `write_strategy_text_atomic`（配置与非配置共用 `save_text_atomic` + 写回读 etag）；`strategy_file_etag_from_probe` 保证保存请求 etag 与 GET stat / content / `file?kind=config` 同源。本票**不**实现保存确认门禁（`confirm` 仅类型校验，confirmation_required 归 #1315，已随 #1315 落地）与快照 / 审计（随 #1316）；`file_too_large` 的保存侧 413 由 #1314 先落地（`rest.md` 标记已删，上传侧 4 MiB 上限由 #1315 复用该码）。测试：`strategy_controller_test.cpp` 新增 15 例 `WorkspaceSave*`（权限/预检顺序、路径/入口/目录/二进制、状态矩阵、etag 冲突与成功同步、NUL/大小/CRLF、原子写失败旧文件不变、配置目标复用门禁与语法/格式/大小/写失败、`file_too_large` 1 MiB 边界）、`strategy_config_test.cpp`（+6：共享保存核心各分支 / 原子写）、`strategy_files_test.cpp`（+1：probe etag 同源）——`StrategyControllerTest|StrategyFilesTest|StrategyConfigTest` 151/151。
- **已交付（#1314）前端**：`StrategyConfigEditor.vue` 接入工作区可编辑文本（`defineAsyncComponent` 懒加载；语言高亮经 `strategyFileLanguages.ts` 的 `detectStrategyFileLanguage` + `loadStrategyFileLanguage` 动态加载，未知类型 plaintext、加载失败降级纯文本；保留 `modelValue` / `disabled` / `format` / `ariaLabel` 行为）；`StrategyFilePreview.vue` 按标签维护 `draft` / `baseline` / `etag` / `saving` / `saveError` / 冲突态（`path` → `filesSaveContent`；`kind=config` → `saveConfig`），可编辑门禁只认服务端 `editable === true` 且仅 `path` / `kind=config`（`entry_source` / 根外 `readme` / 日志强制只读），不可编辑时保存按钮禁用并显示只读原因（`strategy-file-readonly-reason` 与 meta 只读原因；`state_protected` 沿用「策略运行中，只读」），保存成功更新 `etag` / `baseline` 并清 dirty（`strategy-file-save-success`），失败按 machine code 中文展示（`strategyFileSaveErrorText`：`strategy_running` / `restart_pending` / `strategy_read_only` / `etag_mismatch` / `invalid_config_syntax` 行列与 `error` / `invalid_text_content` / `unsupported_config_format` / `file_too_large` / `config_too_large` / `file_write_failed` / 无 code 500 `config write failed`）；活动可编辑标签拦截 Ctrl/Cmd+S（clean 也 `preventDefault`，dirty 才发保存），无自动保存；可编辑 Markdown 可切换 SafeMarkdown 预览（`strategy-file-markdown-toggle`，不用 `v-html`）；409 `etag_mismatch` 进入冲突态（`strategy-file-conflict`）提供比较（`strategy-file-conflict-compare` 拉服务器内容并排展示 `strategy-file-conflict-local` / `-server`）/ 重新加载（`reload` 替换草稿 / baseline / etag）/ 放弃（`discard` 回退 baseline、保留 etag）；`StrategyFileWorkspace.vue` 按标签接收 `dirty-change` 显示 dirty 圆点（`strategy-file-tab-dirty`），关闭 / 切换 / 打开新文件前对 dirty 标签显示内联 `role="dialog"` 确认（`strategy-file-unsaved-dialog`：`aria-modal` + `aria-labelledby` + `useFocusTrap` 焦点移入/框内循环/关闭还原 + Esc 取消；确认关闭丢弃草稿关闭，确认切换保留原标签草稿与 dirty，取消不动作）；`StrategyFileWorkspace.spec.ts` 静态约束更新为允许本票保存站点、继续禁止 #1315/#1316 写 API / 文案与 `v-html` / 定时器。测试：`StrategyConfigEditor.spec.ts`、`StrategyFilePreview.spec.ts`、`StrategyFileWorkspace.spec.ts`、`strategyFileText.spec.ts`、`strategyFileApi.spec.ts`、`strategyFileLanguages.spec.ts`（懒加载 + dirty/保存/冲突/只读原因/未保存确认/Esc/格式名归一）；`./scripts/gate.sh frontend` 238 文件 / 4728 用例通过。
- **已交付（#1315）后端**：文件管理四端点 `POST /api/strategies/{id}/files/upload?path=&confirm=0|1`、`POST /api/strategies/{id}/files/create`、`POST /api/strategies/{id}/files/move`、`POST /api/strategies/{id}/files/delete`（路由 → `StrategyCtrl::upload_workspace_file` / `create_workspace_file` / `move_workspace_file` / `delete_workspace_file`）与 `PUT /files/content` 确认门禁。确认门禁排序：非配置保存「路径 / 存在 / 类型 / 入口 exe 403 → 既有 >1 MiB 413 `file_too_large` → 状态门 409 `strategy_read_only` → 409 `confirmation_required`（`.log` / `logs_dir` 子树 / 登记 readme）→ etag → 新大小 413 → NUL 400 → 原子写」；配置目标经共享配置保存核心 `save_registered_config_content`（新增 `require_confirm` / `confirmed`、`StrategyConfigSaveStatus::ConfirmRequired`；与 `save_registered_config_bytes` 共用内部 `save_registered_config_core`）：「既有 >1 MiB 413 `config_too_large` / 缺失 404 → 状态门 409 `restart_pending`（优先）/ `strategy_running` → 409 `confirmation_required` → etag → 语法 / 格式 / 大小校验 → 原子写」，`PUT /config` 保持无 confirm；上传替换受保护登记集合需 `confirm:true`，新目标两态皆可且无需 confirm；配置目标上传复用配置门禁 + 格式 / 语法校验 + 1 MiB + 原子写（`save_registered_config_bytes`，无 etag 输入、成功返回 etag）。受保护登记集合 = 登记 exe / config / readme / logs_dir 本身、`logs_dir` 子树、任意 `.log` 文件；删除 / 移动时含作为这些登记路径祖先的目录。上传：query `path` + `confirm=0|1`（`parse_upload_confirm_query`：`confirm` 缺省 0；存在但空串或非 0/1 → 400 `invalid_body`，空 path → 400 `invalid_path`）；handler 先校验 body >4 MiB → 413 `file_too_large`（不占槽；真实 HTTP 由 Drogon 全局 4 MiB body 上限兜底，不提高全局上限）→ 传输槽（满 429 `too_many_transfers`）；worker 写目标解析（400 / 403 / 404）→ 已存在非普通文件 400 `not_text_file`；目标存在：配置目标 `save_registered_config_bytes(require_confirm=true)`（状态门先于 confirm；`restart_pending` / `strategy_running` → 409，缺 confirm 409，校验 400 / 413，写失败 500 `config write failed` 无 code；成功 200 `{ok:true,replaced:true,etag}`）；非配置仅 writable（否则 409 `strategy_read_only`）→ 受保护缺 confirm 409 → 原子写 200 `{ok:true,replaced:true,etag?}`；目标不存在：配置目标仍过状态门 + 校验（`require_confirm=false`），其余两态皆可 → 201 `{ok:true,replaced:false,etag?}`（竞态 `exists_conflict` → 409 `file_exists`）；`etag` 仅文本文件返回、二进制省略；写失败 500 `file_write_failed`。`create`：body `{path, kind}`（非法 kind → 400 `invalid_body`），根空 → 400 `invalid_path`，两态皆可，目标存在 409 `file_exists`，父目录缺失 / 非目录 → 404 `file_not_found`，201 `{ok:true,path}`。`move` 顺序：body 400 → 语法 400 → from 为空（根）403 → 解析 from（400/403/404）→ to 为 from 后代 400 `invalid_path` → 解析写目标 to（父目录缺失 404）→ to 存在（含 to=根）409 `file_exists` → 仅 writable 409 → 受保护缺 confirm 409 → rename（失败 500 `file_write_failed`）→ 200 `{ok:true,from,to}`。`delete`：path 空（根）403 → 语法 400 → 解析（400/403/404）→ 仅 writable 409 → 受保护缺 confirm 409 → 文件 remove / 目录递归 remove_all（失败 500 `file_write_failed`）→ 200 `{"ok":true}`（**严格单字段，无 backup_id**；永久删除，回收站 / backup_id / 审计随 #1316 落地）。`apps/webui/strategy_files.{h,cpp}` 新增 `kStrategyUploadLimit`（4 MiB）、`StrategyTransferConfig`、`StrategyTransferSubmitStatus`、`StrategyTransferPool`（submit_transfer / submit_background / active_transfers / worker_count）、`StrategyWorkspacePathResult::{exists,is_directory,is_regular}`、`resolve_strategy_workspace_write_path`、`StrategyFileUploadWriteResult`、`write_strategy_upload_atomic`（同目录唯一 `.dzweb-upload-*` 临时文件 + `O_CREAT` / `O_EXCL` + rename；替换保留既有 POSIX 权限位含可执行位；失败清理临时文件、旧文件保持原样；文本成功 probe 派生与 GET 同源 etag、二进制空）、`strategy_sha256_hex`（上传成功日志含 `size` + `sha256`，worker 内计算）、`StrategyWritePathLocks`（应用层写目标占用表，不依赖 OS 锁；move 占 from+to；同一规范化路径在途写含排队 → 409 `file_busy`；complete / timeout 恰一次释放）；`validate_strategy_relative_path` 增补拒绝每段 `< > : " | ? *`、尾随 `.` / 空格、Windows 保留设备名（CON / PRN / AUX / NUL / COM1..9 / LPT1..9，大小写不敏感、可带扩展名）→ 400 `invalid_path`；写目标解析 root 空路径返回 Ok+exists+dir（由各端点按语义处理：create 400 `invalid_path`、delete / move from 403 `file_forbidden`、to=root 409 `file_exists`）；目标 symlink（含悬空）/ 父成分 symlink → 403；目标不存在要求父目录存在且为目录否则 404。`StrategyTransferPool` 拓扑：worker 数 `max(4, max_concurrent_transfers+2)` + 独立计时线程；transfer 槽入队即占（排队中也算并发），排队中超时任务不执行 work 且不再 complete，complete / on_timeout 恰一次；transfer 与 background 任务都受 `transfer_timeout_sec` 约束；超时 504 `{"error":"transfer timeout"}`（无新 code，WARN 日志）；所有文件 / 日志 / 配置读写 handler 的磁盘工作进 worker；控制台 3 端点保持同步不迁池。`webui.json` 新增 strategy_files 段本票只落地 `max_concurrent_transfers`（默认 2，合法 1..64）与 `transfer_timeout_sec`（默认 120，合法 1..3600）（`StrategyFilesConfig` / `WebuiConfig::strategy_files`）：非法字段逐字段独立回退默认并打 ERROR 日志，非对象段整体回退默认 + ERROR（不拒绝启动、不抛异常）；`generate_default_config` 生成恰 2 字段；其余 3 字段随 #1316；不暴露 `/api/settings/webui`。测试：`apps/webui/tests/strategy_controller_test.cpp`（净增 31：新增 32，其中替换 1 例旧的 `WorkspaceSaveConfirmIsTypeCheckedButNotEnforced` 为 `WorkspaceSaveConfirmRequiredForLogsReadmeAndConfig`；分组 Create 6 / Upload 6 / Move 7 / Delete 6 / 共享管理端点 2 / Transfer 4 + 替换 1）、`strategy_files_test.cpp`（+23 / 42 例：路径保留名 / 写目标解析 / 原子写与权限位 / 占用表 / 传输池并发与超时；新增 POSIX-only `UploadAtomicWriteFailureCleansTempAndKeepsOldTarget`——写入失败清理临时文件 / 旧文件保持原样；写失败清理已补；fchmod / close 失败路径无法无 root 确定性触发，仅代码审查覆盖）、`strategy_config_test.cpp`（+6 / 26 例：共享保存核心 require_confirm 与 `save_registered_config_bytes` 各分支）、`config_test.cpp` 的 `WebuiConfigTest`（19 例，本票 +8 `StrategyFiles*`：字段 / 范围 / 非法回退 / 默认生成）；后端定向 `StrategyFilesTest|StrategyConfigTest|WebuiConfigTest|StrategyControllerTest` → **230/230 passed**（`StrategyControllerTest` 143、`StrategyFilesTest` 42、`StrategyConfigTest` 26、`WebuiConfigTest` 19；#1314 时合计 151；#1315 收敛前 229、本次 +1 POSIX-only 用例）。L1 定点修正：`strategy_controller.cpp` 上传 bytes 类型改 `std::string_view`；既有 #1314 测试 nul.txt 改名 nul_content.txt（避免撞保留名规则）。
- **已交付（#1315）前端**：`api/strategies.ts` 新增 `filesUpload` / `filesCreate` / `filesMove` / `filesDelete`（上传原始字节经 `api/client.ts` 新增 `requestRaw` / `api.postRaw`：`Content-Type: application/octet-stream`、响应仍 JSON，复用既有 Authorization / 超时 / 401 单飞刷新 / `ApiError`；不经 JSON / base64）；`StrategyFileWorkspace.vue` 文件管理 UI：工具栏「新建文件 / 新建目录 / 上传」（`strategy-file-actions`、`strategy-file-action-new-file` / `-new-dir` / `-upload`）、行内「移动 / 删除 / 上传替换」（`strategy-file-row-move` / `-delete` / `-replace` 与替换 file input）；新建 / 上传 / 移动 / 强确认 / 未保存内联 `role="dialog"` 单 modal 互斥：`visibleDialog` 任一时刻只渲染一个对话框（强确认 / 未保存优先，其次输入对话框；强确认叠在输入对话框上时底层输入 / 选择状态保留，取消后恢复；`useFocusTrap`，Esc 按 `overlayStack` 真实栈顶只关一层）；上传对话框选文件 + 可编辑目标路径、默认取文件名；覆盖入口 exe / 日志 / 已登记文件、删除含递归目录、移动受保护源均显示后果提示；移动不再按 `logs` 目录名本地预判受保护目标（本地只按受保护源 / 含登记路径目录预判），自定义 `logs_dir` 名等目标受保护情形由服务端 409 `confirmation_required` 弹确认并带 `confirm:true` 重试；以服务端 `state` 为门禁权威（只读态可新建 / 上传新目标、不可覆盖已有文件；可写态完整管理）；409 `confirmation_required` 取消保留现状，成功 reload 并关闭受影响标签；操作错误经 `strategy-file-operation-error` 展示（`strategyFileText.ts` 三入口共用基础错误映射 `strategyFileErrorText`，仅 `file_too_large` 按上下文区分上传 4 MiB / 文本保存 1 MiB、操作入口覆盖 `invalid_path` 文案，文案不变；`strategyFileOperationErrorText` 与 `StrategyFileOperationErrorContext` 覆盖 `strategy_read_only` / `confirmation_required` / `file_exists` / `file_busy` / `too_many_transfers` / `file_too_large` 等）；`StrategyFilePreview.vue` 保存遇 409 `confirmation_required` 弹内联 `strategy-file-save-confirm-dialog`（`-message` / `-ok` / `-cancel`，`useFocusTrap` + Esc，取消保留草稿与 dirty，确认后带 `confirm:true` 重试；`PUT /config` 无 confirm）；保存确认在工作区 modal 打开时让位（`workspaceModalOpen`，由 `visibleDialog !== null` 传入），关闭后重新出现。测试：更新 `StrategyFileWorkspace.spec.ts`、`StrategyFilePreview.spec.ts`、`strategyFileApi.spec.ts`、`strategyFileText.spec.ts`（含单 modal 互斥 / Esc 栈顶 / 保存确认让位 / 自定义 `logs_dir` 目标服务端确认 / 共享错误映射）；`StrategyFileWorkspace.spec.ts` 静态约束解除 #1315 写 API / 文案限制，继续禁止 #1316 的 `filesRestore` / `filesAudit` 与「恢复 / 操作记录 / 回收站」、`v-html` / `setTimeout` / `setInterval`；`./scripts/gate.sh frontend` → `frontend-check: OK`，**238 files / 4763 tests**（#1314 为 238 / 4728，净 +35）；无新增组件 / CSS 文件，`StrategyFileHost.vue` / `StrategyView.vue` 未改。
- **后端统一实现（后续写能力方向）**：继续扩展现有 `apps/webui/strategy_files.{h,cpp}` / `strategy_controller.{h,cpp}`，不新增第二套长期并存文件模块或第二套读取器。工作区 API 以「策略 + 根相对路径」寻址（列目录、stat、分段/尾部内容、保存文本、原始字节上传、流式下载、新建文件/目录、移动/重命名、删除、回收站/历史/恢复、审计查询）；旧 `?kind=` 与 `/logs` 端点作为已登记快捷入口映射到同一实现；`PUT /config` 语义与错误码不变（#1316 另产生快照与审计）。全部端点管理员 only；预检顺序 admin 403 → 策略目标 404 → 查询/请求体形状 400 → 路径 400/403 → 目标存在 404 → 状态门 409 → 确认门 409 `confirmation_required` → etag 409 / 大小 413 → IO 500；写操作提交前登记应用层写目标占用（move 占 from+to，其余占目标；冲突 409 `file_busy`），上传 body >4 MiB 在占传输槽前 413 `file_too_large`。路径只接受根相对 POSIX 路径（根用空串；拒绝绝对路径/盘符/UNC/`\`/NUL/空段/`.`/`..` 段/控制字符、每段 `< > : " | ? *`、尾随 `.`/空格、Windows 保留设备名（CON/PRN/AUX/NUL/COM1..9/LPT1..9，大小写不敏感、可带扩展名）；≤4096 字节 UTF-8），不跟随符号链接/重解析点，做根 containment，禁止系统数据目录（configs/db/shm/logs/cache/flow 等）作为根内可浏览区；路径规则复用 `libs/platform/include/dztrader/platform/strategy_register.h` 的既有单一实现（`normalize_strategy_path` / `path_within` / `validate_strategy_path_field` / `is_system_config_path`）。只读端点已随 #1313 落地、`PUT /files/content` 已随 #1314 落地、`POST /files/upload` / `create` / `move` / `delete` 已随 #1315 落地；`/files/trash`、`/files/restore`、`/files/audit` 由 #1316 落地。
- **权限状态机与内容规则**：按策略进程镜像状态判定（不依赖 OS 文件锁）——运行/受保护态（Starting / Running / Stopping、`restart_pending=true`，或 `enabled=true && state=Stopped`）只读：可浏览/预览/下载（#1313 已落地）、新建空文件/空目录、上传新目标（目标不存在，#1315 已落地）；禁止编辑已有文本（#1314 已落地：写类操作 409 `strategy_read_only`）、覆盖上传、删除、移动、重命名（#1315 已落地）；可写态（`!enabled && state=Stopped`，或 `Crashed && !restart_pending`）为根内完整文件管理器（含入口 exe 与日志），入口 exe 只能二进制上传替换（保留 POSIX 权限位，同目录唯一 `.dzweb-upload-*` 临时文件原子替换），受保护登记集合（登记 exe / config / readme / logs_dir 本身、`logs_dir` 子树、任意 `.log` 文件；删除 / 移动时含作为登记路径祖先的目录）的覆盖 / 保存 / 删除 / 移动 / 重命名需 confirm（缺失 409 `confirmation_required`，#1315 已落地）；配置目标保存复用既有可编辑门禁（`restart_pending` 优先、其次 `strategy_running`）、格式/语法校验、1 MiB 限制、etag 与原子写（唯一实现）。文本/二进制按扩展名 + shebang/首行 + 前 8KB 的 NUL/严格 UTF-8 嗅探（未知扩展名文本回落 plaintext）；文本 ≤1 MiB 可编辑（#1314）、>1 MiB 只读前 1 MiB + 下载（#1313 已落地）；日志只读尾部约 256 KiB（按行对齐）+ 手动刷新/下载（#1313 已落地）；二进制仅元数据 + 下载（#1313 已落地）。REST §2.14 已落地符号（show_hidden / in_root / is_log / read_only_reason / line_ending / state_protected / entry_exe / too_large / not_text / not_text_file / invalid_path / range_not_satisfiable，以及 #1314 落地的 strategy_read_only / invalid_text_content / file_write_failed / file_too_large（保存侧 413）、#1315 落地的 confirmation_required / file_busy / too_many_transfers / max_concurrent_transfers / transfer_timeout_sec）已从 rest.md pending-symbol 清除；仍待实现的写类符号（strategy_file_audit / strategy_file_backups / max_versions_per_file / version_retention_days / audit_retention_days / backup_id / original_path / restored_at #1316）保留 pending-symbol 标注。
- **传输隔离与审计备份（#1315 传输隔离已落地；审计 / 备份 #1316 待落地）**：磁盘读写、哈希、内容嗅探与传输放在 worker 线程池（默认 `max(4, max_concurrent_transfers+2)` 线程 + 独立计时线程，不在 Drogon IO 线程）；上传 / 下载共享 `max_concurrent_transfers`（默认 2）在途槽位（入队即占、排队中也算并发；排队中超时任务不执行 work 且不再 complete；complete / on_timeout 恰一次），超限 429 `too_many_transfers`；所有文件 / 日志 / 配置读写 handler 的磁盘工作进 worker（transfer 与 background 任务均受 `transfer_timeout_sec` 约束；控制台 3 端点保持同步不迁池）；超时 504 `{"error":"transfer timeout"}`（无新 `code`；默认 `transfer_timeout_sec=120`；WARN 日志）；单文件上传 v1 上限 4 MiB（> 413 `file_too_large`），上传走原始字节（不经 JSON/base64），下载流式 + `Content-Disposition` + `nosniff` 并支持单段 `Range`（下载头与 Range 已随 #1313 落地）；不提高全局 JSON body 上限；写目标应用层占用表冲突 409 `file_busy`（不依赖 OS 锁）；失败清理临时文件、旧文件保持原样；核心交易执行仍走 SHM。`webui.json` 的 strategy_files 段本票只落地 `max_concurrent_transfers`（默认 2，1..64）与 `transfer_timeout_sec`（默认 120，1..3600），非法字段逐字段独立回退默认并打 ERROR 日志（非对象段整体回退默认，不拒绝启动），`generate_default_config` 只写出这两个字段；其余 3 字段（max_versions_per_file / version_retention_days / audit_retention_days）随 #1316 落地。审计落 `platform.db` 的 strategy_file_audit 表（并写结构化日志；失败也记录；纯浏览/预览不记；不存文件内容）；备份/回收站元数据落 strategy_file_backups 表，内容落 `$DZTRADER_HOME/strategy_file_backups/<strategy_id>/<backup_id>` 独立备份区；默认 5 版/30 天、审计 90 天，清理在 worker 线程低频执行；恢复先校验 sha256 与状态；审计/备份实现由 #1316 落地。
- **前端**：`StrategyFileHost` 跨路由非模态宿主（App 顶层，参照 `StrategyConsoleHost`），独立状态与 storageScope（dzstrategyfiles；按用户键前缀 `dzstrategyfiles:<user>`），不与策略控制台/下单板共用单例；复用共享 `FloatingWindow` 的可调尺寸与最大化/还原（最大化全视口；重置同时恢复默认位置与尺寸并退出最大化），文件工作区默认 880×640（桌面高度生效，夹 min(640, 视口高 − 48)）、最小 480×360、最大视口 − 48，位置/尺寸/最大化按本机用户 + 视口档位记忆、不跨设备；手机底部面板接近全屏。文件树根为 `work_dir`，根外登记路径（入口源码/配置/简介/日志）固定快捷入口并在当前工作区内打开（#1313 已落地）；运行/受保护态只读提示，可写态文本编辑已随 #1314 落地、完整文件管理已随 #1315 落地（只读态新建 / 上传新目标；可写态新建 / 上传替换二进制与入口 exe / 删除 / 移动 / 重命名、强确认与后果提示、错误码分类与 `confirmation_required` 重试）；多标签只读 CodeMirror 6（按需懒加载语言包：Python、C/C++、JSON、YAML、TOML、INI、Markdown、Shell、plaintext；Markdown 用 SafeMarkdown 预览，已随 #1313 落地），可编辑态懒加载 `StrategyConfigEditor` 并复用同一懒加载语言模块（未知类型 plaintext）；dirty 圆点、关闭/切换确认、显式保存（拦截 Ctrl/Cmd+S）、无自动保存、ETag 冲突比较/重新加载/放弃已随 #1314 落地；大文件截断提示与完整下载、日志只读尾部与手动刷新、二进制元数据 + 下载已随 #1313 落地；文件树/详情展示名称、类型、大小、修改时间、编码/行尾、权限与只读原因，隐藏文件默认隐藏可切换（#1313 已落地）；工作区提供操作记录与回收站/历史恢复（#1316）。旧 `components/strategy/StrategyContentViewer.vue`（520px `Modal` 四标签）已随 #1313 删除，测试迁移为工作区行为（不保留第二套可编辑 UI）。
- **测试接缝**：#1313 已落地 `apps/webui/tests/strategy_files_test.cpp`（纯函数/共用读取 18 例）、`strategy_controller_test.cpp`（只读端点 13 例 + 旧日志尾部期望更新）；#1314 扩 `strategy_controller_test.cpp`（+15 例 `WorkspaceSave*`）、`strategy_config_test.cpp`（+6 例共享保存核心 / 原子写）、`strategy_files_test.cpp`（+1 例 probe etag 同源），合计 `StrategyControllerTest|StrategyFilesTest|StrategyConfigTest` 151 例；前端 `StrategyFileHost.spec.ts`、`StrategyFileWorkspace.spec.ts`、`StrategyFilePreview.spec.ts`、`StrategyCodeViewer.spec.ts`、`StrategyConfigEditor.spec.ts`、`strategyFileApi.spec.ts`、`strategyFileLanguages.spec.ts`、`strategyFileText.spec.ts`、`strategyFileIcons.spec.ts`、`useStrategyFileWorkspace.spec.ts`、`FloatingWindow.spec.ts`、`floatingWindow.spec.ts`、`useFloatingWindow.spec.ts`、`StrategyView.spec.ts`、`iconNames.spec.ts`（#1314 覆盖多标签 dirty 圆点、未保存关闭/切换确认、保存成功同步 etag/baseline、冲突比较/重新加载/放弃、只读原因与错误码映射、Ctrl/Cmd+S 拦截、无自动保存；`./scripts/gate.sh frontend` 238 文件 / 4728 用例）。#1315 扩 `strategy_controller_test.cpp`（净增 31：新增 32，其中替换 1 例旧的 `WorkspaceSaveConfirmIsTypeCheckedButNotEnforced` 为 `WorkspaceSaveConfirmRequiredForLogsReadmeAndConfig`，分组 Create 6 / Upload 6 / Move 7 / Delete 6 / 共享管理端点 2 / Transfer 4 + 替换 1；覆盖状态矩阵 / 确认门禁 / 错误码 / 路径越界 / 失败清理 / 传输池与超时）、`strategy_files_test.cpp`（+23、42 例：路径保留名 / 写目标解析 / 原子写与权限位 / 占用表 / 传输池并发与超时；新增 POSIX-only `UploadAtomicWriteFailureCleansTempAndKeepsOldTarget`——写入失败清理临时文件 / 旧文件保持原样；写失败清理已补；fchmod / close 失败路径无法无 root 确定性触发，仅代码审查覆盖）、`strategy_config_test.cpp`（+6、26 例：共享保存核心 require_confirm 与 `save_registered_config_bytes` 各分支）、`config_test.cpp` 的 `WebuiConfigTest`（19 例、本票 +8 `StrategyFiles*`：字段 / 范围 / 非法回退 / 默认生成）；后端定向 `StrategyFilesTest|StrategyConfigTest|WebuiConfigTest|StrategyControllerTest` → **230/230 passed**（`StrategyControllerTest` 143、`StrategyFilesTest` 42、`StrategyConfigTest` 26、`WebuiConfigTest` 19；#1314 时合计 151；#1315 收敛前 229、本次 +1 POSIX-only 用例）。前端更新 `StrategyFileWorkspace.spec.ts`、`StrategyFilePreview.spec.ts`、`strategyFileApi.spec.ts`、`strategyFileText.spec.ts`（含审查收敛：单 modal 互斥 / Esc 栈顶 / 保存确认让位 / 自定义 `logs_dir` 目标服务端确认 / 共享错误映射）；`./scripts/gate.sh frontend` → `frontend-check: OK`，238 文件 / 4763 用例（#1314 为 238 / 4728，净 +35）；`StrategyFileWorkspace.spec.ts` 静态约束解除 #1315 写 API / 文案、继续禁 #1316 的 `filesRestore` / `filesAudit` 与「恢复 / 操作记录 / 回收站」、`v-html` / `setTimeout` / `setInterval`；无新增组件 / CSS 文件，`StrategyFileHost.vue` / `StrategyView.vue` 未改。后续仍扩 `strategy_controller_test.cpp`（恢复 / 审计 / 失败清理）与 `repository_test.cpp`（#1316 platform.db 建表与读写）；真实浏览器 + 真实/隔离栈的 #1314 验收（多标签、dirty/切换、并发编辑冲突、配置保存与只读态）见 issue #1314；#1315 的文件管理 / 上传下载 / 运行态门禁 / admin-only / 路径越界验收见 issue #1315；其余（拖拽上传/下载完整性/最大与位置尺寸记忆/审计回收站跨重启、上传下载期间 WS 推送延迟压测，以及 Windows 运行中 exe 锁/权限位/junction 验收）为 ⏳（#1316 实现票落地时验收）。

## 策略控制台历史只读（#1010，契约 rest §2.14）

- **端点**：`GET /api/strategies/{id}/console/io?before_id=&limit=`（仅 admin）。预检顺序：admin 403 `admin_required` → 策略目标（`category=="strategy"`）404 `strategy_not_found` → 参数 400 `invalid_body`。`before_id` 可选正整数（纯 ASCII 十进制数字、int64 内；空串等价缺省最新页）；`limit` 可选默认 200、允许 1–1000；非纯数字、符号、空白、小数、溢出或越界一律 400。
- **查询与响应**：每次请求经 `apps/webui/strategy_io_query.{h,cpp}` 调 `platform::query_strategy_io` 只读查询 `$DZTRADER_HOME/db/strategy.db`（`busy_timeout=200ms`、**不建库、不重建**）；按 `id DESC` 游标分页（条件恒为 `id < before_id`，清理造成的 id 空洞天然容忍，禁止 OFFSET 深翻页）；`next_cursor` 为下一页 `before_id` 的十进制整数字符串（= 本页最小 id），没有更多时为 `null`；items 字段 `id` / `strategy_id` / `direction`（`in`/`out`）/ `ts`（UTC epoch 毫秒）/ `content`（完整原文、不截断，可含内嵌 NUL）。策略库缺失 / 版本不符（`user_version != 1`）/ 损坏 / 等锁 / 查询失败 → 200 `{"available":false,"reason":<not_found|schema_mismatch|open_failed|busy|query_failed>}`（仅两键、不返回 5xx、不重建库）；只按策略 ID 过滤，不返回其它策略行。
- **实现**：`apps/webui/strategy_io_query.{h,cpp}`（参数解析纯函数、降级/可用信封组装、`StrategyIoQueryService` 注入 DB 路径提供者）+ `strategy_controller.{h,cpp}`（路由与预检）；schema / UTF-8 清洗 / 只读查询与 master 同源，位于 `libs/platform/include/dztrader/platform/strategy_io.h`。`StrategyCtrl` 构造新增可选 `DbPathProvider` 默认参数（默认 `paths::strategy_db()`）；#1013 追加可选回显回调后 `main.cpp` 改为六参构造（显式传 `DbPathProvider{}` 与回显回调）。
- **前端**：控制台只读浮窗（历史回看；实时输出订阅由 #1012 补齐，见「策略控制台实时输出订阅（#1012）」；输入区由 #1013 补齐，见「策略控制台输入与回显（#1013）」）。`useStrategyConsole` 持有独立状态（`targetStrategyId` / `isOpen` / 单实例切换 / 关闭清空；不读写 `useFloatingWindow` / `useOrderTicket` 单例）；入口为策略页管理员行操作「控制台」按钮（非管理员不渲染）与仪表盘既有策略行入口；`App.vue` 在 `FloatingWindowHost` 同层、`AppShell` 之外挂载独立宿主 `components/layout/StrategyConsoleHost.vue`，复用独立 `FloatingWindow` 实例（标题 `策略控制台 · <策略 ID>`、关闭清空目标、非管理员不展示/不请求），位置记忆经 `FloatingWindow` 可选 `storageScope`（`dzstrategyconsole`）与下单板 `dzfloating` 隔离。`components/strategy/StrategyConsolePanel.vue` 按策略 ID 加载首页（`limit=200`）、切换策略重置并丢弃旧响应，覆盖加载/空态/降级五码/错误+重试、完整 `<pre>` 原文、方向「输入」/「输出」文本标签、`ts` 格式化为本地时间、`role="log"` / `aria-label` 可访问性；**已交付（#1173，契约 rest §4）**：`StrategyConsolePanel.vue` 的「加载更多」按钮移到日志顶部并按 `before_id=next_cursor` 加载更早一页插到顶部、插入后保持当前视口锚点（不再向末尾追加）、末页隐藏、分页失败保留已有数据并可重试，以及可见截断提示「单条输出可能已在策略 SDK 写侧按单页上限截断」。错误/降级文案在 `strategyErrors.ts`。前端展示统一为时间正序（最旧在上、最新在下）：服务端历史接口仍按 `id DESC` 倒序（最新在前）分页返回（契约不变），前端把历史页反转成正序，实时 `strategy_output` 与 `direction="in"` 输入回显按到达顺序追加到底部；贴底跟随（距底 ≤ 24px 时新输出自动滚到底），用户上翻后不抢滚动并显示「回到底部」入口（有新输出时可提示），点击后滚到底并恢复跟随；打开 / 切换策略、发送输入与自身输入回显到达时强制回到底部（即使此前已上翻）并恢复跟随。**已交付（#1174，契约 rest §4）**：控制台宿主为共享浮窗开启 opt-in 的 `resizable`（默认 560×600、桌面高度生效并夹 `min(600, 视口高 − 48)`、最小 360×320、最大视口 − 48、桌面 / 平板可拖右边缘 / 下边缘 / 右下角、拖动或缩放后位置按既有夹紧规则收敛且整窗不越出视口（固定尺寸调用方保持既有「至少 48px 可见」规则）、标题栏固定 / 日志区自适应填满剩余高度并内部滚动（取消 60vh 上限）/ 输入区固定底部、手机底部面板保持停靠 / 展开行为、不可调尺寸（可调宿主在手机上仍铺满停靠高度，日志内部滚动 / 输入固定底部）、尺寸按窗口 scope + 视口档位记本机 localStorage（键 `<scope>:size:<tier>`，控制台为 `dzstrategyconsole:size:<tier>`；保存未夹紧的用户偏好，短视口变高后恢复）、不跨设备同步）；尺寸可通过手柄方向键微调（10px，Shift 50px）与「重置浮窗位置与尺寸」恢复默认；下单板保持 `resizable=false` 不可调；原有 `storageScope`（`dzstrategyconsole`）与下单板 `dzfloating` 隔离事实保留。
- **测试**：`apps/webui/tests/strategy_controller_test.cpp`（控制台历史 11 例：权限 / 目标 / 参数预检顺序、缺省与边界 limit、倒序字段与完整内容 / 内嵌 NUL、游标分页 + id 空洞逐页无重无漏、只按策略 ID 过滤、五码降级含不建库 / 不重建 / 仅两键）；`apps/webui/tests/strategy_io_query_test.cpp`（参数解析 / 信封 / 路径注入）；前端 Vitest（`StrategyConsolePanel.spec.ts`、`StrategyConsoleHost.spec.ts`、`StrategyView.spec.ts`、`useStrategyConsole.spec.ts`、`FloatingWindow.spec.ts`、`strategies.spec.ts`、`strategyErrors.spec.ts`、`AppNotifyPopup.spec.ts`；#1173 新增/更新：历史正序展示、加载更多置顶与视口锚定、首屏 / 重试 / 切换强制回底——`StrategyConsolePanel.spec.ts`、`StrategyConsoleHost.spec.ts`、`strategyConsoleLive.spec.ts`；#1174 新增/更新：可调尺寸（默认 / 夹紧 / 最小 / 最大 / 拖边 / 键盘 / 重置 / 本机记忆）、面板布局（日志自适应 / 输入固定底部）、下单板不可调——`FloatingWindow.spec.ts`、`floatingWindow.spec.ts`、`StrategyConsoleHost.spec.ts`、`StrategyConsolePanel.spec.ts`、`useStrategyConsole.spec.ts`、`FloatingWindowHost.spec.ts`）。

## 策略控制台保留配置（#1011，契约 rest §2.14 / webui-ws §2.2）

- **端点**：`GET /api/strategy-console/config`（任意已认证）读 `strategy_console_config` 镜像，就绪 200 返回全量四字段对象，镜像未就绪 503 `{"error":"strategy console config not available"}`（无 `code`）；`PUT /api/strategy-console/config`（admin）预检顺序 admin 403 `admin_required` → 非法 JSON 400 `invalid_json` → 非对象 400 `invalid_body` → 缺字段/非正整数/类型错 400 `invalid_console_config` → 写 `SET_STRATEGY_CONSOLE_CONFIG`（无 `instance_id`，全量四字段）→ 200 `{"ok":true}`（仅表示已写通道；写通道不可用/失败 503 无 `code`）。主进程把 `cleanup_interval_sec` 钳为 ≥60 并以 WS `strategy_console_config` 回推生效值；非法值被主进程拒绝时旧值保留并经 `NOTIFY_UI` 通知。
- **镜像与 WS**：`RTN_STRATEGY_CONSOLE_CONFIG`（无 `instance_id`）由 `apps/webui/strategy_console_domain_service.h` 更新 MirrorStore `dztraderd` 实例的 `strategy_console_config` 域（整体覆盖、后到覆盖先到）并广播 WS `strategy_console_config`（所有连接、无 `instance_id`）；`snapshot` 自动包含该域。`ProcessMirror::get_console_config()` 读镜像；`ShmWriter::write_set_strategy_console_config` 写 SET 帧。
- **前端**：策略页工具栏「保留设置」入口（`components/strategy/StrategyConsoleSettings.vue`，登录用户可见）；非 admin 只读展示当前生效四字段（加载态/镜像不可用态不伪造数据），admin 可编辑并做正整数客户端校验、`cleanup_interval_sec<60` 钳制提示；保存后进入 pending、以 WS `strategy_console_config` 为生效信号结算成功/失败并展示保存结果（失败保留旧值）；镜像与保存状态机在 `stores/strategies.ts`。
- **测试**：`apps/webui/tests/strategy_controller_test.cpp`（GET/PUT 权限、错误码、写帧与 503）、`apps/webui/tests/strategy_console_domain_test.cpp`（镜像更新/广播/非对象丢弃）、`apps/webui/tests/ws_controller_td_recent_test.cpp`（snapshot 含该域、广播无 `instance_id`）；前端 Vitest（`StrategyConsoleSettings.spec.ts`、`wsHandlersConsoleConfig.spec.ts`、`strategies.spec.ts`、`StrategyView.spec.ts`、`strategyErrors.spec.ts`）。

## 策略控制台实时输出订阅（#1012，契约 webui-ws §2.3/§2.4/§3/§5/§6 / 契约 strategy）

- **WS 协议**：C2S `subscribe_strategy_output {strategy_id}`——仅 admin、`strategy_id` 非空且为进程配置镜像中的策略条目（`category=="strategy"`，判据单源 `is_strategy_process_config`）；校验失败回 `error`（带 `seq`）且不建立/不替换订阅；成功则替换本连接旧订阅（单连接同时至多一个策略、切换目标不推退订通知、失败计数复位）并回 `subscribe_strategy_output_ack {strategy_id}`。`unsubscribe_strategy_output` 清除订阅并回 `unsubscribe_strategy_output_ack {}`。S2C `strategy_output {strategy_id, direction, ts, content}` 只发给订阅该策略的连接（同策略多个连接都收，非订阅连接零输出，不使用广播；`direction:"out"` 的 `ts` 为 dzweb 收到并转发 `OUTPUT_UI` 的 UTC 毫秒，`content` 为完整原文）；发送失败沿用 log tail 连续失败 3 次口径，达到后清除该连接订阅并推 `strategy_output_unsubscribed {strategy_id, reason:"send failures"}`；策略被移除（`RTN_PROCESS_CONFIG` 全量映射中条目消失或不再是策略条目）时推 `strategy_output_unsubscribed {strategy_id, reason:"strategy_removed"}` 并清订阅。这些消息按连接定向、不是镜像域：不写 `MirrorStore`、不进 `snapshot` / `td_recent`、不广播。
- **实现**：`apps/webui/ws_strategy_output.{h,cpp}` 的 `StrategyOutputSubscriptionManager`（按连接 key 维护单策略订阅；`publish_output` 仅向订阅连接发送并维护连续失败计数；`on_process_config_updated` 处理策略移除；`parse_output_ui_frame` 按 `frame_size` / `data_size` / NUL 终止且非空的 `instance_id` 校验原始帧并按 `platform::sanitize_utf8_replace` 清洗非法 UTF-8 字节）；`ws_controller.{h,cpp}` 接入 `subscribe_strategy_output` / `unsubscribe_strategy_output` 控制消息、连接关闭丢弃订阅、`forward_strategy_output`（取当前 UTC 毫秒转发输出）与 `on_rtn_process_config` 钩子；`main.cpp` 以 `router.register_raw(DZ_FRAME_OUTPUT_UI, ...)` 在监听线程解析拷贝（不捕获 `FrameView` 引用），经 `router.poster()` 投递 IO 线程调用 `forward_strategy_output`，并在 `RTN_PROCESS_CONFIG` 领域处理之后调用 `ws_ctrl->on_rtn_process_config`。策略条目的判据复用 `libs/platform/include/dztrader/platform/process.h` 的既有单一实现 `is_strategy_process_config`（`ws_controller.cpp` / `ws_strategy_output.cpp` / `strategy_controller.cpp` 共用，不另立本地副本）。控制台输入与回显（`UI_INPUT` → `strategy_output direction:"in"`）已由 #1013 落地（见「策略控制台输入与回显（#1013）」）。
- **前端**：schema `domain-payloads.schema.json` 新增 `StrategyOutputDirection` / `StrategyOutputPayload` / `StrategyOutputUnsubscribedReason` / `StrategyOutputUnsubscribedPayload` / `SubscribeStrategyOutputAck` / `UnsubscribeStrategyOutputAck` 并 `gen:types` 生成 `generated.ts`（幂等）；`types/ws.ts` 登记新消息与两个 ack、C2S 类型；`composables/wsClient.ts` 新增 `subscribeStrategyOutput` / `unsubscribeStrategyOutput`；`composables/wsHandlers.ts` 注册 `strategy_output` / `strategy_output_unsubscribed` 到 `composables/strategyConsoleLive.ts`（载荷归一校验、监听分发、`findBoundaryDuplicateHistoryId`：按方向+内容配对且限定在订阅边界时间窗内（`STRATEGY_CONSOLE_OVERLAP_WINDOW_MS = 5000`），容忍历史落库 `ts` 与实时转发 `ts` 的毫秒级差异，一行历史只消一条实时；该窗口为本票对契约「边界重复按方向与内容去重」的边界界定）；`components/strategy/StrategyConsolePanel.vue` 打开/切换策略时退订旧目标并订阅新目标、关闭/卸载退订、重连成功后重拉最新历史并重新订阅；**口径（#1173 已交付，契约 rest §4）**：实时输出与历史前端统一按时间正序展示（最旧在上、最新在下）；历史仍按服务端 `id DESC` 返回后反转成正序，实时输出与 `direction="in"` 输入回显按到达顺序追加底部；历史与实时在订阅边界重叠时仍按方向与内容去重（`findBoundaryDuplicateHistoryId` 等去重逻辑不变）；打开 / 切换策略加载最新一页后强制回到底部、发送输入后回到底部、自身输入回显（匹配待回显内容的 `direction="in"`）到达时强制回到底部并恢复跟随（即使此前已上翻）；贴底跟随（距底 ≤ 24px 自动滚到底），用户上翻后不抢滚动并显示「回到底部」入口（有新输出时可提示），点击后回底并恢复跟随；`strategy_output_unsubscribed` 清除本地订阅态并按 `reason` 在面板顶部给出含策略 ID 的可见提示（文案 `strategyErrors.ts` 的 `strategyOutputUnsubscribedReasonText`）；`role="log"` 使用 `aria-live="polite"`，`aria-label` 与窗口标题使用策略 ID；非管理员不订阅、不渲染实时输出；独立宿主与 `useStrategyConsole` 不触碰下单板单例。历史仍经 REST 游标分页读取。
- **测试**：`apps/webui/tests/ws_strategy_output_test.cpp`（订阅校验/ack/定向推送/同策略多连接/切换/退订/连续失败退订/策略移除/帧解析与 UTF-8 清洗/`WsController` 集成）；`apps/webui/tests/ws_controller_td_recent_test.cpp` 与 `strategy_controller_test.cpp` 复用共享假连接 `apps/webui/tests/fake_ws_connection.h`（已登记 `docs/unit-test-standard.md` §5.4）；前端 Vitest（`StrategyConsolePanel.spec.ts`、`StrategyConsolePanelLive.spec.ts`、`StrategyConsoleHost.spec.ts`、`wsClient.spec.ts`、`strategyErrors.spec.ts`、`strategyConsoleLive.spec.ts`：订阅/切换/关闭退订、重连重订阅与重拉历史、边界去重（历史先到/实时先到、时间窗内/外、重复实时保留）、退订提示、非管理员不订阅、不干扰下单板；#1173 新增：实时按到达顺序追加底部、边界去重顺序、24 / 25px 贴底跟随、上翻不抢滚动 + 回到底部提示与点击恢复、去重消息不计数——`StrategyConsolePanelLive.spec.ts`、`strategyConsoleLive.spec.ts`）。

## 策略控制台输入与回显（#1013，契约 rest §2.14「控制台输入」/ §4 / 契约 webui-ws §2.3 / 契约 strategy DZ_FRAME_UI_INPUT）

- **端点**：`POST /api/strategies/{id}/console/input`（仅 admin）。预检顺序：admin 403 `admin_required` → 策略目标（`category=="strategy"`）404 `strategy_not_found` → 请求体非法 JSON 400 `invalid_json` / 非对象 / 缺 `content` / `content` 非 string 400 `invalid_body` → 策略镜像 `state != Running`（缺失 / 非字符串按 `Stopped`，与列表 / 配置保存共用 `strategy_status_state` helper）409 `strategy_not_running` → `content` 超过单页上限（契约 strategy「页大小约束与单页截断」：`min(1 MiB, 通道页大小 − 帧头开销)`，与 SDK `OUTPUT_UI` 共用 `libs/strategy_api/include/dztrader/io/strategy_io_limit.h` 的常量与计算式；默认事件通道页下为 1 MiB；`ShmWriter::max_ui_input_payload()` 未就绪时按硬上限 1 MiB）400 `input_too_long`（**不静默截断**）→ 写通道未就绪 503 `{"error":"shm writer not available"}` / 写失败 503 `{"error":"shm write failed"}`（无 `code`，且**不回显**）。写帧成功则经 `ShmWriter::write_ui_input` 写 `DZ_FRAME_UI_INPUT`（ext_inst 帧，`instance_id`=策略 ID、payload=content 原样字节、`data_size=content.size()`）→ 调用注入的回显回调 → 200 `{"ok":true}`。
- **回显**：`StrategyCtrl` 构造末尾新增可选回显回调（`main.cpp` 装配为 `ws_ctrl->forward_strategy_input_echo`）；`StrategyOutputSubscriptionManager::publish_input_echo` 与 `publish_output` 共用同一订阅集合、失败计数与连续失败 3 次自动退订实现（内部 `publish(strategy_id, direction, ts, content)`）；`WsController::forward_strategy_input_echo` 取当前 UTC epoch 毫秒作为 `ts`，向订阅该策略的连接定向发 `strategy_output{direction:"in"}`（同策略多管理员连接都收，非订阅连接零输出；写帧失败不回显）。
- **前端**：`StrategyConsolePanel.vue` 底部输入区（仅 admin 面板内渲染）：`StrategyConsoleHost.vue` 从 `useStrategiesStore().strategies` 取当前策略条目，把 `state` / `enabled` / `restart_pending` 传给面板；仅 `state=Running && enabled=true` 可用，否则 textarea 与发送按钮禁用并经 `strategyConsoleInputDisabledReason` 显示可见中文原因（`role="status"` + `aria-describedby`；复用 `strategyStateDisplay` 的状态文本，缺策略条目时显示「未获取到策略状态…」）。发送经 `strategiesApi.consoleInput`（`POST .../console/input`），`content` 原样发送（不 trim、不按换行拆分、不做命令解析）；Enter 在 textarea 内换行，Ctrl/Cmd+Enter 或按钮发送。发送后**不乐观追加行**：先记待回显内容与请求序号（处理回显先于 HTTP 200 的竞态），HTTP 200 清空输入并在回显未到时显示「已发送，等待回显…」（10s 未收到回显给可见提示、不自动重发）；HTTP 失败经 `strategyConsoleInputErrorText` 展示错误（超时只提示结果未确认、不自动重试）并保留输入；回显经既有 WS `strategy_output`（`direction:"in"`）→ `strategyConsoleLive` → 面板行，按方向显示且不重复。行渲染使用「输入」/「输出」文本标签 + `>` 提示符 + 方向背景色与提示符强调色（颜色不是唯一指示）；发送输入及自身回显到达时强制回到底部并恢复贴底跟随（即使此前已上翻；回显按到达顺序追加底部）；滚动区保持 `role="log"` / `aria-live="polite"` / `aria-label`（含策略 ID）/ `tabindex="0"`。切换策略 / 卸载清理定时器与输入状态、忽略旧请求响应。
- **测试**：`apps/webui/tests/strategy_controller_test.cpp`（控制台输入权限 / 目标 / 请求体 / 非 Running 409 / 1 MiB 与 1 MB 页上限边界且不截断 / 写 `UI_INPUT` 帧实例 ID 与原样字节 / 回显回调 / 503 两态且不回显）；`apps/webui/tests/ws_strategy_output_test.cpp`（`publish_input_echo` 定向与失败计数共用、`forward_strategy_input_echo`、多管理员端到端：已订阅 admin 连接都收 `direction:"in"` 回显且发送者也收，未订阅 admin / 非 admin 零输出，非 Running / 超长不写帧不回显）；`apps/webui/tests/shm_writer_test.cpp`（`write_ui_input` 帧布局与未就绪返回 false）；`libs/strategy_api/tests/output_limit_test.cpp`（`strategy_io_max_payload` 委托后既有边界值回归）；前端 Vitest（`StrategyConsolePanelInput.spec.ts`、`StrategyConsoleHost.spec.ts`、`strategyErrors.spec.ts` 覆盖 #1013 断言；`StrategyConsolePanel.spec.ts`、`StrategyConsolePanelLive.spec.ts` 仅 mock 补 `consoleInput` 作 #1010/#1012 回归：输入区权限 / 禁用原因表 / 原样多行发送 / 不乐观追加 / 等待与 WS 回显 / 回显先到竞态 / 错误与 10s 超时 / 切换与卸载 / 可访问性与方向样式；#1173 新增：发送与自身回显强制回底、他方 `direction="in"` 不抢滚动并计数——`StrategyConsolePanelInput.spec.ts`）。

## 通知与消息中心（#1310–#1312，ADR 0098，契约 UI 通知 / webui-ws / rest §2.6）

- **来源收口（#1311，ADR 0098；已落地）**：后端主动推送 / 异步发生的业务失败一律经 `NOTIFY_UI`（必进消息中心；`popup` 只决定是否常驻 toast，API 的 `popup` 语义不变，ADR 0080）；`ORDER_REPORT` 是数据面，只更新委托状态并关闭下单板等待态，不再驱动前端 toast；已删除下单板由 `ORDER_REPORT(Rejected)` 的 `remark` 现拼「委托被拒」本地 toast（旧「重复可接受」口径作废）与 `orderTicketRejectedText` 现拼文案；改价对话框的新单被拒只按阶段显示「新单（委托编号 N）被拒」、不再把 `remark` 拼进界面（契约 webui-ws §5 第 19 条；不拼 `remark` 见 §5 第 28 条 / 《帧契约：UI 通知》来源规则）。前端仅保留纯前端校验、提交请求失败、等待态超时等本地反馈，不再从 `remark` 现拼后端失败；下单板提交回执为常驻行内文本（ADR 0080 决策 4）；产生侧 / 白名单 / toast 原则见《帧契约：UI 通知》。
- **保留拒单口径与 #1225（ADR 0093 + Amend #1303）**：CTP 拒单（`OnRspOrderInsert` / `OnErrRtnOrderInsert` 在 Ready 后 `ErrorID != 0`）继续 WARNING + `popup=true`；撤单被拒维持 `popup=false` 只进消息中心；#1225 登录重放期（账户未 Ready）拒单 / 撤单错误不产生通知，只留日志与委托处理（本轮不重开阶段门）。`OnRspError` 未匹配请求与 `OnRtnOrder.StatusMsg` 已补可检索的 WARN 诊断日志（#1310：`td rsp error unmatched` / `td rsp error stale generation` / `td rtn order status msg`，不产生 `NOTIFY_UI`）。
- **下单失败补齐（#1310，ADR 0098；已落地）**：`ReqOrderInsert` 返回非 0（整笔与部分 leg）、部分 leg 发送 / 映射失败、风控拦截（仍写既有 `DZ_FRAME_TD_RISK_REJECT` 帧，通知经统一出口 `OrderManager::reject_order` 发一条 WARN、`popup=true`、一条不重复）、本地拒单（不支持的枚举、未就绪、未知合约、暂停交易、规划 / 映射失败、无会话等）都至少产生一条 `NOTIFY_UI`，带可得定位字段（账户展示名 / 账户 ID、合约、订单引用 / 订单编号、错误码 / 原因）；定位不到本地委托时不伪造 `ORDER_REPORT` 委托行、不伪造订单。popup 原则：柜台 / 交易所拒单、`ReqOrderInsert` 发送失败（含部分 leg）、风控拦截、最终没发出 / 被拒的业务结果可 `popup=true`；本地输入 / 状态校验类默认 `popup=false` 只进消息中心；每个产生侧显式声明（沿用 `/*popup=*/` 标记与白名单逐站点登记；白名单计数 25 = 表 A 16 + 表 B 6 + 表 C 3 已在 #1310 同步，逐站点见契约 UI 通知「toast 白名单」表 C）。
- **折叠 recent 明细（#1312，ADR 0098 决策 6–7 / ADR 0064 Amend #1303；已落地）**：`NotifyCache` 折叠漏斗在 `NOTIFY_UI` 载荷（缓存 / WS / REST 同形）增加可选 recent 数组，上限 20（`NotifyCache::kRecentMax`），每项含 `timestamp`（该次事件 Unix 秒）与 `message`（该次原始正文），按发生时间稳定升序（最旧在前、同秒保持发生先后）；首次折叠以折叠前顶层 `timestamp` + 顶层 `message` 作为首项，再追加本次事件；折叠时顶层 `message` 保持首条正文、`count` 继续累计真实次数（可大于 recent 长度）、顶层 `timestamp` 更新为最近事件时间（乱序到达不回退）、只保留最近 20 条（丢弃最旧）；`count > 1` 时 recent 必须存在，`count > recent.length` 为合法状态；未折叠条目（含冷却后的新 epoch）recent 缺省、`count` 恒为 1（`add` 剥离发送侧误填的 recent 并把 count 归 1）；指纹、冷却（唯一时间参数）、缓存上限与 `popup` 语义全部不变；`GET /api/notifications` 与 WS `notify_ui` 同形并保持缓存写入顺序（旧→新）；dzweb 是唯一折叠漏斗，前端不单独维护合并明细。`NotifyDomainService` 缓存 + 广播条目逐字段一致（含 recent）；前端 store 的 `recent` 按毫秒口径解析，`foldKey` / 基线合并仍用顶层首条 `message` 对齐，`applyBaseline` / `mergeBaseline` 同步 `recent`（旧基线 count 更小不回退本地较新 `recent`）；消息中心与仪表盘消息面板共用 `composables/notifyRecent.ts` 纯函数：主展示取 recent 最新一条 + ×count、可展开最近 N 条（明细最新在前，时间沿用各面口径），无 recent（旧数据）回落顶层 `message` 且不渲染展开入口，`count > recent.length` 在展开入口旁显示「最近 N 条，共 count 次」，`count > 1` 不重复弹 toast。
- **测试接缝**：`apps/webui/tests/notify_cache_test.cpp`（折叠追加 / 上限 20 / 丢弃最旧 / 首条 `message` 不变 / 乱序插入与顶层 timestamp 不回退 / 冷却后新 epoch / 跨 account 不串 / `count > recent.length` / 未折叠剥离伪造 recent、count 归 1）、`apps/webui/tests/notify_domain_service_test.cpp`（缓存与广播同形）、`apps/webui/tests/notify_controller_test.cpp`（`GET /api/notifications` 载荷 / 字段 / 缓存顺序 / `recent` 升序 / 空缓存与禁用写入仍 200 空数组）；CTP 侧 `td_place_order_validation_test.cpp` / `td_order_report_test.cpp` / `td_api_assembly_test.cpp` 与前端 `notify.spec` / `NotifyDrawer.spec` / `DashboardView.spec` / `notifyRecent.spec` / `AppNotifyPopup.spec` / `wsHandlersNotifyUi.spec` / `wsDiscriminated.spec` / `OrderTicketPanel.spec`（断言 `ORDER_REPORT` 不自行 toast、`NOTIFY_UI` 一条时常驻 toast 不追加派生 toast）/ `orderReprice.spec` / `CancelOrderDialog.reprice.spec`（新单被拒不拼 `remark`）；真实双 toast 与 recent 展开已真栈 / 浏览器实测通过（#1311 / #1312）。

## 策略逻辑持仓镜像与启动同步屏障（#1124，契约 strategy）

- **共享纯逻辑零改动复用**：dzweb 不复制状态机，直接复用 `libs/platform/include/dztrader/platform/logical_position.h` + `libs/platform/src/logical_position.cpp` 的 `platform::LogicalPositionStore`（绝对赋值 / `net_volume == 0` 删除 / 空 `account_id` 清该策略全部 / 非空 `account_id` + 空 `instrument_id` 清该策略该账户 / 空或非法 `strategy_id` 忽略 / 按策略清空 / 按 `(account_id, instrument_id)` 聚合且保留零和键）与 `platform::parse_logical_positions_json`（全量载荷严格解析）；`libs/platform/` 无改动。
- **直收原始帧**：`DZ_FRAME_SET_LOGICAL_POSITION` 为 basic 帧（无 instance_id，策略身份在 payload `strategy_id`）。`register_logical_position_routes` 以 `register_raw` 在监听线程调用 `parse_logical_position_frame`：`frame_size < sizeof(DzFrameHeader) + sizeof(DzLogicalPosition)` 记 WARN 返回空；定长 `account_id` / `instrument_id` / `strategy_id` 按有界读取（以 NUL 或字段容量为界，不越界读相邻字段）值拷贝后经 `router.poster()` 投递 IO 线程调用 `LogicalPositionService::on_set_logical_position`；不经 master 重播，也不捕获 `FrameView` 引用。`on_set_logical_position` 以 `platform::validate_strategy_id` 校验，空/非法 `strategy_id` 记 WARN 忽略（不入缓冲、不生效）。
- **本地镜像与就绪查询**：`LogicalPositionService`（`apps/webui/logical_position_service.h` / `apps/webui/logical_position_service.cpp`）持有 `platform::LogicalPositionStore` 镜像与同步态；查询接口 `ready()`（同步完成前 `false`）、`snapshot()`、`aggregate()`、`size()` 直接委托共享纯逻辑，不进入 `MirrorStore`、无 WS 消息、无 REST 端点。未就绪时镜像为空且 `ready() == false`，消费方（#1125 / #1126）必须据 `ready()` 判定，不得把空镜像当作「无持仓」或匹配依据。
- **启动同步屏障（契约 strategy「策略逻辑持仓镜像与同步」）**：
  1. 启动首查仍由 `apps/webui/main.cpp` 既有启动序列在事件监听就绪后调 `ShmWriter::write_query_all()`（写 `DZ_FRAME_QUERY_FULL_SNAPSHOT`）；writer 就绪时随后调用 `begin_sync()` 进入同步态并安排 5 秒重试；API-only 模式（无事件通道 writer）保持逻辑持仓未就绪且不安排无查询可发的重试链。
  2. 未同步期间收到的 `SET_LOGICAL_POSITION` 由 `on_set_logical_position` 按到达顺序缓冲（不应用、镜像保持空）。
  3. `DZ_FRAME_RTN_LOGICAL_POSITIONS` 以 `register_json<nlohmann::json>`（无 instance_id）路由到 `on_rtn_logical_positions`：`parse_logical_positions_json` 校验通过后 `LogicalPositionStore::replace_all` 整体替换镜像，再按到达顺序对缓冲逐条 `apply`，随后 `synced_ = true` 并自增 generation 使已安排的待触发重试失效；`{"positions":[]}` 是合法就绪空镜像。
  4. 非法全量载荷（缺失/非数组 `positions`、字段缺失或类型错误、零值/重复键、空账户或非法 `strategy_id` 等）记 WARN 丢弃，不改变镜像、不丢缓冲、保持未就绪；随后合法全量帧仍能完成同步。
  5. 同步完成后再次到达的全量帧幂等忽略（不替换、不回滚、不重放）。
  6. 等待全量帧超时后按 `kLogicalPositionSyncRetryMs`（5000 ms）经注入的 `RetryScheduler` 重试发送既有 `QUERY_FULL_SNAPSHOT` 并保持缓冲与未就绪；生产在 `main.cpp` 注入 `io_timeout_scheduler`（启动前首次安排会兜底到主循环，到点后经 `router.poster()` 投递回 IO 线程再执行，正常运行期与帧 handler 同线程访问服务状态；启动窗口沿用既有 FrameRouter 主循环兜底语义）与 `write_query_all()` 查询发送器；`begin_sync()` 幂等（不重复安排首链）。
- **进程退出清理**：`DZ_FRAME_RTN_PROCESS_STATUS` 在 `process_domain->on_rtn_process_status` 之后调用 `on_process_status`：`state != Running`（`Stopped` / `Crashed` / `Starting` / `Stopping` 等）即 `clear_strategy` 清除该策略全部条目，`Running` 保留；解析失败 WARN 忽略，不按 `process_config` 是否已知 gate。`DZ_FRAME_RTN_PROCESS_CONFIG` 在 `process_domain->on_rtn_process_config` 之后调用 `on_process_config`：服务自行维护上一份策略 ID 集合（`platform::is_strategy_process_config`，`category == "strategy"`），策略条目消失时已同步立即清除、未同步记入待清理集合，重新出现的 ID 从待清理集合移除；已同步后每次全量配置还会清除镜像中已不在注册策略集的策略（覆盖 master 快照先写 `RTN_LOGICAL_POSITIONS` 再写 `RTN_PROCESS_CONFIG` 的真实帧序）；非策略条目消失不影响逻辑持仓，非对象载荷 WARN 忽略。同步完成后立即执行清理：先清除同步期间被移除的策略，再对镜像中当前出现的策略查 `ProcessMirror::get_status`，有状态且非 Running 即清除（状态镜像查不到的策略不误清）。清理清到条目时记 INFO（含 `strategy_id`、状态或原因、`entries`）。
- **边界**：不新增周期心跳、不持久化、不改策略 SDK、不改 `apps/ctp/md/`、不实现 #1125 / #1126 的 `system_alerts` 评估或匹配逻辑。
- **测试**：`apps/webui/tests/logical_position_service_test.cpp`（gtest suite `LogicalPositionServiceTest`，CMake glob 自动生成 target dzweb_logical_position_service_test）：basic 帧解码（字段与净手数、短帧拒绝、满容量无 NUL 的有界读取）；同步后实时语义（手写期望的覆盖 / `net_volume == 0` 删除 / 通配清零 / 空与非法策略忽略 / 聚合保留零和键）；启动屏障（未就绪缓冲、全量替换 + 按序重放、重复全量忽略、非法全量不破坏镜像与缓冲、空镜像就绪）；5 秒重试（假调度器、计数查询发送器、同步后挂起回调不发查询也不重排、`begin_sync` 幂等、无调度器降级）；进程清理（非 Running 各状态 / Running 保留 / 同步后清理非 Running 与移除策略 / 状态镜像缺失不误清 / 配置移除与重注册 / 首次配置即缺策略的核对清除 / 非法状态与配置载荷）；`FrameRouter` 帧路由（basic 帧投递 IO 线程、全量 ext JSON 帧、短帧与非法策略与截断 JSON 不崩不生效）。

## 后台评估与 system_alerts 镜像域（#1125 / #1126，契约 webui-ws §2.6 / ADR 0091 决策 4/5/6/7）

- **服务与出口**：`SystemAlertsService`（`apps/webui/system_alerts_service.h` / `.cpp`）维护固定实例 `dztraderd` 的 `system_alerts` 镜像域（`MirrorStore::update`）并广播同名 WS 全量消息 `system_alerts`（`WsBroadcaster::broadcast("system_alerts", "", payload)`，`instance_id` 为空，契约 webui-ws §2.2）；连接 `snapshot` 自动包含 `dztraderd.system_alerts`（`MirrorStore` 全量视图）；**不新增 REST 端点**、不进 `td_recent`。载荷：`evaluated_at`（注入时钟 Unix 毫秒）、`positions_ready`、可选 `positions_reason`（`positions_ready=false` 时出现：逻辑持仓未就绪 `logical_positions_not_ready`、逻辑就绪但交易库不可读 `trade_db_unavailable`；`positions_ready=true` 时省略）、`checks.{md,td,stg}`、`positions`（`positions_ready=false` 时为空数组；就绪且交易库可读时为真实匹配结果，按 `(account_id, instrument_id)` 升序）。`checks.stg` 由持仓匹配产出（见下），逻辑未就绪/交易库不可读时 `unknown` 附原因 issue（`stg_logical_positions_not_ready` / `stg_trade_db_unavailable`），**不得**伪造 0 或匹配；逻辑未就绪优先（不查交易库）。
- **持仓匹配纯口径（#1126）**：`apps/webui/position_matching.h` / `.cpp`（无 I/O、无锁、无日志）：输入实际持仓行 `ActualPositionRow{account_id, instrument_id, direction, volume}`、有快照的账户集合、`LogicalPositionService::aggregate()` 聚合条目与仪表盘账户范围，输出升序 `PositionMatch` 与 `SystemAlertCheck stg`。口径：`actual_net = Σ Long.volume − Σ Short.volume + Σ Net.volume`（`volume` 含冻结、**不扣** `frozen_volume`；`Net` 行按行 `volume` 兼容计入）；`strategy_net = Σ L_i`（多策略求和，零和键仍输出）；`position_diff = strategy_net − actual_net`（正 = 需买、负 = 需卖、`0` 即匹配、**无容差**）；净仓/差值用 64 位整数。纳入 = 锚点日任一 `volume > 0` 实际行（Long/Short/Unknown/Net）或 `aggregate()` 出现该键（零条目已被 store 删除 ⇒ 「键存在」等价于「任一策略在该键非零」）；锁仓（多空相等、净 0）且策略全 0 仍纳入并 `matched`；未挂策略账户、离线/未启用账户（只要在仪表盘账户范围内）纳入；仅策略非零（无实际行）合成为 `actual_net=0` 的 `mismatched`；策略键同样按账户范围过滤（范围外/已删除账户不输出）。`direction` 容错解析数字文本（`"1"`/`"-1"`/`"0"`/`"-128"`，TEXT affinity 列存储形态）与名称文本（`"Long"`/`"Short"`/`"Net"`/`"Unknown"`），其余为不可识别方向；`Unknown` 方向或不可识别方向的非零行 → `actual_net=null`、`position_diff=null`、`status="mismatched"`、`unknown_direction=true`（不折算 0、不判 `matched`）；无快照账户（不在锚点日映射）且有策略键 → `actual_net=null`、`position_diff=null`、`status="unknown"`（不宣称匹配）；`unknown_direction` 仅在 true 时输出（schema 可缺省）。
- **只读交易库数据源（#1126）**：`apps/webui/position_matching_source.h` / `.cpp`：`TdReadConnection::open(trade_db_path, kTdReadBusyTimeoutMs)`（200ms busy_timeout + schema 版本校验）→ `td_account_anchor_days`（`positions` 与 `trading_accounts` 取各账户 `MAX(date)`）→ `td_anchor_pairs`（复用 `td_account_scope.h` 唯一实现）→ 查 `positions` 中锚点日 `p.volume > 0` 的 `(account_id, instrument_id, direction, volume)` 行；无快照账户 = 不在锚点日映射中的范围账户。不新增持仓记录镜像（ADR 0043）、不 JOIN 行情库。失败（路径未配置 / 库不存在 / schema 版本不符 / 打开失败 / 繁忙 / 查询失败）返回中文可读原因与原因码。**账户范围单点**：`td_account_scope.h` 的 `td_dashboard_account_scope(registry, online_accounts)`（注册表非空且 `available()` 时 `account_ids()`，否则 `online_accounts`），`TdCtrl::dashboard_account_scope` 与 `SystemAlertsService` 共用（`TdCtrl` 行为不变；服务在线集合取 `options_.online_accounts()`，空 provider → 空集合）。
- **STG 检查与跃迁**：逐项 issue key（稳定 snake_case）：`stg_position_mismatch_<account_id>_<instrument_id>`（warn）、`stg_position_unknown_direction_<account_id>_<instrument_id>`（warn）、`stg_position_unknown_<account_id>_<instrument_id>`（unknown）；中文文本按《帧契约：UI 通知》「文案规范」（中文自然句、状态用中文界面词、保留账户 / 合约 / 实际净仓 / 策略净仓 / 差值等细节；不可判定时写「不可判定」，不展示裸 `null`）。`checks.stg.level` 由 `make_system_alert_check(issues)` 聚合：任一 warn → `warn`（同时输出全部逐项 issues）；否则任一 unknown → `unknown`；否则 `normal`（全部已评估项匹配、issues 为空，含 0 项）。`stg` 跃迁复用既有通知逻辑：非 warn → warn 写一条（摘要按《帧契约：UI 通知》「文案规范」与 spec #1228 模板：`策略持仓不匹配：账户 <账户 ID 列表> 共 <N> 个合约`，多账户用顿号分隔，`N` 为该检查内 warning 级 `(账户, 合约)` 总数，不带引导语；`issues[].text` 保留逐项细节），连续 warn 不重复，恢复后再 warn 可再写，unknown 跃迁不写（#1237 已落地：`SystemAlertsService` 按 warn 级 issue 聚合摘要，多账户顿号升序、`N` 为 warning 级 `(账户, 合约)` 总数）。
- **调度**：`start()`（main 在 `write_query_all()`/`begin_sync()` 之后调用）安排 0ms 首评与 30 秒周期兜底（兜底到期评估后重新安排下一次）；任一触发调用 `touch()` 重置同一个 5 秒滑动去抖（`debounce_generation_` 使旧定时器回调到期 no-op，仅最新代执行评估）；全部在 IO 线程串行执行——生产 `main.cpp` 用 `io_timeout_scheduler` + `router.poster()` 回投 IO 线程（与逻辑持仓重试链同款），时钟/定时器/通知/在线账户集合/交易库路径经 `SystemAlertsOptions` 注入（空 timer 不安排定时器、空 notify 不发通知、空 online_accounts 无在线信号、空 clock 回退 `system_clock`、空 `trade_db_path` 或空串 = 交易库路径未配置 → `trade_db_unavailable`；`main.cpp` 注入既有 `trade_db_path_cb`）；每次评估产出完整替换载荷，相对最近已发布载荷（忽略顶层 `evaluated_at`）内容变化才更新镜像并广播；无变化不重复广播、镜像保持最近已发布载荷（`last_published_`、`snapshot` 可恢复）。
- **触发源接入**：`FrameRouter` 新增只读 `add_observer`——`handlers_` 的每帧唯一 handler 覆盖语义不变，`dispatch` 在既有 handler 之后按注册顺序对观察者回调帧类型（监听线程只读）；`register_system_alerts_triggers`（main 在路由注册末尾调用）过滤触发帧并经 `router.poster()` 投 IO 线程 `touch()`（不重注册帧、不覆盖既有 handler、不在监听线程改服务状态）。触发帧（`is_system_alerts_trigger_frame` 精确集合）：`ORDER_REPORT` / `TRADE_REPORT` / `POSITION_INFO` / `TRADING_ACCOUNT`（委托/成交/持仓/资金变化）、`ACCOUNT_STATUS`（账户登录状态）、`SET_LOGICAL_POSITION` / `RTN_LOGICAL_POSITIONS`（策略逻辑持仓变化）、`RTN_PROCESS_CONFIG` / `RTN_PROCESS_STATUS`（进程配置/状态，含策略增删启停崩溃与网关进程）、`RTN_AUTO_LOGIN`、`RTN_MD_STATUS` / `RTN_PROGRESS`（MD 状态与登录进度）、`TD_RTN_CONFIG` / `TD_RTN_STATUS`（TD 配置/账户细状态）。
- **登录窗口检查（MD/TD）**：纯逻辑在 `apps/webui/system_alerts_checks.h` / `.cpp`（`match_login_window` / `evaluate_md_login_check` / `evaluate_td_login_check`：输入为镜像快照与当前 Unix 秒，按进程本地时区换算本地 `HH:MM`，可确定性单测）。口径：仅当 `auto_login.enabled=true` 且本地时间位于任一 `[login_time, logout_time)` 会话区间（含跨午夜 `[login_time, 24:00) ∪ [00:00, logout_time)`，`[00:00, logout)` 的区间起点回溯前一天；多区间重叠取最近开始）才检查；从当前区间 `login_time` 起 60 秒宽限（`elapsed < 60` 宽限，恰 60 告警）；宽限后仍未就绪/区间内掉线（未 Ready）→ `warn`；失败态立即 `warn` 不等宽限（MD：`progress` 停在登录链中间态 `current > min` 且 `md_status.last_error` 非空；TD：`td_status.state` ∈ 五失败态 `AuthFailed`/`LoginFailed`/`SettlementConfirmFailed`/`InstrumentsLoadFailed`/`PositionQueryFailed`）；区间外或 `enabled=false` 不告警；TD 仅检查注册表 `enabled=true` 账户（禁用账户跳过）；MD 就绪 = `progress` 确定进度（`max > min`）且 `current >= max`，TD 就绪 = 在线（Ready）账户集合含该账户或 `td_status.state == "Ready"`；无排程/状态/进度镜像或网关集合为空 → `unknown`（`md_no_gateway` / `td_no_gateway`），不伪装正常。网关集合 = `process_config` 的 `dzmd_*`/`dztd_*` ∪ 含相关域的 `dzmd_*`/`dztd_*` 镜像实例 ∪ TD 注册表网关；`issues` 含稳定 key（按网关/账户冻结，如 `md_login_failed_<gateway>`、`md_status_missing_<gateway>`、`td_account_login_failed_<account_id>`、`td_account_not_ready_<account_id>`）与可读中文 `text`（按《帧契约：UI 通知》「文案规范」，中文状态词、使用「交易接口 / 行情源」术语、去 `state=` / 网关进程名 / 机器结构，保留账户 / 合约 / 状态 / 进度 / 失败原因等排障细节；`key` / `level` 不变）；同一网关/账户按首个命中分支产出唯一 issue。warn 摘要按《帧契约：UI 通知》「文案规范」与 spec #1228 模板：`交易账户登录未就绪：<账户 ID 列表> 已超过登录宽限期` / `交易账户登录失败：<账户 ID 列表>`，行情源同型（`行情源登录未就绪：...` / `行情源登录失败：...`）；同检查两类同时出现时固定按「登录失败」→「未就绪」用 `；` 连接，账户 ID 升序、顿号分隔（#1237 已落地：登录窗口检查 `issues[].text` 已按上述规范改写（不再含网关进程名 / `state=` / 英文状态枚举），`SystemAlertIssue::detail` 携带结构化细节供摘要与日志使用且不进入载荷；行情源断开原因等其它行情源通知文案由 #1239 另行处理）。
- **跃迁消息中心**：`evaluate_now` 为 `md`/`td`/`stg` 各记录上一轮检查级别（初始未见）；仅当从非异常（`normal`/`unknown`/未见）变为 `warn` 时，直调既有 `NotifyDomainService::on_notify_ui`（main 注入 `notify_domain->on_notify_ui`，与第三方导入通知同款：缓存 + WS 广播 + `/api/notifications` 基线一次满足，API-only 可用），写一条 `{source:"dzweb", level:"warning", message:<按《帧契约：UI 通知》「文案规范」的中文摘要（同类聚合、不带引导语，含本项检查全部 warn 级问题）>, timestamp:<clock 当前 Unix 秒>, popup:false}`（不含 `account_id`/`count`，`count=1` 由 `NotifyDomainService` 补）；连续 `warn` 不重复写，恢复后再次进入 `warn` 可再写，`unknown` 跃迁不写；不弹 toast、不改既有进程通知口径。
- **检查细节日志（#1237 已落地；spec #1228）**：每次检查首次从非 warn 转入 warn（与通知同一事件）时额外写一条结构化 WARN 日志（英文 `prose | k=v`）：`system alerts check entered warn | check=<md|td|stg> warn_count=<N>` 后按 warn 级 issue 顺序附 `issue_<i>_key`、`gateway`、`account`、`instrument`、`state`（TD 英文细状态）、`stage`（MD 进度说明，自由文本双引号）、`progress`（当前/总）、`actual_net` / `strategy_net` / `position_diff`、`unknown_direction`、`error_code` / `error_message`（原始失败原因，自由文本双引号）；只含 warn 级 issue，不写 `issues[].text` 与中文通知正文；持续 warn 期间不重复写，unknown 不写，既有 INFO / DEBUG 日志保留。
- **边界**：不改前端（`system_alerts` store、顶栏四态徽章/明细、仪表盘持仓列消费属 #1127 / #1128）；不改契约/schema/其它组件文档、不改 `apps/ctp/md/`、不改 `libs/platform/`、不新增 REST 端点、不新增持仓记录镜像或 WS 形状。
- **测试**：`apps/webui/tests/position_matching_test.cpp`（suite `PositionMatchingTest` 17 例 + `PositionMatchingSourceTest` 8 例：净仓公式 Long/Short/Net、差值符号与无容差、多策略求和与零和键、锁仓净 0 纳入匹配、未挂策略账户、策略单边合成 `actual_net=0`、离线/未启用范围包含、`Unknown`/不可识别方向保守不匹配与不折算 0、无快照账户 `unknown` 与无策略不产行、`(account_id, instrument_id)` 升序、范围外实际行/策略键过滤、STG issues/level 与混合聚合、JSON 形状与 `unknown_direction` 仅在 true 时输出、`td_dashboard_account_scope` 注册表可用/不可用/空指针三分支、`position_source_open_failure_text` 原因码→中文文案全分支（not_found/schema_mismatch/open_failed/busy/query_failed/未知码兜底）；数据源真 schema `tdstore::ensure_trade_db` + 共享行夹具：各账户锚点日（`positions` 与 `trading_accounts` 取 `MAX`）/非锚点日排除/`volume=0` 排除/frozen 不影响/账户范围过滤/无快照账户与 trading_accounts-only 快照/原始文本方向行（共享行夹具 `direction_text` 覆盖）/缺库与空路径与 schema 不符与缺表查询失败的原因码与中文原因）；`apps/webui/tests/system_alerts_checks_test.cpp`（suite `SystemAlertsChecksTest`，33 例：区间匹配/跨午夜/宽限 59s 与 60s/非法配置/重叠区间；issues 聚合与 JSON 形状；MD 与 TD 的 enabled/disabled、日内/跨午夜、宽限、失败态立即、未 Ready/掉线、区间外、TD 仅启用账户、缺排程/状态/进度 unknown、多网关/多账户顺序与聚合；#1237 新文案断言含 `state=` / 英文状态枚举 / 网关进程名负向）；`apps/webui/tests/system_alerts_service_test.cpp`（suite `SystemAlertsServiceTest`，41 例：启动 0ms/幂等/30s 兜底自续、无 timer 与默认时钟降级、5s 滑动去抖代数、逻辑未就绪与交易库不可读降级（`positions_ready=false`/`positions=[]`/STG unknown + 原因 issue：`logical_positions_not_ready` 优先于 `trade_db_unavailable`、缺库与空路径文本）、就绪时真实 `positions`/`checks.stg` 输出并省略 `positions_reason`（匹配 normal、不匹配 warn、未知 unknown、0 项 normal）、在线集合回退范围与已删除账户排除、注册表内禁用/离线账户纳入、镜像/snapshot/WS 广播与内容不变不重播、md/td/stg 跃迁重复/恢复/unknown 不写/无 notify sink（#1237 新摘要模板：TD/MD 登录失败→未就绪合并与排序、STG 账户 + 合约数、两个 spec #1228 示例逐字；首次转入 warn 的结构化 WARN 日志捕获：全部 warn issue 细节、持续 warn 不重复、unknown 不写、既有 INFO 保留）、输入收集与登录窗口检查、触发帧精确集合、FrameRouter 观察者不覆盖既有 handler 且经 poster 投 IO 线程合并多触发）；`apps/webui/tests/frame_router_test.cpp`（`ObserversRunAfterHandlerWithoutReplacingIt`：观察者按注册顺序在 handler 之后收到帧类型、未注册帧也通知、handler 不被替换）。CMake glob 自动生成测试 target dzweb_position_matching_test / dzweb_system_alerts_checks_test / dzweb_system_alerts_service_test；`position_matching_test` 与 `system_alerts_service_test` 链接 `dztdstore` 以用真 schema 建库（CMake 真 schema 建库条件扩展）。

## 前端壳层：侧栏持久化与导航图标（#1305）

- **侧栏形态与宽度**：桌面展开 220px、折叠 rail 56px、`<768px` 离屏抽屉 260px 与断点（`≥768px` 桌面双列 / `<768px` 抽屉）保持不变（`apps/webui/frontend/src/assets/css/layout.css`）。
- **折叠持久化**：桌面折叠状态按用户本地持久化（键 `dztrader:sidebar-collapsed:v1:<user_id>`，未识别用户回退无后缀键；实现 `apps/webui/frontend/src/composables/sidebarCollapse.ts`），刷新 / 重进恢复；移动端不使用也不持久化该偏好。
- **移动抽屉可访问性**：关闭态抽屉带 `inert` / `aria-hidden`（不进入 Tab 序列与无障碍树），打开态移除；品牌行控件在移动端改为「关闭侧边栏」按钮（复用 `close-medium` 图标，不新增 SVG），桌面 / 平板仍是折叠 / 展开开关；抽屉由关到开时焦点移入抽屉（品牌 / 关闭控件），关闭时焦点归还顶栏触发按钮。
- **导航图标 A 版**：按 GLOSSARY「导航图标」语义映射——行情源 `ArrowWallRight`→`connector_added`、策略管理 `automation`→`workflow`、风控 `context`→`warning_line`、日志 `figma`→`document`；其余一级导航保留（仪表盘 `dashboard`、交易账户 `profile`、交易数据 `Bar-list`、数据管理 `storage`、资源监控 `monitor-filled`、访问控制 `shield`、系统设置 `settings`），用户菜单 关于 `info`、修改密码 `Lock`、下单 `Send`、登出 `logout`；不新增 SVG。

## 监听与暴露面（#201）

| 项 | 现状 |
|---|---|
| 默认监听 | `server.listen = "0.0.0.0"` + `server.port = 8080`（`webui.json`，缺失时自动生成） |
| 传输 | **无 TLS**：只有 `addListener`，不加载证书；口令 / 访问令牌 / 刷新令牌 / REST / WS 全为明文 |
| 凭证 | 访问令牌（JWT）与刷新令牌都由前端存 `localStorage`（`jwt_token` / `refresh_token` 键；刷新逻辑见「登录态续期与刷新令牌」）；默认管理员口令 `88888888` |
| 运行期可改 | **否**：`listen` / `port` 仅在启动时读取，改配置文件后重启生效（UI 上「不可变，改配置文件重启生效」标签准确） |
| 启动告警 | 非回环监听时打一条 WARN（逐字文案见下方「告警日志」） |

**默认值不改**是维护者 2026-10-29 的决定（局域网多机盯盘），本组件文档只固化事实与告警口径：

- 回环判定唯一入口是 `is_loopback_listen`（`config.cpp`）：只认 `localhost`、IPv4 `127.0.0.0/8`
  字面量、IPv6 `::1`（含 `0:0:0:0:0:0:0:1` 与 `[...]` 形式）；通配地址（`0.0.0.0` / `::`）、
  其他网卡地址、其他主机名、空串与带端口写法一律判为暴露 —— 方向保守，宁可多报不可漏报。
- WARN 是**纯可观测性**：不改变监听地址、不改变退出码、不影响 `/health` 与 API-only 降级路径。
- `webui.json` 自动生成时 `server._comment` 写明风险与改法（JSON 无注释语法，加载器忽略未知键）。
  注意它只在**首次生成**时写入：已存在的配置文件不会补注释（存量部署需手工加）。
- 反向代理 TLS 不属于本组件范围（需另立 ADR）；口令处理见下方「口令与会话（#202）」。

### 告警日志

`listen` 非回环时，`addListener` 之前打一条（日志文本的唯一真相源是本文件；README 只描述语义）。
下面是**节选**——真实行还带时间戳、`file=main.cpp:<行号>`、`pid`、`tid` 等固定字段，控制台
pattern 与文件 pattern 也不同（见 `libs/log/include/dztrader/log/log.h`）：

```text
webui management plane exposed to network | listen=0.0.0.0 port=8080 tls=disabled advice="use 127.0.0.1 for local-only access, or a strong password, network isolation, or a TLS reverse proxy"
```

- `listen` 为回环地址（如 `127.0.0.1`）时**不打**该行。
- **受 `webui.json` 的 `log.level` 约束**：该 WARN 在 `LogConfig::load()` 应用日志级别之后发出，
  因此把级别设成 `error` 时它会被静默丢弃——这是刻意不绕过日志级别的结果（告警不该比用户设定的
  日志策略更吵），需要时把级别调回 `info`/`warning`（默认即 `info`）。
- 默认口令告警（`default admin password in use`）是另一条独立 WARN，两者互不替代。
  该行**不回显口令值**（#202），只说事实与改法。

## 口令与会话（#202）

维护者 2026-10-31 拍板的四条决策，落在这里作为**行为真相源**（跨进程可观察语义在契约
[rest](../frame_contracts/rest.md) §1/§2.1/§2.2 与 [webui-ws](../frame_contracts/webui-ws.md) §1/§2.3）：

| 项 | 决定 | 实现位置 |
|---|---|---|
| 口令强度 | 最小长度 **12**，纯长度策略（不强制复杂度）；**服务端强制**，前端只提示 | `password_policy.h` 的 `kMinPasswordLength` / `is_password_acceptable` |
| 自助改密 | 必须校验**旧密码**；管理员重置**不需要**旧密码（admin 已鉴权，属正常设计） | `user_controller.cpp` `change_password` / `reset_password` |
| 默认口令 | **保留** `88888888` + 首次登录强制改密（不改成安装随机生成） | `db_init.cpp` / `main.cpp` 启动时按实际 hash 置位 |
| 会话吊销 | **token 版本号**：访问令牌（JWT）带 `ver` claim；改密 / 管理员重置 / 禁用 / 角色变更（至少 admin→非 admin）/ 登出（持有效刷新令牌）使 `users.token_version` 自增，刷新令牌随之整体失效（登出另吊销该用户全部刷新行并踢 WS；访问令牌失效表现为 WS auth failed、REST 401、刷新 401 invalid_refresh_token）；删除用户清理其刷新行 | `jwt.cpp` `jwt_sign`/`jwt_verify`、`session_guard.h` `check_session`、刷新令牌表（`platform.db`） |

要点：

- **强度常量只有一处**：`kMinPasswordLength`。默认可令 `88888888` 只有 8 位，因此**改密后无法
  再设回默认口令**；旧实现里「改回默认口令 → 重置 ack 标志」的分支随之成为不可达代码并被删除。
- **强制改密是后端门禁**：`must_change_password=1` 的账户除 `POST /api/auth/change-password`、
  `GET /api/user/me` 与免鉴权跳过路径（刷新 / 登出）外，全部 `/api/*` 回 403 `password_change_required`；WS 直接拒连。
  前端弹窗只是让路径可走完，**不是**安全边界（契约 rest §1）。
- **自助改密会让当前会话失效**（后端自增 `token_version` 并踢掉该用户全部 WS 连接），
  前端改密成功后必须 `logout` 并回登录页——这是协议要求，不是体验细节。
- **默认口令告白名单一来源**：文案常量 `kDefaultPasswordWarningMessage`（`config.h`），
  REST 登录响应与 WS `default_password_warning` 都下发它，前端只展示不拼接（#202 之前
  两端各写一份 `88888888` 文案，改一端必漂移）。
- **升级影响**：新增 `users.token_version` / `users.must_change_password` 两列（`db_init.cpp`
  幂等迁移，默认 0）。存量 token 无 `ver` claim，按 0 解释，与迁移后 DB 默认值相等 →
  升级**不会**把全部存量会话打成 401；`must_change_password` 默认 0 也不改存量用户行为。

### listen 的取值约束

`server.listen` 直接交给 drogon 的 `addListener`，而 drogon **只接受 IP 字面量**：主机名
（含 `localhost`）与 `[...]` 方括号写法会在启动期 FATAL 退出
（`Failed to parse IP address ... - ListenerManager.cc`），进程以非零码结束、不会降级。
可用的回环写法是 `127.0.0.1`（或 `127.0.0.0/8` 内其他地址）与 `::1`；通配写法是 `0.0.0.0` 与 `::`。
`is_loopback_listen` 判的是「语义上是否仅本机可达」，**不**替代这项取值校验——本票不加启动前
校验，写错仍然是启动失败（与改动前一致）。

## 登录态续期与刷新令牌（后端 #1181 / 前端 #1182 / WS 客户端 #1183，ADR 0094，契约 rest §1/§2.1/§2.7）

**后端实现（#1181；ADR 0094）**：WebUI 在既有访问令牌（HS256 JWT，`sub` / `ver` / `exp`）之外成对签发刷新令牌。刷新令牌是服务端生成的高熵不透明随机串、不经 JWT 签名；服务端只在 `platform.db` 保存其 SHA-256 哈希与元数据（见「平台库（platform.db）建库」的刷新令牌表），永不明文落库、进日志或越过响应体泄露。

- **登录响应**：`POST /api/login` 成功响应在既有字段外返回 refresh_token（字符串）与 refresh_expires_in（秒）；其余字段与错误形状不变。
- **刷新端点**：`POST /api/auth/refresh`（免 Bearer，全局 JWT advice 跳过路径）。请求体为 JSON 对象 `{ "refresh_token": "<string>" }`；非法 JSON / 非对象 / 字段缺失或类型错 → 400 `{"error":"bad request"}`（无 `code`）；刷新失败（未知、已轮换、过期、已吊销、token_version 不符、用户禁用 / 不存在）→ 401 `{"error":"invalid refresh token"}`，code 为 invalid_refresh_token；成功 → 200 返回 `{"token","expires_in","refresh_token","refresh_expires_in"}`，旧刷新令牌行标记 revoked_at 与 replaced_by、插入新行（同一 token_version）。
- **登出端点**：`POST /api/auth/logout`（免 Bearer，全局 JWT advice 跳过路径）。请求体同刷新端点；即使令牌已失效也幂等回 200 `{"ok":true}`；若令牌有效则该用户 token_version 自增（全部既有访问令牌与刷新令牌失效）、吊销其全部刷新令牌行，并沿既有 `kick_user` 通道踢 WS 下线；请求体非对象 / 缺字段 / 类型错 → 400 `{"error":"bad request"}`。
- **失效联动**：改密、管理员重置、禁用用户沿用既有 token_version 自增使刷新令牌失效；角色变更（至少 admin→非 admin）自增 token_version 并保留既有 `kick_user`；删除用户时清理其刷新行（`Repository::delete_user`）。强制改密（`must_change_password`）门禁不作用于免鉴权跳过路径。
- **配置**：`webui.json` 的 `[auth]` 含 refresh_ttl_sec，默认 604800 秒（7 天）、允许范围 3600–2592000 秒（1 小时–30 天），默认配置生成包含该字段；`GET/PUT /api/settings/webui` 读写 refresh_ttl_sec，与 `token_ttl_sec` 同类并热生效（下次签发 / 刷新按新值计算）；非法值按既有设置校验形状拒绝（400 无 `code`）。`token_ttl_sec` 保持默认 3600 秒、范围 60–604800 秒不变。前端系统设置「WebUI」页签提供 `refresh_ttl_sec` 数字控件（与 `token_ttl_sec` 同口径：默认 604800、范围 3600–2592000，纳入未保存改动判据与保存请求体）。
- **前端（#1182）**：访问令牌与刷新令牌都由前端存 `localStorage`（`jwt_token` / `refresh_token`；访问令牌续期时点从 JWT payload 的 `iat` / `exp` 解码恢复，不新增持久化键）；登录成功同时写两个令牌，登出先尽力调用 `POST /api/auth/logout`（带当前刷新令牌，失败不阻塞本地清理）再清空两个令牌、`user_info` 与强制改密标记。共享刷新模块 `apps/webui/frontend/src/api/authRefresh.ts` 是唯一实现（`api/client.ts` / `stores/auth.ts` / WS 客户端 `wsClient.ts` 复用）：到期前主动刷新（到期前 60 秒或有效期 80% 中较早者，短 TTL 以半衰期兜底）、标签页内并发 401 单飞、每次刷新前从 `localStorage` 重读刷新令牌、刷新成功写回两个令牌并经 `storage` 事件同步其它标签页；刷新返回 401 时重读 `localStorage`，若其它标签页已写入新刷新令牌则用新令牌重试一次，仍失败才判会话失效。除登录 / 刷新 / 登出外，REST 请求遇 401 先静默刷新并重试原请求一次；刷新失败（刷新令牌过期 / 被吊销 / 被拒，或本地无刷新令牌）或重试仍 401 才清空两个令牌与用户信息并跳 `/login`，网络错误 / 超时 / 5xx 不清会话；刷新 / 登出端点自身 401 不触发递归刷新，登录 401 仍按凭据错误处理。`isAuthenticated` 仍以本地访问令牌存在判断（访问令牌过期但刷新令牌仍在时不提前跳登录，由首次 REST / WS 触发刷新；页面刷新后从 `localStorage` 恢复令牌与登录态）。WS 侧行为见下条「WS 客户端（#1183）」。
- **WS 客户端（#1183）**：`apps/webui/frontend/src/composables/wsClient.ts` 收到 `error` 消息 `auth failed` 时先静默关闭旧连接并调用共享 `refreshAccessToken()` 刷新一次再重连——刷新成功用新访问令牌立即重连（重连后再次 `auth failed` 才调 `expireSession()` 清会话并停止重连，不二次刷新）；刷新 `invalid` 由共享模块清会话并跳 `/login`（客户端只 `disconnect()`，不调用 `logout()`、不发 `/api/auth/logout`）；刷新 `transient` 不清会话，按既有退避继续重连。普通关闭（网络断开、服务端重启、休眠 / 页面隐藏）永不清会话；每次建连读取最新 `jwt_token`；`onopen` 重置退避并刷新当前用户（401 走共享刷新重试）；退避沿用 3s×2ⁿ（最多 5 次，耗尽 `failed` 后 30s 归零重试）并叠加 `[0, 50%)` 随机抖动（30s 恢复定时器不加抖动）；注册 `visibilitychange`（仅 visible）、`focus`、`online` 监听，未 OPEN 或距上次 pong 超 65s 时关闭旧连接、重置退避并立即重连，OPEN 且心跳陈旧（>30s）时立即补发一次 ping；监听器幂等绑定并随 `disconnect()` 解绑。

## 断线重连后的数据面恢复（ADR 0096，契约 webui-ws §5 第 26 条 / §6；实现票 #1234–#1236，#1234 / #1235 / #1236 已落地）

- **重连成功定义**：WS 重连成功 = 连接恢复 + 数据面恢复完成（ADR 0096 决策 1）。连接层（退避 / 探活 / 令牌恢复 / `snapshot` + `td_recent`）沿用 ADR 0094 与「登录态续期与刷新令牌」节，保持不变。
- **统一恢复入口**：连接恢复路径触发一次统一的数据面恢复入口；各 REST 基线 store 注册刷新回调，只在自身已初始化（页面已打开 / 已有数据请求）时执行；未打开的页面不请求、不轮询；同一次重连同一数据源只刷新一次；各 store 既有退避重试 / 轮询保留。不新增后端端点、帧、配置项或服务端每连接出站缓冲。实现落点：`apps/webui/frontend/src/composables/dataRecovery.ts` 的 `registerDataRecoverySource`（注册已初始化数据源的 `id` / `isInitialized` / `refresh`）与 `runDataRecovery`（WS `onopen` 触发，同一次恢复对同一数据源单飞一次）；策略卡片重试按钮、策略/交易账户恢复与交易四类基线回归（#1234 已落地）；数据浏览器、系统设置、访问控制全部分区、监控历史 / 趋势、数据提供商凭据 / 导入向导、交易数据页初始化接入（#1235 已落地）；通知基线补拉与日志文件列表 / 当前内容 / 已打开 tail 接入（#1236 已落地）。
- **#1235 落地面板**：数据浏览器（表清单 + 当前表/排序/过滤第一页）、系统设置（master / webui）、访问控制全部分区（用户 / 安全配置 / 黑名单 / 白名单 / 登录历史第 1 页；已加载后重连失败保留既有分区数据，首次加载失败仍清空）、监控历史 / 趋势、数据提供商凭据（提供商目录静默刷新：保留展开态 / 未保存草稿，失败保留既有行）、导入向导（目录静默重拉，不切整页加载态 / 不卸载在途面板；仅轮询报错时补查一次批次）与交易数据页初始化（静默重拉历史 bootstrap，不置整页加载态、不卸载已挂载 tab；已就绪时刷新失败/降级保留旧数据与 tab）接入统一恢复源。`isInitialized` 以「页面曾加载或首次请求已发起」为准（首次加载失败也算），未打开页面不请求；组件级恢复源随组件卸载注销。
- **恢复范围**：策略列表、数据浏览器、系统设置、访问控制（用户 / 安全配置 / 黑名单 / 白名单 / 登录历史等）、监控历史 / 趋势、数据提供商 / 导入、交易数据页初始化、交易账户注册表等已初始化 / 活跃 REST 基线重拉并清除旧错误；未打开页面不请求；仪表盘策略卡片错误态提供「重试」。其中数据浏览器、系统设置、访问控制全部分区、监控历史 / 趋势、数据提供商凭据 / 导入向导、交易数据页初始化由 #1235 落地；通知基线补拉与日志文件列表 / 当前内容 / 已打开 tail 由 #1236 落地（见下两条）。
- **镜像即用、REST 兜底**：进程 / 策略配置与状态镜像到达即视为对应数据就绪；策略列表以 `process_config` / `process_status` 镜像到达即可渲染并清除与之矛盾的旧 REST 错误，一次 `GET /api/strategies` 失败不得遮住已恢复的镜像数据；重连后仍补拉一次列表 REST 作刷新与无 WS 兜底（`GET /api/strategies` 只是镜像投影，见「策略管理」节）（#1234 已落地）。
- **交易记录不镜像（ADR 0043 / ADR 0096 决策 3）**：委托 / 成交 / 持仓 / 资金保持 REST 直查交易库为权威；重连收到 `snapshot` 与每在线账户有界 `td_recent` 后，已初始化 store 先合并补发（仅加速、可为空，dzweb 重启清空）再重拉 REST 基线（持仓 / 资金按账户锚点日取快照）；不新增每连接出站缓冲、消息确认或 seq 续传，也不把交易记录做成 dzweb 镜像（#1234 已落地）。
- **通知基线补拉（#1236 已落地）**：`notify` store 注册恢复源（`registerDataRecoverySource`，id `notify`；`initialized` 在登录基线 / WS 增量 / 重连合并后为真，登出 `clear` 复位，未登录 / 从未拉过基线且未收到过 WS 增量不请求）；重连后重读 `GET /api/notifications` 并走合并路径 `mergeBaseline`：把断线期间新产生的通知并入消息中心并标未读；本地已有条目保持原 id / 顺序 / 已读 / 未读状态；同 epoch 折叠就地更新 `count` / `timestamp`，不重复并入；不补发旧即时提示（toast 仍只由实时通知触发）；登录 `applyBaseline` 的「重建列表 + 全部视为已读」语义保持；通知缓存默认 100 条、内存、dzweb 重启清空边界不变，不新增持久化。
- **日志（#1236 已落地）**：`logs` store 注册恢复源（id `logs`，`initialized` 以日志页曾加载 / 发起过数据请求为判据，首次失败也算；未打开日志页不请求）：重连时先刷新文件列表（保留已加载数量 / 筛选 / 选中，失败保留旧列表），再按当前筛选静默重读当前选中文件内容（不置加载态、失败保留旧数据）；`LogViewerTab` 挂载 / 卸载配对注册组件级恢复源（id `log-tail`，`tailEnabled && selectedFile` 时重连先重订阅当前文件，当前内容重载由 `logs` 恢复源完成），补齐断线期间写入的行，不以重连时刻 EOF 为起点静默丢行；既有 tail 订阅 / 退订与开关行为保持。
- **策略控制台**：仍打开时重拉最新历史页并重新发送 `subscribe_strategy_output`（既有义务，契约 webui-ws §6）。
- **文案与检查**：通知正文与 `system_alerts` 的 `issues[].text` 按《帧契约：UI 通知》「文案规范」；`bar_strategy` 的宿主命令输出与通知不改；通知去重 / 冷却 / `popup` 即时提示规则不变。
