#!/usr/bin/env bash
# pr-create.sh — 建 PR 的唯一入口：先过标题 + 正文 auto-close 守卫，再执行 gh pr create（#504）
#
# 为什么需要（retro #492–#497）：PR 标题/正文与 commit subject 共用同一套 auto-close 规则
# （scripts/check_commit_subject.py 的 R3/R4）。守卫早已存在，但「可用」不是动作点——
# #495 的 PR 正文写了 `Closes #495`，本地没人拦，CI 的 `PR body (no closing keywords)`
# job 红掉，改正文后整轮 CI 重跑（wait-ci 1,127s = 19min）。这与 push 侧同构：把守卫串进
# 正常路径（push-ticket.sh 把 scope/标记/md-lock/push 串起来），而不是等 CI 抓。
#
# `--auto-merge`（#617）：合并授权为条件式（`## 拍板记录` 里 `合并授权：auto`，或旧式
# 「CI 绿 + 双轴审查通过即合并关单」）时，创建后立即 `gh pr merge <pr> --auto --squash`；
# 授权为 manual（「先不合并，PR 留给我审」）时只建 PR 不 arm。仓库未开 allow_auto_merge
# 时给可操作错误（去 Settings → General → Allow auto-merge），**不静默降级为人工等待**
# ——#617 复盘：14 票里只有 1 次用了 --auto，13 次人工合并，夜间空等合并授权 14.8h。
#
# 用法:
#   ./scripts/pr-create.sh --title "feat(#495): ..." --body-file .cache/pr-495.md \
#       --base main --head feat/issue-495-login-failed
#   ./scripts/pr-create.sh --title "..." --body-file ... --issue 617 --auto-merge
#       --base main --head chore/issue-617-closeout-entry
#   ./scripts/pr-create.sh --selftest
#
# 行为:
#   1) 标题：python3 scripts/check_commit_subject.py --subject "$TITLE"（前缀 / 长度 / closing keyword）
#   2) 正文：python3 scripts/check_commit_subject.py --pr-body-file "$BODY"（closing keyword）
#   3) `--auto-merge` 时先读该票授权（check_ledger.py --issue <n> --authorization）：
#      无法识别 / not_required（spec 母票「不需要」）→ 拒绝（exit 1，不建 PR）；
#      manual → 不 arm；auto → 再校验仓库设置后 arm。
#   4) 两道守卫全绿才 `gh pr create --title ... --body-file ... "$@"`（其余参数原样透传，
#      gh 输出直通）；`--auto-merge` 时创建后用 gh 输出里的 PR 编号 arm。
#   5) 任一守卫失败 → exit 1 且**不调用 gh pr create**（--selftest 覆盖）；auto-merge 未启用
#      → exit 3（**PR 未创建**；按提示开设置后重跑）；PR 已创建但 arm 失败 → exit 4
#      （按提示手动 `gh pr merge <pr> --auto --squash`，PR 本身有效）。
#   6) #881：PR 建完后用**实际 PR 编号**再校验一次 `标题 + " (#<PR>)"` ≤72（GitHub squash
#      会追加这个后缀，PR 侧只校验标题时会出现「PR 绿 / 合并后 main 红」）。超长 →
#      **不 arm**、exit 5，并打印实际长度 / 上限 / 可直接复制的缩短标题。
#
# 退出码: 0=PR 已创建（需要时已 arm auto-merge）; 1=守卫失败 / 授权无法识别;
#         2=参数/环境错误（含缺 gh / 缺校验脚本 / --auto-merge 缺 --issue）;
#         3=auto-merge 未启用（仓库设置 allow_auto_merge=false，PR 未创建）;
#         4=PR 已创建但 arm auto-merge 失败（PR 有效，按提示手动 arm）;
#         5=PR 已创建但 squash 后 subject 超 72 字符（不 arm；改标题后 arm，#881）;
#         其余=gh pr create 的原样退出码
#
# 环境变量: GH（默认 gh，与 wait-ci.sh 一致；selftest 用假 gh）。
#           PATH 里的假 gh 同时覆盖 check_ledger.py 的 gh 调用（--auto-merge 用）。

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SCRIPT="$ROOT/scripts/pr-create.sh"
SUBJECT_CHECK="$ROOT/scripts/check_commit_subject.py"
# 合并授权解析复用 check_ledger.py（R4 判据的单一实现，#617）——不在这里另写一套标题扫描。
LEDGER_CHECK="$ROOT/scripts/check_ledger.py"

GH_BIN="${GH:-gh}"

usage() {
    sed -n '2,/^$/p' "$0"
}

die() {
    echo "error: $*" >&2
    exit 2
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

# --selftest 的假 gh：按子命令返回夹具，并把每次调用的 argv 追加到 FAKE_GH_ARGS
# （每次调用以 `--CALL--` 分隔，供断调用顺序/参数用）。
#   issue view  → 该票的 JSON（FAKE_GH_ISSUE_JSON）
#   repo view   → 仓库名（allow_auto_merge 查询用）
#   api ...     → FAKE_GH_ALLOW_AUTO_MERGE（默认 true）
#   pr create   → PR URL（带 /pull/1）
#   pr merge    → 成功
# FAKE_GH_RC 可强制任意调用返回非 0（覆盖「gh 退出码原样透传」用例）。
FAKE_GH_BODY='
{
    printf -- "--CALL--\n"
    printf "%s\n" "$@"
} >>"${FAKE_GH_ARGS:?}"
case "${1:-}/${2:-}" in
    issue/view) cat "${FAKE_GH_ISSUE_JSON:?}" ;;
    repo/view) printf "ockham001/dztrader\n" ;;
    api/*)
        if [ -n "${FAKE_GH_API_RC:-}" ]; then exit "$FAKE_GH_API_RC"; fi
        printf "%s\n" "${FAKE_GH_ALLOW_AUTO_MERGE:-true}"
        ;;
    pr/create) echo "https://example.invalid/pull/${FAKE_GH_CREATED_PR:-1}" ;;
    pr/merge)
        if [ -n "${FAKE_GH_MERGE_RC:-}" ]; then exit "$FAKE_GH_MERGE_RC"; fi
        echo "auto-merge armed"
        ;;
esac
exit "${FAKE_GH_RC:-0}"
'

# 跑一次 pr-create（在干净环境里）：<issue-fixture 或 ""> <allow-auto-merge 或 ""> <参数...>。
# 结果放 SELFTEST_TMP/out|err，退出码原样返回；调用记录放 SELFTEST_TMP/calls。
selftest_run() {
    local issue_json="$1" allow="$2"
    shift 2
    rm -f "$SELFTEST_TMP/calls" "$SELFTEST_TMP/out" "$SELFTEST_TMP/err"
    (
        export PATH="$SELFTEST_TMP/bin:$PATH"
        export GH="$SELFTEST_TMP/bin/gh"
        export FAKE_GH_ARGS="$SELFTEST_TMP/calls"
        unset FAKE_GH_ISSUE_JSON FAKE_GH_ALLOW_AUTO_MERGE FAKE_GH_RC FAKE_GH_CREATED_PR
        [ -n "$issue_json" ] && export FAKE_GH_ISSUE_JSON="$SELFTEST_TMP/$issue_json"
        [ -n "$allow" ] && export FAKE_GH_ALLOW_AUTO_MERGE="$allow"
        [ -n "${SELFTEST_FAKE_GH_CREATED_PR:-}" ] &&
            export FAKE_GH_CREATED_PR="$SELFTEST_FAKE_GH_CREATED_PR"
        [ -n "${SELFTEST_FAKE_GH_RC:-}" ] && export FAKE_GH_RC="$SELFTEST_FAKE_GH_RC"
        [ -n "${SELFTEST_FAKE_GH_MERGE_RC:-}" ] && export FAKE_GH_MERGE_RC="$SELFTEST_FAKE_GH_MERGE_RC"
        [ -n "${SELFTEST_FAKE_GH_API_RC:-}" ] && export FAKE_GH_API_RC="$SELFTEST_FAKE_GH_API_RC"
        "$SCRIPT" "$@"
    ) >"$SELFTEST_TMP/out" 2>"$SELFTEST_TMP/err"
}

selftest_calls() {
    [ -f "$SELFTEST_TMP/calls" ] && cat "$SELFTEST_TMP/calls"
}

# 跑一次并检查退出码 / 某子命令是否被调用：<名称> <期望 rc> <期望调用 grep 模式 或 ""> <want 0|1> ...args
selftest_case() {
    local name="$1" want_rc="$2" pattern="$3" want_call="$4"
    shift 4
    selftest_run "${SELFTEST_ISSUE_JSON:-}" "${SELFTEST_ALLOW_AUTO_MERGE:-}" "$@"
    SELFTEST_LAST_RC=$?
    local called=0
    # 精确整行匹配：`grep -q -- merge` 会被 argv 里的 `--auto-merge` 命中，让
    # 「建 PR 后是否真的 arm」的断言恒真（#881 审查 finding）。
    if [ -n "$pattern" ] && selftest_calls | grep -qx -- "$pattern"; then
        called=1
    fi
    if [ "$SELFTEST_LAST_RC" -ne "$want_rc" ] || { [ -n "$pattern" ] && [ "$called" -ne "$want_call" ]; }; then
        echo "selftest FAIL [$name]: rc=$SELFTEST_LAST_RC (want $want_rc), call[$pattern]=$called (want $want_call)" >&2
        printf '  stderr=%s\n' "$(cat "$SELFTEST_TMP/err" 2>/dev/null)" >&2
        fails=$((fails + 1))
        return
    fi
    echo "selftest ok [$name]"
}

run_selftest() {
    SELFTEST_TMP="$(mktemp -d)"
    trap 'rm -rf "$SELFTEST_TMP"' EXIT

    mkdir -p "$SELFTEST_TMP/bin"
    printf '#!/usr/bin/env bash\n%b' "$FAKE_GH_BODY" >"$SELFTEST_TMP/bin/gh"
    chmod +x "$SELFTEST_TMP/bin/gh"

    printf 'Part of #617\n\n正文里没有 closing keyword。\n' >"$SELFTEST_TMP/good-body.md"
    printf 'body\n\nCloses #617\n' >"$SELFTEST_TMP/bad-body.md"
    # 四种授权形态（check_ledger.py --authorization 的输入）：auto / manual / not_required / 无法识别。
    printf '%s' '{"number":617,"title":"chore(#617): selftest","state":"OPEN",
        "body":"## 拍板记录\n\n- **合并授权**：auto\n","labels":[{"name":"ready-for-agent"}]}' \
        >"$SELFTEST_TMP/issue-auto.json"
    printf '%s' '{"number":617,"title":"chore(#617): selftest","state":"OPEN",
        "body":"## 拍板记录\n\n- **合并授权**：manual\n","labels":[{"name":"ready-for-agent"}]}' \
        >"$SELFTEST_TMP/issue-manual.json"
    printf '%s' '{"number":617,"title":"chore(#617): selftest","state":"OPEN",
        "body":"## 拍板记录\n\n- **来源**：#574 复盘\n","labels":[{"name":"ready-for-agent"}]}' \
        >"$SELFTEST_TMP/issue-noauth.json"
    printf '%s' '{"number":617,"title":"chore(#617): selftest","state":"OPEN",
        "body":"## 拍板记录\n\n- **合并授权**：不需要（母票无 PR，不以合并落地）\n","labels":[{"name":"ready-for-agent"}]}' \
        >"$SELFTEST_TMP/issue-not-required.json"

    local fails=0 SELFTEST_LAST_RC=0
    local TITLE_OK="chore(#617): closeout entry"
    local HEAD_OK="chore/issue-617-closeout-entry"

    # ---- 守卫路径（不含 auto-merge：不读 issue、不 arm）----------------------
    SELFTEST_ISSUE_JSON=""
    SELFTEST_ALLOW_AUTO_MERGE=""
    selftest_case "合法标题+正文 → 建 PR" 0 "create" 1 \
        --title "$TITLE_OK" --body-file "$SELFTEST_TMP/good-body.md" \
        --base main --head "$HEAD_OK"
    # 参数透传：gh 必须收到 pr-create 未知参数（--head 等原样进 passthru）
    if selftest_calls | grep -qx -- "--head" && selftest_calls | grep -qx -- "$HEAD_OK"; then
        echo "selftest ok [参数透传]"
    else
        echo "selftest FAIL [参数透传]: gh did not receive --head/head branch" >&2
        fails=$((fails + 1))
    fi
    selftest_case "正文含 closing keyword → 拒建" 1 "create" 0 \
        --title "$TITLE_OK" --body-file "$SELFTEST_TMP/bad-body.md"
    selftest_case "标题含 closing keyword → 拒建" 1 "create" 0 \
        --title "fix: #617 closeout" --body-file "$SELFTEST_TMP/good-body.md"
    selftest_case "正文文件缺失 → 参数错误" 2 "create" 0 \
        --title "$TITLE_OK" --body-file "$SELFTEST_TMP/missing.md"
    selftest_case "缺 --title → 参数错误" 2 "create" 0 \
        --body-file "$SELFTEST_TMP/good-body.md"
    selftest_case "--help → 打印用法且不建 PR" 0 "" 0 --help

    # gh 自身的非 0 退出码原样透传（不要被误当成「守卫失败」的 1）
    SELFTEST_FAKE_GH_RC=3 selftest_run "" "" \
        --title "$TITLE_OK" --body-file "$SELFTEST_TMP/good-body.md"
    SELFTEST_LAST_RC=$?
    SELFTEST_FAKE_GH_RC=""
    if [ "$SELFTEST_LAST_RC" -eq 3 ] && [ -f "$SELFTEST_TMP/calls" ]; then
        echo "selftest ok [gh 非 0 退出码透传]"
    else
        echo "selftest FAIL [gh 非 0 退出码透传]: rc=$SELFTEST_LAST_RC (want 3)" >&2
        fails=$((fails + 1))
    fi

    # ---- #617：--auto-merge ------------------------------------------------
    SELFTEST_ISSUE_JSON="issue-auto.json"
    SELFTEST_ALLOW_AUTO_MERGE="true"
    selftest_case "auto 授权 → 建 PR 后 arm auto-merge" 0 "merge" 1 \
        --title "$TITLE_OK" --body-file "$SELFTEST_TMP/good-body.md" --issue 617 \
        --auto-merge --base main --head "$HEAD_OK"
    local create_line merge_line
    create_line="$(selftest_calls | grep -nx -- "create" | head -1 | cut -d: -f1)"
    merge_line="$(selftest_calls | grep -nx -- "merge" | head -1 | cut -d: -f1)"
    if [ -n "$create_line" ] && [ -n "$merge_line" ] && [ "$create_line" -lt "$merge_line" ] &&
        selftest_calls | grep -qx -- "--auto" && selftest_calls | grep -qx -- "--squash" &&
        selftest_calls | grep -qx -- "1"; then
        echo "selftest ok [先 create 后 merge --auto --squash]"
    else
        echo "selftest FAIL [先 create 后 merge --auto --squash]: calls=$(selftest_calls | tr '\n' ' ')" >&2
        fails=$((fails + 1))
    fi

    SELFTEST_ISSUE_JSON="issue-manual.json"
    SELFTEST_ALLOW_AUTO_MERGE="true"
    selftest_case "manual 授权 → 只建 PR 不 arm" 0 "create" 1 \
        --title "$TITLE_OK" --body-file "$SELFTEST_TMP/good-body.md" --issue 617 \
        --auto-merge --base main --head "$HEAD_OK"
    if selftest_calls | grep -qx -- "merge"; then
        echo "selftest FAIL [manual 授权不得 arm auto-merge]" >&2
        fails=$((fails + 1))
    else
        echo "selftest ok [manual 授权不 arm]"
    fi

    SELFTEST_ISSUE_JSON="issue-noauth.json"
    SELFTEST_ALLOW_AUTO_MERGE="true"
    selftest_case "授权无法识别 → 拒绝且不建 PR" 1 "create" 0 \
        --title "$TITLE_OK" --body-file "$SELFTEST_TMP/good-body.md" --issue 617 \
        --auto-merge --base main --head "$HEAD_OK"

    # #1298：not_required（spec 母票）不得走 PR/auto-merge 路径；错误须指向 spec 收口。
    SELFTEST_ISSUE_JSON="issue-not-required.json"
    SELFTEST_ALLOW_AUTO_MERGE="true"
    selftest_case "not_required（spec 母票）→ 拒绝且不建 PR" 1 "create" 0 \
        --title "$TITLE_OK" --body-file "$SELFTEST_TMP/good-body.md" --issue 617 \
        --auto-merge --base main --head "$HEAD_OK"
    if grep -q "not_required" "$SELFTEST_TMP/err" && grep -q "spec 母票" "$SELFTEST_TMP/err"; then
        echo "selftest ok [not_required 错误指向 spec 母票收口]"
    else
        echo "selftest FAIL [not_required 错误必须含 not_required / spec 母票]" >&2
        fails=$((fails + 1))
    fi

    SELFTEST_ISSUE_JSON="issue-auto.json"
    SELFTEST_ALLOW_AUTO_MERGE="false"
    selftest_case "allow_auto_merge=false → 可操作错误（不建 PR）" 3 "create" 0 \
        --title "$TITLE_OK" --body-file "$SELFTEST_TMP/good-body.md" --issue 617 \
        --auto-merge --base main --head "$HEAD_OK"
    if grep -qi "allow auto-merge" "$SELFTEST_TMP/err"; then
        echo "selftest ok [未开 auto-merge 的错误指向仓库设置]"
    else
        echo "selftest FAIL [未开 auto-merge 的错误必须指向 Settings → Allow auto-merge]" >&2
        fails=$((fails + 1))
    fi

    SELFTEST_ISSUE_JSON="issue-auto.json"
    SELFTEST_ALLOW_AUTO_MERGE="true"
    SELFTEST_FAKE_GH_API_RC=1
    selftest_case "gh api 读 allow_auto_merge 失败 → 环境错误（不建 PR）" 2 "create" 0 \
        --title "$TITLE_OK" --body-file "$SELFTEST_TMP/good-body.md" --issue 617 \
        --auto-merge --base main --head "$HEAD_OK"
    SELFTEST_FAKE_GH_API_RC=""

    SELFTEST_ISSUE_JSON="issue-auto.json"
    SELFTEST_ALLOW_AUTO_MERGE="true"
    SELFTEST_FAKE_GH_MERGE_RC=1
    selftest_case "arm 失败 → PR 已创建但 exit 4" 4 "create" 1 \
        --title "$TITLE_OK" --body-file "$SELFTEST_TMP/good-body.md" --issue 617 \
        --auto-merge --base main --head "$HEAD_OK"
    SELFTEST_FAKE_GH_MERGE_RC=""

    SELFTEST_ISSUE_JSON=""
    SELFTEST_ALLOW_AUTO_MERGE=""
    selftest_case "--auto-merge 缺 --issue → 参数错误" 2 "create" 0 \
        --title "$TITLE_OK" --body-file "$SELFTEST_TMP/good-body.md" --auto-merge

    # ---- #881：squash 标题（标题 + GitHub 追加的 " (#<PR>)" ≤72）----------------
    # PR 侧只看标题（67 ≤72 全绿），但 GitHub squash 会追加 " (#877)" 7 字符 → main 上
    # 74 字符，红在 subject-length（#874 的 24c442b4 / run 49247865090 实测形态）。
    local TITLE_67 TITLE_65 TITLE_64 PAD
    TITLE_67="fix(#874): MSVC hazard lint 覆盖 C4834（EXPECT_THROW 丢弃 nodiscard 返回值）"
    PAD="$(printf 'x%.0s' $(seq 1 54))"
    TITLE_65="fix(#881): $PAD"
    PAD="$(printf 'x%.0s' $(seq 1 53))"
    TITLE_64="fix(#881): $PAD"

    SELFTEST_ISSUE_JSON="issue-auto.json"
    SELFTEST_ALLOW_AUTO_MERGE="true"
    SELFTEST_FAKE_GH_CREATED_PR="877"
    selftest_case "67 字符标题 + PR #877 → squash 74 → 拒绝且不 arm" 5 "create" 1 \
        --title "$TITLE_67" --body-file "$SELFTEST_TMP/good-body.md" --issue 617 \
        --auto-merge --base main --head "$HEAD_OK"
    if selftest_calls | grep -qx -- "merge"; then
        echo "selftest FAIL [squash 超长不得 arm]" >&2
        fails=$((fails + 1))
    else
        echo "selftest ok [squash 超长不 arm]"
    fi
    # 错误文案必须含实际长度 / 上限 / 可直接复制的缩短标题（AC）
    if grep -q "74 chars (limit 72)" "$SELFTEST_TMP/err" &&
        grep -q "keep the PR title within 65 chars" "$SELFTEST_TMP/err" &&
        grep -q "gh pr edit 877 --title" "$SELFTEST_TMP/err"; then
        echo "selftest ok [squash 拒绝文案含长度/上限/缩短标题]"
    else
        echo "selftest FAIL [squash 拒绝文案缺长度/上限/缩短标题]: $(tail -5 "$SELFTEST_TMP/err")" >&2
        fails=$((fails + 1))
    fi
    # 65 + 7 = 72 恰好通过：不误杀有效上限内的标题
    selftest_case "65 字符标题 + PR #877 → squash 72 → 通过并 arm" 0 "merge" 1 \
        --title "$TITLE_65" --body-file "$SELFTEST_TMP/good-body.md" --issue 617 \
        --auto-merge --base main --head "$HEAD_OK"
    # 4 位 PR 号后缀 8 字符：64 通过、65 拒绝——证明上限是算出来的，不是硬编码 65
    SELFTEST_FAKE_GH_CREATED_PR="1000"
    selftest_case "64 字符标题 + PR #1000 → squash 72 → 通过" 0 "merge" 1 \
        --title "$TITLE_64" --body-file "$SELFTEST_TMP/good-body.md" --issue 617 \
        --auto-merge --base main --head "$HEAD_OK"
    selftest_case "65 字符标题 + PR #1000 → squash 73 → 拒绝" 5 "create" 1 \
        --title "$TITLE_65" --body-file "$SELFTEST_TMP/good-body.md" --issue 617 \
        --auto-merge --base main --head "$HEAD_OK"
    if selftest_calls | grep -qx -- "merge"; then
        echo "selftest FAIL [squash 超长（4 位号）不得 arm]" >&2
        fails=$((fails + 1))
    else
        echo "selftest ok [squash 超长（4 位号）不 arm]"
    fi
    # 不带 --auto-merge 也同样拒绝：PR 终究会以 squash 落 main，不 arm 不是豁免理由
    SELFTEST_FAKE_GH_CREATED_PR="877"
    selftest_case "67 字符标题（未 auto-merge）→ 仍拒绝" 5 "create" 1 \
        --title "$TITLE_67" --body-file "$SELFTEST_TMP/good-body.md" \
        --base main --head "$HEAD_OK"
    SELFTEST_FAKE_GH_CREATED_PR=""

    if [ "$fails" -ne 0 ]; then
        echo "selftest FAILED: $fails case(s)" >&2
        return 1
    fi
    echo "selftest: pr-create guards + auto-merge paths behave as expected"
    return 0
}

TITLE=""
BODY=""
ISSUE=""
AUTO_MERGE=0
SELFTEST=0
SELFTEST_TMP=""
PASSTHRU=()

while [ $# -gt 0 ]; do
    case "$1" in
        --title)
            [ $# -ge 2 ] && [ -n "${2:-}" ] || die "--title needs a non-empty value"
            TITLE="$2"
            shift 2
            ;;
        --body-file)
            [ $# -ge 2 ] && [ -n "${2:-}" ] || die "--body-file needs a non-empty value"
            BODY="$2"
            shift 2
            ;;
        --issue)
            [ $# -ge 2 ] && [ -n "${2:-}" ] || die "--issue needs a non-empty value"
            ISSUE="$2"
            shift 2
            ;;
        --auto-merge)
            AUTO_MERGE=1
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
        --)
            shift
            PASSTHRU+=("$@")
            break
            ;;
        *)
            PASSTHRU+=("$1")
            shift
            ;;
    esac
done

if [ "$SELFTEST" -eq 1 ]; then
    run_selftest
    exit $?
fi

[ -n "$TITLE" ] || die "missing --title"
[ -n "$BODY" ] || die "missing --body-file"
[ -f "$BODY" ] || die "PR body file not found: $BODY"
[ -s "$BODY" ] || die "PR body file is empty: $BODY"

if [ "$AUTO_MERGE" -eq 1 ]; then
    [ -n "$ISSUE" ] || die "--auto-merge needs --issue <n> (which ticket's 拍板记录 authorizes it)"
    case "$ISSUE" in
        ''|*[!0-9]*) die "--issue must be numeric: $ISSUE" ;;
    esac
fi

# 依赖校验：缺 gh / 缺校验脚本属环境错误（2），不要伪装成「守卫失败」(1) 或 exec 的 127
command -v "$GH_BIN" >/dev/null 2>&1 || die "gh not found: $GH_BIN (install gh or set GH)"
[ -f "$SUBJECT_CHECK" ] || die "missing guard script: $SUBJECT_CHECK"
if [ "$AUTO_MERGE" -eq 1 ] && [ ! -f "$LEDGER_CHECK" ]; then
    die "missing ledger script: $LEDGER_CHECK"
fi

PY="$(resolve_python)" || exit $?

# 标题守卫（R1 前缀 / R2 长度 / R3 closing keyword）——不通过则不建 PR
if ! "$PY" "$SUBJECT_CHECK" --subject "$TITLE"; then
    echo "error: PR title failed commit-subject rules; use '<type>(#<issue>): <subject>'" >&2
    exit 1
fi

# 正文守卫（R4 closing keyword）——不通过则不建 PR
if ! "$PY" "$SUBJECT_CHECK" --pr-body-file "$BODY"; then
    echo "error: PR body contains a GitHub auto-close form; drop closing keywords before creating the PR (#495)" >&2
    exit 1
fi

# --auto-merge（#617）：先读该票授权，再校验仓库设置——全部在建 PR **之前**做，
# 避免「PR 建好了却没有 arm」的半成品状态。
MERGE_AUTHORIZATION=""
if [ "$AUTO_MERGE" -eq 1 ]; then
    auth_err="$(mktemp)"
    if ! MERGE_AUTHORIZATION="$("$PY" "$LEDGER_CHECK" --issue "$ISSUE" --authorization 2>"$auth_err")"; then
        cat "$auth_err" >&2
        rm -f "$auth_err"
        echo "error: cannot arm auto-merge: issue #$ISSUE has no recognizable merge authorization" >&2
        echo "       add '- **合并授权**：auto' (conditional merge) or '- **合并授权**：manual'" >&2
        echo "       to the '## 拍板记录' section of #$ISSUE, then re-run" >&2
        echo "       (spec 母票无 PR 落地写 '- **合并授权**：不需要（母票无 PR，不以合并落地）'，" >&2
        echo "       not_required 不走 pr-create/closeout，按 ticket-closeout §6 手工收口)" >&2
        exit 1
    fi
    rm -f "$auth_err"
    case "$MERGE_AUTHORIZATION" in
        auto)
            owner_repo="$("$GH_BIN" repo view --json nameWithOwner --jq .nameWithOwner)" || {
                echo "error: cannot resolve repository for allow_auto_merge check via gh repo view" >&2
                exit 2
            }
            # gh api 失败是环境/权限问题，**不能**折算成「仓库未开 auto-merge」——否则
            # 网络或 token 故障会被伪装成一条要求用户改仓库设置的错误。
            if ! allow_out="$("$GH_BIN" api "repos/$owner_repo" --jq .allow_auto_merge 2>&1)"; then
                echo "error: cannot read allow_auto_merge for $owner_repo via gh api" >&2
                printf '%s\n' "$allow_out" >&2
                echo "       (PR is NOT created yet; fix gh access and re-run)" >&2
                exit 2
            fi
            if [ "$allow_out" != "true" ]; then
                echo "error: auto-merge is disabled for $owner_repo (allow_auto_merge=false)" >&2
                echo "       enable Settings -> General -> Allow auto-merge, then re-run this command" >&2
                echo "       (PR is NOT created yet; nothing to clean up)" >&2
                exit 3
            fi
            ;;
        manual)
            echo "pr-create: merge authorization for #$ISSUE is manual; PR will not be armed" >&2
            ;;
        not_required)
            echo "error: issue #$ISSUE merge authorization is not_required (spec 母票无 PR，不以合并落地);" >&2
            echo "       pr-create --auto-merge is not applicable — spec 母票按 ticket-closeout §6 手工收口，不要走 PR/closeout" >&2
            echo "       (PR is NOT created yet; nothing to clean up)" >&2
            exit 1
            ;;
        *)
            echo "error: unexpected merge authorization '$MERGE_AUTHORIZATION'; expected auto / manual / not_required" >&2
            exit 2
            ;;
    esac
fi

# 建 PR：输出原样打印（gh 把 URL 打在 stdout），非 0 退出码原样透传。
create_out="$("$GH_BIN" pr create --title "$TITLE" --body-file "$BODY" "${PASSTHRU[@]}")"
create_rc=$?
if [ "$create_rc" -ne 0 ]; then
    exit "$create_rc"
fi
printf '%s\n' "$create_out"

# #881：PR 编号只有建完才知道，而 GitHub squash 合并会在标题后追加 " (#<n>)"。用**实际编号**
# 校验 compose 后的 subject（与 R2 同口径 ≤72）：超长就不 arm——否则 auto-merge 会把超限
# subject 送上 main（#837 的 d0a0dc05 75 字符、#874 的 24c442b4 74 字符两次 main 红，PR 侧全绿）。
pr_number="$(printf '%s\n' "$create_out" | sed -n 's#.*/pull/\([0-9][0-9]*\).*#\1#p' | tail -n 1)"
if [ -z "$pr_number" ]; then
    echo "error: cannot parse the PR number from gh pr create output; cannot verify the squash title" >&2
    echo "       (the PR itself was created; check it with: gh pr view --json number,title)" >&2
    exit 2
fi
squash_out="$(mktemp)"
if ! "$PY" "$SUBJECT_CHECK" --squash-pr "$pr_number" --subject "$TITLE" >"$squash_out"; then
    squash_suggestion="$(sed -n 's/^squash-title-suggestion: //p' "$squash_out")"
    rm -f "$squash_out"
    echo "error: PR #$pr_number was created, but squash-merging it would put a >72-char subject" >&2
    echo "       on main (GitHub appends ' (#$pr_number)' to the PR title; see the lengths above)" >&2
    if [ -n "$squash_suggestion" ]; then
        echo "       shortened title: $squash_suggestion" >&2
        echo "       fix it: gh pr edit $pr_number --title \"$squash_suggestion\"" >&2
    fi
    if [ "$AUTO_MERGE" -eq 1 ] && [ "$MERGE_AUTHORIZATION" = "auto" ]; then
        echo "       auto-merge NOT armed; after fixing the title: gh pr merge $pr_number --auto --squash" >&2
    else
        echo "       fix the title before merging this PR" >&2
    fi
    exit 5
fi
rm -f "$squash_out"

# arm auto-merge（仅 auto 授权；manual 授权在上面已明确跳过）
if [ "$AUTO_MERGE" -eq 1 ] && [ "$MERGE_AUTHORIZATION" = "auto" ]; then
    if ! "$GH_BIN" pr merge "$pr_number" --auto --squash; then
        echo "error: failed to arm auto-merge on PR #$pr_number (the PR itself is created and valid)" >&2
        echo "       fix the error above, then run: gh pr merge $pr_number --auto --squash" >&2
        exit 4
    fi
    echo "pr-create: auto-merge armed on PR #$pr_number (merges when CI green + review converged)"
fi
