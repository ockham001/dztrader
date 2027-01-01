# 单元测试判据

> **用途**：判定「单元测试是否合格」的**唯一判据来源**。两种场合用它：
> 1. **撰写**——新增或修改测试时逐条对照；
> 2. **审查**——全仓测试审查（及后续复查）按条目编号出结论，发现引用形如 `§1.3`。
>
> **分工**：本文管「写得好不好」。**机制**（每文件一 target、`dz_add_test`/`gtest_discover_tests`、`DZTRADER_HOME` 豁免、ctest 命名）在
> [build-appendix.md](agents/build-appendix.md) 的「单元测试约定」节；**位置与去向**在仓库根 `CONTRIBUTING.md` §4；
> **门禁动作**（每次 push 跑什么）在 [development-checklist.md](development-checklist.md) C 段。
> 本文不改它们的内容，只做判据。

## 判定词表

| 判定 | 含义 | 处置 |
|------|------|------|
| **失效** | 用例不成立（断言恒真、断言与承诺无关、测的不是被测对象），或长期禁用挂着 | 必须改 |
| **弱** | 能测到东西但强度不足（只测成功路径、断言过宽、只求不抛异常） | 建议改 |
| **缺失** | 契约或公开面上应有的用例不存在 | 建议补 |
| **合格** | 无发现 | — |

审查时每条发现写「维度编号 + 判定词」，例如 `§1.2 弱`。

## 适用范围

- C++：`libs/*/tests`、`apps/*/tests`、`strategies/demo/tests`（全量逐文件，不抽样）
- 前端：`apps/webui/frontend/src/**/__tests__`（见 §3.7）
- 覆盖基准：有契约的模块以 `docs/frame_contracts/` 为准（每帧、每字段组至少一个用例）；无契约的库以「公开 API 的错误路径与边界」为准

## 1. 有效性

| # | 判据 | 不合格长什么样 |
|---|------|----------------|
| 1.1 | **断言能失败**：每个用例至少一条断言，且被测实现被改坏时该断言必须变红 | 无断言；`ASSERT_NO_THROW` 单独成例；永真条件（`EXPECT_TRUE(true)`、`EXPECT_GE(x, 0)`、断言自己刚构造的对象）；只测「不崩溃」 |
| 1.2 | **断言对外承诺**：断言对象与被测单元的对外承诺同级——契约帧内容、返回值、错误码、状态转移、可观察副作用 | 断言私有成员或内部中间量（实现一重构测试就红）；只断言替身被调用次数而不看效果 |
| 1.3 | **契约锚定**：帧号、字段名、枚举值、必填与互斥语义与 `docs/frame_contracts/` 一致；契约语义被改坏时用例必须变红 | 期望值与契约漂移；只测成功路径字段；契约明示的校验/互斥无对应用例 |
| 1.4 | **错误路径与边界**：每个公开 API 与契约帧覆盖非法输入、越界/超长、错误码路径、空值与零值（呼应 [development-checklist.md](development-checklist.md) D3） | 只有成功路径 |
| 1.5 | **隔离与确定性**：不依赖执行顺序、不依赖墙钟时间、不依赖跨用例残留状态；同步用条件等待 | 同一二进制内顺序依赖；固定名临时目录跨运行残留；用 `sleep_for` 当同步手段 |
| 1.6 | **门控不掩盖缺陷**：`GTEST_SKIP` 与 `#ifdef` 只用于「环境不满足」（未配置 mysql、平台差异），不用于「功能未实现」 | 用 Skip 代替失败；平台分支里整段逻辑没有等价断言 |
| 1.7 | **禁用即处置**：`DISABLED_` 要么删除、要么降级为显式的可选慢速项、要么改成抽样版 | 长期 DISABLED 挂着；注释掉整段用例 |

## 2. 覆盖

| # | 判据 | 不合格长什么样 |
|---|------|----------------|
| 2.1 | **基准对齐**：有契约的模块，契约的每个帧/字段组至少一个用例；无契约的库，公开 API 的每条错误路径至少一个用例 | 契约里定义了但全仓无引用、无测试的帧或字段组 |
| 2.2 | **分支对等**：被测单元的主要分支（成功/失败/空输入/边界）都有用例 | 整个文件只测成功路径；异常分支从无用例 |
| 2.3 | **缺口判定不工具化**：本仓不引入覆盖率工具（`CONTRIBUTING.md` §4 明文：不设覆盖率指标），缺口靠人工对照契约与公开面判定 | — （此条是「明确不做」，见下） |

## 3. 一致性

| # | 判据 | 不合格长什么样 |
|---|------|----------------|
| 3.1 | **命名与位置**：`<主题>_test.cpp` 放被测模块的 `tests/`；前端 `src/**/__tests__/*.spec.ts` | 另起命名/另起目录 |
| 3.2 | **fixture 正确性**：共享 setup/teardown 用 `TEST_F`；fixture 不携带用例间可变状态 | fixture 里留残留状态；用例靠前一个用例的副作用 |
| 3.3 | **替身策略**：不引入 GMock（本仓零使用）；替身走注入回调或手写 fake，且 fake 必须可校验（记录调用与参数） | 只求「不炸就行」的空壳 stub；断言 fake 被调用次数而不看效果 |
| 3.4 | **`DZTRADER_HOME` 纪律**：遵循 AGENTS.md 硬门禁 2；自管临时目录的用例在 `SetUp` 设置、`TearDown` 恢复并清理；注意进程级缓存（`paths::configs()`）与单例的陷阱 | 依赖系统级环境变量；改环境变量后不恢复，污染同二进制其他用例 |
| 3.5 | **临时资源唯一化**：优先 `pid`/`uid`/随机后缀，避免固定名；用完清理；不写 `DZTRADER_HOME` 与系统临时目录以外的路径。直接用 `libs/core/tests/test_temp_dir.h` 的 `dztrader::test::unique_temp_dir()` / `unique_temp_path()`（进程唯一，进程内恒等——`paths::home()` 等按进程缓存，需同一用例内多次取到同一路径）。`gtest_discover_tests` 下每个用例是独立进程，`ctest -j` 并发时固定名目录会互踩（#136 实测 `DbConfigTest` 偶发失败）；新增固定名会被 preflight 的 `check_test_portability.py` 拦下。**固定名内核对象同理**：`NamedSemaphore` / reader 名是跨进程共享的内核命名对象（POSIX 机器全局 `sem_unlink`；Windows 会话级命名对象、`remove` 当前为 no-op），`ctest -j` 下独立进程用例的 `TearDown` 在 POSIX 上会互删同名 sem（#886 / #1073 实测 `SubscriberListTest` 固定 reader 名导致 `wait_for` 必超时：旧对象被 `sem_unlink`、新 `sem_open` 出的对象初值 0，旧对象上的 notify 收不到），须按 `channel_name_` / 进程唯一后缀派生；preflight 由 `check_test_portability.py` 拦截纯字面量 `NamedSemaphore` 构造 / `NamedSemaphore::remove`，以及固定 reader 名字面量（`cleanup_channel` reader 列表 / `add_reader` / `Reader::create` / reader 命名变量绑定，#1205；行内豁免 `NOLINT(fixed-kernel-name)`） | 固定名目录（`temp_directory_path()/dz_xxx`）跨运行残留或在 `ctest -j` 下互删；固定名 `NamedSemaphore` / reader 名（`ctest -j` 下兄弟用例 `TearDown` 互删导致等待超时，见 #886 / #1073）；手写唯一化重复基建而不复用共享头 |
| 3.6 | **日志断言合规**：断言日志文本时与 `scripts/check_log_format.py` 的规则一致（小写开头、无句号、`prose \| k=v`） | 断言了不合规的日志文本，等于把错误格式钉死 |
| 3.7 | **前端专段**：`vi.mock` 不得掩盖真实交互（mock 的是边界而非被测对象）；store 断言看状态迁移与副作用；不测真实布局（jsdom 局限），不依赖时间/随机。**Vue Test Utils fake timers 跨时钟边界陷阱**（#1075 / PR #1085 实证：`apps/webui/frontend/src/views/__tests__/DataView.spec.ts`「进入顺序模式且无已加载前缀…」用例注释，会话 `f9397819-0639-4089-b649-2f6d93c10e79` 04:31–04:39）：**机制**——Vue runtime-dom 的 `createInvoker` 在绑定事件时以 `getNow()`（`Date.now()`）记录 `invoker.attached`，事件触发时 `e._vts <= invoker.attached` 即丢弃；`@vue/test-utils` 的 `trigger` 设 `e._vts = Date.now() + 1`。`vi.useFakeTimers()` 推进期间**新渲染**的 DOM 节点 `attached` 取假时钟值（超前于切回真实时钟后的 `Date.now()`），`vi.useRealTimers()` 后触发的事件 `_vts` 更早而被静默忽略。**症状**——`setValue` / `trigger` 无副作用（store / 计数不变），后续 `find(...)` 为空并报 `Cannot call trigger on an empty DOMWrapper`（根因在更早的事件被忽略）。**规避**——驱动滚动 / 防抖后要对 fake 推进期间新渲染的节点发事件时，用真实定时器等防抖（本仓实测 `await new Promise(r => setTimeout(r, 160))` 与 150ms 防抖匹配），或在 fake 时钟内完成事件触发并 flush 后再切回真实时钟；不要跨 fake→real 边界对新渲染节点交互。**review 判据**——测试里出现 `vi.useFakeTimers()` → `vi.useRealTimers()` 后再触发事件时，确认交互节点早于 fake 推进已渲染 | mock 掉被测对象本身，测试变成同义反复；对 fake 推进期间新渲染的节点跨时钟边界发事件，事件被静默忽略却误判为实现 bug |
| 3.8 | **跨平台测试**：绝对路径用 `std::filesystem::temp_directory_path()` / `std::filesystem::absolute()` 构造，不写死 `/home/`、`/Users/`、`/root/`；定时器/调度测试的收集器必须过滤自身 guard timer id；时间断言用下界/条件等待，不依赖 Windows 计时粒度；**阻塞期状态断言不得在释放闸门 / 唤醒并发线程之后**（判据、搜法与 #1010 / `4970d1ae` 证据见 [review-checklist](agents/review-checklist.md) §2.2）；**Windows 空值环境变量不得以「平台不支持」跳过、PATH / 可执行文件身份断言不得比较路径字符串**（判据、搜法与 #1014 / run `50899059990` / `b43d9c50` 证据见 [review-checklist](agents/review-checklist.md) §2.2）；**平台分支的期望必须有该平台实测依据**——`#ifdef` 里断言某平台「直返 / 不转换 / 恒等」时先给证据（issue / 日志 / 样本），否则断言转换后的正面结果；只在单一平台成立的用例必须平台守卫（否则 MSVC CI 红）；**经过 CTP 文本编码转换链的消息不得整串比较**：中文字面量塞进 `CThostFtdcRspInfoField::ErrorMsg` 等 CTP 文本字段后，生产侧 `to_utf8_from_gbk` 在 Windows 按 GBK 解释 UTF-8 字节（Linux 侧合法 UTF-8 原样返回），逐字断言必在 Windows 变 mojibake 误红——断言平台无关前缀/`find(...)` 子串，或让期望值走同一条转换链（#790 / `88206db5`）；**条件等待的谓词不得读正被被测线程原子替换（tmp→rename）的文件**（配置/DB 等）——Windows 读句柄无 `FILE_SHARE_DELETE`，`pump` 谓词里的读会与保存竞态成 sharing violation，让保存失败且谓词永不成立（#931 CI `ctp-master`：`TdApiAssemblyTest.PasswordUpdatesBackfillOwnRequestIdsWhenOverlapping` 在谓词里读 `configured_password()` 与 `TdConfig::save` 竞态红）；只等可观察帧/通知（同步完成后发出），循环结束后再读盘；**测试源码的 Windows-only 形态由检查器登记**：非 ASCII 路径 / 文件名字符串字面量 → `check_test_portability.py` 规则 5（文件操作用 ASCII 名；纯函数路径校验 / percent-encode 用例确需非 ASCII 字面量时，在命中行或紧邻上一行写 `// NOLINT(non-ascii-path): <理由>` 豁免，#1337）；Windows SDK 宏标识符 `small`/`near`/`far` 当未限定标识符 → `check_msvc_hazards.py` R11（命中只能改名）；`std::filesystem::path` 拼接实参传给首参为 `std::string` / `const std::string&` 的函数（Linux 隐式转换能编译、MSVC 报 `C2664` / `C2737`，#1314 / 修复 `49e61da0`）→ `check_msvc_hazards.py` R12（给 path 表达式显式 `.string()`）；`std::chrono::file_clock::to_sys` / `from_sys` 在 MSVC 的 `file_clock` 上不存在（只有 `to_utc` / `from_utc`，libstdc++ 的 `to_sys` / `from_sys` 是 GNU 扩展），Linux GCC 13 能编译、MSVC 编译失败 → `check_msvc_hazards.py` R13（改用 `time_point_cast` 差值平移或复用既有可移植换算；#1316 / 修复 `3bb0c866`）；判据与证据见 [build-appendix](agents/build-appendix.md)「Windows 编译陷阱」的 R11 / R12 / R13 条目与「单元测试约定」的规则 5 条目 | Linux 绿但 Windows 红；guard 帧被当作被测帧；绝对路径被解析到当前盘符；把未实测的平台行为钉成期望（#512：断言「Linux CTP 已返回 UTF-8」→ 整帧序列化失败漏网）；Windows GBK 转换把测试字面量变 mojibake（#790：2 例文案逐字断言，run 48837480219）；谓词读盘与保存竞态（#931 run 49829904236）；path 拼接实参传给 std::string 首参函数（MSVC C2664 / C2737，#1314） |

## 4. 成本

| # | 判据 | 不合格长什么样 |
|---|------|----------------|
| 4.1 | **耗时与价值匹配**：>1s 的用例须能说明价值（真并发/真进程/真 IO）；能用条件等待的不用 `sleep` | 为「等一会儿」而 sleep；纯计算用例跑成秒级 |
| 4.2 | **串行化与超时有据**：`RUN_SERIAL` / `TIMEOUT` 的使用须有理由（现状：135 例因共享 SHM 通道名，属正当） | 无条件 `RUN_SERIAL` 拖长全量时间；无 `TIMEOUT` 的挂死风险项 |
| 4.3 | **门禁可分层**：单测门禁内不混入无阈值的基准项（如 `PerfBench`）与可选的分钟级穷举项 | 基准项/穷举项与秒级单测同列，导致无法按「快/慢/集成」筛选 |

## 5. 基建（横切项，按系统判而非按用例判）

| # | 判据 | 不合格长什么样 |
|---|------|----------------|
| 5.1 | **注册方式唯一**：每文件一 target，统一经 `dz_add_test()`（`cmake/DzTest.cmake`）注册——它内部调 `gtest_discover_tests` 并固定带用例发现超时（#227），不要在模块 `CMakeLists.txt` 里直接调（preflight 的 `check_gtest_discovery_timeout.py` 会拦）；注意无 `TEST_PREFIX`，`-R` 只能按 `Suite.Case` 过滤 | 引入第二种注册/构建方式；直接调 `gtest_discover_tests` 而漏掉 `DISCOVERY_TIMEOUT`（退回 5 秒 → Windows CI 随机变红） |
| 5.2 | **重复基建需有据**：重复的 `test_main.cpp`、多份「同款 fixture」要么注明理由（先例：build-appendix 已写明「部分模块有意只编译源码子集」），要么收敛 | 纯复制粘贴且无人能说出为什么 |
| 5.3 | **产物去向有意**：测试二进制的 install 行为应是有意决定 | 无人知道为何被安装 |
| 5.4 | **先查共享测试头再写**：`tests/` 下的共享测试头是本仓的「测试基建真相源」，动手前先查下表；要复制其中任何一件，按 5.2 注明理由（新增共享头未登记会被 preflight 的 `shared test headers (#284)` 步骤拦下） | 重写一份已有的 fake/夹具/常量（#163 重复定义了 `bar_test_data.h` 的小节表，只有人工 review 抓到；#165 重复了 `Recorder` 与 `repo_root`） |

**共享测试头（夹具/工具）索引**（新增共享头时同一次提交登记；只列「提供什么」，用法看头文件）：

| 头 | 提供什么 |
|---|---|
| `libs/core/tests/test_temp_dir.h` | `dztrader::test::unique_temp_dir()` / `unique_temp_path()`：进程唯一临时路径，atexit 清理（3.5 的唯一实现）；`unique_temp_dir_tracked()` 登记 + 退出期统一清理；`ScopedTempDir`（作用域内自清理）。**零模块依赖**（pid 走 `GetCurrentProcessId`/`getpid`，不含 Boost、不含 dzcore），任何叶子库测试目标都可直接链 `dztest_support` 复用 |
| `libs/core/tests/scoped_home.h` | `dztrader::test::ScopedHome`：测试内临时覆盖 `DZTRADER_HOME` 的 RAII（构造设进程唯一临时 home + 清路径缓存，析构**先清缓存、再恢复原环境**并删目录——顺序颠倒会让下次 `paths::*` 读到已删目录）。master 的 `trade_db_test` / `market_db_test`、SDK 的 `db_instruments_test` / `bar_strategy_dependencies_test` 与 #911 的 `td_api_assembly_fixture.h` 共用（#645 从 `apps/master/tests/` 上收） |
| `libs/core/tests/unreadable_file_guard.h` | `dztrader::test::UnreadableFileGuard`：把已存在路径临时变成「路径存在但无法打开/读取」的 RAII 守卫（POSIX 非 root 清权限位并析构恢复原权限；Windows/root 用同名目录占位并析构清理），供配置读取失败用例断言「抛错且不写回」。`td_config_test` 与 `config_test` 共用（#900） |
| `libs/marketstore/tests/sqlite_probe.h` | marketstore 自身用例的 sqlite3 工具：`SqliteDb`（RAII 连接守卫，默认旗标同 `sqlite3_open`、只读断言显式传 `SQLITE_OPEN_READONLY`）、`query_scalar` / `query_count` / `table_exists` / `exec_sql`。**不含 gtest、不含任何被测语义**（表名/列名/种子期望值仍由各用例自写，避免 helper 与被测代码一起错）；`trading_sessions_test` / `market_db_test` 共用 |
| `libs/core/tests/sqlite_schema_probe.h` | 真 SQLite 库 schema 形态的**只读探针**（PRAGMA 读取）：`table_columns` / `table_column_info`（含 type/NOT NULL/DEFAULT）/ `index_columns` / `index_names` / `index_sql` / `primary_key_columns` / `unique_key_signatures`；只读打开、不含 gtest 断言、不含任何具体库的表名/列名期望值。`dztdstore` 与 `dzmarketstore` 的 schema 用例共用（#646 从两份内联副本上收），依赖调用方传递 SQLiteCpp、不依赖 dzcore |
| `libs/core/tests/test_self_probe.h` | `run_self_probe()` + `kTrackedTempDirProbeFlag`：自派子进程跑探针（`main()` 分发），用于行为只在进程退出时/被进程级缓存锚定而进程内无从断言的场景（先例 `this_process_test` / `temp_dir_test`，#516）。依赖 Boost.Process + dzcore 的 `this_process::exe_path()`，仅供 dzcore 自己的测试用；单独成头是为让 `test_temp_dir.h` 保持零依赖（#633 C6） |
| `libs/strategy_api/tests/bar_test_data.h` | 交易日内秒常量（`TSEC_09_00` 等）+ `day_session_table()` / `day_auction_session_table()`：交易小节与竞价窗口表的**唯一**定义 |
| `libs/strategy_api/tests/bar_diff_streams.h` | 确定性 tick 流生成器（差分验收用） |
| `libs/strategy_api/tests/bar_diff_compare.h` | `bar::Bar` 逐字段比较器（fast/slow 两档共用） |
| `libs/strategy_api/tests/bar_diff_cases.h` | 差分验收的用例执行器 |
| `libs/strategy_api/tests/legacy_bar_oracle.h` | 旧版 tick→bar 参考实现（差分 oracle） |
| `libs/strategy_api/tests/date_range.h` / `date_exhaustive_cases.h` / `date_time_exhaustive_cases.h` | 穷举/抽样共用的日期范围与用例数据集 |
| `libs/strategy_api/tests/c_interop_probe.h` | `Date`/`Time` 类型层与 `int32_t` 显式转换/隐含转换拒绝项及布局事实模型的编译期探针（ADR 0101 决策 10、ADR 0075 决策 4/9）：18 个 detection-idiom 良构性模板（13 个二元 `CanAdd` / `CanSub` / `CanEq` / `CanSpaceship` … + 4 个一元 `CanUnaryMinus` / `CanUnaryPlus` / `CanComplement` / `CanLogicalNot` + 1 个 `CanStaticCastToInt32`，证明不存在 `operator int32_t`），以及两个字段布局事实模型：`dztrader::Tick` 帧形态的 `MimicTickC`/`MimicTickCpp`（date + time + price）与 `bar::Bar` 字段清单的 `MimicBarDateC`/`MimicBarDateCpp`（照抄 `Bar` 全部字段、只把 `date` 换成 `Date`，并与真实 `bar::Bar` 做 `sizeof`/`alignof`/`offsetof` 对比；`Bar` 的时间字段是交易日内秒，属 ADR 0031 决策 2 的独立坐标，故原样保留、不参与转换）。`time_test` / `date_test` 共用（#658）：两份内联副本已实质分叉（`time_test` 封全部位运算、`date_test` 初版只封三段），且「哪些拒绝项被钉住」本身是 ADR 0075 决策 4 的可回归证据，不能一处漏写 |
| `libs/strategy_api/tests/bench_support.h` | RDTSC 计时、TSC 标定、分布统计、报告头（所有 `bench_*` 共用） |
| `libs/strategy_api/tests/bench_framework_harness.h` | 框架基准的假 SDK 边界 + 假依赖 + 配置 home（`bench_tick_update` / `bench_bar_close_dual_ma` / `bench_warmup_replay` 共用） |
| `apps/webui/tests/td_order_row_writer.h` | 按交易库 `orders` 表列清单写一行委托（`TdOrderRowSeed` + `insert_td_order_row`）：委托列表 / 统计 / WS 转发测试共用，列清单唯一实现 |
| `apps/webui/tests/td_trade_row_writer.h` | 按交易库 `trades` 表列清单写一行成交（`TdTradeRowSeed` + `insert_td_trade_row`）：成交列表测试共用，列清单唯一实现 |
| `apps/ctp/tests/td_config_fixture.h` | `dztd_ctp.json` 的 `td` section 唯一实现（`TdConfigSeed` + `make_td_config_json()`）：先构造 `TdConfig` 再经宏 `to_json` 出 JSON，零手写键字面量；形状漂移在夹具使用方 target（`dztd_ctp_td_config_test`）编译期暴露。`td_config_test` 与 smoke 共用（#281） |
| `apps/ctp/tests/shm_frame_reader.h` | td 会话层测试的 SHM 帧读取/解码：`read_frames(shm::Reader&)`（拷贝新增帧，Reader 只前进不回头）+ `position_frame_instruments()` / `trade_frame_instruments()` / `order_frame_instruments()` / `trading_account_frame_accounts()` / `last_position_frame()`（按帧类型取合约/账户代码或最后一条持仓帧）。解码走生产读端同款 `shm::FrameView`，不手写 `reinterpret_cast` + `memcpy`。`td_position_lifecycle_test` / `td_place_order_validation_test` 直接共用；`td_login_chain_test` / `td_query_channel_test` / `td_order_report_test` / `td_session_lifecycle_test` / `td_bank_balance_test`（#934）经 `td_scenario_fixture.h` 共用；`td_api_assembly_test` / `td_l3_concurrency_test` 经 `td_api_assembly_fixture.h` 共用（#911） |
| `apps/ctp/tests/instrument_row_fixture.h` | CTP 合约查询响应行（`OnRspQryInstrumentField`）的唯一构造入口：`InstrumentRowSeed`（合约码 / 交易所 / ProductID / product_class / price_tick / 乘数 / 四个下单量 / IsTrading / PositionDateType / request_id）+ `make_instrument_row()`（只产数据行 `is_last=false`，带 `rsp_info` 的收口行由用例改写返回值）。`td_position_lifecycle_test` / `td_place_order_validation_test` 共用——两份内联夹具在 #578 扩字段时已实质分叉（#409/#551 同型先例） |
| `apps/ctp/tests/persist_writers_fixture.h` | `TwoPersistWriters`：#643 起 AccountSession 用例的**两个持久化写入者**装配（建 `trade.db` / `market.db` + 起两个真 `PersistWriter` 线程 + TearDown 逆序停止），暴露 `trade()` / `market()` / `writers()` / 两个库路径；只做装配，不含 gtest 与断言。`td_position_lifecycle_test` / `td_place_order_validation_test` / `td_cancel_order_test` 直接共用；`td_login_chain_test` / `td_query_channel_test` / `td_order_report_test` / `td_session_lifecycle_test` / `td_bank_balance_test`（#934）经 `td_scenario_fixture.h` 共用（内联副本会随写入者构造/路径约定漂移） |
| `apps/ctp/tests/td_test_harness.h` | `TestHarness` + `VirtualClock`：AccountSession 假 CTP 测试夹具的**唯一实现**（#906，ADR 0085；#909 增加测试端泵；#910 增加报单/撤单回报回调 dispatch；#931 增加改密两回调 dispatch；#932 增加出入金六类回调 dispatch；#933 增加转账流水查询回调 dispatch；#934 增加银行余额查询三回调 dispatch；#936 增加银行发起/冲正 10 回调 dispatch；ADR 0092 Amend 增加 `kRspQryInvestorPositionDetail` dispatch）——持有会话（经构造工厂注入假 API）、假 CTP 库、测试后端与虚拟时钟，构造时不调用生产 `open()`；`pump_one()` / `pump_until()` / `pump_all()` 按虚拟时钟到期时刻把测试后端回调交付到公开 `AccountSession::on_*` 入口（不 sleep、不启线程），`clock()` / `advance_clock()` 暴露虚拟时钟，每个实例持有独立后端与时钟（多会话隔离）；泵不自动调用 `flush_pending_order_reports_for_test()`（订单聚合行由用例显式 flush）；八个 AccountSession 测试目标 `td_cancel_order_test`（#906）/ `td_place_order_validation_test`（#907）/ `td_position_lifecycle_test`（#908）/ `td_login_chain_test`（#909）/ `td_query_channel_test`（#909）/ `td_order_report_test`（#910）/ `td_session_lifecycle_test`（#910）/ `td_bank_balance_test`（#934）共用；#932 增加六类出入金回调 dispatch：`FakeCallbackKind::kRspFromBankToFuture` / `kRspFromFutureToBank` / `kRtnFromBankToFuture` / `kRtnFromFutureToBank` / `kErrRtnBankToFuture` / `kErrRtnFutureToBank` 按 `account_id` 交付到 `AccountSession::on_rsp_transfer` / `on_rsp_future_to_bank` / `on_rtn_transfer` / `on_rtn_future_to_bank` / `on_err_rtn_bank_to_future` / `on_err_rtn_future_to_bank`；#933 增加 `FakeCallbackKind::kRspQryTransferSerial` 按 `account_id` 交付到 `AccountSession::on_rsp_qry_transfer_serial`；#934 增加 `FakeCallbackKind::kRspQueryBankAccountMoneyByFuture` / `kRtnQueryBankBalanceByFuture` / `kErrRtnQueryBankBalanceByFuture` 按 `account_id` 交付到 `AccountSession::on_rsp_bank_balance` / `on_rtn_bank_balance` / `on_err_rtn_bank_balance`；#936 增加 10 个银行发起/冲正回调 dispatch：`FakeCallbackKind::kRtnFromBankToFutureByBank` / `kRtnFromFutureToBankByBank` / `kRtnRepealFromBankToFutureByBank` / `kRtnRepealFromFutureToBankByBank` / `kRtnRepealFromBankToFutureByFuture` / `kRtnRepealFromFutureToBankByFuture` / `kRtnRepealFromBankToFutureByFutureManual` / `kRtnRepealFromFutureToBankByFutureManual` / `kErrRtnRepealBankToFutureByFutureManual` / `kErrRtnRepealFutureToBankByFutureManual` 按 `account_id` 交付到 `AccountSession::on_rtn_bank_to_future_by_bank` / `on_rtn_future_to_bank_by_bank` / `on_rtn_repeal_bank_to_future_by_bank` / `on_rtn_repeal_future_to_bank_by_bank` / `on_rtn_repeal_bank_to_future_by_future` / `on_rtn_repeal_future_to_bank_by_future` / `on_rtn_repeal_bank_to_future_by_future_manual` / `on_rtn_repeal_future_to_bank_by_future_manual` / `on_err_rtn_repeal_bank_to_future_by_future_manual` / `on_err_rtn_repeal_future_to_bank_by_future_manual` |
| `apps/ctp/tests/fake_ctp/fake_ctp_backend.h` | `FakeCtpBackend`：假 CTP 库的测试后端（请求记录 + 虚拟时钟时间戳、返回码覆盖、默认 happy path 种子、故障注入/脚本与待泵回调、注册/Init/Release 记录等稳定能力）；具体请求记录结构、回调类型、返回码配置、种子/脚本/注入助手与待泵回调 API 以本头文件为准；`TestHarness`、协议场景测试、`TdApi` 装配/L3 用例与假 CTP 库自检共用；不进入生产（只链测试目标、不 install） |
| `apps/ctp/tests/fake_ctp/fake_trader_api.h` | `FakeTraderApi`：以真实厂商头为编译契约的 `CThostFtdcTraderApi` 测试替身——手写 override 集合见本头文件，其余纯虚方法由 `scripts/gen_fake_ctp_stubs.py` 生成 stub（勿手改）；16 个业务 `Req*` 手写方法（登录链 / 查询 / 报单录入 / 撤单 / 改密 / 出入金 / 银行余额查询）成功后触发测试后端消费脚本/故障并生成待泵回调；测试接缝 `factory_backend()` / `set_factory_api_version()` / `reset_factory_api_version()` 见本头文件。计数注记：`handwritten=22 pure_virtual=140 req=16`（真相源为头文件 override 声明与 `python3 scripts/gen_fake_ctp_stubs.py --check`；preflight 的 `scripts/check_shared_test_headers.py` 会校验）；`TestHarness`、`td_api_assembly_test` / `td_l3_concurrency_test` 与假 CTP 库自检 `apps/ctp/tests/td_fake_ctp_lib_test.cpp` 共用；不进入生产（只链测试目标、不 install） |
| `apps/ctp/tests/td_scenario_fixture.h` | `TdScenarioFixture`：协议场景测试（登录链 / 查询通道 #909、报单回报 / 会话生命周期 #910、银行余额查询 #934、银行发起/冲正事件源 #936）的共享夹具——临时库 + `TwoPersistWriters` 双写入者 + SHM 通道/读者 + `TestHarness`/测试后端/虚拟时钟/泵 + 通知与账户状态捕获 + SQLite/SHM 只读断言助手（`scalar_int` / `scalar_text` / `scalar_double` / `scalar_market_int` / `read_frame_instruments`（持仓/成交/委托/资金帧）/ `flush_persist` / `flush_order_reports`）+ 登录推进助手（`begin_login_from_connected` / `pump_until_state` / `pump_to_ready`）+ 多会话可独立捕获通知/三态的 `make_harness(account_id, notifications*, pushed_account_states*)`；#933 增加 `expect_ready_transfer_serial_wake_armed()`（Ready 后定时器队列仅余转账流水首查 lane 唤醒的共享断言）；`td_login_chain_test` / `td_query_channel_test` / `td_order_report_test` / `td_session_lifecycle_test` / `td_bank_balance_test`（#934）共用；既有 `td_position_lifecycle_test` 内联夹具不迁移 |
| `apps/ctp/tests/td_api_assembly_fixture.h` | `TdApiAssemblyFixture`：真 `TdApi` 装配/L3 专项共享夹具（#911）——临时 `DZTRADER_HOME`（`ScopedHome`）、交易/行情库、`dztd_ctp.json`、唯一事件通道 writer/observer reader、与 `TdApi` 共享的信号量、真 `TdApi` 与 `run()` 线程；提供真实帧写入、有界条件等待（信号量唤醒，不 `sleep_for`）、经真实 `TdSpi` 的登录链与回调交付（`deliver_pending_callbacks` 一次交付全部待回调、`deliver_next_callback` 单步交付供停在登录链中间态 / #1226）、帧断言、`trade.db` 只读标量断言与配置落盘失败注入等稳定能力；#934 增加 `write_bank_balance_req` 与 `bank_balance_rsp_frames`；#936 增加 10 个银行发起/冲正回调的假 CTP 回调交付（`deliver_fake_callback_to_spi` 按 `FakeCallbackKind` 调用 `TdSpi::OnRtnFromBankToFutureByBank` / `OnRtnFromFutureToBankByBank` / `OnRtnRepeal*` / `OnErrRtnRepeal*Manual`，optional 缺失按 `nullptr` 传，供 `deliver_pending_callbacks` / `pump_until` 注入）；具体帧类型、回调类别、注入与断言助手以本头文件为准；`td_api_assembly_test` / `td_l3_concurrency_test` 共用（不服务单线程 `TestHarness` 用例） |
| `apps/ctp/tests/fake_ctp/fake_md_backend.h` | `FakeMdBackend`：假 MD CTP 库的测试后端（MD 请求记录 + 虚拟时钟时间戳、返回码标量/FIFO、默认 happy path 种子、故障步骤与显式回调注入、注册/Init/Release 记录、虚拟时钟泵接口）；`FakeMdApi`、`md_api_assembly_fixture.h` 与假 MD 库自检 `apps/ctp/tests/md_fake_ctp_lib_test.cpp` 共用；不进入生产（只链测试目标、不 install） |
| `apps/ctp/tests/fake_ctp/fake_md_api.h` | `FakeMdApi`：以真实厂商头为编译契约的 `CThostFtdcMdApi` 测试替身（#1129 / ADR 0085 Amend）——手写生产实际使用的 7 个纯虚方法（`Release` / `Init` / `RegisterFront` / `RegisterSpi` / `SubscribeMarketData` / `UnSubscribeMarketData` / `ReqUserLogin`），其余 8 个由 `scripts/gen_fake_ctp_stubs.py` 生成 stub（勿手改）；测试接缝 `factory_backend()` / `set_factory_api_version()` / `reset_factory_api_version()` 见本头文件。计数注记：`handwritten=7 pure_virtual=15 req=1`（真相源为头文件 override 声明与 `python3 scripts/gen_fake_ctp_stubs.py --check`；preflight 的 `scripts/check_shared_test_headers.py` 会校验）；`md_fake_ctp_lib_test` 与 `md_api_assembly_fixture.h` 共用；不进入生产（只链测试目标、不 install） |
| `apps/ctp/tests/md_api_assembly_fixture.h` | `MdApiAssemblyFixture`：真 `MdApi` 装配场景共享夹具（#1129 / ADR 0085 Amend）——临时目录 + md/event SHM 通道及进程唯一名 reader/信号量 + 临时 `dzmd_ctp.json`（测试 seed `md` 参数并关闭 `auto_login` 防墙钟排程）+ 注入/空工厂构造真 `MdApi` 与 `run()` 线程；提供真实帧写入（`REQUEST_MD_CONNECT` / `REQUEST_MD_DISCONNECT` / `REQUEST_MD_SUBSCRIBE` / `QUERY_MD_SUBSCRIPTIONS` / `QUERY_FULL_SNAPSHOT` / `SHUTDOWN`）、有界条件等待（不 `sleep_for`）、经已注册 `CThostFtdcMdSpi` 的回调泵、状态/进度/配置帧断言与 md 通道 tick 读取；`md_login_chain_test` / `md_subscription_test` / `md_gateway_lifecycle_test` 共用；不进入生产（只链测试目标、不 install） |
| `libs/shm/tests/test_util.h` | shm 测试工具函数：`unique_channel_name`（进程+时间戳唯一通道名）、`test_shm_dir`（进程唯一临时 shm 目录）、`create_page_file`、`cleanup_channel` / `cleanup_test_dir`；不含 GTest，PerfBench 也能用 |
| `libs/shm/tests/test_fixture.h` | `ShmTestBase`：shm 用例共用的 gtest fixture（SetUp 分配唯一通道名与临时目录，TearDown 清理）。单独成头而非并入 `test_util.h`：PerfBench 包含工具头但不链 GTest，夹具头不能把 gtest 带进基准目标 |
| `libs/shm/tests/test_ipc_util.h` | 多进程 IPC 用例的辅助进程框架：`spawn_helper`（测试二进制自派 `--dz-test-helper` 子进程）、`wait_with_timeout` / `wait_for_file`，以及 `--dz-test-helper` 子命令分发的 `run`；含 `mutex_lock_and_hold`、`sem_notify`、`sem_wait`、`sem_wait_for_and_notify`、`channel_writer_write` 等子进程侧动作 |
| `apps/webui/tests/fake_data_change_notifier.h` | `FakeDataChangeNotifier`：`DataChangeNotifier` 的测试假实现，按调用顺序记录 `broadcast_data_changed` 的 scope 与 `kick_user` 的 username，供 controller / WS 测试注入断言 |
| `apps/webui/tests/text_capturing_sink.h` | `TextCapturingSink`：捕获全部 spdlog 日志文本的测试 sink（`lines`），供 controller 用例断言日志不回显密码值/整 body；`td_transfer_controller_test` / `td_password_controller_test` / `td_bank_balance_controller_test` 共用（#934） |
| `apps/webui/tests/fake_td_account_registry_store.h` | `FakeTdAccountRegistryStore`：`TdAccountRegistryStore` 的内存假实现，按 gateway 保存整组 `account_ids`，用 `fail_load` / `fail_replace` / `fail_delete` 注入失败路径；生产路径仍只有 `RepositoryTdAccountRegistryStore` 一实现 |
| `apps/webui/tests/fake_ws_connection.h` | `FakeWebSocketConnection`：`drogon::WebSocketConnection` 的假实现，按顺序记录 `sent` 文本帧、`throw_on_send` 注入发送失败、`closed` 记录关闭；`WsController` 相关用例（`ws_controller_td_recent_test` / `ws_strategy_output_test` / `strategy_controller_test`）共用（#1012 从三份逐字副本收敛） |
| `apps/webui/tests/td_position_row_writer.h` | 按交易库 `positions` / `trading_accounts` 表列清单各写一行（`TdPositionRowSeed` + `insert_td_position_row`、`TdTradingAccountRowSeed` + `insert_td_trading_account_row`）：列清单唯一实现，仅限 `apps/webui/tests/` 内共享（与 `td_order_row_writer.h` / `td_trade_row_writer.h` 同型，跨模块不可复用） |
| `apps/webui/tests/td_transfer_serial_row_writer.h` | 按交易库 `transfer_serials` 表列清单写一行转账流水：列清单唯一实现，仅限 `apps/webui/tests/` 内共享（与 `td_position_row_writer.h` 同型，跨模块不可复用） |
| `apps/webui/tests/td_market_db_fixture.h` | 行情库（`market.db`）夹具的**唯一实现**：`create_market_db`（master 建库门面 `ensure_market_db`，四张表含合约字典，建库后即可直接写）+ `insert_market_instrument`（按 `instruments` 列清单写一行合约）、`exec_sql`（直接执行一条 SQL：造/改库形态的唯一实现，测试侧不各抄 `sqlite3_exec` 包装）；dzweb 行情库读路径直接引用 `marketstore::kMarketSchemaVersion`（#709 已删除本地版本常量与 `static_assert` 漂移守卫）。#644 双库读起三个列表查询 / 域服务 / 基准共用：合约元数据写行情库，不再写交易库 |
| `apps/webui/tests/sysmon_snapshot_fixture.h` | 契约合法的最小 SYSMON 快照的唯一实现（`SysmonSnapshotSeed` + `sysmon_snapshot_fixture()`，`nlohmann::json`）：形状（`availability.metrics` 全 15 键 + `clock` 域快照空态（见《帧契约：系统监控》§2.9）+ 各域 null 占位）固定在本头，两处调用点只给「本例关心的数值」（CPU 总量 / 型号 / 核数），#309 AC5 抽取（原先两份内联副本已实质漂移：controller 那份缺 `core_frequencies` 与根级 `temperature`，过不了 `validate`；#295 finding 5 的键数漂移同源） |
| `apps/webui/tests/ready_shm_fixture.h` | 真 SHM 事件通道夹具的唯一实现（`ReadyShmFixture`：建唯一通道、`capture_inst_frame` 按 type+instance_id 解定向帧、`capture_ext_frame` 解无 instance_id 帧（如 `REQUEST_PROCESS_CONTROL`）、`has_any_frame` 否定用例判据、`block_next_write_page` 确定性构造写帧失败（占满当前页并阻塞下一页的页文件，返回被阻塞目录路径）、析构清理）：`td_account_controller_test`、`td_account_registry_test`、`td_bank_balance_controller_test`、`td_batch_cancel_controller_test`、`td_cancel_order_controller_test`、`td_control_domain_service_test`、`td_gateway_controller_test`、`td_password_controller_test`、`td_place_order_controller_test`、`td_refresh_controller_test` 与 `td_transfer_controller_test` 共用，避免「帧解码/清理/写失败构造」副本分叉（#409 审查发现；#963 收口写失败构造） |
| `apps/webui/tests/td_write_endpoint_fixture.h` | 交易写端点（资金刷新、手工下单、手工撤单）用例的**预检播种**唯一实现：`prime_td_gateway_running` / `prime_td_gateway_stopped`（契约 process 形状的进程配置 + `process_status`，含 restart 段）、`seed_td_registry_account`（注册表整组 reconcile + 标记收到配置帧，使 `available()` 为真）、`mark_td_account_ready`（`ACCOUNT_STATUS` Ready 进在线集合）、`td_strategy_process_config_entry` / `merge_td_process_config` / `register_td_strategy` / `register_td_non_strategy_process`（策略与普通进程条目的合法配置形状 + 合并写回全量进程配置映射；手工单 `strategy_id` 大小写规范化与保留名判据播种，#1309）：`td_refresh_controller_test`、`td_place_order_controller_test`、`td_cancel_order_controller_test` 与 `td_account_online_guard_test` 共用——四者测的是同一个账户在线守卫，播种形状分叉会让某一份静默测着旧前置（#551/#555 审查发现，同 #409 的 `ready_shm_fixture.h` 分叉） |
| `apps/sysmon/tests/sysmon_e2e_support.h` | dzsysmon 进程级 e2e 的共享机械约定：`e2e_strict`（`DZ_SYSMON_E2E_STRICT=1` 时前置不满足从 SKIP 升为 FAIL）、`event_semaphore_busy` / `remove_semaphore`（机器全局事件通道占用检测与清理）、`sysmon_executable` / `spawn_dzsysmon` / `stop_dzsysmon`（真实子进程启停）；不含 gtest，SKIP/FAIL 由调用方决定 |
| `libs/strategy_api/src/db/tests/mysql_test_env.h` | 仅 `DZ_WITH_MYSQL` 编译的 MySQL 用例辅助：`configured` 判定 `DZ_TEST_MYSQL_HOST` 是否配置、`server` / `unique_database_name`（`dz_test_<pid>_<rand>`）/ `create_database` / `drop_database` / `scalar` / `config_for`；未配置时 `GTEST_SKIP` 由用例自行调用 |
| `apps/master/tests/io_context_wait.h` | `dztrader::test::run_io_until(io_context&, pred, timeout)`：以 20ms 为片驱动 io_context 直到判据成立即早退（超时只是上限，不是同步手段）。master 进程级用例等待外部事件（子进程退出 / reap / async_wait 回调）共用：#335 门禁 flaky 的收敛 |
| `apps/master/tests/frame_test_support.h` | `dztrader::test::frame_has_instance_id(dztrader::FrameType)`：master 测试侧「帧是否含 `instance_id`」判定的唯一实现（`switch`：false 列表 = 无实例 ext 帧并集，default = 含实例）；`ProcessControlFrameTest` 的 `drain_all`（`apps/master/tests/shm_manager_test.cpp`）、`StrategyRegister` 的 `drain_all`（`apps/master/tests/strategy_register_test.cpp`）与 smoke 的帧排空（`apps/master/tests/smoke/smoke_test.cpp`）共用；**新增无 instance_id 帧必须在此登记**（否则三处接收辅助一起漂移，#1011 首次 closing 红的根因） |
| `apps/master/tests/strategy_io_test_support.h` | 策略 I/O 测试共用工具：`wait_until`（轮询等待判据成立，超时只是上限）+ `BlockingGate`（可重入阻塞闸门，记录进入线程 id）；`apps/master/tests/strategy_io_writer_test.cpp` 与 `apps/master/tests/strategy_io_pipeline_test.cpp` 共用（避免两份逐字复制的等待/阻塞夹具） |

单一用途头豁免：使用者少于 2 个的头不需要登记（检查器自动忽略）。若一个头故意不共享、却被 2 个及以上测试 `.cpp` 包含，必须在头文件里写一行显式豁免标记并给出理由：

```cpp
// shared-test-header: exempt | reason=<为什么是有意不共享>
```

标记只认行注释的该形态，`reason=` 不得为空（缺理由会被检查器报红）；登记与标记二选一即可。检查器为 `scripts/check_shared_test_headers.py`，已接入 preflight（先跑 `--selftest`，再扫真实树）与 pre-commit（staged/deleted 的 `apps/`/`libs/` 下 C/C++ 文件或 `docs/unit-test-standard.md` 时无参全仓扫描；R4/R6 违规阻断并给修复路径，可被 `DZ_SKIP_HOOKS=1` 绕过、preflight 仍是权威）。

## 明确不做

- 不引入覆盖率工具（`CONTRIBUTING.md` §4；行覆盖 ≠ 行为覆盖）
- 不引入 GMock（替身走注入回调 / 手写 fake）
- 审查期不改代码：审查产出发现，修复走后续波次
- 不审冒烟测试的**业务正确性**（`apps/master/tests/smoke/` 按「测试质量」审，不按业务语义审）
- `apps/ctp/md/` 生产锁定：只读纳入审查，任何改动须先确认（AGENTS.md 硬门禁 1）

## 生效范围与维护

- **新写的测试强制适用**；存量测试按 §3.5 等条目的整改范围以审查结论为准（一次性整改 vs 存量豁免由审查决策）
- 判据变更直接改本文；与 build-appendix / CONTRIBUTING 的重叠按「本文管判据，彼处管机制与位置」消解
