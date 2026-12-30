#!/usr/bin/env bash
# issue-create.sh — 建 issue 的唯一入口：先校验正文（拍板记录 + AC），再执行 gh issue create（#617）
#
# 为什么需要（#574–#588 波复盘，#617）：13 张实现票里 **11 张**正文没有 `## 拍板记录`，
# 收尾只能退回「问合并授权」；夜间四票 ask 合计 45.7 ks = 74% 墙钟。规则（R4）与脚本
# （`check_ledger.py`）都在，但检查发生在**收尾时**——那时人可能已经不在。开票时用户/作者
# 还在场，把「拍板记录 + 验收标准」变成开票的硬前置，比事后报警便宜一个量级。
#
# 用法:
#   ./scripts/issue-create.sh --title "chore: ..." --body-file .cache/issue-617.md \
#       --label ready-for-agent
#   ./scripts/issue-create.sh --title "..." --body-file child.md --parent 491 --blocked-by 490
#   ./scripts/issue-create.sh --title "..." --body $'## 验收标准\n\n- [ ] x\n\n## 拍板记录\n\n- **合并授权**：auto\n'
#   ./scripts/issue-create.sh --label wayfinder:map --no-guard --title "..." --body-file ...
#       # --no-guard：仅非实现类 issue（wayfinder 地图 / 票等本就没有拍板记录与 AC 的决策产物）；
#       #   实现票 / 复盘硬化票**不得**使用（它会跳过下面的正文守卫，并打印提醒）。
#   ./scripts/issue-create.sh --template     # 打印默认模板（含拍板记录 / AC / 关单纪律）
#   ./scripts/issue-create.sh --selftest
#
# 行为:
#   1) `--body-file <path>` / `--body <text>` 二选一；`--title` 必填
#   2) 正文校验复用 `python3 scripts/check_ledger.py --validate-body`（与 R4 同口径的
#      单一实现）：非空 `## 拍板记录` + 至少一条 `- [ ]` AC；`--no-guard` 例外跳过
#   3) 通过才 `gh issue create --title ... --body-file ... "$@"`（其余参数原样透传：
#      `--label` / `--parent` / `--blocked-by` / `--assignee` 等）
#   4) 带 `--parent` 建子票成功后在 stderr 打印 design-close handoff 提醒（#806）：
#      拆票 → 实现是停点边界，`docs/agents/dev-loop.md`「拆票 → 实现交接」要求停之前
#      先写 `.cache/handoff/$(date +%F)-design-close.md`；提醒出现在建票后的同一轮，
#      比「会话开头读过的规则」更靠近停点（#786 设计会话读了规则仍在 4.5h 末尾漏写）
#   5) 失败 → exit 1，并打印默认模板（含「## 拍板记录」与「验收标准」两段）
#
# 退出码: 0=issue 已创建; 1=正文守卫失败; 2=参数/环境错误; 其余=gh issue create 的原样退出码
#
# 环境变量: GH（默认 gh，与 pr-create.sh 一致；selftest 用假 gh）。

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SCRIPT="$ROOT/scripts/issue-create.sh"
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

# 默认模板：开票时复制这份，缺「## 拍板记录」或 AC 都会被守卫拒绝（#617）。
# 合并授权写 `auto`（CI 绿 + 双轴审查通过即合并关单）、`manual`（先不合并，PR 留给用户审），
# 或（spec 母票无 PR 落地）`不需要（母票无 PR，不以合并落地）`（解析为 not_required，不走 closeout）；
# closeout.sh 读这个 token 决定是否 arm auto-merge，free-text 会被判成「无法识别」。
issue_template() {
    cat <<'TEMPLATE'
## 背景

<为什么做：来源 / 复盘票号 / ADR 决策号；一句话说清要解决的问题>

## What to build

<要交付的行为，按需拆小节>

## 验收标准

- [ ] <可验证的一条（测试名 / 命令 / 可观察行为）>

## 拍板记录

- **来源**：<#NNN 复盘 / 用户当面拍板 / ADR NNNN 决策 N>
- **合并授权**：auto（CI 绿 + 双轴审查通过即合并关单；要自己看 PR 时改成 manual；spec 母票无 PR 落地改成 不需要（母票无 PR，不以合并落地））
- **关单纪律**：AC 全部勾选后才关闭；确需真机 / 人工验证的项标 `- [ ] ⏳`
- **父票**：Part of #NNN（无母票删掉本行）
TEMPLATE
}

# --selftest：临时目录 + 假 gh，验证「合法正文才调 gh / 缺段拒建 / 参数透传」（不联网）。
run_selftest() {
    local tmp fails=0
    tmp="$(mktemp -d)"
    # shellcheck disable=SC2064
    trap "rm -rf '$tmp'" RETURN
    mkdir -p "$tmp/bin"
    cat >"$tmp/bin/gh" <<'FAKE_GH'
#!/usr/bin/env bash
printf '%s\n' "$@" >"${FAKE_GH_ARGS:?}"
echo "https://example.invalid/issues/1"
exit "${FAKE_GH_RC:-0}"
FAKE_GH
    chmod +x "$tmp/bin/gh"

    printf '## 验收标准\n\n- [ ] 第一条\n\n## 拍板记录\n\n- **合并授权**：auto\n' \
        >"$tmp/good-body.md"
    printf '## 验收标准\n\n- [ ] 第一条\n' >"$tmp/no-ledger-body.md"
    printf '## 拍板记录\n\n- **合并授权**：auto\n' >"$tmp/no-ac-body.md"

    # 跑一次 issue-create：<名称> <期望 rc> <gh 是否应被调用 0|1> <参数...>
    _case() {
        local name="$1" want_rc="$2" want_gh="$3"
        shift 3
        rm -f "$tmp/gh-args"
        (
            export PATH="$tmp/bin:$PATH"
            export FAKE_GH_ARGS="$tmp/gh-args"
            export GH="$tmp/bin/gh"
            "$SCRIPT" "$@"
        ) >"$tmp/out" 2>"$tmp/err"
        local rc=$?
        local called=0
        [ -f "$tmp/gh-args" ] && called=1
        if [ "$rc" -ne "$want_rc" ] || [ "$called" -ne "$want_gh" ]; then
            echo "selftest FAIL [$name]: rc=$rc (want $want_rc), gh-called=$called (want $want_gh)" >&2
            printf '  stderr=%s\n' "$(cat "$tmp/err" 2>/dev/null)" >&2
            fails=$((fails + 1))
            return
        fi
        echo "selftest ok [$name]"
    }

    _case "合法正文 → 建 issue" 0 1 \
        --title "chore: selftest issue" --body-file "$tmp/good-body.md" \
        --label ready-for-agent
    # 参数透传：gh 必须收到 --label 等未知参数（原样进 passthru）
    if [ -f "$tmp/gh-args" ] && grep -qx -- "--label" "$tmp/gh-args" &&
        grep -qx -- "ready-for-agent" "$tmp/gh-args"; then
        echo "selftest ok [参数透传]"
    else
        echo "selftest FAIL [参数透传]: gh did not receive --label ready-for-agent" >&2
        fails=$((fails + 1))
    fi

    _case "缺拍板记录 → 拒建" 1 0 \
        --title "chore: selftest issue" --body-file "$tmp/no-ledger-body.md"
    _case "缺 AC → 拒建" 1 0 \
        --title "chore: selftest issue" --body-file "$tmp/no-ac-body.md"
    _case "缺参数 → 参数错误" 2 0 --title "chore: selftest issue"
    _case "--template → 打印模板且不建 issue" 0 0 --template
    _case "--help → 打印用法且不建 issue" 0 0 --help

    # 错误信息必须含模板（开票者能直接照着补段）；用拒建用例的 stderr 检查。
    rm -f "$tmp/gh-args"
    (
        export PATH="$tmp/bin:$PATH"
        export FAKE_GH_ARGS="$tmp/gh-args"
        export GH="$tmp/bin/gh"
        "$SCRIPT" --title "chore: selftest issue" --body-file "$tmp/no-ledger-body.md"
    ) >/dev/null 2>"$tmp/err" || true
    if grep -q '^## 拍板记录' "$tmp/err" && grep -q '^## 验收标准' "$tmp/err"; then
        echo "selftest ok [拒绝时打印模板]"
    else
        echo "selftest FAIL [拒绝时必须打印含拍板记录 / 验收标准的模板]" >&2
        fails=$((fails + 1))
    fi

    # 内联 --body 与 --body-file 同口径（都走同一份校验）。
    _case "内联 --body 合法 → 建 issue" 0 1 \
        --title "chore: selftest issue" \
        --body $'## 验收标准\n\n- [ ] 第一条\n\n## 拍板记录\n\n- **合并授权**：auto\n'

    # design-close handoff 提醒（#806）：带 --parent（拆票）建票成功才打印；普通建票不打印。
    rm -f "$tmp/gh-args"
    (
        export PATH="$tmp/bin:$PATH"
        export FAKE_GH_ARGS="$tmp/gh-args"
        export GH="$tmp/bin/gh"
        "$SCRIPT" --title "chore: selftest child" --body-file "$tmp/good-body.md" --parent 491
    ) >/dev/null 2>"$tmp/err"
    if grep -q "design-close" "$tmp/err"; then
        echo "selftest ok [--parent 建子票后打印 design-close 提醒]"
    else
        echo "selftest FAIL [--parent 建子票后必须打印 design-close 提醒（#806）]" >&2
        fails=$((fails + 1))
    fi
    rm -f "$tmp/gh-args"
    (
        export PATH="$tmp/bin:$PATH"
        export FAKE_GH_ARGS="$tmp/gh-args"
        export GH="$tmp/bin/gh"
        "$SCRIPT" --title "chore: selftest issue" --body-file "$tmp/good-body.md"
    ) >/dev/null 2>"$tmp/err"
    if grep -q "design-close" "$tmp/err"; then
        echo "selftest FAIL [无 --parent 的普通建票不应打印 design-close 提醒]" >&2
        fails=$((fails + 1))
    else
        echo "selftest ok [无 --parent 不打印提醒]"
    fi

    # 提醒只在建票成功时打印：gh 返回非 0 且带 --parent 时必须静默（#806 standards 审查 finding）。
    rm -f "$tmp/gh-args"
    (
        export PATH="$tmp/bin:$PATH"
        export FAKE_GH_ARGS="$tmp/gh-args"
        export GH="$tmp/bin/gh"
        export FAKE_GH_RC=1
        "$SCRIPT" --title "chore: selftest child" --body-file "$tmp/good-body.md" --parent 491
    ) >/dev/null 2>"$tmp/err"
    rc=$?
    if [ "$rc" -eq 1 ] && ! grep -q "design-close" "$tmp/err"; then
        echo "selftest ok [gh 建票失败时不打印 design-close 提醒]"
    else
        echo "selftest FAIL [gh 建票失败(rc=$rc)时不得打印 design-close 提醒]" >&2
        fails=$((fails + 1))
    fi

    # --no-guard：非实现类 issue（wayfinder 地图 / 票）显式跳过正文守卫并打印提醒。
    _case "--no-guard → 跳过正文守卫仍建 issue" 0 1 \
        --title "wayfinder: selftest map" --body-file "$tmp/no-ledger-body.md" --no-guard
    if grep -q "body guard skipped" "$tmp/err"; then
        echo "selftest ok [--no-guard 打印跳过提醒]"
    else
        echo "selftest FAIL [--no-guard 必须打印跳过提醒（防止实现票误用）]" >&2
        fails=$((fails + 1))
    fi

    [ "$fails" -eq 0 ] || {
        echo "selftest FAILED: $fails case(s)" >&2
        return 1
    }
    echo "selftest: issue body guard + passthrough behave as expected"
    return 0
}

TITLE=""
BODY_FILE=""
BODY_TEXT=""
SELFTEST=0
TEMPLATE=0
NO_GUARD=0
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
            BODY_FILE="$2"
            shift 2
            ;;
        --body)
            [ $# -ge 2 ] && [ -n "${2:-}" ] || die "--body needs a non-empty value"
            BODY_TEXT="$2"
            shift 2
            ;;
        --selftest)
            SELFTEST=1
            shift
            ;;
        --template)
            TEMPLATE=1
            shift
            ;;
        --no-guard)
            NO_GUARD=1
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

if [ "$TEMPLATE" -eq 1 ]; then
    issue_template
    exit 0
fi

[ -n "$TITLE" ] || die "missing --title"
if [ -n "$BODY_FILE" ] && [ -n "$BODY_TEXT" ]; then
    die "--body-file and --body are mutually exclusive"
fi
[ -n "$BODY_FILE" ] || [ -n "$BODY_TEXT" ] || die "missing --body-file or --body"

TMP_BODY=""
cleanup() {
    [ -n "$TMP_BODY" ] && rm -f "$TMP_BODY"
}
trap cleanup EXIT

if [ -z "$BODY_FILE" ]; then
    TMP_BODY="$(mktemp)"
    printf '%s\n' "$BODY_TEXT" >"$TMP_BODY"
    BODY_FILE="$TMP_BODY"
fi
[ -f "$BODY_FILE" ] || die "issue body file not found: $BODY_FILE"
[ -s "$BODY_FILE" ] || die "issue body file is empty: $BODY_FILE"

command -v "$GH_BIN" >/dev/null 2>&1 || die "gh not found: $GH_BIN (install gh or set GH)"
[ -f "$LEDGER_CHECK" ] || die "missing ledger script: $LEDGER_CHECK"

PY="$(resolve_python)" || exit $?

# 正文守卫（#617）：与 check_ledger.py R4 同一份判据——非空拍板记录 + 至少一条 AC。
# `--no-guard` 只给非实现类 issue（wayfinder 地图 / 票）：显式跳过并打印提醒，防止误用。
if [ "$NO_GUARD" -eq 1 ]; then
    echo "issue-create: body guard skipped by --no-guard; only for non-implementation issues" >&2
elif ! "$PY" "$LEDGER_CHECK" --validate-body "$BODY_FILE"; then
    echo "error: issue body rejected; use the template below and fill the 拍板记录 + 验收标准 sections" >&2
    echo "----" >&2
    issue_template >&2
    exit 1
fi

"$GH_BIN" issue create --title "$TITLE" --body-file "$BODY_FILE" "${PASSTHRU[@]}"
rc=$?
# design-close handoff 提醒（#806）：`--parent` 表明这是拆票阶段（建子票），建票之后紧接
# 停点。提醒放在这里而不是只写在 dev-loop.md 里：规则在会话开头读、停点却在几小时后，
# #786 设计会话读了 dev-loop（13:54）仍在 18:29 收尾时漏写交接（2026-12-12 retro 证据）。
if [ "$rc" -eq 0 ] && printf '%s\n' "${PASSTHRU[@]}" | grep -qE -- '^--parent(=|$)'; then
    echo "reminder: 本批拆票完成后先写设计→实现交接再停——.cache/handoff/\$(date +%F)-design-close.md（三项必备与判据见 docs/agents/dev-loop.md「拆票 → 实现交接」）" >&2
fi
exit "$rc"
