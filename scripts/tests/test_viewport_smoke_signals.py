#!/usr/bin/env python3
"""test_viewport_smoke_signals.py — viewport-smoke 信号清理回归（#1155）

为什么需要：
  `apps/webui/frontend/scripts/viewport-smoke.mjs` 把 headless Chrome 的临时目录树
  （`os.tmpdir()/dz-viewport-smoke-<pid>`，含 `profile/` 的 localStorage `jwt_token`）
  交给 `cleanupChrome()` 回收；旧实现只在 fail() / finally / main().catch 调用，没有
  SIGINT / SIGTERM / SIGHUP 处理器，信号终止会把含 token 的 profile 留在 /tmp。
  这里用「假 Chrome」夹具（一个记录 PID 后休眠的脚本，不依赖真实浏览器/栈）让脚本
  走到 `launchChrome()` 启动子进程，再发信号，断言：
    - 退出码 = 128+signum（非零）
    - 临时目录树（含 profile）被删除
    - 假 Chrome 进程被清理（无残留子进程）
  同时静态断言 `--help` 写明了 `--keep-open` 的临时目录残留与手工删除。

跑法：
    python3 -m unittest scripts/tests/test_viewport_smoke_signals.py -v
    python3 scripts/tests/test_viewport_smoke_signals.py

退出码：0=通过，1=有失败。非 POSIX 或缺少 Node >= 22 时 skip（不伪造绿）。

夹具隔离：只在本用例的临时目录（系统临时目录）下写脚本/健康检查服务/PID 文件；
  健康检查服务只监听 127.0.0.1 随机端口，不碰真实 dev 栈或浏览器。
"""

from __future__ import annotations

import os
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "apps" / "webui" / "frontend" / "scripts" / "viewport-smoke.mjs"

# 与 viewport-smoke.mjs 的 SIGNAL_EXIT_CODES 同口径（POSIX 128+signum）。
# Windows 的 Python signal 模块没有 SIGHUP，不能在模块导入期无条件取 signal.SIGHUP
# （否则 Windows 上 unittest discover 会在 import 阶段 AttributeError，skip 守卫来不及生效）。
SIGHUP = getattr(signal, "SIGHUP", None)
EXPECTED_EXIT = {
    signal.SIGINT: 130,
    signal.SIGTERM: 143,
}
if SIGHUP is not None:
    EXPECTED_EXIT[SIGHUP] = 129

POSIX_ONLY = sys.platform != "win32"


def _node_binary() -> str | None:
    node = shutil.which("node")
    if not node:
        return None
    try:
        out = subprocess.run(
            [node, "--version"], capture_output=True, text=True, timeout=10, check=False
        ).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return None
    if not out.startswith("v") or not out[1:].split(".")[0].isdigit():
        return None
    if int(out[1:].split(".")[0]) < 22:
        return None
    return node


NODE = _node_binary()
SKIP_REASON = None
if not POSIX_ONLY:
    SKIP_REASON = "POSIX 信号/假 Chrome 夹具在 Windows 上不运行"
elif NODE is None:
    SKIP_REASON = "需要 node >= 22（viewport-smoke 无第三方依赖，只用内置 WebSocket/fetch）"


class _HealthHandler(BaseHTTPRequestHandler):
    """只服务 /health（前置探测）；其它路径返回最小 HTML（本用例在扫描前就发信号）。"""

    def do_GET(self) -> None:  # noqa: N802 (http.server 约定)
        if self.path == "/health":
            body = b"ok"
            ctype = "text/plain"
        else:
            body = b"<!doctype html><html><body>ok</body></html>"
            ctype = "text/html; charset=utf-8"
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, fmt: str, *args) -> None:  # 静默 selftest 输出
        return


def _pid_alive(pid: int) -> bool:
    """进程仍存活（Linux 上僵尸进程不算存活——已退出等待回收，不是残留运行）。"""
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    try:
        stat = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8")
    except OSError:
        return True
    fields = stat.rsplit(")", 1)[-1].split()
    return not fields or fields[0] != "Z"


@unittest.skipIf(SKIP_REASON is not None, SKIP_REASON or "")
class ViewportSmokeSignalTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmpdir = tempfile.mkdtemp(prefix="dz-vs-")
        self.addCleanup(shutil.rmtree, self.tmpdir, True)
        self.server: ThreadingHTTPServer | None = None
        self.thread: threading.Thread | None = None
        self.addCleanup(self._stop_server)
        self.fake_chrome = Path(self.tmpdir) / "fake-chrome"
        # 假 Chrome 自己还会派生一个持续写 profile 的子进程（模拟真实 Chrome 的
        # zygote/renderer：只杀主进程时它们会在 rmSync 后回写目录）。整组 SIGKILL
        # 才会同时终止两者，清理才不会被回写竞态破坏。
        self.fake_chrome.write_text(
            "#!/bin/sh\n"
            'printf \'%s\\n\' "$$" > "$DZ_FAKE_CHROME_PIDFILE"\n'
            'profile=""\n'
            'for arg in "$@"; do\n'
            '  case "$arg" in\n'
            '    --user-data-dir=*) profile="${arg#--user-data-dir=}" ;;\n'
            '  esac\n'
            'done\n'
            "(\n"
            "  while true; do\n"
            '    printf tick > "$profile/child-writer" 2>/dev/null || true\n'
            "    sleep 0.02\n"
            "  done\n"
            ") &\n"
            'printf \'%s\\n\' "$!" > "$DZ_FAKE_CHROME_CHILD_PIDFILE"\n'
            "wait\n",
            encoding="utf-8",
        )
        self.fake_chrome.chmod(0o755)

    def _start_server(self) -> str:
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), _HealthHandler)
        self.server.daemon_threads = True
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        host, port = self.server.server_address[:2]
        return f"http://{host}:{port}"

    def _stop_server(self) -> None:
        if self.server is not None:
            self.server.shutdown()
            self.server.server_close()
            self.server = None
        if self.thread is not None:
            self.thread.join(timeout=5)
            self.thread = None

    def _run_until_signal(self, sig: signal.Signals) -> dict:
        base = self._start_server()
        pidfile = Path(self.tmpdir) / f"chrome-{sig.name}.pid"
        child_pidfile = Path(self.tmpdir) / f"chrome-{sig.name}.child.pid"
        env = os.environ.copy()
        env["DZ_FAKE_CHROME_PIDFILE"] = str(pidfile)
        env["DZ_FAKE_CHROME_CHILD_PIDFILE"] = str(child_pidfile)
        env["TMPDIR"] = self.tmpdir
        env.pop("CHROME_PATH", None)
        proc = subprocess.Popen(
            [
                NODE,
                str(SCRIPT),
                "--base",
                base,
                "--token",
                "t",
                "--routes",
                "/",
                "--chrome",
                str(self.fake_chrome),
                "--viewport",
                "mobile390",
                "--themes",
                "light",
            ],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        self.addCleanup(self._kill_proc, proc)
        self.addCleanup(self._kill_pidfile, pidfile)
        self.addCleanup(self._kill_pidfile, child_pidfile)

        deadline = time.monotonic() + 15
        while time.monotonic() < deadline and not (pidfile.exists() and child_pidfile.exists()):
            if proc.poll() is not None:
                out, err = proc.communicate(timeout=5)
                self.fail(
                    f"viewport-smoke 在启动假 Chrome 前就退出（rc={proc.returncode}）\n"
                    f"stdout:\n{out}\nstderr:\n{err}"
                )
            time.sleep(0.05)
        self.assertTrue(pidfile.exists(), "假 Chrome 未在 15s 内启动（viewport-smoke 未走到 launchChrome？）")
        fake_pid = int(pidfile.read_text(encoding="utf-8").strip())
        self.addCleanup(self._kill_pid, fake_pid)
        self.assertTrue(child_pidfile.exists(), "假 Chrome 的写 profile 子进程未启动")
        child_pid = int(child_pidfile.read_text(encoding="utf-8").strip())
        self.addCleanup(self._kill_pid, child_pid)
        temp_root = Path(self.tmpdir) / f"dz-viewport-smoke-{proc.pid}"
        self.assertTrue(temp_root.is_dir(), f"信号前临时目录树不存在: {temp_root}")
        self.assertTrue((temp_root / "profile").is_dir(), "信号前 profile 目录不存在")
        self.assertTrue(_pid_alive(fake_pid), "信号前假 Chrome 进程应存活")
        self.assertTrue(_pid_alive(child_pid), "信号前假 Chrome 子进程应存活")

        proc.send_signal(sig)
        out, err = proc.communicate(timeout=15)
        return {
            "rc": proc.returncode,
            "out": out,
            "err": err,
            "temp_root": temp_root,
            "fake_pid": fake_pid,
            "child_pid": child_pid,
        }

    @staticmethod
    def _kill_proc(proc: subprocess.Popen) -> None:
        if proc.poll() is None:
            try:
                proc.kill()
            except OSError:
                pass
            try:
                proc.wait(timeout=5)
            except subprocess.SubprocessError:
                pass

    @staticmethod
    def _kill_pidfile(pidfile: Path) -> None:
        try:
            pid = int(pidfile.read_text(encoding="utf-8").strip())
        except (OSError, ValueError):
            return
        ViewportSmokeSignalTest._kill_pid(pid)

    @staticmethod
    def _kill_pid(pid: int) -> None:
        if _pid_alive(pid):
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass

    def _assert_signal_cleanup(self, sig: signal.Signals) -> None:
        result = self._run_until_signal(sig)
        self.assertEqual(
            result["rc"],
            EXPECTED_EXIT[sig],
            f"{sig.name} 退出码应为 128+signum（非零），stderr={result['err']!r}",
        )
        self.assertIn(f"收到 {sig.name}", result["err"])
        self.assertFalse(
            result["temp_root"].exists(),
            f"{sig.name} 后临时目录树仍存在（含 profile/jwt_token）: {result['temp_root']}",
        )
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and (
            _pid_alive(result["fake_pid"]) or _pid_alive(result["child_pid"])
        ):
            time.sleep(0.05)
        self.assertFalse(
            _pid_alive(result["fake_pid"]), f"{sig.name} 后假 Chrome 主进程仍存活（pid={result['fake_pid']}）"
        )
        self.assertFalse(
            _pid_alive(result["child_pid"]),
            f"{sig.name} 后假 Chrome 子进程仍存活（pid={result['child_pid']}，进程组未被整组终止？）",
        )

    def test_sigterm_cleans_temp_tree_and_chrome(self) -> None:
        self._assert_signal_cleanup(signal.SIGTERM)

    def test_sigint_cleans_temp_tree_and_chrome(self) -> None:
        self._assert_signal_cleanup(signal.SIGINT)

    @unittest.skipIf(SIGHUP is None, "当前平台没有 SIGHUP")
    def test_sighup_cleans_temp_tree_and_chrome(self) -> None:
        assert SIGHUP is not None
        self._assert_signal_cleanup(SIGHUP)

    def test_help_documents_keep_open_residue(self) -> None:
        proc = subprocess.run(
            [NODE, str(SCRIPT), "--help"], capture_output=True, text=True, timeout=20, check=False
        )
        self.assertEqual(proc.returncode, 0, f"--help 应退出 0，stderr={proc.stderr!r}")
        self.assertIn("--keep-open", proc.stdout)
        self.assertIn("dz-viewport-smoke-<pid>", proc.stdout)
        self.assertIn("手工删", proc.stdout)
        self.assertIn("SIGINT/SIGTERM/SIGHUP", proc.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
