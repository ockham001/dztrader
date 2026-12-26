#!/usr/bin/env python3
"""tests for scripts/ci_gate.py — required status check 的 fan-in 判定（#596）

这些用例锁定的是**判定口径**，不是实现细节：主体通过**进程级** CLI 驱动
（`python3 scripts/ci_gate.py ...`），断言真实 stdout、stderr 与退出码——因为
脚本的唯一消费者是 ci.yml 的 ci-gate job，它看到的只有 CLI 契约。只测内部函数会
放过「参数接线写错 / 退出码吞掉 / 输出混进 stderr」这类真实故障。

同时锁定**内置 selftest 的断言数**（`ci_gate selftest: OK (N assertions)` 的 N）：
内置 selftest 一旦因提前 return 只跑一半，这里会红。反向验证：把 `_selftest` 里
某条 `expect` 删掉，`test_selftest_assertion_count_is_pinned` 立即红。

## 为什么这个脚本比兄弟脚本更需要测试

它是 main 的**唯一** required status check 的判定器。判错的方向是**双向**的：
  - 太松 → 放行红 CI（#596 要堵的放行漏洞）；
  - 太严 → 所有 PR 永久 pending，合并完全停摆。
两种都停摆级，所以每个事件 / mode / 开关组合都要有用例。

跑法（会被 preflight 的 unittest discovery 一起跑）：
    python3 -m unittest discover -s scripts/tests -k ci_gate -v
"""

from __future__ import annotations

import re
import subprocess
import sys
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "scripts" / "ci_gate.py"
WIRING = REPO_ROOT / "scripts" / "check_ci_gate_wiring.py"

# 内置 selftest 的断言数（`ci_gate selftest: OK (N assertions)` 的 N）。
# 改 `_selftest` 的断言数量时必须同步这里——这是「selftest 退化」的机械守卫。
EXPECTED_SELFTEST_ASSERTIONS = 62


def run(args: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        capture_output=True,
        text=True,
        cwd=str(REPO_ROOT),
    )


def run_wiring(args: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(WIRING), *args],
        capture_output=True,
        text=True,
        cwd=str(REPO_ROOT),
    )


class SelftestTest(unittest.TestCase):
    def test_selftest_passes(self) -> None:
        r = run(["--selftest"])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("ci_gate selftest: OK", r.stdout)

    def test_selftest_assertion_count_is_pinned(self) -> None:
        """selftest 提前 return / 删断言时，这里必须红。"""
        r = run(["--selftest"])
        m = re.search(r"OK \((\d+) assertions\)", r.stdout)
        self.assertIsNotNone(m, f"cannot parse assertion count from: {r.stdout!r}")
        self.assertEqual(int(m.group(1)), EXPECTED_SELFTEST_ASSERTIONS)


class GreenCasesTest(unittest.TestCase):
    """每个事件 / mode / 开关组合的**通过**路径。"""

    def assert_green(self, args: list[str]) -> None:
        r = run(args)
        self.assertEqual(r.returncode, 0, f"{args} -> rc={r.returncode}\n{r.stdout}{r.stderr}")
        self.assertIn("ci-gate: OK", r.stdout)

    def test_pr_full_all_success(self) -> None:
        self.assert_green([
            "--event", "pull_request",
            "--mode", "full",
            "--result", "scope=success",
            "--result", "windows-plan=success",
            "--result", "windows=success",
            "--result", "windows-smoke=success",
            "--result", "windows-shard-reconcile=success",
            "--result", "linux-plan=success",
            "--result", "linux-pr=success",
            "--result", "linux-smoke=success",
            "--result", "linux=skipped",
        ])

    def test_pr_fast_windows_skipped(self) -> None:
        self.assert_green([
            "--event", "pull_request",
            "--mode", "fast",
            "--result", "scope=success",
            "--result", "windows-plan=skipped",
            "--result", "windows=skipped",
            "--result", "windows-smoke=skipped",
            "--result", "windows-shard-reconcile=skipped",
            # fast PR 仍必须跑 preflight —— 它是 scripts/docs 改动的唯一验证面
            # （#608 审查 B1：若这里 skipped，fast PR 将毫无验证而门禁仍判绿）。
            "--result", "linux-plan=success",
            "--result", "linux-pr=success",
            "--result", "linux-smoke=skipped",
            "--result", "linux=skipped",
        ])

    def test_pr_fast_with_ci_full_label_forces_windows(self) -> None:
        """ci-full 是文档承诺的逃生口；打了标签 windows 必须跑且必须判绿（#596 B2）。"""
        self.assert_green([
            "--event", "pull_request",
            "--mode", "fast",
            "--ci-full", "true",
            "--result", "scope=success",
            "--result", "windows-plan=success",
            "--result", "windows=success",
            "--result", "windows-smoke=success",
            "--result", "windows-shard-reconcile=success",
            "--result", "linux-plan=success",
            "--result", "linux-pr=success",
            "--result", "linux-smoke=success",
            "--result", "linux=skipped",
        ])

    def test_pr_full_with_ci_full_label(self) -> None:
        self.assert_green([
            "--event", "pull_request",
            "--mode", "full",
            "--ci-full", "true",
            "--result", "scope=success",
            "--result", "windows-plan=success",
            "--result", "windows=success",
            "--result", "windows-smoke=success",
            "--result", "windows-shard-reconcile=success",
            "--result", "linux-plan=success",
            "--result", "linux-pr=success",
            "--result", "linux-smoke=success",
            "--result", "linux=skipped",
        ])

    def test_push_linux_only(self) -> None:
        self.assert_green([
            "--event", "push",
            "--result", "scope=skipped",
            "--result", "windows-plan=skipped",
            "--result", "windows=skipped",
            "--result", "windows-smoke=skipped",
            "--result", "windows-shard-reconcile=skipped",
            "--result", "linux-plan=skipped",
            "--result", "linux-pr=skipped",
            "--result", "linux-smoke=skipped",
            "--result", "linux=success",
        ])

    def test_schedule_warms_cache_only(self) -> None:
        """schedule 只为预热 Windows 缓存，linux/skipped 是预期（#596 B1：原先误判为红）。"""
        self.assert_green([
            "--event", "schedule",
            "--result", "scope=skipped",
            "--result", "windows-plan=skipped",
            "--result", "windows=skipped",
            "--result", "windows-smoke=skipped",
            "--result", "windows-shard-reconcile=skipped",
            "--result", "linux-plan=skipped",
            "--result", "linux-pr=skipped",
            "--result", "linux-smoke=skipped",
            "--result", "linux=skipped",
        ])

    def test_dispatch_default_skips_linux(self) -> None:
        self.assert_green([
            "--event", "workflow_dispatch",
            "--result", "scope=skipped",
            "--result", "windows-plan=skipped",
            "--result", "windows=skipped",
            "--result", "windows-smoke=skipped",
            "--result", "windows-shard-reconcile=skipped",
            "--result", "linux-plan=skipped",
            "--result", "linux-pr=skipped",
            "--result", "linux-smoke=skipped",
            "--result", "linux=skipped",
        ])

    def test_dispatch_run_perf_runs_linux(self) -> None:
        self.assert_green([
            "--event", "workflow_dispatch",
            "--run-perf", "true",
            "--result", "scope=skipped",
            "--result", "windows-plan=skipped",
            "--result", "windows=skipped",
            "--result", "windows-smoke=skipped",
            "--result", "windows-shard-reconcile=skipped",
            "--result", "linux-plan=skipped",
            "--result", "linux-pr=skipped",
            "--result", "linux-smoke=skipped",
            "--result", "linux=success",
        ])

    def test_needs_json_is_accepted(self) -> None:
        self.assert_green([
            "--event", "pull_request", "--mode", "full",
            "--needs-json",
            '{"scope":{"result":"success","outputs":{"mode":"full"}},'
            '"windows-plan":{"result":"success","outputs":{}},'
            '"windows":{"result":"success","outputs":{}},'
            '"windows-smoke":{"result":"success","outputs":{}},'
            '"windows-shard-reconcile":{"result":"success","outputs":{}},'
            '"linux-plan":{"result":"success","outputs":{}},'
            '"linux-pr":{"result":"success","outputs":{}},'
            '"linux-smoke":{"result":"success","outputs":{}},'
            '"linux":{"result":"skipped","outputs":{}}}',
        ])


class RedCasesTest(unittest.TestCase):
    """每个**必须判红**的形态。判绿 = 放行漏洞。"""

    def assert_red(self, args: list[str], expect_job: str) -> None:
        r = run(args)
        self.assertEqual(r.returncode, 1, f"{args} -> rc={r.returncode}\n{r.stdout}{r.stderr}")
        self.assertIn("ci-gate: FAILED", r.stdout)
        self.assertIn(f"{expect_job}:", r.stdout)

    def test_pr_full_windows_unexpectedly_skipped(self) -> None:
        """本脚本存在的核心理由：skipped 被 GitHub 算通过，必须由我们主动判红。"""
        self.assert_red([
            "--event", "pull_request", "--mode", "full",
            "--result", "scope=success", "--result", "windows-plan=skipped",
 "--result", "windows=skipped",

 "--result", "windows-smoke=skipped",

 "--result", "windows-shard-reconcile=skipped", "--result", "linux=success",
        ], "windows")

    def test_pr_fast_windows_unexpectedly_ran(self) -> None:
        self.assert_red([
            "--event", "pull_request", "--mode", "fast",
            "--result", "scope=success", "--result", "windows-plan=success",
 "--result", "windows=success",

 "--result", "windows-smoke=success",

 "--result", "windows-shard-reconcile=success", "--result", "linux=success",
        ], "windows")

    def test_pr_fast_linux_failed(self) -> None:
        """fast 只跳过 linux 内部的步骤；job 本身红必须拦住（preflight 是其验证面）。"""
        self.assert_red([
            "--event", "pull_request", "--mode", "fast",
            "--result", "scope=success", "--result", "windows-plan=skipped",
 "--result", "windows=skipped",

 "--result", "windows-smoke=skipped",

 "--result", "windows-shard-reconcile=skipped", "--result", "linux=failure",
        ], "linux")

    def test_pr_full_linux_failed(self) -> None:
        self.assert_red([
            "--event", "pull_request", "--mode", "full",
            "--result", "scope=success", "--result", "windows-plan=success",
 "--result", "windows=success",

 "--result", "windows-smoke=success",

 "--result", "windows-shard-reconcile=success", "--result", "linux=failure",
        ], "linux")

    def test_scope_failed(self) -> None:
        self.assert_red([
            "--event", "pull_request", "--mode", "full",
            "--result", "scope=failure", "--result", "windows-plan=success",
 "--result", "windows=success",

 "--result", "windows-smoke=success",

 "--result", "windows-shard-reconcile=success", "--result", "linux=success",
        ], "scope")

    def test_missing_job_result_is_red(self) -> None:
        """没报告 ≠ 通过。"""
        self.assert_red([
            "--event", "pull_request", "--mode", "full",
            "--result", "scope=success", "--result", "linux=success",
        ], "windows")

    def test_cancelled_is_red(self) -> None:
        self.assert_red([
            "--event", "pull_request", "--mode", "full",
            "--result", "scope=success", "--result", "windows-plan=cancelled",
 "--result", "windows=cancelled",

 "--result", "windows-smoke=cancelled",

 "--result", "windows-shard-reconcile=cancelled", "--result", "linux=cancelled",
        ], "windows")


class UsageErrorTest(unittest.TestCase):
    """参数/环境错误必须是 exit 2，不是 1（1 表示"判定失败"，语义不同）。"""

    def assert_usage_error(self, args: list[str]) -> None:
        r = run(args)
        self.assertEqual(r.returncode, 2, f"{args} -> rc={r.returncode}\n{r.stdout}{r.stderr}")
        self.assertIn("error:", r.stderr)

    def test_missing_event(self) -> None:
        self.assert_usage_error([])

    def test_missing_mode_for_pull_request(self) -> None:
        self.assert_usage_error([
            "--event", "pull_request",
            "--result", "scope=success", "--result", "windows-plan=success",
 "--result", "windows=success",

 "--result", "windows-smoke=success",

 "--result", "windows-shard-reconcile=success", "--result", "linux=success",
        ])

    def test_unknown_event(self) -> None:
        self.assert_usage_error(["--event", "release"])

    def test_unknown_job(self) -> None:
        """新增上游 job 却忘了更新矩阵 → 必须炸，不能静默忽略。"""
        self.assert_usage_error([
            "--event", "pull_request", "--mode", "full",
            "--result", "scope=success", "--result", "windows-plan=success",
 "--result", "windows=success",

 "--result", "windows-smoke=success",

 "--result", "windows-shard-reconcile=success",
            "--result", "linux=success", "--result", "newjob=success",
        ])

    def test_malformed_result(self) -> None:
        self.assert_usage_error(["--event", "push", "--result", "no-equals-sign"])

    def test_duplicate_result(self) -> None:
        self.assert_usage_error([
            "--event", "push",
            "--result", "scope=skipped", "--result", "scope=skipped",
        ])

    def test_bad_needs_json(self) -> None:
        self.assert_usage_error(["--event", "push", "--needs-json", "not json"])

    def test_needs_json_without_result_field(self) -> None:
        self.assert_usage_error(["--event", "push", "--needs-json", '{"scope":{"outputs":{}}}'])

    def test_bad_boolean(self) -> None:
        self.assert_usage_error(["--event", "push", "--ci-full", "maybe"])

    def test_unknown_conclusion_in_result(self) -> None:
        """拼写错误的结论必须走用法错误（exit 2），而不是被当成"不符预期"判红。

        判红会给出「expected success, got succes」这种误导性报错，让人以为是 CI
        结论不符，实际是参数写错（#596 复审 N2/W-4）。
        """
        self.assert_usage_error([
            "--event", "push",
            "--result", "scope=skipped", "--result", "windows-plan=skipped",
 "--result", "windows=skipped",

 "--result", "windows-smoke=skipped",

 "--result", "windows-shard-reconcile=skipped", "--result", "linux=succes",
        ])

    def test_unknown_conclusion_in_needs_json(self) -> None:
        self.assert_usage_error([
            "--event", "push",
            "--needs-json", '{"scope":{"result":"skipped"},"windows":{"result":"skipped"},"linux":{"result":"succes"}}',
        ])


class WiringTest(unittest.TestCase):
    """check_ci_gate_wiring.py：三处定义一致性（漂移 = 全仓停摆）。"""

    def test_selftest_passes(self) -> None:
        r = run_wiring(["--selftest"])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("selftest: OK", r.stdout)

    def test_real_tree_is_consistent(self) -> None:
        """真实树必须一致：脚本矩阵 == ci.yml 的 needs == ruleset context，且 PR 无 path filter。"""
        r = run_wiring([])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("wiring: OK", r.stdout)

    def test_gated_jobs_match_workflow_needs(self) -> None:
        """直接断言 GATED_JOBS 与 ci.yml 的 ci-gate.needs 相同（不经由 wiring 脚本）。

        用 check_ci_gate_wiring.parse_ci 读 ci.yml，而**不是** PyYAML：CI 的 preflight
        阶段（pip install conan 之前）没有 Python PyYAML，任何无条件 import yaml 都会
        把整条 preflight 判红、进而让本票自己永远合不了（复审 BLOCK-1 实测）。
        """
        sys.path.insert(0, str(REPO_ROOT / "scripts"))
        import ci_gate  # noqa: E402
        from check_ci_gate_wiring import parse_ci  # noqa: E402

        ci = parse_ci((REPO_ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8"))
        self.assertEqual(set(ci_gate.GATED_JOBS), set(ci["gate_needs"]))

    def test_stdlib_parser_matches_pyyaml(self) -> None:
        """check_ci_gate_wiring 用标准库行扫描（不依赖 PyYAML），必须与真 YAML 解析一致。

        这是两套独立实现的一致性断言：行扫描的快路径若因 ci.yml 里新增的
        `run: |` 块 / `if: >-` 折叠标量而误判，这里会红。PyYAML 缺失时 skip
        （CI 的 preflight 阶段确实没有它，见 check_ci_gate_wiring 头部注释）。
        """
        try:
            import yaml
        except ImportError:
            self.skipTest("pyyaml not installed (expected in the CI preflight phase)")

        sys.path.insert(0, str(REPO_ROOT / "scripts"))
        from check_ci_gate_wiring import parse_ci  # noqa: E402

        text = (REPO_ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        mine = parse_ci(text)
        ref = yaml.safe_load(text)

        self.assertEqual(mine["jobs"], list(ref["jobs"].keys()))
        self.assertEqual(mine["gate_needs"], ref["jobs"]["ci-gate"]["needs"])
        self.assertEqual(mine["gate_name"], ref["jobs"]["ci-gate"]["name"])
        on = ref.get("on") or ref.get(True)
        pr = on.get("pull_request")
        self.assertEqual(mine["pull_request_present"], "pull_request" in on)
        self.assertEqual(
            mine["pull_request_has_path_filter"],
            bool(pr) and ("paths" in pr or "paths-ignore" in pr),
        )

    def test_ruleset_context_equals_ci_gate_name(self) -> None:
        """required context 必须逐字等于 ci-gate 的 name，否则 required 永不 satisfy。

        同样用零依赖的 parse_ci —— 理由见上一条（BLOCK-1）。
        """
        import json

        sys.path.insert(0, str(REPO_ROOT / "scripts"))
        from check_ci_gate_wiring import parse_ci  # noqa: E402

        gate_name = parse_ci((REPO_ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8"))["gate_name"]

        ruleset = json.loads((REPO_ROOT / ".github/rulesets/main-protection.json").read_text(encoding="utf-8"))
        contexts = [
            c["context"]
            for rule in ruleset["rules"]
            if rule["type"] == "required_status_checks"
            for c in rule["parameters"]["required_status_checks"]
        ]
        self.assertEqual(contexts, [gate_name])


class DocsOnlyPathsTest(unittest.TestCase):
    """根目录 tracked *.md 必须被 docs-only 路径清单覆盖（#1186）。

    缺项会让只改根文档的 main push 触发全量 CI（或漏跑 Docs workflow），所以这是
    preflight 的确定性校验；selftest 与这里的反例都锁定「缺 DESIGN.md / PRODUCT.md 必红」。
    """

    CI_YML = REPO_ROOT / ".github/workflows/ci.yml"
    DOCS_YML = REPO_ROOT / ".github/workflows/docs.yml"

    def test_real_tree_lists_cover_all_root_markdown(self) -> None:
        """真实清单必须覆盖根目录全部 tracked *.md（含 DESIGN.md / PRODUCT.md）。"""
        sys.path.insert(0, str(REPO_ROOT / "scripts"))
        from check_ci_gate_wiring import evaluate_docs_only_paths, parse_on_path_lists  # noqa: E402

        out = subprocess.run(
            ["git", "ls-files", "-z", "--", "*.md"],
            cwd=str(REPO_ROOT),
            capture_output=True,
        )
        self.assertEqual(out.returncode, 0, out.stderr.decode("utf-8", "replace"))
        root_md = sorted(p for p in out.stdout.decode("utf-8").split("\0") if p and "/" not in p)
        self.assertIn("DESIGN.md", root_md)
        self.assertIn("PRODUCT.md", root_md)

        findings = evaluate_docs_only_paths(
            root_md,
            parse_on_path_lists(self.CI_YML.read_text(encoding="utf-8")),
            parse_on_path_lists(self.DOCS_YML.read_text(encoding="utf-8")),
        )
        self.assertEqual(findings, [], "\n".join(findings))

    def test_missing_design_md_in_ci_paths_ignore_is_red(self) -> None:
        sys.path.insert(0, str(REPO_ROOT / "scripts"))
        from check_ci_gate_wiring import evaluate_docs_only_paths  # noqa: E402

        findings = evaluate_docs_only_paths(
            ["DESIGN.md", "PRODUCT.md"],
            {"push.paths-ignore": ["PRODUCT.md", "README.md"]},
            {
                "push.paths": ["DESIGN.md", "PRODUCT.md"],
                "pull_request.paths": ["DESIGN.md", "PRODUCT.md"],
            },
        )
        self.assertTrue(
            any("DESIGN.md" in f and "on.push.paths-ignore" in f for f in findings),
            findings,
        )

    def test_missing_product_md_in_docs_paths_is_red(self) -> None:
        sys.path.insert(0, str(REPO_ROOT / "scripts"))
        from check_ci_gate_wiring import evaluate_docs_only_paths  # noqa: E402

        findings = evaluate_docs_only_paths(
            ["DESIGN.md", "PRODUCT.md"],
            {"push.paths-ignore": ["DESIGN.md", "PRODUCT.md"]},
            {
                "push.paths": ["DESIGN.md"],
                "pull_request.paths": ["DESIGN.md", "PRODUCT.md"],
            },
        )
        self.assertTrue(
            any("PRODUCT.md" in f and "docs.yml on.push.paths" in f for f in findings),
            findings,
        )

    def test_missing_design_md_in_docs_pull_request_paths_is_red(self) -> None:
        sys.path.insert(0, str(REPO_ROOT / "scripts"))
        from check_ci_gate_wiring import evaluate_docs_only_paths  # noqa: E402

        findings = evaluate_docs_only_paths(
            ["DESIGN.md", "PRODUCT.md"],
            {"push.paths-ignore": ["DESIGN.md", "PRODUCT.md"]},
            {
                "push.paths": ["DESIGN.md", "PRODUCT.md"],
                "pull_request.paths": ["PRODUCT.md"],
            },
        )
        self.assertTrue(
            any("DESIGN.md" in f and "docs.yml on.pull_request.paths" in f for f in findings),
            findings,
        )

    def test_anchor_alias_is_resolved_for_docs_pull_request(self) -> None:
        """docs.yml 的 `paths: &docs_paths` / `paths: *docs_paths` 必须被解析成同一份清单。"""
        sys.path.insert(0, str(REPO_ROOT / "scripts"))
        from check_ci_gate_wiring import parse_on_path_lists  # noqa: E402

        parsed = parse_on_path_lists(
            "name: Docs\n"
            "on:\n"
            "  push:\n"
            "    branches: [main]\n"
            "    paths: &docs_paths\n"
            '      - "docs/**"\n'
            '      - "DESIGN.md"\n'
            "  pull_request:\n"
            "    paths: *docs_paths\n"
        )
        self.assertEqual(parsed["push.paths"], ["docs/**", "DESIGN.md"])
        self.assertEqual(parsed["pull_request.paths"], ["docs/**", "DESIGN.md"])

    def test_root_tracked_markdown_helper_matches_git(self) -> None:
        sys.path.insert(0, str(REPO_ROOT / "scripts"))
        from check_ci_gate_wiring import root_tracked_markdown  # noqa: E402

        out = subprocess.run(
            ["git", "ls-files", "-z", "--", "*.md"],
            cwd=str(REPO_ROOT),
            capture_output=True,
        )
        self.assertEqual(out.returncode, 0, out.stderr.decode("utf-8", "replace"))
        expected = sorted(p for p in out.stdout.decode("utf-8").split("\0") if p and "/" not in p)
        self.assertEqual(root_tracked_markdown(REPO_ROOT), expected)

    def test_stdlib_parser_matches_pyyaml_for_path_filters(self) -> None:
        """行扫描解析必须与真 YAML 解析一致（含 docs.yml 的 anchor/alias）。"""
        try:
            import yaml
        except ImportError:
            self.skipTest("pyyaml not installed (expected in the CI preflight phase)")

        sys.path.insert(0, str(REPO_ROOT / "scripts"))
        from check_ci_gate_wiring import parse_on_path_lists  # noqa: E402

        ci_text = self.CI_YML.read_text(encoding="utf-8")
        ci_ref = yaml.safe_load(ci_text)
        ci_on = ci_ref.get("on") or ci_ref.get(True)
        self.assertEqual(
            parse_on_path_lists(ci_text)["push.paths-ignore"],
            ci_on["push"]["paths-ignore"],
        )

        docs_text = self.DOCS_YML.read_text(encoding="utf-8")
        docs_ref = yaml.safe_load(docs_text)
        docs_on = docs_ref.get("on") or docs_ref.get(True)
        mine = parse_on_path_lists(docs_text)
        self.assertEqual(mine["push.paths"], docs_on["push"]["paths"])
        self.assertEqual(mine["pull_request.paths"], docs_on["pull_request"]["paths"])


if __name__ == "__main__":
    unittest.main()
