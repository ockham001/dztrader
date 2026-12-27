#!/usr/bin/env bash
# gate.sh — agent 侧运行重命令的唯一安全入口（build / test / preflight / wait-ci）
#
# 为什么需要它（本仓复盘实测）：
# 1) `./scripts/build.sh ... 2>&1 | tail -20` 的退出码取自 tail：构建/测试失败被记成 0
#    （#75 的 wait-ci 超时、#81 的 ninja 失败都出现过这种假绿）；
# 2) 输出落盘 + 失败打关键行：agent 不需要读几 MB 日志；
# 3) ccache 需要 CCACHE_DIR（见 scripts/ccache-env.sh），否则新 worktree 构建直接失败。
#
# 并发串行**不在这里**：build.sh / test.sh / frontend-check.sh 自己取 `.cache/build.lock`
# （见 scripts/build-lock.sh；前端五件套自 #1027 起同锁串行）。
# 早期版本 gate.sh 持锁后再调叶子脚本，父子进程各持一个 open file description 会互相等待
# —— 死锁（#168 审查发现）。所以「谁真正操作构建树，谁加锁」，gate.sh 只做日志与退出码。
#
# 用法:
#   ./scripts/gate.sh build [--tail N] [build.sh 参数...]
#   ./scripts/gate.sh test  [--tail N] [test.sh 参数...]
#   ./scripts/gate.sh test --list                    # 直通 ctest -N，一行一个用例名
#   ./scripts/gate.sh frontend       # 前端五件套（纯前端票的内循环入口，见 AGENTS.md §一.4，实测 ~85–100s；不收 --tail）
#   ./scripts/gate.sh closing [--tail N]             # 代码票收尾整轮：build → test → preflight（首败即停）
#   ./scripts/gate.sh preflight [--tail N] [preflight.sh 参数...]
#                                   # 带 --only/--from 时是部分运行：不写放行槽位（见下）
#   ./scripts/gate.sh ledger [check_ledger.py 参数...]  # 台账体检（只读；spec 母票/悬空承诺/triage/拍板记录）
#   ./scripts/gate.sh wait-ci [wait-ci.sh 参数...]   # 透传，前台阻塞，退出码真实
#   ./scripts/gate.sh smoke-live                     # 真柜台冒烟（需真栈+凭据；前置不满足 SKIP）
#   ./scripts/gate.sh smoke-ui                       # 布局/响应式冒烟（需 Chromium+栈+凭据；前置不满足 SKIP）
#   ./scripts/gate.sh --selftest                     # 分槽写入 + 票型放行判定 + smoke verdict + closing 自测（不碰工作区）
#
# 行为:
#   - 输出落 `.cache/gate/<cmd>-<时间戳>.log`（gitignored）；真实命名见下方 LOG= 行：
#     `${CMD}-$(date +%Y%m%d-%H%M%S)-$$.log`，即 `<cmd>-<ts8>-<ts6>-<pid>.log`。
#     **统计口径**：复盘按 `<cmd>-<ts8>-<ts6>-*.log` 这个正则计数；agent 自己
#     `> .cache/gate/<name>.log` 另存的**具名副本**（如 `preflight-739.log`）是**同一次运行**
#     的副本，**不计**。本波按文件名统计 preflight 12 次 / 2,211s，去重后 11 次 / 2,027s
#     ——第 12 条 `preflight-739.log`（184s）≡ `preflight-20261210-070145-3.log`（184s），
#     是 #739 为 `--tail` 留证另存的（retro #731 §1.4）；
#   - 成功打末尾 8 行（`--tail N` 改为 N 行）；失败打错误行 + 末尾 max(N,30) 行，
#     并**原样返回被包装命令的退出码**；
#   - `--tail N` 由 gate.sh 自己解析，不传给被包装命令；要短输出就用它。
#   - 门禁命令接 `| tail` / `| head` 只会丢退出码；verdict 行固定末尾 + 结果写
#     `.cache/gate/last-status-<cmd>`（兼容视图 `last-status`），所以结论仍可见。判绿口径详见
#     docs/agents/ticket-closeout.md §2（唯一详述处，避免多处漂移）。
#   - 最终 verdict 行固定打在输出**末尾**（`| tail -2` 也可见）；每次结果原子写入
#     `.cache/gate/last-status-<cmd>`（分命令槽：build / test / preflight / ledger，
#     issue #316 AC2），同时写兼容视图 `.cache/gate/last-status`（「最近一次任意门禁」）。
#     放行判定由 `.githooks/pre-push` → `scripts/gate_status.py check` 按**票型**读槽位
#     （票型 = `scripts/ci_scope.py` 的 fast/full 分类）：代码票要 build+test、纯文档/脚本
#     票要 preflight；`ledger` 永不参与放行判定。旧实现所有子命令写同一个 last-status 且
#     hook 不看 cmd，于是 `gate ledger`（必然绿）能覆盖掉 build 的红——闭环漏洞（#316 AC2）。
#     应急逃生 `DZ_ALLOW_RED_GATE=1` 仍把拒绝降级为 WARNING（issue #190）。
#   - `./scripts/gate.sh --selftest`：分槽写入 + 票型放行判定的自测（临时 git 仓库，
#     不碰工作区；判定逻辑实现在 scripts/gate_status.py，pre-push 共用同一份）。覆盖
#     部分运行不落槽（preflight --only / --help、build --target、test --test-name）
#     与整轮落槽（preflight / build / test）两侧。#633 C7 / #712。另含 smoke 命令的
#     rc=3 -> `gate: SKIPPED` 映射（#864，假叶子脚本）与 `scripts/smoke-ui.sh --selftest`
#     （它覆盖 SKIP/STRICT/rc 透传契约，随本步进入 CI），以及 closing 聚合子命令用例
#     （#875：三步全绿 / 首败即停 / 参数拒绝 / 未跑槽位写 rc=1）。
#   - preflight 自己不取构建锁（只读检查），但它的前端阶段调用 frontend-check.sh，自
#     #1027 起同样取 `.cache/build.lock`（label=frontend）与 build / test 串行；其余只读
#     检查仍可与 build 重叠。构建期的 npm 安装由 CMake 的 npm 门控脚本处理。
#   - **preflight 的部分运行不写放行槽位（#633 C7）**：`gate.sh preflight --only <step>` /
#     `--from <step>` 只跑匹配的步骤（for local iteration），此时**不写**
#     `.cache/gate/last-status-preflight`（也不写兼容视图 `last-status`），只打印说明并
#     原样返回真实退出码。理由与 #316 AC2 修的「ledger 覆盖 build 红」同类：pre-push 的
#     `gate_status.py` 把 preflight 槽当作**纯文档/脚本票的放行依据**，让 `--only docs links`
#     落槽就等于用一两个检查授权了全量推送。整轮 `gate.sh preflight` 才落槽。
#   - **局部 build/test 同样不写放行槽位（#712）**：`build --target`、`test --test-name` /
#     `test --list` 只覆盖改动的很小一面，落槽就等于「一条过滤用例的绿授权全量推送」
#     ——实测有「红记录被绿过滤用例覆盖」与「从未跑全量却有 rc=0 记录」两种形态。
#     检测到这些参数时置 `RECORD_SLOT=0`，分命令槽与兼容视图都不写，首尾各打一行说明；
#     退出码仍是被包装命令的真实退出码。推送前必须跑无局部参数的整轮。
#   - **closing（#875）是代码票收尾整轮的聚合入口**：依次以子进程跑整轮 `build` → `test` →
#     `preflight`（各自写 `<cmd>-<ts8>-<ts6>-<pid>.log` 日志、分命令槽与 `gate: OK/FAILED` 行），
#     任一非 0 立即停并原样返回该失败命令的真实退出码；首败后对尚未执行的步骤按当前
#     HEAD/tree 写 `last-status-<cmd>` rc=1，使 `gate_status.py check` 在该 HEAD **拒绝**而不
#     只是警告。只接受 `--tail N`（透传给每步）；带 `--target` / `--test-name` / `--only` /
#     `--from` / `--config` 等参数一律 exit 2 并提示改用对应分命令（内循环仍用分命令局部
#     参数，不落槽）。它固定跑默认 Release 整轮，不写 `last-status-closing` 槽位（不是
#     gate_status 的放行槽位，与 frontend 同类）。纯文档/脚本票收尾仍用 `preflight --c-only`。
#   - ledger 透传给 `scripts/check_ledger.py`（需要 `gh` 登录态与网络）。它是 spec 母票
#     收口前的必跑体检（issue #213）：子票全关后母票必须单独收口，靠记忆发现不了。
#     R4（#309 AC1）另报「open + ready-for-agent 但正文缺非空 `## 拍板记录` 段」的票
#     ——有无拍板记录决定 implement 会话是否要提问，靠文档约束已两次失效。
#
# 退出码: 0=通过；非 0=被包装命令的真实退出码（wait-ci 额外有 1=失败/取消、2=超时）。

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=scripts/ccache-env.sh
. "$ROOT/scripts/ccache-env.sh"

CMD="${1:-}"
if [ -z "$CMD" ]; then
    sed -n '2,/^$/p' "$0" >&2
    exit 2
fi
shift

case "$CMD" in
    -h|--help)
        sed -n '2,/^$/p' "$0"
        exit 0
        ;;
esac

# 分槽写入 + 票型放行判定的自测（#316 AC2）。两段各自独立：
#   1) 判定三态（ledger 绿 + build 红同 HEAD → 拒绝 / 记录停在旧 HEAD → 只警告 /
#      纯文档票 preflight 绿 → 放行）由 scripts/gate_status.py --selftest 覆盖，
#      与 .githooks/pre-push 共用同一份判定实现；
#   2) 分槽写入端到端：临时 git 仓库里复制 gate.sh + ccache-env.sh + 假 check_ledger.py，
#      跑一次 `gate.sh ledger`，断言 `.cache/gate/last-status-ledger` 与兼容视图
#      `last-status` 都落盘，且内容为 `cmd=ledger rc=0 head=<该仓库 HEAD>`——不联网、
#      不碰真实工作区。
if [ "$CMD" = "--selftest" ]; then
    sel_fails=0
    sel_py="${PYTHON:-}"
    if [ -z "$sel_py" ]; then
        if command -v python3 >/dev/null 2>&1; then sel_py=python3
        elif command -v python >/dev/null 2>&1; then sel_py=python
        fi
    fi
    if [ -z "$sel_py" ]; then
        echo "selftest: no python interpreter found (python3/python)" >&2
        exit 2
    fi
    "$sel_py" "$ROOT/scripts/gate_status.py" --selftest || sel_fails=$((sel_fails + 1))

    sel_tmp="$(mktemp -d)"
    mkdir -p "$sel_tmp/scripts"
    cp "$ROOT/scripts/gate.sh" "$sel_tmp/scripts/gate.sh"
    cp "$ROOT/scripts/ccache-env.sh" "$sel_tmp/scripts/ccache-env.sh"
    chmod +x "$sel_tmp/scripts/gate.sh"
    # 假 check_ledger.py：默认 rc=0；FAKE_LEDGER_SKIP3=1 时返回 rc=3 且日志带 `ledger: SKIP`
    # ——用来钉住 skip_rc3 的**命令白名单**这一条（ledger 不是 smoke 命令，rc=3 也不能算 SKIP）。
    cat >"$sel_tmp/scripts/check_ledger.py" <<'SEL_FAKE_LEDGER'
#!/usr/bin/env bash
echo "fake ledger: args=$*"
if [ "${FAKE_LEDGER_SKIP3:-0}" = "1" ]; then
    echo "ledger: SKIP: fake skip marker"
    exit 3
fi
exit 0
SEL_FAKE_LEDGER
    chmod +x "$sel_tmp/scripts/check_ledger.py"
    # 假 preflight.sh（#633 C7）：只为断言「部分运行不落槽 / 整轮落槽」。
    # 真脚本跑一轮 30 步要 4–5 min，且需要 clang-format / node_modules——端到端断言要的
    # 只是「gate.sh 在什么条件下调 record_last_status」，假脚本 echo 一行即可。
    # 它照抄真脚本对 `--only/--from` 的处理口径：不因选择参数报错，直接成功。
    cat >"$sel_tmp/scripts/preflight.sh" <<'SEL_FAKE_PREFLIGHT'
#!/usr/bin/env bash
set -u
echo "fake preflight: args=$*"
echo "fake preflight: tail-probe"
for arg in "$@"; do
    if [ "$arg" = "--syntax-error" ]; then
        exit 1
    fi
done
if [ -n "${FAKE_MARKER_DIR:-}" ]; then
    : >"$FAKE_MARKER_DIR/preflight.ran"
fi
if [ -n "${FAKE_PREFLIGHT_RC:-}" ]; then
    exit "$FAKE_PREFLIGHT_RC"
fi
exit 0
SEL_FAKE_PREFLIGHT
    chmod +x "$sel_tmp/scripts/preflight.sh"
    # 假 build.sh / test.sh（#712）：同 preflight，只为断言「gate.sh 在什么条件下调
    # record_last_status」。真构建 / 全量测试要几分钟，而这里要断言的只是落槽条件，
    # 故 echo 一行参数即可。
    #
    # **退出码必须照抄真脚本、不要自己发明**：假脚本声称 `--label bogus` 是 rc=2 而真
    # test.sh 是 rc=1 时，一条 selftest 断言就会绿在假前提上（#712 验证轮实测抓到的假绿）。
    # 这里只保留一个真实且稳定的行为——未知选项 `--bogus` → rc=2，用它钉住「用法错误仍
    # 落一条红记录（fail-safe）」，不模拟 gate.sh 分辨不了的那部分参数校验。
    cat >"$sel_tmp/scripts/build.sh" <<'SEL_FAKE_BUILD'
#!/usr/bin/env bash
echo "fake build: args=$*"
echo "fake build: tail-probe"
for arg in "$@"; do
    case "$arg" in --bogus) exit 2 ;; esac
done
if [ -n "${FAKE_MARKER_DIR:-}" ]; then
    : >"$FAKE_MARKER_DIR/build.ran"
fi
if [ -n "${FAKE_BUILD_RC:-}" ]; then
    exit "$FAKE_BUILD_RC"
fi
exit 0
SEL_FAKE_BUILD
    chmod +x "$sel_tmp/scripts/build.sh"
    cat >"$sel_tmp/scripts/test.sh" <<'SEL_FAKE_TEST'
#!/usr/bin/env bash
echo "fake test: args=$*"
echo "fake test: tail-probe"
for arg in "$@"; do
    case "$arg" in --bogus) exit 2 ;; esac
done
if [ -n "${FAKE_MARKER_DIR:-}" ]; then
    : >"$FAKE_MARKER_DIR/test.ran"
fi
if [ -n "${FAKE_TEST_RC:-}" ]; then
    exit "$FAKE_TEST_RC"
fi
exit 0
SEL_FAKE_TEST
    chmod +x "$sel_tmp/scripts/test.sh"
    (
        cd "$sel_tmp" || exit 1
        git init -q -b main .
        # 与真实仓库同形态：`.cache/` 必须 gitignore。gate.sh 自己会往 .cache/gate 写日志，
        # 不 ignore 的话 `add -A` 会把日志算进内容树，记录值就永远对不上被提交的树。
        printf '.cache/\n' > .gitignore
        # 脚本副本一并入库：否则它们是 untracked（内容树里必然包含，但期望值无从对照）。
        git add -A
        git -c user.name=gate-selftest -c user.email=selftest@example.invalid \
            -c commit.gpgsign=false commit -q -m "chore(#999): selftest baseline"
        ./scripts/gate.sh ledger >/dev/null 2>&1
    )
    sel_head_rc=$?
    sel_tmp_head="$(git -C "$sel_tmp" rev-parse HEAD 2>/dev/null)"
    # 内容树哈希（#480）：干净工作区时，工作区内容树 == HEAD 树。
    sel_tmp_tree="$(git -C "$sel_tmp" rev-parse HEAD^{tree} 2>/dev/null)"
    for sel_slot in last-status-ledger last-status; do
        if [ ! -f "$sel_tmp/.cache/gate/$sel_slot" ]; then
            echo "selftest FAIL slot not written: .cache/gate/$sel_slot" >&2
            sel_fails=$((sel_fails + 1))
            continue
        fi
        # 断言内容真的来自本次 ledger 运行（cmd/rc/head/tree 四项都对）：只判存在会让
        # 「分槽写成了空文件」或「cmd 名写错」照样绿（code-review finding）。
        sel_cmd="$(sed -n 's/^cmd=//p' "$sel_tmp/.cache/gate/$sel_slot" | head -1)"
        sel_rc="$(sed -n 's/^rc=//p' "$sel_tmp/.cache/gate/$sel_slot" | head -1)"
        sel_sha="$(sed -n 's/^head=//p' "$sel_tmp/.cache/gate/$sel_slot" | head -1)"
        sel_tree="$(sed -n 's/^tree=//p' "$sel_tmp/.cache/gate/$sel_slot" | head -1)"
        if [ "$sel_cmd" = "ledger" ] && [ "$sel_rc" = "0" ] && [ "$sel_sha" = "$sel_tmp_head" ] &&
            [ "$sel_tree" = "$sel_tmp_tree" ]; then
            echo "selftest ok slot-written $sel_slot (cmd=$sel_cmd rc=$sel_rc head=${sel_sha:0:12} tree=${sel_tree:0:12})"
        else
            echo "selftest FAIL slot content $sel_slot: cmd=$sel_cmd rc=$sel_rc head=${sel_sha:-<none>} tree=${sel_tree:-<none>} (expected ledger/0/$sel_tmp_head/$sel_tmp_tree)" >&2
            sel_fails=$((sel_fails + 1))
        fi
    done
    # 端到端（#480 R1 审查 blocking）：closeout §2→§3 的真实顺序是「**脏工作区**跑门禁 →
    # 提交 → 推送」。记录里的 tree= 必须是「被验证的工作区内容」，提交后应等于新 commit
    # 的树；若沿用 `HEAD^{tree}`（父提交树），这条用例必红——而这正是 R1 审查抓到的缺陷。
    #
    # 注意捕获文件必须放在**仓库外**：放 repo 里会成为 untracked 文件、被算进内容树，
    # 但提交时不会带上 → 用例自己制造假失败（首版即踩，实测 recorded≠pushed）。
    sel_e2e_file="$(mktemp)"
    sel_e2e_tree=""
    if (
        cd "$sel_tmp" || exit 1
        printf 'int x = 0;\n' > selftest_dirty.cpp
        git add selftest_dirty.cpp
        git -c user.name=gate-selftest -c user.email=selftest@example.invalid \
            -c commit.gpgsign=false commit -q -m "chore(#999): selftest dirty base"
        printf 'int x = 1;\n' >> selftest_dirty.cpp   # 提交后还要改：模拟「门禁跑在提交前」
        ./scripts/gate.sh ledger >/dev/null 2>&1
        git add selftest_dirty.cpp
        git -c user.name=gate-selftest -c user.email=selftest@example.invalid \
            -c commit.gpgsign=false commit -q -m "chore(#999): selftest commit after gate"
        # 被推送的 commit 的树
        git rev-parse HEAD^{tree}
    ) >"$sel_e2e_file" 2>&1; then
        sel_e2e_tree="$(tail -1 "$sel_e2e_file" 2>/dev/null)"
    fi
    rm -f "$sel_e2e_file"
    sel_recorded_e2e="$(sed -n 's/^tree=//p' "$sel_tmp/.cache/gate/last-status-ledger" 2>/dev/null | head -1)"
    if [ -n "$sel_e2e_tree" ] && [ "$sel_recorded_e2e" = "$sel_e2e_tree" ]; then
        echo "selftest ok dirty-worktree gate then commit records the pushed tree (tree=${sel_e2e_tree:0:12})"
    else
        echo "selftest FAIL recorded tree=${sel_recorded_e2e:-<none>} != pushed tree=${sel_e2e_tree:-<none>}; a gate run before the commit must still cover the commit (closeout §2→§3)" >&2
        sel_fails=$((sel_fails + 1))
    fi
    if [ "$sel_head_rc" -ne 0 ]; then
        echo "selftest FAIL gate.sh ledger in the temp repo exited rc=$sel_head_rc" >&2
        sel_fails=$((sel_fails + 1))
    fi
    # 部分运行不落槽（#633 C7）：`gate.sh preflight --only ...` 只是本地迭代，绝不能写
    # pre-push 读的放行槽位——否则 1 步检查就授权了全量推送（同 #316 AC2 的闭环漏洞）。
    # 三态断言：
    #   a) 部分运行**后**槽位与记录都不存在（连兼容视图 last-status 也不能写）；
    #   b) 部分运行返回真实退出码（这里用假 preflight 的 --syntax-error 分支造 rc=1）；
    #   c) 整轮运行**后**槽位存在且内容为 cmd=preflight rc=0 head=<该仓库 HEAD>。
    # 先删掉前面 ledger 用例的遗留槽位，让 a) 的判据是「本次运行没写」而不是「从来没写过」。
    rm -f "$sel_tmp/.cache/gate/last-status-preflight" "$sel_tmp/.cache/gate/last-status"
    (
        cd "$sel_tmp" || exit 1
        ./scripts/gate.sh preflight --only "docs links" >/dev/null 2>&1
        echo "partial_rc=$?"
    ) >"$sel_tmp/.seltest_partial" 2>&1
    sel_partial_rc="$(sed -n 's/^partial_rc=//p' "$sel_tmp/.seltest_partial" | head -1)"
    rm -f "$sel_tmp/.seltest_partial"
    sel_partial_slots=""
    for sel_slot in last-status-preflight last-status; do
        if [ -e "$sel_tmp/.cache/gate/$sel_slot" ]; then
            sel_partial_slots="$sel_partial_slots $sel_slot"
        fi
    done
    if [ -z "$sel_partial_slots" ] && [ "$sel_partial_rc" = "0" ]; then
        echo "selftest ok partial preflight (--only) does not record a gate slot"
    else
        echo "selftest FAIL partial preflight wrote slot(s):${sel_partial_slots:- <none>} (partial_rc=${sel_partial_rc:-<none>}); partial runs must not authorize a push" >&2
        sel_fails=$((sel_fails + 1))
    fi
    # b) 真实退出码：部分运行即使失败也不能把 rc 吞成 0（否则 `gate preflight --only x`
    # 误用会看起来绿）。
    (
        cd "$sel_tmp" || exit 1
        ./scripts/gate.sh preflight --only "docs links" --syntax-error >/dev/null 2>&1
        echo "partial_fail_rc=$?"
    ) >"$sel_tmp/.seltest_partial_fail" 2>&1
    sel_partial_fail_rc="$(sed -n 's/^partial_fail_rc=//p' "$sel_tmp/.seltest_partial_fail" | head -1)"
    rm -f "$sel_tmp/.seltest_partial_fail"
    if [ "$sel_partial_fail_rc" = "1" ]; then
        echo "selftest ok partial preflight returns the real exit code (rc=$sel_partial_fail_rc)"
    else
        echo "selftest FAIL partial preflight rc=${sel_partial_fail_rc:-<none>} (expected 1); the wrapped command's exit code must survive" >&2
        sel_fails=$((sel_fails + 1))
    fi
    # b2) `--help` 不跑任何检查，同样不能落槽（否则「查清单」会变成一次绿的放行证据）。
    (
        cd "$sel_tmp" || exit 1
        ./scripts/gate.sh preflight --help >/dev/null 2>&1
        echo "help_rc=$?"
    ) >"$sel_tmp/.seltest_help" 2>&1
    sel_help_rc="$(sed -n 's/^help_rc=//p' "$sel_tmp/.seltest_help" | head -1)"
    rm -f "$sel_tmp/.seltest_help"
    sel_help_slots=""
    for sel_slot in last-status-preflight last-status; do
        if [ -e "$sel_tmp/.cache/gate/$sel_slot" ]; then
            sel_help_slots="$sel_help_slots $sel_slot"
        fi
    done
    if [ -z "$sel_help_slots" ] && [ "$sel_help_rc" = "0" ]; then
        echo "selftest ok preflight --help does not record a gate slot"
    else
        echo "selftest FAIL preflight --help wrote slot(s):${sel_help_slots:- <none>} (help_rc=${sel_help_rc:-<none>}); a help listing is not push evidence" >&2
        sel_fails=$((sel_fails + 1))
    fi
    # c) 整轮运行必须落槽（不能为了堵部分运行把整轮的放行证据也堵掉）。
    (        cd "$sel_tmp" || exit 1
        ./scripts/gate.sh preflight >/dev/null 2>&1
        echo "full_rc=$?"
    ) >"$sel_tmp/.seltest_full" 2>&1
    sel_full_rc="$(sed -n 's/^full_rc=//p' "$sel_tmp/.seltest_full" | head -1)"
    rm -f "$sel_tmp/.seltest_full"
    sel_full_cmd=""
    sel_full_head=""
    sel_full_tree=""
    if [ -f "$sel_tmp/.cache/gate/last-status-preflight" ]; then
        sel_full_cmd="$(sed -n 's/^cmd=//p' "$sel_tmp/.cache/gate/last-status-preflight" | head -1)"
        sel_full_head="$(sed -n 's/^head=//p' "$sel_tmp/.cache/gate/last-status-preflight" | head -1)"
        sel_full_tree="$(sed -n 's/^tree=//p' "$sel_tmp/.cache/gate/last-status-preflight" | head -1)"
    fi
    if [ "$sel_full_rc" = "0" ] && [ "$sel_full_cmd" = "preflight" ] &&
        [ -n "$sel_full_head" ] && [ "$sel_full_head" != "unknown" ]; then
        echo "selftest ok full preflight records the slot (cmd=$sel_full_cmd head=${sel_full_head:0:12} tree=${sel_full_tree:0:12})"
    else
        echo "selftest FAIL full preflight slot: rc=${sel_full_rc:-<none>} cmd=${sel_full_cmd:-<none>} head=${sel_full_head:-<none>} (expected rc=0 cmd=preflight head=<HEAD>)" >&2
        sel_fails=$((sel_fails + 1))
    fi
    # 局部 build/test 不落槽（#712）：与 preflight --only 同类的闭环洞——`gate build --target`
    # 只编一个 target、`gate test --test-name` 只跑几条用例，却会写 pre-push 读的放行槽。
    # 后果有两条实测形态：① 全量 test 红（flaky）后跑一条绿的过滤用例即覆盖红记录、解除阻断；
    # ② 从未跑过全量的票只要跑过一条过滤用例，就有 rc=0 记录 → 「缺记录只警告」变成
    # 「有记录且绿」直接放行。
    #
    # 断言分两组（每态**先清槽**，判据是「本次运行没写」而不是「从来没写过」）：
    #   【四态，issue #712 的 AC】a) test --test-name 局部 → 两处槽位都不写 + 打说明；
    #                              b) test 全量 → last-status-test 内容 cmd=test rc=0；
    #                              c) build --target 局部 → 两处槽位都不写 + 打说明；
    #                              d) build 全量 → last-status-build 内容 cmd=build rc=0。
    #   【参数口径回归】`--list` / `--test-dir` / `--label slow` 也是局部（不落槽），
    #                    `--label fast` 等于默认整轮（必须落槽）；`--help` 一步不跑（不落槽）。
    # 兼容视图 `last-status` 一并断言：它虽是「最近一次任意门禁」的提示视图，但只要被局部
    # 运行改写，人工 `cat .cache/gate/last-status` 就会读到一条假的绿记录。
    #
    # 【用法错误】`--bogus` 让叶子脚本报 unknown option：**基线行为是写一条红记录**（fail-safe，
    # 阻断推送而非授权）。这里断言它不被当成「局部运行」而跳过落槽——两个叶子脚本对参数错误的
    # 退出码并不统一（`--bogus` rc=2，`--label bogus` rc=1），gate.sh 无法可靠区分，故一律落槽。
    sel_case_cmds=(test test build build test test test test build test test)
    sel_case_args=("--test-name TimeTest" "" "--target dzcore" "" "--list" "--test-dir libs/core" "--label slow" "--label fast" "--help" "--help" "--bogus")
    # skip = 不落槽且打印「不构成放行证据」；record = 落槽且槽内 rc 等于用例给的期望值。
    sel_case_expect=(skip record skip record skip skip skip record skip skip record)
    sel_case_rc_expect=(0 0 0 0 0 0 0 0 0 0 2)
    sel_case_idx=0
    while [ "$sel_case_idx" -lt "${#sel_case_cmds[@]}" ]; do
        sel_case_cmd="${sel_case_cmds[$sel_case_idx]}"
        sel_case_arg="${sel_case_args[$sel_case_idx]}"
        sel_case_want="${sel_case_expect[$sel_case_idx]}"
        sel_case_want_rc="${sel_case_rc_expect[$sel_case_idx]}"
        sel_case_argv=()
        if [ -n "$sel_case_arg" ]; then
            read -r -a sel_case_argv <<<"$sel_case_arg"
        fi
        sel_case_label="$sel_case_cmd${sel_case_arg:+ $sel_case_arg}"
        rm -f "$sel_tmp/.cache/gate/last-status-$sel_case_cmd" "$sel_tmp/.cache/gate/last-status"
        sel_case_out="$sel_tmp/.seltest_local_$sel_case_idx.out"
        (
            cd "$sel_tmp" || exit 1
            ./scripts/gate.sh "$sel_case_cmd" ${sel_case_argv[@]+"${sel_case_argv[@]}"}
        ) >"$sel_case_out" 2>&1
        sel_case_rc=$?
        sel_case_slot="$sel_tmp/.cache/gate/last-status-$sel_case_cmd"
        sel_case_legacy="$sel_tmp/.cache/gate/last-status"
        if [ "$sel_case_want" != "record" ]; then
            sel_case_written=""
            for sel_case_file in "$sel_case_slot" "$sel_case_legacy"; do
                if [ -e "$sel_case_file" ]; then
                    sel_case_written="$sel_case_written $(basename "$sel_case_file")"
                fi
            done
            # 说明行文：「不构成放行证据」。skip 与 skip-usage 都必须打（只是措辞不同，
            # 都含 "gate record NOT recorded"），故用同一个判据。
            sel_case_msg_ok=1
            if ! grep -q 'gate record NOT recorded' "$sel_case_out"; then
                sel_case_msg_ok=0
            fi
            if [ -z "$sel_case_written" ] && [ "$sel_case_rc" = "$sel_case_want_rc" ] &&
                [ "$sel_case_msg_ok" = "1" ]; then
                echo "selftest ok local run does not record a gate slot ($sel_case_label, rc=$sel_case_rc)"
            else
                echo "selftest FAIL local run wrote slot(s):${sel_case_written:- <none>} ($sel_case_label, rc=${sel_case_rc:-<none>} want=$sel_case_want_rc, notice_ok=$sel_case_msg_ok); a partial run must not authorize a push" >&2
                sel_fails=$((sel_fails + 1))
            fi
        else
            sel_case_slot_cmd="$(sed -n 's/^cmd=//p' "$sel_case_slot" 2>/dev/null | head -1)"
            sel_case_slot_rc="$(sed -n 's/^rc=//p' "$sel_case_slot" 2>/dev/null | head -1)"
            sel_case_legacy_cmd="$(sed -n 's/^cmd=//p' "$sel_case_legacy" 2>/dev/null | head -1)"
            if [ "$sel_case_rc" = "$sel_case_want_rc" ] && [ "$sel_case_slot_cmd" = "$sel_case_cmd" ] &&
                [ "$sel_case_slot_rc" = "$sel_case_want_rc" ] && [ "$sel_case_legacy_cmd" = "$sel_case_cmd" ]; then
                echo "selftest ok full run records the slot ($sel_case_label, cmd=$sel_case_slot_cmd rc=$sel_case_slot_rc + compat view)"
            else
                echo "selftest FAIL full run slot ($sel_case_label): rc=${sel_case_rc:-<none>} slot_cmd=${sel_case_slot_cmd:-<none>} slot_rc=${sel_case_slot_rc:-<none>} legacy_cmd=${sel_case_legacy_cmd:-<none>} (expected rc=$sel_case_want_rc and both slots cmd=$sel_case_cmd rc=$sel_case_want_rc)" >&2
                sel_fails=$((sel_fails + 1))
            fi
        fi
        sel_case_idx=$((sel_case_idx + 1))
    done

    # c) smoke 命令的 rc -> verdict 映射（#864）：`run_and_report` 原先把 SKIP 特判写死成
    #    `[ "$cmd" = "smoke-live" ] && grep 'smoke-live: SKIP'`，照抄一份给 smoke-ui 就会打出
    #    `gate: FAILED rc=3`。现在判据只有 skip_rc3()（命令白名单 + rc=3 + 日志 SKIP 标记），
    #    用假叶子脚本把四条钉住：rc=3 且带 SKIP 标记 -> `gate: SKIPPED` + gate 退出 0；
    #    rc=1/2（有 finding / 参数写错）-> `gate: FAILED` 且退出码原样（fail-safe，用法错误
    #    不许变成 SKIP）；rc=3 但**没有** SKIP 标记 -> 仍 FAILED（只信退出码会把崩溃读成 SKIP）。
    #    真叶子脚本的 SKIP/STRICT 契约由它自己的 `--selftest` 覆盖（见本块末尾的 d）。
    cat >"$sel_tmp/scripts/smoke-ui.sh" <<'SEL_FAKE_SMOKE_UI'
#!/usr/bin/env bash
# 假 smoke-ui：只为钉住 gate.sh 的 rc -> verdict 映射，不碰浏览器 / 栈 / 凭据。
case "${FAKE_SMOKE_UI_MODE:-skip}" in
    skip)
        echo "smoke-ui: SKIP: preconditions unmet: chromium"
        echo "smoke-ui: SKIP: nothing was verified (viewport-smoke did not run)"
        exit 3
        ;;
    help) echo "fake smoke-ui help output" ;;
    no-mark) exit 3 ;;
    findings)
        echo "smoke-ui: 视口冒烟结果：3 失败"
        exit 1
        ;;
    usage)
        echo "smoke-ui: error: unknown argument: --bogus" >&2
        exit 2
        ;;
esac
SEL_FAKE_SMOKE_UI
    chmod +x "$sel_tmp/scripts/smoke-ui.sh"
    sel_smoke_expect() {
        # $1=假叶子模式 $2=叶子 rc（只为把标签写清楚）$3=期望的 **gate** 退出码
        # $4=必须出现的 verdict $5=必须不出现的 verdict
        local mode="$1" leaf_rc="$2" want_rc="$3" want_re="$4" forbid_re="$5" out rc
        out="$(FAKE_SMOKE_UI_MODE="$mode" "$sel_tmp/scripts/gate.sh" smoke-ui 2>&1)"
        rc=$?
        if [ "$rc" -ne "$want_rc" ]; then
            echo "selftest FAIL smoke-ui rc mapping ($mode): gate rc=$rc want=$want_rc" >&2
            printf '%s\n' "$out" >&2
            sel_fails=$((sel_fails + 1))
            return
        fi
        if ! printf '%s\n' "$out" | grep -q "$want_re"; then
            echo "selftest FAIL smoke-ui rc mapping ($mode): output lacks '$want_re'" >&2
            printf '%s\n' "$out" >&2
            sel_fails=$((sel_fails + 1))
            return
        fi
        if printf '%s\n' "$out" | grep -q "$forbid_re"; then
            echo "selftest FAIL smoke-ui rc mapping ($mode): output must not contain '$forbid_re'" >&2
            printf '%s\n' "$out" >&2
            sel_fails=$((sel_fails + 1))
            return
        fi
        echo "selftest ok smoke-ui (leaf rc=$leaf_rc -> gate rc=$want_rc -> $want_re; $mode)"
    }
    sel_smoke_expect skip 3 0 'gate: SKIPPED smoke-ui' 'gate: FAILED'
    sel_smoke_expect findings 1 1 'gate: FAILED smoke-ui' 'gate: SKIPPED'
    sel_smoke_expect usage 2 2 'gate: FAILED smoke-ui' 'gate: SKIPPED'
    sel_smoke_expect no-mark 3 3 'gate: FAILED smoke-ui' 'gate: SKIPPED'

    # c2) 白名单这一条要有判别力（#864 审查 NB-2）：把 skip_rc3 的白名单校验删掉后上面四条
    #     仍全绿，所以必须有一例**非 smoke 命令**带 rc=3 + `SKIP` 标记，仍判 FAILED。
    sel_ledger_skip3_out="$(FAKE_LEDGER_SKIP3=1 "$sel_tmp/scripts/gate.sh" ledger 2>&1)"
    sel_ledger_skip3_rc=$?
    if [ "$sel_ledger_skip3_rc" -ne 3 ] ||
        ! printf '%s\n' "$sel_ledger_skip3_out" | grep -q 'gate: FAILED ledger' ||
        printf '%s\n' "$sel_ledger_skip3_out" | grep -q 'gate: SKIPPED'; then
        echo "selftest FAIL skip whitelist: ledger rc=3 + 'ledger: SKIP' must stay FAILED (rc=$sel_ledger_skip3_rc)" >&2
        printf '%s\n' "$sel_ledger_skip3_out" >&2
        sel_fails=$((sel_fails + 1))
    else
        echo "selftest ok skip whitelist ignores non-smoke commands (ledger rc=3 -> gate: FAILED)"
    fi

    # c3) `--help` 直接透传、不落槽（#864 审查 NB-5 / F3）：走 run_and_report 会被收进日志、
    #     成功时只回显末尾 8 行，帮助文本等于看不见，而且会打一个「什么都没验」的 `gate: OK`。
    rm -f "$sel_tmp/.cache/gate/last-status-smoke-ui" "$sel_tmp/.cache/gate/last-status"
    sel_help_out="$(FAKE_SMOKE_UI_MODE=help "$sel_tmp/scripts/gate.sh" smoke-ui --help 2>&1)"
    sel_help_rc=$?
    if [ "$sel_help_rc" -ne 0 ] ||
        ! printf '%s\n' "$sel_help_out" | grep -q 'fake smoke-ui help output' ||
        printf '%s\n' "$sel_help_out" | grep -q 'gate: OK' ||
        [ -f "$sel_tmp/.cache/gate/last-status-smoke-ui" ]; then
        echo "selftest FAIL smoke-ui --help must pass through unchanged and write no gate slot (rc=$sel_help_rc)" >&2
        printf '%s\n' "$sel_help_out" >&2
        sel_fails=$((sel_fails + 1))
    else
        echo "selftest ok smoke-ui --help passes through and records no slot"
    fi

    # d) 叶子脚本自己的自测（#864）：前置缺项 -> SKIP、STRICT=1 -> 非 0、rc 透传，
    #    用假 PATH（假 node）+ 假 base URL，**不依赖真实浏览器 / 真实登录 / 真实栈**。
    #    挂在这里而不是新增 preflight 步骤：`check_gate_status` 已经跑 `gate.sh --selftest`，
    #    于是 CI 的 `preflight --c-only` 自动覆盖到，preflight 的步骤清单不必动。
    if [ -x "$ROOT/scripts/smoke-ui.sh" ]; then
        "$ROOT/scripts/smoke-ui.sh" --selftest || sel_fails=$((sel_fails + 1))
    else
        echo "selftest FAIL smoke-ui.sh not found or not executable: $ROOT/scripts/smoke-ui.sh" >&2
        sel_fails=$((sel_fails + 1))
    fi

    # e) closing 子命令（#875）：代码票收尾整轮 build → test → preflight，首败即停、返回真实
    #    退出码；首败后未跑步骤按当前 HEAD 写 rc=1，使 gate_status.py check 在该 HEAD 拒绝。
    #    假叶子用 FAKE_<CMD>_RC 注入失败、FAKE_MARKER_DIR 写 .ran 证明步骤是否执行。marker
    #    目录建在仓库外（mktemp -d），不污染内容树；每例前清槽位与日志，使「未执行」的判据
    #    是本次没写而不是历史遗留。check 的 --base 用 baseline commit（$sel_tmp_head）：diff
    #    含 selftest_dirty.cpp → 票型 full（要求 build+test），拒绝可被精确断言。
    sel_closing_markers="$(mktemp -d)"
    sel_closing_reset() {
        rm -f "$sel_tmp"/.cache/gate/last-status* "$sel_tmp"/.cache/gate/*.log
        rm -f "$sel_closing_markers"/*.ran
    }
    sel_closing_log_count() {
        local n=0 f
        for f in "$sel_tmp"/.cache/gate/"$1"-*.log; do
            [ -e "$f" ] && n=$((n + 1))
        done
        printf '%s\n' "$n"
    }
    sel_closing_marker_count() {
        local n=0 f
        for f in "$sel_closing_markers"/*.ran; do
            [ -e "$f" ] && n=$((n + 1))
        done
        printf '%s\n' "$n"
    }
    sel_closing_slot_field() {
        sed -n "s/^$2=//p" "$1" 2>/dev/null | head -1
    }
    # 槽位断言：通过时输出空串，失败时输出失败片段供调用方汇总。
    sel_closing_expect_slot() {
        local step="$1" want_rc="$2" slot
        slot="$sel_tmp/.cache/gate/last-status-$step"
        if [ ! -f "$slot" ]; then
            printf ' slot:%s=missing' "$step"
            return
        fi
        [ "$(sel_closing_slot_field "$slot" cmd)" = "$step" ] ||
            printf ' slot:%s:cmd=%s' "$step" "$(sel_closing_slot_field "$slot" cmd)"
        [ "$(sel_closing_slot_field "$slot" rc)" = "$want_rc" ] ||
            printf ' slot:%s:rc=%s(want=%s)' "$step" "$(sel_closing_slot_field "$slot" rc)" "$want_rc"
        [ "$(sel_closing_slot_field "$slot" head)" = "$sel_closing_head" ] ||
            printf ' slot:%s:head=%s' "$step" "$(sel_closing_slot_field "$slot" head)"
    }
    sel_closing_check() {
        # 在临时仓库里跑 gate_status.py check（cwd=$sel_tmp；base=baseline commit）。
        cd "$sel_tmp" || return 1
        "$sel_py" "$ROOT/scripts/gate_status.py" check \
            --head "$sel_closing_head" --base "$sel_tmp_head" 2>&1
    }
    sel_closing_head="$(git -C "$sel_tmp" rev-parse HEAD)"

    # e1) 三步全绿：rc=0、三个 marker、三份日志各恰好 1 份、三槽 rc=0 且 cmd/head 正确、
    #     gate_status.py check 退出 0（gate-status: ok）。
    sel_closing_reset
    sel_closing_out="$(
        cd "$sel_tmp" || exit 1
        FAKE_MARKER_DIR="$sel_closing_markers" ./scripts/gate.sh closing 2>&1
    )"
    sel_closing_rc=$?
    sel_closing_check_out="$(sel_closing_check)"
    sel_closing_check_rc=$?
    sel_closing_bad=""
    [ "$sel_closing_rc" = "0" ] || sel_closing_bad="$sel_closing_bad rc=$sel_closing_rc(want=0)"
    for sel_closing_step in build test preflight; do
        [ -f "$sel_closing_markers/$sel_closing_step.ran" ] ||
            sel_closing_bad="$sel_closing_bad marker-missing:$sel_closing_step"
        sel_closing_n="$(sel_closing_log_count "$sel_closing_step")"
        [ "$sel_closing_n" = "1" ] ||
            sel_closing_bad="$sel_closing_bad logs:$sel_closing_step=$sel_closing_n(want=1)"
        sel_closing_bad="$sel_closing_bad$(sel_closing_expect_slot "$sel_closing_step" 0)"
    done
    [ ! -e "$sel_tmp/.cache/gate/last-status-closing" ] ||
        sel_closing_bad="$sel_closing_bad unexpected-slot:last-status-closing"
    [ "$sel_closing_check_rc" = "0" ] ||
        sel_closing_bad="$sel_closing_bad check-rc=$sel_closing_check_rc(want=0)"
    case "$sel_closing_check_out" in
        *"gate-status: ok"*) ;;
        *) sel_closing_bad="$sel_closing_bad check-output-lacks:gate-status: ok" ;;
    esac
    case "$sel_closing_out" in
        *"gate: OK closing"*) ;;
        *) sel_closing_bad="$sel_closing_bad output-lacks:gate: OK closing" ;;
    esac
    if [ -z "$sel_closing_bad" ]; then
        echo "selftest ok closing full green (build→test→preflight rc=0, 3 logs, 3 slots rc=0, check ok)"
    else
        echo "selftest FAIL closing full green:$sel_closing_bad" >&2
        printf '%s\n' "$sel_closing_out" "$sel_closing_check_out" >&2
        sel_fails=$((sel_fails + 1))
    fi

    # e2) build 假红：退出码 = build 的真实码 7（非 1，钉住透传）；test/preflight 不执行
    #     （marker 与日志均无）；未跑两槽按当前 HEAD 写 rc=1；check 硬拒绝（BLOCKED 两条，
    #     不是「no ... gate record」缺失警告）。
    sel_closing_reset
    sel_closing_out="$(
        cd "$sel_tmp" || exit 1
        FAKE_BUILD_RC=7 FAKE_MARKER_DIR="$sel_closing_markers" ./scripts/gate.sh closing 2>&1
    )"
    sel_closing_rc=$?
    sel_closing_check_out="$(sel_closing_check)"
    sel_closing_check_rc=$?
    sel_closing_bad=""
    [ "$sel_closing_rc" = "7" ] || sel_closing_bad="$sel_closing_bad rc=$sel_closing_rc(want=7)"
    [ -f "$sel_closing_markers/build.ran" ] ||
        sel_closing_bad="$sel_closing_bad marker-missing:build"
    for sel_closing_step in test preflight; do
        [ ! -e "$sel_closing_markers/$sel_closing_step.ran" ] ||
            sel_closing_bad="$sel_closing_bad marker-unexpected:$sel_closing_step"
        [ "$(sel_closing_log_count "$sel_closing_step")" = "0" ] ||
            sel_closing_bad="$sel_closing_bad logs:$sel_closing_step=$(sel_closing_log_count "$sel_closing_step")(want=0)"
    done
    [ "$(sel_closing_log_count build)" = "1" ] ||
        sel_closing_bad="$sel_closing_bad logs:build=$(sel_closing_log_count build)(want=1)"
    [ ! -e "$sel_tmp/.cache/gate/last-status-closing" ] ||
        sel_closing_bad="$sel_closing_bad unexpected-slot:last-status-closing"
    sel_closing_bad="$sel_closing_bad$(sel_closing_expect_slot build 7)$(sel_closing_expect_slot test 1)$(sel_closing_expect_slot preflight 1)"
    [ "$sel_closing_check_rc" = "1" ] ||
        sel_closing_bad="$sel_closing_bad check-rc=$sel_closing_check_rc(want=1)"
    for sel_closing_need in "BLOCKED" "BLOCKED build gate FAILED" "BLOCKED test gate FAILED"; do
        case "$sel_closing_check_out" in
            *"$sel_closing_need"*) ;;
            *) sel_closing_bad="$sel_closing_bad check-lacks:$sel_closing_need" ;;
        esac
    done
    for sel_closing_forbid in "no test gate record" "no build gate record"; do
        case "$sel_closing_check_out" in
            *"$sel_closing_forbid"*) sel_closing_bad="$sel_closing_bad check-has:$sel_closing_forbid" ;;
        esac
    done
    case "$sel_closing_out" in
        *"closing stopped at build"*) ;;
        *) sel_closing_bad="$sel_closing_bad output-lacks:closing stopped at build" ;;
    esac
    if [ -z "$sel_closing_bad" ]; then
        echo "selftest ok closing stops at build (rc=7, test/preflight not run, unrun slots rc=1, check BLOCKED)"
    else
        echo "selftest FAIL closing stops at build:$sel_closing_bad" >&2
        printf '%s\n' "$sel_closing_out" "$sel_closing_check_out" >&2
        sel_fails=$((sel_fails + 1))
    fi

    # e3) test 假红：退出码 = 9；build/test 执行、preflight 不执行（无 marker/日志）；
    #     槽位 build rc=0 / test rc=9 / preflight rc=1；check 拒绝且点名 test。
    sel_closing_reset
    sel_closing_out="$(
        cd "$sel_tmp" || exit 1
        FAKE_TEST_RC=9 FAKE_MARKER_DIR="$sel_closing_markers" ./scripts/gate.sh closing 2>&1
    )"
    sel_closing_rc=$?
    sel_closing_check_out="$(sel_closing_check)"
    sel_closing_check_rc=$?
    sel_closing_bad=""
    [ "$sel_closing_rc" = "9" ] || sel_closing_bad="$sel_closing_bad rc=$sel_closing_rc(want=9)"
    for sel_closing_step in build test; do
        [ -f "$sel_closing_markers/$sel_closing_step.ran" ] ||
            sel_closing_bad="$sel_closing_bad marker-missing:$sel_closing_step"
        [ "$(sel_closing_log_count "$sel_closing_step")" = "1" ] ||
            sel_closing_bad="$sel_closing_bad logs:$sel_closing_step=$(sel_closing_log_count "$sel_closing_step")(want=1)"
    done
    [ ! -e "$sel_closing_markers/preflight.ran" ] ||
        sel_closing_bad="$sel_closing_bad marker-unexpected:preflight"
    [ "$(sel_closing_log_count preflight)" = "0" ] ||
        sel_closing_bad="$sel_closing_bad logs:preflight=$(sel_closing_log_count preflight)(want=0)"
    sel_closing_bad="$sel_closing_bad$(sel_closing_expect_slot build 0)$(sel_closing_expect_slot test 9)$(sel_closing_expect_slot preflight 1)"
    [ "$sel_closing_check_rc" = "1" ] ||
        sel_closing_bad="$sel_closing_bad check-rc=$sel_closing_check_rc(want=1)"
    case "$sel_closing_check_out" in
        *"BLOCKED test gate FAILED"*) ;;
        *) sel_closing_bad="$sel_closing_bad check-lacks:BLOCKED test gate FAILED" ;;
    esac
    case "$sel_closing_out" in
        *"closing stopped at test"*) ;;
        *) sel_closing_bad="$sel_closing_bad output-lacks:closing stopped at test" ;;
    esac
    if [ -z "$sel_closing_bad" ]; then
        echo "selftest ok closing stops at test (rc=9, preflight not run, preflight slot rc=1, check BLOCKED test)"
    else
        echo "selftest FAIL closing stops at test:$sel_closing_bad" >&2
        printf '%s\n' "$sel_closing_out" "$sel_closing_check_out" >&2
        sel_fails=$((sel_fails + 1))
    fi

    # e4) preflight 假红：三步都已执行（无未跑步骤），closing 返回 preflight 真实码 5；
    #     三槽 build=0/test=0/preflight=5；无 last-status-closing。full 票的
    #     gate_status.py check 只要求 build+test（放行矩阵未改），因此 check 仍 ok，
    #     但 closing 自身返回真实失败码——这里把「无后续步骤」分支与矩阵现状一起钉住。
    sel_closing_reset
    sel_closing_out="$(
        cd "$sel_tmp" || exit 1
        FAKE_PREFLIGHT_RC=5 FAKE_MARKER_DIR="$sel_closing_markers" ./scripts/gate.sh closing 2>&1
    )"
    sel_closing_rc=$?
    sel_closing_check_out="$(sel_closing_check)"
    sel_closing_check_rc=$?
    sel_closing_bad=""
    [ "$sel_closing_rc" = "5" ] || sel_closing_bad="$sel_closing_bad rc=$sel_closing_rc(want=5)"
    for sel_closing_step in build test preflight; do
        [ -f "$sel_closing_markers/$sel_closing_step.ran" ] ||
            sel_closing_bad="$sel_closing_bad marker-missing:$sel_closing_step"
        [ "$(sel_closing_log_count "$sel_closing_step")" = "1" ] ||
            sel_closing_bad="$sel_closing_bad logs:$sel_closing_step=$(sel_closing_log_count "$sel_closing_step")(want=1)"
    done
    [ ! -e "$sel_tmp/.cache/gate/last-status-closing" ] ||
        sel_closing_bad="$sel_closing_bad unexpected-slot:last-status-closing"
    sel_closing_bad="$sel_closing_bad$(sel_closing_expect_slot build 0)$(sel_closing_expect_slot test 0)$(sel_closing_expect_slot preflight 5)"
    [ "$sel_closing_check_rc" = "0" ] ||
        sel_closing_bad="$sel_closing_bad check-rc=$sel_closing_check_rc(want=0)"
    for sel_closing_need in "closing stopped at preflight" "no later steps to run"; do
        case "$sel_closing_out" in
            *"$sel_closing_need"*) ;;
            *) sel_closing_bad="$sel_closing_bad output-lacks:$sel_closing_need" ;;
        esac
    done
    if [ -z "$sel_closing_bad" ]; then
        echo "selftest ok closing stops at preflight (rc=5, all 3 steps ran, preflight slot rc=5, no later steps)"
    else
        echo "selftest FAIL closing stops at preflight:$sel_closing_bad" >&2
        printf '%s\n' "$sel_closing_out" "$sel_closing_check_out" >&2
        sel_fails=$((sel_fails + 1))
    fi

    # e5) 参数拒绝：--target / --test-name / --only / --config 一律 exit 2、stderr 以
    #     `error:` 开头并给出对应分命令提示；没有任何 marker、日志或槽位产生（没静默忽略、
    #     也没执行任何一步）。
    sel_closing_reject() {
        local label="$1" want_re="$2" out rc bad mcount lcount slots f
        shift 2
        sel_closing_reset
        out="$(
            cd "$sel_tmp" || exit 1
            FAKE_MARKER_DIR="$sel_closing_markers" ./scripts/gate.sh closing "$@" 2>&1
        )"
        rc=$?
        bad=""
        [ "$rc" = "2" ] || bad="$bad rc=$rc(want=2)"
        case "$out" in
            error:*) ;;
            *) bad="$bad output-not-error-prefixed" ;;
        esac
        case "$out" in
            *"$want_re"*) ;;
            *) bad="$bad output-lacks:$want_re" ;;
        esac
        case "$out" in
            *"$1"*) ;;
            *) bad="$bad output-lacks-arg:$1" ;;
        esac
        mcount="$(sel_closing_marker_count)"
        [ "$mcount" = "0" ] || bad="$bad markers=$mcount"
        lcount=$(( $(sel_closing_log_count build) + $(sel_closing_log_count test) +
            $(sel_closing_log_count preflight) ))
        [ "$lcount" = "0" ] || bad="$bad logs=$lcount"
        slots=""
        for f in "$sel_tmp"/.cache/gate/last-status*; do
            [ -e "$f" ] && slots="$slots $(basename "$f")"
        done
        [ -z "$slots" ] || bad="$bad slots:$slots"
        if [ -z "$bad" ]; then
            echo "selftest ok closing rejects $label (rc=2, hint '$want_re', no step/log/slot)"
        else
            echo "selftest FAIL closing rejects $label:$bad" >&2
            printf '%s\n' "$out" >&2
            sel_fails=$((sel_fails + 1))
        fi
    }
    sel_closing_reject "--target dzcore" "build --target" --target dzcore
    sel_closing_reject "--test-name TimeTest" "test --test-name" --test-name TimeTest
    sel_closing_reject "--only docs links" "preflight --only" --only "docs links"
    sel_closing_reject "--config release" "build --config" --config release

    # e6) `--tail N` 是 closing 唯一接受的参数（由 gate.sh 全局解析剥离并透传给三步）：
    #     用 `--tail 1` 断言逐行裁剪确实生效（假叶子输出两行 args= 与 tail-probe；只有
    #     透传了 --tail 1 才会只剩最后一行 tail-probe）。整轮 rc=0、三槽 rc=0。
    sel_closing_reset
    sel_closing_out="$(
        cd "$sel_tmp" || exit 1
        FAKE_MARKER_DIR="$sel_closing_markers" ./scripts/gate.sh closing --tail 1 2>&1
    )"
    sel_closing_rc=$?
    sel_closing_bad=""
    [ "$sel_closing_rc" = "0" ] || sel_closing_bad="$sel_closing_bad rc=$sel_closing_rc(want=0)"
    for sel_closing_step in build test preflight; do
        [ -f "$sel_closing_markers/$sel_closing_step.ran" ] ||
            sel_closing_bad="$sel_closing_bad marker-missing:$sel_closing_step"
        [ "$(sel_closing_log_count "$sel_closing_step")" = "1" ] ||
            sel_closing_bad="$sel_closing_bad logs:$sel_closing_step=$(sel_closing_log_count "$sel_closing_step")(want=1)"
        sel_closing_bad="$sel_closing_bad$(sel_closing_expect_slot "$sel_closing_step" 0)"
        case "$sel_closing_out" in
            *"fake $sel_closing_step: tail-probe"*) ;;
            *) sel_closing_bad="$sel_closing_bad output-lacks:tail-probe-$sel_closing_step" ;;
        esac
        case "$sel_closing_out" in
            *"fake $sel_closing_step: args="*)
                sel_closing_bad="$sel_closing_bad output-has-untrimmed-args-$sel_closing_step"
                ;;
        esac
    done
    if [ -z "$sel_closing_bad" ]; then
        echo "selftest ok closing accepts --tail N (full round rc=0, --tail 1 trimmed each step)"
    else
        echo "selftest FAIL closing --tail N:$sel_closing_bad" >&2
        printf '%s\n' "$sel_closing_out" >&2
        sel_fails=$((sel_fails + 1))
    fi

    rm -rf "$sel_closing_markers"
    rm -rf "$sel_tmp"
    if [ "$sel_fails" -ne 0 ]; then
        echo "selftest FAILED: $sel_fails case(s)" >&2
        exit 1
    fi
    echo "selftest: gate status slots + push admission + smoke verdicts + closing behave as expected"
    exit 0
fi

# wait-ci 本就静默、前台阻塞：直接透传，不接受 --tail
if [ "$CMD" = "wait-ci" ]; then
    exec "$ROOT/scripts/wait-ci.sh" "$@"
fi

# 解析 --tail N（gate.sh 自己的参数，不下传给被包装命令）
TAIL_LINES=""
ARGS=()
while [ $# -gt 0 ]; do
    case "$1" in
        --tail)
            if [ $# -lt 2 ]; then
                echo "error: --tail needs a line count (e.g. --tail 20)" >&2
                exit 2
            fi
            TAIL_LINES="$2"
            shift 2
            ;;
        *)
            ARGS+=("$1")
            shift
            ;;
    esac
done
if [ -n "$TAIL_LINES" ]; then
    case "$TAIL_LINES" in
        *[!0-9]*)
            echo "error: --tail needs a positive integer, got: $TAIL_LINES" >&2
            exit 2
            ;;
    esac
    if [ "$TAIL_LINES" -lt 1 ]; then
        echo "error: --tail needs a positive integer, got: $TAIL_LINES" >&2
        exit 2
    fi
fi

# test --list 直通 ctest -N：清单必须完整可见（落盘 + 只打末尾 8 行会截断），且它不是
# 门禁判定——不写 last-status，免得把「查用例名」写进 pre-push 守卫的历史（#281）。
# 放在 --tail 解析之后：--list 是查询，--tail N 没有意义，但一起传时不应把它漏给
# test.sh 变成 "unknown option"。
#
# 直通 `exec` 绕过了下面的 dispatch，因此「不构成放行证据」的说明也在这里补一句（#712
# 审查：文档说 `--list` 会打这行，而它根本到不了 dispatch）。它本就不写槽，说明只是让
# 「这次运行没有放行证据」对人和对脚本都可见。
if [ "$CMD" = "test" ]; then
    for arg in "${ARGS[@]}"; do
        if [ "$arg" = "--list" ]; then
            echo "gate: test local run (--list); gate record NOT recorded — a partial run is not push evidence, run a full ./scripts/gate.sh test before pushing" >&2
            exec "$ROOT/scripts/test.sh" "${ARGS[@]}"
        fi
    done
fi

LOG_DIR="$ROOT/.cache/gate"
mkdir -p "$LOG_DIR"
LOG="$LOG_DIR/${CMD}-$(date +%Y%m%d-%H%M%S)-$$.log"

# 记录最近一次门禁结果（pre-push 守卫读它；纯文本 k=v，不引入 jq 依赖）。
#
# 为什么需要：复盘 #158-#161 发现 192 次 gate 调用里 157 次接了 `| tail/head`，管道把
# 真实退出码换成了 tail 的状态，agent 看到 `[exit code: 0]`。verdict 行固定在输出末尾
# 只能救「肉眼看输出」，last-status + pre-push 才能把「当前 HEAD 上最近一次门禁失败」
# 变成推不出去的机器事实（详见 issue #190）。
record_last_status() {
    local cmd="$1" rc="$2"
    local head tree ts tmp legacy_tmp
    head="$(git -C "$ROOT" rev-parse HEAD 2>/dev/null || echo unknown)"
    # 内容树哈希（#480）：门禁验证的是**工作区内容**，而 closeout §2→§3 的顺序是
    # 「门禁绿 → 提交 → 推送」，所以门禁跑在**脏工作区**上、`HEAD^{tree}` 只是父提交树。
    # 记 HEAD^{tree} 的话，提交后必然不等于被推 commit 的树 ⇒ 「record is from <parent>」
    # 警告照旧（#471 实测，R1 审查两轴共同判 blocking）。这里算的是**工作区实际内容**的
    # 树：临时 index `read-tree HEAD` + `add -A` + `write-tree`——include 已 gitignore 的
    # 构建产物不会进树，与「提交后的树」等价；`git stash create` 不能用于此（不含 untracked，
    # untracked-only 时返回空串，R1 审查实测）。
    tree="$(worktree_content_tree)"
    ts="$(date +%s)"
    # 唯一 tmp 名（`$$`）：preflight 可与 build 重叠，两个进程共用固定名会互相覆盖/撕裂。
    # 分命令槽（#316 AC2）：build / test / preflight / ledger 各写一份，放行判定按票型读
    # 对应槽（scripts/gate_status.py）；`last-status` 仍是「最近一次任意门禁」的兼容视图，
    # 只有提示用途，不参与放行判定（否则 ledger 覆盖 build 红的闭环漏洞会复活）。
    local content
    content="$(printf 'cmd=%s\nrc=%s\nhead=%s\ntree=%s\ntime=%s\n' "$cmd" "$rc" "$head" "$tree" "$ts")"
    tmp="$LOG_DIR/.last-status-$cmd.$$.tmp"
    legacy_tmp="$LOG_DIR/.last-status.$$.tmp"
    printf '%s\n' "$content" >"$tmp" &&
        mv -f "$tmp" "$LOG_DIR/last-status-$cmd" || return 1
    printf '%s\n' "$content" >"$legacy_tmp" &&
        mv -f "$legacy_tmp" "$LOG_DIR/last-status" || return 1
}

# 工作区内容树（#480）：把当前工作区（含已跟踪修改与 untracked、排除 gitignore）写成
# 一个 tree 对象并返回其哈希。不改 HEAD、不动真实 index、不产生提交——临时 index 文件
# 用完即删。算不出来时返回 unknown（gate_status 侧退回只比 head，只会多警告不误拦）。
worktree_content_tree() {
    local tmp_idx tree_hash
    tmp_idx="$(mktemp "${TMPDIR:-/tmp}/dz_gate_index.XXXXXX" 2>/dev/null)" || {
        echo unknown
        return
    }
    # mktemp 建的是空文件；git 需要一个不存在的路径或有效 index，先删掉再让 git 自建。
    rm -f "$tmp_idx"
    if GIT_INDEX_FILE="$tmp_idx" git -C "$ROOT" read-tree HEAD 2>/dev/null &&
        GIT_INDEX_FILE="$tmp_idx" git -C "$ROOT" add -A 2>/dev/null; then
        tree_hash="$(GIT_INDEX_FILE="$tmp_idx" git -C "$ROOT" write-tree 2>/dev/null)"
    fi
    rm -f "$tmp_idx"
    echo "${tree_hash:-unknown}"
}

# 局部运行参数探测（#712）：命中即表示「这条命令只覆盖改动面的一小部分」，因此**不构成
# 放行证据**，不能写 pre-push 读的槽位（#633 C7 对 preflight 的同一口径，build/test 漏了）。
#
# 判据是「验证面被缩小 / 一步都没跑」，不是「带了某个 flag」：
#   - build：`--target` / `-t` 只编若干 target（#281 起可重复）；
#   - test：`--test-name` / `-t`（→ ctest -R）、`--test-dir` / `-d`（→ 只发现该目录，CI
#     分片用）、`--exclude` / `-x`（→ ctest -E，剔掉一些用例）、`--list`（→ ctest -N 只列
#     不跑）。`-t` 在 build.sh 是 `--target`、在 test.sh 是 `--test-name`，两处都算局部。
#   - test `--label slow|perf`：只跑穷举/基准档，不是默认 fast 全量；而 `--label fast`
#     **等于默认整轮**（PRESET 不变），把它判成局部会让真正的全量无法成为放行证据、
#     反而逼人用 DZ_ALLOW_RED_GATE 逃生口，故只认 slow/perf。
#   - `-h|--help`（build.sh / test.sh）：**一步检查都不跑**、直接 exit 0，落槽等于凭空写下
#     一条绿的放行证据——与 preflight 的 `PREFLIGHT_NOOP` 同型（#633 C7 修的是 preflight
#     那一支，#712 审查发现 build/test 这一支漏了：实测先放一条 rc=1 的红记录，再跑
#     `gate test --help` 就被改写成 rc=0）。也识别 `--help=...` 之外的未知选项与此无关。
#   - `--config` 不在此列：debug 跑的是另一套产物，但验证面仍是全量（不是局部运行）。
#
# 只做「是否命中 + 命中项」的判定；说明文本由调用方打印（首尾各一次，尾部那份让
# `| tail -2` 也能看到）。
detect_local_run_params() {
    local -a argv=("$@")
    local i=0 found="" next=""
    while [ "$i" -lt "${#argv[@]}" ]; do
        case "${argv[$i]}" in
            --target|--test-name|--list|--test-dir|--exclude|-t|-d|-x|-h|--help)
                [ -n "$found" ] || found="${argv[$i]}"
                ;;
            --label|-L)
                next="${argv[$((i + 1))]:-}"
                case "$next" in
                    slow|perf) [ -n "$found" ] || found="${argv[$i]} $next" ;;
                esac
                ;;
        esac
        i=$((i + 1))
    done
    printf '%s\n' "$found"
}

# 前端子命令的报告（**不写分命令槽**，理由见 dispatch 处）。
#
# 与 run_and_report 的**已知差异**（有意，不是遗漏）：本函数不做 #516 的
# `Subprocess aborted` 特判，也不做 smoke 命令（smoke-live / smoke-ui）的 SKIP 特判
# ——前者的判据是 ctest 的退出期 abort（前端测试不经过 ctest），后者只属于那两个
# smoke 叶子脚本。摘录口径相同
# （同样打 FAILED 两次、同样给错误行与末尾 30 行），免得两套日志形态。
run_and_report_frontend() {
    "$ROOT/scripts/frontend-check.sh" >"$LOG" 2>&1
    local rc=$?
    local ok_tail="${TAIL_LINES:-8}"
    if [ "$rc" -eq 0 ]; then
        tail -n "$ok_tail" "$LOG"
        echo "gate: OK frontend (log: .cache/gate/$(basename "$LOG"))"
    elif [ "$rc" -eq 2 ]; then
        # rc=2 是**环境不满足**（缺 npm / 缺 node_modules / node_modules 是符号链接 /
        # 取不到构建锁（缺 flock 或锁文件不可写）），与 "1 = 检查失败" 是两回事：前者要先
        # 修环境（装依赖 / 补 flock / 清锁文件），后者要改代码。压平成 FAILED 会让读者去
        # 翻代码。`frontend-check.sh` 的头部定义了这三个码。
        echo "gate: UNAVAILABLE frontend rc=$rc (environment not met, not a code failure)" >&2
        tail -n 15 "$LOG" >&2
        echo "gate: UNAVAILABLE frontend rc=$rc (log: .cache/gate/$(basename "$LOG"))" >&2
    else
        echo "gate: FAILED frontend rc=$rc (log: .cache/gate/$(basename "$LOG"))" >&2
        grep -nE 'error|Error|FAIL|✗|×' "$LOG" | head -n 30 >&2 || true
        echo "--- last 30 lines ---" >&2
        tail -n 30 "$LOG" >&2
        echo "gate: FAILED frontend rc=$rc (log: .cache/gate/$(basename "$LOG"))" >&2
    fi
    return "$rc"
}

# 用退出码 3 表示 SKIP 的 smoke 命令（#864）。
#
# **为什么是列表而不是再写一处 `[ "$cmd" = "smoke-xxx" ]`**：原先这里写死 `smoke-live`，
# 照抄一份给 smoke-ui 就会打出 `gate: FAILED rc=3`——把「什么都没验」标成失败还算轻的，
# 真正的坑在反过来：新命令若被误判成 0，`gate: OK` 会把「没验」读成绿（本仓最忌讳的
# 失败形态）。所以判据只留这一处：rc=3 + 日志里有该命令自己的 `SKIP` 标记。
# 两个条件都必须要：只信 rc，某个脚本崩溃/被信号打断返回 3 时就会被误读成「前置不满足」。
SKIP_RC3_CMDS=" smoke-live smoke-ui "
skip_rc3() {
    # $1=命令名 $2=退出码 $3=日志路径；命中返回 0
    local cmd="$1" rc="$2" log="$3"
    [ "$rc" -eq 3 ] || return 1
    case "$SKIP_RC3_CMDS" in
        *" $cmd "*) ;;
        *) return 1 ;;
    esac
    grep -q "^$cmd: SKIP" "$log"
}

run_and_report() {
    local cmd="$1"
    shift
    "$@" >"$LOG" 2>&1
    local rc=$?
    # 落槽由调用方决定：RECORD_SLOT=0 表示「这次运行不构成放行证据」。用它的有两处：
    # preflight 的部分运行（--only/--from，以及一步不跑的 --help，#633 C7）与 build/test 的
    # 局部运行（--target / --test-name / --test-dir / --exclude / --list / --help，#712）。
    # 其余情形默认落槽——ledger 与整轮 build/test/preflight 的既有行为不变。
    #
    # **用法错误（参数写错）不做特殊处理**，落一条真实 rc 的红记录。曾试过「rc=2 视为没验证、
    # 跳过落槽」，但两个叶子脚本的退出码分类并不同一（`--bogus` 是 rc=2，而 `--label bogus` /
    # `--config bogus` 是 rc=1），gate.sh 只能靠猜或复制一份叶子校验——猜测的结果是 selftest
    # 里用假脚本「证明」了一个真脚本不成立的结论（#712 验证轮实测抓到的假绿）。保持基线更安全：
    # 用法错误写红记录 = pre-push 阻断，属 fail-safe（不会凭空授权推送，代价只是修好参数后再跑
    # 一次整轮）。
    if [ "${RECORD_SLOT:-1}" -eq 1 ]; then
        record_last_status "$cmd" "$rc"
    fi
    local ok_tail="${TAIL_LINES:-8}"
    local fail_tail="$ok_tail"
    if [ "$fail_tail" -lt 30 ]; then
        fail_tail=30
    fi
    if skip_rc3 "$cmd" "$rc" "$LOG"; then
        # smoke-live / smoke-ui 用退出码 3 表示 SKIP（判据集中在 skip_rc3，见其定义处）；
        # 但 gate.sh 的 run_and_report 只有 0/非 0 两态，这里特判：SKIP 既不是通过也不是
        # 失败，单独给一个不会被误读成绿的 verdict。
        tail -n "$ok_tail" "$LOG"
        echo "gate: SKIPPED $cmd — nothing was verified (preconditions unmet)"
        return 0
    fi
    if [ "$rc" -eq 0 ]; then
        tail -n "$ok_tail" "$LOG"
        # verdict 行固定打在**末尾**：`./scripts/gate.sh ... 2>&1 | tail -2` 也必须看得见。
        echo "gate: OK $cmd (log: .cache/gate/$(basename "$LOG"))"
    else
        # 有意重复两次 FAILED：第一处紧随命令结束，供日志/输出前部检索；最后一处在摘录之后，
        # 供 `2>&1 | tail -N` 截尾时仍能看到真实结论（管道会吞掉退出码，见 #75/#81）。
        echo "gate: FAILED $cmd rc=$rc (log: .cache/gate/$(basename "$LOG"))" >&2
        # 退出期 abort 的判据（#516）：ctest 把「用例已 PASSED、进程却在退出阶段 abort」
        # 记成 `Subprocess aborted`，与真失败同为 rc=8，但二者处置完全不同（前者重跑，
        # 后者要修）。ctest 默认不回显失败用例的输出（test.sh/test.ps1 侧已加
        # --output-on-failure，但不应把 gate 的这条判据绑在该 flag 上），`terminate called` /
        # `std::bad_alloc` 可能只在日志里、不进摘录——排查者必须先知道去哪里找，这正是
        # #516 说的「难以快速区分」。这里把两类形态分别标出来。
        if grep -qE 'Subprocess aborted' "$LOG"; then
            echo "gate: NOTE 检测到 Subprocess aborted（可能是「用例已 PASSED + 退出期 abort」的假红形态，非断言失败；判据见 #516）" >&2
            grep -nE 'Subprocess aborted|terminate called|std::bad_alloc|what\(\):' "$LOG" |
                head -n 10 >&2 || true
        fi
        grep -nE '\[  FAILED  \]|error:|FAILED:|fatal error|ninja: build stopped|tests failed|Test Failed|ERROR:' "$LOG" |
            head -n 30 >&2 || true
        echo "--- last $fail_tail lines ---" >&2
        tail -n "$fail_tail" "$LOG" >&2
        # 同上：真正的 verdict 放最后，管道截尾也不会丢掉失败信号。
        echo "gate: FAILED $cmd rc=$rc (log: .cache/gate/$(basename "$LOG"))" >&2
    fi
    return "$rc"
}

case "$CMD" in
    smoke-live)
        # 真柜台冒烟（#561）：不在 CI / preflight 里，因为它要真交易所账号 + 交易时段。
        # 前置不满足时 SKIP（脚本退出码 3），DZ_SMOKE_LIVE_STRICT=1 时改为硬失败。
        #
        # **SKIP 必须与通过区分**：本仓最忌讳的失败形态就是「什么都没验却被读成绿」。
        # 因此这里单独判定 rc=3，打 `gate: SKIPPED` 而不是 `gate: OK`。
        # 不进分命令槽（gate_status）：它永不是推送放行条件。
        dz_export_ccache_env "$ROOT"
        run_and_report smoke-live "$ROOT/scripts/smoke-live.sh" "${ARGS[@]}"
        ;;
    smoke-ui)
        # 布局 / 响应式冒烟（#864）：`docs/development-checklist.md` 的 A10 要求的本地验收
        # 脚本（五档视口 × 浅深两主题，零依赖 CDP）。它**不进 CI / preflight**——需要真实
        # 浏览器 + 起栈，而本机常态是「没有 Chromium」。因此与 smoke-live 同构：
        # 叶子脚本前置不满足 -> 退出码 3 -> 这里打 `gate: SKIPPED`（gate 退出 0），
        # DZ_SMOKE_UI_STRICT=1 时叶子脚本自己改成非 0（语义在叶子，gate.sh 只做 rc 映射）。
        # rc=2（参数写错）照旧是 FAILED：用法错误不能变成一次「什么都没验」的体面结论。
        # 它同样不进 gate_status 的放行矩阵；落槽沿用现状（写了但永不被读取）。
        #
        # **`--help` 直接透传**（#864 审查 F3/NB-5）：走 run_and_report 会把输出收进日志、
        # 成功时只回显末尾 8 行——帮助文本等于看不见；而且 rc=0 会打一个「什么都没验」的
        # `gate: OK smoke-ui`。帮助不是一次门禁运行，所以不落槽、不产生 verdict 行。
        for arg in ${ARGS[@]+"${ARGS[@]}"}; do
            case "$arg" in
                -h | --help) exec "$ROOT/scripts/smoke-ui.sh" "${ARGS[@]}" ;;
            esac
        done
        run_and_report smoke-ui "$ROOT/scripts/smoke-ui.sh" "${ARGS[@]}"
        ;;
    ledger)
        # 台账体检：只读、不碰构建树，但同样落日志 + 返回真实退出码。
        # 独立分支是因为它不在 scripts/<cmd>.sh 的命名约定里（脚本叫 check_ledger.py）。
        #
        # **默认加 `--strict`**：check_ledger.py 不带该标志时即使发现 error 级问题也返回 0，
        # 于是 gate 会打出 `gate: OK ledger` 而报告正文写着「结果：FAIL」——门禁假绿（issue
        # #213 实测第一条命令就撞上）。只要纯报告（不看退出码）就直接跑
        # `python3 scripts/check_ledger.py`。
        ledger_args=("--strict")
        if [ ${#ARGS[@]} -gt 0 ]; then
            ledger_args=("${ARGS[@]}")
        fi
        run_and_report ledger "$ROOT/scripts/check_ledger.py" "${ledger_args[@]}"
        ;;
    frontend)
        # 前端五件套（#570 复盘）：纯前端票的内循环验证面。
        #
        # **为什么要这个子命令**：#557 一张票经历了 5 轮「改 → gate build+test+preflight」，
        # 每轮 ~545s，其中 `gate test` 的 158–170s 跑 4815 个 ctest 用例——与前端改动零相关。
        # 5 轮 ≈ 23 分钟纯浪费。本子命令把内循环压到 ~85–100s（见 AGENTS.md §一.4），收尾仍走 preflight（它已包含
        # 同一份五件套，见 scripts/preflight.sh 的 check_frontend）。
        #
        # **不收参数**：它固定跑五件套。多余的参数一律报错而不是静默忽略——静默忽略会让
        # `gate frontend --c-only` 这类误用"看起来生效了"。
        #
        # **不写分命令槽**：它既不是代码票的放行条件（build+test），也不是纯文档/脚本票的
        # 放行条件（preflight）。写槽会让 pre-push 的按票型判定读到一份不属于它的记录
        # ——与 #316 AC2 修的「ledger 覆盖 build 红」是同一类闭环漏洞的镜像形态。
        if [ ${#ARGS[@]} -gt 0 ]; then
            echo "error: frontend takes no arguments (got: ${ARGS[*]})" >&2
            exit 2
        fi
        run_and_report_frontend
        ;;
    closing)
        # 代码票收尾整轮（#875）：依次以子进程跑 build → test → preflight。
        #
        # **为什么需要**：复盘 #842–#859 波 10/10 票手工把收尾三件套串成一条命令（17 次），
        # 其中 7 次接 `| tail`，#855 甚至 `{ ...; } 2>&1 | tail -200; echo "CHAIN_EXIT=$?"`
        # 把退出码换成 `tail` 的——安全路径比手串更啰嗦，所以每个 L1 都选择手串。本子命令
        # 只做聚合：每步仍是 `gate.sh <cmd>` 子进程，各自写 `<cmd>-<ts8>-<ts6>-<pid>.log`、
        # 各自写 `last-status-<cmd>` 槽、各自打 `gate: OK/FAILED <cmd>` verdict；不接管道。
        #
        # **固定整轮、拒绝局部参数**：`--target` / `--test-name` / `--only` / `--from` /
        # `--config` 等一律 exit 2 并提示用对应分命令——静默忽略会让误用"看起来生效了"。
        # 只接收 `--tail N`（全局解析已剥离进 TAIL_LINES），透传给三步。
        #
        # **首败即停 + 未跑步骤写 rc=1**：任一非 0 原样返回该失败命令的真实退出码；对尚未
        # 执行的步骤按当前 HEAD/tree 写 `last-status-<cmd>` rc=1，使 gate_status.py check 在
        # 该 HEAD 直接 BLOCKED（缺失/旧槽位只会警告，清槽位满足不了「拒绝」）。写失败只
        # 警告、不掩盖真实退出码。
        #
        # **不写 last-status-closing 槽位**：它不是 gate_status.py 的放行槽位（与 frontend
        # 同类）；真正决定放行的是每步子进程写的 build/test/preflight 槽。
        if [ ${#ARGS[@]} -gt 0 ]; then
            closing_hint=""
            for closing_arg in ${ARGS[@]+"${ARGS[@]}"}; do
                case "$closing_arg" in
                    --target|--target=*)
                        closing_hint="run the subcommand instead: ./scripts/gate.sh build --target <target>"
                        ;;
                    -t)
                        closing_hint="run a subcommand instead: ./scripts/gate.sh build --target <target> or ./scripts/gate.sh test --test-name <regex>"
                        ;;
                    --test-name|--test-name=*)
                        closing_hint="run the subcommand instead: ./scripts/gate.sh test --test-name <regex>"
                        ;;
                    --only|--only=*|--from|--from=*)
                        closing_hint="run the subcommand instead: ./scripts/gate.sh preflight --only <step>"
                        ;;
                    --config|--config=*)
                        closing_hint="closing runs the fixed default Release full round; use a subcommand for other configs: ./scripts/gate.sh build --config <config> or ./scripts/gate.sh test --config <config>"
                        ;;
                esac
                if [ -n "$closing_hint" ]; then
                    break
                fi
            done
            if [ -z "$closing_hint" ]; then
                closing_hint="use the subcommands directly: ./scripts/gate.sh build <args> / ./scripts/gate.sh test <args> / ./scripts/gate.sh preflight <args>"
            fi
            echo "error: closing takes no arguments other than --tail N (got: ${ARGS[*]}); $closing_hint" >&2
            exit 2
        fi
        closing_steps=(build test preflight)
        closing_step_idx=0
        closing_failed_step=""
        closing_failed_rc=0
        while [ "$closing_step_idx" -lt "${#closing_steps[@]}" ]; do
            closing_step="${closing_steps[$closing_step_idx]}"
            if [ -n "$TAIL_LINES" ]; then
                "$ROOT/scripts/gate.sh" "$closing_step" --tail "$TAIL_LINES"
            else
                "$ROOT/scripts/gate.sh" "$closing_step"
            fi
            closing_rc=$?
            if [ "$closing_rc" -ne 0 ]; then
                closing_failed_step="$closing_step"
                closing_failed_rc="$closing_rc"
                break
            fi
            closing_step_idx=$((closing_step_idx + 1))
        done
        if [ -n "$closing_failed_step" ]; then
            closing_unrun=""
            closing_ui=$((closing_step_idx + 1))
            while [ "$closing_ui" -lt "${#closing_steps[@]}" ]; do
                closing_unrun_step="${closing_steps[$closing_ui]}"
                closing_unrun="${closing_unrun:+$closing_unrun }$closing_unrun_step"
                if ! record_last_status "$closing_unrun_step" 1; then
                    echo "gate: warning: failed to record rc=1 for unrun step $closing_unrun_step; gate_status.py check may only warn for this HEAD" >&2
                fi
                closing_ui=$((closing_ui + 1))
            done
            if [ -n "$closing_unrun" ]; then
                echo "gate: closing stopped at $closing_failed_step (rc=$closing_failed_rc); $closing_unrun not run — recorded rc=1 so gate_status.py check refuses this HEAD" >&2
            else
                echo "gate: closing stopped at $closing_failed_step (rc=$closing_failed_rc); no later steps to run" >&2
            fi
            echo "gate: FAILED closing rc=$closing_failed_rc (stopped at $closing_failed_step)" >&2
            exit "$closing_failed_rc"
        fi
        echo "gate: OK closing (build → test → preflight)"
        exit 0
        ;;
    build|test)
        # 不在此处持锁：build.sh / test.sh 自己会取 .cache/build.lock。
        # 若这里先 flock 再调它们，子进程打开同一文件是另一个 open file description，
        # flock 仍然互斥 —— 父子互等，必然死锁（#168 审查发现）。
        #
        # **局部运行不落槽（#712）**：`build --target` 与 `test --test-name` / `--list` 等
        # 只覆盖改动的很小一面，写进 pre-push 读的放行槽就等于「局部绿授权全量推送」
        # ——与 #633 C7 修的 preflight --only 是同一类闭环洞，build/test 当时漏了。实测形态：
        # 全量 test 红后一条 `ctest -R "DataBrowser|MarketDbTest"`（107/4925 用例）就把
        # `last-status-test` 改写成 rc=0；从未跑全量的票也因此拿到 rc=0 记录。
        # 命中口径（含 `--test-dir` / `--exclude` / `--label slow|perf` 等把验证面缩小的
        # 参数）集中在 detect_local_run_params，一处维护。检测到局部参数 → RECORD_SLOT=0
        # （分命令槽与兼容视图都不写）+ 首尾各一行说明；退出码仍是被包装命令的真实退出码。
        dz_export_ccache_env "$ROOT"
        LOCAL_RUN_PARAM="$(detect_local_run_params ${ARGS[@]+"${ARGS[@]}"})"
        if [ -n "$LOCAL_RUN_PARAM" ]; then
            RECORD_SLOT=0
            echo "gate: $CMD local run ($LOCAL_RUN_PARAM); gate record NOT recorded — a partial run is not push evidence, run a full ./scripts/gate.sh $CMD before pushing" >&2
        fi
        run_and_report "$CMD" "$ROOT/scripts/$CMD.sh" "${ARGS[@]}"
        rc=$?
        if [ -n "$LOCAL_RUN_PARAM" ]; then
            # verdict 行已在上面打出；这一行放最后，`tail -2` 也能看到「这次不算放行证据」，
            # 避免把局部运行读成全量全绿（与 preflight 部分运行的收尾行同风格）。
            echo "gate: $CMD local run ($LOCAL_RUN_PARAM); gate record NOT recorded (.cache/gate/last-status-$CMD untouched)" >&2
        fi
        exit "$rc"
        ;;
    preflight)
        # preflight.sh 自身不取构建锁：它只做只读检查，不与 ninja 争构建树；但它的前端
        # 阶段调用 frontend-check.sh，自 #1027 起经该叶子脚本取 `.cache/build.lock`
        # （label=frontend）与 build / test 串行——gate.sh 仍不持锁，避免父子互等死锁。
        #
        # **部分运行不落槽（#633 C7）**：`--only` / `--from` 是本地迭代用的步骤选择，
        # 只跑了 1–2 步。pre-push 的 gate_status.py 把 preflight 槽当作纯文档/脚本票的
        # 放行依据，让它落槽就等于「部分检查授权全量推送」——与 #316 AC2 修的
        # 「ledger 覆盖 build 红」是同一类闭环漏洞。所以：检测到选择参数就置
        # RECORD_SLOT=0（跳过 record_last_status，分命令槽与兼容视图都不写），
        # 并打印明确说明；退出码仍是被包装命令的真实退出码。
        dz_export_ccache_env "$ROOT"
        PREFLIGHT_PARTIAL=0
        PREFLIGHT_NOOP=0
        for arg in "${ARGS[@]}"; do
            case "$arg" in
                --only|--from|--only=*|--from=*)
                    PREFLIGHT_PARTIAL=1
                    ;;
                # `-h` / `--help` 一步检查都不跑（preflight.sh 直接 exit 0）：落槽会把
                # 「查清单」变成一次绿的放行证据——与部分运行同类的假绿入口。
                -h|--help)
                    PREFLIGHT_NOOP=1
                    ;;
            esac
        done
        if [ "$PREFLIGHT_PARTIAL" -eq 1 ] || [ "$PREFLIGHT_NOOP" -eq 1 ]; then
            RECORD_SLOT=0
            if [ "$PREFLIGHT_PARTIAL" -eq 1 ]; then
                echo "gate: preflight partial run (--only/--from); gate record NOT recorded — run a full ./scripts/gate.sh preflight before pushing" >&2
            else
                echo "gate: preflight --help runs no checks; gate record NOT recorded — run a full ./scripts/gate.sh preflight before pushing" >&2
            fi
        fi
        run_and_report preflight "$ROOT/scripts/preflight.sh" "${ARGS[@]}"
        pf_rc=$?
        if [ "$PREFLIGHT_PARTIAL" -eq 1 ]; then
            # verdict 行（gate: OK/FAILED preflight）已在上面打出；这一行放最后，`tail -2`
            # 也能看到「这次不算放行证据」，避免把部分运行读成整轮全绿。
            echo "gate: preflight partial run (--only/--from); gate record NOT recorded (.cache/gate/last-status-preflight untouched)" >&2
        elif [ "$PREFLIGHT_NOOP" -eq 1 ]; then
            echo "gate: preflight --help runs no checks; gate record NOT recorded (.cache/gate/last-status-preflight untouched)" >&2
        fi
        exit "$pf_rc"
        ;;
    *)
        echo "error: unknown gate command: $CMD (build|test|preflight|frontend|closing|ledger|wait-ci|smoke-live|smoke-ui)" >&2
        exit 2
        ;;
esac
