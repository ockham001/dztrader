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

- **已有机械防线（先跑，不要靠肉眼）**：`preflight` 的 `log format` 步现已启用 AGENTS §四的**引号规则**（#266）——自由文本类 `k={}`（`error`/`err`/`detail`/`msg`/`exception`/`what`/`text`）未加双引号即报 `log-format/unquoted-free-text`。这些值来自 `e.what()` / `sqlite3_errmsg()`，通常含空格或冒号（如 `no such table: orders`），旧规则只在文档里写着、检查器从未实现（#213 关了但清扫没做）。扫描面是 `apps/` + `libs/` + `strategies/`（#215 补上策略代码，它与 `libs/strategy_api` 同属一个 `std::cerr` 诊断面）。**规则边界是实测出来的**：`reason=` / `name=` / `path=` / `target=` / `value=` / `message=` **有意排除**——它们同时用于枚举标识符与自由文本（`reason=negative_volume` 一类有测试锁定），静态不可判定；`value=` 另有两条硬证据：现存站点多为数字实参，且 `config.h` / `manager.h` 的站点在运行期已由 `describe_value` / `quote_log_value()` 加过引号，再静态加一层会打出 `value=""[]""`（#215 重审实测 19 处全误报）。所以这几类 key 仍需人工判断，其余靠检查器。
- **已有机械防线（先跑，不要靠肉眼）**：`preflight` 的 `docs links` 步现在还会校验活跃文档里**反引号包裹的仓库路径**与**反引号包裹的 snake_case 代码符号**是否仍然存在（`docs/components/`、`docs/frame_contracts/`、`docs/agents/` 与根 README/GLOSSARY 等活跃文档；冻结归档与 ADR 豁免）。改/删文件后路径写错报 `backticked path does not exist`；删/改符号后文档仍写旧名报 `backticked symbol not found in code`（#191；白名单只收环境/计划/外部工具名词；已实现又删掉的符号**默认不进白名单**——唯一例外是文档把历史符号当反例有意引用，此时显式登记并在检查器注释注明）。**这一步只覆盖存在性**——行为描述、口径文字仍要人核对。同一步还会校验 `apps/` + `libs/` 源码注释中的显式契约引用（`契约 <name> §N` / `《帧契约：<name>》§N` / `总则 §N`）：未知契约或缺失小节即红，字符串与非注释文本不扫描（#221）。
- 搜法：对 diff 里改动的每个函数/字段/配置键，反查全仓（含同文件相邻注释）提及它的地方；删掉的类/字段尤其要 grep 注释。
- 事实校准：文档里每一句「已实现 / 已接上 / 已支持」都要能在 diff 里指到对应代码；指不到就是**宣称先于实现**，与代码漂移同级（#157 曾把 `ConfigStore` 接线写进文档而代码未做）。反向同样成立：代码做了而文档没提，下一票会当成「还没做」重做。
- 本波实例：#123 删掉 `AlertEvaluator` 后 `snapshot_builder.cpp` 仍注释"告警判定与冷却在 AlertEvaluator 中完成"、`main.cpp` 两处"告警判定"措辞、README 资源监控条目仍写"经 UI 通知并冷却"。#155/#156/#157 的 9 轮修复**全部**动过 `docs/components/bar_strategy.md`——同一段落被连续改写 4 次，是这条规则最高频的复发点。

### 2.2 恒真 / 弱断言

断言写法让它永远通过（或只断言"没崩"），测试是绿的但语义没被守住。

- 搜法：逐个看新增断言是否可能为假——`not.toContain` / `toBeDefined` / `expect(fn).not.toThrow` / 只断言输入 flag 未断言最终状态；新字段是否真被断言。
- 搜法补充（#161）：**对比测试的 oracle 不得与被测实现共享**——若 A 内部就调用 B，用 A 的输出当 B 的期望是恒真；期望值必须来自 spec / 手写表 / 独立实现。
- **前端测试 oracle 不得依赖大小写敏感文件系统 / 路径分隔符**（CI Windows 会跑 vitest）——`existsSync` 一类大小写断言在 Linux 绿、NTFS 恒真（#207 blocking finding）。
- **平台分支的断言要有实测依据**（#512 实机验收发现，blocking）：`#ifdef` / `#else` 分支里的期望必须有该平台实测证据（issue / 日志 / 样本）；写「某平台直返 / 不转换 / 恒等」时先问「凭什么这个平台不转换」；只在单一平台成立的用例必须平台守卫，否则 Windows CI 红。交叉判据见 [unit-test-standard](../unit-test-standard.md) 3.8。
- 本波实例：#122 折叠组"不得用 0 冒充"原用恒真的 `not.toContain`，改为值列精确断言（`bc3ee97`）；#123 给进入记录补了 `since_unix_sec` 却未断言、AC2"静默清除"原只断言输入 flag 未验状态真被清掉（`46879e8`、`281270b`）。

### 2.3 删除不彻底留孤儿

删功能/改口径后残留的引用、注释、测试夹具、配置键——有的编译不过，有的复用旧名藏很久。

- 搜法：按被删符号/字段/旧术语全仓 grep（源码、测试、schema、文档；`.cache/`、`.dztrader_dev/` 等运行产物除外）；保留下来的 include/常量逐个确认"谁还在用"。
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
- 本波实例：#122 折叠分组名统一为契约的「无容量挂载」（store/视图/测试一致）；#123 全局把「告警」改为「越限」并对齐 README/组件文档/`alert_e2e` 注释；#124 在卷去重注释里明确输出顺序"确定性但不是契约语义"，防止后人把副产物当契约。

### 2.6 诊断消息形态（日志 k=v 的边界）

诊断/日志的 `message` 字段与 `| k=v` 的分工被搞混时，下游会二次解析或误读字段。

- 搜法：`message` 字段只写**纯 prose**；`| k=v` 只由日志站点拼接，引号值内不得再嵌 `| k=v`（否则会被包成 `error="… | k=v"`）。
- 本波实例：#161 审查发现依赖缝的 `message` 内嵌 `| k=v`，又被日志站点包成 `error="…"`；改为纯 prose、字段由站点统一拼。

### 2.7 共用 helper 的改动（本波 #394 实测）

改动被多个调用点共用的函数 / 类型时，行为不变必须**逐个调用点核**，不能只看被改的那一处。

- 触发条件：改动的符号被 ≥3 处调用，或改的是 `runOp` / 工厂 / 基类 / 公共类型这类「一对多」的形状。
- 搜法：一次拿全调用方用 `codegraph_explore <symbol>`（**仓库无 `.codegraph/` 索引时跳过**，用后面的 shell 兜底）；shell 兜底 `git grep -n '<symbol>(' -- apps libs`。逐个看：是否 `await` 后丢弃返回值、是否依赖原来的返回类型、早退路径的语义有没有被悄悄改变。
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

## 3. 报告格式

报告固定写"AC 对照"与"finding 处置"两段：

- **AC 对照**：逐条 PASS / 例外，附验证命令与真实退出码。
- **finding 处置**：每条 finding 的轮次、修复位置（文件与符号）、未修理由（必须引用后续票号或写明不跟踪理由）。
