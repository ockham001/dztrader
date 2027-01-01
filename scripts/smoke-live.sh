#!/usr/bin/env bash
# smoke-live.sh — 真柜台冒烟（#561）：在真实 CTP 柜台上跑一遍「登录 → 下单 → 撤单」，
# 用来捕获**单元测试结构上抓不到**的缺陷。
#
# 为什么需要它（#559 的教训）：`ORDERTYPE_VT2CTP(PriceType::Limit)` 给限价单配了
# `GFD + MV`，四个交易所全部拒绝（`79:不被支持的报单类型`）。该缺陷从初始提交存活数月，
# 而 CI 全程绿——因为测试把**错误的期望值**钉死了（断言 `VC_MV`）。单测只能证明「代码
# 符合我的预期」，永远证明不了「柜台接受这个请求」。唯一能拦这类缺陷的是真柜台往返。
#
# **它不在 CI 里**，也不在 preflight 里：需要真实的交易所账号、行情前置、还要在交易时段。
# 三个前置任一不满足就 SKIP（退出码 0 + 明确说明），除非显式要求严格：
#
#   ./scripts/gate.sh smoke-live                  # 前置不满足 -> SKIP（0）
#   DZ_SMOKE_LIVE_STRICT=1 ./scripts/gate.sh smoke-live   # 前置不满足 -> FAIL（非 0）
#
# 前置（全部只从环境变量读，凭据不进仓库）:
#   DZTRADER_HOME              正在运行的栈（含 event 通道与已 Ready 的 td 网关）
#   DZ_SMOKE_ACCOUNT           交易账户 ID
#   DZ_SMOKE_INSTRUMENT        合约代码（默认选一个当时在交易的品种由调用方决定）
#   DZ_SMOKE_PRICE             限价（应远离成交价，避免验证撤单时反而成交）
#   DZ_SMOKE_VOLUME            手数（默认 1）
#
# 成功判据（三条全中才算通过）:
#   1. 下单后委托出现在交易库且**不是** CANCELED/REJECTED（即柜台真的接单挂住了）
#   2. 该委托拿到 OrderSysID（柜台给了交易所编号）
#   3. 撤单后委托状态变为 CANCELED
#
# **已知限制（#561 审查记录，未修）**：第 3 步只校验「最终状态是 CANCELED」，无法证明
# 是本工具的撤单导致的——收盘瞬间（11:29 / 14:59 附近）交易所会**自动撤销**未成交挂单，
# 此时即使撤单链路坏着也会 PASS。规避方式：只在**连续交易时段**跑（避开收盘前后 1 分钟），
# 并在报告里登记实际运行时刻。彻底修法需要按 `order_action_ref` / 撤单回报归因，成本高于
# 本工具定位（它是粗粒度冒烟，不是撤单功能测试——后者由单测与会话级用例覆盖）。
#
# 退出码: 0=通过；3=SKIP（前置不满足，未验证任何东西）；1=冒烟失败；2=用法/环境错误
#
# **SKIP 必须有独立退出码**：若用 0 表示，`gate.sh` 会打 `gate: OK smoke-live`，与本仓
# 最忌讳的「假绿」同形——什么都没验，却被读成通过。

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
STRICT="${DZ_SMOKE_LIVE_STRICT:-0}"
EXIT_FAIL=1
EXIT_ENV=2
EXIT_SKIP=3

# 未知参数视为用法错误（EXIT_ENV），而不是静默忽略——静默忽略会让「本想覆盖某参数却没生效」
# 变成一次假验证。
while [ $# -gt 0 ]; do
    case "$1" in
        -h|--help)
            sed -n '2,/^$/p' "$0"
            exit 0
            ;;
        *)
            printf 'smoke-live: error: unknown argument: %s\n' "$1" >&2
            exit "$EXIT_ENV"
            ;;
    esac
done

say() { printf 'smoke-live: %s\n' "$*"; }
skip_or_fail() {
    local reason="$1"
    if [ "$STRICT" = "1" ]; then
        printf 'smoke-live: FAIL: %s (DZ_SMOKE_LIVE_STRICT=1)\n' "$reason" >&2
        exit "$EXIT_FAIL"
    fi
    printf 'smoke-live: SKIP: %s\n' "$reason"
    printf 'smoke-live: set DZ_SMOKE_LIVE_STRICT=1 to make preconditions hard failures\n'
    exit "$EXIT_SKIP"
}

# ---- 前置 1: 栈在跑、event 通道可达 -----------------------------------------
[ -n "${DZTRADER_HOME:-}" ] || skip_or_fail "DZTRADER_HOME is not set"
[ -d "$DZTRADER_HOME/shm/dzevent" ] || skip_or_fail "event channel not found under $DZTRADER_HOME/shm (is the stack running?)"

# ---- 前置 2: 必填参数 -------------------------------------------------------
ACCOUNT="${DZ_SMOKE_ACCOUNT:-}"
INSTRUMENT="${DZ_SMOKE_INSTRUMENT:-}"
PRICE="${DZ_SMOKE_PRICE:-}"
VOLUME="${DZ_SMOKE_VOLUME:-1}"

[ -n "$ACCOUNT" ] || skip_or_fail "DZ_SMOKE_ACCOUNT not set"
[ -n "$INSTRUMENT" ] || skip_or_fail "DZ_SMOKE_INSTRUMENT not set"
[ -n "$PRICE" ] || skip_or_fail "DZ_SMOKE_PRICE not set"

# ---- 前置 3: 与栈同一 IPC 命名空间 ------------------------------------------
# bash 调用与用户终端可能是不同的 PID/IPC 命名空间（DSH 沙箱实测：都活着但互相看不见）。
# 判据 = 栈的 event 通道信号量是否存在；不存在说明当前调用根本触达不到那个栈，
# 此时报「帧写了没人收」会误导成 td 缺陷。
if [ -d /dev/shm ]; then
    ls /dev/shm 2>/dev/null | grep -q '^sem\.dz\.sem\.' || skip_or_fail "no dztrader semaphores in this IPC namespace (/dev/shm); run this from the same shell as the stack"
fi

# ---- 前置 4: 工具与数据库 ---------------------------------------------------
CLI="$(find "$ROOT/build" -maxdepth 4 -type f -name dz_live_cli 2>/dev/null | head -1)"
[ -n "$CLI" ] || skip_or_fail "dz_live_cli not built (run ./scripts/gate.sh build)"
DB="$DZTRADER_HOME/db/trade.db"
[ -f "$DB" ] || skip_or_fail "trade.db not found at $DB"

PYTHON="${PYTHON:-python3}"
command -v "$PYTHON" >/dev/null 2>&1 || skip_or_fail "python3 not available"

# 读某个 order_id 的 (status, ext JSON)。数据库是异步写的，所以带重试。
read_order() {  # <order_id> -> "status<TAB>order_sys_id"
    "$PYTHON" - "$DB" "$1" <<'PY'
import json, sqlite3, sys
db_path, order_id = sys.argv[1], int(sys.argv[2])
db = sqlite3.connect(f"file:{db_path}?mode=ro", uri=True)
db.row_factory = sqlite3.Row
row = db.execute("select status, ext from orders where order_id = ?", (order_id,)).fetchone()
if row is None:
    print("\t")
else:
    ext = json.loads(row["ext"] or "{}")
    print(f"{row['status']}\t{ext.get('order_sys_id', '')}")
PY
}

# ---- 步骤 1: 下单 -----------------------------------------------------------
say "place | account=$ACCOUNT instrument=$INSTRUMENT price=$PRICE volume=$VOLUME"
place_out="$("$CLI" place "$ACCOUNT" "$INSTRUMENT" "$PRICE" "$VOLUME" 2>&1)"
place_rc=$?
if [ "$place_rc" -ne 0 ]; then
    printf '%s\n' "$place_out" >&2
    printf 'smoke-live: FAIL: place exited %d\n' "$place_rc" >&2
    exit "$EXIT_FAIL"
fi
printf '%s\n' "$place_out"
ORDER_ID="$(printf '%s' "$place_out" | sed -n 's/.*order_id=\([0-9][0-9]*\).*/\1/p')"
[ -n "$ORDER_ID" ] || {
    printf 'smoke-live: FAIL: could not parse order_id from place output\n' >&2
    exit "$EXIT_FAIL"
}

# ---- 步骤 2: 等柜台回报，判「是否真的挂住」 ---------------------------------
# 状态 2/3 = 未成交/部分成交（挂住）；5/6 = 已撤/废单（柜台拒了或立刻撤了）。
# 后者正是 #559 的形态，必须判失败——只「下单命令返回 0」不能证明柜台接单。
deadline=$((SECONDS + 20))
status=""
sys_id=""
while [ "$SECONDS" -lt "$deadline" ]; do
    IFS=$'\t' read -r status sys_id <<<"$(read_order "$ORDER_ID")"
    case "$status" in
        2 | 3) break ;;
        5 | 6) break ;;
    esac
    sleep 1
done

case "$status" in
    2 | 3)
        say "order $ORDER_ID is live (status=$status, order_sys_id=$sys_id)"
        ;;
    5 | 6)
        printf 'smoke-live: FAIL: order %s landed as status=%s (counter rejected or auto-cancelled)\n' \
            "$ORDER_ID" "$status" >&2
        printf 'smoke-live:   hint: check the td log for StatusMsg; a recurrent "不被支持的报单类型"\n' >&2
        printf 'smoke-live:   or "当前状态禁止此项操作" means a field/combination bug or a closed session\n' >&2
        exit "$EXIT_FAIL"
        ;;
    4)
        printf 'smoke-live: FAIL: order %s was FULLY FILLED (status=4); pick a price further from\n' \
            "$ORDER_ID" >&2
        printf 'smoke-live:   the market so the order rests instead of trading (see dz_live_cli quote)\n' >&2
        exit "$EXIT_FAIL"
        ;;
    1)
        printf 'smoke-live: FAIL: order %s stuck in SUBMITTING (status=1); no counter ack after 20s\n' \
            "$ORDER_ID" >&2
        exit "$EXIT_FAIL"
        ;;
    *)
        printf 'smoke-live: FAIL: order %s never reached a terminal/queued state (last status=%s)\n' \
            "$ORDER_ID" "${status:-<none>}" >&2
        printf 'smoke-live:   order row never appeared in trade.db at all. Two causes, very different:\n' >&2
        printf 'smoke-live:   (a) the td gateway is not Ready for account %s -> check its log for\n' "$ACCOUNT" >&2
        printf 'smoke-live:       "not ready" / "no_session"; log in the account first\n' >&2
        printf 'smoke-live:   (b) this shell is in a different IPC namespace than the stack -> the\n' >&2
        printf 'smoke-live:       frame was written and nobody consumed it; run from the stack shell\n' >&2
        exit "$EXIT_FAIL"
        ;;
esac

[ -n "$sys_id" ] || {
    printf 'smoke-live: FAIL: order %s has no OrderSysID; the exchange never accepted it\n' \
        "$ORDER_ID" >&2
    exit "$EXIT_FAIL"
}

# ---- 步骤 3: 撤单 -----------------------------------------------------------
say "cancel | account=$ACCOUNT order_id=$ORDER_ID"
cancel_out="$("$CLI" cancel "$ACCOUNT" "$ORDER_ID" 2>&1)"
cancel_rc=$?
if [ "$cancel_rc" -ne 0 ]; then
    printf '%s\n' "$cancel_out" >&2
    printf 'smoke-live: FAIL: cancel exited %d\n' "$cancel_rc" >&2
    exit "$EXIT_FAIL"
fi
printf '%s\n' "$cancel_out"

deadline=$((SECONDS + 20))
while [ "$SECONDS" -lt "$deadline" ]; do
    IFS=$'\t' read -r status _ <<<"$(read_order "$ORDER_ID")"
    [ "$status" = "5" ] && break
    sleep 1
done

if [ "$status" != "5" ]; then
    printf 'smoke-live: FAIL: order %s did not become CANCELED after cancel (status=%s)\n' \
        "$ORDER_ID" "${status:-<none>}" >&2
    exit "$EXIT_FAIL"
fi

say "PASS: place -> live -> cancel round trip ok (order_id=$ORDER_ID, order_sys_id=$sys_id)"
exit 0
