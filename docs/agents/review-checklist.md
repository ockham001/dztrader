# 审查清单（Review Checklist）

> 用途：每票 `code-review` 的固定对照清单——先逐条核对 AC，再按高频 finding 分类主动搜。
> 配套：[ticket-closeout.md](ticket-closeout.md) §1（审查流程与冻结纪律）、[development-checklist.md](../development-checklist.md) C 段（机器门禁）、[unit-test-standard.md](../unit-test-standard.md)（测试判据）。

## 1. AC 逐条核对

- 拿 issue 原文，把每个 AC 拆成**可观测断言**（命令 + 期望输出/退出码），逐条打勾；报告贴真实退出码，不写"应该通过"。
- 无法满足或改口径的 AC：在报告"AC 对照"段写明哪条、为什么、是否已开/关联后续票；**不用"基本完成"含糊带过**（#124 AC6"全仓无残留"字面无法满足，收尾给出了契约否定条款与不可改 ADR 的例外说明）。
- 反向核对：diff 里每处改动都能追溯到某条 AC 或上一轮 finding；追溯不到的是 scope creep，删掉或拆票。
- 验证覆盖边界（等值、0、空、不可用、失败路径），不只走 happy path。

## 2. 高频 finding（#121–#125、#161、#394 实测反复出现）

### 2.1 注释/文档随自身改动漂移

改行为或删符号后，旧注释、README、组件文档仍在描述旧行为——编译与测试都不失败，只有人会读到错话。

- **已有机械防线（先跑，不要靠肉眼）**：`preflight` 的 `log format` 步现已启用 AGENTS §四的**引号规则**（#266）——自由文本类 `k={}`（`error`/`err`/`detail`/`msg`/`exception`/`what`/`text`）未加双引号即报 `log-format/unquoted-free-text`。这些值来自 `e.what()` / `sqlite3_errmsg()`，通常含空格或冒号（如 `no such table: orders`），旧规则只在文档里写着、检查器从未实现（#213 关了但清扫没做）。扫描面是 `apps/` + `libs/` + `strategies/`（#215 补上策略实现）。**规则边界是实测出来的**：`reason=` / `name=` / `path=` / `target=` / `value=` / `message=` **有意排除**——它们同时用于枚举标识符与自由文本（`reason=negative_volume` 一类有测试锁定），静态不可判定，其中 `value=` 的 19 处现存站点逐条核对全属误报（15 处数字实参、4 处运行期已加引号）。所以这几类 key 仍需人工判断，其余靠检查器。**边界与逐条证据的唯一维护处是 `scripts/check_log_format.py` 的 `FREE_TEXT_KEYS` 注释**——这里只留结论，不抄细节副本。
- **已有机械防线（先跑，不要靠肉眼）**：`preflight` 的 `docs links` 步现在还会校验活跃文档里**反引号包裹的仓库路径**与**反引号包裹的代码符号**是否仍然存在：snake_case 标识符（含反引号内 `foo<T>(...)` / `foo(...)` 调用与模板形）、带下划线的全大写宏及 `PREFIX_*` 通配宏族（`docs/components/`、`docs/frame_contracts/`、`docs/agents/`、`.opencode/skills/` 与根 README/GLOSSARY 及 `CONTRIBUTING.md` 等活跃文档；冻结归档与 ADR 豁免）。改/删文件后路径写错报 `backticked path does not exist`；删/改符号后文档仍写旧名报 `backticked symbol not found in code`（#191；白名单只收非代码名词——环境/计划/外部工具、帧名短称与历史记录；已实现又删掉的符号**默认不进白名单**——例外是文档把历史符号当反例或历史记录有意引用，此时显式登记并在检查器注释注明）。CMake glob 生成的测试 target 名（`file(GLOB ... tests/*_test.cpp)` + `foreach` + `dz_add_test(<prefix>_${testname})`）是 build 目标名而非源码符号，检查器从各 `CMakeLists.txt` 按实际 glob 命中文件推导并纳入符号索引；无法从 glob 推导的 `*_test` 名与普通缺失符号仍报错（#1142）。**这一步只覆盖存在性**——行为描述、口径文字仍要人核对。同一步还会校验 `apps/` + `libs/` 源码注释中的显式契约引用（`契约 <name> §N` / `《帧契约：<name>》§N` / `总则 §N`）：未知契约或缺失小节即红，字符串与非注释文本不扫描（#221）。**本地 `pre-commit` 也已接同一步（#988）**：staged 代码扫描根（`scripts/check_docs_links.py` 的 `SYMBOL_SCAN_ROOTS`/`SYMBOL_SCAN_ROOT_FILES`，含删除代码文件）或文档（含 `.opencode/skills/`）即跑 `scripts/check_docs_links.py`（工作区全仓扫描，纯代码提交实测约 5.5s（不含 clang-format/include hygiene）、目标 <10 秒），删/改符号致文档悬空不再等到收尾 `preflight` 才红；hook 可被 `DZ_SKIP_HOOKS=1` 绕过，push 前仍以 `preflight` 为准。
- 搜法：对 diff 里改动的每个函数/字段/配置键，反查全仓（含同文件相邻注释）提及它的地方；删掉的类/字段尤其要 grep 注释。
- 事实校准：文档里每一句「已实现 / 已接上 / 已支持」都要能在 diff 里指到对应代码；指不到就是**宣称先于实现**，与代码漂移同级（#157 曾把 `ConfigStore` 接线写进文档而代码未做）。反向同样成立：代码做了而文档没提，下一票会当成「还没做」重做。
- 本波实例：#123 删掉 `AlertEvaluator` 后 `snapshot_builder.cpp` 仍注释"告警判定与冷却在 AlertEvaluator 中完成"、`main.cpp` 两处"告警判定"措辞、README 资源监控条目仍写"经 UI 通知并冷却"。#155/#156/#157 的 9 轮修复**全部**动过 `docs/components/bar_strategy.md`——同一段落被连续改写 4 次，是这条规则最高频的复发点。

### 2.2 恒真 / 弱断言

断言写法让它永远通过（或只断言"没崩"），测试是绿的但语义没被守住。

- 搜法：逐个看新增断言是否可能为假——`not.toContain` / `toBeDefined` / `expect(fn).not.toThrow` / 只断言输入 flag 未断言最终状态；新字段是否真被断言。
- 搜法补充（#161）：**对比测试的 oracle 不得与被测实现共享**——若 A 内部就调用 B，用 A 的输出当 B 的期望是恒真；期望值必须来自 spec / 手写表 / 独立实现。
- **前端测试 oracle 不得依赖大小写敏感文件系统 / 路径分隔符**——`existsSync` 一类大小写断言在 Linux 绿、NTFS 恒真（#207 blocking finding）。**注意 CI 覆盖面的变化（#595）**：Windows job 已不再跑 vitest（前端五件套只在 Linux 跑，前端是纯 JS 工具链、无平台差异），因此这条**不再有 CI 兜底**——违反它的用例在 CI 全绿也会漏过去，只能靠本地在 Windows 开发机上跑一遍发现。
- **平台分支的断言要有实测依据**（#512 实机验收发现，blocking）：`#ifdef` / `#else` 分支里的期望必须有该平台实测证据（issue / 日志 / 样本）；写「某平台直返 / 不转换 / 恒等」时先问「凭什么这个平台不转换」；只在单一平台成立的用例必须平台守卫，否则 Windows CI 红。交叉判据见 [unit-test-standard](../unit-test-standard.md) 3.8。
- **经过 CTP 文本编码转换链的消息，断言不得整串比较**（#790 实测，Windows CI 红）：把中文字面量塞进 `CThostFtdcRspInfoField::ErrorMsg` 一类 CTP 文本字段、再对派生通知正文做 `EXPECT_EQ` 整串比较，是**平台相关**断言——生产侧 `to_utf8_from_gbk` 在 Windows 把 UTF-8 字节按 GBK 解释成 mojibake，Linux 侧合法 UTF-8 原样返回。搜法：新增/修改的断言里出现「中文期望值 + `message` / `last_error`」时，看该消息是否由 CTP 回报文本字段构造；是则改平台无关前缀/子串（`find(...) == 0` / `!= npos`）。修复先例 `88206db5`（`TdPositionLifecycleTest` 2 例，run 48837480219）。判据细节见 [unit-test-standard](../unit-test-standard.md) 3.8。
- **并发测试的阻塞期状态断言不得晚于释放闸门 / 唤醒并发线程**（#1010 实测，Windows CI 红）：涉及 `BlockingGate` / 条件变量 / 阻塞 sink 的并发用例，**禁止**在 `release_now()` / `join()` 或 `notify_all()` 之后断言只在该阻塞期成立的属性——`*_count()==0`、`queue_size()==0`、未落库等；释放后写线程可能抢先完成，Linux 本地绿、快平台（Windows）红。判据（judgement call）：阻塞期状态断言要么在释放闸门**之前**完成，要么改用事件 / 条件等待证明（`wait_until` 等谓词等到状态确定后再断言）。搜法：审 `BlockingGate` 测试时 `git grep -n -C 8 'release_now' -- '*_test.cpp'`，看 `release_now()` 之后到 `join()` / `flush_and_stop()` 之间是否还有 `*_count()` / `queue_size()` / 落库断言。反例：#1010 `StrategyIoWriterTest.EnqueueReturnsImmediatelyWhileSinkBlocked` 初版在 `gate->release_now(); producer.join();` 之后断言 `dropped_count()==0` / `written_count()==0`，PR run `50780543685` 的 Windows `ctp-master` 报 `writer.written_count() Which is: 9`（`LastTest.log` 7431-7437 行），修复 `4970d1ae` 把两条断言移到释放前。交叉判据见 [unit-test-standard](../unit-test-standard.md) 1.5 / 3.8。
- **Windows 空值环境变量不得用「平台不支持」让用例跳过**（#1014 实测，Windows CI 红）：`env::get` 对存在但为空的值返回 `optional("")`（不抛异常、不是 `nullopt`）；Windows 环境变量同样可以存在且为空，**禁止**以「Windows 不支持空值环境变量」为由加 `GTEST_SKIP()`——那会把未实测的平台行为掩盖成绿。`DZTRADER_PYTHON` / `DZTRADER_STRATEGY_ID` / `DZTRADER_STRATEGY_HOME` 等热路径需覆盖空串回落（存在但为空 ⇒ 回落到默认身份 / 路径），两平台跑同一断言。搜法：`git grep -n 'GTEST_SKIP' -- '*_test.cpp'` 看是否有以平台不支持为由跳过空值环境变量用例；再查 `env::get` 实现是否在 `val.string()` 前判空（Windows 空串经 Boost 转型抛 `size_as_utf8` `ERROR_INVALID_PARAMETER`），以及 `DZTRADER_*` 热路径调用方是否处理空串回落。反例：#1014 `EnvTest.GetEmptyValueVar` 原用 `#else GTEST_SKIP() << "Windows does not support empty-value env vars"` 掩盖缺陷，PR run `50899059990` 的 Windows `sysmon-api` 让 `StrategyIdentityEnvTest.EmptyEnvValuesFallBackToExeIdentity` 报 `dz_init failed: size_as_utf8 ...`（`LastTest.log` 32039-32040 行）；修复 `b43d9c50` 在 `env::get` 判空返回 `std::string{}` 并让该用例两平台运行。交叉判据见 [unit-test-standard](../unit-test-standard.md) 3.8。
- **Windows PATH / 可执行文件身份断言不得比较路径字符串**（#1014 实测，Windows CI 红）：Boost.Process v2 `find_executable` 返回的扩展名大小写取自 PATHEXT，Windows 上可能是 `.EXE`（测试夹具常写 `python.exe`）；断言 `resolve*` / `resolve_python_interpreter` 等解析结果时用 `std::filesystem::equivalent`（或其它文件身份判据）比较文件身份，**不要** `EXPECT_EQ(resolved, expected.string())` 比较路径字符串。搜法：`git grep -n 'find_executable\|PATH' -- '*_test.cpp'`，看是否对 `resolve*` 结果做 `EXPECT_EQ(... .string())`，并核对期望是否由文本文件名拼接而来。反例：#1014 `ProcessSupervisorTest.ResolvePythonInterpreterPriorityOrderAndPathFallback` 实得 `...\path_python\python.EXE`、期望 `...\path_python\python.exe`（PR run `50899059990` 的 Windows `ctp-master`，`LastTest.log` 4865-4869 行）；修复 `b43d9c50` 改为 `std::filesystem::equivalent`（3 处）。交叉判据见 [unit-test-standard](../unit-test-standard.md) 3.8。
- **测试源码的 Windows-only 形态（规则 5 / R11 / R12 / R13，均已机械化）**（#1337 / #1345 实测，Windows CI 红；#1356 由 #1316 Standards 审查拦下）：① 非 ASCII 路径 / 文件名字符串字面量在 Windows 上按 ANSI 代码页解析，文件操作测试必 FAILED → `check_test_portability.py` 规则 5 拦（文件操作测试用 ASCII 名；纯函数路径校验 / percent-encode 用例确需非 ASCII 字面量时，在命中行或紧邻上一行写 `// NOLINT(non-ascii-path): <理由>` 豁免，#1337）；② `small` / `near` / `far` 等 Windows SDK 头宏当未限定标识符会被宏展开成类型关键字 → `check_msvc_hazards.py` R11 拦（命中只能改名，加限定不免疫对象宏展开，#1337）；③ `std::filesystem::path` 拼接实参传给首参为 `std::string` / `const std::string&` 的函数在 Linux 隐式转换能编译、MSVC 因 `path::value_type` 是 `wchar_t` 报 `C2664` / `C2737` → `check_msvc_hazards.py` R12 拦（给 path 表达式显式 `.string()`；`std::filesystem::path` 形参的函数不需要转换，#1314 / 修复 `49e61da0`）；④ `std::chrono::file_clock::to_sys` / `from_sys` 在 MSVC 的 `file_clock` 上不存在（只有 `to_utc` / `from_utc`，libstdc++ 的 `to_sys` / `from_sys` 是 GNU 扩展），Linux GCC 13 能编译、MSVC 编译失败 → `check_msvc_hazards.py` R13 拦（改用 `time_point_cast` 差值平移或复用既有可移植换算；#1316 `apps/webui/strategy_file_audit.cpp` 第 470 行，修复 `3bb0c866`）。判据与证据见 [build-appendix](build-appendix.md)「Windows 编译陷阱」的 R11 / R12 / R13 条目与「单元测试约定」的规则 5 条目；自检 `python3 scripts/check_msvc_hazards.py --selftest` / `python3 scripts/check_test_portability.py --selftest`。
- **测试 TU 过大触发 MSVC C1128（COFF 节数上限）**：gtest / nlohmann 宏展开让大测试翻译单元超节数上限，Linux 本地门禁看不见（#1316 Windows CI run 53013603269，`strategy_controller_test.cpp` 约 7,972 行 / 158 例）。已由 `dz_add_test` 在 MSVC 下统一 `/bigobj`（CMake 配置默认，不用逐目标记，也不需要新检查器 / 源码标记）；测试文件继续增长时不要移除该默认，也不要写回逐目标特例。判据与证据见 [build-appendix](build-appendix.md)「Windows 编译陷阱」的 C1128 / `/bigobj` 条目。
- **用变异探针代替肉眼判断「这批测试有没有判别力」**（#557 复盘）：`python3 scripts/mutation_probe.py <源文件> --test <测试文件> --baseline`。它把实现改坏再跑测试，把**没被抓到**的改动逐条列出——「测试全绿」对「实现改错但测试也写错了」这类缺陷零判别力。#557 首版 2404 例全绿 + 三槽门禁全绿，6 轮审查仍挖出 8 个真实缺陷，第 5 轮原话：*"Gates green — both defects are behavioral, not caught by the suite."* 同型：#552 删掉整个 resize re-clamp `watch` 后 33 例仍全绿、删掉 `focusIsInside` 守卫后 37 例仍全绿。**探针是探针不是门禁**（不设存活性阈值、不进 CI）——存活变异里正常噪音（等价变异）与真缺陷混在一起，判读靠人。
  - **JS / TS 侧（#1087）**：只支持纯 `.ts` / `.js` / `.tsx` 模块；`.vue` / `.svelte` SFC 不支持——直接 exit 2，跳过并在报告说明（口径与 [verifier-prompt.md](verifier-prompt.md) §1 的 JS / TS 探针条目一致，以该处为单一真相源）。
  - **C++ 侧（#684）**：`python3 scripts/mutation_probe.py <源文件> --lang cpp --target <cmake测试target> --baseline`。`--build-dir` 默认探测 `build/*/x86_64/Release`，`--filter` 可加 `--gtest_filter`。算子是会翻的比较符/布尔常量、`if (...) { throw ...; }` 整块删除、单行 `return X;` 删除、**单行调用语句删除**（`create_directories(parent, ec);`）、前置 `!` 增删。输出比 JS 侧多一段「被杀死明细」（每个变异是被**哪个用例**抓到的）——那才是判断「补哪条测试」的依据。**它不修改工作区**：变异只落在 `.cache/mutation/<target>-<hash>/` 的副本上，跑完自己断言 `git status` 前后一致 + 源文件字节相同。实测两个方向都验过（#682 的实例）：删 sysmon `write_json_atomic` 里的 `create_directories`，带上 `GenerateDefaultCreatesMissingParentDirectory` 时报「被杀死」，`--filter=-...` 排掉该用例后报「存活」——正是「24 例全绿也没抓到」的那个洞。
  - **聚焦改动区域（#1191）**：只对与改动相交的候选跑探针，用 `--lines START-END` 或 `--changed-from <ref>`（C++ 与 JS/TS 通用）；输出在 baseline 前报告 `focus: <行段> candidates=N will_try=M`，范围内 0 候选会明确提示不能据此判定判别力（参数细节见 `--help`）。
- 本波实例：#122 折叠组"不得用 0 冒充"原用恒真的 `not.toContain`，改为值列精确断言（`bc3ee97`）；#123 给进入记录补了 `since_unix_sec` 却未断言、AC2"静默清除"原只断言输入 flag 未验状态真被清掉（`46879e8`、`281270b`）；#557 断言一个**无条件渲染**的关闭按钮来"证明"按钮恢复可用（该断言恒真）、`toContain('成交')` 断言 AllTraded 而文案是「未**成交**余量」（子串即命中）。

### 2.3 删除不彻底留孤儿

删功能/改口径后残留的引用、注释、测试夹具、配置键——有的编译不过，有的复用旧名藏很久。

- 搜法：按被删符号/字段/旧术语全仓 grep（源码、测试、schema、文档；`.cache/`、`.dztrader_dev/` 等运行产物除外）；保留下来的 include/常量逐个确认"谁还在用"。
- **已有机械防线（先跑，不要靠肉眼）——include 孤儿**：`preflight` 的 `include hygiene` 步（#685，`scripts/check_include_hygiene.py`）会报「include 了但没用」的标准头。判据是**编译器自证**，不是手抄符号表；覆盖的头集合随脚本演进。**判据细节、覆盖范围与实测误报率只维护在脚本的模块注释里**（`--print-headers` 打印当前覆盖集）——这里不抄副本。存量由 `scripts/include_hygiene_baseline.txt` 豁免，且**只许收缩**（新增违规写不进去）。
- 本波实例：#124 删关注路径链时 AC 要求"无 `watch_path`/`watched` 残留"，全仓仍有 7 处命中（契约的"字段不存在"否定条款 + 不可修改的 ADR 0034）——判定口径是"删干净实现与文档描述，否定条款保留，并在报告记录例外"；#123 确认 `formatBytes()` 虽曾服务已删字段，但 `history.max_bytes` 仍在用，不是孤儿。

### 2.4 同一事实两处定义

同一判定/常量/状态在多个位置各写一份，改动时必然漂移（也是"改一处漏一处"的温床）。

- 搜法：新增的阈值、分类谓词、状态映射、字符串常量，先问"别处是否已有同义实现"；反过来，看到两处比较同一字段就应收敛成唯一入口。
- **同形函数（最容易漏的形态）**：两个函数体逐行相同、只有一处**比较器或键取法**不同，就是同一事实两处定义。判据：把那一处参数化后，两个函数是否退化成同一个？是则收敛成一份 + 两个薄配置。探测：抽取完成后 grep 被抽走函数名，确认旧位置只剩转发（几行）而不是实现；剩的实现若还被两处各留一份，说明抽取只做了一半。本波实例：#248 `mergeOrderRows` / `mergeTradeRows` 逐行同构（只有业务键不同），首轮审查漏掉、第 2 轮才抓出。
- 本波实例：#122 排序 / 正文池 / 折叠池三处各自重推 `used_ratio === null`，抽出唯一分类口径 `hasReadableCapacity`；#123 日志级别映射原由调用方 switch 一套、记录又自带级别，改为直接 `spdlog::log(record.level, ...)`；#125 Topbar 卷徽章同时存 `stateClass` 与 `level`，class 改由 level 派生；#246 锚点单源、#247 状态集合单源（同类形态连续三票复发）。
- 边界：两处字面量相同但**语义不同**时不要合并——#123 `SYSMON_ALERT_*`（协议取值）与 `SYSMON_THRESHOLD_*`（日志标识）刻意分开，合并会让"改日志用词"连带改协议校验；保留两处时在注释写明取舍。

### 2.5 术语口径

同一概念在不同文件叫不同名字（告警/越限、零容量/无容量、关注卷/全部卷），或契约术语与实现/UI 措辞不一致。

- 搜法：对照 [GLOSSARY.md](../../GLOSSARY.md) 与相关帧契约；改名的提交里 grep 旧术语，确认 store/视图/测试/文档同一口径。
- **已有机械防线（先跑，不要靠肉眼）**：`preflight` 的 `GLOSSARY avoided terms` 步（`scripts/check_glossary_avoid_terms.py`，`--selftest` 内置于该步，扫描 tracked 文本文件）只机械拦截脚本 `ENFORCED` 全仓显式词表（#915）与 `CODE_PATH_ENFORCED` 代码路径限定词表（#1081，仅 `apps/` `libs/` `strategies/`）内的高信号避免词；**其余 `_避免_` 词仍靠人工核对**。词表唯一维护处是脚本的 `ENFORCED` / `CODE_PATH_ENFORCED` 表与模块注释（边界/豁免说明），这里不复制词表——文档也不写全仓词表被拦截词的字面量，否则全仓扫描会命中文档自身。
- 本波实例：#122 折叠分组名统一为契约的「无容量挂载」（store/视图/测试一致）；#123 全局把「告警」改为「越限」并对齐 README/组件文档/`alert_e2e` 注释；#124 在卷去重注释里明确输出顺序"确定性但不是契约语义"，防止后人把副产物当契约。

### 2.6 诊断消息形态（日志 k=v 的边界）

诊断/日志的 `message` 字段与 `| k=v` 的分工被搞混时，下游会二次解析或误读字段。

- 搜法：`message` 字段只写**纯 prose**；`| k=v` 只由日志站点拼接，引号值内不得再嵌 `| k=v`（否则会被包成 `error="… | k=v"`）。
- 本波实例：#161 审查发现依赖缝的 `message` 内嵌 `| k=v`，又被日志站点包成 `error="…"`；改为纯 prose、字段由站点统一拼。

### 2.7 共用 helper 的改动（本波 #394 实测）

改动被多个调用点共用的函数 / 类型时，行为不变必须**逐个调用点核**，不能只看被改的那一处。

- 触发条件：改动的符号被 ≥3 处调用，或改的是 `runOp` / 工厂 / 基类 / 公共类型这类「一对多」的形状。
- 搜法：一次拿全调用方用 `git grep -n '<symbol>(' -- apps libs`。逐个看：是否 `await` 后丢弃返回值、是否依赖原来的返回类型、早退路径的语义有没有被悄悄改变。
- 本波实例：#394 把 `marketSources.ts` 的 `runOp` 返回类型从 `Promise<void>` 改成四态联合，以把删空信号穿透到组件层。18 个调用点里只有 1 个消费返回值，其余 17 个 `await` 后丢弃——**行为不变是核实出来的，不是假设**（审查 agent 第一件事就是逐点确认这个）。
- 反向也成立：如果改共用 helper 是为了服务**单个**调用点，先问「能不能不改它」——组件层自己判断往往更简单（#394 一开始就被质疑 Symbol 方案过度设计，核实后确认不能改：组件层只看 `length===1` 无法区分下发成功/失败，会误报）。这类取舍要写进注释，否则后来者会重复怀疑。

### 2.8 自搜项（#284 首轮 2 条 BLOCKING 全是这两条）

与上面各类 finding 并列，这两条是每次 review 的固定自搜动作（不等它出现，而是主动核）。它们只靠人工读出来——没有任何机械检查覆盖。

- 自搜项 A —— 注释/文档里引用的历史票号、commit、ADR 决策号必须能核实（#284 首轮 Standards 第 1 条 BLOCKING；ADR 决策号一项由 #505 增补）。
  - 搜法：新增或改动的每处历史归因（`（#N）` / `见 commit abc1234` / `<SHA> 引入`），用 `git log -S'<被归因的字符串>'` / `git log --all --grep='#N'` 核实；**核实不到就直接写完整 SHA**（先用 `git log --all --oneline -S'<keyword>'` 找到引入提交，再把 7+ 位 SHA 写进注释/文档），不要凭记忆编票号。
  - 本波实例：`check-push-scope.sh` 把 `cancel-in-progress` 的归因写成「（#274）」，而 #274 实际是孤儿导出 lint、并发取消来自 commit `2073992`（#93 复盘）——一个错的票号让追溯链断在开头；`git log --all --grep='#274'` 与 `git log --all -S'cancel-in-progress'` 三条命令即可证伪。
  - **ADR 决策号要核对语义，不只看编号越界（#505）**：新增或改动的每处 `ADR NNNN 决策 M`，打开该 ADR 的 Decision 段核对该条讲的是不是你写的那件事：

    ```bash
    adr=$(ls docs/adr | grep '^0059-')   # 换成被引用的 ADR 编号
    python3 scripts/contract_slice.py "docs/adr/$adr" Decision
    ```

    语义对不上就改引用（ADR 一经 Accepted 不改正文，错的只能是引用方）；**更稳的写法是「决策号 + 加粗标题」**——`ADR 0059 决策 1（失败态表示「在哪一段失败」）`，标题可 grep 核实、对编号漂移免疫。spec 侧编号规则见 [issue-tracker.md](issue-tracker.md)「spec 复述 ADR 决策」。
  - 本波实例（#497，spec 编号 ≠ ADR 编号）：6 处「ADR 0059 决策 6」写的是「失败停在失败阶段」，而 ADR 决策 6 是「`last_error` 持久到下一次尝试」——对应的是决策 1；根因是父 spec #491 自行编号（其决策 6 = md 对齐）。双轴审查同时抓到、机械检查抓不到，6 处全改。
- 自搜项 B —— 改 exit code / 错误文案后，全仓 `git grep` 同口径关键词（#284 首轮 Standards 第 2 条 BLOCKING）。
  - 搜法：改退出码 / 错误串 / 报错关键词后，用 `git grep -n` 扫全仓（只扫版本控制内文件，天然跳过 `build/`、`install/`、`.cache/`）：错误串关键词、退出码数字、文档里的旧措辞各 grep 一遍（错误串与文档措辞可能不同词），逐处确认是新口径或有理由保留。
  - 本波实例：`check-push-scope` 新增「不可解析 SHA 也拦」后，退出码契约文档只写「同 SHA 才拦」，导致 `.githooks/pre-push`、`docs/development-checklist.md`、`docs/agents/ticket-closeout.md` 一并漂移，靠人工审查才发现。

### 2.9 数值/参考值断言的口径（#676 复盘 #659）

性能、容量、耗时这类**数值断言**（ADR 的参考 cycles、issue 的「107s → 3s」、文档的「全量构建 ≈17 min」）在代码里没有对应物，编译与测试都不会失败，只有后来者照着复现时才发现对不上——#659 就为 ADR 0075 的「`-O2`、188 cycles」对账了 20–30 分钟，而项目 Release 实际是 `-O3 -DNDEBUG`，188 从未被复现。

- 判据：每条新增/改动的数值断言，必须能指出**四个要素**——哪台机器（或 CI runner 名）、哪个编译器版本、什么编译选项（如 `-O2` vs 项目 Release 的 `-O3 -DNDEBUG`）、怎么测（样本数/口径/取中位数还是单次）。缺一项就是**不可复现的数字**，和「宣称先于实现」同级。
- 归属：一次性验证数字可以只写「实测于 <机器>/<选项>」；要进 ADR / spec / 基线记录的，按 [build-appendix.md](build-appendix.md)「结果记录方式」的格式写全。
- 搜法：对 diff 里出现的数字（`\d+ ?(cycles?|ns|ms|s|min|h|x|%)`）逐个问「后来者怎么复现」，说不出口就补口径或改成定性表述（「约一个数量级」「量级对照」），不要留裸数字。
- 本波实例：#659 的基线记录补了「9 次取中位数、指纹、同列中位数比值」与 GCC 15 旁证；ADR 0075 因 Accepted 不改正文，差异只在后续记录里说明（见该 ADR 的 §性能护栏 与 build-appendix 基线记录）。

## 3. 报告格式

报告固定写"AC 对照"与"finding 处置"两段：

- **AC 对照**：逐条 PASS / 例外，附验证命令与真实退出码。
- **finding 处置**：每条 finding 的轮次、修复位置（文件与符号）、未修理由（必须引用后续票号或写明不跟踪理由）。
