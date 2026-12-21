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

## 锁八件事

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
8. **自动发现取最新编译数据库**（#1038）：根副本陈旧但 build 树 DB 含新 TU 时，新 TU 的
   孤儿 include 必须被判到；显式 `--compile-commands` 仍严格按给定路径
   （`CompileDatabaseDiscoveryTest`）。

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
import os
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


@unittest.skipIf(COMPILER is None, "no C++ compiler available")
class FilesModeTest(unittest.TestCase):
    """`--files <path>...` 模式（#711）：只对给定 TU 判定，判据与全仓**完全一致**。

    为什么需要：2026-12-09 六票复盘实测 1,208s 算力被作废——3/6 票在审查前跑整轮门禁，
    被审查修复提交取代；其中 #698 的整轮在 preflight 第 17/31 步 `include hygiene` 才红
    （3 处**本票新增文件**的孤儿 include），fix 只删 3 行、随后整轮重跑 439.8s。全仓扫描
    17–20s 没法进 pre-commit（目标 <10 秒），但按 staged 文件过滤后单次 <2s。

    本组用例锁四件事（票面 AC 前三条）：

    1. **判据不打折**：同一个孤儿 include，`--files` 报出的 finding 与全量扫描逐字相同
       （`test_files_reports_same_finding_as_full_scan`）。
    2. **真使用不报**：正常文件在 `--files` 下同样不报
       （`test_files_clean_file_not_reported`）。
    3. **只判给定子集**：不在 `--files` 里的 TU 即使有孤儿也不报——这是「过滤」而非
       「另一套判据」的定义（`test_files_ignores_paths_outside_the_set`）。
    4. **不在编译库 → exit 2 + 明确提示**，不静默通过（票面 AC 第三条）：
       `test_files_path_without_compile_command_is_exit_2`。pre-commit 会先用
       `git diff --cached` 过滤出真实路径，所以这条只在「路径写错/该文件没进构建」
       时触发——静默 0 会让 hook 假装检查过。
    """

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="ih-files-")
        self.root = Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _write(self, name: str, text: str) -> Path:
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def _commands(self, sources: list[Path]) -> None:
        entries = [{
            "directory": str(self.root),
            "file": str(source),
            "command": f"{COMPILER} -std=c++20 -c {source} -o {source.stem}.o",
        } for source in sources]
        (self.root / "compile_commands.json").write_text(json.dumps(entries))

    def run_checker(self, *extra: str) -> subprocess.CompletedProcess:
        argv = [sys.executable, str(CHECKER), "--root", str(self.root),
                "--jobs", "1", *extra]
        return subprocess.run(argv, capture_output=True, text=True,
                              cwd=str(self.root), timeout=300)

    ORPHAN = "#include <chrono>\nint answer() { return 42; }\n"
    CLEAN = ("#include <chrono>\n"
             "long long tick() { return std::chrono::steady_clock::now()"
             ".time_since_epoch().count(); }\n")

    # -- 1. 判据与全仓一致 ---------------------------------------------

    def test_files_reports_same_finding_as_full_scan(self) -> None:
        """`--files` 的 finding 必须与全量扫描**逐字相同**——它只是过滤子集。

        #698 那次漏检的形态就是这个：新增 `.cpp` 里 3 个孤儿 include（`<cstddef>` ×2、
        `<utility>` ×1），全量扫能报、但收尾才跑。反向验证：把 `--files` 实现成
        「跳过判定直接放行」，本用例立刻红。
        """
        orphan = self._write("new_orphan.cpp", self.ORPHAN)
        self._commands([orphan])

        full = self.run_checker("--report-only")
        self.assertEqual(full.returncode, 0, full.stderr)
        self.assertIn("orphan include <chrono>", full.stdout)

        scoped = self.run_checker("--report-only", "--files", str(orphan))
        self.assertEqual(scoped.returncode, 0, scoped.stderr)
        self.assertIn("orphan include <chrono>", scoped.stdout)
        self.assertEqual(
            [line for line in scoped.stdout.splitlines() if "orphan include" in line],
            [line for line in full.stdout.splitlines() if "orphan include" in line],
            "--files must report exactly what the full scan reports for that TU",
        )

    def test_files_clean_file_not_reported(self) -> None:
        """正常文件（真在用 `<chrono>`）在 `--files` 下同样不报——与全仓判据一致。"""
        clean = self._write("clean.cpp", self.CLEAN)
        self._commands([clean])
        result = self.run_checker("--files", str(clean))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("orphan include", result.stdout)

    def test_files_multiple_paths(self) -> None:
        """多个 `--files` 路径逐个判定（pre-commit 会一次传多个 staged 文件）。"""
        a = self._write("a.cpp", self.ORPHAN)
        b = self._write("b.cpp", "#include <stdexcept>\nint bad() { return 1; }\n")
        c = self._write("clean.cpp", self.CLEAN)
        self._commands([a, b, c])
        result = self.run_checker("--files", str(a), str(b), str(c))
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("orphan include <chrono>", result.stdout)
        self.assertIn("orphan include <stdexcept>", result.stdout)
        self.assertIn("new_violations=2", result.stderr)

    def test_files_accepts_repo_relative_paths(self) -> None:
        """pre-commit 传的是 `git diff --cached` 的相对路径，不是绝对路径。

        相对路径按 `--root` 解析；`./` 前缀也要接受（`git` 两种形态都可能出现）。
        """
        orphan = self._write("src/new_orphan.cpp", self.ORPHAN)
        self._commands([orphan])
        result = self.run_checker("--files", "src/new_orphan.cpp")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("orphan include <chrono>", result.stdout)

        dot = self.run_checker("--files", "./src/new_orphan.cpp")
        self.assertEqual(dot.returncode, 1, dot.stdout + dot.stderr)
        self.assertIn("orphan include <chrono>", dot.stdout)

    # -- 2. 只判给定子集 -------------------------------------------------

    def test_files_ignores_paths_outside_the_set(self) -> None:
        """不在 `--files` 里的 TU 有孤儿也不报：`--files` 是过滤，不是放宽判据。

        反向验证：把过滤删掉（`--files` 退化成全仓扫描），本用例红——那意味着
        pre-commit 仍在扫全仓（17–20s），票面的「新增开销 ≤2s」不成立。
        """
        wanted = self._write("wanted.cpp", "#include <cstddef>\nint ok() { return 1; }\n")
        other = self._write("other.cpp", self.ORPHAN)
        self._commands([wanted, other])
        result = self.run_checker("--files", str(wanted))
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("orphan include <cstddef>", result.stdout)
        self.assertNotIn("other.cpp", result.stdout,
                         "--files must not scan TUs outside the given set")

    def test_files_respects_baseline(self) -> None:
        """`--files` 模式照样读存量基线：基线内的组合不判红（口径与全仓一致）。"""
        orphan = self._write("probe.cpp", self.ORPHAN)
        self._commands([orphan])
        baseline = self.root / "scripts" / "include_hygiene_baseline.txt"
        baseline.parent.mkdir(parents=True, exist_ok=True)
        baseline.write_text("probe.cpp|chrono\n")
        result = self.run_checker("--files", str(orphan))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("baselined=1", result.stdout + result.stderr)

    def test_files_respects_nolint(self) -> None:
        """`--files` 模式照样认 `// NOLINT(include-hygiene)` 豁免。"""
        path = self._write("probe.cpp",
                           "#include <chrono>  // NOLINT(include-hygiene)\n"
                           "int answer() { return 42; }\n")
        self._commands([path])
        result = self.run_checker("--files", str(path))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("orphan include", result.stdout)

    # -- 3. 不在编译库 → exit 2（不静默通过） ----------------------------

    def test_files_path_without_compile_command_is_exit_2(self) -> None:
        """给定路径没有编译命令 → **exit 2 + 明确提示**，不是 exit 0。

        票面 AC 第三条。这是 pre-commit 场景的核心安全性质：staged 一个未进构建的
        新文件时，静默 0 会让 hook 显示「检查过了」而实际什么都没判。
        """
        orphan = self._write("probe.cpp", self.ORPHAN)
        self._commands([orphan])
        unknown = self._write("not_in_build.cpp", self.ORPHAN)
        result = self.run_checker("--files", str(unknown))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("not_in_build.cpp", result.stderr)
        self.assertIn("no compile command", result.stderr)

    def test_files_all_paths_unknown_is_exit_2(self) -> None:
        """一个都不命中时同样是 exit 2，且提示要能指导动作（跑 setup / 指定 TU）。"""
        self._commands([])
        missing = self._write("orphan.cpp", self.ORPHAN)
        result = self.run_checker("--files", str(missing))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("no compile command", result.stderr)
        self.assertIn("compile_commands.json", result.stderr)

    def test_files_path_missing_from_disk_is_exit_2(self) -> None:
        """路径根本不存在（staged 删除/改名）→ exit 2，不静默跳过。"""
        orphan = self._write("probe.cpp", self.ORPHAN)
        self._commands([orphan])
        result = self.run_checker("--files", str(self.root / "gone.cpp"))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("gone.cpp", result.stderr)

    def test_files_with_explicit_compile_commands(self) -> None:
        """`--files` 与 `--compile-commands` 可组合（pre-commit 显式定位编译库）。"""
        orphan = self._write("probe.cpp", self.ORPHAN)
        self._commands([orphan])
        result = self.run_checker(
            "--files", str(orphan),
            "--compile-commands", str(self.root / "compile_commands.json"))
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("orphan include <chrono>", result.stdout)

    def test_files_without_compile_commands_still_skips(self) -> None:
        """无编译库时 `--files` 沿用既有降级口径：**SKIP + exit 0**（不是 exit 2）。

        区分两种「没有编译库」：自动探测不到 → 跳过（CI 在 setup 前跑 preflight，
        判红会让每张 PR 直接红）；显式 `--compile-commands` 指到不存在的文件 →
        exit 2（配置错误）。`--files` 不改变这个口径——pre-commit 靠 exit 0 + 打印
        提示实现「不阻断」。
        """
        orphan = self._write("probe.cpp", self.ORPHAN)
        result = self.run_checker("--files", str(orphan))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("SKIP", result.stdout)

    # -- 4. --allow-missing-files（pre-commit 专用降级） -----------------

    def test_allow_missing_files_skips_unjudgeable_paths(self) -> None:
        """`--allow-missing-files` 把「不在编译库」降级为跳过，其余路径照判。

        这是 pre-commit 的形态：staged 一个新 `.cpp`（还没重新 configure）不该让整次
        检查作废——那会误拦每一次「新增文件」提交。判据集合里没有它本身不构成漏检
        （它还没进任何编译目标，收尾整轮 preflight 覆盖）。
        """
        orphan = self._write("known_orphan.cpp", self.ORPHAN)
        new_file = self._write("brand_new.cpp", self.ORPHAN)
        self._commands([orphan])

        strict = self.run_checker("--files", str(orphan), str(new_file))
        self.assertEqual(strict.returncode, 2, strict.stdout + strict.stderr)

        lenient = self.run_checker("--allow-missing-files",
                                   "--files", str(orphan), str(new_file))
        self.assertEqual(lenient.returncode, 1, lenient.stdout + lenient.stderr)
        self.assertIn("orphan include <chrono>", lenient.stdout)
        # 诊断行走 stderr（hook 原样转发，不必匹配 stdout 文本形态）
        self.assertIn("not judged (absent from compile database)", lenient.stderr)
        self.assertIn("brand_new.cpp", lenient.stderr)

    def test_allow_missing_files_all_absent_is_skip(self) -> None:
        """全部路径都不在编译库 → SKIP + exit 0（hook 场景：一批全新文件）。"""
        new_file = self._write("brand_new.cpp", self.ORPHAN)
        self._commands([])
        result = self.run_checker("--allow-missing-files", "--files", str(new_file))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("SKIP", result.stderr)

    def test_allow_missing_files_still_errors_on_vanished_path(self) -> None:
        """路径不在磁盘上（staged 删除/改名）**仍然** exit 2——那不是常态，是错。

        `--allow-missing-files` 只放宽「不在编译数据库里」这一类；放宽到「路径不存在
        也算通过」会让 hook 对写错的路径静默通过。
        """
        probe = self._write("probe.cpp", self.ORPHAN)
        self._commands([probe])
        result = self.run_checker("--allow-missing-files",
                                  "--files", str(self.root / "gone.cpp"))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("gone.cpp", result.stderr)

    def test_files_path_outside_root_is_exit_2(self) -> None:
        """`--root` 之外的路径必须 exit 2，不能静默 rc=0。

        `scan()` 只产出 root 相对路径，root 外的 TU 会被它 `continue` 掉。若
        `select_entries` 不先拦，`--files /tmp/x.cpp` 会「接受了但什么都没判」→ rc=0，
        正是本模式要防的静默通过（#711 审查实测复现）。`--files` 的真实调用方
        （pre-commit / 手工）给的都是仓内路径，所以这不是正常输入。
        """
        orphan = self._write("probe.cpp", self.ORPHAN)
        self._commands([orphan])
        with tempfile.TemporaryDirectory(prefix="ih-outside-") as other:
            outside = Path(other) / "outside.cpp"
            outside.write_text(self.ORPHAN)
            for flags in (("--files", str(outside)),
                          ("--allow-missing-files", "--files", str(outside))):
                with self.subTest(flags=flags):
                    result = self.run_checker(*flags)
                    self.assertEqual(result.returncode, 2,
                                     result.stdout + result.stderr)
                    self.assertIn("outside --root", result.stderr)

    def test_files_does_not_report_stale_baseline_entries(self) -> None:
        """子集模式**不报**「基线条目不再命中」——那是全仓模式的结论。

        基线含子集外的条目是常态（子集扫描天然看不到其余文件）。拿子集算 stale 会把
        「没扫到」误报成「可以删掉」，诱导人去删掉仍然有效的存量豁免。
        """
        orphan = self._write("probe.cpp", self.ORPHAN)
        self._commands([orphan])
        baseline = self.root / "scripts" / "include_hygiene_baseline.txt"
        baseline.parent.mkdir(parents=True, exist_ok=True)
        baseline.write_text("probe.cpp|chrono\nother/outside.cpp|fstream\n")
        result = self.run_checker("--files", str(orphan))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("no longer matches", result.stdout,
                         "a subset scan must not judge baseline entries it "
                         "never looked at")

    def test_files_reports_utility_orphan_form(self) -> None:
        """#698 的第三处形态：`<utility>` 孤儿（`data_browser_controller_test.cpp`）。

        前两处（`<cstddef>` ×2）由 `test_files_reports_same_finding_as_full_scan` 与
        `test_files_multiple_paths` 覆盖；`<utility>` 的判别力不同——它是「删掉仍编得过
        （libstdc++ 经 `<bits/move.h>` 提供）但正文零命中」的典型，必须靠规范符号闸先放行、
        再由编译器证伪才报。反向验证：把 `find_candidates` 里的 `<utility>` 分支去掉，
        本用例红。
        """
        utility_orphan = self._write(
            "utility_orphan.cpp",
            "#include <utility>\nint answer() { return 42; }\n")
        self._commands([utility_orphan])
        result = self.run_checker("--files", str(utility_orphan))
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("orphan include <utility>", result.stdout)

    def test_update_baseline_rejected_with_files(self) -> None:
        """`--files` 与 `--update-baseline` 互斥（子集写盘会删掉子集外的全部基线）。"""
        orphan = self._write("probe.cpp", self.ORPHAN)
        self._commands([orphan])
        result = self.run_checker("--files", str(orphan), "--update-baseline")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("cannot be combined", result.stderr)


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


@unittest.skipIf(COMPILER is None, "no C++ compiler available")
class CompileDatabaseDiscoveryTest(unittest.TestCase):
    """自动发现编译数据库（#1038）：陈旧根副本不得遮蔽 build 树 DB 的新 TU。

    根副本由 `setup` 拷贝、完整构建时由 CMake 的 ALL 目标刷新；但只 configure 或
    `--target` 局部构建（不触发 ALL 目标）后，新增 C++ 源文件的 configure 只更新
    `build/*/*/*/compile_commands.json`，根副本保持陈旧。旧实现在候选顺序里固定优先
    根副本 → 新 TU 不在所选 DB 里，被全仓扫描静默跳过（#1009 的局部 preflight 因此
    报 `include-hygiene: OK` 的假绿）。

    本组锁三件事：
      1. 根副本陈旧（缺新 TU）、build 树 DB 含新 TU 时，自动模式全仓检查判定新 TU 的
         孤儿 include（exit 1），而不是静默 OK。
      2. 多个候选并存时取 mtime 最新的一份（含多个 build 树 DB 的场景）；mtime 相同时
         build 树 DB 优先（不被陈旧根副本遮蔽）。
      3. 显式 `--compile-commands` 仍严格按指定路径；`--files --allow-missing-files`
         的 hook 口径不退化（新 TU 在最新 DB 里要被判，不在任何 DB 里仍 note + SKIP）。
    """

    OLD_CLEAN = (
        "#include <chrono>\n"
        "long long tick() { return std::chrono::steady_clock::now()"
        ".time_since_epoch().count(); }\n"
    )
    NEW_ORPHAN = "#include <chrono>\nint answer() { return 42; }\n"

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="ih-discovery-")
        self.root = Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _write_tu(self, name: str, text: str) -> Path:
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def _write_db(self, rel: str, sources: list[Path]) -> Path:
        entries = [{
            "directory": str(self.root),
            "file": str(source),
            "command": f"{COMPILER} -std=c++20 -c {source} -o {source.stem}.o",
        } for source in sources]
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(entries))
        return path

    @staticmethod
    def _stamp(path: Path, seconds: int) -> None:
        os.utime(path, (seconds, seconds))

    def run_checker(self, *extra: str) -> subprocess.CompletedProcess:
        argv = [sys.executable, str(CHECKER), "--root", str(self.root),
                "--jobs", "1", *extra]
        return subprocess.run(argv, capture_output=True, text=True,
                              cwd=str(self.root), timeout=300)

    def _stale_root_fresh_build(self) -> tuple[Path, Path, Path]:
        """夹具：根 DB 陈旧（只有 old.cpp）、build 树 DB 含新 TU（new.cpp 孤儿）。"""
        old = self._write_tu("old.cpp", self.OLD_CLEAN)
        new = self._write_tu("new.cpp", self.NEW_ORPHAN)
        root_db = self._write_db("compile_commands.json", [old])
        build_db = self._write_db(
            "build/linux/x86_64/Release/compile_commands.json", [old, new])
        self._stamp(root_db, 1_600_000_000)
        self._stamp(build_db, 1_600_000_100)
        return root_db, build_db, new

    def test_stale_root_copy_does_not_shadow_new_tu_in_build_db(self) -> None:
        """#1038 核心回归：根副本陈旧但 build DB 含新 TU → 新 TU 的孤儿必须判红。

        反向验证：旧实现固定返回根副本 → 本夹具 exit 0 + `include-hygiene: OK`（假绿）；
        改为取 mtime 最新候选（build DB 更新）后 exit 1 并报出新 TU 的孤儿 include。
        """
        self._stale_root_fresh_build()
        result = self.run_checker()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("new.cpp: orphan include <chrono>", result.stdout)
        self.assertIn("new_violations=1", result.stderr)
        self.assertNotIn("old.cpp: orphan", result.stdout)

    def test_newest_candidate_wins_across_multiple_build_tree_dbs(self) -> None:
        """多个候选并存时取 mtime 最新的一份（不是固定根副本、也不是字典序首项）。"""
        old = self._write_tu("old.cpp", self.OLD_CLEAN)
        new = self._write_tu("new.cpp", self.NEW_ORPHAN)
        # Debug 字典序在 Release 前且陈旧（缺 new.cpp）；Release 最新且含 new.cpp；
        # 根副本夹在中间、同样陈旧 → 只有按 mtime 取最新才会命中 Release。
        debug_db = self._write_db(
            "build/linux/x86_64/Debug/compile_commands.json", [old])
        release_db = self._write_db(
            "build/linux/x86_64/Release/compile_commands.json", [old, new])
        root_db = self._write_db("compile_commands.json", [old])
        self._stamp(debug_db, 1_600_000_000)
        self._stamp(root_db, 1_600_000_050)
        self._stamp(release_db, 1_600_000_100)

        result = self.run_checker()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("new.cpp: orphan include <chrono>", result.stdout)

    def test_equal_mtime_prefers_build_tree_db_over_root_copy(self) -> None:
        """mtime 相同（粗粒度时间戳 / 同刻拷贝）时 build 树 DB 优先，仍判到新 TU。"""
        root_db, build_db, _new = self._stale_root_fresh_build()
        self._stamp(root_db, 1_600_000_000)
        self._stamp(build_db, 1_600_000_000)
        result = self.run_checker()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("new.cpp: orphan include <chrono>", result.stdout)

    def test_explicit_compile_commands_is_still_strict_path(self) -> None:
        """显式 `--compile-commands` 仍严格按给定路径：指定陈旧根副本时不改选 build DB。"""
        root_db, _build_db, _new = self._stale_root_fresh_build()
        result = self.run_checker("--compile-commands", str(root_db))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("include-hygiene: OK", result.stdout)
        self.assertNotIn("new.cpp", result.stdout)

    def test_files_allow_missing_uses_newest_db_without_degrading_hook_contract(
            self) -> None:
        """hook 口径不退化：新 TU 在最新 DB 里要被判；不在任何 DB 里仍 note + SKIP。"""
        _root_db, _build_db, new = self._stale_root_fresh_build()
        old = self.root / "old.cpp"

        judged = self.run_checker(
            "--allow-missing-files", "--files", str(new))
        self.assertEqual(judged.returncode, 1, judged.stdout + judged.stderr)
        self.assertIn("orphan include <chrono>", judged.stdout)
        self.assertNotIn("not judged", judged.stderr)

        ghost = self._write_tu("ghost.cpp", self.NEW_ORPHAN)
        skipped = self.run_checker(
            "--allow-missing-files", "--files", str(ghost), str(old))
        self.assertEqual(skipped.returncode, 0, skipped.stdout + skipped.stderr)
        self.assertIn("not judged (absent from compile database)", skipped.stderr)
        self.assertIn("ghost.cpp", skipped.stderr)
        self.assertIn("include-hygiene: OK files=1", skipped.stdout)


class SelftestTest(unittest.TestCase):
    def test_selftest_passes(self) -> None:
        result = subprocess.run([sys.executable, str(CHECKER), "--selftest"],
                                capture_output=True, text=True, timeout=300)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("selftest: OK", result.stdout)


class HookWiringTest(unittest.TestCase):
    """`.githooks/pre-commit` 的 include hygiene 接线（#711）。

    断言的是 **hook 的行为**，不是 hook 源码里有没有某段字符串——后者在调用形态变化后
    会静默失效（`docs/unit-test-standard.md` §1.1「断言能失败」）。先例是
    `test_check_log_format.py::ScanScopeTest`（真跑 hook + 桩检查器）。

    做法：临时 mini 仓库里放真 hook + 一个**桩** `scripts/check_include_hygiene.py`
    （把收到的 argv 记进文件、按预置退出码退出），然后断言：
      - staged `apps/`/`libs/` 的 `.cpp` 会以 `--files` 调用脚本（传了哪些路径）；
      - 脚本报红（桩 rc=1）时 hook **阻断**；
      - staged 只有 docs 时**不调用**脚本（反例，防「无条件跑」的退化实现也通过）；
      - `DZ_SKIP_HOOKS=1` 仍然完全不跑（逃生口不能丢）；
      - 检查器说「跳过/没判」时提示必须到达用户（两路输出都不许被过滤）；
      - 没有 python 时告警 + 放行，不崩溃。
    **不在这里断言「≤2s」**：`docs/unit-test-standard.md` §1.5 明确要求用例不依赖墙钟
    时间，计时断言在慢机/CI 抖动下会变成假红（本仓曾为绝对超时用例付过代价）。新增开销
    的口径与实测值记在 `.githooks/pre-commit` 的 `#711` 段与 ticket-closeout §2，属
    「人工计时 + 设计约束」，不转成机器断言。
    """

    @staticmethod
    def _stub_script(repo: Path, exit_code: int, stderr_text: str = "") -> Path:
        scripts = repo / "scripts"
        scripts.mkdir(exist_ok=True)
        record = repo / "hygiene-args.txt"
        stub = scripts / "check_include_hygiene.py"
        stub.write_text(
            "#!/usr/bin/env python3\n"
            "import sys, pathlib\n"
            f"p = pathlib.Path({str(record)!r})\n"
            "prev = p.read_text() if p.exists() else ''\n"
            "p.write_text(prev + ' '.join(sys.argv[1:]) + '\\n')\n"
            + (f"print({stderr_text!r} + ' [on-stdout]')\n" if stderr_text else "")
            + (f"print({stderr_text!r} + ' [on-stderr]', file=sys.stderr)\n"
               if stderr_text else "")
            + f"sys.exit({exit_code})\n",
            encoding="utf-8",
        )
        return record

    def _run_hook(self, staged: list[str], *, stub_exit: int = 0,
                  stub_stderr: str = "",
                  env_extra: dict[str, str] | None = None
                  ) -> tuple[subprocess.CompletedProcess, list[str]]:
        with tempfile.TemporaryDirectory(prefix="ih-hook-") as tmp:
            repo = Path(tmp)
            hook_dir = repo / ".githooks"
            hook_dir.mkdir()
            shutil.copy2(REPO_ROOT / ".githooks" / "pre-commit",
                         hook_dir / "pre-commit")
            record = self._stub_script(repo, stub_exit, stub_stderr)
            # 编译数据库桩：hook 只把它传给脚本，内容/真实性由脚本自己判。
            (repo / "compile_commands.json").write_text("[]", encoding="utf-8")
            for name in staged:
                path = repo / name
                path.parent.mkdir(parents=True, exist_ok=True)
                # 内容要让 clang-format 段无告警（真实编译器不参与本类用例）。
                path.write_text("int f() { return 1; }\n", encoding="utf-8")
            subprocess.run(["git", "init", "-q", str(repo)],
                           capture_output=True, check=False)
            subprocess.run(["git", "-C", str(repo), "add"] + staged,
                           capture_output=True, check=False)
            env = dict(os.environ)
            env.update(env_extra or {})
            proc = subprocess.run(["bash", str(hook_dir / "pre-commit")],
                                  capture_output=True, text=True,
                                  cwd=str(repo), env=env, timeout=120)
            text = record.read_text(encoding="utf-8") if record.exists() else ""
            calls = [" ".join(line.split()) for line in text.splitlines()
                     if line.strip()]
            return proc, calls

    def test_hook_calls_checker_with_files_for_staged_cpp(self) -> None:
        """staged 的 `apps/` `.cpp` → 脚本以 `--allow-missing-files --files <path>` 调用。"""
        _, calls = self._run_hook(["apps/webui/some_tu.cpp"])
        self.assertTrue(calls, "pre-commit did not invoke include hygiene for a "
                               "staged apps/ translation unit")
        joined = " ".join(calls)
        self.assertIn("--files", joined)
        self.assertIn("apps/webui/some_tu.cpp", joined,
                      f"staged path was not passed to the checker: {joined}")
        self.assertIn("--allow-missing-files", joined,
                      "hook must let the script skip files absent from the "
                      "compile database instead of blocking on them")

    def test_hook_checks_libs_cpp_too(self) -> None:
        """`libs/` 与 `apps/` 同等对待（include hygiene 的覆盖面是两者）。"""
        _, calls = self._run_hook(["libs/core/src/some_tu.cpp"])
        self.assertIn("libs/core/src/some_tu.cpp", " ".join(calls))

    def test_hook_blocks_when_checker_fails(self) -> None:
        """脚本报红（rc=1）→ hook 退出码非 0（孤儿 include 必须挡住提交）。"""
        proc, calls = self._run_hook(["apps/webui/some_tu.cpp"], stub_exit=1)
        self.assertTrue(calls, "checker was not invoked at all")
        self.assertNotEqual(proc.returncode, 0,
                            "hook must block when include hygiene fails")
        self.assertIn("include hygiene", proc.stderr)

    def test_hook_does_not_invoke_checker_for_docs_only(self) -> None:
        """反例：只有文档改动时不调用脚本（防「无条件跑」的退化实现也通过）。"""
        _, calls = self._run_hook(["docs/agents/review-checklist.md"])
        self.assertEqual(calls, [])

    def test_hook_does_not_invoke_checker_for_cpp_headers(self) -> None:
        """头文件不是 TU：只有 staged `.h` 时不触发（判据集合里没有头文件）。"""
        _, calls = self._run_hook(["libs/core/include/dztrader/core.h"])
        self.assertEqual(calls, [])

    def test_skip_hooks_env_still_bypasses_everything(self) -> None:
        """`DZ_SKIP_HOOKS=1` 逃生口不能被新分支破坏。"""
        proc, calls = self._run_hook(["apps/webui/some_tu.cpp"], stub_exit=1,
                                     env_extra={"DZ_SKIP_HOOKS": "1"})
        self.assertEqual(proc.returncode, 0)
        self.assertEqual(calls, [])

    def test_hook_forwards_checker_skip_message(self) -> None:
        """脚本说「跳过 / 没判」时，hook 必须把该提示转给用户。

        这是「不静默通过」在 hook 侧的另一半：脚本 exit 0 不等于「判过了」。hook 若不
        转发 SKIP／not judged 行，一次「没有编译库」的提交看起来与「检查通过」完全一样。
        反向验证：把 hook 的输出转发改回 `>/dev/null 2>&1`，本用例红。
        """
        # 真实脚本两种流都会用：无编译库的 SKIP 在 stdout、not judged 在 stderr。
        # 桩同时打两路，hook 必须两路都转（任何一路被 `2>/dev/null` / `grep '^note:'`
        # 之类的过滤丢掉，本用例都红）。
        proc, calls = self._run_hook(["apps/webui/some_tu.cpp"], stub_exit=0,
                                     stub_stderr="include-hygiene: SKIP - no db")
        self.assertTrue(calls, "checker was not invoked at all")
        self.assertEqual(proc.returncode, 0)
        # hook 把检查器的两路输出都汇到自己的 stderr（对用户而言是同一条诊断流）。
        # 两个标记必须**都**在：任何一个流被过滤掉，本用例就红。
        self.assertIn("SKIP - no db [on-stdout]", proc.stderr,
                      "hook swallowed the checker's stdout - a skipped check "
                      "must not look like a passing one")
        self.assertIn("SKIP - no db [on-stderr]", proc.stderr,
                      "hook swallowed the checker's stderr")

    def test_hook_warns_and_continues_without_python(self) -> None:
        """没有 python 时降级为告警 + 放行，不是崩溃也不是静默。

        PATH 不能整条清掉（hook 自己要靠 PATH 找到 bash/util），所以做一个只含系统
        bin、但没有 `python3` / `python` 的 shim 目录：hook 里 `command -v python3`
        因此失败，走降级分支。
        """
        with tempfile.TemporaryDirectory(prefix="ih-nopy-") as shim:
            for tool in ("bash", "git", "sh", "grep", "cat", "mktemp", "rm"):
                src = shutil.which(tool)
                if src:
                    (Path(shim) / tool).symlink_to(src)
            proc, calls = self._run_hook(["apps/webui/some_tu.cpp"],
                                         env_extra={"PATH": shim})
        self.assertEqual(calls, [], "checker cannot run without python")
        self.assertEqual(proc.returncode, 0,
                         "a missing python interpreter must not block commits")
        self.assertIn("skipping include hygiene", proc.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
