#!/usr/bin/env python3
"""tests for scripts/check_msvc_hazards.py 的 R8（#874）

这些用例锁定的是**进程级 CLI 契约**，不是内部函数：`--selftest` 的退出码与用例数，
以及「首个宏实参里丢弃 `[[nodiscard]]` 返回值」在真实文件输入下报 `文件:行号: R8:`、
显式丢弃则退出 0。内置 `--selftest` 覆盖内存 fixture 的判定细节；这一层补的是参数接线、
输出形态与退出码（只测内部函数会放过「消息打错流 / 退出码吞掉」这类真实故障）。

selftest 的用例数在这里钉住：内置自测一旦因提前 return 只跑一半，`--selftest` 仍可能
exit 0，但断言数会变——这是「自测退化」的机械信号（同 scripts/tests/test_ci_gate.py 钉
assertion 数的理由）。

跑法（会被 preflight 的 unittest discovery 一起跑）：
    python3 -m unittest discover -s scripts/tests -k msvc_hazards -v
"""

from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "scripts" / "check_msvc_hazards.py"

# 内置 selftest 的用例数（`selftest: N cases passed`）。增删 fixture 时同步这里。
EXPECTED_SELFTEST_CASES = 10


def run_checker(*args: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        cwd=REPO_ROOT, capture_output=True, text=True)


class MsvcHazardR8Test(unittest.TestCase):
    def test_selftest_runs_all_cases(self):
        result = run_checker("--selftest")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("selftest: %d cases passed" % EXPECTED_SELFTEST_CASES,
                      result.stdout)
        self.assertNotIn("selftest FAIL", result.stderr)

    def test_discarded_nodiscard_return_is_reported(self):
        with tempfile.TemporaryDirectory(prefix="dz_r8_") as tmp:
            decl = Path(tmp) / "decl.h"
            decl.write_text(
                "#pragma once\nnamespace ns {\n[[nodiscard]] int f();\n}\n",
                encoding="utf-8")
            call = Path(tmp) / "call.cpp"
            call.write_text(
                '#include "decl.h"\nvoid g() {\n'
                '    EXPECT_THROW(ns::f(), std::exception);\n}\n',
                encoding="utf-8")
            result = run_checker(str(decl), str(call))
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("call.cpp:3: R8:", result.stdout)
        self.assertIn("[[nodiscard]] return value of 'ns::f'", result.stdout)
        self.assertIn("static_cast<void>", result.stdout)

    def test_explicit_discard_is_clean(self):
        with tempfile.TemporaryDirectory(prefix="dz_r8_") as tmp:
            decl = Path(tmp) / "decl.h"
            decl.write_text(
                "#pragma once\nnamespace ns {\n[[nodiscard]] int f();\n}\n",
                encoding="utf-8")
            call = Path(tmp) / "call.cpp"
            call.write_text(
                '#include "decl.h"\nvoid g() {\n'
                '    EXPECT_THROW((void)ns::f(), std::exception);\n}\n',
                encoding="utf-8")
            result = run_checker(str(decl), str(call))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)


if __name__ == "__main__":
    unittest.main()
