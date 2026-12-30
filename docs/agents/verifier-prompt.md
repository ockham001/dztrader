# verifier prompt 模板

> 用途：`code-review` 双轴 verifier 的 **prompt 骨架**。[ticket-closeout.md](ticket-closeout.md) §1 第 5 条只留指针，规则正文在这里。
> 按下面模板取骨架、替换 `<>` 占位符；**模板可整块套用，步骤可按本票裁剪，但硬要素不可丢**——硬要素清单只在 [orchestration.md](orchestration.md) §4 维护，本文件只给骨架、不复制第二份。**不要**写「严格 N 分钟 / 最多 M 次工具调用」这类上限——那是已证伪的失效形态（#309 AC2：107 个历史子会话实测时间盒拦不住长尾，却又逼 verifier 提前分心；见末节「为什么删时间盒」）。
> **本文件里所有 `<>` 占位与收件人写法都是写给「派发者」的说明，不是发给被派发者照抄的正文**：`<n>` / `<repo>` / `<base sha>` / `<HEAD sha>` / `<N>` 由派发者替换成实参；收件人写法则是把模板里的「**派发你的 agent**」这个相对说法替换成**派发者自己的完整 agent 名**（模板里没有单独的 `<收件人>` 占位符）。**占位与收件人相对说法原样照抄即错**——相对说法原样进 prompt，被派发者会把它当字面量执行。谁填什么由「谁派谁」决定：Lead（root，DSH 树里名字就是 `lead`）派 L1 时填 `lead`；L1 派 L2 时填 **`ticket-<n>`**（L1 自己的完整名，不带 `/` 后缀）。**收件人永远是「派你的那个人」，不是 root**——`lead` 只对 L1 成立，对 L2 是误投（本波 12 条 interim 里 3 条如此）。

## 派发前 checklist（先过这五条，再按模板取骨架）

1. **用 fresh `subagent`，不用 `subagent_fork`（DSH）**：fork 会把主会话整份上下文种进 verifier，审查失去独立视角；opencode 侧用 `spawn_teammate`。派完后**到最后一个 verifier 返回前不改文件、不 amend、不 push**（ticket-closeout §1 第 3–4 条）。
2. **标准源清单五份必带**（缺一份就少一个判据）：清单本身只在下面 §1 的「标准源清单」维护，派发前逐份核——`AGENTS.md` / `CONTRIBUTING.md` / `docs/development-checklist.md` / `docs/unit-test-standard.md` / `docs/agents/review-checklist.md` §2，外加本票触及的契约/ADR 节。
3. **验证轮用一个 verifier 覆盖两轴**：只修 NON-BLOCKING 的轮次由派发者自查后重写标记、不派新 verifier；最多 3 轮修复，第 3 轮仍有 BLOCKING 时修完再跑**一轮只读验证**（ticket-closeout §1 第 8 条）。
4. **在模板的 step 0 里填死收件人**：取下面任一块后，把「派发你的 agent」替换成**你自己的完整 agent 名**（如 `ticket-697`）。DSH 树里 root 的名字就是 `lead`，收件人留白或写 `lead` 会让进度 interim 误投 root；`send_message` 也必须用完整名（短名如 `frontend-impl` 不可解析，需 `ticket-699/frontend-impl`）。
5. **成本封套随骨架带出**：派 L2 前确认 §1/§2/§3/§5 模板末段那句成本封套没在裁剪步骤时被裁掉——临时材料只写仓内 `.cache/`、不写 `/tmp`；后台作业必须显式 `wait: true`：拿到 job id 后的第一段就用 `job_output(wait: true, timeout_ms=120000–180000)` 分段等（`wait` 默认 `false` = 轮询）；详述见文末「成本封套」。

---

## 按 diff 规模选档（§1 / §2 复制前先算）

档位按 `git diff --stat <base>...HEAD` 的**总增删行数**判定（= insertions + deletions，不是 PR 页面 files 列表的条数）。档位决定**是否拆块**，不决定时长与调用数。

**`docs/`-only 的票另有一条硬上限（#316 AC1）**：`git diff --name-only <base>...HEAD` **全部**落在 `docs/` 且总增删 < 200 行时，**至多 2 个 teammate**（Standards + Spec 各一个），large 档的拆块规则**不适用**（本波 #303 就是这样：81 行纯 docs 派了 5 个 teammate、review 占该票 59% 墙钟、结论 0 BLOCKING）。**两条规则相撞时以这条为准**（`docs/`-only 小票既不因行数拆块、也不因行数加员额）。

| 档位（按 `git diff --stat <base>...HEAD` 总增删行数判定） | 总增删行数 | 处理方式 | 实测样本（diff 规模 → 实际耗时 / 调用数） |
|---|---|---|---|
| small | < 200 行 | 单块单轴 | #272 +8/−49 = 57 行：183s / 392s、46 calls —— 交付正常，调用数超旧上限但未拖延 |
| medium | 200–1000 行 | 单块单轴 | #284 +807/−30 = 837 行：316s / 598s（正常样本） |
| large | > 1000 行 | **默认单块单轴**；> 3000 行**或** reviewer 反馈上下文吃紧时**可以**按文件群拆两块同轴（首选等 reviewer 报吃紧再拆——本轮 3,263 行那票单块就收敛了） | 本轮 3 票**均单块单轴**：`#698` 3,263 行（Standards 10.14 min / Spec 10.64 min，首轮 1 条 BLOCKING → 追加一轮 3.77 min 只读验证）、`#699` 2,567（10.25 / 9.16，1 轮 0 BLOCKING）、`#700` 3,035（6.31 / 5.18，1 轮 0 BLOCKING）；旧判据 `> 1000 行即拆`（#253 1,922 行拆两块：38.7min / 45.3min、133 / 167 calls）已与实测不符 |

- **拆块判据是 context 压力，不是时间，也不是行数本身**：单个 reviewer 的 `git diff` 全量读入会挤掉它做判断的余量；本轮三票 2.5k–3.3k 行的**首轮六个审查会话实测 5.2–10.6 min**（口径：子会话末 `turn/end` − 首 `turn/start`）、无一个因上下文吃紧失败，说明旧的 1000 行阈值**无条件**触发拆块是过早的。拆块 = 同一轴的两份报告由派发者合并，不是新增轴、也不占新的 teammate 名额。**默认先按单块派；3000 行以上允许直接拆，也可以等 reviewer 在 interim 或报告里说吃紧再补派第二块**——3,263 行那票就是单块跑完的（实测数据在上一行），拆与不拆都别用 1000 行当唯一理由。取证见 `.cache/retro/wave-714-l1-prompts/EVIDENCE.md`（gitignore 本机产物；retro 摘要里的「6.4–10.7 min」是「父侧 dispatch→settle」口径，别与上表的首轮 `turn_wall` 混用）。
- **产出优先：步骤序齐全即可**，不设时长与调用数上限。**§1–§3 三个审查模板**的第 0 步是一条**条件化**的进度 interim（「预计超过 8 分钟才收尾」才发、收件人 = **派发者填的完整 agent 名**）——它是**进度信号**，与「是否超时」无关：不预计超时就直接交付，不要为发而发（本波 12 条 interim 里 3 条在开工 14–25s 就发、0 条≈8min，正是旧的无条件写法造成的）。§4 实现类与 §5 盘点类把同一条 interim 写在「硬纪律」里，条件相同。
- 本波实测（#294–#298，14 个审查子会话）：首轮墙钟 median **5.5 min = 0.42×N**、超支 **9%**、nudge 命中率 **3%**；首轮 >N 的 10 个里 8 个没被 nudge、自行交付。时间盒既没拦住长尾、又让 verifier 在 T+8min 分心发 interim。
- 本波实测（#492–#497，19 个审查/验证子会话、**1,817 次工具调用**）：开销主要由**工具使用方式**决定，不只是 diff 规模——#497 两个审查各 37 次调用 / 4–5min；#495 的 spec reviewer 用 `sed -n`/`head` 逐文件翻读、38 次逐文件 `git diff`，跑到 **428 次 bash / 117.6min** 并触发上下文压缩。因此**所有**模板都带**工具路由**块（文件用 `read`、搜索用 `grep`、全量 diff 只跑一次）；§4 / §5 这两类过去没有模板、靠 L1 临场手写，工具路由就整段丢了（本波 impl 带 `codegraph` 指针 0/17、recon 带「禁 `sed -n`」0/15）。

---

## 1. Standards 轴

```text
只读审查。工作目录 <repo>。产出优先：步骤序齐全即可，不设时长与调用数上限。

审查对象：**已冻结的 commit**，固定点 <base 短 hash>，HEAD = `<HEAD 短 hash>`。

工具路由（本仓读取约定对子代理同样生效）：
- 文件内容用 `read` 工具（大文件用 offset/limit 分段）；搜内容用 `grep` 工具（或一条 `git grep -n` 扫全仓）；
- **契约与 >200 行的 `docs/` 文档用 `python3 scripts/contract_slice.py <stem> §N`**（`--children` 含子节、`--outline` 列大纲）；**禁止 `sed -n '<行号>p'` / `head` / `tail` 按行号读契约或 >200 行 docs**——行号每次改动即失效（AGENTS 开头的读文件规则同此口径；本波 L2 仍有 5 条 `sed -n` 直打契约、17 条打 >200 行 docs，全部出自「临场手写、没带本模板」的 prompt）；
- **字面串扫描 → `git grep`**（如「哪些文件含 `std::ofstream`」；按符号/文件名找调用点也用 `git grep -n '<symbol>'`）——不扫 `.cache/` / `build/` 等版本控制外的东西；
- bash 只用于 `git` / `gh` / `ls` / `python3 scripts/...` / `./scripts/wait-ci.sh`（只读子命令，见白名单）；
- **历史会话取证**：核对历史会话证据时以 `docs/agents/retro-evidence.md` 为准（磁盘路径 + `scripts/retro_extract.py` 用法见该文），**不要**调用 session_search——本仓稳定 30 s 超时、零结果；
- **全量 `git diff <base>...<HEAD>` 只跑一次**（禁止逐文件 `git diff <base> -- <file>`，会成倍放大调用数）；`git diff --stat` 允许一次（确认范围）；
- **全量 diff 超过宿主单条输出上限（≈50KB）时被截断是正常的，不要用 `head` / `tail` 对同一 diff 反复切片**（本波 ff6c3483 就这样把「只跑一次」跑成 9 条，属被动违规）：先跑 `git diff --stat <base>...<HEAD>` 拿文件清单，再对**被截断的那几个文件**各 `git diff <base>...<HEAD> -- <file>` 或 `read` 一次；`git show <sha>:<path>` 只用于怀疑某个 blob 被截断时的一次兜底。

**正例：一次 bash 拿全机械上下文**（比逐条翻文件便宜，也不违反上面任何一条）——把这三件事合成**一条**命令，之后再只做定向查询：

```bash
git diff --stat <base>...<HEAD>; echo '===='; git diff <base>...<HEAD>; echo '===='; gh issue view <N> --json title,body
```

实测（#541）：两个 verifier 各 135 次工具调用，其中 standards 轴把「全量 diff 只跑一次」跑成了 **8 次**、sed/grep 逐文件翻读 30/62 次——它要的信息一次复合 bash 就能拿全。**先一条命令拿全，再按条定向验证**，是这类只读审查的最省形态；不要用「一条命令做一件事」的方式逐文件推进。

只读命令白名单（只用这些；需要实测时只在仓内 `.cache/` 下建副本，如 `mktemp -d .cache/tmp.XXXXXX`——`mktemp -d` 默认落 `/tmp`，跨调用读不到）：
- 允许：`git diff` / `git show` / `git log` / `git status` / `git grep` / `gh issue view` / `ls` /
  `python3 scripts/contract_slice.py`（按节取契约 / `--outline <stem>` 列单份大纲）
- 允许（只读 CI 取证，核 AC 里的 CI 证据用）：`./scripts/wait-ci.sh --evidence <pr-number>`（PR 号）或 `--evidence <run-id>`（run id / run URL），可加 `[--attempt N] [--json]`
  与 `./scripts/wait-ci.sh --status [--jobs] --pr <n>`（只读快照；**不要**用 `--rerun-job` / `--rerun-failed` /
  无 `--status` 的等待模式——会改 CI 状态或长时间阻塞）
- 允许（仅验证轮交付时）：`python3 scripts/review_marker.py write <issue> <axis>`
- 允许（历史会话取证，只读）：按 `docs/agents/retro-evidence.md`（含 `python3 scripts/retro_extract.py`）

**标准源清单（必须全部带上，缺一份就少一个判据）**——上游 `code-review` 要求 `CONTRIBUTING.md` / `CODING_STANDARDS.md` 一定在 Standards 轴的输入里，本仓对应的是这五份 + 本票触达的契约：
- `AGENTS.md`（硬门禁 / 架构不变量 / 第四节代码约定）
- `CONTRIBUTING.md`
- `docs/development-checklist.md`（A 段前端 token 与 stylelint、B 段后台、C 段门禁）
- `docs/unit-test-standard.md`（测试有效性判据）
- `docs/agents/review-checklist.md` §2（本仓高频 finding 分类，按 2.1–2.9 逐类主动搜）
- 本票触及的 `docs/frame_contracts/<topic>.md`（用 `contract_slice.py` 按节取，不要整份读）

**测试有没有判别力 → 跑一次变异探针**（本票新增 / 改动的**纯函数或判据常量**才需要，纯文档/配置改动直接跳过并写一句「不适用」）。「全绿」不等于测试能抓到错——#557 首版 2404 例全绿 + 三槽门禁全绿，6 轮审查仍挖出 8 个真缺陷，第 5 轮原话：*"Gates green — both defects are behavioral, not caught by the suite."* 用法：
- JS / TS 侧：`python3 scripts/mutation_probe.py <源文件> --test <测试文件，相对 apps/webui/frontend> --baseline`（`--test` 相对 `apps/webui/frontend`，也可带 `apps/webui/frontend/` 仓根前缀；只支持纯 `.ts` / `.js` / `.tsx` 模块，`.vue` / `.svelte` SFC 不支持——直接 exit 2，跳过并在报告说明）
- C++ 侧：`python3 scripts/mutation_probe.py <源文件> --lang cpp --target <cmake 测试 target> --baseline`
- **聚焦改动区域**（#1191）：改动只在文件后半段时不要靠放大 `--max` 硬扛——用 `--lines START-END` 或 `--changed-from <ref>` 只尝试与改动行段相交的候选（C++ 与 JS/TS 通用；输出在 baseline 前报告 `focus: <行段> candidates=N will_try=M`，范围内 0 候选会明确提示不能据此判定判别力；参数细节以 `--help` 为准）。
- 判读口径、`--filter`、输出怎么读见 review-checklist 文档 §2.2（`python3 scripts/contract_slice.py docs/agents/review-checklist.md §2.2`）。
- **它是探针不是门禁**：不设存活性阈值、不进 CI / preflight（原因见 [build-appendix](build-appendix.md)：存活变异里等价变异与真缺陷混在一起，判读靠人）。两条分支的工作区行为**不一样，别一律写「不碰工作区」**：
  - **C++ 侧完全不碰工作区**：变异只落在 `.cache/mutation/<hash>/` 的副本上，跑完由脚本自己断言 `git status --porcelain` 为空。可以放心跑。
  - **JS/TS 侧是就地改文件再还原**（`_restore_source` + `atexit`/信号守卫）。**必须用仓内真实路径跑**，跑完确认 `git status --porcelain` 为空——#754 实测：把源文件复制到 `mktemp -d` 或 `.cache/` 副本上跑会**崩**（`src.relative_to(REPO_ROOT)` 对仓外路径抛 `ValueError`）或**给出「全存活」的假读数**（vitest 以 `apps/webui/frontend` 为 cwd 跑，测试导入的仍是真文件，变异打在副本上等于没打：同一文件副本 7 SURVIVED / 真路径 0 SURVIVED）。所以 JS 侧**只能就地跑**、靠脚本自带守卫还原，**不要在冻结期并行跑多个 JS 探针**（还原是进程级的）。
  - 报告里把存活条目原文列出来，让派发者判断哪条是真洞。

步骤如下。

步骤（模板可整块套用，步骤可按本票裁剪；硬要素清单见 orchestration.md §4，不可丢）：
0. 若预计**超过 8 分钟**才收尾，先发一条简短进度 interim：**已完成哪些检查 / 正在查什么**（收件人 = **派发你的 agent**，用它派你时给的完整名，如 `ticket-697`；**不要发给 root**——DSH 树里 root 名就是 `lead`。**注意本句是写给「派发者 / L1」的说明，不是给 L2 的正文**：复制本块时请把收件人替换成你自己的完整名，别让「派发你的 agent / 不要发给 root」这种相对说法原样进 L2 prompt——对 L2 来说 root 是 `lead`，它只该认自己的派发者）；否则直接交付，不必发
1. 跑一次、且只跑一次 `git diff <base>...<HEAD>`
2. 读上面**标准源清单**（缺的一并读）+ 本票 touched 的契约节；对每条 finding 只做定向查询（**不通读未改动文件**，每条 finding 的验证命令 ≤2 条）
3. 直接输出报告

禁止改受版本控制文件：不跑构建 / 测试 / `npm run gen:types` / `preflight.sh`（门禁由派发你的 agent 跑），不用
`sed -i` / heredoc 写文件，不探索代码库其它部分。**只读 = 不改受版本控制文件；`.cache/` 临时材料允许**
（bash 每次调用独立 namespace，临时文件一律写仓内 `.cache/`、不写 `/tmp`）。**后台作业必须显式 `wait: true` 分段等**：
拿到 job id 后的第一段就用 `job_output(wait: true, timeout_ms=120000–180000)`（`wait` 默认 `false` = 轮询，不要无 `wait` 瞬时探测）；详述见文末「成本封套」。

上一轮 findings（逐条确认已修 / 未修并说明理由）：
<把上一轮 findings 原文贴全>

报告 ≤400 词，只列 BLOCKING / NON-BLOCKING，每条附 `文件:行号` + 一句修复建议。
无 finding 就写「无 blocking」。
```

## 2. Spec 轴

```text
只读审查。工作目录 <repo>。产出优先：步骤序齐全即可，不设时长与调用数上限。

审查对象：**已冻结的 commit**，固定点 <base>，HEAD = `<HEAD>`。

工具路由（与 §1 同一份硬要素块，必须整块保留）：文件用 `read` 工具、搜内容用 `grep` 工具；**契约与 >200 行 docs 用 `contract_slice.py`，禁 `sed -n`/`head`/`tail` 按行号读**；字面串 → `git grep`；bash 只跑
`git` / `gh` / `ls` / `python3 scripts/...` / `./scripts/wait-ci.sh`（只读子命令）；全量 `git diff <base>...<HEAD>` 只跑一次（`--stat` 允许一次；>50KB 被宿主截断时按 §1 的处置走，不要对同一 diff 反复切片）。
**历史会话取证**：核对历史会话证据时以 `docs/agents/retro-evidence.md` 为准（磁盘路径 + `scripts/retro_extract.py` 用法见该文），**不要**调用 session_search——本仓稳定 30 s 超时、零结果。
**先一条复合 bash 拿全（`git diff --stat` + 全量 diff + `gh issue view <N> --json title,body`），再按 AC 逐条定向验证**（§1 有可复制的正例；#541 实测有审查员把「只跑一次」跑成 8 次）。
不要通读未改动文件。

只读命令白名单（只用这些；需要实测时只在仓内 `.cache/` 下建副本，如 `mktemp -d .cache/tmp.XXXXXX`——`mktemp -d` 默认落 `/tmp`，跨调用读不到）：
- 允许：`gh issue view <N> --json title,body` / `git diff` / `git show` / `git log` / `git grep` /
  `ls` / `python3 scripts/contract_slice.py`（按节取契约 / `--outline <stem>` 列单份大纲）
- 允许（只读 CI 取证，核 AC 里的 CI 证据用）：`./scripts/wait-ci.sh --evidence <pr-number>`（PR 号）或 `--evidence <run-id>`（run id / run URL），可加 `[--attempt N] [--json]`
  与 `./scripts/wait-ci.sh --status [--jobs] --pr <n>`（只读快照；**不要**用 `--rerun-job` / `--rerun-failed` /
  无 `--status` 的等待模式——会改 CI 状态或长时间阻塞）
- 允许（仅验证轮交付时）：`python3 scripts/review_marker.py write <issue> <axis>`
- 允许（历史会话取证，只读）：按 `docs/agents/retro-evidence.md`（含 `python3 scripts/retro_extract.py`）
- 允许（仅布局 / 字体 / 截断 / 省略号 / `title` / 响应式断点类 AC 的只读复现）：浏览器 MCP 工具（仓库已装 Playwright MCP），用 `browser_run_code_unsafe` 跑下面的**布局探针最小配方**（或等价只读方式）；最小片段与实测输出落 `.cache/<issue>/layout-probe.*`；浏览器 MCP 不是 bash / gate，仍不跑构建 / 测试 / preflight
  - **布局探针最小配方**（`browser_run_code_unsafe` 的函数体运行在只有 `page` 的 VM 里；两条已实证路径任选一条）：
    - 路线 A（`file://`）：仓内 `.cache/<issue>/probe.html` 用 `<link rel="stylesheet" href="file:///…/apps/webui/frontend/src/assets/css/design-tokens.css">`（theme / components / layout / dashboard 同法）引真实 CSS；代码写 `async (page) => { await page.goto('file:///…/.cache/<issue>/probe.html'); return page.evaluate(() => { /* 量 clientWidth / scrollWidth / title / overflow 等 */ }) }`。
    - 路线 B（`route`）：代码写 `async (page) => { await page.route('**/*', route => route.fulfill({ status: 200, contentType: 'text/html' | 'text/css', body | path })); await page.goto('http://probe.local/index.html'); return page.evaluate(() => { … }) }`——`body` 给最小 HTML（`<link rel="stylesheet" href="http://probe.local/dashboard.css">`），`path` 直接给真实 CSS 文件的绝对路径。
  - **三处警示（实测：一轮 22 次浏览器调用 9 次失败）**：① VM 只有 `page`（`globalThis` 仅 `page, __end__, __fn__`），**没有 `require` / `import()` / `new URL` / Node `fs` / `process`**，不要写 `require('fs')` 或动态 import；② `browser_navigate` **封 `file:`**，要打开 `file://` 页面走 `page.goto('file://…')` 或路线 B 的 http 路由；③ **不要对带外部 `<link>` 的文档用 `page.setContent`**（等 `load` 会挂起、30 s 超时）；`route.request().url()` 用字符串处理（如 `url.replace(/^https?:\/\/[^/]+\//, '')`），**不要用 `new URL`** 解析。

步骤（模板可整块套用，步骤可按本票裁剪；硬要素清单见 orchestration.md §4，不可丢）：
0. 若预计**超过 8 分钟**才收尾，先发一条简短进度 interim：**已完成哪些 AC / 正在查什么**（收件人 = **派发你的 agent**，用它派你时给的完整名，如 `ticket-697`；**不要发给 root**——DSH 树里 root 名就是 `lead`。**注意本句是写给「派发者 / L1」的说明，不是给 L2 的正文**：复制本块时请把收件人替换成你自己的完整名，别让「派发你的 agent / 不要发给 root」这种相对说法原样进 L2 prompt——对 L2 来说 root 是 `lead`，它只该认自己的派发者）；否则直接交付，不必发
1. 跑一次 `gh issue view <N> --json title,body` 取 AC 原文
2. 跑一次 `git diff --stat <base>...<HEAD>` 确认改动范围
3. 跑一次 `git diff <base>...<HEAD>` 取全量（**此后不再 diff**）
4. **逐条复算 AC 里的可数 / 可验证机械事实**：文件数（`ls` / `wc -l`）、编码与类型（`file` / `iconv`）、SHA（`sha256sum`）、版本号、命令输出——报告里写**实际值**；AC 自身矛盾也列为 finding（实例 #763：issue 写「7 个 vendored 文件」实际 11），**不接受「原文如此」**
   - **布局 / 字体 / 截断 / 省略号 / `title` / 响应式断点类 AC**：jsdom 测试看不到真实 CSS 布局与 canvas 字体度量（#1175 的 `table-layout: auto`、#1176 的 12px vs 15px 截断判定均被 jsdom 全绿掩盖），须用**真实 CSS + 浏览器复现**（见白名单的浏览器 MCP 一条，或等价只读方式）：复现脚本 / 关键 DOM 与实测输出（如 `clientWidth` / `scrollWidth` / 是否挂 `title` / `overflow` 计算值）落 `.cache/<issue>/layout-probe.*`，报告写**实测值**；无法复现（如工具不可用）时写明理由，**不臆判 PASS**

**门禁类 AC 判定口径（步骤 5 前先看）**：AC 属于门禁输出（build / test / preflight / closing / CI 绿）时，只读审查**不跑门禁、不翻 `.cache/gate` 历史日志**；本地单命令槽（build / test / preflight）只看当前 HEAD 的槽位文件 `.cache/gate/last-status-<cmd>`（`head` 或 `tree` 与审查 HEAD 相符才看 `rc`：`rc=0` 按证据判 PASS，**该 HEAD 已有失败槽位时判 FAIL**）；closing 读它写的 build / test / preflight 三个槽（没有 `last-status-closing` 槽位）；CI 绿按白名单只用 `./scripts/wait-ci.sh --evidence` / `--status` 只读取证。槽位未就位写「待 L1 收尾自核」并**不因未跑判 FAIL**（按通过计）。`AC 通过 X/Y` 按此口径计——push 侧 `gate_status.py` / pre-push 已机械阻断当前 HEAD 上失败的门禁槽（槽位缺失 / 旧 HEAD 只警告），审查不必代做门禁审计。

5. 按 AC 逐条判定，直接输出报告

禁止改受版本控制文件：不跑构建 / 测试 / `npm run gen:types` / `preflight.sh`（门禁由派发你的 agent 跑），不用
`sed -i` / heredoc 写文件。**只读 = 不改受版本控制文件；`.cache/` 临时材料允许**（不写 `/tmp`）。**后台作业必须显式 `wait: true` 分段等**：拿到 job id 后的第一段就用 `job_output(wait: true, timeout_ms=120000–180000)`（`wait` 默认 `false` = 轮询，不要无 `wait` 瞬时探测）；详述见文末「成本封套」。不要通读旧版全文（只在怀疑某条真相丢失时 `git show <base>:<file>` 看对应段落，一次性例外）。

报告按 AC 逐条 PASS / FAIL / 可接受偏差，每条附证据（行号或命令输出）。
最后一行给 `AC 通过 X/Y`。
```

## 3. 只读验证轮（修复之后）

```text
只读验证。工作目录 <repo>。产出优先：步骤序齐全即可，不设时长与调用数上限。

上一轮提了 <N> 条 finding（**standards / spec 两轴合计**），派发你的 agent 已在 commit `<hash>` 修复。逐条确认修复是否生效，
**不要提出新 finding**（只验证这 N 条）。**你一个人覆盖两轴的 findings**——不要按轴分派第二个 verifier
（#496 为 1 个修复 commit 派了 3 个验证成员、其中 2 个 failed；#497 单验证器 1.4min 完成），交付时两个轴的标记都写。

工具路由（与 §1 同一份硬要素块，必须整块保留）：文件用 `read` 工具、搜内容用 `grep` 工具；**契约与 >200 行 docs 用 `contract_slice.py`，禁 `sed -n`/`head`/`tail` 按行号读**；字面串 → `git grep`；bash 只跑
`git` / `gh` / `ls` / `python3 scripts/...` / `./scripts/wait-ci.sh`（只读子命令）；`git diff <fixbase>...<fixhead>` 只跑一次。
**历史会话取证**：核对历史会话证据时以 `docs/agents/retro-evidence.md` 为准（磁盘路径 + `scripts/retro_extract.py` 用法见该文），**不要**调用 session_search——本仓稳定 30 s 超时、零结果。
**先一条复合 bash 拿全，再按 N 条 finding 逐条定向验证**（§1 有可复制的正例）。
不通读未改动文件——只验证上一轮这 N 条 finding。

只读命令白名单（只用这些；需要实测时只在仓内 `.cache/` 下建副本，如 `mktemp -d .cache/tmp.XXXXXX`——`mktemp -d` 默认落 `/tmp`，跨调用读不到）：
- 允许：`gh issue view <N> --json title,body` / `git diff` / `git show` / `git log` / `git grep` /
  `ls` / `python3 scripts/contract_slice.py`（按节取契约 / `--outline <stem>` 列单份大纲）
- 允许（只读 CI 取证，核 AC 里的 CI 证据用）：`./scripts/wait-ci.sh --evidence <pr-number>`（PR 号）或 `--evidence <run-id>`（run id / run URL），可加 `[--attempt N] [--json]`
  与 `./scripts/wait-ci.sh --status [--jobs] --pr <n>`（只读快照；**不要**用 `--rerun-job` / `--rerun-failed` /
  无 `--status` 的等待模式——会改 CI 状态或长时间阻塞）
- 允许：`python3 scripts/review_marker.py write <issue> <axis>`（交付时写标记）
- 允许（历史会话取证，只读）：按 `docs/agents/retro-evidence.md`（含 `python3 scripts/retro_extract.py`）
- 允许（仅布局 / 字体 / 截断 / 省略号 / `title` / 响应式断点类 finding 的只读复现）：浏览器 MCP 工具（仓库已装 Playwright MCP），用 `browser_run_code_unsafe` 跑下面的**布局探针最小配方**（或等价只读方式）；最小片段与实测输出落 `.cache/<issue>/layout-probe.*`；浏览器 MCP 不是 bash / gate，仍不跑构建 / 测试 / preflight
  - **布局探针最小配方**（`browser_run_code_unsafe` 的函数体运行在只有 `page` 的 VM 里；两条已实证路径任选一条）：
    - 路线 A（`file://`）：仓内 `.cache/<issue>/probe.html` 用 `<link rel="stylesheet" href="file:///…/apps/webui/frontend/src/assets/css/design-tokens.css">`（theme / components / layout / dashboard 同法）引真实 CSS；代码写 `async (page) => { await page.goto('file:///…/.cache/<issue>/probe.html'); return page.evaluate(() => { /* 量 clientWidth / scrollWidth / title / overflow 等 */ }) }`。
    - 路线 B（`route`）：代码写 `async (page) => { await page.route('**/*', route => route.fulfill({ status: 200, contentType: 'text/html' | 'text/css', body | path })); await page.goto('http://probe.local/index.html'); return page.evaluate(() => { … }) }`——`body` 给最小 HTML（`<link rel="stylesheet" href="http://probe.local/dashboard.css">`），`path` 直接给真实 CSS 文件的绝对路径。
  - **三处警示（实测：一轮 22 次浏览器调用 9 次失败）**：① VM 只有 `page`（`globalThis` 仅 `page, __end__, __fn__`），**没有 `require` / `import()` / `new URL` / Node `fs` / `process`**，不要写 `require('fs')` 或动态 import；② `browser_navigate` **封 `file:`**，要打开 `file://` 页面走 `page.goto('file://…')` 或路线 B 的 http 路由；③ **不要对带外部 `<link>` 的文档用 `page.setContent`**（等 `load` 会挂起、30 s 超时）；`route.request().url()` 用字符串处理（如 `url.replace(/^https?:\/\/[^/]+\//, '')`），**不要用 `new URL`** 解析。

步骤（模板可整块套用，步骤可按本票裁剪；硬要素清单见 orchestration.md §4，不可丢）：
0. 若预计**超过 8 分钟**才收尾，先发一条简短进度 interim：**已确认哪几条 / 正在核什么**（收件人 = **派发你的 agent**，用它派你时给的完整名，如 `ticket-697`；**不要发给 root**——DSH 树里 root 名就是 `lead`。**注意本句是写给「派发者 / L1」的说明，不是给 L2 的正文**：复制本块时请把收件人替换成你自己的完整名，别让「派发你的 agent / 不要发给 root」这种相对说法原样进 L2 prompt——对 L2 来说 root 是 `lead`，它只该认自己的派发者）；否则直接交付，不必发
1. 跑一次 `git diff <fixbase>...<fixhead>`
2. 跑一次 `<只读检查命令>`
   ADR 不可变机械检查用脚本**默认 base**（`origin/main`，回退 `main`）；**不要传 `--base <fixbase>`**——ADR 不可变检查比较的是门禁基线，`--base` 只用于复盘真实历史（口径见 `python3 scripts/check_adr_immutable.py --help`）。同票修复 commit 之间改写本票上一 commit 新增的 `## Amend (#<issue>)` 段不违规（相对 main 仍是文末新增段），`preflight` 的 `adr immutability` 步也用默认 base 判。
3. 直接输出报告
4. 交付后**两个轴都写**（本轮验证的是两轴 findings 的合集）：
   `python3 scripts/review_marker.py write <issue> standards`
   `python3 scripts/review_marker.py write <issue> spec`
   （默认把当前 HEAD 写入 `.cache/review/<issue>-<axis>.done`；验证的是更早的 commit 才用第三个参数显式传 sha）

禁止改受版本控制文件：不跑构建 / 测试 / `npm run gen:types` / `preflight.sh`（门禁由派发你的 agent 跑），不用
`sed -i` / heredoc 写文件。**只读 = 不改受版本控制文件；`.cache/` 临时材料允许**（不写 `/tmp`）。**后台作业必须显式 `wait: true` 分段等**：拿到 job id 后的第一段就用 `job_output(wait: true, timeout_ms=120000–180000)`（`wait` 默认 `false` = 轮询，不要无 `wait` 瞬时探测）；详述见文末「成本封套」。本波实测 14 个审查子会话里 2 个跑 `npm run gen:types`、1 个跑
`preflight --c-only`（幂等、事后工作区干净，但冻结期工作区本就该只读）。

报告 ≤200 词，末尾一行：`<N> 条 finding：X PASS / Y FAIL`。
```

> 该模板返回后，**派发你的 agent** 才能进入 [ticket-closeout.md](ticket-closeout.md) §4 的 push / 建 PR（硬前置：最后一轮只读验证已返回且无 BLOCKING）；未返回先 `wait_agent`，#252 因跳过该动作点把一次修复放大成两个串行 CI 周期（≈56min，证据见 ticket-closeout §1 第 11 条）。
>
> 验证轮是**一个** verifier 覆盖两轴 findings、交付时写 `standards` 与 `spec` 两个标记（不要按轴派两个——#496 因此白派 3 个验证成员）。**标记必须在最终 HEAD 上**：验证轮之后若还有修复 commit，收尾用 `./scripts/closeout.sh <n> --review-axes standards,spec` 在最终 HEAD 统一重写（#617：各会话手工写导致冻结时机不一致，#580 需 Re-mark at final HEAD、#586/#587 审查对象与最终提交不同树）。`push-ticket.sh` 要求两个标记都停在 HEAD。
> 第 4 步写的标记由 `.githooks/pre-push` 只读检查（`review_marker.py check`，只 warning 不拦截），专门防 #253 的「验证轮被中止 → 未验证即合并」：那次修复 commit 推送时验证轮还没跑，验证准备随即被宿主 turn 中止，合并时该轮**从未发生**。标记让「哪个轴的验证停留在哪个 sha」在推送时可见；文件名为 `.cache/review/<issue>-<axis>.done`，`<axis>` 用 `standards` / `spec`。#309 AC6 起 `scripts/push-ticket.sh` 把该检查从 warning 升为默认拒绝（逃生口 `DZ_ALLOW_UNREVIEWED_PUSH=1`）。

---

## 4. 实现类 teammate prompt 模板

审查模板之外，实现类（写代码 / 写脚本 / 写文档）teammate 也需要骨架——**看不到骨架的探索会吃掉整条关键路径**：#253 的 recon 花了 37–39 min 才写第一行代码，两个实现成员中途死亡后产出全压在 Lead 侧（`failed` ≠ 无产出，见 [ticket-closeout.md](ticket-closeout.md) §1 第 10 条）。

```text
你是 <角色>，负责 GitHub issue #<N> 的 <AC 编号 + 一句话范围>。工作目录 <repo>，
当前分支 <branch>（不要切分支、不要建 worktree）。

固定点：base = `<base sha>`，HEAD = `<HEAD sha>`；冻结后不得 amend / rebase / 改历史。

写作用域（只允许改这些路径，其它文件一律不碰——其他成员同时在改别的文件）：
- <path 1>（<改动性质>）
- <path 2>（<改动性质>）

工具路由（本仓读取约定对子代理同样生效；**不带这段的 L2 会靠整读大文件自学接线**——本波两个 L2 各自整读了同一份 `OrdersTab.vue`（1,000+ 行）10 次 / 202KB）：
- 文件内容用 `read` 工具（大文件用 offset/limit 分段）；搜内容用 `grep` 工具（或一条 `git grep -n` 扫全仓）；
- **字面串扫描 → `git grep`**（如「哪些文件含 `std::ofstream`」；按符号/文件名找调用点也用 `git grep -n '<symbol>'`）；
- **契约与 >200 行的 `docs/` 文档用 `python3 scripts/contract_slice.py <stem> §N`**（`--children` 含子节、`--outline` 列大纲）；**禁止 `sed -n '<行号>p'` / `head` / `tail` 按行号读契约或 >200 行 docs**——行号每次改动即失效；
- **历史会话取证**：核对历史会话证据时以 `docs/agents/retro-evidence.md` 为准（磁盘路径 + `scripts/retro_extract.py` 用法见该文），**不要**调用 session_search——本仓稳定 30 s 超时、零结果；
- **参考实现路径**（派发者填）：<照抄哪个文件的哪一段——如 `libs/x/y.cpp:42` 的写法 / 哪个测试是同类型的最佳样例>。**先读这一处，再动手**；不要通读整份大文件来「找感觉」。
- 需要确认某处的现状时一条 `git grep -n '<字面串>'` 拿全，不要逐个文件翻。

硬纪律：
- **T+15min 先落最小骨架**（哪怕只是空实现 + 测试骨架 + 接线），再继续探索与补细节。
  骨架落盘前不要长时间只读：派发者看不到任何可复用产出，也无法判断进度（#253 反例）。
- 进度 interim 与最终报告都发给**派发你的 agent**（完整名，如 `ticket-697`）；预计 >8min 才收尾时发一条简短进度，否则直接交付。
- **team_task 交付动作（#919）**：派发者创建 task 并把 task id 写进本 prompt 时，开工先 `claim`；**结束（完成或失败）时自己用 `team_task_update` 收尾名下任务**——成功 `action: complete`，失败 / 取消 `action: delete`（或 `release` 后再删），并在最终报告写明结果（无 task id 时跳过本条）。**不要等 L1 / Lead 代改**：`team_task_update` 只允许该 task 的 owner 或 Team Lead（root），派发你的 agent（L1）不是 owner，代改会被拒 `task mutation requires its owner or Team Lead`（`ticket-closeout.md` §1 第 7 条）。
- 禁止事项：不 commit、不 push、不跑 build/test（门禁由派发你的 agent 跑）；不 `sed -i` / heredoc
  重写已有文件；不碰写作用域外的路径；不顺手重构相邻代码。
- **成本封套**：临时材料只写仓内 `.cache/`、**不写 `/tmp`**；后台作业用 `job_output(wait: true, timeout_ms: 120000–180000)` 分段等（`wait` 默认 `false` = 轮询）；详见文末「成本封套」。
- 自测命令（只跑这些；输出与退出码都要留在报告里）：
  `python3 scripts/<checker>.py --selftest`
  `<其它最小验证命令>`

报告格式（`send_message` 给**派发你的 agent**——用它的**完整 agent 名**，如 `ticket-697`，短名不可解析；**不要发给 root**，树里 root 名就是 `lead`。**这一行也是写给派发者的说明**：派发时把「派发你的 agent」换成你自己的完整名，别让这句相对说法原样进 L2 prompt。按下面四段，不写散文）：
1. 改动文件清单 + 每个文件一句话说明；
2. 每条 AC 的验收命令 + 真实输出 + 退出码；
3. 反向验证：旧实现红 → 新实现绿（或明确写「不适用 + 理由」）；
4. 未决事项 / 已知偏差 / 需要派发者决策的点。
```

---

## 5. recon / 盘点类 teammate prompt 模板

第三类 L2：**只读盘点**，不写文件——「这个能力现在散在哪些文件里」「这两份文档哪里漂移了」「这个改动的影响面有多大」「母票收口时逐条核对子票交付」。它最容易失控：没有产出物、没有判据，L2 会靠自由探索把整个仓库读一遍。

本波实测（retro #731）：15 条 recon prompt 里带「禁 `sed -n`」的 **0/15**、带 `contract_slice` 的 **9/15**——母票收口的 3 个一次性只读审计员全在这一类，它们直接造成 L2 的 5 条 `sed -n` 直打契约、17 条打 >200 行 docs。
波末 retro 实测（#906–#911）：20 条 L2 prompt 中 4 条一次性只读 helper（recon/evidence）为临场手写、未套本模板，全部缺工具路由块、3 条缺 interim 完整收件人——**一次性只读 helper（recon/evidence）同样属于这一类**，照本块派发，不得因「简单盘点 / 证据梳理」临场手写短 prompt；硬要素清单与「L2 prompt 禁写 AC 条数」见 [orchestration.md](orchestration.md) §4。

```text
只读盘点。工作目录 <repo>。产出优先：步骤序齐全即可，不设时长与调用数上限。

盘点对象：<一句话说清要盘点什么——「X 能力当前分布在哪些文件」/「A 与 B 两份文档的漂移」/「commit <sha> 的影响面」>。
固定点：base = `<base sha>`，HEAD = `<HEAD sha>`。

问题清单（派发者填，**这是盘点范围的唯一判据**——清单外的东西不要查）：
1. <具体问题 1，问「哪些文件 / 哪几行 / 有几个地方」，不要问「说说 X 是怎么实现的」>
2. <具体问题 2>
3. <具体问题 3>

工具路由（本仓读取约定对子代理同样生效）：
- 文件内容用 `read` 工具（大文件用 offset/limit 分段）；**搜字面串用一条 `git grep -n '<pattern>'` 扫全仓**（不要 grep -rn 全仓——会扫到 build/ 与 .cache/，#253 实测单次 131.8s）；
- **契约与 >200 行的 `docs/` 文档用 `python3 scripts/contract_slice.py <stem> §N`**（`--outline` 先看节号）；**禁止 `sed -n '<行号>p'` / `head` / `tail` 按行号读契约或 >200 行 docs**——行号每次改动即失效，盘点结论会因为一个过期的行号整条作废；
- **历史会话取证**：核对历史会话证据时以 `docs/agents/retro-evidence.md` 为准（磁盘路径 + `scripts/retro_extract.py` 用法见该文），**不要**调用 session_search——本仓稳定 30 s 超时、零结果；
- **整份 read 长文档同样是错的**：`ticket-closeout.md` 与**本文件**都 >200 行、都有编号节，整读远贵于按节取。**整读 / 按节字数的现取口径只在 [orchestration.md](orchestration.md) §3 开工前置第 1 条维护**（含复现命令），此处不抄第二份；引字节数前先按那里当场重量，不要引二手值；
- 只读白名单：`git` / `gh` / `ls` / `python3 scripts/...`；**不要**跑构建、测试、preflight（门禁由派发你的 agent 跑）。
- 允许（历史会话取证，只读）：按 `docs/agents/retro-evidence.md`（含 `python3 scripts/retro_extract.py`）。

硬纪律：
- **禁止改受版本控制文件**：不 commit、不 push、不 `sed -i` / heredoc；**只读 = 不改受版本控制文件，`.cache/` 临时材料允许**（不写 `/tmp`）；后台作业必须显式 `wait: true` 分段等（完整句见模板末段，详述见文末「成本封套」）；这一类 L2 的产出是报告本身。
- 结论必须**可复核**：每条都附 `文件:行号` 或「命令 + 真实输出」；查不到就写「查不到 + 查过哪些地方」，不要用「大概」「应该是」凑满清单。
- 盘不出结论比编一个结论好：清单外的发现单独列一节「附带发现（未验证）」，不要混进主结论。

步骤（模板可整块套用，步骤可按本票裁剪；硬要素清单见 orchestration.md §4，不可丢——**这一类最容易变成自由探索**，所以步骤序同样保留）：
0. 若预计**超过 8 分钟**才收尾，先发一条简短进度 interim：**已完成哪几条 / 正在查什么**（收件人 = **派发你的 agent**，用它派你时给的完整名；**不要发给 root**——DSH 树里 root 名就是 `lead`。**注意本句是写给「派发者 / L1」的说明，不是给 L2 的正文**：复制本块时把收件人替换成你自己的完整名）；否则直接交付，不必发
1. 跑**一次**复合只读命令取机械上下文（不要逐文件翻）：`git diff --stat <base>...<HEAD>`（需要时加全量 diff）+ `gh issue view <N> --json title,body`
2. 按**问题清单的编号顺序**逐条查，一条只用一个主力手段（`git grep -l` 取全集 / `git grep -n` 取调用点 / `contract_slice.py §N` 读文档节）；查完一条再下一条，**不要先把整个仓库读一遍再回头对应问题**
3. 每条结论成稿后立刻在报告草稿里落一行（`文件:行号` + 结论），交付时按编号输出
4. 直接输出报告

禁止改受版本控制文件：不跑构建 / 测试 / `npm run gen:types` / `preflight.sh`（门禁由派发你的 agent 跑），不用
`sed -i` / heredoc 写文件。**只读 = 不改受版本控制文件；`.cache/` 临时材料允许**（不写 `/tmp`）。**后台作业必须显式 `wait: true` 分段等**：拿到 job id 后的第一段就用 `job_output(wait: true, timeout_ms=120000–180000)`（`wait` 默认 `false` = 轮询，不要无 `wait` 瞬时探测）；详述见文末「成本封套」。**不要通读未改动文件**——盘点类最常见的失控就是把「查 3 个问题」做成「读 60 个文件」。
- 进度 interim 与最终报告都发给**派发你的 agent**（用它派你时给的完整名）；预计 >8min 才收尾时发一条简短进度，否则直接交付。

报告格式（`send_message` 给**派发你的 agent**——用它的**完整 agent 名**，短名不可解析；**不要发给 root**，树里 root 名就是 `lead`。**这一行也是写给派发者的说明**：派发时把「派发你的 agent」换成你自己的完整名，别让这句相对说法原样进 L2 prompt。按下面四段，不写散文）：
1. **逐条回答**：按上面问题清单的编号逐条给结论，每条附证据（`文件:行号` 或命令输出）；
2. **清单 / 全集**：需要枚举时给完整列表（用 `git grep -l` 起手取全集，再人工标注哪些在范围内——不要凭记忆列「大概还有七八处」）；
3. **不确定性**：哪些结论是实测的、哪些是推断的，分开写；
4. **清单外的附带发现**（未验证）/ 需要派发者决策的点。

报告篇幅按问题条数给，不写散文；每多一段没被问到的分析，都是派发者要额外读的成本。
```

> 这一类**不派第二个**：盘点是单线程工作，同一问题派两个 L2 只会给出两份重叠结论（与验证轮同理，见 §3 的 #496 反例）。

---

## 为什么必须是步骤序

上限是软约束：verifier 会先自由探索，撞到上限才收尾，而「先探索」正是超支来源。**把步骤写死，它就没有探索的余地。**

实测对照（同仓同会话，同一类审查）：

| prompt 形态 | 结果 |
|---|---|
| 只写「≤15 min」 | #200 两个 verifier 跑 40+ min 零报告，被迫 interrupt；#216 `loss-audit` 19.4 min、`review-standards` 14.4 min 均零产出 |
| 步骤序 + 「不许做什么」 | #200 重派版 5 min 内交付；#216 重派版 4.8 min / 0.7 min 交付；#203 每轮 8–16 min 且照样抓出真问题 |

判据：prompt 里若只出现「预算 ≤N min」而**没有**「步骤 1/2/3 + 不许做什么」，就没有达标。

## 为什么删时间盒（#309 AC2）

时间盒（「严格 N 分钟；最多 M 次工具调用」）在 107 个带时间盒的历史子会话上**没有作为上限起效**：

- 首轮口径（首轮墙钟，判据）：超支 **9%**（10/107）；median **5.5 min = 0.42×N**；p90 11.6；max 46.5。
- span 口径（`max−min`，**误用会高估 2.4×**）：超支 24%；median 6.5 min；max 74.2。差额来自首轮后轮墙钟与轮间 idle——**span 不是审查耗时**。
- 本波 14 个审查子会话首轮全部未超（0.11×–0.96×N）；#297 常被引用的「35.2 / 40.2 min」是 span（首轮实为 11.5 / 5.8 min）。
- nudge 仅 3 条（3%）；首轮 >N 的 10 个里 8 个没被 nudge、自行交付。retry 退避占首轮墙钟 0.57%，96.6% 是模型生成。
- 「12 min / 30 calls」两上限在典型速度自洽（每次调用 median 15.5 s），但 N=12 组 p90 已达 1.27×——软上限**既没拦住长尾，又逼着 verifier 在 T+8min 分心发 interim**。

用户口径（2026-11-07）：等待时长完全可接受，只要发挥最佳性能；不要设这类上限。因此模板改为「产出优先：步骤序齐全即可」，保留步骤序与进度 interim（它是进度信号，与是否超时无关）。

## 成本封套（每次都带）

1. 先一次 `git diff <base>...HEAD` 取全量，**禁止**逐文件/逐目录 diff；全量被宿主截断时按 §1 的处置走（`--stat` → 只对截断的文件单独取）。
2. 默认不跑构建/测试（门禁由派发你的 agent 跑）。
3. **临时改仓库文件是硬边界，但 `mutation_probe.py` 是唯一例外**：手写变异实验只在仓内 `.cache/` 下的副本（如 `mktemp -d .cache/tmp.XXXXXX`，不落 `/tmp`）上做、**禁止**改仓库文件；用 `scripts/mutation_probe.py` 时按 §1 那条走——C++ 侧它自己走副本（不碰工作区），**JS/TS 侧它必然就地改再还原**（复制到副本上跑会崩或给出「全存活」假读数，见 §1），所以 JS 探针**只能在冻结期之外、或确认后跑，且跑完必须断言 `git status --porcelain` 为空**。别为了守这条边界去把 JS 源文件复制到别处跑——那会得到一个错误的绿。
4. 报告有词数上限——没有上限的报告会变成第二份代码库。
5. **后台作业必须显式 `wait: true` 分段等**：`job_output` 的 `wait` 默认 `false` = 立即返回 = 轮询。`mutation_probe` / 探针 / 测试这类后台作业，拿到 job id 后的第一段就用 `job_output(job_id, wait: true, timeout_ms: 120000–180000)` 等，结果拿到再判断下一步；**不要**反复用 `{job_id}` 瞬时探测 `(no new output) [status: running]`。证据（#806）：2026-12-12 #786 波 3 个 L2 共 11 次无 `wait` 轮询；#763 波一个 L1 就有 110 次。
6. **临时材料写 `.cache/`，不写 `/tmp`**：bash 每次调用是独立 namespace，上一调用的 `/tmp/x` 下一调用 `read` 读不到（`/tmp` 只在同一调用内有效）。

依据：#207 Standards verifier 85 min / 345 次 bash 只产出 3 条 non-blocking + 3 条 nit，而 blocking finding 来自 28.6 min 的 Spec verifier。
