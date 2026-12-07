#!/usr/bin/env bash
# wait-ci.sh — 静默等待 GitHub CI，只在状态变化时输出（**等 CI 的唯一入口**，#618）
#
# 避免 gh run watch 每次刷新把整棵 job 树刷进上下文；失败时只打印失败项和链接。
# **本仓 CI 的触发条件**：ci.yml 只在 `pull_request` 与 push 到 `main` 时运行；
# feature 分支只 push 不开 PR 时**永远不会有 run**——`--sha` 会在 180s 内报错退出，
# 而不是像以前那样空等到 60 分钟总超时。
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
#   ./scripts/wait-ci.sh --pr <n> --no-await-merge
#                                             # 退回旧行为：CI 绿即 exit 0，不查合并态
#                                             # （等价 WAIT_CI_AWAIT_MERGE=0；只想确认 CI 绿、
#                                             # PR 之后手工处理时用）
#   ./scripts/wait-ci.sh --sha <commit-sha>   # 等该 commit 的 ci.yml run（无 run 时 ~180s 失败）
#   ./scripts/wait-ci.sh --run <run-id|url>   # 等指定 run（唯一允许等非 ci.yml workflow 的入口）
#   ./scripts/wait-ci.sh --branch <branch>    # 等该分支的 ci.yml run（main 合并后用）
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
#                                             # 等该 PR 的 run 结束后只重跑失败 job，
#                                             # 然后再等绿色（见下方「为什么需要」）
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

# ---- 自测（--selftest）：假 gh + 假 git，不联网、不碰工作区（#618）-----------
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
for a in "$@"; do
    case "$a" in
        *"\"RUN\""*) is_snapshot=1 ;;
    esac
done
# 取 --json 的值（`gh ... --json a,b` ）。pr view 有两类查询形态：合并态（state/
# mergeStateStatus/autoMergeRequest/mergedAt）与 head sha（headRefOid），必须分流，
# 否则合并态查询会拿到一个裸 sha（#633 C3 夹具）。
prev=""
for a in "$@"; do
    case "$prev" in
        --json) json_fields="$a" ;;
    esac
    prev="$a"
done
case ",$json_fields," in
    *",autoMergeRequest,"*|*",mergeStateStatus,"*) pr_view_merge=1 ;;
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
                printf '%s\n' "$FAKE_GH_MERGE_ERR" >&2
                exit 1
            fi
            if [ -d "${FAKE_GH_SEQ_DIR:?}/prview_merge" ]; then
                seq_get prview_merge
            else
                printf '%s\t%s\t%s\t%s\n' \
                    "${FAKE_GH_PR_STATE:-MERGED}" \
                    "${FAKE_GH_PR_ARMED:-yes}" \
                    "${FAKE_GH_PR_MERGE_STATUS:-CLEAN}" \
                    "${FAKE_GH_PR_MERGED_AT:--}"
            fi
        else
            printf "%s\n" "${FAKE_GH_PR_HEAD:-0123456789abcdef}"
        fi
        ;;
    pr/merge) printf "%s\n" "${FAKE_GH_MERGE_OUT:-auto-merge enabled}"; exit "${FAKE_GH_MERGE_RC:-0}" ;;
    pr/list) seq_get prlist ;;
    run/list) seq_get runlist ;;
    run/view)
        if [ "$is_snapshot" -eq 1 ]; then
            if [ -n "${FAKE_GH_RUNVIEW_ERR:-}" ]; then
                printf '%s\n' "$FAKE_GH_RUNVIEW_ERR" >&2
                exit 1
            fi
            seq_get runview_snapshot
        else
            seq_get runview
        fi
        ;;
    run/rerun) printf "rerun queued\n" ;;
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
    *"rev-parse --verify --quiet"*) printf "%s\n" "${FAKE_GIT_RESOLVE_SHA:-deadbeef}" ;;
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
    chmod +x "$tmp/bin/gh" "$tmp/bin/git"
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
            # 的用例真的挂 3 分钟（#633 C3）。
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
    _want_call() {
        grep -q -- "$1" "$tmp/gh-calls" 2>/dev/null || _fail "fake gh call missing: $1"
    }
    _want_no_call() {
        if [ -f "$tmp/gh-calls" ] && grep -q -- "$1" "$tmp/gh-calls"; then
            _fail "fake gh must not be called with: $1"
        fi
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
    printf '999\n' >"$tmp/rid999"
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
    printf '777\n' >"$tmp/rid777"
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
    printf '778\n' >"$tmp/rid778"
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
    # _wrun 压到 SELFTEST_MERGE_INTERVAL=1s，所以以下用例都在秒级完成。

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
    _begin "PR merge: wait respects the total timeout"
    _resp prchecks 001 <<'EOF'
CI gate (required)	pass	https://github.com/o/r/actions/runs/555/job/1
EOF
    _resp prview_merge 001 <<'EOF'
OPEN	yes	CLEAN	-
EOF
    SELFTEST_TIMEOUT=1 SELFTEST_MERGE_INTERVAL=1 _wrun --pr 632
    _want_rc 2
    _want_err "timeout after"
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
        -*) echo "error: unknown option: $1" >&2; usage >&2; exit 2 ;;
        *)
            if [ -z "$MODE" ]; then
                MODE=pr
                TARGET="$1"
                shift
            else
                echo "error: unexpected argument: $1" >&2
                usage >&2
                exit 2
            fi
            ;;
    esac
done

# --selftest 不联网、不需要 gh：在目标/超时校验之前返回，供 preflight / CI 调用
if [ "$SELFTEST" -eq 1 ]; then
    selftest_wait_ci
    rc=$?
    [ "$rc" -eq 0 ] && printf 'selftest: wait-ci status --jobs + new-run ok\n'
    exit "$rc"
fi

if [ -z "$MODE" ]; then
    usage >&2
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

wait_sha() {
    local sha="$1"
    local full_sha
    full_sha="$(git -C "$ROOT" rev-parse --verify --quiet "${sha}^{commit}" 2>/dev/null || true)"
    if [ -z "$full_sha" ]; then
        echo "error: cannot resolve commit: $sha" >&2
        exit 2
    fi
    wait_run_for_sha "$full_sha"
}

# 等某个**完整 commit sha** 的 run 出现并出结论（wait_sha / --new-run 共用）。
wait_run_for_sha() {
    local full_sha="$1"
    local announced=0 waited=0
    while :; do
        local rid=""
        rid="$("$GH_BIN" run list --commit "$full_sha" --workflow "$CI_WORKFLOW" --limit 10 \
            --json databaseId,headSha --jq '.[0].databaseId // empty' 2>/dev/null || true)"
        if [ -n "$rid" ]; then
            echo "wait-ci: found run $rid for $full_sha"
            wait_run "$rid"
            return
        fi
        if [ "$announced" -eq 0 ]; then
            echo "wait-ci: no run for $full_sha yet; waiting up to ${APPEAR_TIMEOUT}s for one to appear..." >&2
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
#   --sha    → 本身已精确，--new-run 为 no-op
resolve_head_sha() {
    local sha current
    case "$MODE" in
        sha) git -C "$ROOT" rev-parse --verify --quiet "${TARGET}^{commit}" 2>/dev/null || true ;;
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
        local rid=""
        # 优先取仍在跑的 run（被取代的旧 run 用 cancelled 表示），没有则取最新一个。
        rid="$("$GH_BIN" run list --branch "$branch" --workflow "$CI_WORKFLOW" --limit 20 \
            --json databaseId,status \
            --jq '([.[] | select(.status != "completed")][0].databaseId) // (.[0].databaseId) // empty' 2>/dev/null || true)"
        if [ -n "$rid" ]; then
            echo "wait-ci: found run $rid for branch $branch"
            wait_run "$rid"
            return
        fi
        if [ "$announced" -eq 0 ]; then
            echo "wait-ci: no run for branch $branch yet; waiting up to ${APPEAR_TIMEOUT}s for one to appear..." >&2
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
# 解析 target 对应的 run id。
#
# **必须挑「失败的那个 run」，不是最新的那个**：`--rerun-failed` 的语义是「把刚才红掉的那轮
# 重跑」，而 `run list` 的 `.[0]` 是**最新** run——它可能已经是被新 push 取代的那轮、也可能
# 全绿（此时重跑毫无意义，只会报 "nothing to rerun"）。因此按 head sha / branch 取 run 时
# 一律筛出 `conclusion` 是失败类的那个；没有失败 run 就输出空串，让调用方报错而不是瞎重跑。
#
# 失败类的口径与 `print_failed_jobs` 一致：failure / cancelled / timed_out。

resolve_run_id() {
    local mode="$1" target="$2" rid="" full_sha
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
            full_sha="$(git -C "$ROOT" rev-parse --verify --quiet "${target}^{commit}" 2>/dev/null || true)"
            [ -n "$full_sha" ] || return 0
            _newest_failed_run --commit "$full_sha"
            ;;
        branch)
            _newest_failed_run --branch "$target"
            ;;
    esac
}

# 在给定筛选条件下找出**最新的失败 run**；没有则输出空串。
# 同样只认 ci.yml（#618 审查）：同一 commit 的 Docs run 可能失败/更新，混进来会导致
# `--rerun-failed` 重跑错 workflow、或等到错 run 上给出错误结论。
_newest_failed_run() {
    "$GH_BIN" run list "$@" --workflow "$CI_WORKFLOW" --limit 20 \
        --json databaseId,conclusion,status \
        --jq "[.[] | select((.conclusion // \"\") as \$c | \$c == \"failure\" or \$c == \"cancelled\" or \$c == \"timed_out\")] | .[0].databaseId // empty" \
        2>/dev/null || true
}

rerun_failed() {
    local rid
    rid="$(resolve_run_id "$MODE" "$TARGET" | head -1)"
    if [ -z "$rid" ]; then
        echo "wait-ci: cannot resolve a run for $MODE $TARGET" >&2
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
    return "$rerun_rc"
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
    local sha rid
    sha="$(resolve_head_sha)"
    if [ -z "$sha" ]; then
        echo "wait-ci: cannot resolve the head commit of $MODE $TARGET" >&2
        return 2
    fi
    rid="$("$GH_BIN" run list --commit "$sha" --workflow "$CI_WORKFLOW" --limit 10 \
        --json databaseId --jq '.[0].databaseId // empty' 2>/dev/null || true)"
    if [ -z "$rid" ]; then
        echo "wait-ci: no run for head $sha yet (Actions has not created it; use wait mode to wait for it)"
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
            local full_sha rid
            # 与 wait_sha 一致：短 sha 先解析成完整 commit，否则 gh 返回空。
            full_sha="$(git -C "$ROOT" rev-parse --verify --quiet "${TARGET}^{commit}" 2>/dev/null || true)"
            if [ -z "$full_sha" ]; then
                echo "wait-ci: cannot resolve commit: $TARGET" >&2
                return 2
            fi
            rid="$("$GH_BIN" run list --commit "$full_sha" --workflow "$CI_WORKFLOW" --limit 10 \
                --json databaseId --jq '.[0].databaseId // empty' 2>/dev/null || true)"
            if [ -z "$rid" ]; then
                echo "wait-ci: no run found for sha $TARGET"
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
            local rid
            rid="$("$GH_BIN" run list --branch "$TARGET" --workflow "$CI_WORKFLOW" --limit 1 \
                --json databaseId --jq '.[0].databaseId // empty' 2>/dev/null || true)"
            if [ -z "$rid" ]; then
                echo "wait-ci: no run found for branch $TARGET"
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
