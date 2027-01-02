#!/usr/bin/env bash
# preflight.sh — 提交前本地门禁的唯一入口（Linux）
#
# 覆盖：日志格式 / clang-format 21.x / 文档链接（含活跃文档里反引号路径**与代码符号**的
#       存在性，以及 apps/libs 源码注释里显式契约 §N 引用的目标存在性）/ 测试可移植性+
#       临时目录隔离 / 共享测试头登记（#284，§5.4 索引的确定性校验）/ MSVC hazard lint /
#       内置 nlohmann/json 版本一致性 / third_party/ctp vendored 清单一致性（#782，
#       scripts/vendor_ctp.py --check）/ third_party/gm vendored 清单一致性（#814，
#       scripts/vendor_gm.py --check）/ 假 CTP 库 stub 新鲜度（Trader + MD 头）与「同一目标不得混链真实 CTP
#       运行库与假 CTP 库」机械检查（#906 / #1129，scripts/gen_fake_ctp_stubs.py --check /
#       scripts/check_ctp_link_split.py，ADR 0085）/ ci-log 错误模式（#200）/ gtest 发现超时纪律
#       （#227）/ commit subject（#265）/ push-scope 自测（#265）/ 门禁脚本参数自测
#       （#281，build.sh/test.sh 重复 flag 必须累积）/ Windows CI 预算分档（#267）/
#       CI 排障入口自测（#618：ci-log 证据判定与回退夹具、wait-ci --status --jobs /
#       --new-run 状态机 / #710 的 --evidence 取证表与 --rerun-job 单 job 重跑状态机）/
#       孤儿导出（#274）/ CI 快路径分类（#289，与 ci.yml scope job 共用一份 denylist）/
#       SYSMON 指标键集合（#309，4 处数据副本 + snapshot_builder 的 15 分支镜像）/ push 纪律
#       （#309，push-ticket.sh 的 scope+验证标记+md 锁定+push 串联）/ md 生产锁定确认标记
#       （#480，push-ticket.sh 对 apps/ctp/md 改动的硬前置）/ 审查验证标记（#289，pre-push
#       读取）/ 建 PR 守卫（#504，pr-create.sh 把标题/正文 auto-close 校验串进 gh pr create）/
#       PR 正文 auto-close 守卫（#316 AC4，与提交标题共用 check_commit_subject.py）/
#       门禁分槽 + 票型放行判定（#316 AC2，scripts/gate_status.py，pre-push 共用）/
#       构建身份比对逻辑（#515，check_build_info.py 的 commit/HEAD 判定与 run-dev 接线）/
#       生产二进制 ELF 动态段形态（#765，NEEDED 裸文件名 + RPATH + 无 RUNPATH）/
#       收尾唯一入口（#617，closeout.sh 把台账/授权/验证标记/push/PR/auto-merge 串成一条
#       默认拒绝的路径）/ 开票守卫（#617，issue-create.sh 在 gh issue create 前校验
#       「## 拍板记录」+ AC）/ ADR 不可变性（#687 起，判据于 #951 收紧，check_adr_immutable.py：
#       ADR 只许在文末新增段，正文段不可增删改，仅 Status 段豁免）/ GLOSSARY 避免词显式词表机械
#       检查（#915，scripts/check_glossary_avoid_terms.py）/ 交易库 schema 版本/表数文档
#       漂移检查（#952，scripts/check_td_schema_docs.py：真相源 libs/tdstore）/
#       toast 白名单字面站点计数（#1329，scripts/check_toast_whitelist.py：复用契约
#       `git grep -nE '/\*popup=\*/true' -- apps libs ':!*test*' ':!*spec*'` 口径 + 契约
#       计数锚点）/ 前端源码 import 必须声明 direct dependency（#1414，
#       scripts/check_frontend_import_deps.py：只读扫描 apps/webui/frontend/src 的静态/动态
#       import 与 require 说明符，按包名比对 frontend/package.json 四个 direct dependency
#       字段，未声明报 file:line + 包名）/ 前端五件套。
#       MSVC 侧失败（Windows 头顺序、C4101、公开 SDK 头里的弃用 CRT 调用等）
#       Linux 编译器拦不到，由 scripts/check_msvc_hazards.py 做源码级 lint；
#       conanfile.py 与内置 JSON 单头的版本漂移由 scripts/check_json_vendor_version.py 拦住。
# CI 的 linux job 复用同一脚本的 C 段（--c-only），避免门禁命令在
# 人工 prompt、development-checklist 与 ci.yml 三处漂移。
#
# **步骤清单的唯一真相源是本脚本的 `run_step` 行**（#289 AC7）：`--help` 直接打印全部
# 步骤名与数量。AGENTS.md / ticket-closeout.md / development-checklist.md 只留指针——
# 手抄副本漏一项就会让终轮验证判 FAIL（#284 实测）。
#
# 用法:
#   ./scripts/preflight.sh              # 全量（C 段 + 前端；需要 node_modules）
#   ./scripts/preflight.sh --c-only     # 只跑 C 段（CI 用，不需要 node_modules）
#   ./scripts/preflight.sh --only <step>[,<step>...]
#                                       # 只跑**名字含该子串**的步骤（可重复 / 逗号分隔）
#   ./scripts/preflight.sh --from <step>
#                                       # 从名字含该子串的步骤（首个匹配）起跑到末尾
#   ./scripts/preflight.sh --help
#
# 步骤选择（--only / --from）只供**本地迭代**：最终收尾仍必须整轮运行——push 放行读的是
# `./scripts/gate.sh preflight` 的**整轮**记录（scripts/gate_status.py 按票型读分命令槽），
# 部分运行不构成证据。对应地，`gate.sh preflight` 带 --only / --from 时**不写**
# `.cache/gate/last-status-preflight` 放行槽位（否则部分检查会授权全量推送，与 #316 AC2
# 修的「ledger 覆盖 build 红」是同一类闭环漏洞）。
# 选择口径：
#   - 子串匹配的是**步骤名**（本脚本 `run_step` 的第一个参数），区分大小写；不必抄全名；
#   - `--only` 可重复 / 逗号分隔多个，命中任一即跑；`--only` 与 `--from` 互斥（同时给
#     语义有歧义，直接 exit 2）；
#   - 子串不匹配任何步骤 → exit 2，并列出全部可选步骤名（从本脚本的 run_step 行提取）；
#   - 与 `--c-only` 组合时取**交集**：`--c-only` 始终表示「不跑前端阶段」，即使 --only
#     显式命中前端那一步；交集为空（一步都不跑）→ exit 2，不给 0 步的假绿。
#
# 退出码: 0=全绿, 1=有检查失败（失败行/日志保留子工具原始 rc，如 FAILED (rc=123, 8s)）,
#         2=环境不满足（缺工具/缺 node_modules；含步骤子工具返回 2）/ 步骤选择无效
#
# 环境变量:
#   PYTHON          python 解释器（默认自动找 python3，再回退 python）
#   CLANG_FORMAT    clang-format 可执行文件（默认自动找 clang-format-21 / clang-format）

set -u -o pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

C_ONLY=0
# 步骤选择（#633 C7）：ONLY_PATS 是子串列表，FROM_PAT 是单个子串；两者互斥。
ONLY_PATS=()
FROM_PAT=""
SELECTION=0

# 打印本脚本文档头（第 2 行到第一个空行）——与 `--help` 一致。
print_help() {
    sed -n '2,/^$/p' "$0"
    # 步骤清单从**本脚本自身**提取（#289 AC7）：覆盖清单原先在 AGENTS / closeout /
    # checklist 三处手抄，漏一项就让终轮验证判 FAIL（#284 实测多耗 229s + 作废 150s
    # 机时）。这里只留一个可执行真相源，文档改为指针，不再逐项枚举。
    # 匹配允许缩进：前端阶段那一步在 `if [ "$C_ONLY" -eq 0 ]` 里；只认 `run_step "`
    # 形态，不把 `run_step() {` 的函数定义行算成步骤。
    STEP_COUNT="$(grep -cE '^[[:space:]]*run_step "' "$0")"
    printf '\n步骤（从本脚本的 run_step 提取，共 %s 步；--c-only 不含前端阶段）:\n' \
        "$STEP_COUNT"
    grep -oE '^[[:space:]]*run_step "[^"]+"' "$0" |
        sed 's/^[[:space:]]*run_step "/  - /; s/"$//'
}

# 从脚本自身提取全部步骤名（列表唯一真相源，不在这里抄一份名单）。
read_step_names() {
    STEP_NAMES=()
    local step_name
    while IFS= read -r step_name; do
        STEP_NAMES+=("$step_name")
    done < <(grep -oE '^[[:space:]]*run_step "[^"]+"' "$0" |
        sed 's/^[[:space:]]*run_step "//; s/"$//')
}

# 列出可选步骤（`--only/--from` 无效时给用户可操作的信息，不用翻脚本猜）。
list_available_steps() {
    local step_name
    read_step_names
    printf 'available steps (%d, from this script'"'"'s run_step lines):\n' \
        "${#STEP_NAMES[@]}" >&2
    for step_name in "${STEP_NAMES[@]}"; do
        printf '  - %s\n' "$step_name" >&2
    done
}

# 子串测试：$1 是步骤名，$2 是用户给的子串（区分大小写，口径见文档头）。
step_name_matches() {
    case "$1" in
        *"$2"*) return 0 ;;
    esac
    return 1
}

while [ $# -gt 0 ]; do
    case "$1" in
        --c-only) C_ONLY=1; shift ;;
        --only|--from)
            opt="$1"
            if [ $# -lt 2 ]; then
                echo "error: $opt needs a step name (or a substring of one)" >&2
                exit 2
            fi
            if [ -z "$2" ]; then
                echo "error: $opt needs a non-empty step name" >&2
                exit 2
            fi
            if [ "$opt" = "--from" ]; then
                if [ -n "$FROM_PAT" ]; then
                    echo "error: --from given more than once (use one substring)" >&2
                    exit 2
                fi
                FROM_PAT="$2"
            else
                # 逗号分隔多个（"clang-format, docs links"）：逐段去首尾空白后再入列表。
                IFS=',' read -r -a _only_parts <<<"$2"
                for _part in "${_only_parts[@]}"; do
                    _part="${_part#"${_part%%[![:space:]]*}"}"
                    _part="${_part%"${_part##*[![:space:]]}"}"
                    if [ -z "$_part" ]; then
                        echo "error: --only got an empty step name in: $2" >&2
                        exit 2
                    fi
                    ONLY_PATS+=("$_part")
                done
            fi
            shift 2
            ;;
        -h|--help)
            print_help
            exit 0
            ;;
        *) echo "error: unknown option: $1" >&2; exit 1 ;;
    esac
done

if [ "${#ONLY_PATS[@]}" -gt 0 ] && [ -n "$FROM_PAT" ]; then
    # 同时给两者时语义有歧义（并集 / 交叠区间？），直接拒绝而不是偷偷选一种。
    echo "error: --only and --from are mutually exclusive (run one selection mode per call)" >&2
    exit 2
fi
if [ "${#ONLY_PATS[@]}" -gt 0 ] || [ -n "$FROM_PAT" ]; then
    SELECTION=1
fi
# 选择器自身的校验：每个子串都必须至少命中一个步骤，否则报错并列出全部可选步骤。
# 这一步在任何检查执行前完成——拼错的步骤名不该先跑完别的再失败。
if [ "$SELECTION" -eq 1 ]; then
    read_step_names
    _pats=("${ONLY_PATS[@]}")
    if [ -n "$FROM_PAT" ]; then
        _pats=("$FROM_PAT")
    fi
    for _pat in "${_pats[@]}"; do
        _hit=0
        for _name in "${STEP_NAMES[@]}"; do
            if step_name_matches "$_name" "$_pat"; then
                _hit=1
                break
            fi
        done
        if [ "$_hit" -eq 0 ]; then
            _flag="--only"
            if [ -n "$FROM_PAT" ]; then
                _flag="--from"
            fi
            printf 'error: %s matched no step: %s (steps are matched by substring)\n' \
                "$_flag" "$_pat" >&2
            list_available_steps
            exit 2
        fi
    done
fi

START=$(date +%s)
STEP=0        # 实际执行（并计入汇总）的步数
STEP_SEEN=0   # 本次调用走到的步数（含被跳过的；用于 --from 定位与 N/M 汇总）
FROM_ARMED=0

# 本步骤是否被 --only / --from 选中（只在 SELECTION=1 时被调用）。
# `--from` 靠调用顺序惰性定位：走到第一个名字命中的步骤即"上膛"，此后全部选中——
# 不需要预知步骤顺序，也不需要复制一份步骤序号表。
step_selected() {
    local name="$1" pat
    if [ "${#ONLY_PATS[@]}" -gt 0 ]; then
        for pat in "${ONLY_PATS[@]}"; do
            step_name_matches "$name" "$pat" && return 0
        done
        return 1
    fi
    if [ "$FROM_ARMED" -eq 0 ] && step_name_matches "$name" "$FROM_PAT"; then
        FROM_ARMED=1
    fi
    [ "$FROM_ARMED" -eq 1 ]
}

# 供汇总行使用的选择描述（`--only a,b` / `--from c`），避免在打印处再分支拼串。
selection_desc() {
    if [ -n "$FROM_PAT" ]; then
        printf -- '--from %s' "$FROM_PAT"
        return
    fi
    local joined="" pat
    for pat in "${ONLY_PATS[@]}"; do
        joined="${joined:+$joined,}$pat"
    done
    printf -- '--only %s' "$joined"
}

run_step() {
    local name="$1"
    shift
    STEP_SEEN=$((STEP_SEEN + 1))
    # 步骤选择的**唯一**实现点：每条 `run_step "name" func` 调用逐行保持原样，
    # 所以 `--help` 的 grep 提取与 scripts/tests/test_preflight_chaining.py 的
    # 步骤清单审计都不受影响（#633 C7）。被跳过的步骤不占 STEP 计数——汇总里
    # "all N checks passed" 的 N 才是真正执行过的步数。
    # （#687 起不再在这里手抄步数：原先写的「30 条」在加入第 31/32 步时就地过期，
    #   而真实步数由 `--help` 从 run_step 行提取，这里写数字只会漂移。）
    if [ "$SELECTION" -eq 1 ] && ! step_selected "$name"; then
        printf '[skip] %s\n' "$name"
        return 0
    fi
    STEP=$((STEP + 1))
    printf '[%d] %s\n' "$STEP" "$name"
    local t0
    t0=$(date +%s)
    "$@"
    local rc=$?
    if [ "$rc" -eq 0 ]; then
        printf '    ok (%ss)\n' "$(( $(date +%s) - t0 ))"
    else
        # #1143：对外退出码按头部 0/1/2 契约归一：步骤返回 2 是环境/用法错误（如
        # frontend-check 缺 node_modules）→ 保持 2；其余非零（如 clang-format 经
        # xargs 的 123）→ 归一为 1。子工具原始 rc 保留在失败行里，排障仍能分辨具体
        # 来源，且不把非零吞成 0。
        printf '    FAILED (rc=%s, %ss)\n' "$rc" "$(( $(date +%s) - t0 ))" >&2
        if [ "$rc" -eq 2 ]; then
            exit 2
        fi
        exit 1
    fi
}

# ---- 工具解析 -------------------------------------------------------------

if [ -n "${PYTHON:-}" ]; then
    :
elif command -v python3 >/dev/null 2>&1; then
    PYTHON=python3
elif command -v python >/dev/null 2>&1; then
    PYTHON=python
else
    echo "error: no python interpreter found (python3/python)" >&2
    exit 2
fi

CF="${CLANG_FORMAT:-}"
if [ -z "$CF" ]; then
    for candidate in clang-format-21 clang-format; do
        if command -v "$candidate" >/dev/null 2>&1; then
            CF=$(command -v "$candidate")
            break
        fi
    done
fi
if [ -z "$CF" ]; then
    echo "error: clang-format 21.x not found; install it or set CLANG_FORMAT" >&2
    exit 2
fi
CF_VERSION="$("$CF" --version 2>&1 | head -n 1)"
case "$CF_VERSION" in
    *"clang-format version 21."*) ;;
    *)
        echo "error: need clang-format 21.x, got: $CF_VERSION" >&2
        exit 2
        ;;
esac

# ---- C 段 ----------------------------------------------------------------

check_log_format() {
    # 先跑规则自测（#266）：R6「自由文本 k=v 必须双引号」的边界是实测出来的——
    # 第一版把 `reason=` 也纳入，而它同时用于枚举标识符（reason=negative_volume），
    # 直接让 8 个 bar_strategy 测试变红。selftest 用正/反样本锁住这条边界，
    # 防止后续有人「顺手把 reason 加回去」。显式串联：`set -u -o pipefail` 没有 -e。
    "$PYTHON" scripts/check_log_format.py --selftest || return $?
    # 扫描面含 strategies/（#215）：策略代码与 libs/strategy_api 同属一个诊断面，
    # 原先只扫 apps/ libs/ 会让策略自己的 stderr 文案整片掉出门禁。
    "$PYTHON" scripts/check_log_format.py apps/ libs/ strategies/
}

check_clang_format() {
    find libs apps \( -name '*.h' -o -name '*.cpp' \) -print0 |
        xargs -0 "$CF" --dry-run --Werror
}

check_docs_links() {
    # 先跑检查器自测：保证「缺失符号必报 / 白名单豁免 / 代码块忽略 / 路径检查不回退 /
    # 源码注释契约引用（缺失契约或小节必报、字符串与代码不算注释）」等形态仍被拦住，
    # 再扫真实文档与源码注释（#191、#213、#221）。
    # 必须显式串联（`|| return $?`）：`set -u -o pipefail` 没有 `-e`，自测失败会被下一条
    # 命令的退出码覆盖，门禁变恒真。
    "$PYTHON" scripts/check_docs_links.py --selftest || return $?
    "$PYTHON" scripts/check_docs_links.py
}

check_glossary_avoid_terms() {
    # GLOSSARY 避免词机械检查（#915）：#906 首轮 Standards 唯一 BLOCKING 是术语漂移
    # （17 处把 GLOSSARY.md 定义的「假 CTP 库」写成 `_避免_` 旧称）。检查器只机械
    # 拦截脚本 ENFORCED 显式词表里的高信号避免词，其余 `_避免_` 词仍靠人工核对；
    # 另含代码路径限定词表 CODE_PATH_ENFORCED（#1081，仅 apps/ libs/ strategies/）；
    # 扫 tracked 文本文件，豁免 GLOSSARY.md 的 `_避免_` 行本身。
    # 先跑自测（命中报红 / 豁免 / 不误报 / 0 命中绿 / 排除项），再扫真实仓库。
    # 显式串联：`set -u -o pipefail` 没有 `-e`，自测失败会被后一条的 0 覆盖。
    "$PYTHON" scripts/check_glossary_avoid_terms.py --selftest || return $?
    "$PYTHON" scripts/check_glossary_avoid_terms.py
}

check_td_schema_docs() {
    # 交易库 schema 版本/表数文档漂移检查（#952）：#933 把 trade.db 升到新版本/表数却漏改
    # GLOSSARY 的「交易库」词条，Standards BLOCKING + Spec AC8 FAIL 同时命中。真相源从
    # libs/tdstore（kTdSchemaVersion 与 tables()）机械读取、不硬编码；扫描当前态文档
    # （GLOSSARY.md / README.md / docs/**，排除 ADR/归档目录），豁免判据与 allowlist 只
    # 维护在脚本头 docstring。
    # 先跑自测（正/反样本、历史/allowlist 豁免、真相源跟随），再扫真实文档。
    # 显式串联：`set -u -o pipefail` 没有 `-e`，自测失败会被后一条的 0 覆盖。
    "$PYTHON" scripts/check_td_schema_docs.py --selftest || return $?
    "$PYTHON" scripts/check_td_schema_docs.py
}

check_toast_whitelist() {
    # toast 白名单字面站点计数（#1329）：契约 `docs/frame_contracts/notify-ui.md`
    # 「toast 白名单 / 可审查的写法 / 计数口径」把白名单定义成单条 grep 不变量——
    # `git grep -nE '/\*popup=\*/true' -- apps libs ':!*test*' ':!*spec*'` 命中数恰好等于
    # 契约声明的当前树计数（表 A + 表 B + 表 C）。#1310 文档 L2 实测注释里写出整串
    # 字面 `/*popup=*/true` 会让计数 25→26，当时只靠人工预警拦下；本步把它机械化。
    # 契约锚点（`当前树 N 处字面站点` + `计数口径` 行 `命中 **N**`）、命中行输出格式与
    # 退出码只在脚本头 docstring 维护，这里不重抄。
    # 先跑自测（一致 / 注释多一处 26≠25 / 少一处 / 文档计数不符 / 锚点缺失 / 锚点冲突 /
    # test+spec 排除 / 契约缺失 / root 无效），再扫真实树。
    # 显式串联：`set -u -o pipefail` 没有 `-e`，自测失败会被后一条的 0 覆盖。
    "$PYTHON" "$ROOT/scripts/check_toast_whitelist.py" --selftest || return $?
    "$PYTHON" "$ROOT/scripts/check_toast_whitelist.py"
}

check_frontend_import_deps() {
    # 前端 import direct dependency（#1414）：#1373 审查发现源码直接 import 了只经
    # `codemirror` 传递提升的 `@codemirror/view` / `@lezer/highlight`，package.json 未声明，
    # 而 vue-tsc / vite / npm ci 全绿——这类形状只能靠机械检查兜底。扫描
    # apps/webui/frontend/src 的静态 import / 动态 import() / require()，按包名比对
    # frontend/package.json 的 dependencies / devDependencies / optionalDependencies /
    # peerDependencies；忽略相对路径、@/ 别名、node: 内建、/ 绝对资源。口径、输出格式与
    # 退出码只在脚本头 docstring 维护，这里不重抄。
    # 先跑自测（#1373 正/反形状、忽略项、scoped 子路径、动态 import、注释/模板不误报、
    # .vue 仅 script 块、错误输入 exit 2 等），再扫真实树。
    # 显式串联：`set -u -o pipefail` 没有 `-e`，自测失败会被后一条的 0 覆盖。
    "$PYTHON" "$ROOT/scripts/check_frontend_import_deps.py" --selftest || return $?
    "$PYTHON" "$ROOT/scripts/check_frontend_import_deps.py"
}

check_test_portability() {
    # 先跑检查器自测：保证已知绕过形态（多级路径 / (ec) 重载 / 折行 / 固定通道名）
    # 仍被拦住，再扫真实测试文件（#136）。
    # 显式串联（#289 AC1）：`set -u -o pipefail` 没有 -e，自测失败会被后一条命令的 0
    # 覆盖，step 打印 ok 而检查器已坏——同一失效形态在 #281/#284 修过 3 处，这是漏网。
    # 由 scripts/tests/test_preflight_chaining.py 做静态审计，防再引入。
    "$PYTHON" scripts/check_test_portability.py --selftest || return $?
    "$PYTHON" scripts/check_test_portability.py
}

check_shared_test_headers() {
    # 共享测试头登记（#284 AC4）：§5.4 的索引原本是手工台账——新写一个测试头、两个以上
    # 测试 .cpp 包含它，却忘了同一次提交登记，编译与测试全绿（#281 审查 B2 因此被判
    # BLOCKING）。检查器扫 apps/libs 下任意 tests/ 目录（含嵌套）的 *.h，按 basename
    # 统计测试 .cpp 使用者；使用者 >=2 且未登记（也没有显式豁免标记）即红。
    # 先跑自测（登记绿 / 未登记红 / 单一用途忽略 / 豁免标记绿 / 表格缺失 / 多路径行），
    # 再扫真实树。显式串联：`set -u -o pipefail` 没有 `-e`，自测失败会被后一条的 0 覆盖。
    "$PYTHON" scripts/check_shared_test_headers.py --selftest || return $?
    "$PYTHON" scripts/check_shared_test_headers.py
}

check_msvc_hazards() {
    "$PYTHON" scripts/check_msvc_hazards.py
}

check_json_vendor_version() {
    # 先跑自测（改了 conanfile 忘改内置单头 / 改了单头忘改记录等形态仍被拦住），
    # 再校验真实三方一致性（ADR 0026 决策 6 的机器化，#154）。
    # 两条命令必须显式串联：run_step 的形态是「调用一个函数、取它的 $?」，而
    # `set -u -o pipefail` 没有 `-e` —— 少写 `|| return` 时自测的失败会被后一条
    # 命令的 0 覆盖，门禁变恒真（实测：selftest rc=1 → step rc=0 → 仍然打印 ok）。
    "$PYTHON" scripts/check_json_vendor_version.py --selftest || return $?
    "$PYTHON" scripts/check_json_vendor_version.py
}

check_openctp_vendored() {
    # openctp TTS vendored 逐文件 SHA 守卫（#764）：third_party/openctp/tts/ 的 11 个文件
    # （3 个二进制 + 两平台各 4 个头文件）由 VENDORED.md 清单锁定。纯 Python 读哈希，
    # 不依赖 readelf / nm / dumpbin / 解压工具，所以能跑在构建之前（CI 里 preflight 先于
    # 构建）。先跑自测（临时目录注入已知违例：文件缺失 / 多出文件 / SHA 不匹配 / 记录格式
    # 非法 / 文本编码——#780 起 R4 含 encoding 三类 + 合法负例，共 14 cases），再校验真实
    # 仓库。显式串联：`set -u -o pipefail` 没有 `-e`，自测失败会被后一条的 0 覆盖
    # （#281/#284/#289 修过的同形态）。
    "$PYTHON" "$ROOT/scripts/check_openctp_vendored.py" --selftest || return $?
    "$PYTHON" "$ROOT/scripts/check_openctp_vendored.py" --check
}

check_vendor_ctp() {
    # third_party/ctp/ vendored 发布包守卫（#782）：18 个厂商文件（.h / .so / .dll / .lib /
    # error.xml 等）由 third_party/ctp/VENDORED.md 清单锁定，此前只有手工跑
    # `scripts/vendor_ctp.py --check`，CI 与 push 门禁都拦不住文件/记录漂移（#780 登记的
    # 验证缺口）。升级（--sync）仍走人工流程；这里先跑自测（注入文件缺失 / SHA 漂移 / CRLF /
    # BOM / XML 声明 / 记录字段等已知违例并验证 sync 路径），再校验真实仓库。显式串联：
    # `set -u -o pipefail` 没有 `-e`，自测失败会被后一条的 0 覆盖（#281/#284/#289 同形态）。
    "$PYTHON" "$ROOT/scripts/vendor_ctp.py" --selftest || return $?
    "$PYTHON" "$ROOT/scripts/vendor_ctp.py" --check
}

check_vendor_gm() {
    # third_party/gm/ vendored 发布包守卫（#814）：17 个厂商文件（4 头文件 × 两平台 +
    # linux 4 个 .so + windows win64 5 个 .dll/.lib）由 third_party/gm/VENDORED.md 清单锁定。
    # 与 ctp 同形态：升级（--sync）仍走人工流程；这里先跑自测（文件缺失 / SHA 漂移 / CRLF /
    # BOM / 非法字节 / 记录字段 / 两个发布包的 sync 端到端与幂等），再校验真实仓库。显式串联：
    # `set -u -o pipefail` 没有 `-e`，自测失败会被后一条的 0 覆盖（#281/#284/#289 同形态）。
    "$PYTHON" "$ROOT/scripts/vendor_gm.py" --selftest || return $?
    "$PYTHON" "$ROOT/scripts/vendor_gm.py" --check
}

check_fake_ctp_library() {
    # 假 CTP 库（#906 / #1129 / ADR 0085）：两条机械守卫 + 各自自测。
    # 1) scripts/gen_fake_ctp_stubs.py --check：仓库内生成 stub 必须与真实厂商头的
    #    CThostFtdcTraderApi / CThostFtdcMdApi 纯虚方法全集一致（官方 Trader / MD 头；
    #    手写 + 生成覆盖全集，计数以 --check 输出为准）；厂商头升级后忘重生成会在此报红
    #    （编译期假类变抽象是第二道防线）。
    # 2) scripts/check_ctp_link_split.py：同一 CMake 目标不得同时链真实 CTP 交易运行库
    #    （dztd_ctp_api / dztd_ctp_tts_api / 裸 thosttraderapi_se）与假交易库 dztd_ctp_fake，
    #    也不得同时链真实 CTP 行情运行库（dzmd_ctp_api / 裸 thostmduserapi_se）与假行情库
    #    dzmd_ctp_fake（静态解析 target_link_libraries 闭包）。
    # 显式串联：`set -u -o pipefail` 没有 `-e`，自测失败不能被后一条的 0 覆盖。
    "$PYTHON" "$ROOT/scripts/gen_fake_ctp_stubs.py" --selftest || return $?
    "$PYTHON" "$ROOT/scripts/gen_fake_ctp_stubs.py" --check || return $?
    "$PYTHON" "$ROOT/scripts/check_ctp_link_split.py" --selftest || return $?
    "$PYTHON" "$ROOT/scripts/check_ctp_link_split.py"
}

check_ci_log_pattern() {
    # ci-log.sh 的 ERROR_PATTERN 是「CI 红类别登记表」：漏掉一类错误会让整条排查链
    # 退化成翻几十 MB 日志（#200 实测多耗约 28 分钟），过宽则被 env dump 噪声占满窗口
    # 把真根因挤出 head -120（SCCACHE_*_ERROR 命中裸 `ERROR:`）。
    # 内置「必须命中 / 必须不命中」样本，改模式时先红后绿；--selftest 不联网、不需要
    # gh 登录态，可在 preflight 安全运行。
    # #618 起 selftest 还覆盖证据判定本身（正常 artifact 快路径 / 206 B 被覆盖的 artifact
    # 回退 job 日志 / artifact 缺失 / 无证据不得 exit 0 / --json），夹具照 run 47146065653
    # 的真实形态构造。
    "$ROOT/scripts/ci-log.sh" --selftest
}

check_wait_ci_jobs() {
    # wait-ci.sh 的 --status --jobs / --new-run（#618）：前者是 job 级单次快照（复盘里
    # 手写 `gh api runs/<id>/jobs` 轮询 91 次的替代入口），后者解决「刚 push 就查、命中
    # 上一个 commit 的旧 run」的竞态。#710 起还覆盖 --evidence（只读取证表：run/head/
    # attempt、逐 job 的 job databaseId/conclusion/ran/失败 step + rerun 命令）与
    # --rerun-job（重跑已绿单 job：先等 run 结束 → 取当前 attempt 的 job id → rerun →
    # 等该 job 结论，逐次记录）。这些都是状态机 + 时序逻辑，靠真实 CI 验证一轮要 10+ 分钟，
    # 而错判会把 agent 引回手写轮询；selftest 用假 gh/git 的响应序列钉住，不联网。
    "$ROOT/scripts/wait-ci.sh" --selftest
}

check_gtest_discovery_timeout() {
    # gtest 用例发现超时纪律（#227）：Windows CI 已两次因 CMake 默认 5 秒发现超时
    # 与改动无关地变红（run 40856647679 / 41167289411）。CMake 没有全局超时变量，
    # 只能靠「所有注册都走 dz_add_test()」来保证不漏参数，本检查器就是这条纪律的机器守卫。
    # 先跑自测（直接调用 / 宏内漏参数 / 默认值被改小三种形态仍被拦住），再扫真实文件。
    # 同样显式串联：`set -u -o pipefail` 没有 `-e`，自测失败会被后一条的 0 覆盖。
    "$PYTHON" scripts/check_gtest_discovery_timeout.py --selftest || return $?
    "$PYTHON" scripts/check_gtest_discovery_timeout.py
}

check_commit_subject() {
    # 提交标题形态（#265）：`fix: #246 x` 既是 check-push-scope 要求的「含票号」，
    # 又是 GitHub 的 closing keyword 形态 —— PR 合并即提前关闭 issue，导致 §6 的
    # 关闭评论被静默丢弃（#246/#260/#243 实测）。票号应写进作用域 `fix(#246): ...`。
    # #316 AC4 把同一个正则扩到 **PR 正文**（`--pr-body-file`）：上一波 3 个
    # PR 正文写了 `Closes #N`（#313/#314/#315），#301 的关闭评论因此被 GitHub 吞掉。
    # 正文守卫的 CI 侧是 `.github/workflows/pr-body.yml`（本脚本只跑自测，不读真实 PR）。
    "$PYTHON" scripts/check_commit_subject.py --selftest
}

check_gate_status() {
    # 门禁分槽 + 票型放行判定（#316 AC2）：build / test / preflight / ledger 各写一份
    # `.cache/gate/last-status-<cmd>`，`.githooks/pre-push` 调 `scripts/gate_status.py check`
    # 按票型（ci_scope.py 的 fast/full）读对应槽位——代码票要 build+test、纯文档/脚本票要
    # preflight，ledger 永不参与放行（旧实现所有子命令写同一个槽、hook 不看 cmd，于是
    # `gate ledger` 必然绿能覆盖掉 build 的红）。selftest 在临时 git 仓库复现三态
    # （ledger 绿+build 红同 HEAD → 拒绝 / 记录停在旧 HEAD → 只警告 / 纯文档票 preflight 绿
    # → 放行），不碰工作区；`gate.sh --selftest` **内部已调** `gate_status.py --selftest`
    # 并另跑分槽写入的端到端，所以这里只调 gate.sh 这一次，不重复调用同一自测。
    "$ROOT/scripts/gate.sh" --selftest
}

check_push_scope_selftest() {
    # check-push-scope.sh 的 BASE 解析兜底（#265）：无上游 / 上游是 URL / 上游正常
    # 三种形态 + 票号匹配正则。历史 bug 是 `@{u}` 解析失败时 git **打印字面量**，
    # `|| true` 吞掉退出码后报出误导性的 "base ref not found: @{u}"（#246 实测 2 次）。
    "$ROOT/scripts/check-push-scope.sh" --selftest
}

check_script_args() {
    # 门禁脚本参数解析自测（#281）：`TARGET="${2:?}"` / `TEST_NAME="${2:?}"` 是覆盖式赋值，
    # 重复传 flag 只有最后一个生效且退出码 0——#250 实测 7 个 target 只构建了 1 个，
    # `gate: OK build` 假绿。已有两道机械防线（#190 verdict + last-status、#75/#81 管道）
    # 都只覆盖**管道**，不覆盖**参数**，这是同一失败类别里未被覆盖的入口。
    # selftest 用假 cmake/ctest/flock 断言真实构造出的命令行包含全部 flag 值；
    # 实现改回「只留最后一个」时多 target / 多 test-name 用例立刻红。
    "$PYTHON" "$ROOT/scripts/tests/test_script_args.py" --selftest
}

check_orphan_exports() {
    # 孤儿导出（#274）：本仓的收敛手法是「抽共用模块 + 保留旧名转发」，这个手法天然生产
    # 死定义，而两处现有护栏都不管——`noUnusedLocals` 不查 `export`，C++ 头文件里未使用的
    # `inline constexpr` 编译器不告警。实测复发 4 处、全靠 reviewer 事后抓出（#246 孤儿函数；
    # #248 两个零消费者常量别名，最后一处到第 2 轮只读验证才发现）。
    # 先跑自测（死定义 / 别名回归 / 过度导出分级 / 测试与 .vue 引用 / C++ / 排除项），
    # 再扫真实树。二级「过度导出」只打 note 不失败（不是死代码，按 AGENTS 改动纪律不删）。
    "$PYTHON" scripts/check_orphan_exports.py --selftest || return $?
    "$PYTHON" scripts/check_orphan_exports.py
}

check_include_hygiene() {
    # include 卫生（#685）：C++ 没有 `-Wunused-include`，本仓也没有任何机械防线，于是
    # 「include 了但没人用」只能靠 review 人肉抓，同一会话里两个方向各踩过一次
    # （#678 把还在用的 `<stdexcept>` 删了靠传递包含侥幸编过；#682 五处 `<chrono>`
    # 变成孤儿没删）。
    # 判据是**编译器自证**：删掉这行 include，用 compile_commands.json 里的真实参数重做
    # `-fsyntax-only`，还编得过才算多余；再叠一道「正文有该头规范符号则不报」的闸挡住
    # 传递包含的合法使用（`<utility>` 的 `std::move` 几乎到处都能编过）。
    # 先跑自测（正/反样本），再扫真实树。存量由 scripts/include_hygiene_baseline.txt
    # 豁免（只许收缩），新增违规才红。
    "$PYTHON" scripts/check_include_hygiene.py --selftest || return $?
    "$PYTHON" scripts/check_include_hygiene.py
}

check_ci_budget() {
    # Windows CI 墙钟分档口径（#267）：档位边界与预算由真实 PR 数据校准，改错了会让
    # 「CI 绿」这个信号失真（#260 的单一 ≤15min 目标就把 35min 的正常大改动判成失败）。
    # 先跑自测（8 条档位样本 + 预算单调性 + #263 回归），再跑 unittest 套件，
    # 最后用当前分支的真实 diff 报一次档位——只输出信息、不判定（没有实测墙钟可比）。
    "$PYTHON" "$ROOT/scripts/ci_budget.py" --selftest || return $?

    # unittest 的退出码必须显式取：写成 `cmd | tail -2` 时 `$?` 是 tail 的（兄弟检查器
    # 都显式串联）。这里先整体捕获输出再判退出码，失败时把完整输出打到 stderr——只留
    # `tail` 会把失败用例名丢掉，排查时等于没有信息。
    local ut_out ut_rc
    ut_out="$("$PYTHON" -m unittest discover -s "$ROOT/scripts/tests" 2>&1)"
    ut_rc=$?
    if [ "$ut_rc" -ne 0 ]; then
        printf '%s\n' "$ut_out" >&2
        return "$ut_rc"
    fi
    # 成功时只留最后一行（OK），避免刷屏；失败已在上面整段打到 stderr。
    printf '%s\n' "$ut_out" | tail -1

    # 三点（merge-base）而非两点：main 前进后两点会把无关提交算进改动规模。
    "$PYTHON" "$ROOT/scripts/ci_budget.py" --from-git "origin/main...HEAD" 2>/dev/null || true
}

check_ci_scope() {
    # CI 快路径分类器（#289 AC3）：denylist（C/C++ 源、构建系统、前端、workflow、构建脚本）
    # 单一定义在 scripts/ci_scope.py，ci.yml 的 scope job 调同一份脚本——两处定义必然漂移。
    # 先跑自测（docs-only→fast / scripts-only→fast / scripts/build.sh→full / 1 个 cpp→full /
    # 混合→full / 空→fast 等 26 例），再分类本分支。
    # 显式串联：`set -u -o pipefail` 没有 -e，自测失败会被后一条的 0 覆盖。
    "$PYTHON" "$ROOT/scripts/ci_scope.py" --selftest || return $?
    # 三点（merge-base）而非两点：分类口径与 ci.yml 的 scope job 一致。
    if git rev-parse --verify --quiet origin/main >/dev/null 2>&1; then
        "$PYTHON" "$ROOT/scripts/ci_scope.py" --range "origin/main...HEAD"
    else
        # 浅克隆 / 无远端时无法分类；分类不是本步唯一目的（自测才是），显式说明不静默跳过。
        echo "    note: origin/main not found; branch classification skipped"
    fi
}

check_ci_gate() {
    # PR 门禁聚合判定（#596）：`ci.yml` 的 ci-gate job 用这份脚本把「每个事件 /
    # mode / 开关组合下每个上游 job 的预期结论」与实测结论比对，它是 required status
    # check 的唯一上下文。判定规则错了的后果是**双向**的：太松 = 放行红 CI（本票要堵
    # 的漏洞），太严 = 所有 PR 永久 pending、合并完全停摆。
    #
    # 两步，缺一不可：
    #   1) ci_gate.py --selftest：手写独立期望表 + 必红负例 + 「改坏矩阵必须可见」的
    #      元断言。注意正例**不能**从被测矩阵派生（否则是同义反复，#596 审查 W3 实测
    #      把矩阵改成 "succes" 后自测仍全绿）。
    #   2) check_ci_gate_wiring.py：三处拷贝（脚本矩阵 / ci.yml 的 needs 与 name /
    #      ruleset 的 required context）的一致性 + PR 触发无 path filter + 根目录
    #      tracked *.md 全被 ci.yml push paths-ignore 与 docs.yml paths 覆盖（#1186）。
    #      前三处物理分居三个文件无法互相推导，漂移的后果是全仓停摆级；根文档漏进
    #      清单则让纯文档 main push 触发全量 CI（#1170 PR #1185 后的 main run 实测）。
    #
    # 不跑真实判定：真实判定需要 needs 上下文，本地没有这个输入，编一个假的等于
    # 「测我自己编的输入」。真实判定由 CI 的 ci-gate job 执行。
    "$PYTHON" "$ROOT/scripts/ci_gate.py" --selftest || return $?
    "$PYTHON" "$ROOT/scripts/check_ci_gate_wiring.py" --selftest || return $?
    "$PYTHON" "$ROOT/scripts/check_ci_gate_wiring.py" || return $?
}

check_ci_shards() {
    # Windows 分片覆盖洞守卫（#597）：分片把墙钟从 ~19min 压到 ~9min，但引入一个比慢
    # 更严重的风险——**漏掉一个目录 = 那些测试永不运行，而 CI 是绿的**。
    # configure 期 cmake/DzShards.cmake 已做第一道校验（会 FATAL_ERROR）；
    # 本步是第二道，覆盖 configure 期做不到的部分：
    #   - 与 CI 消费端对齐（ci.yml 的 matrix 必须从 shards.json 派生，不能手抄目录名）；
    #   - 用 shards.json 里的 test_source_dirs 全集做**覆盖率交叉验证**
    #     （configure 期的校验依赖 CMake 变量，改坏那段逻辑后无人发现；这里独立复核）。
    #
    # shards.json 是 configure 产物：本步要求先跑过 setup。若缺失，脚本以 exit 2
    # 报错而不是静默跳过——静默跳过等于这道守卫消失。
    "$PYTHON" "$ROOT/scripts/check_ci_shards.py" --selftest || return $?
    # --allow-missing：preflight 在 CI 里跑在 setup/configure **之前**（此时没有
    # shards.json）。缺产物时明确报 SKIP 而非静默通过；CI 的 linux job 在 setup 之后
    # 另跑一次不带该 flag 的调用，覆盖检查在那里真正生效。
    "$PYTHON" "$ROOT/scripts/check_ci_shards.py" --allow-missing || return $?
}

check_ci_cache_writers() {
    # 缓存写入门守卫（#606）：`actions/cache@v4` 没有只读开关，主 key 未命中就往
    # **当前 ref** 写一份。缓存按 ref 作用域，于是 PR run（refs/pull/N/merge）写的
    # 缓存，在 PR 合并、ref 删除后**永远无法被任何 run 命中**——不是"过期"，是
    # "从未可用"。实测 PR #476 留下 932MB 死缓存（last_accessed_at == created_at），
    # 当时整体配额已用 8.15GiB/10GiB。
    #
    # 判据：任何缓存写入都必须被证明「不会在 PR / tag ref 上执行」。PR 侧一律
    # 用 actions/cache/restore（只还原），写入方只保留默认分支上的 job。
    # 这是**静态**守卫：本票已把 ci.yml / release.yml 全部改完，但没人能保证下次
    # 有人"顺手"加回一个 actions/cache@v4 —— 那会让死缓存无声地长回来。
    "$PYTHON" "$ROOT/scripts/check_cache_writers.py" --selftest || return $?
    "$PYTHON" "$ROOT/scripts/check_cache_writers.py" || return $?
}

check_sysmon_metric_keys() {
    # 指标键集合检查器（#309 AC3）：同一份 15 键集合有 4 处数据副本（sysmon.h 的
    # SYSMON_METRIC_KEYS / 契约 sysmon §2.5 键列表 / TS 夹具 / webui 共享测试夹具
    # `sysmon_snapshot_fixture.h`——#309 AC5 抽取后内联副本只剩这一处），外加
    # snapshot_builder 的 15 个显式分支（分支集合必须等于键集合，兜底只能是未实现语义）。
    # 当前一致但没有任何检查器绑定——#295 审查 finding 5 的「两份夹具 13/15 vs 15/15」
    # 只能靠人眼发现。先跑自测（四源相等 / 少键 / 多键 / 顺序漂移 / 夹具缺键 / 缺分支 /
    # 兜底漂移 / 注释掉登记不算数 / 解析失败），再扫真实树。显式串联：`set -u -o pipefail` 没有 `-e`，自测失败会被
    # 后一条的 0 覆盖，step 打印 ok 而检查器已坏（#281/#284/#289 修过 3 处同类）。
    "$PYTHON" "$ROOT/scripts/check_sysmon_metric_keys.py" --selftest || return $?
    "$PYTHON" "$ROOT/scripts/check_sysmon_metric_keys.py"
}

check_push_ticket() {
    # push 纪律脚本（#309 AC6）：本波唯一违例 #297 的 git push 距首个审查 spawn 仅 19 s，
    # `pre-push` 的「no review marker」warning 是 warning-only，被无视后 `--force-with-lease`
    # 又产生第二个 CI run（19 min）。push-ticket.sh 把 check-push-scope + review_marker
    # 严格判定 + git push 串成一条命令（缺失/不一致默认拒绝，逃生口 DZ_ALLOW_UNREVIEWED_PUSH）；
    # selftest 用假 git/gh 在临时仓库复现三态，不联网、不碰工作区。
    "$ROOT/scripts/push-ticket.sh" --selftest
}

check_elf_dynamic() {
    # 生产二进制的 ELF 动态段守卫（#765）：Linux 私有厂商库没有 SONAME，链接器曾把绝对
    # 路径写进 DT_NEEDED，令 $ORIGIN 形同虚设——部署包换路径即起不来；且 CMake 默认产出
    # DT_RUNPATH，而 LD_LIBRARY_PATH 能覆盖 RUNPATH、不能覆盖 RPATH（ADR 0081 决策 4）。
    # 三条断言：NEEDED 无含 / 的条目、有含 $ORIGIN 的 DT_RPATH、无 DT_RUNPATH。
    # 纯 Python 解析 ELF（不依赖 readelf / nm / dumpbin），所以 Windows 也能跑。产物缺失时
    # 脚本自己 warning 跳过、退出 0（CI 的 preflight 跑在构建之前，不能因此假红）。
    # 显式串联：`set -u -o pipefail` 没有 `-e`，自测失败会被后一条的 0 覆盖（#281/#284/#289）。
    "$PYTHON" "$ROOT/scripts/check_elf_dynamic.py" --selftest || return $?
    "$PYTHON" "$ROOT/scripts/check_elf_dynamic.py" --check
}

check_build_info() {
    # 构建身份校验器（#515 AC4「单测/自测覆盖比对逻辑」）：install 树原先没有任何 commit
    # 标识（#508 关单时只能靠 mtime/sha256 手工推断，宿主栈跑着旧二进制而前端已刷新）。
    # 判定逻辑 + run-dev 接线的用例在 scripts/tests/test_check_build_info.py（由下面的
    # unittest discovery 跑），这里跑检查器自身的 selftest（临时 git 仓库，覆盖一致 /
    # 旧提交 / 缺失 / 不可读 / unknown / dirty 提示 / 非 git 仓库 / 解析器）。
    # 显式串联：`set -u -o pipefail` 没有 `-e`，自测失败会被后一条的 0 覆盖。
    "$PYTHON" "$ROOT/scripts/check_build_info.py" --selftest || return $?
    # 真实 install 树只作信息输出：CI 与本地都可能没有 install/（或它是旧产物），
    # 这不是本步骤的失败条件——AC2 明确要求「不阻断」。用 `|| true` 而不是 `|| return`。
    "$PYTHON" "$ROOT/scripts/check_build_info.py" check || true
}

check_md_lock_marker() {
    # `apps/ctp/md/` 生产锁定确认标记（#480）：AGENTS 硬门禁 1 原先只有 opencode 的
    # permission 机器化，DSH 等宿主没有——#471 的实现者把确认留到全部实现完之后，
    # 漏项还是靠审查抓出来的。push-ticket.sh 现在对「diff 触及 md 目录但无确认标记」
    # 硬拒绝；这里跑它的 selftest（临时 git 仓库，覆盖触及判定 / 严格拒绝 / 逃生口 /
    # 按票号隔离 / 空标记），不碰工作区、不使用真实 .cache。
    "$PYTHON" "$ROOT/scripts/md_lock_marker.py" --selftest
}

check_review_marker() {
    # 只读验证轮的机器标记（#289 AC6）：#253 的「修复后只读验证轮被宿主 turn 错误中止 →
    # 未验证即合并」只靠文档约束无效（动作点看不见）。脚本把「哪个轴上跑过验证、验证的是
    # 哪个 sha」写成 .cache/review/<issue>-<axis>.done，pre-push 读它只 warning 不拦截
    # （拦截会误伤：marker 可能来自另一台机器）。这里只跑自测——在临时 git 仓库里复现
    # 「同 sha 无 warning / 新 commit 后 warning 且 rc=0 / 无标记 warning」，不碰工作区。
    "$PYTHON" "$ROOT/scripts/review_marker.py" --selftest
}

check_pr_create() {
    # 建 PR 的守卫入口（#504 / retro #492–#497）：#495 的 PR 正文写了 `Closes #495`，本地没人拦，
    # CI 的 `PR body (no closing keywords)` job 红 → 改正文后整轮 CI 重跑（wait-ci 1,127s）。
    # pr-create.sh 把标题/正文两道 check_commit_subject 守卫串进 gh pr create 的正常路径
    # （与 push-ticket.sh 同构）；#617 又加了 `--auto-merge`（读拍板记录的合并授权后
    # arm `gh pr merge --auto --squash`，仓库未开 allow_auto_merge 时给可操作错误）。
    # selftest 用假 gh 覆盖「合法建 PR / closing keyword 拒建且不调 gh / 缺参数 /
    # auto 授权 arm / manual 不 arm / not_required 拒绝且不建 PR / 未开 auto-merge 报可操作错误」，不联网、不碰工作区。
    "$ROOT/scripts/pr-create.sh" --selftest
}

check_closeout() {
    # 收尾唯一入口（#617）：#574–#588 复盘的根因是「规则与脚本都在，但没串成动作点」——
    # 13 张实现票 11 张缺拍板记录、14 票只有 1 次 auto-merge、review marker 手工写。
    # closeout.sh 串行做：票级台账(R4/R6 + 收尾期悬空承诺预检) → 合并授权(auto/manual/not_required) →
    # 工作区/PR 守卫 → 验证标记（--review-axes 在最终 HEAD 统一写）→ push-ticket →
    # pr-create → arm auto-merge（not_required 在第 2 步显式拒绝、绝不 arm）。
    # selftest 在临时仓库里用假 gh/git 覆盖 R4/R6/收尾期悬空承诺拒绝时不 push/不 merge、
    # 正常顺序 push→PR→merge、--no-merge 与 manual 不 arm、--dry-run 无写操作、已有 PR 复用。
    "$ROOT/scripts/closeout.sh" --selftest
}

check_issue_create() {
    # 开票守卫（#617）：#574–#588 波 13 张实现票 11 张正文没有 `## 拍板记录`，收尾只能退回
    # 提问（夜间四票 ask = 74% 墙钟）。issue-create.sh 在 `gh issue create` 之前校验
    # 正文（复用 check_ledger.py --validate-body：非空拍板记录 + 至少一条 `- [ ]` AC），
    # 拒绝时打印含这两段的模板。selftest 用假 gh 覆盖合法/缺段/缺 AC/参数透传。
    "$ROOT/scripts/issue-create.sh" --selftest
}

check_stale_worktrees() {
    # 已合并票的 worktree / 本地分支残留（#676，复盘 #656–#659）：收尾 §7 要求清，但没有守卫，
    # #656 合并后其 worktree 与多条历史分支一直躺着。只警告不删除（动别人的 worktree/分支
    # 属于需确认动作），所以残留告警不阻塞门禁（步骤本身仍会因 selftest/检查器报错而红）。
    # 先跑夹具自测（临时仓库，不碰工作区），再扫真实仓库。
    "$PYTHON" scripts/check_stale_worktrees.py --selftest || return $?
    "$PYTHON" scripts/check_stale_worktrees.py
}

check_adr_immutable() {
    # ADR 不可变性（#687）：`docs/agents/domain.md`「本仓 ADR 规则」写明「一经 Accepted 不
    # 修改」（入口在 AGENTS §三「ADR」），但这条规则到
    # #687 之前没有任何机械守卫——#682 实测把 ADR 0077 的 Decision 3 正文从「7 处未接入」
    # 改写成「8 处已接入」，靠 Standards 轴审查才发现，之后才按仓内先例还原原文、把变更
    # 移入文末 `## Amend (#682)`。
    # 判据是机械的（#951 收紧）：按二级标题切段，只有 Status 段不检查（ADR 规则要求
    # Supersedes 引用写在那里）；其余已存在于 base 的段（含已存在的 Amend/修订 段）必须与
    # base 逐行一致——段内新增/删除/改写行一律报错，已存在非 Status 段的相对顺序不可变；
    # 只允许在所有已存在非 Status 段之后（文末）新增段（含 `## Amend (#<issue>)`），插在
    # 正文中间的新段报错。不判「是不是错别字」——那需要语义理解，必然误判（#535 的
    # check_flow.py 误拦 79% 后撤回）。错别字修正走文件内豁免标记；纯空白重排走
    # --allow-text-only（脚本会单独提示这条）。
    # 先跑夹具自测（临时仓库，不碰工作区），再把真实仓库与 base 比：**没有 base 就 exit 0**
    # （浅克隆 / 离线），与 check-push-scope.sh 的降级同口径。
    "$PYTHON" scripts/check_adr_immutable.py --selftest || return $?
    "$PYTHON" scripts/check_adr_immutable.py
}

# ---- 前端 ----------------------------------------------------------------

check_frontend() {
    # 五件套的**唯一实现**在 scripts/frontend-check.sh（#557 复盘）：它同时是
    # `./scripts/gate.sh frontend` 的目标（纯前端票的内循环入口，跳过与前端零相关的
    # 4815 个 ctest 用例）。这里只做**薄调用**，不重写命令链——两处各写一份，迟早只改
    # 一处（同 #289「denylist 只定义一处」的理由）。
    #
    # 环境前提的全部诊断（缺 npm / 缺 node_modules / node_modules 是符号链接 / ~/.npm
    # 只读回退）也都在那个脚本里，错误文案与修法只维护一份。
    "$ROOT/scripts/frontend-check.sh"
}

# ---- 执行 ----------------------------------------------------------------

echo "preflight: python=$PYTHON clang-format=$CF ($CF_VERSION)"
run_step "log format (apps/ libs/ strategies/)" check_log_format
run_step "clang-format 21.x dry-run (libs apps)" check_clang_format
run_step "docs links" check_docs_links
run_step "GLOSSARY avoided terms" check_glossary_avoid_terms
run_step "td schema docs drift (#952)" check_td_schema_docs
run_step "toast whitelist literal sites (#1329)" check_toast_whitelist
run_step "frontend import direct deps (#1414)" check_frontend_import_deps
run_step "test portability + temp-dir isolation" check_test_portability
run_step "shared test headers (#284)" check_shared_test_headers
run_step "msvc hazard lint" check_msvc_hazards
run_step "vendored JSON version consistency" check_json_vendor_version
run_step "openctp TTS vendored files (#764)" check_openctp_vendored
run_step "ctp vendored manifest (#782)" check_vendor_ctp
run_step "gm vendored manifest (#814)" check_vendor_gm
run_step "fake CTP library + link split (#906)" check_fake_ctp_library
run_step "ci-log error pattern" check_ci_log_pattern
run_step "wait-ci job snapshot + evidence/rerun-job (#618/#710)" check_wait_ci_jobs
run_step "gtest discovery timeout (#227)" check_gtest_discovery_timeout
run_step "commit subject rules (#265)" check_commit_subject
run_step "gate status slots + push admission (#316)" check_gate_status
run_step "push-scope base resolution (#265)" check_push_scope_selftest
run_step "gate script arg parsing (#281)" check_script_args
run_step "Windows CI budget bands (#267)" check_ci_budget
run_step "orphan exports (#274)" check_orphan_exports
run_step "include hygiene (#685)" check_include_hygiene
run_step "ci scope fast path (#289)" check_ci_scope
run_step "ci gate aggregation + wiring (#596)" check_ci_gate
run_step "ci shards coverage (#597)" check_ci_shards
run_step "ci cache writers (#606)" check_ci_cache_writers
run_step "sysmon metric key set (#309)" check_sysmon_metric_keys
run_step "push ticket discipline (#309)" check_push_ticket
run_step "ELF dynamic sections (NEEDED/RPATH) (#765)" check_elf_dynamic
run_step "build identity (#515)" check_build_info
run_step "md production lock marker (#480)" check_md_lock_marker
run_step "review verification marker (#289)" check_review_marker
run_step "pr create wrapper (#504)" check_pr_create
run_step "closeout entry (#617)" check_closeout
run_step "issue create guard (#617)" check_issue_create
run_step "adr immutability (#687)" check_adr_immutable
run_step "stale worktrees/branches (#676)" check_stale_worktrees
if [ "$C_ONLY" -eq 0 ]; then
    run_step "frontend (type-check/lint/lint:css/test/gen:types)" check_frontend
fi

# 选择了步骤时，汇总必须同时给出「只跑了 N/M 步」——否则 `all N checks passed` 会被读成
# 「整轮门禁全绿」。真正的 push 放行依据是**整轮**记录（gate.sh 带选择参数时不写槽位）。
if [ "$SELECTION" -eq 1 ]; then
    if [ "$STEP" -eq 0 ]; then
        # 一步都没跑（例如 --c-only 与 --only 的交集为空）：0 步的 "all 0 checks passed"
        # 是假绿，必须显式失败。
        printf 'error: step selection matched no step in this run (c-only=%s, steps seen=%d)\n' \
            "$C_ONLY" "$STEP_SEEN" >&2
        printf 'hint: --c-only excludes the frontend phase; do not select it together with --c-only\n' >&2
        exit 2
    fi
    printf 'preflight: all %d checks passed in %ss\n' "$STEP" "$(( $(date +%s) - START ))"
    printf 'preflight: partial run — only %d/%d steps ran (selection: %s); the final gate' \
        "$STEP" "$STEP_SEEN" "$(selection_desc)"
    printf ' must be a FULL `./scripts/gate.sh preflight` (partial runs are not push evidence)\n'
    exit 0
fi

printf 'preflight: all %d checks passed in %ss\n' "$STEP" "$(( $(date +%s) - START ))"
