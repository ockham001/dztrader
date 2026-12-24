#!/usr/bin/env bash
# verify-stack.sh — thin launcher for the tracked isolated verification stack (#1135).
#
# Usage:
#   ./scripts/verify-stack.sh <start|stop|status|clean> [options]
#   ./scripts/verify-stack.sh --help
#
# All behavior, options, environment variables and exit codes are documented in
# `scripts/verify_stack.py --help` (the single maintenance place).  This wrapper only
# locates the project root and picks a Python interpreter:
#   $PYTHON (if set) -> python3 -> python; none found -> stderr error + exit 3.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

if [ -n "${PYTHON:-}" ]; then
    PY="$PYTHON"
    if ! command -v "$PY" >/dev/null 2>&1 && [ ! -x "$PY" ]; then
        printf 'verify-stack: error: PYTHON=%s is not an executable interpreter\n' "$PY" >&2
        exit 3
    fi
elif command -v python3 >/dev/null 2>&1; then
    PY="python3"
elif command -v python >/dev/null 2>&1; then
    PY="python"
else
    printf 'verify-stack: error: no python interpreter found (set PYTHON, or install python3)\n' >&2
    exit 3
fi

exec "$PY" "$ROOT/scripts/verify_stack.py" "$@"
