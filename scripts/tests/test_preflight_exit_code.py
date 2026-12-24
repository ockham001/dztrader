#!/usr/bin/env python3
"""test_preflight_exit_code.py — preflight.sh 退出码契约（#1143）

为什么需要：`scripts/preflight.sh` 头部把退出码契约写成
`0=全绿, 1=有检查失败, 2=环境不满足/步骤选择无效`，但旧实现在 `run_step` 失败分支把
失败步骤的原始 rc 原样 `exit "$rc"`。`check_clang_format` 走
`find ... | xargs -0 "$CF" --dry-run --Werror`，GNU xargs 在子命令失败时返回 123
（#1125 实测 `gate: FAILED preflight rc=123`），按退出码分类的工具会把「检查失败」
误判成未知状态。修复后检查步骤非零失败归一为 1（步骤自身返回 2 = 环境/用法错误时
保持 2），同时把子工具原始 rc 留在失败行（`FAILED (rc=123, Ns)`）供排障；顶层环境
缺失与 `--only`/`--from` 选择无效仍是 2。

夹具不依赖真实 clang-format：用临时假 `clang-format`（`--version` 报 21.x，其余调用
按 `DZ_FAKE_CLANG_FORMAT_RC` 退出），通过 `CLANG_FORMAT` 环境变量与 `--only
"clang-format"` 只跑那一步；步骤返回 2 的环境错误路径用假 `PYTHON` 夹具（`--only
"log format"`）覆盖。`run_step` 的失败分支若退回原样透传，rc=123 用例立刻红；若把
rc=2 也吞成 1，rc=2 用例红。

跑法（被 preflight 的 check_ci_budget 里的 unittest discovery 自动执行）：
    python3 -m unittest scripts/tests/test_preflight_exit_code.py -v
    python3 scripts/tests/test_preflight_exit_code.py -v

退出码：0=通过，1=有失败。
"""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
PREFLIGHT = REPO_ROOT / "scripts" / "preflight.sh"

_FAKE_CLANG_FORMAT = """#!/usr/bin/env sh
# 假 clang-format 夹具（#1143）：--version 通过 preflight 的 21.x 探测，
# 其余调用按 DZ_FAKE_CLANG_FORMAT_RC 退出（0=全绿；123=模拟 GNU xargs 的子命令失败）。
if [ "${1:-}" = "--version" ]; then
    printf 'clang-format version 21.0.0 (test fixture)\\n'
    exit 0
fi
exit "${DZ_FAKE_CLANG_FORMAT_RC:-0}"
"""

_FAKE_PYTHON = """#!/usr/bin/env sh
# 假 python 夹具（#1143）：让被选中的检查步骤按 DZ_FAKE_PYTHON_RC 返回（2=环境/用法错误）。
exit "${DZ_FAKE_PYTHON_RC:-0}"
"""


class PreflightExitCodeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        if not PREFLIGHT.is_file():
            raise AssertionError(f"preflight.sh not found: {PREFLIGHT}")
        cls._tmp = tempfile.mkdtemp(prefix="preflight-exit-")
        cls.fake_cf = Path(cls._tmp) / "clang-format"
        cls.fake_cf.write_text(_FAKE_CLANG_FORMAT, encoding="utf-8")
        cls.fake_cf.chmod(0o755)
        cls.fake_python = Path(cls._tmp) / "python"
        cls.fake_python.write_text(_FAKE_PYTHON, encoding="utf-8")
        cls.fake_python.chmod(0o755)

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls._tmp, ignore_errors=True)

    def _run(
        self,
        args: list[str],
        *,
        clang_format: Path | str | None = None,
        step_rc: int = 0,
        python_rc: int | None = None,
    ) -> subprocess.CompletedProcess[str]:
        env = os.environ.copy()
        env["CLANG_FORMAT"] = str(self.fake_cf if clang_format is None else clang_format)
        env["DZ_FAKE_CLANG_FORMAT_RC"] = str(step_rc)
        if python_rc is not None:
            env["PYTHON"] = str(self.fake_python)
            env["DZ_FAKE_PYTHON_RC"] = str(python_rc)
        return subprocess.run(
            ["bash", str(PREFLIGHT), *args],
            cwd=str(REPO_ROOT),
            env=env,
            capture_output=True,
            text=True,
            timeout=120,
            check=False,
        )

    def test_step_failure_rc123_exits_1_and_keeps_raw_rc(self) -> None:
        """步骤原始 rc=123 → 整脚本退出 1，失败行保留原始 rc 供排障。"""
        result = self._run(["--only", "clang-format"], step_rc=123)
        self.assertEqual(
            result.returncode,
            1,
            f"step rc=123 必须归一为 exit 1（旧实现透传 123）\n"
            f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}",
        )
        self.assertIn("clang-format 21.x dry-run", result.stdout)
        self.assertIn("FAILED (rc=123", result.stderr)
        self.assertRegex(result.stderr, r"FAILED \(rc=123, \d+s\)")
        self.assertNotIn("all 1 checks passed", result.stdout)

    def test_step_env_error_rc2_keeps_exit_2(self) -> None:
        """步骤返回 2（环境/用法错误，如缺 node_modules）→ 整脚本仍退出 2，不归一成 1。"""
        result = self._run(["--only", "log format"], python_rc=2)
        self.assertEqual(
            result.returncode,
            2,
            f"步骤 rc=2 必须保持 exit 2（不能被归一成 1）\n"
            f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}",
        )
        self.assertIn("[1] log format (apps/ libs/ strategies/)", result.stdout)
        self.assertRegex(result.stderr, r"FAILED \(rc=2, \d+s\)")

    def test_all_green_exits_0(self) -> None:
        """步骤全绿（rc=0）→ 整脚本退出 0（归一修复不把成功吞成非零）。"""
        result = self._run(["--only", "clang-format"], step_rc=0)
        self.assertEqual(
            result.returncode,
            0,
            f"全绿必须 exit 0\nstdout:\n{result.stdout}\nstderr:\n{result.stderr}",
        )
        self.assertIn("ok (", result.stdout)
        self.assertIn("preflight: all 1 checks passed", result.stdout)

    def test_invalid_step_selection_exits_2(self) -> None:
        """--only / --from 未匹配任何步骤 → 选择无效仍退出 2（不受归一影响）。"""
        for flag in ("--only", "--from"):
            with self.subTest(flag=flag):
                result = self._run([flag, "no-such-preflight-step"])
                self.assertEqual(
                    result.returncode,
                    2,
                    f"{flag} 未匹配必须 exit 2\nstdout:\n{result.stdout}\n"
                    f"stderr:\n{result.stderr}",
                )
                self.assertIn("matched no step: no-such-preflight-step", result.stderr)
                self.assertIn("available steps (", result.stderr)

    def test_missing_clang_format_exits_2(self) -> None:
        """环境缺失（找不到 clang-format）→ 仍退出 2，不是检查失败的 1。"""
        result = self._run(
            ["--only", "clang-format"],
            clang_format=Path(self._tmp) / "does-not-exist",
        )
        self.assertEqual(
            result.returncode,
            2,
            f"缺 clang-format 必须 exit 2\nstdout:\n{result.stdout}\n"
            f"stderr:\n{result.stderr}",
        )
        self.assertIn("need clang-format 21.x", result.stderr)


if __name__ == "__main__":
    unittest.main()
