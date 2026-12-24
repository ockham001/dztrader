#!/usr/bin/env bash
# smoke-ui.sh — 五档视口冒烟（viewport-smoke）的 gate 层壳（#864）
#
# 用法:
#   ./scripts/gate.sh smoke-ui [viewport-smoke.mjs 选项...]
#   DZ_SMOKE_UI_STRICT=1 ./scripts/gate.sh smoke-ui    # 前置不满足 -> 失败（默认 SKIP）
#   ./scripts/smoke-ui.sh --selftest                   # 自测（假 PATH / 假 HOME + 假 base URL，不碰真浏览器）
#
# 前置（**逐项打印，缺哪项写哪项**）:
#   1. node >= 22（脚本用内置 WebSocket / fetch，无第三方依赖）
#   2. Chromium：--chrome / CHROME_PATH / Playwright 缓存（~/.cache/ms-playwright、%LOCALAPPDATA%/ms-playwright）
#      与系统通用安装位置；或 --cdp 复用已开浏览器
#   3. 栈可达：--base（默认 http://127.0.0.1:8080）的 /health 返回 2xx
#      （无系统 Chrome / 想避开宿主 8080 时：./scripts/verify-stack.sh start，--help 看选项与清理）
#   4. 登录凭据：--token / DZ_SMOKE_TOKEN，或 --pass / DZ_SMOKE_PASS（--user 默认 admin）
#
# 退出码: 0=通过；1=有 finding（STRICT 下前置不满足也是 1）；2=环境/参数错误；3=SKIP
# 判绿口径: `gate: OK smoke-ui` / `gate: SKIPPED smoke-ui ...` / `gate: FAILED smoke-ui`。

# 为什么需要这一层（#864 复盘）：`docs/development-checklist.md` 的 A10 要求「改布局 / 响应式
# 后本地跑 viewport-smoke」，而 wave #842–#859 的前 3 票（全是布局/响应式改动）**3/3 都登记
# 「未跑」**，理由写「需 dev 栈 + 浏览器 + 已改密账户」——核实后栈在跑，真实阻塞是本机**没有
# Chromium**。于是 A10 等于没有校验器：三次「未跑」只是三段散文，评审无法区分「本机没浏览器」
# 与「agent 忘了」，也没有任何机器痕迹。本脚本把「跑不了」变成一条可审计的结论，语义**照抄**
# `scripts/smoke-live.sh` 的 SKIP/STRICT 契约（同仓唯一先例，别发明第二套）：
#
#   ./scripts/gate.sh smoke-ui                        # 前置不满足 -> gate: SKIPPED（gate 退出 0）
#   DZ_SMOKE_UI_STRICT=1 ./scripts/gate.sh smoke-ui   # 前置不满足 -> gate: FAILED（非 0）
#
# **SKIP 必须有独立退出码**（同 smoke-live 的理由）：若用 0 表示，`gate.sh` 会打
# `gate: OK smoke-ui`——什么都没验却被读成通过，正是本仓最忌讳的假绿。而 rc=2（参数写错）
# **不算** SKIP，gate.sh 会打 FAILED：写错一个参数不能变成一次「什么都没验」的体面结论。
#
# 真实检查仍在 `apps/webui/frontend/scripts/viewport-smoke.mjs`（零依赖 CDP 客户端）。
# **本脚本不改它的 CDP 实现与断言**，只做「前置自检 + STRICT 语义 + 退出码契约 + 参数原样透传」。
# STRICT 的语义必须落在这一层（叶子脚本）而不是 gate.sh：gate.sh 只做 rc→verdict 映射，
# 与 smoke-live 的分层保持一致。
#
# 进不进 CI：**不进**。前置不满足时 SKIP 是常态，因此它不能当推送放行条件——它也不进
# `scripts/preflight.sh` 的步骤清单、不进 `scripts/gate_status.py` 的 `REQUIRED_FOR_MODE`；
# 落槽机制沿用现状（会像 smoke-live 一样写 `.cache/gate/last-status-smoke-ui`，但永不被读取）。
#
# 自测（`--selftest`）：用假 PATH（假 node）+ 假 HOME + 假 base URL 覆盖「缺 Chromium -> SKIP」、
# 「栈不可达 -> SKIP」、「STRICT=1 同场景 -> 非 0」、「node 过旧 -> SKIP」、rc=0/1 透传，
# 以及「假 HOME 下只命中 Playwright 缓存（不碰真浏览器/真 HOME）」与显式 --chrome/CHROME_PATH 优先级；
# 缺栈 / 缺凭据的提示必须指向 ./scripts/verify-stack.sh（隔离验证栈入口，#1135）。
# **不依赖真实浏览器、真实登录或真实栈**（#864 时系统安装路径无 Chrome/Chromium、只有 firefox，
# token 已过期；#1101 的 Playwright 缓存用例用假 HOME，不读宿主真实缓存）。

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SELF="$ROOT/scripts/smoke-ui.sh"
UI_SCRIPT="$ROOT/apps/webui/frontend/scripts/viewport-smoke.mjs"
STRICT="${DZ_SMOKE_UI_STRICT:-0}"
EXIT_FAIL=1
EXIT_ENV=2
EXIT_SKIP=3

say() { printf 'smoke-ui: %s\n' "$*"; }

# 探测 Chrome 的候选位置。与 `apps/webui/frontend/scripts/viewport-smoke.mjs` 的
# `CHROME_CANDIDATES` 必须是**同一份、同一顺序**（#864 / #1101）——两处漂移时的方向是安全的：
# 这里少探到只会多一次 SKIP，而不是假绿；真跑起来后由 viewport-smoke 的 rc=2 兜底成 FAILED。
# --selftest 有漂移守卫（抽取两侧块里的单引号字面量按原顺序比对），改这里必须同步改 mjs。
# 优先级：显式 --chrome / CHROME_PATH（最优先）> 本表顺序。Playwright 缓存排在系统路径之前是
# 本票的有意决定：--selftest 在假 HOME 下即使宿主装了系统 Chrome 也能确定性命中 Playwright。
# Windows 路径统一用 / 分隔（Node 与 Git Bash 都接受），%LOCALAPPDATA% 与 $HOME 由 find_chrome 展开。
CHROME_CANDIDATES=(
    '$HOME/.cache/ms-playwright/chromium-*/chrome-linux/chrome'
    '%LOCALAPPDATA%/ms-playwright/chromium-*/chrome-win/chrome.exe'
    '/usr/bin/google-chrome'
    '/usr/bin/google-chrome-stable'
    '/usr/bin/chromium'
    '/usr/bin/chromium-browser'
    '/snap/bin/chromium'
    'C:/Program Files/Google/Chrome/Application/chrome.exe'
    'C:/Program Files (x86)/Google/Chrome/Application/chrome.exe'
    'C:/Program Files/Microsoft/Edge/Application/msedge.exe'
)

# 展开单个候选模板：%LOCALAPPDATA% 要求变量非空（值里的 \ 归一成 /）；$HOME 要求 HOME 非空。
# 占位符缺值 -> 返回 1（跳过该模板）。
expand_chrome_template() {
    local tpl="$1" out lad home_norm
    out="$tpl"
    if [[ "$out" == *'%LOCALAPPDATA%'* ]]; then
        [ -n "${LOCALAPPDATA:-}" ] || return 1
        lad="$(printf '%s' "$LOCALAPPDATA" | tr '\\' '/')"
        out="${out//%LOCALAPPDATA%/"$lad"}"
    fi
    if [[ "$out" == *'$HOME'* ]]; then
        [ -n "${HOME:-}" ] || return 1
        home_norm="$(printf '%s' "$HOME" | tr '\\' '/')"
        out="${out//\$HOME/"$home_norm"}"
    fi
    printf '%s\n' "$out"
}

# 找 Chrome：默认遍历 CHROME_CANDIDATES；也可传模板参数（--selftest 单测）。
# 不含 * 的模板 [ -x ] 命中即输出；含 * 的用 compgen -G 展开后 sort -Vr（chromium 版本高者优先）
# 逐个 [ -x ] 取第一个。无命中返回 1。
find_chrome() {
    local -a templates
    if [ "$#" -gt 0 ]; then
        templates=("$@")
    else
        templates=("${CHROME_CANDIDATES[@]}")
    fi
    local tpl expanded match
    for tpl in "${templates[@]}"; do
        expanded="$(expand_chrome_template "$tpl")" || continue
        if [[ "$expanded" != *'*'* ]]; then
            if [ -x "$expanded" ]; then
                printf '%s\n' "$expanded"
                return 0
            fi
            continue
        fi
        while IFS= read -r match; do
            if [ -x "$match" ]; then
                printf '%s\n' "$match"
                return 0
            fi
        done < <(compgen -G "$expanded" 2>/dev/null | sort -Vr)
    done
    return 1
}

# viewport-smoke.mjs 的选项表（#864）。本脚本只**校验参数名**，取值一律原样透传。
#
# **为什么非校验不可**：未知选项若直接放过去，前置不满足时用户看到的是一条 SKIP
# （「什么都没验」），而不是 `2 = 用法错误`——正是 issue 说的 fail-safe 反面（写错参数
# 不能变成一次体面的「没验」）。表必须与 mjs 的 `parseArgs()` 同步，`--selftest` 里有
# 漂移守卫做机械比对：mjs 加/删选项而这里没跟上会当场变红，不会静默走偏。
ALLOWED_ARGS=" --base --chrome --cdp --token --user --pass --viewport --routes --themes --touch --settle --min-ratio --max-findings --json --keep-open --verbose -h --help "

# ---------------------------------------------------------------------------
# 自测：假 PATH + 假 base URL，不碰真实浏览器 / 真实登录 / 真实栈
# ---------------------------------------------------------------------------
if [ "${1:-}" = "--selftest" ]; then
    sel_fails=0
    sel_tmp="$(mktemp -d)"
    trap 'rm -rf "$sel_tmp"' EXIT

    # 假 node 的三条通道（各种前置都靠它，才可能不依赖真浏览器/真栈）：
    #   1) `--version` 报版本 —— FAKE_NODE_VERSION 覆盖 node >= 22 的版本闸
    #   2) `-e` 是前置自检的健康探测 —— FAKE_NODE_HEALTH_RC=1 模拟栈不可达
    #   3) 其余是「真跑 viewport-smoke」—— FAKE_NODE_RUN_RC 覆盖 rc=0/1 透传
    mkdir -p "$sel_tmp/bin"
    cat >"$sel_tmp/bin/node" <<'SEL_FAKE_NODE'
#!/usr/bin/env bash
case "${1:-}" in
    --version|-v) printf 'v%s\n' "${FAKE_NODE_VERSION:-22.11.0}" ;;
    -e|--eval) exit "${FAKE_NODE_HEALTH_RC:-0}" ;;
    *)
        if [ -n "${FAKE_NODE_ARGS_FILE:-}" ]; then
            printf '%s\n' "$*" >>"${FAKE_NODE_ARGS_FILE}"
        fi
        exit "${FAKE_NODE_RUN_RC:-0}" ;;
esac
SEL_FAKE_NODE
    chmod +x "$sel_tmp/bin/node"
    # 假 Chromium：前置只判「可执行文件存在」，不启动它——所以一个空脚本就够。
    printf '#!/usr/bin/env bash\nexit 0\n' >"$sel_tmp/fake-chrome"
    chmod +x "$sel_tmp/fake-chrome"
    # 假 HOME：只放 Playwright 缓存布局的假可执行文件，给「只命中 Playwright 缓存」的用例用
    # （不碰宿主真实 HOME 里的 ~/.cache/ms-playwright，也不碰真浏览器）。
    pw_home="$sel_tmp/pw_home"
    pw_chrome="$pw_home/.cache/ms-playwright/chromium-1148/chrome-linux/chrome"
    mkdir -p "$(dirname "$pw_chrome")"
    printf '#!/usr/bin/env bash\nexit 0\n' >"$pw_chrome"
    chmod +x "$pw_chrome"
    pw_template='$HOME/.cache/ms-playwright/chromium-*/chrome-linux/chrome'
    win_template='%LOCALAPPDATA%/ms-playwright/chromium-*/chrome-win/chrome.exe'

    sel_assert() {
        # $1=用例名 $2=实际 rc $3=期望 rc $4=输出 $5=必须出现的 ERE $6=必须不出现的 ERE（空=不查）
        local name="$1" got_rc="$2" want_rc="$3" out="$4" want_re="$5" forbid_re="$6"
        if [ "$got_rc" -ne "$want_rc" ]; then
            printf 'selftest FAIL %s: rc=%s want=%s\n--- output ---\n%s\n' \
                "$name" "$got_rc" "$want_rc" "$out" >&2
            sel_fails=$((sel_fails + 1))
            return
        fi
        if ! printf '%s\n' "$out" | grep -qE "$want_re"; then
            printf 'selftest FAIL %s: output lacks /%s/\n--- output ---\n%s\n' \
                "$name" "$want_re" "$out" >&2
            sel_fails=$((sel_fails + 1))
            return
        fi
        if [ -n "$forbid_re" ] && printf '%s\n' "$out" | grep -qE "$forbid_re"; then
            printf 'selftest FAIL %s: output must not match /%s/\n--- output ---\n%s\n' \
                "$name" "$forbid_re" "$out" >&2
            sel_fails=$((sel_fails + 1))
            return
        fi
        printf 'selftest ok %s (rc=%s)\n' "$name" "$got_rc"
    }

    sel_assert_eq() {
        # $1=用例名 $2=实际值 $3=期望值
        local name="$1" got="$2" want="$3"
        if [ "$got" = "$want" ]; then
            printf 'selftest ok %s\n' "$name"
            return
        fi
        printf 'selftest FAIL %s: got=%s want=%s\n' "$name" "$got" "$want" >&2
        sel_fails=$((sel_fails + 1))
    }

    # 1) 缺 Chromium -> SKIP。`--chrome` 指向不存在的路径：任何机器（含装了 chromium 的 CI）
    #    都得到同一结论，不依赖「这台机器恰好没有 chromium」。
    out="$(PATH="$sel_tmp/bin:$PATH" "${BASH:-bash}" "$SELF" \
        --chrome "$sel_tmp/no-such-chrome" --token t 2>&1)"
    rc=$?
    sel_assert "missing chromium -> SKIP" "$rc" "$EXIT_SKIP" "$out" \
        'precondition chromium: MISSING' 'precondition chromium: ok'

    # 2) 栈不可达 -> SKIP（类名与 base URL 都要出现在清单里，文案不能误导）。
    out="$(PATH="$sel_tmp/bin:$PATH" FAKE_NODE_HEALTH_RC=1 "${BASH:-bash}" "$SELF" \
        --base http://127.0.0.1:9/ --chrome "$sel_tmp/fake-chrome" --token t 2>&1)"
    rc=$?
    sel_assert "unreachable stack -> SKIP" "$rc" "$EXIT_SKIP" "$out" \
        'precondition stack: MISSING.*127\.0\.0\.1:9' 'precondition chromium: MISSING'
    if printf '%s\n' "$out" | grep -qF -- 'verify-stack.sh'; then
        printf 'selftest ok unreachable stack hint mentions verify-stack.sh\n'
    else
        printf 'selftest FAIL unreachable stack hint lacks verify-stack.sh\n--- output ---\n%s\n' \
            "$out" >&2
        sel_fails=$((sel_fails + 1))
    fi

    # 3) STRICT=1：同一场景（栈不可达）必须变成非 0，且**不再**打 SKIP。
    out="$(PATH="$sel_tmp/bin:$PATH" FAKE_NODE_HEALTH_RC=1 DZ_SMOKE_UI_STRICT=1 \
        "${BASH:-bash}" "$SELF" --base http://127.0.0.1:9/ \
        --chrome "$sel_tmp/fake-chrome" --token t 2>&1)"
    rc=$?
    sel_assert "STRICT=1 -> failure" "$rc" "$EXIT_FAIL" "$out" \
        'FAIL: preconditions unmet: stack' 'SKIP:'

    # 4) node 过旧 -> SKIP，且点名 node（不把版本问题混进 chromium 那一项）。
    out="$(PATH="$sel_tmp/bin:$PATH" FAKE_NODE_VERSION=18.3.0 "${BASH:-bash}" "$SELF" \
        --chrome "$sel_tmp/fake-chrome" --token t 2>&1)"
    rc=$?
    sel_assert "old node -> SKIP" "$rc" "$EXIT_SKIP" "$out" \
        'precondition node: MISSING.*18\.3\.0' 'precondition node: ok'

    # 5) 前置齐全时**真的委派**给 viewport-smoke，并原样透传它的退出码（rc=1 = 有 finding）。
    out="$(PATH="$sel_tmp/bin:$PATH" FAKE_NODE_RUN_RC=1 "${BASH:-bash}" "$SELF" \
        --chrome "$sel_tmp/fake-chrome" --token t --routes /,/logs 2>&1)"
    rc=$?
    sel_assert "delegates and passes rc=1 through" "$rc" "$EXIT_FAIL" "$out" \
        'running viewport-smoke' 'SKIP:'

    # 6) 同上，rc=0 -> 通过。
    out="$(PATH="$sel_tmp/bin:$PATH" FAKE_NODE_RUN_RC=0 "${BASH:-bash}" "$SELF" \
        --chrome "$sel_tmp/fake-chrome" --token t 2>&1)"
    rc=$?
    sel_assert "rc=0 -> pass" "$rc" 0 "$out" 'running viewport-smoke' 'SKIP:'

    # 7) 选项悬空（少写值）是**用法错误** -> rc=2，不是 SKIP：gate 层把 2 映射成 FAILED，
    #    写错参数不能变成一次「什么都没验」的体面结论（fail-safe）。
    out="$(PATH="$sel_tmp/bin:$PATH" "${BASH:-bash}" "$SELF" --base 2>&1)"
    rc=$?
    sel_assert "dangling --base -> usage error" "$rc" "$EXIT_ENV" "$out" \
        'needs a value' 'SKIP:'

    # 8) 未知选项必须当场判用法错误，**不能**因为「前置本来就不满足」而变成 SKIP
    #    （#864 审查 NB-3：放过去的结果是 `gate smoke-ui --bogus` 打 SKIPPED，与
    #    「写错参数不算 SKIP」相反）。mjs 自己也会拒，但那时已经先 SKIP 了。
    out="$(PATH="$sel_tmp/bin:$PATH" "${BASH:-bash}" "$SELF" --bogus 2>&1)"
    rc=$?
    sel_assert "unknown option -> usage error" "$rc" "$EXIT_ENV" "$out" \
        'unknown argument: --bogus' 'SKIP:'

    # 9) 空凭据 -> SKIP 且清单里点名 credentials（#864 审查 NB-1：凭据分支此前没有
    #    判别力，把它改成恒 ok 用例仍全绿）。用 `env -u` 清掉可能从父环境继承的凭据。
    out="$(PATH="$sel_tmp/bin:$PATH" env -u DZ_SMOKE_TOKEN -u DZ_SMOKE_PASS \
        "${BASH:-bash}" "$SELF" --chrome "$sel_tmp/fake-chrome" 2>&1)"
    rc=$?
    sel_assert "missing credentials -> SKIP" "$rc" "$EXIT_SKIP" "$out" \
        'precondition credentials: MISSING' 'precondition credentials: ok'
    if printf '%s\n' "$out" | grep -qF -- 'verify-stack.sh'; then
        printf 'selftest ok missing credentials hint mentions verify-stack.sh\n'
    else
        printf 'selftest FAIL missing credentials hint lacks verify-stack.sh\n--- output ---\n%s\n' \
            "$out" >&2
        sel_fails=$((sel_fails + 1))
    fi

    # 10) 以 `-` 开头的**取值**是合法的（`--settle -1`）：不能把取值当未知选项拒掉。
    out="$(PATH="$sel_tmp/bin:$PATH" FAKE_NODE_RUN_RC=0 env -u DZ_SMOKE_TOKEN -u DZ_SMOKE_PASS \
        "${BASH:-bash}" "$SELF" --chrome "$sel_tmp/fake-chrome" --token t --settle -1 2>&1)"
    rc=$?
    sel_assert "negative option value is not an unknown option" "$rc" 0 "$out" \
        'running viewport-smoke' 'unknown argument'

    # 11) 漂移守卫（#864 审查 NB-3）：本脚本的选项白名单必须与 viewport-smoke.mjs 的
    #     `parseArgs()` 是同一集合。两个方向都会出事——mjs 加了选项而这里没跟上，合法运行
    #     会被判成用法错误；这里多了而 mjs 没有，未知参数会被放过变成 SKIP。所以两个方向
    #     都比，且抽不到选项时直接判失败（别让守卫自己静默失效）。
    mjs_opts="$(grep -oE "case '(-[[:alpha:]]|--[[:alpha:]-]+)':" "$UI_SCRIPT" 2>/dev/null |
        sed -E "s/^case '(.*)':$/\1/" | sort -u | tr '\n' ' ')"
    leaf_opts="$(printf '%s\n' $ALLOWED_ARGS | sort -u | tr '\n' ' ')"
    if [ -z "$mjs_opts" ] || [ "$mjs_opts" != "$leaf_opts" ]; then
        printf 'selftest FAIL option-table drift:\n  mjs  = %s\n  leaf = %s\n' \
            "${mjs_opts:-<empty>}" "${leaf_opts:-<empty>}" >&2
        sel_fails=$((sel_fails + 1))
    else
        printf 'selftest ok option table matches viewport-smoke.mjs (%s)\n' "$(printf '%s' "$leaf_opts" | wc -w)"
    fi

    # 12) Playwright 缓存自动命中（#1101）：假 HOME 下只放 Playwright 缓存 Chromium、清掉
    #     CHROME_PATH，整脚本应判 ok 且把命中的路径以 --chrome 透传给 viewport-smoke。
    args_file="$sel_tmp/args-pw"
    : >"$args_file"
    out="$(PATH="$sel_tmp/bin:$PATH" HOME="$pw_home" env -u CHROME_PATH -u LOCALAPPDATA \
        FAKE_NODE_ARGS_FILE="$args_file" FAKE_NODE_RUN_RC=0 \
        "${BASH:-bash}" "$SELF" --token t 2>&1)"
    rc=$?
    sel_assert "playwright cache chromium -> ok" "$rc" 0 "$out" \
        "precondition chromium: ok \\(.*ms-playwright/chromium-1148/chrome-linux/chrome\\)" \
        'precondition chromium: MISSING'
    if grep -qF -- "--chrome $pw_chrome" "$args_file"; then
        printf 'selftest ok playwright auto-detect forwards --chrome to viewport-smoke\n'
    else
        printf 'selftest FAIL playwright auto-detect: fake node args lack --chrome %s\n--- args ---\n%s\n' \
            "$pw_chrome" "$(cat "$args_file")" >&2
        sel_fails=$((sel_fails + 1))
    fi

    # 13) 显式 --chrome 优先于 Playwright 缓存：同假 HOME 下必须命中 fake-chrome，
    #     且输出里不能出现 ms-playwright（假 HOME 里的缓存只是诱饵）；同时断言转发给
    #     viewport-smoke 的参数只有这一个 --chrome、没有自动追加第二个（否则 mjs 会以后者为准）。
    args_file="$sel_tmp/args-explicit"
    : >"$args_file"
    out="$(PATH="$sel_tmp/bin:$PATH" HOME="$pw_home" env -u CHROME_PATH -u LOCALAPPDATA \
        FAKE_NODE_ARGS_FILE="$args_file" FAKE_NODE_RUN_RC=0 "${BASH:-bash}" "$SELF" \
        --chrome "$sel_tmp/fake-chrome" --token t 2>&1)"
    rc=$?
    sel_assert "explicit --chrome beats playwright cache" "$rc" 0 "$out" \
        "precondition chromium: ok \\($sel_tmp/fake-chrome\\)" 'ms-playwright'
    if [ "$(grep -o -- '--chrome' "$args_file" | wc -l | tr -d ' ')" = "1" ] &&
        grep -qF -- "--chrome $sel_tmp/fake-chrome" "$args_file" &&
        ! grep -q 'ms-playwright' "$args_file"; then
        printf 'selftest ok explicit --chrome forwarded once (no auto --chrome appended)\n'
    else
        printf 'selftest FAIL explicit --chrome forwarding: want exactly one --chrome <fake-chrome>; args: %s\n' \
            "$(cat "$args_file")" >&2
        sel_fails=$((sel_fails + 1))
    fi

    # 14) CHROME_PATH 优先于 Playwright 缓存（同上，只是来源换成环境变量）；mjs 由继承的
    #     CHROME_PATH 自己取显式路径，smoke-ui 不得再追加 --chrome（否则会盖掉环境变量）。
    args_file="$sel_tmp/args-chrome-path"
    : >"$args_file"
    out="$(PATH="$sel_tmp/bin:$PATH" HOME="$pw_home" CHROME_PATH="$sel_tmp/fake-chrome" \
        env -u LOCALAPPDATA FAKE_NODE_ARGS_FILE="$args_file" FAKE_NODE_RUN_RC=0 \
        "${BASH:-bash}" "$SELF" --token t 2>&1)"
    rc=$?
    sel_assert "CHROME_PATH beats playwright cache" "$rc" 0 "$out" \
        "precondition chromium: ok \\($sel_tmp/fake-chrome\\)" 'ms-playwright'
    if [ "$(grep -c -- '--chrome' "$args_file" || true)" = "0" ] &&
        ! grep -q 'ms-playwright' "$args_file"; then
        printf 'selftest ok CHROME_PATH forwarded via env (no --chrome arg appended)\n'
    else
        printf 'selftest FAIL CHROME_PATH forwarding: must not append --chrome; args: %s\n' \
            "$(cat "$args_file")" >&2
        sel_fails=$((sel_fails + 1))
    fi

    # 15) 存在但不可执行的显式 --chrome -> 仍然 SKIP（MISSING），不能因为 Playwright 缓存
    #     可命中就把坏路径悄悄换掉。
    printf '#!/usr/bin/env bash\nexit 0\n' >"$sel_tmp/fake-chrome-noexec"
    chmod -x "$sel_tmp/fake-chrome-noexec"
    out="$(PATH="$sel_tmp/bin:$PATH" HOME="$pw_home" env -u CHROME_PATH -u LOCALAPPDATA \
        "${BASH:-bash}" "$SELF" --chrome "$sel_tmp/fake-chrome-noexec" --token t 2>&1)"
    rc=$?
    sel_assert "non-executable explicit --chrome -> SKIP" "$rc" "$EXIT_SKIP" "$out" \
        'precondition chromium: MISSING' 'precondition chromium: ok'

    # 16) find_chrome 单测（#1101）：直接调 helper，覆盖「空/不可执行自动候选 -> 无输出」、
    #     Windows %LOCALAPPDATA% 模板命中与反斜杠归一、以及 chromium 版本高者优先。
    #     注：Windows 模板用例在 Linux 上验证展开/反斜杠归一，不声称覆盖 Windows 的 [ -x ] 语义。
    empty_home="$sel_tmp/pw_home_empty"
    mkdir -p "$empty_home/.cache/ms-playwright"
    out="$(HOME="$empty_home" find_chrome "$pw_template" 2>/dev/null || true)"
    sel_assert_eq "find_chrome: no playwright cache -> empty" "$out" ""

    nonexec_home="$sel_tmp/pw_home_noexec"
    nonexec_chrome="$nonexec_home/.cache/ms-playwright/chromium-1148/chrome-linux/chrome"
    mkdir -p "$(dirname "$nonexec_chrome")"
    printf '#!/usr/bin/env bash\nexit 0\n' >"$nonexec_chrome"
    chmod -x "$nonexec_chrome"
    out="$(HOME="$nonexec_home" find_chrome "$pw_template" 2>/dev/null || true)"
    sel_assert_eq "find_chrome: non-executable playwright chrome -> empty" "$out" ""

    win_root="$sel_tmp/localappdata"
    win_chrome="$win_root/ms-playwright/chromium-1148/chrome-win/chrome.exe"
    mkdir -p "$(dirname "$win_chrome")"
    printf '#!/usr/bin/env bash\nexit 0\n' >"$win_chrome"
    chmod +x "$win_chrome"
    win_root_bs="$(printf '%s' "$win_root" | sed 's#/#\\#g')"
    out="$(LOCALAPPDATA="$win_root_bs" find_chrome "$win_template" 2>/dev/null || true)"
    sel_assert_eq "find_chrome: windows %LOCALAPPDATA% template -> path with / and backslash normalized" \
        "$out" "$win_chrome"

    versions_home="$sel_tmp/pw_home_versions"
    for ver in 1100 1120 1148; do
        vdir="$versions_home/.cache/ms-playwright/chromium-$ver/chrome-linux"
        mkdir -p "$vdir"
        printf '#!/usr/bin/env bash\nexit 0\n' >"$vdir/chrome"
        chmod +x "$vdir/chrome"
    done
    out="$(HOME="$versions_home" find_chrome "$pw_template" 2>/dev/null || true)"
    sel_assert_eq "find_chrome: chromium version sort picks 1148 over 1120/1100" "$out" \
        "$versions_home/.cache/ms-playwright/chromium-1148/chrome-linux/chrome"

    # 17) Chromium 候选表漂移守卫（#1101）：bash 侧的 CHROME_CANDIDATES=( 块与 mjs 侧的
    #     const CHROME_CANDIDATES = [ 块必须是同一份候选、同一顺序。抽不到或不等都判失败。
    #     归一化：剥行内注释、首尾空白、结尾逗号与单/双引号——单/双引号或无引号新增候选都会
    #     进入比较（不会因引号形态漏判），注释里的引号也不会被误抽。
    norm_chrome_candidates() {
        while IFS= read -r line; do
            line="${line%%#*}"
            line="${line#"${line%%[![:space:]]*}"}"
            line="${line%"${line##*[![:space:]]}"}"
            line="${line%,}"
            case "$line" in
                \'*\') line="${line#\'}"; line="${line%\'}" ;;
                \"*\") line="${line#\"}"; line="${line%\"}" ;;
            esac
            [ -n "$line" ] && printf '%s\n' "$line"
        done
    }
    leaf_candidates="$(awk '/^CHROME_CANDIDATES=\($/ { inside=1; next } inside && /^\)$/ { inside=0; next } inside { print }' "$SELF" |
        norm_chrome_candidates || true)"
    mjs_candidates="$(awk '/^const CHROME_CANDIDATES = \[$/ { inside=1; next } inside && /^\]$/ { inside=0; next } inside { print }' "$UI_SCRIPT" |
        norm_chrome_candidates || true)"
    if [ -z "$leaf_candidates" ] || [ -z "$mjs_candidates" ] || [ "$leaf_candidates" != "$mjs_candidates" ]; then
        printf 'selftest FAIL chrome candidate table drift:\n  smoke-ui.sh         = %s\n  viewport-smoke.mjs  = %s\n' \
            "${leaf_candidates:-<empty>}" "${mjs_candidates:-<empty>}" >&2
        sel_fails=$((sel_fails + 1))
    else
        printf 'selftest ok chrome candidate table matches viewport-smoke.mjs (%s)\n' \
            "$(printf '%s\n' "$leaf_candidates" | wc -l | tr -d ' ')"
    fi

    # 18) --touch（#1134）：值原样透传给 viewport-smoke（auto 默认值由 mjs 解析），
    #     悬空 --touch 是用法错误 rc=2（不是 SKIP）。
    args_file="$sel_tmp/args-touch"
    : >"$args_file"
    out="$(PATH="$sel_tmp/bin:$PATH" FAKE_NODE_ARGS_FILE="$args_file" FAKE_NODE_RUN_RC=0 \
        "${BASH:-bash}" "$SELF" --chrome "$sel_tmp/fake-chrome" --token t --touch auto 2>&1)"
    rc=$?
    sel_assert "--touch auto forwards to viewport-smoke" "$rc" 0 "$out" \
        'running viewport-smoke' 'SKIP:'
    if grep -qF -- "--touch auto" "$args_file"; then
        printf 'selftest ok --touch auto forwarded to viewport-smoke\n'
    else
        printf 'selftest FAIL --touch auto forwarding: fake node args lack --touch auto\n--- args ---\n%s\n' \
            "$(cat "$args_file")" >&2
        sel_fails=$((sel_fails + 1))
    fi
    out="$(PATH="$sel_tmp/bin:$PATH" "${BASH:-bash}" "$SELF" \
        --chrome "$sel_tmp/fake-chrome" --token t --touch 2>&1)"
    rc=$?
    sel_assert "dangling --touch -> usage error" "$rc" "$EXIT_ENV" "$out" \
        'needs a value' 'SKIP:'

    if [ "$sel_fails" -ne 0 ]; then
        printf 'selftest FAILED: %s case(s)\n' "$sel_fails" >&2
        exit "$EXIT_FAIL"
    fi
    printf 'selftest: smoke-ui SKIP/STRICT/rc contract behaves as expected\n'
    exit 0
fi

# ---- 参数：只读取前置相关的那几个；其余原样透传给 viewport-smoke.mjs ----------
base="http://127.0.0.1:8080"
chrome="${CHROME_PATH:-}"
chrome_auto=0
cdp=""
token="${DZ_SMOKE_TOKEN:-}"
smoke_user="${DZ_SMOKE_USER:-admin}"
smoke_pass="${DZ_SMOKE_PASS:-}"
forward=()
skip_value=0
while [ $# -gt 0 ]; do
    forward+=("$1")
    if [ "$skip_value" -eq 1 ]; then
        # 上一条是「要值」的选项，这一条是它的取值：**不校验**（`--settle -1` 这类以 `-`
        # 开头的取值 mjs 是接受的），直接透传。
        skip_value=0
        shift
        continue
    fi
    # 选项名不在 mjs 的选项表里 -> 用法错误（rc=2，gate 层映射成 FAILED，**不是** SKIP）。
    # 非选项参数（各选项的取值）不在此列：它们走下面的 case 默认分支被原样透传。
    case "$1" in
        -*) case "$ALLOWED_ARGS" in
            *" $1 "*) ;;
            *)
                printf 'smoke-ui: error: unknown argument: %s (usage error, not a SKIP; see --help)\n' "$1" >&2
                exit "$EXIT_ENV"
                ;;
        esac ;;
    esac
    case "$1" in
        -h | --help)
            sed -n '2,/^$/p' "$SELF"
            if [ -f "$UI_SCRIPT" ] && command -v node >/dev/null 2>&1; then
                printf '\n--- viewport-smoke.mjs 自己的选项（参数原样透传） ---\n'
                node "$UI_SCRIPT" --help
            else
                printf '\nviewport-smoke.mjs 的完整选项: node %s --help\n' "$UI_SCRIPT"
            fi
            exit 0
            ;;
        # 需要值的选项：悬空（最后一个参数）是**用法错误**，不是 SKIP——否则
        # `--base` 少写一个值会静默退回默认 base，然后 SKIP 文案指向一个用户没指定的地址。
        --base | --chrome | --cdp | --token | --user | --pass | \
            --viewport | --routes | --themes | --touch | --settle | --min-ratio | --max-findings)
            if [ $# -lt 2 ]; then
                printf 'smoke-ui: error: %s needs a value (usage error, not a SKIP)\n' "$1" >&2
                exit "$EXIT_ENV"
            fi
            skip_value=1
            case "$1" in
                --base) base="$2" ;;
                --chrome) chrome="$2" ;;
                --cdp) cdp="$2" ;;
                --token) token="$2" ;;
                --user) smoke_user="$2" ;;
                --pass) smoke_pass="$2" ;;
            esac
            ;;
    esac
    shift
done
base="${base%/}"

# ---- 前置自检：逐项打印，缺哪项写哪项（合并成一句「环境不满足」正是本票要消灭的形态）----
missing=()

# 前置 1：node >= 22（viewport-smoke 用内置 WebSocket / fetch）
node_bin="$(command -v node 2>/dev/null || true)"
node_major=0
if [ -z "$node_bin" ]; then
    say "precondition node: MISSING (no 'node' on PATH; viewport-smoke needs node >= 22)"
    missing+=("node")
else
    node_ver="$("$node_bin" --version 2>/dev/null || true)"
    node_major="${node_ver#v}"
    node_major="${node_major%%.*}"
    case "$node_major" in
        '' | *[!0-9]*) node_major=0 ;;
    esac
    if [ "$node_major" -ge 22 ]; then
        say "precondition node: ok ($node_ver; need >= 22)"
    else
        say "precondition node: MISSING ($node_bin reports '${node_ver:-unknown}'; need >= 22)"
        missing+=("node")
    fi
fi

# 前置 2：Chromium 可执行，或复用已开浏览器（--cdp）
if [ -n "$cdp" ]; then
    say "precondition chromium: ok (reusing --cdp $cdp)"
elif [ -n "$chrome" ]; then
    if [ -x "$chrome" ]; then
        say "precondition chromium: ok ($chrome)"
    else
        say "precondition chromium: MISSING (--chrome/CHROME_PATH '$chrome' is not an executable file)"
        missing+=("chromium")
    fi
else
    chrome_found="$(find_chrome || true)"
    if [ -n "$chrome_found" ]; then
        say "precondition chromium: ok ($chrome_found)"
        chrome_auto=1
    else
        say "precondition chromium: MISSING (no Chrome/Chromium at the usual install paths;"
        say "  probed Playwright cache (ms-playwright) and system install locations;"
        say "  pass --chrome <path>, set CHROME_PATH, or reuse a running browser with --cdp <url>)"
        missing+=("chromium")
    fi
fi

# 前置 3：栈可达（--base 的 /health）。用 node 自己探（node 已是前置 1，不引入 curl 依赖）。
if [ "$node_major" -lt 22 ]; then
    say "precondition stack: unverified (needs node >= 22) — ${base}/health"
elif "$node_bin" -e 'const s = AbortSignal.timeout(3000); fetch(process.argv[1], { signal: s }).then((r) => process.exit(r.ok ? 0 : 1)).catch(() => process.exit(1))' "${base}/health" >/dev/null 2>&1; then
    say "precondition stack: ok (${base}/health)"
else
    say "precondition stack: MISSING (${base}/health unreachable;"
    say "  start it with: DZTRADER_HOME=<dir inside the project> ./scripts/run-dev.sh)"
    say "  or use the isolated verification stack: ./scripts/verify-stack.sh start"
    say "  (prints base_url/user/pass; ./scripts/verify-stack.sh --help for options and cleanup;"
    say "  never touches port 8080)"
    missing+=("stack")
fi

# 前置 4：登录凭据（viewport-smoke 只接受 token，或账号 + 改过密的口令）
if [ -n "$token" ]; then
    say "precondition credentials: ok (token)"
elif [ -n "$smoke_pass" ]; then
    say "precondition credentials: ok (user '$smoke_user' + password)"
else
    say "precondition credentials: MISSING (set DZ_SMOKE_TOKEN, or DZ_SMOKE_USER + DZ_SMOKE_PASS,"
    say "  or pass --token / --user / --pass)"
    say "  isolated stack: ./scripts/verify-stack.sh status prints user/pass (start prints them);"
    say "  pass them with --user / --pass"
    missing+=("credentials")
fi

if [ "${#missing[@]}" -gt 0 ]; then
    unmet="$(printf '%s, ' "${missing[@]}")"
    unmet="${unmet%, }"
    if [ "$STRICT" = "1" ]; then
        printf 'smoke-ui: FAIL: preconditions unmet: %s (DZ_SMOKE_UI_STRICT=1)\n' "$unmet" >&2
        exit "$EXIT_FAIL"
    fi
    printf 'smoke-ui: SKIP: preconditions unmet: %s\n' "$unmet"
    printf 'smoke-ui: SKIP: nothing was verified (viewport-smoke did not run)\n'
    printf 'smoke-ui: set DZ_SMOKE_UI_STRICT=1 to make preconditions hard failures\n'
    exit "$EXIT_SKIP"
fi

# ---- 前置齐全：原样透传给 viewport-smoke（检查逻辑与断言都在它里面）----------
if [ ! -f "$UI_SCRIPT" ]; then
    printf 'smoke-ui: error: missing %s\n' "$UI_SCRIPT" >&2
    exit "$EXIT_ENV"
fi
say "preconditions ok; running viewport-smoke ($UI_SCRIPT)"
if [ "$chrome_auto" -eq 1 ]; then
    # 自动探测命中：把路径显式传给 mjs（显式 --chrome / CHROME_PATH / --cdp 不追加）。
    "$node_bin" "$UI_SCRIPT" ${forward[@]+"${forward[@]}"} --chrome "$chrome_found"
else
    "$node_bin" "$UI_SCRIPT" ${forward[@]+"${forward[@]}"}
fi
rc=$?
# viewport-smoke 的正常退出码契约是 0/1/2（见其 --help）；信号终止（129/130/143）或其它码
# （含 3）若出现，映射成失败：**SKIP 只允许由上面的前置自检产生**，不能让一个意外退出码
# 被 gate 层读成「什么都没验」。
case "$rc" in
    0 | 1 | 2) exit "$rc" ;;
    *)
        printf 'smoke-ui: unexpected viewport-smoke exit code %s; reporting it as a failure\n' "$rc" >&2
        exit "$EXIT_FAIL"
        ;;
esac
