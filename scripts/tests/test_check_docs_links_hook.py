#!/usr/bin/env python3
"""`.githooks/pre-commit` 的 docs links 接线（#988）。

断言的是 **hook 的行为**，不是 hook 源码里有没有某段字符串——后者在调用形态变化后
会静默失效（`docs/unit-test-standard.md` §1.1「断言能失败」）。先例是
`test_check_include_hygiene.py::HookWiringTest` / `test_check_log_format.py::ScanScopeTest`
（临时 mini 仓库里放真 hook + 桩检查器）。

背景（#977）：只改代码 8 文件（无 `docs/` 暂存）删去活跃文档仍反引号引用的符号时，
旧 hook 因 `need_docs=0` 不跑 docs links，收尾 `preflight` 才红。本文件钉住：
  - staged 代码扫描根（来自 `scripts/check_docs_links.py` 的 `SYMBOL_SCAN_ROOTS` /
    `SYMBOL_SCAN_ROOT_FILES`，逐根逐文件现取，不在这里手抄第二份）→ 调用检查器，
    且**不带任何参数**（原脚本原样全跑，不裁判定口径）；
  - staged 删除的代码文件同样触发（整份文件删掉也删掉了它贡献的符号）；`git mv` 移出
    扫描根按 `--no-renames` 拆成删除路径后也触发；只删 docs/ 保持既有行为（不触发）；
  - staged docs/ 与根文档仍触发（保持既有行为）；
  - 检查器报红（桩 rc=1）→ hook 阻断，提示含可操作命令
    `python3 scripts/check_docs_links.py`；rc=0 的普通代码提交正常放行；
  - 非代码非文档路径不触发（反例，防「无条件跑」的退化实现）；
  - `DZ_SKIP_HOOKS=1` 逃生口仍然完全不跑；
  - 检查器脚本缺失时告警 + 放行，不静默跳过。

**不在这里断言耗时**：`docs/unit-test-standard.md` §1.5 禁止依赖墙钟时间的断言；
增量耗时口径与实测值记在 `.githooks/pre-commit` 的 `#988` 段（人工计时 + 设计约束）。
"""

from __future__ import annotations

import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
CHECKER = REPO_ROOT / "scripts" / "check_docs_links.py"
HOOK_SOURCE = REPO_ROOT / ".githooks" / "pre-commit"
SCRIPT_NAME = "check_docs_links.py"


def load_checker_constants() -> tuple[tuple[str, ...], tuple[str, ...]]:
    """现取检查器头部的扫描面常量（唯一真相源）。"""
    spec = importlib.util.spec_from_file_location("check_docs_links_under_test", CHECKER)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return tuple(module.SYMBOL_SCAN_ROOTS), tuple(module.SYMBOL_SCAN_ROOT_FILES)


class DocsLinksHookWiringTest(unittest.TestCase):
    """`pre-commit` 的 docs links 触发面与阻断/放行行为。"""

    def _make_repo(self, tmp: str, *, create_stub: bool, stub_exit: int = 0,
                   stub_stderr: str = "") -> tuple[Path, Path]:
        repo = Path(tmp)
        hook_dir = repo / ".githooks"
        hook_dir.mkdir()
        shutil.copy2(HOOK_SOURCE, hook_dir / "pre-commit")
        (repo / "scripts").mkdir()
        record = repo / "docs-links-calls.txt"
        if create_stub:
            stub = repo / "scripts" / SCRIPT_NAME
            stub.write_text(
                "#!/usr/bin/env python3\n"
                "import pathlib, sys\n"
                f"p = pathlib.Path({str(record)!r})\n"
                "prev = p.read_text() if p.exists() else ''\n"
                "args = ' '.join(sys.argv[1:]) or '-'\n"
                "p.write_text(prev + 'INVOKED ' + args + '\\n')\n"
                + (f"print({stub_stderr!r}, file=sys.stderr)\n" if stub_stderr else "")
                + f"sys.exit({stub_exit})\n",
                encoding="utf-8",
            )
        return repo, record

    @staticmethod
    def _content_for(name: str) -> str:
        # C/C++ 文件会进 hook 的 clang-format 段（#711 先例同款内容）：必须是合法且已格式化
        # 的 C++，否则装有 clang-format 的机器（CI linux）上用例会因格式失败而假红。
        if name.endswith((".h", ".hpp", ".c", ".cc", ".cpp")):
            return "int f() { return 1; }\n"
        return "probe\n"

    @staticmethod
    def _stage_files(repo: Path, staged: list[str], deleted: list[str],
                     moved: list[tuple[str, str]]) -> None:
        base = list(deleted) + [src for src, _ in moved]
        if base:
            for name in base:
                path = repo / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(DocsLinksHookWiringTest._content_for(name),
                                encoding="utf-8")
            subprocess.run(["git", "-C", str(repo), "add"] + base,
                           capture_output=True, check=False)
            subprocess.run(
                ["git", "-C", str(repo), "-c", "user.name=test",
                 "-c", "user.email=test@example.com", "commit", "-qm", "base"],
                capture_output=True, check=False)
        if deleted:
            subprocess.run(["git", "-C", str(repo), "rm", "-q"] + deleted,
                           capture_output=True, check=False)
        for src, dst in moved:
            (repo / dst).parent.mkdir(parents=True, exist_ok=True)
            subprocess.run(["git", "-C", str(repo), "mv", src, dst],
                           capture_output=True, check=False)
        for name in staged:
            path = repo / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(DocsLinksHookWiringTest._content_for(name),
                            encoding="utf-8")
        if staged:
            subprocess.run(["git", "-C", str(repo), "add"] + staged,
                           capture_output=True, check=False)

    def _run_hook(self, staged: list[str], *, deleted: list[str] | None = None,
                  moved: list[tuple[str, str]] | None = None,
                  create_stub: bool = True, stub_exit: int = 0,
                  stub_stderr: str = "",
                  env_extra: dict[str, str] | None = None
                  ) -> tuple[subprocess.CompletedProcess, list[str]]:
        with tempfile.TemporaryDirectory(prefix="docs-hook-") as tmp:
            repo, record = self._make_repo(
                tmp, create_stub=create_stub, stub_exit=stub_exit,
                stub_stderr=stub_stderr)
            subprocess.run(["git", "init", "-q", str(repo)],
                           capture_output=True, check=False)
            self._stage_files(repo, staged, deleted or [], moved or [])
            env = dict(os.environ)
            env.update(env_extra or {})
            proc = subprocess.run(["bash", str(repo / ".githooks" / "pre-commit")],
                                  capture_output=True, text=True,
                                  cwd=str(repo), env=env, timeout=120)
            text = record.read_text(encoding="utf-8") if record.exists() else ""
            calls = [line.strip() for line in text.splitlines() if line.strip()]
            return proc, calls

    @staticmethod
    def _assert_invoked_full(calls: list[str]) -> None:
        assert calls, "pre-commit did not invoke check_docs_links.py at all"
        assert calls == ["INVOKED -"], (
            "check_docs_links.py must be invoked once with no arguments "
            f"(full criteria, cannot relax): got {calls!r}")

    def test_code_scan_roots_and_root_files_trigger_checker(self) -> None:
        """代码扫描根/根文件每一步都会调用检查器，且不传任何裁剪参数。"""
        roots, root_files = load_checker_constants()
        cases = [f"{root}/probe988.py" for root in roots] + list(root_files)
        for path in cases:
            with self.subTest(staged=path):
                proc, calls = self._run_hook([path])
                self._assert_invoked_full(calls)
                self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_docs_only_still_triggers_checker(self) -> None:
        """仅暂存 docs/ 或根文档时仍按现有方式跑 docs links。"""
        for path in ("docs/agents/probe988.md", "AGENTS.md", "README.md",
                     "GLOSSARY.md", "CONTRIBUTING.md", "THIRD_PARTY_NOTICES.md",
                     ".opencode/skills/frame-contract-change/SKILL.md"):
            with self.subTest(staged=path):
                proc, calls = self._run_hook([path])
                self._assert_invoked_full(calls)
                self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_hook_blocks_code_only_commit_when_checker_fails(self) -> None:
        """只暂存代码且检查器报红（删符号致文档悬空）→ hook 阻断并给可操作提示。"""
        proc, calls = self._run_hook(["apps/ctp/probe988.py"], stub_exit=1,
                                     stub_stderr="backticked symbol not found in code")
        self._assert_invoked_full(calls)
        self.assertNotEqual(proc.returncode, 0,
                            "hook must block a code-only commit when docs links fail")
        self.assertIn("broken docs links", proc.stderr)
        self.assertIn("python3 scripts/check_docs_links.py", proc.stderr)

    def test_hook_blocks_docs_only_commit_when_checker_fails(self) -> None:
        """反例对照：文档改动上检查器报红同样阻断（既有行为不退化）。"""
        proc, calls = self._run_hook(["docs/agents/probe988.md"], stub_exit=1)
        self._assert_invoked_full(calls)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("python3 scripts/check_docs_links.py", proc.stderr)

    def test_clean_code_only_commit_passes(self) -> None:
        """无文档符号漂移的普通代码提交正常放行。"""
        proc, calls = self._run_hook(["libs/core/src/probe988.cpp"])
        self._assert_invoked_full(calls)
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_deleted_code_files_trigger_checker(self) -> None:
        """staged 删除代码文件会删掉它贡献的符号 → 逐根/根文件都触发 docs links。"""
        roots, root_files = load_checker_constants()
        cases = [f"{root}/probe988.py" for root in roots] + list(root_files)
        for path in cases:
            with self.subTest(deleted=path):
                proc, calls = self._run_hook([], deleted=[path])
                self._assert_invoked_full(calls)
                self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_renamed_code_file_out_of_scan_roots_triggers_checker(self) -> None:
        """`git mv` 把代码移出扫描根（删除旧路径）→ 经 --no-renames 仍触发 docs links。"""
        proc, calls = self._run_hook(
            [], moved=[("scripts/probe988.py", "tools/probe988.py")])
        self._assert_invoked_full(calls)
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_non_code_non_doc_change_does_not_trigger_checker(self) -> None:
        """反例：既非文档也非代码扫描根的文件不触发（防无条件跑的退化实现）。"""
        proc, calls = self._run_hook(["tools/probe988.txt"])
        self.assertEqual(calls, [])
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_deleted_non_code_file_does_not_trigger_checker(self) -> None:
        """反例：删除非代码路径（如 tools/）不触发 docs links。"""
        proc, calls = self._run_hook([], deleted=["tools/probe988.txt"])
        self.assertEqual(calls, [])
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_deleted_docs_file_does_not_trigger_checker(self) -> None:
        """反例：只暂存 docs/ 删除保持既有行为（不触发；新触发面只加代码路径）。"""
        proc, calls = self._run_hook([], deleted=["docs/agents/probe988.md"])
        self.assertEqual(calls, [])
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_skip_hooks_env_still_bypasses_everything(self) -> None:
        """`DZ_SKIP_HOOKS=1` 逃生口不能被新触发面破坏。"""
        proc, calls = self._run_hook(["apps/ctp/probe988.py"], stub_exit=1,
                                     env_extra={"DZ_SKIP_HOOKS": "1"})
        self.assertEqual(proc.returncode, 0)
        self.assertEqual(calls, [])

    def test_missing_checker_warns_instead_of_silently_skipping(self) -> None:
        """检查器脚本缺失时告警 + 放行，不静默跳过（不得静默 skip）。"""
        proc, calls = self._run_hook(["apps/ctp/probe988.py"], create_stub=False)
        self.assertEqual(calls, [])
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("skipping docs-links check", proc.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
