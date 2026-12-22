#!/usr/bin/env python3
"""tests for scripts/check_msvc_hazards.py 的 R8（#874）、R9（#1080）与 R6（#908）

这些用例锁定的是**进程级 CLI 契约**，不是内部函数：`--selftest` 的退出码与用例数，
以及「首个宏实参里丢弃 `[[nodiscard]]` 返回值」在真实文件输入下报 `文件:行号: R8:`、
显式丢弃则退出 0；R9 则在真实文件输入下报 `文件:行号: R9:`（同一函数内层块局部变量
遮蔽外层局部），修复后形态退出 0。内置 `--selftest` 覆盖内存 fixture 的判定细节；
这一层补的是参数接线、输出形态与退出码（只测内部函数会放过「消息打错流 / 退出码吞掉」
这类真实故障）。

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
EXPECTED_SELFTEST_CASES = 20


def run_checker(*args: str, cwd: Path = REPO_ROOT) -> subprocess.CompletedProcess:
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        cwd=cwd, capture_output=True, text=True)


class MsvcHazardR6Test(unittest.TestCase):
    """R6 only requires the CTP DLL copy when a *test* target links `dztd_ctp_api` (#908)."""

    CTP_CMAKE = "apps/ctp/CMakeLists.txt"

    def _run_ctp_cmake(self, content: str) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory(prefix="dz_r6_") as tmp:
            path = Path(tmp) / self.CTP_CMAKE
            path.parent.mkdir(parents=True)
            path.write_text(content, encoding="utf-8")
            return run_checker(self.CTP_CMAKE, cwd=Path(tmp))

    def test_fake_lib_test_targets_do_not_need_dll_copy(self):
        result = self._run_ctp_cmake(
            "add_library(dztd_ctp_api INTERFACE)\n"
            "target_link_libraries(dztd_ctp_api INTERFACE \"-l:thosttraderapi_se.so\")\n"
            "add_library(dztd_ctp_fake STATIC fake.cpp)\n"
            "add_executable(dztd_ctp main.cpp)\n"
            "target_link_libraries(dztd_ctp PRIVATE dztd_ctp_api)\n"
            "add_executable(dztd_ctp_td_position_lifecycle_test test.cpp)\n"
            "target_link_libraries(dztd_ctp_td_position_lifecycle_test PRIVATE dztd_ctp_fake)\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)

    def test_real_ctp_test_target_without_copy_is_reported(self):
        result = self._run_ctp_cmake(
            "add_library(dztd_ctp_api INTERFACE)\n"
            "add_executable(dztd_ctp_td_position_lifecycle_test test.cpp)\n"
            "target_link_libraries(dztd_ctp_td_position_lifecycle_test PRIVATE dztd_ctp_api)\n")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("R6:", result.stdout)

    def test_real_ctp_test_target_with_copy_is_clean(self):
        result = self._run_ctp_cmake(
            "add_library(dztd_ctp_api INTERFACE)\n"
            "add_executable(dztd_ctp_td_position_lifecycle_test test.cpp)\n"
            "target_link_libraries(dztd_ctp_td_position_lifecycle_test PRIVATE dztd_ctp_api)\n"
            "dz_add_test(dztd_ctp_td_position_lifecycle_test\n"
            "    POST_BUILD_COMMAND ${CMAKE_COMMAND} -E copy_if_different "
            "\"${CTP_TD_DLL}\" \"${DZ_TESTS_DIR}\")\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_commented_out_real_link_does_not_trigger(self):
        result = self._run_ctp_cmake(
            "add_library(dztd_ctp_api INTERFACE)\n"
            "add_executable(dztd_ctp_td_position_lifecycle_test test.cpp)\n"
            "# target_link_libraries(dztd_ctp_td_position_lifecycle_test PRIVATE dztd_ctp_api)\n"
            "target_link_libraries(dztd_ctp_td_position_lifecycle_test PRIVATE dztd_ctp_fake)\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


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


class MsvcHazardR9Test(unittest.TestCase):
    PRE_1072 = (
        "void handle_strategy_register() {\n"
        "    bool duplicate = false;\n"
        "    try {\n"
        "        register_strategy();\n"
        "    } catch (const Exception& e) {\n"
        "        const bool duplicate = e.code() == DZ_EC_ALREADY_EXISTS;\n"
        "        (void)duplicate;\n"
        "    }\n"
        "}\n"
    )
    POST_1072 = PRE_1072.replace("bool duplicate = false;", "bool name_taken = false;")

    def _run_cpp(self, content: str) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory(prefix="dz_r9_") as tmp:
            path = Path(tmp) / "shm_manager_frame.cpp"
            path.write_text(content, encoding="utf-8")
            return run_checker(path.name, cwd=Path(tmp))

    def test_nested_block_local_shadowing_is_reported(self):
        result = self._run_cpp(self.PRE_1072)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("shm_manager_frame.cpp:6: R9:", result.stdout)
        self.assertIn("duplicate", result.stdout)
        self.assertIn("C4456", result.stdout)
        self.assertIn("C2220", result.stdout)
        self.assertIn("rename", result.stdout)

    def test_renamed_outer_local_is_clean(self):
        result = self._run_cpp(self.POST_1072)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)
        self.assertNotIn("R9:", result.stdout)


if __name__ == "__main__":
    unittest.main()
