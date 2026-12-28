#!/usr/bin/env python3
"""test_contract_slice.py — `scripts/contract_slice.py` 的进程级覆盖（#309 AC4 / #316 AC3）

为什么需要：AC4 的判据只要求 `--selftest` 绿，但只测内部函数会放过「参数接线写错 /
退出码吞掉 / 候选塞进 stdout」这类真实故障——本票要替代的正是 `sed -n` 分页，
工具被误用一次就会让下一次读契约拿到错误内容。所以这里全部**进程级**驱动 CLI
（`python3 scripts/contract_slice.py ...`），断言 stdout / stderr / 退出码。

锁住的契约：
  - `§2.9` 命中：首行是带节号的标题，且默认**不含子节**
  - `--children` 含子节
  - 未知节号 exit 1 且候选在 **stderr**（stdout 必须为空，不能混进管道的 head）
  - 未知契约 exit 1 且给候选
  - `--list` 列出全部契约 stem，并带编号标题；`--list <stem>` exit 2 且指路 `--outline`
  - 代码围栏里的假标题不算节（``` 与 ~~~ 两种围栏）
  - `--outline` 单份大纲（契约 stem / docs stem / 仓库相对路径），与 `--list` 同一形状；
    未知目标 exit 1 给候选、与 `--list`/位置参数互斥为 exit 2（#316 AC3）
  - docs 目标（`docs/agents/*.md`）既能 `--outline` 也能按节切
  - section 参数接受 `--outline` 原样行（`§N 标题` / `N 标题` / `# 标题`）与多节参数
    （按顺序拼接单节输出、全有或全无；#941）
  - 无编号标题匹配（#1261）：全等/空白折叠全等优先；唯一前缀回退命中带动态后缀的标题
    （如 `断线重连后的数据面恢复（ADR 0096…）`）；多个标题同前缀 exit 1 并列出候选；
    不做子串/模糊匹配

真实契约取自 `docs/frame_contracts/`（只读）；边界用例在临时目录构造 mini 契约，
经 `--contract-dir` 专用参数驱动，不碰工作区。

跑法（被 preflight 的 unittest discovery 自动执行）：
    python3 -m unittest discover -s scripts/tests -k contract_slice
    python3 scripts/tests/test_contract_slice.py -v

退出码：0=通过，1=有失败。
"""

from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "scripts" / "contract_slice.py"
CONTRACT_DIR = REPO_ROOT / "docs" / "frame_contracts"

# `MiniContractTest` 自己渲染 mini 契约文本，与 `contract_slice.py --selftest` 内部的渲染器
# 长得像但**不合并**（unit-test-standard §5.2「重复基建需有据」）：selftest 必须自造夹具才能
# 在无仓库时跑；本文件必须自造夹具才能断言「未知契约/围栏/重复」的出错路径。若让测试调用
# 被测模块的渲染器，夹具形状就由实现决定——实现把假标题也当节时，测试会跟着一起错而仍绿
# （独立 oracle 的价值正是「两边不一致时才红」）。两处各自演化是有意的。


def run_cli(*args: str) -> subprocess.CompletedProcess[str]:
    """进程级驱动切节工具；不经过 shell，取真实 stdout / stderr / 退出码。"""
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        capture_output=True,
        text=True,
        cwd=REPO_ROOT,
    )


class RealContractTest(unittest.TestCase):
    """真实契约：sysmon 已被本波读 13–29 次，它的节结构是工具的主要输入。"""

    def test_section_hit_starts_with_numbered_heading(self) -> None:
        result = run_cli("sysmon", "§2.9")
        self.assertEqual(result.returncode, 0, result.stderr)
        first = result.stdout.splitlines()[0]
        self.assertTrue(first.startswith("### 2.9 "), f"unexpected first line: {first!r}")
        self.assertIn("时钟偏差域", first)

    def test_default_stops_before_subsections(self) -> None:
        result = run_cli("sysmon", "§3.1")
        self.assertEqual(result.returncode, 0, result.stderr)
        # §3.1 的唯一子节是 §3.1.1，默认输出不能把它带进来。
        self.assertNotIn("### 3.1.1", result.stdout)

    def test_children_includes_subsections(self) -> None:
        result = run_cli("sysmon", "§3.1", "--children")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("### 3.1.1", result.stdout)

    def test_children_stops_at_next_non_child_section(self) -> None:
        # `--children` 只应把「编号子节」带进来，不能顺带吞掉后面的同级章（§3.2）。
        result = run_cli("sysmon", "§3.1", "--children")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("### 3.2", result.stdout)

    def test_leaf_section_does_not_swallow_rest_of_document(self) -> None:
        # §2.9 是叶子节：默认与 --children 输出必须一致（不因后续章节而变长）。
        default = run_cli("sysmon", "§2.9")
        children = run_cli("sysmon", "§2.9", "--children")
        self.assertEqual(default.returncode, 0, default.stderr)
        self.assertEqual(default.stdout, children.stdout)
        self.assertNotIn("## 3.", default.stdout)

    def test_unknown_section_exits_1_with_candidates_on_stderr(self) -> None:
        result = run_cli("sysmon", "§7.9")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "", "diagnostics must not pollute stdout (head -3 pipes)")
        self.assertIn("unknown section", result.stderr)
        # 候选只在同一父级语义下给出：§7 存在但无编号子节 → 退到顶层候选。
        self.assertIn("§7", result.stderr)
        self.assertIn("top-level sections", result.stderr)

    def test_unknown_section_lists_siblings_of_its_parent(self) -> None:
        result = run_cli("sysmon", "§2.11")
        self.assertEqual(result.returncode, 1)
        self.assertIn("sections under §2", result.stderr)
        self.assertIn("§2.9", result.stderr)

    def test_unknown_contract_exits_1_with_candidates(self) -> None:
        result = run_cli("sysmo", "§2.9")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "")
        self.assertIn("unknown contract", result.stderr)
        self.assertIn("sysmon", result.stderr)

    def test_list_covers_every_contract_stem(self) -> None:
        result = run_cli("--list")
        self.assertEqual(result.returncode, 0, result.stderr)
        expected = {
            path.stem for path in CONTRACT_DIR.glob("*.md") if path.name != "README.md"
        }
        listed = {
            line.split(" (", 1)[0]
            for line in result.stdout.splitlines()
            if line and not line.startswith(" ")
        }
        self.assertEqual(listed, expected, "--list must not silently drop a contract")
        self.assertIn("§2.9 时钟偏差域（clock）", result.stdout)

    def test_selftest_passes(self) -> None:
        result = run_cli("--selftest")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("selftest OK", result.stdout)
        self.assertIn("outline-row", result.stdout)
        self.assertIn("multi-section", result.stdout)


class OutlineTest(unittest.TestCase):
    """`--outline`（#316 AC3）：一份契约/文档的节大纲，与 `--list` 单份块同一形状。

    为什么需要进程级：agent 的真实诉求是「给我 sysmon 这一份契约的节大纲」，
    旧入口只能 `--list`（全部契约）或 `grep '^## '` 试探。这里锁住目标寻址
    （契约 stem / docs stem / 仓库相对路径）、输出形状、以及与 `--list` 的互斥。
    """

    def test_outline_contract_stem(self) -> None:
        result = run_cli("--outline", "sysmon")
        self.assertEqual(result.returncode, 0, result.stderr)
        first = result.stdout.splitlines()[0]
        self.assertTrue(first.startswith("sysmon ("), f"unexpected first line: {first!r}")
        self.assertIn("§2.9 时钟偏差域（clock）", result.stdout)

    def test_outline_docs_path(self) -> None:
        result = run_cli("--outline", "docs/agents/ticket-closeout.md")
        self.assertEqual(result.returncode, 0, result.stderr)
        first = result.stdout.splitlines()[0]
        self.assertIn("docs/agents/ticket-closeout.md", first)
        self.assertIn("§7 清理、交还与报告", result.stdout)

    def test_outline_docs_stem_matches_docs_path(self) -> None:
        path_result = run_cli("--outline", "docs/agents/ticket-closeout.md")
        stem_result = run_cli("--outline", "ticket-closeout")
        self.assertEqual(stem_result.returncode, 0, stem_result.stderr)
        self.assertIn("§7 清理、交还与报告", stem_result.stdout)
        self.assertEqual(stem_result.stdout, path_result.stdout)

    def test_outline_unknown_stem_exits_1_with_candidates(self) -> None:
        result = run_cli("--outline", "ghost")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "", "diagnostics must not pollute stdout")
        self.assertIn("candidates=", result.stderr)

    def test_outline_root_doc_stem_matches_path(self) -> None:
        """#1245：仓根 `.md` 文档可按 stem 寻址，`DESIGN` 与 `DESIGN.md` 输出一致。"""
        stem_result = run_cli("DESIGN", "--outline")
        path_result = run_cli("DESIGN.md", "--outline")
        self.assertEqual(stem_result.returncode, 0, stem_result.stderr)
        self.assertEqual(path_result.returncode, 0, path_result.stderr)
        self.assertTrue(
            stem_result.stdout.splitlines()[0].startswith("DESIGN (DESIGN.md)"),
            stem_result.stdout.splitlines()[0],
        )
        self.assertEqual(stem_result.stdout, path_result.stdout)
        self.assertIn("# Overview", stem_result.stdout)

    def test_root_doc_stem_slices_by_title(self) -> None:
        """仓根无编号文档（DESIGN.md）可经 stem 按标题名切节。"""
        stem_result = run_cli("DESIGN", "Overview")
        path_result = run_cli("DESIGN.md", "Overview")
        self.assertEqual(stem_result.returncode, 0, stem_result.stderr)
        self.assertEqual(stem_result.stdout, path_result.stdout)
        self.assertIn("Overview", stem_result.stdout)

    def test_unknown_stem_candidates_include_root_docs(self) -> None:
        """未知目标的候选必须含仓根 `.md` 文档（否则 `DESIGN` 报错时仍看不出它可用）。"""
        result = run_cli("--outline", "zzz-not-a-doc")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "")
        self.assertIn("candidates=", result.stderr)
        for root_stem in ("DESIGN", "GLOSSARY", "README", "AGENTS"):
            self.assertIn(root_stem, result.stderr)

    def test_list_with_stem_points_at_outline(self) -> None:
        """`sysmon --list` 曾是最常见的误用（#316 AC3 要消灭它）：报错必须指路 `--outline`。"""
        result = run_cli("--list", "sysmon")
        self.assertEqual(result.returncode, 2)
        self.assertEqual(result.stdout, "")
        self.assertIn("--outline", result.stderr)

    def test_outline_and_list_are_mutually_exclusive(self) -> None:
        result = run_cli("--outline", "sysmon", "--list")
        self.assertEqual(result.returncode, 2)
        self.assertIn("mutually exclusive", result.stderr)

    def test_outline_rejects_positional_arguments(self) -> None:
        result = run_cli("--outline", "sysmon", "§2.9")
        self.assertEqual(result.returncode, 2)
        self.assertIn("positional", result.stderr)

    def test_outline_missing_docs_path_is_usage_error(self) -> None:
        result = run_cli("--outline", "docs/agents/not-a-real-file.md")
        self.assertEqual(result.returncode, 2)
        self.assertEqual(result.stdout, "")
        self.assertIn("not found", result.stderr)

    def test_docs_path_target_slices_by_number(self) -> None:
        """切片入口同样接受 docs 目标（#316 AC3 第 2 条）。"""
        result = run_cli("docs/agents/ticket-closeout.md", "§7")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("## 7. 清理、交还与报告", result.stdout)

    def test_docs_stem_target_slices_by_number(self) -> None:
        result = run_cli("ticket-closeout", "§1")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("## 1. 冻结提交与审查", result.stdout)

    def test_docs_target_without_numbered_headings_exits_1(self) -> None:
        """真实 docs 里没有编号标题的文档：exit 1 + 提示，不是静默空切片。

        反向断言刻意留在真实文档上（不搬去夹具）：它锁的是「**当前真实 docs** 的节结构
        形态」——`docs/components/` 多数文档没有编号标题，是数据现状而不是实现契约。
        夹具侧的同一判定见 `MiniDocsTargetTest.test_docs_without_numbered_headings_exits_1`。
        该文档将来加了编号标题，这个用例会红，正好提示把夹具断言改成正向用例。
        """
        result = run_cli("dzsysmon", "§1")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("no numbered headings", result.stderr)


class SectionArgTest(unittest.TestCase):
    """#941：section 参数接受 `--outline` 原样行与多节参数（真实契约存在性回灌）。

    真实契约只用于「存在性回灌」：编号原样行的标题文本不参与匹配，标题改名不影响断言；
    语义细节（编号失败不回退标题、全有或全无、语法先于目标解析）主要由夹具与 selftest 钉住。
    """

    def _assert_outline_row_equals_number(self, target: str, raw: str, number: str) -> None:
        row = run_cli(target, raw)
        self.assertEqual(row.returncode, 0, row.stderr)
        bare = run_cli(target, number)
        self.assertEqual(bare.returncode, 0, bare.stderr)
        self.assertNotEqual(bare.stdout, "", f"{target} {number} sliced nothing")
        self.assertEqual(row.stdout, bare.stdout)

    def test_outline_row_verifier_prompt(self) -> None:
        self._assert_outline_row_equals_number(
            "docs/agents/verifier-prompt.md", "§4 实现类 teammate prompt 模板", "§4"
        )

    def test_outline_row_webui_ws_backticks_and_parens(self) -> None:
        self._assert_outline_row_equals_number(
            "docs/frame_contracts/webui-ws.md",
            "§2.2 领域消息（广播帧，`data` 键）",
            "§2.2",
        )

    def test_outline_row_rest(self) -> None:
        self._assert_outline_row_equals_number(
            "docs/frame_contracts/rest.md", "§2.9.11 资金刷新", "§2.9.11"
        )

    def test_outline_row_without_section_sign(self) -> None:
        self._assert_outline_row_equals_number(
            "docs/agents/verifier-prompt.md", "4 实现类 teammate prompt 模板", "§4"
        )

    def test_outline_row_ignores_title_text(self) -> None:
        self._assert_outline_row_equals_number(
            "docs/agents/verifier-prompt.md", "§4 与真实标题无关的文字", "§4"
        )

    def test_outline_number_without_target_section_is_unknown_not_title(self) -> None:
        result = run_cli("docs/agents/verifier-prompt.md", "§999 实现类 teammate prompt 模板")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "")
        self.assertIn("unknown section", result.stderr)
        self.assertNotIn("unknown heading", result.stderr)

    def test_plain_outline_row_for_unnumbered_doc(self) -> None:
        raw = run_cli("dev-loop", "# 七步")
        plain = run_cli("dev-loop", "七步")
        self.assertEqual(raw.returncode, 0, raw.stderr)
        self.assertEqual(plain.returncode, 0, plain.stderr)
        self.assertNotEqual(plain.stdout, "")
        self.assertEqual(raw.stdout, plain.stdout)
        # `--outline` 打印的 `# 标题` 行带前导缩进，原样回灌也应命中。
        outline = run_cli("--outline", "dev-loop")
        self.assertEqual(outline.returncode, 0, outline.stderr)
        lines = [line for line in outline.stdout.splitlines() if line.strip() == "# 七步"]
        self.assertEqual(len(lines), 1, outline.stdout)
        indented = run_cli("dev-loop", lines[0])
        self.assertEqual(indented.returncode, 0, indented.stderr)
        self.assertEqual(indented.stdout, plain.stdout)

    def test_multi_section_concatenates_single_outputs(self) -> None:
        first = run_cli("docs/agents/ticket-closeout.md", "§1")
        second = run_cli("docs/agents/ticket-closeout.md", "§2")
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertEqual(second.returncode, 0, second.stderr)
        self.assertNotEqual(first.stdout, "")
        self.assertNotEqual(second.stdout, "")
        multi = run_cli("docs/agents/ticket-closeout.md", "§1", "§2")
        self.assertEqual(multi.returncode, 0, multi.stderr)
        self.assertEqual(multi.stdout, first.stdout + second.stdout)

    def test_multi_section_with_children(self) -> None:
        first = run_cli("sysmon", "§3.1", "--children")
        second = run_cli("sysmon", "§2.9", "--children")
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertEqual(second.returncode, 0, second.stderr)
        multi = run_cli("sysmon", "§3.1", "§2.9", "--children")
        self.assertEqual(multi.returncode, 0, multi.stderr)
        self.assertIn("### 3.1.1", multi.stdout)
        self.assertEqual(multi.stdout, first.stdout + second.stdout)
        default_multi = run_cli("sysmon", "§3.1", "§2.9")
        self.assertEqual(default_multi.returncode, 0, default_multi.stderr)
        self.assertNotIn("### 3.1.1", default_multi.stdout)

    def test_multi_section_mixed_forms(self) -> None:
        multi = run_cli(
            "docs/agents/verifier-prompt.md",
            "§4 实现类 teammate prompt 模板",
            "§5 recon / 盘点类 teammate prompt 模板",
        )
        four = run_cli("docs/agents/verifier-prompt.md", "§4")
        five = run_cli("docs/agents/verifier-prompt.md", "§5")
        self.assertEqual(four.returncode, 0, four.stderr)
        self.assertEqual(five.returncode, 0, five.stderr)
        self.assertEqual(multi.returncode, 0, multi.stderr)
        self.assertEqual(multi.stdout, four.stdout + five.stdout)

    def test_multi_section_second_unknown_leaves_stdout_empty(self) -> None:
        result = run_cli("docs/agents/ticket-closeout.md", "§1", "§999 不存在")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "", "all-or-nothing: no partial slices on stdout")
        self.assertIn("unknown section", result.stderr)
        self.assertIn("§999", result.stderr)
        self.assertIn("argument='§999 不存在'", result.stderr)

    def test_invalid_section_sign_with_title_is_usage_error(self) -> None:
        result = run_cli("docs/agents/verifier-prompt.md", "§x 标题")
        self.assertEqual(result.returncode, 2)
        self.assertEqual(result.stdout, "")
        self.assertIn("invalid section number", result.stderr)

    def test_outline_rejects_multiple_positional_sections(self) -> None:
        result = run_cli("--outline", "sysmon", "§1", "§2")
        self.assertEqual(result.returncode, 2)
        self.assertEqual(result.stdout, "")
        self.assertIn("positional", result.stderr)


class MiniContractTest(unittest.TestCase):
    """边界用例：临时目录构造 mini 契约，经 `--contract-dir` 驱动（不碰真实契约）。"""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="dz_contract_slice_test_")
        self.contract_dir = Path(self.tmp.name) / "docs" / "frame_contracts"
        self.contract_dir.mkdir(parents=True)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def _write(self, stem: str, lines: list[str]) -> None:
        (self.contract_dir / f"{stem}.md").write_text("\n".join(lines) + "\n", encoding="utf-8")

    def _run(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(SCRIPT), "--contract-dir", str(self.contract_dir), *args],
            capture_output=True,
            text=True,
            cwd=REPO_ROOT,
        )

    def test_backtick_fenced_fake_heading_is_not_a_section(self) -> None:
        self._write(
            "fenced",
            [
                "# 帧契约：围栏",
                "",
                "## 1. 真节",
                "",
                "real body",
                "",
                "```text",
                "## 2.9 假标题",
                "```",
                "",
                "## 3. 后续",
                "",
                "tail body",
            ],
        )
        result = self._run("fenced", "§2.9")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("unknown section", result.stderr)

    def test_tilde_fenced_fake_heading_is_not_a_section(self) -> None:
        self._write(
            "tilde",
            [
                "# 帧契约：波浪围栏",
                "",
                "## 1. 真节",
                "",
                "real body",
                "",
                "~~~~",
                "### 2.9.2 假标题",
                "~~~~",
                "",
                "## 3. 后续",
            ],
        )
        result = self._run("tilde", "§2.9.2")
        self.assertEqual(result.returncode, 1, result.stdout)
        result_list = self._run("--list")
        self.assertNotIn("假标题", result_list.stdout)

    def test_duplicate_number_is_rejected_with_both_lines(self) -> None:
        self._write(
            "dup",
            [
                "# 帧契约：重复",
                "",
                "## 2.5 冲突层级",
                "",
                "top body",
                "",
                "### 2.5 重复子节",
                "",
                "child body",
            ],
        )
        result = self._run("dup", "§2.5")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("duplicate section §2.5", result.stderr)
        self.assertIn("lines 3, 7", result.stderr)

    def test_parent_number_does_not_conflict_with_child_number(self) -> None:
        self._write(
            "nested",
            [
                "# 帧契约：层级",
                "",
                "## 2.5 顶层",
                "",
                "top body",
                "",
                "### 2.5.1 子节",
                "",
                "child body",
            ],
        )
        result = self._run("nested", "§2.5")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("top body", result.stdout)
        self.assertNotIn("child body", result.stdout)

    def test_selftest_rejects_contract_dir(self) -> None:
        """`--selftest` 自带临时契约，再给 `--contract-dir` 只能被静默忽略——明确拒绝。"""
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "--selftest", "--contract-dir", str(self.contract_dir)],
            capture_output=True,
            text=True,
            cwd=REPO_ROOT,
        )
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertIn("--contract-dir", result.stderr)

    def test_missing_contract_dir_is_env_error(self) -> None:
        """契约目录不存在是环境错误（exit 2），不是「未知契约」（exit 1）。"""
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "--contract-dir", str(self.contract_dir / "nope"),
             "ghost", "§1"],
            capture_output=True,
            text=True,
            cwd=REPO_ROOT,
        )
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertIn("contract directory not found", result.stderr)

    def test_exit_codes_separate_unknown_from_usage(self) -> None:
        # 1 = 未知契约/未知节（含候选）；2 = 参数错误。
        self.assertEqual(self._run("ghost", "§1").returncode, 1)
        self.assertEqual(self._run("ghost", "§x").returncode, 2)
        self.assertEqual(self._run("ghost").returncode, 2)
        self.assertEqual(self._run("--list", "ghost").returncode, 2)

    def _write_outline_fixture(self) -> None:
        self._write(
            "rules",
            [
                "# 帧契约：参数归一化",
                "",
                "## 1. 起点",
                "",
                "start body",
                "",
                "### 1.1 子起点",
                "",
                "sub body",
                "",
                "## 2. 领域消息（广播帧，`data` 键）",
                "",
                "domain body",
                "",
                "## 实现类 teammate prompt 模板",
                "",
                "plain title body",
            ],
        )

    def test_outline_numbered_row_matches_bare_section(self) -> None:
        self._write_outline_fixture()
        row = self._run("rules", "§2 领域消息（广播帧，`data` 键）")
        bare = self._run("rules", "§2")
        self.assertEqual(row.returncode, 0, row.stderr)
        self.assertEqual(bare.returncode, 0, bare.stderr)
        self.assertEqual(row.stdout, bare.stdout)
        self.assertIn("domain body", row.stdout)
        no_sign = self._run("rules", "2 领域消息（广播帧，`data` 键）")
        self.assertEqual(no_sign.returncode, 0, no_sign.stderr)
        self.assertEqual(no_sign.stdout, bare.stdout)
        indented = self._run("rules", "    §2 领域消息（广播帧，`data` 键）")
        self.assertEqual(indented.returncode, 0, indented.stderr)
        self.assertEqual(indented.stdout, bare.stdout)
        other_title = self._run("rules", "§2 完全不同的标题")
        self.assertEqual(other_title.returncode, 0, other_title.stderr)
        self.assertEqual(other_title.stdout, bare.stdout)

    def test_outline_numbered_row_without_section_does_not_fall_back_to_title(self) -> None:
        self._write_outline_fixture()
        # 文档没有 §4；标题文本恰好与无编号标题同名，仍必须报 unknown section（不猜标题）。
        result = self._run("rules", "§4 实现类 teammate prompt 模板")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "")
        self.assertIn("unknown section", result.stderr)
        self.assertNotIn("unknown heading", result.stderr)

    def test_outline_plain_row_with_hash_matches_by_title(self) -> None:
        self._write_outline_fixture()
        raw = self._run("rules", "# 实现类 teammate prompt 模板")
        bare = self._run("rules", "实现类 teammate prompt 模板")
        indented = self._run("rules", "  # 实现类 teammate prompt 模板")
        self.assertEqual(raw.returncode, 0, raw.stderr)
        self.assertEqual(bare.returncode, 0, bare.stderr)
        self.assertIn("plain title body", bare.stdout)
        self.assertEqual(raw.stdout, bare.stdout)
        self.assertEqual(indented.returncode, 0, indented.stderr)
        self.assertEqual(indented.stdout, bare.stdout)
        unknown = self._run("rules", "# 不存在的标题")
        self.assertEqual(unknown.returncode, 1)
        self.assertEqual(unknown.stdout, "")
        self.assertIn("unknown heading", unknown.stderr)

    def test_invalid_section_forms_stay_usage_errors(self) -> None:
        self._write_outline_fixture()
        for raw in ("§x 标题", "§2x 标题", "§1.2.3.4.5 标题", "3D 渲染", "§数据结构"):
            result = self._run("rules", raw)
            self.assertEqual(result.returncode, 2, (raw, result.stdout, result.stderr))
            self.assertEqual(result.stdout, "", raw)
            self.assertIn("invalid section number", result.stderr, raw)

    def test_multi_section_concatenates_outputs(self) -> None:
        self._write_outline_fixture()
        first = self._run("rules", "§1")
        second = self._run("rules", "§2")
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertEqual(second.returncode, 0, second.stderr)
        multi = self._run("rules", "§1", "§2")
        self.assertEqual(multi.returncode, 0, multi.stderr)
        self.assertEqual(multi.stdout, first.stdout + second.stdout)
        self.assertNotIn("sub body", multi.stdout)
        multi_children = self._run("rules", "§1", "§2", "--children")
        first_children = self._run("rules", "§1", "--children")
        self.assertEqual(multi_children.returncode, 0, multi_children.stderr)
        self.assertEqual(multi_children.stdout, first_children.stdout + second.stdout)
        self.assertIn("sub body", multi_children.stdout)

    def test_multi_section_mixed_forms(self) -> None:
        self._write_outline_fixture()
        multi = self._run(
            "rules",
            "§1",
            "# 实现类 teammate prompt 模板",
            "2 领域消息（广播帧，`data` 键）",
        )
        first = self._run("rules", "§1")
        title = self._run("rules", "实现类 teammate prompt 模板")
        second = self._run("rules", "§2")
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertEqual(title.returncode, 0, title.stderr)
        self.assertEqual(second.returncode, 0, second.stderr)
        self.assertEqual(multi.returncode, 0, multi.stderr)
        self.assertEqual(multi.stdout, first.stdout + title.stdout + second.stdout)

    def test_multi_section_all_or_nothing(self) -> None:
        self._write_outline_fixture()
        result = self._run("rules", "§1", "§999 不存在")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "")
        self.assertIn("unknown section", result.stderr)
        self.assertIn("argument='§999 不存在'", result.stderr)
        result_title = self._run("rules", "§2", "不存在的标题")
        self.assertEqual(result_title.returncode, 1)
        self.assertEqual(result_title.stdout, "")
        self.assertIn("unknown heading", result_title.stderr)
        self.assertIn("不存在的标题", result_title.stderr)

    def test_canonical_single_section_error_keeps_legacy_message(self) -> None:
        self._write_outline_fixture()
        result = self._run("rules", "§999")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "")
        self.assertIn("section=§999", result.stderr)
        self.assertNotIn("argument=", result.stderr)

    def test_all_syntax_checked_before_target_resolution(self) -> None:
        # 目标也不存在时，写法错误仍先报 exit 2（不是 unknown contract 的 exit 1）。
        result = self._run("ghost", "§1", "§x 标题")
        self.assertEqual(result.returncode, 2)
        self.assertEqual(result.stdout, "")
        self.assertIn("invalid section number", result.stderr)

    def test_outline_list_selftest_reject_multiple_positional_sections(self) -> None:
        result = self._run("--outline", "rules", "§1", "§2")
        self.assertEqual(result.returncode, 2)
        self.assertEqual(result.stdout, "")
        self.assertIn("positional", result.stderr)
        listed = self._run("--list", "rules", "§1", "§2")
        self.assertEqual(listed.returncode, 2)
        self.assertEqual(listed.stdout, "")
        self.assertIn("--outline <stem>", listed.stderr)
        selftest = self._run("--selftest", "§1", "§2")
        self.assertEqual(selftest.returncode, 2)
        self.assertEqual(selftest.stdout, "")
        self.assertIn("takes no other arguments", selftest.stderr)

    def _write_title_prefix_fixture(self) -> None:
        self._write(
            "headings",
            [
                "# 动态标题",
                "",
                "## 断线重连后的数据面恢复（ADR 0096，实现票 #1234–#1236）",
                "",
                "reconnect body",
                "",
                "## A. 前端（`apps/webui/frontend`）",
                "",
                "frontend body",
                "",
                "## A. 后端（`apps/webui`）",
                "",
                "backend body",
                "",
                "## 前端",
                "",
                "exact body",
                "",
                "## 前端（旧）",
                "",
                "suffixed exact body",
                "",
                "## 2.9 第九节（含子节）",
                "",
                "numbered body",
            ],
        )

    def test_unique_title_prefix_matches_suffixed_heading(self) -> None:
        """#1261：无编号标题带动态括号后缀时，按自然标题前缀即可切到。"""
        self._write_title_prefix_fixture()
        result = self._run("headings", "断线重连后的数据面恢复")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(
            result.stdout.startswith("## 断线重连后的数据面恢复（"), result.stdout
        )
        self.assertIn("reconnect body", result.stdout)

    def test_unique_title_prefix_folds_whitespace(self) -> None:
        """前缀比较同样经过空白折叠（含全角空格）。"""
        self._write_title_prefix_fixture()
        result = self._run("headings", "A.\u3000前端")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("frontend body", result.stdout)

    def test_ambiguous_title_prefix_exits_1_and_lists_candidates(self) -> None:
        self._write_title_prefix_fixture()
        result = self._run("headings", "A.")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "", "ambiguous prefix must not slice anything")
        self.assertIn("ambiguous heading prefix", result.stderr)
        self.assertIn("A. 前端（`apps/webui/frontend`）", result.stderr)
        self.assertIn("A. 后端（`apps/webui`）", result.stderr)

    def test_prefix_matching_identical_duplicate_headings_reports_duplicate(self) -> None:
        """前缀命中多个归一化后相同的标题 → 报重复（不指引去撞 duplicate 错误）。"""
        self._write(
            "duplicated",
            [
                "# 重复无编号标题",
                "",
                "## 前端（旧）",
                "",
                "first body",
                "",
                "## 前端（旧）",
                "",
                "second body",
            ],
        )
        result = self._run("duplicated", "前端")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "")
        self.assertIn("duplicate heading '前端（旧）'", result.stderr)
        self.assertIn("lines 3, 7", result.stderr)

    def test_exact_title_match_wins_over_prefix_candidates(self) -> None:
        self._write_title_prefix_fixture()
        result = self._run("headings", "前端")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.splitlines()[0], "## 前端")
        self.assertIn("exact body", result.stdout)
        self.assertNotIn("suffixed exact body", result.stdout)

    def test_title_substring_is_not_a_prefix_match(self) -> None:
        """只做前缀匹配：标题中段/后缀命中不算，不做模糊搜索。"""
        self._write_title_prefix_fixture()
        result = self._run("headings", "数据面恢复")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "")
        self.assertIn("unknown heading", result.stderr)
        self.assertIn("断线重连后的数据面恢复", result.stderr)

    def test_title_prefix_strips_number_prefix_from_heading(self) -> None:
        self._write_title_prefix_fixture()
        result = self._run("headings", "第九节")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("numbered body", result.stdout)

    def test_multi_section_accepts_unique_prefix_titles(self) -> None:
        self._write_title_prefix_fixture()
        first = self._run("headings", "断线重连后的数据面恢复")
        second = self._run("headings", "前端")
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertEqual(second.returncode, 0, second.stderr)
        multi = self._run("headings", "断线重连后的数据面恢复", "前端")
        self.assertEqual(multi.returncode, 0, multi.stderr)
        self.assertEqual(multi.stdout, first.stdout + second.stdout)

    def test_multi_section_ambiguous_prefix_leaves_stdout_empty(self) -> None:
        self._write_title_prefix_fixture()
        result = self._run("headings", "断线重连后的数据面恢复", "A")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "", "all-or-nothing: no partial slices on stdout")
        self.assertIn("ambiguous heading prefix", result.stderr)


class RealTitlePrefixTest(unittest.TestCase):
    """#1261 AC：真实文档的带后缀无编号标题按自然标题前缀切到正确一节。"""

    def test_dzweb_reconnect_heading_prefix(self) -> None:
        result = run_cli("dzweb", "断线重连后的数据面恢复")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(
            result.stdout.startswith("## 断线重连后的数据面恢复"), result.stdout
        )
        self.assertNotIn("unknown heading", result.stderr)

    def test_development_checklist_frontend_prefix(self) -> None:
        result = run_cli("docs/development-checklist.md", "A. 前端")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(result.stdout.startswith("## A. 前端"), result.stdout)
        self.assertNotIn("unknown heading", result.stderr)

    def test_development_checklist_single_letter_prefix(self) -> None:
        for arg, expected in (("A", "## A. 前端"), ("C", "## C. 提交前")):
            result = run_cli("docs/development-checklist.md", arg)
            self.assertEqual(result.returncode, 0, (arg, result.stderr))
            self.assertTrue(result.stdout.startswith(expected), (arg, result.stdout))


class TitleMatchingHelpTest(unittest.TestCase):
    """#1261 AC：`--help` 说明标题匹配优先级（全等 → 空白折叠 → 唯一前缀）。"""

    def test_help_documents_title_matching_priority(self) -> None:
        result = run_cli("--help")
        self.assertEqual(result.returncode, 0, result.stderr)
        flat = " ".join(result.stdout.split())
        self.assertIn("全等 → 空白折叠全等 → 唯一前缀", flat)


class MiniDocsTargetTest(unittest.TestCase):
    """docs 目标寻址的边界：临时目录造 `docs/agents` + `docs/components`，经 `--docs-dir`。

    真实 docs/ 只用于「已知存在的文档」正向用例（只读）；歧义、无编号标题这类边界
    必须在夹具里造，否则真实 doc 一改名用例就红。
    """

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="dz_contract_slice_docs_")
        self.docs_dir = Path(self.tmp.name) / "docs"
        self.contract_dir = self.docs_dir / "frame_contracts"
        self.contract_dir.mkdir(parents=True)
        agents = self.docs_dir / "agents"
        components = self.docs_dir / "components"
        agents.mkdir(parents=True)
        components.mkdir()
        agents.joinpath("numbered.md").write_text(
            "\n".join(["# 文档", "", "## 1. 起点", "", "start body", "",
                       "### 1.1 子节", "", "sub body", "", "## 7. 收尾", "", "tail body", ""]),
            encoding="utf-8",
        )
        agents.joinpath("plain.md").write_text(
            "\n".join(["# 无编号", "", "## 标题没编号", "", "body", ""]), encoding="utf-8"
        )
        for directory in (agents, components):
            directory.joinpath("twin.md").write_text("## 1. 同名的节\n\nbody\n", encoding="utf-8")
        self.contract_dir.joinpath("sample.md").write_text(
            "## 1. 契约节\n\ncontract body\n", encoding="utf-8"
        )
        # 同名 docs 文档：用来验证「契约 stem 命中优先」（#316 AC3 的解析顺序）。
        agents.joinpath("sample.md").write_text(
            "## 1. 文档节\n\ndocs body\n", encoding="utf-8"
        )
        # #1245：仓库根目录 `.md` 文档（`docs_dir.parent` 下的 `*.md`）同样按 stem 寻址。
        root_dir = Path(self.tmp.name)
        root_dir.joinpath("DESIGN.md").write_text(
            "## 1. 根文档节\n\nroot doc body\n", encoding="utf-8"
        )
        root_dir.joinpath("sample.md").write_text(
            "## 1. 根同名节\n\nroot sample body\n", encoding="utf-8"
        )
        root_dir.joinpath("collide.md").write_text(
            "## 1. 根歧义节\n\nroot collide body\n", encoding="utf-8"
        )
        agents.joinpath("collide.md").write_text(
            "## 1. 文档歧义节\n\ndocs collide body\n", encoding="utf-8"
        )

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def _run(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(SCRIPT),
             "--contract-dir", str(self.contract_dir),
             "--docs-dir", str(self.docs_dir), *args],
            capture_output=True, text=True, cwd=REPO_ROOT,
        )

    def test_outline_docs_stem_from_fixture(self) -> None:
        result = self._run("--outline", "numbered")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(result.stdout.splitlines()[0].startswith("numbered ("))
        self.assertIn("§7 收尾", result.stdout)

    def test_outline_docs_relative_path_from_fixture(self) -> None:
        result = self._run("--outline", "docs/agents/numbered.md")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("§1 起点", result.stdout)

    def test_ambiguous_docs_stem_lists_candidates(self) -> None:
        """同名 stem 在 agents 与 components 各一份 → exit 1 并列出两份，不静默取第一个。"""
        result = self._run("--outline", "twin")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("ambiguous", result.stderr)
        self.assertIn("docs/agents/twin.md", result.stderr)
        self.assertIn("docs/components/twin.md", result.stderr)

    def test_docs_slice_from_fixture(self) -> None:
        result = self._run("numbered", "§1")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("start body", result.stdout)
        self.assertNotIn("sub body", result.stdout)  # 默认不含子节
        children = self._run("numbered", "§1", "--children")
        self.assertIn("sub body", children.stdout)

    def test_docs_without_numbered_headings_exits_1(self) -> None:
        result = self._run("plain", "§1")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("no numbered headings", result.stderr)

    def test_path_target_outside_repo_exits_2(self) -> None:
        absolute = str(Path(self.tmp.name) / "docs" / "agents" / "numbered.md")
        result = self._run("--outline", absolute)
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertIn("repo-relative", result.stderr)

    def test_contract_stem_wins_over_docs_stem(self) -> None:
        """契约 stem 命中优先（#316 AC3 解析顺序）：sample 在契约与 docs/agents 都有同名文件。"""
        result = self._run("--outline", "sample")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("frame_contracts/sample.md", result.stdout)
        self.assertNotIn("docs/agents/sample.md", result.stdout)

    def test_outline_root_doc_stem_and_path_match(self) -> None:
        stem_result = self._run("--outline", "DESIGN")
        path_result = self._run("--outline", "DESIGN.md")
        self.assertEqual(stem_result.returncode, 0, stem_result.stderr)
        self.assertEqual(path_result.returncode, 0, path_result.stderr)
        self.assertTrue(
            stem_result.stdout.splitlines()[0].startswith("DESIGN (DESIGN.md)"),
            stem_result.stdout.splitlines()[0],
        )
        self.assertIn("§1 根文档节", stem_result.stdout)
        self.assertEqual(stem_result.stdout, path_result.stdout)

    def test_root_doc_stem_slices_by_number(self) -> None:
        result = self._run("DESIGN", "§1")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("root doc body", result.stdout)

    def test_ambiguous_stem_across_docs_and_root_lists_candidates(self) -> None:
        result = self._run("--outline", "collide")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("ambiguous", result.stderr)
        self.assertIn("docs/agents/collide.md", result.stderr)
        self.assertIn("collide.md", result.stderr)

    def test_contract_stem_wins_over_root_doc_stem(self) -> None:
        result = self._run("--outline", "sample")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            result.stdout.splitlines()[0], "sample (docs/frame_contracts/sample.md)"
        )

    def test_unknown_stem_candidates_include_root_docs_from_fixture(self) -> None:
        result = self._run("--outline", "zzz-not-a-doc")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("candidates=", result.stderr)
        self.assertIn("DESIGN", result.stderr)

    def test_plain_outline_row_slices_by_title(self) -> None:
        raw = self._run("plain", "# 标题没编号")
        bare = self._run("plain", "标题没编号")
        self.assertEqual(raw.returncode, 0, raw.stderr)
        self.assertEqual(bare.returncode, 0, bare.stderr)
        self.assertIn("body", bare.stdout)
        self.assertEqual(raw.stdout, bare.stdout)
        outline = self._run("--outline", "plain")
        self.assertEqual(outline.returncode, 0, outline.stderr)
        lines = [line for line in outline.stdout.splitlines() if line.strip() == "# 标题没编号"]
        self.assertEqual(len(lines), 1, outline.stdout)
        indented = self._run("plain", lines[0])
        self.assertEqual(indented.returncode, 0, indented.stderr)
        self.assertEqual(indented.stdout, bare.stdout)

    def test_plain_outline_row_unknown_title_exits_1(self) -> None:
        result = self._run("plain", "# 没有这个标题")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, "")
        self.assertIn("unknown heading", result.stderr)
        self.assertIn("标题没编号", result.stderr)

    def test_multi_section_from_docs_target(self) -> None:
        first = self._run("numbered", "§1")
        second = self._run("numbered", "§7")
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertEqual(second.returncode, 0, second.stderr)
        multi = self._run("numbered", "§1", "§7")
        self.assertEqual(multi.returncode, 0, multi.stderr)
        self.assertEqual(multi.stdout, first.stdout + second.stdout)


if __name__ == "__main__":
    unittest.main()
