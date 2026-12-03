#!/usr/bin/env python3
"""tests for scripts/check_cache_writers.py — 缓存写入门守卫（#606）

锁定的是**判定口径**，不是实现细节：主体通过**进程级** CLI 驱动
（`python3 scripts/check_cache_writers.py ...`），因为它的唯一消费者是 preflight，
看到的只有 CLI 契约（退出码 + stderr 文本）。只测内部函数会放过「参数接线写错 /
退出码吞掉」这类真实故障。

同时锁定内置 selftest 的断言数：内置 selftest 若因提前 return 只跑一半，这里会红。
反向验证：删掉 `_selftest` 里任意一条 `expect`，`test_selftest_assertion_count_is_pinned`
立即红。

## 为什么这个守卫值得单独测试

#606 的事故形态是**静默**的：PR 侧多写一次缓存，CI 全绿、测试全过、没有任何报错，
只是 10GiB 配额里慢慢堆积永远无法命中的条目（实测 932MB，占当时用量的 11%）。
没有运行时信号，只能靠静态守卫；而静态守卫本身写错了同样是静默的——所以要用
真实缩进的 workflow 文本做 fixture，直接驱动解析器。

跑法（会被 preflight 的 unittest discovery 一起跑）：
    python3 -m unittest discover -s scripts/tests -k cache_writers -v
"""

from __future__ import annotations

import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
EXPECTED_SELFTEST_ASSERTIONS = 33
SCRIPT = REPO_ROOT / "scripts" / "check_cache_writers.py"


def run(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        capture_output=True,
        text=True,
        cwd=str(REPO_ROOT),
    )


class SelftestTest(unittest.TestCase):
    def test_selftest_passes(self) -> None:
        p = run("--selftest")
        self.assertEqual(p.returncode, 0, msg=p.stdout + p.stderr)

    def test_selftest_assertion_count_is_pinned(self) -> None:
        """断言数被钉住：selftest 少跑一半会在这里暴露。"""
        p = run("--selftest")
        m = re.search(r"selftest: OK \((\d+) assertions\)", p.stdout)
        self.assertIsNotNone(m, msg=p.stdout + p.stderr)
        self.assertEqual(
            int(m.group(1)),
            EXPECTED_SELFTEST_ASSERTIONS,
            "selftest assertion count changed — if you added/removed an expect(), "
            "update this pin deliberately (it exists to catch a half-run selftest)",
        )


class RealTreeTest(unittest.TestCase):
    """真实树必须是干净的：本票已把 PR/tag 侧全部改成 restore-only。"""

    def test_real_tree_passes(self) -> None:
        p = run()
        self.assertEqual(p.returncode, 0, msg=p.stdout + p.stderr)
        self.assertIn("cache writers: OK", p.stdout)

    def test_no_cache_write_action_in_pr_only_jobs(self) -> None:
        """端到端断言：真实 ci.yml 里 PR-only 的 job 不含 actions/cache@v4。

        这是**独立于守卫实现**的断言——即使守卫的判定逻辑被改坏，这里也能发现
        PR 侧被改回写入。
        """
        text = (REPO_ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        # windows-plan / windows-smoke 只由 pull_request 触发（见 ci.yml 的 if）。
        for job in ("windows-plan", "windows-smoke"):
            block = self._job_block(text, job)
            self.assertNotIn(
                "uses: actions/cache@v4",
                block,
                f"{job} is PR-only but contains a cache write",
            )
            self.assertIn("actions/cache/restore@v4", block, f"{job} should restore caches")

    def test_release_writes_no_cache_on_tag_refs(self) -> None:
        """release.yml 由 tag 触发：其中**任何**缓存写入都是孤儿。

        #606 复审 B1/B2 实测：只改 actions/cache 会漏掉 ccache 的 `save: true`
        （key 含 ref_name ⇒ 每 tag 一份 ~1GB）和 sccache 的默认 RW
        （未设 SCCACHE_GHA_RW_MODE 时 sccache 默认 read-write）。这两项都必须锁住。
        """
        text = (REPO_ROOT / ".github" / "workflows" / "release.yml").read_text(encoding="utf-8")
        # 按行精确比对**配置项**，不能全文 substring —— 注释里也提到了 `save: true`
        # 这个字面量（解释为什么不能用），全文匹配会误判。也不能用 PyYAML：
        # preflight 在 CI 的 `pip install conan` 之前跑，runner 上没有 PyYAML。
        save_values = [
            ln.split("save:", 1)[1].strip()
            for ln in text.splitlines()
            if ln.strip().startswith("save:") and not ln.lstrip().startswith("#")
        ]
        self.assertIn("false", save_values, "release.yml ccache must be restore-only")
        self.assertNotIn("true", save_values, "release.yml must not save ccache on tag refs")
        # sccache 的 GHA 后端默认 read-write：必须显式 READ_ONLY
        self.assertIn(
            'SCCACHE_GHA_RW_MODE: "READ_ONLY"',
            text,
            "release.yml sccache must be READ_ONLY (default is read-write)",
        )

    @staticmethod
    def _job_block(text: str, job: str) -> str:
        lines = text.splitlines()
        out: list[str] = []
        inside = False
        for raw in lines:
            stripped = raw.lstrip()
            ind = len(raw) - len(stripped)
            if not inside:
                if ind == 2 and stripped.rstrip() == f"{job}:":
                    inside = True
                continue
            if ind <= 2 and stripped.strip() and not stripped.startswith("#"):
                break
            out.append(raw)
        return "\n".join(out)


class FindingsBehaviorTest(unittest.TestCase):
    """用临时目录构造 workflow 文本，验证退出码契约（1 = 有 finding）。"""

    def _check(self, files: dict[str, str]) -> subprocess.CompletedProcess[str]:
        with tempfile.TemporaryDirectory() as td:
            wf = Path(td) / ".github" / "workflows"
            wf.mkdir(parents=True)
            for name, body in files.items():
                (wf / name).write_text(body, encoding="utf-8")
            return run("--root", td)

    def test_pr_scoped_write_exits_1(self) -> None:
        p = self._check(
            {
                "ci.yml": (
                    "name: CI\non:\n  pull_request:\njobs:\n  b:\n"
                    "    runs-on: ubuntu-24.04\n    steps:\n"
                    "      - name: Cache\n        uses: actions/cache@v4\n"
                )
            }
        )
        self.assertEqual(p.returncode, 1, msg=p.stdout + p.stderr)
        self.assertIn("cache writers: FAILED", p.stderr)

    def test_restore_only_exits_0(self) -> None:
        p = self._check(
            {
                "ci.yml": (
                    "name: CI\non:\n  pull_request:\njobs:\n  b:\n"
                    "    runs-on: ubuntu-24.04\n    steps:\n"
                    "      - name: Restore\n        uses: actions/cache/restore@v4\n"
                )
            }
        )
        self.assertEqual(p.returncode, 0, msg=p.stdout + p.stderr)
        self.assertIn("cache writers: OK", p.stdout)

    def test_tag_only_workflow_write_exits_1(self) -> None:
        """release 形态：只由 tag 触发 ⇒ 任何写入都是孤儿。"""
        p = self._check(
            {
                "release.yml": (
                    "name: Release\non:\n  push:\n    tags:\n      - 'v*'\njobs:\n  b:\n"
                    "    runs-on: ubuntu-24.04\n    steps:\n"
                    "      - name: Cache\n        uses: actions/cache@v4\n"
                )
            }
        )
        self.assertEqual(p.returncode, 1, msg=p.stdout + p.stderr)
        self.assertIn("cache writers: FAILED", p.stderr)

    def test_missing_workflow_dir_exits_2(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = run("--root", td)
        self.assertEqual(p.returncode, 2, msg=p.stdout + p.stderr)

    def test_multiline_if_guard_is_understood(self) -> None:
        """多行折叠标量 `if: >-` 的守卫必须被读懂（#606 实测的真实形态）。

        这是回归测试：第一版解析器只读 `>-` 字面量，把合法的 main-only 守卫误判成
        未防护，导致真实树误报。
        """
        p = self._check(
            {
                "ci.yml": (
                    "name: CI\non:\n  push:\n    branches: [main]\n  pull_request:\n"
                    "jobs:\n  warm:\n    if: >-\n"
                    "      github.event_name == 'schedule' ||\n"
                    "      (github.event_name == 'push' && github.ref == 'refs/heads/main')\n"
                    "    runs-on: ubuntu-24.04\n    steps:\n"
                    "      - name: Cache\n        uses: actions/cache@v4\n"
                )
            }
        )
        self.assertEqual(p.returncode, 0, msg=p.stdout + p.stderr)

    def test_misaligned_restore_key_exits_1(self) -> None:
        """P3 回归：只读方 key 与写入方不一致必须报。

        这是 #606 开发中真实发生过的 bug —— 把
        `hashFiles('conanfile.py', 'profiles/linux-gcc')` 误写成少了前缀的版本，
        缓存 key 全变、发版永远冷启动，而 CI 全绿无报错。
        """
        p = self._check(
            {
                "ci.yml": (
                    "name: CI\non:\n  push:\n    branches: [main]\njobs:\n  warm:\n"
                    "    runs-on: ubuntu-24.04\n    steps:\n"
                    "      - name: Cache\n        uses: actions/cache@v4\n"
                    "        with:\n"
                    "          key: conan2-${{ hashFiles('conanfile.py', 'profiles/linux-gcc') }}\n"
                ),
                "release.yml": (
                    "name: Release\non:\n  push:\n    tags:\n      - 'v*'\njobs:\n  b:\n"
                    "    runs-on: ubuntu-24.04\n    steps:\n"
                    "      - name: Restore\n        uses: actions/cache/restore@v4\n"
                    "        with:\n"
                    # 少了 'profiles/' —— 正是真实 bug 的形态
                    "          key: conan2-${{ hashFiles('conanfile.py', 'linux-gcc') }}\n"
                ),
            }
        )
        self.assertEqual(p.returncode, 1, msg=p.stdout + p.stderr)
        self.assertIn("does not match any cache-write key", p.stderr)

    def test_push_gate_requires_branch_filter(self) -> None:
        """`event_name == 'push'` 只有在 on.push 限定 main 时才安全。

        没有 branches 过滤时，feature 分支 push 也会写缓存，而那份缓存 main/PR 都
        restore 不到 —— 同样是配额浪费，只是不像 PR ref 那样立刻失效。
        """
        no_filter = (
            "name: CI\non:\n  push:\n  pull_request:\njobs:\n  w:\n"
            "    runs-on: ubuntu-24.04\n    steps:\n"
            "      - name: Cache\n        uses: actions/cache@v4\n"
            "        if: github.event_name == 'push'\n"
        )
        with_filter = (
            "name: CI\non:\n  push:\n    branches: [main]\n  pull_request:\njobs:\n  w:\n"
            "    runs-on: ubuntu-24.04\n    steps:\n"
            "      - name: Cache\n        uses: actions/cache@v4\n"
            "        if: github.event_name == 'push'\n"
        )
        self.assertEqual(self._check({"ci.yml": no_filter}).returncode, 1)
        self.assertEqual(self._check({"ci.yml": with_filter}).returncode, 0)


if __name__ == "__main__":
    unittest.main()
