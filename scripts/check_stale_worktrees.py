#!/usr/bin/env python3
"""
check_stale_worktrees.py — 已合并票的 worktree / 本地分支残留告警（#676）

为什么需要（#656–#659 复盘）：收尾 §7 要求清掉本票的 worktree 与本地分支，但**没有守卫**——
#656 合并后 `.agents/worktrees/dsh-dd7ae3a5-de48`（@`feat/issue-656-time-store-seconds`）
和本地 `feat/issue-655-…` / `feat/issue-656-…` 分支一直躺着；AGENTS 又规定不要动其它会话的
worktree，于是残留只会越积越多（占磁盘、污染 `git worktree list`、让下一个会话误判并行线）。

判据（离线、不联网）：分支名里的 issue 号**已出现在 base 分支的提交标题里**即视为已合并。
本仓 PR 一律 squash 合并，`git merge-base --is-ancestor` 对 feature 分支必然为假，所以用
「base 提交标题含 `#<issue>`」判定（commit 标题的 scope 就是票号，如 `perf(#659): …`）。

只警告、不删除：发现未登记的残留时打印修复命令，由人/会话确认后再动手（动别人的 worktree
或分支属于需要确认的动作，见 AGENTS §五「仍需确认」）。

用法:
  python scripts/check_stale_worktrees.py            # 告警模式，恒 exit 0
  python scripts/check_stale_worktrees.py --strict   # 有残留即 exit 1（供人工排查用）
  python scripts/check_stale_worktrees.py --root <repo-root>
  python scripts/check_stale_worktrees.py --selftest # 临时仓库夹具自测，不碰工作区

退出码: 0=通过（告警模式恒 0），1=有残留（仅 --strict）；--selftest 失败为 1。
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

DEFAULT_ROOT = Path(__file__).resolve().parents[1]

# 分支命名约定：<type>/issue-<n>-<slug>（AGENTS §五「worktree 与 Git 禁令」）。
BRANCH_ISSUE_RE = re.compile(r"^(?:feat|fix|docs|test|chore|ci|refactor|perf|style|build)/issue-(\d+)-")

# `#<issue>` 必须后接非数字，避免 #65 误命中 #656。
ISSUE_TOKEN_RE = re.compile(r"#(\d+)(?!\d)")
# base 提交标题的扫描深度：足够覆盖近几个月的波次（hook/分支残留都是近期产物）。
BASE_LOG_LIMIT = 1000


def _git(repo: Path, *args: str) -> tuple[int, str]:
    proc = subprocess.run(
        ["git", "-C", str(repo), *args],
        capture_output=True,
        text=True,
        check=False,
    )
    return proc.returncode, proc.stdout


def _base_ref(repo: Path) -> str | None:
    for ref in ("origin/main", "main"):
        code, _ = _git(repo, "rev-parse", "--verify", "--quiet", ref)
        if code == 0:
            return ref
    return None


def merged_issue_numbers(repo: Path, base: str) -> set[int]:
    """base 分支最近 BASE_LOG_LIMIT 条提交标题里出现过的票号。"""
    code, out = _git(repo, "log", base, f"-{BASE_LOG_LIMIT}", "--format=%s")
    if code != 0:
        return set()
    issues: set[int] = set()
    for subject in out.splitlines():
        issues.update(int(match) for match in ISSUE_TOKEN_RE.findall(subject))
    return issues


def list_worktrees(repo: Path) -> list[tuple[Path, str]]:
    """非 bare 的 worktree 列表：(绝对路径, 分支短名)；detached 的分支名为空。"""
    code, out = _git(repo, "worktree", "list", "--porcelain")
    if code != 0:
        return []
    entries: list[tuple[Path, str]] = []
    path: Path | None = None
    branch = ""
    for line in out.splitlines() + [""]:
        if line.startswith("worktree "):
            path = Path(line[len("worktree "):])
            branch = ""
        elif line.startswith("branch refs/heads/"):
            branch = line[len("branch refs/heads/"):]
        elif line.startswith("bare"):
            path = None
        elif line == "":
            if path is not None:
                entries.append((path, branch))
            path = None
            branch = ""
    return entries


def local_branches(repo: Path) -> list[str]:
    code, out = _git(repo, "for-each-ref", "--format=%(refname:short)", "refs/heads/")
    if code != 0:
        return []
    return [line.strip() for line in out.splitlines() if line.strip()]


def detect(repo: Path) -> list[str]:
    """返回可直接打印的 warning 行（英文 lowercase、`prose | k=v` 形态）。"""
    base = _base_ref(repo)
    if base is None:
        return []
    merged = merged_issue_numbers(repo, base)
    if not merged:
        return []

    root = repo.resolve()
    warnings: list[str] = []
    worktrees = list_worktrees(repo)
    checked_out = {branch for _path, branch in worktrees if branch}

    for path, branch in worktrees:
        if path.resolve() == root or not branch:
            continue
        match = BRANCH_ISSUE_RE.match(branch)
        if not match or int(match.group(1)) not in merged:
            continue
        warnings.append(
            f"warning: stale worktree of merged ticket (check clean before removing) | "
            f"branch={branch} path={path} issue=#{match.group(1)} "
            f"fix=\"git worktree remove {path}\""
        )

    for branch in local_branches(repo):
        if branch in checked_out:
            continue
        match = BRANCH_ISSUE_RE.match(branch)
        if not match or int(match.group(1)) not in merged:
            continue
        warnings.append(
            f"warning: stale local branch of merged ticket (squash merge makes 'git branch -d' "
            f"refuse; migrate via update-ref per ticket-closeout §7) | branch={branch} "
            f"issue=#{match.group(1)} fix=\"git update-ref -d refs/heads/{branch}\""
        )
    return warnings


def selftest() -> int:
    """临时仓库夹具：已合并的分支/worktree 告警，未合并的不告警。"""
    with tempfile.TemporaryDirectory(prefix="dz_stale_wt_test_") as tmp:
        repo = Path(tmp) / "repo"
        repo.mkdir()
        try:
            _run = lambda *args: subprocess.run(  # noqa: E731 - 测试夹具里的短 helper
                ["git", "-C", str(repo), *args],
                check=True,
                capture_output=True,
                text=True,
            )
            _run("init", "-q", "-b", "main")
            _run("config", "user.email", "selftest@example.com")
            _run("config", "user.name", "selftest")
            (repo / "README.md").write_text("init\n", encoding="utf-8")
            _run("add", ".")
            _run("commit", "-qm", "initial")

            # 票 #42 已在 main 的提交标题里 → 其分支/worktree 应告警。
            _run("branch", "feat/issue-42-merged")
            _run("switch", "-q", "main")
            (repo / "a.txt").write_text("a\n", encoding="utf-8")
            _run("add", ".")
            _run("commit", "-qm", "feat(#42): merged thing")

            # 票 #99 未合并 → 不告警。
            _run("switch", "-q", "-c", "feat/issue-99-not-merged")
            (repo / "b.txt").write_text("b\n", encoding="utf-8")
            _run("add", ".")
            _run("commit", "-qm", "feat(#99): wip")
            _run("switch", "-q", "main")

            # 已合并票的 worktree（残留形态）。
            worktree = repo / ".agents" / "worktrees" / "issue-42-merged"
            worktree.parent.mkdir(parents=True, exist_ok=True)
            _run("worktree", "add", "-q", str(worktree), "feat/issue-42-merged")

            warnings = detect(repo)
            joined = "\n".join(warnings)
            if "branch=feat/issue-42-merged" not in joined:
                print("selftest failed: merged branch/worktree was not flagged", file=sys.stderr)
                return 1
            if "path=" + str(worktree) not in joined and "path=" + str(worktree.resolve()) not in joined:
                print("selftest failed: worktree path not reported", file=sys.stderr)
                return 1
            if "issue-99" in joined:
                print("selftest failed: unmerged branch must not be flagged", file=sys.stderr)
                return 1
            if "issue=#42" not in joined:
                print("selftest failed: issue number missing from warning", file=sys.stderr)
                return 1
        except subprocess.CalledProcessError as exc:
            print(f"selftest failed: git fixture error | error=\"{exc.stderr.strip()}\"", file=sys.stderr)
            return 1
    print("selftest ok: stale worktree/branch detection")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="warn about worktrees/branches of already-merged tickets")
    parser.add_argument("--root", type=Path, default=DEFAULT_ROOT, help="repository root")
    parser.add_argument("--strict", action="store_true", help="exit 1 when stale entries are found")
    parser.add_argument("--selftest", action="store_true", help="run fixture-based selftest")
    args = parser.parse_args(argv)

    if args.selftest:
        return selftest()

    warnings = detect(args.root)
    for line in warnings:
        print(line, file=sys.stderr)
    if warnings:
        print(
            f"note: {len(warnings)} stale worktree/branch entr{'y' if len(warnings) == 1 else 'ies'} "
            "found; they belong to already-merged tickets (clean them up per ticket-closeout §7, "
            "but confirm before touching another session's worktree)",
            file=sys.stderr,
        )
        return 1 if args.strict else 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
