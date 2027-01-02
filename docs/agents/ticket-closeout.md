# 每票收尾（Ticket Close-out）

> 用途：`/implement #N` 实现完成后的**唯一收尾流程**。人工 prompt 只说 `/implement #N` + "收尾见 docs/agents/ticket-closeout.md"，不再粘贴 6 步模板。**PR 类票收尾动作的唯一入口是 `./scripts/closeout.sh <issue>`（#617）**——本文说明它的前置、失败处置与关票细节；不要手工串 push → PR → merge。spec 母票不以 PR 落地，按 §6「spec 母票收口」手工收口，不走本入口。
> 配套：[development-checklist.md](../development-checklist.md) C 段（门禁权威来源）、[review-checklist.md](review-checklist.md)（审查清单：AC 逐条 + 高频 finding）、[issue-tracker.md](issue-tracker.md)（issue 操作）、`code-review` / `pr` 技能。

---

## 开工前置（实现前）

1. **票级台账先看一眼**（#617）：`python3 scripts/check_ledger.py --issue <n>`（R4 拍板记录 + R6 未勾 AC）。开票已由 `scripts/issue-create.sh` 强制正文带非空 `## 拍板记录` + AC；若这张票仍缺（历史票 / 手工建的票），按下面处理，**不要拖到收尾**：
   - 缺 `## 拍板记录` 或没有机器可读的 `- **合并授权**：auto|manual`（spec 母票无 PR 落地写 `- **合并授权**：不需要（母票无 PR，不以合并落地）`，解析为 `not_required`，见 §6）→ **开工前问一次**（用户刚发 `/implement #NNN`，在线概率最高），或请用户/自己补写该段；
   - **禁止拖到 PR 创建后再问**——#574–#588 波夜间四票的 ask 合计 45.7 ks = 74% 墙钟，全是「PR 建好了才问合并授权」（#617 复盘）。缺段时 `closeout.sh` 会在第 1 步机器拒绝（exit 1），并把补救文案打出来。
2. **对照全部前置票的实际交付**（读前置票 issue 的关闭评论 / 对应 commit），把本票 AC 中**已交付 / 已变更**的项以 **issue 评论**记录（**不删除原文 AC**），实现只做剩余部分。判据：本票 AC 不再重复交付前置票已完成项，后续会话无需逐条比对（反例：**#245** 的 AC 已被 **#244** commit `3d4dd80` 全部交付，issue 却无记录，后续会话重复比对）。

## 0. 确定同步点（不要留占位）

收尾前先看本票实际改了哪些路径，按下表机械推导要同步的文档；涉及帧/WS/REST 的**先改契约再改代码**（[general.md](../frame_contracts/general.md) §11.3）：

| 改动路径 | 必须同步 |
|---|---|
| `docs/frame_contracts/*.md` | 契约本身 + platform 头文件 + 帧号登记 + dzweb 领域服务 + 前端 + 测试（general §11.3 六项） |
| `docs/components/<topic>.md` | 组件文档与代码/契约一致 |
| 改进程状态机/失败语义/生命周期/线程模型 | `docs/components/<进程>.md` 同步（进程内行为以组件文档为准；契约只承载跨进程可观察语义） |
| 新增/改动公开行为 | `README.md`、`docs/README.md` 地图（按需） |
| 新术语 / 新决策 | `GLOSSARY.md` / `docs/adr/NNNN-*.md`（ADR 触发条件见 AGENTS §三） |
| 空实现 / 已知限制 | issue 正文或组件文档显式标注，**后续票范围必须引用票号；不跟踪的写明不跟踪理由**；不留在代码注释里 |

## 1. 冻结提交与审查

**审查对象是 commit，不是活动工作区。**

1. `git add <本票路径>`（显式路径，禁止 `git add -A`）→ `git commit`（WIP 提交也可）→ **`git status` 必须干净**，并把 `git rev-parse --short HEAD` 写进 verifier prompt。
2. `/code-review since <base>`，即审 `git diff <base>...HEAD`。
3. **冻结纪律**：从 spawn verifier 到最后一个 verifier 返回，**不改任何文件、不 amend、不 push**。审查期间继续改代码会让 findings 对旧 commit 作废，整轮白跑（本波 #93：HEAD 在审查中前移 4 次，审阅者只能对旧 commit 出结论并重跑；#164 的 Standards verifier 自己声明「working tree moved during review」，findings 只能对旧快照负责）。
4. **verifier 按宿主派（#424 AC6）**：`code-review` 技能写的是「并行 sub-agent」，两种宿主各有正确形态——**opencode** 用 `spawn_teammate`：那里 `subagent` 的 id **不可寻址**（`send_message` 报 `TEAM_MEMBER_NOT_FOUND`、`wait_agent` 报 `no-active-peer`），跑完报告也容易整份丢失（#165 两个 review 轴的结果全丢，只能重派一轮；本波四张票共 15 次此类失败）；**DSH** 用 `subagent`，`wait_agent` 阻塞或等 `subagent-settled` 通知，#411–#416 六票实测报告正常到达（同一票的两个轴并行派也正常）。两种宿主都是**两条到齐再动代码**。**DSH 上不要用 `subagent_fork` 派 verifier**：fork 会把主会话上下文整份种进子会话，恰好毁掉 verifier 存在的理由（干净上下文、只对 diff 负责）；v1.3.2 起上游 8 个派子代理的技能都写明了「fresh context window, not a fork」。
5. **verifier prompt 必含硬要素（按模板取骨架，步骤可按票裁剪）**：**成本封套与 prompt 骨架见 [verifier-prompt.md](verifier-prompt.md)**（Standards / Spec / 只读验证三个可复制块 + 为什么必须写步骤序；硬要素清单见 [orchestration.md](orchestration.md) §4）。带齐固定点与 `HEAD`、`git diff <base>...HEAD` 命令、上一轮 findings（贴全，避免重复审查与相反结论）、只读约束、工具路由与 interim 收件人完整名——模板步骤可按票裁剪，但硬要素不能丢；只写「预算 ≤N 分钟」而没有步骤序是已知失效形态（#216 首轮两个 verifier 19.4 / 14.4 min 零产出；换步骤序后 4.8 / 0.7 min 交付）。
6. **一个会话总共只能派 8 个 teammate**（`spawn_teammate` 第 9 个报 `Team member limit 8 reached`，本宿主硬上限）。**这是会话生命周期内的累计上限，不是并发上限**：成员跑完变成 `inactive` 后**仍占着名额**，`interrupt_agent` 也不释放，且没有工具能把成员移出花名册——#233 派满 8 个后第 9 个被拒；#237 同样（8 个历史成员全 inactive，第 9 个仍被拒）。**所以名额是稀缺资源，派之前先规划**：一次审查只派必要的那几个（Standards + Spec，验证轮能复用上下文就不新开轴）；机械工单（如 #233 的 97 条 lint）别按文件数拆——按文件群拆到 3–5 个就给验证轮留够余量。名额耗尽后只能 Lead 自己代轴（见 §1 第 10 条的 failed 恢复协议第 ③ 步）。

7. **票内多 teammate 并行必须划写作用域**：AGENTS 的「一票一 worktree」只覆盖**跨票**。票内并行时，同仓多成员同时改同一批文件会互相踩——#206/#233 共 7 次 `file changed since it was read`（`Modal.vue` / `useFocusTrap.ts` / `App.vue` 被多个成员碰过）。规则：**一个成员一个文件集，共享文件归 Lead**；用 `team_task_create` 的 `write_scopes` 字段登记该成员要改的路径前缀，派活时写进 prompt。审阅/验证类成员只读，不占作用域。**注意 `write_scopes` 是建议性声明、不是互斥锁**——它不会阻止两个成员写同一文件，纪律靠 prompt 与分工，不靠工具强制。**分工表（成员 / 写作用域 / 依赖 / 验收映射）必须先在 issue 评论落盘再 spawn 成员**——`.cache/handoff/` 可随时删除，不作为唯一载体；本仓以 issue 为唯一记忆。分工表与 `team_task_create` 的 `write_scopes` 登记同步维护，别只留在会话或 handoff 文档里。**team_task 全生命周期（#914 / #919）**：并行写者**派发前**先 `team_task_create`（`write_scopes` 填该成员的路径前缀，`subject` / `description` 写明票号与范围），拿到 task id 再 spawn（task id 写进派发 prompt）；成员开工时 `claim` 该 task。**成员（owner）完成或失败时，由成员自己 `team_task_update` 收尾名下任务**：成功标 `completed`（`action: complete`）；失败 / 取消的及时 `action: delete`（或 `release` 后再删），并在 issue 评论或报告写明原因，不留悬空任务——该动作写进实现类 L2 prompt 的交付动作（[verifier-prompt.md](verifier-prompt.md) §4、[orchestration.md](orchestration.md) §4）。**权限事实：`team_task_update` 只允许该 task 的 owner 或 Team Lead（本树即 root `lead`）**；L1 对成员名下的 task 既不是 owner 也不是 Team Lead，**不能代成员改**（#915 L1 对 owner=`ticket-915/impl-glossary` 的 `task-3` 调 `complete` 被拒 `task mutation requires its owner or Team Lead`；#908 对未认领的 `task-5` 调 set_dependencies 同样被拒）。成员已 `inactive` 或忘了标时，L1 用 `send_message` 唤醒该成员（完整名 `ticket-<n>/<name>`）让其补标，不要自己硬调。**L1 只收尾自己认领的任务**：L1 自身名下任务在跑 `closeout.sh` **之前**自行 `complete`；单会话直接实现时当班会话同理。**`team_task_list` 检查发生在 `closeout.sh` 之前**：L1 跑一次 `team_task_list`，确认本票没有仍为 `pending` / `in_progress` 的任务；发现本票遗留先催成员补标，**不带进 closeout**（#915 03:32:37 跑 closeout 时 `task-3` 仍 `in_progress`、03:39:24 才 list；#908 04:59:25 跑 closeout 时 L1 自己的 `task-6` 仍 `in_progress`、05:27:06 才 list/complete——两次都晚于 closeout）。板上属于其他票的遗留项不要代删，记进报告，由 Lead 在波末按 [orchestration.md](orchestration.md) §6 清理或写明保留理由（反例：#906 两个并行 implementer 0 次登记；#907 的 `task-1` / `task-2` 在两个 L2 完成、票 CLOSED 后仍留 pending）。

8. 轮次口径：**1 轮 = 1 次修复 + 1 个 verifier**；最多 3 轮修复。第 3 轮仍有 blocking → 修完后必须再跑 **1 轮只读验证**（不算第 4 轮修复），并把结论写进报告。禁止用改写 prompt 重跑 verifier 来"刷新"结论。**只修 NON-BLOCKING 的轮次不重开验证**，见第 13 条。验证轮用**一个** verifier 覆盖两轴 findings、交付时写两个 marker（模板见 [verifier-prompt.md](verifier-prompt.md) §3）——不要按轴派两个：#496 为一个修复 commit 派了 3 个验证成员（其中 2 个 failed），#497 单验证器 1.4min 完成。
9. **等 verifier 不要 `sleep` 轮询**（AGENTS §五「等 CI 只允许 wait-ci.sh」同一口径：等待用后台作业 / `wait_agent`，不要 sleep 轮询）：`spawn_teammate` 的成员用 `wait_agent` 真正阻塞；派 `subagent` 时结果以 `subagent-settled` 通知到达。等待窗口做**不写文件**的工作（读 diff/契约、拟关闭评论与报告、跑幂等 `preflight --c-only`）。反例：#77/#78/#81 因 sleep 等 verifier 累计 ≈3.9h。**Lead 侧动作点**：verifier **无进展**（长时间既无工具调用、也无进度 interim）时主动 `send_message` 一条进度询问「**先发结论**（哪怕只发已完成部分），现在到哪一步了」，不要让审查无上限拖住关键路径——#253 两轴跑了 38.7min / 45.3min，T+26 / T+44min 一催，**1.5min 内即交付**，说明卡住多半是缺一个交付信号而不是缺时间。**不要以时长或工具调用数为触发条件**（#309 AC2 已删掉时间盒：107 个历史子会话实测首轮 median 0.42×N、超支 9%、nudge 命中率 3%，时间盒既拦不住长尾又让 verifier 提前分心）。
10. **verifier / 实现 teammate `failed` ≠ 无产出**（#289 AC8）：`failed` 只表示该 turn 异常退出、没有报告，**不代表它没写文件**。恢复顺序：① 先查产出——`git status --porcelain`（它可能已落盘部分改动）、`team_task_list`（共享任务状态与 `write_scopes`）、其 session 日志（`~/.dsh/sessions/`，见 [retro-evidence.md](retro-evidence.md)）；② 成员仍可寻址（`list_agents` 里 `inactive` 而非名额释放）时用 `send_message` **续跑**，prompt 里写「上一步无产出/部分产出 + 先落最小骨架」——不要重派新成员（名额是稀缺资源，见第 6 条）；③ 原 prompt 重跑一次；④ 仍失败 → 改用 `spawn_teammate` 派 verifier（Team 成员可 `wait_agent` 真正阻塞）；⑤ 仍不可用 → **人工代轴**逐条核对（机器门禁须已全绿），并在报告写明"verifier failed N 次、人工代轴"。#123 两个审查线程丢失、用户被迫介入、Lead 人工补轴即反例；禁止改写 prompt 反复重跑刷结论。**实现类成员的 prompt 必须带「T+15min 先落最小骨架」**（#253 recon 37–39min 才写第一行，模板见 [verifier-prompt.md](verifier-prompt.md) §4）。
11. **review 全部收敛（含最后一轮只读验证）后才进入 §4 push**；push 之后只允许修 CI 红。只读验证轮提出的 finding 必须**并入同一个 commit** 再推——先推再验会让验证轮 findings 又产生新 commit，上一轮 CI 作废重跑（旧守卫下第二次 push 还会被「CI 在跑」拒绝、白等一轮；#248 实测 986s；新口径见 §4）。**#252 实测（规则存在 ≠ 动作点看得见）**：23:15 建 PR 起 CI → 23:23:08 修复 commit → 23:23:30 push 被旧 run 拒绝 → 等旧 CI 1431s（到 23:47:57）→ 23:48:07 才推上去 → 新 run 31m42s → 00:20:44 才等到结果，**一次修复被放大成两个串行 CI 周期（≈56min）**，并在 00:20:28 触发用户 abort turn。因此 §4 把「最后一轮只读验证已返回且无 BLOCKING」写成 push / 建 PR 的**动作点前置条件**；只读验证轮模板见 [verifier-prompt.md](verifier-prompt.md) §3（模板返回后才允许进入 §4）。
12. 并行波（同一时间多个 ticket）必须一票一 worktree（AGENTS §五）；共享工作区只留单线。
13. **审查配比：`docs/`-only 的小票不该派满员额**（#316 AC1）。本波 #303 的 diff 是 **+74/−7（81 行，纯 `docs/`）**，按 [verifier-prompt.md](verifier-prompt.md) 的档位表是 **small = 单块单轴**，却派了 **5 个 `spawn_teammate`**，review 阶段占 **8,865s = 该票 turn 的 59%**（Lead 侧 `wait_agent` 17 次共 5,016s），结论是 **0 BLOCKING / 4 条 NON-BLOCKING**。结构性放大器：每多一个修复 commit，两个 marker 的 sha 就被打旧，`scripts/push-ticket.sh`（`--strict --expect-axis standards --expect-axis spec`，要求标记**停在 HEAD**）随即拒绝推送 → **修一次就必须再验一次**，81 行文档票被动跑成 5 个 teammate（该会话已用掉 8 个额度中的 5 个）。三条规则：
    - **`docs/`-only 且 `git diff --stat <base>...HEAD` 总增删 < 200 行 → 至多 2 个 teammate**（Standards + Spec 各一个），**不再按文件群拆分**；large 档的拆块规则（[verifier-prompt.md](verifier-prompt.md) 档位表）只对含代码/契约/前端的改动生效。
    - **只修 NON-BLOCKING 时由 Lead 自查，不派新 teammate**：Lead 自己跑 `git diff <fixbase>..HEAD` 逐条核对，然后**自己**执行 `python3 scripts/review_marker.py write <issue> <axis>`（标记的语义本就是「验证停在哪个 sha」，Lead 自查同样算一次验证，`push-ticket.sh` 只看标记、不看谁写的）。只有修了 **BLOCKING** 才派新 teammate（那是改结论，需要独立轴）。
    - **写文档类交付物不派 teammate**：Lead 已有取证时自己写一次；确需分工时要求 teammate 直接 `gh issue comment` 落 issue，**不要把文件写进 `.cache/handoff` 再被 Lead 重写一遍**（第 7 条已写明 `.cache/handoff/` 不作为唯一载体；#303 的 `spec-auditor` 交 141 行清单、Lead 整份重写为 188 行，该段墙钟归零）。
14. **NON-BLOCKING 与「修复-验证」放大链**（#316 AC1 的结构性部分）：`push-ticket.sh` 要求两个轴的 marker 停在 HEAD，所以**任何**新增 commit 都会让上一轮标记失效。因此把 NON-BLOCKING 修复合进**下一次本来就要产生的 commit**（例如 CI 红修复），或按第 13 条由 Lead 自查后重写标记；**不要**为 1–2 条措辞 finding 单独产生一个 commit + 一轮验证。
15. **验证标记在最终 HEAD 统一由 closeout 写**（#617）：最后一轮只读验证收敛、且**所有修复 commit 都已提交**后，收尾时用 `./scripts/closeout.sh <n> --review-axes standards,spec` —— 脚本在**当前 HEAD** 落 `.cache/review/<issue>-<axis>.done`，然后 `push-ticket.sh` 在推送前严格校验双轴标记停在 HEAD。这取代了各会话手工 `review_marker.py write`（#580 需 Re-mark at final HEAD、#586/#587 审查对象与最终提交不同树，都是冻结时机不一致的形态）。**只修 NON-BLOCKING 时**仍是 Lead 自查后写标记（第 13 条）；`--review-axes` 是对「最终 HEAD 已收敛」的显式断言，不要在验证未收敛时用它绕过守卫。
16. **push 前按 review 报告的 blocking 文件清单逐条核对**（#633 C4，动作级）：收敛轮修完 review findings 后、进入 §4 push 之前，拿 review 报告里每条 blocking/NON-BLOCKING 的**文件路径**，逐个跑
    ```bash
    git diff <base>..HEAD -- <file1> <file2> ...
    ```
    确认报告点名的每一处都真的改了（不是 `python str.replace` 静默 no-op）。#627 实测代价：TearDown 两处定点修复因 clang-format 已把函数折成单行而 `old` 未命中、且无 assert → 静默 no-op → 交付一轮假修复 → Windows CI 红 14 用例 + 一轮排障 + 一轮 CI。定点修复本身请用 `edit` 工具（失配会报错），批量替换必须逐条 `assert old in s`（AGENTS §五.4 的动作级一条）。

## 2. 门禁（全绿才算完）

```bash
./scripts/gate.sh closing  # 代码票整轮收尾（build → test → preflight，首败即停）
# 纯文档/脚本票仍：./scripts/gate.sh preflight --c-only
```

**`closing` 只用于代码票的最终 HEAD**：依次整轮 build → test → preflight，首败即停并原样返回该失败命令的真实退出码；每步各写一份 `<cmd>-<ts8>-<ts6>-<pid>.log` 与分命令槽（verdict 行沿用 `gate: OK/FAILED <cmd>`）。它不接受 `--target` / `--test-name` / `--only` / `--from` / `--config` 等参数（传了 exit 2 并提示用对应分命令），只接受 `--tail N`（透传给三步）；首败后未跑步骤按当前 HEAD/tree 写 `rc=1`，使 `gate_status.py check` 在该 HEAD 拒绝（不是只警告）。内循环仍用分命令的局部参数（`build --target` / `test --test-name` / `preflight --only`）且不落槽。

`gate.sh` 是 agent 侧的统一入口：同一 build tree 用 `flock` 串行（并行子代理不会互相踩 ninja）、自动导出 ccache 环境、输出落 `.cache/gate/`、返回**真实退出码**。人工可直接跑 `build.sh` / `test.sh` / `preflight.sh` 等价命令。**要短输出用 `./scripts/gate.sh build|test|preflight|closing --tail N`**（成功留 N 行、失败留 max(N,30) 行）。给门禁命令接 `| tail` / `| head` 只会丢退出码（#75 的 wait-ci 超时、#81 的 ninja 失败曾因此被记成假绿），但 `gate.sh` 的 verdict 行固定打在输出**末尾**、结果同时原子写入分命令槽 `.cache/gate/last-status-<cmd>`（`build` / `test` / `preflight` / `ledger`，`#316 AC2`；兼容视图 `last-status` = 最近一次任意门禁），所以**结论仍可见**：判绿看 `gate: OK` 行或对应槽位，不要只看 shell 退出码（#249–#251 实测 83 次接管道、0 次假绿）。输出长度来自失败摘录 max(N,30)，与是否接管道无关——**不要**靠调小 `--tail` 默认值解决长度问题。**`wait-ci.sh` 例外**：它本就静默、退出码就是 CI 结论、没有 verdict 行兜底，别接管道。

> **`gh pr checks` 是缓存视图，GitHub API 才是权威口径**：`gh pr checks` / `wait-ci.sh --pr` 是客户端聚合视图，合并前后的短时间内可能显示 `pending` 而实际早已完成，或者刚 push 完还显示**上一个 commit** 的旧 checks。实测两次：**#396 的 `wait-ci.sh` 空等满 3600s 超时**（期间 CI 早已全绿）、**#397 再现同一现象**。**刚 push 完用 `wait-ci.sh --pr <PR#> --new-run`**（按 PR head commit 取 ci.yml run，绕过 checks 缓存）；**等待超时或显示与预期不符时用 API 核实**：
> ```bash
> gh api repos/<owner>/<repo>/commits/<sha>/check-runs \
>   --jq '.check_runs[] | "\(.name): \(.conclusion)"'
> ```
> 判定合并前条件时以它为准（配合 `gh pr view <PR#> --json mergeable,mergeStateStatus`）——**不要**因为 `gh pr checks` 显示 pending 就重复等或误判 CI 红。

票内并行期间只跑定向作业即可（不必每轮全量，收尾仍须跑上面的全量门禁）：

```bash
./scripts/gate.sh build --tail 5 --target <target>
./scripts/gate.sh test --tail 8 --test-name <regex>
```

单个/若干 TU 的只读语法检查用 `python3 scripts/check_syntax.py <files>`（支持仓库相对路径与裸文件名，复用 `compile_commands.json` 的真实编译参数；用法与退出码见脚本头注释）——**不是门禁步骤、不替代 build/test/preflight**，放行证据仍只认整轮门禁。

`gate.sh` 只解析自己的 `--tail N`，其余参数原样透传：`build.sh` 支持 `-t|--target`（→ `cmake --build --target`）、`test.sh` 支持 `-t|--test-name <regex>`（→ `ctest -R`）与 `--list`（→ `ctest -N`，只读列出用例名，不取构建锁）。**票内并行期间用 `--target` / `--test-name` 迭代；所有写作用域完成后才跑全量 build/test**——build 树中间态（他人在途文件未收敛）下的全量构建会因别人的半成品而红，纯浪费（#243/#244/#245 门禁墙钟 13–23 min，其中多轮全量 build 落在写作用域未完成期间）。`--target` / `--test-name` 都**可重复**，重复值累积后一次透传（#281；修复前是覆盖式赋值，只留最后一个且退出码 0，造成门禁假绿）。**唯一例外是 `--list`**：它直通 `ctest -N`，不落 gate 日志、不写 `last-status`（它不是门禁判定）。

**局部 build/test 不构成放行证据（#712）**：凡是把验证面缩小、或一步不跑的参数，都**不写**分命令槽（`.cache/gate/last-status-<cmd>`）与兼容视图 `last-status`，并打一行 `gate record NOT recorded` 说明：

- `build --target` / `-t`（只编若干 target）；
- `test --test-name` / `-t`、`--test-dir` / `-d`、`--exclude` / `-x`、`--list`（只跑/只列一部分用例）、`--label slow|perf`（只跑穷举/基准档，`--label fast` 等于默认整轮，仍落槽）；
- `build --help` / `test --help`（一步检查都不跑，落槽等于凭空写绿记录）。

查阅/报错类调用不在上述清单内：参数写错（`--bogus`、`--label bogus` 等）仍按基线写一条真实 rc 的红记录。这是 **fail-safe** 方向（阻断推送，不授权推送），代价是修好参数后重跑一次整轮；gate.sh 不去区分「用法错误」与「验证失败」，因为两个叶子脚本对参数错误的退出码并不统一（未知选项 rc=2、非法 `--label`/`--config` rc=1）。

原因与 preflight `--only` 同源：pre-push 的 `gate_status.py` 按票型把 `build` / `test` 槽当作代码票的放行依据，让局部运行落槽就等于「一条过滤用例的绿授权全量推送」——实测形态有两种：全量 test 红（flaky）后一条 `ctest -R` 会覆盖红记录解除阻断；从未跑全量的票也会凭空拿到 rc=0 记录（「缺记录只警告」变「有记录且绿」）。**推送前必须跑无局部参数的整轮**——局部运行只是内循环。

定向迭代的两个高频踩坑（#249–#251 合计浪费 10 次 gate 调用）：

- **`--test-name` 的 regex 匹配 `<Fixture>.<Case>`（gtest 用例全名），不是源文件名**：`--test-name td_config_test` 匹配不到任何用例，`ctest -R` 零匹配退出码 **8**（`No tests were found!!!`）——那**不是**测试失败，与「用例红了」要分开判断。查用例名用 `./scripts/gate.sh test --list`（直通 `ctest -N`，一行一个用例名，一次调用查全量）。
- **`--target` 的命名规则 = 模块前缀 + 测试源文件名去 `.cpp`（保留 `_test`），但前缀不统一为 `dz<mod>_`——唯一真相源是各 `CMakeLists.txt` 里 `dz_add_test(<target> ...)` 的实参**（`git grep -n 'dz_add_test' -- '*CMakeLists.txt'`）：
  - `apps/webui/tests/<name>.cpp` → `dzweb_<name>`、`apps/dp/tests/<name>.cpp` → `dzdp_gm_<name>`、`apps/master/tests/<name>.cpp` → `dztraderd_<name>`、`apps/sysmon/tests/<name>.cpp` → `dzsysmon_<name>`；
  - `apps/ctp/tests/md_*_test.cpp`（含 `auto_sched_test` / `frame_types_test`）→ `dzmd_ctp_<name>`、`td_*_test.cpp` → `dztd_ctp_<name>`、`live_frame_build_test.cpp` 是显式目标 `dzctp_td_live_frame_build_test`；
  - `libs/core` → `dzcore_`、`libs/dbschema` → `dzdbschema_`、`libs/log` → `dzlog_`、`libs/marketstore` → `dzmarketstore_`、`libs/platform` → `dzplatform_`、`libs/process` → `dzprocess_`、`libs/shm` → `dzshm_`、`libs/sysmonstore` → `dzsysmonstore_`、`libs/tdstore` → `dztdstore_`（`libs/<mod>/tests/<name>.cpp` → `dz<mod>_<name>` 只对这批模块成立）；
  - `libs/strategy_api/tests/<name>.cpp` → `dztrader_sdk_<name>`（前缀取库产物名 `dztrader_sdk`，不是目录名；#934 按旧规则猜目录名前缀报 unknown target，实际带 `dztrader_sdk_` 前缀才可编）；`libs/strategy_api/src/db/tests/<name>.cpp` → `dzsdkdb_<name>`；
  - 例外：`apps/master/tests/smoke/smoke_test.cpp` → `dz_smoke_test`、`strategies/demo/tests/stg_demo_test.cpp` → `stg_demo_test`（#251 曾按源文件名猜 target、连错 3 次：前缀不是 `dztd_` 而是 `dztd_ctp_`）。

`./scripts/preflight.sh` 的**检查清单只有一个真相源：脚本自身的 `run_step` 行**（`./scripts/preflight.sh --help` 直接打印全部步骤名与数量；#289 AC7——此前 AGENTS / 本文 / development-checklist 三处手抄，`AGENTS.md` 漏了「gtest 发现超时」让 #284 终轮验证判 FAIL，白跑 229s + 作废 150s 机时）。每项检查的细节（为什么需要 / 规则 / `--selftest`）写在各检查脚本的文件头。任一项红就停，**先修红，不叠加新改动**。CI linux job 复用同一脚本的 C 段（`--c-only`）。

> **整轮门禁只在最终 HEAD 跑一次（#711）。** `./scripts/gate.sh closing`（build → test → preflight）是「一件交付物的最终体检」，**不是每轮内循环的一部分**：审查前的整轮会被审查修复提交取代，那部分算力直接作废。2026-12-09 串行六票复盘实测——整轮门禁链 3,423s 里 **1,208s（≈587s 墙钟）被作废**，3/6 票在审查前跑整轮后被修复提交取代（#698 506.8s、#700 492.2s、#697 208.8s）。**这些数字的取证口径与原始日志见 `.cache/retro/mine-a-economy.md` §9**（`.cache/` 是 gitignore 的本机证据目录，故此处只引用结论；数字本身可用各票的 `.cache/gate/` 日志复算）。正确节奏是：**最后一轮审查收敛、所有修复 commit 都已提交之后**，在最终 HEAD 上跑一次整轮。审查冻结期间（§1 第 3 条）只跑 `preflight --only` 快检：
>
> ```bash
> ./scripts/gate.sh preflight --tail 8 \
>     --only "include hygiene" --only "clang-format" --only "log format"
> ```
>
> 三步合计 ≈25s（含 include hygiene 的编译器自证 17–20s；实测口径：Linux x86_64 / g++-13 / Release 编译库 / 1,192 条编译命令 / `preflight --only` 墙钟），且**不写放行槽位**（局部运行不构成推送证据，见「门禁结果可追溯」）。#698 那次的教训是具体的：17 次 `preflight --only` 本轮共 159.7s（同上取证口径）但一次没跑，于是 3 处**本票新增文件**的孤儿 include 拖到收尾才红。
>
> **新增/改 include 后先跑 include hygiene 单步**（`./scripts/gate.sh preflight --only "include hygiene"`，17–20s）。这条是上面那条的定点版：`include hygiene` 是 preflight 里**唯一**会因「本票新增文件里的孤儿 include」而红的步骤，而它是 preflight 的 C 段步骤之一，顺序与数量以 `preflight --help` 现取为准——整轮跑到那里时前面 400s+ 的 build/test 已经白付。#698 的 fix commit `4ab3084e` 只删 3 行，随后整轮重跑 439.8s（同口径）。`.githooks/pre-commit` 已接同一判据的 staged 版（`check_include_hygiene.py --files`，干净 staged 上相对旧 hook 的增量实测 +0.1s 量级、命中孤儿时 +1 次 `-fsyntax-only`），但 hook 是本地护栏、可被 `DZ_SKIP_HOOKS=1` 绕过，**推送前仍以这一步为准**。同型：`docs links` 也已接进 pre-commit（#988）——staged 代码扫描根（`scripts/check_docs_links.py` 的 `SYMBOL_SCAN_ROOTS`/`SYMBOL_SCAN_ROOT_FILES`，含删除代码文件）或文档（`docs/`、根文档与 `.opencode/skills/`）即跑 `scripts/check_docs_links.py`（工作区全仓扫描，纯代码提交实测约 5.5s（不含 clang-format/include hygiene）、目标 <10 秒），删/改符号致文档悬空不再等到收尾 `preflight` 才红；同样可被 `DZ_SKIP_HOOKS=1` 绕过，**推送前仍以 `preflight` 为准**。同型：shared test headers 也已接进 pre-commit（#1147）——staged/deleted 的 `apps/`/`libs/` 下 C/C++ 文件（`.h`/`.hpp`/`.c`/`.cc`/`.cpp`；`git mv` 移出经 `--no-renames` 按删除旧路径触发）或 `docs/unit-test-standard.md` 即跑 `scripts/check_shared_test_headers.py`（工作区全仓扫描；R4 未登记共享头 / R6 全列手抄 INSERT 违规阻断并给修复路径），不再等到收尾 `preflight` 才红；同样可被 `DZ_SKIP_HOOKS=1` 绕过，**推送前仍以 `preflight` 为准**。同型：GLOSSARY avoided terms 也已接进 pre-commit（#1154）——staged/deleted 路径除 `third_party/` 与检查器脚本自身外（即任何会影响 tracked 文本的路径）即跑 `scripts/check_glossary_avoid_terms.py`（工作区全仓扫描；`ENFORCED` / `CODE_PATH_ENFORCED` 词表命中阻断并给修复路径），不再等到收尾 `preflight` 才红；同样可被 `DZ_SKIP_HOOKS=1` 绕过，**推送前仍以 `preflight` 为准**。

> **门禁结果可追溯（#190 / #316 AC2）**：`gate.sh` 的最终 `gate: OK|FAILED` 行固定打在输出**末尾**（`| tail -2` 也可见），每次结果原子写入**分命令槽** `.cache/gate/last-status-<cmd>`（`build` / `test` / `preflight` / `ledger`），并同步写兼容视图 `last-status`（= 最近一次任意门禁，只用于提示）。`.githooks/pre-push` 调 `scripts/gate_status.py check` 按**票型**放行：代码票要求 `build` 与 `test` 都停在当前 HEAD 且 rc=0，纯文档/脚本票要求 `preflight`，**`ledger` 永不参与判定**（旧实现所有子命令写同一个槽且 hook 不看 `cmd`，于是「build 红 → 跑 ledger → 放行」成立，本波 #303 push 后跑 2 次 ledger 实测覆盖掉 preflight 记录）。记录缺失/HEAD 不符只警告；当前 HEAD 上失败才拦截；应急逃生 `DZ_ALLOW_RED_GATE=1`。

> preflight 是**只读**门禁：它不得改动工作区任何受版本控制的文件。新增检查若需要"注入已知错误形态"来自测，必须在临时副本上做（参照 `scripts/check_json_vendor_version.py`），否则一次 Ctrl-C / SIGKILL 就会把工作区留在改坏的状态——而审查冻结窗口恰好禁止这种改动。

## 3. 提交（按路径）

- 只 `git add` 本票路径；`git status` 核对，**严禁捎带另一条线的产物**（本波踩过：提交父节点落在另一条线未 push 的 commit 上）。
- 提交信息中文，前缀 `fix:` / `feat:` / `refactor:` / `docs:` / `test:` / `chore:` / `perf:` / `style:` / `build:` / `ci:`。
- **票号写进作用域**：`fix(#246): ...`，不要 `fix: #246 ...`。后者是 GitHub closing keyword 形态，PR 合并即提前关单、关闭评论被静默丢弃（§6）。`scripts/check_commit_subject.py` 在 pre-commit / CI / preflight 三处强制。
- 契约、组件文档、ADR、GLOSSARY、docs 地图随同提交（第三节收敛规则 5）。

## 4. 推送、PR 与合并（收尾唯一入口 `closeout.sh`）

> **硬前置（#284 AC2）**：最后一轮只读验证已返回且无 BLOCKING（§1 第 11 条），所有修复已提交、`git status` 干净（**无关未跟踪产物按 §7「非本票 / 并发会话未跟踪产物」处置**，不适用 `closeout.sh` 的 "commit your changes first" 提示）。未返回时先 `wait_agent` / 等 `subagent-settled` 通知，**不得先 push / 建 PR 再验**——#252 因此把一次修复放大成两个串行 CI 周期（≈56min，时间线见 §1 第 11 条）。只读验证轮模板见 [verifier-prompt.md](verifier-prompt.md) §3。

```bash
./scripts/closeout.sh <issue> --pr-body-file <body 文件> \
    [--close-comment-file <关闭评论草稿>] [--review-axes standards,spec]
./scripts/closeout.sh <issue> --dry-run --pr-body-file <body 文件>   # 只打印将执行的动作
./scripts/closeout.sh <issue> --no-merge --pr-body-file <body 文件>  # 只建 PR，不 arm auto-merge
```

`closeout.sh` 串行做（任一步失败立即中止、非 0 退出，后续不执行）：

1. **票级台账** `check_ledger.py --issue <n> --strict --closing`（R4 拍板记录三态 / R6 未勾 AC / 收尾期悬空承诺预检 #1054：活跃文档里仍以承诺语气指向本票 #n 的行，如「后续票……已由 #n 落地」——失败打印补救文案并提示提交前改为「已交付 / 现状描述」，**不 push、不建 PR**；不加 `--closing` 的 `--issue <n>` 开工检查不变，仍只做 R4/R6）；
2. **合并授权** `check_ledger.py --issue <n> --authorization` → `auto` / `manual` / `not_required`（`not_required` 是 spec 母票的 `不需要`，**显式拒绝且绝不 arm**，spec 母票不走 `closeout.sh`，见 §6「spec 母票收口」；缺或无法识别即拒绝，补救见 §开工前置）；
3. **前置**：当前分支必须匹配 `^<type>/issue-<n>-<slug>$`、工作区干净（无关未跟踪产物按 §7「非本票 / 并发会话未跟踪产物」处置，不适用 closeout 的 "commit your changes first" 提示）、**PR 标题/正文守卫先跑**（前缀 / 长度按 squash 形态折算后 ≤72、见 §6 / 无 closing keyword；复用已有 PR 时按 gh 上的实际标题同样校验；失败**不 push**）、查已有 PR（可重入）；
4. **验证标记**：`--review-axes` 在最终 HEAD 写两个轴的 marker；不给该参数则要求双轴标记已在 HEAD（§1 第 15 条）；
5. **push**：内部调 `push-ticket.sh <n> -u origin <branch>`（`check-push-scope` → 双轴 marker 严格判定 → `md_lock_marker` → `git push`；逃生口 `DZ_ALLOW_UNREVIEWED_PUSH` / `DZ_ALLOW_MD_LOCK` 仅真故障时用）；
6. **PR + 合并**：已有 PR → 复用编号；否则 `pr-create.sh`（标题/正文守卫）→ 授权 `auto` 且未 `--no-merge` → `gh pr merge <pr> --auto --squash`。

- **auto-merge 是默认形态**（#617）：`- **合并授权**：auto` 的票在 PR 建完后立即 arm，GitHub 在 required check 全绿后自动 squash 合并，人不必守着；`--no-merge` 或 `合并授权：manual` 只建 PR、不 arm。仓库已开 `allow_auto_merge`；未开时 closeout 以 exit 3 给可操作错误（Settings → General → Allow auto-merge），**不静默降级为人工等待**。
- **失败处置按步骤号修，然后原样重跑本命令**（可重入：已有 PR 复用编号、已 arm 跳过、分支无新 commit 跳过 push）。**不要绕过它直接 `git push` / `gh pr create` / `gh pr merge`**——那正是 #297（先 push 后审查）、#495（PR 正文 closing keyword）、#574–#588（收尾无动作入口）的违规形态。**closeout 故障时**才退回单独跑 `push-ticket.sh` / `pr-create.sh`，并在报告里写明原因。
- **PR 正文不得含 closing keyword**（`Closes #N` / `Fixes #N` / `Resolves #N`）：被 GitHub 当 auto-close 解析 → 合并瞬间关票 → 关闭评论被静默丢弃（#246/#260/#313–#315）。正常路径由 closeout 第 3 步拦截；手工预检 `python3 scripts/check_commit_subject.py --pr-body-file <body>`。
- **改 `apps/ctp/md/` 的票先写确认标记**（#480）：AGENTS §一硬门禁 1 的确认必须在动手前完成；用户确认后 `python3 scripts/md_lock_marker.py write <issue>`（`.cache/lock/<issue>-md-lock.done`，gitignore；不判 sha，因为确认通常早于首个 commit）。
- **认证失败时先换通道，绝不往 URL 里塞凭据**（#265 复盘 #246）：SSH agent 会间歇性失效；正确做法走 HTTPS（`setup.sh` 已装 gh credential helper）：`git push https://github.com/<owner>/<repo>.git HEAD:refs/heads/<branch>`。**禁止** `git push https://user:<token>@...`（`-u` 会把 token 连同 upstream 写进 `.git/config`）；若已误写：`git config branch.<branch>.remote origin` 覆盖，再 `grep -rq "$(gh auth token)" .git` 确认无残留。
- **push 分级**（[ADR 0036](../adr/0036-push-authorization-tiered-with-guardrails.md)）：feature 分支 push / PR 创建更新免逐次确认，前置是本票门禁绿 + `check-push-scope` 通过 + 一轮修复一次 push；**手工合并 PR 到 main 仍需确认**（closeout 的自动合并属「开票时预授权」形态，不在此列）；删非本票分支、打 tag 逐次确认；**force push 禁止**（`pre-push` 非快进拦截 + `.opencode` deny）。
- **PR 开完不阻塞等 CI**：转下一票的只读准备（读契约 / 拟关闭评论），CI 结果在自然断点或波末统一用 `./scripts/wait-ci.sh --pr <PR#>`（后台作业）收。**本票合并前必须 CI 绿**，开新波前必须已完成合并（§5）。
- **只想确认 CI 绿、合并另行处理时加 `--no-await-merge`**（#670）：`--pr` 默认行为是「CI 绿后继续等到 PR 真合并」，而收尾时你最需要的往往只是前者——合并由 auto-merge 在 required check 全绿后自己完成，占着等待槽守它没有收益。**#640–#651 实测**：12 票 `wait-ci.sh` 合计 **13 245 s = 3.68 h**（占该波墙钟 22%），其中 #647 单票 2 156 s / 占该票 54%，相当部分是 CI 已绿后在等合并。收尾序列建议写成：`wait-ci.sh --pr <PR#> --no-await-merge`（判绿）→ `wait-ci.sh --status --pr <PR#>` 看一行 `merge_state=`（确认 MERGED 或仍在等），不要把后一件事塞进前一件事的等待里。
- **等 CI 只允许 `wait-ci.sh`，CI 排障只允许 `ci-log.sh`（唯一入口，#618）**：`wait-ci.sh` 的退出码就是 CI 结论，它本就静默、别接管道；单次快照用 `--status`（0 绿 / 1 红 / 2 无 run 或错误 / 3 仍在跑），**job 级明细用 `--status --jobs`**，刚 push 完用 `--new-run` 防「命中上一个 commit 的旧 run」。**禁止手写 `gh api actions/runs` / `gh pr checks` + `sleep` 轮询**（#618 复盘：手写 91 次 / 109 分钟，是 wait-ci 的 7 倍；见 §8 实测代价）。CI 红先用 `./scripts/ci-log.sh <run-id>` 定位（artifact 有证据走快路径、否则自动回退失败 job 日志；**exit 3 = inconclusive 不是绿**，`--json` 供 agent 消费；**不要** `gh run view --log` / `gh api jobs/logs`，Windows 日志可达数十 MB）。**重跑绿 = flaky 确认**：`wait-ci.sh --rerun-failed` 成功后按 [flaky-tests.md](flaky-tests.md) 登记（判定与处置规则只在该文件维护）。
- **修复性提交立刻推，不要再等旧 run**：PR run 是 cancel-in-progress，新 run 覆盖全量内容；`check-push-scope.sh` 已按 in-progress run 的 `headSha` 判定 supersede。修复请合并成 **1 个 commit 一次推**（每个 commit 都会取消并重起一轮 ≈35–40 分钟 run）。`PUSH_SCOPE_ALLOW_CI_BUSY=1` 仅真故障时用；**push 后立刻收结论用 `wait-ci.sh --pr <PR#> --new-run`**，避免命中被取消的旧 run。
- **pre-push 拦截「当前 HEAD 上失败的门禁」**（按票型读 `.cache/gate/last-status-<cmd>`）：代码票要 build+test、纯文档/脚本票要 preflight，`ledger` 不参与；槽位缺失/HEAD 不符只警告，被拦先重跑对应 `gate.sh`，应急 `DZ_ALLOW_RED_GATE=1`。
- 修红单独提交，不叠加新改动；**CI 红过的失败类别，修完必须补一条静态规则**（修完只把当次修绿，下一票会以同样形态再红一次——把该类加进对应 linter 并附上该 run/票号；`check_msvc_hazards.py` 的每一项都对应一次真实的 Windows CI 红，它是**类别登记表**而不是一次性修复）。

## 5. 合并 PR（硬顺序：先合并，后关 issue）

**默认由 closeout 在 PR 创建后 arm auto-merge**（#617）：`合并授权：auto` 的票在 required check `CI gate (required)` 全绿后由 GitHub 自动 squash 合并，人不必守着。`--no-merge` / `合并授权：manual` 的票才走手动合并：

```bash
# <PR#> = closeout 输出末尾 PR: 行的 PR 号（不是 issue 号）
gh pr merge <PR#> --auto --squash     # 或 --merge；worktree 内会跳过本地分支删除
gh pr view <PR#> --json state,mergedAt,mergeCommit -q '.state, .mergedAt, .mergeCommit.oid'   # 必须是 MERGED
# 回 main（#1196）：本块在 feature 分支上执行——先快进本地 main 引用再切换（git fetch <remote> main:main 对非快进默认拒绝，不会强推本地 main）
# 若已在 main 上：改跑 git pull --ff-only，不要跑下面这行（fetch 不能更新已 checkout 的 main）
# 旧写法先切到旧 main 再由 pull 重放，文件被写两次 → mtime 抖动 → 下一票 gate.sh closing 重编上一票改动面
# （#1196 现场：本机 Linux x86_64 / GCC 13 / Release 单次 gate.sh closing 的 build 步，429 动作 / 230 编译 / 193 链接 / 约 5.5 min，.cache/gate/build-20261226-225515-7.log）
git fetch origin main:main && git switch main
git merge-base --is-ancestor <merge-commit> main && echo merged
```

- **合并授权只有一种来源**：issue `## 拍板记录` 的 `- **合并授权**：auto|manual`（`python3 scripts/check_ledger.py --issue <n> --authorization` 机器解析）。`auto` =「CI 绿 + 双轴审查通过即合并关单」，是**默认形态**；`manual` =「先不合并，PR 留给我审」；spec 母票无 PR 落地写 `不需要` → `not_required`（`closeout.sh` 显式拒绝且绝不 arm）。授权必须在**建票时**写进正文（`issue-create.sh` 强制该段）；历史票缺段时按 §开工前置 处理——**开工前问一次**或补写，**禁止**在 PR 创建后才问（#617 复盘：夜间四票 ask 合计 45.7 ks = 74% 墙钟）。
- **main 的 required check 是 `CI gate (required)`（#596，已 apply）**：由 `ci.yml` 的 `ci-gate` job 上报，是唯一 required 上下文；判定规则在 `scripts/ci_gate.py`（矩阵 + `--selftest`，preflight 覆盖），三处定义（脚本矩阵 / `ci-gate.needs` 与 `name` / ruleset 的 required context）由 `scripts/check_ci_gate_wiring.py` 机械校验。**合并被 GitHub 拦住时先看它**（`gh pr view <PR#> --json statusCheckRollup`）：`FAILURE` 表示某条验证面实际没跑成，**不要用 admin 绕过**，先修红；`PENDING` 表示 `ci-gate` 还没跑完或没触发。
  - **「CI 全绿但 PR 一直 BLOCKED」的处置**（#596 预警，社区有多例）：同一 head sha 上若 `ci-gate` 并存 `cancelled` 与 `success` 两条 check-run，required 判定可能长期不认 success。先取证：
    ```bash
    sha=$(gh pr view <PR#> --json headRefOid --jq '.headRefOid')
    gh api "repos/{owner}/{repo}/commits/$sha/check-runs" \
      --jq '.check_runs[] | select(.name=="CI gate (required)") | "\(.conclusion)\t\(.started_at)\t\(.id)"'
    ```
    若确认并存：① 优先新 push 一个空提交（换 sha，required 判定跟着走）；② 或对该 sha 重跑整条 workflow；③ 最后才是临时移除 required check（事后必须加回）。**不要**用 admin 绕过合并。
- **auto-merge 撤回**：`gh pr merge <PR#> --disable-auto`。`--auto` 仍需 merge method 与 ruleset 的 `allowed_merge_methods` 相容（当前 merge/squash/rebase 都允许）。
- **PR 未 MERGED 前不得关闭 issue**。CI 绿 ≠ 已落地（#91 关单 40 分钟后才合、#92 关单 5 小时后才合，期间 #93 合入造成冲突，收尾多解一次冲突 + 多跑两轮 CI）。
- `--delete-branch` 在 worktree 里会跳过本地删除（分支被 checkout）：先 `git worktree remove`，再 `git branch -d`（先 `git branch --list` 确认分支还在，见 §7）；远端分支用 `git ls-remote --heads origin <branch>` 确认为空。
- 合并会触发 main 的 CI（约 15 分钟；Windows job 只在 PR 跑）；共享工作区切回 main 后不要停在旧 feature 分支。
- **默认不等 main CI，但合并后必须做一次 main run 单次快照**：squash 合并后 main 上的 tree 与 PR head tree 完全相同，main run 重测同一份内容、拿不到新信息，所以**不等待** main run；但合并后必须按 [orchestration.md](orchestration.md) §1「合并后验收独立核对」对该票 squash 提交跑一次 `./scripts/wait-ci.sh --status --sha <squash-sha>`（**单次快照、0 等待**；0 绿 / 1 红 / 2 无 run 或错误 / 3 仍在跑）。**刚合并的 squash sha 无需先 pull（#1153）**：本地 `rev-parse` 解析不出的完整 40-hex sha 直接按 GitHub 侧解析（auto-merge 下本地 `main` 天然滞后；短 sha 仍需本地可解析），不自动 `git pull`、不改工作区。**exit 3（`in_progress`）或 exit 2（无 run / 取数错误）按实记录并交 Lead 复核，不等待 main CI、不要跑 `./scripts/wait-ci.sh --run <main-run>` 等绿**（#875 L1 曾因此白等 1130s，占其墙钟 44%；#928 固化口径）。红按 [orchestration.md](orchestration.md) §1「合并后 main 要有人看」/ §6 checklist 第 2 条处置（rerun / 修复 / 开票）。**docs-only 无 run 口径（#928）**：PR 只改 `docs/**`、根目录文档等命中 `ci.yml` push 侧 `paths-ignore` 的路径时，main 上不会有本票的 `ci.yml` run——`--status --sha` 的 exit 2 是预期，关闭评论与 handoff 写「**无 run（docs-only 预期）**」；**不得**把 `./scripts/wait-ci.sh --status --branch main` 返回的其它 commit 的 run 当作本票 main run（#904 曾把 #911 的 run `49708967707` 写成本票 main run）。落地确认另用秒级命令：`git merge-base --is-ancestor <merge-commit> main`；想验 tree 相同用 `git diff --quiet <pr-head-commit> <merge-commit>`（静默即相同）。实测代价：五票里四票选择等，合计约 113 分钟（#246 4286s / #260 1633s / #248 620s / #258 251s）。
- 只有本次 PR 的 CI 曾红过、或改动了 `ci.yml` / ruleset / 构建缓存配置时，才需要进一步跟进 main run 或排障——由 Lead 按 [orchestration.md](orchestration.md) §1「合并后 main 要有人看」/ §6 checklist 第 2 条处置（rerun / 修复 / 开票），L1 仍只做单次快照并交 Lead、**不等绿**；波末逐票核对按 [orchestration.md](orchestration.md) §6 checklist **按各票 squash commit** 逐个 `--status --sha`（`--branch main` 只看最新一个 run，不替代逐票快照，其 run 也可能属于别的票）。

## 6. 关闭 issue（PR 已合并后）

```bash
gh issue view <n> --json number,state,title    # 先确认状态与标题
gh pr view <PR#> --json state -q '.state'      # PR 号取 closeout 输出，不是 issue 号；必须输出 MERGED
gh issue comment <n> --body-file <关闭评论文件>  # 先发评论（幂等）
gh issue close <n> --reason completed          # 再关单
```

**PR 号不是 issue 号（#914）**：`closeout.sh` 输出末尾的 `PR:` 行（`#<PR号>` 与 PR 链接）才是 `gh pr view` 与 `wait-ci.sh --pr` 的实参；用 issue 号查 PR 会报 GraphQL `Could not resolve to a PullRequest`（#906 的 PR 是 #912、#907 的 PR 是 #913，两次误查均报错）。合并后验收命令块（`gh issue view <n> --json state,body` 数 AC 勾选/未勾 + `gh pr view <PR#>` 核 MERGED + `wait-ci.sh --status --sha <squash-sha>` 核 main run 快照）见 [orchestration.md](orchestration.md) §1「合并后验收独立核对」；本节代码块只列关单动作。

**合并后核一次 main 上的 squash subject 长度**（#881）：GitHub squash 合并把 main 的提交标题写成
`<PR 标题> (#<PR 号>)`，其中 ` (#<PR>)` 7–8 字符是**追加**的。PR 侧只校验标题本身（≤72）时，
67 字符的标题在 PR 上全绿、合并后 main 变成 74 字符，红在 `Commit Message Check (prefix)` 的
`subject-length`（#837 的 `d0a0dc05` 75 字符、#874 的 `24c442b4` 74 字符；required check 同步红，
PR 侧完全看不到）。所以 **PR 标题的有效上限 = 72 − len(" (#<PR>)")**（当前 3 位号 = 65，4 位号 = 64）：
`closeout.sh` 第 3 步（复用已有 PR 用实际编号、新建 PR 用预计编号）与 `pr-create.sh` 建完 PR 后
都用 `check_commit_subject.py --squash-pr <PR#> --subject <标题>` 校验，超长**不 arm**；合并后仍核一次
`git log -1 --format=%s | python3 -c 'import sys; s=sys.stdin.read().strip(); print(len(s), s)'`。

**必须两步、且顺序是「先评论后关闭」**（#265）：`fix: #246 xxx` 这种提交标题会被 GitHub
当 closing keyword 解析，PR 一合并 issue 就**已经**关掉了——此时 `gh issue close <n>
--comment "..."` 只输出 `! Issue ... is already closed`，**评论从未发出**（#246/#260/#243
实测；#260 的补充评论开头还写着「本票被 GitHub 按 `fix:` 提交关键字自动关闭」）。
拆成两步后，无论 issue 是否已被 auto-close，评论都会落地。

治本措施同时生效：提交标题把票号写进**作用域**，即 `fix(#246): ...` 而非 `fix: #246 ...`。
GitHub 的 closing keyword 要求关键字后紧跟空白/冒号再接 `#N`，括号形态不匹配；而
`check-push-scope.sh` 的正则 `#<issue>([^0-9]|$)` 照样命中。该形态由
`scripts/check_commit_subject.py` 强制（pre-commit + 三个 workflow + preflight），
**不要**用 `--no-verify` 绕过。

**PR 正文与提交标题是同一个 auto-close 面**（#316 AC4）：正文里写 `Closes #N` / `Fixes #N` /
`Resolves #N` 同样会在合并瞬间关单、让本节的关闭评论被静默丢弃（#313 `Closes #301`、
#314 `Closes #302`、#315 `Closes #303` 三个 PR 都犯了，#301 的关闭评论因此事后补发）。
正文守卫由 `.github/workflows/pr-body.yml` 强制（调 `scripts/check_commit_subject.py
--pr-body-file`，与 R3 共用同一个 closing-keyword 正则）；**本仓的正常路径已把它前移到
`closeout.sh` 第 3 步**（直接跑 `check_commit_subject.py`；第 6 步建 PR 时 `pr-create.sh` 会再校验一次）：
标题 + 正文全绿才 push，失败则拒绝且**不 push**。手工预检仍可单独跑：
`python3 scripts/check_commit_subject.py --pr-body-file <body 文件>`。**两处都要避免**：
正文写 `Closes #N` / `Fixes #N` / `Resolves #N` 一族，或干脆不写票号（PR 标题已带 `(#<issue>)`，`check-push-scope.sh` 看的是 commit subject）。

关闭评论模板（交付 / 已知限制 / 提交 / CI / PR / 验证 / 审查）：

```
交付：<1-2 句，对应用户可感知的行为>
已知限制：<无则写"无"；后续票范围注明票号；不跟踪的写明不跟踪理由>
提交：<hash...>（<一句话范围>）
CI：PR run <link> 绿；main run <id> 绿 / 无 run（docs-only 预期） / 快照 <status> 交 Lead 复核
PR：#<n>（merged <merge-commit>）
验证：ctest <x>/<y>、preflight 全绿、<E2E/真机验证（如适用）>
审查：<n> 轮双轴收敛 / 剩余 <m> 条 non-blocking（列票）/ 验证标记 <issue>-standards@<sha7>、<issue>-spec@<sha7>
Refs: <contract/component/docs 路径>
```

**CI 行按实写（#928）**：关闭评论与 handoff 的 `CI：` 行只写本票证据——PR run 链接 + 本票 squash commit 的 main run 单次快照（`./scripts/wait-ci.sh --status --sha <squash-sha>`，口径见 §5）。docs-only 票（PR 只改 `docs/**`、根目录文档等命中 `ci.yml` push 侧 `paths-ignore` 的路径）合并后**没有本票 main run**，写「**无 run（docs-only 预期）**」；**不得**把 `./scripts/wait-ci.sh --status --branch main` 返回的其它 commit 的 run 当作本票 main run（#904 曾把 #911 的 run `49708967707` 写进关闭评论与 handoff）。exit 3（`in_progress`）或 exit 2（无 run / 取数错误）按实记录并交 Lead 复核，**不等待** main CI（§5）。

> **「验证标记」必填（#289 AC6 / #617）**：收尾时 `./scripts/closeout.sh <n> --review-axes standards,spec`
> 在**最终 HEAD** 写 `.cache/review/<issue>-<axis>.done`（内容是被验证的 commit sha），
> `push-ticket.sh` 在推送前严格校验两个轴都停在 HEAD。关单报告必须列出这两条标记及其 sha
> ——它是「这次合并前真的跑过验证」的唯一物证（#253 的验证轮被宿主 turn 中止，合并时该轮从未发生，
> 报告里却看不出来）。取法：`cat .cache/review/<issue>-*.done`；轴没跑就别编（写「未跑 + 理由」，不要留空）。

### 关闭前勾选验收标准（R6）

**收尾（push）前**（也是 `gh issue close` 之前），回正文把已确认达成的 AC 逐条勾成 `- [x]`。**这条现在是机器前置**（#617）：`closeout.sh` 第 1 步跑 `check_ledger.py --issue <n> --strict --closing`，正文仍有未勾 AC 时**直接拒绝（exit 1）、不 push 不建 PR**——所以勾 AC 发生在收尾（push 前），不是关票前才补。同一步的 `--closing` 收尾期悬空承诺预检（#1054）还会扫活跃文档：仍以承诺语气（`后续票 / 待实现 / 由 #N 提供 …`）指向本票 #n 的行同样直接拒绝，并给出 `文件:行号` 与原文，提交前改为「已交付 / 现状描述」。若某项 AC 的证据只能合并后取得（CI main run / PR MERGED 状态），收尾时保持 `- [ ] ⏳`，合并后只补勾这类 CI/合并证据项（[orchestration.md](orchestration.md) §3 step 7–8）；其余有证据项在 closeout 前一次性勾完。

关闭评论证明的是「交付 / 验证 / 审查做过」，但**正文的复选框是 spec 收口审计时判断
「每条验收标准是否确认达成」的唯一机器可读信号**。评论写得再详细，24 条 `- [ ]` 挂在那里，
事后审计仍要靠人肉读评论复原结论。`scripts/check_ledger.py` 的 R6 还会点名最近关闭票里仍残留
未勾选 AC 的（默认回溯 7 天，`--ac-window-days` 可调）。

勾选口径：**只勾有证据的**。证据 = 测试名 / 代码位置 / CI run / preflight 数字。
需要真机或人工确认、当前环境不可达，或证据要等 CI / 合并后才能取得的项，**保持未勾并在行首标 `⏳`**（CI/合并证据项在合并后按需回填 `- [x]`）：

```
- [ ] ⏳ **待人工验证**：全新数据目录启动行情网关 → 为行情侧时间
```

R6 跳过带 `⏳` 的未勾项——如实标注优于虚假勾选，规则必须能区分这两种状态，
否则它只会逼着人把人工验证项勾成已完成（比不勾更糟）。

**AC 勾选安全写法（#919）**：先 `gh issue view <n> --json body -q .body > .cache/issue-<n>-body.md` 取正文副本，**按行首匹配（`^- \[ \] `）逐行改**——只把有证据的那几行 `- [ ] ` 换成 `- [x] `，再 `gh issue edit <n> --body-file .cache/issue-<n>-body.md` 写回。**不要对全文用 `count('- [ ]')` / `replace('- [ ]', '- [x]')`**：正文说明行可能含字面 `- [ ] ⏳`（R6 跳过规则示例），全文计数会把说明行算进去、全文替换会把说明行改坏（#914 02:57:54 `s.count('- [ ]')` 得 9、#915 03:31:37 `count` 得 6，首次手写全文替换均因此失败，下一步才改行首匹配）。改完回读复算 `grep -c '^- \[x\]'`（已勾）与 `grep -c '^- \[ \]'`（未勾，含 `⏳` 项；可另计 `grep -c '^- \[ \] ⏳'`）核对条数。

**顺手关掉的关联票同样要勾（#424 AC7）**：关闭一张票时它可能一并结掉别的票（#411 按 AC 关闭了 #277），那些票也要回正文勾选对应 AC，或写明「本票结论见 #NNN 的关闭评论」。否则 R6 会把它们点名为「未勾即关闭」——本波实测 6 张 7 天内关闭的票挂着未勾 AC，spec 收口审计时看不出这些 AC 是否已被别的票覆盖。

关闭后检查下游依赖是否解除：`gh issue view <child> --json blockedBy`（返回 `{nodes:[],totalCount}`，用 `.blockedBy.nodes[]`；或 `gh api repos/<owner>/<repo>/issues/<child>/dependencies/blocked_by` 拿数组），或在票的报告里写清"#X 的 blocked_by 从 N → 0"。

**关完这张票再跑一次** `./scripts/gate.sh ledger`：若它以「spec 母票可收口」点名某张 spec 母票（标题 `[spec]` 或 `spec:`），说明刚关的这张就是最后一张子票。此时按母票的**母票收口声明**分两种时点（#1298，2026-12-30 #1291 波次最终 retro C-1）：

- **默认（未声明，或 `## 拍板记录` 写 `- **母票收口**：末张子票 L1`）**：最后一张子票的 L1 **立刻**按 §6「spec 母票收口」处置母票，**不要留到下一波**（#41、#153 都是这样空挂的）。
- **声明 Lead（母票 `## 拍板记录` 写 `- **母票收口**：Lead（最终 retro 后）`）**：最后一张子票的 L1 **不要**自己勾选 / 评论 / 关闭母票；只在关闭评论、最终报告与 handoff 记「spec 母票 #N 待 Lead 在最终 retro 无新票后收口」。Lead 在最终 retro 无新票后按 §6 手工收口母票。`gate.sh ledger` 对声明 Lead 的母票只输出 `[INFO]` 不报 ERROR（exit 0），不要把它当成可以自行关闭的理由；未声明或写 `末张子票 L1` 的保持 ERROR。
- **Lead 派末张子票时的义务**：retro 先行波次（最终 retro 可能再开票）必须在母票 `## 拍板记录` 写上述声明，或在派发 prompt 的「母票收口声明」槽位写 `Lead（最终 retro 后）`（[orchestration.md](orchestration.md) §3 主模板）；子票 L1 看到任一处声明即不自行关闭母票。

> **口径澄清（#289 AC8，经 #1298 修订）**：子票正文里常见的「本票不关闭母票 / 母票另行收口」**只约束子票自己的动作**，不改变默认流水线——未声明 `母票收口：Lead` 时，刚关的子票如果就是最后一张，母票仍要按台账指引处理。反过来也别把它读成「母票不能由本会话关」：#253 为这句读了 8 段正文、花 4–5min 推理还提了一次人工问题，最终结论就是本条。**判断依据是台账点名 + 母票的 `母票收口` 声明**：声明 `Lead` 时子票 L1 只交 Lead，不得自行关闭；未声明 / `末张子票 L1` 时默认由末张子票 L1 收口。

### spec 母票收口（子票全部关闭后）

实现票逐张关闭不等于 spec 收口。spec 母票（标题 `[spec]` 或 `spec:`，判据在 `check_ledger.py` 的 `is_spec_mother_title`）必须在子票全部关闭后单独处置：

**收口时点声明（#1298）**：母票正文 `## 拍板记录` 支持机器可读字段 `- **母票收口**：Lead（最终 retro 后）`（与 `合并授权` 同段同风格）。声明 `Lead` 时，最后一张子票 L1 **不自行勾选 / 评论 / 关闭母票**，只交 Lead 在最终 retro 无新票后按本节手工收口；**未声明或写 `- **母票收口**：末张子票 L1` = 默认**（最后一张子票 L1 收完最后一票立即按本节收口）。`check_ledger.py` / `gate.sh ledger` 全仓体检只对声明 `Lead` 的母票豁免「spec 母票可收口」ERROR（输出 `[INFO]`，exit 0），默认形态仍 ERROR。Lead 在 retro 先行波次派末张子票时，须把该声明写进母票正文 `## 拍板记录`（**机器豁免只认母票正文**；`check_ledger.py` 不读派发 prompt），并在派发 prompt 的「母票收口声明」槽位同步写明（[orchestration.md](orchestration.md) §3 主模板）。只写 prompt 槽位而未写正文时 `gate.sh ledger` 仍报 ERROR（exit 1）——子票 L1 仍不自行关闭母票，回报 Lead 补正文声明后再由 Lead 收口。母票标准的两行机器可读字段：

```markdown
## 拍板记录

- **母票收口**：Lead（最终 retro 后）
- **合并授权**：不需要（母票无 PR，不以合并落地）
```

0. **先跑台账体检**：`./scripts/gate.sh ledger`（默认 `--strict`，error 级即退出 1），按报告清掉悬空承诺（docs 里指向已关闭票的「后续票」）与过期的 `needs-triage`，再开始收口；`[INFO] spec 母票声明由 Lead 收口` 是提示而非 ERROR，确认母票收口时点与声明一致。
1. **清点差异**：逐条核对 **ADR 每条决策 + spec 的 Implementation Decisions / Testing Decisions / Out of Scope**（以及相关契约声称行为），分成三类——已交付（给出票号 / 提交 / 测试）、已被后续决策推翻或收窄（引用 ADR / spec / PR，并在母票留评论）、不跟踪（写明理由，遵守 §0「不跟踪的写明不跟踪理由」）。
2. **写收口评论**：沿用 §6 模板（交付 / 已知限制 / 提交 / CI / PR / 验证 / 审查），另加「spec 逐条符合性」与差异清单，并满足下面「收口评论四要素（#1298）」的四项；最后一张收口复核子票已在母票留下逐条 AC 证据 / 完整符合性表时，按下面「收口复核证据的复用与增量核对」引用它并做增量核对，不重抄整张表；参考 #120 的关闭评论。
3. **关闭母票**：**两步走**——先 `gh issue comment <spec> --body-file <收口评论文件>`，再 `gh issue close <spec>`（与 §6 同一理由：`gh issue close --comment` 在 issue 已被 auto-close 时静默丢评论）。母票不作为长期真相源留在 backlog——真相源是契约 / ADR / 文档；遗留的 `ready-for-agent` 等标签会让后续 agent 把已完成的 spec 当成待实现任务。
4. **先有票再关**：仍想做的事必须先有票（或明确的 out-of-scope 记录），否则不允许关闭母票。

**执行形态：母票不走 `closeout.sh`**（#806）。`closeout.sh` 服务的是「分支 → push → PR → auto-merge」的 PR 类票；spec 母票（标题 `[spec]` 或 `spec:`）不以 PR 落地，它的第 3 步分支名守卫、第 4 步验证标记、第 2 步合并授权都不适用。母票收口的动作是手工的：

- **勾 AC**：按 §6「关闭前勾选验收标准」直接改 issue 正文（`gh issue edit <spec> --body-file <已勾副本>` 或网页），只勾有证据的、真机或待证项保留 `- [ ] ⏳`——R6 会回溯最近 7 天关闭的票（母票同样在内），别留未勾且未标 `⏳` 的项。
- **验证标记不适用**：`.cache/review/<spec>-*.done` 是 PR 收尾物证，母票没有 PR，不写、也不在报告里声称有。
- **合并授权写「不需要」**：母票正文的 `## 拍板记录` 里合并授权一行写 `不需要（母票无 PR，不以合并落地）`；`check_ledger.py --authorization` 解析为 `not_required`（不是 `unrecognized`；#1298），`closeout.sh` 与 `pr-create.sh --auto-merge` 对 `not_required` 显式拒绝且绝不 arm auto-merge——母票不走 `closeout.sh`。
- **评论与关单仍按 §6 两步走**：先 `gh issue comment`，再 `gh issue close <spec>`；不要用 `gh issue close --comment`。
- 母票收口可由 Lead 派一个专门的收口子智能体执行（#786 实测 6 min），但它是**只读审计 + 关单**角色，产出是评论与勾选，不是 PR。

#### 收口评论四要素（#1298）

母票收口评论（无论由最后一张收口复核子票写完整表、母票评论引用它，还是母票评论补写完整表）必须含以下四项，缺一不可——2026-12-30 #1291 收口实测在 ②③④ 三项出缺口：

1. **完整符合性表**：逐条覆盖 **ADR 决策 + spec 的 Implementation Decisions / Testing Decisions / Out of Scope**（以及相关契约声称行为），每行都有落地证据（子票 / 提交 / 测试）或差异去向；表结构按下面「决策逐条符合性表 + 差异清单」。只列 AC 表 + ADR 表不够（#1291 缺 spec Implementation / Testing Decisions 与 Out of Scope 的逐条表）。
2. **差异清单**：每行必须有后续票号，或按 §0 写「不跟踪 + 理由」；**不允许留空，也不允许只写「留待后续独立票」而无票号**（#1291 的 ADR D4 编译期穷尽检查、D3 命名归一均因此形成漏洞，事后补开 #1296/#1297）。
3. **CI 行逐子票现取**：CI 行对各子票（本波涉及的子票）的 squash sha 逐张现取 **`./scripts/wait-ci.sh --status --sha <squash-sha>`** 单次快照；**禁止复制子票关闭评论或旧快照**（#1291 把 #1292 已 `success` 的 main run 写成 `in_progress`）。exit 3（`in_progress`）或 exit 2（无 run / 取数错误）按实记录并交 Lead 复核；docs-only 子票按 §6「CI 行按实写」写「无 run（docs-only 预期）」；不等待 main CI（§5）。逐子票枚举命令（sha 行取自本地 `main`，需先 `git pull --ff-only`；本地未 pull 时直接传 GitHub 上完整 40-hex squash sha）：

   ```bash
   for n in <子票号…>; do
       sha="$(git log --first-parent --format=%H --grep="(#$n):" -n 1 main)"
       ./scripts/wait-ci.sh --status --sha "$sha"
       printf '  ^ #%s exit=%s\n' "$n" "$?"
   done
   ```

4. **增量核对段**：单列「增量核对」小节，写收口复核评论（或完整表快照）之后合并的提交 sha / 票号 / 对 AC 的影响；**无新增提交也写核对结论**（如「无新增合并提交」），枚举命令见下面「增量核对（评论之后合并的提交）」。

#### 收口复核证据的复用与增量核对

最后一张收口复核子票（如 #1015）通常已在母票留下收口复核评论，内含「验收标准逐条」证据与符合性 / 差异表。母票收口**复用这份证据，不再独立推导第二份**：

- **AC 证据引用，不重复推导**：若最后一张收口复核子票（或已在母票的评论）给出逐条 AC 证据，母票收口评论在 AC 证据处以**评论 URL / 评论 ID** 引用它（如 `#issuecomment-7936341469`），**不重复推导 AC 证据**；引用前按母票正文现取条数并回读该评论确认覆盖全部 AC 行，正文已按它勾好 AC。
- **符合性表 + 差异清单的单一归属（默认方案）**：完整的「决策逐条符合性表 + 差异清单」由**最后一张收口复核子票**写；该复核评论已含完整表时，**母票收口评论不重写这两张表**，只写 ① 指向该复核评论的 URL / 评论 ID、② 后续票闭环（差异清单开出的后续票是否已关闭 / 合并）、③ 相对该复核评论快照的**新增差异**（没有则写「无新增差异」）。若该复核评论只有逐条 AC 证据、没有完整表，母票收口评论按下面「决策逐条符合性表 + 差异清单」**补写一份完整表**（全文仍只有一份完整表，不重写第二份）。另一方案（母票收口写表、子票只交 AC 证据）与前者二选一；选另一方案须同步改 [orchestration.md](orchestration.md) §3 的收口 prompt 模板。本仓默认取前者。
- **增量核对（评论之后合并的提交）**：收口复核评论创建之后若有合并提交（含收口 / 关闭的后续票，如 #1015 评论后合并的 #1061–#1063），收口人必须**逐条核对受影响的 AC 行**，并在母票收口评论单列「**增量核对**」：提交 sha / 票号 / 对 AC 的影响；**无影响也写明核对结论**（如「#1061–#1063 只落差异清单条目，AC 行不受影响」）。枚举命令：`git log --first-parent --since='<评论创建时间>' --format='%h %ci %s' main`（时间取评论的 `created_at`，如 `2026-12-22T03:55:50Z`），再按 `git show <sha> --stat` 与 diff 逐条核对涉及的 AC 行。

判据来源（#1003 收口现场，数字可复算）：

- `#1015` 于 2026-12-22T03:55:50Z 在 #1003 留收口复核评论 [`#issuecomment-7936341469`](https://github.com/ockham001/dztrader/issues/1003#issuecomment-7936341469)（15,173 字符）：含「验收标准逐条」8,176 字符、「ADR 0090 与 spec 决策符合性」2,489 字符、「差异清单」2,858 字符；它是 #1003 全部 AC 的逐条证据来源。
- `close-1003`（会话 `9497abc0-3560-4e8f-8efe-681107cef325`，646s / 67 次工具调用）于 2026-12-22T07:22:46Z 留收口关闭评论 [`#issuecomment-7941209675`](https://github.com/ockham001/dztrader/issues/1003#issuecomment-7941209675)（10,895 字符）：AC 证据处只写「沿用 #1015 的复核评论」，却又重写两张符合性表（2,883 + 2,457 字符）与差异清单（2,425 字符）；两份评论语义重叠 5,000+ 字符，且是不同时间快照（#1015 评论把 #1061–#1063 记为后续票，关闭评论记为均已关闭）。
- 该评论之后才合并的提交（`git log --first-parent --since='2026-12-22T03:55:50Z' --format='%h %ci %s' main` 复算）：`#1015` 自身 `6bdabd1b`（04:13:48Z）与后续票 `#1061` `3b361c96`（05:08:22Z）、`#1062` `94e87da4`（06:21:18Z）、`#1063` `2522bd8f`（07:08:55Z）；收口人须把这类评论之后的合并逐条写进「增量核对」。
- 评论字符数与创建时间的复算：`gh api repos/ockham001/dztrader/issues/1003/comments --paginate --jq '.[] | select(.id == 7936341469 or .id == 7941209675) | {id, created_at, len: (.body|length)}'`；close-1003 会话耗时见 `.cache/retro/2026-12-22-wave-1015-final-retro.md`（本机 retro，gitignore）。

#### 决策逐条符合性表 + 差异清单（#424 AC4）

收口记录里的「spec 逐条符合性」必须是**一张逐条核对表**，不是自然段落：ADR 的每条决策、契约里每条声称的行为、spec 的 Implementation Decisions / Testing Decisions / Out of Scope 每一条，都要能落到「子票 / 提交 / 测试」或「后续票」，没有第三种归宿（#410 的收口评论就是这个形态，只是当时属临时发挥）。默认由最后一张收口复核子票的收口复核评论承载这张表（母票收口评论按上面「收口复核证据的复用与增量核对」引用，不重写；复核评论无完整表时由母票收口评论补写一份）。模板：

| 决策 / 声称行为 | 来源 | 落地（子票 / 提交 / 测试） | 差异或后续票 |
|---|---|---|---|
| 回报交易日不一致 ⇒ 报错 + 主动登出 | 《帧契约：TD 数据同步》§3、§7；ADR 0049 决策 5 | 无子票 AC 覆盖 | 未落地 → #423（#416 收口时发现） |
| 某个决策落在一张子票里 | ADR NNNN 决策 N | #NNN（提交 `<sha7>`，测试名 `<test>`） | 无 |
| 某条实现决策落在一张子票里 | spec #NNNN Implementation Decisions N | #NNN（提交 `<sha7>`，测试名 `<test>`） | 无 |
| 某条测试决策已落地 | spec #NNNN Testing Decisions N | #NNN（测试名 `<test>`） | 无 |
| 某条 Out of Scope 明确不跟踪 | spec #NNNN Out of Scope N | 无 | 不跟踪（§0：理由…） |
| 某条行为被收窄 | spec 用户故事 N | #NNN | 已收窄，理由写在母票评论并链 ADR |

判据来自 #416 的漏网形态：**子票 AC 覆盖不到的决策，只有逐条对照才会在收口时暴露**——ADR 0049 决策 5 的「回报交易日不一致 ⇒ 报错 + 主动登出」没有任何子票 AC 覆盖，收口时才发现，只能补开 #423。因此拆票时每条决策至少落一张子票 AC（[issue-tracker.md](issue-tracker.md)「拆票」），收口时逐行核对：**差异列的每一行要么有后续票号，要么按 §0 写明不跟踪理由**，不允许留空。

> **什么时候该想起这一节**：每次关闭一张实现票之前跑 `./scripts/gate.sh ledger` —— 它会直接点名「哪张 spec 母票的子票已经全关、母票还开着」。不要靠记忆判断「这是不是最后一张子票」。若母票 `## 拍板记录` 声明 `母票收口：Lead`，台账只输出 `[INFO]`（不报 ERROR，exit 0）；子票 L1 仍不自行收口，交 Lead 按声明时点处理。
>
> 动机：#41（dzsysmon spec）的 13 张子票于 2026-10-24 全部关闭，母票却一直开放到 2026-10-26 才被发现；#153（BarStrategy v1）的 12 张子票于 2026-10-30 全关，母票同样还开着——同一形态第二次发生（issue #213）。本流程原先只覆盖「单票 → 关本票」（mattpocock 原版 `implement-spec` 靠 integration branch 的 PR 关闭 spec，本仓改成一票一 PR 后该机制丢失）。

## 7. 清理、交还与报告

- `git worktree remove .agents/worktrees/<branch>` + `git branch -d <branch>`（worktree 实际产物路径见 AGENTS §五；历史路径 `.worktrees/` 若存在也要清）；确认 `.agents/worktrees/` 与 `.cache/` 无本票残留。**删分支前先 `git branch --list <branch>`**：`gh pr merge --delete-branch` 可能已经删掉本地分支（#416 实测 `git branch -d` 报 `not found`，白跑一步）。
- **squash 合并的分支删不掉是常态，不是操作错了**（#424 AC7 / #541 实测）：squash 合并的 commit 不是 main 的祖先，`git branch -d` **必然**报 `not fully merged`；而 `git branch -D` 被 CC 安全网按 `git.branch-force-delete` **硬拦**（下面第 3 条的禁令同样覆盖它）。所以「确认已合并 → `-D`」这条老路径在 agent 侧**走不通**，别反复试。
  **可行路径：先备份 ref，再删 head**——`update-ref` 是纯引用操作，不丢对象、可原样恢复，比 `-D` 更安全。**删 head 前必须先离开待删分支**：`git update-ref -d refs/heads/<branch>` 只能在 HEAD 不在 `<branch>` 上时执行——若 HEAD 仍指向待删分支，删掉其 ref 后 HEAD 悬空、索引仍停在分支内容，下一条 `git switch` 会报 `local changes would be overwritten`（#1087 实测）。

  ```bash
  # 0. 先离开待删分支并同步 main（否则删掉当前分支 ref 后 HEAD 悬空，下一条 switch 会报 local changes would be overwritten）
  #    本步骤在待删的 feature 分支上执行——先快进本地 main 引用再切换（git fetch <remote> main:main 对非快进默认拒绝，不会强推本地 main）；
  #    若已在 main 上：改跑 git pull --ff-only，不要跑下面这行（fetch 不能更新已 checkout 的 main）
  #    旧写法先切到旧 main 再由 pull 重放，文件被写两次 → mtime 抖动 → 下一票 gate.sh closing 重编上一票改动面
  #    （#1196 现场：本机 Linux x86_64 / GCC 13 / Release 单次 gate.sh closing 的 build 步，429 动作 / 230 编译 / 193 链接 / 约 5.5 min，.cache/gate/build-20261226-225515-7.log）
  git fetch origin main:main && git switch main

  # 1. 确认内容已在 main（三者任一即可，不留疑）
  gh pr view <PR#> --json state,mergeCommit -q '"\(.state) \(.mergeCommit.oid)"'   # PR 号取 closeout 输出；MERGED + merge commit
  git log main --oneline --grep='#<issue>'                                        # squash 提交在 main
  git diff --quiet <pr-head> <merge-commit> && echo same-tree                     # tree 相同

  # 2. 备份成 refs/backup/*（不会被 push、不污染 git branch，但对象不被 GC）
  git update-ref "refs/backup/<branch>" "$(git rev-parse refs/heads/<branch>)"

  # 3. 删 head（可恢复；仅当 HEAD 已不在 <branch> 上）
  git update-ref -d "refs/heads/<branch>"

  # 4. 确认全部清理后，连备份一起删（否则 refs/backup/* 会隐形占着对象）
  for r in $(git for-each-ref --format='%(refname)' refs/backup); do git update-ref -d "$r"; done
  ```

  `refs/backup/*` **不跨会话留存**：它是「本波删分支」的安全网，收尾时（或下次开工时）必须清空，否则那几个 commit 永不被 GC 且谁都看不见（`git branch` / `git log` 都不显示）。**恢复命令**：`git update-ref refs/heads/<branch> "$(git rev-parse refs/backup/<branch>)"`。
- **`git stash list` 与开工时一致**（#424 AC3）：本票不该留下 stash。stash 是 **repo 级、跨 worktree 共享**的——新条目会排到别人既有条目的前面（#411 收尾报告把内容不同的 `stash@{0}` / `stash@{1}` 当成「重复项」）。多出来的条目先按 AGENTS「Worktree 与 Git 禁令」确认 `stash@{n}` 的身份（message / 分支）再处置：不要 `git stash drop`（安全网会拦），也不要假定它「反正就是我刚弹的那个」。
- **移除前先看 `git status`：大量「纯删除」不是你的改动**。worktree 内若出现几十上百个 `D` 记录（本波 #393/#394 各 507 个，文件在磁盘上真的不存在）、而 `HEAD` 指向的 commit 正常，那是工作区被**外部**并发操作清空（另一个会话的 `clean` / worktree 工具 / GC），不是本票的工作。判定口径：**纯删除、规模巨大、无对应新增**。处置顺序：
  1. 确认内容已在 main（`git merge-base --is-ancestor <head> main`，或 squash 合并后 `git log main` 能看到等价提交）；
  2. `git stash push --include-untracked` 保存现场（**不要** `git checkout -- .` / `git worktree remove --force`，两者都会永久丢弃未提交内容，且被 CC 安全网拦截）；
  3. 再 `git worktree remove`（不带 `--force`）+ `git branch -d`（**不是** `-D`）。

  **安全网会拦的五个形态**（括号内是 rule 名，撞上时错误文案里会带）：`--force`（`git.worktree-remove-force` 等）/ `checkout --`（`git.checkout-double-dash`）/ `checkout <ref> -- <path>`（`git.checkout-ref-path`）/ `branch -D`（`git.branch-force-delete`）/ `stash drop`。遇到就换安全路径，不要找绕过办法——**取旧版本内容用 `git show <ref>:<path> > <path>`**（#735 实测被 `git.checkout-ref-path` 拦后 6 秒改用这个即成功）。stash 里只剩那些假删除记录时，丢弃它需要人工执行（agent 侧被拦）。**删分支不靠 `-D`**：走上面「squash 合并的分支删不掉」那条的 `update-ref` 备份 + 删 head；本情形（半提交现场）先 `stash push` 保现场再删。

- **非本票 / 并发会话未跟踪产物不是你的改动**（#1421；与上一条「大量纯删除」并列）。判据：`git status --porcelain` 出现**非本票**的未跟踪条目（`??`，如另一并发会话 / 用户在仓库根写入的 png 截图——#1377 收尾时根目录 9 个 png 来自并发用户会话的 Playwright 截图（browser_take_screenshot 工具），看 mtime、来源线索、是否在票面写作用域外）。**不得删除、不得提交、不得 `git clean`、不得 `git stash push --include-untracked`**（会清掉或混入别人的工作；提交无关文件或清空 `git status` 只是掩盖现场）。处置顺序：
  1. 原样移入 `.cache/` 下专门目录保留现场（如 `.cache/unrelated-artifacts/<date>/`；#1377 先例 `.cache/root-png-artifacts/`）——**不要改内容 / 改名**，且目标 `.cache/` 不能在随后被删的 worktree 目录内（worktree 线移主仓 `.cache/`，或在 `git worktree remove` 前先拷出）；
  2. 在 handoff / 收尾报告列出**文件清单与来源线索**（mtime、并发会话 id / 标题、生成工具等），并 `send_message` 通知 Lead，由 Lead 告知 owner / 用户；
  3. 工作区归零后按 §4 正常走 `closeout.sh`。**不要**按 `closeout.sh` 的 `worktree is not clean; commit your changes first` 提示去提交或删除这些文件；已保存的现场（如 `.cache/root-png-artifacts/`）不追溯移动 / 删除。
  **两类同场时**（上一条「大量纯删除」与本条的未跟踪产物同时出现）：先按本条把非本票未跟踪产物原样移入 `.cache/`（gitignore，不参与 stash），再走「大量纯删除」的 `git stash push --include-untracked` 保存现场。

- 远端分支：**由仓库设置 `delete_branch_on_merge=true` 在 PR 合并时自动删除，agent 不要执行 `git push origin --delete <branch>`**（#633 C5：该命令被 DSH 沙箱 CC Safety Net 按 `git.push-delete` 硬拦，#624/#626 各白耗 1 次）。正确动作只有一条：合并后 `git ls-remote --heads origin <branch>` **复核输出为空**即完成。`gh pr merge --delete-branch` 也不必显式加（默认设置已经删）。本地分支同样不要 `git branch -D`（`git.branch-force-delete` 被拦），路径见上一条。**合并后残留有守卫**：preflight 的 `stale worktrees/branches (#676)` 步骤会按「分支名里的票号已出现在 main 提交标题筛」告警已合并票的 worktree / 本地分支（只警告不删除；清理前先按上两条确认内容已在 main，别动其它会话的现场）。
- **UI / 进程实测起栈后立即停栈**：只要本票起过 dev 栈（`./scripts/run-dev.sh`，含 `--no-build`），收尾必须执行 `./scripts/run-dev.sh --stop` 并确认无遗留 dev 栈进程——用 `pgrep -x dztraderd` / `pgrep -x dzweb`，**不要 `pgrep -f '…dztraderd…'`**（`-f` 会命中命令行含该词的 shell/自身；`kill $(pgrep -f …)` 实测误杀沙箱内 PID 1，见 §8）。`--stop` 的停栈作用域是目标 `DZTRADER_HOME`（#1152）：默认只停该 home 的 dev 栈，`.cache/verify_run` 隔离栈与其它 worktree 的栈不会被停；确需旧的全局按名停栈才用 `--stop --all`（会停所有同名 dev 栈，打印醒目警告）。**DSH 下另起隔离验证栈时**：生命周期由 `run_in_background` 作业持有，收尾用 `job_kill`（`run-dev --stop` 与跨调用 `pgrep` 都看不到别的调用起的进程，见 §8）。#302 的 digest 里最长作业是 **11,992s（3.3h）** 的 `scripts/run-dev.sh --no-build`，比该票真实 CI（1,374s）大一个量级——报告里的「长作业」若不分归属就会把实测成本记成 wait 成本（#316 AC7）。
- **共享工作区交还**：在 feature 分支上先 `git fetch origin main:main && git switch main`（先快进本地 main 引用再切换；`git fetch <remote> main:main` 对非快进默认拒绝，不会强推本地 main），已在 main 上则 `git pull --ff-only`——旧写法先切到旧 main 再由 pull 重放会把文件写两次，mtime 抖动让下一票 `gate.sh closing` 重编上一票改动面（#1196 现场：本机 Linux x86_64 / GCC 13 / Release 单次 `gate.sh closing` 的 build 步，日志 `.cache/gate/build-20261226-225515-7.log` 实测 429 动作 / 230 编译 / 193 链接 / 约 5.5 min）；`git status` 只允许出现**已登记的并行线**产物（没有并行线时应完全干净；无关未跟踪产物按本节「非本票 / 并发会话未跟踪产物」条处置，不算本票脏改）。不把工作区留在 feature 分支就结束会话——会直接阻塞下一条线（本波 #91→#92：共享工作区留在 feat 分支，另一会话卡 15 分钟 + 人工介入）。
- 报告固定包含：审查轮数与结论、改动文件数、commit hash、CI run 链接与结论、PR 链接与 merge commit、preflight 结果、issue 状态、工作区/分支状态；**引用长作业时指名归属（起栈 / 门禁 / CI），>1h 的作业说明它为什么长**（#316 AC7）。

## 8. 本机沙箱（DSH）环境约定

AGENTS §五「本机沙箱」的细节都放在这里（AGENTS 只留指针，避免常驻上下文重复）：

- **等待与门禁**：长命令（门禁 / CI / 子代理）用**后台作业**启动（`run_in_background`），需要结果时 `job_output(wait=true)`；等待期做只读准备，不要 `sleep` 轮询或前台空等（AGENTS §五「等 CI 只允许 wait-ci.sh」）。**CI 只允许用 `./scripts/wait-ci.sh`**（唯一入口，#618）：等待 `--pr <PR#>`——**CI 绿后默认继续等到 PR 真合并**（#633 C3：已 MERGED → 报 `PR #n MERGED`，并补一行 main run 回执 `main run <id> <status>/<conclusion> <url>`——用 merge commit 查一次 main 的 ci.yml run，**只回执、不等待**（#894，#886 的 required check 在 main 上红了 4h15m 才发现）；仍 OPEN 且 armed/CLEAN → 按 `WAIT_CI_MERGE_INTERVAL`（默认 90s）等一轮，未合并则重 arm 一次（`gh pr merge --auto --squash`）再等，最终报 MERGED 或明确「仍未合并 + merge_status」并给手动合并 hint；CLOSED 未合并 → exit 2。**`CI 绿 ≠ 已合并`**，#632 实测 CI 绿后 4min21s 仍未合并、重 arm 后立即合并 —— 这就是本项存在的原因）；只想确认 CI 绿、合并在之后手工处理时加 `--no-await-merge`（或 `WAIT_CI_AWAIT_MERGE=0`）；单次快照 `--status`（0 绿 / 1 红 / 2 无 run 或错误 / 3 仍在跑，**`--status --pr` 额外打一行 `merge_state=`：OPEN/MERGED/CLOSED + armed + mergeStatus，取代裸 `gh pr view` 轮询**）；**job 级信息 `--status --jobs`**（逐 job 的 name/status/conclusion/耗时/当前 step/失败 step，失败 job 附 `ci-log.sh` 提示）；刚 push 完用 `--new-run`（按 head commit 取 **ci.yml** run，不命中旧 commit、也不误命中 docs/pr-body workflow）。门禁用 `./scripts/gate.sh build|test|preflight|closing|ledger`（短输出用 `--tail N`；管道规则见 §2）；查槽位直接 `cat .cache/gate/last-status-<cmd>`，**不要 `ls .cache/gate/`**（数千历史日志，输出爆量且无信息量）。
  **实测代价（本段是唯一详述处，#480 / #618）**：不看这条的票在 `sleep` 上花掉 **10%–28% 墙钟**（#162 1760s、#163 1985s），遵守的票只有 3s（#165）。反例还包含 `gh run watch` 全量输出与反复 tail 后台日志；**#618 复盘进一步量化**：CI 专题会话 10 turns / 56.4 ks 里手写轮询 **91 条**（`gh api runs/<id>/jobs`、`gh pr checks` + sleep）vs `wait-ci.sh` 12 次，9 个手写循环合计 **109 分钟**——根因就是 wait-ci 缺 job 级快照；现在用 `--status --jobs` 一次拿到，**不要再手写轮询**。子代理完成会自动通知，不需要轮询。
- **CI 红排障只允许 `./scripts/ci-log.sh <run-id>`**（#618）：它先扫 `last-test-log` artifact——**artifact 证据覆盖到的失败 job 走秒级快路径，未覆盖的 job 才回退**抓 job 日志（覆盖判定按 artifact 名 ↔ job 名，如 `last-test-log-webui` ↔ `Windows (webui)`；artifact 缺失/过小 <1 KB 疑似被后续上传覆盖/无已知模式命中时全部回退）。回退时先打印失败 step 名（jobs API 秒级），再只打印失败用例段（`The following tests FAILED:`）与错误模式命中行，整份日志落 `.cache/ci/` 不进上下文。退出码：`0` 绿 / `1` 找到失败证据 / `2` 参数或环境错误 / `3` **inconclusive（查不到证据，不是成功）**；`--json` 输出 run/job/失败 step/命中行供 agent 消费。**不要** `gh run view --log` / `gh api jobs/logs`（Windows 日志可达 25 MB，且 exit 0 的「no known error pattern」曾是假成功）。
- **`job_output` 的 `wait` 参数默认 `false`——不显式给就立即返回 `(no new output) [status: running]`，等于轮询**：拿到 job id 后**第一段就写 `wait: true`**，再按下面口径分段等。#764/波 763 实测 110 次 `job_output` 只带 `timeout_ms`、全部瞬时返回，单票白付 ≈15–20 min 模型时间。
- **`job_output(wait=true)` 有宿主侧等待上限（默认 600s，上限值随宿主配置，以 `job_output` 的实际返回文案为准）**：传更大的 `timeout_ms` 会被宿主静默截断，返回 `[status: running]`——不是作业出错，也不是结束。#253 因此丢了 600s 并错过只读验证轮的入口；本波（#294–#298）再撞顶 3 次、每次空转 10 min。**等一个可能超过 10 分钟的作业要分段，单次 `timeout_ms` 取 `120,000`–`180,000`（即 120–180 秒）**——步长取到宿主上限没有收益：retro #731 的等待取证实测 10 次打满 600s 全是纯空转（6,000s，占 7 票墙钟 12%），其中 **9/10 段的下一次等待只要 28–557s 就拿到了结果**，也就是撞顶正好切在作业尾巴前；步长压到 180s 只是把同一次等待拆细，作业一结束就返回，不会多等。**一段拿不到结果就做一次 `./scripts/wait-ci.sh --status` 快照再等下一段**（不是原样重等——重等不产生任何新信息）；等待期顺带做一件只读工作（读 diff / 拟关闭评论）。**不要**用一次超长 wait 假装能阻塞到底。
  **不要在后台命令里 `> log 2>&1` / `| tail` 吞掉增量**：`job_output` 靠**增量输出**判断进度，被重定向或管道吃掉增量的作业每段都返回 `(no new output)`，等于把「有没有进展」这个唯一信号弄丢——retro #731 实测 4 段零增量、累计 **1,830s 完全无信息**，根因就是命令自己带 `> .cache/wait-ci-746.log 2>&1` / `| tail -20`。要留证就让 `gate.sh` / `wait-ci.sh` 自己落 `.cache/`（它们已经这么做），不要在外面再套一层重定向。
  宿主侧放开该上限的交接片段见 #309 AC8（需改 `~/.dsh` 的 `tool-jobs` config，沙箱只读，由用户执行）。
- **`wait_agent` 不适用上面的分段口径**：完成 / 消息会**立即唤醒**，宿主上限 3,600,000ms 远大于 `job_output`；串行波没有可并行的只读准备时 `timeout_ms` 取 `900000`–`1800000`（900–1800 秒），**不要用 300s 步长轮询**——波 763 实测 root 88 次 `wait_agent` / 77 次超时，根因就是把 `job_output` 的 120–180s 分段口径外推到了这里。**超时 ≠ 失败**：先 `list_agents` 确认子代理还在树上；处置判据见 [orchestration.md](orchestration.md) §1「等，不轮询」（详述在该处，本条不重复）。
- **仓内搜索用 `git grep`（#289 AC8）**：它只扫版本控制内文件，天然跳过 `build/`、`install/`、`.cache/`。`grep -rn --include=*` 全仓跑会把编译产物与缓存一起扫（#253 实测单次 131.8s，`find .cache` 另花 94.2s）；要搜运行产物就显式给 `.cache/` 子目录（规模风险与限定判据见 [AGENTS.md](../../AGENTS.md) §五「本机沙箱」）。
- **跨调用文件与缓存**：每次 bash 调用的 `/tmp` 相互隔离，跨调用产物写 `.cache/`（已 gitignore）；`~/.conan2` / `~/.cache/gh` / `~/.npm` 只读时相关脚本已回退仓库 `.cache/`，仍被拒时一次性申请更高权限，不要反复重试。
- **权限与交接**：会话从 `read-only` 转执行（写文件 / commit / push）前请用户切回一次 `workspace-write`，不要逐操作申请 escalation；`handoff` 文档写 `.cache/handoff/`（`/tmp` 不可跨会话）。**环境断言必须带取证**（二进制 mtime/hash、端口、进程、配置路径的取得命令与时间）；编译器断言取实际构建编译器（`grep -m1 '^CMAKE_CXX_COMPILER:' build/linux/x86_64/Release/CMakeCache.txt` 或 `build/linux/x86_64/Release/compile_commands.json` 首条命令），**不用 PATH 默认 `g++`**（#1298），读方据此先复核再行动——反例（#509）：handoff 写了「启动栈已含新二进制」但 install 产物 mtime 10:41 早于 #508 合并 12:21，该断言不成立且无取证（机制见 #515）；同会话 turn1 也**没读** handoff，107 分钟后才拿到隔离栈 recipe、此前误称「本环境无真实 CTP 账户」。
- **不要自建后台进程**：DSH 在工具调用结束时回收直接 fork 的孙进程（实测 `setsid` 子进程也活不过调用边界），后台等待一律用 `run_in_background`。
- **每个 bash 调用是独立 PID namespace（#509 实测）**：跨调用 `ps` / `pgrep` 看不到宿主栈与兄弟调用起的进程，「查不到」不等于「没在跑」；`run-dev.sh --stop` / `run-dev.ps1 -Stop` 也只在目标 `DZTRADER_HOME` 且当前命名空间内可证归属的进程上生效，看不到/停不到别处调用起的进程，只有显式 `--stop --all` / `-Stop -All` 才是全局逃生口（#1152）。因此（a）验证栈必须用 `run_in_background` 作业持有生命周期、收尾 `job_kill`（作业 id 在会话里可寻址）；（b）杀本沙箱进程用 `pgrep -x <exe>`，`pgrep -f` 会命中自身命令行；`kill $(pgrep -f …)` 实测误杀沙箱内 PID 1（#509）；（c）宿主栈（如用户自己在跑的 8080）agent 既停不了也重启不了——需要它的二进制更新时，隔离验证栈自己从 `build/` 取，别指望 `run-dev --stop` 跨调用生效。
- **隔离验证栈（宿主占着 `install/` 时，唯一可用的实机验证路径；#509 / #1135）**：宿主 dev 栈运行时不要覆盖 `install/`（运行中的 ELF 不可替换、且会新旧混用）；入口是受版本控制的 `./scripts/verify-stack.sh`（`start|stop|status|clean`，**`--help` 是选项、输出 key、环境变量与退出码的唯一维护处**）。`start` 从 `build/` 暂存到 `.cache/verify_run/` 并派生 `.cache/verify_home/`：端口默认 8081（`--port` 可配）、**拒绝 8080**、默认随机生成非默认 `admin.password`（`--pass` 可覆盖；留在默认口令 `88888888` 时 webui 启动会把该账户置 `must_change_password=1`，`apps/webui/main.cpp`，Playwright 登录会被强制改密弹窗拦住）、强制 `auto_login.enabled=false`（删 section 会恢复默认自动登录）、DB 只读快照后重置 admin 口令哈希；只写这两个 `.cache/` 子目录，**不碰 `install/`、8080 或受版本控制的路径**。`start` 在前台持有 `dztraderd`（DSH 用 `run_in_background` 作业持有）——它是长期前台作业，直到 `stop` 才退出，**不要对 `start` 作业用 `job_output(wait=true)` 等它完成**（必等满超时才返回）；就绪判定用 `./scripts/verify-stack.sh status`（exit 0 即 `/health` ok，打印 `base_url` / `user` / `pass`）或 `job_output(wait:false)` 读已输出行（`ready | base_url=…`）；收尾 `./scripts/verify-stack.sh stop && ./scripts/verify-stack.sh clean` 并确认端口不再监听；需要把 td 账户标为 Ready 时用 `dz_live_cli account-ready`（注入命令示例见 `scripts/live/README.md`）。前端验证用 Playwright/curl 打独立端口，深浅色与失败态都实测；浏览器 MCP 的布局探针最小配方与 VM 限制（`require` / `import()` / Node `fs` 不可用）见 [verifier-prompt.md](verifier-prompt.md) §2/§3，真浏览器验收的 Playwright 包位置以本机缓存为准、不要把 recipe 写成 `.cache` 文件依赖。**注意 install/ 产物可能落后于 HEAD**——见 #515，先用 `sha256sum` 对比 build/install 再决定是否需重建。**验收 / 取证票需要新 `build/`、`web/` 产物时先 `./scripts/gate.sh build`**（或按 #515 确认现有 `build/` 与 HEAD 等价）；`gate.sh closing` 只在取证与审查收敛、所有修复 commit 提交后的最终 HEAD 跑一次（规则本体见 §2 #711）；取证期间（审查冻结前）用 `gate.sh frontend` / `build --target` / `preflight --only` 内循环；审查冻结期间仍按 §2 #711 只跑 `preflight --only`。未显式指定 `--chrome`/`CHROME_PATH` 时 smoke-ui 先探 Playwright 缓存 Chromium、再探系统安装位置（Linux `$HOME/.cache/ms-playwright/chromium-*/chrome-linux/chrome`；Windows `%LOCALAPPDATA%\ms-playwright\chromium-*\chrome-win\chrome.exe`）；无系统 Chrome 时可配隔离验证栈，或显式给 `--chrome`：`./scripts/gate.sh smoke-ui --base http://127.0.0.1:8081 --user admin --pass <verify_home 配置的口令> --chrome <path>`（`--base` 打隔离栈端口，`--user`/`--pass` 用 verify_home 配置的账户与口令）。**`gate: SKIPPED` ≠ 已检查**：它只说明前置缺项、什么都没验，报告必须写清缺项与后续票，不得把 SKIP 当验收结论。
- **实机下单/撤单验证前先确认交易时段**（#561）：交易所休市时柜台回的是
  `26:当前状态禁止此项操作`，与「字段填错」的报错（如 `79:不被支持的报单类型`）完全两回事——
  把时段问题误判成代码缺陷会白绕一整轮。各交易所时段不齐（商品期货 10:15–10:30 休市，
  金融期货连续交易），**优先选当时确实在交易的品种**，或先跑一次 `dz_live_cli quote` 看
  最新价是否在跳。注意 `apps/ctp/common/trading_calendar` 的 `is_trading_window()` 只回答
  「是否交易日的允许时段」（周一 06:00 ~ 周六 05:59），**不含各交易所的小节休市**——不能
  拿它判断「现在这一分钟能不能下单」。验证栈实测流程与帧注入工具见下一节。
- **实机链路的 send/recv 两侧都要有工具，别每次现写探针**（#561）：本仓的下单/撤单发送端
  在生产里只有策略 SDK（`dz_place_order` / `dz_cancel_order`）——dzweb 的下单/撤单写端点
  在 #551 / #555，**尚未合并**（当前只有只读的 `GET /api/td/orders` 等）——而 SDK 需要完整
  的策略上下文（由 master 按 `strategy[]` + `md_source` 托管才起）；只做「td 网关 → 柜台」
  这一段验证时，用
  `scripts/live/` 下的帧注入工具直接写契约帧（`TD_ORDER_REQ` / `TD_ORDER_CANCEL_REQ`，与 SDK
  同形同字段、同样 `notify_subscribers`）与行情查询（选一个不会立刻成交的限价）。这样一次实测
  是几条命令，而不是花半小时写一次性探针再调链接——#553 实测时为这两件事各写了一个探针，
  链接试错 4 轮，全部成本都花在重复发明上。工具用法见 `scripts/live/README.md`。
- **真柜台冒烟是唯一能拦「配置组合被柜台拒绝」的门禁**（#561 / #559 教训）：
  `./scripts/gate.sh smoke-live` 跑一遍「下单 → 确认挂住 → 撤单」往返。**它不在 CI 与
  preflight 里**（要真账号 + 交易时段），前置不满足时 SKIP（退出码 0），
  `DZ_SMOKE_LIVE_STRICT=1` 改为硬失败。判据是「委托真的挂住且有 OrderSysID」这个
  **柜台侧事实**，不是「下单命令返回 0」——#559 的 `GFD+MV` 缺陷让每笔限价单都被交易所
  拒，而所有单测全绿（它们把错误的期望值钉死了）。单测只能证明「代码符合我的预期」，
  永远证明不了「柜台接受这个请求」；凡是改报单/撤单字段组合的票，收尾都该跑一次。
  它需要 `DZ_SMOKE_ACCOUNT` / `DZ_SMOKE_INSTRUMENT` / `DZ_SMOKE_PRICE`，且**必须与
  栈在同一 shell / IPC 命名空间**（脚本自带该前置检查）。
- **布局 / 响应式的本地验收走 gate 壳**（#864）：`./scripts/gate.sh smoke-ui` —— 前置缺项
  （node ≥ 22 / Chromium / 栈 / 凭据）时打 `gate: SKIPPED` + 退出码 0 并列出缺哪项，`DZ_SMOKE_UI_STRICT=1`
  改为失败；不进 CI / preflight / 放行矩阵。规则本体见 [development-checklist](../development-checklist.md) 的 A10。移动视口默认启用触摸模拟，使 `@media (pointer: coarse)` 规则在真实扫描中生效（桌面/平板不启用触摸模拟）；判定细节与 `--touch` 取值口径见 A10 的规则本体（此处不重复）。**`gate: SKIPPED` ≠ 已检查**：它只说明前置缺项、什么都没验，报告写清缺项与后续票；未显式指定 `--chrome`/`CHROME_PATH` 时先探 Playwright 缓存 Chromium、再探系统安装位置，隔离验证栈的 `--chrome` 用法与端口/凭据见上一节「隔离验证栈」（`./scripts/verify-stack.sh start` 打印 `base_url`/`user`/`pass`）。**DSH 沙箱（`$HOME` 不可写）**：Chrome crashpad 要求可写 `HOME`，`viewport-smoke.mjs` 已自行在 `os.tmpdir()` 建可写 `HOME`/`TMPDIR`、关 crash reporter 并把 Chrome stderr 首尾行带进启动失败诊断——默认 `./scripts/gate.sh smoke-ui` 在 DSH 沙箱**无需手工设置 `HOME=`/`TMPDIR=`**；事实与细节见 [development-checklist](../development-checklist.md) 的 A10。
- **改前先 `read`（纪律，不是机制）**：本宿主没有写守卫，不读直接改会静默成功——机制现状与代价只在 [AGENTS.md](../../AGENTS.md) 开头那一段维护，**本文不抄第二份**（将来守卫开关状态变化时只改那一处）。这里只留收尾侧的两条动作：**批量重写（python/sed）之后必须重读再改**；失配时**重新读取再改**，不要反复重试同一改动。
- **全量 ctest rc=8 的两种形态要分开看（#516）**：`Subprocess aborted` 既可能是**真失败**（断言失败），也可能是**退出期 abort**——用例 gtest 输出已是 `[ OK ]` / `[ PASSED ]`，进程却在退出阶段 `terminate called after throwing ... std::bad_alloc` 之类崩掉。二者同为 rc=8，处置完全不同：前者要修代码，后者是退出期 UB（曾经的一次实例是 `test_temp_dir.h` 的 `atexit` 回调跑在静态 vector 析构之后）。判据命令（看用例是否已 PASSED 再看退出期输出）：
  ```bash
  grep -nE 'Subprocess aborted|terminate called|std::bad_alloc' .cache/gate/test-*.log | tail
  ```
  ctest 默认不回显失败用例的输出（testPresets 未开 `outputOnFailure`），所以 `terminate`/`bad_alloc` 文本只在 `LastTest.log` 与 gate 日志里；`gate.sh` 现在会在失败摘录里单独标出 `Subprocess aborted` 命中（见脚本注释）。**注意不要把「退出期 abort」当成 known flake 直接重跑**——它可能是真 UB（#516 就是），重跑只是把假绿固化下来。

## 反模式（实际踩过）

- 审未提交工作区 → 审查期间工作区被改（含并行线提交），结论失效，提交后还要 amend。
- 审查期间继续 amend/改代码、或 verifier 没立即返回就重跑 → findings 对旧 commit 作废、重复审查（#93）。
- 并行 spawn 多个 verifier → 同一分钟给出相反结论，白跑一轮。
- `sleep` / `gh run watch` 等 CI、`gh run view --log-failed` 因 `~/.cache/gh` 只读失败 → 时间与上下文双浪费。
- **CI 绿就关 issue / PR 未合并就关 issue** → 下游卡住、PR 悬空与冲突返工（#91/#92）。
- **共享工作区留在 feature 分支 / 长期不提交的文档批次占着 `git status`** → 阻塞并行会话（#91→#92；ADR 0026–0030 从 10-22 挂到 10-23）。
- **把一次修复拆成多个 commit 反复 push** → 每个 commit 取消并重起 ≈35–40 分钟 CI（#93 取消 3 个 run；#252 在旧守卫下还串行等了两个周期 ≈56min）。
- 门禁命令接 `| tail`、`| head` → 退出码被管道吞掉；结论本身仍可从 verdict 行 / 分命令槽 `.cache/gate/last-status-<cmd>` 读到（`wait-ci.sh` 无兜底，别接）。判绿口径见本文 §2；`ledger` 槽永不放行推送（#316 AC2）。
- 用 bash `sleep` 等异步子代理 → 白等且触发重复工具提醒（#78 19 次 5028s、#81 10 次 2400s）；子代理完成会自动通知。
- 省略 issue close → 人工追问，下游 `blocked_by` 卡住。
- 共享工作区做并行票 → 提交父节点带上另一条线，push 时一并发布。
- `/tmp` 存跨调用状态 → 下次 bash 调用文件消失（DSH 沙箱每次调用隔离 `/tmp`；临时文件写 `.cache/`）。
