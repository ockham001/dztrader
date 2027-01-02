#!/usr/bin/env python3
"""test_flaky_lookup.py — `scripts/flaky_lookup.py` 的进程级覆盖（#1402）

为什么需要：`docs/agents/flaky-tests.md` 的登记表是 70 KB 级长行表（每行 1–4 KB），
宽 grep / 整表 dump 会把整行证据灌进 L1 上下文。`flaky_lookup.py` 是唯一紧凑检索入口，
所以这里全部**进程级**驱动 CLI（`python3 scripts/flaky_lookup.py ...`），断言
stdout / stderr / 退出码是否守住输出预算与只读语义。

锁住的契约：
  - 按测试名 / 测试文件 / 关键字（大小写不敏感子串）过滤；多个模式为 AND
  - 每命中行只输出一行摘要 ≤240 字符：`L<表行号> | 测试名截断 | 平台 | 处置摘要`
    （`已修：#N` 优先抽取，N 必须与原行一致，埋在第 80 字符之后也要抽到）
  - 不命中 → exit 1、stdout 为空；用法 / 环境 / 表损坏 → exit 2
  - `--full <行号>` 原样取回完整登记行（与文件该行逐字节相同）；非表行 / 与过滤模式
    混用 → exit 2
  - 空表（表头 + 分隔行、无数据行）→ 不命中 exit 1，不是错误
  - 缺 `## 登记表` 小节 → exit 2
  - `--help` 写清用法 / 输出格式 / 退出码；`--selftest` 绿
  - 真实登记表查询 `StrategyControllerTest` / `strategy_controller_test.cpp` 每行 ≤240
    且含行号与处置摘要；查询前后登记表字节不变（只读）

跑法（被 preflight 的 unittest discovery 自动执行）：
    python3 -m unittest discover -s scripts/tests -k flaky_lookup
    python3 scripts/tests/test_flaky_lookup.py -v

退出码：0=通过，1=有失败。
"""

from __future__ import annotations

import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "scripts" / "flaky_lookup.py"
REAL_LEDGER = REPO_ROOT / "docs" / "agents" / "flaky-tests.md"
MAX_SUMMARY_CHARS = 240

FIXTURE_HEADER = """# Flaky 测试登记

## 规则

1. 示例规则（夹具）。

## 登记表

| 测试 | 平台 / 分片 | 症状 | 证据（两次 attempt） | 处置 |
|---|---|---|---|---|
"""

# 夹具与真实表的列结构一致：5 列；行内 `|` 按登记表习惯用 `\|` 转义。
ROW_FIXED = (
    "| `AlphaFixtureTest.FirstCase`（`apps/demo/tests/alpha_fixture_test.cpp:42`）"
    " | Windows / `ctp-master` | 症状 A | 证据 A | **已修：#1201（本票）**——根因示例 |"
)
ROW_LONG = (
    "| `VeryLongFixtureTest."
    + "X" * 100
    + "`（`apps/demo/tests/very_long_fixture_test.cpp:999`）"
    " | Linux / 本地全量 `./scripts/gate.sh test`（`ctest -j4`；收尾 `gate.sh closing` 的 test 步）"
    " | 长症状 " + "甲" * 120
    + " | 长证据 " + "乙" * 120
    + " | rerun 绿 = flake 确认（规则 1）；" + "丙" * 150
    + "；**已修：#7788**——末尾处置摘要" + "丁" * 100 + " |"
)
ROW_OBSERVED = (
    "| `BetaFixtureTest.ObservedCase`（`apps/demo/tests/beta_fixture_test.cpp:7`）"
    " | Linux / `libs-rest` | 症状 C | 证据 C | rerun 绿 = flake 确认（规则 1）；"
    "登记观察，二次复发按规则 3 开 `bug` 票 |"
)
ROW_KEYWORD = (
    "| `GammaFixtureTest.KeywordCase`（`apps/demo/tests/gamma_fixture_test.cpp:11`）"
    " | Windows / `sysmon-api` | 症状 D | keyword=needle 证据 D | 待办：二次复发时按规则 3 开票 |"
)
FIXTURE_ROWS = [ROW_FIXED, ROW_LONG, ROW_OBSERVED, ROW_KEYWORD]


def run_cli(*args: str) -> subprocess.CompletedProcess[str]:
    """进程级驱动检索入口；不经过 shell，取真实 stdout / stderr / 退出码。"""
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        capture_output=True,
        text=True,
        cwd=REPO_ROOT,
    )


def row_line_numbers() -> list[int]:
    return list(range(len(FIXTURE_HEADER.splitlines()) + 1, len(FIXTURE_HEADER.splitlines()) + 1 + len(FIXTURE_ROWS)))


class FixtureBase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="flaky_lookup_test_")
        self.tmp = Path(self._tmp.name)
        self.lines = row_line_numbers()
        self.ledger = self.tmp / "flaky-tests.md"
        self.ledger.write_text(
            FIXTURE_HEADER + "\n".join(FIXTURE_ROWS) + "\n", encoding="utf-8"
        )

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def run_fixture(self, *args: str) -> subprocess.CompletedProcess[str]:
        return run_cli("--file", str(self.ledger), *args)


class FlakyLookupHelpAndArgsTest(unittest.TestCase):
    def test_help_documents_usage_output_format_and_exit_codes(self) -> None:
        res = run_cli("--help")
        self.assertEqual(res.returncode, 0, res.stderr)
        text = res.stdout
        for token in ("--full", "--selftest", "--file", "240", "退出码"):
            self.assertIn(token, text)
        self.assertIn("L<", text)

    def test_no_arguments_is_usage_error(self) -> None:
        res = run_cli()
        self.assertEqual(res.returncode, 2, res.stderr)
        self.assertEqual(res.stdout, "")

    def test_unknown_option_is_usage_error(self) -> None:
        res = run_cli("--bogus")
        self.assertEqual(res.returncode, 2)
        self.assertEqual(res.stdout, "")

    def test_full_cannot_combine_with_filter_pattern(self) -> None:
        with tempfile.TemporaryDirectory(prefix="flaky_lookup_test_") as tmp:
            ledger = Path(tmp) / "flaky-tests.md"
            ledger.write_text(FIXTURE_HEADER + ROW_FIXED + "\n", encoding="utf-8")
            res = run_cli("--file", str(ledger), "--full", "9", "AlphaFixtureTest")
            self.assertEqual(res.returncode, 2, res.stderr)
            self.assertEqual(res.stdout, "")

    def test_selftest_is_green(self) -> None:
        res = run_cli("--selftest")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("selftest OK", res.stdout)


class FlakyLookupFilterTest(FixtureBase):
    def test_filter_by_test_name_prints_one_compact_summary_line(self) -> None:
        res = self.run_fixture("AlphaFixtureTest")
        self.assertEqual(res.returncode, 0, res.stderr)
        lines = res.stdout.splitlines()
        self.assertEqual(len(lines), 1, res.stdout)
        line = lines[0]
        self.assertLessEqual(len(line), MAX_SUMMARY_CHARS)
        self.assertTrue(line.startswith(f"L{self.lines[0]} | "), line)
        self.assertIn("AlphaFixtureTest.FirstCase", line)
        self.assertIn("Windows / ctp-master", line)
        self.assertIn("已修：#1201", line)
        # 摘要不 dump 症状 / 证据列（它们只出现在 --full 的整行里）
        self.assertNotIn("证据 A", line)
        self.assertNotIn("症状 A", line)

    def test_filter_by_test_file_and_keyword_and_case_insensitive(self) -> None:
        by_file = self.run_fixture("alpha_fixture_test.cpp")
        self.assertEqual(by_file.returncode, 0, by_file.stderr)
        self.assertEqual(len(by_file.stdout.splitlines()), 1)
        self.assertIn(f"L{self.lines[0]} | ", by_file.stdout)

        by_upper = self.run_fixture("ALPHAFIXTURETEST.FIRSTCASE")
        self.assertEqual(by_upper.returncode, 0, by_upper.stderr)
        self.assertEqual(len(by_upper.stdout.splitlines()), 1)

        by_keyword = self.run_fixture("needle")
        self.assertEqual(by_keyword.returncode, 0, by_keyword.stderr)
        self.assertEqual(len(by_keyword.stdout.splitlines()), 1)
        self.assertIn(f"L{self.lines[3]} | ", by_keyword.stdout)
        self.assertIn("待办", by_keyword.stdout)

    def test_multiple_patterns_are_and(self) -> None:
        both = self.run_fixture("AlphaFixtureTest", "FirstCase")
        self.assertEqual(both.returncode, 0, both.stderr)
        self.assertEqual(len(both.stdout.splitlines()), 1)

        disjoint = self.run_fixture("AlphaFixtureTest", "BetaFixtureTest")
        self.assertEqual(disjoint.returncode, 1)
        self.assertEqual(disjoint.stdout, "")

    def test_no_match_exits_1_with_empty_stdout(self) -> None:
        res = self.run_fixture("NoSuchFixtureTestXYZ")
        self.assertEqual(res.returncode, 1)
        self.assertEqual(res.stdout, "")

    def test_empty_filter_pattern_is_usage_error(self) -> None:
        for bad in ("", "   "):
            res = self.run_fixture(bad)
            self.assertEqual(res.returncode, 2, repr(bad))
            self.assertEqual(res.stdout, "", repr(bad))

    def test_observe_marker_at_clip_boundary_is_anchored(self) -> None:
        # 76 字符预算下，`观察` 恰从被 `…` 顶掉的 budget-1 位置开始 → 仍须从该标记截取
        disposition = "丙" * 75 + "观察二次复发按规则 3 开票"
        row = (
            "| `BoundaryTest.ObserveCase`（`apps/demo/tests/boundary_test.cpp:1`）"
            " | Linux / `libs-rest` | 症状 E | 证据 E | " + disposition + " |"
        )
        ledger = self.tmp / "boundary.md"
        ledger.write_text(FIXTURE_HEADER + row + "\n", encoding="utf-8")
        res = run_cli("--file", str(ledger), "BoundaryTest")
        self.assertEqual(res.returncode, 0, res.stderr)
        summary = res.stdout.splitlines()[0]
        self.assertTrue(summary.split(" | ", 3)[3].startswith("观察"), summary)

    def test_long_row_summary_budget_and_buried_fixed_marker(self) -> None:
        res = self.run_fixture("VeryLongFixtureTest")
        self.assertEqual(res.returncode, 0, res.stderr)
        lines = res.stdout.splitlines()
        self.assertEqual(len(lines), 1, res.stdout)
        line = lines[0]
        self.assertLessEqual(len(line), MAX_SUMMARY_CHARS)
        self.assertEqual(line.count(" | ") + 1, 4, line)
        label, test_name, platform, disposition = line.split(" | ", 3)
        self.assertEqual(label, f"L{self.lines[1]}")
        # 截断 ~120 / ~80 的上界（留一点余量，硬上限仍由整行 240 守住）
        self.assertLessEqual(len(test_name), 120)
        self.assertLessEqual(len(platform), 40)
        self.assertLessEqual(len(disposition), 80)
        self.assertIn("…", test_name)
        self.assertIn("…", disposition)
        # 处置摘要优先抽 `已修：#N`：即使埋在长前缀之后也要抽到且 N 正确
        self.assertIn("已修：#7788", disposition)
        self.assertNotIn("#1201", disposition)
        self.assertNotIn("已修：#1201", line)

    def test_fixed_marker_number_is_correct_for_other_row(self) -> None:
        res = self.run_fixture("AlphaFixtureTest")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("已修：#1201", res.stdout)
        self.assertNotIn("#7788", res.stdout)


class FlakyLookupFullAndEdgeTest(FixtureBase):
    def test_full_returns_exact_row_verbatim(self) -> None:
        for offset, expected in enumerate(FIXTURE_ROWS):
            res = self.run_fixture("--full", str(self.lines[offset]))
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(res.stdout, expected + "\n")

    def test_full_rejects_non_data_lines(self) -> None:
        # 表头 / 分隔行 / 越界 / 0 / 非数字 → exit 2，stdout 为空
        header_line = len(FIXTURE_HEADER.splitlines()) - 1
        for bad in (str(header_line), str(header_line + 1), "99999", "0", "not-a-number"):
            res = self.run_fixture("--full", bad)
            self.assertEqual(res.returncode, 2, f"line={bad} stderr={res.stderr}")
            self.assertEqual(res.stdout, "", f"line={bad}")

    def test_empty_table_is_no_hit_not_error(self) -> None:
        empty = self.tmp / "empty.md"
        empty.write_text(FIXTURE_HEADER, encoding="utf-8")
        res = run_cli("--file", str(empty), "Anything")
        self.assertEqual(res.returncode, 1, res.stderr)
        self.assertEqual(res.stdout, "")
        full = run_cli("--file", str(empty), "--full", "9")
        self.assertEqual(full.returncode, 2)
        self.assertEqual(full.stdout, "")

    def test_missing_table_section_is_error(self) -> None:
        broken = self.tmp / "broken.md"
        broken.write_text("# 标题\n\n只有规则，没有登记表。\n", encoding="utf-8")
        res = run_cli("--file", str(broken), "Anything")
        self.assertEqual(res.returncode, 2)
        self.assertEqual(res.stdout, "")
        self.assertNotEqual(res.stderr, "")

    def test_missing_file_is_error(self) -> None:
        res = run_cli("--file", str(self.tmp / "does-not-exist.md"), "Anything")
        self.assertEqual(res.returncode, 2)
        self.assertEqual(res.stdout, "")


class FlakyLookupRealLedgerTest(unittest.TestCase):
    @staticmethod
    def _expected_lines(lines: list[str], needle: str) -> list[int]:
        return [
            number
            for number, line in enumerate(lines, start=1)
            if line.startswith("|") and needle in line
        ]

    def test_strategy_controller_query_is_compact_and_complete(self) -> None:
        before = REAL_LEDGER.read_bytes()
        lines = REAL_LEDGER.read_text(encoding="utf-8").splitlines()
        # 独立 oracle：从原行现取 `已修：#N`（登记表会持续追加行，不钉死历史 N 与命中数）
        fixed_re = re.compile(r"已修[：:]\s*#(\d+)")
        for needle in ("StrategyControllerTest", "strategy_controller_test.cpp"):
            expected = self._expected_lines(lines, needle)
            self.assertGreaterEqual(len(expected), 2, needle)
            res = run_cli(needle)
            self.assertEqual(res.returncode, 0, res.stderr)
            summaries = res.stdout.splitlines()
            self.assertEqual(len(summaries), len(expected), res.stdout)
            by_label = {line.split(" | ", 1)[0]: line for line in summaries}
            self.assertEqual(set(by_label), {f"L{number}" for number in expected})
            for number in expected:
                summary = by_label[f"L{number}"]
                self.assertLessEqual(len(summary), MAX_SUMMARY_CHARS)
                parts = summary.split(" | ", 3)
                self.assertEqual(len(parts), 4, summary)
                self.assertEqual(parts[0], f"L{number}")
                self.assertTrue(parts[1] and parts[2] and parts[3], summary)
                marker = fixed_re.search(lines[number - 1])
                if marker:
                    self.assertIn(f"已修：#{marker.group(1)}", parts[3], summary)
            for number in expected:
                full = run_cli("--full", str(number))
                self.assertEqual(full.returncode, 0, full.stderr)
                self.assertEqual(
                    full.stdout,
                    lines[number - 1] + "\n",
                )
        self.assertEqual(REAL_LEDGER.read_bytes(), before)


if __name__ == "__main__":
    unittest.main()
