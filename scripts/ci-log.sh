#!/usr/bin/env bash
# ci-log.sh — CI 失败证据的唯一入口：artifact 快路径 / job 日志回退 / --json（#618）
#
# 用法:
#   ./scripts/ci-log.sh <run-id|run-url>          # 自动找失败 job；先试 artifact，再回退 job 日志
#   ./scripts/ci-log.sh --run <run-id|run-url>    # 同上（显式形态，便于脚本化/提示语引用）
#   ./scripts/ci-log.sh --job <job-id>            # 直接分析指定 job
#   ./scripts/ci-log.sh <run-id> --json           # 机器可读（run/attempt/job/失败 step/命中行），供 agent 消费
#   ./scripts/ci-log.sh <run-id> --print-full     # 额外打印完整日志
#   ./scripts/ci-log.sh <run-id> --context 12     # 错误行前后各 12 行（默认 8）
#   ./scripts/ci-log.sh <run-id> --refresh        # 忽略 .cache/ci 中已下载的 artifact/日志，重新拉
#   ./scripts/ci-log.sh <run-id> --no-artifact    # 不优先使用 last-test-log artifact，直接拉 job 日志
#   ./scripts/ci-log.sh <run-id> --force          # run 未完成时也尝试（默认直接报错退出）
#   ./scripts/ci-log.sh --selftest                # 夹具自测（不联网、不需要 gh）
#
# artifact 缓存按 run id + attempt 分键（#1259）：.cache/ci/run-<id>-attempt-<n>-artifact/<name>。
# GitHub rerun 后 run id 不变、attempt 递增；默认读取当前 attempt 的 artifact，不再复用旧
# attempt 的证据（#1236 实测：rerun 后默认调用仍命中 attempt 1 缓存），`--refresh` 仍强制重拉。
# 旧版无 attempt 键的 run-<id>-artifact/ 缓存不再命中（可手工清理）。
#
# artifact 扫描降噪（#939，run 49829904236 实测）：扫描前跳过 0 字节文件与 *.stamp（ctest
# 的 LastTestRun 标记；该 run 的 artifact 有 1,395 / 1,610 个，逐个扫会各打一行 "no known
# error pattern" 标题，单次输出 3,312 行 / 380 KB），只对日志类文件（LastTest.log / *.log /
# *.txt）做「无模式命中」尾部输出，其余非日志文件只记计数。
#
# artifact 扫描顺序与失败段置顶（#1094，run 51193299196 实测）：按 `LastTest.log` →
# `LastTestsFailed.log` → 其余文件扫描，failed-tests 段先输出；无证据日志的「no known
# error pattern; last 60 lines」尾部排队到该 artifact 全部文件扫完后再统一打印，避免
# 元数据尾部/通过日志尾部淹没失败名。失败用例抽取识别 `LastTestsFailed.log` 的
# `<num>:<TestName>` 形态（ctest 写出的失败用例清单，一行一个，含 `259:...` 真实名；
# 冒号后首字符不能是数字，避免 `16:14:17 ...` 时间行误抽）。同一失败用例同时出现在
# `LastTest.log`（ctest 汇总 / gtest 段）与 `LastTestsFailed.log` 时，按归一用例名在
# 该 artifact / job 日志内跨文件去重，stdout / `failed_tests.tsv` / `--json` 各只一条。
# `CTestCostData.txt` 是 ctest 耗时元数据（*.txt 命中日志白名单），不再打印无模式尾部
# （仍照常扫描、仍计入 scanned 计数；命中 ERROR_PATTERN 照常报）。#939 的 .stamp /
# 0 字节 / 非日志跳过逻辑不变；job 日志 / --job 路径的即时尾部行为不变。
#
# 为什么（#618 复盘 / run 47146065653）：该 run 的 Windows `last-test-log-webui` /
# `last-test-log-ctp-master` artifact 只有 **206 B**（170 B 的空壳 LastTest.log —— 它被
# 同 job 里跑在测试**之后**的 `Record shard test count` 的 `ctest -N` 覆盖了，见 #633 C1；
# #597 当时猜的「ctest 在跑用例前就退出」是错的），而同一 run 的 `last-test-log-linux`
# 是 376,692 B。旧版对「artifact 存在但没有失败证据」打印 "no known error pattern" 后
# **exit 0**（假成功），agent 只能手拉 14 MB 的 Windows job 日志（一次 100 s 超时、一次
# 因缺 --allow-escape-sequences 失败）；失败用例名其实就在日志的
# `The following tests FAILED:` 段。因此现在的判定是：
#   1) artifact 有失败证据（命中错误模式 / 失败用例段）→ 快路径（秒级，不拉大日志）；
#   2) 每个失败 job 的**归属**单独判定（#618 审查）：证据 artifact 名能与 job 名对上
#      （如 `last-test-log-webui` ↔ `Windows (webui)`）、或 artifact 只剩平台名且该平台
#      只有 1 个失败 job（`last-test-log-linux` ↔ `Linux (GCC Release)`）→ 覆盖，不再拉；
#      对不上的 job 才回退拉 job 日志（jobs API 先给失败 step 名，秒级；再只打印命中行 +
#      失败用例段，整份日志落 .cache/ci/ 不进上下文）；
#   3) artifact 缺失 / 过小（< CI_LOG_MIN_ARTIFACT_BYTES，疑似被后续上传步骤覆盖）/
#      无已知模式命中 → 所有失败 job 都按未覆盖处理；
#   4) 查不到证据**不得 exit 0** —— 明确打印 inconclusive 并 exit 3。
#
# artifact 名前缀按 **(^|-)前缀(-|$)** 匹配：`last-test-log-<win-shard>`、
# `linux-last-test-log-<linux-shard>`、`linux-smoke-last-test-log` 都能取到（只上传失败 job）。
#
# 环境变量:
#   CI_LOG_ARTIFACT           artifact 名前缀（默认 last-test-log）
#   CI_LOG_MIN_ARTIFACT_BYTES 「疑似被覆盖」的 artifact 字节阈值（默认 1024）
#   CI_LOG_MAX_BYTES          日志下载前提示阈值字节数（默认 20971520 = 20MB）
#   CI_LOG_META_JOB           聚合 job 名（默认 `CI gate (required)`；与 ci.yml 的 ci-gate
#                             name 单源由 check_ci_gate_wiring.py 机械校验）
#   CI_LOG_OUT                缓存目录（默认 <repo>/.cache/ci；selftest/隔离验证可覆盖）
#   GH                        gh 可执行路径（默认 gh，缺失时回退 ~/.local/bin/gh）
#
# 日志/artifact 落 .cache/ci/（已 gitignore）；artifact 按 run id + attempt 分键
# （run-<id>-attempt-<n>-artifact/，rerun 后默认取当前 attempt，#1259）。`--json` 需要 python3。
# 退出码: 0=run/job 全绿（无失败 job，无需分析）
#         1=失败 run/job 且已定位失败证据（artifact 或 job 日志）
#         2=参数/环境/API 错误（含 run 未完成且无证据）
#         3=失败 run/job 但证据缺失（inconclusive：artifact 缺失/被覆盖且日志无已知错误模式）

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SCRIPT="$ROOT/scripts/ci-log.sh"
OUTDIR="${CI_LOG_OUT:-$ROOT/.cache/ci}"
TARGET=""
JOB_ID=""
PRINT_FULL=0
CONTEXT=8
REFRESH=0
USE_ARTIFACT=1
FORCE=0
JSON=0
SELFTEST=0
ARTIFACT="${CI_LOG_ARTIFACT:-last-test-log}"
MAX_BYTES="${CI_LOG_MAX_BYTES:-20971520}"
MIN_ARTIFACT_BYTES="${CI_LOG_MIN_ARTIFACT_BYTES:-1024}"
MAX_JSON_MATCHES=40
MAX_FAILED_TESTS=50
# 聚合 job 名（ci-gate）：上游一红它必红、自身没有 artifact，回退时跳过它。
# 这是 ci.yml `ci-gate.name` 的第 4 份出现处——由 check_ci_gate_wiring.py 机械校验与
# ci.yml / ruleset 一致（改名漏改会被 preflight 拦住，不会静默禁用本跳过逻辑）。
META_JOB_NAME="${CI_LOG_META_JOB:-CI gate (required)}"

# 证据状态（退出码判定 + --json 的唯一来源；scan_* 函数写入）
RUN_STATUS=""
RUN_ID=""
RUN_CONCLUSION=""
RUN_ATTEMPT=""
ARTIFACT_COUNT=0
ARTIFACT_BYTES=0
ARTIFACT_MATCHES=0
ARTIFACT_FAILED=0
ARTIFACT_REASON=""
JOB_MATCHES=0
JOB_FAILED=0
JOBS_API_RC=0
INCONCLUSIVE_REASON=""
FAILED_JOB_LINES=()
FALLBACK_JOB_LINES=()
SCAN_MATCHES=0
SCAN_FAILED=0
WORK=""
# #1094：artifact 扫描期间把无证据日志的「no known error pattern; last 60 lines」尾部
# 排队（DEFER_TAILS=1），等该 artifact 全部文件扫完后再统一打印；job 日志保持即时。
DEFER_TAILS=0
DEFERRED_TAILS=()
# #1094：artifact 内跨文件失败用例去重表（归一用例名 → 1）。同一用例常同时出现在
# LastTest.log（ctest 汇总 / gtest 段）与 LastTestsFailed.log（`<num>:<Name>`）；每扫一个
# artifact / 一个 job 日志前清空，避免 stdout / failed_tests.tsv / --json 重复。
declare -A FAILED_TEST_KEYS=()

usage() {
    sed -n '2,/^$/p' "$0"
}

# 错误模式是**类别登记表**，不是一次性修复：每新增一类真实 CI 红，就把该类的错误串
# 加进来并在注释里登记票号/run 号，同时在下面 selftest_pattern() 里补一条 must-match
# 样本。原因：本脚本一旦漏掉某类错误，输出就会退化成「no known error pattern;
# last 60 lines」，agent 只能手工翻几十 MB 日志重找（#200 实测因此多耗约 28 分钟）。
#
#   error C####/LNK####/MSB####  —— MSVC 编译/链接失败
#   CMake Error                  —— CMake 配置期/自定义命令失败（含 gtest_discover_tests
#                                   发现超时，见 #227：Windows runner 冷启动时
#                                   `Result: Process terminated due to timeout` 只出现在
#                                   CMake 的 message 里，没有 error C 前缀）
#   FAILED:                      —— ninja 单条规则失败（CMake 会把真实错误打在其后）
#
# `ERROR:` 必须限定日志级别形态（`ERROR:` / `[ERROR]` / `: ERROR:`），不能裸写 `ERROR:`：
# GitHub Actions 会把 env dump 打进日志，`SCCACHE_IGNORE_SERVER_IO_ERROR: 1` 这类行会被
# 裸 `ERROR:` 命中，用噪声把 report 的 `head -120` 窗口占满，真正的根因（在日志尾部
# 数万行处）就被挤掉了（#200 实测那轮 19 处命中里 9 处是这种噪声）。
ERROR_PATTERN='\[  FAILED  \]|The following tests FAILED|FAILED TEST|error C[0-9]{4}|error LNK[0-9]+|fatal error|FAILED:|ninja: build stopped|error MSB[0-9]+|Test Failed|(^|[[:space:]:])ERROR:|\[ERROR\]|CMake Error|Process terminated due to timeout'
# MSVC `/showIncludes` 噪声：每编译一个 TU 都会把整棵 include 树打成
# `Note: including file: <path>` 行。#246 的失败日志实测 259,498 行里 257,976 行是这类
# （99.4%，38MB），真根因只有一行 `warning C4702` —— `head -n 120` 窗口被 include 树
# 占满，agent 只能手工 grep 第二次才定位（多花约 2 次调用）。
# 过滤后单独打印被省略的行数：噪声量本身就是「日志为什么不可读」的证据，不能静默丢。
SHOWINCLUDES_RE='^[0-9T:.+Z-]*[[:space:]]*Note: including file:'

strip_showincludes() {
    awk -v pat="$SHOWINCLUDES_RE" '
        $0 ~ pat { skipped++; next }
        { print }
        END { if (skipped > 0) printf("note: %d showIncludes lines elided\n", skipped) > "/dev/stderr" }
    '
}

strip_ansi() {
    sed -E 's/\x1b\[[0-9;]*[A-Za-z]//g'
}

# 规范化一行日志：去 BOM / 行首 GitHub Actions 时间戳 / CRLF / 行尾空白。
# ctest 的失败用例段与 job 日志的行首形态不同（`2026-...Z \t196 - Foo.Bar (Failed)`），
# 归一后才能用同一组正则抽取（#618 的失败用例名就长这样）。
norm_stream() {
    sed -E 's/^\xef\xbb\xbf//; s/^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9:.]+Z[[:space:]]?//; s/\r$//; s/[[:space:]]+$//'
}

norm_line() {
    printf '%s\n' "$1" | norm_stream
}

say() {
    [ "$JSON" -eq 1 ] && return 0
    printf '%s\n' "$*"
}

sayf() {
    [ "$JSON" -eq 1 ] && return 0
    # shellcheck disable=SC2059  # 格式串由本脚本控制
    printf "$@"
}

say_stream() {
    if [ "$JSON" -eq 1 ]; then
        cat >/dev/null
    else
        cat
    fi
}

note() {
    printf '%s\n' "$*" >&2
}

# 抽 ctest/gtest 的失败用例名，三种形态：
#   - ctest 汇总段（`The following tests FAILED:` 后的 `  196 - Foo.Bar (Failed) fast`）；
#   - gtest 逐用例行（`[  FAILED  ] Foo.Bar (12 ms)`）；
#   - ctest 写出的 `LastTestsFailed.log` 每行 `<num>:<TestName>`（#1094，run
#     51193299196 的 `259:TdApiAssemblyTest.Connect...`）：输出去缩进原行并保留
#     `<num>:`。冒号后首字符不能是数字，避免 `16:14:17 ...` 这类时间开头行被误抽。
# 两件清洗：条目行首的缩进（job 日志里是 tab）要去掉，否则写进 `label\t条目` 的中间
# 格式时列会错位；同一个用例在一份 gtest 日志里会出现三次（执行行 / 汇总列表 / ctest
# 汇总/LastTestsFailed.log），按用例名去重（`<num>:` 形态去掉编号前缀作 key，与另外
# 两种形态共享去重表）并丢掉 `[  FAILED  ] 1 test, listed below:` 这类汇总行。
# 定义在 selftest 之前：--selftest 的抽取自测直接调用**本函数**（不是另写一份 awk 副本，
# 否则抽取逻辑改坏时自测仍绿——#596 审查 W-3 的同型教训）。
extract_failed_tests() { # <file>
    strip_showincludes <"$1" | norm_stream | awk '
        /The following tests FAILED:/ { in_block = 1; next }
        in_block {
            if ($0 ~ /^[[:space:]]*[0-9]+ - .*\(Failed\)/) {
                sub(/^[[:space:]]+/, "")
                key = $0
                sub(/^[0-9]+ - /, "", key)
                sub(/ \(Failed\).*/, "", key)
                if (!(key in seen)) { seen[key] = 1; print }
                next
            }
            if ($0 ~ /^[[:space:]]*$/) { next }
            in_block = 0
        }
        /\[  FAILED  \]/ {
            sub(/^[[:space:]]+/, "")
            if ($0 ~ /^\[  FAILED  \] [0-9]+ test/) { next }
            key = $0
            sub(/^\[  FAILED  \] /, "", key)
            sub(/ \([0-9]+ ms\)$/, "", key)
            if (!(key in seen)) { seen[key] = 1; print }
        }
        /^[[:space:]]*[0-9]+:[^0-9[:space:]]/ {
            sub(/^[[:space:]]+/, "")
            key = $0
            sub(/^[0-9]+:/, "", key)
            if (!(key in seen)) { seen[key] = 1; print }
            next
        }
    ' | head -n "$MAX_FAILED_TESTS"
}

# 把 extract_failed_tests 输出的三种形态归一成用例名，用于跨文件去重（#1094）：
# ctest 汇总 `259 - Name (Failed) fast` / gtest `[  FAILED  ] Name (12 ms)` /
# LastTestsFailed.log `259:Name` 归一后都是 `Name`。
failed_test_key() { # <extracted line>
    printf '%s\n' "$1" | sed -E '
        s/^\[  FAILED  \] //;
        s/^[0-9]+ - //;
        s/^[0-9]+://;
        s/ \(Failed\).*$//;
        s/ \([0-9]+ ms\)$//
    '
}

# 错误模式自测（--selftest 的第一段）：把「必须命中」与「必须不命中」的样本行喂给
# ERROR_PATTERN。存在理由与 check_json_vendor_version.py --selftest 相同——规则本身也会
# 写错：一个漏掉某类错误的模式会让整条 CI 排查链退化成「翻几十 MB 日志」（#200 实测 28
# 分钟），一个过宽的模式会被 env dump 噪声占满窗口（SCCACHE_*_ERROR 曾命中裸 `ERROR:`）。
# 该函数只读、不联网，preflight 与 CI 都会跑。
#
# 样本格式为 `理由|样本行`，以 `|` 分隔（只在第一个 `|` 处切分）——因此**样本行本身
# 不能含 `|`**；需要含 `|` 的样本请改写模式或换一条等价样本。
selftest_pattern() {
    local fails=0
    # 必须命中（每行前面是这条样本存在的理由）
    while IFS='|' read -r why sample; do
        [ -z "$why" ] && continue
        if ! printf '%s\n' "$sample" | grep -qE "$ERROR_PATTERN"; then
            printf 'selftest FAIL: 应命中但未命中 [%s] %s\n' "$why" "$sample" >&2
            fails=$((fails + 1))
        fi
    done <<'CASES'
msvc compile error|2026-01-01T00:00:00Z src/foo.cpp(12,3): error C2065: 'x': undeclared identifier
msvc link error|2026-01-01T00:00:00Z foo.obj : error LNK2019: unresolved external symbol
ninja rule failed|2026-01-01T00:00:00Z FAILED: [code=1] tests/dzlog_init_test.exe
cmake error|2026-01-01T00:00:00Z CMake Error at Modules/GoogleTestAddTests.cmake:233 (message):
gtest discovery timeout|2026-01-01T00:00:00Z     Result: Process terminated due to timeout
ctest case failed|2026-01-01T00:00:00Z [  FAILED  ] FooTest.Bar (12 ms)
log-level ERROR|2026-01-01T00:00:00Z ERROR: something went wrong
bracketed ERROR|2026-01-01T00:00:00Z [ERROR] something went wrong
prefixed ERROR|2026-01-01T00:00:00 foo: ERROR: bar
CASES
    # 必须不命中（噪声样本：命中即说明模式过宽，会挤掉真根因）
    while IFS='|' read -r why sample; do
        [ -z "$why" ] && continue
        if printf '%s\n' "$sample" | grep -qE "$ERROR_PATTERN"; then
            printf 'selftest FAIL: 不应命中但命中了 [%s] %s\n' "$why" "$sample" >&2
            fails=$((fails + 1))
        fi
    done <<'CASES'
sccache env dump|2026-01-01T00:00:00Z   SCCACHE_IGNORE_SERVER_IO_ERROR: 1
sccache rw mode|2026-01-01T00:00:00Z   SCCACHE_GHA_RW_MODE: READ_ONLY
plain info line|2026-01-01T00:00:00Z [946/941] Building CXX object libs/log/CMakeFiles/dzlog.dir/x.cpp.obj
CASES

    # showIncludes 过滤自测（#265）：这类行必须被滤掉，否则 120 行窗口全被 include 树
    # 占满（#246 实测 257,976 行噪声 / 真根因 1 行）。同时确认「不是 showIncludes 行」
    # 的普通 Note 行不会被误杀。
    local filtered
    filtered=$(printf '%s\n' \
        '2026-11-04T09:54:43.4798197Z Note: including file:    C:\Users\x\nlohmann\json.hpp' \
        '2026-11-04T09:54:43.7693838Z src/foo.cpp(12,3) : error C2220: the following warning is treated as an error' \
        '2026-11-04T09:54:43.9000000Z Note: this is not a showIncludes line' \
        | strip_showincludes 2>/dev/null)
    if ! printf '%s\n' "$filtered" | grep -q "error C2220"; then
        printf 'selftest FAIL: showIncludes filter dropped the real error line\n' >&2
        fails=$((fails + 1))
    fi
    if printf '%s\n' "$filtered" | grep -q "Note: including file:"; then
        printf 'selftest FAIL: showIncludes line survived the filter\n' >&2
        fails=$((fails + 1))
    fi
    if ! printf '%s\n' "$filtered" | grep -q "Note: this is not a showIncludes line"; then
        printf 'selftest FAIL: filter was too broad (killed a non-include Note line)\n' >&2
        fails=$((fails + 1))
    fi

    # 失败用例抽取自测：样本照 run 47146065653 的真实行形态（时间戳 + tab 缩进）。
    # 调**生产函数** extract_failed_tests（临时文件喂入），不自写副本。
    local extracted tmpfile
    tmpfile="$(mktemp)"
    printf '%s\n' \
        '259:TdApiAssemblyTest.ConnectLoginDisconnectCoverProductionOpenAndDisconnectThroughTdSpi' \
        '2026-12-03T16:14:17.2725466Z The following tests FAILED:' \
        '2026-12-03T16:14:17.2726168Z 	196 - MarketSourceControllerTest.AvailableAddedFollowsDbLifecycle (Failed) fast' \
        '2026-12-03T16:14:17.2726300Z 259 - TdApiAssemblyTest.ConnectLoginDisconnectCoverProductionOpenAndDisconnectThroughTdSpi (Failed) fast' \
        '2026-12-03T16:14:17.2737128Z Errors while running CTest' \
        '2026-12-03T16:14:17.2727000Z 16:14:17 waited for process' \
        '[  FAILED  ] FooTest.Bar (12 ms)' \
        '[  FAILED  ] 1 test, listed below:' \
        '[  FAILED  ] FooTest.Bar' >"$tmpfile"
    extracted="$(extract_failed_tests "$tmpfile")"
    rm -f "$tmpfile"
    if ! printf '%s\n' "$extracted" | grep -q "196 - MarketSourceControllerTest.AvailableAddedFollowsDbLifecycle (Failed)"; then
        printf 'selftest FAIL: failed-test extraction missed the ctest summary line\n' >&2
        fails=$((fails + 1))
    fi
    if printf '%s\n' "$extracted" | grep -q "Errors while running CTest"; then
        printf 'selftest FAIL: failed-test extraction leaked the trailing line\n' >&2
        fails=$((fails + 1))
    fi
    # gtest 汇总行不是用例；同一用例的执行行/汇总列表行要按名字去重（否则 --json 的
    # failed_tests 会出现三条同名条目，agent 读起来以为有三个失败用例）。
    if printf '%s\n' "$extracted" | grep -q "listed below"; then
        printf 'selftest FAIL: failed-test extraction kept the gtest summary line\n' >&2
        fails=$((fails + 1))
    fi
    if [ "$(printf '%s\n' "$extracted" | grep -c "FooTest.Bar")" -ne 1 ]; then
        printf 'selftest FAIL: failed-test extraction did not dedupe FooTest.Bar\n' >&2
        fails=$((fails + 1))
    fi
    # #1094：LastTestsFailed.log 的 `<num>:<TestName>` 形态（真实名，run 51193299196）。
    # 去缩进后输出原行并保留 `<num>:`；上面同一用例也出现在 ctest 汇总段，按用例名去重
    # （只应出现一次）。
    if ! printf '%s\n' "$extracted" | grep -qx '259:TdApiAssemblyTest.ConnectLoginDisconnectCoverProductionOpenAndDisconnectThroughTdSpi'; then
        printf 'selftest FAIL: failed-test extraction missed/renamed the LastTestsFailed.log line\n' >&2
        fails=$((fails + 1))
    fi
    if [ "$(printf '%s\n' "$extracted" | grep -c 'TdApiAssemblyTest.ConnectLoginDisconnectCoverProductionOpenAndDisconnectThroughTdSpi')" -ne 1 ]; then
        printf 'selftest FAIL: failed-test extraction did not dedupe LastTestsFailed.log against ctest summary\n' >&2
        fails=$((fails + 1))
    fi
    # 冒号形态只认 `<num>:<TestName>`：时间开头行（norm_stream 剥掉 ISO 时间戳后形如
    # `16:14:17 ...`）不能被误抽为失败用例（#1094 审查 finding）。
    if printf '%s\n' "$extracted" | grep -q "16:14:17"; then
        printf 'selftest FAIL: failed-test extraction treated a time-like line as <num>:<TestName>\n' >&2
        fails=$((fails + 1))
    fi

    if [ "$fails" -ne 0 ]; then
        printf 'selftest: %d pattern/extraction case(s) failed\n' "$fails" >&2
        return 1
    fi
    printf 'selftest: ERROR_PATTERN ok (9 must-match, 3 must-not-match); showIncludes filter ok; failed-test extraction ok\n'
    return 0
}

# ---- 端到端夹具自测（--selftest 的第二段，#618）-----------------------------
#
# 存在理由：本次修复的对象是「artifact 存在但没有失败证据」的**假成功**——run
# 47146065653 的 Windows artifact 只有 206 B（170 B 空壳 LastTest.log），旧版打印
# "no known error pattern" 后 exit 0，agent 只能手拉 14 MB Windows 日志。夹具照着该
# run 的真实形态构造（含真实失败用例名），用假 gh 复现分支：
#   正常 artifact 快路径 / 小 artifact 被覆盖后回退 / artifact 缺失回退 / 无证据 inconclusive /
#   green run / 多失败 job 回退 / --json / --no-artifact / --job / run 未完成；
#   artifact 降噪（#939：.stamp 跳过、无模式尾部排在 failed-tests 之后）；
#   #1086 形态（LastTest.log 只有通过日志 + CTestCostData.txt 累积 + LastTestsFailed.log
#   一行 `<num>:<TestName>` → failed tests 置顶、无 CTestCostData 尾部、exit 1）。
#   #1259 形态（缓存来自 attempt 1、run 当前 attempt 2 → 不复用旧 attempt 缓存，重拉当前
#   attempt；同 attempt 复用与 --refresh 强制重拉保持成立）。
# 判据是**退出码 + stdout 关键行 + 是否调用日志端点**（快路径不得拉大日志）。不联网。
FAKE_GH_BODY='
{
    printf -- "--CALL--\n"
    printf "%s\n" "$*"
} >>"${FAKE_GH_ARGS:?}"
path=""
for a in "$@"; do
    case "$a" in
        repos/*) path="$a" ;;
    esac
done
case "${1:-}/${2:-}" in
    repo/view)
        printf "%s\n" "${FAKE_GH_REPO:-owner/repo}"
        ;;
    run/download)
        name=""
        dir=""
        shift 2
        while [ $# -gt 0 ]; do
            case "$1" in
                --name) name="${2:-}"; shift 2 ;;
                --dir) dir="${2:-}"; shift 2 ;;
                *) shift ;;
            esac
        done
        [ -n "$name" ] && [ -n "$dir" ] || exit 2
        src="${FAKE_GH_ARTIFACTS:?}/$name"
        [ -d "$src" ] || exit 1
        mkdir -p "$dir" && cp -R "$src/." "$dir/"
        ;;
    run/view)
        cat "${FAKE_GH_RUN_TSV:?}"
        ;;
    api/*)
        case "$path" in
            */artifacts)
                cat "${FAKE_GH_ARTIFACT_TSV:?}"
                ;;
            */actions/runs/*/jobs)
                cat "${FAKE_GH_JOBS_TSV:?}"
                ;;
            */actions/jobs/*/logs)
                jid="${path##*/actions/jobs/}"
                jid="${jid%%/*}"
                [ -f "${FAKE_GH_JOBLOGS:?}/$jid.log" ] || exit 1
                cat "${FAKE_GH_JOBLOGS}/$jid.log"
                ;;
            */actions/jobs/*)
                jid="${path##*/actions/jobs/}"
                jid="${jid%%/*}"
                cat "${FAKE_GH_JOBMETA:?}/$jid.tsv"
                ;;
            *)
                exit 1
                ;;
        esac
        ;;
    *)
        exit 1
        ;;
esac
exit "${FAKE_GH_RC:-0}"
'

selftest_evidence() {
    local tmp fails=0 rc=0
    tmp="$(mktemp -d)" || {
        printf 'selftest: mktemp failed\n' >&2
        return 1
    }
    # EXIT trap 里不能引用函数局部变量（退出时已不在作用域，set -u 会报 unbound）
    SELFTEST_TMP="$tmp"
    trap 'rm -rf "$SELFTEST_TMP"' EXIT
    mkdir -p "$tmp/bin" "$tmp/artifacts" "$tmp/joblogs" "$tmp/jobmeta"
    printf '#!/usr/bin/env bash\n%b' "$FAKE_GH_BODY" >"$tmp/bin/gh"
    chmod +x "$tmp/bin/gh"

    export FAKE_GH_RUN_TSV="$tmp/run.tsv"
    export FAKE_GH_JOBS_TSV="$tmp/jobs.tsv"
    export FAKE_GH_ARTIFACT_TSV="$tmp/artifacts.tsv"
    export FAKE_GH_ARTIFACTS="$tmp/artifacts"
    export FAKE_GH_JOBLOGS="$tmp/joblogs"
    export FAKE_GH_JOBMETA="$tmp/jobmeta"
    FAKE_GH_REPO="owner/repo"
    export FAKE_GH_REPO

    # ---- 夹具构造（与脚本从 gh --jq 拿到的中间格式一一对应）-------------------
    _f_reset() {
        : >"$FAKE_GH_RUN_TSV"
        : >"$FAKE_GH_JOBS_TSV"
        : >"$FAKE_GH_ARTIFACT_TSV"
        rm -rf "$tmp/artifacts" "$tmp/joblogs" "$tmp/jobmeta" "$tmp/ciout"
        mkdir -p "$tmp/artifacts" "$tmp/joblogs" "$tmp/jobmeta"
        rm -f "$tmp/calls" "$tmp/out" "$tmp/err"
    }
    _f_run_state() { # <status> <conclusion> [attempt]
        # 假 gh 不执行 jq：这里写的是 `run view ... --json ... --jq ...` 之后的 TSV
        # （status\tconclusion\tattempt）。attempt 省略时保持旧夹具 2 列形态，脚本按空列
        # 回落到 attempt 1。
        if [ -n "${3:-}" ]; then
            printf '%s\t%s\t%s\n' "$1" "$2" "$3" >"$FAKE_GH_RUN_TSV"
        else
            printf '%s\t%s\n' "$1" "$2" >"$FAKE_GH_RUN_TSV"
        fi
    }
    _f_job() { # <id> <name> <state> <failed_step>
        printf '%s\t%s\t%s\t%s\t%s\n' "$1" "$2" "$3" "$4" "https://example.invalid/job/$1" >>"$FAKE_GH_JOBS_TSV"
    }
    _f_artifact() { # <name> <bytes>
        printf '%s\t%s\n' "$1" "$2" >>"$FAKE_GH_ARTIFACT_TSV"
        mkdir -p "$FAKE_GH_ARTIFACTS/$1"
    }
    _f_joblog() { # <job-id>（stdin 读日志）
        cat >"$FAKE_GH_JOBLOGS/$1.log"
    }
    _f_jobmeta() { # <job-id>（stdin 读 TSV，与 --job 模式的 --jq 输出一致）
        cat >"$FAKE_GH_JOBMETA/$1.tsv"
    }
    _f_run() {
        (
            export PATH="$tmp/bin:$PATH"
            export GH="$tmp/bin/gh"
            export FAKE_GH_ARGS="$tmp/calls"
            export CI_LOG_OUT="$tmp/ciout"
            "$SCRIPT" "$@"
        ) >"$tmp/out" 2>"$tmp/err"
        rc=$?
    }
    _case=""
    _fail() {
        printf 'selftest FAIL [%s]: %s\n' "$_case" "$*" >&2
        fails=$((fails + 1))
    }
    _want_rc() {
        [ "$rc" -eq "$1" ] ||
            _fail "rc=$rc want=$1 stderr=$(head -c 300 "$tmp/err" | tr '\n' ' ')"
    }
    _want_out() {
        grep -q -- "$1" "$tmp/out" || _fail "stdout missing: $1"
    }
    _want_no_out() {
        grep -q -- "$1" "$tmp/out" && _fail "stdout must not contain: $1"
        return 0
    }
    _want_call() {
        grep -q -- "$1" "$tmp/calls" 2>/dev/null || _fail "fake gh call missing: $1"
    }
    _want_no_call() {
        if [ -f "$tmp/calls" ] && grep -q -- "$1" "$tmp/calls"; then
            _fail "fake gh must not be called with: $1"
        fi
        return 0
    }
    _want_err() {
        grep -q -- "$1" "$tmp/err" || _fail "stderr missing: $1"
    }
    _want_out_before() { # <first> <later>: first 的首个行号必须小于 later 的
        local a b
        a="$(grep -n -F -- "$1" "$tmp/out" | head -1 | cut -d: -f1)"
        b="$(grep -n -F -- "$2" "$tmp/out" | head -1 | cut -d: -f1)"
        if [ -z "$a" ] || [ -z "$b" ] || [ "$a" -ge "$b" ]; then
            _fail "expected order: \"$1\" (line ${a:-none}) before \"$2\" (line ${b:-none})"
        fi
        return 0
    }
    _want_max_lines() { # <max>: stdout 行数上界（防 artifact 刷屏回归，#939）
        local got
        got="$(wc -l <"$tmp/out" | tr -d '[:space:]')"
        [ "$got" -le "$1" ] || _fail "stdout has $got line(s), want <= $1"
        return 0
    }
    _ok() {
        printf 'selftest ok [%s]\n' "$_case"
    }
    _begin() {
        _case="$1"
        _f_reset
        before_fails=$fails
    }
    _end() {
        [ "$fails" -eq "$before_fails" ] && _ok
        return 0
    }
    local before_fails=0

    # 真实 run 47146065653 的失败用例名（夹具用真实形态，避免自造样本掩盖抽取缺陷）
    _write_ctest_shell() { # <file>
        cat >"$1" <<'EOF'
Start testing: Dec 03 16:14 Coordinated Universal Time
----------------------------------------------------------
End testing: Dec 03 16:14 Coordinated Universal Time
EOF
    }
    _write_linux_artifact_log() { # <file>
        cat >"$1" <<'EOF'
Start testing: Dec 03 16:23 Coordinated Universal Time
----------------------------------------------------------
255/256 Test #255: SubscriberListTest.SyncAfterClearPicksUpNewSubscribers ....***Failed    0.12 sec
The following tests FAILED:
	255 - SubscriberListTest.SyncAfterClearPicksUpNewSubscribers (Failed) fast
Errors while running CTest
EOF
        # 让「正常 artifact」确实超过小文件阈值，避免快路径用例被「过小」分支误伤
        while [ "$(wc -c <"$1")" -lt 4096 ]; do
            printf 'filler line for artifact size\n' >>"$1"
        done
    }
    _write_stale_attempt_log() { # <file> <stale-test-name>
        cat >"$1" <<EOF
Start testing: Dec 28 17:05 Coordinated Universal Time
----------------------------------------------------------
255/256 Test #255: $2 ....***Failed    1.00 sec
The following tests FAILED:
	255 - $2 (Failed) fast
Errors while running CTest
EOF
    }
    _write_windows_joblog() { # <file>
        cat >"$1" <<'EOF'
2026-12-03T16:12:36.5154297Z ##[group]Run # test.ps1 -TestDir 是 [string[]]：传目录数组
2026-12-03T16:14:17.2725466Z The following tests FAILED:
2026-12-03T16:14:17.2726168Z 	196 - MarketSourceControllerTest.AvailableAddedFollowsDbLifecycle (Failed) fast
2026-12-03T16:14:17.2726751Z 	197 - MarketSourceControllerTest.AvailableUnmanagedExeNotAdded (Failed) fast
2026-12-03T16:14:17.2737128Z Errors while running CTest
2026-12-03T16:14:17.3179297Z ##[error]Process completed with exit code 1.
EOF
    }
    _write_compile_error_log() { # <file>
        cat >"$1" <<'EOF'
2026-12-03T16:10:34.2120429Z [38/244] Building CXX object libs/platform/CMakeFiles/dzplatform.dir/src/auto_login.cpp.obj
2026-12-03T16:10:34.2870000Z D:\a\dztrader\dztrader\libs\platform\src\auto_login.cpp(12,3): error C2065: 'x': undeclared identifier
2026-12-03T16:10:35.0000000Z FAILED: [code=1] libs/platform/CMakeFiles/dzplatform.dir/src/auto_login.cpp.obj
2026-12-03T16:10:35.5000000Z ninja: build stopped: subcommand failed.
EOF
    }
    _write_clean_log() { # <file>
        cat >"$1" <<'EOF'
2026-12-03T16:10:34.2120429Z [38/244] Building CXX object libs/platform/CMakeFiles/dzplatform.dir/src/auto_login.cpp.obj
2026-12-03T16:10:36.0000000Z [39/244] Linking CXX executable libs/platform/dzplatform
2026-12-03T16:10:37.0000000Z ##[group]Run actions/upload-artifact@v4
2026-12-03T16:10:38.0000000Z   name: last-test-log-webui
EOF
    }

    # ---- 夹具 1：正常 artifact → 快路径（不拉大日志）--------------------------
    _begin "normal artifact fast path"
    _f_run_state completed failure
    _f_job 144394402508 "Linux (GCC Release)" failure "C++ Tests (incl. integration smoke)"
    _f_artifact last-test-log-linux 376692
    _write_linux_artifact_log "$FAKE_GH_ARTIFACTS/last-test-log-linux/LastTest.log"
    _f_run 47146065653
    _want_rc 1
    _want_out "SubscriberListTest.SyncAfterClearPicksUpNewSubscribers"
    _want_no_call "actions/jobs/144394402508/logs"
    _end

    # ---- 夹具 1b：含大量 0 字节 .stamp 的 artifact（#939，run 49829904236 形态）------
    # last-test-log-ctp-master 解包 1,400 个文件、其中 1,395 个是 0 字节 .stamp；旧版逐个
    # scan_log 各打一行 "no known error pattern" 标题（单次输出 3,312 行 / 380 KB）。夹具造
    # 30 个 .stamp + 一个非日志文件 + 元数据日志（CTestCostData.txt）与计数日志
    # （shard-count.txt），断言：.stamp / 非日志文件不产生输出、CTestCostData.txt 不再
    # 打印无模式尾部（#1094）、非元数据日志的无模式尾部排在 failed-tests 段之后、输出
    # 有界、failed-tests 仍被抽出、仍走 artifact 快路径（不拉 job 日志）。
    _begin "artifact with empty .stamp files skips them and stays bounded (#939)"
    _f_run_state completed failure
    _f_job 153538228965 "Windows (ctp-master)" failure "C++ Tests (shard)"
    _f_artifact last-test-log-ctp-master 629090
    mkdir -p "$FAKE_GH_ARTIFACTS/last-test-log-ctp-master/LastTestRun"
    _write_linux_artifact_log "$FAKE_GH_ARTIFACTS/last-test-log-ctp-master/LastTest.log"
    for _i in $(seq 1 30); do
        : >"$FAKE_GH_ARTIFACTS/last-test-log-ctp-master/LastTestRun/$(printf '%032d' "$_i").stamp"
    done
    printf 'error C9999: non-log artifact files are counted, not scanned\n' \
        >"$FAKE_GH_ARTIFACTS/last-test-log-ctp-master/notes.json"
    # CTestCostData.txt 是 ctest 耗时元数据（#1094）：仍扫描/计数，但不再打印无模式
    # 尾部；非元数据日志 shard-count.txt 的尾部（排队）必须排在 failed-tests 段之后。
    printf 'cost data line\n' >"$FAKE_GH_ARTIFACTS/last-test-log-ctp-master/CTestCostData.txt"
    printf 'shard count: 1498\n' >"$FAKE_GH_ARTIFACTS/last-test-log-ctp-master/shard-count.txt"
    _f_run 47146065653
    _want_rc 1
    _want_out "--- failed tests (artifact last-test-log-ctp-master/LastTest.log) ---"
    _want_out "SubscriberListTest.SyncAfterClearPicksUpNewSubscribers"
    _want_out_before "--- failed tests (artifact last-test-log-ctp-master/LastTest.log) ---" \
        "--- artifact last-test-log-ctp-master/shard-count.txt: no known error pattern; last 60 lines ---"
    _want_no_out "artifact last-test-log-ctp-master/CTestCostData.txt: no known error pattern"
    _want_no_out ".stamp"
    _want_no_out "notes.json"
    _want_no_out "error C9999"
    # #1094：CTestCostData.txt 不再打尾部、30 个 .stamp 由 #939 跳过，新实现 stdout 约
    # 10 行；旧版 30 个 .stamp 各 1 行标题即 >30 行、或 CTestCostData 60 行尾部，故 ≤30
    # 仍拦得住 #939/#1094 回退。
    _want_max_lines 30
    _want_err "scanned 3 log file(s), skipped 31 empty/.stamp/non-log file(s)"
    _want_no_call "actions/jobs/153538228965/logs"
    _end

    # ---- 夹具 1c：#1086 形态（run 51193299196）-------------------------------------
    # Linux ctp-master 分片：apps/ctp 失败、apps/dp 通过覆盖根 LastTest.log（只有通过
    # 日志），失败用例名只在 LastTestsFailed.log（`259:TdApiAssemblyTest.Connect...`）；
    # CTestCostData.txt 是三目录累积的耗时元数据。断言：artifact 计为失败证据、输出
    # failed tests 并以 exit 1 收口；不出现 inconclusive / artifact has no known error
    # pattern；CTestCostData.txt 不打尾部；failed-tests 段先于 LastTest.log 无模式尾部
    # （队列）；不拉 714 KB job 日志；stdout 有界。
    _begin "shard artifact with LastTestsFailed.log is failure evidence (#1086)"
    _f_run_state completed failure
    _f_job 158118159410 "Linux (ctp-master)" failure "C++ Tests (shard)"
    _f_artifact linux-last-test-log-ctp-master 44713
    {
        printf 'Start testing: Dec 22 23:15 UTC\n'
        printf '%s\n' '----------------------------------------------------------'
        for _t in $(seq 1 10); do
            printf '%d/120 Testing: BatchOptionsTest.Case%d\n' "$_t" "$_t"
            printf '%d/120 Test: BatchOptionsTest.Case%d\n' "$_t" "$_t"
            printf 'Command: "/home/runner/work/dztrader/dztrader/build/linux/x86_64/Release/tests/dzdp_gm_batch_options_test"\n'
            printf 'Directory: /home/runner/work/dztrader/dztrader/build/linux/x86_64/Release/apps/dp\n'
            printf 'Output:\n'
            printf '%s\n' '----------------------------------------------------------'
            printf '[ RUN      ] BatchOptionsTest.Case%d\n' "$_t"
            printf '[       OK ] BatchOptionsTest.Case%d (0 ms)\n' "$_t"
        done
    } >"$FAKE_GH_ARTIFACTS/linux-last-test-log-ctp-master/LastTest.log"
    for _t in $(seq 1 12); do
        printf 'BatchOptionsTest.Case%d 1 0.0045385\n' "$_t"
    done >"$FAKE_GH_ARTIFACTS/linux-last-test-log-ctp-master/CTestCostData.txt"
    printf '%s\n' '259:TdApiAssemblyTest.ConnectLoginDisconnectCoverProductionOpenAndDisconnectThroughTdSpi' \
        >"$FAKE_GH_ARTIFACTS/linux-last-test-log-ctp-master/LastTestsFailed.log"
    _f_run 51193299196
    _want_rc 1
    _want_out "--- failed tests (artifact linux-last-test-log-ctp-master/LastTestsFailed.log) ---"
    _want_out "259:TdApiAssemblyTest.ConnectLoginDisconnectCoverProductionOpenAndDisconnectThroughTdSpi"
    _want_no_out "inconclusive artifact"
    _want_no_out "artifact has no known error pattern"
    _want_no_out "CTestCostData.txt: no known error pattern"
    _want_out_before "--- failed tests (artifact linux-last-test-log-ctp-master/LastTestsFailed.log) ---" \
        "--- artifact linux-last-test-log-ctp-master/LastTest.log: no known error pattern; last 60 lines ---"
    _want_max_lines 80
    _want_no_call "actions/jobs/158118159410/logs"
    # --json：failed_tests 非空、verdict=failure_evidence、sources=[artifact]（语义不变）。
    _f_run 51193299196 --json
    _want_rc 1
    if ! python3 - "$tmp/out" <<'PY' 2>"$tmp/jsonerr"
import json
import sys

doc = json.load(open(sys.argv[1], encoding="utf-8"))
assert doc["verdict"] == "failure_evidence", doc
assert doc["sources"] == ["artifact"], doc
assert any(
    "TdApiAssemblyTest.ConnectLoginDisconnectCoverProductionOpenAndDisconnectThroughTdSpi" in t
    for t in doc["failed_tests"]
), json.dumps(doc, ensure_ascii=False)
PY
    then
        _fail "--json output is not the expected JSON: $(head -c 300 "$tmp/jsonerr" | tr '\n' ' ')"
    fi
    _end

    # ---- 夹具 1d：同一失败用例同时出现在 LastTest.log 与 LastTestsFailed.log（#1094）----
    # 首败即停后失败 artifact 的常态：LastTest.log 带 ctest 汇总段
    # `255 - SubscriberListTest... (Failed) fast`，LastTestsFailed.log 带 `255:...`。两处
    # 按归一用例名跨文件去重，stdout / --json 各只出现一次（#1094 审查 finding）。
    _begin "same failed test in LastTest.log and LastTestsFailed.log is deduped (#1094)"
    _f_run_state completed failure
    _f_job 158118159410 "Linux (ctp-master)" failure "C++ Tests (shard)"
    _f_artifact linux-last-test-log-ctp-master 44713
    _write_linux_artifact_log "$FAKE_GH_ARTIFACTS/linux-last-test-log-ctp-master/LastTest.log"
    printf '%s\n' '255:SubscriberListTest.SyncAfterClearPicksUpNewSubscribers' \
        >"$FAKE_GH_ARTIFACTS/linux-last-test-log-ctp-master/LastTestsFailed.log"
    _f_run 51193299196
    _want_rc 1
    _want_out "--- failed tests (artifact linux-last-test-log-ctp-master/LastTest.log) ---"
    # 注：LastTest.log 的 ERROR_PATTERN matches 块也会回显同一行（上下文），所以按
    # failed-tests 段里的精确整行计数，而不是按用例名做全文 grep。
    if [ "$(grep -cx -- '255 - SubscriberListTest.SyncAfterClearPicksUpNewSubscribers (Failed) fast' "$tmp/out")" -ne 1 ]; then
        _fail "failed test should be reported once across LastTest.log and LastTestsFailed.log"
    fi
    _want_no_out "artifact linux-last-test-log-ctp-master/LastTestsFailed.log"
    _f_run 51193299196 --json
    _want_rc 1
    if ! python3 - "$tmp/out" <<'PY' 2>"$tmp/jsonerr"
import json
import sys

doc = json.load(open(sys.argv[1], encoding="utf-8"))
assert doc["verdict"] == "failure_evidence", doc
hits = [t for t in doc["failed_tests"] if "SubscriberListTest.SyncAfterClearPicksUpNewSubscribers" in t]
assert len(hits) == 1, doc["failed_tests"]
PY
    then
        _fail "--json failed_tests not deduped across LastTest.log and LastTestsFailed.log"
    fi
    _end

    # ---- 夹具 2：被覆盖的小 artifact（206 B）+ 失败 job → 回退日志命中（AC1）---
    _begin "overwritten 206B artifact falls back to job log"
    _f_run_state completed failure
    _f_job 144396753386 "Windows (webui)" failure "C++ Tests (shard)"
    _f_artifact last-test-log-webui 206
    _write_ctest_shell "$FAKE_GH_ARTIFACTS/last-test-log-webui/LastTest.log"
    _write_windows_joblog "$FAKE_GH_JOBLOGS/144396753386.log"
    _f_run 47146065653
    _want_rc 1
    _want_out "--- failed tests (job Windows (webui)) ---"
    _want_out "196 - MarketSourceControllerTest.AvailableAddedFollowsDbLifecycle (Failed)"
    _want_out 'failed_step="C++ Tests (shard)"'
    _want_call "actions/jobs/144396753386/logs"
    _end

    # ---- 夹具 6d：聚合 job（CI gate）不拉日志（名字与 ci.yml 单源，改名会被 preflight 拦）--
    _begin "aggregate CI gate job is not scanned"
    _f_run_state completed failure
    _f_job 144394402508 "Linux (GCC Release)" failure "C++ Tests"
    _f_job 144408469348 "CI gate (required)" failure "Aggregate upstream conclusions"
    _f_artifact last-test-log-linux 376692
    _write_linux_artifact_log "$FAKE_GH_ARTIFACTS/last-test-log-linux/LastTest.log"
    _write_clean_log "$FAKE_GH_JOBLOGS/144408469348.log"
    _f_run 47146065653
    _want_rc 1
    _want_no_call "actions/jobs/144408469348/logs"
    _end

    # ---- 夹具 3：artifact 缺失 → 回退日志（编译错误，AC2）---------------------
    _begin "missing artifact falls back to job log (compile error)"
    _f_run_state completed failure
    _f_job 144396753386 "Windows (webui)" failure "Build (shard C++)"
    _write_compile_error_log "$FAKE_GH_JOBLOGS/144396753386.log"
    _f_run 47146065653
    _want_rc 1
    _want_out "error C2065"
    _want_out "inconclusive artifact"
    _end

    # ---- 夹具 4：artifact 与日志都没有证据 → inconclusive + exit 3（AC2）-----
    _begin "no evidence anywhere -> inconclusive exit 3"
    _f_run_state completed failure
    _f_job 144396753386 "Windows (webui)" failure "C++ Tests (shard)"
    _f_artifact last-test-log-webui 206
    _write_ctest_shell "$FAKE_GH_ARTIFACTS/last-test-log-webui/LastTest.log"
    _write_clean_log "$FAKE_GH_JOBLOGS/144396753386.log"
    _f_run 47146065653
    _want_rc 3
    _want_out "inconclusive"
    # 日志类文件（LastTest.log）仍保留「无模式命中」尾部输出（#939 只静音非日志与空文件）。
    _want_out "artifact last-test-log-webui/LastTest.log: no known error pattern; last 60 lines"
    _end

    # ---- 夹具 5：green run → exit 0（回归：旧版无失败 job 时 exit 1）----------
    _begin "green run exits 0"
    _f_run_state completed success
    _f_run 47445374181
    _want_rc 0
    _want_out "no failed jobs"
    _end

    # ---- 夹具 6：多失败 job，部分被 artifact 覆盖 → 只拉未覆盖的 job 日志 ---------
    # Linux 的 376 KB artifact 带失败用例（覆盖 Linux job），Windows shard 的 artifact
    # 是 206 B 空壳（无证据）→ 只回退 Windows。run 47146065653 的真实形态。
    _begin "multi-failure: covered job skipped, uncovered job log pulled"
    _f_run_state completed failure
    _f_job 144394402508 "Linux (GCC Release)" failure "C++ Tests (incl. integration smoke)"
    _f_job 144396753386 "Windows (webui)" failure "C++ Tests (shard)"
    _f_artifact last-test-log-linux 376692
    _f_artifact last-test-log-webui 206
    _write_linux_artifact_log "$FAKE_GH_ARTIFACTS/last-test-log-linux/LastTest.log"
    _write_ctest_shell "$FAKE_GH_ARTIFACTS/last-test-log-webui/LastTest.log"
    _write_windows_joblog "$FAKE_GH_JOBLOGS/144396753386.log"
    _f_run 47146065653
    _want_rc 1
    _want_out "SubscriberListTest.SyncAfterClearPicksUpNewSubscribers"
    _want_out "196 - MarketSourceControllerTest.AvailableAddedFollowsDbLifecycle (Failed)"
    _want_out 'artifact evidence covers job "Linux (GCC Release)"'
    _want_no_call "actions/jobs/144394402508/logs"
    _want_call "actions/jobs/144396753386/logs"
    _end

    # ---- 夹具 6b：多失败 job 全部被 artifact 覆盖 → 仍走快路径（AC：正常 artifact）--
    _begin "multi-failure: all jobs covered by artifact keeps fast path"
    _f_run_state completed failure
    _f_job 144394402508 "Linux (GCC Release)" failure "C++ Tests"
    _f_job 144396753386 "Windows (webui)" failure "C++ Tests (shard)"
    _f_artifact last-test-log-linux 376692
    _f_artifact last-test-log-webui 4096
    _write_linux_artifact_log "$FAKE_GH_ARTIFACTS/last-test-log-linux/LastTest.log"
    cat >"$FAKE_GH_ARTIFACTS/last-test-log-webui/LastTest.log" <<'EOF'
The following tests FAILED:
	196 - MarketSourceControllerTest.AvailableAddedFollowsDbLifecycle (Failed) fast
EOF
    _f_run 47146065653
    _want_rc 1
    _want_out "SubscriberListTest.SyncAfterClearPicksUpNewSubscribers"
    _want_out "196 - MarketSourceControllerTest.AvailableAddedFollowsDbLifecycle (Failed)"
    _want_no_call "actions/jobs/144394402508/logs"
    _want_no_call "actions/jobs/144396753386/logs"
    _end

    # ---- 夹具 6c：同平台多个失败 + 只有平台级 artifact → 无法归属，逐个回退（保守）--
    # `last-test-log-linux` 只能说明某个 Linux job 红了；两个 Linux 失败无法分辨归属，
    # 宁可多拉日志也不漏证据（反向：把「平台级 artifact」当成覆盖两个 job 是错的）。
    _begin "same-platform multi-failure is not over-covered"
    _f_run_state completed failure
    _f_job 144394500001 "Linux (libs-rest)" failure "C++ Tests (shard)"
    _f_job 144394500002 "Linux (sysmon-api)" failure "C++ Tests (shard)"
    _f_artifact last-test-log-linux 376692
    _write_linux_artifact_log "$FAKE_GH_ARTIFACTS/last-test-log-linux/LastTest.log"
    _write_windows_joblog "$FAKE_GH_JOBLOGS/144394500001.log"
    _write_windows_joblog "$FAKE_GH_JOBLOGS/144394500002.log"
    _f_run 47146065653
    _want_rc 1
    _want_call "actions/jobs/144394500001/logs"
    _want_call "actions/jobs/144394500002/logs"
    _end

    # ---- 夹具 7：小 artifact 但**有**证据 → 仍走快路径（过小只是疑似，不强制回退）
    _begin "small artifact with evidence keeps fast path"
    _f_run_state completed failure
    _f_job 144394402508 "Linux (GCC Release)" failure "C++ Tests"
    _f_artifact last-test-log-linux 400
    _write_linux_artifact_log "$FAKE_GH_ARTIFACTS/last-test-log-linux/LastTest.log"
    _f_run 47146065653
    _want_rc 1
    _want_out "SubscriberListTest.SyncAfterClearPicksUpNewSubscribers"
    _want_no_call "actions/jobs/144394402508/logs"
    _end

    # ---- 夹具 8：--no-artifact 直接扫 job 日志（不列 artifact）----------------
    _begin "--no-artifact skips artifact listing"
    _f_run_state completed failure
    _f_job 144396753386 "Windows (webui)" failure "C++ Tests (shard)"
    _write_windows_joblog "$FAKE_GH_JOBLOGS/144396753386.log"
    _f_run 47146065653 --no-artifact
    _want_rc 1
    _want_out "196 - MarketSourceControllerTest.AvailableAddedFollowsDbLifecycle (Failed)"
    _want_no_call "artifacts"
    _end

    # ---- 夹具 9：linux-last-test-log-<shard> 前缀也要能匹配（#597 分片命名）----
    _begin "shard-prefixed artifact name matches"
    _f_run_state completed failure
    _f_job 144394500000 "Linux (libs-rest)" failure "C++ Tests (shard)"
    _f_artifact linux-last-test-log-libs-rest 8000
    _write_linux_artifact_log "$FAKE_GH_ARTIFACTS/linux-last-test-log-libs-rest/LastTest.log"
    _f_run 47146065653
    _want_rc 1
    _want_out "SubscriberListTest.SyncAfterClearPicksUpNewSubscribers"
    _want_no_call "actions/jobs/144394500000/logs"
    _end

    # ---- 夹具 10：run 未完成且无证据 → exit 2（不假装有结论）----------------
    _begin "incomplete run without evidence exits 2"
    _f_run_state in_progress ""
    _f_job 144396753386 "Windows (webui)" failure "C++ Tests (shard)"
    _write_clean_log "$FAKE_GH_JOBLOGS/144396753386.log"
    _f_run 47146065653
    _want_rc 2
    _end

    # ---- 夹具 11：--job 模式直接分析指定 job --------------------------------
    _begin "--job mode reports failed step and tests"
    printf '144396753386\tWindows (webui)\tfailure\tC++ Tests (shard)\thttps://example.invalid/job/144396753386\t47146065653\n' \
        >"$FAKE_GH_JOBMETA/144396753386.tsv"
    _write_windows_joblog "$FAKE_GH_JOBLOGS/144396753386.log"
    _f_run --job 144396753386
    _want_rc 1
    _want_out 'failed_step="C++ Tests (shard)"'
    _want_out "196 - MarketSourceControllerTest.AvailableAddedFollowsDbLifecycle (Failed)"
    _end

    # ---- 夹具 11b：--job --json（回归：finalize 在 --job 模式下也要有 run 字段）--
    _begin "--job --json reports the run id"
    printf '144396753386\tWindows (webui)\tfailure\tC++ Tests (shard)\thttps://example.invalid/job/144396753386\t47146065653\n' \
        >"$FAKE_GH_JOBMETA/144396753386.tsv"
    _write_windows_joblog "$FAKE_GH_JOBLOGS/144396753386.log"
    _f_run --job 144396753386 --json
    _want_rc 1
    if ! python3 - "$tmp/out" <<'PY' 2>"$tmp/jsonerr"
import json
import sys

doc = json.load(open(sys.argv[1], encoding="utf-8"))
assert doc["run"] == 47146065653, doc
assert doc["verdict"] == "failure_evidence", doc
assert doc["jobs"][0]["failed_step"] == "C++ Tests (shard)", doc
PY
    then
        _fail "--job --json output is not the expected JSON: $(head -c 300 "$tmp/jsonerr" | tr '\n' ' ')"
    fi
    _end

    # ---- 夹具 12：--json（AC3）：stdout 必须是可解析 JSON，含 run/job/失败 step/命中行
    _begin "--json emits machine-readable evidence"
    _f_run_state completed failure
    _f_job 144396753386 "Windows (webui)" failure "C++ Tests (shard)"
    _f_artifact last-test-log-webui 206
    _write_ctest_shell "$FAKE_GH_ARTIFACTS/last-test-log-webui/LastTest.log"
    _write_windows_joblog "$FAKE_GH_JOBLOGS/144396753386.log"
    _f_run 47146065653 --json
    _want_rc 1
    if ! python3 - "$tmp/out" <<'PY' 2>"$tmp/jsonerr"
import json
import sys

doc = json.load(open(sys.argv[1], encoding="utf-8"))
assert doc["run"] == 47146065653, doc
assert doc["verdict"] == "failure_evidence", doc
assert doc["jobs"][0]["failed_step"] == "C++ Tests (shard)", doc
assert any("MarketSourceControllerTest" in t for t in doc["failed_tests"]), json.dumps(
    doc, ensure_ascii=False
)
PY
    then
        _fail "--json output is not the expected JSON: $(head -c 300 "$tmp/jsonerr" | tr '\n' ' ')"
    fi
    _end

    # ---- 夹具 13：rerun 后 attempt 2 不复用 attempt 1 的 artifact 缓存（#1259）--------
    # GitHub rerun 后 run id 不变、attempt 递增；旧版缓存键只有 run id
    # （run-<id>-artifact/<name>），会把 attempt 1 的失败证据当成当前失败输出。
    # 夹具同时预置旧版 legacy 缓存与 attempt-1 分键缓存（内容带 attempt 1 标记用例），
    # 当前 attempt=2 时必须重拉 attempt 2 的 artifact；同 attempt 的第二次调用仍复用缓存。
    _begin "attempt change: rerun attempt 2 refetches artifact instead of reusing attempt 1 cache (#1259)"
    _f_run_state completed failure 2
    _f_job 144394402508 "Linux (GCC Release)" failure "C++ Tests"
    _f_artifact last-test-log-linux 376692
    _write_linux_artifact_log "$FAKE_GH_ARTIFACTS/last-test-log-linux/LastTest.log"
    mkdir -p "$tmp/ciout/run-47146065653-artifact/last-test-log-linux"
    _write_stale_attempt_log "$tmp/ciout/run-47146065653-artifact/last-test-log-linux/LastTest.log" \
        "AttemptOneStaleTest.CacheFromOldAttempt"
    mkdir -p "$tmp/ciout/run-47146065653-attempt-1-artifact/last-test-log-linux"
    _write_stale_attempt_log \
        "$tmp/ciout/run-47146065653-attempt-1-artifact/last-test-log-linux/LastTest.log" \
        "AttemptOneStaleTest.CacheFromOldAttemptKeyed"
    _f_run 47146065653
    _want_rc 1
    _want_out "SubscriberListTest.SyncAfterClearPicksUpNewSubscribers"
    _want_out "artifact: last-test-log-linux"
    _want_no_out "AttemptOneStaleTest"
    _want_no_out "reuse artifact"
    _want_call "run view 47146065653 --json status,conclusion,attempt"
    _want_call "run download 47146065653 --name last-test-log-linux"
    # 同一 attempt 的第二次调用：命中 attempt 2 缓存并复用，不重复下载。
    : >"$tmp/calls"
    _f_run 47146065653
    _want_rc 1
    _want_out "reuse artifact: last-test-log-linux"
    _want_out "run-47146065653-attempt-2-artifact/last-test-log-linux"
    _want_no_call "run download"
    _f_run 47146065653 --json
    _want_rc 1
    if ! python3 - "$tmp/out" <<'PY' 2>"$tmp/jsonerr"
import json
import sys

doc = json.load(open(sys.argv[1], encoding="utf-8"))
assert doc["attempt"] == 2, doc
assert doc["conclusion"] == "failure", doc
assert any("SubscriberListTest.SyncAfterClearPicksUpNewSubscribers" in t for t in doc["failed_tests"]), doc
assert not any("AttemptOneStaleTest" in t for t in doc["failed_tests"]), doc
PY
    then
        _fail "--json attempt 2 output is not the expected JSON: $(head -c 300 "$tmp/jsonerr" | tr '\n' ' ')"
    fi
    _end

    # ---- 夹具 13b：--refresh 仍强制重拉（即使当前 attempt 已有缓存）-------------------
    _begin "--refresh still refetches the current attempt artifact (#1259)"
    _f_run_state completed failure 1
    _f_job 144394402508 "Linux (GCC Release)" failure "C++ Tests"
    _f_artifact last-test-log-linux 376692
    _write_linux_artifact_log "$FAKE_GH_ARTIFACTS/last-test-log-linux/LastTest.log"
    mkdir -p "$tmp/ciout/run-47146065653-attempt-1-artifact/last-test-log-linux"
    _write_stale_attempt_log \
        "$tmp/ciout/run-47146065653-attempt-1-artifact/last-test-log-linux/LastTest.log" \
        "AttemptOneStaleTest.RefreshIgnoresCache"
    _f_run 47146065653 --refresh
    _want_rc 1
    _want_out "SubscriberListTest.SyncAfterClearPicksUpNewSubscribers"
    _want_no_out "AttemptOneStaleTest"
    _want_out "artifact: last-test-log-linux"
    _want_no_out "reuse artifact"
    _want_call "run download 47146065653 --name last-test-log-linux"
    _end

    # ---- 夹具 13c：in_progress 的 conclusion 为空时 attempt 不被空列挤掉（#1259）---------
    # 生产 @tsv 为 `in_progress\t\t2`：旧解析用 IFS=$'\t' read 会把连续 tab 折叠，attempt 2
    # 左移进 conclusion、attempt 回落 1，rerun 中（attempt≥2 且 conclusion 空）仍命中
    # attempt 1 缓存。夹具断言 attempts 保持 2、conclusion 保持空、不复用 attempt 1 缓存。
    _begin "in_progress attempt 2 with empty conclusion keeps attempt and refetches artifact (#1259)"
    _f_run_state in_progress "" 2
    _f_job 144394402508 "Linux (GCC Release)" failure "C++ Tests"
    _f_artifact last-test-log-linux 376692
    _write_linux_artifact_log "$FAKE_GH_ARTIFACTS/last-test-log-linux/LastTest.log"
    mkdir -p "$tmp/ciout/run-47146065653-attempt-1-artifact/last-test-log-linux"
    _write_stale_attempt_log \
        "$tmp/ciout/run-47146065653-attempt-1-artifact/last-test-log-linux/LastTest.log" \
        "AttemptOneStaleTest.InProgressStaleCache"
    _f_run 47146065653 --force
    _want_rc 1
    _want_out "run 47146065653 attempt 2"
    _want_out "SubscriberListTest.SyncAfterClearPicksUpNewSubscribers"
    _want_no_out "AttemptOneStaleTest"
    _want_call "run download 47146065653 --name last-test-log-linux"
    _f_run 47146065653 --force --json
    _want_rc 1
    if ! python3 - "$tmp/out" <<'PY' 2>"$tmp/jsonerr"
import json
import sys

doc = json.load(open(sys.argv[1], encoding="utf-8"))
assert doc["attempt"] == 2, doc
assert doc["status"] == "in_progress", doc
assert doc["conclusion"] == "", doc
assert any("SubscriberListTest.SyncAfterClearPicksUpNewSubscribers" in t for t in doc["failed_tests"]), doc
assert not any("AttemptOneStaleTest" in t for t in doc["failed_tests"]), doc
PY
    then
        _fail "--json in_progress attempt 2 output is not the expected JSON: $(head -c 300 "$tmp/jsonerr" | tr '\n' ' ')"
    fi
    _end

    if [ "$fails" -ne 0 ]; then
        printf 'selftest: %d evidence case(s) failed\n' "$fails" >&2
        return 1
    fi
    return 0
}

# ---- 参数解析 ---------------------------------------------------------------

while [ $# -gt 0 ]; do
    case "$1" in
        -h|--help) usage; exit 0 ;;
        --selftest) SELFTEST=1; shift ;;
        --job) JOB_ID="${2:?--job 需要参数}"; shift 2 ;;
        --run)
            TARGET="${2:?--run 需要参数}"
            shift 2
            ;;
        --print-full) PRINT_FULL=1; shift ;;
        --json) JSON=1; shift ;;
        --context) CONTEXT="${2:?--context 需要参数}"; shift 2 ;;
        --refresh) REFRESH=1; shift ;;
        --no-artifact) USE_ARTIFACT=0; shift ;;
        --force) FORCE=1; shift ;;
        -*) echo "error: unknown option: $1" >&2; usage >&2; exit 2 ;;
        *)
            if [ -z "$TARGET" ]; then TARGET="$1"; shift
            else echo "error: unexpected argument: $1" >&2; exit 2; fi
            ;;
    esac
done

# --selftest 不联网、不需要 gh：在参数校验之前返回，供 preflight / CI 调用
if [ "$SELFTEST" -eq 1 ]; then
    rc=0
    selftest_pattern || rc=1
    selftest_evidence || rc=1
    [ "$rc" -eq 0 ] && printf 'selftest: ci-log evidence fallback ok\n'
    exit "$rc"
fi

if [ -z "$TARGET" ] && [ -z "$JOB_ID" ]; then
    usage >&2
    exit 2
fi
case "$CONTEXT" in
    ''|*[!0-9]*) echo "error: --context must be an integer" >&2; exit 2 ;;
esac
if [ "$JSON" -eq 1 ] && [ "$PRINT_FULL" -eq 1 ]; then
    echo "error: --json and --print-full are mutually exclusive" >&2
    exit 2
fi

resolve_python() {
    local py="${PYTHON:-}"
    if [ -z "$py" ]; then
        if command -v python3 >/dev/null 2>&1; then
            py=python3
        elif command -v python >/dev/null 2>&1; then
            py=python
        fi
    fi
    [ -n "$py" ] || return 1
    printf '%s\n' "$py"
}
PYTHON_BIN=""
if [ "$JSON" -eq 1 ]; then
    PYTHON_BIN="$(resolve_python)" || {
        echo "error: --json needs python3 (or set PYTHON=/path/to/python)" >&2
        exit 2
    }
fi

GH_BIN="${GH:-gh}"
if ! command -v "$GH_BIN" >/dev/null 2>&1; then
    if [ -x "${HOME}/.local/bin/gh" ]; then
        GH_BIN="${HOME}/.local/bin/gh"
    else
        echo "error: gh not found; set GH=/path/to/gh" >&2
        exit 2
    fi
fi

# gh 缓存：~/.cache/gh 只读时回退到仓库 .cache/（XDG_CACHE_HOME）
gh_cache_ok=0
if mkdir -p "$HOME/.cache/gh" 2>/dev/null &&
    touch "$HOME/.cache/gh/.dz_ci_log_probe" 2>/dev/null; then
    gh_cache_ok=1
fi
rm -f "$HOME/.cache/gh/.dz_ci_log_probe" 2>/dev/null || true
if [ "$gh_cache_ok" -eq 0 ] && [ -z "${XDG_CACHE_HOME:-}" ]; then
    export XDG_CACHE_HOME="$ROOT/.cache"
fi
mkdir -p "$OUTDIR" "${XDG_CACHE_HOME:-$HOME/.cache}"

WORK="$(mktemp -d)" || {
    echo "error: mktemp failed" >&2
    exit 2
}
trap 'rm -rf "$WORK"' EXIT
: >"$WORK/meta.tsv"
: >"$WORK/artifacts.tsv"
: >"$WORK/evidence_artifacts.txt"
: >"$WORK/jobs.tsv"
: >"$WORK/matches.tsv"
: >"$WORK/failed_tests.tsv"
: >"$WORK/hints.txt"

REPO="$("$GH_BIN" repo view --json nameWithOwner --jq .nameWithOwner 2>/dev/null)" || {
    echo "error: cannot resolve repo (run inside the git clone)" >&2
    exit 2
}

# ---- 证据记录 ---------------------------------------------------------------

record_meta() { # <key> <value>
    printf '%s\t%s\n' "$1" "$2" >>"$WORK/meta.tsv"
}

record_hint() {
    printf '%s\n' "$1" >>"$WORK/hints.txt"
}

# ---- 日志扫描 ---------------------------------------------------------------

# 打印失败用例段（agent 的第一落点）；同时写 JSON 用记录。有失败用例返回 0；跨文件
# 重复用例（同一 artifact 内 LastTest.log 与 LastTestsFailed.log 同含一个失败用例）只
# 输出/记录首次出现的条目，重复文件返回 1 但不影响 SCAN_FAILED（用于抑制无模式尾部）。
print_failed_tests() { # <file> <label>
    local file="$1" label="$2" tests line key matched=0 out_line
    local -a new_lines=()
    tests="$(extract_failed_tests "$file")"
    [ -n "$tests" ] || return 1
    while IFS= read -r line; do
        [ -n "$line" ] || continue
        matched=$((matched + 1))
        key="$(failed_test_key "$line")"
        if [ -n "${FAILED_TEST_KEYS[$key]:-}" ]; then
            continue
        fi
        FAILED_TEST_KEYS[$key]=1
        new_lines+=("$line")
        printf '%s\t%s\n' "$label" "$line" >>"$WORK/failed_tests.tsv"
    done <<<"$tests"
    SCAN_FAILED=$matched
    [ "${#new_lines[@]}" -gt 0 ] || return 1
    sayf -- '--- failed tests (%s) ---\n' "$label"
    for out_line in "${new_lines[@]}"; do
        say "$out_line"
    done
    return 0
}

# 打印「无已知错误模式」的末尾 60 行（保留旧行为：无模式命中时 agent 仍需要一段可读的
# 尾部去判断「是超时/被取消，还是日志截断」）。
print_no_pattern_tail() { # <file> <label>
    sayf -- '--- %s: no known error pattern; last 60 lines ---\n' "$2"
    strip_showincludes <"$1" 2>/dev/null | norm_stream | tail -n 60 | say_stream
}

# 打印错误模式命中块（context 行）；没有命中的类别打末尾 60 行（保留旧行为：无模式
# 命中时 agent 仍需要一段可读的尾部去判断「是超时/被取消，还是日志截断」）。
# #1094：
#   - CTestCostData.txt 是 ctest 耗时元数据，不打印无模式尾部（仍照常扫描、仍计入
#     scanned 计数；命中 ERROR_PATTERN 照常报）。
#   - artifact 扫描期间（DEFER_TAILS=1）把无模式尾部排队，等该 artifact 全部文件扫完
#     （所有 failed-tests 段都已输出）后再统一打印；job 日志 / --job 仍是即时尾部。
print_error_matches() { # <file> <label>
    local file="$1" label="$2" block count=0 line suppress_tail=0
    block="$(strip_showincludes <"$file" 2>/dev/null |
        grep -n -B"$CONTEXT" -A"$CONTEXT" -E "$ERROR_PATTERN" | head -n 120 || true)"
    if [ -n "$block" ]; then
        sayf -- '--- %s matches (context +/-%s) ---\n' "$label" "$CONTEXT"
        say "$block"
    elif [ "$SCAN_FAILED" -eq 0 ]; then
        case "${file##*/}" in
            CTestCostData.txt) suppress_tail=1 ;;
        esac
        if [ "$suppress_tail" -eq 0 ]; then
            if [ "$DEFER_TAILS" -eq 1 ]; then
                DEFERRED_TAILS+=("$file"$'\t'"$label")
            else
                print_no_pattern_tail "$file" "$label"
            fi
        fi
    fi
    while IFS= read -r line; do
        [ -n "$line" ] || continue
        count=$((count + 1))
        if [ "$count" -le "$MAX_JSON_MATCHES" ]; then
            printf '%s\t%s\n' "$label" "$(norm_line "$line")" >>"$WORK/matches.tsv"
        fi
    done < <(strip_showincludes <"$file" 2>/dev/null | grep -E "$ERROR_PATTERN" || true)
    SCAN_MATCHES=$count
}

# 扫描一份日志（artifact 文件或 job 日志）：先失败用例段，再错误模式命中。
# 结果计数放 SCAN_MATCHES / SCAN_FAILED；不在这里判定退出码。
scan_log() { # <file> <label>
    local file="$1" label="$2"
    SCAN_MATCHES=0
    SCAN_FAILED=0
    if [ "$PRINT_FULL" -eq 1 ]; then
        sayf -- '--- %s (full) ---\n' "$label"
        [ "$JSON" -eq 1 ] || cat "$file"
    fi
    print_failed_tests "$file" "$label"
    print_error_matches "$file" "$label"
}

# artifact 文件是否要按日志扫描（#939）：空文件 / *.stamp（ctest LastTestRun 标记）跳过；
# 只扫日志类文件（LastTest.log / LastTestsFailed.log / *.log / *.txt；LastTestsFailed.log
# 由 `*.log` 覆盖），非日志文件只记计数、不读内容（#1094 保留该口径）。
is_artifact_log_file() { # <file>
    case "${1##*/}" in
        LastTest.log|*.log|*.txt) ;;
        *) return 1 ;;
    esac
    [ -s "$1" ]
}

# ---- artifact 快路径 --------------------------------------------------------

# 列出并扫描 artifact。有失败证据返回 0；否则返回 1 并把原因写进 ARTIFACT_REASON。
# 缓存目录按 RUN_ID + RUN_ATTEMPT 分键（#1259），旧 attempt 的缓存不会命中当前调用。
# #597 起 artifact 名带分片后缀，且 Linux 侧命名是 `linux-last-test-log-<shard>` /
# `linux-smoke-last-test-log` —— 旧的 `^前缀` 匹配只能取到 Windows 分片，这里改成
# `(^|-)前缀(-|$)`，把两种前缀都收进来（否则又退化成拉 14 MB 日志）。
analyze_artifacts() {
    local meta names name bytes dir art_files art_scanned art_skipped art_matches art_failed f
    local tail_entry tail_file tail_label
    meta="$("$GH_BIN" api --paginate "repos/${REPO}/actions/runs/${RUN_ID}/artifacts" \
        --jq '.artifacts[] | select(.expired == false) | "\(.name)\t\(.size_in_bytes)"' 2>/dev/null)" || {
        ARTIFACT_REASON="cannot list artifacts"
        return 1
    }
    names="$(printf '%s\n' "$meta" |
        awk -F'\t' -v re="(^|-)${ARTIFACT}(-|\$)" 'NF && $1 ~ re { printf "%s\t%s\n", $1, $2 }')"
    if [ -z "$names" ]; then
        ARTIFACT_REASON="no artifact matching '$ARTIFACT'"
        return 1
    fi
    ARTIFACT_COUNT=0
    ARTIFACT_BYTES=0
    ARTIFACT_MATCHES=0
    ARTIFACT_FAILED=0
    while IFS=$'\t' read -r name bytes; do
        [ -n "$name" ] || continue
        case "$bytes" in ''|*[!0-9]*) bytes=0 ;; esac
        ARTIFACT_COUNT=$((ARTIFACT_COUNT + 1))
        ARTIFACT_BYTES=$((ARTIFACT_BYTES + bytes))
        dir="$OUTDIR/run-${RUN_ID}-attempt-${RUN_ATTEMPT}-artifact/$name"
        if [ "$REFRESH" -eq 0 ] && [ -d "$dir" ] && [ -n "$(ls -A "$dir" 2>/dev/null)" ]; then
            say "reuse artifact: $name ($bytes bytes) -> $dir"
        else
            rm -rf "$dir"
            mkdir -p "$dir"
            if "$GH_BIN" run download "$RUN_ID" --name "$name" --dir "$dir" >/dev/null 2>&1; then
                say "artifact: $name ($bytes bytes) -> $dir"
            else
                note "note: artifact '$name' download failed (expired?); will fall back to job logs"
                printf '%s\t%s\t%s\t%s\n' "$name" "$bytes" 0 0 >>"$WORK/artifacts.tsv"
                continue
            fi
        fi
        art_files=0
        art_scanned=0
        art_skipped=0
        art_matches=0
        art_failed=0
        FAILED_TEST_KEYS=()
        DEFER_TAILS=1
        DEFERRED_TAILS=()
        while IFS= read -r f; do
            art_files=$((art_files + 1))
            # #939：0 字节文件与 *.stamp 在扫描前跳过（不再各打一行 "no known error pattern"
            # 标题）；只读日志类文件（LastTest.log / *.log / *.txt），非日志文件只记计数。
            if ! is_artifact_log_file "$f"; then
                art_skipped=$((art_skipped + 1))
                continue
            fi
            art_scanned=$((art_scanned + 1))
            scan_log "$f" "artifact $name/$(basename "$f")"
            art_matches=$((art_matches + SCAN_MATCHES))
            art_failed=$((art_failed + SCAN_FAILED))
        done < <(
            # #1094：扫描顺序 LastTest.log → LastTestsFailed.log → 其余文件。failed-tests
            # 段是 agent 第一落点：失败目录的 LastTest.log（含断言输出）最先，
            # LastTestsFailed.log（ctest 写出的失败用例名清单）紧随其后，最后才是其余
            # 日志（含 CTestCostData.txt / shard-count.txt 等元数据/计数文件）。#939 的
            # LastTest.log 优先规则保留并扩展为三段。
            find "$dir" -type f -name 'LastTest.log' | sort
            find "$dir" -type f -name 'LastTestsFailed.log' | sort
            find "$dir" -type f ! -name 'LastTest.log' ! -name 'LastTestsFailed.log' | sort
        )
        DEFER_TAILS=0
        # #1094：本 artifact 的无证据日志尾部在这里统一打印——所有 failed-tests 段已
        # 输出完毕（延迟只影响打印时机，不改变 SCAN_MATCHES / SCAN_FAILED 的 per-file
        # 重置与计数，也不影响 --json 的 failed_tests/matches）。
        for tail_entry in "${DEFERRED_TAILS[@]:-}"; do
            [ -n "$tail_entry" ] || continue
            IFS=$'\t' read -r tail_file tail_label <<<"$tail_entry"
            print_no_pattern_tail "$tail_file" "$tail_label"
        done
        DEFERRED_TAILS=()
        ARTIFACT_MATCHES=$((ARTIFACT_MATCHES + art_matches))
        ARTIFACT_FAILED=$((ARTIFACT_FAILED + art_failed))
        printf '%s\t%s\t%s\t%s\n' "$name" "$bytes" "$art_files" "$art_matches" >>"$WORK/artifacts.tsv"
        if [ "$art_skipped" -gt 0 ]; then
            note "note: artifact '$name': scanned $art_scanned log file(s), skipped $art_skipped empty/.stamp/non-log file(s)"
        fi
        # 记录证据 artifact 名：回退判定时用来判断失败 job 是否已被覆盖（见
        # job_covered_by_artifact）。无证据的 artifact（206 B 空壳）不进这份清单。
        if [ $((art_matches + art_failed)) -gt 0 ]; then
            printf '%s\n' "$name" >>"$WORK/evidence_artifacts.txt"
        fi
    done <<<"$names"
    if [ $((ARTIFACT_MATCHES + ARTIFACT_FAILED)) -gt 0 ]; then
        return 0
    fi
    if [ "$ARTIFACT_BYTES" -lt "$MIN_ARTIFACT_BYTES" ]; then
        ARTIFACT_REASON="artifact too small (${ARTIFACT_BYTES} B < ${MIN_ARTIFACT_BYTES} B): likely overwritten by a later upload step"
    else
        ARTIFACT_REASON="artifact has no known error pattern"
    fi
    say "inconclusive artifact: $ARTIFACT_REASON"
    return 1
}

# ---- jobs API / job 日志 ----------------------------------------------------

# 取 run 的 job 元数据（一次 API），失败 job 写进 FAILED_JOB_LINES。
# 中间格式（与 gh --jq 输出一致，selftest 夹具同形）：
#   id \t name \t state \t failed_step \t html_url
# API 失败时 JOBS_API_RC 非 0（调用方按环境错误 exit 2，别把「读不到」当成「没有失败 job」）。
load_failed_jobs() {
    FAILED_JOB_LINES=()
    JOBS_API_RC=0
    local out="$WORK/jobs-api.tsv" id name state step url
    "$GH_BIN" api --paginate "repos/${REPO}/actions/runs/${RUN_ID}/jobs" \
        --jq '.jobs[] | [ .id, .name, (.conclusion // .status), ([.steps[] | select(.conclusion=="failure" or .conclusion=="timed_out" or .conclusion=="cancelled") | .name] | first // "-"), (.html_url // "-") ] | @tsv' \
        >"$out" 2>/dev/null || JOBS_API_RC=$?
    [ "$JOBS_API_RC" -eq 0 ] || return 0
    while IFS=$'\t' read -r id name state step url; do
        [ -n "$id" ] || continue
        case "$state" in
            failure|cancelled|timed_out)
                FAILED_JOB_LINES+=("$id"$'\t'"$name"$'\t'"$state"$'\t'"${step:--}"$'\t'"${url:--}")
                ;;
        esac
    done <"$out"
}

# 聚合 job（ci-gate）是「上游一红它必红」的汇总 job：自身没有 artifact、日志里只有
# `ci-gate: FAILED (n mismatch(es))`，回退时跳过（失败 step 已在 summary 里给出）。
# 名字默认值与 ci.yml 的 ci-gate.name 单源由 check_ci_gate_wiring.py 机械校验。
is_meta_failed_job() {
    [ "$1" = "$META_JOB_NAME" ]
}

print_failed_jobs_summary() {
    local line id name state step url count=0
    for line in "${FAILED_JOB_LINES[@]:-}"; do
        [ -n "$line" ] || continue
        count=$((count + 1))
    done
    say "failed jobs in run $RUN_ID: $count"
    for line in "${FAILED_JOB_LINES[@]:-}"; do
        [ -n "$line" ] || continue
        IFS=$'\t' read -r id name state step url <<<"$line"
        say "  $name | state=$state | failed_step=\"$step\" | $url"
    done
}

# job 的失败证据是否已被某个 evidence artifact 覆盖（覆盖 = 不必再拉该 job 的大日志）。
# 判据（保守：宁可多拉一份日志，也不把未覆盖的失败 job 认成已覆盖）：
#   1) evidence artifact 名去掉 artifact 前缀后的**区分性 token**（去掉 last/test/log 与
#      平台名）出现在 job 名里：`last-test-log-webui` ↔ `Windows (webui)`、
#      `linux-last-test-log-libs-rest` ↔ `Linux (libs-rest)`、`last-test-log-smoke` ↔
#      `Linux smoke (integration)`；
#   2) artifact 只剩平台名（`last-test-log-linux` ↔ `Linux (GCC Release)`）时，仅当该
#      平台**只有 1 个**失败 job 才算覆盖——多个同平台失败分辨不出归属，逐个拉。
job_covered_by_artifact() { # <job-name> <same-platform-failed-count>
    local job="$1" same_platform="$2" art tokens t
    [ -s "$WORK/evidence_artifacts.txt" ] || return 1
    local lower_job
    lower_job="$(printf '%s' "$job" | tr '[:upper:]' '[:lower:]')"
    while IFS= read -r art; do
        [ -n "$art" ] || continue
        tokens="$(printf '%s' "$art" | tr '[:upper:]' '[:lower:]' |
            tr -cs 'a-z0-9' '\n' | grep -vxE 'last|test|log' || true)"
        local meaningful=0 platform_ok=0
        while IFS= read -r t; do
            [ -n "$t" ] || continue
            case "$t" in
                linux|windows)
                    case "$lower_job" in
                        "${t}"*) platform_ok=1 ;;
                    esac
                    continue
                    ;;
            esac
            meaningful=1
            if printf '%s' "$lower_job" | tr -cs 'a-z0-9' '\n' | grep -qxF -- "$t"; then
                return 0
            fi
        done <<<"$tokens"
        if [ "$meaningful" -eq 0 ] && [ "$platform_ok" -eq 1 ] && [ "$same_platform" -eq 1 ]; then
            return 0
        fi
    done <"$WORK/evidence_artifacts.txt"
    return 1
}

# 决定哪些失败 job 需要回退拉日志：未被 artifact 证据覆盖的。聚合 job 写进 jobs.tsv
# （log=-，保持 --json 的 jobs 全集）但不拉日志。
build_fallback_job_list() {
    FALLBACK_JOB_LINES=()
    local line id name state step url platform
    local linux_failed=0 windows_failed=0
    for line in "${FAILED_JOB_LINES[@]:-}"; do
        [ -n "$line" ] || continue
        IFS=$'\t' read -r id name state step url <<<"$line"
        is_meta_failed_job "$name" && continue
        case "$name" in
            Linux*) linux_failed=$((linux_failed + 1)) ;;
            Windows*) windows_failed=$((windows_failed + 1)) ;;
        esac
    done
    for line in "${FAILED_JOB_LINES[@]:-}"; do
        [ -n "$line" ] || continue
        IFS=$'\t' read -r id name state step url <<<"$line"
        if is_meta_failed_job "$name"; then
            printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$id" "$name" "$state" "$step" "-" 0 >>"$WORK/jobs.tsv"
            continue
        fi
        platform=0
        case "$name" in
            Linux*) platform="$linux_failed" ;;
            Windows*) platform="$windows_failed" ;;
        esac
        if job_covered_by_artifact "$name" "$platform"; then
            say "artifact evidence covers job \"$name\"; skipping its job log"
            continue
        fi
        FALLBACK_JOB_LINES+=("$line")
    done
}

# 下载（或复用）job 日志并剥 ANSI；返回非 0 表示拉取失败（不在这里决定退出码）。
fetch_job_log() { # <job-id> <name>
    local id="$1" name="$2"
    local out="$OUTDIR/job-${id}.log"
    local err="$OUTDIR/job-${id}.err"
    if [ "$REFRESH" -eq 0 ] && [ -s "$out" ]; then
        say "reuse log: $out ($(wc -c <"$out") bytes) job=${name:-$id}"
        return 0
    fi
    if ! "$GH_BIN" api "repos/${REPO}/actions/jobs/${id}/logs" \
        --allow-escape-sequences >"$out" 2>"$err"; then
        note "note: fetch job $id failed: $(head -n 1 "$err" 2>/dev/null)"
        return 1
    fi
    strip_ansi <"$out" >"${out}.tmp" && mv "${out}.tmp" "$out"
    local size
    size=$(wc -c <"$out")
    say "saved: $out ($size bytes) job=${name:-$id}"
    if [ "$size" -ge "$MAX_BYTES" ]; then
        note "note: log is large (${size} bytes); artifact '$ARTIFACT' is usually ~200KB when present"
    fi
    return 0
}

# 回退路径：逐个未覆盖的失败 job 打印失败 step → 拉日志 → 扫失败用例段与错误模式。
scan_failed_job_logs() {
    local line id name state step url out
    for line in "${FALLBACK_JOB_LINES[@]:-}"; do
        [ -n "$line" ] || continue
        IFS=$'\t' read -r id name state step url <<<"$line"
        say ""
        say "--- job $name (failed step: \"$step\") ---"
        if ! fetch_job_log "$id" "$name"; then
            printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$id" "$name" "$state" "$step" "fetch-failed" 0 >>"$WORK/jobs.tsv"
            continue
        fi
        out="$OUTDIR/job-${id}.log"
        FAILED_TEST_KEYS=()
        scan_log "$out" "job $name"
        JOB_MATCHES=$((JOB_MATCHES + SCAN_MATCHES))
        JOB_FAILED=$((JOB_FAILED + SCAN_FAILED))
        printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$id" "$name" "$state" "$step" "$out" "$SCAN_MATCHES" >>"$WORK/jobs.tsv"
    done
}

# ---- 收尾：JSON / 退出码 ----------------------------------------------------

# --json 输出：run/job/失败 step/命中行（ticket AC），供 agent 直接消费。
# 中间文件由本脚本写入，python 只做转义与结构组装（不用 jq，避免多一个依赖）。
emit_json() { # <verdict> <artifact-source:0|1> <job-source:0|1>
    local verdict="$1" from_artifact="$2" from_job="$3"
    "$PYTHON_BIN" - "$WORK" "$verdict" "$from_artifact" "$from_job" <<'PY'
import json
import pathlib
import sys

work = pathlib.Path(sys.argv[1])
verdict = sys.argv[2]
from_artifact = sys.argv[3] == "1"
from_job = sys.argv[4] == "1"


def read_rows(name, ncols):
    rows = []
    path = work / name
    if not path.is_file():
        return rows
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        if not line:
            continue
        parts = line.split("\t")
        parts += [""] * (ncols - len(parts))
        rows.append(parts[:ncols])
    return rows


meta = dict(read_rows("meta.tsv", 2))
artifact_rows = read_rows("artifacts.tsv", 4)
jobs = []
for jid, name, state, step, log, matches in read_rows("jobs.tsv", 6):
    jobs.append(
        {
            "id": int(jid) if jid.isdigit() else jid,
            "name": name,
            "state": state,
            "failed_step": step,
            "log": log,
            "matches": int(matches) if matches.isdigit() else 0,
        }
    )
sources = []
if from_artifact:
    sources.append("artifact")
if from_job:
    sources.append("job_log")
doc = {
    "run": int(meta["run"]) if meta.get("run", "").isdigit() else meta.get("run"),
    "status": meta.get("status", ""),
    "conclusion": meta.get("conclusion", ""),
    "verdict": verdict,
    "sources": sources,
    "inconclusive_reason": meta.get("inconclusive_reason") or None,
    "artifact": {
        "count": int(meta.get("artifact_count", "0") or 0),
        "bytes": int(meta.get("artifact_bytes", "0") or 0),
        "min_bytes": int(meta.get("min_artifact_bytes", "0") or 0),
        "reason": meta.get("artifact_reason") or None,
        "files": [
            {
                "name": name,
                "bytes": int(nbytes) if nbytes.isdigit() else 0,
                "files": int(nfiles) if nfiles.isdigit() else 0,
                "matches": int(nmatches) if nmatches.isdigit() else 0,
            }
            for name, nbytes, nfiles, nmatches in artifact_rows
        ],
    },
    "jobs": jobs,
    "failed_tests": [t for _src, t in read_rows("failed_tests.tsv", 2)],
    "matches": [{"source": src, "line": line} for src, line in read_rows("matches.tsv", 2)],
    "hints": [
        line
        for line in (work / "hints.txt").read_text(encoding="utf-8", errors="replace").splitlines()
        if line
    ]
    if (work / "hints.txt").is_file()
    else [],
}
if meta.get("attempt", "").isdigit():
    doc["attempt"] = int(meta["attempt"])
print(json.dumps(doc, ensure_ascii=False, indent=2))
PY
}

# 打印结论 + 退出码。--json 时只输出 JSON；human 模式输出 inconclusive 说明与 hints。
finalize() { # <rc> <verdict>
    local rc="$1" verdict="$2"
    record_meta run "$RUN_ID"
    record_meta status "$RUN_STATUS"
    record_meta conclusion "$RUN_CONCLUSION"
    [ -n "$RUN_ATTEMPT" ] && record_meta attempt "$RUN_ATTEMPT"
    record_meta artifact_count "$ARTIFACT_COUNT"
    record_meta artifact_bytes "$ARTIFACT_BYTES"
    record_meta min_artifact_bytes "$MIN_ARTIFACT_BYTES"
    record_meta artifact_reason "$ARTIFACT_REASON"
    record_meta inconclusive_reason "$INCONCLUSIVE_REASON"
    record_meta verdict "$verdict"
    if [ "$verdict" = "inconclusive" ]; then
        record_hint "no failure evidence found; pass --print-full to dump a log, or --refresh to re-fetch"
        if [ "$ARTIFACT_REASON" != "" ]; then
            record_hint "artifact: $ARTIFACT_REASON"
        fi
        if [ "$INCONCLUSIVE_REASON" != "" ]; then
            record_hint "reason: $INCONCLUSIVE_REASON"
        fi
        record_hint "the run may have been cancelled/timed out before writing test logs"
    fi
    if [ "$JSON" -eq 1 ]; then
        local from_artifact=0 from_job=0
        [ $((ARTIFACT_MATCHES + ARTIFACT_FAILED)) -gt 0 ] && from_artifact=1
        [ $((JOB_MATCHES + JOB_FAILED)) -gt 0 ] && from_job=1
        emit_json "$verdict" "$from_artifact" "$from_job" || return 2
    else
        if [ "$verdict" = "inconclusive" ]; then
            say ""
            say "ci-log: inconclusive - no failure evidence found for run ${RUN_ID:-$JOB_ID}"
            [ "$ARTIFACT_REASON" != "" ] && say "  artifact: $ARTIFACT_REASON"
            [ "$INCONCLUSIVE_REASON" != "" ] && say "  reason: $INCONCLUSIVE_REASON"
            say "hint: pass --print-full to dump a log, or --refresh to re-fetch"
            say "hint: the run may have been cancelled/timed out before writing test logs"
        fi
    fi
    return "$rc"
}

# ---- 单 job 模式 ------------------------------------------------------------

if [ -n "$JOB_ID" ]; then
    case "$JOB_ID" in
        ''|*[!0-9]*) echo "error: --job must be a numeric job id" >&2; exit 2 ;;
    esac
    JOB_META="$("$GH_BIN" api "repos/${REPO}/actions/jobs/${JOB_ID}" \
        --jq '[ .id, .name, (.conclusion // .status), ([.steps[] | select(.conclusion=="failure" or .conclusion=="timed_out" or .conclusion=="cancelled") | .name] | first // "-"), (.html_url // "-"), (.run_id // "") ] | @tsv' 2>/dev/null)" || JOB_META=""
    if [ -z "$JOB_META" ]; then
        echo "error: cannot read job $JOB_ID" >&2
        exit 2
    fi
    IFS=$'\t' read -r _jid JOB_NAME JOB_STATE JOB_STEP JOB_URL RUN_ID <<<"$JOB_META"
    RUN_STATUS="completed"
    RUN_CONCLUSION="$JOB_STATE"
    say "job $JOB_ID: name=\"$JOB_NAME\" state=$JOB_STATE failed_step=\"$JOB_STEP\" $JOB_URL"
    if [ "$JOB_STATE" = "success" ]; then
        say "job $JOB_ID is success; nothing failed"
        finalize 0 green
        exit $?
    fi
    if ! fetch_job_log "$JOB_ID" "$JOB_NAME"; then
        echo "error: cannot fetch logs for job $JOB_ID" >&2
        exit 2
    fi
    FAILED_TEST_KEYS=()
    scan_log "$OUTDIR/job-${JOB_ID}.log" "job $JOB_NAME"
    JOB_MATCHES=$SCAN_MATCHES
    JOB_FAILED=$SCAN_FAILED
    printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$JOB_ID" "$JOB_NAME" "$JOB_STATE" "$JOB_STEP" \
        "$OUTDIR/job-${JOB_ID}.log" "$SCAN_MATCHES" >>"$WORK/jobs.tsv"
    if [ $((JOB_MATCHES + JOB_FAILED)) -gt 0 ]; then
        finalize 1 failure_evidence
        exit $?
    fi
    INCONCLUSIVE_REASON="job $JOB_ID log has no failure evidence"
    finalize 3 inconclusive
    exit $?
fi

# ---- run 模式 ---------------------------------------------------------------

# 允许传 run URL；取最后一段数字作为 run id
RUN_ID="${TARGET##*/}"
case "$RUN_ID" in
    ''|*[!0-9]*)
        echo "error: not a run id or run url: $TARGET" >&2
        exit 2
        ;;
esac

STATUS_LINE="$("$GH_BIN" run view "$RUN_ID" --json status,conclusion,attempt \
    --jq '[.status, (.conclusion // ""), (.attempt // 1)] | @tsv' 2>/dev/null)" || STATUS_LINE=""
if [ -z "$STATUS_LINE" ]; then
    echo "error: cannot read run $RUN_ID (invalid id or API error)" >&2
    exit 2
fi
# @tsv 第二列 conclusion 可能为空（in_progress / conclusion=null）。不用 IFS=$'\t' read：
# IFS 空白（tab）会把连续分隔符折叠，`status\t\t2` 的 attempt 会左移进 conclusion；按列 cut
# 保留空列，attempt 仍从第 3 列取。
RUN_STATUS="$(printf '%s\n' "$STATUS_LINE" | cut -f1)"
RUN_CONCLUSION="$(printf '%s\n' "$STATUS_LINE" | cut -f2)"
RUN_ATTEMPT="$(printf '%s\n' "$STATUS_LINE" | cut -f3)"
case "$RUN_ATTEMPT" in
    ''|*[!0-9]*|0) RUN_ATTEMPT=1 ;;
esac
say "run $RUN_ID attempt $RUN_ATTEMPT"
if [ "$RUN_STATUS" != "completed" ]; then
    note "ci-log: run $RUN_ID is still $RUN_STATUS; failed-job logs may be incomplete"
fi

load_failed_jobs
if [ "$JOBS_API_RC" -ne 0 ]; then
    echo "error: cannot list jobs for run $RUN_ID (gh api exit $JOBS_API_RC)" >&2
    exit 2
fi
if [ "${#FAILED_JOB_LINES[@]}" -eq 0 ]; then
    if [ "$RUN_STATUS" = "completed" ] && [ "$RUN_CONCLUSION" = "success" ]; then
        say "no failed jobs in run $RUN_ID (conclusion=success)"
        finalize 0 green
        exit $?
    fi
    if [ "$RUN_STATUS" != "completed" ] && [ "$FORCE" -eq 0 ]; then
        echo "error: run $RUN_ID is still $RUN_STATUS and has no failed jobs yet" >&2
        echo "hint: wait for it to finish (./scripts/wait-ci.sh --run $RUN_ID), then rerun with --refresh" >&2
        echo "hint: or pass --force to try downloading partial logs now" >&2
        exit 2
    fi
    INCONCLUSIVE_REASON="no failed jobs in run (conclusion=${RUN_CONCLUSION:-unknown})"
    say "no failed jobs in run $RUN_ID (conclusion=${RUN_CONCLUSION:-unknown})"
    finalize 3 inconclusive
    exit $?
fi

# 1) artifact 快路径：artifact 证据**覆盖到的 job** 不拉大日志，#618 审查后按 job 判定
#    （`last-test-log-webui` ↔ `Windows (webui)`），而不是「多失败 job 一律拉全量」。
if [ "$USE_ARTIFACT" -eq 1 ]; then
    analyze_artifacts || true
else
    ARTIFACT_REASON="--no-artifact"
fi

# 2) 失败 step 名先给出来（jobs API 秒级）；再算哪些 job 的失败证据没被 artifact 覆盖
print_failed_jobs_summary
build_fallback_job_list

if [ "${#FALLBACK_JOB_LINES[@]}" -gt 0 ]; then
    if [ "$RUN_STATUS" != "completed" ] && [ "$FORCE" -eq 0 ]; then
        echo "error: run $RUN_ID is still $RUN_STATUS and no artifact evidence is available" >&2
        echo "hint: wait for it to finish (./scripts/wait-ci.sh --run $RUN_ID), then rerun with --refresh" >&2
        echo "hint: or pass --force to try downloading partial failed-job logs now" >&2
        exit 2
    fi
    if [ $((ARTIFACT_MATCHES + ARTIFACT_FAILED)) -eq 0 ]; then
        say "inconclusive artifact, falling back to failed job logs: ${ARTIFACT_REASON:-artifact has no failure evidence}"
    else
        say "falling back to job logs for ${#FALLBACK_JOB_LINES[@]} failed job(s) without artifact evidence"
    fi
    scan_failed_job_logs
fi

if [ $((ARTIFACT_MATCHES + ARTIFACT_FAILED + JOB_MATCHES + JOB_FAILED)) -gt 0 ]; then
    finalize 1 failure_evidence
    exit $?
fi

INCONCLUSIVE_REASON="failed job logs contain no known error pattern"
finalize 3 inconclusive
exit $?
