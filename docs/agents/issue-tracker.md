# Issue 载体：GitHub

本仓库的 issue、spec 与票都落在 GitHub Issues，全部操作走 `gh` CLI（在仓库克隆内运行时自动推断仓库，也可用 `git remote -v` 核对）。

**只往本仓（`ockham001/dztrader`）建 issue**，不要往技能来源仓 `mattpocock/skills` 建——在 fork / clone 里 `gh` 可能默认指向 upstream 父仓。本会话首次开票前用 `gh repo view --json nameWithOwner` 确认目标。

## 约定操作

- **建 issue（唯一入口）**：`./scripts/issue-create.sh --title "..." --body-file <path> [--label ...]`（#617）。它在 `gh issue create` 之前校验正文必须有非空 `## 拍板记录` + 至少一条 `- [ ]` AC，缺则拒绝并打印模板；其余参数原样透传给 `gh issue create`。**不要裸 `gh issue create`**——正常路径只有这一个入口（#574–#588：13 张实现票 11 张缺拍板记录，收尾只能退回提问）。用 `./scripts/issue-create.sh --template` 取模板。
- **读 issue**：`gh issue view <number> --json number,title,body,labels,comments`
- **列 issue**：`gh issue list --state open --json number,title,body,labels,comments --jq '[.[] | {number, title, body, labels: [.labels[].name], comments: [.comments[].body]}]'`，配 `--label` / `--state` 过滤
- **子 issue**：`./scripts/issue-create.sh --parent <parent> --title ... --body-file ...`，或事后 `gh issue edit <parent> --add-sub-issue <child>`；旧版 gh 用 `gh api --method POST repos/<owner>/<repo>/issues/<parent>/sub_issues -F sub_issue_id=<child-db-id>`（数据库 id）；不支持 sub-issue 时在子 issue 正文顶部写 `Part of #<parent>`
- **阻塞边**：GitHub **原生 issue dependencies**（UI 可见的标准表示）。加边用 `./scripts/issue-create.sh --blocked-by <n>,<n> ...`（透传）或 `gh issue edit <child> --add-blocked-by <blocker>`（≥2.94）；旧版 gh 用 `gh api --method POST repos/<owner>/<repo>/issues/<child>/dependencies/blocked_by -F issue_id=<blocker-db-id>`，其中 `<blocker-db-id>` 是阻塞者的数字**数据库 id**（`gh api repos/<owner>/<repo>/issues/<n> --jq .id`，不是 `#number` 或 `node_id`）。原生边可用时**不写** `Blocked by:` 正文行
- **数未关闭阻塞者**：`gh api repos/<owner>/<repo>/issues/<n> --jq .issue_dependencies_summary.blocked_by`（0 = 可开工）。注意 `gh issue view <n> --json blockedBy` 含**已关闭**的阻塞者，要用就自己过滤：`--jq '[.blockedBy.nodes[] | select(.state == "OPEN")] | length'`
- **评论**：`gh issue comment <number> --body "..."`
- **打/去标签**：`gh issue edit <number> --add-label "..."` / `--remove-label "..."`
- **关闭**：**两步、先评论后关闭** —— `gh issue comment <number> --body "..."`，再 `gh issue close <number>`。**不要**用 `gh issue close --comment`：issue 已被 auto-close（`fix(#N)` 提交关键字 / PR 正文 closing keyword）时它只打印 `! Issue ... is already closed`，**评论从未发出却 exit 0**（#246/#260/#243 实测）。完整收尾口径见 [ticket-closeout.md](ticket-closeout.md) §6

## PR 作为分诊入口

**PRs as a request surface: no**（本仓库不把外部 PR 当功能请求对待；`triage` 技能读这个标志）。

## 分诊拍板

规则与标签口径见 [triage-labels.md](triage-labels.md)「拍板闭环」（`ready-for-agent` 前置条件在那里）。

- `/implement` 遇 `needs-triage`：先跑决策清单（列出待拍板项 → 问用户 → 把决策写回 issue 正文 → 换标签），不要边实现边等拍板（#203 等人工决策 79 min = 该票 30% 墙钟）。

## 拆票（to-tickets）

- **每张票都做成母票的 sub-issue**（`./scripts/issue-create.sh --parent <spec> ...`）：这是台账 R1 与 spec 收口的机器判据——`check_ledger.py` 靠 `subIssuesSummary` 判「子票全关、母票还开着」，用 `Part of #<parent>` 正文行的票**它看不见**，母票会静默空挂（#41、#153 就是这样挂了两天）。源码是既有 issue 时尤其必须做。
- **每条决策至少落一张子票 AC**（#424 AC4）：spec 里每条 ADR 决策、契约里每条声称的行为，拆票时都要能指向某张子票的某条 AC。缺了这一步，决策会静默地「只实现一半」——ADR 0049 决策 5（回报交易日不一致 ⇒ 报错 + 主动登出）没有任何子票 AC 覆盖，直到 #410 收口才发现，只能补开 #423（#416 取证）。
- **AC 必须能在本仓 CI 工具链上验证；不能的在建票时写明验证环境**（#676 复盘 #659）：例如「用 `std::chrono::parse` 解析」这类 AC 在 GCC 13 上无法验证（见 [build-appendix](build-appendix.md) 的 libstdc++ 13 特性边界），建票时就要标出「需 GCC 14+/MSVC 验证」并把验证工具链写进拍板记录——否则实现完才发现只能挂 `⏳`，`check_ledger.py` 的 R6 对带 `⏳` 的 AC 一律跳过，债务在台账里永远是绿的（该脚本 docstring「已知盲区 R6」）。
- **spec 收口时逐条核对**：收口记录按 [ticket-closeout.md](ticket-closeout.md) §6「决策逐条符合性表 + 差异清单」逐行核对（默认由最后一张收口复核子票的收口复核评论承载完整表，母票收口评论只引用其评论 URL / ID 并写后续票闭环 + 新增差异 + 增量核对，不重写第二份），差异列的每一行要么有后续票号，要么写明不跟踪理由。

## spec 复述 ADR 决策：用 ADR 自己的编号

spec 正文里的「决策」清单若复述某份 ADR 的决策，**引用 ADR 自己的决策编号**，不要自行另起一套 1..N 编号（#505）。

- **首选：抄决策的加粗标题**——如 `ADR 0059 决策 1（失败态表示「在哪一段失败」）`。标题在 ADR 的 Decision 段可直接 grep 核实，对编号漂移免疫。
- **确需在 spec 自己的编号列表里复述**：每条后括注对应的 ADR 决策号；一条 spec 决策合并了 ADR 多条时写全（`ADR 0059 决策 2 / 6`）；ADR 里没有对应决策的（本 spec 新增）写明「本 spec 新增」，**不要借一个近似编号**。
- **子票 AC 与代码注释同样适用**：引用 ADR 决策时按上面两条写；收口核对（[ticket-closeout.md](ticket-closeout.md) §6）按同一编号逐行对齐。

**反例（#505 取证，spec #491「## 决策（ADR 0059）」）**：该清单自行编号 1..7，与 ADR 0059 的 Decision 编号错位——

| spec #491 的编号 | 内容 | ADR 0059 的对应决策 |
|---|---|---|
| 决策 2 | `current` 回退收窄为「主动中止」 | 决策 **3** |
| 决策 3 | `RTN_TD_STATUS` 新增 `last_error` + 清空时机 | 决策 **2** + **6** |
| 决策 6 | md 同步对齐 | **决策 1 的通用规则**（无独立 md 决策；ADR 决策 1 括号内只提「md 只有一个失败态」） |

下游按 spec 编号写引用就会落到 ADR 的错误决策上：#497（md 对齐票 = spec 子票 06）有 6 处写「ADR 0059 决策 6」指「失败停在失败阶段」，实际是决策 **1**（决策 6 是「`last_error` 持久到下一次尝试」）；双轴审查才抓出（修复见 #497 审查收敛轮 / PR #503）。这类语义错位没有机械检查能覆盖，所以只落在写作规范与评审自搜项（[review-checklist.md](review-checklist.md) §2.8-A）。

## 技能说「publish to the issue tracker」时

创建一个 GitHub issue。

## 技能说「fetch the relevant ticket」时

按上面的「读 issue」读取。

## 分诊知识库

被拒绝的功能请求记入仓库根的 `.out-of-scope/`（tracked、**惰性创建**：首次出现被拒请求时建立；case 文件从对应 issue 评论链接过去）。

## Wayfinding 操作（wayfinder）

**地图**是一个 issue、**票**是它的子 issue。

- **地图**：单个 issue，标签 `wayfinder:map`，正文承载 Notes / Decisions-so-far / Fog。用 `./scripts/issue-create.sh --label wayfinder:map --no-guard ...` —— **例外说明**：wayfinder 地图 / 票是决策产物（没有 `## 拍板记录` 与 AC），`--no-guard` 显式跳过正文守卫并打印提醒；实现类 issue 不得使用该参数。
- **子票**：作为地图的 GitHub sub-issue 关联；标签 `wayfinder:<type>`（`research`/`prototype`/`grilling`/`task`）；被认领后指派给执行者。**地图与票只带 `wayfinder:*` 标签，不贴 `ready-for-agent` 一类分诊标签**——它们产出的是决策，不是可开工实现
- **阻塞**：见上面「约定操作」的**阻塞边**（原生 dependencies，不另走一套）
- **关掉阻塞者不是删除依赖边**：边保留；`blocked_by` 只统计**未关闭**的阻塞者，所以阻塞票一关，子票就自动从 0 → 可开工（别理解成有人手工解除了阻塞）
- **前沿查询**：列出地图未关闭的子票，剔除有未关闭阻塞者或已有指派者的，按地图顺序取第一个
- **认领**：`gh issue edit <n> --add-assignee @me`
- **了结**：**按票的 `wayfinder:<type>` 标签决定怎么解决**（正文从不写类型，只看标签）。`research` 票起子代理跑 `research`，产出落**一次性 `research/<name>` 分支、推上去但不建 PR**（永不合并），票里给上下文指针；`grilling` 票按 grilling 流程问；`prototype` / `task` 各自照办。收尾：`gh issue comment <n> --body "<答案>"` → `gh issue close <n>` → 把上下文指针追加到地图的 Decisions-so-far
- **交叉引用只用真实 issue id**：第二遍接边时一并写。占位符 `#<n>` 会被 GitHub 自动链接到无关 issue

## 台账检查与 spec 进度

- **spec 母票进度**（子票完成度一眼看，避免母票空挂；不硬编码 owner/repo）：
  ```bash
  repo="$(gh repo view --json nameWithOwner -q .nameWithOwner)"
  gh api graphql -f query="{repository(owner:\"${repo%/*}\",name:\"${repo#*/}\"){issue(number:41){state subIssuesSummary{total completed}}}}"
  ```
- **波末 / 收口前台账体检**：`python3 scripts/check_ledger.py --strict` —— 只读报告**五类**问题（清单唯一真相源是脚本自身 docstring，此处只列概要）：① open spec 母票（标题 `[spec]` 或 `spec:`，两种都认）且原生子票全部关闭（应走 spec 收口；母票 `## 拍板记录` 声明 `- **母票收口**：Lead（最终 retro 后）` 的只输出 `[INFO]` 不报 ERROR，由 Lead 在最终 retro 无新票后收口，见 [ticket-closeout.md](ticket-closeout.md) §6）；② 活跃文档里「后续票 / 待实现 / 由 #N 提供 / 待 #N 落地」类承诺指向已关闭 issue（悬空承诺；脚本 `--selftest` 有正则自测）；③ `needs-triage` 创建超过 3 天未处置（warning）；④ open 且带 `ready-for-agent` 的票正文缺非空 `## 拍板记录` 段（warning；`--strict` 升 error，`gate.sh ledger` 默认 strict）；⑤ 最近关闭的票仍残留未勾选 AC（warning，`--ac-window-days` 控制回溯窗口，带 `⏳` 的项跳过）——前四类口径见 [triage-labels.md](triage-labels.md)「拍板闭环」，第五类见 [ticket-closeout.md](ticket-closeout.md) §6「关闭前勾选验收标准」。输出可直接贴进 retro / 收口报告。
- **两个已知盲区（判绿不等于没债）**：R1 只认原生 sub-issue（用 `Part of #N` 的票它看不见，典型：#446 的 spec 至今 `subIssuesSummary.total=0`）；R6 对带 `⏳` 的未勾 AC **一律跳过**，所以「实机验证没做」在台账里永远是绿的——这类债要人工过一遍已关闭票的 `⏳` 项。
- **读长 spec body**：`gh issue view <n> --json body --jq .body | sed -n '1,160p'`，再按关键词 `grep -n`；不要整段灌进上下文。

## 版本要求

`gh` ≥ 2.94 才有原生 sub-issue 与阻塞边命令（本机为 2.102，满足）。低于 2.94 时回退 `gh api` 端点（上面「约定操作」里有旧版写法），依赖查询走 `gh api` 不受版本限制。
