#!/usr/bin/env python3
"""check_commit_subject.py — 提交标题（subject）形态校验：前缀 + 票号 + GitHub auto-close 禁用词

为什么需要（#265，复盘 #246/#258/#260）：两条纪律在提交标题上正面冲突，冲突的代价是
**关闭评论被静默丢弃**。

    check-push-scope.sh 要求区间内每个非 merge commit 的 subject 含 `#<issue>`
    GitHub 把 `close`/`fix`/`resolve` + `#N` 当 closing keyword 解析

于是 `fix: #246 第 1 轮审查收敛` 这种完全合规的标题，在 PR 合并的一瞬间由 GitHub 关掉
#246；紧接着按 ticket-closeout §6 跑 `gh issue close 246 --comment "..."`，只会得到
`! Issue ... is already closed`——**评论从未发出**。实测 #246（合并后 2s 关闭，
closed_by.commit_id = dbf1ef3）、#260、#243 三票同形态；#260 的补充评论开头甚至写着
「本票被 GitHub 按 `fix:` 提交关键字自动关闭」，说明当时的操作者把它当成了偶发。

治本的做法是让「含票号」与「不触发 auto-close」同时成立：**票号写进作用域**
`fix(#246): ...`。GitHub 的 closing keyword 解析要求关键字后紧跟空白/冒号再接 `#N`，
括号形态不匹配；而 check-push-scope 的正则 `#<issue>([^0-9]|$)` 照样命中。

规则：

  R1 prefix          subject 必须匹配 `<type>[(scope)]!?: <描述>`，type 取仓库白名单
  R2 subject-length  subject 长度不超过 72 字符（GitHub/Git 日志可读性；与 R1/R3/R4 同级，违规即 exit 1）
  R3 closing-keyword subject 含 auto-close 形态（见下）→ 违规
  R4 pr-body-closing PR 正文含 auto-close 形态（#316 AC4）→ 违规
  R5 double-prefix   subject 的描述部分又以类型前缀开头（`chore(#N): feat(#M): ...` /
                     `chore(#N): feat: ...`）→ 违规（#863）

R3 的正则刻意写得比 GitHub 实际解析**更严**（不区分大小写、容忍 `fixes #1, #2` 这类
列表），因为本检查的目标是让作者改标题，不是复刻 GitHub 的解析器；宁可多报一条让人
加作用域，也不要漏报一次静默吞评论。

R4 的由来（#316 AC4）：#301–#303 波的 5 个 PR 里 3 个正文写了 `Closes #N`
（#313 `Closes #301`、#314 `Closes #302`、#315 `Closes #303`），#301 的关闭评论因此被
GitHub 自动关闭吞掉、事后补发。教训写在 #301 的评论里，却没有变成检查——R3 只管**提交
标题**，PR 正文是另一个面（`ci.yml` 里此前 `grep -c 'pull_request.body'` = 0）。
R4 与 R3 共用同一个 `CLOSING_KEYWORD_RE`（单一真相源），逐行报行号。

R5 的由来（#863）：`closeout.sh` 的 PR 标题派生只认 `<type>: <subject>` 字面前缀，而本仓
子票标题的实际形态是 `<type>(#<母票>): <主题>`，于是派生落到 `*)` 兜底、产出
`chore(#846): refactor(#842): 数据管理页骨架`——40 个字符里两个类型前缀，读者无法判断
哪个类型是真的（#860 / #861 实际合并成了这样）。R1/R3 都放行这个形态（scope 允许 `#`），
所以守卫必须在「描述部分是否又以类型前缀开头」这个面上补一条。R5 刻意极窄：只拒
`<type>(#N): <type>(#M): …` 与 `<type>(#N): <type>: …`，描述里只是**出现**类型词
（如「把标题改成 feat(#N) 形态」）不命中，零误伤。

`--squash-pr <n>`（#881）：GitHub squash 合并把 main 的提交标题写成 `<PR 标题> (#<PR 号>)`，
后缀 7–8 字符是**追加**的。只校验 PR 标题本身（≤72）会出现「PR 侧全绿 / 合并后 main 红」
（#837 的 `d0a0dc05` 75 字符、#874 的 `24c442b4` 74 字符）。该入口对 compose 后的 subject
跑同一套规则（长度仍 ≤72），供 `pr-create.sh` 建完 PR 后、`closeout.sh` arm 前调用。

用法:
  python3 scripts/check_commit_subject.py --range origin/main..HEAD   # CI 用：逐 commit 校验
  python3 scripts/check_commit_subject.py --message-file .git/COMMIT_EDITMSG  # hook 用
  python3 scripts/check_commit_subject.py --subject "fix(#265): x"    # 单条
  python3 scripts/check_commit_subject.py --squash-pr 877 --subject "fix(#874): x"
                                                       # PR 标题 + GitHub squash 后缀 (#881)
  python3 scripts/check_commit_subject.py --pr-body-file body.md      # PR 正文（CI / 本地）
  python3 scripts/check_commit_subject.py --selftest

退出码: 0=通过, 1=有违规, 2=参数/环境错误
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys

TYPES = (
    "fix",
    "feat",
    "refactor",
    "docs",
    "test",
    "chore",
    "perf",
    "style",
    "build",
    "ci",
)

TYPES_ALT = "|".join(TYPES)

# `<type>` / `<type>(<scope>)` / `<type>!` / `<type>(<scope>)!` + `: ` + 非空描述。
# scope 允许含 `#`，因为本仓把票号写进作用域（fix(#246): ...）。
PREFIX_RE = re.compile(
    r"^(?P<type>" + TYPES_ALT + r")(?:\((?P<scope>[^()\s]+)\))?!?: \S"
)

# R5（#863）：描述部分又以类型前缀开头。只认两种叠加形态（第二个前缀带 `#N` 作用域，或
# 裸 `<type>:`），且必须紧跟 `: `——比 R1 更窄，避免把「描述里提到某个类型」误判成违规。
DOUBLE_PREFIX_RE = re.compile(
    r"^(?:" + TYPES_ALT + r")(?:\([^()\s]+\))!?: "
    r"(?:" + TYPES_ALT + r")(?:\(#[0-9]+\))?: "
)

# auto-close 形态：closing keyword 后（可隔着标点/空白/逗号列表）跟 `#N`。
# 覆盖：`fix: #246 x`、`Fixes #246`、`close #1, #2`、`resolved #7`。
CLOSING_KEYWORD_RE = re.compile(
    r"(?i)\b(?:close[sd]?|fix(?:e[sd])?|resolve[sd]?)\b[:;,.\s-]*#\d+"
)

SKIP_SUBJECT_PREFIXES = ("Merge ", "Revert ", "fixup! ", "squash! ")

MAX_SUBJECT_LEN = 72


def check_subject(subject: str) -> list[tuple[str, str]]:
    """返回 [(rule, message), ...]。subject 为单行提交标题。"""
    violations: list[tuple[str, str]] = []

    for prefix in SKIP_SUBJECT_PREFIXES:
        if subject.startswith(prefix):
            return violations

    match = PREFIX_RE.match(subject)
    if match is None:
        violations.append((
            "prefix",
            "subject must match '<type>[(<scope>)]!: <description>' with type in "
            + "/".join(TYPES)
            + f"; got {subject!r}",
        ))

    double = DOUBLE_PREFIX_RE.match(subject)
    if double is not None:
        violations.append((
            "double-prefix",
            f"subject stacks two type prefixes ({double.group(0).strip()!r}); keep exactly one "
            "'<type>(#<n>): <subject>' prefix and move the rest into the description (#863)",
        ))

    # R3 与 R1 独立：即使前缀不合法也要报 auto-close 形态（两者修复动作不同）。
    closing = CLOSING_KEYWORD_RE.search(subject)
    if closing is not None:
        scope_form = "fix(#<issue>): <描述>"
        violations.append((
            "closing-keyword",
            f"subject contains GitHub auto-close form {closing.group(0)!r}; merging the PR "
            "would close the issue before the close comment can be posted, silently "
            f"dropping it. Move the issue number into the scope: '{scope_form}'",
        ))

    if len(subject) > MAX_SUBJECT_LEN:
        violations.append((
            "subject-length",
            f"subject is {len(subject)} chars (limit {MAX_SUBJECT_LEN})",
        ))

    return violations


def render(violations: list[tuple[str, str]], subject: str) -> int:
    for rule, message in violations:
        print(f"commit-subject/{rule}: {message}", file=sys.stderr)
    if violations:
        print(f"FAIL: {len(violations)} commit subject violation(s) in: {subject}",
              file=sys.stderr)
        return 1
    return 0


# ---------------------------------------------------------------------------
# squash 形态（#881）：GitHub squash 合并把 PR 标题写成 `<标题> (#<PR 号>)`，那 7–8 个字符
# 是**追加**的。PR 侧此前只校验标题本身（≤72），于是「PR 绿 / 合并后 main 红」成为结构性
# 缺口：#837 的 d0a0dc05 75 字符、#874 的 24c442b4 74 字符，两次都红在 main 的
# `Commit Message Check (prefix)` → subject-length（required `CI gate` 同步红），PR 侧全绿。
# 真正的约束对象是「标题 + 后缀」，所以 PR 标题的有效上限 = 72 − len(" (#<PR>)")
# （当前 3 位号 = 65，4 位号 = 64）。调用方（pr-create.sh 建 PR 后、closeout.sh arm 前）
# 在**实际 PR 号**上跑这一条，就能在建 PR 时而不是合并后发现。
# ---------------------------------------------------------------------------

SQUASH_SUFFIX_TEMPLATE = " (#{})"


def squash_suffix(pr_number: int) -> str:
    """GitHub squash 合并给 PR 标题追加的后缀（含前导空格）。"""
    return SQUASH_SUFFIX_TEMPLATE.format(pr_number)


def squash_title_budget(pr_number: int) -> int:
    """PR 标题在给定 PR 号下的有效上限（= MAX_SUBJECT_LEN − 后缀长度）。"""
    return MAX_SUBJECT_LEN - len(squash_suffix(pr_number))


def shorten_squash_title(title: str, pr_number: int) -> str:
    """把 PR 标题机械截断到有效上限，供调用方打印「可直接复制」的候选。"""
    return title[: squash_title_budget(pr_number)].rstrip()


def check_squash_subject(title: str, pr_number: int) -> tuple[list[tuple[str, str]], str]:
    """校验 `<title> (#<pr_number>)`，返回 (violations, composed)。

    长度规则与 R2 同口径（≤ MAX_SUBJECT_LEN），但判定对象是 compose 之后的 subject——
    那才是 main CI 实际看见的那一条。其余规则（前缀 / closing keyword / 双前缀）也在
    composed 上复用 `check_subject`（单一实现，不复制一份正则）；长度则换成带分解的
    可操作文案：PR 标题多少字符 + 后缀多少字符 = 超限多少。

    merge / revert / fixup 前缀与 `check_subject` 同样跳过（main CI 的 `--range` 也跳过它们，
    例如 GitHub 为回滚自动生成的 `Revert "…"` 标题），避免此处比 main CI 更严而产生误拒。
    """
    composed = title + squash_suffix(pr_number)
    if any(composed.startswith(prefix) for prefix in SKIP_SUBJECT_PREFIXES):
        return [], composed
    violations = [
        (rule, message)
        for rule, message in check_subject(composed)
        if rule != "subject-length"
    ]
    if len(composed) > MAX_SUBJECT_LEN:
        suffix = squash_suffix(pr_number)
        violations.append((
            "subject-length",
            f"squash subject is {len(composed)} chars (limit {MAX_SUBJECT_LEN}): PR title "
            f"{len(title)} chars + GitHub suffix {suffix!r} ({len(suffix)} chars); "
            f"keep the PR title within {squash_title_budget(pr_number)} chars",
        ))
    return violations, composed


def render_squash(violations: list[tuple[str, str]], composed: str, title: str,
                  pr_number: int) -> int:
    """逐条打印 squash 形态违规；失败时在 stdout 打印可直接复制的缩短标题。"""
    for rule, message in violations:
        print(f"commit-subject/{rule}: {message}", file=sys.stderr)
    if not violations:
        print(f"OK: squash subject {len(composed)} chars (limit {MAX_SUBJECT_LEN}): {composed}")
        return 0
    print(f"FAIL: {len(violations)} squash subject violation(s) in: {composed}", file=sys.stderr)
    if any(rule == "subject-length" for rule, _ in violations):
        print(f"squash-title-suggestion: {shorten_squash_title(title, pr_number)}")
    return 1


def check_pr_body(body: str) -> list[tuple[int, str]]:
    """PR 正文里每一处 auto-close 形态 -> [(1-based 行号, 命中的片段)]。

    R4（#316 AC4）：PR 正文与提交标题是同一个 GitHub auto-close 面。正文里一句
    `Closes #301` 会让合并瞬间关掉 #301，§6 的「先评论后关闭」两步法就只剩
    `! Issue ... is already closed`——评论从未发出。规则复用 `CLOSING_KEYWORD_RE`，
    不另写一套正则（两套必然漂移）。
    """
    hits: list[tuple[int, str]] = []
    for lineno, line in enumerate(body.splitlines(), start=1):
        match = CLOSING_KEYWORD_RE.search(line)
        if match is not None:
            hits.append((lineno, match.group(0)))
    return hits


def render_pr_body(hits: list[tuple[int, str]]) -> int:
    """逐行打印 R4 命中；有命中返回 1。"""
    if not hits:
        print("OK: PR body has no GitHub auto-close form")
        return 0
    for lineno, fragment in hits:
        print(
            f"commit-subject/pr-body-closing:line {lineno}: PR body contains GitHub "
            f"auto-close form {fragment!r}; merging would close the issue before the "
            "close comment can be posted, silently dropping it. Post the close comment "
            "before merging, or drop the closing keyword from the PR body",
            file=sys.stderr,
        )
    print(
        f"FAIL: {len(hits)} GitHub auto-close form(s) in the PR body (line(s): "
        + ", ".join(str(lineno) for lineno, _ in hits)
        + ")",
        file=sys.stderr,
    )
    return 1


def subjects_from_range(rev_range: str) -> list[tuple[str, str]]:
    """`base..head` 内的非 merge commit -> [(sha, subject), ...]。"""
    out = subprocess.run(
        ["git", "log", "--no-merges", "--format=%H%x09%s", rev_range],
        capture_output=True,
        text=True,
    )
    if out.returncode != 0:
        raise RuntimeError(f"git log failed for {rev_range!r}: {out.stderr.strip()}")
    rows = []
    for line in out.stdout.splitlines():
        if not line.strip():
            continue
        sha, _, subject = line.partition("\t")
        rows.append((sha, subject))
    return rows


def read_message_file(path: str) -> str:
    """取 COMMIT_EDITMSG 的首个非空、非注释行作为 subject。"""
    with open(path, encoding="utf-8", errors="replace") as fh:
        for line in fh:
            stripped = line.strip()
            if not stripped or stripped.startswith("#"):
                continue
            return stripped
    return ""


# ---------------------------------------------------------------------------
# selftest：规则本身也会写错（同 check_json_vendor_version.py 的理由）。
# 每条样本是 (subject, 期望违规规则集合)；精确集合相等，既挡漏报也挡"塌缩成永远同一条"。
# ---------------------------------------------------------------------------
SELFTEST_CASES: list[tuple[str, set[str]]] = [
    # 本轮的根因：完全合规但会触发 auto-close
    ("fix: #246 第 1 轮审查收敛（恒真断言）", {"closing-keyword"}),
    ("fix: #260 第 1 轮审查收敛", {"closing-keyword"}),
    # 治本形态：票号进作用域
    ("fix(#246): 第 1 轮审查收敛（恒真断言）", set()),
    ("feat(#246): 委托垂直切片", set()),
    ("chore(#265): 复盘护栏硬化", set()),
    # 中文全角括号里带票号：不触发 auto-close（关键字后不是 #N 紧邻）
    ("feat: 委托垂直切片（#246）", set()),
    # 其它 closing keyword 变体
    ("docs: closes #246", {"closing-keyword"}),
    # 大写的 "Fixes #246" 同时缺合法前缀（白名单全是小写），两条都该报——这正是精确
    # 集合相等断言的价值：用 `expected <= got` 会漏掉"前缀规则整体失效"这种退化。
    ("Fixes #246 and #247", {"closing-keyword", "prefix"}),
    ("fix: Fixes #246 and #247", {"closing-keyword"}),
    ("chore: resolve #9", {"closing-keyword"}),
    ("test: fixed #13", {"closing-keyword"}),
    # 关键字但没票号 -> 不是 auto-close
    ("fix: 修复登录失败", set()),
    ("fix: fixed the resolver", set()),
    # 前缀缺失
    ("委托垂直切片", {"prefix"}),
    ("Fix: 大写前缀", {"prefix"}),
    # merge/revert/fixup 跳过
    ("Merge pull request #263 from ockham001/feat/issue-246", set()),
    ("Revert \"feat(#246): 委托垂直切片\"", set()),
    ("fixup! fix(#246): x", set()),
    # 双前缀（#863）：PR 标题兜底把 issue 标题原样拼在 `chore(#N): ` 后面，两个类型前缀
    # 叠加。只拒「描述部分又以类型前缀开头」的两种形态，两种都该报。
    ("chore(#846): refactor(#842): 数据管理页骨架", {"double-prefix"}),
    ("chore(#851): feat(#842): 数据提供商凭据页列表化", {"double-prefix"}),
    ("chore(#999): feat: 数据提供商凭据页列表化", {"double-prefix"}),
    # 类型词出现在描述里但不是「描述以类型前缀开头」→ 零误伤，保持合法。
    ("fix(#863): closeout.sh 的 PR 标题派生把 squash 标题降级成 chore", set()),
    ("docs(#863): 说明 chore(#846): 这类双前缀为什么违规", set()),
    # 超长
    ("feat(#265): " + "x" * 70, {"subject-length"}),
]


PR_BODY_SELFTEST_CASES: list[tuple[str, int]] = [
    # R4（#316 AC4）：与 R3 同一个正则，但按行号逐处报。
    ("## 摘要\n\nCloses #301\n", 1),
    ("body\n\nCloses #301\nCloses #302\n", 2),
    ("no keyword here\n\nRelated to #301\n", 0),
    ("Closes #301 before the close comment is posted\n", 1),
    # 括号形态与全角括号不触发（与 R3 同一口径）。
    ("fix(#301): x\n", 0),
    ("feat: 收口（#303）\n", 0),
    # 大小写与列表形态同样命中（正则刻意比 GitHub 更严）。
    ("FIXES #7, #8\n", 1),
]


# squash 形态（#881）：GitHub squash 合并后的 main subject 是 `<PR 标题> (#<PR 号>)`，
# 后缀是**追加**的——所以「≤72」的真正约束对象是 title + 后缀。列 = (PR 标题, PR 号, 期望规则集合)。
SQUASH_SELFTEST_CASES: list[tuple[str, int, set[str]]] = [
    # 真实回归：#874 的 67 字符标题 + " (#877)" = 74，main run 49247865090 红在 subject-length。
    ("fix(#874): MSVC hazard lint 覆盖 C4834（EXPECT_THROW 丢弃 nodiscard 返回值）", 877, {"subject-length"}),
    # 65 + 7 = 72 恰好通过——3 位 PR 号时标题的有效上限就是 65。
    ("fix(#881): " + "x" * 54, 877, set()),
    # 4 位 PR 号的后缀是 8 字符，有效上限降到 64（不能把 65 硬编码进守卫）。
    ("fix(#881): " + "x" * 53, 1000, set()),
    ("fix(#881): " + "x" * 54, 1000, {"subject-length"}),
    # 非长度规则在 squash 形态上同样成立：main CI 看到的就是这一条 subject。
    ("自由文本标题", 877, {"prefix"}),
    ("fix: #881 closing", 877, {"closing-keyword"}),
    # merge / revert / fixup 前缀在 R2 面上被跳过（与 main CI 的 --range 同口径）：
    # GitHub 回滚 PR 会自动生成 `Revert "…"` 标题，不能在这里比 main CI 更严。
    ('Revert "feat(#246): ' + "x" * 70 + '"', 877, set()),
]


def run_selftest() -> int:
    failures = 0
    for subject, expected in SELFTEST_CASES:
        got = {rule for rule, _ in check_subject(subject)}
        if got != expected:
            print(f"selftest FAIL {subject!r}: expected {sorted(expected) or 'none'}, "
                  f"got {sorted(got) or 'none'}", file=sys.stderr)
            failures += 1
    for body, expected_hits in PR_BODY_SELFTEST_CASES:
        hits = check_pr_body(body)
        if len(hits) != expected_hits:
            print(f"selftest FAIL pr-body {body!r}: expected {expected_hits} hit(s), "
                  f"got {len(hits)}", file=sys.stderr)
            failures += 1
    for title, pr_number, expected in SQUASH_SELFTEST_CASES:
        violations, composed = check_squash_subject(title, pr_number)
        got = {rule for rule, _ in violations}
        if got != expected:
            print(f"selftest FAIL squash {title!r}+#{pr_number}: expected "
                  f"{sorted(expected) or 'none'}, got {sorted(got) or 'none'}",
                  file=sys.stderr)
            failures += 1
        if composed != title + squash_suffix(pr_number):
            print(f"selftest FAIL squash {title!r}+#{pr_number}: composed subject "
                  f"{composed!r} is not title + GitHub suffix", file=sys.stderr)
            failures += 1
    # AC 明确要求本地回归 #874：67 + 7 = 74 必须被拒，且建议标题的长度恰好等于有效上限。
    title874, pr874, _ = SQUASH_SELFTEST_CASES[0]
    if len(title874) != 67:
        print(f"selftest FAIL: #874 title fixture is {len(title874)} chars, expected 67",
              file=sys.stderr)
        failures += 1
    violations, composed = check_squash_subject(title874, pr874)
    if len(composed) != 74:
        print(f"selftest FAIL: #874 squash subject is {len(composed)} chars, expected 74",
              file=sys.stderr)
        failures += 1
    suggestion = shorten_squash_title(title874, pr874)
    if not title874.startswith(suggestion) or len(suggestion) + len(squash_suffix(pr874)) > MAX_SUBJECT_LEN:
        print(f"selftest FAIL: suggestion {suggestion!r} ({len(suggestion)} chars) does not "
              f"fit the {MAX_SUBJECT_LEN}-char limit with the squash suffix", file=sys.stderr)
        failures += 1
    if failures:
        print(f"selftest FAILED: {failures} case(s)", file=sys.stderr)
        return 1
    print(
        f"selftest: {len(SELFTEST_CASES)} commit-subject forms + "
        f"{len(PR_BODY_SELFTEST_CASES)} PR-body forms + "
        f"{len(SQUASH_SELFTEST_CASES)} squash forms behave as expected"
    )
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="validate commit subject prefix and auto-close forms")
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--range", dest="rev_range", help="git rev range, e.g. origin/main..HEAD")
    group.add_argument("--message-file", help="commit message file (pre-commit hook)")
    group.add_argument("--subject", help="a single subject line")
    group.add_argument("--pr-body-file", help="PR body markdown file (R4, #316 AC4)")
    group.add_argument("--selftest", action="store_true", help="run rule selftest")
    parser.add_argument(
        "--squash-pr",
        type=int,
        metavar="N",
        help="with --subject: validate '<title> (#N)' as GitHub will squash-merge it (#881)",
    )
    args = parser.parse_args(argv)

    if args.selftest:
        return run_selftest()

    if args.squash_pr is not None:
        # 与 --subject 组合使用；--squash-pr 不在互斥组里（它是形态开关，不是输入源）。
        if args.subject is None or not args.subject:
            print("error: --squash-pr needs --subject <PR title>", file=sys.stderr)
            return 2
        if args.squash_pr <= 0:
            print(f"error: --squash-pr must be a positive PR number, got {args.squash_pr}",
                  file=sys.stderr)
            return 2
        violations, composed = check_squash_subject(args.subject, args.squash_pr)
        return render_squash(violations, composed, args.subject, args.squash_pr)

    if args.pr_body_file:
        try:
            with open(args.pr_body_file, encoding="utf-8", errors="replace") as fh:
                body = fh.read()
        except OSError as exc:
            print(f"error: cannot read PR body file {args.pr_body_file}: {exc}", file=sys.stderr)
            return 2
        return render_pr_body(check_pr_body(body))

    if args.subject is not None:
        return render(check_subject(args.subject), args.subject)

    if args.message_file:
        subject = read_message_file(args.message_file)
        if not subject:
            print(f"commit-subject: empty commit message in {args.message_file}", file=sys.stderr)
            return 1
        return render(check_subject(subject), subject)

    try:
        rows = subjects_from_range(args.rev_range)
    except RuntimeError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    if not rows:
        print(f"OK: no commits in range {args.rev_range}")
        return 0

    failed = 0
    for sha, subject in rows:
        if render(check_subject(subject), subject) != 0:
            print(f"  -> {sha}", file=sys.stderr)
            failed += 1
    if failed:
        print(f"FAIL: {failed}/{len(rows)} commit(s) in {args.rev_range} have bad subjects",
              file=sys.stderr)
        return 1
    print(f"OK: {len(rows)} commit subject(s) in {args.rev_range} are well-formed")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
