#!/usr/bin/env python3
"""tests for scripts/check_msvc_hazards.py 的 R8（#874）、R9（#1080）、R10（#1308）、
R11（#1337）、R12（#1345）、R13（#1356）与 R6（#908）

这些用例锁定的是**进程级 CLI 契约**，不是内部函数：`--selftest` 的退出码与用例数，
以及「首个宏实参里丢弃 `[[nodiscard]]` 返回值」在真实文件输入下报 `文件:行号: R8:`、
显式丢弃则退出 0；R9 则在真实文件输入下报 `文件:行号: R9:`（同一函数内层块局部变量
遮蔽外层局部），修复后形态退出 0；R10 在 CMake 文件输入下报非法 MSVC 告警开关
`/w4062`（`文件:行号: R10:`），合法形态退出 0；R11 在 C++ 文件输入下报未加限定的
Windows SDK 宏标识符 `small`/`near`/`far`（`文件:行号: R11:`），`small_resp`、字符串
字面量与限定名退出 0；R12 在 C++ 文件输入下报把 path 拼接实参传给 std::string 首参
函数的调用（`文件:行号: R12:` + `.string()` 修法），`.string()` 包裹与 path 首参函数
退出 0；R13 在 C++ 文件输入下报 `std::chrono::file_clock::to_sys` / `from_sys` 调用
（`文件:行号: R13:` + `time_point_cast` 差值平移修法），仅注释提及与 `file_clock::now()` /
`to_utc()` / `from_utc()` 退出 0。内置 `--selftest` 覆盖内存 fixture 的判定细节；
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
EXPECTED_SELFTEST_CASES = 53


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
        "        const bool duplicate = e.code() == ErrorCode::AlreadyExists;\n"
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


class MsvcHazardR10Test(unittest.TestCase):
    """R10 rejects invalid MSVC warning switches in add/target_compile_options (#1308)."""

    def _run_cmake(self, content: str,
                   relpath: str = "CMakeLists.txt") -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory(prefix="dz_r10_") as tmp:
            path = Path(tmp) / relpath
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content, encoding="utf-8")
            return run_checker(relpath, cwd=Path(tmp))

    def test_invalid_four_digit_switch_is_reported(self):
        result = self._run_cmake(
            "project(demo)\n"
            "if(MSVC)\n"
            "    add_compile_options(/w4062)\n"
            "endif()\n")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("CMakeLists.txt:3: R10:", result.stdout)
        self.assertIn("/w4062", result.stdout)
        self.assertIn("/w4<nnnn>", result.stdout)
        self.assertIn("/w1<nnnn>", result.stdout)

    def test_target_compile_options_invalid_switch_is_reported(self):
        result = self._run_cmake(
            "add_library(demo STATIC demo.cpp)\n"
            "target_compile_options(demo PRIVATE /w4062)\n")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("CMakeLists.txt:2: R10:", result.stdout)
        self.assertIn("target_compile_options", result.stdout)

    def test_legal_warning_switches_are_clean(self):
        result = self._run_cmake(
            "add_compile_options(/w /Wall /W0 /W1 /W2 /W3 /W4 /WX "
            "/w44062 /w14062 /wd4702 /we4458 /wo2268 /wv:18)\n"
            "target_compile_options(demo PRIVATE /wd4702)\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)
        self.assertNotIn("R10:", result.stdout)

    def test_invalid_switch_in_generator_expression_is_reported(self):
        result = self._run_cmake(
            "add_compile_options($<$<CXX_COMPILER_ID:MSVC>:/w4062>)\n")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("CMakeLists.txt:1: R10:", result.stdout)
        self.assertIn("/w4062", result.stdout)

    def test_quoted_invalid_switch_is_reported(self):
        result = self._run_cmake('add_compile_options("/w4062")\n')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("CMakeLists.txt:1: R10:", result.stdout)
        self.assertIn("/w4062", result.stdout)

    def test_generator_expression_with_legal_switch_is_clean(self):
        result = self._run_cmake(
            "add_compile_options($<$<CONFIG:Release>:/WX>)\n"
            "add_compile_options($<$<CXX_COMPILER_ID:MSVC>:/w44062>)\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)
        self.assertNotIn("R10:", result.stdout)

    def test_commented_invalid_switch_is_not_reported(self):
        result = self._run_cmake(
            "# add_compile_options(/w4062)\n"
            "add_compile_options(/W4)\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)
        self.assertNotIn("R10:", result.stdout)

    def test_other_cmake_commands_are_out_of_scope(self):
        result = self._run_cmake(
            'set(CMAKE_CXX_FLAGS "/w4062")\n'
            "message(STATUS /w4062)\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)
        self.assertNotIn("R10:", result.stdout)

    def test_cmake_module_file_is_scanned(self):
        result = self._run_cmake(
            "add_compile_options(/w4062)\n",
            relpath="cmake/helpers.cmake")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("cmake/helpers.cmake:1: R10:", result.stdout)

    def test_uppercase_cmake_command_invalid_switch_is_reported(self):
        result = self._run_cmake(
            "ADD_COMPILE_OPTIONS(/w4062)\n"
            "TARGET_COMPILE_OPTIONS(demo PRIVATE /w4062)\n")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("CMakeLists.txt:1: R10:", result.stdout)
        self.assertIn("CMakeLists.txt:2: R10:", result.stdout)
        self.assertIn("ADD_COMPILE_OPTIONS", result.stdout)
        self.assertIn("TARGET_COMPILE_OPTIONS", result.stdout)

    def test_path_like_tokens_are_not_reported(self):
        result = self._run_cmake("add_compile_options(/work /web)\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)
        self.assertNotIn("R10:", result.stdout)


class MsvcHazardR11Test(unittest.TestCase):
    """R11 rejects Windows SDK macro identifiers used unqualified (#1337)."""

    def _run_cpp(self, content: str) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory(prefix="dz_r11_") as tmp:
            path = Path(tmp) / "strategy_controller_test.cpp"
            path.write_text(content, encoding="utf-8")
            return run_checker(path.name, cwd=Path(tmp))

    def test_small_identifier_is_reported(self):
        result = self._run_cpp(
            "void parse() {\n"
            "    const auto small = parse_body(small_resp);\n"
            "}\n")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("strategy_controller_test.cpp:2: R11:", result.stdout)
        self.assertIn("small", result.stdout)
        self.assertIn("rename", result.stdout)

    def test_qualified_names_and_word_forms_are_clean(self):
        result = self._run_cpp(
            "void f(int& out) {\n"
            "    const auto small_resp = \"small near far\";\n"
            "    out = std::near + obj.small + ptr->far;  // small near far\n"
            "    const auto small_body = small_resp;\n"
            "}\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)
        self.assertNotIn("R11:", result.stdout)


class MsvcHazardR12Test(unittest.TestCase):
    """R12 rejects path joins passed to std::string-first functions (#1345)."""

    def _run_cpp(self, content: str) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory(prefix="dz_r12_") as tmp:
            path = Path(tmp) / "strategy_controller_test.cpp"
            path.write_text(content, encoding="utf-8")
            return run_checker(path.name, cwd=Path(tmp))

    def test_path_join_to_string_param_is_reported(self):
        result = self._run_cpp(
            "#include <filesystem>\n"
            "#include <string>\n"
            "static std::string read_disk_bytes(const std::string& path) { return path; }\n"
            "void t(const std::filesystem::path& work) {\n"
            "    EXPECT_EQ(read_disk_bytes(work / \"note.txt.tmp\" / \"keep.txt\"), \"keep\");\n"
            "}\n")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("strategy_controller_test.cpp:5: R12:", result.stdout)
        self.assertIn("read_disk_bytes", result.stdout)
        self.assertIn(".string()", result.stdout)

    def test_cross_file_declaration_index_is_resolved(self):
        with tempfile.TemporaryDirectory(prefix="dz_r12_cross_") as tmp:
            decl = Path(tmp) / "decl.h"
            decl.write_text(
                "#pragma once\n"
                "#include <string>\n"
                "std::string read_disk_bytes(const std::string& path);\n",
                encoding="utf-8")
            call = Path(tmp) / "call.cpp"
            call.write_text(
                "#include \"decl.h\"\n"
                "#include <filesystem>\n"
                "void t(const std::filesystem::path& work) {\n"
                "    EXPECT_EQ(read_disk_bytes(work / \"note.txt.tmp\"), \"keep\");\n"
                "}\n",
                encoding="utf-8")
            result = run_checker(str(decl), str(call))
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("call.cpp:4: R12:", result.stdout)
        self.assertIn("read_disk_bytes", result.stdout)

    def test_wrapped_dot_string_and_path_param_are_clean(self):
        result = self._run_cpp(
            "#include <filesystem>\n"
            "#include <string>\n"
            "static std::string read_disk_bytes(const std::string& path) { return path; }\n"
            "static std::string list_dir_names(const std::filesystem::path& path) "
            "{ return path.string(); }\n"
            "void t(const std::filesystem::path& work) {\n"
            "    EXPECT_EQ(read_disk_bytes((work / \"note.txt.tmp\").string()), \"keep\");\n"
            "    EXPECT_EQ(list_dir_names(work / \"note.txt.tmp\"), \"keep\");\n"
            "}\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)
        self.assertNotIn("R12:", result.stdout)


class MsvcHazardR13Test(unittest.TestCase):
    """R13 rejects file_clock::to_sys / from_sys (GNU extension, absent in MSVC STL) (#1356)."""

    def _run_cpp(self, content: str) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory(prefix="dz_r13_") as tmp:
            path = Path(tmp) / "strategy_file_audit.cpp"
            path.write_text(content, encoding="utf-8")
            return run_checker(path.name, cwd=Path(tmp))

    def test_to_sys_call_is_reported(self):
        result = self._run_cpp(
            "#include <chrono>\n"
            "void convert(std::chrono::file_clock::time_point file_time) {\n"
            "    const auto sys_time = std::chrono::file_clock::to_sys(file_time);\n"
            "    (void)sys_time;\n"
            "}\n")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("strategy_file_audit.cpp:3: R13:", result.stdout)
        self.assertIn("file_clock::to_sys", result.stdout)
        self.assertIn("MSVC", result.stdout)
        self.assertIn("time_point_cast", result.stdout)

    def test_from_sys_call_is_reported(self):
        result = self._run_cpp(
            "void convert(std::chrono::file_clock::time_point file_time) {\n"
            "    const auto sys_time = file_clock::from_sys(file_time);\n"
            "    (void)sys_time;\n"
            "}\n")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("strategy_file_audit.cpp:2: R13:", result.stdout)
        self.assertIn("file_clock::from_sys", result.stdout)

    def test_comment_mention_and_portable_forms_are_clean(self):
        result = self._run_cpp(
            "#include <chrono>\n"
            "// MSVC 的 file_clock 没有 to_sys：改用 time_point_cast 差值平移\n"
            "const char* doc = \"std::chrono::file_clock::to_sys(file_time)\";\n"
            "void convert(std::chrono::file_clock::time_point file_time) {\n"
            "    const auto now = std::chrono::file_clock::now();\n"
            "    const auto utc = std::chrono::file_clock::to_utc(file_time);\n"
            "    const auto back = std::chrono::file_clock::from_utc(utc);\n"
            "    (void)now;\n"
            "    (void)back;\n"
            "}\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)
        self.assertNotIn("R13:", result.stdout)


if __name__ == "__main__":
    unittest.main()
