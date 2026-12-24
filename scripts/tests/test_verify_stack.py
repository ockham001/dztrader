"""Offline unit/lifecycle tests for scripts/verify_stack.py (#1135).

Every test uses a throwaway temporary root (fake build tree, fake .dztrader_dev)
and never touches the real repository .cache, port 8080 or any real credential.
"""

from __future__ import annotations

import contextlib
import hashlib
import importlib.util
import io
import json
import os
import signal
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import urllib.request
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
MODULE_PATH = REPO_ROOT / "scripts" / "verify_stack.py"
TEST_PASSWORD = "VerifyTest#2026"
TEST_PORT = 8097

USER_TABLE_SQL = """
CREATE TABLE users (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    username TEXT NOT NULL UNIQUE,
    password_hash TEXT NOT NULL,
    role TEXT NOT NULL DEFAULT 'admin',
    status TEXT NOT NULL DEFAULT 'offline',
    locked_until INTEGER,
    failed_login_count INTEGER DEFAULT 0,
    token_version INTEGER NOT NULL DEFAULT 0,
    must_change_password INTEGER NOT NULL DEFAULT 0
)
"""

FAKE_DZTRADERD = """\
#!{python}
import http.server
import json
import os
import signal

home = os.environ["DZTRADER_HOME"]
with open(os.path.join(home, "configs", "webui.json"), encoding="utf-8") as handle:
    cfg = json.load(handle)
port = int(cfg["server"]["port"])


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == "/health":
            body = b'{{"status":"ok"}}'
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        else:
            self.send_response(404)
            self.end_headers()

    def log_message(self, fmt, *args):
        pass


server = http.server.HTTPServer(("127.0.0.1", port), Handler)


def handle_stop(signum, frame):
    raise SystemExit(0)


signal.signal(signal.SIGTERM, handle_stop)
signal.signal(signal.SIGINT, handle_stop)
print("fake dztraderd listening", port, flush=True)
server.serve_forever()
"""


def load_verify_stack():
    spec = importlib.util.spec_from_file_location("verify_stack_under_test", MODULE_PATH)
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


def write_executable(path, content):
    path.write_text(content, encoding="utf-8")
    path.chmod(0o755)


def build_fake_tree(root, python=sys.executable):
    """Create fake build/ and .dztrader_dev/ trees under root; return the build dir."""
    root = Path(root)
    build = root / "build" / "linux" / "x86_64" / "Release"
    (build / "web" / "assets").mkdir(parents=True)

    for name in ("dztraderd", "dzweb", "dzmd_ctp", "dztd_ctp", "dzsysmon", "dz_live_cli"):
        if name == "dztraderd":
            write_executable(build / name, FAKE_DZTRADERD.format(python=python))
        else:
            write_executable(build / name, "#!/bin/sh\nexit 0\n")
    (build / "libdztrader.so.0.1.0").write_bytes(b"fake-libdztrader")
    (build / "thostmduserapi_se.so").write_bytes(b"fake-thost")

    index = build / "web" / "index.html"
    index.write_text("<html>verify stack</html>", encoding="utf-8")
    current = build / "web" / "assets" / "current.js"
    current.write_text("console.log('current');\n", encoding="utf-8")
    stale = build / "web" / "assets" / "stale-old.js"
    stale.write_text("console.log('stale');\n", encoding="utf-8")
    now = time.time()
    os.utime(current, (now, now))
    os.utime(index, (now, now))
    os.utime(stale, (now - 3600, now - 3600))

    dev = root / ".dztrader_dev"
    configs = dev / "configs"
    db = dev / "db"
    configs.mkdir(parents=True)
    db.mkdir(parents=True)

    (configs / "dztraderd.json").write_text(
        json.dumps(
            {
                "log": {"level": "info"},
                "md": {"dzmd_ctp": {"args": []}},
                "td": {"dztd_ctp": {"args": []}, "dztd_ctp_tts": {"args": []}},
                "internal": {"dzsysmon": {"args": []}},
                "webui": {"args": []},
                "strategy": {"old": {"args": []}},
            }
        ),
        encoding="utf-8",
    )
    (configs / "webui.json").write_text(
        json.dumps(
            {
                "admin": {"username": "admin"},
                "auth": {"token_ttl_sec": 3600},
                "server": {"listen": "0.0.0.0", "port": 8080},
            }
        ),
        encoding="utf-8",
    )
    (configs / "dztd_ctp.json").write_text(
        json.dumps(
            {
                "auto_login": {
                    "enabled": True,
                    "schedules": [{"start": "08:50", "end": "15:00"}],
                    "accounts": [{"account_id": "123456", "password": "fixture-only"}],
                }
            }
        ),
        encoding="utf-8",
    )
    # deliberately no auto_login section: missing means enabled=true by default
    (configs / "dzmd_ctp.json").write_text(json.dumps({"log": {"level": "info"}}), encoding="utf-8")
    (configs / "dzsysmon.json").write_text(json.dumps({"interval_sec": 5}), encoding="utf-8")
    (configs / "dztd_ctp_tts.json").write_text(
        json.dumps({"auto_login": {"enabled": True}}), encoding="utf-8"
    )

    platform_db = db / "platform.db"
    conn = sqlite3.connect(str(platform_db))
    try:
        conn.execute("PRAGMA synchronous=OFF")
        conn.executescript(USER_TABLE_SQL)
        conn.execute(
            "INSERT INTO users (username, password_hash, role, status, locked_until, "
            "failed_login_count, token_version, must_change_password) "
            "VALUES ('admin', 'legacy-hash', 'admin', 'online', 123, 3, 7, 1)"
        )
        conn.commit()
    finally:
        conn.close()
    for name in ("trade.db", "market.db"):
        conn = sqlite3.connect(str(db / name))
        try:
            conn.execute("PRAGMA synchronous=OFF")
            conn.execute("CREATE TABLE marker (id INTEGER PRIMARY KEY, name TEXT)")
            conn.execute("INSERT INTO marker (name) VALUES (?)", (name,))
            conn.commit()
        finally:
            conn.close()
    return build


def snapshot_tree(root):
    snapshot = {}
    root = Path(root)
    for path in sorted(root.rglob("*")):
        rel = str(path.relative_to(root))
        if path.is_symlink():
            snapshot[rel] = ("symlink", os.readlink(path))
        elif path.is_dir():
            snapshot[rel] = ("dir",)
        elif path.is_file():
            digest = hashlib.sha256(path.read_bytes()).hexdigest()
            snapshot[rel] = ("file", digest, path.stat().st_mtime_ns)
    return snapshot


def health_ok(port, timeout=1.0):
    url = f"http://127.0.0.1:{port}/health"
    try:
        with urllib.request.urlopen(url, timeout=timeout) as response:
            return 200 <= int(response.status) < 300
    except Exception:
        return False


def free_port():
    while True:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        if port != 8080:
            return port


class VerifyStackTestCase(unittest.TestCase):
    def setUp(self):
        self.mod = load_verify_stack()
        self._tmp = tempfile.TemporaryDirectory(prefix="verify-stack-test-")
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name).resolve()
        self.build_dir = build_fake_tree(self.root)
        saved = {}
        for key in ("DZ_VERIFY_PORT", "DZ_VERIFY_PASS", "DZ_VERIFY_ROOT"):
            saved[key] = os.environ.pop(key, None)
        self.addCleanup(self._restore_env, saved)

    @staticmethod
    def _restore_env(saved):
        for key, value in saved.items():
            if value is None:
                os.environ.pop(key, None)
            else:
                os.environ[key] = value

    def run_main(self, argv):
        out = io.StringIO()
        err = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = self.mod.main(argv)
        return rc, out.getvalue(), err.getvalue()


class CliTest(VerifyStackTestCase):
    def test_help_lists_commands_exit_codes_and_environment(self):
        result = subprocess.run(
            [sys.executable, str(MODULE_PATH), "--help"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        out = result.stdout
        for token in (
            "start",
            "stop",
            "status",
            "clean",
            "verify-stack.sh",
            "8080",
            "port 8080 is REJECTED",
            "DZ_VERIFY_PORT",
            "DZ_VERIFY_PASS",
            "DZ_VERIFY_ROOT",
            "EXIT CODES",
            "PBKDF2-SHA256",
            "auto_login",
        ):
            self.assertIn(token, out)
        for line in ("\n  0  ", "\n  1  ", "\n  2  ", "\n  3  "):
            self.assertIn(line, out)
        self.assertEqual(self.run_main(["--help"])[0], 0)

    def test_usage_errors_exit_2(self):
        cases = [
            (["bogus"], "unknown command"),
            (["start", "--port", "8080"], "8080"),
            (["start", "--port", "80"], "out of range"),
            (["start", "--port", "70000"], "out of range"),
            (["start", "--port", "abc"], "invalid port"),
            (["start", "--pass", "88888888"], "default"),
            (["start", "--pass", "short"], "at least 8"),
            (["start", "--pass", "has space"], "printable"),
            (["start", "--bogus"], "unknown option"),
            (["status", "--port", "8081"], "unknown option"),
            (["start", "--port"], "needs a value"),
            (["stop", "--timeout", "0"], "positive"),
        ]
        for argv, needle in cases:
            rc, out, err = self.run_main(argv)
            self.assertEqual(rc, 2, f"argv={argv} out={out} err={err}")
            self.assertIn("verify-stack: error:", err, argv)
            self.assertIn(needle, err, argv)
        self.assertEqual(self.run_main([])[0], 2)

    def test_password_and_port_helpers(self):
        self.assertEqual(self.mod.validate_port_value(None, 8081), 8081)
        with self.assertRaises(self.mod.UsageError):
            self.mod.validate_port_value("8080", 8081)
        generated = self.mod.resolve_password(None)
        self.assertEqual(len(generated), 24)
        self.assertTrue(all(ch.isalnum() and ch.isascii() for ch in generated))
        self.assertNotEqual(generated, "88888888")
        self.assertEqual(self.mod.hash_password("x").split("$")[0], "pbkdf2_sha256")


class PrepareStackTest(VerifyStackTestCase):
    def test_prepare_home_configs(self):
        logs = []
        meta = self.mod.prepare_stack(
            self.root, self.build_dir, TEST_PORT, TEST_PASSWORD, emit=logs.append
        )
        home = self.root / ".cache" / "verify_home"
        configs = home / "configs"

        self.assertEqual(meta["port"], TEST_PORT)
        self.assertEqual(meta["base_url"], f"http://127.0.0.1:{TEST_PORT}")
        self.assertEqual(meta["user"], "admin")
        self.assertEqual(meta["home"], str(home))
        self.assertEqual(meta["run"], str(self.root / ".cache" / "verify_run"))
        self.assertEqual(meta["build_dir"], str(self.build_dir))
        self.assertEqual(meta["web_files"], 2)
        self.assertEqual(meta["staged_files"], 10)
        for sub in ("configs", "db", "strategies", "logs", "shm", "cache"):
            self.assertTrue((home / sub).is_dir(), sub)

        webui = json.loads((configs / "webui.json").read_text(encoding="utf-8"))
        self.assertEqual(webui["server"]["port"], TEST_PORT)
        self.assertEqual(webui["server"]["listen"], "127.0.0.1")
        self.assertEqual(webui["admin"]["username"], "admin")
        self.assertEqual(webui["admin"]["password"], TEST_PASSWORD)
        self.assertEqual(webui["auth"]["token_ttl_sec"], 3600)
        self.assertRegex(webui["auth"]["jwt_secret"], r"^[0-9a-f]{32}$")

        td_cfg = json.loads((configs / "dztd_ctp.json").read_text(encoding="utf-8"))
        self.assertIs(td_cfg["auto_login"]["enabled"], False)
        self.assertEqual(td_cfg["auto_login"]["schedules"], [{"start": "08:50", "end": "15:00"}])
        self.assertEqual(td_cfg["auto_login"]["accounts"][0]["account_id"], "123456")

        md_cfg = json.loads((configs / "dzmd_ctp.json").read_text(encoding="utf-8"))
        self.assertEqual(md_cfg["auto_login"], {"enabled": False})
        self.assertEqual(md_cfg["log"], {"level": "info"})

        master = json.loads((configs / "dztraderd.json").read_text(encoding="utf-8"))
        self.assertEqual(sorted(master["td"].keys()), ["dztd_ctp"])
        self.assertEqual(sorted(master["md"].keys()), ["dzmd_ctp"])
        self.assertEqual(sorted(master["internal"].keys()), ["dzsysmon"])
        self.assertIn("webui", master)
        self.assertEqual(master["strategy"], [])
        self.assertEqual(master["log"], {"level": "info"})
        self.assertFalse((configs / "dztd_ctp_tts.json").exists())
        self.assertFalse((configs / "dzdp_gm.json").exists())
        self.assertTrue(any("dztd_ctp_tts" in line for line in logs), logs)

    def test_prepare_run_tree(self):
        self.mod.prepare_stack(
            self.root, self.build_dir, TEST_PORT, TEST_PASSWORD, emit=lambda _m: None
        )
        run = self.root / ".cache" / "verify_run"
        for name in (
            "dztraderd",
            "dzweb",
            "dzmd_ctp",
            "dztd_ctp",
            "dzsysmon",
            "dz_live_cli",
            "libdztrader.so.0.1.0",
            "thostmduserapi_se.so",
            "web/index.html",
        ):
            self.assertTrue((run / name).is_file(), name)
        self.assertTrue((run / "web" / "assets" / "current.js").is_file())
        self.assertFalse((run / "web" / "assets" / "stale-old.js").exists())
        self.assertFalse((run / "dzdp_gm").exists())
        self.assertFalse((run / "stack.json").exists())

    def test_prepare_db_snapshot_and_password_hash(self):
        self.mod.prepare_stack(
            self.root, self.build_dir, TEST_PORT, TEST_PASSWORD, emit=lambda _m: None
        )
        db = self.root / ".cache" / "verify_home" / "db"
        self.assertTrue((db / "trade.db").is_file())
        self.assertTrue((db / "market.db").is_file())
        conn = sqlite3.connect(str(db / "platform.db"))
        try:
            row = conn.execute(
                "SELECT password_hash, must_change_password, status, locked_until, "
                "failed_login_count, token_version FROM users WHERE username='admin'"
            ).fetchone()
        finally:
            conn.close()
        self.assertIsNotNone(row)
        password_hash, must_change, status, locked_until, failed_count, token_version = row
        self.assertEqual(must_change, 0)
        self.assertEqual(status, "offline")
        self.assertIsNone(locked_until)
        self.assertEqual(failed_count, 0)
        self.assertEqual(token_version, 8)
        prefix, iterations, salt_hex, digest_hex = password_hash.split("$")
        self.assertEqual(prefix, "pbkdf2_sha256")
        self.assertEqual(iterations, "100000")
        self.assertEqual(len(salt_hex), 32)
        self.assertEqual(len(digest_hex), 64)
        recomputed = hashlib.pbkdf2_hmac(
            "sha256",
            TEST_PASSWORD.encode("utf-8"),
            bytes.fromhex(salt_hex),
            100000,
            dklen=32,
        )
        self.assertEqual(recomputed.hex(), digest_hex)
        self.assertNotEqual(password_hash, "legacy-hash")

    def test_sources_untouched_and_clean_removes_only_verify_dirs(self):
        cache = self.root / ".cache"
        other = cache / "other"
        other.mkdir(parents=True)
        sentinel = other / "sentinel.txt"
        sentinel.write_text("keep me", encoding="utf-8")
        keep_file = cache / "keep.txt"
        keep_file.write_text("keep me too", encoding="utf-8")
        dev_before = snapshot_tree(self.root / ".dztrader_dev")
        build_before = snapshot_tree(self.build_dir)

        self.mod.prepare_stack(
            self.root, self.build_dir, TEST_PORT, TEST_PASSWORD, emit=lambda _m: None
        )
        self.assertEqual(snapshot_tree(self.root / ".dztrader_dev"), dev_before)
        self.assertEqual(snapshot_tree(self.build_dir), build_before)

        rc = self.mod.clean_stack(self.root, emit=lambda _m: None)
        self.assertEqual(rc, 0)
        self.assertFalse((cache / "verify_run").exists())
        self.assertFalse((cache / "verify_home").exists())
        self.assertTrue(sentinel.is_file())
        self.assertTrue(keep_file.is_file())
        self.assertEqual(sorted(p.name for p in cache.iterdir()), ["keep.txt", "other"])

    def test_status_and_stop_when_not_running(self):
        os.environ["DZ_VERIFY_ROOT"] = str(self.root)
        rc, out, err = self.run_main(["status"])
        self.assertEqual(rc, 3, err)
        self.assertIn("not running", out)
        rc, out, err = self.run_main(["stop"])
        self.assertEqual(rc, 0, err)
        self.assertIn("not running", out)

    def test_cache_path_guard_refuses_symlink_escape(self):
        cache = self.root / ".cache"
        other = cache / "other"
        other.mkdir(parents=True)
        sentinel = other / "sentinel.txt"
        sentinel.write_text("do not delete", encoding="utf-8")
        try:
            os.symlink(str(other), str(cache / "verify_run"))
        except (OSError, NotImplementedError):
            self.skipTest("symlink creation is not permitted on this platform")
        with self.assertRaises(self.mod.RuntimeFailure):
            self.mod.clean_stack(self.root, emit=lambda _m: None)
        self.assertTrue(sentinel.is_file())


class EndToEndTest(VerifyStackTestCase):
    @unittest.skipUnless(os.name == "posix", "lifecycle test uses POSIX process groups")
    def test_start_status_stop_clean_lifecycle(self):
        port = free_port()
        env = os.environ.copy()
        env["DZ_VERIFY_ROOT"] = str(self.root)
        env.pop("DZ_VERIFY_PORT", None)
        env.pop("DZ_VERIFY_PASS", None)
        proc = subprocess.Popen(
            [
                sys.executable,
                str(MODULE_PATH),
                "start",
                "--build-dir",
                str(self.build_dir),
                "--port",
                str(port),
                "--pass",
                TEST_PASSWORD,
                "--timeout",
                "10",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            env=env,
        )
        lines = []
        ready_event = threading.Event()

        def _read_output(stream):
            for line in iter(stream.readline, ""):
                lines.append(line)
                if "ready | base_url=" in line:
                    ready_event.set()

        reader = threading.Thread(target=_read_output, args=(proc.stdout,), daemon=True)
        reader.start()
        try:
            stack_path = self.root / ".cache" / "verify_run" / "stack.json"
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline:
                if proc.poll() is not None:
                    reader.join(timeout=1)
                    output = "".join(lines)
                    self.fail(f"start exited early rc={proc.returncode}: {output}")
                if ready_event.is_set() and stack_path.is_file() and health_ok(port, timeout=0.5):
                    break
                time.sleep(0.05)
            else:
                self.fail(f"stack did not become ready within 10s; output={''.join(lines)!r}")

            status = subprocess.run(
                [sys.executable, str(MODULE_PATH), "status"],
                capture_output=True,
                text=True,
                env=env,
                timeout=10,
            )
            self.assertEqual(status.returncode, 0, status.stdout + status.stderr)
            for needle in (
                "state=running",
                f"base_url=http://127.0.0.1:{port}",
                "user=admin",
                f"pass={TEST_PASSWORD}",
                "health=ok",
            ):
                self.assertIn(needle, status.stdout)

            # A second start must refuse and leave the running stack untouched.
            stack_before = stack_path.read_text(encoding="utf-8")
            other_port = free_port()
            second = subprocess.run(
                [
                    sys.executable,
                    str(MODULE_PATH),
                    "start",
                    "--build-dir",
                    str(self.build_dir),
                    "--port",
                    str(other_port),
                    "--pass",
                    TEST_PASSWORD,
                    "--timeout",
                    "5",
                ],
                capture_output=True,
                text=True,
                env=env,
                timeout=15,
            )
            self.assertEqual(second.returncode, 1, second.stdout + second.stderr)
            self.assertIn("already running", second.stdout + second.stderr)
            self.assertEqual(stack_path.read_text(encoding="utf-8"), stack_before)

            stop = subprocess.run(
                [sys.executable, str(MODULE_PATH), "stop"],
                capture_output=True,
                text=True,
                env=env,
                timeout=20,
            )
            self.assertEqual(stop.returncode, 0, stop.stdout + stop.stderr)
            proc.wait(timeout=15)
            reader.join(timeout=5)
            output = "".join(lines)
            if proc.stdout is not None:
                proc.stdout.close()
            self.assertEqual(proc.returncode, 0, output)
            self.assertIn("ready | base_url=", output)
            self.assertTrue(
                ("stopped" in output) or ("exited code=0" in output),
                f"unexpected start shutdown output: {output}",
            )

            status_after = subprocess.run(
                [sys.executable, str(MODULE_PATH), "status"],
                capture_output=True,
                text=True,
                env=env,
                timeout=10,
            )
            self.assertEqual(status_after.returncode, 3, status_after.stdout + status_after.stderr)
            self.assertIn("not running", status_after.stdout)

            clean = subprocess.run(
                [sys.executable, str(MODULE_PATH), "clean"],
                capture_output=True,
                text=True,
                env=env,
                timeout=20,
            )
            self.assertEqual(clean.returncode, 0, clean.stdout + clean.stderr)
            self.assertFalse((self.root / ".cache" / "verify_run").exists())
            self.assertFalse((self.root / ".cache" / "verify_home").exists())
        finally:
            if proc.poll() is None:
                try:
                    os.killpg(os.getpgid(proc.pid), signal.SIGTERM)
                except OSError:
                    pass
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    try:
                        proc.kill()
                    except OSError:
                        pass
                    proc.wait(timeout=5)
                reader.join(timeout=2)
                if proc.stdout is not None:
                    proc.stdout.close()


if __name__ == "__main__":
    unittest.main()
