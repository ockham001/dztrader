#!/usr/bin/env python3
"""tests for scripts/check_test_portability.py 的规则 5 非 ASCII 路径字面量（#1337）

锁定进程级 CLI 契约：`--selftest` 退出码与规则 5 用例数、`--root` 扫描命中
`文件:行号: non-ASCII path/filename literal` 且 rc=1、行内/上一行
`// NOLINT(non-ascii-path): <理由>` 豁免后 rc=0，以及 `--help` 说明规则 5。
"""

from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "scripts" / "check_test_portability.py"


def run_checker(*args: str, cwd: Path = REPO_ROOT) -> subprocess.CompletedProcess:
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        cwd=cwd, capture_output=True, text=True)


class TestPortabilityRule5Test(unittest.TestCase):
    def _run_root(self, files: dict[str, str]) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory(prefix="dz_port_") as tmp:
            root = Path(tmp)
            for relpath, content in files.items():
                path = root / relpath
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content, encoding="utf-8")
            return run_checker("--root", str(root))

    def test_selftest_runs_all_cases(self):
        result = run_checker("--selftest")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("selftest OK:", result.stdout)
        self.assertIn("non-ascii-path cases", result.stdout)

    def test_non_ascii_path_literal_is_reported(self):
        result = self._run_root({
            "apps/demo/tests/probe_test.cpp":
                'const auto p = "work/中文 名.txt";\n',
        })
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("probe_test.cpp:1: non-ASCII path/filename literal", result.stdout)
        self.assertIn("NOLINT(non-ascii-path)", result.stdout)

    def test_inline_and_previous_line_nolint_are_exempt(self):
        result = self._run_root({
            "apps/demo/tests/probe_test.cpp":
                'const auto a = "中文 名.txt";  // NOLINT(non-ascii-path): pure encode\n'
                "// NOLINT(non-ascii-path): pure path validation\n"
                'const auto b = "名字/文件.txt";\n',
        })
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)
        self.assertNotIn("non-ASCII path/filename literal", result.stdout)

    def test_pure_chinese_slash_message_is_not_flagged(self):
        result = self._run_root({
            "apps/demo/tests/probe_test.cpp":
                'const auto msg = "当日订单/成交基准装载失败";\n',
        })
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK:", result.stdout)

    def test_help_documents_rule_and_exemption(self):
        result = run_checker("--help")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("五条独立检查", result.stdout)
        self.assertIn("NOLINT(non-ascii-path)", result.stdout)


if __name__ == "__main__":
    unittest.main()
