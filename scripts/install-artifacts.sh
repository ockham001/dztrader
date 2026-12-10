#!/usr/bin/env bash
# install-artifacts.sh — 把构建树安装成可部署产物，并分离调试符号
#
# 为什么需要（#168）：
#   Release 带 -g 后，二进制膨胀 3–6 倍（dzweb 16M → 103M，install/ 401M）。
#   直接 cmake --install --strip 虽能把体积降到 58M，但会**彻底丢弃行号**，
#   生产崩溃只剩函数名 —— 那正是当初加 -g 要解决的问题。
#
# 做法是 Linux 生态的标准分离方案：
#   1) 正常 install（保留调试信息）
#   2) 每个本项目自产 ELF 用 objcopy --only-keep-debug 抽出 <name>.debug
#   3) objcopy --strip-debug 压掉调试段
#   4) objcopy --add-gnu-debuglink 把 debuglink 写回二进制
#   => 部署目录 ~58M，符号文件单独躺在 <cfg>-debug-symbols/，addr2line/gdb 仍能
#      按 debuglink 找到行号。符号目录不在部署包路径内，不会被发出去。
#
# 厂商二进制必须逐字节不变（#771）：THIRD_PARTY_NOTICES.md 承诺「不修改厂商二进制」，
# 而上面三步都会改写 ELF 字节（--strip-debug 动符号表、--add-gnu-debuglink 加段）。
# 判据是机械的、不靠文件名名单：取 third_party/ 下全部文件的 SHA-256 集合（git 工作区
# 含已跟踪与未忽略的新文件；无 git 回退整目录扫描），install 树里的 ELF 若 SHA 命中集合
# 即视为厂商文件、原样跳过（新增厂商文件入库后自然生效）。
# 分离结束后对跳过的厂商文件重新算 SHA 并与 third_party/ 源文件比对，变化即非 0 退出。
#
# Windows 走另一条路（Q25=B 决定）：MSVC 的 .pdb 不进发布包，由 tag 流水线
# 单独归档。本脚本在 Windows/MSVC 下只做 install，不碰 PDB。
#
# 用法:
#   ./scripts/install-artifacts.sh [--config release|debug]
#
# 环境: Linux 侧需要 bash ≥ 4、objcopy（binutils）与 sha256sum（coreutils）。objcopy
#       缺失时降级为「不 strip 也不分离」并告警（此时也不会碰厂商二进制）。

set -euo pipefail

CONFIG="release"
while [ $# -gt 0 ]; do
    case "$1" in
        -c|--config) CONFIG="${2:?--config 需要参数}"; shift 2 ;;
        -h|--help)
            echo "Usage: $0 [--config release|debug]"
            exit 0
            ;;
        *) echo "Unknown option: $1" >&2; exit 1 ;;
    esac
done

CONFIG=$(echo "$CONFIG" | tr '[:upper:]' '[:lower:]')
case "$CONFIG" in
    release|debug) ;;
    *) echo "Error: config 必须是 release 或 debug" >&2; exit 1 ;;
esac

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CONFIG_CAP="$(echo "$CONFIG" | sed 's/^./\U&/')"

case "$(uname -s)" in
    Linux) PLATFORM="linux" ;;
    Darwin) PLATFORM="macos" ;;
    *)
        echo "error: unsupported platform | os=$(uname -s)" >&2
        exit 1
        ;;
esac

BUILD_DIR="$REPO_ROOT/build/$PLATFORM/x86_64/$CONFIG_CAP"
INSTALL_ROOT="$REPO_ROOT/install/$PLATFORM/x86_64/$CONFIG_CAP"
SYMBOLS_DIR="$REPO_ROOT/install/$PLATFORM/x86_64/${CONFIG_CAP}-debug-symbols"

if [ ! -d "$BUILD_DIR" ]; then
    echo "error: build dir not found | path=$BUILD_DIR" >&2
    echo "       run ./scripts/setup.sh $CONFIG && ./scripts/build.sh --config $CONFIG" >&2
    exit 1
fi

echo "[1/3] install → $INSTALL_ROOT"
cmake --install "$BUILD_DIR" >/dev/null

if ! command -v objcopy >/dev/null 2>&1; then
    echo "warning: objcopy not found (binutils); keeping full debug info in binaries" >&2
    echo "warning: install dir will be large (~400MB) and NOT stripped" >&2
    exit 0
fi

if [ "${BASH_VERSINFO[0]:-0}" -lt 4 ]; then
    echo "error: bash >= 4 required (associative arrays); current=${BASH_VERSION:-unknown}" >&2
    exit 1
fi
if ! command -v sha256sum >/dev/null 2>&1; then
    echo "error: sha256sum not found (coreutils); cannot guard vendor binaries" >&2
    exit 1
fi

# ---- 厂商二进制判据（#771）--------------------------------------------------
# SHA-256 → third_party/ 相对路径。install 树里的 ELF 命中集合即厂商文件、跳过分离。
# git 工作区取「已跟踪 + 未忽略的新文件」——已替换但尚未提交的新厂商 .so 也在集合内
# （升级窗口不留裸奔）；非 git 工作区（源码 tarball）回退为遍历 third_party/。
# 两者都是机械判据，没有人工文件名名单。
declare -A VENDOR_SRC=()
if git -C "$REPO_ROOT" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    while IFS= read -r -d '' rel; do
        src="$REPO_ROOT/$rel"
        [ -f "$src" ] || continue
        sha="$(sha256sum "$src" | cut -d' ' -f1)"
        [ -n "${VENDOR_SRC["$sha"]:-}" ] || VENDOR_SRC["$sha"]="$rel"
    done < <(git -C "$REPO_ROOT" ls-files -z --cached --others --exclude-standard -- third_party)
else
    echo "warning: not a git work tree; hashing third_party/ by directory scan" >&2
    while IFS= read -r -d '' src; do
        sha="$(sha256sum "$src" | cut -d' ' -f1)"
        [ -n "${VENDOR_SRC["$sha"]:-}" ] || VENDOR_SRC["$sha"]="${src#"$REPO_ROOT"/}"
    done < <(find "$REPO_ROOT/third_party" -type f -print0)
fi
if [ "${#VENDOR_SRC[@]}" -eq 0 ]; then
    echo "error: no third_party/ file hashes collected; refusing to strip (would rewrite vendor binaries)" >&2
    exit 1
fi

echo "[2/3] separate debug symbols → $SYMBOLS_DIR"
rm -rf "$SYMBOLS_DIR"
mkdir -p "$SYMBOLS_DIR"

# 只处理 install 产物里的 ELF（可执行文件与共享库）；厂商二进制原样跳过。
# 判定基于 cmake --install 之后 install 树的当前字节（而不是历史 install 树）。
split_count=0
vendor_kept=0
vendor_kept_paths=()
vendor_kept_sources=()
while IFS= read -r -d '' f; do
    if ! file -b "$f" 2>/dev/null | grep -q '^ELF'; then
        continue
    fi
    rel="${f#"$INSTALL_ROOT"/}"
    sha_before="$(sha256sum "$f" | cut -d' ' -f1)"
    vendor_rel="${VENDOR_SRC["$sha_before"]:-}"
    if [ -n "$vendor_rel" ]; then
        vendor_kept=$((vendor_kept + 1))
        vendor_kept_paths+=("$f")
        vendor_kept_sources+=("$vendor_rel")
        continue
    fi
    symbols="$SYMBOLS_DIR/$rel.debug"
    mkdir -p "$(dirname "$symbols")"

    # 抽调试信息 → 压掉调试段 → 写回 debuglink。
    # debuglink 记录的是**文件名**，查找位置是二进制同目录或同目录/.debug/。
    # 归档目录与部署目录不同，所以归档里另放一份 .debug/ 镜像布局：
    # 把 <SYMBOLS_DIR>/.debug/ 整棵拷到部署目录根即可让 debuglink 生效。
    if objcopy --only-keep-debug "$f" "$symbols" 2>/dev/null &&
       objcopy --strip-debug "$f" 2>/dev/null &&
       objcopy --add-gnu-debuglink="$symbols" "$f" 2>/dev/null; then
        split_count=$((split_count + 1))
    else
        echo "warning: failed to split debug info | path=$rel" >&2
        rm -f "$symbols"
    fi
done < <(find "$INSTALL_ROOT" -type f -print0)

# 厂商二进制对账（#771）：改写前后 SHA 必须一致，且与 third_party/ 源文件相同。
# 任何不一致都意味着「不修改厂商二进制」的承诺被破坏 —— 报出路径并非 0 退出。
guard_failed=0
if [ "${#vendor_kept_paths[@]}" -gt 0 ]; then
    for i in "${!vendor_kept_paths[@]}"; do
        f="${vendor_kept_paths[$i]}"
        src="$REPO_ROOT/${vendor_kept_sources[$i]}"
        actual="$(sha256sum "$f" | cut -d' ' -f1)"
        expected="$(sha256sum "$src" | cut -d' ' -f1)"
        if [ "$actual" != "$expected" ]; then
            echo "error: vendor binary was modified | path=${f#"$INSTALL_ROOT"/} source=${vendor_kept_sources[$i]} expected_sha256=$expected actual_sha256=$actual" >&2
            guard_failed=1
        fi
    done
fi
if [ "$guard_failed" -ne 0 ]; then
    echo "error: vendor binary guard failed; install tree must not rewrite third_party/ binaries" >&2
    exit 1
fi

echo "[3/3] done | split=$split_count vendor_kept=$vendor_kept deploy=$(du -sh "$INSTALL_ROOT" | cut -f1) symbols=$(du -sh "$SYMBOLS_DIR" | cut -f1)"
echo ""
echo "部署包:   $INSTALL_ROOT"
echo "符号归档: $SYMBOLS_DIR"
echo ""
echo "崩溃分析:"
echo "  addr2line -e \"$SYMBOLS_DIR/<binary-path>.debug\" -f -C 0x<addr>"
echo "  或把 $SYMBOLS_DIR 下的 .debug 平铺到部署目录旁的 .debug/ 子目录，"
echo "  再 addr2line -e <binary>（debuglink 会自动找到）"
