# Architecture Reference

## 进程模型：一策略一进程

| 进程 | 职责 | 稳定性 |
|------|------|--------|
| dztraderd | 子进程启停、shm管理、信号量分配 | 最高 |
| 行情进程 | 每行情源一个，独占md channel | 高 |
| 交易进程 | 每接口一个，同接口多账户同进程 | 高 |
| 内部进程 | 承载系统级职责，由主进程编排；当前为 dzsysmon（本机资源监控） | 高 |
| 策略进程 | 每实例一个，单线程事件驱动 | 策略自保 |
| 数据存储 | 特殊策略进程，订阅所有tick持久化 | 高 |
| Qt/Web后端 | 各单端口，可分别启动 | 中 |

## 依赖方向

策略接口是底层，头文件零内部依赖。所有内部模块头文件依赖策略接口层。
源码依赖方向相反：策略接口.cpp依赖core/shm/db/trading。
策略接口的公开头文件零第三方（ADR 0020，经 [ADR 0026](adr/0026-strategy-sdk-nlohmann-json.md) 修订）：公开头只由 C++20 编译器消费，撤销原「C 层纯 C（C11）可编译」承诺（ADR 0101 决策 1，纯 C 编译支持已撤销）；唯一允许的编译期第三方依赖是**内置的 nlohmann/json 单头**——策略代码只经 `dztrader/json.h` 取用（默认用 SDK 内置单头、定义 `DZTRADER_JSON_EXTERNAL` 时改用外部 `<nlohmann/json.hpp>`），聚合头 `<dztrader.h>` **不**引入它。

## 静态库策略

| 类别 | 链接方式 | 原因 |
|------|---------|------|
| 项目内部库 | 静态 | 稳定优先 |
| 策略接口库 | 对外交付=自包含动态库(`dztrader`，第三方静态吸收)；静态(`dztrader_sdk_static`)仅仓内/平台内部使用 | 外部策略作者只需头文件+动态库，构建/运行不接触第三方；ABI 边界由 SONAME 承载（ADR 0020 / ADR 0038） |
| Qt | 动态 | LGPL |
| 闭源SDK | 动态 | 无选择 |
| CRT(MSVC) | 静态(/MT) | 避免vcredist |
| CRT(GCC/Linux) | 动态 | glibc静态链接有兼容性问题 |

## DZTRADER_HOME

环境变量DZTRADER_HOME指定数据根，未设置用系统默认(Win:%USERPROFILE%\.dztrader，Linux:$HOME/.dztrader)；**必须是绝对路径**——相对值在进程启动时即失败，不按当前工作目录归一化（#767）。
子目录：configs/ shm/ logs/ cache/ strategies/ db/

## 数据库

数据分**两个本地 SQLite 库并列**，各有自己的 schema 版本与故障域（[ADR 0073](adr/0073-market-db-split-and-version-policy.md)）：

| 库 | 文件 | 承载 | schema | 写入方 | 读方 |
|---|---|---|---|---|---|
| 交易库 | `$DZTRADER_HOME/db/trade.db` | `orders` / `trades` / `positions` / `trading_accounts` / `settlement_statements` / `transfer_serials` 六张账户交易表（[ADR 0041](adr/0041-sqlite-only-trade-store-schema-v1.md)；表清单与版本升位见 [ADR 0073](adr/0073-market-db-split-and-version-policy.md) 决策 8、`## Amend (#739)` / `## Amend (#933)` 与 [ADR 0092](adr/0092-position-open-price-and-position-price.md)） | v6（`libs/tdstore` 单源声明，`PRAGMA user_version`） | td 的交易写入者 | dzweb 只读直查、策略 SDK、ingest |
| 行情库 | `$DZTRADER_HOME/db/market.db` | `instruments`（合约字典，15 列，[ADR 0071](adr/0071-instrument-schema-v2.md)）+ `trading_sessions` / `trading_session_segments` / `auction_windows`（交易小节与集合竞价，[ADR 0072](adr/0072-trading-session-query-and-storage.md)） | v2（`libs/marketstore` 单源声明） | td 的行情写入者；master 建库并播种小节；dzweb 数据浏览器删行（#700，ADR 0078）；第三方导入子进程（`dzdp_*`，ADR 0082，由 dzweb spawn） | dzweb（取 `price_tick`；数据浏览器按注册表整表浏览与 admin 删行 #698/#700；第三方导入预览 #821）、策略 SDK 只读 |

**为什么分开**：行情元数据丢失是**盘中风险**（不知道该订阅什么、无法合成 K 线，且只能向数据提供商回补），
账户交易数据丢失只需重新交易——两者不该共享「版本不符就改名重建」这条路径；且将来会有第三方数据提供商
（TqSdk / 掘金 / openctp）写同一份合约字典，需要独立的 schema 与版本纪律。

**两个库都无迁移链**（1.0.0 之前）：版本不符/损坏时把旧库改名保留并新建——行情库只能由 master 做，交易库由
master 建库、td 侧有幂等兜底（见不变量 1）。dzweb 只读直查（它对行情库的**直接**写能力只有数据浏览器的 admin
删行，ADR 0078；第三方导入的批量写由独立的 `dzdp_*` 子进程执行，ADR 0082，dzweb 只写 `platform.db` 的批次头/
状态）；策略 SDK 公开面只有一个无参的数据库打开入口
`dz_db_open()`（#649）：空句柄，第一次访问某个域时才按 `DZTRADER_HOME` 懒打开对应库
（[ADR 0074](adr/0074-sdk-db-handle-and-schema-whitelist.md) 决策 1）。

**三条不变量**：

1. **两个库都由主进程（master）在启动期创建；改名重建的权限按写入者数量分档。**
   - **行情库：只有 master 能改名重建。** 它是多写入者文件（td 写合约、master 播种小节、dzweb 数据浏览器删行
     #700、第三方导入子进程 `dzdp_*` 也写——ADR 0082），任一写入者各自重建会让其他进程仍持旧 inode（裂脑）。
     dzweb 与 td 的行情侧只探测、不重建。
   - **交易库：建库归 master，td 侧有幂等兜底。** 缺失即补建、版本不符/坏库改名保留后新建——它只有一个写入者
     （td 的交易写入者），不存在多写入者裂脑。
   - 两者都**不阻塞启动**：master 建库失败只记 ERROR 继续。
2. **两库之间不得跨库事务。** SQLite 事务是单文件语义，跨文件 `COMMIT` 不原子（断电可能只有一个文件生效且不报错）。
   一致性靠各库内的领域不变量，不靠跨库原子性——写端本就是两个独立的 `PersistWriter`。
3. **跨库取数用独立连接，不用 `ATTACH`。** `ATTACH` 下未限定表名按 `main` 优先解析，交易库残留旧同名表时会
   **静默读错值**、不报错也不降级。dzweb 每请求各开一条只读连接（ADR 0073 决策 3；数据浏览器的删行另开一条
   独立写连接、15 s 写档，ADR 0078），SDK 按域懒打开
   （ADR 0074 决策 1）。性能不是理由（实测差异在噪声内），正确性才是。

策略 SDK 内部保留端口-适配器 DB 层（`sqlite` + `mysql`，ADR 0016/0019/0020），自 #252 起**私有化**
在 `libs/strategy_api/src/db/`（target `dzsdkdb`，不安装、不导出符号，头文件不在公开 include 面内）：
平台进程（td / tdstore / dzweb）不再链接它；MySQL 仅为将来行情/归档用途保留，不承载账户交易数据。
schema 白名单**按域拆两份**（`td_schemas()` 六张交易表 / `market_schemas()` 行情元数据表），每个打开的库
只注册自己那份——合并成一份等于放弃「这个库有哪些表」的约束（ADR 0074 决策 2）。

不变量：**同一部署内每个库只有一个文件**，写端与读端必须指向同一路径——路径只由 `DZTRADER_HOME` 决定，
运行期不提供切换。

## IPC通道详情

1个event channel + N-1个md channel：

| 通道 | 写入 | 锁 | 数据 |
|------|------|-----|------|
| event(1个) | 多进程 | 进程锁 | 交易回报/下单/调度/定时器/订阅请求等 |
| md(N-1个) | 单行情进程 | 自旋锁(仅订阅者列表) | tick/深度 |

### 读写语义

event(1个,多进程写,进程锁)：加锁→读next_write_pos→写帧→原子更新next_write_pos→信号量通知→解锁
md(N-1个,单进程写,自旋锁仅订阅者列表)：写帧→原子更新next_write_pos(release)→自旋锁→通知订阅者信号量→释放自旋锁
读：比较next_write_pos与本地read_pos，有新数据直接读(无锁)
策略用单个信号量，dz_wait()唤醒后轮询各通道next_write_pos判断来源
通道命名：event=`dzevent`（`CHANNEL_NAME_EVENT`），md=`<行情源名>`（与行情进程名一致）
订阅：策略经 `dz_subscribe`/`dz_unsubscribe` 直发行情进程（`REQUEST_MD_SUBSCRIBE`，`instance_id`=行情进程名，契约 md-subscription），不再经 master 转发
行情源：公开策略 SDK 单行情源，内嵌 `dztrader::Context`（`dz_next_md(ctx)`）。源名由 master 经策略配置 `md_source` 注入环境变量 `DZTRADER_MD_SOURCE`，`dz_init` 必选（缺失/为空返回 NULL + `dztrader::ErrorCode::MdSourceNotConfigured`）；无 `DzMdSource` 句柄与 create/destroy API。订阅期望集合由 SDK 维护，md 重启后 `dz_next_event` 内部自动补订阅（不重开 reader）；策略 reader 与进程同生命周期，master 在 spawn 前预注册、退出后清理（`REQUEST_MD_READER_REGISTER`–`RTN_MD_READER_UNREGISTER` 四帧保留给手工/外部进程）

事件/定时器：`dz_next_event` 拦截平台内部帧（preload 随机延迟预加载、订阅者刷新、md 重启补订阅等由 SDK 内部消费），仅放行 TD 回报（委托/成交/持仓/资金/账户状态）/用户输入/SHUTDOWN 帧，风控拒绝/出入金/改密帧直接丢弃；单次调用最多连续消费 32 条内部帧防饿死 `dz_next_md`。`dz_wait` 无定时器时无限阻塞、有定时器时等待至最近到期（对齐 dzmd_ctp 主循环）。定时器 API `dz_schedule_after/every/at/daily/cancel/cancel_all`（`dz_*` C ABI），触发帧 `dztrader::FRAME_SCHEDULE` 本地合成经 `dz_next_event` 返回（不写共享内存）；内部 preload 随机延迟与用户定时器共用单 `TimerHeap`，内部 ID 用户不可见（防误删）。`dz_wait_for`/`dz_preload_event`/`dz_preload_md`/`dz_on_md_started` 已移除。

## 策略接口约束

- C ABI 函数（`dz_` 前缀，`DZ_API` 导出，导出符号仅 `dz_*`）保持函数名/导出符号/调用约定不变；公开类型层为
  C++20（`dztrader` 命名空间、`enum class`、`Date`/`Time`，头文件 `types.h`/`structs.h`/`error_code.h`；ADR 0101），
  公开头只由 C++20 编译器消费、不保留纯 C 编译入口；C++ 为 header-only 引擎(`run_strategy`/`StrategyBase`，
  `dztrader/strategy_engine.h`)，不产生独立二进制接口
- 公开面（头文件/导出符号/运行时依赖闭包）不暴露任何第三方是 ADR 0020 的不变量（经
  [ADR 0026](adr/0026-strategy-sdk-nlohmann-json.md) 修订：公开头允许唯一编译期第三方 nlohmann/json，
  以 SDK 内置单头随头文件目录分发，不算"外部第三方依赖"）；头文件与运行时依赖闭包、导出符号仅 `dz_*` 已达成
- 不提供日志,提供 `dz_strategy_home()` 返回策略 exe 所在目录
- 实盘/回测不放进 C ABI 接口,回测通过回放进程往 shm 写历史数据
- **实时行情只推 tick**: 不提供 bar 推送、引擎内不做 K 线聚合；K 线由策略进程与数据存储进程共用的
  bar 合成组件生成（[ADR 0031](adr/0031-tick-bar-synthesis-component.md)；公开数据模型、日内容 builder、
  多小节/夜盘匹配、多周期/1 小时跨休息拼根、数据口径与坏数据守卫、交易日切换、集合竞价窗口、
  续接/重置与日线 builder 已实现（#83–#91），消费方接入待后续）。历史 K 线查询属归档域，未实现
- 策略生命周期：SDK 对 SHUTDOWN 做内部清理后放行，直接调用 `dz_*` 的策略自行识别退出；C++ 引擎自动调 `on_stop`
  并结束主循环，另支持策略自主退出(should_exit/exit_code)
- 驱动: 事件驱动(默认)+硬轮询(后期)

## 依赖禁止

- `dztrader`（target `dztrader_sdk`）面向策略分发，为自包含动态库：第三方依赖静态吸收、运行时只依赖系统基础库（ADR 0020）；导出符号已收敛为仅 `dz_*`（49 个，`--version-script` 白名单，ADR 0038）；SONAME 为 `libdztrader.so.<MAJOR>`；实现依赖 dztrading/dzcore/dzshm/dzsdkdb/dztdstore/dzmarketstore（内部库静态链入：`LastError`、shm writer/reader、SDK 私有 DB 层、交易库 schema 声明/数据同步（`dztdstore`），以及行情库的合约表声明与三张交易小节表 schema/种子/只读查找（`dzmarketstore`）——由建库方写入与 SDK 读表共用一份），依赖方向为内部库，非 ABI 暴露面
- dzlog独立库,仅平台进程使用

## Reference Projects

- vnpy：接口数量和设计参考
- kungfu量化：架构参考（但实际性能不佳）
- 掘金量化：接口参考（不开源）
