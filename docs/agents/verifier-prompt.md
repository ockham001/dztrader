# verifier prompt 模板

> 用途：`code-review` 双轴 verifier 的 **prompt 骨架**。[ticket-closeout.md](ticket-closeout.md) §1 第 5 条只留指针，规则正文在这里。
> 直接复制下面对应的块、替换 `<>` 占位符即可。**不要**写「严格 N 分钟 / 最多 M 次工具调用」这类上限——那是已证伪的失效形态（#309 AC2：107 个历史子会话实测时间盒拦不住长尾，却又逼 verifier 提前分心；见末节「为什么删时间盒」）。

## 派发前 checklist（先过这四条，再复制模板）

1. **用 fresh `subagent`，不用 `subagent_fork`（DSH）**：fork 会把主会话整份上下文种进 verifier，审查失去独立视角；opencode 侧用 `spawn_teammate`。派完后**到最后一个 verifier 返回前不改文件、不 amend、不 push**（ticket-closeout §1 第 3–4 条）。
2. **标准源清单五份必带**（缺一份就少一个判据）：清单本身只在下面 §1 的「标准源清单」维护，派发前逐份核——`AGENTS.md` / `CONTRIBUTING.md` / `docs/development-checklist.md` / `docs/unit-test-standard.md` / `docs/agents/review-checklist.md` §2，外加本票触及的契约/ADR 节。
3. **验证轮用一个 verifier 覆盖两轴**：只修 NON-BLOCKING 的轮次由派发者自查后重写标记、不派新 verifier；最多 3 轮修复，第 3 轮仍有 BLOCKING 时修完再跑**一轮只读验证**（ticket-closeout §1 第 8 条）。
4. **在模板的 step 0 里填死收件人**：复制下面任一块后，把「派发你的 agent」替换成**你自己的完整 agent 名**（如 `ticket-697`）。DSH 树里 root 的名字就是 `lead`，收件人留白或写 `lead` 会让进度 interim 误投 root；`send_message` 也必须用完整名（短名如 `frontend-impl` 不可解析，需 `ticket-699/frontend-impl`）。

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
- **产出优先：步骤序齐全即可**，不设时长与调用数上限。三块模板的第 0 步是一条**条件化**的进度 interim（「预计超过 8 分钟才收尾」才发、收件人是派发你的 agent）——它是**进度信号**，与「是否超时」无关：不预计超时就直接交付，不要为发而发（本波 12 条 interim 里 3 条在开工 14–25s 就发、0 条≈8min，正是旧的无条件写法造成的）。
- 本波实测（#294–#298，14 个审查子会话）：首轮墙钟 median **5.5 min = 0.42×N**、超支 **9%**、nudge 命中率 **3%**；首轮 >N 的 10 个里 8 个没被 nudge、自行交付。时间盒既没拦住长尾、又让 verifier 在 T+8min 分心发 interim。
- 本波实测（#492–#497，19 个审查/验证子会话、**1,817 次工具调用**）：开销主要由**工具使用方式**决定，不只是 diff 规模——#497 两个审查各 37 次调用 / 4–5min；#495 的 spec reviewer 用 `sed -n`/`head` 逐文件翻读、38 次逐文件 `git diff`，跑到 **428 次 bash / 117.6min** 并触发上下文压缩。因此三个模板都带**工具路由**块（文件用 `read`、搜索用 `grep`、全量 diff 只跑一次）。

---

## 1. Standards 轴

```text
只读审查。工作目录 <repo>。产出优先：步骤序齐全即可，不设时长与调用数上限。

审查对象：**已冻结的 commit**，固定点 <base 短 hash>，HEAD = `<HEAD 短 hash>`。

工具路由（本仓读取约定对子代理同样生效）：
- 文件内容用 `read` 工具（大文件用 offset/limit 分段）；搜内容用 `grep` 工具（或一条 `git grep -n` 扫全仓）；
- **契约与 >200 行的 `docs/` 文档用 `python3 scripts/contract_slice.py <stem> §N`**（`--children` 含子节、`--outline` 列大纲）；**禁止 `sed -n '<行号>p'` / `head` / `tail` 按行号读契约或 >200 行 docs**——行号每次改动即失效（AGENTS 开头的读文件规则同此口径；本波 L2 仍有 5 条 `sed -n` 直打契约、17 条打 >200 行 docs，全部出自「临场手写、没带本模板」的 prompt）；
- **符号 / 调用方 / 影响面 → `codegraph_explore <符号>`**（一次返回源码 + 调用方 + 影响面；仓库无 `.codegraph/` 索引时跳过，改 `git grep -n '<symbol>'`）；**字面串扫描 → `git grep`**（如「哪些文件含 `std::ofstream`」）——codegraph 按符号名检索，这类它给不出结果。两者都不扫 `.cache/` / `build/` 等版本控制外的东西；
- bash 只用于 `git` / `gh` / `ls` / `python3 scripts/...` / `./scripts/wait-ci.sh`（只读子命令，见白名单）；
- **全量 `git diff <base>...<HEAD>` 只跑一次**（禁止逐文件 `git diff <base> -- <file>`，会成倍放大调用数）；`git diff --stat` 允许一次（确认范围）；
- **全量 diff 超过宿主单条输出上限（≈50KB）时被截断是正常的，不要用 `head` / `tail` 对同一 diff 反复切片**（本波 ff6c3483 就这样把「只跑一次」跑成 9 条，属被动违规）：先跑 `git diff --stat <base>...<HEAD>` 拿文件清单，再对**被截断的那几个文件**各 `git diff <base>...<HEAD> -- <file>` 或 `read` 一次；`git show <sha>:<path>` 只用于怀疑某个 blob 被截断时的一次兜底。

**正例：一次 bash 拿全机械上下文**（比逐条翻文件便宜，也不违反上面任何一条）——把这三件事合成**一条**命令，之后再只做定向查询：

```bash
git diff --stat <base>...<HEAD>; echo '===='; git diff <base>...<HEAD>; echo '===='; gh issue view <N> --json title,body
```

实测（#541）：两个 verifier 各 135 次工具调用，其中 standards 轴把「全量 diff 只跑一次」跑成了 **8 次**、sed/grep 逐文件翻读 30/62 次——它要的信息一次复合 bash 就能拿全。**先一条命令拿全，再按条定向验证**，是这类只读审查的最省形态；不要用「一条命令做一件事」的方式逐文件推进。

只读命令白名单（只用这些；需要实测时只改 `mktemp -d` 副本）：
- 允许：`git diff` / `git show` / `git log` / `git status` / `git grep` / `gh issue view` / `ls` /
  `python3 scripts/contract_slice.py`（按节取契约 / `--outline <stem>` 列单份大纲）
- 允许（只读 CI 取证，核 AC 里的 CI 证据用）：`./scripts/wait-ci.sh --evidence <pr|run> [--attempt N] [--json]`
  与 `./scripts/wait-ci.sh --status [--jobs] --pr <n>`（只读快照；**不要**用 `--rerun-job` / `--rerun-failed` /
  无 `--status` 的等待模式——会改 CI 状态或长时间阻塞）
- 允许（仅验证轮交付时）：`python3 scripts/review_marker.py write <issue> <axis>`

**标准源清单（必须全部带上，缺一份就少一个判据）**——上游 `code-review` 要求 `CONTRIBUTING.md` / `CODING_STANDARDS.md` 一定在 Standards 轴的输入里，本仓对应的是这五份 + 本票触达的契约：
- `AGENTS.md`（硬门禁 / 架构不变量 / 第四节代码约定）
- `CONTRIBUTING.md`
- `docs/development-checklist.md`（A 段前端 token 与 stylelint、B 段后台、C 段门禁）
- `docs/unit-test-standard.md`（测试有效性判据）
- `docs/agents/review-checklist.md` §2（本仓高频 finding 分类，按 2.1–2.9 逐类主动搜）
- 本票触及的 `docs/frame_contracts/<topic>.md`（用 `contract_slice.py` 按节取，不要整份读）

步骤如下。

步骤（照做即可，不要扩展）：
0. 若预计**超过 8 分钟**才收尾，先发一条简短进度 interim：**已完成哪些检查 / 正在查什么**（收件人 = **派发你的 agent**，用它派你时给的完整名，如 `ticket-697`；**不要发给 root**——DSH 树里 root 名就是 `lead`）；否则直接交付，不必发
1. 跑一次、且只跑一次 `git diff <base>...<HEAD>`
2. 读上面**标准源清单**（缺的一并读）+ 本票 touched 的契约节；对每条 finding 只做定向查询（**不通读未改动文件**，每条 finding 的验证命令 ≤2 条）
3. 直接输出报告

禁止写工作区：不跑构建 / 测试 / `npm run gen:types` / `preflight.sh`（门禁由派发你的 agent 跑），不用
`sed -i` / heredoc 写文件，不探索代码库其它部分。

上一轮 findings（逐条确认已修 / 未修并说明理由）：
<把上一轮 findings 原文贴全>

报告 ≤400 词，只列 BLOCKING / NON-BLOCKING，每条附 `文件:行号` + 一句修复建议。
无 finding 就写「无 blocking」。
```

## 2. Spec 轴

```text
只读审查。工作目录 <repo>。产出优先：步骤序齐全即可，不设时长与调用数上限。

审查对象：**已冻结的 commit**，固定点 <base>，HEAD = `<HEAD>`。

工具路由（同 §1，全文照抄那份）：文件用 `read` 工具、搜内容用 `grep` 工具；**契约与 >200 行 docs 用 `contract_slice.py`，禁 `sed -n`/`head`/`tail` 按行号读**；符号/调用方/影响面 → `codegraph_explore`，字面串 → `git grep`；bash 只跑
`git` / `gh` / `ls` / `python3 scripts/...` / `./scripts/wait-ci.sh`（只读子命令）；全量 `git diff <base>...<HEAD>` 只跑一次（`--stat` 允许一次；>50KB 被宿主截断时按 §1 的处置走，不要对同一 diff 反复切片）。
**先一条复合 bash 拿全（`git diff --stat` + 全量 diff + `gh issue view <N> --json title,body`），再按 AC 逐条定向验证**（§1 有可复制的正例；#541 实测有审查员把「只跑一次」跑成 8 次）。
不要通读未改动文件。

只读命令白名单（只用这些；需要实测时只改 `mktemp -d` 副本）：
- 允许：`gh issue view <N> --json title,body` / `git diff` / `git show` / `git log` / `git grep` /
  `ls` / `python3 scripts/contract_slice.py`（按节取契约 / `--outline <stem>` 列单份大纲）
- 允许（只读 CI 取证，核 AC 里的 CI 证据用）：`./scripts/wait-ci.sh --evidence <pr|run> [--attempt N] [--json]`
  与 `./scripts/wait-ci.sh --status [--jobs] --pr <n>`（只读快照；**不要**用 `--rerun-job` / `--rerun-failed` /
  无 `--status` 的等待模式——会改 CI 状态或长时间阻塞）
- 允许（仅验证轮交付时）：`python3 scripts/review_marker.py write <issue> <axis>`

步骤（照做即可，不要扩展）：
0. 若预计**超过 8 分钟**才收尾，先发一条简短进度 interim：**已完成哪些 AC / 正在查什么**（收件人 = **派发你的 agent**，用它派你时给的完整名，如 `ticket-697`；**不要发给 root**——DSH 树里 root 名就是 `lead`）；否则直接交付，不必发
1. 跑一次 `gh issue view <N> --json title,body` 取 AC 原文
2. 跑一次 `git diff --stat <base>...<HEAD>` 确认改动范围
3. 跑一次 `git diff <base>...<HEAD>` 取全量（**此后不再 diff**）
4. 按 AC 逐条判定，直接输出报告

禁止写工作区：不跑构建 / 测试 / `npm run gen:types` / `preflight.sh`（门禁由派发你的 agent 跑），不用
`sed -i` / heredoc 写文件。不要通读旧版全文（只在怀疑某条真相丢失时 `git show <base>:<file>` 看对应段落，一次性例外）。

报告按 AC 逐条 PASS / FAIL / 可接受偏差，每条附证据（行号或命令输出）。
最后一行给 `AC 通过 X/Y`。
```

## 3. 只读验证轮（修复之后）

```text
只读验证。工作目录 <repo>。产出优先：步骤序齐全即可，不设时长与调用数上限。

上一轮提了 <N> 条 finding（**standards / spec 两轴合计**），派发你的 agent 已在 commit `<hash>` 修复。逐条确认修复是否生效，
**不要提出新 finding**（只验证这 N 条）。**你一个人覆盖两轴的 findings**——不要按轴分派第二个 verifier
（#496 为 1 个修复 commit 派了 3 个验证成员、其中 2 个 failed；#497 单验证器 1.4min 完成），交付时两个轴的标记都写。

工具路由（同 §1，全文照抄那份）：文件用 `read` 工具、搜内容用 `grep` 工具；**契约与 >200 行 docs 用 `contract_slice.py`，禁 `sed -n`/`head`/`tail` 按行号读**；符号/调用方/影响面 → `codegraph_explore`，字面串 → `git grep`；bash 只跑
`git` / `gh` / `ls` / `python3 scripts/...` / `./scripts/wait-ci.sh`（只读子命令）；`git diff <fixbase>...<fixhead>` 只跑一次。
**先一条复合 bash 拿全，再按 N 条 finding 逐条定向验证**（§1 有可复制的正例）。
不通读未改动文件——只验证上一轮这 N 条 finding。

只读命令白名单（只用这些；需要实测时只改 `mktemp -d` 副本）：
- 允许：`gh issue view <N> --json title,body` / `git diff` / `git show` / `git log` / `git grep` /
  `ls` / `python3 scripts/contract_slice.py`（按节取契约 / `--outline <stem>` 列单份大纲）
- 允许（只读 CI 取证，核 AC 里的 CI 证据用）：`./scripts/wait-ci.sh --evidence <pr|run> [--attempt N] [--json]`
  与 `./scripts/wait-ci.sh --status [--jobs] --pr <n>`（只读快照；**不要**用 `--rerun-job` / `--rerun-failed` /
  无 `--status` 的等待模式——会改 CI 状态或长时间阻塞）
- 允许：`python3 scripts/review_marker.py write <issue> <axis>`（交付时写标记）

步骤（照做，不要扩展）：
0. 若预计**超过 8 分钟**才收尾，先发一条简短进度 interim：**已确认哪几条 / 正在核什么**（收件人 = **派发你的 agent**，用它派你时给的完整名，如 `ticket-697`；**不要发给 root**——DSH 树里 root 名就是 `lead`）；否则直接交付，不必发
1. 跑一次 `git diff <fixbase>...<fixhead>`
2. 跑一次 `<只读检查命令>`
3. 直接输出报告
4. 交付后**两个轴都写**（本轮验证的是两轴 findings 的合集）：
   `python3 scripts/review_marker.py write <issue> standards`
   `python3 scripts/review_marker.py write <issue> spec`
   （默认把当前 HEAD 写入 `.cache/review/<issue>-<axis>.done`；验证的是更早的 commit 才用第三个参数显式传 sha）

禁止写工作区：不跑构建 / 测试 / `npm run gen:types` / `preflight.sh`（门禁由派发你的 agent 跑），不用
`sed -i` / heredoc 写文件。本波实测 14 个审查子会话里 2 个跑 `npm run gen:types`、1 个跑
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

硬纪律：
- **T+15min 先落最小骨架**（哪怕只是空实现 + 测试骨架 + 接线），再继续探索与补细节。
  骨架落盘前不要长时间只读：派发者看不到任何可复用产出，也无法判断进度（#253 反例）。
- 进度 interim 与最终报告都发给**派发你的 agent**（完整名，如 `ticket-697`）；预计 >8min 才收尾时发一条简短进度，否则直接交付。
- 禁止事项：不 commit、不 push、不跑 build/test（门禁由派发你的 agent 跑）；不 `sed -i` / heredoc
  重写已有文件；不碰写作用域外的路径；不顺手重构相邻代码。
- 自测命令（只跑这些；输出与退出码都要留在报告里）：
  `python3 scripts/<checker>.py --selftest`
  `<其它最小验证命令>`

报告格式（`send_message` 给**派发你的 agent**——用它的**完整 agent 名**，如 `ticket-697`，短名不可解析；**不要发给 root**，树里 root 名就是 `lead`。按下面四段，不写散文）：
1. 改动文件清单 + 每个文件一句话说明；
2. 每条 AC 的验收命令 + 真实输出 + 退出码；
3. 反向验证：旧实现红 → 新实现绿（或明确写「不适用 + 理由」）；
4. 未决事项 / 已知偏差 / 需要派发者决策的点。
```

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
3. 变异实验只在 `mktemp -d` 副本，**禁止**临时改仓库文件（冻结纪律硬边界）。
4. 报告有词数上限——没有上限的报告会变成第二份代码库。

依据：#207 Standards verifier 85 min / 345 次 bash 只产出 3 条 non-blocking + 3 条 nit，而 blocking finding 来自 28.6 min 的 Spec verifier。
