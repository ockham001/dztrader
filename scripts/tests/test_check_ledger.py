#!/usr/bin/env python3
"""test_check_ledger.py — R4 提示必须带恢复路径 + 合并授权/开票正文判定（#424 AC1 / #617）

为什么需要：`check_ledger.py` 的 R4 对「open + `ready-for-agent` 但正文缺非空
`## 拍板记录`」报警，级别是 **warning**。#411 的废弃会话把这条 warning 读成开工前置：
开工 7.6 分钟发起合并授权提问、阻塞 3,280s（54m40s），用户跳过（空选项）后整段会话作废。
根因不是「报警太多」，而是提示只说「补段」、没说「照样继续实现」。所以这里锁三件事：

1. 提示文本含恢复路径关键字（开工前问 / 补写 / 禁止拖到 PR 创建后，#617 口径）；
2. 这段提示真的被 `main()` 打印（只判常量存在会让「补段」提示盖回来）；
3. `--selftest` 自己也会断言同一组关键字（离线、不联网）。

跑法（被 preflight 的 unittest discovery 自动执行）：
    python3 -m unittest discover -s scripts/tests -k check_ledger
    python3 scripts/tests/test_check_ledger.py -v

退出码：0=通过，1=有失败。
"""

from __future__ import annotations

import ast
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "scripts" / "check_ledger.py"
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import check_ledger  # noqa: E402

RECOVERY_KEYWORDS = ("开工前问", "补写", "禁止拖到 PR 创建后")


class R4RecoveryHintTest(unittest.TestCase):
    def test_hint_text_carries_recovery_path(self) -> None:
        text = "\n".join(check_ledger.r4_hint_lines())
        for keyword in RECOVERY_KEYWORDS:
            self.assertIn(keyword, text, "R4 提示缺少恢复路径关键字（#424 AC1）")

    def test_hint_is_printed_by_main(self) -> None:
        # #424 审查 finding：只数 `r4_hint_lines` 出现次数会被 def / selftest 的引用蒙对
        # （删掉 main 的打印仍满足阈值）。用 AST 直接断言 `main()` 里调用它。
        tree = ast.parse(SCRIPT.read_text(encoding="utf-8"))
        main_fn = next(
            (
                node
                for node in ast.walk(tree)
                if isinstance(node, ast.FunctionDef) and node.name == "main"
            ),
            None,
        )
        self.assertIsNotNone(main_fn, "check_ledger.py 缺少 main()")
        calls = [
            node
            for node in ast.walk(main_fn)
            if isinstance(node, ast.Call)
            and isinstance(node.func, ast.Name)
            and node.func.id == "r4_hint_lines"
        ]
        self.assertTrue(
            calls,
            "main() 没有打印 r4_hint_lines()：R4 报告会只剩「补段」提示",
        )

    def test_selftest_asserts_the_same_keywords(self) -> None:
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "--selftest"],
            capture_output=True,
            text=True,
            cwd=str(REPO_ROOT),
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("恢复路径", result.stdout)
        for keyword in RECOVERY_KEYWORDS:
            self.assertIn(keyword, result.stdout)


class MergeAuthorizationTest(unittest.TestCase):
    """#617：closeout 靠合并授权决定是否 arm auto-merge，解析必须机器可判。"""

    def test_explicit_tokens(self) -> None:
        self.assertEqual(
            check_ledger.authorization_state("## 拍板记录\n\n- **合并授权**：auto\n"), "auto")
        self.assertEqual(
            check_ledger.authorization_state("## 拍板记录\n\n- **合并授权**：manual\n"), "manual")

    def test_legacy_conditional_grants_are_auto(self) -> None:
        body = ("## 拍板记录\n\n- **合并授权**：CI 绿 + 双轴审查通过即 squash 合并关单；"
                "用户要自己看 PR 时改为「先不合并」\n")
        self.assertEqual(check_ledger.authorization_state(body), "auto")

    def test_manual_hold_is_not_auto(self) -> None:
        body = "## 拍板记录\n\n- **合并授权**：先不合并，PR 留给我审\n"
        self.assertEqual(check_ledger.authorization_state(body), "manual")

    def test_missing_and_unrecognized(self) -> None:
        self.assertEqual(check_ledger.authorization_state("# 背景\n\n正文\n"), "missing")
        self.assertEqual(
            check_ledger.authorization_state("## 拍板记录\n\n- **来源**：#574 复盘\n"),
            "unrecognized")

    def test_authorization_only_touches_ledger_section(self) -> None:
        body = ("# 背景\n\n合并授权：auto（正文别处的叙述）\n\n"
                "## 拍板记录\n\n- **来源**：#574\n")
        self.assertEqual(check_ledger.authorization_state(body), "unrecognized")

    def test_not_required_for_spec_mother(self) -> None:
        # #1298 / 中途 retro C-1：ticket-closeout §6 要求 spec 母票的拍板记录写
        # `不需要（母票无 PR，不以合并落地）`；旧实现判成 unrecognized，补救文案还会
        # 诱导往无 PR 的母票写 auto/manual。#1291 的实际写法也要能解析。
        for body in (
            "## 拍板记录\n\n- **合并授权**：不需要（母票无 PR，不以合并落地）\n",
            "## 拍板记录\n\n- **合并授权**：不需要（spec 母票无 PR，不以合并落地；"
            "按仓库 spec 收口流程处理）。\n",
            "## 拍板记录\n\n- **合并授权**：无需\n",
            "## 拍板记录\n\n- **合并授权**：不适用（spec 母票）\n",
            "## 拍板记录\n\n- **合并授权**：not_required\n",
        ):
            self.assertEqual(check_ledger.authorization_state(body), "not_required", body)

    def test_conditional_auto_wins_over_incidental_not_required_words(self) -> None:
        # 条件式授权句里出现「不需要人工等待」是 auto，不是 not_required。
        body = "## 拍板记录\n\n- **合并授权**：CI 绿即合并关单，不需要人工等待\n"
        self.assertEqual(check_ledger.authorization_state(body), "auto")

    def test_cli_authorization_not_required(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            (repo / "bin").mkdir()
            subprocess.run(["git", "init", "-q", "-b", "main"], cwd=repo, check=True)
            issue = {
                "number": 1291,
                "title": "spec: fixture mother",
                "state": "OPEN",
                "body": "## 拍板记录\n\n- **合并授权**：不需要（母票无 PR，不以合并落地）\n",
                "labels": [],
            }
            (repo / "issue.json").write_text(json.dumps(issue), encoding="utf-8")
            gh = repo / "bin" / "gh"
            gh.write_text(
                "#!/usr/bin/env bash\n"
                'if [ "${1:-}" = "issue" ] && [ "${2:-}" = "view" ]; then\n'
                '  cat "$FAKE_ISSUE_JSON"\n'
                "  exit 0\n"
                "fi\n"
                'echo "unexpected gh invocation: $*" >&2\n'
                "exit 1\n",
                encoding="utf-8",
            )
            gh.chmod(0o755)
            env = dict(os.environ)
            env["PATH"] = str(repo / "bin") + os.pathsep + env.get("PATH", "")
            env["FAKE_ISSUE_JSON"] = str(repo / "issue.json")
            result = subprocess.run(
                [sys.executable, str(SCRIPT), "--issue", "1291", "--authorization"],
                capture_output=True, text=True, cwd=str(repo), env=env,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(result.stdout.strip(), "not_required")

            # 无法识别仍拒绝，且补救文案给出 spec 母票的「不需要」形态（不诱导写 auto/manual）。
            (repo / "issue.json").write_text(
                json.dumps(dict(issue, body="## 拍板记录\n\n- **来源**：#574 复盘\n")),
                encoding="utf-8",
            )
            bad = subprocess.run(
                [sys.executable, str(SCRIPT), "--issue", "1291", "--authorization"],
                capture_output=True, text=True, cwd=str(repo), env=env,
            )
            self.assertEqual(bad.returncode, 1, bad.stdout + bad.stderr)
            self.assertIn("spec 母票", bad.stderr)
            self.assertIn("不需要", bad.stderr)
            self.assertIn("not_required", bad.stderr)

    def test_help_documents_not_required(self) -> None:
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "--help"],
            capture_output=True, text=True, cwd=str(REPO_ROOT),
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("not_required", result.stdout)
        self.assertIn("母票收口", result.stdout)


class SpecMotherCloseoutTest(unittest.TestCase):
    """#1298 / 最终 retro C-1：#1291 波次末张子票 L1 按台账 ERROR 自行提前关闭母票。

    母票 `## 拍板记录` 声明 `- **母票收口**：Lead（最终 retro 后）` 时，全仓体检
    （--strict / gate.sh ledger）不得再把母票可收口报成 ERROR；未声明或写 `末张子票 L1`
    保持现状 ERROR（默认行为不变）。
    """

    def test_lead_declaration_states(self) -> None:
        for body in (
            "## 拍板记录\n\n- **母票收口**：Lead（最终 retro 后）\n",
            "## 拍板记录\n\n- **母票收口**：Lead\n",
            "## 拍板记录\n\n- 母票收口：lead 收口\n",
            "## 拍板记录\n\n### 母票收口\n\n- Lead（最终 retro 后）\n",
        ):
            self.assertEqual(check_ledger.spec_mother_closeout_state(body), "lead", body)

    def test_l1_unset_and_unrecognized_are_not_exempt(self) -> None:
        self.assertEqual(
            check_ledger.spec_mother_closeout_state(
                "## 拍板记录\n\n- **母票收口**：末张子票 L1\n"),
            "l1")
        self.assertEqual(
            check_ledger.spec_mother_closeout_state(
                "## 拍板记录\n\n- **合并授权**：auto\n"),
            "unset")
        self.assertEqual(
            check_ledger.spec_mother_closeout_state("# 背景\n\n正文\n"), "unset")
        # 段外同名字段不算声明（与合并授权一样只在 ## 拍板记录 段内解析）。
        self.assertEqual(
            check_ledger.spec_mother_closeout_state(
                "# 背景\n\n母票收口：Lead（最终 retro 后）\n\n## 拍板记录\n\n- **合并授权**：auto\n"),
            "unset")
        self.assertEqual(
            check_ledger.spec_mother_closeout_state(
                "## 拍板记录\n\n- **母票收口**：随便写的\n"),
            "unrecognized")

    def test_main_uses_closeout_state(self) -> None:
        tree = ast.parse(SCRIPT.read_text(encoding="utf-8"))
        main_fn = next(
            (node for node in ast.walk(tree)
             if isinstance(node, ast.FunctionDef) and node.name == "main"),
            None,
        )
        self.assertIsNotNone(main_fn, "check_ledger.py 缺少 main()")
        calls = [
            node for node in ast.walk(main_fn)
            if isinstance(node, ast.Call)
            and isinstance(node.func, ast.Name)
            and node.func.id == "spec_mother_closeout_state"
        ]
        self.assertTrue(
            calls, "main() 的 spec 母票筛选没有调用 spec_mother_closeout_state()")

    def _run_full(self, declares_lead: bool) -> subprocess.CompletedProcess[str]:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            (repo / "bin").mkdir()
            (repo / "docs" / "components").mkdir(parents=True)
            (repo / "docs" / "components" / "demo.md").write_text(
                "现状描述\n", encoding="utf-8")
            body = (
                "## 验收标准\n\n- [x] 第一条\n\n## 拍板记录\n\n"
                "- **合并授权**：不需要（母票无 PR，不以合并落地）\n"
            )
            if declares_lead:
                body += "- **母票收口**：Lead（最终 retro 后）\n"
            open_json = {
                "data": {"repository": {"issues": {
                    "pageInfo": {"hasNextPage": False, "endCursor": None},
                    "nodes": [{
                        "number": 1291,
                        "title": "spec: fixture mother",
                        "body": body,
                        "createdAt": "2026-12-01T00:00:00Z",
                        "labels": {"nodes": []},
                        "subIssuesSummary": {"total": 2, "completed": 2},
                    }],
                }}}
            }
            (repo / "open.json").write_text(json.dumps(open_json), encoding="utf-8")
            gh = repo / "bin" / "gh"
            gh.write_text(
                "#!/usr/bin/env bash\n"
                'if [ "${1:-}" = "repo" ] && [ "${2:-}" = "view" ]; then\n'
                '  printf "ockham001/dztrader\\n"\n'
                "  exit 0\n"
                "fi\n"
                'if [ "${1:-}" = "api" ] && [ "${2:-}" = "graphql" ]; then\n'
                '  case "$*" in\n'
                "    *states:OPEN*) cat \"$FAKE_GH_OPEN_JSON\" ;;\n"
                "    *) printf '%s\\n' '{\"data\":{\"repository\":{\"issues\":{\"nodes\":[]}}}}' ;;\n"
                "  esac\n"
                "  exit 0\n"
                "fi\n"
                'echo "unexpected gh invocation: $*" >&2\n'
                "exit 1\n",
                encoding="utf-8",
            )
            gh.chmod(0o755)
            subprocess.run(["git", "init", "-q", "-b", "main"], cwd=repo, check=True)
            env = dict(os.environ)
            env["PATH"] = str(repo / "bin") + os.pathsep + env.get("PATH", "")
            env["FAKE_GH_OPEN_JSON"] = str(repo / "open.json")
            return subprocess.run(
                [sys.executable, str(SCRIPT), "--strict"],
                capture_output=True, text=True, cwd=str(repo), env=env,
            )

    def test_full_repo_exempts_lead_declared_mother(self) -> None:
        result = self._run_full(True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("spec 母票可收口（0）", result.stdout)
        self.assertNotIn("spec 母票可收口（1）", result.stdout)
        self.assertIn("Lead", result.stdout)

    def test_full_repo_keeps_error_for_undeclared_mother(self) -> None:
        result = self._run_full(False)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("spec 母票可收口（1）", result.stdout)

    def test_selftest_covers_both_closeout_forms(self) -> None:
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "--selftest"],
            capture_output=True, text=True, cwd=str(REPO_ROOT),
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("母票收口", result.stdout)
        self.assertIn("not_required", result.stdout)


class SpecMotherTitleTest(unittest.TestCase):
    """#806：spec 母票可收口判据必须认 `spec:` 标题（#731/#763/#786 的实际写法）。

    只认 `[spec]` 时，最近三波 spec 母票的可收口条件从不被台账点名（#786 由 #793
    收尾交接人工发现）——纯函数锁住形态，AST 锁住 main() 真的用它而不是退回 startswith。
    """

    def test_bracket_and_colon_prefixes(self) -> None:
        for title in (
            "[spec] td/md 登录链失败态",
            "spec: 外部单同等对待",
            "spec：全角冒号",
            "Spec: 大小写不敏感",
        ):
            self.assertTrue(check_ledger.is_spec_mother_title(title), title)

    def test_non_spec_titles(self) -> None:
        for title in (
            "[spec-06] md 对齐子票",
            "specs: 不是 spec 前缀",
            "feat: 普通实现票",
            "chore: 复盘环境硬化",
            "",
        ):
            self.assertFalse(check_ledger.is_spec_mother_title(title), title)

    def test_main_uses_pure_function(self) -> None:
        # 只测纯函数会让 main() 的筛选退回 startswith("[spec]") 仍全绿；用 AST 钉住调用点。
        tree = ast.parse(SCRIPT.read_text(encoding="utf-8"))
        main_fn = next(
            (node for node in ast.walk(tree)
             if isinstance(node, ast.FunctionDef) and node.name == "main"),
            None,
        )
        self.assertIsNotNone(main_fn, "check_ledger.py 缺少 main()")
        calls = [
            node for node in ast.walk(main_fn)
            if isinstance(node, ast.Call)
            and isinstance(node.func, ast.Name)
            and node.func.id == "is_spec_mother_title"
        ]
        self.assertTrue(calls, "main() 的 spec 母票筛选没有调用 is_spec_mother_title()")


class ValidateIssueBodyTest(unittest.TestCase):
    """#617：issue-create.sh 的正文守卫与 R4 同口径（非空拍板记录 + 至少一条 AC）。"""

    def test_valid_body_passes(self) -> None:
        body = "## 验收标准\n\n- [ ] 第一条\n\n## 拍板记录\n\n- **合并授权**：auto\n"
        self.assertEqual(check_ledger.validate_issue_body(body), [])

    def test_missing_ledger_is_rejected(self) -> None:
        body = "## 验收标准\n\n- [ ] 第一条\n"
        problems = check_ledger.validate_issue_body(body)
        self.assertTrue(any("拍板记录" in problem for problem in problems), problems)

    def test_missing_acceptance_items_is_rejected(self) -> None:
        body = "## 拍板记录\n\n- **合并授权**：auto\n\n随便写两句\n"
        problems = check_ledger.validate_issue_body(body)
        self.assertTrue(any("验收标准" in problem for problem in problems), problems)

    def test_validate_body_cli(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            good = Path(tmp) / "good.md"
            good.write_text(
                "## 验收标准\n\n- [ ] 第一条\n\n## 拍板记录\n\n- **合并授权**：auto\n",
                encoding="utf-8")
            bad = Path(tmp) / "bad.md"
            bad.write_text("## 背景\n\n没有拍板记录\n", encoding="utf-8")
            ok = subprocess.run([sys.executable, str(SCRIPT), "--validate-body", str(good)],
                                capture_output=True, text=True, cwd=str(REPO_ROOT))
            self.assertEqual(ok.returncode, 0, ok.stderr)
            rejected = subprocess.run([sys.executable, str(SCRIPT), "--validate-body", str(bad)],
                                      capture_output=True, text=True, cwd=str(REPO_ROOT))
            self.assertEqual(rejected.returncode, 1, rejected.stderr)
            self.assertIn("拍板记录", rejected.stderr)


class ClosingPromisePrecheckTest(unittest.TestCase):
    """#1054：收尾期（--closing）预检指向本票的悬空承诺，开工检查行为不变。"""

    ISSUE_JSON = (
        '{"number":999,"title":"feat: fixture","state":"OPEN",'
        '"body":"## 验收标准\\n\\n- [x] 第一条\\n\\n## 拍板记录\\n\\n- **合并授权**：auto\\n",'
        '"labels":[]}'
    )
    HISTORICAL = (
        "**后续票范围**：控制台输入与回显已由 #1013 落地、"
        "dzweb 侧 WS 实时输出订阅已由 #1012 落地"
    )

    def test_pure_function_hits_and_misses(self) -> None:
        self.assertEqual(
            check_ledger.closing_promise_lines(1013, [self.HISTORICAL]),
            [(1, self.HISTORICAL)],
        )
        self.assertEqual(
            check_ledger.closing_promise_lines(
                1013, ["正文一行", "待 #1013 落地"]),
            [(2, "待 #1013 落地")],
        )
        for line in (
            "控制台输入与回显已由 #1013 落地（现状描述）",
            "dzweb 侧 WS 实时输出订阅已由 #1012 落地",
        ):
            self.assertEqual(check_ledger.closing_promise_lines(1013, [line]), [])
        # 承诺语气指向别的票：不是本票收尾的 blocking
        self.assertEqual(check_ledger.closing_promise_lines(1013, ["后续票 #1012 提供订阅"]), [])

    def _run_cli(self, repo: Path, *args: str) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ)
        env["PATH"] = str(repo / "bin") + os.pathsep + env.get("PATH", "")
        return subprocess.run(
            [sys.executable, str(SCRIPT), *args],
            capture_output=True, text=True, cwd=str(repo), env=env,
        )

    def test_closing_flag_gates_doc_scan(self) -> None:
        # 旧行为（不加 --closing）：--issue <n> 只做 R4/R6，docs 里有指向本票的承诺也 PASS。
        # 新行为（--closing）：同一份 docs 直接报 error 并给出 文件:行号 与原文。
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            (repo / "bin").mkdir()
            gh = repo / "bin" / "gh"
            gh.write_text(
                "#!/usr/bin/env bash\n"
                'if [ "${1:-}" = "issue" ] && [ "${2:-}" = "view" ]; then\n'
                f"  printf '%s\\n' '{self.ISSUE_JSON}'\n"
                "  exit 0\n"
                "fi\n"
                'echo "unexpected gh invocation: $*" >&2\n'
                "exit 1\n",
                encoding="utf-8",
            )
            gh.chmod(0o755)
            subprocess.run(["git", "init", "-q", "-b", "main"], cwd=repo, check=True)
            doc = repo / "docs" / "components" / "demo.md"
            doc.parent.mkdir(parents=True)
            doc.write_text(self.HISTORICAL.replace("#1013", "#999") + "\n", encoding="utf-8")

            baseline = self._run_cli(repo, "--issue", "999", "--strict")
            self.assertEqual(baseline.returncode, 0, baseline.stderr)
            self.assertNotIn("收尾期悬空承诺", baseline.stdout,
                             "不加 --closing 时不应扫描 docs（开工检查行为不变）")

            closing = self._run_cli(repo, "--issue", "999", "--strict", "--closing")
            self.assertEqual(closing.returncode, 1, closing.stdout + closing.stderr)
            self.assertIn("收尾期悬空承诺（指向 #999）: 1", closing.stdout)
            self.assertIn("docs/components/demo.md:1", closing.stdout)
            self.assertIn(self.HISTORICAL.replace("#1013", "#999"), closing.stdout)
            self.assertIn("已交付 / 现状描述", closing.stdout)

            # 现状描述（无承诺语气）在 --closing 下不误报
            doc.write_text("控制台输入与回显已由 #999 落地（现状描述）\n", encoding="utf-8")
            clean = self._run_cli(repo, "--issue", "999", "--strict", "--closing")
            self.assertEqual(clean.returncode, 0, clean.stdout + clean.stderr)
            self.assertIn("收尾期悬空承诺（指向 #999）: 0", clean.stdout)

    def test_closing_requires_issue(self) -> None:
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "--closing"],
            capture_output=True, text=True, cwd=str(REPO_ROOT),
        )
        self.assertEqual(result.returncode, 2)
        self.assertIn("--closing requires --issue", result.stderr)


if __name__ == "__main__":
    unittest.main()
