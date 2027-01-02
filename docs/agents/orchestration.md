# 多子代理编排（Lead 只编排 + 单票负责人 + 二级 reviewer/verifier）

> 用途：一轮多票（同一会话连跑 N 张票）时的分层与派发约定。**Lead 只编排、不写码**；每票一个**单票负责人**（L1，唯一负责 git / 门禁 / 提交的写者），L1 再派**二级 reviewer/verifier**（L2，默认只读；重活分工时可派 implementer，两类见 §1）。
> 分工：本文只写「谁做什么、怎么派」——七步流程序列在 [dev-loop.md](dev-loop.md)，审查模板/档位/工具路由在 [verifier-prompt.md](verifier-prompt.md)，冻结纪律与收尾动作在 [ticket-closeout.md](ticket-closeout.md)。这三处正文不在这里复制。
> 实测规模：2026-12-09 一轮串行 6 票（#694、#696–#700）零人工干预——root ≈40 次工具调用（24 bash + 8 `subagent` + 7 待办清单，另有 1 次未归类）、7h07m 里 97.4% 在等子代理，29 个 L2 全部 completed、审查 1–2 轮收敛。取证口径与原始日志见 `.cache/retro/2026-12-09-retro.md`（gitignore 的本机产物，此处只引用结论）。

## 1. 三层角色

| 角色 | 谁 | 写工作区 | 只做这些 | 调用预算 |
|---|---|---|---|---|
| **Lead** | 会话 root（DSH 树里名字就是 `lead`） | **不写受版本控制的文件**（`.cache/` 除外，见 §1） | 排票序、查台账与合并授权、写派发 prompt、派 L1、收报告、独立核 AC 勾选数与合并态、写波末 handoff | 非等待 ≤12 次/票（其中派发前路径级取证 ≤6；波级冷启动取证单列，见下）、等待：短票 ≤3 次/票，>30min 票按 `ceil(票墙钟/1800s)+1`（见下） |
| **单票负责人**（L1） | `subagent`，名 = `ticket-<n>` | **唯一写者**（git / 提交 / 门禁；implementer 只在互斥文件集内写） | git / 实现 / 门禁 / 派 L2 / 收审查 / `closeout.sh` / 勾 AC 关票 / 写本票 handoff | 不限，报告四段 ≤1200 字 |
| **二级 reviewer/verifier**（L2，只读，默认） | L1 派的 `subagent`，名 = `ticket-<n>/<role>` | 只读 | 双轴审查 / 只读验证，照 [verifier-prompt.md](verifier-prompt.md) 模板 | 步骤序写死，不设上限 |
| **implementer**（L2，写，必须唯一写者 + 互斥文件集） | 同上；仅当本票有可拆的独立文件集（后端 / 前端、CLI / webui 等）时派 | 写；文件集写进 prompt，且不与 L1 的写作用域重叠 | 按 L1 划定的文件集实现（代码 / 脚本 / 文档），照 [verifier-prompt.md](verifier-prompt.md) §4 模板 | 步骤序写死，不设上限 |

**L2 类别在派发 prompt 第一段声明**：`reviewer/verifier`（只读，默认）与 `implementer`（写）是两类，不声明 = 按只读派；声明 `implementer` 时同一段必须写**唯一写者 + 互斥文件集**，否则退回只读——2026-12-15 波 4 个实现型 L2（#859 后端/前端、#838 CLI/webui）都带这两条，0 冲突。

**调用预算口径（#895）**：2026-12-15 波 13 票实测 Lead 191 次调用中非等待 152 次 = **11.7 次/票**（bash 102 次里大量是派发前的写作用域取证与 `git log` 快照），旧值 ≤7 次/票与实测长期不符，改为 ≤12；其中派发前**路径级**取证 ≤6（波级冷启动一次性取证单列，见下），其余留给派发、收报告、核 AC 与合并态。

**预算口径（#914）**：① **冷启动一次性取证 vs per-ticket**——一波开波时的选票、读 spec / handoff、读设计稿、首次台账与工作区盘点、**路径级**写作用域预判是**波级一次性成本**，单独记在波末报告，不摊入 per-ticket 预算；**§2 每票派发前的复核**（台账/授权 + 工作区归属）仍须做，计入该票派发前的路径级取证（≤6）。per-ticket 非等待仍按 ≤12 次/票（含派发前 ≤6），记派发、收报告、核 AC 与合并态等。本波 Lead 冷启动 20 次调用里约 13 次属一次性（另有 4 次源码/CMake/test 级 recon 属越界，见 ②）。② **Lead 只做路径级预判**——写作用域的预期 `git diff --name-only` 集合、目录前缀、字面串 `git grep -l` 命中路径；**源码级 / CMake 级 / 测试级 recon 一律归 L1**（L1 读实现、查 test target、定最小正确落点；Lead 只验收状态、AC、CI 与子代理证据）。③ **长票 wait 预算**——`wait_agent` 单次 900–1800s，等待次数与票墙钟成正比而不是固定值：票墙钟 ≤30min 按 ≤3 次/票；>30min 用 `ceil(票墙钟/1800s)+1` 作为**预算上限**（2h 级票至少留 5 次；实际调用可更少，不以固定 3 次卡）。#906 实测 4 次 `wait_agent`（3 次 1800s 超时 + 1 次成功）共 7,199s、#907 3 次共 4,826s，均在预算内；超时后先 `list_agents` + 快照再继续只读准备（不是原样重等），等待与 L1 工作并行，不产生额外墙钟。

**串行波只有一个负责人**：L1 是这条线上唯一负责 git / 提交 / 门禁的人；implementer（§1）只在互斥文件集内写，仍由 L1 收口。跨票并行的判据（写作用域是否相交）在 [AGENTS.md](../../AGENTS.md) §五，本模式默认串行——串行时**不建 worktree**，L1 直接 `git switch -c <branch>`。

### Lead 的硬约束

- **不写受版本控制的工作区**：不用 `write` / `edit` 改受版本控制的文件、不 commit / push、不跑门禁、不改 issue 正文（勾 AC 也由 L1 做）。发现要改的地方 → 退回 L1，或记进波末报告，不自己动手。
  - **例外（#806）**：`.cache/` 是 gitignore 的本机工作区，Lead 可以写——派生票正文、PR 正文、handoff、复盘取证、`.cache/<wave>/env.sh` 都属于编排动作。本波 root `write` 3 次到 `.cache/issue-*.md`（派生票正文）是必要且合规的；旧措辞「不用 write/edit」字面禁止了它，已按此收窄。
- **不进实现细节**：派发 prompt 只写「本票性质摘要（≤8 行）+ 指针」，细节一律让 L1 读 issue 正文；**源码 / CMake / 测试级 recon 归 L1**，Lead 的派发前取证只到路径级（§2 第 4 条、预算口径 ②）。
- **触及 `apps/ctp/md/` 的票在波次内前置请示（#1269；顺序硬判据 #1307）**：排票时先看本波是否有票的写作用域触及 `apps/ctp/md/`（[AGENTS.md](../../AGENTS.md) §一 硬门禁 1 生产锁定）；有就**在波次启动时、或早于该票的串行轮次**把具体改动范围（路径 / 动作 / 边界）向用户请示确认。**顺序硬判据：先派所有不依赖它的票 → 再发 `ask_user_question`**（`ask_user_question` 是**阻塞调用**；先 ask 会把整波卡在等用户上，**不得**先 ask 使整波停摆；「所有」按本波排票与并发上限执行，见 AGENTS §五「8 核机器同时最多 2 条实现线」与 §1「串行波只有一个负责人」）；**请示期间其它非 md 票照常推进 / 不空等**（ask 前已派的非 md 票 L1 与等用户并行工作，ask 返回后立即补派剩余就绪非 md 票；未确认的 md 票仍不得派发），取得确认后再派该票。请示由 **Lead** 发起并向 L1 转达确认；§3 开工前置第 1 条保留为 L1 动手前的写作用域自查（L1 不能直接向用户提问），不另起一份请示口径。确认后由 **L1** 在动手前写 md-lock 标记 `python3 scripts/md_lock_marker.py write <issue>`（AGENTS §一 硬门禁 1 的机器守卫，口径不变）。依据：spec #1228 最终 retro C-1——#1239 的写作用域从拆票起即触及 `apps/ctp/md/`，Lead 直到串行排到才请示、空等 8,157s（2.27h），落在整波 19h16m 关键路径上（11.8%）。#1269 规则落地后复发：2026-12-30 #1291 补轮 Lead 13:17:11 先 ask（#1296 md-lock）阻塞 **8,243s**（2h17m22s，占补轮墙钟 22,863s 的 36%）、期间 0 工具调用；就绪且不触及 md 的 #1298 等到 15:35:59 才派（自身 3,523s）——证据 `.cache/retro/2026-12-30-wave-1291-final-retro-round2.md` C-1（本机 retro 产物，gitignore）。
- **AC 现取，禁复制**：`gh issue view <n> --json body -q .body | grep -c '^- \[ \]'` 取条数，正文交给 L1 自己读。**派发 prompt 与 spec 母票收口 prompt 里都不写「X 条 AC」、不复制清单**——#696 的派发 prompt 写「14 条 AC」而 issue 实为 12 条，spec 审查者为此花调用核对；#842 的收口 prompt 写死条数（数字恰好正确）仍是同一禁止形态，收口模板见 §3。
- **L2 的 prompt 必含硬要素（§4）**：按票裁剪步骤可以，但 §4 列出的硬要素一个都不能丢（清单只在 §4 维护）——L1 临场手写 L2 prompt（尤其母票收口时的一次性只读审计员）时会整段丢掉工具路由——本波 L2 的 5 条 `sed -n` 直打契约、17 条打 >200 行 docs 集中在这些 prompt 上（母票收口的 3 个只读审计员最集中）。派 L2 前读 [verifier-prompt.md](verifier-prompt.md) 是**触发型动作**，不是按需。
- **retro 派发指向 retro-evidence（#1187）**：派时段 / 波末 retro 子代理时，prompt 必须指向 [docs/agents/retro-evidence.md](retro-evidence.md) 与 `python3 scripts/retro_extract.py`（会话日志路径、`--session` / `--decompose` 用法以该文为准），**不要**建议或要求 session_search / session_event_search——本仓会话库大到该工具稳定 30 s 超时、零结果。
- **等，不轮询**：L1 完成会自动通知；串行波 `wait_agent` 的 `timeout_ms` 取 `900000`–`1800000`（900–1800 秒，完成 / 消息会**立即唤醒**，长超时不多等），**不要用 300s 步长轮询**——波 763 实测 root 88 次 wait / 77 次超时，根因是把 `job_output` 的 120–180s 分段口径外推到了 `wait_agent`（两工具语义的详述处是 [ticket-closeout.md](ticket-closeout.md) §8）；等待期做只读准备（下一票 issue 摘要、台账），不要 `sleep`。**`wait_agent` 超时返回 ≠ 子代理没在干活**——超时只表示「这一段没有新输入」，不是失败信号：先 `list_agents` 看子代理还在不在树上（`running` / `inactive` 都说明它还在），活着就接着做只读准备，**不要立刻原样重等**。retro #731 实测 9 次 `wait_agent` 超时里 **8 次是超时后立刻重等同一批还在跑的子代理，多付 1,013s**；#737 一票 4 次超时、`timeout_ms` 240→300→420→480 逐次加码共 1,440s，而加码本身不产生任何信息——子代理不会因为等得久就更快交付，交付时会有通知。
- **子代理静默结束 / `TOOL_ARGUMENTS_INVALID` 先核现场再 nudge，不重派**（#965，派发者 = Lead / L1）：子代理 turn 以无 tool-call / 无文本的静默状态结束（`outputTokens` 触顶后 reasoning-only，`turn/end reason=completed`），或报 `TOOL_ARGUMENTS_INVALID` 时，**不把它当失败重派**——先 `list_agents` + 核工作区 / issue / 产物现场（`git status --porcelain`、`gh issue view`、`.cache/` 产物是否已落盘），再用 `send_message` 给完整名 nudge，nudge 里写明「从现场继续 + **分段落盘**」（收口评论按 §3 收口模板分 3–5 段写 `.cache/<spec>-close-part-*.md`，每段约 ≤4 KB，再 `cat` 合并成 `<spec>-close.md`；禁止单次 `write` / `edit` 组装整份 30 KB 级评论，宿主会以 `TOOL_ARGUMENTS_INVALID` 终止且不落盘）。2026-12-17 波实测 5 例 reasoning-only 静默结束、4 例靠 nudge 恢复（见 §5）。

- **合并后 main 要有人看（#894）**：`wait-ci.sh --pr` 在 PR MERGED 后只多打回执行
  （`main run <id> <status>/<conclusion> <url>`；仍在跑时再跟一行「不等待」提示——**只回执、不等待**）
  ——这行是合并后唯一的信号，只看 `CI green` 等于没看 main。**每完成 1–2 票或每次换票前**跑一次单次快照
  （0 等待；退出码 0 绿 / 1 红 / 2 无 run 或错误 / 3 仍在跑）：

  ```bash
  ./scripts/wait-ci.sh --status --branch main
  ```

  这是「最新 main run 的周期冒烟」，**不替代**每票合并后的 `--status --sha <squash-sha>` 快照（见下「合并后验收独立核对」；`--branch main` 只取最新一个 run）。
  红 → `./scripts/wait-ci.sh --rerun-failed --run <id>`（flake 取证；绿了按
  [flaky-tests](flaky-tests.md) 规则 1/2 登记，别停在「重跑绿」）或按红修复，**不叠加下一票**——
  AGENTS §五.3「CI 红先修红、不叠加新改动」在合并后才真正缺少落点，这条补的就是它。
  波末逐条过本文件 §6 checklist。

- **合并后验收独立核对（#914）**：每票合并后不能只读 L1 报告与 handoff——按下面命令块独立核 issue 状态、AC 勾选/未勾计数、PR MERGED 与 main run 快照（`--status` 0 绿 / 1 红 / 2 无 run 或错误 / 3 仍在跑）。**`gh pr view` 与 `wait-ci.sh --pr` 用 PR 号（取 closeout 输出 / PR 链接），禁止用 issue 号查 PR**（#906/#907 两次 `gh pr view 906/907` 报 GraphQL `Could not resolve to a PullRequest`）。

  ```bash
  # <n> = issue 号；<PR#> = closeout 输出的 PR 号；<squash-sha> = main 上该票的 squash 提交
  gh issue view <n> --json state,body -q '"state=" + .state'
  body="$(gh issue view <n> --json body -q .body)"
  printf 'AC checked=%s open=%s open_wait=%s\n' \
    "$(printf '%s\n' "$body" | grep -c '^- \[x\]')" \
    "$(printf '%s\n' "$body" | grep -c '^- \[ \]')" \
    "$(printf '%s\n' "$body" | grep -c '^- \[ \] ⏳')"
  gh pr view <PR#> --json state,mergedAt,mergeCommit -q '.state, .mergedAt, .mergeCommit.oid'   # 必须 MERGED
  sha="$(git log --first-parent --format=%H --grep="(#<n>):" -n 1 main)"
  ./scripts/wait-ci.sh --status --sha "$sha"   # 0 绿 / 1 红 / 2 无 run 或错误 / 3 仍在跑
  ```

  `./scripts/wait-ci.sh --status --sha <squash-sha>` 是**单次快照**（0 等待）：exit 3（`in_progress`）或 exit 2（无 run / 取数错误）**按实记录并交 Lead 复核**，**不等待** main CI——不要跑 `./scripts/wait-ci.sh --run <main-run>` 等绿（main 重测同一 tree 拿不到新信息；规则与代价见 [ticket-closeout.md](ticket-closeout.md) §5）。**`sha` 行取自本地 `main`**，需本地已 `git pull --ff-only`；本地未 pull 时可直接把 GitHub 上该票的完整 40-hex squash sha（如上面 `gh pr view` 的 mergeCommit oid）传给 `--status --sha`（#1153：完整 40-hex 无需本地存在该 commit；短 sha 仍需本地可解析）。docs-only 票（PR 只改 `docs/**`、根目录文档等命中 `ci.yml` push 侧 `paths-ignore` 的路径）合并后没有本票 main run：exit 2 记「**无 run（docs-only 预期）**」，**不得**把 `./scripts/wait-ci.sh --status --branch main` 返回的其它 commit 的 run 当作本票 main run（#904 曾误把 #911 的 run 写成本票 main run）。L1 侧同一口径见 [ticket-closeout.md](ticket-closeout.md) §5 / §6 与本文件 §3 step 8。

## 2. 派发前 checklist（任一条未定就不派）

1. **台账与授权**：`python3 scripts/check_ledger.py --issue <n>`（R4/R6：`## 拍板记录` + AC 项）+ `python3 scripts/check_ledger.py --issue <n> --authorization`（输出 `auto` / `manual`；spec 母票无 PR 落地的 `不需要` 解析为 `not_required`，不走 `closeout.sh`，见 [ticket-closeout.md](ticket-closeout.md) §6）——缺授权或 AC 则在派发前问一次或补写（[ticket-closeout.md](ticket-closeout.md)「开工前置」）。
2. **工作区归属检查**：`git branch --show-current` + `git status --porcelain` + `git worktree list` 三条一次跑完——**分支不是 `main`、或 `status` 有输出、或 `worktree list` 里出现本票以外的 worktree** → 主工作区被另一条线占用，**不要在这里 `git switch -c`**，改走 §3「worktree 变体」（一票一 worktree）。别靠记忆或上一轮的状态：本波 #885 实测 22:11 用 **1 次 bash** 检出占用（实际命令还带 `git log` / `gh issue view`），22:13 派 #850、23:37 才回主工作区；`git worktree list` 一并跑，是因为另一条线可能只在 worktree 里、前两条命令看不出来。被占仍留主工作区就是双写，进 worktree 则要提前把 ≈28 min 冷构建预算告诉 L1（§3）。
3. **AC 现取**：条数用 §1「AC 现取，禁复制」那条命令现取；不凭 issue 标题、不凭上一票的记忆。
4. **写作用域**：写成 `git diff --name-only` 的预期集合（文件或目录前缀），逐条列进 prompt。**Lead 只做路径级预判**（命中路径 / 目录前缀 / 字面串 grep 结果）；源码级、CMake 级、测试级 recon 归 L1，不占 Lead 派发前预算（§1 预算口径）。与相邻票相交就串行化。**先列全本票「直接后果」的 docs / 注释**——改了 X 就要一起改引用 X 的 Y（文档、模板、脚本注释都算）：#739 一票为此 **4 次**请示写作用域（976+778+726+1,007B 的往返），其中 **3 次是同一批文档的机械漂移**，本该在派发时一次列完。判据是「本票改了什么 → `git grep -n '<被改的字面串>'` 的全部命中里，哪些必须同票修」，而不是等 L1 遇到再回来问。**本票要落地 `pending-symbol` 时**：先 `git grep -n 'pending-symbol: .*(#<n>)' -- docs/frame_contracts` 枚举全部命中文件，把文件清单写进写作用域（同一符号出现在多份契约时各文件各自标注，见 [general.md](../frame_contracts/general.md) §11.4）——只列主契约会漏：#1005 只列了 `process.md`，6 条 stale 标记留在 `rest.md` / `webui-ws.md`。
   **他票 `pending-symbol` 提前 stale**：本票实现若让他票（`#<m>`）的待实现标记提前失效（符号进入代码 token 索引后，`scripts/check_docs_links.py` 按 [general.md](../frame_contracts/general.md) §11.4 机械判红，**不为保住标记让检查红、也不留标记等后票**）：① 按 #806 最小正确落点当场**删除**该标记，只删因本票实现而 stale 的那几条，**不把本票写作用域扩到该票的全部标记**；② 在本票 issue 评论登记「票号 + 符号 + 命中文件 + 为何本票先落地」；③ 在本票 handoff 给该票留一句（提醒标记已删、勿重复删）。把 `#<m>` 代入本项上文（#1018）的枚举命令逐票查当前待实现标记即可，不在此复制。可复算实例：**#1006→#1007** 三条 `restart_pending`（`docs/frame_contracts/process.md` / `rest.md` / `webui-ws.md`，随 `d17f669c` 删除，登记于 #1006 评论 `#issuecomment-7898271545`）；**#1008→#1009** 一条 `config_too_large`（`docs/frame_contracts/rest.md`，随 `edc050ce` 删除，登记于 #1008 评论 `#issuecomment-7901563401`，并在 #1008 handoff 提醒 #1009 勿重复删已不存在的标记）。
   **清单是预判、不是穷举（#806）**：Lead 在派发时不可能知道最小正确落点。本波 #801 第 5 项预判 `apps/ctp/td/*`、实际落 `apps/webui/td_data_controller.cpp`；#802 需补 `docs/components/dztd_ctp.md` 的 ext 键登记——两票 L1 都自行扩围并登记，结果正确。模板已写「清单外可改 + 登记」的例外（§3），Lead 派发时不要用「其它文件一律不碰」把 L1 逼成「要么违规、要么返问」。
5. **分支名**：`<type>/issue-<n>-<slug>`；`<type>` 白名单与判定在 `scripts/check_branch_name.py`（`setup.sh` 开头早检，见 [AGENTS.md](../../AGENTS.md) §五），**不要在本文另抄一份**。
6. **门禁档**：代码票整轮 `./scripts/gate.sh closing`（依次 build→test→preflight，首败即停）；纯文档/脚本票 `./scripts/gate.sh preflight --c-only`（[ticket-closeout.md](ticket-closeout.md) §2）。
7. **证据路径**：拆票完成时的 `.cache/handoff/<date>-design-close.md`（设计→实现交接，三项必备内容与文件命名见 [dev-loop.md](dev-loop.md)）+ 上一票的 `.cache/handoff/<date>-<n>-close.md`（本票要接的接缝）+ 本票契约节（`contract_slice.py <stem> §N`）+ 相关 ADR。
   **缺失 fallback（#806）**：该文件不存在 = 设计会话漏写（#783 规则落地当天 #786 就漏了：设计会话 13:54 读过规则，18:29 收尾仍未写）。此时**不要**去考古会话日志，直接从 spec 正文头部取设计侧事实（设计定稿来源 / 术语（GLOSSARY 词条）/ 相关 ADR / 证据基础）——#786 的 spec 头部就带齐了这些，实现波零考古成本；把「design-close handoff 缺失」记进波末报告即可，不影响开工。
8. **二级子代理建议**：默认「并行派 2 个（standards / spec）+ 收敛后一轮只读验证」；纯 `docs/` 小票至多 2 个（[ticket-closeout.md](ticket-closeout.md) §1 第 13 条）。这条要写进 prompt，L1 不会自己猜。
9. **报告格式**：四段 ≤1200 字（模板末段），写明「给 Lead」；**必含门禁数字 / PR / AC 计数**——2026-12-15 波 13 份实测 643–1175 字符（中位 844）、四段结构 13/13 保持，旧上限 ≤300 字 0/13 合规，故按实测上界定 ≤1200。
10. **模板现取（#924）**：本波内若有票改动了本文件 §3/§4（如 #914 / #919 类 docs 票），派下一票前必须重新跑 `python3 scripts/contract_slice.py docs/agents/orchestration.md §3` 取模板，**不复用早先票的 prompt 快照**——#919 合并后 Lead 未重取 §3，#909 / #910 / #911 的 step 7 仍是 #914 版（缺 #919 新增的 team_task 口径，靠 L1 自读文档兜底）。
11. **md-lock 请示顺序（#1307）**：本波有票的写作用域触及 `apps/ctp/md/` 且**尚未取得用户确认** → **先派所有不依赖它的票，再发 `ask_user_question`**（阻塞调用；不得先 ask 使整波停摆；并发按本波排票与上限执行）；已 ask 且仍无确认 → **ask 返回后立即补派剩余就绪的非 md 票，禁止空等**（ask 前已派的非 md 票在等用户期间照常工作；未确认的 md 票仍不得派发），取得确认后再派该票。顺序口径、`#1291` 补轮空等实例与证据见 §1 md-lock 条；波末核对见 §6 第 5 条。

## 3. 单票负责人 prompt 模板

复制下面整块，机械替换槽位即可派发。`<...>` 槽位只有这些：**票号、票标题、本票性质摘要（由 Lead 起草 3–8 行）、写作用域、分支名（提交 `type` 取它的第一段）、门禁档（代码票 / 纯文档脚本票二选一）、证据路径、母票收口声明（最后一张子票的 retro 先行波次写 `Lead（最终 retro 后）`，否则写「无」）**——其余文字整块照发，不需要再改。**handoff 的日期由 L1 执行时 `date +%F` 现取，Lead 不预填**（retro P3-1：9 份 handoff 中 6 份写于 12-11 仍叫 `2026-12-10-*`，根因就是它曾被列成槽位）。命令里的 `<stem>` / `<run-id>` / `<PR号>` / `<PR#>`（两者同义，PR 号取 closeout 输出末尾的 `PR:` 行）是**执行期**才填的实参（L1 自己按当场命令补），不需 Lead 预先填。主工作区被另一条线占用时先读本节末「worktree 变体」；spec 母票收口用本节末的专用模板——两者都是变体，不替换本节正文。

```text
你是 dztrader 仓库（工作目录 /data/projects/dztrader）的**单票实现负责人**，负责 GitHub issue **#<n>**：`<票标题>`。

你是一条**串行实现线**上当前唯一的负责人与提交者：同一时刻没有其他票的 agent 会写这个仓库；你派出的 implementer 只在你划定的互斥文件集内写，git / 门禁 / 审查 / 提交仍全部由你负责。你只改下面「写作用域」列出的路径，不碰其它票的范围。你下面可以再派二级子智能体（`subagent` 工具）——这是本环境的建议做法，重活派给它们。

## 用户授权（重要）
用户已明确授权：**遇到需要拍板的问题，按最佳实践 / 本仓惯例 / 主流方案自行决定**，记录决策依据，不要停下来等用户。真正的硬阻塞（需用户确认改 `apps/ctp/md/`、凭证/网络不可用）才在最终报告里标 BLOCKED。用户还要求：尽量用二级子智能体、最小化你自己的上下文占用。

## 本票性质（issue 正文是完整 spec，必须逐条读；本段只是导读）
<Lead 起草 3–8 行：交付什么、边界在哪（明确不做什么）、关键拍板口径>
- **AC 条数与清单以 `gh issue view <n> --json body -q .body` 现取，本段不写数字、不复制清单**（复制过的数字曾与 issue 不符，spec 审查者为此花调用核对）
- 证据路径：<契约节 / 上一票 handoff / 相关 ADR>
- **母票收口声明**：<仅当本票是某 spec 母票的最后一张子票时填；retro 先行波次写 `Lead（最终 retro 后）`（**机器豁免只认母票正文**，Lead 必须同时写进母票 `## 拍板记录`；只写本槽位则 `gate.sh ledger` 仍报 ERROR），其余写「无」；未声明或写 `末张子票 L1` 时默认由末张子票 L1 收口>

## 写作用域（只允许改这些路径，其它文件一律不碰）
- <path 1>（<改动性质>）
- <path 2>（<改动性质>）

**例外：最小正确落点 / 直接后果文档在清单外时，可以改，但要登记**（#806）。上面的清单是 Lead 的**预判**，不是穷举——定位之后若发现改动必须落在清单外（本波 #801 的最小正确落点是 `apps/webui/td_data_controller.cpp` 而非预判的 `apps/ctp/td/*`；#802 需补 `docs/components/dztd_ctp.md` 的 ext 键登记），按下面三条做：
1. **改**：最小正确落点优先于清单字面；不要为了守清单把修复塞进错误的位置，也不要停下等 Lead 往返（串行波里 Lead 可能不在线）。
2. **登记**：在 issue 里留一条评论写清「预判落点 → 实际落点 + 依据（grep / 审查 finding）」；最终报告「风险与现场」段逐条列偏差。
3. **不扩到两跳以外**：例外的边界是本票交付 + 它的直接后果文档/测试；相邻功能、无关注释、他人并行线文件仍然不碰。`apps/ctp/md/` 仍需用户确认（AGENTS §一 硬门禁 1），没有例外。

**第二个例外：flake 登记行**。撞到 flake 时 `docs/agents/flaky-tests.md` 的登记行是 **flaky-tests 规则 2 的强制义务**，与本票改动是否相关无关、不受本写作用域清单限制（见该文件「登记载体」段）；不要因为「不在清单里」而跳过登记。

## 硬性流程（仓库文档是唯一真相源，必须自己读）
1. **开工前置**：完整读 `gh issue view <n>`（正文 + 评论）、`AGENTS.md`、`docs/agents/dev-loop.md`、`docs/agents/review-checklist.md`；**两份长文档按节取、不要整份 read**——先用 `python3 scripts/contract_slice.py <stem> --outline` 看节号，再按本票需要取：`python3 scripts/contract_slice.py docs/agents/ticket-closeout.md §2`（门禁）/ 同命令 `§8`（沙箱与等待）/ `§1`（冻结与审查）、`python3 scripts/contract_slice.py docs/agents/verifier-prompt.md §1`（Standards）/ `§2`（Spec）/ `§4`（实现类）/ `§5`（盘点类）。**整读的代价与现取口径**：整读量用 `wc -c docs/agents/ticket-closeout.md docs/agents/verifier-prompt.md` 现取；按节量用 `python3 scripts/contract_slice.py <stem> §N | wc -c`（该工具**只收仓内相对路径**，绝对路径直接报 `target must be a repo-relative path`）；要量历史版本就先 `git rev-parse <base>` 现取本票基线，再 `git show <base>:<path> | wc -c`，按节量历史版本则先落一份仓内副本：`git show <base>:<path> > .cache/x-base.md && python3 scripts/contract_slice.py .cache/x-base.md §N | wc -c`（用完删）——**按节读通常约为整读的 1/4–1/10**（个别大节约 1/4、小节可低于 1/10），量级关系比具体字节数稳定；具体字节数每票开工时用 `wc -c` 现取，不在本模板写死（verifier-prompt §5 与本节 §5 反模式表只留指针）。retro #731 实测 `ticket-closeout.md` 整份 read **11 次 = 215KB**、`verifier-prompt.md` 整读 **6 次 = 86KB**，而两份**都有编号节、都能切**。（retro §2 P1-4 引的「整读 31KB + 9KB」是 12-09 版本文档的旧值，别再用；retro 取证界 `f771c288` 上 tc 是 67,222B，之后 #753 又加了 ~1KB——**引字节数前先重量，别引二手值**。）读契约用同一工具（`python3 scripts/contract_slice.py <stem> §N`，**禁止按行号读契约**）；查字面串用 `git grep`。**再看一眼本票写作用域是否触及 `apps/ctp/md/`**——触及就按 AGENTS §一 硬门禁 1 / §1 的 md-lock 口径：**Lead 已取得用户确认（派发 prompt 或 issue 写明）→ 动手前只写 marker（`python3 scripts/md_lock_marker.py write <n>`）；否则不向用户提问、不编辑，BLOCKED 交 Lead**（#1269 / #1298 收敛口径；#735 写完才发现、回退、HEAD 变，2,116s 全链里 1,382s 白跑——口径与取证见 retro #731 §2 P2-4，`.cache/retro/2026-12-10-wave-731-retro.md`）。
2. **同步与分支**：**当前已在 `main` 上时不要执行 `git fetch origin main:main`（git 会 exit 128：refusing to fetch into checked-out branch），直接 `git pull --ff-only`**；仅在 feature 分支上执行 `git fetch origin main:main && git switch main`（先快进本地 main 引用再切换；`git fetch <remote> main:main` 对非快进默认拒绝，不会强推本地 main）——旧写法先切到旧 main 再由 pull 重放会把文件写两次，mtime 抖动让下一票 `gate.sh closing` 重编上一票改动面（#1196 现场：本机 Linux x86_64 / GCC 13 / Release 单次 `gate.sh closing` 的 build 步，日志 `.cache/gate/build-20261226-225515-7.log` 实测 429 动作 / 230 编译 / 193 链接 / 约 5.5 min）；确认干净；建分支 `<branch>`。
3. **实现 / 写作**：外科手术式，只改写作用域内的路径。
4. **TDD（先红后绿）**：本票有可测 seam 时，**加载 `tdd` 技能**，按父 spec「Testing Decisions」、票正文或 handoff 中已确认的测试接缝（取最具体者；无父 spec 时从票正文/handoff）先写失败测试再实现；报告里给一条**反向验证（旧红 → 新绿）**——先让旧实现 / 旧规则在测试或探针上复现红，再让本票改动转绿（`python3 scripts/mutation_probe.py` 变异探针、`--selftest` 复现历史红、注入确定性失败都算）。把实现交给 implementer L2 时，把同一测试接缝与先红后绿要求写进它的 prompt；L1 仍是该票 owner，红绿运行与取证归 L1（L2 按 §4 不跑 build/test）。没有可测 seam（纯文档 / 纯配置）就写「**tdd 不适用**」+ 一句理由。**有意取红**的命令（反向验证拿旧实现复现红、复现历史失败等）前加 `DZ_EXPECT_RED=1`（例：`DZ_EXPECT_RED=1 python3 -m unittest ...`）——`retro_extract` 条目保留但标 expected，不混进交付失败（中途 retro C-3）。验收看的是可核产物（反向验证证据），不以是否调用技能本身判绿。
5. **审查**：读 `docs/agents/verifier-prompt.md` 后**并行派 2 个二级子智能体**做独立双轴审查（standards / spec），只收结构化报告并修复；冻结纪律与轮次口径按 `ticket-closeout.md` §1；派 L2 时把 **`ticket-<n>`** 这个完整名写进 prompt 作为 interim 收件人，并在 **prompt 第一段声明 L2 类别**（§1：`reviewer/verifier` 默认只读；`implementer` 必须写唯一写者 + 互斥文件集，且不与 L1 的写作用域重叠）。**所有 L2 prompt 都必须按角色套用 `docs/agents/verifier-prompt.md` 的对应骨架**（审查类 §1/§2/§3、实现类 §4、盘点类 §5）——**包括 recon/evidence 等一次性只读 helper，它们同样走 §5 骨架，不得因「简单盘点 / 证据梳理」临场手写短 prompt**；硬要素一个都不能丢（清单只在 §4 维护）。**任何 L2 prompt 同样禁止写死 AC 条数（含「约 N 条」）**，条数由 L2 从 issue 正文现取（反例见 §5）。派完后用 **`wait_agent`** 等：串行波 `timeout_ms` 取 900–1800 秒（完成 / 消息会立即唤醒，见 §1「等，不轮询」）；超时先 `list_agents` 再继续只读准备，**不要原样重等**。
   **给 L2 的材料与消息（#806，#790/#792 实测）**：① `send_message` 给 L2 必须用**完整名 `ticket-<n>/<你给它的 name>`**——短名（`impl-frontend-790`）返回 `subagent ... is unavailable`，#790 为此白付 4 次调用；② 交给 L2 审的 diff / 上下文材料落仓内 **`.cache/`**（如 `.cache/r<票>_full.diff`），**不要写 `/tmp`**：每次 bash 调用是独立 namespace，下一调用的 `read` 报 `not found`（#792 实测），AGENTS §五已有同一条通则。
6. **门禁**：**整轮 `closing` / `preflight --c-only` 只在审查收敛、所有修复 commit 已提交后的最终 HEAD 跑一次**（规则本体见 `ticket-closeout.md` §2 #711）；且**先完成 step 7 的 AC 勾选与 `python3 scripts/check_ledger.py --issue <n> --strict --closing` 预检**，再在最终 HEAD 跑整轮门禁——预检报收尾期悬空承诺（活跃文档仍以承诺语气指向本票）时，先提交 docs 修复 commit 再跑整轮（否则先跑的整轮会被这次 commit 作废）；审查前、预检前不要跑整轮。<门禁档二选一——代码票：收尾整轮 `./scripts/gate.sh closing`（build→test→preflight，首败即停）；纯文档/脚本票：`./scripts/gate.sh preflight --c-only`>——判绿看 `gate: OK` 行或分命令槽，**禁止 `| tail` 吞退出码**。**票含 `- [ ] ⏳` 验收项（真浏览器 / 真栈 / 布局 smoke 等）时**：先按 `ticket-closeout.md` §8 用 `./scripts/gate.sh build`（或定向 `--target`）刷新 build/web 产物、完成验收并把验收修复 commit 落盘，再在最终 HEAD 跑一次 `./scripts/gate.sh closing`；不要用 closing 的 build 兼作验收前置（规则本体见 `ticket-closeout.md` §2 #711 / §8）。
7. **收尾前先勾 AC（有证据的）**：按 `ticket-closeout.md` §6「关闭前勾选验收标准」回 issue 正文把已有证据的 AC 逐条勾成 `- [x]`；需 CI/合并证据的项保持 `- [ ] ⏳`（R6 跳过带 `⏳` 的未勾项）——**不要留未勾且未标 `⏳` 的 AC**。派过并行写者的票，**closeout 之前**先跑 `team_task_list` 确认本票任务无 `pending` / `in_progress`（L1 自身任务先自行 `complete`；成员任务由成员自己收尾，L1 不能代改——先催齐成员，不带进 closeout；`ticket-closeout.md` §1 第 7 条）。然后跑 `python3 scripts/check_ledger.py --issue <n> --strict --closing` 确认票级台账通过（R4/R6 + 收尾期悬空承诺预检；`closeout.sh` 第 1 步跑同一检查，未通过会拒绝 push/PR）。通过后走收尾唯一入口：`./scripts/closeout.sh <n> --review-axes standards,spec --pr-body-file .cache/pr-<n>.md`（`--pr-body-file` 新建 PR 时必需；可重入；失败按错误文案补救，不手工串 push / PR / merge）。issue 标题带 `<type>(#<n>):` / `<type>:` / `<type>(<scope>):` 前缀时脚本自动派生 PR 标题（第三种 scope 形态丢弃 scope、类型取标题第一段；派生后仍走 squash 长度校验，超长照旧显式传 `--title`）；标题不匹配这三种可派生形态（纯主题标题等）时显式传 `--title "<分支第一段>(#<n>): <主题>"`（类型取分支第一段，与提交信息同口径，`<主题>` 为去掉既有前缀后的标题正文；#863 的「不按分支名猜」口径不变）。**PR 号取 closeout 输出**（输出末尾的 `PR:` 行，含 `#<PR号>` 与 PR 链接；不是 issue 号）；等 CI 用 `./scripts/wait-ci.sh --pr <PR号>` **后台作业**；取结果用 **`job_output(wait: true, timeout_ms=120000–180000)`** 分段等——`wait` 必须显式给（默认 `false` = 立即返回 = 轮询）；CI 红用 `./scripts/ci-log.sh <run-id>`。
8. **合并后**：确认 PR MERGED（按 §1「合并后验收独立核对」的命令块：`gh issue view <n> --json state,body` + AC 勾选计数 + `gh pr view <PR#>` MERGED + `./scripts/wait-ci.sh --status --sha <squash sha>` **单次快照**）→ **exit 3（`in_progress`）或 exit 2（无 run / 取数错误）按实记录**（docs-only 写「无 run（docs-only 预期）」，不得用 `--status --branch main` 的其它 commit run 顶替）**并交 Lead 复核，不等待 main CI（不要跑 `wait-ci.sh --run <main-run>` 等绿；见 `ticket-closeout.md` §5）** → **只回正文补勾需要 CI/合并证据的 AC 项**（无证据的不勾；真机/人工项保持 `- [ ] ⏳`）→ 按 `ticket-closeout.md` §6 **先评论后关单**。**PR 号取 closeout 输出，禁止用 issue 号查 PR**。提交信息 `<type>(#<n>): ...`（`<type>` 取分支名的第一段）、标题 ≤72 字符。**关完本票再跑 `./scripts/gate.sh ledger`**：若它以「spec 母票可收口」点名某张 spec 母票（标题 `[spec]` / `spec:`）——① 母票 `## 拍板记录` 写了 `Lead（最终 retro 后）` → **不要**勾选 / 评论 / 关闭母票，只在关闭评论、最终报告与 handoff 记「spec 母票 #N 待 Lead 在最终 retro 无新票后收口」（`gate.sh ledger` 对此只输出 `[INFO]`、exit 0，不代表 L1 可自行关闭）；② 正文未声明但本派发 prompt 的「母票收口声明」写了 `Lead（最终 retro 后）` → 仍**不要**自行关闭母票，只在报告 / handoff 记「待 Lead 补正文声明后收口」并回报 Lead（机器豁免只认母票正文，只写 prompt 时台账仍报 ERROR、exit 1）；③ 两处均未声明或写 `末张子票 L1` → 按 `ticket-closeout.md` §6「spec 母票收口」立即收口母票（默认行为不变，#1298）。
9. **收尾工作区**：同步口径同 step 2（当前已在 `main` 上则 `git pull --ff-only`，**不要** `git fetch origin main:main`；仍在 feature 分支则 `git fetch origin main:main && git switch main`；旧写法两次重放的 mtime 抖动代价见 step 2 的 #1196 证据），`git status` 干净；写 `.cache/handoff/$(date +%F)-<n>-close.md` 交接（日期执行时现取；给下一票：接缝 + 验证 recipe + 环境断言取证）。**环境断言的编译器取实际构建编译器**：`grep -m1 '^CMAKE_CXX_COMPILER:' build/linux/x86_64/Release/CMakeCache.txt` 或 `build/linux/x86_64/Release/compile_commands.json` 首条命令的编译器，**不要用 PATH 默认 `g++`**（中途 retro C-2 / 最终 retro C-5：本波实际构建 `g++-13`，PATH 默认 `g++` 15.2.0）。若本票是最后一张子票且母票声明 `母票收口：Lead`，handoff 记「spec 母票 #N 待 Lead 收口」（不自行关闭母票，见 step 8）。

## 上下文纪律
- 重活派二级子智能体：既有实现探索、独立审查、spec 符合性核验、大范围日志/文档盘点。你只保留决策与集成结论。
- 二级子智能体默认**只读**；必须写时显式划唯一写者与互斥文件集，git / 门禁 / 审查 / 提交统一由你负责，禁止两个 agent 同时改同一文件。
- 长任务用后台作业；不把大段构建/测试日志读进上下文。
- 不做 retro；不顺手重构无关代码；发现应另开票的问题只写进报告。

## 最终报告（给 Lead，中文 ≤1200 字，只写下面四段，必含门禁数字 / PR / AC 计数，不写散文）
1. **交付**：branch / commits（sha + 标题）/ PR# / merge state / CI 结论；
2. **证据**：门禁数字（build / test / preflight 或 preflight --c-only）/ 反向验证（旧红→新绿）或「tdd 不适用」/ AC 逐条勾选状态 / 双轴审查结论（轮次 + BLOCKING 数）；
3. **拍板记录**：你自行决定的事项 + 一句依据（2–5 条）；
4. **风险与现场**：残留风险 / 待后续票 / 工作区状态。
现在开始。
```

### worktree 变体（主工作区被另一条并行线占用时）

§2 第 2 条检出「被占」时，本票在 **worktree** 里做：模板正文不变，只把下面这段追加进派发 prompt（并覆盖模板「同步与分支」「收尾工作区」两条的路径口径）。**worktree 不是默认形态**——串行波单写者仍在主工作区直接 `git switch -c`（§1）。

```text
## worktree 变体（本票所有写者都在 worktree 内）
- 建：先 `git -C /data/projects/dztrader fetch origin main`，再
  `git -C /data/projects/dztrader worktree add /data/projects/dztrader/.agents/worktrees/<branch> -b <branch> origin/main`
  ——**起点用 `origin/main`、不要用本地 `main`**：并行线占用主工作区期间本地 `main` 不会刷新、会落后 `origin/main` 多个 squash（retro4 取证界：`origin/main = daaa0f03`、本地 `main = cf75f102`；#1334 执行时两者尚相等）；也不要动主工作区（它的未跟踪文件 / WIP 不 stash、不 reset）。
- setup（按门禁档分叉）：**代码票** `cd /data/projects/dztrader/.agents/worktrees/<branch> && ./scripts/setup.sh`（conan 缓存跨 worktree 共享），本票门禁含前端时再 `mkdir -p <repo>/.cache/npm && cd apps/webui/frontend && npm_config_cache=<repo>/.cache/npm npm ci`（`<repo>` 取主仓或 worktree 根；`~/.npm` 只读时手工 `npm ci` 不回退，缓存位置与脚本自动回退见 [build-appendix](build-appendix.md)「npm 缓存」；禁止 `ln -s` 指主仓 `node_modules`，AGENTS §五）；**纯文档 / 脚本票（门禁 `preflight --c-only`）不跑 `setup.sh`**——半构建树（只有 configure、没有全量构建）上 `[27] ci shards coverage` S8 会让分片目录全报 `ctest finds 0 tests`（`_tests.cmake` 是 POST_BUILD 产物），根 `compile_commands.json` 失配也会再假红（#1338 实测：只移走 `build/` 仍红、连根 `compile_commands.json` 一并移走才绿）；已跑过就先 `./scripts/clean.sh` 回到 configure 前状态（连带删 `build/`、`install/`、`compile_commands.json`），该状态下 `[24] include hygiene` / `[27] ci shards` 按 SKIP 口径（缺编译数据库 / 缺 `shards.json` 时显式 SKIP，不是静默通过），其余步骤全绿（#1338、#1337 实测）。
- 口径一致：与 `AGENTS.md` §五「Worktree 与 Git 禁令」一致——建树起点用 `origin/main`（不是本地 `main`）、代码票跑 `setup.sh` 而纯文档 / 脚本票不跑（AGENTS §五只留简短口径 + 指向本变体；半构建树假红与 SKIP 口径、`DZ_VERIFY_ROOT` 验证栈、收尾路径的 recipe 细节只在 §3 本变体详述）。
- 预算：worktree 是冷构建——#850 实测 `worktree add` 42s + `setup.sh` 8s + `npm ci` 19s、**冷构建 1685s ≈ 28 min**，
  该票 gate 墙钟 46.2 min（同类票在主工作区 11.6 / 13.6 min）。纯文档票不付这笔（`preflight --c-only` 无构建面）。
- 路径：**所有 `write` / `edit` / `apply_patch` 用 worktree 绝对路径**
  （`/data/projects/dztrader/.agents/worktrees/<branch>/...`）——相对路径按**会话工作区（主仓）**解析，#850 的 L1
  因此把 `SyncSwitch.vue` 写进主工作区（2 次还原 + 1 次改回绝对路径，共 3 次 bash）。`read` / `grep` 与 bash 的 `workdir` 同样指向 worktree，
  否则读到 / 改到主仓。
- git / 门禁 / closeout 全在 worktree 里跑（bash 的 `workdir` 指 worktree）：`./scripts/gate.sh ...`、`./scripts/closeout.sh ...`。
- 验证栈 / 真浏览器验收：worktree 内起隔离栈时显式传 `DZ_VERIFY_ROOT=/data/projects/dztrader`——`.dztrader_dev/`（configs / db）只在主仓，默认 root（worktree 自己）会报 `verify-stack: error: missing dev config: .../.agents/worktrees/<branch>/.dztrader_dev/...`；`DZ_VERIFY_ROOT` 是 `.cache/verify_run` / `.cache/verify_home` 的 project root，口径见 `scripts/verify_stack.py --help`（#1314 实测加 `DZ_VERIFY_ROOT=/data/projects/dztrader` 后成功）。
- handoff 写**主仓**绝对路径：`/data/projects/dztrader/.cache/handoff/$(date +%F)-<n>-close.md`——worktree 的 `.cache/`
  随目录删除，下一票从主仓找不到。
- 标记回收：合并后、`git worktree remove` **之前**，把 worktree 的标记复制回主仓：
  `cp /data/projects/dztrader/.agents/worktrees/<branch>/.cache/review/<n>-*.done /data/projects/dztrader/.cache/review/`
  ——#850 实测 worktree 删除后两轴标记在主仓与 worktree 都不存在；`closeout.sh` 在 worktree 的 HEAD 落标记，
  不复制等于验证物证丢失。
- 收尾：从主仓 `git worktree remove /data/projects/dztrader/.agents/worktrees/<branch>`；回主仓后已在 main 上则 `git pull --ff-only`，若仍在 feature 分支则先 `git fetch origin main:main && git switch main`（同步口径与 mtime 抖动理由同 step 2），
  保持主工作区干净；本地分支删除走 ticket-closeout §7 的 `update-ref` 路径（squash 合并下 `-d` 必报 not fully merged）。
```

### spec 母票收口 prompt 模板（Lead / 一次性收口子智能体）

spec 母票不以 PR 落地，**不走 `closeout.sh`**；收口动作是「只读审计 + 评论 + 勾选 + 关单」，判据与评论模板以 [ticket-closeout.md](ticket-closeout.md) §6「spec 母票收口」为准，下面只是可复制的派发执行要点（§6 要求的可核动作都在里面）。派收口子智能体时复制下面整块；**模板内不出现任何 AC 数字**——条数与清单一律现取（写死条数的反例见 §5 第一行）。

```text
你是 dztrader 仓库（工作目录 /data/projects/dztrader）的 **spec 母票收口负责人**，负责 GitHub issue **#<spec>**：`<spec 标题>`。

母票不以 PR 落地：**不建分支、不 push、不跑 `closeout.sh`、不改受版本控制的文件**；你只写 issue（评论 / 勾选 / 关单）与 `.cache/` 下的取证文件。

## 先取证（AC 与清单一律现取，本 prompt 不写数字）
- 母票正文：`gh issue view <spec> --json title,body`；未勾 / 已勾 AC 计数现取：`... | grep -c '^- \[ \]'`、`... | grep -c '^- \[x\]'`。
- **先看是否已有收口复核评论**：`gh issue view <spec> --json comments`（最后一张收口复核子票可能已在母票留下逐条 AC 证据 / 完整符合性表 + 差异清单）；若有，按 ticket-closeout §6「收口复核证据的复用与增量核对」：该评论已含完整符合性表 / 差异清单时以评论 URL / 评论 ID 引用它、**不重抄整张符合性表 / 差异清单**，只做该评论之后合并提交的增量核对并写后续票闭环 / 新增差异；该评论只有逐条 AC 证据时按 §6 补写一份完整表；没有收口复核评论时才自己写完整表。
- 子票全集与状态：母票正文里的子票清单逐张 `gh issue view <child> --json state -q .state`，确认全是 `CLOSED`；漏关的先关再收口。
- 收口声明与授权态：母票 `## 拍板记录` 应含 `- **母票收口**：Lead（最终 retro 后）` 与 `- **合并授权**：不需要（母票无 PR，不以合并落地）`；`python3 scripts/check_ledger.py --issue <spec> --authorization` 应为 `not_required`（母票不走 closeout），`./scripts/gate.sh ledger` 应 PASS（声明 Lead 的母票只输出 `[INFO]`）。
- 台账体检：`./scripts/gate.sh ledger`（默认 strict）——先清悬空承诺与过期标签（ticket-closeout §6 第 0 步）。
- 证据路径：<spec 头部的设计定稿来源 / 相关 ADR / 各子票 handoff / 波末 retro>。

## 交付物（评论与勾选，没有代码）
1. **收口评论四要素**（ticket-closeout §6「收口评论四要素」；缺一不可）：
   - **完整符合性表**：逐条覆盖 ADR 决策 + spec 的 Implementation Decisions / Testing Decisions / Out of Scope（以及相关契约声称行为），每行落地证据（子票 / 提交 / 测试）或差异去向；既有收口复核评论已给出完整表时**不重写**，按先取证条以评论 URL / 评论 ID 引用它，另写「后续票闭环」与「新增差异」（相对快照的新增 / 变化项，无则写「无新增差异」）；仅在**没有**既有完整表时，才自己写完整表（列按 ticket-closeout §6「决策逐条符合性表 + 差异清单」，一行一条决策 / 声称行为）：
     | 决策 / 声称行为 | 来源 | 落地（子票 / 提交 / 测试） | 差异或后续票 |
     |---|---|---|---|
   - **差异清单**：差异列**每一行都要有后续票号，或按 ticket-closeout §0 写「不跟踪 + 理由」**；不允许留空，也不允许只写「留待后续独立票」而无票号；既有复核评论有差异清单时写「后续票闭环」（开出的后续票是否已关闭 / 合并）与「新增差异」。
   - **CI 行逐子票现取**：逐子票 squash sha 现取 `./scripts/wait-ci.sh --status --sha <sha>` 单次快照（枚举：`for n in <子票…>; do sha="$(git log --first-parent --format=%H --grep="(#$n):" -n 1 main)"; ./scripts/wait-ci.sh --status --sha "$sha"; printf '  ^ #%s exit=%s\n' "$n" "$?"; done`）；**禁止复制子票关闭评论或旧快照**；exit 3（`in_progress`）或 exit 2（无 run / 取数错误）按实记录并交 Lead 复核；docs-only 子票写「无 run（docs-only 预期）」。
   - **增量核对段**：单列「增量核对」——该复核评论（或完整表快照）之后合并的提交 sha / 票号 / 对 AC 的影响（`git log --first-parent --since='<评论创建时间>' --format='%h %ci %s' main`）；**无新增提交也写核对结论**（如「无新增合并提交」）。
2. 勾 AC：只勾有证据的（票号 / 提交 sha / 测试名 / CI run）；真机或当前环境不可达的保留 `- [ ] ⏳`。
3. **写收口评论（分段落盘）**：收口评论与逐条符合性表按 3–5 段写进 `.cache/<spec>-close-part-*.md`（每段约 ≤4 KB），再 `cat .cache/<spec>-close-part-*.md > .cache/<spec>-close.md` 合并成 `<spec>-close.md` 后 `gh issue comment <spec> --body-file .cache/<spec>-close.md`；**禁止在单次 `write` / `edit` 里组装整份 30 KB 级评论**——宿主会以 `TOOL_ARGUMENTS_INVALID` 终止且不落盘（close-930 实测，见 orchestration §5）。
4. 关闭：**两步走**——先按第 3 条 `gh issue comment <spec> --body-file .cache/<spec>-close.md`，再 `gh issue close <spec> --reason completed`（不要用 `close --comment`：issue 已被 auto-close 时评论会静默丢失）。

## 硬约束
- **先有票再关**：任何「应收未收」的差异先 `./scripts/issue-create.sh --title ... --body-file .cache/issue-<n>.md` 开票（#842 → #889 先例），再关母票；无票且无 §0 理由的缺口不许关。
- **不写验证标记**：母票没有 PR，`.cache/review/<spec>-*.done` 不适用——不写、也不在评论 / 报告里声称有（ticket-closeout §6）。
- **收口评论分段落盘**：按交付物第 3 条，禁止在单次 `write` / `edit` 里组装整份 30 KB 级评论（宿主会以 `TOOL_ARGUMENTS_INVALID` 终止且不落盘，close-930 实测）；分 3–5 段写 `.cache/<spec>-close-part-*.md`（每段约 ≤4 KB）再 `cat` 合并成 `<spec>-close.md`。
- 不出现 AC 数字：评论与报告都不写「共 X 条」，条数一律现取（反例见 orchestration §5）。
- `apps/ctp/md/` 仍需用户确认；发现代码漂移只记录 / 开票，不顺手改。
```

两个模板都不替换 §3 主模板：worktree 变体是「追加」，收口模板只用于 spec 母票。

## 4. 二级 reviewer/verifier 派发（L1 侧）

模板、档位、工具路由、interim 收件人规则**全部在 [verifier-prompt.md](verifier-prompt.md)**；L1 派 L2 前必须先读它——但**按节取，不要整份 read**：`python3 scripts/contract_slice.py docs/agents/verifier-prompt.md §1`（Standards）/ `§2`（Spec）/ `§3`（只读验证）/ `§4`（实现类）/ `§5`（盘点类），再加文件头那段「派发前 checklist」。**整读 / 按节字数的现取口径只在 §3 开工前置第 1 条维护**（不写死数字，每票现取），此处不再抄第二份。这里只留最容易漏的几条：

- **fresh `subagent`，不用 `subagent_fork`**：fork 会把 L1 的整份上下文种进 L2，审查失去独立视角。
- **interim 收件人写死完整名**：模板 step 0 的收件人是「派发你的 agent」——L1 派 L2 时把 **`ticket-<n>`**（L1 自己的完整名）写进 prompt。DSH 树里 root 名就是 `lead`，写 `lead` 会让 interim 误投 root（本轮 12 条里 3 条如此：root 3 轮纯收 interim，L1 反而收不到自己子代理的进度）。
- **L2 prompt 的必含硬要素（#914 / #919，唯一维护处）**：① 第一段 L2 类别声明（`reviewer/verifier` 只读 / `implementer` 写）；② implementer 的唯一写者 + 互斥文件集；③ 工具路由块；④ interim 收件人 = 派发者的**完整名**（L1 派 L2 时即 L1 自己的完整名 `ticket-<n>`；不是 L2 自己的 `ticket-<n>/<name>`，也不要写 `lead`）；⑤ 报告格式（[verifier-prompt.md](verifier-prompt.md) 各模板末段）；⑥ **team_task 交付动作**（implementer）：派发者给的 task id 写进 prompt，成员结束（完成或失败）**自己** `team_task_update` 收尾名下任务（成功 `complete`、失败 / 取消 `delete`），并在报告写明——**不要**写成「结束告知 Lead / L1 以便收尾」（`team_task_update` 只允许 owner 或 Team Lead，L1 不能代成员改，见 [ticket-closeout.md](ticket-closeout.md) §1 第 7 条）；⑦ **成本封套**：临时材料只写仓内 `.cache/`、**不写 `/tmp`**（bash 每次调用独立 namespace，上一调用的 `/tmp/x` 下一调用读不到）；后台作业用 `job_output(wait: true, timeout_ms: 120000–180000)` 分段等（不写 `wait` 默认 `false` = 轮询）；**只读 = 不改受版本控制文件，`.cache/` 临时材料允许**（详见 [verifier-prompt.md](verifier-prompt.md) 末节「成本封套」）。**模板可整块套用；步骤可按票裁剪**（不再要求逐字照抄模板；硬要素清单只在本条维护，[verifier-prompt.md](verifier-prompt.md) 各节只留指针）——2026-12-15 波 2/2 L1 均按票裁剪（#906 reviewer 2.3–3.3KB、#907 3.1–3.6KB），10/10 L2 prompt 保住上述 ①–⑤ 硬要素（0 误投 `lead`、双轴各抓 1 BLOCKING）——该实测早于 ⑥ 引入，⑥ 为 #919 新增、尚无波次实测；**派 L2 前仍必须先读 [verifier-prompt.md](verifier-prompt.md)（按节取骨架），这是触发型动作。**
- **一次性只读 helper 也套同一骨架（#924）**：所有 L2 一律按角色套对应骨架（审查类 §1/§2/§3、实现类 §4、盘点类 §5；一次性只读 helper 同样走 §5），并带齐上条 ①–⑦ 中适用的硬要素（只读 L2 至少 ①③④⑤⑦，implementer 另须 ②⑥）——**不得因「简单盘点 / 证据梳理」临场手写短 prompt**。#906–#911 波 20 条 L2 prompt 中 4 条一次性只读 helper（`910/recon-order`、`910/recon-session`、`911/recon`、`919/evidence`）未套 §5 骨架，全部缺 ③、其中 3 条缺 ④，`919/evidence` 因此用 `sed -n` 按行号读 >200 行 docs。
- **L2 prompt 同样禁写死 AC 条数（#924）**：任何 L2 prompt 都不写「X 条 AC」/「约 N 条」，条数由 L2 从 issue 正文现取——#911 给 `pilot-audit` 的 prompt 写「`#905` 约 17 条、`#911` 6 条」，实际 `#905` 为 16 条（该 L2 报告开头自行纠正）；反例见 §5。
- **implementer 的 per-TU 只读语法检查用 `python3 scripts/check_syntax.py <files>`（#1361）**：不是门禁步骤、不替代 build/test/preflight（放行证据仍只认整轮门禁；用法与退出码见脚本头注释）；implementer 的临时脚本/临时材料放各自 `.cache/<票>/<成员>/`，**不共用同一个路径**——#1336 实测 4/6 implementer 各自造一次性脚本且 `.cache/1336/syntax_check.py` 被不同成员互相覆盖，本脚本是这件事的仓库级替代入口。
- **L1 自身任务在 closeout 前 complete（#919）**：L1 若认领了自己的 team_task（如编排 / 收尾任务），在跑 `closeout.sh` **之前**自行 `team_task_update`（`action: complete`）；`team_task_list` 检查同样在 closeout 之前——发现本票 `pending` / `in_progress` 先催成员补标，不带进 closeout（[ticket-closeout.md](ticket-closeout.md) §1 第 7 条）。
- **所有 L2 prompt 必带工具路由块**（不只是审查类——本波按角色实测的覆盖率分裂得很干净：review **20/20** 带 `contract_slice`、recon **9/15**、impl **5/17** 且 `codegraph` 指针 **0/17**；原因是 `verifier-prompt.md` 过去只有审查模板，L1 给实现/盘点类只能临场手写）。三类按角色取骨架：
  - **审查类**（standards / spec / 只读验证）→ [verifier-prompt.md](verifier-prompt.md) §1 / §2 / §3。
  - **实现类**（写代码 / 写脚本 / 写文档）→ [verifier-prompt.md](verifier-prompt.md) §4，并且**必须补参考实现路径**（「照 `libs/x/y.cpp:42` 的写法」这种一句定位——本波两个 L2 各自整读了同一份 `OrdersTab.vue`（1,000+ 行）**10 次 / 202KB**，就是因为 prompt 里只写了「实现这个」）。
  - **盘点类**（recon / 影响面 / 文档漂移）→ [verifier-prompt.md](verifier-prompt.md) §5。
- **`wait_agent` 超时后先 `list_agents`**：L1 等 L2 与 Lead 等 L1 同一条口径——超时只表示这一段没新输入；先 `list_agents` 确认子代理还在树上（`running` / `inactive` 都在），活着就继续做只读准备，**不要立刻原样重等**（retro #731：8/9 次超时后立刻重等，多付 1,013s）。

## 5. 反模式（本轮实测）

| 形态 | 后果 | 正确动作 |
|---|---|---|
| 派发 / 母票收口 prompt 写「X 条 AC」 | 与 issue 不符，spec 审查者花调用核对（#696 写 14、实为 12；#842 收口写「33 条 AC、57 条 user story」数字恰好正确，仍是禁止形态） | 只写现取命令（模板见 §3） |
| L2 prompt 写死 AC 条数（含「约 N 条」） | #911 给 `pilot-audit` 写「`#905` 约 17 条、`#911` 6 条」，实际 `#905` 为 16 条（L2 报告开头自行纠正） | 任何 L2 prompt 不写条数，由 L2 从 issue 正文现取（§4） |
| 一次性只读 L2（recon/evidence）临场手写短 prompt | #906–#911 波 20 条 L2 prompt 中 4 条缺工具路由块、3 条缺 interim 完整收件人；`919/evidence` 用 `sed -n` 按行号读 >200 行 docs | 所有 L2 按角色套 verifier-prompt 对应骨架（一次性只读 helper 走 §5），硬要素不可丢（§4） |
| Lead 复用上一票的 §3 prompt 快照 | #919 合并后未重取 §3，#909/#910/#911 的 step 7 仍是 #914 版（缺 #919 team_task 口径） | 本波有票改了 §3/§4 后，派下一票前重新 `contract_slice §3`（§2 第 10 条） |
| worktree 里用相对路径 `write` / `edit` / `apply_patch` | 相对路径按**会话工作区（主仓）**解析，改错树：#850 把 `SyncSwitch.vue` 写进主工作区，3 次 bash 还原 | worktree 绝对路径（§3 worktree 变体） |
| worktree 收尾不回收 `.cache/review` | 目录删除后两轴标记在主仓与 worktree 都消失（#850），验证物证丢失 | 删除 worktree 前 `cp` 回主仓（§3 worktree 变体） |
| 短名 `send_message`（任一方向） | 不可解析：L2→L1 1 次（`frontend-impl` 需 `ticket-699/frontend-impl`）；L1→L2 4 次（#790 的 `impl-frontend-790` 需 `ticket-790/impl-frontend-790`） | 完整 agent 名 `<父名>/<子名>` |
| 给 L2 的材料写 `/tmp` | 下一调用的 `read` 报 `not found`（bash 每次调用独立 namespace，文件写与读必须同一调用）；#792 的 `/tmp/r792_full.diff` 被 L2 读不到 | 材料落仓内 `.cache/`（gitignore、跨调用可读） |
| `job_output` 不写 `wait: true`（L2 侧） | 瞬时返回 = 轮询：本波 3 个 L2 共 11 次（#763 波 110 次） | 显式 `wait: true` + 120–180s 步长（[verifier-prompt.md](verifier-prompt.md) 成本封套） |
| interim 发给 `lead` | 3/12 条误投 root，root 3 轮 ~15s 纯读，L1 失联 | 发给派发你的 agent |
| L2 prompt 无工具路由块 | L2 用 `sed -n` 直打契约、整读 >200 行 docs | 按 §4 必含硬要素补路由块（骨架见 verifier-prompt.md §1–§5） |
| L2 prompt 要求逐字照抄模板，L1 只能整段照发或临场手写 | 裁剪版 10/10 保住 ①–⑤ 硬要素（0 误投、双轴各 1 BLOCKING；⑥ 为 #919 新增尚无实测），照抄要求与实况不符 | 必含硬要素 + 步骤可按票裁剪（§4） |
| `wait_agent` 超时后立刻重等 | 8/9 次超时后原样重等，多付 1,013s（子代理不会因为等得久就更快交付） | 先 `list_agents`，活着就做只读准备 |
| `job_output(wait=true)` 取 600s 撞宿主上限 | 10 次打满 = 6,000s 纯空转，9/10 段的下一次等待只要 28–557s 就拿到结果 | 步长取 120,000–180,000ms（[ticket-closeout.md](ticket-closeout.md) §8） |
| 整份 `read` 长文档 | 整读代价（次数 / 字节）与现取口径见 §3 开工前置第 1 条 | `contract_slice.py <stem> §N` 按节取（**现取口径只在 §3 开工前置第 1 条维护**） |
| 单次 `write` / `edit` 组装整份 30 KB 级收口评论 | 宿主以 `TOOL_ARGUMENTS_INVALID` 终止且不落盘（close-930 实测：issue #930 仍 OPEN、comments=0、AC 未勾） | 按 3–5 段写 `.cache/<spec>-close-part-*.md`（每段约 ≤4 KB）再 `cat` 合并成 `<spec>-close.md` 后 `gh issue comment --body-file`（§3 收口模板） |
| 子代理 turn 以无 tool-call / 无文本的静默状态结束，或报 `TOOL_ARGUMENTS_INVALID` | 派发者把它当失败重派 / 丢掉现场：close-930 turn 2 用单次 `write` 组装整份评论被终止且不落盘；本波 5 例 reasoning-only 静默结束，4 例靠 nudge 恢复 | 先 `list_agents` + 核工作区 / issue / 产物现场（**不重派**），再 `send_message` 给完整名 nudge，写明「从现场继续 + 分 3–5 段写 `.cache/<spec>-close-part-*.md` 再 `cat` 合并」；见 §3 收口模板 |
| Lead 顺手改一个文件 | 「唯一写者」被破坏，接口处双写 | 退回 L1 |
| L1 每轮跑整轮门禁 | 审查修复提交让整轮作废（本波 1,208s 算力白花） | 整轮只在最终 HEAD 跑一次（[ticket-closeout.md](ticket-closeout.md) §2） |
| 收口复核评论与母票关闭评论各写一份完整符合性表 / 差异清单 | #1003 两份评论语义重叠 5,000+ 字符、且是不同时间快照（#1015 记 #1061–#1063 为后续票，关闭评论记为均已关闭）；close-1003 646s / 67 次调用含重写两张表 + 差异清单 | 按 ticket-closeout §6「收口复核证据的复用与增量核对」：完整表归最后一张收口复核子票，母票收口评论只引用其评论 URL / ID 并写后续票闭环 + 增量核对（§3 收口模板） |

## 6. 波末 checklist（Lead）

收波、写 retro 之前逐条过一遍，**每条都要有可复制的命令或明确的「无」结论**——不写进波末报告等于没做。
前两条补的是 2026-12-15 波末 retro 实测的两个盲区：合并后 main 上的红没人看（#886 的 required check
红了约 4 小时 15 分钟：15:26 → 19:41 UTC，直到 #894 的 rerun）、flake 登记在 auto-merge 竞速下丢掉载体
（#889 → #892 补登记票）。第 1 条与
[flaky-tests](flaky-tests.md) 规则 2 的第三分支配套，第 2 条与 §1「合并后 main 要有人看」配套。
第 3 条（#919）补的是共享板遗留 team_task 无人收口的盲区（L1 不能代成员改，只能由 Lead 用 Team Lead 权限处置）。

1. **本波 `attempt 1 红 + attempt 2 绿` 的 run 都有登记行或补登记票**：每一次 `--rerun-failed` 都要落到
   [flaky-tests](flaky-tests.md) 的登记表，或有一张「波末补登记」票（规则 2 第三分支——auto-merge 会先
   合并，别为一行登记重跑一轮 CI）。

   ```bash
   # 红过的 run 逐个取证（0 = 快照已输出，不代表结论），再确认登记行/票存在
   ./scripts/wait-ci.sh --evidence --run <run-id> --attempt 1
   ./scripts/wait-ci.sh --evidence --run <run-id> --attempt 2
   python3 scripts/flaky_lookup.py "<测试名>" || gh issue list --search "<测试名>"
   ```

   登记表是 70 KB 级长行表：检索只用 `python3 scripts/flaky_lookup.py "<测试名|测试文件|关键字>"`（每命中行 ≤240 字符摘要），命中后按摘要行号 `--full <行号>` 取整行；不要整表 dump / 宽 grep 整行。

   本波没有 `attempt 1 红` 的 run → 在报告里写「无」，不要跳过这条。

2. **`main` 上本波产生的 run 全绿，或红有票**：逐张票取 squash 提交 → 该 commit 在 `main` 上的
   `ci.yml` run 单次快照（0 绿 / 1 红 / 2 无 run 或错误 / 3 仍在跑）。**按 commit 而不是 `--branch main`**：
   后者只取最新一个 run，下一次合并就把它挤掉。

   ```bash
   for n in <本波票号…>; do          # 换成本波已合并的票号
       sha="$(git log --first-parent --format=%H --grep="(#$n):" -n 1 main)"
       ./scripts/wait-ci.sh --status --sha "$sha" || printf '  ^ #%s run not green (exit %s)\n' "$n" "$?"
   done
   ```

   docs-only 票（PR 只改 `docs/**` 等命中 `ci.yml` push 侧 `paths-ignore` 的路径）没有本票 main run：exit 2 按实记「无 run（docs-only 预期）」，不算红，**不要**用 `--status --branch main` 的最新 run 顶替（#904 误引 #911 的 run）；exit 3（`in_progress`）按实记录、需要时再取一次 `--status --sha`，不等待 main CI（[ticket-closeout.md](ticket-closeout.md) §5）。上面的 `sha=` 行取自本地 `main`，需本地已 `git pull --ff-only`；未 pull 时把 GitHub 上该票的完整 40-hex squash sha 直接传给 `--status --sha` 即可（#1153，完整 40-hex 无需本地存在该 commit；短 sha 仍需本地可解析）。

   红不是收口的终点，三选一并在报告里逐条写「票号 + run id + 结论」：`--rerun-failed --run <id>`
   （flake，绿了按规则 1/2 登记）/ 按红修复 / 开 `bug` 票。commit-subject 类红（#874 → #881）无法
   改写 main 历史，只能在新提交上修——**给票，不阻塞本波合并**。

3. **已关票的遗留 team_task 有处置（清理或保留理由）**（#919）：波末跑一次 `team_task_list` 核对共享板；对**所属票已关闭**仍为 `pending` / `in_progress` 的任务，由 Lead 用 **Team Lead（root）权限**逐条处置，并在波末报告写明「清理 / 保留」结论：
   - 工作已无需再做（票已关闭、任务过期，如未认领或成员已结束）→ `team_task_update` `action: delete`；
   - 实际已交付完成 → `action: complete`（附证据）；
   - 确需保留（如后续票接续）→ 写明保留理由与后续处置时间。

   **不要因为「是其他票的遗留」就跳过**：L1 侧规则是「不代删其他票遗留、记进报告」（[ticket-closeout.md](ticket-closeout.md) §1 第 7 条），清理 / 保留的收口归 Lead——`team_task_update` 只允许 owner 或 Team Lead，L1 对不是自己认领的任务无权改。当前已知实例：#907 的 `task-1` / `task-2` 在 #914 / #915 / #908 三份 handoff 均记为「其他票遗留、不要代删」，`team_task_list` 仍为 `pending`——按本条由 Lead 处置。

4. **声明 `母票收口：Lead` 的 spec 母票由 Lead 在最终 retro 无新票后收口**（#1298）：最终 retro 无新票后跑台账与声明核对，对声明 `Lead（最终 retro 后）` 的母票按 [ticket-closeout.md](ticket-closeout.md) §6 手工收口（收口评论四要素：完整符合性表覆盖 ADR + spec Implementation/Testing/Out of Scope、差异清单每行票号或按 ticket-closeout §0 写不跟踪理由、逐子票现取 main-run 快照、增量核对段），不等待下一波。Lead 在 retro 先行波次派末张子票**前**，须把该声明写进母票 `## 拍板记录`（**机器豁免只认正文**）并在派发 prompt 的「母票收口声明」槽位同步写明（§3 主模板）；子票 L1 对声明 Lead 的母票只交 Lead、不自行关闭。只写 prompt 槽位而未写正文时 `gate.sh ledger` 仍报 ERROR（exit 1），子票 L1 不自行关闭母票并回报 Lead 补正文。未声明或写 `末张子票 L1` 的母票仍默认由末张子票 L1 立即收口。

   ```bash
   ./scripts/gate.sh ledger
   gh issue view <spec> --json body -q .body | grep -n '母票收口\|合并授权'
   ```

5. **md-lock 请示窗口空等核对**（#1307）：本波有票触及 `apps/ctp/md/` 且 Lead 发过 `ask_user_question` 请示时，逐次核对请示窗口是否空等——**如何核对**：取该次 ask 的阻塞时长（会话 digest 的等待型工具单列，`python3 scripts/retro_extract.py --session <会话日志> --decompose`；会话日志路径与 `--map` / `--decompose` 用法见 [retro-evidence.md](retro-evidence.md) §1 / §3 / §4.1），并对照**ask 发起前的就绪票派发记录**（`subagent` 派发时间戳）与 ask 返回后是否立即补派：**ask 发起时已有就绪非 md 票却未派 = 空等**（等待期间无并行 L1；反例 #1291）；若 ask 发起时就绪非 md 票为 0，或 ask 前已派完（已派 L1 与等用户并行）且返回后立即补派剩余票，则**不空等**。**如何登记**：有空等写进波末报告（ask 时长 + 发起前/窗口内派发记录 + 占波墙钟比例）并开票；实例见 §1 md-lock 条（#1291 补轮空等 → #1307）。本波无 ask 时写「无」，不要跳过这条。
