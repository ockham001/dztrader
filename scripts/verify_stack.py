#!/usr/bin/env python3
"""Isolated verification stack entry for the dztrader repo (#1135).

Stages a build tree under ``<root>/.cache/verify_run`` and derives an isolated
``DZTRADER_HOME`` under ``<root>/.cache/verify_home`` (non-default admin password,
configurable port, auto_login disabled, DB snapshot), then supervises ``dztraderd``
in the foreground.  ``scripts/verify-stack.sh`` is the thin launcher; ``--help``
is the single maintenance place for options, output keys, environment variables
and the exit-code table.

Only the Python standard library is used.  Importing this module has no side
effects; ``main()`` is only called under ``if __name__ == "__main__"``.
"""

from __future__ import annotations

import fnmatch
import hashlib
import json
import math
import os
import secrets
import shutil
import signal
import socket
import sqlite3
import string
import subprocess
import sys
import threading
import time
import urllib.request
from datetime import datetime, timezone
from pathlib import Path

EXIT_OK = 0
EXIT_RUNTIME = 1
EXIT_USAGE = 2
EXIT_PRECONDITION = 3

DEFAULT_PORT = 8081
RESERVED_PORT = 8080
DEFAULT_TIMEOUT = 30.0
STOP_TIMEOUT = 15.0
DEFAULT_WEBUI_PASSWORD = "88888888"
PASSWORD_ALPHABET = string.ascii_letters + string.digits
PASSWORD_LENGTH = 24

RUN_DIR_NAME = "verify_run"
HOME_DIR_NAME = "verify_home"
REQUIRED_BINARIES = ("dztraderd", "dzweb")
OPTIONAL_BINARIES = ("dzmd_ctp", "dztd_ctp", "dzsysmon", "dz_live_cli")
GATEWAY_SECTIONS = ("md", "td", "internal")
LIBRARY_PATTERNS = ("libdztrader.so*", "libdztrader*.dll", "dztrader.dll", "thost*")

PBKDF2_ITERATIONS = 100000
PBKDF2_SALT_BYTES = 16
PBKDF2_DIGEST_BYTES = 32

HEALTH_POLL_INTERVAL = 0.25
STOP_POLL_INTERVAL = 0.1
HEALTH_HTTP_TIMEOUT = 1.5
STOP_GRACE_SECONDS = 8.0
LOG_TAIL_LINES = 20

HELP_TEXT = """\
verify-stack — isolated verification stack (start/stop/status/clean)

USAGE
  ./scripts/verify-stack.sh <start|stop|status|clean> [options]
  python3 scripts/verify_stack.py <start|stop|status|clean> [options]
  ./scripts/verify-stack.sh --help

COMMANDS
  start    stage build -> .cache/verify_run, derive .cache/verify_home, then run
           dztraderd in the foreground (hold it with a DSH background job)
  stop     stop the running isolated stack (writes .cache/verify_run/stop.request)
  status   print state/base_url/user/pass and probe /health
  clean    stop if running, then remove .cache/verify_run and .cache/verify_home

OPTIONS
  start:
    --port N         listen port (default: $DZ_VERIFY_PORT or 8081; range 1024..65535)
                     port 8080 is REJECTED: reserved for the host dev stack
    --pass PASS      admin password (default: $DZ_VERIFY_PASS or random 24 chars
                     [A-Za-z0-9]); must be >= 8 printable non-whitespace ASCII chars
                     and must not be the default webui password 88888888
    --build-dir DIR  build output dir with dztraderd, dzweb and web/index.html
                     (default: auto-detect root/build/*/*/*; relative paths are
                     resolved against the project root)
    --timeout SEC    health wait seconds (default: 30, must be > 0)
  stop:
    --timeout SEC    seconds to wait for the stack to stop (default: 15, must be > 0)
  -h, --help         print this help and exit 0

ENVIRONMENT
  DZ_VERIFY_ROOT  project root for .cache/verify_run and .cache/verify_home
                  (default: parent directory of scripts/)
  DZ_VERIFY_PORT  default port for start (same validation as --port)
  DZ_VERIFY_PASS  default admin password for start (same validation as --pass)
  PYTHON          interpreter used by scripts/verify-stack.sh (default: python3,
                  then python; no usable interpreter -> stderr error + exit 3)

WHAT start PRINTS (one line per key, all prefixed with "verify-stack: ")
  staged build_dir=<abs> web_files=<n> staged_files=<m>
  base_url=http://127.0.0.1:<port>
  user=<admin_username> pass=<password>
  home=<abs verify_home> run=<abs verify_run>
  account_ready_hint="DZTRADER_HOME=<home> <run>/dz_live_cli account-ready <account_id> <YYYY-MM-DD> <gateway_name>"
  cleanup_hint="./scripts/verify-stack.sh stop && ./scripts/verify-stack.sh clean"
  ready | base_url=<url>

WHAT status PRINTS (one line per key, all prefixed with "verify-stack: ")
  state=running|stale, base_url=<url>, user=<admin_username>, pass=<password>,
  home=<abs verify_home>, run=<abs verify_run>, health=ok|unreachable
  exit 0 only when stack.json exists and /health is ok; otherwise exit 3

ISOLATION GUARANTEES
  - writes only <root>/.cache/verify_run and <root>/.cache/verify_home
  - never touches install/, port 8080, or version-controlled paths
  - stages only index.html and files whose mtime is not older than index.html
    mtime - 5s from web/ (build web/ accumulates stale Vite hash bundles);
    falls back to a full copy if that filter selects no extra files
  - forces auto_login.enabled=false in staged gateway configs (and adds an
    explicit disabled section for md/td gateways when it is missing)
  - copies DBs with a read-only sqlite backup and resets the admin password hash
    with a fresh PBKDF2-SHA256 hash (100000 iterations, 16B salt, 32B digest)
  - refuses any path that resolves outside <root>/.cache as a direct
    verify_run/verify_home child

EXIT CODES
  0  success (start ready and exited cleanly, after stop or on child exit 0;
     status running and healthy; stop stopped or not running; clean done)
  1  runtime failure (already running, port in use, dztraderd exited early,
     health timeout, stop/clean failure, IO error)
  2  usage error (unknown command/option, invalid value, port 8080, bad password)
  3  precondition missing or not running (build dir/key files/dev configs/DB
     missing; start detection failed; status not running or unhealthy)
"""


class VerifyStackError(Exception):
    """Base class for verify-stack failures."""


class UsageError(VerifyStackError):
    """Invalid command line or option value (exit 2)."""


class PreconditionError(VerifyStackError):
    """Missing build/dev/DB preconditions or not running (exit 3)."""


class RuntimeFailure(VerifyStackError):
    """Runtime failure while starting/stopping/cleaning (exit 1)."""


def _emit(message, emit=None):
    """Print one prefixed progress line (flushed) or hand it to a custom sink."""
    if emit is None:
        print(f"verify-stack: {message}", flush=True)
    else:
        emit(message)


def _emit_error(message):
    print(f"verify-stack: error: {message}", file=sys.stderr, flush=True)


def default_root():
    env_root = os.environ.get("DZ_VERIFY_ROOT")
    if env_root:
        return Path(env_root).resolve()
    return Path(__file__).resolve().parents[1]


def _cache_subdir(root, name):
    """Resolve a guarded .cache child (verify_run / verify_home only)."""
    if name not in (RUN_DIR_NAME, HOME_DIR_NAME):
        raise RuntimeFailure(f"refusing unknown cache subdir: {name}")
    root_resolved = Path(root).resolve()
    cache_dir = (root_resolved / ".cache").resolve()
    target = (root_resolved / ".cache" / name).resolve()
    if target.parent != cache_dir or target.name != name:
        raise RuntimeFailure(
            f"refusing unsafe cache path: {root_resolved / '.cache' / name} resolves to {target}"
            f" (expected a direct child named {name!r} of {cache_dir})"
        )
    return target


def validate_port_value(raw, default=DEFAULT_PORT):
    """Validate --port / DZ_VERIFY_PORT; 8080 is always rejected."""
    source = "--port"
    if raw is None:
        env_value = os.environ.get("DZ_VERIFY_PORT")
        if not env_value:
            return default
        raw = env_value
        source = "DZ_VERIFY_PORT"
    if isinstance(raw, bool):
        raise UsageError(f"invalid port for {source}: {raw!r} (expected integer 1024..65535)")
    if isinstance(raw, int):
        value = raw
    else:
        try:
            value = int(str(raw), 10)
        except ValueError:
            raise UsageError(f"invalid port for {source}: {raw!r} (expected integer 1024..65535)") from None
    if value == RESERVED_PORT:
        raise UsageError(
            "port 8080 is reserved for the host dev stack; choose another port (default 8081)"
        )
    if not 1024 <= value <= 65535:
        raise UsageError(f"port {value} is out of range (1024..65535)")
    return value


def generate_password():
    return "".join(secrets.choice(PASSWORD_ALPHABET) for _ in range(PASSWORD_LENGTH))


def validate_password(password, source="--pass"):
    """Password rules: >= 8 printable non-whitespace ASCII chars, not the default."""
    if not isinstance(password, str) or len(password) < 8:
        raise UsageError(f"password for {source} must be at least 8 characters")
    for ch in password:
        code = ord(ch)
        if code < 33 or code > 126:
            raise UsageError(
                f"password for {source} must contain only printable non-whitespace ASCII characters"
            )
    if password == DEFAULT_WEBUI_PASSWORD:
        raise UsageError(f"password for {source} must not be the default webui password 88888888")
    return password


def resolve_password(raw):
    if raw is not None:
        return validate_password(raw, "--pass")
    env_value = os.environ.get("DZ_VERIFY_PASS")
    if env_value:
        return validate_password(env_value, "DZ_VERIFY_PASS")
    return generate_password()


def parse_timeout(raw, default, source="--timeout"):
    if raw is None:
        return default
    try:
        value = float(raw)
    except (TypeError, ValueError):
        raise UsageError(f"{source} must be a positive number, got {raw!r}") from None
    if not math.isfinite(value) or value <= 0:
        raise UsageError(f"{source} must be a positive number, got {raw!r}")
    return value


def parse_args(argv):
    """Parse the CLI without touching the filesystem."""
    argv = list(argv)
    if not argv:
        raise UsageError("missing command (expected start|stop|status|clean; try --help)")
    if any(arg in ("-h", "--help") for arg in argv):
        return {"help": True}
    command = argv[0]
    if command not in ("start", "stop", "status", "clean"):
        raise UsageError(f"unknown command: {command} (expected start|stop|status|clean; try --help)")
    allowed = {
        "start": {"--port", "--pass", "--build-dir", "--timeout"},
        "stop": {"--timeout"},
        "status": set(),
        "clean": set(),
    }[command]
    opts = {
        "help": False,
        "command": command,
        "port": None,
        "password": None,
        "build_dir": None,
        "timeout": None,
    }
    rest = argv[1:]
    index = 0
    while index < len(rest):
        arg = rest[index]
        name, sep, inline = arg.partition("=")
        if name not in allowed:
            if arg.startswith("-"):
                raise UsageError(f"unknown option for {command}: {arg} (try --help)")
            raise UsageError(f"unexpected argument for {command}: {arg} (try --help)")
        if sep:
            value = inline
            index += 1
        else:
            if index + 1 >= len(rest):
                raise UsageError(f"option {name} needs a value")
            value = rest[index + 1]
            index += 2
        if name == "--port":
            opts["port"] = value
        elif name == "--pass":
            opts["password"] = value
        elif name == "--build-dir":
            opts["build_dir"] = value
        elif name == "--timeout":
            opts["timeout"] = value
    if command == "start":
        opts["port"] = validate_port_value(opts["port"], DEFAULT_PORT)
        opts["password"] = resolve_password(opts["password"])
        opts["timeout"] = parse_timeout(opts["timeout"], DEFAULT_TIMEOUT)
    elif command == "stop":
        opts["timeout"] = parse_timeout(opts["timeout"], STOP_TIMEOUT)
    return opts


def find_binary(directory, name):
    directory = Path(directory)
    candidates = [name + ".exe", name] if os.name == "nt" else [name, name + ".exe"]
    for candidate in candidates:
        path = directory / candidate
        if path.is_file():
            return path
    return None


def probe_health(base_url, timeout=HEALTH_HTTP_TIMEOUT):
    """Return True when GET <base_url>/health answers 2xx."""
    if not base_url:
        return False
    url = str(base_url).rstrip("/") + "/health"
    try:
        request = urllib.request.Request(url, method="GET")
        # Health probes always target 127.0.0.1; never route them through HTTP(S)_PROXY.
        opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
        with opener.open(request, timeout=timeout) as response:
            status = getattr(response, "status", None)
            if status is None:
                status = response.getcode()
            return 200 <= int(status) < 300
    except Exception:  # noqa: BLE001 - any network/HTTP error means unhealthy
        return False


def read_stack(run_dir):
    path = Path(run_dir) / "stack.json"
    try:
        with path.open(encoding="utf-8") as handle:
            data = json.load(handle)
    except (OSError, ValueError):
        return None
    return data if isinstance(data, dict) else None


def _meta_base_url(meta):
    base_url = meta.get("base_url") if isinstance(meta, dict) else None
    if isinstance(base_url, str) and base_url:
        return base_url.rstrip("/")
    port = meta.get("port") if isinstance(meta, dict) else None
    if isinstance(port, int) and not isinstance(port, bool):
        return f"http://127.0.0.1:{port}"
    return None


def _write_json(path, data):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    text = json.dumps(data, indent=2, sort_keys=True, ensure_ascii=False) + "\n"
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(text, encoding="utf-8")
    os.replace(tmp, path)


def _cleanup_run_metadata(run_dir):
    for name in ("stop.request", "stack.json"):
        path = Path(run_dir) / name
        try:
            path.unlink()
        except OSError:
            pass


def resolve_build_dir(root, raw):
    """Resolve --build-dir or auto-detect root/build/*/*/*."""
    root = Path(root).resolve()
    if raw is not None:
        candidate = Path(raw)
        if not candidate.is_absolute():
            candidate = root / candidate
        candidate = candidate.resolve()
        if not candidate.is_dir():
            raise PreconditionError(f"build dir does not exist: {candidate}")
        return candidate
    base = root / "build"
    candidates = []
    if base.is_dir():
        for path in sorted(base.glob("*/*/*")):
            if not path.is_dir():
                continue
            if find_binary(path, "dztraderd") is not None and (path / "web" / "index.html").is_file():
                candidates.append(path.resolve())
    if not candidates:
        raise PreconditionError(
            f"no build dir found under {base} containing dztraderd and web/index.html; "
            "run ./scripts/gate.sh build first, or pass --build-dir"
        )
    if len(candidates) > 1:
        listed = ", ".join(str(c) for c in candidates)
        raise PreconditionError(f"multiple build dirs found ({listed}); pass --build-dir to choose one")
    return candidates[0]


def validate_build_dir(build_dir):
    build_dir = Path(build_dir)
    missing = []
    for name in REQUIRED_BINARIES:
        if find_binary(build_dir, name) is None:
            missing.append(name)
    if not (build_dir / "web" / "index.html").is_file():
        missing.append("web/index.html")
    if missing:
        raise PreconditionError(
            f"build dir {build_dir} is missing required files: {', '.join(missing)}; "
            "run ./scripts/gate.sh build first"
        )


def _copy_sqlite_ro(source, destination):
    """Consistent snapshot of a SQLite DB via read-only backup (never writes source)."""
    source = Path(source).resolve()
    destination = Path(destination)
    # Path.as_uri() yields a valid file:/// URI on POSIX and Windows (drive: path).
    uri = source.as_uri() + "?mode=ro"
    try:
        src_conn = sqlite3.connect(uri, uri=True, timeout=5)
    except sqlite3.Error as exc:
        raise RuntimeFailure(f"cannot open database read-only: {source}: {exc}") from None
    dst_conn = None
    try:
        dst_conn = sqlite3.connect(str(destination))
        # verify_home DBs are disposable snapshots: skip fsync on the copy (the
        # source DB is read-only and untouched, so a failed start loses nothing).
        dst_conn.execute("PRAGMA synchronous=OFF")
        src_conn.backup(dst_conn)
    except sqlite3.Error as exc:
        raise RuntimeFailure(f"cannot snapshot database {source} -> {destination}: {exc}") from None
    finally:
        if dst_conn is not None:
            dst_conn.close()
        src_conn.close()


def hash_password(password):
    """PBKDF2-SHA256 matching apps/webui/repository.cpp hash_password()."""
    salt = secrets.token_bytes(PBKDF2_SALT_BYTES)
    digest = hashlib.pbkdf2_hmac(
        "sha256", password.encode("utf-8"), salt, PBKDF2_ITERATIONS, dklen=PBKDF2_DIGEST_BYTES
    )
    return f"pbkdf2_sha256${PBKDF2_ITERATIONS}${salt.hex()}${digest.hex()}"


def _update_admin_password(db_path, username, password):
    """Reset the admin row's password hash/status; returns False when no row exists."""
    password_hash = hash_password(password)
    conn = sqlite3.connect(str(db_path))
    try:
        # Same rationale as _copy_sqlite_ro: this DB is a disposable isolated copy.
        conn.execute("PRAGMA synchronous=OFF")
        row = conn.execute("SELECT 1 FROM users WHERE username=?", (username,)).fetchone()
        if row is None:
            return False
        conn.execute(
            "UPDATE users SET password_hash=?, must_change_password=0, status='offline', "
            "locked_until=NULL, failed_login_count=0, token_version=token_version+1 "
            "WHERE username=?",
            (password_hash, username),
        )
        conn.commit()
        return True
    except sqlite3.Error as exc:
        raise RuntimeFailure(f"cannot update admin credentials in {db_path}: {exc}") from None
    finally:
        conn.close()


def _stage_web(build_dir, run_dir):
    """Stage the current frontend bundle selected from web/.

    build/.../web accumulates historical Vite hash bundles because copy_directory
    never deletes stale files, so copying the whole tree is slow and mixes stale
    bundles into the isolated run.  Only index.html and regular files whose mtime
    is not older than index_mtime - 5.0s are copied (relative paths preserved);
    this relies on each build copy refreshing the mtimes of the current bundle.
    If the filter selects zero extra files, fall back to a full tree copy.
    """
    web_src = Path(build_dir) / "web"
    index_src = web_src / "index.html"
    web_dst = Path(run_dir) / "web"
    web_dst.mkdir(parents=True, exist_ok=True)
    shutil.copy2(index_src, web_dst / "index.html")
    index_mtime = index_src.stat().st_mtime
    threshold = index_mtime - 5.0
    web_files = 1
    extra = 0
    for dirpath, dirnames, filenames in os.walk(web_src):
        dirnames.sort()
        for filename in sorted(filenames):
            src = Path(dirpath) / filename
            if src == index_src:
                continue
            if src.is_symlink() or not src.is_file():
                continue
            try:
                mtime = src.stat().st_mtime
            except OSError:
                continue
            if mtime < threshold:
                continue
            relative = src.relative_to(web_src)
            dest = web_dst / relative
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dest)
            extra += 1
    if extra == 0:
        shutil.rmtree(web_dst)
        shutil.copytree(web_src, web_dst)
        web_files = sum(1 for path in web_dst.rglob("*") if path.is_file())
    else:
        web_files += extra
    return web_files


def prepare_stack(root, build_dir, port, password, *, emit=None):
    """Stage the build and derive verify_home; return metadata for the run phase."""
    root = Path(root).resolve()
    build_dir = Path(build_dir)
    if not build_dir.is_absolute():
        build_dir = root / build_dir
    build_dir = build_dir.resolve()
    run_dir = _cache_subdir(root, RUN_DIR_NAME)
    home_dir = _cache_subdir(root, HOME_DIR_NAME)

    validate_build_dir(build_dir)

    dev_dir = root / ".dztrader_dev"
    dev_configs = dev_dir / "configs"
    dev_db = dev_dir / "db"
    for name in ("dztraderd.json", "webui.json"):
        if not (dev_configs / name).is_file():
            raise PreconditionError(
                f"missing dev config: {dev_configs / name}; "
                "prepare a dev stack (configs under .dztrader_dev/configs/) first"
            )
    if not (dev_db / "platform.db").is_file():
        raise PreconditionError(
            f"missing dev database: {dev_db / 'platform.db'}; "
            "prepare a dev stack (databases under .dztrader_dev/db/) first"
        )

    for target in (run_dir, home_dir):
        if target.exists():
            shutil.rmtree(target)
    run_dir.mkdir(parents=True, exist_ok=True)
    for sub in ("configs", "db", "strategies", "logs", "shm", "cache"):
        (home_dir / sub).mkdir(parents=True, exist_ok=True)

    # ---- stage binaries ----
    staged_bins = {}
    for name in REQUIRED_BINARIES:
        src = find_binary(build_dir, name)
        if src is None:
            raise PreconditionError(f"build dir {build_dir} is missing required binary: {name}")
        dest = run_dir / src.name
        shutil.copy2(src, dest)
        staged_bins[name] = dest
    for name in OPTIONAL_BINARIES:
        src = find_binary(build_dir, name)
        if src is None:
            _emit(f"warning: optional binary not found in build dir: {name} (not staged)", emit)
            continue
        dest = run_dir / src.name
        shutil.copy2(src, dest)
        staged_bins[name] = dest

    # ---- runtime libs next to the binaries (symlinks become regular files) ----
    for entry in sorted(build_dir.iterdir()):
        if not entry.is_file():
            continue
        if not any(fnmatch.fnmatch(entry.name, pattern) for pattern in LIBRARY_PATTERNS):
            continue
        shutil.copy2(entry, run_dir / entry.name)

    # ---- optional dzdp_gm tree ----
    dzdp_gm_src = build_dir / "dzdp_gm"
    dzdp_gm_staged = dzdp_gm_src.is_dir()
    if dzdp_gm_staged:
        shutil.copytree(dzdp_gm_src, run_dir / "dzdp_gm")

    # ---- web/ (filtered staging; see _stage_web for the rationale) ----
    web_files = _stage_web(build_dir, run_dir)

    staged_files = sum(1 for path in run_dir.rglob("*") if path.is_file())

    # ---- derive dztraderd.json ----
    master_src = dev_configs / "dztraderd.json"
    try:
        master_cfg = json.loads(master_src.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise PreconditionError(f"cannot read dev config {master_src}: {exc}") from None
    if not isinstance(master_cfg, dict):
        raise PreconditionError(f"dev config {master_src} must be a JSON object")

    staged_names = set(staged_bins)
    retained = []  # (section, gateway name)
    for section in GATEWAY_SECTIONS:
        entries = master_cfg.get(section)
        if not isinstance(entries, dict):
            continue
        kept = {}
        for name, entry in entries.items():
            config_exists = (dev_configs / f"{name}.json").is_file()
            if name in staged_names and config_exists:
                kept[name] = entry
                retained.append((section, name))
            else:
                reason = "binary not staged" if name not in staged_names else f"{name}.json missing"
                _emit(f"warning: dropped gateway {section}.{name} ({reason})", emit)
        master_cfg[section] = kept
    if not isinstance(master_cfg.get("webui"), dict):
        _emit('warning: dztraderd.json has no webui section; adding {"args": []}', emit)
        master_cfg["webui"] = {"args": []}
    if "strategy" in master_cfg:
        # parse_strategy_entry only accepts an array; an empty array clears all
        # strategies for the isolated stack (no strategy files are staged).
        master_cfg["strategy"] = []
    _write_json(home_dir / "configs" / "dztraderd.json", master_cfg)

    # ---- retained gateway configs ----
    seen = set()
    for section, name in retained:
        if name in seen:
            continue
        seen.add(name)
        src = dev_configs / f"{name}.json"
        try:
            cfg = json.loads(src.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            raise PreconditionError(f"cannot read dev gateway config {src}: {exc}") from None
        if not isinstance(cfg, dict):
            raise PreconditionError(f"dev gateway config {src} must be a JSON object")
        auto_login = cfg.get("auto_login")
        if isinstance(auto_login, dict):
            auto_login["enabled"] = False
        elif "auto_login" in cfg:
            _emit(
                f'warning: {name}.json auto_login is not an object; replacing with {{"enabled": false}}',
                emit,
            )
            cfg["auto_login"] = {"enabled": False}
        elif section in ("md", "td"):
            # MdApi/TdApi build AutoLoginConfig with enabled=true when the section is
            # missing (libs/platform/src/auto_login.cpp); add an explicit disabled
            # section so no real-account auto login can fire during verification.
            cfg["auto_login"] = {"enabled": False}
        _write_json(home_dir / "configs" / f"{name}.json", cfg)

    dzdp_cfg_src = dev_configs / "dzdp_gm.json"
    if dzdp_gm_staged and dzdp_cfg_src.is_file():
        shutil.copy2(dzdp_cfg_src, home_dir / "configs" / "dzdp_gm.json")

    # ---- webui.json ----
    webui_src = dev_configs / "webui.json"
    try:
        webui_cfg = json.loads(webui_src.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise PreconditionError(f"cannot read dev config {webui_src}: {exc}") from None
    if not isinstance(webui_cfg, dict):
        raise PreconditionError(f"dev config {webui_src} must be a JSON object")
    server = webui_cfg.get("server")
    if not isinstance(server, dict):
        server = {}
        webui_cfg["server"] = server
    server["port"] = int(port)
    server["listen"] = "127.0.0.1"
    admin = webui_cfg.get("admin")
    if not isinstance(admin, dict):
        admin = {}
        webui_cfg["admin"] = admin
    admin_username = admin.get("username")
    if not isinstance(admin_username, str) or not admin_username:
        admin_username = "admin"
    admin["username"] = admin_username
    admin["password"] = password
    auth = webui_cfg.get("auth")
    if not isinstance(auth, dict):
        auth = {}
        webui_cfg["auth"] = auth
    jwt_secret = auth.get("jwt_secret")
    if not isinstance(jwt_secret, str) or not jwt_secret:
        auth["jwt_secret"] = secrets.token_hex(16)
    _write_json(home_dir / "configs" / "webui.json", webui_cfg)

    # ---- DB snapshot (read-only source) ----
    db_home = home_dir / "db"
    _copy_sqlite_ro(dev_db / "platform.db", db_home / "platform.db")
    for name in ("trade.db", "market.db"):
        src = dev_db / name
        if src.is_file():
            _copy_sqlite_ro(src, db_home / name)

    # ---- reset admin credentials in the copied platform.db ----
    updated = _update_admin_password(db_home / "platform.db", admin_username, password)
    if not updated:
        _emit(
            f"note: admin user {admin_username!r} not found in platform.db; "
            "webui will seed it from admin.password on start",
            emit,
        )

    return {
        "port": int(port),
        "base_url": f"http://127.0.0.1:{int(port)}",
        "user": admin_username,
        "home": str(home_dir),
        "run": str(run_dir),
        "build_dir": str(build_dir),
        "web_files": web_files,
        "staged_files": staged_files,
        "dztraderd": str(staged_bins["dztraderd"]),
        "dz_live_cli": str(staged_bins["dz_live_cli"]) if "dz_live_cli" in staged_bins else "",
    }


def _check_port_available(port):
    if port == RESERVED_PORT:
        raise UsageError(
            "port 8080 is reserved for the host dev stack; choose another port (default 8081)"
        )
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        if os.name != "nt":
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind(("127.0.0.1", int(port)))
    except OSError as exc:
        raise RuntimeFailure(f"port {port} is already in use on 127.0.0.1: {exc}") from None
    finally:
        sock.close()


def _pid_is_stack_process(pid):
    """True only when /proc/<pid>/cmdline proves the pid is this stack's dztraderd."""
    if os.name != "posix":
        return False
    if not isinstance(pid, int) or isinstance(pid, bool) or pid <= 1:
        return False
    try:
        raw = Path(f"/proc/{pid}/cmdline").read_bytes()
    except OSError:
        return False
    text = raw.decode("utf-8", errors="replace")
    return "verify_run" in text and "dztraderd" in text


def _log_tail(log_path, lines=LOG_TAIL_LINES):
    try:
        text = Path(log_path).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return []
    return text.splitlines()[-lines:]


def _kill_child(child, grace=STOP_GRACE_SECONDS):
    """SIGTERM the child process group, escalate to SIGKILL after grace."""
    if child.poll() is not None:
        return
    pid = child.pid
    if os.name == "posix":
        try:
            os.killpg(pid, signal.SIGTERM)
        except OSError:
            try:
                child.terminate()
            except OSError:
                pass
    else:
        try:
            child.terminate()
        except OSError:
            pass
    deadline = time.monotonic() + grace
    while time.monotonic() < deadline:
        if child.poll() is not None:
            break
        time.sleep(STOP_POLL_INTERVAL)
    if child.poll() is None:
        if os.name == "posix":
            try:
                os.killpg(pid, signal.SIGKILL)
            except OSError:
                try:
                    child.kill()
                except OSError:
                    pass
        else:
            try:
                child.kill()
            except OSError:
                pass
        try:
            child.wait(timeout=5)
        except subprocess.TimeoutExpired:
            pass
    if os.name == "posix":
        # Make sure no grandchildren survive in the process group.
        try:
            os.killpg(pid, signal.SIGKILL)
        except OSError:
            pass


def _stop_child_with_log(child, run_dir):
    _emit(f"stopping dztraderd | pid={child.pid}")
    _kill_child(child)
    _cleanup_run_metadata(run_dir)
    _emit("stopped")


def _install_stop_handlers(stop_state):
    old_handlers = {}
    if threading.current_thread() is not threading.main_thread():
        return old_handlers

    def _handle(signum, frame):  # noqa: ARG001 - signal handler signature
        stop_state["requested"] = True

    for sig in (signal.SIGINT, signal.SIGTERM, getattr(signal, "SIGHUP", None)):
        if sig is None:
            continue
        try:
            old_handlers[sig] = signal.getsignal(sig)
            signal.signal(sig, _handle)
        except (ValueError, OSError):
            continue
    return old_handlers


def _restore_stop_handlers(old_handlers):
    for sig, handler in old_handlers.items():
        try:
            signal.signal(sig, handler)
        except (ValueError, OSError):
            pass


def start_stack(root, opts):
    """Foreground start: prepare, launch dztraderd, wait for health, then supervise."""
    root = Path(root).resolve()
    port = opts["port"]
    password = opts["password"]
    timeout = opts["timeout"]
    raw_build_dir = opts["build_dir"]
    run_dir = _cache_subdir(root, RUN_DIR_NAME)
    home_dir = _cache_subdir(root, HOME_DIR_NAME)

    # 1) healthy existing stack -> refuse without modifying any file
    existing = read_stack(run_dir)
    if existing is not None:
        existing_base = _meta_base_url(existing)
        if (existing_base and probe_health(existing_base)) or _pid_is_stack_process(
            existing.get("pid")
        ):
            _emit(
                f"stack already running base_url={existing_base or 'unknown'}; "
                "use './scripts/verify-stack.sh status' or 'stop' (refusing to start a second stack)"
            )
            return EXIT_RUNTIME

    # 2) port availability (8080 already rejected during argument parsing)
    _check_port_available(port)

    # 3) build dir resolution and required files
    build_dir = resolve_build_dir(root, raw_build_dir)
    validate_build_dir(build_dir)

    # 4) stage build + derive home (warnings stream from prepare_stack)
    meta = prepare_stack(root, build_dir, port, password)

    # 5) launch
    base_url = meta["base_url"]
    _emit(
        f"staged build_dir={build_dir} web_files={meta['web_files']} "
        f"staged_files={meta['staged_files']}"
    )
    _emit(f"base_url={base_url}")
    _emit(f"user={meta['user']} pass={password}")
    _emit(f"home={home_dir} run={run_dir}")
    cli_path = meta.get("dz_live_cli") or str(run_dir / "dz_live_cli")
    account_ready = (
        f"DZTRADER_HOME={home_dir} {cli_path} account-ready "
        "<account_id> <YYYY-MM-DD> <gateway_name>"
    )
    _emit(f'account_ready_hint="{account_ready}"')
    _emit('cleanup_hint="./scripts/verify-stack.sh stop && ./scripts/verify-stack.sh clean"')

    stop_state = {"requested": False}
    old_handlers = _install_stop_handlers(stop_state)
    child = None
    try:
        log_path = run_dir / "dztraderd.log"
        env = os.environ.copy()
        env["DZTRADER_HOME"] = str(home_dir)
        log_handle = open(log_path, "wb")
        try:
            popen_kwargs = {
                "cwd": str(run_dir),
                "stdout": log_handle,
                "stderr": subprocess.STDOUT,
                "env": env,
            }
            if os.name == "posix":
                popen_kwargs["start_new_session"] = True
            child = subprocess.Popen([meta["dztraderd"]], **popen_kwargs)
        except OSError as exc:
            raise RuntimeFailure(f"failed to launch {meta['dztraderd']}: {exc}") from None
        finally:
            log_handle.close()

        stack_meta = {
            "pid": child.pid,
            "port": port,
            "base_url": base_url,
            "user": meta["user"],
            "home": str(home_dir),
            "run": str(run_dir),
            "build_dir": str(build_dir),
            "started_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        }
        _write_json(run_dir / "stack.json", stack_meta)

        # 6) health wait
        deadline = time.monotonic() + timeout
        ready = False
        while time.monotonic() < deadline:
            if stop_state["requested"] or (run_dir / "stop.request").exists():
                _stop_child_with_log(child, run_dir)
                child = None
                return EXIT_OK
            if child.poll() is not None:
                rc = child.returncode
                _emit(f"error: dztraderd exited early code={rc} (log: {log_path})")
                for line in _log_tail(log_path):
                    _emit(f"dztraderd.log: {line}")
                _cleanup_run_metadata(run_dir)
                child = None
                return EXIT_RUNTIME
            if probe_health(base_url):
                ready = True
                break
            time.sleep(HEALTH_POLL_INTERVAL)
        if not ready:
            if child.poll() is not None:
                rc = child.returncode
                _emit(f"error: dztraderd exited early code={rc} (log: {log_path})")
                for line in _log_tail(log_path):
                    _emit(f"dztraderd.log: {line}")
                _cleanup_run_metadata(run_dir)
                child = None
                return EXIT_RUNTIME
            _emit(f"error: health check timed out after {timeout:g}s base_url={base_url}")
            _stop_child_with_log(child, run_dir)
            child = None
            return EXIT_RUNTIME

        _emit(f"ready | base_url={base_url}")

        # 7) supervise in the foreground until child exit / stop.request / signal
        while True:
            if child.poll() is not None:
                rc = child.returncode
                _cleanup_run_metadata(run_dir)
                _emit(f"dztraderd exited code={rc}")
                child = None
                return EXIT_OK if rc == 0 else EXIT_RUNTIME
            if stop_state["requested"] or (run_dir / "stop.request").exists():
                break
            time.sleep(HEALTH_POLL_INTERVAL)
        _stop_child_with_log(child, run_dir)
        child = None
        return EXIT_OK
    finally:
        if child is not None and child.poll() is None:
            # Unexpected exception path: never leak the child process.
            try:
                _kill_child(child)
            except Exception:  # noqa: BLE001
                pass
            _cleanup_run_metadata(run_dir)
        _restore_stop_handlers(old_handlers)


def stop_stack(root, *, timeout=STOP_TIMEOUT, emit=None):
    """Stop a running isolated stack; returns 0 when stopped/not running."""
    root = Path(root).resolve()
    run_dir = _cache_subdir(root, RUN_DIR_NAME)
    stack_path = run_dir / "stack.json"
    stop_path = run_dir / "stop.request"
    if not stack_path.exists():
        if stop_path.exists():
            try:
                stop_path.unlink()
            except OSError:
                pass
        _emit("not running", emit)
        return EXIT_OK
    meta = read_stack(run_dir)
    if meta is None:
        _cleanup_run_metadata(run_dir)
        _emit("stopped (unreadable stack metadata removed)", emit)
        return EXIT_OK
    base_url = _meta_base_url(meta)
    try:
        stop_path.write_text(
            datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ") + "\n", encoding="utf-8"
        )
    except OSError as exc:
        raise RuntimeFailure(f"cannot write {stop_path}: {exc}") from None
    pid = meta.get("pid")
    if _pid_is_stack_process(pid):
        try:
            os.kill(pid, signal.SIGTERM)
        except OSError:
            pass
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if not stack_path.exists():
            _emit("stopped", emit)
            return EXIT_OK
        time.sleep(HEALTH_POLL_INTERVAL)
    if not base_url or not probe_health(base_url):
        _cleanup_run_metadata(run_dir)
        _emit(f"stopped (stale metadata cleaned) run={run_dir}", emit)
        return EXIT_OK
    raise RuntimeFailure(
        f"stack did not stop within {timeout:g}s and {base_url}/health is still reachable; "
        "no files were removed"
    )


def status_stack(root, *, emit=None):
    """Print stack state; exit 0 only when stack.json exists and /health is ok."""
    root = Path(root).resolve()
    run_dir = _cache_subdir(root, RUN_DIR_NAME)
    home_dir = _cache_subdir(root, HOME_DIR_NAME)
    stack_path = run_dir / "stack.json"
    if not stack_path.exists():
        _emit("not running", emit)
        _emit(f"home={home_dir} run={run_dir}", emit)
        return EXIT_PRECONDITION
    meta = read_stack(run_dir)
    if meta is None:
        _emit("state=stale", emit)
        _emit(f"home={home_dir} run={run_dir}", emit)
        _emit("health=unreachable", emit)
        return EXIT_PRECONDITION
    base_url = _meta_base_url(meta)
    healthy = bool(base_url) and probe_health(base_url)
    user, password = _read_webui_credentials(home_dir)
    if user is None:
        user = meta.get("user") if isinstance(meta.get("user"), str) else "admin"
    if password is None:
        password = "unknown"
    _emit(f"state={'running' if healthy else 'stale'}", emit)
    _emit(f"base_url={base_url or ''}", emit)
    _emit(f"user={user}", emit)
    _emit(f"pass={password}", emit)
    _emit(f"home={home_dir}", emit)
    _emit(f"run={run_dir}", emit)
    _emit(f"health={'ok' if healthy else 'unreachable'}", emit)
    return EXIT_OK if healthy else EXIT_PRECONDITION


def _read_webui_credentials(home_dir):
    path = Path(home_dir) / "configs" / "webui.json"
    try:
        cfg = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None, None
    if not isinstance(cfg, dict):
        return None, None
    admin = cfg.get("admin")
    if not isinstance(admin, dict):
        return None, None
    user = admin.get("username")
    password = admin.get("password")
    return (
        user if isinstance(user, str) else None,
        password if isinstance(password, str) else None,
    )


def clean_stack(root, *, timeout=STOP_TIMEOUT, emit=None):
    """Stop a running stack, then remove only verify_run and verify_home."""
    root = Path(root).resolve()
    run_dir = _cache_subdir(root, RUN_DIR_NAME)
    home_dir = _cache_subdir(root, HOME_DIR_NAME)
    stack_path = run_dir / "stack.json"
    if stack_path.exists():
        meta = read_stack(run_dir)
        if meta is None:
            _cleanup_run_metadata(run_dir)
        else:
            base_url = _meta_base_url(meta)
            healthy = bool(base_url) and probe_health(base_url)
            if healthy or _pid_is_stack_process(meta.get("pid")):
                # Running (or still starting): stop first; a failed stop leaves files intact.
                stop_stack(root, timeout=timeout, emit=emit)
            else:
                _cleanup_run_metadata(run_dir)
    _cleanup_run_metadata(run_dir)
    removed = []
    for name, target in ((RUN_DIR_NAME, run_dir), (HOME_DIR_NAME, home_dir)):
        if not target.exists():
            continue
        if target.is_symlink():
            # _cache_subdir already resolved symlinks, so this is defensive only.
            raise RuntimeFailure(f"refusing to remove symlink: {root / '.cache' / name}")
        shutil.rmtree(target)
        removed.append(str(target))
    if removed:
        _emit("removed " + " ".join(removed), emit)
    else:
        _emit("clean: nothing to remove", emit)
    return EXIT_OK


def main(argv=None):
    raw_argv = list(sys.argv[1:] if argv is None else argv)
    try:
        opts = parse_args(raw_argv)
    except UsageError as exc:
        _emit_error(str(exc))
        return EXIT_USAGE
    if opts.get("help"):
        sys.stdout.write(HELP_TEXT)
        return EXIT_OK
    root = default_root()
    try:
        command = opts["command"]
        if command == "start":
            return start_stack(root, opts)
        if command == "stop":
            return stop_stack(root, timeout=opts["timeout"])
        if command == "status":
            return status_stack(root)
        if command == "clean":
            return clean_stack(root)
        raise UsageError(f"unknown command: {command}")
    except UsageError as exc:
        _emit_error(str(exc))
        return EXIT_USAGE
    except PreconditionError as exc:
        _emit_error(str(exc))
        return EXIT_PRECONDITION
    except RuntimeFailure as exc:
        _emit_error(str(exc))
        return EXIT_RUNTIME
    except OSError as exc:
        _emit_error(str(exc))
        return EXIT_RUNTIME


if __name__ == "__main__":
    sys.exit(main())
