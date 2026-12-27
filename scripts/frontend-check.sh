#!/usr/bin/env bash
# frontend-check.sh — 前端五件套的**唯一实现**（type-check / lint / lint:css / test / gen:types 幂等）
#
# 为什么单独成脚本（#557 复盘）
# ----------------------------
# 纯前端票在 #557 里经历了 5 轮「改 → 全量门禁」的循环，每轮 `gate build + test + preflight`
# 约 545s，其中 `gate test` 的 158–170s 跑的是 4815 个 ctest 用例——**与改动零相关**（前端
# 的真实验证面是下面这五件套）。5 轮就是 ~23 分钟纯浪费，而这只是**一张**票。
#
# 因此把前端验证面做成一个可单独调用的入口：
#   - `gate.sh frontend`  → 内循环用（见 AGENTS.md §一.4，实测 ~85–100s），改一行看一眼
#   - `gate.sh preflight` → 收尾用（仍含前端，无需额外跑本脚本）
#
# **本脚本是唯一实现**：preflight.sh 的 check_frontend 调它，gate.sh frontend 也调它。
# 前端命令链只在这里写一份——两处各写一份，迟早只改一处（与 #289「denylist 只定义一处」
# 同一条理由）。
#
# 与 build / test 互斥（#1027）：五件套前取 `.cache/build.lock`（label=frontend，复用
# scripts/build-lock.sh），脚本退出即释放——避免与全量 C++ build 抢 CPU 导致
# DataView.spec.ts 的 5 s 绝对超时假红（flaky-tests 同文件两行同族登记：#850 / #1006）。
#
# 用法:
#   ./scripts/frontend-check.sh           # 五件套全跑（需要 node_modules）
#
# 退出码: 0=全绿, 1=有检查失败, 2=环境不满足（缺 npm / 缺 node_modules / node_modules 是符号链接 /
#        取不到构建锁：缺 flock 或锁文件不可写）
#
# 环境变量:
#   npm_config_cache   ~/.npm 不可写时由调用方或本脚本回退到 <repo>/.cache/npm

set -u -o pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FE="$ROOT/apps/webui/frontend"

case "${1:-}" in
    "") ;;
    -h|--help) sed -n '2,/^$/p' "$0"; exit 0 ;;
    *) echo "error: unknown option: $1" >&2; exit 2 ;;
esac

if ! command -v npm >/dev/null 2>&1; then
    echo "error: npm not found; install Node.js" >&2
    exit 2
fi

# `-L` 必须先判：`-d` 跟随符号链接，`ln -s <主仓>/node_modules` 会让 `-d` 为真而直接进
# 五件套——符号链接在这里不是「能用」，而是危险状态本身（`npm ci` 会清空链接目标，见 #480 / #471）。
if [ -L "$FE/node_modules" ]; then
    echo "error: $FE/node_modules is a symlink; worktrees must install deps locally (#480)" >&2
    echo "       npm ci would empty the link target (the main workspace's node_modules)" >&2
    echo "       fix: rm \"$FE/node_modules\" && cd \"$FE\" && npm ci" >&2
    exit 2
fi
if [ ! -d "$FE/node_modules" ]; then
    echo "error: $FE/node_modules missing" >&2
    echo "       install locally (worktrees must not share it via symlink, #480):" >&2
    echo "       cd \"$FE\" && npm ci" >&2
    exit 2
fi

# DSH workspace-write 沙箱下 ~/.npm 可能只读：回退到仓库内 cache（.cache/ 已 gitignore）
if [ -z "${npm_config_cache:-}" ]; then
    npm_cache_ok=0
    if mkdir -p "$HOME/.npm" 2>/dev/null &&
        touch "$HOME/.npm/.dz_fe_probe" 2>/dev/null; then
        npm_cache_ok=1
    fi
    rm -f "$HOME/.npm/.dz_fe_probe" 2>/dev/null || true
    if [ "$npm_cache_ok" -eq 0 ]; then
        export npm_config_cache="$ROOT/.cache/npm"
        mkdir -p "$npm_config_cache"
        echo "    note: ~/.npm is not writable; npm_config_cache=$npm_config_cache"
    fi
fi

# 与 build.sh / test.sh 共用同一把构建锁（.cache/build.lock，#1027）：叶子脚本自己取锁
# （见 build-lock.sh 注释：父进程持锁后再调叶子脚本会父子互等死锁），退出自动释放。
# 取锁失败是环境问题（无 flock / 无法建锁），按本脚本的退出码语义归 2。
# shellcheck source=scripts/build-lock.sh
. "$ROOT/scripts/build-lock.sh"
dz_acquire_build_lock "$ROOT" "frontend" || exit 2

cd "$FE" || exit 2

npm run type-check && npm run lint && npm run lint:css && npm test || exit 1

# generated.ts 新鲜度判据 = 「gen:types 是否幂等」，不是工作区与 git 索引/HEAD 的差异（#251/#281）。
types_file="$FE/src/types/generated.ts"
if [ ! -f "$types_file" ]; then
    echo "error: generated.ts missing; run ./scripts/build.sh to restore it" >&2
    exit 1
fi
hash_before="$(git hash-object -- "$types_file")"
npm run gen:types || exit 1
hash_after="$(git hash-object -- "$types_file")"
if [ "$hash_before" != "$hash_after" ]; then
    echo "error: generated.ts was stale and has just been regenerated; include it in the commit" >&2
    git diff --stat HEAD -- "$types_file" >&2 || true
    exit 1
fi

echo "frontend-check: OK (type-check / lint / lint:css / test / gen:types)"
