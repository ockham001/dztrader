#!/usr/bin/env python3
"""`.githooks/pre-commit` 的 shared test headers 接线（#1147）。

断言的是 **hook 的行为**，不是 hook 源码里有没有某段字符串——后者在调用形态变化后
会静默失效（`docs/unit-test-standard.md` §1.1「断言能失败」）。先例是
`scripts/tests/test_check_docs_links_hook.py`（临时 mini 仓库里放真 hook + 桩检查器）。

背景（#1126）：`5fd05a42` / `f2677b6f` 把 `positions` 全列 INSERT 手抄进
`apps/webui/tests/position_matching_test.cpp`，两次提交均通过旧 pre-commit；直到首轮
`./scripts/gate.sh closing` 跑到 preflight `[7] shared test headers` 才红（此前已付
446s）。本文件钉住：
  - staged 的 `SCAN_ROOTS`（`scripts/check_shared_test_headers.py` 现取，不在这里手抄
    第二份）下 C/C++ 文件与 `DOC_REL` → 调用检查器，且**不带任何参数**（原脚本原样
    全仓扫描，不裁判定口径）；
  - staged 删除的 `apps/`/`libs/` C/C++ 文件与 `DOC_REL` 同样触发；`git mv` 移出
    `apps/`/`libs/` 经 `--no-renames` 按删除旧路径触发；
  - R6 全列手抄 / R4 未登记共享头的检查器输出（rc=1）→ hook 阻断，stderr 转发检查器
    输出（stdout 与 stderr 都要原样转发）并给出修复路径与验证命令；
  - 干净 staged（rc=0）→ 放行，检查器恰好被无参调用一次（`INVOKED -`），成功时不刷屏；
  - 非 C/C++ 的 `apps/`/`libs/` 文件、`strategies/`、其它 `docs/`、`scripts/`、`tools/`
    不触发（反例，防「无条件跑」的退化实现）；
  - `DZ_SKIP_HOOKS=1` 逃生口仍然完全不跑；
  - 检查器脚本缺失时告警 + 放行，不静默跳过。

**不在这里断言耗时**：`docs/unit-test-standard.md` §1.5 禁止依赖墙钟时间的断言；
增量耗时口径与实测值记在 `.githooks/pre-commit` 的 `#1147` 段（人工计时 + 设计约束）。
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
CHECKER = REPO_ROOT / "scripts" / "check_shared_test_headers.py"
HOOK_SOURCE = REPO_ROOT / ".githooks" / "pre-commit"
SCRIPT_NAME = "check_shared_test_headers.py"


def load_checker_constants() -> tuple[tuple[str, ...], str]:
    """现取检查器头部的扫描根与索引文档路径（唯一真相源）。"""
    spec = importlib.util.spec_from_file_location("check_shared_test_headers_under_test",
                                                  CHECKER)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    # Python 3.14 的 dataclasses 建类时按 cls.__module__ 回查 sys.modules；不先登记会
    # AttributeError（NoneType）。加载完保留登记，供后续测试复用同一模块名。
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return tuple(module.SCAN_ROOTS), module.DOC_REL.as_posix()


class SharedTestHeadersHookWiringTest(unittest.TestCase):
    """`pre-commit` 的 shared test headers 触发面与阻断/放行行为。"""

    def _make_repo(self, tmp: str, *, create_stub: bool, stub_exit: int = 0,
                   stub_stdout: str = "", stub_stderr: str = "") -> tuple[Path, Path]:
        repo = Path(tmp)
        hook_dir = repo / ".githooks"
        hook_dir.mkdir()
        shutil.copy2(HOOK_SOURCE, hook_dir / "pre-commit")
        (repo / "scripts").mkdir()
        record = repo / "shared-headers-calls.txt"
        if create_stub:
            stub = repo / "scripts" / SCRIPT_NAME
            stub.write_text(
                "#!/usr/bin/env python3\n"
                "import pathlib, sys\n"
                f"p = pathlib.Path({str(record)!r})\n"
                "prev = p.read_text() if p.exists() else ''\n"
                "args = ' '.join(sys.argv[1:]) or '-'\n"
                "p.write_text(prev + 'INVOKED ' + args + '\\n')\n"
                + (f"print({stub_stdout!r})\n" if stub_stdout else "")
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
                path.write_text(
                    SharedTestHeadersHookWiringTest._content_for(name),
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
            path.write_text(SharedTestHeadersHookWiringTest._content_for(name),
                            encoding="utf-8")
        if staged:
            subprocess.run(["git", "-C", str(repo), "add"] + staged,
                           capture_output=True, check=False)

    def _run_hook(self, staged: list[str], *, deleted: list[str] | None = None,
                  moved: list[tuple[str, str]] | None = None,
                  create_stub: bool = True, stub_exit: int = 0,
                  stub_stdout: str = "", stub_stderr: str = "",
                  env_extra: dict[str, str] | None = None
                  ) -> tuple[subprocess.CompletedProcess, list[str]]:
        with tempfile.TemporaryDirectory(prefix="shared-headers-hook-") as tmp:
            repo, record = self._make_repo(
                tmp, create_stub=create_stub, stub_exit=stub_exit,
                stub_stdout=stub_stdout, stub_stderr=stub_stderr)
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
        assert calls, "pre-commit did not invoke check_shared_test_headers.py at all"
        assert calls == ["INVOKED -"], (
            "check_shared_test_headers.py must be invoked once with no arguments "
            f"(full worktree scan, cannot pass --root/--doc): got {calls!r}")

    def test_staged_r6_full_column_violation_blocks_with_fix_paths(self) -> None:
        """staged 手抄全列 INSERT（R6）→ 检查器 rc=1 时 hook 阻断并转发明细与修复路径。"""
        proc, calls = self._run_hook(
            ["apps/webui/tests/probe1147_test.cpp"], stub_exit=1,
            stub_stdout=("error: apps/webui/tests/probe1147_test.cpp: full column list "
                         "for 'positions' written by hand (13 columns); use the shared "
                         "row-writer fixture in apps/webui/tests instead, or add "
                         "'// row-writer-exempt: reason=<why>'"),
            stub_stderr="\nFAIL: 1 shared test header issue(s)")
        self._assert_invoked_full(calls)
        self.assertNotEqual(proc.returncode, 0,
                            "hook must block a staged R6 violation")
        self.assertIn("full column list for 'positions' written by hand", proc.stderr)
        self.assertIn("FAIL: 1 shared test header issue(s)", proc.stderr)
        self.assertIn("python3 scripts/check_shared_test_headers.py", proc.stderr)
        self.assertIn('preflight --only "shared test headers"', proc.stderr)
        self.assertIn("row-writer-exempt: reason=<why>", proc.stderr)
        self.assertIn("docs/unit-test-standard.md §5.4", proc.stderr)

    def test_staged_r4_unregistered_shared_header_blocks(self) -> None:
        """staged 未登记共享头（R4）→ 检查器 rc=1 时同样阻断，并给登记/豁免提示。"""
        proc, calls = self._run_hook(
            ["apps/webui/tests/probe1147_shared.h"], stub_exit=1,
            stub_stdout=("error: unregistered shared test header: "
                         "apps/webui/tests/probe1147_shared.h (2 users: "
                         "apps/webui/tests/a_test.cpp, apps/webui/tests/b_test.cpp)\n"
                         "  fix: register it in docs/unit-test-standard.md §5.4, or add "
                         "'// shared-test-header: exempt | reason=<why>' to the header"),
            stub_stderr="\nFAIL: 1 shared test header issue(s)")
        self._assert_invoked_full(calls)
        self.assertNotEqual(proc.returncode, 0,
                            "hook must block a staged R4 violation")
        self.assertIn("unregistered shared test header", proc.stderr)
        self.assertIn("shared-test-header: exempt | reason=<why>", proc.stderr)
        self.assertIn("python3 scripts/check_shared_test_headers.py", proc.stderr)
        self.assertIn('preflight --only "shared test headers"', proc.stderr)

    def test_clean_staged_cpp_passes_and_stays_quiet(self) -> None:
        """干净 staged（stub rc=0）→ 放行、无参调用一次，检查器成功输出不刷屏。"""
        proc, calls = self._run_hook(
            ["libs/core/tests/probe1147_clean.cpp"], stub_exit=0,
            stub_stderr="OK: clean run noise")
        self._assert_invoked_full(calls)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertNotIn("clean run noise", proc.stderr)

    def test_staged_trigger_paths_from_checker_constants(self) -> None:
        """`SCAN_ROOTS` 每根下 C/C++ 各后缀与 `DOC_REL`：staged 均触发检查器。"""
        roots, doc_rel = load_checker_constants()
        cases = [f"{root}/tests/probe1147_test{suffix}"
                 for root in roots
                 for suffix in (".h", ".hpp", ".c", ".cc", ".cpp")]
        cases.append(doc_rel)
        for path in cases:
            with self.subTest(staged=path):
                proc, calls = self._run_hook([path])
                self._assert_invoked_full(calls)
                self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_deleted_trigger_paths_from_checker_constants(self) -> None:
        """staged 删除 `SCAN_ROOTS` 下 C/C++ 文件与 `DOC_REL` → 均触发检查器。"""
        roots, doc_rel = load_checker_constants()
        cases = [f"{root}/tests/probe1147_test{suffix}"
                 for root in roots
                 for suffix in (".h", ".hpp", ".c", ".cc", ".cpp")]
        cases.append(doc_rel)
        for path in cases:
            with self.subTest(deleted=path):
                proc, calls = self._run_hook([], deleted=[path])
                self._assert_invoked_full(calls)
                self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_moved_out_of_scan_roots_and_doc_triggers_checker(self) -> None:
        """`git mv` 把 C/C++/索引文档移出触发面（--no-renames 按删除旧路径）→ 触发。"""
        roots, doc_rel = load_checker_constants()
        moves = [(f"{root}/tests/probe1147_test.cpp", "tools/probe1147_test.cpp")
                 for root in roots]
        moves += [(f"{root}/tests/probe1147_shared.h", "tools/probe1147_shared.h")
                  for root in roots]
        moves.append((doc_rel, "tools/unit-test-standard.md"))
        for src, dst in moves:
            with self.subTest(moved=(src, dst)):
                proc, calls = self._run_hook([], moved=[(src, dst)])
                self._assert_invoked_full(calls)
                self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_unrelated_staged_paths_do_not_invoke_checker(self) -> None:
        """反例：非 C/C++ 的 apps/libs 文件、strategies/、其它 docs/、tools/ 不触发。"""
        for path in ("tools/probe1147.txt",
                     "apps/webui/probe1147.md",
                     "docs/components/probe1147.md",
                     "strategies/demo/probe1147.cpp"):
            with self.subTest(staged=path):
                proc, calls = self._run_hook([path])
                self.assertEqual(calls, [], f"unexpected invocation for {path}")
                self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_unrelated_deleted_paths_do_not_invoke_checker(self) -> None:
        """反例：删除非触发路径（apps/libs 非 C/C++、其它 docs/、tools/、strategies/）不触发。"""
        for path in ("apps/webui/probe1147.md",
                     "docs/agents/probe1147.md",
                     "tools/probe1147.cpp",
                     "strategies/demo/probe1147.cpp"):
            with self.subTest(deleted=path):
                proc, calls = self._run_hook([], deleted=[path])
                self.assertEqual(calls, [], f"unexpected invocation for {path}")
                self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_skip_hooks_env_still_bypasses_everything(self) -> None:
        """`DZ_SKIP_HOOKS=1` 逃生口不能被新触发面破坏。"""
        proc, calls = self._run_hook(["apps/webui/tests/probe1147_test.cpp"],
                                     stub_exit=1,
                                     env_extra={"DZ_SKIP_HOOKS": "1"})
        self.assertEqual(proc.returncode, 0)
        self.assertEqual(calls, [])

    def test_missing_checker_warns_instead_of_silently_skipping(self) -> None:
        """检查器脚本缺失时告警 + 放行，不静默跳过（不得静默 skip）。"""
        proc, calls = self._run_hook(["apps/webui/tests/probe1147_test.cpp"],
                                     create_stub=False)
        self.assertEqual(calls, [])
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("skipping shared test headers", proc.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
