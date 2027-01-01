#!/usr/bin/env python3
"""test_check_syntax.py — `scripts/check_syntax.py` 的行为用例（#1361）

本文件锁的是**仓库级 per-TU 只读语法检查助手**的对外行为，不是内部实现：

  1. `compile_commands.json` 里记录的真实编译参数（含 `-Werror` / `-Wconversion`）被保留，
     追加 `-fsyntax-only`，不写 `build/`、不写受版本控制文件（`test_ok_*` /
     `test_werror_and_wconversion_preserved_*` / `test_does_not_write_*`）。
  2. 输入支持仓库相对路径与裸文件名；裸文件名歧义、不存在、不在编译数据库一律
     exit 2 且**不判任何 TU**（不给部分结论）。
  3. 退出码：0=全部通过，1=有 TU 失败并打印首个 error 行（截断），2=环境/用法错误。
  4. `--jobs` 并发参数可配，多 TU 结果计数正确。

## 夹具与驱动

每个用例在临时目录里建一个 mini 仓库：真实 TU + 真实 `compile_commands.json`
（`g++` 等真实编译器调用），检查器以 `--root <tmp>` 跑真实子进程，断言退出码与输出。
不 stub 编译器——stub 掉就把被测逻辑一起 stub 没了。

## 反向验证

  - 取红：实现落盘前运行本文件，`scripts/check_syntax.py` 不存在 → 全部用例红。
  - 取红（判据级）：
    - 把 `-Werror` / `-Wconversion` 从透传参数里剔掉，
      `test_werror_and_wconversion_preserved_returns_one` 立刻红（会返回 0）；
    - 不给裸文件名做解析，`test_bare_filename_resolution` 红；
    - 把歧义裸名当成「取第一个」，`test_ambiguous_bare_filename_returns_two` 红；
    - 不对 error 行做截断，`test_error_line_is_truncated` 红。

跑法（被 preflight 的 unittest discovery 自动执行）：
    python3 -m unittest scripts.tests.test_check_syntax
    python3 -m unittest discover -s scripts/tests -k check_syntax
    python3 scripts/tests/test_check_syntax.py -v

退出码：0=通过，1=有失败。
"""

from __future__ import annotations

import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
CHECKER = REPO_ROOT / "scripts" / "check_syntax.py"


def find_compiler() -> str | None:
    for cand in ("g++", "g++-13", "clang++", "c++"):
        if shutil.which(cand):
            return cand
    return None


COMPILER = find_compiler()


@unittest.skipIf(COMPILER is None, "no C++ compiler available")
class CheckSyntaxTest(unittest.TestCase):
    """每条用例一个独立 mini 仓库；全部走真实子进程。"""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="syntax-check-test-")
        self.root = Path(self._tmp.name)
        self.entries: list[dict] = []

    def tearDown(self) -> None:
        self._tmp.cleanup()

    # -- 夹具 ---------------------------------------------------------

    def write_tu(self, rel: str, text: str) -> Path:
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def add_entry(self, source: Path, *, flags: str = "") -> None:
        """给 source 追加一条真实编译命令（含 -o / -c，检查器必须自行剥离）。"""
        command = (
            f"{COMPILER} -std=c++20 -Wall -Wextra -Wpedantic {flags} "
            f"-c {source} -o {self.root / (source.stem + '.o')}"
        )
        self.entries.append({
            "directory": str(self.root),
            "file": str(source),
            "command": command,
        })

    def write_db(self, entries: list[dict] | None = None) -> Path:
        path = self.root / "compile_commands.json"
        path.write_text(json.dumps(self.entries if entries is None else entries))
        return path

    def setup_repo(self, files: dict[str, str], *, flags: str = "") -> None:
        for rel, text in files.items():
            self.add_entry(self.write_tu(rel, text), flags=flags)
        self.write_db()

    def run_checker(self, *args: str) -> subprocess.CompletedProcess:
        return self.run_checker_at_root(self.root, *args)

    def run_checker_at_root(self, root: Path, *args: str) -> subprocess.CompletedProcess:
        argv = [sys.executable, str(CHECKER), "--root", str(root), *args]
        return subprocess.run(argv, capture_output=True, text=True,
                              cwd=str(REPO_ROOT), timeout=120)

    # -- 0：通过 -------------------------------------------------------

    def test_repo_relative_path_returns_zero(self) -> None:
        self.setup_repo({"src/nested.cpp": "int answer() { return 42; }\n"})
        result = self.run_checker("src/nested.cpp")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("syntax: OK", result.stdout)
        self.assertIn("checked=1", result.stdout)
        self.assertIn("passed=1", result.stdout)
        self.assertIn("failed=0", result.stdout)

    def test_bare_filename_resolution(self) -> None:
        self.setup_repo({"src/nested.cpp": "int answer() { return 42; }\n"})
        result = self.run_checker("nested.cpp")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("syntax: OK", result.stdout)
        self.assertIn("checked=1", result.stdout)

    def test_explicit_compile_commands_path(self) -> None:
        source = self.write_tu("src/only.cpp", "int answer() { return 42; }\n")
        self.add_entry(source)
        db = self.root / "custom" / "db.json"
        db.parent.mkdir(parents=True, exist_ok=True)
        db.write_text(json.dumps(self.entries))
        result = self.run_checker("--compile-commands", str(db), "src/only.cpp")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("syntax: OK", result.stdout)

    def test_does_not_write_build_or_tracked_files(self) -> None:
        """`-fsyntax-only` 不得产出 `.o`，也不得改动任何已有文件。"""
        self.setup_repo({
            "src/ok.cpp": "int answer() { return 42; }\n",
            "src/bad.cpp": "int broken() { return unknown_symbol_1361; }\n",
        })
        before = {
            p.relative_to(self.root).as_posix(): p.read_bytes()
            for p in sorted(self.root.rglob("*")) if p.is_file()
        }
        result = self.run_checker("src/ok.cpp", "src/bad.cpp")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        after = {
            p.relative_to(self.root).as_posix(): p.read_bytes()
            for p in sorted(self.root.rglob("*")) if p.is_file()
        }
        self.assertEqual(after, before, "checker must not write or modify any file")
        self.assertFalse(list(self.root.rglob("*.o")), "must not emit object files")

    # -- 1：失败 -------------------------------------------------------

    def test_broken_tu_returns_one_and_reports_first_error(self) -> None:
        self.setup_repo({
            "good.cpp": "int answer() { return 42; }\n",
            "src/bad.cpp": "int broken() {\n    return unknown_symbol_1361;\n}\n",
        })
        result = self.run_checker("good.cpp", "src/bad.cpp")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("syntax: FAIL", result.stdout)
        self.assertIn("checked=2", result.stdout)
        self.assertIn("passed=1", result.stdout)
        self.assertIn("failed=1", result.stdout)
        self.assertIn("src/bad.cpp", result.stdout)
        self.assertIn("error:", result.stdout)
        self.assertIn("unknown_symbol_1361", result.stdout)

    def test_werror_and_wconversion_preserved_returns_one(self) -> None:
        """compile_commands 里的 `-Werror` / `-Wconversion` 必须原样透传。

        去掉任一 flag，`long long -> int` 的收窄转换就不会失败（返回 0）——
        用例因此对「保留真实编译参数」这一判据有判别力。
        """
        self.setup_repo(
            {"narrow.cpp": "int narrow(long long value) { return value; }\n"},
            flags="-Wconversion -Werror",
        )
        result = self.run_checker("narrow.cpp")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("syntax: FAIL", result.stdout)
        self.assertIn("failed=1", result.stdout)
        self.assertIn("error:", result.stdout)
        self.assertIn("conversion", result.stdout)

    def test_error_line_is_truncated(self) -> None:
        ident = "x" * 500
        self.setup_repo({"bad.cpp": f"int broken() {{\n    return {ident};\n}}\n"})
        result = self.run_checker("bad.cpp")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        combined = result.stdout + result.stderr
        self.assertIn("error:", combined)
        self.assertNotIn(ident, combined, "first error line must be truncated")
        self.assertNotIn("note:", combined, "only the first error line is reported")

    # -- 并发 ---------------------------------------------------------

    def test_jobs_runs_all_tus_and_counts_results(self) -> None:
        self.setup_repo({
            "a.cpp": "int a() { return 1; }\n",
            "b.cpp": "int b() { return 2; }\n",
            "c.cpp": "int c() { return unknown_symbol_1361; }\n",
        })
        result = self.run_checker("--jobs", "2", "a.cpp", "b.cpp", "c.cpp")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("syntax: FAIL", result.stdout)
        self.assertIn("checked=3", result.stdout)
        self.assertIn("passed=2", result.stdout)
        self.assertIn("failed=1", result.stdout)
        self.assertIn("c.cpp", result.stdout)

        serial = self.run_checker("--jobs", "1", "a.cpp", "b.cpp", "c.cpp")
        self.assertEqual(serial.returncode, 1, serial.stdout + serial.stderr)
        self.assertIn("checked=3", serial.stdout)
        self.assertIn("passed=2", serial.stdout)
        self.assertIn("failed=1", serial.stdout)

    def test_invalid_jobs_returns_two(self) -> None:
        self.setup_repo({"ok.cpp": "int answer() { return 42; }\n"})
        result = self.run_checker("--jobs", "0", "ok.cpp")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertNotIn("checked=", result.stdout)

    # -- 2：环境 / 用法错误 ---------------------------------------------

    def test_no_files_returns_two(self) -> None:
        self.write_db([])
        result = self.run_checker()
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("usage", result.stderr.lower())

    def test_missing_compile_db_returns_two(self) -> None:
        self.write_tu("ok.cpp", "int answer() { return 42; }\n")
        result = self.run_checker("ok.cpp")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("compile_commands.json", result.stderr)
        self.assertNotIn("checked=", result.stdout)

    def test_explicit_compile_commands_missing_returns_two(self) -> None:
        self.setup_repo({"ok.cpp": "int answer() { return 42; }\n"})
        result = self.run_checker(
            "--compile-commands", str(self.root / "no_such_db.json"), "ok.cpp")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("compile_commands.json", result.stderr)
        self.assertNotIn("checked=", result.stdout)

    def test_root_not_a_directory_returns_two(self) -> None:
        result = self.run_checker_at_root(self.root / "missing_root", "ok.cpp")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("not a directory", result.stderr)
        self.assertNotIn("checked=", result.stdout)

    def test_outside_root_path_returns_two(self) -> None:
        self.setup_repo({"ok.cpp": "int answer() { return 42; }\n"})
        with tempfile.TemporaryDirectory(prefix="syntax-outside-") as other:
            outside = Path(other) / "outside.cpp"
            outside.write_text("int answer() { return 42; }\n")
            result = self.run_checker(str(outside))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("outside --root", result.stderr)
        self.assertNotIn("checked=", result.stdout)

    def test_missing_compile_directory_returns_two(self) -> None:
        self.setup_repo({"ok.cpp": "int answer() { return 42; }\n"})
        self.entries[0]["directory"] = str(self.root / "missing_dir")
        self.write_db()
        result = self.run_checker("ok.cpp")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("compile directory not found", result.stderr)
        self.assertNotIn("checked=", result.stdout)

    def test_include_and_define_flags_preserved(self) -> None:
        """`-I` 与 `-D` 也必须原样透传：缺任一，本 TU 都无法通过。"""
        include_dir = self.root / "include"
        self.write_tu("include/answer.h", "inline int answer() { return 42; }\n")
        self.write_tu(
            "src/use.cpp",
            '#include "answer.h"\n'
            "#ifndef MY_DEFINE_1361\n"
            "#error missing_define_1361\n"
            "#endif\n"
            "int use() { return answer(); }\n",
        )
        self.add_entry(self.root / "src/use.cpp",
                       flags=f"-I{include_dir} -DMY_DEFINE_1361=1")
        self.write_db()
        result = self.run_checker("src/use.cpp")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("syntax: OK", result.stdout)

    def test_missing_file_returns_two(self) -> None:
        self.setup_repo({"ok.cpp": "int answer() { return 42; }\n"})
        result = self.run_checker("does_not_exist.cpp")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("does_not_exist.cpp", result.stderr)
        self.assertNotIn("checked=", result.stdout)

    def test_file_not_in_compile_db_returns_two(self) -> None:
        other = self.write_tu("other.cpp", "int other() { return 1; }\n")
        self.add_entry(other)
        self.write_db()
        self.write_tu("real.cpp", "int answer() { return 42; }\n")
        result = self.run_checker("real.cpp")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("real.cpp", result.stderr)
        self.assertNotIn("checked=", result.stdout)

    def test_ambiguous_bare_filename_returns_two(self) -> None:
        self.setup_repo({
            "a/same.cpp": "int a() { return 1; }\n",
            "b/same.cpp": "int b() { return 2; }\n",
        })
        result = self.run_checker("same.cpp")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("same.cpp", result.stderr)
        self.assertIn("a/same.cpp", result.stderr)
        self.assertIn("b/same.cpp", result.stderr)
        self.assertNotIn("checked=", result.stdout)

    def test_mixed_valid_and_invalid_inputs_checks_nothing(self) -> None:
        """任一给定文件判不了 → 整体 exit 2、不编译其余文件（不给部分结论）。"""
        self.setup_repo({"ok.cpp": "int answer() { return 42; }\n"})
        result = self.run_checker("ok.cpp", "missing.cpp")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("missing.cpp", result.stderr)
        self.assertNotIn("checked=", result.stdout)
        self.assertNotIn("syntax: OK", result.stdout)


if __name__ == "__main__":
    unittest.main()
