#!/usr/bin/env bash
# dztrader 项目 setup 脚本（Linux）
# 一键执行 conan install + cmake configure
#
# 用法:
#   ./scripts/setup.sh release        # Release（默认）
#   ./scripts/setup.sh debug          # Debug
#   ./scripts/setup.sh release --skip-configure  # 只装依赖不配置

set -euo pipefail

CONFIG="${1:-release}"
SKIP_CONFIGURE="${2:-}"

# 参数规范化
CONFIG=$(echo "$CONFIG" | tr '[:upper:]' '[:lower:]')
case "$CONFIG" in
    release|debug) ;;
    *)
        echo "Usage: $0 [release|debug] [--skip-configure]"
        echo "  release  Release 构建（默认）"
        echo "  debug    Debug 构建（自动 --build=missing）"
        exit 1
        ;;
esac

case "$SKIP_CONFIGURE" in
    --skip-configure|-s) SKIP_CONFIGURE=1 ;;
    "") SKIP_CONFIGURE=0 ;;
    *) echo "Unknown option: $SKIP_CONFIGURE"; exit 1 ;;
esac

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
mkdir -p "$REPO_ROOT/.cache"

# 分支名早检（#424 AC2）：`create_worktree` 的 `name` 写成 flat 的
# `fix-issue-411-today-position` 时，`.githooks/pre-push` 要到**实现完成后的推送**才拒绝。
# setup 是 worktree 里的第一条命令，在这里拦住并打印 `git branch -m` 修复命令
# （worktree 目录可不动）；`main` / detached HEAD（CI 的 pull_request 与 tag 检出）跳过。
# 只有「分支名不合规」（rc=1）才中止；环境类失败（rc=2：非 git 工作树、git 不可用）
# 降级为 warning——setup 本来容忍从 tarball 里构建（下面的 hooks 安装也是同理）。
check_branch_name() {
    local py="" rc=0
    if command -v python3 >/dev/null 2>&1; then
        py=python3
    elif command -v python >/dev/null 2>&1; then
        py=python
    else
        echo "warning: no python interpreter; branch name check skipped" >&2
        return 0
    fi
    "$py" "$REPO_ROOT/scripts/check_branch_name.py" --root "$REPO_ROOT" || rc=$?
    if [ "$rc" -eq 2 ]; then
        echo "warning: branch name check skipped (not a git work tree)" >&2
        return 0
    fi
    return "$rc"
}

check_branch_name

# 本地 git hooks（.githooks）：pre-commit 跑 staged 子集机械检查，pre-push 拦直推 main。
# 权威门禁仍是 preflight 与 CI；hooks 只是快速护栏（见 docs/development-checklist.md C 段）。
if [ ! -d "$REPO_ROOT/.githooks" ]; then
    echo "warning: .githooks not found; skip installing git hooks" >&2
elif ! git -C "$REPO_ROOT" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    echo "warning: not a git worktree; skip installing git hooks" >&2
elif git -C "$REPO_ROOT" config --local core.hooksPath .githooks; then
    echo "git hooks: core.hooksPath=.githooks"
else
    echo "warning: failed to install git hooks; continuing without hooks" >&2
fi

# git 推送凭据：本仓 remote 用 SSH，但 SSH agent 会间歇性失效（#246 实测同一会话里
# `Permission denied (publickey)` 9 次，而直接 `ssh -T git@github.com` 当时是通的）。
# 没有 HTTPS 回退时，唯一的出路是把 token 塞进 remote URL——那会把凭据写进
# `.git/config`（#246 实际发生过，事后人工清理）。gh 已登录的话，装好 credential
# helper 即可幂等获得 HTTPS 通道，`git push https://github.com/...` 直接就带凭据。
#
# 两处细节（都是 DSH 沙箱实测）：
#  - `gh auth setup-git` 写 `--global`（~/.gitconfig），沙箱下常见只读；失败时回退到
#    **仓库级** `credential.https://github.com.helper`，作用域小、同样够用。
#  - 从不碰 remote URL：用 SSH 时 remote 保持 `git@github.com:...`，HTTPS 只作为
#    显式 `git push https://github.com/<owner>/<repo>.git ...` 的回退通道。
setup_git_credentials() {
    command -v gh >/dev/null 2>&1 && gh auth status >/dev/null 2>&1 || {
        echo "note: gh not available or not logged in; skipping HTTPS credential helper"
        return 0
    }
    if gh auth setup-git --hostname github.com >/dev/null 2>&1; then
        echo "git credentials: gh credential helper installed for github.com"
        return 0
    fi
    if git -C "$REPO_ROOT" config credential.https://github.com.helper \
            '!gh auth git-credential' 2>/dev/null; then
        echo "git credentials: gh credential helper set at repo scope (global config not writable)"
    else
        echo "warning: could not install gh credential helper; HTTPS push fallback unavailable" >&2
    fi
}

setup_git_credentials

# ccache 的 CCACHE_DIR 需要每个调用 ccache 的 shell 自己导出（见 scripts/ccache-env.sh）
# shellcheck source=scripts/ccache-env.sh
. "$REPO_ROOT/scripts/ccache-env.sh"

# DSH workspace-write 沙箱下 ~/.conan2 可能只读：回退到**共享**仓库内 CONAN_HOME（.cache/ 已
# gitignore），避免 worktree setup 卡在权限申请上。共享目录按 git common dir 解析——否则每个
# 新 worktree 各自播种一份 1.8G 缓存并重编依赖（#465 复盘：#455 波 4 个 worktree 各自
# setup 一次，合计约 1.5–2 小时墙钟）。播种加 flock，防多 worktree 并发 setup 写坏缓存。
if [ -z "${CONAN_HOME:-}" ]; then
    conan_cache_ok=0
    if mkdir -p "$HOME/.conan2" 2>/dev/null && touch "$HOME/.conan2/.dz_setup_probe" 2>/dev/null; then
        conan_cache_ok=1
    fi
    rm -f "$HOME/.conan2/.dz_setup_probe" 2>/dev/null || true
    if [ "$conan_cache_ok" -eq 0 ]; then
        # 共享根与 ccache 共用 dz_resolve_shared_repo_root（同一套 git common dir 解析）。
        shared_root="$(dz_resolve_shared_repo_root "$REPO_ROOT")"
        if [ "$shared_root" != "$REPO_ROOT" ]; then
            echo "note: conan cache shared across worktrees via $shared_root/.cache/conan2" >&2
        else
            echo "warning: could not resolve shared repo root (non-git?); using $REPO_ROOT/.cache/conan2" >&2
        fi
        export CONAN_HOME="$shared_root/.cache/conan2"
        mkdir -p "$shared_root/.cache"
        if [ ! -d "$CONAN_HOME/p" ] && [ -d "$HOME/.conan2/p" ]; then
            seed_lock="$shared_root/.cache/conan-seed.lock"
            seed_held=0
            if command -v flock >/dev/null 2>&1; then
                if { exec 9>"$seed_lock"; flock 9; } 2>/dev/null; then
                    seed_held=1
                else
                    echo "warning: conan seed lock unavailable; seeding without lock" >&2
                fi
            fi
            # 拿锁后二次检查：等锁期间其它 worktree 可能已完成播种。
            if [ ! -d "$CONAN_HOME/p" ] && [ -d "$HOME/.conan2/p" ]; then
                echo "seeding conan cache from ~/.conan2 → $CONAN_HOME (shared across worktrees) ..." >&2
                cp -a "$HOME/.conan2/." "$CONAN_HOME"/ 2>/dev/null || true
            fi
            if [ "$seed_held" -eq 1 ]; then
                flock -u 9 2>/dev/null || true
            fi
        fi
        echo "warning: ~/.conan2 is not writable; using shared CONAN_HOME=$CONAN_HOME" >&2
    fi
fi

PROFILE="profiles/linux-gcc"
CONFIG_CAP=$(echo "$CONFIG" | sed 's/^./\U&/')
OUTPUT_FOLDER="build/linux/x86_64/$CONFIG_CAP"

echo "=== dztrader setup (Linux) ==="
echo "Config:        $CONFIG_CAP"
echo "Profile:       $PROFILE"
echo "OutputFolder:  $OUTPUT_FOLDER"
echo ""

# Step 1: conan install
echo "[1/2] conan install"
CONAN_ARGS=(
    install .
    -pr:b "$PROFILE"
    -pr:h "$PROFILE"
    --output-folder "$OUTPUT_FOLDER"
    --build=missing
)
if [ "$CONFIG" = "debug" ]; then
    CONAN_ARGS+=(-s build_type=Debug)
fi
echo "conan ${CONAN_ARGS[*]}"
cd "$REPO_ROOT"
conan "${CONAN_ARGS[@]}"

# Step 2: cmake configure
if [ "$SKIP_CONFIGURE" -eq 0 ]; then
    echo ""
    echo "[2/2] cmake configure"
    PRESET="linux-$CONFIG"
    # 本机有 ccache 时接入编译器缓存（同路径增量重建显著加速；**新 worktree 首建不加速**，
    # 缓存键含 worktree 绝对路径，跨 worktree 不命中，实测见 #634；Windows 走 setup.ps1 不涉及）
    CMAKE_EXTRA_ARGS=()
    EXPECT_CCACHE_LAUNCHER=0
    if command -v ccache >/dev/null 2>&1; then
        dz_export_ccache_env "$REPO_ROOT"
        if [ -w "$CCACHE_DIR" ]; then
            CMAKE_EXTRA_ARGS+=("-DCMAKE_CXX_COMPILER_LAUNCHER=ccache")
            EXPECT_CCACHE_LAUNCHER=1
            echo "ccache: enabled (CCACHE_DIR=$CCACHE_DIR)"
        else
            # 目录不可写时不要写 launcher：否则后续 build 每次调用 ccache 都会失败
            echo "warning: ccache cache dir is not writable ($CCACHE_DIR); ccache launcher disabled" >&2
        fi
    fi
    # 预发布标识透传（ADR 0038）：发布流水线设置 DZ_PRERELEASE=rc1，
    # 产物据此得到完整 SemVer "0.1.0-rc1"。本地不设 → 空串 → 正式版串。
    #
    # 必须**无条件**传参（即使为空）：DZ_PRERELEASE 是 CMake cache 变量，
    # 只在非空时传参会让上一次发布构建的 rc1 永久残留在 cache 里，
    # 导致后续所有本地构建都自称 "0.1.0-rc1"。
    CMAKE_EXTRA_ARGS+=("-DDZ_PRERELEASE=${DZ_PRERELEASE:-}")
    if [ -n "${DZ_PRERELEASE:-}" ]; then
        echo "prerelease: ${DZ_PRERELEASE}"
    fi
    echo "cmake --preset $PRESET"
    cmake --preset "$PRESET" "${CMAKE_EXTRA_ARGS[@]}"

    # ccache launcher 校验：曾出现过「configure 时传了 -DCMAKE_CXX_COMPILER_LAUNCHER=ccache，
    # 但那棵 build 树的 CMakeCache 里根本没有该变量」的配置漂移 —— 于是后续所有增量构建
    # 都在裸编，ccache 命中率归零且无人察觉（#168）。这里改成「写进去并复核」：
    # 仅在本次确实传了 launcher 时才要求能读回来（目录不可写的降级路径不算漂移）。
    if [ "$EXPECT_CCACHE_LAUNCHER" -eq 1 ]; then
        CACHE_FILE="$REPO_ROOT/$OUTPUT_FOLDER/CMakeCache.txt"
        CACHED_LAUNCHER=$(grep -E '^CMAKE_CXX_COMPILER_LAUNCHER:' "$CACHE_FILE" 2>/dev/null | cut -d= -f2- || true)
        if [ -n "$CACHED_LAUNCHER" ]; then
            echo "ccache: verified launcher=$CACHED_LAUNCHER (in CMakeCache)"
        else
            echo "error: launcher was passed but is missing from CMakeCache" >&2
            echo "       expected CMAKE_CXX_COMPILER_LAUNCHER in $CACHE_FILE" >&2
            echo "       rebuilds would silently bypass ccache" >&2
            exit 1
        fi
    fi

    # 拷贝 compile_commands.json 到项目根（clangd 用）
    CC="$REPO_ROOT/$OUTPUT_FOLDER/compile_commands.json"
    if [ -f "$CC" ]; then
        cp "$CC" "$REPO_ROOT/compile_commands.json"
        echo "compile_commands.json → 项目根（clangd）"
    fi
fi

echo ""
echo "=== Setup done ==="

if [ "$CONFIG" = "debug" ]; then
    echo ""
    echo "已配置 Debug（仅本地用途，不进门禁、禁止部署）"
    echo "注意: 切到 Debug 会触发 14 个依赖源码编译（ConanCenter 只有 Release 二进制）"
fi

echo ""
echo "Next steps:"
echo "  Build:  ./scripts/build.sh                    # 默认 Release"
echo "  Run:    ./scripts/run-dev.sh                  # build + install + 启动"
echo "  Stop:   ./scripts/run-dev.sh --stop"
echo "  Clean:  ./scripts/clean.sh"
echo ""
echo "Config 选择: 无参数即 Release。其他档显式给 preset:"
echo "  ./scripts/setup.sh debug                      # Debug（仅本地）"
echo "  cmake --preset linux-asan                     # ASan+UBSan（只从 build 树跑）"
