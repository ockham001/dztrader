# 实机验证工具（#561）

「td 网关 → 柜台」这一段真机验证需要的两个动作：**写一笔契约帧**（下单/撤单）与
**查一个合约的实时行情**（选一个不会立刻成交的限价）。生产里前者只有策略 SDK 可达（dzweb 的写端点 #551/#555 尚未合并），需要完整
策略上下文；后者压根没有工具。本目录把它们固化下来，
避免每张票现写一次性探针。

## 二进制

`dz_live_cli`（`apps/ctp/tools/`，随 `./scripts/build.sh` 构建到 `build/<plat>/<arch>/<cfg>/`）。

**它不是生产进程，不进 `install/`。** 只从 build 树取用。

## 用法

```bash
# 0) 前置：verify_home 栈已起、td 账户已登录到 Ready
export DZTRADER_HOME="$PWD/.cache/verify_home"
B=build/linux/x86_64/Release

# 1) 选一个不会成交的限价（先确认在交易时段！见下）
$B/dz_live_cli quote rb2701 \
  --md-user "$USER_ID" --md-password "$PASS" \
  --md-broker 9999 --md-front tcp://<md-front>:<port>

# 2) 下单（打印 order_id；策略标识自动落 /manual）
$B/dz_live_cli place 116949 IF2612 4000 1

# 3) 撤单
$B/dz_live_cli cancel 116949 <order_id>
```

### 隔离验证栈：注入账户 Ready（`account-ready`）

隔离验证栈默认 `auto_login.enabled=false`，td 网关不会登录真实柜台，dzweb 的在线账户集合为空
（页面看不到持仓 / 委托 / 资金）。用 `account-ready` 写一条 `dztrader::FRAME_ACCOUNT_STATUS`（state=Ready）帧，
让 dzweb 的账户状态广播可见：

```bash
# 前提：./scripts/verify-stack.sh start 已起隔离栈（前台持有），并打印 home / run 路径
B=build/linux/x86_64/Release
DZTRADER_HOME=<isolated verify_home> $B/dz_live_cli account-ready <account_id> <YYYY-MM-DD> <gateway_name>
```

`<gateway_name>` 是 `dztraderd.json` 的 `td` 段里该账户所属的网关名（如 `dztd_ctp`）。
**它只用于隔离验证栈的 UI 验收**：真实栈的 Ready 由 td 网关登录链在柜台登录成功后推送，不要用注入替代真实登录。
`DZTRADER_HOME` 必须指向正在运行的隔离栈 home（与 `./scripts/verify-stack.sh start` 打印的 `home=` 一致）。

## 必须知道的三件事

1. **交易时段**。休市时柜台回 `26:当前状态禁止此项操作`，看起来像代码坏了但不是。
   商品期货 10:15–10:30 与 11:30–13:30 休市，金融期货连续交易。**优先选当时确实在
   交易的品种**；跨时段验证要先 `quote` 确认最新价在动。
2. **`DZTRADER_HOME` 必须指向正在运行的栈**：event 通道由 `dztraderd` 创建，本工具
   只 `open_only`。指错会得到 `event channel unavailable`（退出码 3）。
3. **行情凭据不进仓库**：`quote` 需要交易所行情前置的账号口令，用参数或
   `DZ_MD_*` 环境变量传入。

## 已知限制

`scripts/smoke-live.sh` 的撤单步骤只校验「最终状态为 CANCELED」，**不证明是我们的撤单
导致的**：收盘前后（11:29 / 14:59）交易所会自动撤销未成交挂单，此时撤单链路即使坏着也会
通过。规避：只在连续交易时段跑，避开收盘前后 1 分钟，并在报告里登记运行时刻。

## 它验证的是什么

写出的帧与策略 SDK 的 `dz_place_order` / `dz_cancel_order` **完全同形**（同帧类型、
同 payload 字段、同 `notify_subscribers`），唯一差异是策略标识用平台保留值
`/manual`（验证动作由人触发，不属于任何策略，ADR 0041）。因此它证明的是**生产
td 网关+柜台链路**，不是另一条旁路。

帧构造是纯函数（`apps/ctp/tools/live_frame_build.*`），由
`apps/ctp/tests/live_frame_build_test.cpp` 逐字段钉住——字段映射错了单测先红，
不必等实机往返。
