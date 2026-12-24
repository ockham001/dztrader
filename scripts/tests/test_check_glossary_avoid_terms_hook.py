#!/usr/bin/env python3
"""`.githooks/pre-commit` 的 GLOSSARY avoided terms 接线（#1154）。

断言的是 **hook 的行为**，不是 hook 源码里有没有某段字符串——后者在调用形态变化后
会静默失效（`docs/unit-test-standard.md` §1.1「断言能失败」）。先例是
`scripts/tests/test_check_docs_links_hook.py` /
`scripts/tests/test_check_shared_test_headers_hook.py`（临时 mini 仓库里放真 hook + 桩检查器）。

背景（#1129）：`2c0a30e9` / `96ad9f99` 把 GLOSSARY `_避免_` 词写进
`apps/ctp/tests/md_api_assembly_fixture.h` 注释，两次提交均通过旧 pre-commit；直到首轮
`./scripts/gate.sh closing` 跑到 preflight `[4] GLOSSARY avoided terms` 才红（此前已付
build+test 288s）。本文件钉住：
  - staged 的 C/C++ 注释或 docs 命中避免词（桩检查器 rc=1 输出
    `file:line: term -> suggestion`）→ hook 阻断、原样转发检查器输出并给修复路径
    （`python3 scripts/check_glossary_avoid_terms.py` 与
    `./scripts/gate.sh preflight --only "GLOSSARY avoided terms"`）；
  - 触发面 = staged/deleted 路径除 `scripts/check_glossary_avoid_terms.py` 的
    `EXCLUDED_PREFIXES` 与 `CHECKER_REL_PATH` 外的全部路径（两项从检查器现取，不在这里
    手抄第二份）；`apps/`、`libs/`、`strategies/`、`docs/`、根文档、`GLOSSARY.md`、其它
    tracked 文本路径（`tools/`、`scripts/`、`.githooks/`、`cmake/`）均触发；
  - 干净 staged（rc=0）→ 放行，恰好无参调用一次，检查器成功输出不刷屏；
  - `DZ_SKIP_HOOKS=1` 逃生口仍然完全不跑；
  - 检查器脚本缺失时告警 + 放行，不静默跳过。

**不在这里断言耗时**：`docs/unit-test-standard.md` §1.5 禁止依赖墙钟时间的断言；
增量耗时口径与实测值记在 `.githooks/pre-commit` 的 `#1154` 段（人工计时 + 设计约束）。

**避免词不在本文件写字面量**：本文件也是 tracked 文本，检查器全仓扫描会扫到自身之外
的测试文件（`CHECKER_REL_PATH` 只排除检查器本身）；样例词与建议词在运行时从检查器
`ENFORCED` 词表现取，既不自伤也保持词表单一真相源。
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
CHECKER = REPO_ROOT / "scripts" / "check_glossary_avoid_terms.py"
HOOK_SOURCE = REPO_ROOT / ".githooks" / "pre-commit"
SCRIPT_NAME = "check_glossary_avoid_terms.py"


def load_checker_constants() -> tuple[tuple[str, ...], str, str, str]:
    """现取检查器的排除面与一对样例词/建议词（唯一真相源）。"""
    spec = importlib.util.spec_from_file_location("check_glossary_avoid_terms_under_test",
                                                  CHECKER)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    # Python 3.14 的 dataclasses 建类时按 cls.__module__ 回查 sys.modules；不先登记会
    # AttributeError（NoneType）。加载完保留登记，供后续测试复用同一模块名。
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    term, suggestion = min(module.ENFORCED.items())
    return tuple(module.EXCLUDED_PREFIXES), module.CHECKER_REL_PATH, term, suggestion


class GlossaryAvoidTermsHookWiringTest(unittest.TestCase):
    """`pre-commit` 的 GLOSSARY avoided terms 触发面与阻断/放行行为。"""

    @classmethod
    def setUpClass(cls) -> None:
        (cls.excluded_prefixes, cls.checker_rel_path,
         cls.term, cls.suggestion) = load_checker_constants()

    def _make_repo(self, tmp: str, *, create_stub: bool, stub_exit: int = 0,
                   stub_stdout: str = "", stub_stderr: str = "") -> tuple[Path, Path]:
        repo = Path(tmp)
        hook_dir = repo / ".githooks"
        hook_dir.mkdir()
        shutil.copy2(HOOK_SOURCE, hook_dir / "pre-commit")
        (repo / "scripts").mkdir()
        record = repo / "glossary-calls.txt"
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
                    GlossaryAvoidTermsHookWiringTest._content_for(name),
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
            path.write_text(GlossaryAvoidTermsHookWiringTest._content_for(name),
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
        with tempfile.TemporaryDirectory(prefix="glossary-hook-") as tmp:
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
        assert calls, "pre-commit did not invoke check_glossary_avoid_terms.py at all"
        assert calls == ["INVOKED -"], (
            "check_glossary_avoid_terms.py must be invoked once with no arguments "
            f"(full worktree scan, cannot pass --root): got {calls!r}")

    def test_staged_cpp_avoid_term_violation_blocks_with_fix_paths(self) -> None:
        """staged C/C++ 注释命中避免词（桩 rc=1）→ 阻断、转发命中行并给修复路径。"""
        violation = f"apps/ctp/tests/probe1154.cpp:3: {self.term} -> {self.suggestion}"
        proc, calls = self._run_hook(
            ["apps/ctp/tests/probe1154.cpp"], stub_exit=1,
            stub_stdout=violation,
            stub_stderr="\nFAIL: 1 avoided-term hit(s)")
        self._assert_invoked_full(calls)
        self.assertNotEqual(proc.returncode, 0,
                            "hook must block a staged avoided-term violation")
        self.assertIn(violation, proc.stderr)
        self.assertIn("FAIL: 1 avoided-term hit(s)", proc.stderr)
        self.assertIn("python3 scripts/check_glossary_avoid_terms.py", proc.stderr)
        self.assertIn('preflight --only "GLOSSARY avoided terms"', proc.stderr)

    def test_staged_docs_avoid_term_violation_blocks(self) -> None:
        """staged docs 命中避免词 → 同样阻断并转发命中行与修复路径。"""
        violation = f"docs/components/probe1154.md:7: {self.term} -> {self.suggestion}"
        proc, calls = self._run_hook(
            ["docs/components/probe1154.md"], stub_exit=1, stub_stdout=violation)
        self._assert_invoked_full(calls)
        self.assertNotEqual(proc.returncode, 0,
                            "hook must block a staged docs avoided-term violation")
        self.assertIn(violation, proc.stderr)
        self.assertIn("python3 scripts/check_glossary_avoid_terms.py", proc.stderr)
        self.assertIn('preflight --only "GLOSSARY avoided terms"', proc.stderr)

    def test_clean_staged_passes_and_stays_quiet(self) -> None:
        """干净 staged（桩 rc=0）→ 放行、无参调用一次，检查器成功输出不刷屏。"""
        proc, calls = self._run_hook(
            ["libs/core/tests/probe1154_clean.cpp"], stub_exit=0,
            stub_stdout="OK: 999 tracked text file(s) scanned, 0 avoided-term hits")
        self._assert_invoked_full(calls)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout, "", "hook must not write checker output to stdout")
        self.assertNotIn("tracked text file(s) scanned", proc.stderr)

    def test_staged_trigger_paths(self) -> None:
        """任何会影响 tracked 文本的 staged 路径（含代码根、docs、根文档、GLOSSARY）均触发。"""
        for path in self._representative_tracked_paths():
            with self.subTest(staged=path):
                proc, calls = self._run_hook([path])
                self._assert_invoked_full(calls)
                self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_deleted_trigger_paths(self) -> None:
        """staged 删除同类路径 → 同样触发检查器。"""
        for path in self._representative_tracked_paths():
            with self.subTest(deleted=path):
                proc, calls = self._run_hook([], deleted=[path])
                self._assert_invoked_full(calls)
                self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_moved_out_of_excluded_path_still_triggers(self) -> None:
        """`git mv` 从普通 tracked 路径移进 third_party/（旧路径删除）→ 仍触发。"""
        proc, calls = self._run_hook(
            [], moved=[("tools/probe1154.txt", "third_party/probe1154.txt")])
        self._assert_invoked_full(calls)
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_staged_and_deleted_excluded_paths_do_not_invoke_checker(self) -> None:
        """反例：检查器排除面（EXCLUDED_PREFIXES 与 CHECKER_REL_PATH）在 staged/deleted 均不触发。"""
        cases = [f"{prefix}probe1154.txt" for prefix in self.excluded_prefixes]
        cases.append(self.checker_rel_path)
        for path in cases:
            with self.subTest(staged=path):
                proc, calls = self._run_hook([path])
                self.assertEqual(calls, [], f"unexpected invocation for staged {path}")
                self.assertEqual(proc.returncode, 0, proc.stderr)
            with self.subTest(deleted=path):
                proc, calls = self._run_hook([], deleted=[path])
                self.assertEqual(calls, [], f"unexpected invocation for deleted {path}")
                self.assertEqual(proc.returncode, 0, proc.stderr)
        for prefix in self.excluded_prefixes:
            src, dst = f"{prefix}probe1154_a.txt", f"{prefix}probe1154_b.txt"
            with self.subTest(moved=(src, dst)):
                proc, calls = self._run_hook([], moved=[(src, dst)])
                self.assertEqual(calls, [], f"unexpected invocation for move {src} -> {dst}")
                self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_skip_hooks_env_still_bypasses_everything(self) -> None:
        """`DZ_SKIP_HOOKS=1` 逃生口不能被新触发面破坏。"""
        proc, calls = self._run_hook(["apps/ctp/tests/probe1154.cpp"],
                                     stub_exit=1,
                                     env_extra={"DZ_SKIP_HOOKS": "1"})
        self.assertEqual(proc.returncode, 0)
        self.assertEqual(calls, [])

    def test_missing_checker_warns_instead_of_silently_skipping(self) -> None:
        """检查器脚本缺失时告警 + 放行，不静默跳过（不得静默 skip）。"""
        proc, calls = self._run_hook(["apps/ctp/tests/probe1154.cpp"],
                                     create_stub=False)
        self.assertEqual(calls, [])
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("skipping GLOSSARY avoided terms check", proc.stderr)

    @staticmethod
    def _representative_tracked_paths() -> list[str]:
        """覆盖触发面的代表性路径（apps/libs/strategies/docs/根文档/GLOSSARY/其它）。"""
        return [
            "apps/ctp/tests/probe1154.cpp",
            "apps/ctp/tests/probe1154.h",
            "libs/core/src/probe1154.cpp",
            "libs/core/include/probe1154.h",
            "strategies/demo/probe1154.cpp",
            "docs/components/probe1154.md",
            "docs/agents/probe1154.md",
            "AGENTS.md",
            "README.md",
            "GLOSSARY.md",
            "CONTRIBUTING.md",
            "THIRD_PARTY_NOTICES.md",
            "tools/probe1154.txt",
            "scripts/probe1154.py",
            ".githooks/probe1154",
            "cmake/probe1154.cmake",
        ]


if __name__ == "__main__":
    unittest.main(verbosity=2)
