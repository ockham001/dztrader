#!/bin/bash
# 调试启动脚本：build → install → 从 install 目录启动 master
#
# 为什么先 install 再启动（#168）：
#   build/ 是中间产物目录，二进制在那里会被下次构建重链；Windows 上这会导致
#   LNK1168（文件被运行中的进程占用），Linux 上虽因链接器先 unlink 而侥幸成功，
#   但「跑的是哪一版」就说不清了。install/ 是唯一产物源：运行、部署、打包同源。
#
# DZTRADER_HOME 默认 <repo>/.dztrader_dev；已设置则尊重调用方，但值必须是绝对路径
# （相对值在 dz* 进程启动时即失败，不按 cwd 归一化；并行跑多个栈时直接
# DZTRADER_HOME=/abs/path ./scripts/run-dev.sh，不需要额外参数）。
#
# 用法:
#   ./scripts/run-dev.sh                # build + install + 启动
#   ./scripts/run-dev.sh --no-build     # 跳过 build/install，直接启动
#   ./scripts/run-dev.sh --stop         # 只停目标 DZTRADER_HOME 的 dev 栈
#   ./scripts/run-dev.sh --stop --all   # 全局停栈逃生口（不分 home/路径，慎用）
#
# 停栈作用域（#1152）：--stop 默认只停 DZTRADER_HOME 等于目标 home 的 dev 栈进程
# （目标 home = 已导出的 DZTRADER_HOME，默认 <repo>/.dztrader_dev；比较前去掉尾 `/`，
# 带/不带尾斜杠视为同一 home）。候选进程（comm 或 argv0 basename 为 dztraderd、dzweb、
# dzsysmon、dzmd_*、dztd_*、stg_*）逐个读 /proc/<pid>/environ：只有 DZTRADER_HOME
# 归一化后等于目标 home 才发 SIGTERM；属于其它 home（.cache/verify_run 隔离栈、其它
# worktree）或无法证明归属（environ 不可读/未设 DZTRADER_HOME）一律不杀，仅打印提示。
# --all 仅可与 --stop 同用：保留旧按名全局停栈行为，并打印醒目警告。
# 默认构建路径的停栈预检同样按 home 归类：只停目标 home 的 master；他栈/无法证明归属
# 的 master 只提示并继续构建。
# 等待预算与残留：SIGTERM 后默认最多等 12s（覆盖 master 优雅退出 10s 硬超时；不升级
# SIGKILL）。若目标 home 仍有残留：打印 warning（含 remaining=N）并返回非零——--stop
# 退出 1；构建预检中止 build/install；均不打印「已停止」。无残留才打印「已停止」并 rc=0。
# 测试钩子：DZ_RUN_DEV_STOP_WAIT_SEC（正整数秒）可覆盖上述等待上限（缺省/非法回 12）；仅测试用。
# 停栈后复核口径：pgrep -x dztraderd / pgrep -x dzweb（不要 pgrep -f，会命中自身命令行）。
# DSH 每个 bash 调用是独立 PID namespace：跨调用看不到别的 namespace 的进程，
# --stop 只能看到当前 namespace 内可证归属的进程（「查不到」不等于没在跑）。
#
# 启动前比对 install/<plat>/<arch>/<cfg>/BUILD_INFO 与当前 HEAD（#515）：不一致或缺失时
# 打 warning（含两侧 commit 与 built_at）并提示重建，**不阻断启动**——旧产物仍可启动，
# 但「跑的是哪一版」必须可见。校验逻辑在 scripts/check_build_info.py。

set -euo pipefail

BUILD=1
STOP=0
STOP_ALL=0

while [ $# -gt 0 ]; do
    case "$1" in
        --no-build) BUILD=0; shift ;;
        --stop) STOP=1; shift ;;
        --all) STOP_ALL=1; shift ;;
        -h|--help)
            echo "Usage: $0 [--no-build] [--stop [--all]]"
            echo "  默认: build + install + 启动 master"
            echo "  --no-build: 跳过 build/install，直接启动"
            echo "  --stop: 只停 DZTRADER_HOME 等于目标 home 的 dev 栈进程"
            echo "  --all: 仅与 --stop 同用；全局停栈逃生口（按名停止所有 dev 栈，不分 home/路径）"
            echo "  DZTRADER_HOME 已设置时尊重调用方（必须是绝对路径；默认 <repo>/.dztrader_dev；带/不带尾斜杠视为同一 home）"
            echo "  停栈复核: pgrep -x dztraderd / pgrep -x dzweb（勿用 pgrep -f）"
            echo "  DSH: 每个 bash 调用是独立 PID namespace；--stop 只能看到当前 namespace 内可证归属的进程"
            exit 0
            ;;
        *) echo "错误: 未知参数 $1" >&2; exit 1 ;;
    esac
done

if [ "$STOP_ALL" -eq 1 ] && [ "$STOP" -eq 0 ]; then
    echo "错误: --all 仅可与 --stop 同用；全局停栈请显式执行: $0 --stop --all" >&2
    exit 1
fi

project_root="$(cd "$(dirname "$0")/.." && pwd)"
install_dir="$project_root/install/linux/x86_64/Release"
exe="$install_dir/dztraderd"

# DZTRADER_HOME 必须在任何 dz* 可执行文件之前设置（含 --cleanup-orphans）：
# 漏设会让进程在真实 home 下建 shm/db/configs（AGENTS.md 硬门禁 2）。
# 优先尊重调用方已设置的值：并行跑多个栈时靠它隔离。
export DZTRADER_HOME="${DZTRADER_HOME:-$project_root/.dztrader_dev}"

# home 归一化（去尾 `/`；根 `/` 保留）：调用方带/不带尾斜杠视为同一 home。
normalize_home() {
    local h="${1:-}"
    if [ -z "$h" ]; then
        printf ''
        return 0
    fi
    while [ "$h" != "/" ] && [ "${h%/}" != "$h" ]; do
        h="${h%/}"
    done
    printf '%s' "$h"
}

TARGET_HOME_NORM="$(normalize_home "$DZTRADER_HOME")"

# 旧 --stop 按名停止的候选集合（#1152：停栈范围收紧后仍沿用同一批候选名）。
# comm 可能被内核截断到 15 字符（长 dzmd_*/dztd_*/stg_* 名称），用前缀匹配兜住；
# 身份只看 comm 与 argv0 basename，不扫描整个命令行（避免命中命令行里提到进程名的
# shell/脚本自身——旧 pkill -f 的坑）。
is_stack_process_name() {
    case "${1:-}" in
        dztraderd|dzweb|dzsysmon|dzmd_*|dztd_*|stg_*) return 0 ;;
        *) return 1 ;;
    esac
}

is_master_process_name() {
    case "${1:-}" in
        dztraderd) return 0 ;;
        *) return 1 ;;
    esac
}

proc_comm() {
    local pid="$1" comm=""
    comm="$(cat "/proc/$pid/comm" 2>/dev/null || true)"
    comm="${comm%$'\n'}"
    printf '%s' "$comm"
}

proc_argv0_basename() {
    local pid="$1" argv0=""
    { IFS= read -r -d '' argv0 < "/proc/$pid/cmdline"; } 2>/dev/null || true
    if [ -z "$argv0" ]; then
        return 1
    fi
    printf '%s' "${argv0##*/}"
}

# 取候选进程名（mode=stack：dev 栈候选集合；mode=master：仅 dztraderd）；
# 先看 comm 再看 argv0 basename；未命中返回 1。
proc_candidate_name() {
    local pid="$1" mode="$2" comm="" argv0=""
    comm="$(proc_comm "$pid" || true)"
    if [ "$mode" = "master" ]; then
        if is_master_process_name "$comm"; then
            printf '%s' "$comm"
            return 0
        fi
    elif is_stack_process_name "$comm"; then
        printf '%s' "$comm"
        return 0
    fi
    argv0="$(proc_argv0_basename "$pid" || true)"
    if [ "$mode" = "master" ]; then
        if is_master_process_name "$argv0"; then
            printf '%s' "$argv0"
            return 0
        fi
    elif is_stack_process_name "$argv0"; then
        printf '%s' "$argv0"
        return 0
    fi
    return 1
}

# 从 /proc/<pid>/environ（NUL 分隔）取 DZTRADER_HOME；读不到或未设/为空返回 1。
proc_home() {
    local pid="$1" entry="" raw="" value=""
    raw="$( { tr '\0' '\n' < "/proc/$pid/environ"; } 2>/dev/null || true )"
    if [ -z "$raw" ]; then
        return 1
    fi
    while IFS= read -r entry; do
        case "$entry" in
            DZTRADER_HOME=*)
                value="${entry#DZTRADER_HOME=}"
                if [ -z "$value" ]; then
                    return 1
                fi
                printf '%s' "$value"
                return 0
                ;;
        esac
    done <<< "$raw"
    return 1
}

# 进程是否仍存活（僵尸视为已退出；避免等待循环被未收割的子进程挂住）。
pid_is_alive() {
    local pid="$1" stat=""
    if ! kill -0 "$pid" 2>/dev/null; then
        return 1
    fi
    stat="$(cat "/proc/$pid/stat" 2>/dev/null || true)"
    if [ -n "$stat" ]; then
        stat="${stat##*) }"
        case "$stat" in
            Z*) return 1 ;;
        esac
    fi
    return 0
}

# 归类一个候选进程（mode=stack|master）：输出 <target|other|unknown>\t<name>\t<home>；
# 非候选/已退出返回 1。
classify_pid() {
    local pid="$1" mode="$2" name="" home=""
    if ! pid_is_alive "$pid"; then
        return 1
    fi
    name="$(proc_candidate_name "$pid" "$mode" || true)"
    if [ -z "$name" ]; then
        return 1
    fi
    if home="$(proc_home "$pid")"; then
        if [ "$(normalize_home "$home")" = "$TARGET_HOME_NORM" ]; then
            printf 'target\t%s\t%s' "$name" "$home"
        else
            printf 'other\t%s\t%s' "$name" "$home"
        fi
    else
        printf 'unknown\t%s\t' "$name"
    fi
    return 0
}

# 只停 DZTRADER_HOME 等于目标 home 的 dev 栈进程（#1152）。
# 顺序：扫描目标候选并 SIGTERM → 等待退出（默认最多 12s，不升级 SIGKILL）→
# 目标 home 的 --cleanup-orphans（只操作目标 home 的 children.db：读取并清空 children 表，
# 不碰其它 home）→ 复核；有残留返回 1 且不打印「已停止」，无残留返回 0。
stop_target_home() {
    local p pid info kind name home
    local target_count=0 other_count=0 unknown_count=0 remaining=0
    local -a target_pids=()

    for p in /proc/[0-9]*; do
        if [ ! -d "$p" ]; then
            continue
        fi
        pid="${p#/proc/}"
        if [ "$pid" = "1" ] || [ "$pid" = "$$" ]; then
            continue
        fi
        info="$(classify_pid "$pid" stack || true)"
        if [ -z "$info" ]; then
            continue
        fi
        kind="${info%%$'\t'*}"
        name="${info#*$'\t'}"
        name="${name%%$'\t'*}"
        home="${info##*$'\t'}"
        case "$kind" in
            target)
                target_pids+=("$pid")
                target_count=$((target_count + 1))
                echo "停止目标 home 栈进程 | pid=$pid name=$name home=$home"
                ;;
            other)
                other_count=$((other_count + 1))
                echo "跳过其它 home 栈进程（不杀） | pid=$pid name=$name home=$home"
                ;;
            *)
                unknown_count=$((unknown_count + 1))
                echo "跳过无法证明归属的进程（未设 DZTRADER_HOME 或 environ 不可读，不杀） | pid=$pid name=$name"
                ;;
        esac
    done

    for pid in ${target_pids[@]+"${target_pids[@]}"}; do
        kill -TERM "$pid" 2>/dev/null || true
    done

    # 等待目标进程退出（默认最多 12s，覆盖 master 优雅退出 10s 硬超时；0.1s 轮询；
    # 沿用旧默认 SIGTERM，不升级 SIGKILL）。测试钩子 DZ_RUN_DEV_STOP_WAIT_SEC 覆盖上限。
    local wait_sec=12 wait_raw="${DZ_RUN_DEV_STOP_WAIT_SEC:-}"
    case "$wait_raw" in
        ''|*[!0-9]*) wait_sec=12 ;;
        *)
            if [ "$wait_raw" -ge 1 ]; then
                wait_sec="$wait_raw"
            else
                wait_sec=12
            fi
            ;;
    esac
    local waited=0 any_alive=0
    while [ "$waited" -lt "$((wait_sec * 10))" ]; do
        any_alive=0
        if [ "${#target_pids[@]}" -gt 0 ]; then
            for pid in "${target_pids[@]}"; do
                if pid_is_alive "$pid"; then
                    any_alive=1
                    break
                fi
            done
        fi
        if [ "$any_alive" -eq 0 ]; then
            break
        fi
        sleep 0.1
        waited=$((waited + 1))
    done

    if [ "$target_count" -eq 0 ]; then
        echo "未发现目标 home 的 dev 栈进程 | home=$DZTRADER_HOME"
    fi

    if [ -f "$exe" ]; then
        # cleanup-orphans 仍以目标 DZTRADER_HOME 运行：只操作目标 home 的 children.db
        # （读取并清空 children 表），不碰其它 home 的 children.db/子进程。
        echo "清理目标 home 孤儿进程 | home=$DZTRADER_HOME"
        "$exe" --cleanup-orphans 2>/dev/null || true
    else
        echo "提示: 未找到 $exe，跳过 --cleanup-orphans"
    fi

    # 复核：目标 home 仍存活的候选（等待超时后未退出；不升级 SIGKILL）。
    for p in /proc/[0-9]*; do
        if [ ! -d "$p" ]; then
            continue
        fi
        pid="${p#/proc/}"
        if [ "$pid" = "1" ] || [ "$pid" = "$$" ]; then
            continue
        fi
        info="$(classify_pid "$pid" stack || true)"
        if [ -z "$info" ]; then
            continue
        fi
        kind="${info%%$'\t'*}"
        if [ "$kind" != "target" ]; then
            continue
        fi
        name="${info#*$'\t'}"
        name="${name%%$'\t'*}"
        home="${info##*$'\t'}"
        remaining=$((remaining + 1))
        echo "复核: 目标 home 进程仍存活 | pid=$pid name=$name home=$home"
    done

    echo "停栈汇总: home=$DZTRADER_HOME target=$target_count skipped_other_home=$other_count skipped_unknown=$unknown_count remaining=$remaining"
    echo "复核口径: pgrep -x dztraderd / pgrep -x dzweb（勿用 pgrep -f）"
    echo "注意: DSH 每个 bash 调用是独立 PID namespace；跨调用看不到别的 namespace 的进程，--stop 只能看到当前 namespace 内可证归属的进程"
    if [ "$remaining" -gt 0 ]; then
        echo "warning: 目标 home 的 dev 栈未停干净 | home=$DZTRADER_HOME remaining=$remaining（已发 SIGTERM，未升级 SIGKILL）"
        return 1
    fi
    echo "已停止"
    return 0
}

# --stop：默认只停目标 home 的 dev 栈（#1152）；--stop --all 是旧的全局逃生口。
if [ "$STOP" -eq 1 ]; then
    if [ "$STOP_ALL" -eq 1 ]; then
        echo "警告: --stop --all 是全局停栈逃生口：不分 DZTRADER_HOME / 项目路径，会停止所有同名 dev 栈进程（含隔离验证栈与其它 worktree）"
        echo "警告: 只停目标 home 请用: $0 --stop"
        if [ -f "$exe" ]; then
            echo "停止 master 并清理孤儿进程..."
            "$exe" --cleanup-orphans 2>/dev/null || true
        fi
        # 旧的全局按名停止逻辑（#1152 之前的默认行为），仅保留在此显式逃生口：
        # 用 pkill -x（精确匹配进程名）而不是 pkill -f（匹配整个命令行）：
        # -f 会命中「命令行里提到 dztraderd 的其他进程」——包括本脚本自身
        # （因此曾出现 --stop 把自己杀掉、后续步骤全部丢失的问题）。
        for name in dztraderd dzweb dzmd_ctp dztd_ctp dzsysmon stg_demo; do
            pkill -x "$name" 2>/dev/null || true
        done
        # 网关/策略可能有带后缀的其他实现（dzmd_xxx / dztd_xxx / stg_xxx），
        # 用 -f 但限定「路径以 /<前缀> 开头」，避免误伤命令行文本。
        pkill -f '/dzmd_[a-z0-9_]*$' 2>/dev/null || true
        pkill -f '/dztd_[a-z0-9_]*$' 2>/dev/null || true
        pkill -f '/stg_[a-z0-9_]*$' 2>/dev/null || true
        echo "已停止（全局 --all）"
        exit 0
    fi
    stop_rc=0
    stop_target_home || stop_rc=$?
    exit "$stop_rc"
fi

if [ "$BUILD" -eq 1 ]; then
    # 构建必须停在 install 之前：install 会替换 install/ 下的文件，
    # 而正在运行的进程栈还占着这些文件（尤其 web/ 目录是逐文件写入的）。
    # 先停栈 → 再 install → 再启动，避免读到半更新状态。
    # 预检按 home 归类（#1152）：只停目标 home 的 master；其它 home（.cache/verify_run
    # 隔离栈 / 其它 worktree）与无法证明归属的 master 只提示、不停，继续构建。
    target_masters=0
    for p in /proc/[0-9]*; do
        if [ ! -d "$p" ]; then
            continue
        fi
        pid="${p#/proc/}"
        if [ "$pid" = "1" ] || [ "$pid" = "$$" ]; then
            continue
        fi
        info="$(classify_pid "$pid" master || true)"
        if [ -z "$info" ]; then
            continue
        fi
        kind="${info%%$'\t'*}"
        name="${info#*$'\t'}"
        name="${name%%$'\t'*}"
        home="${info##*$'\t'}"
        case "$kind" in
            target)
                target_masters=$((target_masters + 1))
                echo "检测到目标 home 的 master 正在运行 | pid=$pid name=$name home=$home"
                ;;
            other)
                echo "提示: 检测到其它 home/worktree 的 master（不停他栈，继续构建） | pid=$pid name=$name home=$home"
                ;;
            *)
                echo "提示: 检测到无法证明归属的 master（不停，继续构建） | pid=$pid name=$name"
                ;;
        esac
    done
    if [ "$target_masters" -gt 0 ]; then
        echo "检测到目标 home 的 master 正在运行，只停目标栈再重建（避免 install 覆盖运行中的文件）"
        stop_rc=0
        stop_target_home || stop_rc=$?
        if [ "$stop_rc" -ne 0 ]; then
            echo "错误: 目标 home 的 dev 栈未停干净，中止构建（避免 install 覆盖运行中文件）；请复核后重试: $0 --stop" >&2
            exit 1
        fi
    fi

    "$(dirname "$0")/build.sh"

    # install + 分离调试符号（部署包 ~65M，符号单独归档）
    "$(dirname "$0")/install-artifacts.sh"
fi

if [ ! -f "$exe" ]; then
    echo "错误: 可执行文件不存在: $exe" >&2
    echo "请先运行: ./scripts/setup.sh release && ./scripts/build.sh" >&2
    exit 1
fi

# 构建身份校验（#515）：install 树里的二进制/前端是否对应当前 HEAD。
# 背景（#508 关单时实测）：install/ 产物原先没有任何 commit 标识，只能靠 mtime/sha256
# 手工推断，结论是宿主栈跑着旧二进制、前端静态文件却已被刷新——新旧混用难以解释。
# 只 warning 不阻断（issue #515 AC2）：旧产物仍可启动，但「跑的是哪一版」必须可见。
# --no-build 时尤其重要：build 树、install 树都可能停在旧提交。
check_build_identity() {
    local py=""
    if command -v python3 >/dev/null 2>&1; then
        py=python3
    elif command -v python >/dev/null 2>&1; then
        py=python
    else
        echo "warning: no python interpreter; build identity check skipped" >&2
        return 0
    fi
    local rc=0
    "$py" "$project_root/scripts/check_build_info.py" check \
        --info "$install_dir/BUILD_INFO" --repo "$project_root" || rc=$?
    # 结论行（ok/stale/missing/unknown）始终打出来：这份日志就是「启动栈含新二进制」的取证。
    if [ "$rc" -ne 0 ]; then
        echo "warning: install tree does not match HEAD; the running stack may be stale" >&2
    fi
    # 校验永不阻断启动（#515 AC2）：check_build_info 的退出码只用于日志分类。
    return 0
}

check_build_identity

echo "启动 master | home=$DZTRADER_HOME exe=$exe"
exec "$exe"
