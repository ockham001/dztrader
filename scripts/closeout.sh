#!/usr/bin/env bash
# closeout.sh — 收尾唯一入口：票级台账 → 合并授权 → 验证标记 → push → PR → auto-merge（#617）
#
# 为什么需要（#574–#588 复盘，#617）：收尾动作没有唯一入口。规则与脚本（check_ledger /
# push-ticket / pr-create / auto-merge）都在，但它们没有串成一条默认拒绝的路径：13 张实现票
# 11 张缺拍板记录 → 收尾只能提问（夜间四票 ask 合计 45.7ks = 74% 墙钟）；14 票里只有 1 次
# `gh pr merge --auto`；9 次裸 `gh pr create`；review marker 手工写、冻结时机不一致。
#
# 串行步骤（任一步失败立即中止，后续不执行；失败项给补救文案）：
#   [1/6] 票级台账：python3 scripts/check_ledger.py --issue <n> --strict --closing
#         （R4 拍板记录三态 + R6 未勾 AC + 收尾期悬空承诺预检（#1054）：活跃文档仍以
#          承诺语气指向本票即拒绝——与全仓台账共用 PROMISE_RES；不加 --closing 的
#          `--issue <n>` 开工检查不变）
#   [2/6] 合并授权：python3 scripts/check_ledger.py --issue <n> --authorization
#         → auto / manual / not_required。not_required（spec 母票的「不需要」，无 PR 落地）
#         显式拒绝且绝不 arm；无法识别即拒绝（补救：写 `- **合并授权**：auto|manual`；
#         spec 母票写 `- **合并授权**：不需要（母票无 PR，不以合并落地）`）
#   [3/6] 前置：当前分支必须匹配 `<type>/issue-<n>-<slug>`；工作区必须干净（--dry-run 只提示）；
#         PR 标题/正文守卫先跑（失败时不 push）；标题按**squash 形态**校验（标题 +
#         ` (#<PR>)` ≤72，见下）；查已有 PR（可重入，复用路径同样校验标题）
#   [4/6] 验证标记：`--review-axes a,b` → 在最终 HEAD 写标记（脚本统一写，冻结时机一致）；
#         不给该参数 → 要求双轴标记已在 HEAD（review_marker.py --strict --expect-axis）
#   [5/6] push：scripts/push-ticket.sh <n> -u origin <branch>（scope + 双轴标记 + md-lock + push）
#   [6/6] PR + 合并：已有 PR → 复用编号；否则 scripts/pr-create.sh（标题/正文守卫）
#         → 授权 auto 且未 --no-merge → `gh pr merge <pr> --auto --squash`；manual / --no-merge
#         只建 PR、不 arm，打印 PR 链接与下一步
#
# 用法:
#   ./scripts/closeout.sh 617 --pr-body-file .cache/pr-617.md
#   ./scripts/closeout.sh 617 --review-axes standards,spec --pr-body-file .cache/pr-617.md \
#       --close-comment-file .cache/close-617.md
#   ./scripts/closeout.sh 617 --dry-run --pr-body-file .cache/pr-617.md   # 只打印动作
#   ./scripts/closeout.sh 617 --no-merge --pr-body-file .cache/pr-617.md # 只到 PR
#   ./scripts/closeout.sh --selftest                                      # 临时仓库 + 假 gh/git
#
# 可选参数:
#   --title <text>              PR 标题（默认由 issue 标题派生，三种形态：`<type>(#<n>): <subject>`、
#                               `<type>: <subject>`、`<type>(<scope>): <subject>`（scope 不以 `#` 开头；
#                               丢弃 scope，类型取标题第一段）；无法派生时拒绝并打印候选，要求显式传
#                               --title。有效上限 = 72 − len(" (#<PR>)")：3 位号 = 65、4 位号 = 64，#881）
#   --pr-body-file <path>       PR 正文（建新 PR 时必填；已有 PR 可省略）
#   --close-comment-file <path> 关闭评论草稿（只在输出里给出路径，不读内容）
#   --base <ref>                PR base（默认 main）
#   --head <branch>             被推分支（默认当前分支；必须与当前分支一致）
#   --review-axes <a,b>         断言「这些轴的只读验证在最终 HEAD 已收敛」，并在 HEAD 写标记
#   --no-merge                  只建 PR，不 arm auto-merge
#   --dry-run                   打印将执行的动作；只跑只读检查，不写标记、不 push、不建 PR、不 arm
#
# 可重入：台账/授权/标记每次重查；分支已推且无新 commit → 跳过 push；已有 PR → 复用编号；
# 复用前按 gh 上的实际标题重做 squash 校验；auto-merge 已 arm → 跳过。失败步骤单独重跑即可。
#
# 环境变量: GH（默认 gh；selftest 用假 gh）、PYTHON、GH_REPO（透传给 gh，一般不设）。
#
# 退出码: 0=完成（PR 已建/复用；授权 auto 且未 --no-merge 时已 arm）；
#         1=台账 / 授权 / 验证标记 / PR 守卫 / squash 标题拒绝（未 push 或未建 PR）；
#         2=参数或环境错误（缺依赖 / 分支不匹配 / 缺 PR 正文 / 脏工作区 / gh 查询失败）；
#         3=push 被 push-ticket 拒绝（scope / 标记 / md-lock）或 auto-merge 未启用（PR 未创建）；
#         4=PR 已创建但未 arm（arm 失败 / squash 标题超长，PR 有效；按提示补救后重跑）；
#         其余=子命令原样退出码
#
# #881（squash 标题）：GitHub squash 合并把 PR 标题写成 `<标题> (#<PR 号>)`，后缀 7–8 字符
# 是追加的。只按标题 ≤72 校验会让 PR 侧全绿、合并后 main 红（#837 / #874 两次实测）。
# 本脚本在 arm **之前**对 compose 后的 subject 再校验一次；新建 PR 时用「预计 PR 号」
# （已知最大 PR 号 + 1）预检，pr-create.sh 建完 PR 后再用**实际**编号复核一次。

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SCRIPT="$ROOT/scripts/closeout.sh"
LEDGER_CHECK="$ROOT/scripts/check_ledger.py"
PUSH_TICKET="$ROOT/scripts/push-ticket.sh"
PR_CREATE="$ROOT/scripts/pr-create.sh"
REVIEW_MARKER="$ROOT/scripts/review_marker.py"
SUBJECT_CHECK="$ROOT/scripts/check_commit_subject.py"
BRANCH_CHECK="$ROOT/scripts/check_branch_name.py"
DEFAULT_AXES=(standards spec)

GH_BIN="${GH:-gh}"

usage() {
    sed -n '2,/^$/p' "$0"
}

die() {
    echo "error: $*" >&2
    exit 2
}

refuse() {
    # $1 = 步骤名，$2 = 补救文案（可选）；退出码固定 1（closeout 自己的拒绝面）
    local step="$1"
    shift
    echo "closeout: refused at $step" >&2
    local line
    for line in "$@"; do
        printf 'closeout:   %s\n' "$line" >&2
    done
    exit 1
}

resolve_python() {
    local py="${PYTHON:-}"
    if [ -z "$py" ]; then
        if command -v python3 >/dev/null 2>&1; then
            py=python3
        elif command -v python >/dev/null 2>&1; then
            py=python
        fi
    fi
    [ -n "$py" ] || die "no python interpreter found (python3/python)"
    printf '%s\n' "$py"
}

# PR 标题派生（#863 / #1403）：issue 标题 → PR 标题。三种形态，作用域一律换成本票号：
#   真实形态 `<type>(#<母票>): <主题>` → `<type>(#<本票>): <主题>`（本仓子票的实际形态）
#   旧形态   `<type>: <主题>`          → `<type>(#<本票>): <主题>`（与 #863 之前逐字节一致）
#   scope 形态 `<type>(<scope>): <主题>` → `<type>(#<本票>): <主题>`（#1403：丢弃组件 scope，
#             如 `fix(webui):` / `docs(agents):`；scope 不以 `#` 开头，类型仍取标题第一段）
# 类型只取标题里已有的第一段，**不按分支名猜**（`--title` 场景下分支名可能与票类型不同）；
# 类型是否在白名单里由 check_commit_subject.py 判（单一真相源，这里不复制一份白名单）。
# 三形态都不匹配时返回 1，由调用方打印候选并拒绝——**不再兜底拼 `chore(#N): <原标题>`**
# （那会产出 `chore(#N): feat(#M): ...` 双前缀，读者无法判断哪个类型是真的）。
_derive_pr_title() {
    local issue="$1" title="$2"
    if [[ "$title" =~ ^([a-z][a-z0-9_-]*)\(#[0-9]+\):\ (.+)$ ]]; then
        printf '%s(#%s): %s\n' "${BASH_REMATCH[1]}" "$issue" "${BASH_REMATCH[2]}"
        return 0
    fi
    if [[ "$title" =~ ^([a-z][a-z0-9_-]*):\ (.+)$ ]]; then
        printf '%s(#%s): %s\n' "${BASH_REMATCH[1]}" "$issue" "${BASH_REMATCH[2]}"
        return 0
    fi
    if [[ "$title" =~ ^([a-z][a-z0-9_-]*)\(([^()#][^()]*)\):\ (.+)$ ]]; then
        printf '%s(#%s): %s\n' "${BASH_REMATCH[1]}" "$issue" "${BASH_REMATCH[3]}"
        return 0
    fi
    return 1
}

# 派生失败时的候选（供 `--title` 直接复制）：宽松取「第一段类型 + 冒号后的主题」，取不到
# 就退回 `chore(#N): <标题>`——正是 #863 之前静默兜底的那个值，现在只作为**显式候选**打印，
# 不再被自动采用。
_candidate_pr_title() {
    local issue="$1" title="$2"
    if [[ "$title" =~ ^([a-z][a-z0-9_-]*)(\([^()]*\))?!?(:|：)[[:space:]]*(.+)$ ]]; then
        printf '%s(#%s): %s\n' "${BASH_REMATCH[1]}" "$issue" "${BASH_REMATCH[4]}"
    else
        printf 'chore(#%s): %s\n' "$issue" "$title"
    fi
}

# 「PR 标题 + GitHub squash 追加的 " (#<PR>)"」≤72（#881）：GitHub squash 合并把 main 的
# subject 写成 `<PR 标题> (#<PR 号>)`，后缀 7–8 字符是**追加**的。只按标题 ≤72 校验会出现
# 「PR 侧全绿 / 合并后 main 红」——#837 的 d0a0dc05 75 字符、#874 的 24c442b4 74 字符两次
# 红在 main 的 subject-length。所以 PR 标题的**有效**上限 = 72 − len(" (#<PR>)")
# （3 位号 = 65，4 位号 = 64）。超长返回 1，并把可直接复制的缩短标题放进 SQUASH_SUGGESTION；
# 实际长度 / 上限由 check_commit_subject.py 打到 stderr（与 main CI 同口径）。
_check_squash_title() { # <title> <pr-number>
    local title="$1" pr_number="$2" out
    out="$(mktemp)"
    if "$PY" "$SUBJECT_CHECK" --squash-pr "$pr_number" --subject "$title" >"$out"; then
        rm -f "$out"
        return 0
    fi
    SQUASH_SUGGESTION="$(sed -n 's/^squash-title-suggestion: //p' "$out")"
    rm -f "$out"
    return 1
}

# ---------------------------------------------------------------------------
# --selftest：临时 git 仓库 + 假 gh + 转发式假 git（只截获 push）。
# 覆盖 #617 AC：R4 缺失 / R6 未勾 → 不 push 不 merge；正常顺序 push → PR → auto-merge；
# --no-merge 与 manual 授权不 arm；--dry-run 不产生写操作；已有 PR 复用；--review-axes 写标记。
# ---------------------------------------------------------------------------

FAKE_GH_BODY='
{
    printf -- "--CALL--\n"
    printf "%s\n" "$@"
} >>"${FAKE_GH_CALLS:?}"
case "${1:-}/${2:-}" in
    issue/view)
        if printf "%s\n" "$@" | grep -qx -- "number,title,body,state,labels"; then
            cat "${FAKE_GH_ISSUE_JSON:?}"
        else
            printf "%s\n" "${FAKE_GH_ISSUE_TITLE:-chore: selftest issue}"
        fi
        ;;
    pr/list)
        case "$*" in
            *--head*) printf "%s\n" "${FAKE_GH_PR_NUMBER:-}" ;;
            *) printf "%s\n" "${FAKE_GH_LATEST_PR:-}" ;;
        esac
        ;;
    pr/view)
        case "$*" in
            *autoMergeRequest*) printf "%s\n" "${FAKE_GH_PR_ARMED:-false}" ;;
            *"json title"*) printf "%s\n" "${FAKE_GH_PR_TITLE:-}" ;;
            *) printf "%s\n" "https://example.invalid/pull/${FAKE_GH_PR_NUMBER:-1}" ;;
        esac
        ;;
    pr/create) echo "https://example.invalid/pull/${FAKE_GH_CREATED_PR:-${FAKE_GH_PR_NUMBER:-1}}" ;;
    pr/merge)
        if [ -n "${FAKE_GH_MERGE_RC:-}" ]; then exit "$FAKE_GH_MERGE_RC"; fi
        echo "auto-merge armed"
        ;;
    repo/view) printf "ockham001/dztrader\n" ;;
    api/*) printf "%s\n" "${FAKE_GH_ALLOW_AUTO_MERGE:-true}" ;;
    run/list) : ;;
esac
exit "${FAKE_GH_RC:-0}"
'

run_selftest() {
    local fails=0
    local tmp real_git
    real_git="$(command -v git)" || {
        echo "selftest: git not found" >&2
        return 2
    }
    command -v "$(resolve_python)" >/dev/null 2>&1 || {
        echo "selftest: python not found" >&2
        return 2
    }
    tmp="$(mktemp -d)"
    # shellcheck disable=SC2064
    trap "rm -rf '$tmp'" RETURN

    local bin="$tmp/bin" repo="$tmp/repo" fake="$tmp/fake"
    mkdir -p "$bin" "$repo/scripts" "$fake"
    cat >"$bin/git" <<'FAKE_GIT'
#!/usr/bin/env bash
# 只截获 push（记录 argv 后按 DZ_FAKE_PUSH_RC 退出），其余子命令转发给真 git。
if [ "${1:-}" = "push" ]; then
    printf '%s\n' "$@" >"${DZ_FAKE_DIR:?}/push.log"
    exit "${DZ_FAKE_PUSH_RC:-0}"
fi
exec "${DZ_REAL_GIT:?}" "$@"
FAKE_GIT
    printf '#!/usr/bin/env bash\n%b' "$FAKE_GH_BODY" >"$bin/gh"
    chmod +x "$bin/git" "$bin/gh"

    # 脚本副本：closeout 以自身路径推导 ROOT，所以整套依赖都要在临时仓库里。
    local dep
    for dep in closeout.sh check_ledger.py push-ticket.sh check-push-scope.sh \
        review_marker.py md_lock_marker.py pr-create.sh check_commit_subject.py \
        check_branch_name.py; do
        cp "$ROOT/scripts/$dep" "$repo/scripts/$dep"
    done
    chmod +x "$repo/scripts/"*.sh

    _se_git() {
        "$real_git" -c user.name=closeout-selftest \
            -c user.email=selftest@example.invalid -c commit.gpgsign=false "$@"
    }

    (
        cd "$repo" || exit 1
        printf '.cache/\n' >.gitignore
        printf 'selftest\n' >README.md
        _se_git init -q -b chore/issue-999-selftest
        _se_git add -A
        _se_git commit -q -m "chore(#999): selftest baseline"
        _se_git update-ref refs/remotes/origin/main HEAD
        printf 'head\n' >>README.md
        _se_git add README.md
        _se_git commit -q -m "chore(#999): selftest head"
    ) >/dev/null 2>&1 || {
        echo "selftest: cannot prepare temp repo" >&2
        return 2
    }
    local head_sha
    head_sha="$(cd "$repo" && "$real_git" rev-parse HEAD)"
    printf 'Part of #999\n\n正文里没有 closing keyword。\n' >"$tmp/pr-body.md"
    printf '关闭评论草稿\n' >"$tmp/close.md"

    # issue 夹具：auto / manual / 缺拍板记录 / AC 未勾 / spec 母票 not_required。
    printf '%s' '{"number":999,"title":"chore: selftest issue","state":"OPEN",
        "body":"## 验收标准\n\n- [x] 第一条\n\n## 拍板记录\n\n- **合并授权**：auto\n",
        "labels":[{"name":"ready-for-agent"}]}' >"$tmp/issue-auto.json"
    printf '%s' '{"number":999,"title":"chore: selftest issue","state":"OPEN",
        "body":"## 验收标准\n\n- [x] 第一条\n\n## 拍板记录\n\n- **合并授权**：manual\n",
        "labels":[{"name":"ready-for-agent"}]}' >"$tmp/issue-manual.json"
    printf '%s' '{"number":999,"title":"chore: selftest issue","state":"OPEN",
        "body":"## 验收标准\n\n- [x] 第一条\n\n## 拍板记录\n\n- **合并授权**：不需要（母票无 PR，不以合并落地）\n",
        "labels":[{"name":"ready-for-agent"}]}' >"$tmp/issue-not-required.json"
    printf '%s' '{"number":999,"title":"chore: selftest issue","state":"OPEN",
        "body":"## 验收标准\n\n- [x] 第一条\n","labels":[{"name":"ready-for-agent"}]}' \
        >"$tmp/issue-no-ledger.json"
    printf '%s' '{"number":999,"title":"chore: selftest issue","state":"OPEN",
        "body":"## 验收标准\n\n- [ ] 没勾的一条\n\n## 拍板记录\n\n- **合并授权**：auto\n",
        "labels":[{"name":"ready-for-agent"}]}' >"$tmp/issue-unticked.json"

    _se_clear() {
        rm -f "$fake/push.log" "$fake/gh-calls"
    }
    _se_clear_markers() {
        rm -f "$repo"/.cache/review/999-*.done
    }
    _se_write_markers() {
        mkdir -p "$repo/.cache/review"
        local axis
        for axis in standards spec; do
            printf '%s\n' "$head_sha" >"$repo/.cache/review/999-$axis.done"
        done
    }
    _se_calls() {
        [ -f "$fake/gh-calls" ] && cat "$fake/gh-calls"
    }
    # 假 gh 记录里 `pr create` 的 `--title` 值（用例开头 _se_clear 清日志，每个用例最多建
    # 一个 PR）。#863：旧 selftest 只数 create/merge 是否发生，从不校验标题**内容**，这正是
    # 标题派生缺陷能活到 main 上的直接原因。
    _se_created_title() {
        [ -f "$fake/gh-calls" ] || return 0
        awk 'prev == "--title" { print; exit } { prev = $0 }' "$fake/gh-calls"
    }
    _se_assert_title() { # <用例标签> <期望标题>
        local got
        got="$(_se_created_title)"
        if [ "$got" = "$2" ]; then
            echo "selftest ok [$1]"
        else
            echo "selftest FAIL [$1]: --title=$got (want $2)" >&2
            fails=$((fails + 1))
        fi
    }

    # 全局夹具开关（每个用例前重设）
    SE_ISSUE_JSON="issue-auto.json"
    SE_PR_NUMBER=""
    SE_PR_ARMED="false"
    SE_PR_TITLE="chore(#999): selftest issue"
    SE_LATEST_PR=""
    SE_CREATED_PR=""
    SE_ALLOW_AUTO_MERGE="true"
    SE_FAKE_GH_MERGE_RC=""
    SE_ISSUE_TITLE="" # 空 = 默认 `chore: selftest issue`（旧形态，三种可派生形态之一）

    _se_run() {
        _se_clear
        (
            cd "$repo" || exit 1
            export PATH="$bin:$PATH"
            export DZ_FAKE_DIR="$fake" DZ_REAL_GIT="$real_git"
            export FAKE_GH_CALLS="$fake/gh-calls"
            export GH="$bin/gh"
            export FAKE_GH_ISSUE_JSON="$tmp/$SE_ISSUE_JSON"
            export FAKE_GH_ISSUE_TITLE="${SE_ISSUE_TITLE:-chore: selftest issue}"
            unset FAKE_GH_PR_NUMBER FAKE_GH_PR_ARMED FAKE_GH_ALLOW_AUTO_MERGE FAKE_GH_RC \
                FAKE_GH_PR_TITLE FAKE_GH_LATEST_PR FAKE_GH_CREATED_PR
            [ -n "$SE_PR_NUMBER" ] && export FAKE_GH_PR_NUMBER="$SE_PR_NUMBER"
            export FAKE_GH_PR_TITLE="$SE_PR_TITLE"
            [ -n "$SE_LATEST_PR" ] && export FAKE_GH_LATEST_PR="$SE_LATEST_PR"
            [ -n "$SE_CREATED_PR" ] && export FAKE_GH_CREATED_PR="$SE_CREATED_PR"
            [ -n "$SE_PR_ARMED" ] && export FAKE_GH_PR_ARMED="$SE_PR_ARMED"
            [ -n "$SE_ALLOW_AUTO_MERGE" ] && export FAKE_GH_ALLOW_AUTO_MERGE="$SE_ALLOW_AUTO_MERGE"
            [ -n "$SE_FAKE_GH_MERGE_RC" ] && export FAKE_GH_MERGE_RC="$SE_FAKE_GH_MERGE_RC"
            bash "$repo/scripts/closeout.sh" "$@"
        ) >"$tmp/out" 2>"$tmp/err"
    }

    # <名称> <期望 rc> <期望 push 0|1> <期望 pr create 0|1> <期望 pr merge 0|1> <参数...>
    _se_case() {
        local name="$1" want_rc="$2" want_push="$3" want_create="$4" want_merge="$5"
        shift 5
        _se_run "$@"
        local rc=$? got_push=0 got_create=0 got_merge=0
        [ -f "$fake/push.log" ] && got_push=1
        if _se_calls | grep -qx -- "create"; then got_create=1; fi
        if _se_calls | grep -qx -- "merge"; then got_merge=1; fi
        local bad=0
        [ "$rc" -eq "$want_rc" ] || bad=1
        [ "$got_push" -eq "$want_push" ] || bad=1
        [ "$got_create" -eq "$want_create" ] || bad=1
        [ "$got_merge" -eq "$want_merge" ] || bad=1
        if [ "$bad" -ne 0 ]; then
            echo "selftest FAIL [$name]: rc=$rc(want $want_rc) push=$got_push(want $want_push) create=$got_create(want $want_create) merge=$got_merge(want $want_merge)" >&2
            printf '  stderr(tail)=%s\n' "$(tail -20 "$tmp/err" 2>/dev/null)" >&2
            fails=$((fails + 1))
            return
        fi
        echo "selftest ok [$name]"
    }

    local PR_ARGS=(999 --pr-body-file "$tmp/pr-body.md" --close-comment-file "$tmp/close.md")

    # ---- 拒绝路径：R4/R6 失败不 push、不建 PR、不 merge（AC）--------------------
    SE_ISSUE_JSON="issue-no-ledger.json"
    _se_write_markers
    _se_case "R4 缺拍板记录（--dry-run）→ 拒绝" 1 0 0 0 --dry-run "${PR_ARGS[@]}"
    if grep -q "拍板记录" "$tmp/err"; then
        echo "selftest ok [R4 拒绝带补救文案]"
    else
        echo "selftest FAIL [R4 拒绝必须打印补救文案]" >&2
        fails=$((fails + 1))
    fi
    _se_case "R4 缺拍板记录（真实运行）→ 不 push" 1 0 0 0 "${PR_ARGS[@]}"

    SE_ISSUE_JSON="issue-unticked.json"
    _se_write_markers
    _se_case "R6 AC 未勾 → 不 push 不 merge" 1 0 0 0 "${PR_ARGS[@]}"

    # #1298：spec 母票的「不需要」解析为 not_required —— closeout 显式拒绝且绝不 arm。
    SE_ISSUE_JSON="issue-not-required.json"
    _se_write_markers
    _se_case "not_required 授权（spec 母票）→ 显式拒绝且绝不 arm" 1 0 0 0 "${PR_ARGS[@]}"
    if grep -q "not_required" "$tmp/err" && grep -q "spec 母票" "$tmp/err" &&
        grep -q "ticket-closeout" "$tmp/err"; then
        echo "selftest ok [not_required 拒绝文案给 spec 母票收口路径]"
    else
        echo "selftest FAIL [not_required 拒绝文案必须含 not_required / spec 母票 / ticket-closeout]" >&2
        fails=$((fails + 1))
    fi

    SE_ISSUE_JSON="issue-auto.json"
    _se_clear_markers
    _se_case "缺验证标记 → 不 push 不 merge" 1 0 0 0 "${PR_ARGS[@]}"

    # ---- 正常顺序：push → PR → auto-merge（AC）--------------------------------
    SE_ISSUE_JSON="issue-auto.json"
    _se_write_markers
    _se_case "完整票：push → PR → auto-merge" 0 1 1 1 "${PR_ARGS[@]}"
    local create_line merge_line
    create_line="$(_se_calls | grep -nx -- "create" | head -1 | cut -d: -f1)"
    merge_line="$(_se_calls | grep -nx -- "merge" | head -1 | cut -d: -f1)"
    if [ -f "$fake/push.log" ] && grep -qx -- "push" "$fake/push.log" &&
        grep -qx -- "-u" "$fake/push.log" &&
        grep -qx -- "origin" "$fake/push.log" &&
        grep -qx -- "chore/issue-999-selftest" "$fake/push.log"; then
        echo "selftest ok [push argv = -u origin <branch>]"
    else
        echo "selftest FAIL [push argv 未原样透传]" >&2
        fails=$((fails + 1))
    fi
    # #863：断言 `pr create` 的 `--title` **值**（默认 issue 标题是旧形态 → 派生值固定）。
    _se_assert_title "pr create --title 值 = chore(#999): selftest issue" \
        "chore(#999): selftest issue"
    if [ -n "$create_line" ] && [ -n "$merge_line" ] && [ "$create_line" -lt "$merge_line" ] &&
        _se_calls | grep -qx -- "--auto" && _se_calls | grep -qx -- "--squash"; then
        echo "selftest ok [create 先于 merge --auto --squash]"
    else
        echo "selftest FAIL [create/merge 顺序或参数不对]" >&2
        fails=$((fails + 1))
    fi
    # #633 C3：授权 auto 的票，next 文案要说明 wait-ci 默认等到合并（否则 agent 会以为
    # 「CI 绿」就等于这个 PR 已合并）。
    if grep -q "等 CI + 合并" "$tmp/out" && grep -q "默认等到 PR 真合并" "$tmp/out"; then
        echo "selftest ok [next 文案说明 wait-ci 默认等到合并]"
    else
        echo "selftest FAIL [next 文案必须说明 wait-ci 默认等到合并]" >&2
        fails=$((fails + 1))
    fi

    # ---- #863 / #1403：PR 标题派生的形态（真实 / 旧 / scope / 无法解析）-------
    SE_ISSUE_JSON="issue-auto.json"
    _se_write_markers
    # 真实形态。标题类型 refactor 与分支类型 chore 不同 → 类型取自标题，不按分支名猜。
    SE_ISSUE_TITLE="refactor(#842): 数据管理页骨架"
    _se_case "真实形态 issue 标题 → 派生 PR 标题" 0 1 1 1 "${PR_ARGS[@]}"
    _se_assert_title "真实形态派生 = refactor(#999): 数据管理页骨架" \
        "refactor(#999): 数据管理页骨架"

    _se_write_markers
    SE_ISSUE_TITLE="refactor: 纯旧形态"
    _se_case "旧形态 issue 标题 → 派生 PR 标题" 0 1 1 1 "${PR_ARGS[@]}"
    _se_assert_title "旧形态派生 = refactor(#999): 纯旧形态" "refactor(#999): 纯旧形态"

    # #1403：组件 scope 形态 `<type>(<scope>): <subject>` → `<type>(#本票): <subject>`，
    # 丢弃 scope（scope 不以 # 开头）；类型仍只取标题第一段，不按分支名猜。
    _se_write_markers
    SE_ISSUE_TITLE="fix(webui): 等待捕获超时空响应"
    _se_case "scope 形态 fix(webui) → 派生 PR 标题" 0 1 1 1 "${PR_ARGS[@]}"
    _se_assert_title "fix(webui) 派生 = fix(#999): 等待捕获超时空响应" \
        "fix(#999): 等待捕获超时空响应"

    _se_write_markers
    SE_ISSUE_TITLE="docs(agents): 编排口径"
    _se_case "scope 形态 docs(agents) → 派生 PR 标题" 0 1 1 1 "${PR_ARGS[@]}"
    _se_assert_title "docs(agents) 派生 = docs(#999): 编排口径" \
        "docs(#999): 编排口径"

    # 无法解析：不再静默兜底成 `chore(#N): <原标题>`，而是打印候选后拒绝（exit 1）、不 push。
    _se_write_markers
    SE_ISSUE_TITLE="自由文本标题（无类型前缀）"
    _se_case "无法解析的 issue 标题 → 拒绝且不 push 不建 PR" 1 0 0 0 "${PR_ARGS[@]}"
    if grep -q -- "--title" "$tmp/err" &&
        grep -q -- "chore(#999): 自由文本标题" "$tmp/err"; then
        echo "selftest ok [无法派生时打印候选标题并提示 --title]"
    else
        echo "selftest FAIL [无法派生时必须打印候选标题与 --title 提示]" >&2
        fails=$((fails + 1))
    fi
    # 候选的第二个分支：标题有类型段但形态不合规（scope 以 # 开头却不是纯票号）→ 拒绝，
    # 候选按第一段类型重组，锁住 `_candidate_pr_title` 的分组下标（BASH_REMATCH[4]）。
    _se_write_markers
    SE_ISSUE_TITLE="feat(#12x): 任意主题"
    _se_case "非法 scope feat(#12x) → 拒绝且候选按第一段重组" 1 0 0 0 "${PR_ARGS[@]}"
    if grep -q -- "候选：feat(#999): 任意主题" "$tmp/err"; then
        echo "selftest ok [无法派生时的候选按第一段类型重组]"
    else
        echo "selftest FAIL [候选未按第一段类型重组，期望 feat(#999): 任意主题]" >&2
        fails=$((fails + 1))
    fi
    # 显式 --title 仍然优先、不依赖派生结果（不回归）。
    _se_write_markers
    _se_case "显式 --title 优先于派生" 0 1 1 1 \
        --title "fix(#999): explicit title" "${PR_ARGS[@]}"
    _se_assert_title "显式 --title 原样透传" "fix(#999): explicit title"
    SE_ISSUE_TITLE=""

    # ---- --no-merge / manual 授权：只建 PR 不 arm（AC）------------------------
    SE_ISSUE_JSON="issue-auto.json"
    SE_PR_NUMBER=""
    _se_write_markers
    _se_case "--no-merge → 只建 PR" 0 1 1 0 --no-merge "${PR_ARGS[@]}"
    SE_ISSUE_JSON="issue-manual.json"
    _se_write_markers
    _se_case "manual 授权 → 只建 PR 不 arm" 0 1 1 0 "${PR_ARGS[@]}"
    # #633 C3：未 arm 的票等下去只会空等到 WAIT_CI_TIMEOUT，文案必须给逃生口。
    if grep -q -- "--no-await-merge" "$tmp/out"; then
        echo "selftest ok [manual 授权 next 文案给 --no-await-merge]"
    else
        echo "selftest FAIL [manual 授权 next 文案必须给 --no-await-merge]" >&2
        fails=$((fails + 1))
    fi

    # 新建 PR 但 arm 失败（pr-create exit 4）：PR 已创建、回显编号、不再重复 arm。
    SE_ISSUE_JSON="issue-auto.json"
    SE_FAKE_GH_MERGE_RC=1
    _se_write_markers
    _se_case "新建 PR arm 失败 → exit 4 且回显 PR" 4 1 1 1 "${PR_ARGS[@]}"
    SE_FAKE_GH_MERGE_RC=""
    if grep -q "已创建，但 arm" "$tmp/err" && grep -q "gh pr merge 1" "$tmp/err"; then
        echo "selftest ok [arm 失败的补救文案含 PR 号]"
    else
        echo "selftest FAIL [arm 失败必须回显已建 PR 号与手动 arm 命令]" >&2
        fails=$((fails + 1))
    fi

    # ---- --dry-run：打印动作但不产生写操作 -------------------------------------
    SE_ISSUE_JSON="issue-auto.json"
    _se_write_markers
    _se_case "--dry-run 完整票 → 不执行写操作" 0 0 0 0 --dry-run "${PR_ARGS[@]}"
    if grep -q "push-ticket.sh" "$tmp/out" && grep -q "pr-create.sh" "$tmp/out" &&
        grep -q "gh pr merge" "$tmp/out"; then
        echo "selftest ok [--dry-run 打印全部动作]"
    else
        echo "selftest FAIL [--dry-run 必须打印 push/PR/merge 计划]" >&2
        fails=$((fails + 1))
    fi
    # --dry-run 与 --no-merge 同用时不得再打印 arm 计划（否则与「NOT armed」自相矛盾）。
    SE_ISSUE_JSON="issue-auto.json"
    _se_write_markers
    _se_case "--dry-run --no-merge → 不打印 arm 计划" 0 0 0 0 --dry-run --no-merge "${PR_ARGS[@]}"
    if grep -q "gh pr merge" "$tmp/out"; then
        echo "selftest FAIL [--dry-run --no-merge 不得打印 gh pr merge 计划]" >&2
        fails=$((fails + 1))
    else
        echo "selftest ok [--dry-run --no-merge 不打印 arm 计划]"
    fi

    # ---- 可重入：已有 PR 复用编号 / 已 arm 跳过 --------------------------------
    SE_ISSUE_JSON="issue-auto.json"
    SE_PR_NUMBER="7"
    SE_PR_ARMED="false"
    _se_write_markers
    _se_case "已有 PR → 复用编号并 arm" 0 1 0 1 "${PR_ARGS[@]}"
    SE_PR_ARMED="true"
    _se_case "auto-merge 已 arm → 跳过" 0 1 0 0 "${PR_ARGS[@]}"
    # 复用 PR 时仓库未开 auto-merge → exit 3（PR 未创建路径的提示不同）。
    SE_PR_ARMED="false"
    SE_ALLOW_AUTO_MERGE="false"
    _se_case "复用 PR 且 allow_auto_merge=false → exit 3" 3 1 0 0 "${PR_ARGS[@]}"
    SE_ALLOW_AUTO_MERGE="true"
    SE_PR_NUMBER=""
    SE_PR_ARMED="false"

    # ---- #881：squash 标题（PR 标题 + GitHub 追加的 " (#<PR>)" ≤72）-------------
    # 复用已有 PR 的路径此前**完全不校验标题**——67 字符标题在 PR 侧全绿，squash 追加
    # " (#877)" 后 main 上 74 字符（#874 的 24c442b4 / run 49247865090 实测形态）。
    local TITLE_67 TITLE_65 TITLE_64 PAD
    TITLE_67="fix(#874): MSVC hazard lint 覆盖 C4834（EXPECT_THROW 丢弃 nodiscard 返回值）"
    PAD="$(printf 'x%.0s' $(seq 1 54))"
    TITLE_65="fix(#881): $PAD"
    PAD="$(printf 'x%.0s' $(seq 1 53))"
    TITLE_64="fix(#881): $PAD"

    SE_ISSUE_JSON="issue-auto.json"
    SE_PR_NUMBER="877"
    SE_PR_TITLE="$TITLE_67"
    SE_PR_ARMED="false"
    _se_write_markers
    _se_case "复用 PR #877 + 67 字符标题 → squash 74 → 拒绝（不 push 不 arm）" 1 0 0 0 "${PR_ARGS[@]}"
    if grep -q "74 chars (limit 72)" "$tmp/err" &&
        grep -q "gh pr edit 877 --title" "$tmp/err"; then
        echo "selftest ok [复用路径拒绝文案含实际长度/上限/缩短标题]"
    else
        echo "selftest FAIL [复用路径拒绝文案缺长度/上限/缩短标题]: $(tail -5 "$tmp/err")" >&2
        fails=$((fails + 1))
    fi
    # --dry-run 也必须打印「会拒绝」的结论，且不得再打印 gh pr merge 计划
    _se_write_markers
    _se_case "--dry-run + 复用 PR 超长标题 → 拒绝且不打印 arm 计划" 1 0 0 0 --dry-run "${PR_ARGS[@]}"
    if grep -q "gh pr merge" "$tmp/out"; then
        echo "selftest FAIL [--dry-run 超长标题不得打印 gh pr merge 计划]" >&2
        fails=$((fails + 1))
    else
        echo "selftest ok [--dry-run 超长标题不打印 arm 计划]"
    fi
    # 65 + 7 = 72 恰好通过：有效上限内的标题不得被误杀
    SE_PR_TITLE="$TITLE_65"
    _se_write_markers
    _se_case "复用 PR #877 + 65 字符标题 → squash 72 → 复用并 arm" 0 1 0 1 "${PR_ARGS[@]}"
    # 新建 PR 路径：--title 显式覆盖时用「预计 PR 号」预检。PR 号建 PR 前未知，预测规则是
    # 「已知最大 PR 号 + 1」，无任何 PR 时退回「本票号 + 1」（= #1000，4 位号 → 后缀 8）。
    SE_PR_NUMBER=""
    SE_PR_TITLE=""
    SE_LATEST_PR=""
    _se_write_markers
    _se_case "新建 PR + --title 67 字符（无已有 PR，预计 #1000）→ 拒绝且不 push" 1 0 0 0 \
        --title "$TITLE_67" "${PR_ARGS[@]}"
    if grep -q "#1000" "$tmp/err" && grep -q -- "--title \"" "$tmp/err"; then
        echo "selftest ok [新建 PR 路径按预计 PR 号打印有效上限与缩短标题]"
    else
        echo "selftest FAIL [新建 PR 路径未按预计 PR 号给出上限/缩短标题]: $(tail -5 "$tmp/err")" >&2
        fails=$((fails + 1))
    fi
    # #1403：scope 形态派生后的标题同样走 squash 校验——派生结果超长仍拒绝，保留
    # SQUASH_SUGGESTION 与 --title 出路（#1388 的 67 字符 case 仍须显式 --title）。
    PAD="$(printf 'x%.0s' $(seq 1 60))"
    SE_ISSUE_TITLE="fix(webui): $PAD"
    _se_write_markers
    _se_case "scope 形态派生后超长（预计 #1000）→ 拒绝且不 push" 1 0 0 0 "${PR_ARGS[@]}"
    if grep -q "缩短后的标题：" "$tmp/err" &&
        grep -q -- "改为：--title \"" "$tmp/err"; then
        echo "selftest ok [派生后超长保留 SQUASH_SUGGESTION 与 --title 出路]"
    else
        echo "selftest FAIL [派生后超长必须给出缩短标题与 --title 出路]: $(tail -10 "$tmp/err")" >&2
        fails=$((fails + 1))
    fi
    SE_ISSUE_TITLE=""
    # 有更大的已有 PR 时，预测号跟着往上走（#1002 → 预计 #1003，仍是 4 位）
    SE_LATEST_PR="1002"
    _se_write_markers
    _se_case "新建 PR + --title 64 字符（预计 #1003）→ squash 72 → 通过" 0 1 1 1 \
        --title "$TITLE_64" "${PR_ARGS[@]}"
    _se_write_markers
    _se_case "新建 PR + --title 65 字符（预计 #1003）→ squash 73 → 拒绝且不 push" 1 0 0 0 \
        --title "$TITLE_65" "${PR_ARGS[@]}"
    # 非长度违规（前缀 / closing keyword）同样拒绝，但文案不得假设「超长」——没有可复制的
    # 缩短标题时不能打印占位符（#881 审查 finding：checker 同时承载 prefix 等规则）。
    SE_LATEST_PR=""
    _se_write_markers
    _se_case "新建 PR + --title 前缀不合法 → 拒绝且文案不假设超长" 1 0 0 0 \
        --title "wip(#999): x" "${PR_ARGS[@]}"
    if grep -q "commit-subject/prefix" "$tmp/err" &&
        ! grep -q "缩短后的标题：<" "$tmp/err"; then
        echo "selftest ok [非长度违规的补救文案不假设超长]"
    else
        echo "selftest FAIL [非长度违规仍打印超长占位符]" >&2
        fails=$((fails + 1))
    fi
    # 防御性映射：预计编号位数 < 实际编号位数（预估 #1000、实际 #10000）时 pr-create 会用
    # 实际编号拒绝，closeout 必须映射成 exit 4 并给「改标题后重跑」的补救（不能静默当成功）。
    SE_CREATED_PR="10000"
    _se_write_markers
    _se_case "预计 #1000 实际 #10000 → pr-create exit 5 → closeout exit 4" 4 1 1 0 \
        --title "$TITLE_64" "${PR_ARGS[@]}"
    if grep -q "gh pr edit 10000 --title" "$tmp/err" &&
        grep -q "复用 PR 路径会重新校验后 arm" "$tmp/err"; then
        echo "selftest ok [pr-create exit 5 映射为可补救的 exit 4]"
    else
        echo "selftest FAIL [pr-create exit 5 的 closeout 映射文案不完整]: $(tail -5 "$tmp/err")" >&2
        fails=$((fails + 1))
    fi
    SE_CREATED_PR=""
    SE_LATEST_PR=""
    SE_PR_TITLE="chore(#999): selftest issue"

    # ---- --review-axes：脚本在最终 HEAD 统一写标记（AC）-----------------------
    SE_ISSUE_JSON="issue-auto.json"
    _se_clear_markers
    _se_case "--review-axes 写标记后 push → PR → merge" 0 1 1 1 \
        --review-axes standards,spec "${PR_ARGS[@]}"
    local axis marker_ok=1
    for axis in standards spec; do
        [ -f "$repo/.cache/review/999-$axis.done" ] || marker_ok=0
        [ "$(cat "$repo/.cache/review/999-$axis.done" 2>/dev/null)" = "$head_sha" ] ||
            marker_ok=0
    done
    if [ "$marker_ok" -eq 1 ]; then
        echo "selftest ok [--review-axes 在 HEAD 写双轴标记]"
    else
        echo "selftest FAIL [--review-axes 未在 HEAD 写双轴标记]" >&2
        fails=$((fails + 1))
    fi

    # ---- 参数 / 环境 ----------------------------------------------------------
    SE_ISSUE_JSON="issue-auto.json"
    SE_PR_NUMBER=""
    _se_write_markers
    _se_case "缺 --pr-body-file 且无 PR → 参数错误且不 push" 2 0 0 0 999
    _se_case "--help → 0" 0 0 0 0 --help

    # ---- 收尾期悬空承诺预检（#1054）：指向本票的承诺语气 → 拒绝；现状描述不误报 ----
    SE_ISSUE_JSON="issue-auto.json"
    SE_PR_NUMBER=""
    _se_write_markers
    mkdir -p "$repo/docs/components"
    printf '%s\n' '控制台输入与回显已由 #999 落地（现状描述）' \
        >"$repo/docs/components/selftest-closing.md"
    _se_case "收尾期悬空承诺：现状描述不误报（--dry-run）" 0 0 0 0 --dry-run "${PR_ARGS[@]}"
    printf '%s\n' '**后续票范围**：控制台输入与回显已由 #999 落地' \
        >"$repo/docs/components/selftest-closing.md"
    _se_case "收尾期悬空承诺指向本票 → 不 push 不 merge" 1 0 0 0 "${PR_ARGS[@]}"
    if grep -q "selftest-closing.md:1" "$tmp/out" && grep -q "已由 #999 落地" "$tmp/out"; then
        echo "selftest ok [悬空承诺拒绝输出文件:行号与原文]"
    else
        echo "selftest FAIL [悬空承诺拒绝必须输出文件:行号与原文]: $(tail -10 "$tmp/out")" >&2
        fails=$((fails + 1))
    fi
    if grep -q "已交付 / 现状描述" "$tmp/err"; then
        echo "selftest ok [悬空承诺拒绝带「已交付 / 现状描述」补救文案]"
    else
        echo "selftest FAIL [悬空承诺拒绝必须带补救文案]: $(tail -10 "$tmp/err")" >&2
        fails=$((fails + 1))
    fi
    rm -rf "$repo/docs"

    [ "$fails" -eq 0 ] || {
        echo "selftest FAILED: $fails case(s)" >&2
        return 1
    }
    echo "selftest: closeout gates + push/PR/merge order + reentrancy behave as expected"
    return 0
}

# ---------------------------------------------------------------------------
# 参数
# ---------------------------------------------------------------------------

ISSUE=""
PR_TITLE=""
PR_BODY_FILE=""
CLOSE_COMMENT_FILE=""
BASE="main"
BRANCH=""
REVIEW_AXES=""
NO_MERGE=0
DRY_RUN=0
SELFTEST=0

while [ $# -gt 0 ]; do
    case "$1" in
        --title)
            [ $# -ge 2 ] && [ -n "${2:-}" ] || die "--title needs a non-empty value"
            PR_TITLE="$2"
            shift 2
            ;;
        --pr-body-file)
            [ $# -ge 2 ] && [ -n "${2:-}" ] || die "--pr-body-file needs a non-empty value"
            PR_BODY_FILE="$2"
            shift 2
            ;;
        --close-comment-file)
            [ $# -ge 2 ] && [ -n "${2:-}" ] || die "--close-comment-file needs a non-empty value"
            CLOSE_COMMENT_FILE="$2"
            shift 2
            ;;
        --base)
            [ $# -ge 2 ] && [ -n "${2:-}" ] || die "--base needs a non-empty value"
            BASE="$2"
            shift 2
            ;;
        --head)
            [ $# -ge 2 ] && [ -n "${2:-}" ] || die "--head needs a non-empty value"
            BRANCH="$2"
            shift 2
            ;;
        --review-axes)
            [ $# -ge 2 ] && [ -n "${2:-}" ] || die "--review-axes needs a non-empty value"
            REVIEW_AXES="$2"
            shift 2
            ;;
        --no-merge)
            NO_MERGE=1
            shift
            ;;
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        --selftest)
            SELFTEST=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        -*)
            echo "error: unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
        *)
            if [ -z "$ISSUE" ]; then
                ISSUE="$1"
                shift
            else
                echo "error: unexpected argument: $1" >&2
                exit 2
            fi
            ;;
    esac
done

if [ "$SELFTEST" -eq 1 ]; then
    run_selftest
    exit $?
fi

[ -n "$ISSUE" ] || {
    usage >&2
    exit 2
}
case "$ISSUE" in
    ''|*[!0-9]*)
        echo "error: issue number must be numeric: $ISSUE" >&2
        exit 2
        ;;
esac
[ "$ISSUE" -gt 0 ] || {
    echo "error: issue number must be positive: $ISSUE" >&2
    exit 2
}

cd "$ROOT" || exit 2
git rev-parse --show-toplevel >/dev/null 2>&1 || die "not a git repository: $ROOT"

PY="$(resolve_python)" || exit $?
command -v "$GH_BIN" >/dev/null 2>&1 || die "gh not found: $GH_BIN (install gh or set GH)"
for dep in "$LEDGER_CHECK" "$PUSH_TICKET" "$PR_CREATE" "$REVIEW_MARKER" "$SUBJECT_CHECK" "$BRANCH_CHECK"; do
    [ -f "$dep" ] || die "missing dependency: $dep"
done
[ -z "$CLOSE_COMMENT_FILE" ] || [ -f "$CLOSE_COMMENT_FILE" ] ||
    die "close comment file not found: $CLOSE_COMMENT_FILE"

CURRENT_BRANCH="$(git rev-parse --abbrev-ref HEAD 2>/dev/null || true)"
[ -n "$CURRENT_BRANCH" ] && [ "$CURRENT_BRANCH" != "HEAD" ] || die "cannot resolve current branch (detached HEAD?)"
if [ -z "$BRANCH" ]; then
    BRANCH="$CURRENT_BRANCH"
elif [ "$BRANCH" != "$CURRENT_BRANCH" ]; then
    die "--head $BRANCH differs from the current branch $CURRENT_BRANCH; check out the ticket branch first"
fi
# 分支名格式复用 check_branch_name.py（与 setup 早检、AGENTS 约定同一实现，不在这里
# 重写一套正则）；票号归属（分支必须是**本票**的）另判。
if ! "$PY" "$BRANCH_CHECK" --branch "$BRANCH"; then
    die "branch name check failed; closeout only pushes the ticket branch (see above)"
fi
BRANCH_ISSUE="$(printf '%s' "$BRANCH" | sed -n 's#^[a-z]*/issue-\([0-9][0-9]*\)-.*#\1#p')"
[ "$BRANCH_ISSUE" = "$ISSUE" ] ||
    die "branch '$BRANCH' belongs to issue #$BRANCH_ISSUE, not #$ISSUE"

# --review-axes：逗号分隔，逐轴复用 review_marker.py 的 axis 口径（[a-z][a-z0-9_-]*）。
AXES=()
if [ -n "$REVIEW_AXES" ]; then
    normalized_axes="$(printf '%s' "$REVIEW_AXES" | tr ',' ' ')"
    for axis in $normalized_axes; do
        if ! printf '%s' "$axis" | grep -qE '^[a-z][a-z0-9_-]*$'; then
            die "invalid review axis: $axis (expected [a-z][a-z0-9_-]*)"
        fi
        AXES+=("$axis")
    done
    [ "${#AXES[@]}" -gt 0 ] || die "--review-axes is empty"
fi

HEAD_SHA="$(git rev-parse HEAD 2>/dev/null || true)"
[ -n "$HEAD_SHA" ] || die "cannot resolve HEAD"

TMP_ERR="$(mktemp)"
cleanup() {
    rm -f "$TMP_ERR"
}
trap cleanup EXIT

echo "closeout: issue=#$ISSUE branch=$BRANCH head=${HEAD_SHA:0:12} dry-run=$DRY_RUN"

# ---------------------------------------------------------------------------
# [1/6] 票级台账（R4 + R6 + 收尾期悬空承诺预检）——失败不进入后序步骤
# ---------------------------------------------------------------------------
echo "[1/6] 票级台账（R4 拍板记录 / R6 AC 勾选 / 收尾期悬空承诺预检）"
if ! "$PY" "$LEDGER_CHECK" --issue "$ISSUE" --strict --closing; then
    refuse "step 1/6 (ledger)" \
        "补「## 拍板记录」（含 - **合并授权**：auto|manual；" \
        "spec 母票无 PR 落地写 `- **合并授权**：不需要（母票无 PR，不以合并落地）`）与勾选 AC 后重跑。" \
        "若报告悬空承诺：提交前把指向 #$ISSUE 的「后续票 / 待实现 / 由 #N 提供 …」改为「已交付 / 现状描述」后重跑。" \
        "R4 口径见 docs/agents/triage-labels.md「拍板闭环」；R6 见 ticket-closeout §6。" \
        "nothing was pushed, no PR was created"
fi

# ---------------------------------------------------------------------------
# [2/6] 合并授权（auto / manual / not_required）——closeout 据此决定 arm 与否
# ---------------------------------------------------------------------------
echo "[2/6] 合并授权解析"
if ! AUTHORIZATION="$("$PY" "$LEDGER_CHECK" --issue "$ISSUE" --authorization 2>"$TMP_ERR")"; then
    cat "$TMP_ERR" >&2
    refuse "step 2/6 (authorization)" \
        "issue #$ISSUE 的拍板记录没有机器可读的合并授权。" \
        "补 '- **合并授权**：auto'（CI 绿 + 双轴审查通过即合并关单）或 '- **合并授权**：manual'；" \
        "spec 母票（无 PR 落地）写 '- **合并授权**：不需要（母票无 PR，不以合并落地）'。" \
        "nothing was pushed, no PR was created"
fi
if [ "$AUTHORIZATION" = "not_required" ]; then
    # #1298：spec 母票的「不需要」解析为 not_required；closeout 服务 PR 类票，显式拒绝且绝不 arm。
    refuse "step 2/6 (authorization)" \
        "issue #$ISSUE 的合并授权是 not_required（spec 母票无 PR，不以合并落地）。" \
        "spec 母票不走 closeout.sh：按 ticket-closeout §6「spec 母票收口」手工评论 + 勾选 + 关单。" \
        "nothing was pushed, no PR was created"
fi
if [ "$AUTHORIZATION" != "auto" ] && [ "$AUTHORIZATION" != "manual" ]; then
    refuse "step 2/6 (authorization)" \
        "unexpected merge authorization '$AUTHORIZATION' for issue #$ISSUE (expected auto / manual)." \
        "nothing was pushed, no PR was created"
fi
echo "closeout: merge authorization = $AUTHORIZATION"

# ---------------------------------------------------------------------------
# [3/6] 前置：工作区 / PR 标题与正文 / 已有 PR（可重入）
# ---------------------------------------------------------------------------
echo "[3/6] 工作区、PR 标题/正文与已有 PR"
DIRTY="$(git status --porcelain 2>/dev/null || true)"
if [ -n "$DIRTY" ]; then
    if [ "$DRY_RUN" -eq 1 ]; then
        echo "closeout: note: worktree is dirty; it must be committed before the real run"
    else
        printf '%s\n' "$DIRTY" >&2
        die "worktree is not clean; commit your changes first (closeout pushes a frozen commit)"
    fi
fi

EXISTING_PR="$("$GH_BIN" pr list --head "$BRANCH" --state open --json number --jq '.[0].number // empty' 2>/dev/null || true)"

if [ -n "$EXISTING_PR" ]; then
    echo "closeout: reusing existing PR #$EXISTING_PR for $BRANCH (creation skipped)"
    PR_NUMBER="$EXISTING_PR"
    # #881：复用路径此前**完全不校验标题**。读实际 PR 标题，按「标题 + " (#<n>)"」在 arm 前
    # 校验——否则 auto-merge 会把超限 subject 送上 main（PR 侧永远看不到这个失败面）。
    ACTUAL_PR_TITLE="$("$GH_BIN" pr view "$EXISTING_PR" --json title --jq .title 2>/dev/null || true)"
    [ -n "$ACTUAL_PR_TITLE" ] ||
        die "cannot read the title of existing PR #$EXISTING_PR via gh (needed for the squash title check)"
    if ! _check_squash_title "$ACTUAL_PR_TITLE" "$EXISTING_PR"; then
        # 失败可能是长度，也可能是前缀 / closing keyword（同一个 checker 面）——文案按实际
        # 违规给：只有长度违规才有可复制的缩短标题。
        squash_refuse=(
            "PR #$EXISTING_PR 的标题未通过 squash 形态校验：$ACTUAL_PR_TITLE"
            "PR 标题有效上限 = 72 − len(\" (#<PR>)\")（3 位号 = 65，4 位号 = 64）。"
        )
        if [ -n "$SQUASH_SUGGESTION" ]; then
            squash_refuse+=(
                "缩短后的标题：$SQUASH_SUGGESTION"
                "改标题后重跑：gh pr edit $EXISTING_PR --title \"$SQUASH_SUGGESTION\""
            )
        else
            squash_refuse+=("按上面的 commit-subject/<rule> 修正标题（前缀形态 / 无 closing keyword 等）后重跑。")
        fi
        # 此前已 arm 的历史 PR 不会因为这次拒绝就停下：如实报告并给撤回命令。
        ARMED_NOW="$("$GH_BIN" pr view "$EXISTING_PR" --json autoMergeRequest --jq '.autoMergeRequest != null' 2>/dev/null || true)"
        case "$ARMED_NOW" in
            true) squash_refuse+=("该 PR 已被 arm auto-merge：先撤回（gh pr merge $EXISTING_PR --disable-auto），否则仍可能自动合并出超长 subject。") ;;
            *) squash_refuse+=("本次未 arm auto-merge（复用路径的 arm 在第 6 步）；nothing was pushed, no PR was created") ;;
        esac
        refuse "step 3/6 (squash title of existing PR #$EXISTING_PR)" "${squash_refuse[@]}"
    fi
else
    [ -n "$PR_BODY_FILE" ] || die "missing --pr-body-file (no open PR exists for $BRANCH yet)"
    [ -f "$PR_BODY_FILE" ] || die "PR body file not found: $PR_BODY_FILE"
    [ -s "$PR_BODY_FILE" ] || die "PR body file is empty: $PR_BODY_FILE"
    if [ -z "$PR_TITLE" ]; then
        ISSUE_TITLE="$("$GH_BIN" issue view "$ISSUE" --json title --jq .title 2>/dev/null || true)"
        [ -n "$ISSUE_TITLE" ] || die "cannot read issue #$ISSUE title; pass --title"
        DERIVED_PR_TITLE="$(_derive_pr_title "$ISSUE" "$ISSUE_TITLE")" || {
            CANDIDATE_PR_TITLE="$(_candidate_pr_title "$ISSUE" "$ISSUE_TITLE")"
            refuse "step 3/6 (PR title derivation)" \
                "issue #$ISSUE 的标题无法派生 PR 标题：$ISSUE_TITLE" \
                "期望形态 '<type>(#<n>): <subject>'、'<type>: <subject>' 或 '<type>(<scope>): <subject>'（scope 不以 '#' 开头，丢弃 scope，类型取标题第一段，作用域用本票号）。" \
                "候选：$CANDIDATE_PR_TITLE" \
                "显式指定：--title \"$CANDIDATE_PR_TITLE\"（或把 issue 标题改成上述形态之一）" \
                "nothing was pushed, no PR was created"
        }
        PR_TITLE="$DERIVED_PR_TITLE"
    fi
    # #881：PR 号在创建前未知，用「当前最大 PR 号 + 1」预测后缀长度做预检（预测量是下限：
    # 后续真正判定由 pr-create.sh 建完 PR 后用实际编号再做一次）。这样超长标题在建 PR
    # 与 push **之前**就被拒，而不是等 auto-merge 把红 subject 送进 main 后才发现。
    PREDICTED_PR="$("$GH_BIN" pr list --state all --limit 1 --json number --jq '.[0].number // empty' 2>/dev/null || true)"
    case "$PREDICTED_PR" in ''|*[!0-9]*) PREDICTED_PR=0 ;; esac
    [ "$PREDICTED_PR" -gt "$ISSUE" ] || PREDICTED_PR="$ISSUE"
    PREDICTED_PR=$((PREDICTED_PR + 1))
    # PR 守卫前移：标题 / 正文不合规时**不 push**（避免推了一半再失败，也避免 CI 白跑）。
    # 标题用 squash 形态校验（compose 后的 subject 才是 main 上真实存在的那一条），
    # 失败文案给出实际长度、上限与可直接复制的缩短标题。
    if ! _check_squash_title "$PR_TITLE" "$PREDICTED_PR"; then
        squash_refuse=(
            "PR 标题未通过 squash 形态校验：$PR_TITLE"
            "预计 PR 号 #$PREDICTED_PR；PR 标题有效上限 = 72 − len(\" (#<PR>)\")（3 位号 = 65，4 位号 = 64）。"
        )
        if [ -n "$SQUASH_SUGGESTION" ]; then
            squash_refuse+=(
                "缩短后的标题：$SQUASH_SUGGESTION"
                "改为：--title \"$SQUASH_SUGGESTION\" 后重跑"
            )
        else
            squash_refuse+=("按上面的 commit-subject/<rule> 修正标题（前缀形态 / 无 closing keyword 等）后重跑。")
        fi
        squash_refuse+=("nothing was pushed, no PR was created")
        refuse "step 3/6 (squash title)" "${squash_refuse[@]}"
    fi
    "$PY" "$SUBJECT_CHECK" --pr-body-file "$PR_BODY_FILE" ||
        refuse "step 3/6 (PR body guard)" \
            "PR 正文含 GitHub auto-close 形态（Closes #N 等），会被 GitHub 吞掉关闭评论。" \
            "删掉 closing keyword 后重跑。nothing was pushed, no PR was created"
fi

# ---------------------------------------------------------------------------
# [4/6] 验证标记：脚本在最终 HEAD 统一写（--review-axes），或要求已在 HEAD
# ---------------------------------------------------------------------------
if [ "${#AXES[@]}" -gt 0 ]; then
    echo "[4/6] 验证标记：在 HEAD ${HEAD_SHA:0:12} 写 ${AXES[*]}"
    for axis in "${AXES[@]}"; do
        if [ "$DRY_RUN" -eq 1 ]; then
            echo "closeout: plan: $PY $REVIEW_MARKER write $ISSUE $axis ${HEAD_SHA:0:12}"
        else
            "$PY" "$REVIEW_MARKER" write "$ISSUE" "$axis" ||
                refuse "step 4/6 (review marker write)" \
                    "无法写 .cache/review/$ISSUE-$axis.done；检查仓库可写权限后重跑。"
        fi
    done
else
    echo "[4/6] 验证标记：要求双轴标记停在 HEAD ${HEAD_SHA:0:12}"
    marker_args=(check "$ISSUE" --strict)
    for axis in "${DEFAULT_AXES[@]}"; do
        marker_args+=(--expect-axis "$axis")
    done
    if ! "$PY" "$REVIEW_MARKER" "${marker_args[@]}"; then
        refuse "step 4/6 (review markers)" \
            "最后一轮只读验证没有停在当前 HEAD（或从未跑）。" \
            "在最终 HEAD 完成双轴验证后重跑；或确认已收敛后带 --review-axes standards,spec。" \
            "nothing was pushed, no PR was created"
    fi
fi

# ---------------------------------------------------------------------------
# [5/6] push：push-ticket.sh（scope + 双轴标记 + md-lock + push）
# ---------------------------------------------------------------------------
echo "[5/6] push"
UPSTREAM="$(git rev-parse --abbrev-ref --symbolic-full-name '@{u}' 2>/dev/null || true)"
case "$UPSTREAM" in
    ''|'@{u}') UPSTREAM="" ;;
esac
AHEAD=0
if [ -n "$UPSTREAM" ]; then
    AHEAD="$(git rev-list --count "$UPSTREAM..HEAD" 2>/dev/null || echo 0)"
fi
if [ -n "$UPSTREAM" ] && [ "$AHEAD" = "0" ]; then
    echo "closeout: branch already up to date with $UPSTREAM; push skipped"
elif [ "$DRY_RUN" -eq 1 ]; then
    echo "closeout: plan: $PUSH_TICKET $ISSUE -u origin $BRANCH"
else
    "$PUSH_TICKET" "$ISSUE" -u origin "$BRANCH"
    push_rc=$?
    if [ "$push_rc" -ne 0 ]; then
        if [ "$push_rc" -eq 3 ]; then
            echo "closeout: refused at step 5/6 (push-ticket): scope / review markers / md-lock check failed" >&2
            echo "closeout:   fix the item above, then re-run ./scripts/closeout.sh $ISSUE" >&2
            exit 3
        fi
        exit "$push_rc"
    fi
fi

# ---------------------------------------------------------------------------
# [6/6] PR + 合并：已有 PR 复用；缺失则 pr-create.sh；授权 auto 则 arm auto-merge
# ---------------------------------------------------------------------------
echo "[6/6] PR 与合并"
CREATED_PR=0
MERGE_ARMED_BY_CREATE=0
if [ -z "$EXISTING_PR" ]; then
    if [ "$DRY_RUN" -eq 1 ]; then
        echo "closeout: plan: $PR_CREATE --title \"$PR_TITLE\" --body-file \"$PR_BODY_FILE\" \\"
        if [ "$AUTHORIZATION" = "auto" ] && [ "$NO_MERGE" -eq 0 ]; then
            echo "closeout:         --issue $ISSUE --auto-merge --base $BASE --head $BRANCH"
            echo "closeout: plan: gh pr merge <new-pr> --auto --squash"
        else
            echo "closeout:         --base $BASE --head $BRANCH"
        fi
    else
        create_args=(--title "$PR_TITLE" --body-file "$PR_BODY_FILE" --base "$BASE" --head "$BRANCH")
        if [ "$AUTHORIZATION" = "auto" ] && [ "$NO_MERGE" -eq 0 ]; then
            create_args+=(--issue "$ISSUE" --auto-merge)
        fi
        create_out="$("$PR_CREATE" "${create_args[@]}")"
        create_rc=$?
        printf '%s\n' "$create_out"
        PR_NUMBER="$(printf '%s\n' "$create_out" | sed -n 's#.*/pull/\([0-9][0-9]*\).*#\1#p' | tail -n 1)"
        case "$create_rc" in
            0)
                CREATED_PR=1
                [ -n "$PR_NUMBER" ] || die "cannot parse the PR number from pr-create.sh output"
                if [ "$AUTHORIZATION" = "auto" ] && [ "$NO_MERGE" -eq 0 ]; then
                    MERGE_ARMED_BY_CREATE=1
                fi
                ;;
            3)
                echo "closeout: refused at step 6/6 (auto-merge): PR 未创建，仓库未开 allow_auto_merge" >&2
                echo "closeout:   Settings -> General -> Allow auto-merge 打开后重跑 ./scripts/closeout.sh $ISSUE" >&2
                exit 3
                ;;
            4)
                echo "closeout: PR #${PR_NUMBER:-?} 已创建，但 arm auto-merge 失败（PR 本身有效）" >&2
                echo "closeout:   修完上面的错误后手动 arm：gh pr merge ${PR_NUMBER:-<pr>} --auto --squash" >&2
                exit 4
                ;;
            5)
                # #881：PR 已创建，但「标题 + ' (#<PR>)'」超过 72 字符，pr-create 刻意不 arm。
                # 补救是改标题后**重跑本命令**（复用 PR 路径会用实际编号重新校验再 arm）。
                echo "closeout: PR #${PR_NUMBER:-?} 已创建，但 squash 标题超 72 字符，auto-merge 未 arm" >&2
                echo "closeout:   按上面打印的缩短标题改 PR 标题（gh pr edit ${PR_NUMBER:-<pr>} --title \"...\"），" >&2
                echo "closeout:   再重跑 ./scripts/closeout.sh $ISSUE——复用 PR 路径会重新校验后 arm" >&2
                exit 4
                ;;
            *)
                exit "$create_rc"
                ;;
        esac
    fi
else
    PR_NUMBER="$EXISTING_PR"
fi

if [ "$AUTHORIZATION" = "manual" ] || [ "$NO_MERGE" -eq 1 ]; then
    reason="authorization=manual"
    [ "$NO_MERGE" -eq 1 ] && reason="--no-merge"
    echo "closeout: auto-merge NOT armed ($reason); review and merge the PR yourself"
elif [ "$AUTHORIZATION" != "auto" ]; then
    # 纵深防御（#1298）：只有 auto 允许 arm；not_required 已在第 2 步拒绝，此处兜底绝不 arm。
    echo "closeout: auto-merge NOT armed (authorization=$AUTHORIZATION); spec 母票不走 closeout.sh" >&2
    exit 1
elif [ "$DRY_RUN" -eq 1 ]; then
    # 新 PR 的 arm 由 pr-create 完成（上面已打印计划）；复用 PR 才在 closeout 里 arm。
    if [ -n "$EXISTING_PR" ]; then
        echo "closeout: plan: $GH_BIN pr merge $EXISTING_PR --auto --squash"
    fi
elif [ "$MERGE_ARMED_BY_CREATE" -eq 1 ]; then
    echo "closeout: auto-merge armed on PR #$PR_NUMBER by pr-create.sh"
else
    # 复用已有 PR 的重入路径：确保 auto-merge 已 arm。这是 closeout 的**独立职责**
    # （新建 PR 的 allow_auto_merge 校验与 arm 全部交给 pr-create，不在这里复制一份）。
    if ! armed_out="$("$GH_BIN" pr view "$PR_NUMBER" --json autoMergeRequest --jq '.autoMergeRequest != null' 2>&1)"; then
        echo "error: cannot query auto-merge state for PR #$PR_NUMBER" >&2
        printf '%s\n' "$armed_out" >&2
        exit 2
    fi
    if [ "$armed_out" = "true" ]; then
        echo "closeout: auto-merge already armed on PR #$PR_NUMBER"
    else
        owner_repo="$("$GH_BIN" repo view --json nameWithOwner --jq .nameWithOwner 2>/dev/null || true)"
        [ -n "$owner_repo" ] || die "cannot resolve repository for the allow_auto_merge check"
        # gh api 失败是环境/权限问题，**不能**折算成「仓库未开 auto-merge」。
        if ! allow_out="$("$GH_BIN" api "repos/$owner_repo" --jq .allow_auto_merge 2>&1)"; then
            echo "error: cannot read allow_auto_merge for $owner_repo" >&2
            printf '%s\n' "$allow_out" >&2
            exit 2
        fi
        if [ "$allow_out" != "true" ]; then
            echo "closeout: auto-merge is disabled for $owner_repo (allow_auto_merge=false)" >&2
            echo "closeout:   enable Settings -> General -> Allow auto-merge, then re-run" >&2
            exit 3
        fi
        if ! "$GH_BIN" pr merge "$PR_NUMBER" --auto --squash; then
            echo "closeout: failed to arm auto-merge on PR #$PR_NUMBER (the PR itself is valid)" >&2
            echo "closeout:   fix the error above, then run: gh pr merge $PR_NUMBER --auto --squash" >&2
            exit 4
        fi
        echo "closeout: auto-merge armed on PR #$PR_NUMBER"
    fi
fi

# ---------------------------------------------------------------------------
# 输出：PR 链接 / 授权状态 / 下一步 / 关闭评论草稿
# ---------------------------------------------------------------------------
PR_URL=""
if [ -n "${EXISTING_PR:-}" ] && [ "$DRY_RUN" -eq 0 ]; then
    PR_URL="$("$GH_BIN" pr view "$PR_NUMBER" --json url --jq .url 2>/dev/null || true)"
fi

echo "closeout: done for #$ISSUE"
echo "  branch:      $BRANCH (HEAD ${HEAD_SHA:0:12})"
if [ -n "${PR_NUMBER:-}" ]; then
    echo "  PR:          #${PR_NUMBER}${PR_URL:+ $PR_URL}"
else
    echo "  PR:          将在真实运行时创建（--dry-run）"
fi
if [ "$AUTHORIZATION" = "manual" ] || [ "$NO_MERGE" -eq 1 ]; then
    echo "  merge:       not armed（授权 manual 或 --no-merge）→ 人工审阅后合并"
else
    echo "  merge:       auto-merge（CI 绿 + required check 通过后自动 squash 合并）"
fi
echo "  closeout comment file: ${CLOSE_COMMENT_FILE:-<未提供>}"
echo "  next:"
# #633 C3：`wait-ci.sh --pr` 现在默认「CI 绿后继续等 PR 合并」。授权 manual / --no-merge
# 的票根本没 arm auto-merge，等下去只会空等到 WAIT_CI_TIMEOUT——那种场景显式给
# --no-await-merge（CI 绿即返回），否则 agent 会给自己的收尾多等一个总超时。
if [ "$AUTHORIZATION" = "manual" ] || [ "$NO_MERGE" -eq 1 ]; then
    echo "    1) 等 CI：./scripts/wait-ci.sh --pr ${PR_NUMBER:-<pr>} --no-await-merge（后台作业启动，别阻塞会话；本票未 arm，不会自动合并）"
else
    echo "    1) 等 CI + 合并：./scripts/wait-ci.sh --pr ${PR_NUMBER:-<pr>}（默认等到 PR 真合并；后台作业启动，别阻塞会话）"
fi
echo "    2) 合并后关票（先评论后关闭）：gh issue comment $ISSUE --body-file <关闭评论>"
echo "       gh issue close $ISSUE --reason completed"
