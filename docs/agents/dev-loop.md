# 标准开发循环（mattpocock 技能链路）

`AGENTS.md` §五「标准开发循环」指向本文件。这里放**全序列**与**停点边界表**；`AGENTS.md` 保留面向三个边界的**常驻判据**（必须在边界当场触发，agent 未必读到本文件）与机器守卫指针——「为什么停点会被跳过」以及 #535 撤回机器守卫的机制全在本文件。

主循环跑在既有硬门禁之上，按改动规模可裁剪。

## 停点边界表：主循环由用户敲命令驱动

`AGENTS.md` §五已有通则：「五个技能都 `disable-model-invocation: true`，用户没敲时 agent 的合法动作是**停下来告诉用户该敲哪个命令**」。通则覆盖全部边界，但**没说清边界在哪**——agent 得自己判断「现在算不算收敛了」。下表把边界具名，避免这个判断留白。

| 边界 | 位置 | 停下来做什么 |
|---|---|---|
| 设计 → spec | 设计问答收敛后（ADR + GLOSSARY 已落） | 提示用户敲 `/to-spec` |
| spec → 拆票 | spec 已发布到 tracker 后 | 提示用户敲 `/to-tickets` |
| 拆票 → 实现 | 拆票完成（子 issue + 阻塞边已建）且 design-close handoff 已落盘（见下） | 提示用户敲 `/implement`，且**本会话到此为止** |

第三个边界是**已有规则**（原「`to-tickets` 拆完即停」）；前两个是**新增的具名**，此前只能从通则推出，实践中漏过一次（见下）。

### 拆票 → 实现交接（design-close handoff）

拆票完成时**先写交接、再停**：`.cache/handoff/$(date +%F)-design-close.md`。文件名日期**执行时现取**，不预填、不复用模板里别人的日期；同一天有多个设计会话时加 spec 号区分（`$(date +%F)-<spec#>-design-close.md`）。逐票实现另开新会话，这份文件是下游唯一的设计侧上下文——没有它，实现会话只能考古会话日志（波 763 实测 5.5 min / ≈25 次调用）。

`./scripts/issue-create.sh --parent <spec>` **建子票成功后会打印本项提醒**（#806）：提醒出现在停点前的同一轮，而不是只在会话开头读一次规则——#786 设计会话 13:54 读过本节、18:29 收尾时仍漏写（2026-12-12 retro 取证），所以提醒放到了离停点最近的动作里。

三项必备，缺一不可：

1. **机械事实核验**：spec / AC 里的可数事实逐条给出**命令 + 输出**（文件数、编码、版本、SHA），供下游与 verifier 直接复用，不再「原文如此」（判据见 [verifier-prompt](verifier-prompt.md) §2 第 4 步）。
2. **凭据 / 端点的持久化位置**：用户口头给出的凭据 / 端点**当场**落 `.cache/<wave>/env.sh`（gitignore、`chmod 600`），handoff 只写路径与变量名（`source .cache/<wave>/env.sh`；如 `OPENCTP_USER`），**不写值**。
3. **环境断言 + 取证命令**：二进制新旧、端口、进程、配置位置，逐条附命令 / mtime / hash（下游据此前先复核，规则同步骤 7）。

**判据一——「手工照着 SKILL.md 做一遍」不等于「跑过那个技能」。** 每个技能都有 agent 自己想不到的实质步骤，漏掉不会报错：

- `to-spec` 要求**先与用户确认测试 seam**（「Check with the user that these seams match your expectations」）再写正文；
- `to-tickets` 要求裁决**tracer-bullet 垂直切片**并声明阻塞边，不是按层切；
- `grill-with-docs` 要求**当场**把术语写进 `GLOSSARY.md`、决策写进 `docs/adr/`。

实测（2026-12-09）：agent 未等 `/to-spec` 自行建了 8 个 issue（#723–#730），用户叫停并要求走真技能；真技能产出的 #731 结构完全不同（标准模板 + 46 条 user story + 六处测试接缝确认），此前的 8 个只能全部删除——**「看起来完成了」与「跑过技能」的差距就在那几个只有技能会做的步骤上。**

**判据二——「用户批准了方案」≠「授权执行下一阶段」。** 用户说「按你的建议」「可以」「A 吧」时，语义是**批准方案内容**，不是授权 agent 跨过停点去做下一步。正确回应是复述方案已定稿 + 指出下一个边界要敲的命令。2026-12-09 那次越界就发生在这句话之后（用户批准了方案，agent 随即自行建票）。

**为什么这几个边界容易漏**：早期靠 `.cache/handoff/` 的阶段交接文档把「下一步该敲 `/to-tickets`」写进产物（先例 `2026-12-05 #603`），阶段边界自然断开；此后该模式只剩逐票 close 记录。本文件现把**设计 → 实现**这个跨会话边界的阶段交接重新定为 design-close handoff（见上）；close 记录不承担阶段交接。当整条链在一个会话里连续跑完、没有跨会话边界时，就没有任何产物提示下一个边界——所以边界必须显式规定，不能指望 handoff 恰好存在。

**为什么这次仍然只能靠自律**：本文件已记录 #535 的教训——纯文字规则挡不住、机器守卫因 79% 误拦被撤回。本节**不宣称解决了这个问题**，它只是把边界说清楚，让「该停」有确定含义；是否真的停，仍取决于 agent 遵守。若将来重做守卫，正确方向是让检查能拿到 issue 状态（联 `gh`，只在人工时机跑）。

## 改动前先确认工作区归属（与停点同级的开工前置）

拿到「继续做」之后、动手之前，先跑这两条并读结果：

```bash
git branch --show-current        # 是不是本票的分支？
git status --porcelain           # 有没有不属于本票的未提交改动？
```

**判据**：如果当前分支**不属于本票**、或工作区出现**你这次任务不会碰**的文件，说明有别的线正在进行——**不得在该工作区动手**。此时合法动作只有两个：另开分支/worktree，或等对方合并。

**注意这不禁止「在 `main` 上直接开分支」**：AGENTS §五明确「同一时间只有一条线时不建 worktree，直接 `git switch -c` 在当前工作区做」。这里要区分的是**「我自己刚开的本票分支」**（正常）与**「别人正在写、我误入的分支」**（危险）——判据是 `git status` 里的改动**属不属于本票**，不是分支是不是 `main`。

实测（2026-12-09）：另一会话在 `feat/issue-735-*` 分支上有大量未提交改动；agent 没查就编辑了本文件与 `AGENTS.md`，等于往别人的 WIP 里塞了两个无关文件。**若紧接着 `git add -A && git commit`，会把对方的半成品一起提交**——这比流程越界严重得多，而且**没有任何门禁会拦**。发现后靠 `git show HEAD:<path> > <path>` 逐个还原（`git checkout -- <path>` 会被 CC 安全网拦，形态清单见 ticket-closeout §7）。

AGENTS §五「共享工作区只允许当前票的 WIP」讲的是**收尾时该怎么留**（干净、回 `main`）；本节讲**开工时该怎么查**。两者互补，不是重复。

## 七步

1. **设计定稿** —— `grill-with-docs`：问到无分歧；术语入 `GLOSSARY.md`、决策入 `docs/adr/`（当场）。大而模糊的探索用 `wayfinder` 建决策地图，收敛后并回 `to-spec`。结束时**停在设计 → spec 边界**。

2. **立 spec** —— `to-spec` 写 GitHub Issue。涉及帧契约的 spec 必须先列契约影响面（哪份契约、哪些帧号），先改契约再改代码；满足 ADR 触发条件的在 spec 注明。发布后**停在 spec → 拆票边界**。

3. **拆票** —— `to-tickets`：tracer-bullet 子 issue + 原生阻塞边。拆完后先写 design-close handoff（`$(date +%F)` 现取，见上），再**停在拆票 → 实现边界**（本会话到此为止，不要接着实现；逐票实现各自开新会话跑 `implement`——理由见下面「上下文纪律」）。

4. **实现** —— `implement` 单票（默认）或 `implement-spec` 大特性（worktree 内先跑 `setup`）；提交 review 前按 [review-checklist](review-checklist.md) §2 自搜高频 finding。

5. **审查** —— `code-review`：从固定点起，双轴（仓库规范 / spec 一致性），**按宿主派**：opencode 用 `spawn_teammate`（那里 `subagent` 的 id 不可寻址、报告易整份丢失）；DSH 用 `subagent`，靠 `wait_agent` 阻塞或等 `subagent-settled` 通知，报告正常到达（#411–#416 六票实测）。冻结纪律见 [ticket-closeout](ticket-closeout.md) §1 第 3–4 条；**verifier prompt 模板与派发前 checklist 在 [verifier-prompt](verifier-prompt.md)（派 verifier 前先读，别照全局技能的通用提示临场写）**。一轮多票、Lead 只编排的分层与「单票负责人」派发模板见 [orchestration](orchestration.md)。

6. **收尾** —— 动契约或有决策：契约、docs 地图、ADR 随同提交（`general.md` §11.3 checklist）；等 CI 绿；波末 `retro`。每票的冻结审查→门禁→**收尾（唯一入口 `./scripts/closeout.sh <issue>`：台账 → 验证标记 → push → PR → auto-merge）**→关 issue 见 [ticket-closeout](ticket-closeout.md)。

7. **交接** —— `handoff` 文档写 `.cache/handoff/`（DSH 沙箱 `/tmp` 每次 bash 调用隔离、不可跨会话）。环境断言（二进制新旧、端口、进程、配置位置）必须带取证（命令 / mtime / hash），下游会话据此前先复核。

## 上下文纪律

- 步骤 1–3 保持同一未打断窗口
- 每张票 `implement` 换新上下文
- `retro` 在被复盘会话内、clear 之前跑
- **子代理结果全部到齐再发问**（2026-12-11 设计会话实测）：设计/事实调研派出的子代理，必须在**全部返回后统一整理成一轮问题**，不要在部分返回时先问一批、等其余回来再追问。否则用户要答两次、且后到的调研往往会推翻先问时的前提，导致已经答过的问题被重新解释甚至改口——用户的原话是"我会遗漏，你也会修改历史问题"。判据：**问出去的每一条，其前提不得还挂在任何未返回的子代理上**。若某个子代理长时间未返回而又必须推进，明确标注"此问不依赖未返回的调研"再问，不得沉默地先问。相关：`grilling` 技能的「frontier 只含前置已确定的决策」是同一规则的设计侧表述。

## 为什么停点会被跳过（#535 / 2026-12-09 复盘）

主循环里五个技能的 `SKILL.md` 都带 `disable-model-invocation: true`：
`grill-with-docs` / `to-spec` / `to-tickets` / `implement` / `retro`。

这意味着**只有用户敲斜杠命令才会加载这些技能**，agent 无法用 `skill` 工具调用它们
（报 `not available for model invocation`）。当用户没敲命令、而 agent 又要"走流程"时，
它面前只有两条路：

1. **停下来告诉用户该敲哪个命令**（正确，但需要 agent 意识到自己不该继续）；
2. **照着 read 出来的 `SKILL.md` 手工硬做**（2026-11-28 #534 就是这样——设计、spec、
   直接改 CSS 全在同一会话里完成，`to-tickets` 那步的「停」被跨过去了）。

**这个失效模式不只作用于「拆完即停」。** 2026-12-09 一轮里，agent 在设计问答收敛后未等 `/to-spec`
自行建了 8 个 issue（#723–#730），用户叫停并要求走真技能。此后 spec 发布、拆票两步都是用户敲
斜杠驱动的，未再越界。所以这里要说准：**已有的通则（「用户没敲就停下来问」）覆盖全部边界，
缺的不是覆盖面，而是「边界在哪」的具名**——通则没告诉 agent「设计问答算不算收敛了」，
那个判断留在空白里，就漏了一次。

外加一个结构性弱点：停点规则原本只是 `AGENTS.md` 里的一句话，
preflight（步数见 `./scripts/preflight.sh --help`，本处不写死以免漂移）没有一步检查流程顺序，于是「先实现后补文档」在机器眼里与
「按流程开发」完全同形。

## 为什么没有机器守卫（#535 实测）

曾经写过一个 `check_flow.py`（已删除）在 pre-push 上判定「改了实现类文件却没有该票的 spec/ADR 证据」。
两轮审查后**撤回**，原因是实测数据：

- 对 `main` 最近 150 提交复算：改到实现类文件的票 38 张，按该判据**只放行 8 张（21%）**，
  **误拦 30 张**。全仓 `git log --grep='\[spec\]'` 命中 **0** 条——「commit 带 `[spec]`」
  不是本仓习惯。
- 根因：本仓的 spec 在 **GitHub issue** 里，而 pre-push 是**离线**的。本地只剩 ADR
  （只覆盖有架构决策的票）与 commit 标记（未使用），两者都不是 spec 的代理。
- 后果推演：79% 的误拦会把 `DZ_ALLOW_FLOW=1` 逼成日常用法，守卫随之失效
  （`review_marker.py` 文件头记过同类教训：「假告警最终会让信号失效」）。

**所以这条规则没有机器兜底，只能靠 agent 守上面那个停点。** 若将来要重做，正确方向是
让检查能拿到 issue 状态（联 `gh`，像 `check_ledger.py` 那样只在人工时机跑，而非接 pre-push）。

## 备选入口

`diagnosing-bugs`（疑难 bug）｜`research`（后台调研成文）｜`prototype`（设计探查，经 `handoff` 双向桥接）｜`triage`（外部 issue 分诊）｜`improve-codebase-architecture`（代码库健康巡检：扫 deepening 候选 → 出 HTML 报告 → 选定后进 `grilling`）。**没有新业务要开发、只想让代码库让 agent 更好操作时走这条**，它是主线之外的 upkeep 路径，不产出 spec 也不产出票。

## 维护节奏

技能用 `npx skills@latest update` 更新（新增技能需重跑 `add`）；opencode 版本对比 [changelog](https://opencode.ai/changelog)；`doctor` 子代理体检；clang-format / conan 为固定版本，本地与 CI 保持一致（升级时同一次提交改两边）。

**技能版本是隐式依赖**：`docs/agents/` 下 `issue-tracker.md` / `triage-labels.md` / `domain.md` 是 `/setup-matt-pocock-skills` 输出的**派生文档**，技能升级后要按上游模板的 delta 手工补，**不要重跑那个技能**（它会拿几百行的 seed 模板覆盖本仓已定制的长篇——`ticket-closeout.md` 54 KB、`issue-tracker.md` 7 KB；它是"从零配置"入口，不是"升级同步"入口）。

升级后核对步骤：

1. `npx skills@latest update` → 记下新 `ref` 与 `commit`（`~/.agents/.skill-lock.json`）；
2. 拉上游同版本 tag 的 `skills/engineering/setup-matt-pocock-skills/` 目录，与本仓三份派生文档逐节比对；
3. 只把**行为口径变化**（命令、判据、模板结构）抄进本仓文档，措辞/示例不抄；
4. 记住本仓的派生文档常**领先于**上游模板：`ticket-closeout.md` / `verifier-prompt.md` 的规则大多来自本仓实测复盘（#265/#289/#309/#424/#465 等），上游没有。冲突时以本仓实测为准，把上游 delta 里确实更优的部分吸收进来。

版本锚（升级时更新此处）：**当前 `mattpocock/skills` v1.3.2，commit `d1478fc`，27 个技能**。
