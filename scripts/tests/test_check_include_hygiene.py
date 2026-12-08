#!/usr/bin/env python3
"""test_check_include_hygiene.py — `scripts/check_include_hygiene.py` 的行为用例（#685）

本文件锁的是**判据本身**，不是实现细节。检查器的判据是「删掉这行 include 后，
用项目真实编译参数重做语法检查还编得过，且正文没有该头的规范符号」，
所以每条用例都构造一个**真能编译的 mini TU + 真实 compile_commands.json**，
让检查器走完整判定路径（不 stub 编译器——stub 掉就把被测逻辑一起 stub 没了）。

## 为什么这些用例必须存在（票面 AC）

#685 的核心难点不是「写个扫描」，而是「把误报压到可接受」。票面正文记录了两种做法各自的
失败：白名单抄宽 → 全漏（`<chrono>` 通过 `<sstream>` 把 `std::string` 吸进设施）；
抄窄 → 200+ 条候选、抽检即误报。本文件把结论钉成用例，防止后续「顺手简化」把
二段闸门拆回单段：

## 锁七件事

1. **真孤儿必报**：include 了、正文零命中、删掉仍编得过 → 报（`test_true_orphan_reported`）。
2. **真使用不报**：删掉就编不过 → 不报（`test_used_include_not_reported`）。
3. **传递包含的合法使用不报**：删掉照样编得过，但正文有该头规范符号 → 不报
   （`test_transitive_provide_but_canonically_used_not_reported`）。这是二段闸门存在的
   全部理由，也是本检查最容易误报的一类。
4. **注释里的符号名不算使用**：注释被剥掉后正文零命中 → 仍报
   （`test_symbol_in_comment_still_reported`）。
5. **豁免生效**：`// NOLINT(include-hygiene)` 行尾 / 上一行两种写法都不报
   （`test_nolint_suppresses_*`）。
6. **基线只许收缩**：把新违规写进基线必须**被拒绝**（`test_baseline_update_refuses_new_violation`）
   ——否则「往基线里塞一条」就能静默废掉检查，那正是票面点名要防的退化。
7. **不写工作区**：跑完源文件字节不变（`test_scan_does_not_touch_sources`）。

覆盖集合的边界也锁住：不在 `CANONICAL` 里的头（如 `<vector>`）一律不判定
（`test_uncovered_header_ignored`）。

## 夹具与驱动

每个用例在临时目录里建一个 mini 仓库：
  - `probe.cpp`：被测 TU（内容按用例给）
  - `compile_commands.json`：真实 g++/clang++ 调用，`-I` 指向临时目录
  - 检查器以 `--root <tmp>` 跑真实子进程，断言退出码 / 输出

反向验证：
  - 把 `has_canonical_use` 的闸门删掉（只剩编译证伪），
    `test_transitive_provide_but_canonically_used_not_reported` 立刻红；
  - 把 `update_baseline` 的子集断言删掉，
    `test_baseline_update_refuses_new_violation` 红；
  - 把 `strip_comments` 换成不去注释，`test_symbol_in_comment_still_reported` 红。

跑法（被 preflight 的 unittest discovery 自动执行）：
    python3 -m unittest discover -s scripts/tests -k check_include_hygiene
    python3 scripts/tests/test_check_include_hygiene.py -v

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
CHECKER = REPO_ROOT / "scripts" / "check_include_hygiene.py"


def find_compiler() -> str | None:
    for cand in ("g++", "g++-13", "clang++", "c++"):
        if shutil.which(cand):
            return cand
    return None


COMPILER = find_compiler()


@unittest.skipIf(COMPILER is None, "no C++ compiler available")
class IncludeHygieneTest(unittest.TestCase):
    """每条用例一个独立 mini 仓库；全部走真实子进程。"""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="ih-test-")
        self.root = Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    # -- 夹具 ---------------------------------------------------------

    def write_tu(self, text: str, name: str = "probe.cpp") -> Path:
        path = self.root / name
        path.write_text(text)
        return path

    @staticmethod
    def write_compile_commands_at(root: Path, source: Path) -> Path:
        """最小但真实的编译命令：只 #include 标准库，无需项目 include 路径。"""
        entry = [{
            "directory": str(root),
            "file": str(source),
            "command": f"{COMPILER} -std=c++20 -c {source} -o {root}/probe.o",
        }]
        path = root / "compile_commands.json"
        path.write_text(json.dumps(entry))
        return path

    def write_compile_commands(self, source: Path) -> Path:
        return self.write_compile_commands_at(self.root, source)

    @staticmethod
    def run_checker_at(root: Path, *extra: str) -> subprocess.CompletedProcess:
        argv = [sys.executable, str(CHECKER), "--root", str(root), "--jobs", "1", *extra]
        return subprocess.run(argv, capture_output=True, text=True,
                              cwd=str(root), timeout=300)

    def run_checker(self, *extra: str) -> subprocess.CompletedProcess:
        return self.run_checker_at(self.root, *extra)

    def setup_repo(self, text: str) -> None:
        source = self.write_tu(text)
        self.write_compile_commands(source)

    # -- 1. 真孤儿必报 -------------------------------------------------

    def test_true_orphan_reported(self) -> None:
        self.setup_repo(
            "#include <chrono>\n"
            "\n"
            "int answer() { return 42; }\n"
        )
        result = self.run_checker("--report-only")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("orphan include <chrono>", result.stdout)

    def test_true_orphan_fails_gate_without_baseline(self) -> None:
        self.setup_repo("#include <chrono>\nint answer() { return 42; }\n")
        result = self.run_checker()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("new_violations=1", result.stderr)

    # -- 2. 真使用不报 -------------------------------------------------

    def test_used_include_not_reported(self) -> None:
        self.setup_repo(
            "#include <chrono>\n"
            "\n"
            "long long tick() {\n"
            "    return std::chrono::duration_cast<std::chrono::milliseconds>(\n"
            "        std::chrono::steady_clock::now().time_since_epoch()).count();\n"
            "}\n"
        )
        result = self.run_checker()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("orphan include", result.stdout)

    # -- 3. 传递包含的合法使用不报（二段闸门的全部理由） ----------------

    def test_transitive_provide_but_canonically_used_not_reported(self) -> None:
        """`<utility>` 删掉仍编得过（libstdc++ 的 `<vector>` 经 `<bits/move.h>` 提供
        `std::move`），但正文确实在用 `std::move` → 规范符号闸必须挡住。

        这是二段闸门存在的**全部理由**，也是本检查最容易误报的一类。反向验证：
        删掉 `has_canonical_use` 那道闸，本用例立刻红（编得过 → 被报成孤儿）。
        """
        self.setup_repo(
            "#include <utility>\n"
            "#include <vector>\n"
            "\n"
            "// std::move 由 <utility> 提供，但 <vector> 也间接引入了它\n"
            "void consume() {\n"
            "    auto v = std::move(std::vector<int>{});\n"
            "    (void)v;\n"
            "}\n"
        )
        result = self.run_checker("--report-only")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("orphan include <utility>", result.stdout,
                         "canonically used <utility> must never be reported, "
                         "even though the TU compiles without it")

    # -- 4. 注释里的符号名不算使用 --------------------------------------

    def test_symbol_in_comment_still_reported(self) -> None:
        self.setup_repo(
            "#include <chrono>\n"
            "\n"
            "// 这里曾经用过 std::chrono::system_clock::to_time_t\n"
            "/* std::chrono::now() */\n"
            "int answer() { return 42; }\n"
        )
        result = self.run_checker("--report-only")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("orphan include <chrono>", result.stdout)

    # -- 5. 豁免 -------------------------------------------------------

    def test_nolint_suppresses_same_line(self) -> None:
        self.setup_repo(
            "#include <chrono>  // NOLINT(include-hygiene)\n"
            "int answer() { return 42; }\n"
        )
        result = self.run_checker()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("orphan include", result.stdout)

    def test_nolint_suppresses_previous_line(self) -> None:
        self.setup_repo(
            "// NOLINT(include-hygiene)\n"
            "#include <chrono>\n"
            "int answer() { return 42; }\n"
        )
        result = self.run_checker()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("orphan include", result.stdout)

    # -- 6. 基线只许收缩 ------------------------------------------------

    def test_baseline_suppresses_existing_violation(self) -> None:
        self.setup_repo("#include <chrono>\nint answer() { return 42; }\n")
        baseline = self.root / "scripts" / "include_hygiene_baseline.txt"
        baseline.parent.mkdir(parents=True, exist_ok=True)
        baseline.write_text("probe.cpp|chrono\n")
        result = self.run_checker()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("baselined=1", result.stdout + result.stderr)

    def test_baseline_update_refuses_new_violation(self) -> None:
        """基线**已存在**时，把新增违规写进去必须被拒绝——否则检查可被静默废掉。"""
        self.setup_repo("#include <chrono>\nint answer() { return 42; }\n")
        baseline = self.root / "scripts" / "include_hygiene_baseline.txt"
        baseline.parent.mkdir(parents=True, exist_ok=True)
        # 已存在但不含本条 → 这是「新增」，必须拒绝
        baseline.write_text("other.cpp|fstream\n")
        result = self.run_checker("--update-baseline")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("baseline update rejected", result.stderr)
        self.assertEqual(baseline.read_text(), "other.cpp|fstream\n",
                         "rejected update must leave the baseline untouched")

    def test_baseline_initializes_when_absent(self) -> None:
        """首次接入（基线文件不存在）必须能建出来，否则 AC 的存量豁免无法落地。"""
        self.setup_repo("#include <chrono>\nint answer() { return 42; }\n")
        result = self.run_checker("--update-baseline")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        baseline = self.root / "scripts" / "include_hygiene_baseline.txt"
        self.assertTrue(baseline.is_file())
        self.assertIn("probe.cpp|chrono", baseline.read_text())

    def test_baseline_update_accepts_shrink(self) -> None:
        self.setup_repo("#include <chrono>\nint answer() { return 42; }\n")
        baseline = self.root / "scripts" / "include_hygiene_baseline.txt"
        baseline.parent.mkdir(parents=True, exist_ok=True)
        # 基线里多一条已不存在的条目 → 允许收缩写回
        baseline.write_text("probe.cpp|chrono\nstale.cpp|fstream\n")
        result = self.run_checker("--update-baseline")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        written = baseline.read_text()
        self.assertIn("probe.cpp|chrono", written)
        self.assertNotIn("stale.cpp|fstream", written)

    # -- 7. 不写工作区 --------------------------------------------------

    def test_scan_does_not_touch_sources(self) -> None:
        text = "#include <chrono>\nint answer() { return 42; }\n"
        self.setup_repo(text)
        source = self.root / "probe.cpp"
        before = source.read_bytes()
        self.run_checker("--report-only")
        self.assertEqual(source.read_bytes(), before,
                         "checker must never rewrite the file under analysis")

    # -- 覆盖集合边界 ---------------------------------------------------

    def test_every_covered_header_is_actually_detectable(self) -> None:
        """10 个承诺覆盖的头必须**真的都能报**，不是只有 6 个能报。

        `<optional>` / `<string_view>` / `<fstream>` / `<system_error>` 的规范符号里
        含与头同名的串。若规范符号检查不剥掉 `#include` 行，`#include <optional>`
        自己就构成「用了 optional」，这四个头的闸门恒开、永远报不出孤儿——覆盖数
        看着是 10，实际只有 6。本用例逐个头验证「只有 include 行、正文零使用」时
        都能报出来。
        """
        headers = ["chrono", "fstream", "stdexcept", "cstddef", "string_view",
                   "system_error", "optional", "iterator", "type_traits", "utility"]
        self.assertEqual(len(headers), 10)
        for header in headers:
            with self.subTest(header=header), \
                    tempfile.TemporaryDirectory(prefix="ih-detect-") as tmp:
                # 每个头用独立目录：不手工调 tearDown/setUp（那会把 fixture 的
                # 生命周期从 unittest 手里抢过来，且 TemporaryDirectory 在中途被拆）。
                root = Path(tmp)
                source = root / "probe.cpp"
                source.write_text(f"#include <{header}>\nint answer() {{ return 42; }}\n")
                self.write_compile_commands_at(root, source)
                result = self.run_checker_at(root, "--report-only")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(f"orphan include <{header}>", result.stdout,
                              f"<{header}> is advertised as covered but was not "
                              "detected - its canonical tokens probably match the "
                              "include line itself")

    def test_uncovered_header_ignored(self) -> None:
        self.setup_repo(
            "#include <vector>\n"
            "int answer() { return 42; }\n"
        )
        result = self.run_checker()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("orphan include", result.stdout)


class MissingCompileCommandsTest(unittest.TestCase):
    """缺编译数据库时的两种行为，二者必须**可区分**（不能都当通过）。

    CI 的 `linux` / `linux-pr` job 把 `Repo preflight (C 段)` 排在 `Setup (conan install
    + cmake configure)` **之前**，全新 checkout 既没有 `build/` 也没有
    `compile_commands.json`。所以自动探测不到时必须**跳过而不是判红**（否则每张 PR 直接
    红）；但也不许静默 pass —— 要打印为什么跳过。同 preflight 里 `check_build_info` 的
    既有口径（「CI 与本地都可能没有 install/……用 `|| true`」）。

    反过来，用户**显式**用 `--compile-commands` 指了一个不存在的路径时，那是配置错误，
    必须 exit 2 —— 静默忽略会让人以为检查跑过了。
    """

    def test_auto_missing_compile_commands_skips_loudly(self) -> None:
        with tempfile.TemporaryDirectory(prefix="ih-empty-") as tmp:
            result = subprocess.run(
                [sys.executable, str(CHECKER), "--root", tmp],
                capture_output=True, text=True, timeout=120)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("SKIP", result.stdout)
        self.assertIn("compile_commands.json not found", result.stdout)

    def test_explicit_missing_compile_commands_is_env_error(self) -> None:
        with tempfile.TemporaryDirectory(prefix="ih-empty-") as tmp:
            missing = Path(tmp) / "nope" / "compile_commands.json"
            result = subprocess.run(
                [sys.executable, str(CHECKER), "--root", tmp,
                 "--compile-commands", str(missing)],
                capture_output=True, text=True, timeout=120)
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("compile_commands.json not found", result.stderr)


class SelftestTest(unittest.TestCase):
    def test_selftest_passes(self) -> None:
        result = subprocess.run([sys.executable, str(CHECKER), "--selftest"],
                                capture_output=True, text=True, timeout=300)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("selftest: OK", result.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
