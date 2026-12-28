#!/usr/bin/env bash
# wait-ci.sh — 静默等待 GitHub CI，只在状态变化时输出（**等 CI 的唯一入口**，#618）
#
# 避免 gh run watch 每次刷新把整棵 job 树刷进上下文；失败时只打印失败项和链接。
# **本仓 CI 的触发条件**：ci.yml 的**验证** run 只在 `pull_request` 与 push 到 `main` 时
# 运行；另有每日 schedule 与手动 workflow_dispatch 触发的缓存预热 run（通常只跑 cache
# warm，验证 job 全 skipped；workflow_dispatch 的 run_perf=true 额外跑 report-only perf）。
# 本脚本按 commit/branch 自动解析 run 时**只认验证事件
# push / pull_request**，排除 schedule / workflow_dispatch 预热 run（#1055；显式
# `--run <id>` 直传 run id 不受此限）。feature 分支只 push 不开 PR 时**永远不会有验证
# run**——`--sha` 会在 180s 内报错退出，而不是像以前那样空等到 60 分钟总超时。
#
# 用法:
#   ./scripts/wait-ci.sh <pr-number>          # 等 PR checks（推荐；closeout §4）
#                                             # **CI 绿后默认继续等 PR 合并**（#633 C3）：
#                                             # 已 MERGED → 报 MERGED 并 exit 0；仍 OPEN 且
#                                             # armed/CLEAN → 按 WAIT_CI_MERGE_INTERVAL 等一轮，
#                                             # 未合并则重 arm 一次（gh pr merge --auto --squash）
#                                             # 再等，仍不成给明确提示（exit 0，CI 本身是绿的）；
#                                             # CLOSED 未合并 → exit 2；未 armed → 提示
#                                             # closeout / 手动 arm（不静默 exit 0 让 agent
#                                             # 以为已合并）；总时长仍受 WAIT_CI_TIMEOUT 约束
#                                             # **MERGED 后另打一行 main run 回执**（#894）：
#                                             # `main run <id> <status>/<conclusion> <url>`
#                                             # ——用 merge commit 查一次 main 的 ci.yml
#                                             # run，**只回执、不等待**，查不到降级成
#                                             # 明确提示，exit 0 语义不变（下面详述）
#                                             # 回执只认 main 的验证事件（push /
#                                             # pull_request，通常只有 push；#1055）：
#                                             # schedule / workflow_dispatch 预热 run 不算
#                                             # 本票 main run，只有它们时按「无 main
#                                             # run」降级（#894 的 docs-only 口径）
#                                             # 仍在跑时只提示之后用 `--status --sha`
#                                             # 复核（完整 40-hex 无需先 pull，按
#                                             # GitHub 侧解析；需同步本地 main 可先
#                                             # `git pull --ff-only`，不自动 pull）/
#                                             # 交 Lead，不引导 `--run` 等待；
#                                             # docs-only merge 无 run 时提示属预期，
#                                             # `--branch main` 的 run 不代表本票（#928）
#   ./scripts/wait-ci.sh --pr <n> --json      # 合并回执改输出一行 JSON（#894，agent 消费）：
#                                             # {pr, state, merged_at, merge_commit,
#                                             #  main_run:{id,status,conclusion,url}|null}
#                                             # 其余进度行不变。--json 的合法用法只有两条：
#                                             # 本行与 --evidence（#710）
#   ./scripts/wait-ci.sh --pr <n> --no-await-merge
#                                             # 退回旧行为：CI 绿即 exit 0，不查合并态
#                                             # （等价 WAIT_CI_AWAIT_MERGE=0；只想确认 CI 绿、
#                                             # PR 之后手工处理时用）
#   ./scripts/wait-ci.sh --sha <commit-sha>   # 等该 commit 的验证 ci.yml run（只认 push /
#                                             # pull_request，排除 schedule / workflow_dispatch
#                                             # 预热；无验证 run 时 ~180s 失败）。sha 先经
#                                             # 本地 git 解析；本地没有的**完整 40-hex**
#                                             # 原样交 GitHub 侧按 commit 查询（squash
#                                             # 合并后未 pull 也能用，不自动 pull）；短
#                                             # sha 仍须本地可解析（#1153）
#   ./scripts/wait-ci.sh --run <run-id|url>   # 等指定 run（直传 run id，不受事件过滤限制；
#                                             # 唯一允许等非 ci.yml workflow 的入口）
#   ./scripts/wait-ci.sh --branch <branch>    # 等该分支的验证 ci.yml run（main 合并后用；
#                                             # 同上只认 push / pull_request，排除预热 run）
#   以上均可加 --interval <seconds>（默认 60）、--fail-on-cancel（把 cancelled 当失败）
#
#   ./scripts/wait-ci.sh --pr <n> --new-run   # **push 竞态**：只等「目标 head commit 的 ci.yml
#                                             # run」。--pr 取 PR headRefOid、--branch 取远端分支
#                                             # head，因此不会命中上一个 commit 的旧 run（刚 push
#                                             # 就查时 --pr 可能还看到旧 run 的 checks）。
#                                             # 同一 commit 可能触发多个 workflow（ci.yml /
#                                             # docs.yml / pr-body），**必须按 workflow 过滤**
#                                             # 否则会命中「Docs」run 误报结论（#618 审查）。
#                                             # --sha 本身已精确，--new-run 为 no-op。
#                                             # 等非 ci.yml workflow 用 --run 显式指定。
#
#   ./scripts/wait-ci.sh --rerun-failed --pr <n>
#                                             # 解析目标 head 的失败 run（含仍 in_progress
#                                             # 但已有 failed job 的 run；--pr/--sha/--branch
#                                             # 都走这条，#939）→ 等 run 结束 → 只重跑失败
#                                             # job → 再等到结论；重跑绿时打印 flaky 登记
#                                             # 提示，并提示新 attempt 的 ci-log 缓存按
#                                             # attempt 分键（#1259）。无法解析（无失败 run / 无 failed job）
#                                             # 时 exit 2，并给出可执行下一步（--run <id>
#                                             # / --sha <head>）。--run <id> 直传时跳过解析。
#   ./scripts/wait-ci.sh --status --pr <n>    # **单次快照**，立即返回：
#                                             # 0 绿 / 1 红（打印失败 job）/ 2 无 run 或错误 / 3 仍在跑
#                                             # 附加一行 PR 合并态（state=OPEN|MERGED|CLOSED /
#                                             # armed=yes|no / merge_status=CLEAN|BLOCKED|…
#                                             # / merged_at）；取数失败降级为 merge_state=unknown，
#                                             # **不改变上面的退出码**（合并态只是附加信息）
#                                             # #633 C3：有了这行就不用裸 `gh pr view` 轮询合并态
#   ./scripts/wait-ci.sh --status --jobs --pr <n>
#                                             # 同上的单次快照 + **逐 job 明细**（#618）：
#                                             # name / status / conclusion / 起止耗时 /
#                                             # 当前 step（in_progress）/ 失败 step。
#                                             # 失败 job 附 ./scripts/ci-log.sh 提示。
#                                             # **不要再手写 `gh api runs/<id>/jobs` 轮询**。
#   ./scripts/wait-ci.sh --status --sha <commit-sha>
#                                             # 单次快照：该 commit 的验证 run（push /
#                                             # pull_request，排除 schedule / workflow_dispatch
#                                             # 预热 run）。只有预热 run 时按「无本票 main
#                                             # run」返回 exit 2 并说明（#1055）。
#                                             # 完整 40-hex 本地未 pull 也可（GitHub 侧
#                                             # 解析，不自动 pull）；短 sha 需本地可解析
#                                             # （#1153）
#   ./scripts/wait-ci.sh --status --branch <branch>
#                                             # 单次快照：该分支最新的验证 run（同上只认
#                                             # push / pull_request；`--branch main` 的
#                                             # 「最新 main run」同样排除预热 run，且不
#                                             # 代表某一张票，#928 / #1055）
#   ./scripts/wait-ci.sh <pr> --jobs          # 等待模式下的 --jobs：失败时才打印逐 job 明细
#
# 为什么需要 --status（复盘 #158-#161 → #192）：等待期间在会话里 `sleep N` 再查 gh 是纯浪费
# （#159/#160 各 6 次、共约 13 分钟）。DSH 下正确的做法是：等待进程用宿主的后台作业跑
# （`run_in_background`），拿结论时用 `--status` 快速查一次；宿主的 shell 会回收直接 fork
# 的孙进程，所以本脚本不提供 `--detach`（实测 setsid 子进程在工具调用结束即被杀）。
#
# 为什么需要 --new-run / --status --jobs（复盘 #618）：CI 专题会话里手写轮询 91 条
# （`gh api runs/<id>/jobs`、`gh pr checks` + sleep）是用量的 7 倍于 wait-ci，9 个手写循环
# 合计 109 分钟；根因是 wait-ci 没有「job 级单次快照」，想看「哪个 job 慢/红、卡在哪个 step」
# 只能手写 API。**等 CI 只允许本脚本**（AGENTS §五 / ticket-closeout §8）。
#
# 为什么需要合并回执（#894，2026-12-15 波末 retro）：`--pr` 在 PR MERGED 后即 exit 0，
# main 上的 push run 不在任何人的等待面上——本波 13 张票全部 MERGED，其中 #886 的
# main run 49318317223 的 `Linux (GCC Release)` + required check 红了约 4 小时 15 分钟
# （15:26 → 19:41 UTC）无人 rerun（同改动的 PR run 是绿的 = flake，本该一次 rerun + 一行
# 登记）。AGENTS §五.3「CI 红先修红、不叠加新改动」在合并后没有落点。回执是**只读的一次
# 查询**：不等待（main run 要 ~15 分钟，把它塞进收尾会把等待预算吃在收尾之后）、不改退出码
# （回执红不等于本次收尾失败，它是下一个动作的输入）、查不到也只是降级提示。
#
# 环境变量:
#   GH                        gh 可执行路径（默认 gh，缺失时回退 ~/.local/bin/gh）
#   WAIT_CI_TIMEOUT           总超时秒数（默认 3600）
#   WAIT_CI_INTERVAL          轮询间隔秒数（默认 60；--interval 覆盖）
#   WAIT_CI_APPEAR_TIMEOUT    等 run 出现的超时秒数（默认 180；用于 --sha/--branch/--new-run）
#   WAIT_CI_HEARTBEAT         心跳输出间隔秒数（默认 300；长时间等待时提示仍在等）
#   WAIT_CI_WORKFLOW          按 commit/branch 解析 run 时只认的 workflow（默认 ci.yml）
#   WAIT_CI_MERGE_INTERVAL    CI 绿后等 PR 合并的轮询间隔秒数（默认 90，落在 60–120 区间）
#   WAIT_CI_AWAIT_MERGE       0 = 退回旧行为（CI 绿即 exit 0，不查合并态；同 --no-await-merge）
#
# 退出码: 0=全部通过, 1=有失败（--fail-on-cancel 时取消也算）, 2=超时/无 run/参数或环境错误,
#         3=仅 --status 下：检查仍在跑（非失败；稍后再查一次即可）
#
# flake 取证 / 单 job 重跑（#710；#694 复盘要求，**禁止手写 gh 轮询 + sleep**）:
#   ./scripts/wait-ci.sh --evidence <pr-number> [--attempt N] [--json]
#   ./scripts/wait-ci.sh --evidence <run-id|run-url> [--attempt N] [--json]
#   ./scripts/wait-ci.sh --evidence pr <pr-number> [--attempt N] [--json]
#   ./scripts/wait-ci.sh --evidence run <run-id|run-url> [--attempt N] [--json]
#                                             # **只读快照**，输出可直接贴 issue/PR 的
#                                             # Markdown 表：run id/url、head sha、attempt、
#                                             # 每 job 的 name / job databaseId / conclusion /
#                                             # 起止时间 / ran / 失败 step，以及
#                                             # `gh run rerun <run> --job <id>` 命令模板。
#                                             # 目标是一个位置参数：<pr-number>（PR 号）或
#                                             # <run-id>/<run-url>（≥8 位数字或含 /runs/
#                                             # 视为 run，其余按 PR）；`pr <n>` /
#                                             # `run <id|url>` 是显式别名（#1136）；也可用
#                                             # --pr/--run/--sha/--branch 显式指定。
#                                             # 默认取最新 attempt，历史 attempt
#                                             # 用 --attempt N 取。
#                                             # ran=yes 表示该 job 在本 attempt 真正执行过；
#                                             # no = 沿用更早 attempt 的快照（GitHub 每个
#                                             # attempt 都会物化全部 job，未重跑的沿用旧时间）
#                                             # 或 skipped（时间戳不可信）。
#                                             # --json：同数据的结构化 JSON（agent 消费）。
#                                             # 退出码：0=快照已输出（**不判定 CI 结论**，
#                                             # 红 run 也返回 0）/ 2=参数或取数错误。
#   ./scripts/wait-ci.sh --rerun-job <job-name> --pr <n> [--times N]
#                                             # 重跑**指定单个 job**（已绿也可——flake 取证
#                                             # 要重跑已绿 job；--rerun-failed 只重跑失败 job）。
#                                             # 流程：解析当前 run → 等 run 结束（复用 #557
#                                             # 的保护，避免 cannot be rerun）→ 取**当前
#                                             # attempt** 的 job databaseId（浏览器 URL 里的
#                                             # number 不是 id，用旧 attempt 的 id 会被拒）→
#                                             # rerun → 等该 job 出结论 → 逐次记录。
#                                             # N 次后输出「连续 N 次全绿 / 第 k 次红」。
#                                             # --times 默认 1；也可用 --run <id> 指定 run。
#                                             # 退出码：0=连续 N 次全绿 / 1=第 k 次红 /
#                                             # 2=参数、解析、rerun 被拒或超时。
#
# 为什么需要 --evidence / --rerun-job（#694 复盘 §2 P1-1）：AGENTS 要求「等 CI 只允许
# wait-ci.sh、禁止手写 gh 轮询」，但 flake 取证要重跑已绿 job，且 --status --jobs 不带
# job databaseId / attempt，产不出可贴 issue 的证据。结果父代理手写 gh run view×7 +
# gh api .../jobs + gh run rerun --job×3 + sleep（13 次调用、1 次被 GitHub 拒），CI 取证
# 约 31min（占该票 45% 墙钟）。这两条子命令把该流程收敛为唯一入口；--selftest 用离线
# 假 gh 夹具钉住状态机与证据表形态（不联网）。

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SCRIPT="$ROOT/scripts/wait-ci.sh"
MODE=""      # pr | run | sha | branch
TARGET=""
STATUS=0     # --status：单次快照后立即返回（不等待）
INTERVAL="${WAIT_CI_INTERVAL:-60}"
TIMEOUT="${WAIT_CI_TIMEOUT:-3600}"
APPEAR_TIMEOUT="${WAIT_CI_APPEAR_TIMEOUT:-180}"
HEARTBEAT="${WAIT_CI_HEARTBEAT:-300}"
# 按 commit/branch 解析 run 时只认 ci.yml（#618 审查）：一次 push 会触发多个 workflow
# （ci.yml / docs.yml / pr-body.yml），同一 head sha 有多个 run；不过滤会命中「Docs」run
# 并给出错误结论——正是 #618 要消灭的假成功形态。等其它 workflow 用 --run 显式指定。
CI_WORKFLOW="${WAIT_CI_WORKFLOW:-ci.yml}"
FAIL_ON_CANCEL=0
RERUN_FAILED=0   # --rerun-failed：等到 run 结束 → 只重跑失败 job → 继续等
# --evidence / --rerun-job（#710）：flake 取证的两个唯一入口。两者互斥于
# --status / --rerun-failed，参数解析后统一校验（见 main）。
EVIDENCE=0       # --evidence：只读取证快照（Markdown 表 / --json）
EVIDENCE_JSON=0  # --json：--evidence 输出结构化 JSON（agent 消费）
ATTEMPT=""       # --attempt N：--evidence 取第 N 个 attempt（默认最新）
RERUN_JOB=""     # --rerun-job <job-name>：重跑单个 job 并逐次记录结论
TIMES=1          # --times N：--rerun-job 的重跑次数（默认 1）
TIMES_SET=0      # 是否显式给了 --times（用于「--times 只能配 --rerun-job」校验）
POSARG=""        # 位置参数：延后判定（--evidence 下 ≥8 位数字/带 /runs/ 视为 run）
EVIDENCE_KIND="" # --evidence 的显式别名 pr|run（#1136：`--evidence pr <n>` / `run <id>`）
JOBS=0           # --jobs：逐 job 明细（--status 单次快照 / 等待模式失败时）
NEW_RUN=0        # --new-run：只等目标 head commit 的 run（push 竞态）
# --no-await-merge / WAIT_CI_AWAIT_MERGE=0：CI 绿即退出，不查 PR 合并态（#633 C3 逃生口）
AWAIT_MERGE="${WAIT_CI_AWAIT_MERGE:-1}"
# CI 绿后等合并的轮询间隔：独立于 INTERVAL —— INTERVAL 是 CI 自己的轮询节奏（60s），
# 合并轮询要更密一点（#632 实测 CI 绿到合并只差 4m21s），默认 90s 落在复盘建议的 60–120。
MERGE_INTERVAL="${WAIT_CI_MERGE_INTERVAL:-90}"
REARMED=0        # 已重 arm 过一次（只重 arm 一次，避免超时前反复打扰 GitHub）
SELFTEST=0
SELFTEST_TMP=""
# print_job_snapshot 写、run_verdict 读（省一次 API：快照已带 run 状态）
SNAPSHOT_STATUS=""
SNAPSHOT_CONCLUSION=""
SNAPSHOT_LAST_ERROR=""

usage() {
    sed -n '2,/^$/p' "$0"
}

# ---- 自测（--selftest）：假 gh + 假 git + 假 sleep，不联网、不碰工作区（#618）---
#
# 存在理由：#618 要求新增 `--status --jobs`（job 级快照）与 `--new-run`（push 竞态）。
# 这两条都是「状态机 + 时序」逻辑，靠真实 CI 验证一轮要 10+ 分钟；而错判代价很高——
# 快照报错 job 或 --new-run 命中旧 run 都会把 agent 引回手写轮询。夹具用响应序列
# （`$FAKE_GH_SEQ_DIR/<key>/NNN.out`，超出后重复最后一个）模拟 run 状态推进，钉住：
#   * 探针类：--status --jobs 逐 job 输出 name/状态/耗时/当前 step/失败 step，退出码不变
#   * 回归类：不带 --jobs 的 --status 输出不变
#   * --new-run 按 head commit 等新 run（不命中旧 run id、带 --workflow ci.yml）、无 run 时报 2
#   * 等待模式失败时打印失败 step + ci-log 提示
#
# 夹具内联在本文件（不抽共享库）：与 pr-create.sh / closeout.sh 的 selftest 同一惯例——
# 自包含、preflight 只需调用单文件、不新增跨脚本依赖面；代价是两处 `_begin/_want_*` 形态
# 相似（#618 审查的 Duplicated Code 判断项，接受：共享化会引入新的库文件与加载顺序约束）。
#
# **FAKE_GH_BODY 是单引号字符串，内部只能用双引号 printf**（#710 实测）：body 里写
# `printf '%s\n'` 会让单引号提前终止字符串，`%s\n` 退化成裸词 `%sn`——夹具输出被静默
# 损坏（少换行、`\t` 格式串错位），而子串匹配的断言仍是绿的。改 body 时先 `bash -n`
# 再看生成文件（selftest 的 `$tmp/bin/gh`）里 printf 格式串是否完整。
FAKE_GH_BODY='
{
    printf -- "--CALL--\n"
    printf "%s\n" "$*"
} >>"${FAKE_GH_ARGS:?}"
# 按 key 取第 N 个响应文件（每次调用 N+1，超出后重复最后一个）；无夹具时输出空。
seq_get() {
    local dir="${FAKE_GH_SEQ_DIR:?}/$1" n file
    [ -d "$dir" ] || return 0
    n=$(( $(cat "${FAKE_GH_STATE:?}/$1.count" 2>/dev/null || printf 0) + 1 ))
    printf "%s" "$n" >"${FAKE_GH_STATE}/$1.count"
    file="$(ls "$dir" | sort | sed -n "${n}p")"
    [ -n "$file" ] || file="$(ls "$dir" | sort | tail -1)"
    [ -n "$file" ] && cat "$dir/$file"
}
is_snapshot=0
json_fields=""
jq_expr=""
# 取 --json / --jq 的值（--json a,b 与 --jq <expr> 的形态）。
# 注意：本段整体在单引号字符串 FAKE_GH_BODY 内，**注释里不能再出现单引号**——
# 它会提前终止字符串并把后半段当命令执行（#710 实现时踩过）。
# 三处分流都靠它们：
#   * pr view 合并态 vs head sha（state/mergeStateStatus/autoMergeRequest/mergedAt）
#   * run view 的 --evidence（#710）：同一个 --json 字段集，表格输出 @tsv、--json 输出对象，
#     因此再按 --jq 是否含 @tsv 分流
#   * --rerun-job（#710）：`--json attempt,jobs` 形态（取当前 attempt + job databaseId）
prev=""
for a in "$@"; do
    case "$a" in
        *"\"RUN\""*) is_snapshot=1 ;;
    esac
    case "$prev" in
        --json) json_fields="$a" ;;
        --jq) jq_expr="$a" ;;
    esac
    prev="$a"
done
# pr view 的三种取数形态（同一个 repo/view 分支，按 --json 字段集分流）：
#   merge   = 合并态（state / mergeStateStatus / autoMergeRequest / mergedAt）
#   commit  = 合并回执的 merge commit（#894）
#   head    = head sha（--new-run / --rerun-failed 的解析）
pr_view_kind="head"
case ",$json_fields," in
    *",autoMergeRequest,"*|*",mergeStateStatus,"*)
        pr_view_merge=1
        pr_view_kind="merge"
        ;;
    *",mergeCommit,"*)
        pr_view_merge=0
        pr_view_kind="commit"
        ;;
    *) pr_view_merge=0 ;;
esac
case "${1:-}/${2:-}" in
    repo/view)
        printf "%s\n" "${FAKE_GH_REPO:-owner/repo}"
        ;;
    pr/checks) seq_get prchecks ;;
    pr/view)
        if [ "$pr_view_merge" -eq 1 ]; then
            # 合并态查询：三种夹具形态，优先级从高到低——
            #   * FAKE_GH_MERGE_ERR：模拟取数失败（gh 报错 + 非 0），验证 unknown 降级
            #   * 响应序列（seq_get prview_merge）：模拟「先 OPEN armed → 重 arm 后 MERGED」
            #   * 单值环境变量（FAKE_GH_PR_STATE / _ARMED / _MERGE_STATUS / _MERGED_AT）
            # 都没设时按 PR 已合并返回（多数夹具只关心 CI 结论）。
            if [ -n "${FAKE_GH_MERGE_ERR:-}" ]; then
                printf "%s\n" "$FAKE_GH_MERGE_ERR" >&2
                exit 1
            fi
            if [ -d "${FAKE_GH_SEQ_DIR:?}/prview_merge" ]; then
                seq_get prview_merge
            else
                printf "%s\t%s\t%s\t%s\n" \
                    "${FAKE_GH_PR_STATE:-MERGED}" \
                    "${FAKE_GH_PR_ARMED:-yes}" \
                    "${FAKE_GH_PR_MERGE_STATUS:-CLEAN}" \
                    "${FAKE_GH_PR_MERGED_AT:--}"
            fi
        elif [ "$pr_view_kind" = "commit" ]; then
            # 合并回执的 merge commit（#894）：FAKE_GH_MERGECOMMIT_ERR 模拟取数失败
            # （gh 报错 + 非 0），验证 merge_commit=unknown 降级；否则给
            # FAKE_GH_MERGE_COMMIT（默认空 = 读不到，与「字段为空」的真实形态一致）。
            if [ -n "${FAKE_GH_MERGECOMMIT_ERR:-}" ]; then
                printf "%s\n" "$FAKE_GH_MERGECOMMIT_ERR" >&2
                exit 1
            fi
            printf "%s\n" "${FAKE_GH_MERGE_COMMIT:-}"
        else
            printf "%s\n" "${FAKE_GH_PR_HEAD:-0123456789abcdef}"
        fi
        ;;
    pr/merge) printf "%s\n" "${FAKE_GH_MERGE_OUT:-auto-merge enabled}"; exit "${FAKE_GH_MERGE_RC:-0}" ;;
    pr/list) seq_get prlist ;;
    run/list)
        case ",$json_fields," in
            # main run 回执（#894）：PR MERGED 后按 merge commit 查一次 main 的 ci.yml run。
            # 字段集带 url 是这条查询的签名（其它 run list 调用取 databaseId / event /
            # status / conclusion 等，不再带 url）。
            *",url,"*)
                # FAKE_GH_RUNLIST_ERR 模拟取数失败（gh 报错 + 非 0）：只对回执这条查询生效，
                # 免得把 --new-run / --rerun-failed 的 runlist 夹具一起打红。
                if [ -n "${FAKE_GH_RUNLIST_ERR:-}" ]; then
                    printf "%s\n" "$FAKE_GH_RUNLIST_ERR" >&2
                    exit 1
                fi
                seq_get mainrun
                ;;
            *) seq_get runlist ;;
        esac
        ;;
    run/view)
        case ",$json_fields," in
            # --evidence（#710）：一次调用同时拿 run 元数据 + 逐 job 明细（含 steps）。
            # 表格与 --json 共用同一 --json 字段集，按 --jq 是否含 @tsv 分流：
            # 表格输出 META/JOB 行，--json 输出单个 JSON 对象。
            *",headSha,"*)
                if [ -n "${FAKE_GH_EVIDENCE_ERR:-}" ]; then
                    printf "%s\n" "$FAKE_GH_EVIDENCE_ERR" >&2
                    exit 1
                fi
                case "$jq_expr" in
                    *@tsv*) seq_get runevidence ;;
                    *) seq_get runevidence_json ;;
                esac
                ;;
            # --rerun-job（#710）：取当前 attempt + job databaseId，以及重跑后的轮询。
            *",attempt,"*) seq_get runattempt ;;
            # --rerun-failed 解析（#939）：`--json jobs` 探测 run 是否已有 failed job；
            # 输出是生产 jq 之后的计数行（length），与 wait_run 的
            # `--json status,conclusion,jobs` 分流；print_failed_jobs 同字段集时复用本序列。
            ,jobs,)
                seq_get runfailed
                ;;
            *)
                if [ "$is_snapshot" -eq 1 ]; then
                    if [ -n "${FAKE_GH_RUNVIEW_ERR:-}" ]; then
                        printf "%s\n" "$FAKE_GH_RUNVIEW_ERR" >&2
                        exit 1
                    fi
                    seq_get runview_snapshot
                else
                    seq_get runview
                fi
                ;;
        esac
        ;;
    run/rerun)
        # --rerun-job（#710）的拒绝路径：当前 attempt 之外的 job id 报
        # `job <id> cannot be rerun`，run 未结束报 `cannot be rerun; ... already running`。
        # 一律走 stderr + 非 0（生产实现把 gh stderr 原样透出）。
        if [ -n "${FAKE_GH_RERUN_ERR:-}" ]; then
            printf "%s\n" "$FAKE_GH_RERUN_ERR" >&2
            exit "${FAKE_GH_RERUN_RC:-1}"
        fi
        printf "rerun queued\n"
        ;;
    api/*) seq_get api ;;
    *) exit 1 ;;
esac
exit "${FAKE_GH_RC:-0}"
'

FAKE_GIT_BODY='
{
    printf -- "--GIT--\n"
    printf "%s\n" "$*"
} >>"${FAKE_GIT_ARGS:?}"
case "$*" in
    *"ls-remote --heads origin"*)
        printf "%s\trefs/heads/%s\n" "${FAKE_GIT_REMOTE_SHA:?}" "selftest-branch"
        ;;
    *"rev-parse --abbrev-ref HEAD"*) printf "%s\n" "${FAKE_GIT_CURRENT_BRANCH:-main}" ;;
    *"rev-parse --verify --quiet"*)
        if [ "${FAKE_GIT_RESOLVE_MISSING:-0}" = "1" ]; then
            exit 1
        fi
        printf "%s\n" "${FAKE_GIT_RESOLVE_SHA:-deadbeef}"
        ;;
    *"rev-parse HEAD"*) printf "%s\n" "${FAKE_GIT_HEAD_SHA:-deadbeef}" ;;
    *) exit 1 ;;
esac
'

selftest_wait_ci() {
    local tmp fails=0 rc=0 before_fails=0
    tmp="$(mktemp -d)" || {
        printf 'selftest: mktemp failed\n' >&2
        return 1
    }
    # EXIT trap 不引用函数局部变量（set -u 下退出时未绑定）
    SELFTEST_TMP="$tmp"
    trap 'rm -rf "$SELFTEST_TMP"' EXIT
    mkdir -p "$tmp/bin" "$tmp/seq" "$tmp/state"
    printf '#!/usr/bin/env bash\n%b' "$FAKE_GH_BODY" >"$tmp/bin/gh"
    printf '#!/usr/bin/env bash\n%b' "$FAKE_GIT_BODY" >"$tmp/bin/git"
    # selftest 等待夹具（#1115）：生产等待循环的 `sleep "$INTERVAL"` 只决定轮询节奏，
    # 用例断言的是轮询次数 / 调用顺序 / 状态转移，不是墙钟。生产端强制 INTERVAL /
    # HEARTBEAT / MERGE_INTERVAL 为 >=1 的整数（非整数 exit 2），把旋钮压到亚秒不可行；
    # 这里用 PATH 里的 fake sleep 立即返回，让用例不再逐次真实等待（本机 2026-12-23 实测
    # ~38s → ~9s；取证见 #1115 关闭评论与 preflight 步骤 15 日志）。
    # 唯一依赖墙钟推进的「总超时」用例用 FAKE_SLEEP_REAL=1 走 `command -p sleep` 真实休眠。
    cat >"$tmp/bin/sleep" <<'SLEEP_EOF'
#!/usr/bin/env bash
if [ "${FAKE_SLEEP_REAL:-0}" = "1" ]; then
    command -p sleep "$@"
fi
exit 0
SLEEP_EOF
    chmod +x "$tmp/bin/gh" "$tmp/bin/git" "$tmp/bin/sleep"
    export FAKE_GH_ARGS="$tmp/gh-calls"
    export FAKE_GIT_ARGS="$tmp/git-calls"
    export FAKE_GH_SEQ_DIR="$tmp/seq"
    export FAKE_GH_STATE="$tmp/state"

    _resp() { # <key> <index>（stdin 为该次响应）
        mkdir -p "$FAKE_GH_SEQ_DIR/$1"
        cat >"$FAKE_GH_SEQ_DIR/$1/$2.out"
    }
    _reset() {
        rm -rf "$tmp/seq" "$tmp/state" "$tmp/gh-calls" "$tmp/git-calls" "$tmp/out" "$tmp/err"
        mkdir -p "$tmp/seq" "$tmp/state"
    }
    _wrun() {
        (
            export PATH="$tmp/bin:$PATH"
            export GH="$tmp/bin/gh"
            export WAIT_CI_INTERVAL="${SELFTEST_INTERVAL:-1}"
            export WAIT_CI_APPEAR_TIMEOUT="${SELFTEST_APPEAR_TIMEOUT:-3}"
            export WAIT_CI_TIMEOUT="${SELFTEST_TIMEOUT:-12}"
            export WAIT_CI_HEARTBEAT="${SELFTEST_HEARTBEAT:-2}"
            # 合并等待间隔也要能被 selftest 压到 1s：默认 90s 会让「等一轮 → 重 arm」
            # 的用例真的挂 3 分钟（#633 C3）。真实休眠由 $tmp/bin/sleep 夹具去掉（#1115），
            # 这些常量保持最小合法整数，轮询次数不变。
            export WAIT_CI_MERGE_INTERVAL="${SELFTEST_MERGE_INTERVAL:-1}"
            "$SCRIPT" "$@"
        ) >"$tmp/out" 2>"$tmp/err"
        rc=$?
    }
    _case=""
    _fail() {
        printf 'selftest FAIL [%s]: %s\n' "$_case" "$*" >&2
        fails=$((fails + 1))
    }
    _want_rc() {
        [ "$rc" -eq "$1" ] ||
            _fail "rc=$rc want=$1 stderr=$(head -c 300 "$tmp/err" | tr '\n' ' ')"
    }
    _want_out() {
        grep -q -- "$1" "$tmp/out" || _fail "stdout missing: $1"
    }
    _want_err() {
        grep -q -- "$1" "$tmp/err" || _fail "stderr missing: $1"
    }
    _want_no_out() {
        grep -q -- "$1" "$tmp/out" && _fail "stdout must not contain: $1"
        return 0
    }
    _want_no_err() {
        grep -q -- "$1" "$tmp/err" && _fail "stderr must not contain: $1"
        return 0
    }
    _want_call() {
        grep -q -- "$1" "$tmp/gh-calls" 2>/dev/null || _fail "fake gh call missing: $1"
    }
    _want_no_call() {
        if [ -f "$tmp/gh-calls" ] && grep -q -- "$1" "$tmp/gh-calls"; then
            _fail "fake gh must not be called with: $1"
        fi
        return 0
    }
    # 字面断言（#1055）：假 gh 不执行 jq，主回执查询的 `--jq` 曾在删 `.[0]` 后仍对数组
    # 取字段（`[.[] | select(...)] | [...]`）而离线全绿；用固定串钉住扁平化的 `.[] | select`。
    _want_call_literal() {
        grep -q -F -- "$1" "$tmp/gh-calls" 2>/dev/null ||
            _fail "fake gh call missing (literal): $1"
        return 0
    }
    # 调用时序断言（#710）：`--rerun-job` 的核心不变量是「先等 run 结束、再 rerun」，
    # 而 _want_call 只看累积日志、断不了顺序。gh-calls 是逐次追加的文本，行号即时间序。
    _want_call_before() { # <first-pattern> <later-pattern>
        local line_a line_b
        line_a="$(grep -n -F -- "$1" "$tmp/gh-calls" 2>/dev/null | head -1 | cut -d: -f1)"
        line_b="$(grep -n -F -- "$2" "$tmp/gh-calls" 2>/dev/null | head -1 | cut -d: -f1)"
        if [ -z "$line_a" ] || [ -z "$line_b" ] || [ "$line_a" -ge "$line_b" ]; then
            _fail "expected call order: \"$1\" (line ${line_a:-none}) before \"$2\" (line ${line_b:-none})"
        fi
        return 0
    }
    _want_call_count() { # <pattern> <expected-count>
        local got
        got="$(grep -c -F -- "$1" "$tmp/gh-calls" 2>/dev/null || true)"
        [ "$got" = "$2" ] || _fail "fake gh call count for \"$1\": got ${got:-0}, want $2"
        return 0
    }
    _begin() {
        _case="$1"
        _reset
        before_fails=$fails
    }
    _end() {
        [ "$fails" -eq "$before_fails" ] && printf 'selftest ok [%s]\n' "$_case"
        return 0
    }

    # ---- 探针 1：--status --jobs 绿（逐 job、耗时、无 failed_step）-----------
    _begin "--status --jobs green run"
    _resp runview_snapshot 001 <<'EOF'
RUN	completed	success	0
JOB	PR scope (fast/full)	completed	success	6	-	-
JOB	Linux (GCC Release)	completed	success	1171	-	-
EOF
    _wrun --status --jobs --run 47445374181
    _want_rc 0
    _want_out "run 47445374181 status=completed conclusion=success"
    _want_out "JOB Linux (GCC Release) | completed/success | 19m31s"
    _want_no_out "failed_step="
    _end

    # ---- 探针 1b：#621 快照读取失败时错误行带 gh stderr 线索 ------------------
    # 零值时间戳（0001-01-01，in_progress job 的 completedAt）导致 jq 抛错的真实形态由
    # live 验证覆盖（jq 在 gh 内部，离线夹具不执行 jq）；这里钉住「错误详情要被透出」，
    # 否则 #621 的根因仍会是不可见的 cannot read run。
    _begin "--status --jobs surfaces the gh error detail"
    export FAKE_GH_RUNVIEW_ERR="strptime: cannot be applied to: 0001-01-01T00:00:00Z"
    _wrun --status --jobs --run 47459999998
    unset FAKE_GH_RUNVIEW_ERR
    _want_rc 2
    _want_err "cannot read run 47459999998"
    _want_err "strptime: cannot be applied to: 0001-01-01T00:00:00Z"
    _end

    # ---- 探针 2：--status --jobs 红（失败 step + ci-log 提示，退出码仍 1）-----
    _begin "--status --jobs failed run"
    _resp runview_snapshot 001 <<'EOF'
RUN	completed	failure	2
JOB	Linux (GCC Release)	completed	success	1171	-	-
JOB	Windows (webui)	completed	failure	432	-	C++ Tests (shard)
JOB	CI gate (required)	completed	failure	16	-	Aggregate upstream conclusions
EOF
    _wrun --status --jobs --run 47146065653
    _want_rc 1
    _want_out 'failed_step="C++ Tests (shard)"'
    _want_err "hint: ./scripts/ci-log.sh 47146065653"
    _end

    # ---- 探针 3：--status --jobs 仍在跑（当前 step，退出码 3）----------------
    _begin "--status --jobs in-progress run"
    _resp runview_snapshot 001 <<'EOF'
RUN	in_progress	-	0
JOB	Windows (webui)	in_progress	-	432	C++ Tests (shard)	-
EOF
    _wrun --status --jobs --run 47999999999
    _want_rc 3
    _want_out 'step="C++ Tests (shard)"'
    _end

    # ---- 回归 1：不带 --jobs 的 --status 输出不变 ----------------------------
    _begin "--status without --jobs (regression)"
    _resp runview 001 <<'EOF'
completed	success
EOF
    _wrun --status --run 47445374181
    _want_rc 0
    _want_out "wait-ci: run 47445374181 success"
    _want_no_out "  JOB "
    _end

    # ---- 回归 2：--status 读到无效 run → 2 ----------------------------------
    _begin "--status with unreadable run"
    _wrun --status --run 1
    _want_rc 2
    _end

    # ---- 回归 3：--status --jobs --pr 绿（checks + 逐 job）------------------
    _begin "--status --jobs PR green"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
Linux (GCC Release)	pass	https://github.com/o/r/actions/runs/555/job/2
EOF
    _resp runview_snapshot 001 <<'EOF'
RUN	completed	success	0
JOB	CI gate (required)	completed	success	16	-	-
JOB	Linux (GCC Release)	completed	success	1171	-	-
EOF
    _wrun --status --jobs --pr 619
    _want_rc 0
    _want_out "JOB Linux (GCC Release) | completed/success | 19m31s"
    _end

    # ---- 回归 4：--status --pr 红（不带 --jobs，打印失败 check）-------------
    _begin "--status PR failed"
    _resp prchecks 001 <<'EOF'
CI gate (required)	fail	https://github.com/o/r/actions/runs/555/job/1
Linux (GCC Release)	pass	https://github.com/o/r/actions/runs/555/job/2
EOF
    _wrun --status --pr 619
    _want_rc 1
    _want_out "FAILED: CI gate (required)"
    _end

    # ---- --new-run --branch：等 head commit 的 run（不命中旧 run）-----------
    _begin "--new-run --branch waits for the head commit run"
    export FAKE_GIT_REMOTE_SHA="aaa111aaa111aaa111aaa111aaa111aaa111aaa1"
    : >"$tmp/empty"
    _resp runlist 001 <"$tmp/empty"
    _resp runlist 002 <"$tmp/empty"
    printf '999\tpull_request\n' >"$tmp/rid999"
    _resp runlist 003 <"$tmp/rid999"
    _resp runview 001 <<'EOF'
in_progress		Linux (GCC Release)=in_progress
EOF
    _resp runview 002 <<'EOF'
completed	success	Linux (GCC Release)=success
EOF
    _wrun --branch fix/issue-618-x --new-run
    _want_rc 0
    _want_out "waiting for the run of head aaa111"
    _want_out "found run 999"
    _want_out "CI green: run 999"
    _want_no_call "run view 111"
    # #618 审查：同一 commit 有多个 workflow 的 run，解析必须带 --workflow ci.yml，
    # 否则会命中 Docs run 并给出错误结论（fixture 无法区分返回哪条，故断言过滤参数）。
    _want_call "run list --commit aaa111aaa111aaa111aaa111aaa111aaa111aaa1 --workflow ci.yml"
    _end

    # ---- --new-run --pr：按 PR headRefOid 等新 run --------------------------
    _begin "--new-run --pr uses PR head commit"
    export FAKE_GH_PR_HEAD="bbb222bbb222bbb222bbb222bbb222bbb222bbb2"
    : >"$tmp/empty2"
    _resp runlist 001 <"$tmp/empty2"
    _resp runlist 002 <"$tmp/empty2"
    printf '777\tpull_request\n' >"$tmp/rid777"
    _resp runlist 003 <"$tmp/rid777"
    _resp runview 001 <<'EOF'
completed	success	Linux (GCC Release)=success
EOF
    _wrun --pr 619 --new-run
    _want_rc 0
    _want_out "found run 777"
    _want_call "pr view 619"
    _want_call "run list --commit bbb222bbb222bbb222bbb222bbb222bbb222bbb2 --workflow ci.yml"
    _end

    # ---- C3 × --new-run：CI 绿后也必须查合并态（不走 wait_pr 的那条路径）----
    #
    # `--pr --new-run` 是「刚 push 完」的常规用法（AGENTS §五 / closeout §4），它走
    # wait_new_run→wait_run_for_sha→wait_run，**不经过 wait_pr**。若合并等待只挂在 wait_pr
    # 上，这条最常用的路径就会绕过它——正是 #632「CI 绿即以为收工」的形态（#633 C3）。
    # 这里钉住「绿了之后确实发出了合并态查询」：夹具给 OPEN+未 armed，走 await_pr_merge
    # 的「未 armed」终态——它不空等、不重 arm，但必须先把状态读出来并明说「还没合并」。
    _begin "--new-run --pr also checks the merge state"
    export FAKE_GH_PR_HEAD="bbb222bbb222bbb222bbb222bbb222bbb222bbb2"
    : >"$tmp/empty4"
    _resp runlist 001 <"$tmp/empty4"
    _resp runlist 002 <"$tmp/empty4"
    printf '778\tpull_request\n' >"$tmp/rid778"
    _resp runlist 003 <"$tmp/rid778"
    _resp runview 001 <<'EOF'
completed	success	Linux (GCC Release)=success
EOF
    # OPEN + 未 armed → await_pr_merge 的「未 armed」终态（不空等、不重 arm）
    export FAKE_GH_PR_STATE="OPEN"
    export FAKE_GH_PR_ARMED="no"
    _wrun --pr 619 --new-run
    unset FAKE_GH_PR_STATE FAKE_GH_PR_ARMED
    _want_rc 0
    _want_out "found run 778"
    _want_out "the PR is NOT merged"
    _want_call "pr view 619 --json state,mergeStateStatus,autoMergeRequest,mergedAt"
    _end

    # ---- --new-run --status：head 的 run 还没出现 → 2（不猜旧 run）----------
    _begin "--status --new-run with no run yet"
    export FAKE_GIT_REMOTE_SHA="ccc333ccc333ccc333ccc333ccc333ccc333ccc3"
    : >"$tmp/empty3"
    _resp runlist 001 <"$tmp/empty3"
    _wrun --status --new-run --branch fix/issue-618-x
    _want_rc 2
    _want_out "no run for head ccc333"
    _want_call "--workflow ci.yml"
    _end

    # ---- --new-run --run：参数错误 ------------------------------------------
    _begin "--new-run with --run is a usage error"
    _wrun --run 42 --new-run
    _want_rc 2
    _end

    # ---- 等待模式失败时 --jobs 打印逐 job 明细 + ci-log 提示 ----------------
    _begin "wait mode failure prints failed step with --jobs"
    _resp runview 001 <<'EOF'
in_progress		Windows (webui)=in_progress
EOF
    _resp runview 002 <<'EOF'
completed	failure	Windows (webui)=failure
EOF
    _resp runview_snapshot 001 <<'EOF'
RUN	completed	failure	1
JOB	Windows (webui)	completed	failure	432	-	C++ Tests (shard)
EOF
    _wrun --run 47146065653 --jobs
    _want_rc 1
    _want_out 'failed_step="C++ Tests (shard)"'
    _want_err "hint: ./scripts/ci-log.sh 47146065653"
    _end

    # ==== #633 C3：CI 绿 ≠ 已合并，--pr 的合并等待状态机 / --status 的 merge_state ====
    #
    # 夹具用「一次 pr checks 绿 + prview_merge 响应序列」模拟状态推进；合并轮询间隔被
    # _wrun 压到 SELFTEST_MERGE_INTERVAL=1s，多轮等待由 fake sleep 立即返回（#1115），
    # 所以以下用例都在亚秒级完成（C3-12 总超时用例除外，它保留真实休眠）。

    # ---- C3-1：先 OPEN armed → 等一轮 → 重 arm → 后续 MERGED → exit 0 ----------
    _begin "PR merge: open+armed -> re-arm -> merged"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
OPEN	yes	CLEAN	-
EOF
    _resp prview_merge 002 <<'EOF'
OPEN	yes	CLEAN	-
EOF
    _resp prview_merge 003 <<'EOF'
MERGED	yes	UNKNOWN	2026-12-05T08:52:14Z
EOF
    _wrun --pr 632
    _want_rc 0
    _want_out "PR #632 MERGED"
    _want_out "auto-merge re-armed on PR #632"
    _want_call "pr merge 632 --auto --squash"
    _end

    # ---- C3-2：首次查询就是 MERGED → 立即 exit 0（不等、不重 arm）------------
    _begin "PR merge: already merged -> immediate exit 0"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
MERGED	yes	CLEAN	2026-12-05T08:52:14Z
EOF
    _wrun --pr 632
    _want_rc 0
    _want_out "PR #632 MERGED"
    _want_no_call "pr merge"
    _end

    # ---- C3-3：CLOSED 未合并 → 非 0（要 2）------------------------------------
    _begin "PR merge: closed without merging -> exit 2"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
CLOSED	no	CLEAN	-
EOF
    _wrun --pr 632
    _want_rc 2
    _want_err "PR #632 is CLOSED without merging"
    _end

    # ---- C3-4：--no-await-merge 退回旧行为（CI 绿立即 0，不查合并态）----------
    _begin "PR merge: --no-await-merge keeps the old behavior"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _wrun --pr 632 --no-await-merge
    _want_rc 0
    _want_out "CI green: PR #632"
    _want_no_out "MERGED"
    _want_no_call "--json state,mergeStateStatus"
    _end

    # ---- C3-4b：WAIT_CI_AWAIT_MERGE=0 与旗标等价 ------------------------------
    _begin "PR merge: WAIT_CI_AWAIT_MERGE=0 keeps the old behavior"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    # _wrun 内层已显式导出合并间隔等变量，这里用子 shell 追加逃生口再调它。
    WAIT_CI_AWAIT_MERGE=0 _wrun --pr 632
    _want_rc 0
    _want_out "CI green: PR #632"
    _want_no_call "--json state,mergeStateStatus"
    _end

    # ---- C3-5：OPEN 但未 armed → 提示且不静默、不重 arm、不空等、exit 0 --------
    _begin "PR merge: open but auto-merge not armed -> hint, no re-arm"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    # 未 armed 是终态：一次查询就下结论（不重 arm —— 授权 manual 的票不许被改成 auto）。
    _resp prview_merge 001 <<'EOF'
OPEN	no	BLOCKED	-
EOF
    _wrun --pr 632
    _want_rc 0
    _want_out "auto-merge is NOT armed"
    _want_out "the PR is NOT merged"
    _want_no_call "pr merge"
    _end

    # ---- C3-6：armed + BLOCKED → 等一轮 → 重 arm → 仍不合 → 明确提示 ----------
    _begin "PR merge: armed+blocked never merges -> re-arm then give up with a hint"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
OPEN	yes	BLOCKED	-
EOF
    _resp prview_merge 002 <<'EOF'
OPEN	yes	BLOCKED	-
EOF
    _resp prview_merge 003 <<'EOF'
OPEN	yes	BLOCKED	-
EOF
    _wrun --pr 632
    _want_rc 0
    _want_out "auto-merge re-armed on PR #632"
    _want_out "is still NOT merged"
    _end

    # ---- C3-7：合并态取数失败 → merge_state=unknown 降级、不影响 CI 结论 ------
    _begin "PR merge: unreadable merge state degrades to unknown"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    export FAKE_GH_MERGE_ERR="could not resolve to a PullRequest"
    _wrun --pr 632
    unset FAKE_GH_MERGE_ERR
    _want_rc 0
    _want_out "CI green: PR #632"
    _want_err "merge_state=unknown"
    _end

    # ---- C3-8：--status --pr 输出 merge_state，退出码仍是 CI 结论 -------------
    _begin "--status --pr prints merge_state without changing the exit code"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
OPEN	yes	CLEAN	-
EOF
    _wrun --status --pr 633
    _want_rc 0
    _want_out "merge_state=OPEN armed=yes merge_status=CLEAN"
    _end

    # ---- C3-9：--status --pr 红时 merge_state 仍打印、退出码仍是 1 ------------
    _begin "--status --pr failed keeps rc=1 and still prints merge_state"
    _resp prchecks 001 <<'EOF'
CI gate (required)	fail	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
MERGED	yes	UNKNOWN	2026-12-05T08:52:14Z
EOF
    _wrun --status --pr 633
    _want_rc 1
    _want_out "merge_state=MERGED"
    _end

    # ---- C3-10：--status --pr 取不到合并态 → merge_state=unknown、退出码不变 --
    _begin "--status --pr degrades merge_state to unknown"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    export FAKE_GH_MERGE_ERR="HTTP 502"
    _wrun --status --pr 633
    unset FAKE_GH_MERGE_ERR
    _want_rc 0
    _want_out "merge_state=unknown"
    _end

    # ---- C3-11：重 arm 失败不当终态（继续等，下一轮 MERGED 仍能 exit 0）-------
    _begin "PR merge: re-arm failure is not terminal"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
OPEN	yes	CLEAN	-
EOF
    _resp prview_merge 002 <<'EOF'
OPEN	yes	CLEAN	-
EOF
    _resp prview_merge 003 <<'EOF'
MERGED	yes	UNKNOWN	2026-12-05T08:52:14Z
EOF
    export FAKE_GH_MERGE_RC=1
    _wrun --pr 632
    unset FAKE_GH_MERGE_RC
    _want_rc 0
    _want_err "re-arm of PR #632 failed"
    _want_out "PR #632 MERGED"
    _end

    # ---- C3-12：合并等待仍受总超时约束（不新造超时机制，走 check_timeout）----
    # 总超时压到 1s、合并间隔 1s：第一轮 sleep 之后第二轮必然越过 check_timeout，
    # 必须以 exit 2 被超时打断，而不是一路走到「重 arm 后放弃」或无限等下去。
    # 超时阈值必须 < 2s：否则「等一轮→重 arm→再等→放弃」的路径会先于超时触发
    # （本函数第二轮就重 arm、第三轮放弃），用例会变成对机器速度的赌注。
    # 本用例用 FAKE_SLEEP_REAL=1 关闭 fake sleep（#1115）：总超时靠墙钟推进，必须真实休眠。
    _begin "PR merge: wait respects the total timeout"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
OPEN	yes	CLEAN	-
EOF
    FAKE_SLEEP_REAL=1 SELFTEST_TIMEOUT=1 SELFTEST_MERGE_INTERVAL=1 _wrun --pr 632
    _want_rc 2
    _want_err "timeout after"
    _end

    # ===== #894：合并后 main run 回执（PR MERGED → 查一次、打印一行、不等待）========
    #
    # 事实（2026-12-15 波末 retro）：本波 13 张票全部 MERGED，但 main 的 push run 没有任何
    # 回执——`--pr` 在 MERGED 那一刻 exit 0，main run 不在任何人的等待面上；run 49318317223
    # 的 required check 因此红了 4 小时 15 分钟（15:26 → 19:41 UTC）无人 rerun。下面钉四件
    # 事：回执形态、「查不到 main run」的降级（不报错、exit 0 不变）、--json 字段，以及
    # 「没合并就完全不查 main」（回执是合并后的动作，不是每次 --pr 都多打两次 API）。

    _begin "main run receipt: merged PR prints its main ci.yml run"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
MERGED	yes	CLEAN	2026-12-15T03:26:00Z
EOF
    export FAKE_GH_MERGE_COMMIT="762715dafb0f1e2d3c4b5a69788796a5b4c3d2e1"
    _resp mainrun 001 <<'EOF'
49318317223	push	completed	failure	https://github.com/o/r/actions/runs/49318317223
EOF
    _wrun --pr 886
    unset FAKE_GH_MERGE_COMMIT
    _want_rc 0
    _want_out "PR #886 MERGED"
    _want_out "main run 49318317223 completed/failure https://github.com/o/r/actions/runs/49318317223"
    _want_call "pr view 886 --json mergeCommit"
    _want_call "run list --commit 762715dafb0f1e2d3c4b5a69788796a5b4c3d2e1 --workflow ci.yml --branch main"
    _want_call_literal '--jq .[] | select(.headSha =='
    _want_no_call "pr merge"
    _end

    # 合并刚发生时常读到 in_progress/queued：回执必须把这个状态说清楚，且**不等待**
    # （不查 job 明细、不再进等待循环）；提示只给 `--status --sha` 复核 / 交 Lead，
    # 不给 `--run`（#928）。
    _begin "main run receipt: a still-running main run is reported, not awaited"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
MERGED	yes	CLEAN	2026-12-15T03:26:00Z
EOF
    export FAKE_GH_MERGE_COMMIT="762715dafb0f1e2d3c4b5a69788796a5b4c3d2e1"
    _resp mainrun 001 <<'EOF'
49320000099	push	in_progress	-	https://github.com/o/r/actions/runs/49320000099
EOF
    _wrun --pr 886
    unset FAKE_GH_MERGE_COMMIT
    _want_rc 0
    _want_out "main run 49320000099 in_progress/- https://github.com/o/r/actions/runs/49320000099"
    _want_out "is still in_progress"
    _want_out "status --sha 762715dafb0f1e2d3c4b5a69788796a5b4c3d2e1"
    _want_out "full 40-hex sha is resolved on the GitHub side, no prior git pull needed"
    _want_out "git pull --ff-only"
    _want_out "hand the snapshot to Lead"
    _want_no_out "wait-ci.sh --run"
    _want_no_call "run view 49320000099"
    _end

    # Actions 还没把 run 建出来（合并后几秒内很常见）：降级成明确一行 + 自查命令，
    # 不报错、不改 exit 0——回执是附加信息，读不到不该把「CI 绿 + 已合并」判成失败。
    # #928：docs-only merge 本就没有 run，提示须说明属预期且 `--branch main` 不代表本票。
    # 夹具必须是 gh `@tsv` 的**真实形态**（四个 "-" 哨兵列）：早先这条用「gh 输出空串」覆盖，
    # 而真实输出是 `-\t-\t-\t-`，`IFS=$'\t' read` 按 IFS 空白规则吃掉前导制表符后判据失效
    # （#894 双轴审 BLOCKING：人类回执打成 `main run - -/ `、--json 输出 `"id":-`）。
    _begin "main run receipt: no main run degrades without changing exit 0"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
MERGED	yes	CLEAN	2026-12-15T03:26:00Z
EOF
    export FAKE_GH_MERGE_COMMIT="762715dafb0f1e2d3c4b5a69788796a5b4c3d2e1"
    _resp mainrun 001 <<'EOF'
-	-	-	-	-
EOF
    _wrun --pr 886
    unset FAKE_GH_MERGE_COMMIT
    _want_rc 0
    _want_out "PR #886 MERGED"
    _want_out "no main run found for merge commit 762715dafb0f"
    _want_out "docs-only merge may have no run for this commit"
    _want_out "wait-ci.sh --status --branch main returns the latest main run, which does not represent this ticket"
    # #1109：`-` 前导格式串必须用 `printf --`；旧写法被 bash 内建 printf 当选项报
    # `invalid option`（stdout 无四列占位行），而调用方降级文案不变——只看 stdout 抓不到。
    _want_no_err "invalid option"
    _end

    # 取数失败（gh 非 0）与「查不到 run」是两种降级：前者说明 gh 读不到，后者说明 Actions
    # 还没建出 run。两者都必须 exit 0，且不能把已绿的合并判红（回执是附加信息）。
    _begin "main run receipt: unreadable main runs degrade without changing exit 0"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
MERGED	yes	CLEAN	2026-12-15T03:26:00Z
EOF
    export FAKE_GH_MERGE_COMMIT="762715dafb0f1e2d3c4b5a69788796a5b4c3d2e1"
    export FAKE_GH_RUNLIST_ERR="HTTP 502: Bad Gateway"
    _wrun --pr 886
    unset FAKE_GH_MERGE_COMMIT FAKE_GH_RUNLIST_ERR
    _want_rc 0
    _want_out "cannot read the main runs for merge commit 762715dafb0f"
    _want_out "latest main run only; it is not this ticket's main run"
    _end

    _begin "main run receipt: unreadable merge commit degrades to unknown"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
MERGED	yes	CLEAN	2026-12-15T03:26:00Z
EOF
    export FAKE_GH_MERGECOMMIT_ERR="could not resolve to a PullRequest"
    _wrun --pr 886
    unset FAKE_GH_MERGECOMMIT_ERR
    _want_rc 0
    _want_out "merge_commit=unknown"
    _want_out "latest main run only; it is not this ticket's main run"
    _end

    # --json（#894 AC2）：回执行改成一行 JSON，供 agent 用 jq 消费；人类回执行不再打，
    # 其余进度行不变。
    _begin "--json on --pr prints the main run receipt as one JSON object"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
MERGED	yes	CLEAN	2026-12-15T03:26:00Z
EOF
    export FAKE_GH_MERGE_COMMIT="762715dafb0f1e2d3c4b5a69788796a5b4c3d2e1"
    _resp mainrun 001 <<'EOF'
49318317223	push	completed	failure	https://github.com/o/r/actions/runs/49318317223
EOF
    _wrun --pr 886 --json
    unset FAKE_GH_MERGE_COMMIT
    _want_rc 0
    _want_out '"merge_commit":"762715dafb0f1e2d3c4b5a69788796a5b4c3d2e1"'
    _want_out '"main_run":{"id":49318317223,"status":"completed","conclusion":"failure","url":"https://github.com/o/r/actions/runs/49318317223"}'
    _want_no_out "main run 49318317223 completed/failure"
    _end

    _begin "--json on --pr reports a missing main run as null"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
MERGED	yes	CLEAN	2026-12-15T03:26:00Z
EOF
    export FAKE_GH_MERGE_COMMIT="762715dafb0f1e2d3c4b5a69788796a5b4c3d2e1"
    _resp mainrun 001 <<'EOF'
-	-	-	-	-
EOF
    _wrun --pr 886 --json
    unset FAKE_GH_MERGE_COMMIT
    _want_rc 0
    _want_out '"main_run":null'
    # #1109：--json 的无 run 分支同样经过 main_run_for_commit，stderr 不得有 invalid option。
    _want_no_err "invalid option"
    _end

    # 不产出回执的组合必须拒绝（否则调用方拿到的是「没有 JSON」而不是错误）。
    # --no-await-merge 与 WAIT_CI_AWAIT_MERGE=0 都是「不查合并态」，永远走不到 MERGED 分支。
    _begin "--json with --pr --no-await-merge is a usage error"
    _wrun --json --pr 5 --no-await-merge
    _want_rc 2
    _want_err "only valid with --evidence"
    _end

    # 未合并（含「未 armed 不空等」的终态）→ 完全不查 main：合并态是回执的前置。
    _begin "main run receipt: an open PR never queries main"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
OPEN	no	BLOCKED	-
EOF
    _wrun --pr 886
    _want_rc 0
    _want_out "the PR is NOT merged"
    _want_no_call "mergeCommit"
    _want_no_call "run list --commit"
    _end

    # ===== #1055：验证事件过滤（只认 push / pull_request，排除 schedule / workflow_dispatch）=====
    #
    # ci.yml 的每日 schedule 与 workflow_dispatch 缓存预热 run 会挂在 main 的 head 上；
    # 不过滤 event 时 --status --sha 会把它们当本票 main run（#1048 实测 run 50920769347）。
    # 夹具直接给出 gh `@tsv` 之后的候选行（假 gh 不执行 jq）：同一 sha 的新 schedule 行
    # 在前、更早的 push 行在后，验证 bash 侧过滤确实挑 push 而不是 `.[0]`。

    _begin "--status --sha picks the push run over a newer schedule run (#1055)"
    _resp runlist 001 <<'EOF'
777	schedule
666	push
EOF
    _resp runview 001 <<'EOF'
completed	failure
EOF
    _wrun --status --sha 9e0426c1
    _want_rc 1
    _want_out "wait-ci: run 666 conclusion=failure"
    _want_call "run view 666 --json status,conclusion"
    _want_no_call "run view 777"
    _end

    _begin "--status --sha with only schedule/workflow_dispatch runs returns 2 (#1055)"
    _resp runlist 001 <<'EOF'
777	schedule
888	workflow_dispatch
EOF
    _wrun --status --sha 9e0426c1
    _want_rc 2
    _want_out "no verification run (push/pull_request) found for sha 9e0426c1"
    _want_out "schedule/workflow_dispatch cache-warm runs are ignored"
    _want_no_call "run view"
    _end

    _begin "--status --sha still accepts a pull_request run (PR head usage)"
    _resp runlist 001 <<'EOF'
555	pull_request
EOF
    _resp runview 001 <<'EOF'
completed	success
EOF
    _wrun --status --sha 9e0426c1
    _want_rc 0
    _want_out "wait-ci: run 555 success"
    _end

    _begin "--status --branch picks the newest verification run and ignores schedule (#1055)"
    _resp runlist 001 <<'EOF'
900	schedule
901	push
EOF
    _resp runview 001 <<'EOF'
completed	success
EOF
    _wrun --status --branch main
    _want_rc 0
    _want_out "wait-ci: run 901 success"
    _want_no_call "run view 900"
    _end

    _begin "--status --branch with only a warm run returns 2 (#1055)"
    _resp runlist 001 <<'EOF'
900	schedule
EOF
    _wrun --status --branch main
    _want_rc 2
    _want_out "no verification run (push/pull_request) found for branch main"
    _want_no_call "run view"
    _end

    _begin "--status --new-run ignores schedule runs for the head commit (#1055)"
    export FAKE_GIT_REMOTE_SHA="ccc333ccc333ccc333ccc333ccc333ccc333ccc3"
    _resp runlist 001 <<'EOF'
900	schedule
901	pull_request
EOF
    _resp runview 001 <<'EOF'
completed	success
EOF
    _wrun --status --new-run --branch fix/issue-618-x
    _want_rc 0
    _want_out "wait-ci: run 901 success"
    _want_no_call "run view 900"
    _end

    _begin "--sha wait ignores schedule runs and waits on the push run (#1055)"
    _resp runlist 001 <<'EOF'
777	schedule
666	push
EOF
    _resp runview 001 <<'EOF'
completed	success	Linux (GCC Release)=success
EOF
    _wrun --sha 9e0426c1
    _want_rc 0
    _want_out "found run 666 for deadbeef"
    _want_no_call "run view 777"
    _end

    _begin "--branch wait ignores schedule runs (#1055)"
    _resp runlist 001 <<'EOF'
900	completed	schedule
901	completed	push
EOF
    _resp runview 001 <<'EOF'
completed	success	Linux (GCC Release)=success
EOF
    _wrun --branch main
    _want_rc 0
    _want_out "found run 901 for branch main"
    _want_no_call "run view 900"
    _end

    _begin "--pr merge receipt ignores a newer schedule run and reports the push run (#1055)"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
MERGED	yes	CLEAN	2026-12-22T03:26:00Z
EOF
    export FAKE_GH_MERGE_COMMIT="762715dafb0f1e2d3c4b5a69788796a5b4c3d2e1"
    _resp mainrun 001 <<'EOF'
900	schedule	completed	success	https://github.com/o/r/actions/runs/900
800	push	completed	failure	https://github.com/o/r/actions/runs/800
EOF
    _wrun --pr 886
    unset FAKE_GH_MERGE_COMMIT
    _want_rc 0
    _want_out "main run 800 completed/failure https://github.com/o/r/actions/runs/800"
    _want_no_out "main run 900"
    _end

    _begin "--pr merge receipt treats only schedule/workflow_dispatch runs as no main run (#1055)"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
MERGED	yes	CLEAN	2026-12-22T03:26:00Z
EOF
    export FAKE_GH_MERGE_COMMIT="762715dafb0f1e2d3c4b5a69788796a5b4c3d2e1"
    _resp mainrun 001 <<'EOF'
900	schedule	completed	success	https://github.com/o/r/actions/runs/900
901	workflow_dispatch	completed	success	https://github.com/o/r/actions/runs/901
EOF
    _wrun --pr 886
    unset FAKE_GH_MERGE_COMMIT
    _want_rc 0
    _want_out "no main run found for merge commit 762715dafb0f"
    _want_no_out "main run 900"
    _want_no_out "main run 901"
    _end

    _begin "--rerun-failed ignores a schedule failure and picks the push failure (#1055)"
    _resp runlist 001 <<'EOF'
900	schedule	completed	failure
800	push	completed	failure
EOF
    _resp runview 001 <<'EOF'
completed	failure	Windows (ctp-master)=failure
EOF
    _resp runview 002 <<'EOF'
completed	success	Windows (ctp-master)=success
EOF
    _wrun --rerun-failed --pr 937
    _want_rc 0
    _want_out "waiting for run 800 to finish before rerunning failed jobs..."
    _want_out "ci-log.sh caches artifacts per attempt"
    _want_call "run rerun 800 --failed"
    _want_no_call "run rerun 900"
    _want_no_call "run view 900"
    _end

    _begin "--evidence <pr-number> ignores schedule runs when resolving the PR run (#1055)"
    _resp runlist 001 <<'EOF'
900	schedule
777	pull_request
EOF
    _resp runevidence 001 <<'EOF'
META	completed	success	0123456789abcdef	https://github.com/o/r/actions/runs/777	1	2026-12-08T10:00:00Z	CI	777
JOB	Linux (GCC Release)	147651768098	completed	success	2026-12-08T10:00:10Z	2026-12-08T10:19:41Z	1171	-	yes
EOF
    _wrun --evidence 718
    _want_rc 0
    _want_out "run 777 attempt 1"
    _want_no_call "run view 900"
    _end

    # ===== #710：--evidence / --rerun-job（flake 取证唯一入口）===============
    # 夹具按 #694 的真实形态构造：run 48115473326 的 attempt 1/2/3 全绿（Windows
    # (ctp-master) 的 3 个 job id 见 .cache/handoff/2026-12-09-694-close.md）；
    # run 48095977959 的 attempt 1/2 红、失败 step = C++ Tests (shard)。
    #
    # 假 gh 不执行 jq：响应文件就是生产实现 `--jq` 之后的**原始输出行**，列序必须与
    # 生产 jq 一致（表格 = META/JOB @tsv 行；rerun-job 轮询 = attempt 行 + job @tsv 行）。
    # 这是刻意取舍：离线钉状态机与输出形态，jq 表达式本身由 AC1 的真 run 实测覆盖。

    _begin "--evidence prints a markdown table with job ids and rerun command"
    _resp runevidence 001 <<'EOF'
META	completed	success	8bc2202e19785b9fb24307b57c470d45b271e88a	https://github.com/ockham001/dztrader/actions/runs/48115473326	3	2026-12-08T17:37:28Z	CI	48115473326
JOB	Windows (ctp-master)	147669531709	completed	success	2026-12-08T17:37:34Z	2026-12-08T17:45:43Z	489	-	yes
JOB	Linux (webui)	147669533911	completed	success	2026-12-08T17:13:32Z	2026-12-08T17:21:43Z	491	-	no
JOB	Linux (GCC Release)	147669605937	completed	skipped	2026-12-08T17:37:38Z	2026-12-08T17:12:52Z	-	-	no
EOF
    _wrun --evidence 48115473326
    _want_rc 0
    _want_out "CI evidence: run 48115473326 attempt 3"
    _want_out "| 1 | Windows (ctp-master) | 147669531709 | success | yes |"
    _want_out "| 3 | Linux (GCC Release) | 147669605937 | skipped | no |"
    _want_out "gh run rerun 48115473326 --job <job-id>"
    _want_out "hint: run is at attempt 3"
    _want_call "run view 48115473326 --json attempt,status,conclusion,startedAt,headSha,url,workflowName,databaseId,jobs"
    _want_no_call "pr view"
    _end

    _begin "--evidence --attempt passes the attempt through to gh"
    _resp runevidence 001 <<'EOF'
META	completed	success	8bc2202e19785b9fb24307b57c470d45b271e88a	https://github.com/ockham001/dztrader/actions/runs/48115473326	1	2026-12-08T17:12:37Z	CI	48115473326
JOB	Windows (ctp-master)	147654982507	completed	success	2026-12-08T17:17:20Z	2026-12-08T17:26:10Z	530	-	yes
EOF
    _wrun --evidence 48115473326 --attempt 1
    _want_rc 0
    _want_out "| 1 | Windows (ctp-master) | 147654982507 | success | yes |"
    _want_call "run view 48115473326 --attempt 1 --json attempt,status"
    _want_no_out "hint: run is at attempt"
    _end

    # 快照只负责取证，不判定 CI 结论：红 run 也要 exit 0（否则 agent 会把它当失败重试）
    _begin "--evidence on a red run still exits 0 and shows the failed step"
    _resp runevidence 001 <<'EOF'
META	completed	failure	4a19d94ec938be02465056e91a6a83c99267a04e	https://github.com/ockham001/dztrader/actions/runs/48095977959	1	2026-12-08T15:38:09Z	CI	48095977959
JOB	Windows (ctp-master)	147584644817	completed	failure	2026-12-08T15:41:46Z	2026-12-08T15:49:27Z	461	C++ Tests (shard)	yes
EOF
    _wrun --evidence 48095977959
    _want_rc 0
    _want_out "conclusion: failure"
    _want_out "C++ Tests (shard)"
    _end

    _begin "--evidence --json prints the structured snapshot"
    _resp runevidence_json 001 <<'EOF'
{"run":{"id":48115473326,"attempt":3,"conclusion":"success"},"jobs":[{"name":"Windows (ctp-master)","databaseId":147669531709,"ranThisAttempt":true}],"rerunCommand":"gh run rerun 48115473326 --job <job-id>"}
EOF
    _wrun --evidence 48115473326 --json
    _want_rc 0
    _want_out '"rerunCommand"'
    _want_out '"ranThisAttempt":true'
    _end

    # 不存在的 attempt：gh 报 failed to get run: HTTP 404 ...，错误行必须带出来，
    # 否则「为什么没有 attempt 4」会变成不可见（#621 同类问题）。
    _begin "--evidence surfaces the gh error for a missing attempt"
    export FAKE_GH_EVIDENCE_ERR="failed to get run: HTTP 404: Not Found (https://api.github.com/repos/ockham001/dztrader/actions/runs/48115473326/attempts/4?exclude_pull_requests=true)"
    _wrun --evidence 48115473326 --attempt 4
    unset FAKE_GH_EVIDENCE_ERR
    _want_rc 2
    _want_err "cannot read run 48115473326 attempt 4"
    _want_err "HTTP 404"
    _end

    # 位置参数自动判别：3 位 = PR（取 head commit 的 run），11 位 = run id
    _begin "--evidence <pr-number> resolves the run of the PR head commit"
    _resp runlist 001 <<'EOF'
999888	pull_request
EOF
    _resp runevidence 001 <<'EOF'
META	completed	success	0123456789abcdef	https://github.com/o/r/actions/runs/999888	1	2026-12-08T10:00:00Z	CI	999888
JOB	Linux (GCC Release)	147651768098	completed	success	2026-12-08T10:00:10Z	2026-12-08T10:19:41Z	1171	-	yes
EOF
    _wrun --evidence 718
    _want_rc 0
    _want_out "run 999888 attempt 1"
    _want_call "pr view 718 --json headRefOid"
    _end

    # #1136：`pr <n>` / `run <id|url>` 显式别名（旧用法文本把目标写成 pr/run 二选一占位符，
    # 会被读成两个位置参数；旧实现下 `--evidence pr 1131` 报裸 `unexpected argument: 1131`）。
    _begin "--evidence pr <n> alias resolves the run of the PR head commit"
    _resp runlist 001 <<'EOF'
999888	pull_request
EOF
    _resp runevidence 001 <<'EOF'
META	completed	success	0123456789abcdef	https://github.com/o/r/actions/runs/999888	1	2026-12-08T10:00:00Z	CI	999888
JOB	Linux (GCC Release)	147651768098	completed	success	2026-12-08T10:00:10Z	2026-12-08T10:19:41Z	1171	-	yes
EOF
    _wrun --evidence pr 1131
    _want_rc 0
    _want_out "run 999888 attempt 1"
    _want_call "pr view 1131 --json headRefOid"
    _end

    # 用 <8 位 id（1234）：通用 `--evidence <n>` 的 ≥8 位阈值本会把它判成 PR；
    # 别名必须显式定 run（否则本用例会去调 pr view / run list，断言转红）。
    _begin "--evidence run <id> alias passes the run id straight through"
    _resp runevidence 001 <<'EOF'
META	completed	success	8bc2202e19785b9fb24307b57c470d45b271e88a	https://github.com/ockham001/dztrader/actions/runs/1234	3	2026-12-08T17:37:28Z	CI	1234
JOB	Windows (ctp-master)	147669531709	completed	success	2026-12-08T17:37:34Z	2026-12-08T17:45:43Z	489	-	yes
EOF
    _wrun --evidence run 1234
    _want_rc 0
    _want_out "CI evidence: run 1234 attempt 3"
    _want_call "run view 1234 --json attempt,status,conclusion,startedAt,headSha,url,workflowName,databaseId,jobs"
    _want_no_call "pr view"
    _want_no_call "run list"
    _end

    _begin "--evidence run <run-url> alias resolves the run from the URL"
    _resp runevidence 001 <<'EOF'
META	completed	success	8bc2202e19785b9fb24307b57c470d45b271e88a	https://github.com/ockham001/dztrader/actions/runs/48115473326	3	2026-12-08T17:37:28Z	CI	48115473326
JOB	Windows (ctp-master)	147669531709	completed	success	2026-12-08T17:37:34Z	2026-12-08T17:45:43Z	489	-	yes
EOF
    _wrun --evidence run https://github.com/ockham001/dztrader/actions/runs/48115473326
    _want_rc 0
    _want_out "CI evidence: run 48115473326 attempt 3"
    _want_call "run view 48115473326 --json attempt,status,conclusion,startedAt,headSha,url,workflowName,databaseId,jobs"
    _want_no_call "pr view"
    _end

    # 既有 `--evidence <n>` 形态行为/退出码不变（对照上面的别名用例）。
    _begin "--evidence <n> keeps resolving a numeric target as a PR"
    _resp runlist 001 <<'EOF'
999888	pull_request
EOF
    _resp runevidence 001 <<'EOF'
META	completed	success	0123456789abcdef	https://github.com/o/r/actions/runs/999888	1	2026-12-08T10:00:00Z	CI	999888
JOB	Linux (GCC Release)	147651768098	completed	success	2026-12-08T10:00:10Z	2026-12-08T10:19:41Z	1171	-	yes
EOF
    _wrun --evidence 1131
    _want_rc 0
    _want_out "run 999888 attempt 1"
    _want_call "pr view 1131 --json headRefOid"
    _end

    _begin "--evidence pr with a non-numeric target gives an actionable error"
    _wrun --evidence pr abc
    _want_rc 2
    _want_err "--evidence pr needs a PR number"
    _want_no_err "unexpected argument"
    _end

    _begin "--evidence pr without a PR number gives an actionable error"
    _wrun --evidence pr
    _want_rc 2
    _want_err "--evidence pr needs a PR number"
    _want_no_err "unexpected argument"
    _end

    _begin "--evidence run with a non-run target gives an actionable error"
    _wrun --evidence run abc
    _want_rc 2
    _want_err "--evidence run needs a run id or run url"
    _want_no_err "unexpected argument"
    _end

    _begin "--evidence run without a run id gives an actionable error"
    _wrun --evidence run
    _want_rc 2
    _want_err "--evidence run needs a run id or run url"
    _want_no_err "unexpected argument"
    _end

    _begin "--evidence with an unrecognised target points at the correct forms"
    _wrun --evidence abc
    _want_rc 2
    _want_err "--evidence <pr-number> or --evidence <run-id>"
    _want_no_err "unexpected argument"
    _end

    _begin "--evidence without a target is a usage error"
    _wrun --evidence
    _want_rc 2
    _end

    # --json 的第二个合法用途是 --pr 的合并回执（#894）；不产出回执的组合（--status /
    # --rerun-failed / --rerun-job / --new-run）一律按参数错误拒绝，避免给出空 JSON。
    _begin "--json with --status is a usage error"
    _wrun --json --status --pr 5
    _want_rc 2
    _want_err "only valid with --evidence"
    _end

    # ---- --rerun-job：AC2 核心——run 未结束时先等再 rerun --------------------
    # 夹具：run 999 先 in_progress（wait_run 第一轮）→ 下一轮 completed success
    # （第二轮；fake sleep 立即返回，#1115）；之后才允许出现 run rerun。
    # gh-calls 是逐次追加的文本，行号即时间序，
    # 用 _want_call_before 钉「先等后 rerun」，_want_call_count 钉住了两轮轮询。
    _begin "--rerun-job waits for the run to finish before rerunning (AC2)"
    _resp runlist 001 <<'EOF'
999	pull_request
EOF
    _resp runview 001 <<'EOF'
in_progress		Windows (ctp-master)=in_progress
EOF
    _resp runview 002 <<'EOF'
completed	success	Windows (ctp-master)=success
EOF
    _resp runattempt 001 <<'EOF'
1
Windows (ctp-master)	147654982507	completed	success	530	-
EOF
    _resp runattempt 002 <<'EOF'
2
Windows (ctp-master)	147662765568	completed	success	469	-
EOF
    # PR 处于 OPEN+armed（没合并）：钉住「等 run 结束 ≠ 等 PR 合并」。若 rerun_job 的
    # wait_run 子 shell 不强制 AWAIT_MERGE=0，这里会进 await_pr_merge——按默认合并间隔
    # 白等 2 轮、并调用 `gh pr merge --auto --squash` 重 arm（standards 审查实测复现）。
    # 这三行走假 gh 的默认单值分支，同时回归「FAKE_GH_BODY 单引号 printf 损坏」的修复：
    # 默认值必须是 MERGED/yes/CLEAN/- 四列 tab，其他形态说明夹具格式串又被写坏了。
    export FAKE_GH_PR_STATE=OPEN FAKE_GH_PR_ARMED=yes FAKE_GH_PR_MERGE_STATUS=CLEAN
    _wrun --rerun-job "Windows (ctp-master)" --pr 694
    unset FAKE_GH_PR_STATE FAKE_GH_PR_ARMED FAKE_GH_PR_MERGE_STATUS
    _want_rc 0
    _want_out "waiting for run 999 to finish"
    _want_out 'rerun #1 of job "Windows (ctp-master)" queued'
    _want_out 'attempt 2: job "Windows (ctp-master)" id=147662765568'
    _want_out 'is green for 1 consecutive rerun(s) in run 999'
    _want_call "run rerun 999 --job 147654982507"
    _want_call_count "run view 999 --json status,conclusion,jobs" 2
    _want_call_before "run view 999 --json status,conclusion,jobs" "run rerun 999 --job"
    _want_no_call "pr merge"
    _want_no_call "mergeStateStatus"
    _end

    # 每次 rerun 都 +1 attempt、job databaseId 每个 attempt 一套：第二轮必须用
    # 刚等到的 attempt 2 的 id（222），复用第一轮 id（111）会被 GitHub 拒。
    _begin "--rerun-job --times 2 reruns with the fresh attempt's job id each time"
    _resp runlist 001 <<'EOF'
999	pull_request
EOF
    _resp runview 001 <<'EOF'
completed	success	Windows (ctp-master)=success
EOF
    _resp runattempt 001 <<'EOF'
1
Windows (ctp-master)	111	completed	success	530	-
EOF
    _resp runattempt 002 <<'EOF'
2
Windows (ctp-master)	222	completed	success	469	-
EOF
    _resp runattempt 003 <<'EOF'
3
Windows (ctp-master)	333	completed	success	471	-
EOF
    _wrun --rerun-job "Windows (ctp-master)" --pr 694 --times 2
    _want_rc 0
    _want_out 'is green for 2 consecutive rerun(s) in run 999'
    _want_call "run rerun 999 --job 111"
    _want_call "run rerun 999 --job 222"
    _want_call_count "run rerun 999 --job" 2
    _end

    _begin "--rerun-job reports the red rerun and exits 1"
    _resp runlist 001 <<'EOF'
999	pull_request
EOF
    _resp runview 001 <<'EOF'
completed	success	Windows (ctp-master)=success
EOF
    _resp runattempt 001 <<'EOF'
1
Windows (ctp-master)	111	completed	success	530	-
EOF
    _resp runattempt 002 <<'EOF'
2
Windows (ctp-master)	222	completed	success	469	-
EOF
    _resp runattempt 003 <<'EOF'
3
Windows (ctp-master)	333	completed	failure	461	C++ Tests (shard)
EOF
    _wrun --rerun-job "Windows (ctp-master)" --pr 694 --times 2
    _want_rc 1
    _want_err 'turned red at rerun 2 of 2'
    _end

    # GitHub 的拒绝形态（#694 实测：旧 attempt 的 id → `job <id> cannot be rerun`；
    # run 未结束 → `cannot be rerun; This workflow is already running`）：必须 exit 2
    # 且把 gh 的原文透出，不能静默当成功。
    _begin "--rerun-job surfaces the rerun rejection"
    _resp runlist 001 <<'EOF'
999	pull_request
EOF
    _resp runview 001 <<'EOF'
completed	success	Windows (ctp-master)=success
EOF
    _resp runattempt 001 <<'EOF'
1
Windows (ctp-master)	147654982507	completed	success	530	-
EOF
    export FAKE_GH_RERUN_ERR="job 147654982507 cannot be rerun"
    _wrun --rerun-job "Windows (ctp-master)" --pr 694
    unset FAKE_GH_RERUN_ERR
    _want_rc 2
    _want_err "rerun rejected for job 147654982507"
    _want_err "cannot be rerun"
    _end

    _begin "--rerun-job fails fast on an unknown job name"
    _resp runlist 001 <<'EOF'
999	pull_request
EOF
    _resp runview 001 <<'EOF'
completed	success	Linux (webui)=success
EOF
    _resp runattempt 001 <<'EOF'
1
Linux (webui)	555	completed	success	491	-
EOF
    _wrun --rerun-job "Windows (ctp-master)" --pr 694
    _want_rc 2
    _want_err 'no job named "Windows (ctp-master)"'
    _want_err "--evidence 999"
    _end

    _begin "--rerun-job with --rerun-failed is a usage error"
    _wrun --rerun-job "X" --pr 5 --rerun-failed
    _want_rc 2
    _want_err "cannot be combined"
    _end

    # 回归（#710 standards 审查）：FAKE_GH_BODY 里曾用单引号 printf，单引号提前终止
    # body 字符串、`\t`/`\n` 退化，假 gh 的默认合并态单值输出成 `MERGEDtyestCLEANt-n`，
    # 被解析成「OPEN 未 armed」——夹具一直静默地假绿。这里钉住默认单值的完整四列。
    _begin "fake gh default merge state parses as MERGED (fixture format regression)"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _wrun --status --pr 694
    _want_rc 0
    _want_out "state=MERGED"
    _want_out "armed=yes"
    _want_out "merge_status=CLEAN"
    _end

    # ---- --rerun-failed 解析（#939）：in_progress + 已有 failed job 的 run 必须可解析 ----
    # 夹具照着 run 49829904236：PR head 上的 run 仍 in_progress（Windows ctp-master 还在跑），
    # 但 Windows sysmon-api 已 failed。旧 `_newest_failed_run` 只看 conclusion → 空串 →
    # exit 2 `cannot resolve a run`；现在应选中 999，先等它结束，再只重跑失败 job。
    _begin "--rerun-failed resolves an in-progress run with a failed job (#939 AC1)"
    _resp runlist 001 <<'EOF'
999	pull_request	in_progress	-
EOF
    _resp runfailed 001 <<'EOF'
1
EOF
    _resp runview 001 <<'EOF'
in_progress		Windows (sysmon-api)=failure | Windows (ctp-master)=in_progress
EOF
    _resp runview 002 <<'EOF'
completed	failure	Windows (sysmon-api)=failure | Windows (ctp-master)=success
EOF
    _resp runview 003 <<'EOF'
completed	success	Windows (sysmon-api)=success | Windows (ctp-master)=success
EOF
    _wrun --rerun-failed --pr 937
    _want_rc 0
    _want_out "waiting for run 999 to finish before rerunning failed jobs..."
    _want_out "rerun of 999 queued; waiting for the new attempt..."
    _want_out "CI green: run 999"
    _want_out "hint: rerun green on the same commit"
    _want_call "pr view 937 --json headRefOid"
    _want_call "run view 999 --json jobs"
    _want_call "run rerun 999 --failed"
    _want_call_count "run view 999 --json status,conclusion,jobs" 3
    _want_call_before "run view 999 --json status,conclusion,jobs" "run rerun 999 --failed"
    _want_no_out "cannot resolve"
    _end

    # 「不误选已绿 run」：最新 run 全绿 → 不解析（exit 2），错误给 --run <id> / --sha <head>。
    _begin "--rerun-failed skips green runs and hints --run/--sha (#939 AC2)"
    _resp runlist 001 <<'EOF'
888	pull_request	completed	success
EOF
    _wrun --rerun-failed --pr 937
    _want_rc 2
    _want_err "cannot resolve a run for pr 937"
    _want_err "--run <id>"
    _want_err "--sha <head>"
    _want_no_call "run rerun"
    _want_no_call "run view"
    _end

    # 「无失败 job」：in_progress 但还没有 failed job → 不解析（没有可重跑对象），同样给 hints。
    _begin "--rerun-failed skips an in-progress run with no failed job yet (#939 AC2)"
    _resp runlist 001 <<'EOF'
777	pull_request	in_progress	-
EOF
    _resp runfailed 001 <<'EOF'
0
EOF
    _wrun --rerun-failed --pr 937
    _want_rc 2
    _want_err "cannot resolve a run for pr 937"
    _want_err "--run <id>"
    _want_err "--sha <head>"
    _want_call "run view 777 --json jobs"
    _want_no_call "run rerun"
    _end

    # 探测 run 失败（gh 返回非数字/空）：跳过该候选继续看下一个（不能误把它当失败 run）。
    _begin "--rerun-failed skips a candidate when the failed-job probe fails"
    _resp runlist 001 <<'EOF'
777	pull_request	in_progress	-
666	pull_request	completed	failure
EOF
    _resp runfailed 001 <<'EOF'
not-a-number
EOF
    _resp runview 001 <<'EOF'
completed	failure	Windows (ctp-master)=failure
EOF
    _resp runview 002 <<'EOF'
completed	success	Windows (ctp-master)=success
EOF
    _wrun --rerun-failed --pr 937
    _want_rc 0
    _want_out "waiting for run 666 to finish before rerunning failed jobs..."
    _want_call "run view 777 --json jobs"
    _want_call "run rerun 666 --failed"
    _want_no_call "run rerun 777"
    _want_no_call "run view 777 --json status,conclusion,jobs"
    _end

    # 最新 run 已绿、但更早有一个失败 run：仍选失败 run（不误选已绿 run）。
    _begin "--rerun-failed picks the older failed run over a newer green run"
    _resp runlist 001 <<'EOF'
888	pull_request	completed	success
777	pull_request	completed	failure
EOF
    _resp runview 001 <<'EOF'
completed	failure	Windows (ctp-master)=failure
EOF
    _resp runview 002 <<'EOF'
completed	success	Windows (ctp-master)=success
EOF
    _wrun --rerun-failed --pr 937
    _want_rc 0
    _want_out "waiting for run 777 to finish before rerunning failed jobs..."
    _want_call "run rerun 777 --failed"
    _want_no_call "run rerun 888"
    _want_no_call "run view 888"
    _end

    # `--run <id>` 直传：不经 run list / pr view 解析，直接等该 run 结束 → 重跑失败 job。
    _begin "--rerun-failed --run passes the run id straight through"
    _resp runview 001 <<'EOF'
completed	failure	Windows (sysmon-api)=failure
EOF
    _resp runview 002 <<'EOF'
completed	success	Windows (sysmon-api)=success
EOF
    _wrun --rerun-failed --run 555
    _want_rc 0
    _want_out "waiting for run 555 to finish before rerunning failed jobs..."
    _want_out "CI green: run 555"
    _want_call "run rerun 555 --failed"
    _want_no_call "run list"
    _want_no_call "pr view"
    _end

    # ===== #1153：远端-only 完整 40-hex sha（squash 合并后本地 main 尚未 pull）==========
    #
    # 四个解析点统一走 resolve_sha_target：本地 git 能解析（短/长 sha）走本地；本地解析
    # 不出的完整 40-hex 原样交 gh run list --commit（GitHub 侧解析，不自动 pull）并在
    # stderr 打一行回退提示；短 sha 本地无仍 rc=2 cannot resolve commit + 可操作 hint。
    # 夹具用假 git 的 FAKE_GIT_RESOLVE_MISSING=1 模拟「本地没有该 commit」。

    _begin "--status --sha resolves a remote-only full 40-hex sha (#1153)"
    export FAKE_GIT_RESOLVE_MISSING=1
    _resp runlist 001 <<'EOF'
777	schedule
666	push
EOF
    _resp runview 001 <<'EOF'
completed	success
EOF
    _wrun --status --sha 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58
    unset FAKE_GIT_RESOLVE_MISSING
    _want_rc 0
    _want_out "wait-ci: run 666 success"
    _want_no_out "cannot resolve commit"
    _want_call "run list --commit 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58 --workflow ci.yml"
    _want_call "run view 666 --json status,conclusion"
    _want_no_call "run view 777"
    _want_err "wait-ci: commit 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58 is not in local git; using the full 40-hex sha directly (GitHub-side lookup, no git pull needed)"
    _end

    _begin "--status --sha remote-only full 40-hex red run returns 1 (#1153)"
    export FAKE_GIT_RESOLVE_MISSING=1
    _resp runlist 001 <<'EOF'
666	push
EOF
    _resp runview 001 <<'EOF'
completed	failure
EOF
    _wrun --status --sha 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58
    unset FAKE_GIT_RESOLVE_MISSING
    _want_rc 1
    _want_out "wait-ci: run 666 conclusion=failure"
    _want_err "not in local git"
    _end

    _begin "--status --sha remote-only full 40-hex in-progress run returns 3 (#1153)"
    export FAKE_GIT_RESOLVE_MISSING=1
    _resp runlist 001 <<'EOF'
666	push
EOF
    _resp runview 001 <<'EOF'
in_progress	-
EOF
    _wrun --status --sha 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58
    unset FAKE_GIT_RESOLVE_MISSING
    _want_rc 3
    _want_out "wait-ci: run 666 status=in_progress"
    _want_err "not in local git"
    _end

    _begin "--status --sha remote-only full 40-hex with only warm runs returns 2 (#1153)"
    export FAKE_GIT_RESOLVE_MISSING=1
    _resp runlist 001 <<'EOF'
777	schedule
888	workflow_dispatch
EOF
    _wrun --status --sha 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58
    unset FAKE_GIT_RESOLVE_MISSING
    _want_rc 2
    _want_out "no verification run (push/pull_request) found for sha 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58"
    _want_out "schedule/workflow_dispatch cache-warm runs are ignored"
    _want_no_out "cannot resolve commit"
    _want_no_call "run view"
    _want_err "not in local git"
    _end

    _begin "--status --sha lowercases a remote-only uppercase 40-hex sha (#1153)"
    export FAKE_GIT_RESOLVE_MISSING=1
    _resp runlist 001 <<'EOF'
666	push
EOF
    _resp runview 001 <<'EOF'
completed	success
EOF
    _wrun --status --sha 8A3A6AC481C5FDEAAA488FDF737253F8478E1C58
    unset FAKE_GIT_RESOLVE_MISSING
    _want_rc 0
    _want_call "run list --commit 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58 --workflow ci.yml"
    _want_err "commit 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58 is not in local git"
    _end

    _begin "--status --sha short sha not in local git gives cannot resolve commit (#1153)"
    export FAKE_GIT_RESOLVE_MISSING=1
    _wrun --status --sha 8a3a6ac4
    unset FAKE_GIT_RESOLVE_MISSING
    _want_rc 2
    _want_err "wait-ci: cannot resolve commit: 8a3a6ac4"
    _want_err "full 40-hex sha"
    _want_err "git pull --ff-only"
    _want_no_err "not in local git"
    _want_no_call "run list"
    _want_no_call "run view"
    _end

    _begin "--sha short sha not in local git gives cannot resolve commit and hint (#1153)"
    export FAKE_GIT_RESOLVE_MISSING=1
    _wrun --sha 8a3a6ac4
    unset FAKE_GIT_RESOLVE_MISSING
    _want_rc 2
    _want_err "error: cannot resolve commit: 8a3a6ac4"
    _want_err "a short sha must resolve in local git"
    _want_err "git pull --ff-only"
    _want_no_err "not in local git"
    _want_no_call "run list"
    _want_no_call "run view"
    _end

    _begin "--status --sha local full 40-hex keeps local resolution and prints no fallback hint (#1153)"
    export FAKE_GIT_RESOLVE_SHA="8a3a6ac481c5fdeaaa488fdf737253f8478e1c58"
    _resp runlist 001 <<'EOF'
666	push
EOF
    _resp runview 001 <<'EOF'
completed	success
EOF
    _wrun --status --sha 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58
    unset FAKE_GIT_RESOLVE_SHA
    _want_rc 0
    _want_out "wait-ci: run 666 success"
    _want_call "run list --commit 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58 --workflow ci.yml"
    _want_no_err "not in local git"
    _end

    _begin "--sha wait resolves a remote-only full 40-hex sha (#1153)"
    export FAKE_GIT_RESOLVE_MISSING=1
    _resp runlist 001 <<'EOF'
777	schedule
666	push
EOF
    _resp runview 001 <<'EOF'
completed	success	Linux (GCC Release)=success
EOF
    _wrun --sha 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58
    unset FAKE_GIT_RESOLVE_MISSING
    _want_rc 0
    _want_out "wait-ci: found run 666 for 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58"
    _want_call "run list --commit 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58 --workflow ci.yml"
    _want_no_call "run view 777"
    _want_err "not in local git"
    _end

    _begin "--new-run --sha resolves a remote-only full 40-hex (no-op flag stays working) (#1153)"
    export FAKE_GIT_RESOLVE_MISSING=1
    _resp runlist 001 <<'EOF'
666	push
EOF
    _resp runview 001 <<'EOF'
completed	success	Linux (GCC Release)=success
EOF
    _wrun --sha 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58 --new-run
    unset FAKE_GIT_RESOLVE_MISSING
    _want_rc 0
    _want_out "wait-ci: found run 666 for 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58"
    _want_call "run list --commit 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58 --workflow ci.yml"
    _want_no_err "cannot resolve the head commit"
    _want_err "not in local git"
    _end

    _begin "--evidence --sha resolves a remote-only full 40-hex via the shared helper (#1153)"
    export FAKE_GIT_RESOLVE_MISSING=1
    _resp runlist 001 <<'EOF'
999888	push
EOF
    _resp runevidence 001 <<'EOF'
META	completed	success	8a3a6ac481c5fdeaaa488fdf737253f8478e1c58	https://github.com/o/r/actions/runs/999888	1	2026-12-08T10:00:00Z	CI	999888
JOB	Linux (GCC Release)	147651768098	completed	success	2026-12-08T10:00:10Z	2026-12-08T10:19:41Z	1171	-	yes
EOF
    _wrun --evidence --sha 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58
    unset FAKE_GIT_RESOLVE_MISSING
    _want_rc 0
    _want_out "CI evidence: run 999888 attempt 1"
    _want_out "| 1 | Linux (GCC Release) | 147651768098 | success | yes |"
    _want_call "run list --commit 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58 --workflow ci.yml"
    _want_call "run view 999888 --json attempt,status,conclusion,startedAt,headSha,url,workflowName,databaseId,jobs"
    _want_err "not in local git"
    _end

    _begin "--rerun-failed --sha resolves a remote-only full 40-hex via the shared helper (#1153)"
    export FAKE_GIT_RESOLVE_MISSING=1
    _resp runlist 001 <<'EOF'
777	push	completed	failure
EOF
    _resp runview 001 <<'EOF'
completed	failure	Windows (ctp-master)=failure
EOF
    _resp runview 002 <<'EOF'
completed	success	Windows (ctp-master)=success
EOF
    _wrun --rerun-failed --sha 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58
    unset FAKE_GIT_RESOLVE_MISSING
    _want_rc 0
    _want_out "waiting for run 777 to finish before rerunning failed jobs..."
    _want_out "CI green: run 777"
    _want_call "run list --commit 8a3a6ac481c5fdeaaa488fdf737253f8478e1c58"
    _want_call "run rerun 777 --failed"
    _want_err "not in local git"
    _end

    if [ "$fails" -ne 0 ]; then
        printf 'selftest: %d wait-ci case(s) failed\n' "$fails" >&2
        return 1
    fi
    return 0
}

while [ $# -gt 0 ]; do
    case "$1" in
        -h|--help) usage; exit 0 ;;
        --selftest) SELFTEST=1; shift ;;
        -i|--interval) INTERVAL="${2:?--interval needs a value}"; shift 2 ;;
        --run) MODE=run; TARGET="${2:?--run needs a run id}"; shift 2 ;;
        --sha|--commit) MODE=sha; TARGET="${2:?$1 needs a commit sha}"; shift 2 ;;
        --pr) MODE=pr; TARGET="${2:?--pr needs a number}"; shift 2 ;;
        --branch) MODE=branch; TARGET="${2:?--branch needs a branch name}"; shift 2 ;;
        --fail-on-cancel) FAIL_ON_CANCEL=1; shift ;;
        --status) STATUS=1; shift ;;
        --jobs) JOBS=1; shift ;;
        --new-run) NEW_RUN=1; shift ;;
        --no-await-merge) AWAIT_MERGE=0; shift ;;
        --rerun-failed) RERUN_FAILED=1; shift ;;
        --evidence) EVIDENCE=1; shift ;;
        --json) EVIDENCE_JSON=1; shift ;;
        # 新增 flag 缺值一律 exit 2（usage 头声明的参数错误口径）；既有 flag 的
        # `${2:?}` 是 rc=1，不在本票范围内改（避免顺带改坏历史行为）。
        --attempt)
            [ $# -ge 2 ] || { echo "error: --attempt needs a value" >&2; exit 2; }
            ATTEMPT="$2"; shift 2
            ;;
        --rerun-job)
            [ $# -ge 2 ] || { echo "error: --rerun-job needs a job name" >&2; exit 2; }
            RERUN_JOB="$2"; shift 2
            ;;
        --times)
            [ $# -ge 2 ] || { echo "error: --times needs a value" >&2; exit 2; }
            TIMES="$2"; TIMES_SET=1; shift 2
            ;;
        -*) echo "error: unknown option: $1" >&2; usage >&2; exit 2 ;;
        *)
            # 位置参数延后判定：--evidence 的 target 既可以是 PR 号也可以是 run id/url
            # （见下方「≥8 位数字或含 /runs/ 视为 run」），其它模式仍是 PR 号。
            # `--evidence pr <n>` / `--evidence run <id|url>`（#1136）在第二个位置参数处
            # 识别：POSARG 为 pr|run 且 --evidence 已置位时收作 EVIDENCE_KIND。
            if [ -z "$POSARG" ]; then
                POSARG="$1"
                shift
            elif [ "$EVIDENCE" -eq 1 ] && [ -z "$EVIDENCE_KIND" ]; then
                case "$POSARG" in
                    pr|run)
                        EVIDENCE_KIND="$POSARG"
                        POSARG="$1"
                        shift
                        ;;
                    *)
                        echo "error: unexpected argument: $1" >&2
                        usage >&2
                        exit 2
                        ;;
                esac
            else
                echo "error: unexpected argument: $1" >&2
                usage >&2
                exit 2
            fi
            ;;
    esac
done

# 位置参数 → target（普通模式 = PR 号，与历史行为一致）
if [ -n "$POSARG" ]; then
    if [ -n "$MODE" ]; then
        echo "error: unexpected argument: $POSARG (target already set by --$MODE)" >&2
        usage >&2
        exit 2
    fi
    if [ "$EVIDENCE" -eq 1 ]; then
        # 目标判定（#1136）：显式别名（`--evidence pr <n>` / `--evidence run <id|url>`）
        # 与裸位置参数共用同一形态校验与错误文案；唯一差异是别名跳过 ≥8 位数字的
        # 歧义阈值（别名缺值 `--evidence pr` / `--evidence run` 在此前单独报错）。
        TARGET_KIND="$EVIDENCE_KIND"
        if [ -z "$TARGET_KIND" ]; then
            case "$POSARG" in
                pr)
                    echo "error: --evidence pr needs a PR number" >&2
                    echo "hint: pass a numeric PR number, e.g. --evidence pr 1131 (or --evidence 1131)" >&2
                    exit 2
                    ;;
                run)
                    echo "error: --evidence run needs a run id or run url" >&2
                    echo "hint: pass a numeric run id or a run URL, e.g. --evidence run 48115473326" >&2
                    exit 2
                    ;;
                *"/runs/"*) TARGET_KIND=run ;;
                *[!0-9]*)
                    echo "error: --evidence needs a PR number or a run id/url (got: $POSARG)" >&2
                    echo "hint: use --evidence <pr-number> or --evidence <run-id> (a run URL is also accepted), e.g. --evidence 1131 or --evidence 48115473326" >&2
                    exit 2
                    ;;
                *)
                    # GitHub Actions 的 run id 是 9–11 位（本仓实测 48115473326），PR 号是
                    # 3 位数（#717）；8 位阈值留足余量。歧义时用 --pr / --run 显式指定。
                    if [ "${#POSARG}" -ge 8 ]; then TARGET_KIND=run; else TARGET_KIND=pr; fi
                    ;;
            esac
        fi
        case "$TARGET_KIND" in
            pr)
                case "$POSARG" in
                    ''|*[!0-9]*)
                        echo "error: --evidence pr needs a PR number (got: $POSARG)" >&2
                        echo "hint: pass a numeric PR number, e.g. --evidence pr 1131 (or --evidence 1131)" >&2
                        exit 2
                        ;;
                esac
                ;;
            run)
                case "$POSARG" in
                    *"/runs/"*) ;;
                    ''|*[!0-9]*)
                        echo "error: --evidence run needs a run id or run url (got: $POSARG)" >&2
                        echo "hint: pass a numeric run id or a run URL, e.g. --evidence run 48115473326" >&2
                        exit 2
                        ;;
                esac
                ;;
        esac
        MODE="$TARGET_KIND"
        TARGET="$POSARG"
    else
        MODE=pr
        TARGET="$POSARG"
    fi
fi

# --selftest 不联网、不需要 gh：在目标/超时校验之前返回，供 preflight / CI 调用
if [ "$SELFTEST" -eq 1 ]; then
    selftest_wait_ci
    rc=$?
    [ "$rc" -eq 0 ] && printf 'selftest: wait-ci status --jobs + new-run + evidence/rerun-job + main-run receipt ok\n'
    exit "$rc"
fi

if [ -z "$MODE" ]; then
    usage >&2
    exit 2
fi

# --evidence / --rerun-job（#710）的组合校验：两者互斥于 --status / --rerun-failed /
# --new-run（它们的语义与目标选择都不同，静默取一个会让调用方以为另一个生效了）。
if [ "$EVIDENCE" -eq 1 ] && [ "$STATUS" -eq 1 ]; then
    echo "error: --evidence cannot be combined with --status" >&2
    exit 2
fi
if [ "$EVIDENCE" -eq 1 ] && [ "$RERUN_FAILED" -eq 1 ]; then
    echo "error: --evidence cannot be combined with --rerun-failed" >&2
    exit 2
fi
if [ "$EVIDENCE" -eq 1 ] && [ -n "$RERUN_JOB" ]; then
    echo "error: --evidence cannot be combined with --rerun-job (run one of them)" >&2
    exit 2
fi
if [ -n "$RERUN_JOB" ] && [ "$STATUS" -eq 1 ]; then
    echo "error: --rerun-job cannot be combined with --status" >&2
    exit 2
fi
if [ -n "$RERUN_JOB" ] && [ "$RERUN_FAILED" -eq 1 ]; then
    echo "error: --rerun-job cannot be combined with --rerun-failed (use one of them)" >&2
    exit 2
fi
if [ "$EVIDENCE_JSON" -eq 1 ] && [ "$EVIDENCE" -ne 1 ]; then
    # #894：--json 的第二个合法用途是 --pr 的合并回执（main run 的结构化回执）。不产出
    # 回执的组合（--status / --rerun-failed / --rerun-job / --new-run）一律按参数错误
    # 拒绝：静默接受等于给了个空 JSON，调用方会以为拿到了回执。
    if [ "$MODE" != "pr" ] || [ "$STATUS" -eq 1 ] || [ "$RERUN_FAILED" -eq 1 ] ||
        [ -n "$RERUN_JOB" ] || [ "$NEW_RUN" -eq 1 ] || [ "$AWAIT_MERGE" = "0" ]; then
        echo "error: --json is only valid with --evidence, or with --pr (main run receipt)" >&2
        exit 2
    fi
fi
if [ -n "$ATTEMPT" ] && [ "$EVIDENCE" -ne 1 ]; then
    echo "error: --attempt is only valid with --evidence (use --run <id> to pick a run)" >&2
    exit 2
fi
if [ "$TIMES_SET" -eq 1 ] && [ -z "$RERUN_JOB" ]; then
    echo "error: --times is only valid with --rerun-job" >&2
    exit 2
fi
# --attempt 只认 >=1：gh 的 --attempt 0 等价于「最新 attempt」（uint 零值），静默接受会
# 让调用方以为取到了 attempt 0 的证据。
if [ -n "$ATTEMPT" ]; then
    case "$ATTEMPT" in
        ''|*[!0-9]*) echo "error: --attempt must be a positive integer (got: $ATTEMPT)" >&2; exit 2 ;;
    esac
    if [ "$ATTEMPT" -lt 1 ]; then
        echo "error: --attempt must be >= 1 (got: $ATTEMPT)" >&2
        exit 2
    fi
fi
case "$TIMES" in
    ''|*[!0-9]*) echo "error: --times must be a positive integer (got: $TIMES)" >&2; exit 2 ;;
esac
if [ "$TIMES" -lt 1 ]; then
    echo "error: --times must be >= 1 (got: $TIMES)" >&2
    exit 2
fi

# --new-run 的语义是「等目标 head commit 的 run」：显式 run id 没有 head 概念。
if [ "$NEW_RUN" -eq 1 ] && [ "$MODE" = "run" ]; then
    echo "error: --new-run cannot be combined with --run (a run id already names one run)" >&2
    exit 2
fi
# --rerun-failed 解析的是「最新失败 run」，与 --new-run 的 head 解析是两种目标选择，别混用。
if [ "$NEW_RUN" -eq 1 ] && [ "$RERUN_FAILED" -eq 1 ]; then
    echo "error: --new-run cannot be combined with --rerun-failed" >&2
    exit 2
fi

for name in INTERVAL TIMEOUT APPEAR_TIMEOUT HEARTBEAT MERGE_INTERVAL; do
    value="${!name}"
    case "$value" in
        ''|*[!0-9]*) echo "error: $name must be an integer (got: $value)" >&2; exit 2 ;;
    esac
done
if [ "$INTERVAL" -lt 1 ] || [ "$HEARTBEAT" -lt 1 ] || [ "$MERGE_INTERVAL" -lt 1 ]; then
    echo "error: interval/heartbeat/merge_interval must be >= 1" >&2
    exit 2
fi
# AWAIT_MERGE 只认 0/1：拼错（如 "false"）时静默当默认 1 会让人以为逃生口生效了。
case "$AWAIT_MERGE" in
    0|1) ;;
    *) echo "error: WAIT_CI_AWAIT_MERGE must be 0 or 1 (got: $AWAIT_MERGE)" >&2; exit 2 ;;
esac

GH_BIN="${GH:-gh}"
if ! command -v "$GH_BIN" >/dev/null 2>&1; then
    if [ -x "$HOME/.local/bin/gh" ]; then
        GH_BIN="$HOME/.local/bin/gh"
    else
        echo "error: gh not found; set GH=/path/to/gh" >&2
        exit 2
    fi
fi

# gh 缓存：DSH 沙箱下 ~/.cache/gh 可能只读，回退到仓库 .cache/（gitignored）
gh_cache_ok=0
if mkdir -p "$HOME/.cache/gh" 2>/dev/null &&
    touch "$HOME/.cache/gh/.dz_wait_ci_probe" 2>/dev/null; then
    gh_cache_ok=1
fi
rm -f "$HOME/.cache/gh/.dz_wait_ci_probe" 2>/dev/null || true
if [ "$gh_cache_ok" -eq 0 ] && [ -z "${XDG_CACHE_HOME:-}" ]; then
    export XDG_CACHE_HOME="$ROOT/.cache"
    mkdir -p "$XDG_CACHE_HOME"
fi

START=$(date +%s)
NEXT_HEARTBEAT=$((START + HEARTBEAT))
LAST=""
EMPTY_COUNT=0

check_timeout() {
    local now
    now=$(date +%s)
    if [ $((now - START)) -ge "$TIMEOUT" ]; then
        echo "wait-ci: timeout after ${TIMEOUT}s; last status: ${LAST:-unknown}" >&2
        exit 2
    fi
}

# 长时间无状态变化时打一行心跳，避免 agent 误以为卡死。
maybe_heartbeat() {
    local now
    now=$(date +%s)
    if [ "$now" -ge "$NEXT_HEARTBEAT" ]; then
        printf 'wait-ci: still waiting (%sm elapsed, last: %s)\n' \
            "$(((now - START) / 60))" "${LAST:-unknown}"
        NEXT_HEARTBEAT=$((now + HEARTBEAT))
    fi
}

print_failed_jobs() {
    local run_id="$1"
    "$GH_BIN" run view "$run_id" --json jobs \
        --jq '.jobs[] | select(.conclusion=="failure" or .conclusion=="cancelled" or .conclusion=="timed_out") | "FAILED: " + .name + " | failed_step=" + (([.steps[] | select(.conclusion=="failure" or .conclusion=="timed_out" or .conclusion=="cancelled") | .name] | first) // "-") + " | " + (.url // "")' \
        2>/dev/null || true
}

# 秒数→人类可读耗时（`19m31s` / `2h05m`）；非数字（没开始/读不到）输出 `-`。
fmt_duration() {
    local s="${1:-}"
    case "$s" in
        ''|*[!0-9]*) printf '%s' "-"; return 0 ;;
    esac
    # skipped job 的 completedAt 常比 startedAt 早 1s（没有真实运行时间），显示成负数没有意义
    if [ "$s" -le 0 ]; then
        printf '%s' "-"
    elif [ "$s" -lt 3600 ]; then
        printf '%dm%02ds' $((s / 60)) $((s % 60))
    else
        printf '%dh%02dm' $((s / 3600)) $(((s % 3600) / 60))
    fi
}

# --jobs 的 job 级单次快照（#618）：逐 job 打印
#   name / status / conclusion / 起止耗时（completedAt-startedAt；在跑则 now-startedAt）/
#   当前 step（in_progress）/ 失败 step。
# 这是「哪个 job 慢/红、卡在哪个 step」的唯一入口——以前只能手写
# `gh api runs/<id>/jobs` 轮询（复盘：手写轮询 91 次，9 个循环合计 109 分钟）。
# 结果状态写 SNAPSHOT_STATUS / SNAPSHOT_CONCLUSION，供 run_verdict 复用（省一次 API）。
# 注意 `in_progress` job 的 completedAt 是 GitHub 的零值 `0001-01-01T00:00:00Z`（#621
# dogfood 实测：run 里只要有 job 在跑，不做零值判断就会让 fromdateiso8601 抛错、整条快照
# 变 cannot read），secs 里按「无时间」处理，在跑 job 用 now-startedAt。
# 读不到 run 返回非 0（调用方决定 2），gh 的 stderr 首行记进 SNAPSHOT_LAST_ERROR（#621：
# 原来这里只报 cannot read，根因被藏住了）。
print_job_snapshot() { # <run-id>
    local rid="$1" line raw
    local _kind run_status run_conclusion failed_count
    local job_name job_status job_conclusion job_duration job_current job_failed
    local err_file
    SNAPSHOT_LAST_ERROR=""
    err_file="$(mktemp)" || err_file="/dev/null"
    raw="$("$GH_BIN" run view "$rid" --json status,conclusion,jobs --jq '
        def secs: if . == null or . == "" or (startswith("0001-")) then null
                  else (sub("\\.[0-9]+Z$"; "Z") | fromdateiso8601) end;
        # 空串/null 统一成 "-"：@tsv 的空字段会被 bash read 折叠导致列错位（#621）
        def non_empty: if . == null or . == "" then "-" else . end;
        (.status) as $st | (.conclusion | non_empty) as $cv |
        ((["RUN", $st, $cv, ([.jobs[] | select(.conclusion=="failure" or .conclusion=="timed_out" or .conclusion=="cancelled")] | length)] | @tsv),
         (.jobs[] | . as $j |
            ([.steps[] | select(.status=="in_progress") | .name] | first | non_empty) as $cur |
            ([.steps[] | select(.conclusion=="failure" or .conclusion=="timed_out" or .conclusion=="cancelled") | .name] | first | non_empty) as $fail |
            (($j.completedAt | secs) as $e | ($j.startedAt | secs) as $s |
                (if $e != null and $s != null then ($e - $s)
                 elif $s != null then ((now | floor) - $s)
                 else null end)) as $dur |
            ["JOB", $j.name, $j.status, ($j.conclusion | non_empty), ($dur | non_empty), $cur, $fail] | @tsv))
    ' 2>"$err_file")" || raw=""
    SNAPSHOT_LAST_ERROR="$(head -n 1 "$err_file" 2>/dev/null)"
    [ "$err_file" = "/dev/null" ] || rm -f "$err_file"
    if [ -z "$raw" ]; then
        SNAPSHOT_LAST_ERROR="${SNAPSHOT_LAST_ERROR:-empty response from gh}"
        return 1
    fi
    while IFS= read -r line; do
        case "$line" in
            RUN$'\t'*)
                IFS=$'\t' read -r _kind run_status run_conclusion failed_count <<<"$line"
                SNAPSHOT_STATUS="$run_status"
                SNAPSHOT_CONCLUSION="$run_conclusion"
                printf 'run %s status=%s conclusion=%s failed_jobs=%s\n' \
                    "$rid" "$run_status" "${run_conclusion:--}" "$failed_count"
                ;;
            JOB$'\t'*)
                IFS=$'\t' read -r _kind job_name job_status job_conclusion job_duration job_current job_failed <<<"$line"
                printf '  JOB %s | %s/%s | %s' \
                    "$job_name" "$job_status" "$job_conclusion" "$(fmt_duration "$job_duration")"
                [ "$job_current" != "-" ] && printf ' | step="%s"' "$job_current"
                [ "$job_failed" != "-" ] && printf ' | failed_step="%s"' "$job_failed"
                printf '\n'
                ;;
        esac
    done <<<"$raw"
    return 0
}

# run 维度的结论打印 + --status 退出码（0 绿 / 1 红 / 2 取消或读不到 / 3 仍在跑）。
# 只负责判定，不负责取状态（状态可能来自普通查询，也可能来自 --jobs 快照）。
run_verdict() { # <rid> <status> <conclusion>
    local rid="$1" status="$2" conclusion="$3"
    if [ "$status" != "completed" ]; then
        echo "wait-ci: run $rid status=$status"
        return 3
    fi
    if [ "$conclusion" = "success" ]; then
        echo "wait-ci: run $rid success"
        return 0
    fi
    if [ "$conclusion" = "cancelled" ]; then
        # 与 wait_run 默认口径一致：cancelled 通常是被同分支新 run 取代，不是失败
        # （wait_run 返回 2 并提示改用 --pr/--branch；--fail-on-cancel 才当失败）。
        if [ "$FAIL_ON_CANCEL" -eq 1 ]; then
            [ "$JOBS" -eq 1 ] || print_failed_jobs "$rid"
            print_ci_log_hint "$rid"
            echo "wait-ci: run $rid conclusion=cancelled (--fail-on-cancel)"
            return 1
        fi
        echo "wait-ci: run $rid was cancelled (superseded); use --pr/--branch for the newer run, or --fail-on-cancel"
        return 2
    fi
    echo "wait-ci: run $rid conclusion=$conclusion"
    [ "$JOBS" -eq 1 ] || print_failed_jobs "$rid"
    print_ci_log_hint "$rid"
    return 1
}

# CI 红之后的下一步提示（#504 / retro #492–#497 / #618）：定位失败原因用 ci-log.sh——
# 它先扫 `last-test-log` artifact 快路径（秒级给出失败用例名），artifact 缺失/被覆盖/无
# 已知模式命中时自动回退失败 job 日志（先给失败 step，再给失败用例段与命中行）。
# 手工 `gh run view --log` / `gh api jobs/logs` 在 Windows job（数十 MB）上会连续超时：
# #494 实测 ~25min 才拿到用例名。提示走 stderr，不影响 stdout 的状态行、不改变退出码。
print_ci_log_hint() {
    local run_id="${1:-}"
    if [ -n "$run_id" ]; then
        echo "hint: ./scripts/ci-log.sh $run_id  # artifact 证据 / 自动回退 job 日志，给出失败 step 与失败用例" >&2
    else
        echo "hint: ./scripts/ci-log.sh <run-id>  # artifact 证据 / 自动回退 job 日志，给出失败 step 与失败用例（run id 见上方链接）" >&2
    fi
}

# 从 gh pr checks 的 link 列里取 run id（形如 .../runs/<id> 或 .../runs/<id>/job/<job-id>）。
# <mode>：默认取第一个；all = 全部去重（--jobs 的 PR 快照要覆盖每个 workflow run）。
run_ids_from_links() { # [all]
    if [ "${1:-first}" = "all" ]; then
        sed -n 's#.*/runs/\([0-9][0-9]*\).*#\1#p' | awk '!seen[$0]++'
    else
        sed -n 's#.*/runs/\([0-9][0-9]*\).*#\1#p' | head -1
    fi
}

# ---- 共享的低层查询（前台等待与 --status 同一实现，#192 审查发现两套会漂移） ----

# 抓一次 PR checks 的表格行；结果放全局 PR_CHECKS_OUT，退出码放 PR_CHECKS_RC。
# 8 是 gh 的「有 check 未完成」约定，调用方按需区分。
fetch_pr_checks() {
    local pr="$1"
    PR_CHECKS_RC=0
    PR_CHECKS_OUT="$("$GH_BIN" pr checks "$pr" --json name,bucket,link \
        --jq '.[] | [.name,.bucket,.link] | @tsv' 2>/dev/null)" || PR_CHECKS_RC=$?
}

# ---- 验证事件过滤（#1055）----------------------------------------------------
#
# ci.yml 除验证事件 pull_request / push-to-main 之外，还有每日 schedule 与手动
# workflow_dispatch 触发的「缓存预热」run（通常只跑 Windows cache warm，验证 job 全
# skipped；run 50920769347 实测只有 cache warm；workflow_dispatch 的 run_perf=true 还会
# 额外跑 report-only perf）。按 commit/branch 解析 ci.yml run 时若不过滤 event，预热 run 会
# 冒充本票 main run：docs-only 合并后 `--status --sha` 误报绿（#1048 实测 run
# 50920769347）；若 main push run 红而更晚的 schedule run 绿，`.[0]` 还会掩盖失败
# （issue #1055 指出的风险）。
#
# 统一口径：按 commit/branch 自动解析 run 的地方只认验证事件 push / pull_request
# （pull_request 保留 PR head 的 --status --sha / --new-run / --pr 用法）；schedule、
# workflow_dispatch 及其它事件一律忽略。显式 `--run <id>`（含 --evidence /
# --rerun-job 的 --run）直传 run id 不受此限——调用者点名看那个 run 就照看。
#
# 过滤放在 gh `--jq` 输出之后、bash 侧用 is_verification_event 判断：假 gh 夹具不执行
# jq（#618 惯例），让 jq 把 event 列带出来、bash 统一挑验证事件，selftest 才能用「同一
# commit 同时有 push 与 schedule 行」的夹具验证选中结果，而不是只在命令参数上断言。
is_verification_event() { # <event>
    case "$1" in
        push|pull_request) return 0 ;;
        *) return 1 ;;
    esac
}

# 从 "<databaseId>\t<event>" 行里取第一条验证事件的 run id（没有则输出空串）。
# 调用它的查询用 `--jq` 输出两列（第一列 databaseId、第二列 event）；main_run_for_commit /
# wait_branch / _newest_failed_run 需要更多列，由各自的循环调用 is_verification_event 过滤。
first_verification_run_id() {
    local rid event
    while IFS=$'\t' read -r rid event; do
        [ -n "$rid" ] || continue
        is_verification_event "$event" || continue
        printf '%s\n' "$rid"
        return 0
    done
    return 0
}

# ---- PR 合并态（#633 C3）：CI 绿 ≠ 已合并 --------------------------------------
#
# 取证（#632）：CI 16:47:53 绿、auto-merge 07:37 已 armed、mergeStateStatus=CLEAN，
# 之后 4 分 21 秒里 PR 没有真的合并；手工重跑 `gh pr merge --auto --squash` 后 16:52:14
# 立即合并。也就是说「CI 绿」这个信号不足以让 agent 收工，而 `--status` 又不提供合并态，
# 等待期只能裸 `gh pr view` 轮询（6 次）。
# 这两个函数是本脚本对合并态的唯一取数入口：等待模式与 --status 共用，避免两套实现漂移
# （与 fetch_pr_checks 同一惯例）。
# 字段实测可用（gh 2.x）：state / mergeStateStatus / autoMergeRequest / mergedAt，
# autoMergeRequest 非空 ⇔ auto-merge 已 armed（mergeMethod=SQUASH）。

# 读一次 PR 合并态，写全局 PR_STATE / PR_ARMED / PR_MERGE_STATUS / PR_MERGED_AT。
# 取数失败返回 1：调用方**必须**降级（merge_state=unknown），不得让它改变 CI 结论——
# 合并态是附加信息（--status 的退出码口径不变）。
fetch_pr_merge_state() { # <pr>
    local pr="$1" raw
    PR_STATE=""
    PR_ARMED=""
    PR_MERGE_STATUS=""
    PR_MERGED_AT=""
    raw="$("$GH_BIN" pr view "$pr" --json state,mergeStateStatus,autoMergeRequest,mergedAt \
        --jq '[.state, (if .autoMergeRequest == null then "no" else "yes" end), (.mergeStateStatus // "-"), (.mergedAt // "-")] | @tsv' \
        2>/dev/null)" || return 1
    [ -n "$raw" ] || return 1
    IFS=$'\t' read -r PR_STATE PR_ARMED PR_MERGE_STATUS PR_MERGED_AT <<<"$raw"
    [ -n "$PR_STATE" ] || return 1
    return 0
}

# --status --pr 的合并态附加行（B 项）。**不返回非 0**：合并态只打印，不改退出码。
print_pr_merge_state() { # <pr>
    local pr="$1"
    if ! fetch_pr_merge_state "$pr"; then
        printf 'wait-ci: PR #%s merge_state=unknown (cannot read the merge state; CI verdict above still holds)\n' "$pr"
        return 0
    fi
    printf 'wait-ci: PR #%s merge_state=%s armed=%s merge_status=%s merged_at=%s\n' \
        "$pr" "$PR_STATE" "$PR_ARMED" "$PR_MERGE_STATUS" "$PR_MERGED_AT"
    return 0
}

# ---- 合并后 main run 回执（#894）-----------------------------------------------
#
# 事实（2026-12-15 波末 retro）：本波 13 张票全部 MERGED，但 main 上的 push run 没有
# 任何回执——`--pr` 在 PR MERGED 那一刻就 exit 0，main 的 ci.yml run 不在任何人的等待
# 面上；run 49318317223（#886 的 squash 762715da）的 `Linux (GCC Release)` 因此红着
# 4 小时 15 分钟没人 rerun（15:26 → 19:41 UTC）。AGENTS §五.3「CI 红先修红」在合并后
# 没有落点。
#
# 这里补的是**回执**，不是等待：PR MERGED 的终态里多做两次只读查询
# （`gh pr view --json mergeCommit` + `gh run list --commit <sha>`），打印一行
# `main run <id> <status>/<conclusion> <url>`。**不等待、不改变 exit 0**——main run 常要
# 15 分钟左右才结束，wait-ci 的收尾语义是「CI 绿 + 合并已发生」，把它变成阻塞会把整张
# 票的等待预算吃在收尾之后（与 #633 C3 把「等合并」从 CI 等待里拆出来同一取舍）。
# 要不要跟进（--rerun-failed / 按红修复）由读回执的人 / Lead 决定；仍在跑时只提示之后用
# `--status --sha <squash sha>` 复核 / 交 Lead，不再引导 `--run` 等待（#928）。
#
# 取数降级（三种都**不报错、不改退出码**）：
#   * merge commit 读不到（gh 出错 / 字段为空）→ 打印 merge_commit=unknown
#   * merge commit 没有 run（Actions 还没建出来，或 ci.yml 没在这条 push 上跑——
#     docs-only merge 命中 ci.yml push 侧 paths-ignore 时本就没有 main run）
#     → 打印 no main run found + 说明 docs-only 可能无 run、`--branch main` 不代表本票
#   * 只有 schedule / workflow_dispatch 缓存预热 run（main 回执只认 push /
#     pull_request 验证事件，#1055）→ 同样按「没有 run」处理
#   * 这两种都与「回执是红」区分开：红是结论，取不到只是没拿到信息。
#
# 为什么按 commit 而不是 `--branch main`：squash 合并后 main 的 head 就是 merge commit；
# `--branch main` 只能取最新一个 run，下一次合并就把它挤掉——回执必须钉在本次合并上。

# 读一次 PR 的 merge commit（不用 fetch_pr_merge_state：那是合并态，不含 commit）。
resolve_pr_merge_commit() { # <pr>：输出 merge commit sha，读不到输出空
    "$GH_BIN" pr view "$1" --json mergeCommit --jq '.mergeCommit.oid // empty' 2>/dev/null || true
}

# 按 commit 查 main 的 ci.yml run：输出 "databaseId\tstatus\tconclusion\turl"，
# 没有验证 run 时四个字段都是 "-"；取数失败原样返回非 0。ci.yml + 验证事件过滤与
# wait_run_for_sha 同一口径（#618：同一 commit 上还有 docs / pr-body 等 workflow；
# #1055：schedule / workflow_dispatch 缓存预热 run 不算 main run）。
#
# **每个字段都必须有 "-" 占位、不允许空字段**（#894 双轴审 BLOCKING）：没有匹配时 gh 的
# `@tsv` 会输出 `\t\t-\t-`，而 bash 的 `IFS=$'\t' read` 按「IFS 空白」规则吃掉前导制表符，
# 空首列会被静默并到下一列（实测 `\t\t-\t-` 读成 id="-"、status="-"）——判据 `[ -z "$id" ]`
# 于是永不命中，人类回执打成 `main run - -/ `、`--json` 还会输出 `"id":-` 这种非法 JSON。
main_run_for_commit() { # <commit-sha>
    local sha="$1" listing rid event status conclusion url
    listing="$("$GH_BIN" run list --commit "$sha" --workflow "$CI_WORKFLOW" --branch main --limit 10 \
        --json databaseId,headSha,event,status,conclusion,url \
        --jq ".[] | select(.headSha == \"$sha\") | [(.databaseId // \"-\"), (.event // \"-\"), (.status // \"-\"), ((.conclusion // \"\") | if . == \"\" then \"-\" else . end), (.url // \"-\")] | @tsv" \
        2>/dev/null)" || return $?
    while IFS=$'\t' read -r rid event status conclusion url; do
        [ -n "$rid" ] || continue
        is_verification_event "$event" || continue
        printf '%s\t%s\t%s\t%s\n' "$rid" "$status" "$conclusion" "$url"
        return 0
    done <<<"$listing"
    # 格式串以 "-" 开头：`printf --` 结束选项解析，否则 bash 内建 printf 把 `-` 当选项
    # 报 `invalid option`（stdout 无输出、四列 `-` 占位行丢失，#1109）。
    printf -- '-\t-\t-\t-\n'
    return 0
}

# PR MERGED 后打印 main run 回执。**恒定返回 0**（回执是附加信息，读不到不改结论）；
# EVIDENCE_JSON=1（--pr --json）时回执行改成一行 JSON。
print_main_run_receipt() { # <pr>
    local pr="$1" sha raw id status conclusion url
    sha="$(resolve_pr_merge_commit "$pr")"
    if [ -z "$sha" ]; then
        if [ "$EVIDENCE_JSON" -eq 1 ]; then
            printf '{"pr":%s,"state":"%s","merged_at":"%s","merge_commit":null,"main_run":null}\n' \
                "$pr" "$PR_STATE" "$PR_MERGED_AT"
        else
            printf 'wait-ci: PR #%s merge_commit=unknown (cannot read the merge commit); main run receipt skipped\n' "$pr"
            printf 'hint: ./scripts/wait-ci.sh --status --branch main  # latest main run only; it is not this ticket'\''s main run\n'
        fi
        return 0
    fi
    if ! raw="$(main_run_for_commit "$sha")"; then
        if [ "$EVIDENCE_JSON" -eq 1 ]; then
            printf '{"pr":%s,"state":"%s","merged_at":"%s","merge_commit":"%s","main_run":null}\n' \
                "$pr" "$PR_STATE" "$PR_MERGED_AT" "$sha"
        else
            printf 'wait-ci: cannot read the main runs for merge commit %s; main run receipt skipped\n' "${sha:0:12}"
            printf 'hint: ./scripts/wait-ci.sh --status --branch main  # latest main run only; it is not this ticket'\''s main run\n'
        fi
        return 0
    fi
    IFS=$'\t' read -r id status conclusion url <<<"$raw"
    # "-" = 没有 run（jq 的占位哨兵，见 main_run_for_commit 的注释）；空 = gh 什么都没输出。
    if [ -z "$id" ] || [ "$id" = "-" ]; then
        if [ "$EVIDENCE_JSON" -eq 1 ]; then
            printf '{"pr":%s,"state":"%s","merged_at":"%s","merge_commit":"%s","main_run":null}\n' \
                "$pr" "$PR_STATE" "$PR_MERGED_AT" "$sha"
        else
            printf 'wait-ci: no main run found for merge commit %s (ci.yml on main; only push/pull_request verification runs count, schedule/workflow_dispatch cache-warm runs are ignored; Actions may not have created it yet, or a docs-only merge has no main run at all)\n' "${sha:0:12}"
            printf 'hint: a docs-only merge may have no run for this commit (expected); ./scripts/wait-ci.sh --status --branch main returns the latest main run, which does not represent this ticket\n'
        fi
        return 0
    fi
    if [ "$EVIDENCE_JSON" -eq 1 ]; then
        printf '{"pr":%s,"state":"%s","merged_at":"%s","merge_commit":"%s","main_run":{"id":%s,"status":"%s","conclusion":"%s","url":"%s"}}\n' \
            "$pr" "$PR_STATE" "$PR_MERGED_AT" "$sha" "$id" "$status" "$conclusion" "$url"
        return 0
    fi
    printf 'main run %s %s/%s %s\n' "$id" "$status" "$conclusion" "$url"
    if [ "$status" != "completed" ]; then
        printf 'wait-ci: main run %s is still %s; not waiting (main CI is not awaited: re-check the squash commit later with ./scripts/wait-ci.sh --status --sha %s (the full 40-hex sha is resolved on the GitHub side, no prior git pull needed; run git pull --ff-only first if you want local main synced), or hand the snapshot to Lead)\n' \
            "$id" "$status" "$sha"
    fi
    return 0
}

# 重 arm 一次。为什么重 arm 而不是只等：GitHub 的 auto-merge 偶尔不触发（#632 实证），
# 而重跑一条 `gh pr merge --auto --squash` 是幂等且立即生效的。失败不当作终态——
# PR 可能恰好已合并（gh 会报 already merged），下一轮复查会拿到 MERGED。
rearm_pr() { # <pr>
    local pr="$1" out rc
    printf 'wait-ci: PR #%s still open after %ss; re-arming auto-merge once...\n' "$pr" "$MERGE_INTERVAL" >&2
    out="$("$GH_BIN" pr merge "$pr" --auto --squash 2>&1)"
    rc=$?
    if [ "$rc" -ne 0 ]; then
        printf 'wait-ci: re-arm of PR #%s failed (exit %s): %s\n' \
            "$pr" "$rc" "$(printf '%s' "$out" | head -n 1)" >&2
        return 0
    fi
    echo "wait-ci: auto-merge re-armed on PR #$pr"
    return 0
}

# CI 绿之后等 PR 真正合并（#633 C3，--pr 的默认行为）。
#
# 为什么需要：CI 绿只是 required check 通过，不等于 PR 已合并。auto-merge 的触发由 GitHub
# 侧完成，偶尔不触发（#632 实测：armed + CLEAN 但 4m21s 未合并，重 arm 后立即合并）。旧行为
# 在这里 `exit 0`，agent 于是以为收工完成、去关票（正是反模式「PR 未合并就关 issue」）。
#
# 状态机（每次轮询重新取合并态）：
#   MERGED            → 报 MERGED 并 exit 0
#   CLOSED 未合并     → exit 2（该 PR 线路已废，等下去没有意义）
#   OPEN + 未 armed   → 提示 closeout / 手动 arm，exit 0（**不重 arm 未 armed 的 PR**：
#                       授权 manual 的票故意不 arm，脚本无权替用户改成 auto）
#   OPEN + armed      → 等 MERGE_INTERVAL → 仍未合并则重 arm 一次 → 再等 → 仍不成给明确提示
# 总时长仍由 check_timeout 约束（WAIT_CI_TIMEOUT），不新造超时机制；取数失败按 unknown
# 降级退出 0（合并态是附加信息，读不到不该把绿的 CI 判成失败）。
await_pr_merge() { # <pr>（每个终态都用 exit，故无返回值）
    local pr="$1" waits=0 unknown=0
    # 逃生口：只想确认 CI 绿、PR 之后手工处理时退回旧语义（#633 AC）。
    if [ "$AWAIT_MERGE" -eq 0 ]; then
        echo "CI green: PR #$pr"
        exit 0
    fi
    while :; do
        if ! fetch_pr_merge_state "$pr"; then
            # 单次取数失败不算终态（gh 偶发超时/限流）：容忍 3 次再降级退出。
            unknown=$((unknown + 1))
            if [ "$unknown" -lt 3 ]; then
                echo "wait-ci: cannot read the merge state of PR #$pr (attempt $unknown/3); retrying..." >&2
                check_timeout
                sleep "$MERGE_INTERVAL"
                continue
            fi
            echo "CI green: PR #$pr"
            echo "wait-ci: PR #$pr merge_state=unknown (cannot read the merge state); CI is green but the merge is NOT verified" >&2
            echo "hint: gh pr view $pr --json state,mergeStateStatus  # confirm the merge, or rerun wait-ci" >&2
            exit 0
        fi
        unknown=0
        case "$PR_STATE" in
            MERGED)
                echo "CI green: PR #$pr"
                echo "PR #$pr MERGED (merged_at=$PR_MERGED_AT)"
                # #894：合并回执——只打印一行 main run，不等待、不改变 exit 0。
                print_main_run_receipt "$pr"
                exit 0
                ;;
            CLOSED)
                echo "wait-ci: PR #$pr is CLOSED without merging (merged_at=$PR_MERGED_AT)" >&2
                echo "hint: the CI checks were green but nothing merged; reopen the PR or open a new one" >&2
                exit 2
                ;;
        esac
        # ---- 以下都是 OPEN ----
        if [ "$PR_ARMED" != "yes" ]; then
            # 未 armed 就是终态：**不重 arm**（授权 manual / --no-merge 的票故意不 arm，
            # 本脚本无权替用户改成 auto），也**不空等**（manual 票的人审可能几小时，等下去
            # 只会吃掉一个 WAIT_CI_TIMEOUT）。状态行走 stdout，提示走 stderr——状态行必须让
            # agent 一眼看到「还没合并」，否则就是 #632 那个「以为收工」的形态。
            echo "CI green: PR #$pr"
            echo "wait-ci: PR #$pr is open but auto-merge is NOT armed (merge_status=$PR_MERGE_STATUS); the PR is NOT merged"
            echo "hint: arm it with ./scripts/closeout.sh (authorization=auto), or manually: gh pr merge $pr --auto --squash" >&2
            exit 0
        elif [ "$waits" -ge 1 ] && [ "$REARMED" -eq 0 ]; then
            # 已等过一轮仍未合并 —— 重 arm 一次（#632 的实证修法）。只在「曾经 armed」时才
            # 重 arm，避免替 manual 授权的票改合并策略。
            rearm_pr "$pr"
            REARMED=1
        elif [ "$waits" -ge 2 ]; then
            # 重 arm 后仍没合并：给明确提示而不是空等，也不再无限重试。状态行仍走 stdout。
            echo "CI green: PR #$pr"
            echo "wait-ci: PR #$pr is still NOT merged after ${waits} wait round(s) + one re-arm (merge_status=$PR_MERGE_STATUS)"
            echo "hint: required reviews/checks may still be pending, or GitHub auto-merge is wedged; merge manually: gh pr merge $pr --squash" >&2
            exit 0
        fi
        check_timeout
        printf 'wait-ci: CI is green but PR #%s is still open (state=%s armed=%s merge_status=%s); waiting %ss for the merge...\n' \
            "$pr" "$PR_STATE" "$PR_ARMED" "$PR_MERGE_STATUS" "$MERGE_INTERVAL"
        sleep "$MERGE_INTERVAL"
        maybe_heartbeat
        waits=$((waits + 1))
    done
}

wait_pr() {
    local pr="$1"
    while :; do
        local rc=0 out
        fetch_pr_checks "$pr"
        rc="$PR_CHECKS_RC"
        out="$PR_CHECKS_OUT"

        if [ -z "$out" ]; then
            EMPTY_COUNT=$((EMPTY_COUNT + 1))
            if [ "$rc" -ne 0 ] && [ "$rc" -ne 8 ]; then
                echo "wait-ci: gh pr checks failed (exit $rc); retrying..." >&2
            elif [ "$rc" -eq 0 ] && [ "$EMPTY_COUNT" -ge 3 ]; then
                echo "wait-ci: no checks found for PR #$pr" >&2
                exit 2
            fi
        else
            EMPTY_COUNT=0
            local summary summary_changed=0
            summary="$(printf '%s\n' "$out" | awk -F '\t' '{printf "%s=%s ", $1, $2}')"
            if [ "$summary" != "$LAST" ]; then
                printf '[%s] %s\n' "$(date +%H:%M:%S)" "$summary"
                LAST="$summary"
                summary_changed=1
            fi

            # cancelled 的 check 通常是「同一分支新 push 取代了旧 run」，不是失败：
            # 默认继续等新 check；--fail-on-cancel 才当失败（#77/#78 实测）。
            local failed superseded=""
            if [ "$FAIL_ON_CANCEL" -eq 1 ]; then
                failed="$(printf '%s\n' "$out" | awk -F '\t' '$2 == "fail" || $2 == "cancel" {print}')"
            else
                failed="$(printf '%s\n' "$out" | awk -F '\t' '$2 == "fail" {print}')"
                superseded="$(printf '%s\n' "$out" | awk -F '\t' '$2 == "cancel" {print}')"
                if [ -n "$superseded" ] && [ "$summary_changed" -eq 1 ]; then
                    printf '%s\n' "$superseded" | while IFS=$'\t' read -r name _bucket link; do
                        printf 'SUPERSEDED: %s | %s\n' "$name" "$link"
                    done
                fi
            fi
            if [ -n "$failed" ]; then
                printf '%s\n' "$failed" | while IFS=$'\t' read -r name _bucket link; do
                    printf 'FAILED: %s | %s\n' "$name" "$link"
                done
                local failed_run
                failed_run="$(printf '%s\n' "$failed" | cut -f3 | run_ids_from_links)"
                # --jobs：失败时补逐 job 明细（含 failed_step），失败 step 是 agent 下一跳
                # 最需要的信息；不该再让它手写 `gh api runs/<id>/jobs`。
                if [ "$JOBS" -eq 1 ] && [ -n "$failed_run" ]; then
                    print_job_snapshot "$failed_run" || true
                fi
                print_ci_log_hint "$failed_run"
                exit 1
            fi

            local pending
            pending="$(printf '%s\n' "$out" | awk -F '\t' '$2 == "pending" {c++} END {print c+0}')"
            if [ "$pending" -eq 0 ]; then
                if [ -n "$superseded" ]; then
                    # 只有被取代的旧 check、没有 pending：等新 run 的 check 出现后再判绿。
                    [ "$summary_changed" -eq 1 ] &&
                        echo "wait-ci: only superseded checks remain; waiting for the newer run's checks..." >&2
                else
                    # CI 绿后默认继续等 PR 合并（#633 C3）；--no-await-merge /
                    # WAIT_CI_AWAIT_MERGE=0 时 await_pr_merge 内部立即按旧行为 exit 0。
                    await_pr_merge "$pr"
                fi
            fi
        fi

        check_timeout
        sleep "$INTERVAL"
        maybe_heartbeat
    done
}

wait_run() {
    local run_id="$1"
    while :; do
        local rc=0 raw
        raw="$("$GH_BIN" run view "$run_id" --json status,conclusion,jobs --jq '
            [ .status,
              (.conclusion // ""),
              ((.jobs // []) | map(.name + "=" + (if (.conclusion // "") == "" then .status else .conclusion end)) | join(" | "))
            ] | @tsv' 2>/dev/null)" || rc=$?

        if [ -z "$raw" ]; then
            EMPTY_COUNT=$((EMPTY_COUNT + 1))
            if [ "$EMPTY_COUNT" -ge 3 ]; then
                echo "wait-ci: cannot read run $run_id (invalid id or API error, exit $rc)" >&2
                exit 2
            fi
        else
            EMPTY_COUNT=0
            local status conclusion jobs
            IFS=$'\t' read -r status conclusion jobs <<<"$raw"
            local display="status=$status conclusion=${conclusion:--}"
            if [ -n "$jobs" ]; then
                display="$display | $jobs"
            fi
            if [ "$display" != "$LAST" ]; then
                printf '[%s] %s\n' "$(date +%H:%M:%S)" "$display"
                LAST="$display"
            fi

            if [ "$status" = "completed" ]; then
                case "$conclusion" in
                    success)
                        echo "CI green: run $run_id"
                        # CI 绿 ≠ 已合并（#633 C3）。`--pr --new-run` 是「刚 push 完」的常规
                        # 用法（AGENTS §五、closeout §4/§8 都这么推荐），而它走的是
                        # wait_new_run→wait_run_for_sha→wait_run 这条链，**不经过 wait_pr**。
                        # 若只在 wait_pr 里做合并等待，最常用的这条路径就会绕过它——正是 C3
                        # 要消灭的形态。故成功终态在这里按 MODE 续走合并等待；`--run`/`--sha`
                        # 没有 PR 概念、`--branch` 也不绑定 PR，均保持「绿即返回」。
                        if [ "$MODE" = "pr" ] && [ "$AWAIT_MERGE" -eq 1 ]; then
                            await_pr_merge "$TARGET"
                        fi
                        exit 0
                        ;;
                    cancelled)
                        if [ "$FAIL_ON_CANCEL" -eq 1 ]; then
                            [ "$JOBS" -eq 1 ] && print_job_snapshot "$run_id"
                            [ "$JOBS" -eq 1 ] || print_failed_jobs "$run_id"
                            print_ci_log_hint "$run_id"
                            echo "CI failed: run $run_id conclusion=cancelled (--fail-on-cancel)" >&2
                            exit 1
                        fi
                        # 显式指定的 run 被取消，一般是被同分支更新的 run 取代；
                        # 提示改用 --branch/--pr 去等取代它的新 run，避免对着旧 run 空等。
                        echo "wait-ci: run $run_id was cancelled (superseded); use --branch/--pr to wait for the newer run, or --fail-on-cancel to treat it as failure" >&2
                        exit 2
                        ;;
                    *)
                        # --jobs：失败时给逐 job 明细（含 failed_step），这是自动化排障需要的
                        # 最后一块信息；不带 --jobs 时保持旧的紧凑失败摘要。
                        [ "$JOBS" -eq 1 ] && print_job_snapshot "$run_id"
                        [ "$JOBS" -eq 1 ] || print_failed_jobs "$run_id"
                        print_ci_log_hint "$run_id"
                        echo "CI failed: run $run_id conclusion=$conclusion" >&2
                        exit 1
                        ;;
                esac
            fi
        fi

        check_timeout
        sleep "$INTERVAL"
        maybe_heartbeat
    done
}

# 最多等 APPEAR_TIMEOUT 秒让 run 出现；等不到说明触发条件不满足（典型：feature 分支没开 PR）。
await_appear_or_die() {
    local waited="$1"
    local what="$2"
    if [ "$waited" -ge "$APPEAR_TIMEOUT" ]; then
        echo "error: no CI run for $what after ${APPEAR_TIMEOUT}s" >&2
        echo "hint: ci.yml runs only on pull_request and push-to-main; a feature branch push without a PR never starts CI" >&2
        echo "hint: open the PR first (docs/agents/ticket-closeout.md §4), then rerun wait-ci" >&2
        exit 2
    fi
}

# 统一 sha 目标解析（#1153）：四个调用点（wait_sha / status_once / resolve_run_id /
# resolve_current_run）共用，消除同一事实多处 rev-parse（--new-run --sha 是 no-op，主分流
# 直接走 wait_sha / status_once，不经 resolve_head_sha）。
#   * 本地 git 能解析（短 sha / 完整 sha）→ 输出本地解析出的完整 sha（既有行为，无 stderr
#     噪声）；
#   * 本地解析不出、且输入是完整 40-hex（大小写十六进制，归一为小写）→ 原样输出，交给
#     `gh run list --commit <sha>` 在 GitHub 侧解析（squash 合并后本地 main 尚未 pull 的
#     常态；**不自动 git pull、不改工作区**），并在 stderr 打一行回退提示；
#   * 其余（短 sha 本地无 / 非 40-hex 输入）→ 输出空并返回 1，由调用方报 cannot resolve。
resolve_sha_target() { # <target>
    local target="$1" full_sha
    full_sha="$(git -C "$ROOT" rev-parse --verify --quiet "${target}^{commit}" 2>/dev/null)" || full_sha=""
    if [ -n "$full_sha" ]; then
        printf '%s\n' "$full_sha"
        return 0
    fi
    case "$target" in
        ''|*[!0-9a-fA-F]*) return 1 ;;
    esac
    [ "${#target}" -eq 40 ] || return 1
    full_sha="$(printf '%s' "$target" | tr 'A-F' 'a-f')"
    printf 'wait-ci: commit %s is not in local git; using the full 40-hex sha directly (GitHub-side lookup, no git pull needed)\n' "$full_sha" >&2
    printf '%s\n' "$full_sha"
    return 0
}

# 短 sha / 非法 sha 本地解析不出时的可操作提示（wait_sha 与 status_once 共用，避免两处
# 各写一份文案，改口径时漂移）。
sha_resolve_hint() {
    echo "hint: a short sha must resolve in local git; pass the full 40-hex sha (resolved on the GitHub side, no git pull needed) or run git pull --ff-only first" >&2
}

wait_sha() {
    local sha="$1"
    local full_sha
    if ! full_sha="$(resolve_sha_target "$sha")"; then
        echo "error: cannot resolve commit: $sha" >&2
        sha_resolve_hint
        exit 2
    fi
    wait_run_for_sha "$full_sha"
}

# 等某个**完整 commit sha** 的验证 run（push / pull_request）出现并出结论
# （wait_sha / --new-run 共用；schedule / workflow_dispatch 预热 run 不算，#1055）。
wait_run_for_sha() {
    local full_sha="$1"
    local announced=0 waited=0
    while :; do
        local listing rid=""
        listing="$("$GH_BIN" run list --commit "$full_sha" --workflow "$CI_WORKFLOW" --limit 10 \
            --json databaseId,event --jq '.[] | [.databaseId, (.event // "-")] | @tsv' 2>/dev/null || true)"
        rid="$(first_verification_run_id <<<"$listing")"
        if [ -n "$rid" ]; then
            echo "wait-ci: found run $rid for $full_sha"
            wait_run "$rid"
            return
        fi
        if [ "$announced" -eq 0 ]; then
            echo "wait-ci: no verification run for $full_sha yet (schedule/workflow_dispatch ignored); waiting up to ${APPEAR_TIMEOUT}s for one to appear..." >&2
            announced=1
        fi
        await_appear_or_die "$waited" "commit $full_sha"
        check_timeout
        sleep "$INTERVAL"
        waited=$((waited + INTERVAL))
        maybe_heartbeat
    done
}

# ---- --new-run：只等目标 **head commit** 的 run（#618 push 竞态）------------
#
# 竞态形态：刚 push 完就 `wait-ci --pr <n>`，`gh pr checks` 可能还只有上一个 commit 的
# checks（新 run 尚未创建）。旧口径下会立刻看到旧 run 的绿/红并返回错误的结论。
# 这里先解析目标的 head commit，再按 `run list --commit <sha>` 找 run——commit 一 push
# 就出现在 head ref 上（PR 的 headRefOid / 远端分支 head），不等 Actions 生成 check。
#   --pr     → PR headRefOid
#   --branch → 远端 refs/heads/<b>（git ls-remote）；取不到时回退本地 HEAD（仅当前分支）
#   --sha    → 本身已精确，--new-run 为 no-op：主分流直接走 wait_sha / status_once，不会进入
#              本函数（#1153）
resolve_head_sha() {
    local sha current
    case "$MODE" in
        pr) "$GH_BIN" pr view "$TARGET" --json headRefOid --jq '.headRefOid // empty' 2>/dev/null || true ;;
        branch)
            sha="$(git -C "$ROOT" ls-remote --heads origin "$TARGET" 2>/dev/null | awk 'NR==1 {print $1}')"
            if [ -z "$sha" ]; then
                current="$(git -C "$ROOT" rev-parse --abbrev-ref HEAD 2>/dev/null || true)"
                if [ "$current" = "$TARGET" ]; then
                    git -C "$ROOT" rev-parse HEAD 2>/dev/null || true
                fi
            else
                printf '%s\n' "$sha"
            fi
            ;;
    esac
}

wait_new_run() {
    local sha
    sha="$(resolve_head_sha)"
    if [ -z "$sha" ]; then
        echo "error: cannot resolve the head commit of $MODE $TARGET" >&2
        echo "hint: --new-run waits for the run of the pushed head; push first, or pass --sha <commit>" >&2
        exit 2
    fi
    echo "wait-ci: --new-run: waiting for the run of head $sha ($MODE $TARGET)"
    wait_run_for_sha "$sha"
}

wait_branch() {
    local branch="$1"
    local announced=0 waited=0
    while :; do
        local rid="" listing rrid rstatus revent any=""
        # 优先取仍在跑的验证 run（被取代的旧 run 用 cancelled 表示），没有则取最新一个；
        # 只看验证事件（push / pull_request），排除 schedule / workflow_dispatch 预热 run。
        listing="$("$GH_BIN" run list --branch "$branch" --workflow "$CI_WORKFLOW" --limit 20 \
            --json databaseId,status,event \
            --jq '.[] | [.databaseId, (.status // "-"), (.event // "-")] | @tsv' 2>/dev/null || true)"
        while IFS=$'\t' read -r rrid rstatus revent; do
            [ -n "$rrid" ] || continue
            is_verification_event "$revent" || continue
            [ -n "$any" ] || any="$rrid"
            if [ "$rstatus" != "completed" ]; then
                rid="$rrid"
                break
            fi
        done <<<"$listing"
        [ -n "$rid" ] || rid="$any"
        if [ -n "$rid" ]; then
            echo "wait-ci: found run $rid for branch $branch"
            wait_run "$rid"
            return
        fi
        if [ "$announced" -eq 0 ]; then
            echo "wait-ci: no verification run for branch $branch yet (schedule/workflow_dispatch ignored); waiting up to ${APPEAR_TIMEOUT}s for one to appear..." >&2
            announced=1
        fi
        await_appear_or_die "$waited" "branch $branch"
        check_timeout
        sleep "$INTERVAL"
        waited=$((waited + INTERVAL))
        maybe_heartbeat
    done
}

# ---- --rerun-failed：等 run 结束 → 只重跑失败 job → 继续等（#557 复盘） ----

# 解析 target 对应的 run id（--rerun-failed 只支持 pr/sha/branch；run 直接给 id）。
#
# **必须挑「失败的那个 run」，不是最新那个（#939 补充 in_progress 形态）**：`--rerun-failed`
# 的语义是「把刚才红掉的那轮重跑」，而 `run list` 的 `.[0]` 是**最新** run——它可能已经是
# 被新 push 取代的那轮、也可能全绿（此时重跑毫无意义，只会报 "nothing to rerun"）。因此按
# head sha / branch 取 run 时筛选失败类 run。**run 仍 in_progress 时 conclusion 为空**（典型：
# PR 已因某个 failed job 报红，但另一个 job 还在跑——run 49829904236 实测），旧实现只看
# conclusion 会解析为空串、直接 exit 2 `cannot resolve a run`，让 rerun_failed() 的「先等 run
# 结束」步骤对 --pr/--sha/--branch 不可达。现在按 run list 顺序逐个看：
#   * conclusion ∈ {failure, cancelled, timed_out} → 直接选（原语义）；
#   * status != completed 且**已有 failed job** → 选它，交给 rerun_failed() 的等待步骤；
#   * 已绿 / 尚无 failed job 的 in_progress run → 跳过（不误选已绿 run，也不选没有可重跑
#     对象的 run）。
# 没有候选时输出空串，由 rerun_failed() 报错并给可执行下一步（--run <id> / --sha <head>）。
#
# 失败类 job 的口径与 `print_failed_jobs` 一致：failure / cancelled / timed_out。

resolve_run_id() {
    local mode="$1" target="$2" full_sha
    case "$mode" in
        run) echo "${target##*/}" ;;
        pr)
            # 先按 PR 的 head sha 找（比 statusCheckRollup 稳：后者遇到非 Actions 的外部
            # check 时 detailsUrl 解析不出 run id，会静默给出空串）。
            full_sha="$("$GH_BIN" pr view "$target" --json headRefOid --jq '.headRefOid' 2>/dev/null || true)"
            [ -n "$full_sha" ] || return 0
            _newest_failed_run --commit "$full_sha"
            ;;
        sha)
            full_sha="$(resolve_sha_target "$target")" || return 0
            [ -n "$full_sha" ] || return 0
            _newest_failed_run --commit "$full_sha"
            ;;
        branch)
            _newest_failed_run --branch "$target"
            ;;
    esac
}

# run 是否已有 failed job（#939：in_progress run 也可作为 --rerun-failed 的候选）。
# 用 `--json jobs`（与 wait_run 的 `--json status,conclusion,jobs` 区分，selftest 假 gh 按
# json 字段集分流为 runfailed 序列）；取数失败返回 1，让调用方继续看下一个候选。
_run_has_failed_job() {
    local rid="$1" count
    count="$("$GH_BIN" run view "$rid" --json jobs \
        --jq '[(.jobs // [])[] | select(.conclusion == "failure" or .conclusion == "cancelled" or .conclusion == "timed_out")] | length' \
        2>/dev/null || true)"
    case "$count" in
        ''|*[!0-9]*) return 1 ;;
    esac
    [ "$count" -gt 0 ]
}

# 在给定筛选条件下找出**最新的可重跑 run**（失败类 conclusion，或仍 in_progress 且已有
# failed job；#939）；没有则输出空串。同样只认 ci.yml（#618 审查）：同一 commit 的 Docs
# run 可能失败/更新，混进来会导致 `--rerun-failed` 重跑错 workflow、或等到错 run 上给出
# 错误结论；也排除 schedule / workflow_dispatch 预热 run（#1055，与全局验证事件口径一致）。
_newest_failed_run() {
    local listing rid event status conclusion
    listing="$("$GH_BIN" run list "$@" --workflow "$CI_WORKFLOW" --limit 20 \
        --json databaseId,event,conclusion,status \
        --jq '.[] | [.databaseId, (.event // "-"), .status, ((.conclusion // "") | if . == "" then "-" else . end)] | @tsv' 2>/dev/null || true)"
    [ -n "$listing" ] || return 0
    while IFS=$'\t' read -r rid event status conclusion; do
        [ -n "$rid" ] || continue
        is_verification_event "$event" || continue
        case "$conclusion" in
            failure|cancelled|timed_out)
                printf '%s\n' "$rid"
                return 0
                ;;
        esac
        if [ "$status" != "completed" ] && _run_has_failed_job "$rid"; then
            printf '%s\n' "$rid"
            return 0
        fi
    done <<<"$listing"
    return 0
}

rerun_failed() {
    local rid
    rid="$(resolve_run_id "$MODE" "$TARGET" | head -1)"
    if [ -z "$rid" ]; then
        echo "wait-ci: cannot resolve a run for $MODE $TARGET" >&2
        echo "wait-ci: no failed run (or in-progress run with a failed job) found for $MODE $TARGET" >&2
        echo "hint: pass --run <id> (inspect candidates with ./scripts/wait-ci.sh --status --jobs --$MODE $TARGET) or --sha <head>" >&2
        return 2
    fi
    # 1) 等到 run 结束。裸 `gh run rerun --failed` 在 run 仍在跑时直接报
    #    "cannot be rerun; This workflow is already running"（#557 实测），
    #    所以这一步不能省。
    echo "wait-ci: waiting for run $rid to finish before rerunning failed jobs..."
    # **必须放在子 shell 里**：`wait_run` 的每条终态路径用的是 `exit`（不是 `return`），
    # 直接调用会把本脚本一并终止，后面的 `gh run rerun` 永远走不到——那是死代码。
    # 子 shell 的 exit 只结束子 shell，父 shell 的 `|| true` 照常吞掉非零码
    # （这里只关心「等到结束」这个事实，不关心它当时是绿还是红）。
    ( wait_run "$rid" >/dev/null 2>&1 ) || true
    # 2) 只重跑失败 job（成功的 job 不重跑，省一整轮 CI）。
    if ! "$GH_BIN" run rerun "$rid" --failed 2>&1; then
        echo "wait-ci: rerun failed for run $rid (nothing to rerun, or the run is gone)" >&2
        echo "hint: check ./scripts/wait-ci.sh --status --jobs --run $rid; pick another run with --run <id> or --sha <head>" >&2
        return 2
    fi
    echo "wait-ci: rerun of $rid queued; waiting for the new attempt..."
    # 3) 重跑是**同一个 run id 的第二次 attempt**，因此继续用 wait_run 等它出结论。
    #    首次查询可能仍读到旧的 completed 状态，等一小段再开始。
    sleep "$INTERVAL"
    # 用子 shell 承接 wait_run 的 exit（它的终态路径是 exit 不是 return），好让本函数
    # 在「重跑成功」时补一条登记提示（#676：#656 白付两轮 31 分钟给一个 flaky 测试）。
    local rerun_rc=0
    ( wait_run "$rid" ) || rerun_rc=$?
    if [ "$rerun_rc" -eq 0 ]; then
        echo "hint: rerun green on the same commit -> the first attempt's failure was likely flaky;"
        echo "      record the test + both attempt links in docs/agents/flaky-tests.md"
    fi
    echo "hint: new attempt of run $rid; ci-log.sh caches artifacts per attempt (--refresh forces a refetch)"
    return "$rerun_rc"
}

# ---- --evidence：flake 取证只读快照（#710）----
#
# 一次 gh 调用拿 run 元数据 + 逐 job 明细（含 steps），输出可直接贴 issue/PR 的 Markdown
# 表（或 --json）。#694 复盘：父代理为了取证手写 gh run view×7 + gh api .../jobs + sleep
# （13 次调用、1 次被 GitHub 拒），因为没有「job databaseId + attempt + 失败 step 一次拿全」
# 的入口。--evidence 就是这条入口。
#
# **只读**：绝不触发 rerun（那是 --rerun-job 的职责），所以审查者也能用（verifier-prompt
# 的只读白名单）。
#
# 关键事实（gh 2.x 实测，决定实现形态）：
#   * `gh run view <run> --attempt N --json attempt,status,conclusion,startedAt,headSha,url,
#     workflowName,databaseId,jobs` 一条命令同时给 run 级与 job 级数据；--attempt N 时
#     `.attempt == N`。
#   * `/runs/<id>/attempts` 列表端点在本仓 GitHub 上 404，**不要用它**枚举 attempt；
#     历史 attempt 只能靠 --attempt N 逐个取。
#   * GitHub 的每个 attempt 都会物化**全部** job（未重跑的 job 沿用更早 attempt 的时间戳与
#     结论），所以必须标 `ran`：job.startedAt >= attempt.startedAt 且非 skipped 才是本
#     attempt 真执行过。没有这一列，attempt 2/3 的表会被误读成「全部 job 又跑了一遍」。
#   * jobs[] 的数组顺序跨 attempt 不一致，输出按 databaseId 升序，保证产物可复现。

# 解析「当前 run」（与 --rerun-failed 的 _newest_failed_run 相对：这里要**最新**验证 run，
# 不管绿红——取证与重跑已绿 job 都要它；schedule / workflow_dispatch 预热 run 不算，#1055）。
_current_run() {
    # 不吞 gh 的 stderr（#710 审查）：取数失败时让 gh 的根因直接出现在 stderr，
    # 与调用方的 "cannot resolve a run" 并列（#621 先例：只报 cannot read 会把根因藏住）。
    local listing
    listing="$("$GH_BIN" run list "$@" --workflow "$CI_WORKFLOW" --limit 20 \
        --json databaseId,event --jq '.[] | [.databaseId, (.event // "-")] | @tsv' || true)"
    first_verification_run_id <<<"$listing"
}

resolve_current_run() {
    local mode="$1" target="$2" full_sha=""
    case "$mode" in
        run) printf '%s\n' "${target##*/}" ;;
        pr)
            # 同样不吞 stderr：PR 不存在/无权限时把 gh 的错误透出
            full_sha="$("$GH_BIN" pr view "$target" --json headRefOid --jq '.headRefOid' || true)"
            [ -n "$full_sha" ] || return 0
            _current_run --commit "$full_sha"
            ;;
        sha)
            full_sha="$(resolve_sha_target "$target")" || return 0
            [ -n "$full_sha" ] || return 0
            _current_run --commit "$full_sha"
            ;;
        branch)
            _current_run --branch "$target"
            ;;
    esac
}

# evidence 的 jq 表达式：表格（META/JOB 行）与 JSON 各一份。两段共用 secs/non_empty 定义，
# 与 print_job_snapshot 的口径一致（零值时间戳 0001-01-01 视为无时间；空串统一成 "-"）。
# 为什么不共用一次 gh 调用再在 bash 里重组 JSON：gh --jq 是唯一可用的 jq（不假设系统有
# jq），一次调用只能给一种输出形态；表格/JSON 各调一次、各自一次 API 是最少依赖的形态。
_evidence_jq_table() {
    cat <<'JQ'
def secs: if . == null or . == "" or (startswith("0001-")) then null
          else (sub("\\.[0-9]+Z$"; "Z") | fromdateiso8601) end;
def non_empty: if . == null or . == "" then "-" else . end;
def ts: if . == null or . == "" or (startswith("0001-")) then "-" else . end;
(.attempt | tostring) as $att | (.startedAt | ts) as $astart |
# run url 去掉 /attempts/N 后缀（--attempt N 时 gh 返回 attempt URL，回喂 --evidence
# 会被解析成 run id N 而 404）；attempt 号已在第二列单独给出。
(["META", (.status // "-"), (.conclusion | non_empty), (.headSha // "-"),
  ((.url // "-") | sub("/attempts/[0-9]+$"; "")), $att, $astart, (.workflowName // "-"),
  (.databaseId | tostring)] | @tsv),
(.jobs | sort_by(.databaseId)[] | . as $j |
  ([.steps[] | select(.conclusion=="failure" or .conclusion=="timed_out" or .conclusion=="cancelled") | .name] | join(", ") | non_empty) as $fail |
  (($j.completedAt | secs) as $e | ($j.startedAt | secs) as $s |
     (if $e != null and $s != null then ($e - $s)
      elif $s != null then ((now | floor) - $s) else null end)) as $dur |
  # skipped job 的 startedAt/completedAt 不可信（实测 finished 早于 started，duration 为负），
  # 一律显示 "-"；非正 duration 同理（fmt_duration 的口径）。
  ["JOB", $j.name, ($j.databaseId | tostring), $j.status, ($j.conclusion | non_empty),
   (if $j.conclusion == "skipped" then "-" else ($j.startedAt | ts) end),
   (if $j.conclusion == "skipped" then "-" else ($j.completedAt | ts) end),
   (if $dur != null and $dur > 0 then ($dur | tostring) else "-" end), $fail,
   (if $j.conclusion == "skipped" then "no"
    elif $astart != "-" and ($j.startedAt // "") != "" and $j.startedAt >= $astart then "yes"
    else "no" end)] | @tsv)
JQ
}

_evidence_jq_json() {
    cat <<'JQ'
def secs: if . == null or . == "" or (startswith("0001-")) then null
          else (sub("\\.[0-9]+Z$"; "Z") | fromdateiso8601) end;
def non_empty: if . == null or . == "" then null else . end;
. as $run | (.startedAt // "") as $astart |
{
  run: {id: .databaseId, url: ((.url // "-") | sub("/attempts/[0-9]+$"; "")), headSha: .headSha, workflow: .workflowName,
        attempt: .attempt, attemptStart: .startedAt, status: .status,
        conclusion: .conclusion},
  jobs: [ (.jobs | sort_by(.databaseId)[]) | . as $j |
    {name: .name, databaseId: .databaseId, status: .status,
     conclusion: .conclusion,
     ranThisAttempt: (if .conclusion == "skipped" then false
                      elif ($astart != "" and (.startedAt // "") != "" and .startedAt >= $astart) then true
                      else false end),
     startedAt: .startedAt, completedAt: .completedAt,
     durationSecs: (if .conclusion == "skipped" then null
                    else ($j.completedAt | secs) as $e | ($j.startedAt | secs) as $s |
                      if $s == null then null
                      elif $e != null then (if ($e - $s) > 0 then ($e - $s) else null end)
                      else ((now | floor) - $s) end
                    end),
     failedStep: ([.steps[] | select(.conclusion=="failure" or .conclusion=="timed_out" or .conclusion=="cancelled") | .name] | first | non_empty)} ],
  rerunCommand: ("gh run rerun " + (.databaseId | tostring) + " --job <job-id>")
}
JQ
}

# 输出取证快照。退出码：0=已输出（**不判定 CI 结论**，红 run 也 0）/ 2=参数或取数错误。
evidence_main() {
    local rid raw err rc=0 line _kind jq_expr
    local status conclusion head url att astart wf _dbid
    local _n=0 name jid jstatus jconclusion jstarted jfinished jdur jfail jran meta_seen=0
    rid="$(resolve_current_run "$MODE" "$TARGET" | head -1)"
    if [ -z "$rid" ]; then
        echo "wait-ci: cannot resolve a run for $MODE $TARGET" >&2
        return 2
    fi
    if [ "$EVIDENCE_JSON" -eq 1 ]; then
        jq_expr="$(_evidence_jq_json)"
    else
        jq_expr="$(_evidence_jq_table)"
    fi
    err="$(mktemp 2>/dev/null)" || err="/dev/null"
    # gh 的 stdout 为空 + 非 0 = 读不到（如 --attempt 超出实际 attempt 数：gh 报
    # `failed to get run: HTTP 404 ...`）。把 stderr 首行进错误行（#621 先例：只报
    # cannot read 会把根因藏住）。
    if [ -n "$ATTEMPT" ]; then
        raw="$("$GH_BIN" run view "$rid" --attempt "$ATTEMPT" \
            --json attempt,status,conclusion,startedAt,headSha,url,workflowName,databaseId,jobs \
            --jq "$jq_expr" 2>"$err")" || rc=$?
    else
        raw="$("$GH_BIN" run view "$rid" \
            --json attempt,status,conclusion,startedAt,headSha,url,workflowName,databaseId,jobs \
            --jq "$jq_expr" 2>"$err")" || rc=$?
    fi
    if [ "$rc" -ne 0 ] || [ -z "$raw" ]; then
        local detail
        detail="$(head -n 1 "$err" 2>/dev/null)"
        if [ -n "$ATTEMPT" ]; then
            echo "wait-ci: cannot read run $rid attempt $ATTEMPT (exit $rc${detail:+: $detail})" >&2
        else
            echo "wait-ci: cannot read run $rid (exit $rc${detail:+: $detail})" >&2
        fi
        [ "$err" = "/dev/null" ] || rm -f "$err"
        return 2
    fi
    [ "$err" = "/dev/null" ] || rm -f "$err"
    if [ "$EVIDENCE_JSON" -eq 1 ]; then
        # 一行 JSON：供 agent 用 jq 消费（字段名与 gh 一致，ranThisAttempt 是 gh 没有的
        # 派生判定，见函数头注释）。
        printf '%s\n' "$raw"
        return 0
    fi
    while IFS= read -r line; do
        case "$line" in
            META$'\t'*)
                meta_seen=1
                IFS=$'\t' read -r _kind status conclusion head url att astart wf _dbid <<<"$line"
                printf 'CI evidence: run %s attempt %s\n' "$rid" "$att"
                printf 'run:             %s\n' "$url"
                printf 'head:            %s\n' "$head"
                printf 'workflow:        %s\n' "$wf"
                printf 'status:          %s (conclusion: %s)\n' "$status" "$conclusion"
                printf 'attempt started: %s\n' "$astart"
                printf '\n'
                printf '| # | job | job id | conclusion | ran | started | finished | duration | failed step |\n'
                printf '|---|---|---|---|---|---|---|---|---|\n'
                ;;
            JOB$'\t'*)
                IFS=$'\t' read -r _kind name jid jstatus jconclusion jstarted jfinished jdur jfail jran <<<"$line"
                _n=$((_n + 1))
                # in_progress job 没有 conclusion（"-"）时显示 status，避免一列全空
                [ "$jconclusion" = "-" ] && jconclusion="$jstatus"
                printf '| %d | %s | %s | %s | %s | %s | %s | %s | %s |\n' \
                    "$_n" "$name" "$jid" "$jconclusion" "$jran" "$jstarted" "$jfinished" "$jdur" "$jfail"
                ;;
        esac
    done <<<"$raw"
    if [ "$meta_seen" -eq 0 ]; then
        echo "wait-ci: unexpected response from gh for run $rid" >&2
        return 2
    fi
    printf '\nran=yes: the job actually executed in this attempt; no: snapshot carried over from an earlier attempt, or skipped\n'
    printf 'rerun a single job (job id from the table above): gh run rerun %s --job <job-id>\n' "$rid"
    if [ -z "$ATTEMPT" ] && [ "$att" != "1" ]; then
        printf 'hint: run is at attempt %s; add --attempt <n> to inspect an earlier attempt\n' "$att"
    fi
    return 0
}

# ---- --rerun-job：重跑指定单个 job（已绿也可），逐次记录结论（#710）----
#
# 与 --rerun-failed 的分工（别混用，混了会让 flaky 判定口径失效）：
#   * --rerun-failed：**红** → 只重跑失败 job → 判 flaky（flaky-tests.md 规则 1 的唯一口径）
#   * --rerun-job：**已绿** job 也要重跑（复现 / 取证 flake），按 --times N 连续跑 N 次
# 共同点：都必须在 run 结束后才 rerun（#557：run 未结束时 gh 报
# "cannot be rerun; This workflow is already running"），都取**当前 attempt** 的 job
# databaseId（旧 attempt 的 id 会被 GitHub 拒：`job <id> cannot be rerun`）。
#
# 为什么不能用浏览器 URL 里的 job number：#694 实测 `gh run rerun --job <number>` 返回
# 404；--job 只认 databaseId。
#
# 等待 job 结论的判据：**attempt 号严格递增** AND 该 job status=completed。只看 job 状态
# 不够——rerun 刚发出时读到的还是旧 attempt 的 completed 结论，会把上一轮的绿当成这一轮
# 的绿（#694 取证若这么做就是假证据）。

# 读当前 attempt 的 job 列表：第一行 attempt 号，后续每行
#   name \t databaseId \t status \t conclusion \t durationSecs \t failedStep
# 用当前（不带 --attempt 的）run view：那个 attempt 的 job id 才是可 rerun 的。
read_attempt_jobs() { # <run-id>
    "$GH_BIN" run view "$1" --json attempt,jobs --jq '
        def secs: if . == null or . == "" or (startswith("0001-")) then null
                  else (sub("\\.[0-9]+Z$"; "Z") | fromdateiso8601) end;
        def non_empty: if . == null or . == "" then "-" else . end;
        (.attempt | tostring),
        (.jobs | sort_by(.databaseId)[] | . as $j |
            ([.steps[] | select(.conclusion=="failure" or .conclusion=="timed_out" or .conclusion=="cancelled") | .name] | join(", ") | non_empty) as $fail |
            (($j.completedAt | secs) as $e | ($j.startedAt | secs) as $s |
                (if $e != null and $s != null then ($e - $s)
                 elif $s != null then ((now | floor) - $s) else null end)) as $dur |
            [.name, (.databaseId | tostring), .status, ($j.conclusion | non_empty),
             ($dur | non_empty), $fail] | @tsv)
    ' 2>/dev/null
}

# 等待指定 job 在**新 attempt** 里出结论。直接调用（不要用 $() 捕获）：结果通过
# RJ_ATTEMPT / RJ_LINES 回传——用命令替换会 fork 子 shell，全局赋值丢在子 shell 里。
# 返回：0=全部绿 / 1=有 job 红 / 2=读不到或超时。
RJ_ATTEMPT=""
RJ_LINES=""
wait_job_conclusion() { # <run-id> <job-name> <after-attempt>
    local rid="$1" name="$2" after="$3" raw att deadline now matched
    local all_done red
    deadline=$(( $(date +%s) + TIMEOUT ))
    while :; do
        raw="$(read_attempt_jobs "$rid")" || raw=""
        if [ -z "$raw" ]; then
            echo "wait-ci: cannot read the jobs of run $rid while waiting for job \"$name\"" >&2
            return 2
        fi
        att="$(printf '%s\n' "$raw" | head -n 1)"
        case "$att" in
            ''|*[!0-9]*)
                echo "wait-ci: unexpected attempt value from gh: $att" >&2
                return 2
                ;;
        esac
        # attempt 未递增 = rerun 还没被 GitHub 接受/物化，读到的是上一轮结论，必须继续等
        if [ "$att" -gt "$after" ]; then
            matched="$(printf '%s\n' "$raw" | awk -F'\t' -v n="$name" '$1 == n')"
            if [ -n "$matched" ]; then
                all_done="$(printf '%s\n' "$matched" | awk -F'\t' '$3 != "completed" {c++} END {print (c+0 == 0 ? 1 : 0)}')"
                if [ "$all_done" -eq 1 ]; then
                    RJ_ATTEMPT="$att"
                    RJ_LINES="$matched"
                    red="$(printf '%s\n' "$matched" | awk -F'\t' \
                        '$4 == "failure" || $4 == "timed_out" || $4 == "cancelled" {c++} END {print c+0}')"
                    [ "$red" -eq 0 ] && return 0
                    return 1
                fi
            fi
        fi
        now=$(date +%s)
        if [ "$now" -ge "$deadline" ]; then
            echo "wait-ci: timeout after ${TIMEOUT}s waiting for job \"$name\" in run $rid (attempt $after+)" >&2
            return 2
        fi
        sleep "$INTERVAL"
    done
}

rerun_job() {
    local rid name="$RERUN_JOB" k=0 attempt_before raw jids jid out rc=0
    rid="$(resolve_current_run "$MODE" "$TARGET" | head -1)"
    if [ -z "$rid" ]; then
        echo "wait-ci: cannot resolve a run for $MODE $TARGET" >&2
        return 2
    fi
    echo "wait-ci: waiting for run $rid to finish before rerunning job \"$name\"..."
    # 与 rerun_failed 同一条保护：wait_run 的终态路径用 exit，必须放子 shell；
    # 这里只关心「等到结束」，不关心它当时绿还是红。
    # **必须 AWAIT_MERGE=0**：--rerun-job 的语义是「等 run 结束」，不是「等 PR 合并」。
    # wait_run 在 MODE=pr 且 AWAIT_MERGE=1 时绿了会进 await_pr_merge（PR OPEN+armed 时
    # 静默等 2×WAIT_CI_MERGE_INTERVAL、还可能 `gh pr merge --auto --squash` 重 arm 一次），
    # 那样 --rerun-job 会在 rerun 前白等 3 分钟并对外部 CI 状态动手（#710 standards 审查
    # 实测：默认间隔下 4s 完成是假象，间隔压到 1s 时复现 2 轮等待 + 1 次 pr merge 调用）。
    ( AWAIT_MERGE=0; wait_run "$rid" >/dev/null 2>&1 ) || true
    raw="$(read_attempt_jobs "$rid")" || raw=""
    if [ -z "$raw" ]; then
        echo "wait-ci: cannot read the jobs of run $rid" >&2
        return 2
    fi
    attempt_before="$(printf '%s\n' "$raw" | head -n 1)"
    case "$attempt_before" in
        ''|*[!0-9]*)
            echo "wait-ci: unexpected attempt value from gh: $attempt_before" >&2
            return 2
            ;;
    esac
    # 同名 job 在矩阵里可能出现多条（如分片后缀被去掉时）：全部重跑、全部等结论，
    # 只要有一条红就算红——只挑一条会让取证漏掉另一条的实际结论。
    jids="$(printf '%s\n' "$raw" | awk -F'\t' -v n="$name" '$1 == n {print $2}')"
    if [ -z "$jids" ]; then
        echo "wait-ci: no job named \"$name\" in run $rid (attempt $attempt_before)" >&2
        echo "hint: ./scripts/wait-ci.sh --evidence $rid  # lists job names and ids" >&2
        return 2
    fi
    echo "wait-ci: run $rid is at attempt $attempt_before; job \"$name\" id(s): $(printf '%s' "$jids" | tr '\n' ' ')"
    while [ "$k" -lt "$TIMES" ]; do
        k=$((k + 1))
        while IFS= read -r jid; do
            [ -n "$jid" ] || continue
            if ! out="$("$GH_BIN" run rerun "$rid" --job "$jid" 2>&1)"; then
                echo "wait-ci: rerun rejected for job $jid in run $rid: $out" >&2
                return 2
            fi
        done <<<"$jids"
        echo "wait-ci: rerun #$k of job \"$name\" queued (run $rid, attempt $attempt_before)"
        # rerun 是异步的：先等一个轮询间隔再查，避免立刻读到旧 attempt 的 completed
        # 结论（与 rerun_failed 的 sleep 同理）。
        sleep "$INTERVAL"
        RJ_ATTEMPT=""
        RJ_LINES=""
        wait_job_conclusion "$rid" "$name" "$attempt_before"
        rc=$?
        if [ "$rc" -eq 2 ]; then
            return 2
        fi
        attempt_before="$RJ_ATTEMPT"
        # 每次 rerun 都会 +1 attempt，job databaseId **每个 attempt 一套**（#710 实测），
        # 所以下一轮必须用刚等到的这个 attempt 的 id，不能复用第一轮的旧 id
        # （旧 id 会被 GitHub 拒：`job <id> cannot be rerun`）。
        jids="$(printf '%s\n' "$RJ_LINES" | awk -F'\t' '{print $2}')"
        printf '%s\n' "$RJ_LINES" | while IFS=$'\t' read -r jname jid jstatus jconclusion jdur jfail; do
            [ -n "$jname" ] || continue
            if [ "$jconclusion" = "success" ]; then
                printf 'wait-ci: attempt %s: job "%s" id=%s | %s/%s | %s | failed_step=%s\n' \
                    "$RJ_ATTEMPT" "$jname" "$jid" "$jstatus" "$jconclusion" "$jdur" "$jfail"
            else
                printf 'wait-ci: attempt %s: job "%s" id=%s | %s/%s | %s | failed_step=%s\n' \
                    "$RJ_ATTEMPT" "$jname" "$jid" "$jstatus" "$jconclusion" "$jdur" "$jfail" >&2
            fi
        done
        if [ "$rc" -eq 1 ]; then
            echo "rerun-job: \"$name\" turned red at rerun $k of $TIMES (run $rid)" >&2
            return 1
        fi
    done
    echo "rerun-job: \"$name\" is green for $TIMES consecutive rerun(s) in run $rid"
    return 0
}

# ---- --status：单次快照（#192；不 fork、不循环、立即返回） ----

# 打印一个 run 的状态并返回 0/1/3（run 维度的单次查询，pr/sha/branch 共用）。
# --jobs 时改走 print_job_snapshot（一次 API 同时拿到 run 状态与逐 job 明细），
# 退出码口径不变（run_verdict）。
status_run() {
    local rid="$1" rc=0 raw status conclusion
    if [ "$JOBS" -eq 1 ]; then
        if ! print_job_snapshot "$rid"; then
            echo "wait-ci: cannot read run $rid ($SNAPSHOT_LAST_ERROR)" >&2
            return 2
        fi
        run_verdict "$rid" "$SNAPSHOT_STATUS" "$SNAPSHOT_CONCLUSION"
        return $?
    fi
    # 与 wait_run 同一 jq 形状（#192 审查：单次查询、同一惯例；jobs 详情只在失败时再拉）。
    raw="$("$GH_BIN" run view "$rid" --json status,conclusion \
        --jq '[.status, (.conclusion // "")] | @tsv' 2>/dev/null)" || rc=$?
    if [ "$rc" -ne 0 ] || [ -z "$raw" ]; then
        echo "wait-ci: cannot read run $rid (exit $rc)" >&2
        return 2
    fi
    IFS=$'\t' read -r status conclusion <<<"$raw"
    run_verdict "$rid" "$status" "$conclusion"
}

# --status --new-run：只认目标 head commit 的 run。没有就明确报 2（不猜上一个 commit
# 的旧 run——那正是 #618 要解决的误判）。
status_head_run() {
    local sha rid listing
    sha="$(resolve_head_sha)"
    if [ -z "$sha" ]; then
        echo "wait-ci: cannot resolve the head commit of $MODE $TARGET" >&2
        return 2
    fi
    listing="$("$GH_BIN" run list --commit "$sha" --workflow "$CI_WORKFLOW" --limit 10 \
        --json databaseId,event --jq '.[] | [.databaseId, (.event // "-")] | @tsv' 2>/dev/null || true)"
    rid="$(first_verification_run_id <<<"$listing")"
    if [ -z "$rid" ]; then
        echo "wait-ci: no run for head $sha yet (only push/pull_request verification runs count; schedule/workflow_dispatch are ignored; use wait mode to wait for it)"
        return 2
    fi
    status_run "$rid"
}

status_once() {
    case "$MODE" in
        run)
            status_run "${TARGET##*/}"
            return $?
            ;;
        sha)
            local full_sha rid listing
            # 与 wait_sha 同一口径（resolve_sha_target，#1153）：本地可解析走本地；本地没有
            # 的完整 40-hex 按 GitHub 侧解析；短 sha 本地无仍报错。
            if ! full_sha="$(resolve_sha_target "$TARGET")"; then
                echo "wait-ci: cannot resolve commit: $TARGET" >&2
                sha_resolve_hint
                return 2
            fi
            listing="$("$GH_BIN" run list --commit "$full_sha" --workflow "$CI_WORKFLOW" --limit 10 \
                --json databaseId,event --jq '.[] | [.databaseId, (.event // "-")] | @tsv' 2>/dev/null || true)"
            rid="$(first_verification_run_id <<<"$listing")"
            if [ -z "$rid" ]; then
                echo "wait-ci: no verification run (push/pull_request) found for sha $TARGET; schedule/workflow_dispatch cache-warm runs are ignored"
                return 2
            fi
            status_run "$rid"
            return $?
            ;;
        branch)
            if [ "$NEW_RUN" -eq 1 ]; then
                status_head_run
                return $?
            fi
            local rid listing
            listing="$("$GH_BIN" run list --branch "$TARGET" --workflow "$CI_WORKFLOW" --limit 20 \
                --json databaseId,event --jq '.[] | [.databaseId, (.event // "-")] | @tsv' 2>/dev/null || true)"
            rid="$(first_verification_run_id <<<"$listing")"
            if [ -z "$rid" ]; then
                echo "wait-ci: no verification run (push/pull_request) found for branch $TARGET; schedule/workflow_dispatch cache-warm runs are ignored"
                return 2
            fi
            status_run "$rid"
            return $?
            ;;
        pr)
            if [ "$NEW_RUN" -eq 1 ]; then
                status_head_run
                return $?
            fi
            local rc out buckets
            fetch_pr_checks "$TARGET"
            rc="$PR_CHECKS_RC"
            out="$PR_CHECKS_OUT"
            if [ -z "$out" ]; then
                if [ "$rc" -ne 0 ] && [ "$rc" -ne 8 ]; then
                    echo "wait-ci: gh pr checks failed (exit $rc)" >&2
                    return 2
                fi
                echo "wait-ci: no checks found for PR #$TARGET (not pushed/opened yet?)"
                return 2
            fi
            # --jobs：按 check 的 link 反解 run id（去重）后逐 run 打 job 明细。
            # 一个 PR 通常有 ci.yml + 若干 workflow run（PR body / docs），全部列出来。
            if [ "$JOBS" -eq 1 ]; then
                while IFS= read -r rid; do
                    [ -n "$rid" ] || continue
                    print_job_snapshot "$rid" || echo "wait-ci: cannot read run $rid ($SNAPSHOT_LAST_ERROR)" >&2
                done < <(printf '%s\n' "$out" | cut -f3 | run_ids_from_links all)
            fi
            buckets="$(printf '%s\n' "$out" | cut -f2 | sort -u)"
            if printf '%s\n' "$buckets" | grep -qx "fail"; then
                echo "wait-ci: PR #$TARGET checks FAILED"
                printf '%s\n' "$out" | awk -F'\t' '$2=="fail" {print "FAILED: "$1" | "$3}'
                print_ci_log_hint "$(printf '%s\n' "$out" | awk -F'\t' '$2=="fail" {print $3}' | run_ids_from_links)"
                return 1
            fi
            # cancel = 同分支新 push 取代了旧 run（wait_pr 默认也继续等新 check），
            # 因此算「仍在跑」而不是绿；--fail-on-cancel 时与前台一致算红。
            # skipping（如 cache warm）忽略。
            if [ "$FAIL_ON_CANCEL" -eq 1 ] && printf '%s\n' "$buckets" | grep -qx "cancel"; then
                echo "wait-ci: PR #$TARGET checks FAILED (cancelled, --fail-on-cancel)"
                printf '%s\n' "$out" | awk -F'\t' '$2=="cancel" {print "FAILED: "$1" | "$3}'
                print_ci_log_hint "$(printf '%s\n' "$out" | awk -F'\t' '$2=="cancel" {print $3}' | run_ids_from_links)"
                return 1
            fi
            if printf '%s\n' "$buckets" | grep -qx "pending" ||
                printf '%s\n' "$buckets" | grep -qx "cancel"; then
                echo "wait-ci: PR #$TARGET checks still running"
                return 3
            fi
            echo "wait-ci: PR #$TARGET checks all pass"
            return 0
            ;;
    esac
    return 2
}

# --evidence / --rerun-job（#710）在 --status / --rerun-failed 之前分流：三者互斥，
# 组合校验已在上方拒绝混合用法。
if [ "$EVIDENCE" = "1" ]; then
    evidence_main
    exit $?
fi

if [ -n "$RERUN_JOB" ]; then
    rerun_job
    exit $?
fi

if [ "$STATUS" = "1" ]; then
    if [ -z "$MODE" ]; then
        echo "error: --status needs a target (e.g. --status --pr <n>)" >&2
        exit 2
    fi
    status_once
    status_rc=$?
    # --status --pr 附加一行 PR 合并态（#633 C3 B 项）：agent 不必再裸 `gh pr view` 轮询。
    # 合并态只是附加信息，**不改变上面的退出码**（0 绿 / 1 红 / 2 错误 / 3 仍在跑）；
    # 取数失败在 print_pr_merge_state 里降级成 merge_state=unknown。
    if [ "$MODE" = "pr" ]; then
        print_pr_merge_state "$TARGET"
    fi
    exit "$status_rc"
fi

if [ "$RERUN_FAILED" = "1" ]; then
    rerun_failed
    exit $?
fi

case "$MODE" in
    pr)
        if [ "$NEW_RUN" -eq 1 ]; then wait_new_run; else wait_pr "$TARGET"; fi
        ;;
    run)
        case "${TARGET##*/}" in
            ''|*[!0-9]*) echo "error: not a run id or run url: $TARGET" >&2; exit 2 ;;
        esac
        wait_run "${TARGET##*/}"
        ;;
    sha) wait_sha "$TARGET" ;;
    branch)
        if [ "$NEW_RUN" -eq 1 ]; then wait_new_run; else wait_branch "$TARGET"; fi
        ;;
esac
