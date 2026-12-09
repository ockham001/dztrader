# 标准开发循环（mattpocock 技能链路）

`AGENTS.md` §五「标准开发循环」指向本文件。这里放**全序列**；`AGENTS.md` 只保留一条必须当场判断的点（`to-tickets` 停点）和机器守卫指针——「为什么停点会被跳过」以及 #535 撤回机器守卫的机制全在本文件。

主循环跑在既有硬门禁之上，按改动规模可裁剪。

## 七步

1. **设计定稿** —— `grill-with-docs`：问到无分歧；术语入 `GLOSSARY.md`、决策入 `docs/adr/`（当场）。大而模糊的探索用 `wayfinder` 建决策地图，收敛后并回 `to-spec`。

2. **立 spec** —— `to-spec` 写 GitHub Issue。涉及帧契约的 spec 必须先列契约影响面（哪份契约、哪些帧号），先改契约再改代码；满足 ADR 触发条件的在 spec 注明。

3. **拆票** —— `to-tickets`：tracer-bullet 子 issue + 原生阻塞边。**拆完即停**：本会话到此为止，不要接着实现。逐票的实现各自开新会话跑 `implement`——理由见下面「上下文纪律」。

4. **实现** —— `implement` 单票（默认）或 `implement-spec` 大特性（worktree 内先跑 `setup`）；提交 review 前按 [review-checklist](review-checklist.md) §2 自搜高频 finding。

5. **审查** —— `code-review`：从固定点起，双轴（仓库规范 / spec 一致性），**按宿主派**：opencode 用 `spawn_teammate`（那里 `subagent` 的 id 不可寻址、报告易整份丢失）；DSH 用 `subagent`，靠 `wait_agent` 阻塞或等 `subagent-settled` 通知，报告正常到达（#411–#416 六票实测）。冻结纪律见 [ticket-closeout](ticket-closeout.md) §1 第 3–4 条；**verifier prompt 模板与派发前 checklist 在 [verifier-prompt](verifier-prompt.md)（派 verifier 前先读，别照全局技能的通用提示临场写）**。一轮多票、Lead 只编排的分层与「单票负责人」派发模板见 [orchestration](orchestration.md)。

6. **收尾** —— 动契约或有决策：契约、docs 地图、ADR 随同提交（`general.md` §11.3 checklist）；等 CI 绿；波末 `retro`。每票的冻结审查→门禁→**收尾（唯一入口 `./scripts/closeout.sh <issue>`：台账 → 验证标记 → push → PR → auto-merge）**→关 issue 见 [ticket-closeout](ticket-closeout.md)。

7. **交接** —— `handoff` 文档写 `.cache/handoff/`（DSH 沙箱 `/tmp` 每次 bash 调用隔离、不可跨会话）。环境断言（二进制新旧、端口、进程、配置位置）必须带取证（命令 / mtime / hash），下游会话据此前先复核。

## 上下文纪律

- 步骤 1–3 保持同一未打断窗口
- 每张票 `implement` 换新上下文
- `retro` 在被复盘会话内、clear 之前跑

## 为什么「拆完即停」会被跳过（#535 复盘）

主循环里五个技能的 `SKILL.md` 都带 `disable-model-invocation: true`：
`grill-with-docs` / `to-spec` / `to-tickets` / `implement` / `retro`。

这意味着**只有用户敲斜杠命令才会加载这些技能**，agent 无法用 `skill` 工具调用它们
（报 `not available for model invocation`）。当用户没敲命令、而 agent 又要"走流程"时，
它面前只有两条路：

1. **停下来告诉用户该敲哪个命令**（正确，但需要 agent 意识到自己不该继续）；
2. **照着 read 出来的 `SKILL.md` 手工硬做**（2026-11-28 #534 就是这样——设计、spec、
   直接改 CSS 全在同一会话里完成，`to-tickets` 那步的「停」被跨过去了）。

外加一个结构性弱点：`to-tickets` 的「拆完即停」原本只是 `AGENTS.md` 里的一句话，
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
