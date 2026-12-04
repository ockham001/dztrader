#!/usr/bin/env python3
"""tests for scripts/ci_shard_matrix.py — Linux PR 分片的 matrix 生成（#608）

锁定的是 matrix 的**形状契约**：job 侧全部靠 `build_all` / `run_tests` /
`run_frontend` / `run_preflight` 四个开关驱动 `if:`，所以这四个字段的值就是
«哪片跑什么» 的唯一真相。它们错了的表现是**静默的**：

  - `run_tests` 全 false       → 一个测试都不跑，CI 全绿；
  - `run_frontend` 0 个        → 前端五件套永不执行；
  - `run_frontend` >1 个       → npm 白跑 N 遍（每遍 ~59s）；
  - `build_all` 在 PR 上为 true → 分片退化成全量构建，收益归零。

因此用**进程级 CLI** 驱动（与 test_ci_gate.py 同风格），断言真实 stdout/退出码，
并钉住内置 selftest 的断言数。

跑法（会被 preflight 的 unittest discovery 一起跑）：
    python3 -m unittest discover -s scripts/tests -k shard_matrix -v
"""

from __future__ import annotations

import json
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "scripts" / "ci_shard_matrix.py"
EXPECTED_SELFTEST_ASSERTIONS = 27

SHARDS_FIXTURE = {
    "test_source_dirs": ["apps/webui", "apps/ctp", "libs/core"],
    "shards": [
        {"name": "webui", "dirs": ["apps/webui"], "targets": ["dzweb_obj", "dzweb_frontend"]},
        {"name": "ctp-master", "dirs": ["apps/ctp"], "targets": ["dzmd_ctp"]},
        {"name": "libs-rest", "dirs": ["libs/core"], "targets": ["dzcore_test"]},
    ],
}


def run(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        capture_output=True,
        text=True,
        cwd=str(REPO_ROOT),
    )


def run_matrix(shards: dict, *args: str) -> tuple[int, dict | None]:
    """把 fixture 写到临时文件再跑 CLI，返回 (exit, parsed matrix)。"""
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "shards.json"
        p.write_text(json.dumps(shards), encoding="utf-8")
        r = run("--shards", str(p), *args)
    parsed = None
    if r.returncode == 0 and r.stdout.strip():
        parsed = json.loads(r.stdout)
    return r.returncode, parsed


class SelftestTest(unittest.TestCase):
    def test_selftest_passes(self) -> None:
        p = run("--selftest")
        self.assertEqual(p.returncode, 0, msg=p.stdout + p.stderr)

    def test_selftest_assertion_count_is_pinned(self) -> None:
        p = run("--selftest")
        m = re.search(r"selftest: OK \((\d+) assertions\)", p.stdout)
        self.assertIsNotNone(m, msg=p.stdout + p.stderr)
        self.assertEqual(
            int(m.group(1)),
            EXPECTED_SELFTEST_ASSERTIONS,
            "selftest assertion count changed — if you added/removed an expect(), "
            "update this pin deliberately (it exists to catch a half-run selftest)",
        )


class MatrixShapeTest(unittest.TestCase):
    def test_push_yields_single_full_entry(self) -> None:
        """非 PR：单个全量片（main 是唯一 ccache 写入方，不分片）。"""
        rc, m = run_matrix(SHARDS_FIXTURE, "--event", "push")
        self.assertEqual(rc, 0)
        assert m is not None
        self.assertEqual(len(m["include"]), 1)
        e = m["include"][0]
        self.assertTrue(e["build_all"])
        self.assertTrue(e["run_tests"])
        self.assertTrue(e["run_frontend"])
        self.assertTrue(e["run_preflight"])
        # 全量片不带 dirs/targets（走 build_all 分支）
        self.assertEqual(e["dirs"], "")
        self.assertEqual(e["targets"], "")

    def test_pr_fast_yields_preflight_only(self) -> None:
        """PR + fast：不 build / 不 test / 不 frontend，只 preflight（#289 快路径）。"""
        rc, m = run_matrix(SHARDS_FIXTURE, "--event", "pull_request", "--mode", "fast")
        self.assertEqual(rc, 0)
        assert m is not None
        self.assertEqual(len(m["include"]), 1)
        e = m["include"][0]
        self.assertFalse(e["build_all"])
        self.assertFalse(e["run_tests"], "fast mode must not run tests")
        self.assertFalse(e["run_frontend"])
        self.assertTrue(e["run_preflight"])

    def test_pr_full_yields_one_entry_per_shard(self) -> None:
        rc, m = run_matrix(SHARDS_FIXTURE, "--event", "pull_request", "--mode", "full")
        self.assertEqual(rc, 0)
        assert m is not None
        names = [e["name"] for e in m["include"]]
        self.assertEqual(names, ["webui", "ctp-master", "libs-rest"])
        for e in m["include"]:
            self.assertFalse(e["build_all"], "shard entries must not build ALL")
            self.assertTrue(e["run_tests"])

    def test_exactly_one_shard_runs_frontend(self) -> None:
        rc, m = run_matrix(SHARDS_FIXTURE, "--event", "pull_request", "--mode", "full")
        self.assertEqual(rc, 0)
        assert m is not None
        with_fe = [e["name"] for e in m["include"] if e["run_frontend"]]
        self.assertEqual(with_fe, ["webui"], f"frontend must run exactly once, got {with_fe}")

    def test_exactly_one_shard_runs_preflight(self) -> None:
        """preflight 是全仓静态检查，与分片目录无关；4 片各跑一遍是纯浪费。"""
        rc, m = run_matrix(SHARDS_FIXTURE, "--event", "pull_request", "--mode", "full")
        self.assertEqual(rc, 0)
        assert m is not None
        with_pf = [e["name"] for e in m["include"] if e["run_preflight"]]
        self.assertEqual(len(with_pf), 1, f"preflight must run exactly once, got {with_pf}")

    def test_ci_full_label_forces_sharding_in_fast_mode(self) -> None:
        """ci-full 标签是独立逃生口：fast + 标签必须强制全量（#289）。"""
        rc, m = run_matrix(
            SHARDS_FIXTURE, "--event", "pull_request", "--mode", "fast", "--ci-full", "true"
        )
        self.assertEqual(rc, 0)
        assert m is not None
        self.assertEqual(len(m["include"]), 3)


class FailureModeTest(unittest.TestCase):
    """错误输入必须显式失败（exit 2），不能静默产出一个空/残缺 matrix。"""

    def test_pr_without_mode_fails(self) -> None:
        rc, _ = run_matrix(SHARDS_FIXTURE, "--event", "pull_request")
        self.assertEqual(rc, 2, "empty mode means the classifier did not run; must fail")

    def test_empty_shards_fails(self) -> None:
        rc, _ = run_matrix({"shards": []}, "--event", "pull_request", "--mode", "full")
        self.assertEqual(rc, 2)

    def test_shard_with_no_targets_fails(self) -> None:
        """空 targets 的片会「构建 0 个目标、跑 0 个测试」而 CI 全绿 —— 覆盖洞。"""
        bad = {
            "shards": [
                {"name": "webui", "dirs": ["apps/webui"], "targets": ["t"]},
                {"name": "empty", "dirs": ["libs/core"], "targets": []},
            ]
        }
        rc, _ = run_matrix(bad, "--event", "pull_request", "--mode", "full")
        self.assertEqual(rc, 2)

    def test_missing_shards_file_fails(self) -> None:
        r = run(
            "--shards", "/nonexistent/shards.json", "--event", "pull_request", "--mode", "full"
        )
        self.assertEqual(r.returncode, 2)
        self.assertIn("shards.json", r.stderr)

    def test_no_webui_shard_fails(self) -> None:
        """没有片承载 apps/webui ⇒ 前端五件套永不执行，必须失败。"""
        bad = {"shards": [{"name": "x", "dirs": ["libs/core"], "targets": ["t"]}]}
        rc, _ = run_matrix(bad, "--event", "pull_request", "--mode", "full")
        self.assertEqual(rc, 2)

    def test_missing_args_fails(self) -> None:
        r = run()
        self.assertEqual(r.returncode, 2)


class RealTreeTest(unittest.TestCase):
    """真实 shards.json（若已 configure）必须能生成矩阵，且片数符合预期。"""

    def test_real_shards_json_generates_four_shards(self) -> None:
        path = REPO_ROOT / "build/linux/x86_64/Release/shards.json"
        if not path.exists():
            self.skipTest("shards.json not generated yet (run setup/configure)")
        r = run("--shards", str(path), "--event", "pull_request", "--mode", "full")
        self.assertEqual(r.returncode, 0, msg=r.stdout + r.stderr)
        m = json.loads(r.stdout)
        self.assertEqual(len(m["include"]), 4, "expected the 4 shards from DzShards.cmake")
        # ≤1 个片跑前端，且恰好 1 个跑 preflight
        self.assertLessEqual(sum(1 for e in m["include"] if e["run_frontend"]), 1)
        self.assertEqual(sum(1 for e in m["include"] if e["run_preflight"]), 1)


if __name__ == "__main__":
    unittest.main()
