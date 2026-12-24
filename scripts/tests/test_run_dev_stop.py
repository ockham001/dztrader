#!/usr/bin/env python3
"""test_run_dev_stop.py — run-dev --stop / -Stop 的停栈作用域测试（#1152）

为什么需要：
  `scripts/run-dev.sh --stop` 与 `scripts/run-dev.ps1 -Stop` 曾按进程名全局停栈
  （`pkill -x` / `Get-Process -Name "dztraderd" | Stop-Process -Force`），会连
  `.cache/verify_run` 隔离验证栈与其它 worktree 的 dev 栈一起杀掉；默认构建路径的
  `pgrep -x dztraderd` 预检同样按名触发全局 stop。修复判据是「只停目标
  DZTRADER_HOME 的栈；其它 home 或无法证明归属的候选不杀、只提示；`--all` / `-All`
  才是显式全局逃生口」。这类行为在真机上跑会碰真实 dev 栈，所以 POSIX 侧全部用
  临时项目 + 伪进程夹具验证；Windows 侧（本机无 pwsh）用静态断言锁住 PowerShell
  结构（`-All` 守卫、CIM/CommandLine 归属判定、显式配置路径启动、帮助文档与既有
  `Test-DzBuildIdentity` 接线）。

跑法（可被 unittest discovery 收集；也可 `-k run_dev_stop` 过滤）：
    python3 -m unittest scripts/tests/test_run_dev_stop.py -v
    python3 -m unittest discover -s scripts/tests -k run_dev_stop -v

退出码：0=通过，1=有失败。POSIX 行为用例在 `sys.platform == "win32"` 时 skip；
PowerShell 静态断言双平台可跑。

夹具隔离：所有临时项目都在系统临时目录（可用 `DZ_RUN_DEV_TEST_TMPDIR` 指定根），
绝不触碰真实 `.dztrader_dev`、真实 `dztraderd` 或任何端口。伪进程只设置进程名
（`prctl(PR_SET_NAME)`）并响应 SIGTERM（可选忽略 SIGTERM 用于残留用例）。夹具在
`PATH` 前置假 `pkill`/`pgrep`（只记录 argv、不杀真实进程），验证旧全局逃生口的按名
调用序列而不执行系统 `pkill`；不调用 `pkill` 造进程。
"""

from __future__ import annotations

import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
RUN_DEV_SH = REPO_ROOT / "scripts" / "run-dev.sh"
RUN_DEV_PS1 = REPO_ROOT / "scripts" / "run-dev.ps1"
CHECK_BUILD_INFO = REPO_ROOT / "scripts" / "check_build_info.py"

SKIP_POSIX = "POSIX 行为夹具（/proc + 伪进程信号）在 Windows 上不运行"

FAKE_PROC = """\
import ctypes
import os
import signal
import sys
import time

name = sys.argv[1]
ready_path = sys.argv[2]
ignore_term = len(sys.argv) > 3 and sys.argv[3] == "ignore-term"

libc = ctypes.CDLL(None, use_errno=True)
PR_SET_NAME = 15
libc.prctl(PR_SET_NAME, ctypes.c_char_p(name.encode("utf-8")), 0, 0, 0)


def _stop(signum, frame):
    raise SystemExit(0)


signal.signal(signal.SIGINT, _stop)
if ignore_term:
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
else:
    signal.signal(signal.SIGTERM, _stop)

with open(ready_path, "w", encoding="utf-8") as handle:
    handle.write(str(os.getpid()))

while True:
    time.sleep(0.05)
"""


def _write_fake_bin(bin_dir: Path, log_path: Path, name: str, exit_code: int) -> None:
    """写一个只记录 argv 的假 pkill/pgrep（绝不执行真实按名杀进程）。"""
    tool = bin_dir / name
    tool.write_text(
        "#!/bin/sh\n"
        f"printf '%s' {shlex.quote(name)} >> {shlex.quote(str(log_path))}\n"
        "for arg in \"$@\"; do\n"
        f"  printf ' %s' \"$arg\" >> {shlex.quote(str(log_path))}\n"
        "done\n"
        f"printf '\\n' >> {shlex.quote(str(log_path))}\n"
        f"exit {exit_code}\n",
        encoding="utf-8",
    )
    tool.chmod(0o755)


def prepare_fake_project(
    root: Path, *, run_dev_text: str | None = None, fake_pkill: bool = True
) -> dict:
    """在 root/repo 下搭一个临时项目副本（fake 可执行文件/build/install + run-dev.sh）。"""
    repo = root / "repo"
    scripts = repo / "scripts"
    scripts.mkdir(parents=True, exist_ok=True)
    log = root / "events.log"
    log.write_text("", encoding="utf-8")

    fakebin = root / "fakebin"
    pkill_log = root / "pkill.log"
    pgrep_log = root / "pgrep.log"
    if fake_pkill:
        fakebin.mkdir(parents=True, exist_ok=True)
        pkill_log.write_text("", encoding="utf-8")
        pgrep_log.write_text("", encoding="utf-8")
        _write_fake_bin(fakebin, pkill_log, "pkill", 0)
        _write_fake_bin(fakebin, pgrep_log, "pgrep", 1)

    script_path = scripts / "run-dev.sh"
    if run_dev_text is None:
        script_path.write_text(RUN_DEV_SH.read_text(encoding="utf-8"), encoding="utf-8")
    else:
        script_path.write_text(run_dev_text, encoding="utf-8")
    script_path.chmod(0o755)

    shutil.copy2(CHECK_BUILD_INFO, scripts / "check_build_info.py")

    install_dir = repo / "install" / "linux" / "x86_64" / "Release"
    install_dir.mkdir(parents=True, exist_ok=True)
    exe = install_dir / "dztraderd"
    exe.write_text(
        "#!/bin/sh\n"
        f"printf 'dztraderd-exe args=%s home=%s\\n' \"$*\" \"${{DZTRADER_HOME:-}}\""
        f" >> {shlex.quote(str(log))}\n"
        "exit 0\n",
        encoding="utf-8",
    )
    exe.chmod(0o755)

    for name in ("build.sh", "install-artifacts.sh"):
        step = scripts / name
        step.write_text(
            "#!/bin/sh\n"
            f"printf '{name} args=%s home=%s\\n' \"$*\" \"${{DZTRADER_HOME:-}}\""
            f" >> {shlex.quote(str(log))}\n"
            "exit 0\n",
            encoding="utf-8",
        )
        step.chmod(0o755)

    return {
        "repo": repo,
        "script": script_path,
        "install_dir": install_dir,
        "exe": exe,
        "log": log,
        "target_home": str(repo / ".dztrader_dev"),
        "verify_home": str(repo / ".cache" / "verify_home"),
        "other_home": str(root / "other" / ".dztrader_dev"),
        "fakebin": str(fakebin) if fake_pkill else None,
        "pkill_log": pkill_log,
        "pgrep_log": pgrep_log,
    }


def run_run_dev(
    fixture: dict,
    args: list[str],
    *,
    home: str | None,
    timeout: int = 30,
    fake_pkill: bool = True,
    extra_env: dict[str, str] | None = None,
) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    env.pop("DZTRADER_HOME", None)
    if home is not None:
        env["DZTRADER_HOME"] = home
    if extra_env:
        env.update(extra_env)
    if fake_pkill and fixture.get("fakebin"):
        env["PATH"] = fixture["fakebin"] + os.pathsep + env.get("PATH", "")
    return subprocess.run(
        ["bash", str(fixture["script"]), *args],
        capture_output=True,
        text=True,
        env=env,
        cwd=str(fixture["repo"]),
        timeout=timeout,
    )


def event_lines(fixture: dict) -> list[str]:
    text = fixture["log"].read_text(encoding="utf-8")
    return [line for line in text.splitlines() if line.strip()]


def _log_lines(path: Path) -> list[str]:
    try:
        text = path.read_text(encoding="utf-8")
    except OSError:
        return []
    return [line for line in text.splitlines() if line.strip()]


def pkill_lines(fixture: dict) -> list[str]:
    return _log_lines(fixture["pkill_log"])


def pgrep_lines(fixture: dict) -> list[str]:
    return _log_lines(fixture["pgrep_log"])


class FakeProcessPool:
    """伪 dev 栈进程池：comm 由 prctl(PR_SET_NAME) 设置，SIGTERM 干净退出。"""

    def __init__(self, root: Path):
        self.root = root
        self.script = root / "fake_proc.py"
        self.script.write_text(FAKE_PROC, encoding="utf-8")
        self._procs: list[subprocess.Popen] = []
        self._seq = 0

    def spawn(
        self, name: str, home: str | None, *, ignore_term: bool = False
    ) -> subprocess.Popen:
        if os.name != "posix":
            raise unittest.SkipTest("伪进程夹具仅支持 POSIX")
        self._seq += 1
        ready = self.root / f"ready-{self._seq}-{name}"
        env = os.environ.copy()
        env.pop("DZTRADER_HOME", None)
        if home is not None:
            env["DZTRADER_HOME"] = home
        argv = [sys.executable, str(self.script), name, str(ready)]
        if ignore_term:
            argv.append("ignore-term")
        proc = subprocess.Popen(
            argv,
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
        )
        self._procs.append(proc)
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                raise AssertionError(f"fake process name={name} exited early rc={proc.returncode}")
            if ready.is_file():
                comm = Path(f"/proc/{proc.pid}/comm").read_text(
                    encoding="utf-8", errors="replace"
                ).strip()
                if comm == name:
                    return proc
                raise AssertionError(f"fake process comm={comm!r} != expected {name!r}")
            time.sleep(0.02)
        self.kill(proc)
        raise AssertionError(f"fake process name={name} did not become ready within 5s")

    def kill(self, proc: subprocess.Popen) -> None:
        if proc.poll() is None:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except OSError:
                pass
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            try:
                proc.kill()
            except OSError:
                pass
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass

    def cleanup(self) -> None:
        for proc in self._procs:
            self.kill(proc)


def _shell_function_body(text: str, name: str) -> str | None:
    match = re.search(rf"^{re.escape(name)}\(\) \{{\n(.*?)^\}}", text, re.MULTILINE | re.DOTALL)
    return match.group(1) if match else None


def _ps1_function_body(text: str, name: str) -> str | None:
    match = re.search(
        rf"^function {re.escape(name)} \{{\n(.*?)^\}}", text, re.MULTILINE | re.DOTALL
    )
    return match.group(1) if match else None


def _ps1_top_level_block(text: str, header_pattern: str) -> str | None:
    """取行首 header 到下一个行首 `}` 之间的块（本项目 ps1 顶层块闭合都在第 0 列）。"""
    match = re.search(header_pattern, text, re.MULTILINE)
    if not match:
        return None
    rest = text[match.end():]
    end = re.search(r"^\}", rest, re.MULTILINE)
    if not end:
        return None
    return text[match.start():match.end() + end.start()]


@unittest.skipIf(sys.platform == "win32", SKIP_POSIX)
class RunDevStopPosixTest(unittest.TestCase):
    def setUp(self) -> None:
        base = os.environ.get("DZ_RUN_DEV_TEST_TMPDIR") or None
        if base:
            Path(base).mkdir(parents=True, exist_ok=True)
        self._tmp = tempfile.TemporaryDirectory(prefix="dz_run_dev_stop_", dir=base)
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name).resolve()
        self.fixture = prepare_fake_project(self.root)
        self.pool = FakeProcessPool(self.root)
        self.addCleanup(self.pool.cleanup)
        self.target_home = self.fixture["target_home"]
        self.verify_home = self.fixture["verify_home"]
        self.other_home = self.fixture["other_home"]

    # --- 断言辅助（失败信息带 pid/输出，便于定位） ---
    def assertExitWithin(self, proc: subprocess.Popen, timeout: float = 5.0, label: str = "") -> None:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                return
            time.sleep(0.02)
        self.fail(f"进程未在 {timeout}s 内退出 | pid={proc.pid} label={label or '-'}")

    def assertAlive(self, proc: subprocess.Popen, label: str) -> None:
        self.assertIsNone(proc.poll(), f"{label} 应仍存活 | pid={proc.pid}")
        try:
            os.kill(proc.pid, 0)
        except OSError as exc:
            self.fail(f"os.kill({proc.pid}, 0) 失败（{label} 应存活）: {exc}")

    # --- AC1：默认 --stop 只停目标 home 的栈 ---
    def test_stop_scope_only_target_home_leaves_isolated_and_other_worktrees(self) -> None:
        target_master = self.pool.spawn("dztraderd", self.target_home)
        target_md = self.pool.spawn("dzmd_ctp", self.target_home)
        verify_master = self.pool.spawn("dztraderd", self.verify_home)
        verify_web = self.pool.spawn("dzweb", self.verify_home)
        other_web = self.pool.spawn("dzweb", self.other_home)

        result = run_run_dev(self.fixture, ["--stop"], home=self.target_home)
        out = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, out)

        self.assertExitWithin(target_master, label="目标 home dztraderd")
        self.assertExitWithin(target_md, label="目标 home dzmd_ctp")
        for label, proc, home in (
            ("隔离栈 dztraderd", verify_master, self.verify_home),
            ("隔离栈 dzweb", verify_web, self.verify_home),
            ("其它 worktree dzweb", other_web, self.other_home),
        ):
            self.assertAlive(proc, label)
            self.assertIn(f"pid={proc.pid}", out)
            self.assertIn(home, out)

        self.assertIn("停止目标 home 栈进程", out)
        self.assertIn("跳过其它 home 栈进程（不杀）", out)
        self.assertIn("已停止", out)
        self.assertIn("停栈汇总:", out)
        self.assertIn("target=2", out)
        self.assertIn("skipped_other_home=3 skipped_unknown=0 remaining=0", out)
        self.assertIn("pgrep -x dztraderd / pgrep -x dzweb", out)
        self.assertIn("PID namespace", out)

        events = event_lines(self.fixture)
        cleanup = [line for line in events if line.startswith("dztraderd-exe")]
        self.assertEqual(
            cleanup,
            [f"dztraderd-exe args=--cleanup-orphans home={self.target_home}"],
            f"cleanup-orphans 必须只在目标 home 下运行: {events}",
        )
        self.assertEqual(pkill_lines(self.fixture), [], "默认 --stop 不调用 pkill")
        self.assertEqual(pgrep_lines(self.fixture), [], "默认 --stop 不调用 pgrep")

    # --- AC2：--all 仅与 --stop 同用；--stop --all 是旧全局逃生口 ---
    def test_all_alone_is_rejected_without_killing_any_process(self) -> None:
        target = self.pool.spawn("dztraderd", self.target_home)
        result = run_run_dev(self.fixture, ["--all"], home=self.target_home)
        out = result.stdout + result.stderr
        self.assertEqual(result.returncode, 1, out)
        self.assertIn("--all 仅可与 --stop 同用", out)
        self.assertAlive(target, "单独 --all 不应停栈")
        self.assertEqual(event_lines(self.fixture), [], "单独 --all 不应调用 cleanup-orphans")

    def test_stop_all_is_global_escape_hatch(self) -> None:
        procs = [
            self.pool.spawn("dztraderd", self.target_home),
            self.pool.spawn("dzmd_ctp", self.target_home),
            self.pool.spawn("dztraderd", self.verify_home),
            self.pool.spawn("dzweb", self.verify_home),
            self.pool.spawn("dzweb", self.other_home),
        ]
        result = run_run_dev(self.fixture, ["--stop", "--all"], home=self.target_home)
        out = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, out)
        self.assertIn("警告", out)
        self.assertIn("全局停栈逃生口", out)
        self.assertIn("--stop --all", out)
        self.assertIn("已停止（全局 --all）", out)
        # 夹具用假 pkill（只记录 argv）：验证旧全局按名调用序列，且不真实杀进程。
        self.assertEqual(
            pkill_lines(self.fixture),
            [
                "pkill -x dztraderd",
                "pkill -x dzweb",
                "pkill -x dzmd_ctp",
                "pkill -x dztd_ctp",
                "pkill -x dzsysmon",
                "pkill -x stg_demo",
                "pkill -f /dzmd_[a-z0-9_]*$",
                "pkill -f /dztd_[a-z0-9_]*$",
                "pkill -f /stg_[a-z0-9_]*$",
            ],
            "--stop --all 必须保留旧按名全局 pkill 调用序列",
        )
        self.assertEqual(
            event_lines(self.fixture),
            [f"dztraderd-exe args=--cleanup-orphans home={self.target_home}"],
            "--stop --all 的 cleanup-orphans 仍以目标 home 运行",
        )
        for proc in procs:
            self.assertAlive(
                proc, "--stop --all 在假 pkill 夹具下不执行真实系统 pkill"
            )

    # --- AC1 边界：无法证明归属的候选不杀 ---
    def test_stop_skips_candidate_without_provable_home(self) -> None:
        unknown = self.pool.spawn("dztraderd", None)
        known = self.pool.spawn("dzweb", self.target_home)

        result = run_run_dev(self.fixture, ["--stop"], home=self.target_home)
        out = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, out)
        self.assertAlive(unknown, "缺 DZTRADER_HOME 的候选")
        self.assertExitWithin(known, label="目标 home dzweb")
        self.assertIn("无法证明归属", out)
        self.assertIn(f"pid={unknown.pid}", out)
        self.assertIn("skipped_unknown=1", out)

    def test_stop_normalizes_trailing_slash_in_target_home(self) -> None:
        proc = self.pool.spawn("dztraderd", self.target_home)
        result = run_run_dev(self.fixture, ["--stop"], home=self.target_home + "/")
        out = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, out)
        self.assertExitWithin(proc, label="env 带尾斜杠 vs 进程 home 无尾斜杠")
        self.assertNotIn("无法证明归属", out)

        proc2 = self.pool.spawn("dzweb", self.target_home + "/")
        result2 = run_run_dev(self.fixture, ["--stop"], home=self.target_home)
        out2 = result2.stdout + result2.stderr
        self.assertEqual(result2.returncode, 0, out2)
        self.assertExitWithin(proc2, label="进程 home 带尾斜杠 vs env 无尾斜杠")

    def test_stop_reports_residual_when_process_ignores_sigterm(self) -> None:
        stubborn = self.pool.spawn("dztraderd", self.target_home, ignore_term=True)
        result = run_run_dev(
            self.fixture,
            ["--stop"],
            home=self.target_home,
            extra_env={"DZ_RUN_DEV_STOP_WAIT_SEC": "1"},
        )
        out = result.stdout + result.stderr
        self.assertEqual(result.returncode, 1, out)
        self.assertAlive(stubborn, "忽略 SIGTERM 的目标进程应仍存活")
        self.assertIn("remaining=1", out)
        self.assertIn("warning:", out)
        self.assertIn("未停干净", out)
        self.assertNotIn("已停止", out, "有残留时不得打印「已停止」")
        self.assertEqual(pkill_lines(self.fixture), [], "残留路径也不得调用 pkill")

    # --- AC3：默认构建路径按 home 过滤 ---
    def test_build_precheck_stops_only_target_and_keeps_other_stacks(self) -> None:
        target_master = self.pool.spawn("dztraderd", self.target_home)
        target_web = self.pool.spawn("dzweb", self.target_home)
        verify_master = self.pool.spawn("dztraderd", self.verify_home)
        other_web = self.pool.spawn("dzweb", self.other_home)

        result = run_run_dev(self.fixture, [], home=self.target_home)
        out = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, out)

        self.assertExitWithin(target_master, label="构建预检目标 master")
        self.assertExitWithin(target_web, label="构建预检目标 dzweb")
        self.assertAlive(verify_master, "隔离栈 master（构建预检）")
        self.assertAlive(other_web, "其它 worktree dzweb（构建预检）")

        self.assertIn("检测到目标 home 的 master 正在运行", out)
        self.assertIn("只停目标栈再重建", out)
        self.assertIn("其它 home/worktree 的 master（不停他栈，继续构建）", out)
        self.assertIn(f"pid={verify_master.pid}", out)

        events = event_lines(self.fixture)
        cleanup = f"dztraderd-exe args=--cleanup-orphans home={self.target_home}"
        build = f"build.sh args= home={self.target_home}"
        install = f"install-artifacts.sh args= home={self.target_home}"
        start = f"dztraderd-exe args= home={self.target_home}"
        for line in (cleanup, build, install, start):
            self.assertIn(line, events)
        self.assertLess(events.index(cleanup), events.index(build), events)
        self.assertLess(events.index(build), events.index(install), events)
        self.assertLess(events.index(install), events.index(start), events)
        self.assertEqual(pkill_lines(self.fixture), [], "构建预检不调用 pkill")

    def test_build_precheck_other_stack_only_continues_build(self) -> None:
        verify_master = self.pool.spawn("dztraderd", self.verify_home)
        other_web = self.pool.spawn("dzweb", self.other_home)

        result = run_run_dev(self.fixture, [], home=self.target_home)
        out = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, out)

        self.assertAlive(verify_master, "隔离栈 master（仅他栈）")
        self.assertAlive(other_web, "其它 worktree dzweb（仅他栈）")
        self.assertIn("其它 home/worktree 的 master（不停他栈，继续构建）", out)

        events = event_lines(self.fixture)
        self.assertEqual(
            events,
            [
                f"build.sh args= home={self.target_home}",
                f"install-artifacts.sh args= home={self.target_home}",
                f"dztraderd-exe args= home={self.target_home}",
            ],
            "仅他栈存在时不停栈（不调 cleanup-orphans），build/install/启动照常",
        )
        self.assertFalse(any("--cleanup-orphans" in line for line in events), events)

    def test_build_precheck_unknown_master_is_skipped(self) -> None:
        unknown = self.pool.spawn("dztraderd", None)

        result = run_run_dev(self.fixture, [], home=self.target_home)
        out = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, out)

        self.assertAlive(unknown, "无法证明归属的 master（构建预检）")
        self.assertIn("无法证明归属的 master（不停，继续构建）", out)
        self.assertIn(f"pid={unknown.pid}", out)
        events = event_lines(self.fixture)
        self.assertIn(f"build.sh args= home={self.target_home}", events)
        self.assertIn(f"install-artifacts.sh args= home={self.target_home}", events)
        self.assertFalse(any("--cleanup-orphans" in line for line in events), events)

    def test_build_without_stacks_succeeds(self) -> None:
        result = run_run_dev(self.fixture, [], home=self.target_home)
        out = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, out)
        self.assertIn("启动 master", out)
        self.assertEqual(
            event_lines(self.fixture),
            [
                f"build.sh args= home={self.target_home}",
                f"install-artifacts.sh args= home={self.target_home}",
                f"dztraderd-exe args= home={self.target_home}",
            ],
        )

    def test_build_aborts_when_target_stack_residual(self) -> None:
        stubborn = self.pool.spawn("dztraderd", self.target_home, ignore_term=True)
        result = run_run_dev(
            self.fixture,
            [],
            home=self.target_home,
            extra_env={"DZ_RUN_DEV_STOP_WAIT_SEC": "1"},
        )
        out = result.stdout + result.stderr
        self.assertEqual(result.returncode, 1, out)
        self.assertAlive(stubborn, "忽略 SIGTERM 的目标 master 应仍存活")
        self.assertIn("remaining=1", out)
        self.assertIn("中止构建", out)
        self.assertNotIn("已停止", out)
        events = event_lines(self.fixture)
        self.assertFalse(any(line.startswith("build.sh") for line in events), events)
        self.assertFalse(any(line.startswith("install-artifacts.sh") for line in events), events)
        self.assertNotIn(f"dztraderd-exe args= home={self.target_home}", events)

    def test_help_documents_scope_and_all_escape_hatch(self) -> None:
        result = run_run_dev(self.fixture, ["--help"], home=self.target_home)
        out = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, out)
        for needle in (
            "--stop",
            "--all",
            "仅与 --stop 同用",
            "DZTRADER_HOME",
            "pgrep -x dztraderd",
            "PID namespace",
        ):
            self.assertIn(needle, out)


class RunDevShStaticTest(unittest.TestCase):
    """run-dev.sh 的静态结构锁（双平台可跑，Windows 上也能验证实现形态）。"""

    def setUp(self) -> None:
        self.text = RUN_DEV_SH.read_text(encoding="utf-8")

    def test_default_stop_function_uses_home_evidence_not_pkill(self) -> None:
        body = _shell_function_body(self.text, "stop_target_home")
        self.assertIsNotNone(body, "run-dev.sh 缺 stop_target_home 函数")
        assert body is not None
        self.assertIn('classify_pid "$pid" stack', body)
        self.assertIn("kill -TERM", body)
        self.assertIn("--cleanup-orphans", body)
        self.assertIn("pgrep -x dztraderd", body)
        self.assertIn("PID namespace", body)
        self.assertNotIn("kill -KILL", body)
        self.assertNotIn("kill -9", body)
        self.assertIsNone(
            re.search(r"(?m)^\s*pkill\b", body), "默认 stop 函数不得按名 pkill（仅 --all 逃生口）"
        )

    def test_home_ownership_reads_proc_environ_dz_home(self) -> None:
        body = _shell_function_body(self.text, "proc_home")
        self.assertIsNotNone(body, "run-dev.sh 缺 proc_home 函数")
        assert body is not None
        self.assertIn("/proc/$pid/environ", body)
        self.assertIn("DZTRADER_HOME=*", body)
        self.assertIn("is_stack_process_name", self.text)
        self.assertIn("is_master_process_name", self.text)
        # 同形 helper 收敛（#1152 审查 #3）：只保留按 mode 取名的单一入口。
        self.assertIn("proc_candidate_name", self.text)
        self.assertIn("classify_pid", self.text)
        self.assertNotIn("proc_stack_name", self.text)
        self.assertNotIn("proc_master_name", self.text)
        self.assertNotIn("classify_stack_pid", self.text)
        self.assertNotIn("classify_master_pid", self.text)
        self.assertIn("dzmd_*|dztd_*|stg_*", self.text)

    def test_all_flag_guarded_and_legacy_pkill_only_in_all_branch(self) -> None:
        guard = re.search(
            r'if \[ "\$STOP_ALL" -eq 1 \] && \[ "\$STOP" -eq 0 \]; then\n(.*?)\nfi',
            self.text,
            re.DOTALL,
        )
        self.assertIsNotNone(guard, "缺 --all 仅与 --stop 同用的守卫")
        assert guard is not None
        self.assertIn("exit 1", guard.group(1))

        pkill_lines = re.findall(r"(?m)^\s*pkill\b.*$", self.text)
        self.assertTrue(pkill_lines, "旧全局 pkill 行为应保留在 --stop --all 分支")
        all_marker = self.text.index('if [ "$STOP_ALL" -eq 1 ]; then')
        stop_tail = self.text.index("    stop_rc=0\n    stop_target_home || stop_rc=$?\n")
        for line in pkill_lines:
            pos = self.text.index(line)
            self.assertGreater(pos, all_marker, f"pkill 出现在 --stop --all 分支之外: {line}")
            self.assertLess(pos, stop_tail, f"pkill 出现在 --stop --all 分支之外: {line}")

    def test_build_precheck_classifies_master_by_home_not_global_pgrep(self) -> None:
        self.assertNotIn("pgrep -x 'dztraderd'", self.text)
        self.assertIn('classify_pid "$pid" master', self.text)
        self.assertIn("其它 home/worktree 的 master（不停他栈，继续构建）", self.text)
        self.assertIn("无法证明归属的 master（不停，继续构建）", self.text)
        self.assertIn("只停目标栈再重建", self.text)
        self.assertIn("中止构建", self.text)

    def test_stop_wait_budget_and_residual_semantics(self) -> None:
        self.assertIn("DZ_RUN_DEV_STOP_WAIT_SEC", self.text)
        self.assertIn("wait_sec=12", self.text)
        body = _shell_function_body(self.text, "stop_target_home")
        self.assertIsNotNone(body)
        assert body is not None
        residual = re.search(
            r'if \[ "\$remaining" -gt 0 \]; then\n(.*?)\n    fi', body, re.DOTALL
        )
        self.assertIsNotNone(residual, "缺 remaining>0 的残留分支")
        assert residual is not None
        self.assertIn("warning:", residual.group(1))
        self.assertIn("remaining=$remaining", residual.group(1))
        self.assertIn("return 1", residual.group(1))
        self.assertNotIn("已停止", residual.group(1))
        tail = body[residual.end():]
        self.assertIn('echo "已停止"', tail)
        self.assertIn("return 0", tail)
        self.assertIn("stop_target_home || stop_rc=$?", self.text)
        self.assertIn('exit "$stop_rc"', self.text)
        self.assertIn("中止构建", self.text)

    def test_cleanup_orphans_comment_matches_children_table_semantics(self) -> None:
        self.assertNotIn("只读", self.text)
        self.assertIn("清空 children 表", self.text)

    def test_check_build_identity_wiring_preserved(self) -> None:
        self.assertIn("check_build_info.py", self.text)
        self.assertIn("BUILD_INFO", self.text)
        self.assertRegex(self.text, r"(?m)^check_build_identity$")


class RunDevPs1StaticTest(unittest.TestCase):
    """run-dev.ps1 静态断言（本机无 pwsh，不伪造执行）。"""

    def setUp(self) -> None:
        self.text = RUN_DEV_PS1.read_text(encoding="utf-8")

    def test_all_switch_declared_and_guarded_to_stop_only(self) -> None:
        param_block = re.search(r"param\(\n(.*?)\n\)", self.text, re.DOTALL)
        self.assertIsNotNone(param_block, "run-dev.ps1 缺 param 块")
        assert param_block is not None
        self.assertRegex(param_block.group(1), r"\[switch\]\$All\b")
        self.assertRegex(param_block.group(1), r"\[switch\]\$Stop\b")

        guard = _ps1_top_level_block(self.text, r"^if \(\$All -and -not \$Stop\) \{")
        self.assertIsNotNone(guard, "缺 -All 仅与 -Stop 同用的守卫")
        assert guard is not None
        self.assertIn("exit 1", guard)

    def test_default_stop_uses_cim_commandline_proof_not_global_name_kill(self) -> None:
        body = _ps1_function_body(self.text, "Stop-DzTargetStack")
        self.assertIsNotNone(body, "run-dev.ps1 缺 Stop-DzTargetStack 函数")
        assert body is not None
        for token in (
            "Get-DzMasterProcesses",
            "Get-DzMasterOwnership",
            "Stop-Process -Id",
            "--cleanup-orphans",
        ):
            self.assertIn(token, body)
        self.assertNotIn('Get-Process -Name "dztraderd"', body)
        self.assertIn("Win32_Process", self.text)
        self.assertIn("CommandLine", self.text)
        self.assertIn("OrdinalIgnoreCase", self.text)
        self.assertIn("[System.IO.Path]::GetFullPath", self.text)

        stop_branch = _ps1_top_level_block(self.text, r"^if \(\$Stop\) \{")
        self.assertIsNotNone(stop_branch, "缺默认 -Stop 分支")
        assert stop_branch is not None
        self.assertIn("Stop-DzTargetStack -TargetConfigPath $master_config", stop_branch)
        self.assertIn("exit 0", stop_branch)
        self.assertNotIn('Get-Process -Name "dztraderd"', stop_branch)

    def test_global_kill_pattern_only_inside_all_branch(self) -> None:
        pattern = 'Get-Process -Name "dztraderd"'
        self.assertEqual(self.text.count(pattern), 1, "裸按名全局杀只允许出现在 -Stop -All 分支")
        all_branch = _ps1_top_level_block(self.text, r"^if \(\$Stop -and \$All\) \{")
        self.assertIsNotNone(all_branch, "缺 -Stop -All 分支")
        assert all_branch is not None
        self.assertIn(pattern, all_branch)
        self.assertIn("Stop-Process -Force", all_branch)
        self.assertIn("警告", all_branch)
        self.assertIn("--cleanup-orphans", all_branch)
        self.assertIn("exit 0", all_branch)

    def test_launch_passes_explicit_master_config_path(self) -> None:
        self.assertRegex(
            self.text,
            r'\$master_config = \[System\.IO\.Path\]::GetFullPath\(\(Join-Path \$env:DZTRADER_HOME "configs\\dztraderd\.json"\)\)',
        )
        launches = re.findall(r"(?m)^\s*&\s*\$master_exe\s+\$master_config\s*$", self.text)
        self.assertEqual(
            len(launches), 1, "启动 master 必须显式传 $master_config（argv[1] 归属证明）"
        )

    def test_help_documents_scope_cim_and_all_flag(self) -> None:
        help_block = re.search(r"^<#\n(.*?)\n#>", self.text, re.DOTALL | re.MULTILINE)
        self.assertIsNotNone(help_block, "run-dev.ps1 缺 comment-based help")
        assert help_block is not None
        help_text = help_block.group(1)
        for needle in (
            "-Stop",
            "-All",
            "仅与 -Stop 同用",
            "DZTRADER_HOME",
            "Win32_Process.CommandLine",
            "无法证明归属",
            "只停",
            "Get-Process -Name dztraderd",
        ):
            self.assertIn(needle, help_text)

    def test_build_precheck_uses_same_classification_and_keeps_build_pipeline(self) -> None:
        block = _ps1_top_level_block(self.text, r"^if \(-not \$NoBuild\) \{")
        self.assertIsNotNone(block, "缺默认构建块")
        assert block is not None
        for token in (
            "Get-DzMasterProcesses",
            "Get-DzMasterOwnership",
            "Stop-DzTargetStack -TargetConfigPath $master_config",
            "其它 home/worktree 的 master（不停他栈，继续构建）",
            "无法证明归属的 master（不停，继续构建）",
            '& "$PSScriptRoot\\build.ps1" -Config $Config',
            "& cmake --install $build_dir",
        ):
            self.assertIn(token, block)
        self.assertNotIn('Get-Process -Name "dztraderd"', block)

    def test_stop_process_only_in_target_branch(self) -> None:
        body = _ps1_function_body(self.text, "Stop-DzTargetStack")
        self.assertIsNotNone(body)
        assert body is not None
        self.assertEqual(
            body.count("Stop-Process"), 1, "Stop-Process 只允许出现在 target 归属分支"
        )
        target_start = body.index("if ($owner.Kind -eq 'target') {")
        other_marker = body.index("} elseif ($owner.Kind -eq 'other') {")
        else_marker = body.index("} else {", other_marker)
        target_block = body[target_start:other_marker]
        other_block = body[other_marker:else_marker]
        unknown_block = body[else_marker + len("} else {"):]
        unknown_block = unknown_block[: unknown_block.index("}")]
        self.assertIn("Stop-Process -Id $proc.ProcessId -Force", target_block)
        self.assertNotIn("Stop-Process", other_block)
        self.assertNotIn("Stop-Process", unknown_block)

    def test_residual_failure_returns_false_and_exits_nonzero(self) -> None:
        body = _ps1_function_body(self.text, "Stop-DzTargetStack")
        self.assertIsNotNone(body)
        assert body is not None
        residual = re.search(
            r"if \(\$stillAlive\.Count -gt 0\) \{\n(.*?)\n    \}", body, re.DOTALL
        )
        self.assertIsNotNone(residual, "缺 stillAlive>0 的残留分支")
        assert residual is not None
        self.assertIn("warning:", residual.group(1))
        self.assertIn("remaining=", residual.group(1))
        self.assertIn("return $false", residual.group(1))
        self.assertNotIn("已停止", residual.group(1))
        tail = body[residual.end():]
        self.assertIn("已停止", tail)
        self.assertIn("return $true", tail)

        stop_branch = _ps1_top_level_block(self.text, r"^if \(\$Stop\) \{")
        self.assertIsNotNone(stop_branch, "缺默认 -Stop 分支")
        assert stop_branch is not None
        self.assertIn(
            "if (-not (Stop-DzTargetStack -TargetConfigPath $master_config)) {", stop_branch
        )
        self.assertIn("exit 1", stop_branch)
        self.assertIn("exit 0", stop_branch)

    def test_build_precheck_aborts_when_target_stop_fails(self) -> None:
        block = _ps1_top_level_block(self.text, r"^if \(-not \$NoBuild\) \{")
        self.assertIsNotNone(block)
        assert block is not None
        fail = re.search(
            r"if \(-not \(Stop-DzTargetStack -TargetConfigPath \$master_config\)\) \{\n(.*?)\n        \}",
            block,
            re.DOTALL,
        )
        self.assertIsNotNone(fail, "构建预检缺停栈失败即中止的分支")
        assert fail is not None
        self.assertIn("exit 1", fail.group(1))
        self.assertIn("中止构建", fail.group(1))
        self.assertLess(
            block.index("if (-not (Stop-DzTargetStack"),
            block.index('& "$PSScriptRoot\\build.ps1" -Config $Config'),
        )

    def test_cleanup_orphans_comment_matches_children_table_semantics(self) -> None:
        self.assertNotIn("只读", self.text)
        self.assertIn("清空 children 表", self.text)

    def test_cim_unavailable_is_conservative(self) -> None:
        listing = _ps1_function_body(self.text, "Get-DzMasterProcesses")
        self.assertIsNotNone(listing, "缺 Get-DzMasterProcesses 函数")
        assert listing is not None
        self.assertIn("Win32_Process", listing)
        self.assertIn("catch {", listing)
        self.assertIn("$result.Available = $false", listing)

        stop_body = _ps1_function_body(self.text, "Stop-DzTargetStack")
        self.assertIsNotNone(stop_body)
        assert stop_body is not None
        unavailable = re.search(
            r"if \(-not \$listing\.Available\) \{\n(.*?)\n    \} else \{",
            stop_body,
            re.DOTALL,
        )
        self.assertIsNotNone(unavailable, "缺 CIM 不可用的保守分支")
        assert unavailable is not None
        self.assertIn("不杀任何进程", unavailable.group(1))
        self.assertNotIn("Stop-Process", unavailable.group(1))

    def test_build_identity_wiring_preserved(self) -> None:
        self.assertIn("function Test-DzBuildIdentity", self.text)
        self.assertRegex(self.text, r"(?m)^Test-DzBuildIdentity\s*$")
        self.assertIn("$global:LASTEXITCODE = 0", self.text)
        self.assertIn("check_build_info.py", self.text)
        self.assertIn("BUILD_INFO", self.text)


if __name__ == "__main__":
    unittest.main(verbosity=2)
