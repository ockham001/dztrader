# 帧契约：出入金与改密

本文件覆盖 `DZ_FRAME_TD_TRANSFER_REQ`、`DZ_FRAME_TD_TRANSFER_RSP`、`DZ_FRAME_TD_TRANSFER_RTN`、`DZ_FRAME_TD_PASSWORD_UPDATE_REQ`、`DZ_FRAME_TD_PASSWORD_UPDATE_RSP` 五个帧。总则见《帧契约：通用规则》。

五帧均使用 `DzExtFrameHeader` 扩展头（**无 `instance_id`**），事件通道广播；接收方按 payload `account_id` 过滤（账户 ID = 柜台真实投资者代码，全局唯一，总则 §5）。发送方身份/目标不在帧头承载。

类型层真相源：`libs/platform/include/dztrader/platform/td_account_ops.h`。

**策略侧**：五帧均非策略可见，策略 SDK 在 `dz_next_event` 直接丢弃（《帧契约：策略》拦截清单）。

**实现状态**：

- **改密两帧已接线**（#931）：`PASSWORD_UPDATE_REQ` 由 dzweb `POST /api/td/accounts/{account_id}/password` 写入（rest §2.9.18），td 消费并调用 CTP `ReqUserPasswordUpdate` / `ReqTradingAccountPasswordUpdate`；`PASSWORD_UPDATE_RSP` 由 td 写出、dzweb 转发 WS `td_password_update_rsp`（webui-ws §2.2）。登录密码成功同步配置的语义见契约 td-config §2.5；密码永不出现在 WS/通知/日志/REST 响应。
- **出入金三帧仍未接线**：td 仅产出 `TRANSFER_RSP`/`TRANSFER_RTN`，`TRANSFER_REQ` 无生产者（td 未实现对应 CTP 请求调用）；且 td 当前仅接线银行→期货方向（`OnRsp`/`OnRtnFromBankToFutureByFuture`），`trade_code="202002"`（期货→银行）无响应处理，接线时需补对应 SPI 回调。dzweb 无消费、无镜像 domain、无 WS 消息、无 REST 端点、前端无入口。本契约先定义语义，实现滞后按总则 §11.3 checklist 跟踪。

---

## 数据结构

### TransferReq

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| `account_id` | string | 是 | 目标交易账户 ID（柜台真实投资者代码） |
| `trade_code` | string | 是 | CTP 交易代码：`"202001"`=银行→期货，`"202002"`=期货→银行，`"204002"`=查询 |
| `bank_id` | string | 否 | 银行代码 |
| `bank_account` | string | 否 | 银行账号 |
| `bank_password` | string | 否 | 银行密码（敏感，见"安全约束"） |
| `future_password` | string | 否 | 期货资金密码（敏感，见"安全约束"） |
| `currency_id` | string | 否 | 币种，如 `"CNY"` |
| `trade_amount` | number | 是 | 金额 |
| `cust_type` | int | 否 | 0=个人，1=机构 |
| `request_id` | int | 否 | 请求追踪 ID |

```json
{
  "account_id": "00001",
  "trade_code": "202001",
  "bank_id": "1",
  "bank_account": "6222020200112233",
  "bank_password": "******",
  "future_password": "******",
  "currency_id": "CNY",
  "trade_amount": 10000.0,
  "cust_type": 0,
  "request_id": 42
}
```

### TransferRsp

`TRANSFER_RSP`（`OnRsp` 即时响应）与 `TRANSFER_RTN`（`OnRtn` 银行权威结果）共用本 schema。

| 字段 | 类型 | 说明 |
|------|------|------|
| `account_id` | string | 目标交易账户 ID（柜台真实投资者代码） |
| `trade_code` | string | 原样回传请求的交易代码 |
| `error_id` | int | 0=成功；非 0 为 CTP 错误码 |
| `error_msg` | string | 错误描述（UTF-8；成功为空串） |
| `bank_balance` | number | CTP 出入金字段无银行余额，恒 0 |
| `trade_amount` | number | 金额 |
| `transfer_status` | string | CTP `TransferStatus` 原始单字符，值语义以 CTP 官方文档为准；空串=CTP 未返回（`'\0'`） |
| `time` | int | 距午夜秒数；-1=CTP `TradeTime` 缺失/非法，0=午夜 |

```json
{
  "account_id": "00001",
  "trade_code": "202001",
  "error_id": 0,
  "error_msg": "",
  "bank_balance": 0.0,
  "trade_amount": 10000.0,
  "transfer_status": "0",
  "time": 34200
}
```

### PasswordUpdateReq

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| `account_id` | string | 是 | 目标交易账户 ID（柜台真实投资者代码，非空且 ≤ 12 字节） |
| `password_type` | string | 是 | `"U"`=登录密码，`"A"`=资金密码 |
| `old_password` | string | 是 | 旧密码（敏感，见"安全约束"；非空且 ≤ 40 字节） |
| `new_password` | string | 是 | 新密码（敏感，见"安全约束"；非空且 ≤ 40 字节） |
| `currency_id` | string | 条件 | 币种：`password_type="A"` 时必填非空且 ≤ 3 字节；`"U"` 时忽略/可为空（不写账户币种配置） |
| `request_id` | int | 是 | 调用方追踪 ID（正整数）；RSP 原样回填 |

```json
{
  "account_id": "00001",
  "password_type": "U",
  "old_password": "******",
  "new_password": "******",
  "currency_id": "",
  "request_id": 42
}
```

### PasswordUpdateRsp

| 字段 | 类型 | 说明 |
|------|------|------|
| `account_id` | string | 目标交易账户 ID（柜台真实投资者代码） |
| `password_type` | string | 原样回传：`"U"`=登录密码，`"A"`=资金密码 |
| `error_id` | int | 0=成功；非 0 为 CTP 错误码（td 本地失败固定为 1） |
| `error_msg` | string | 错误描述（UTF-8；成功为空串；失败时优先展示） |
| `time` | int | CTP 无时间字段，恒 0 |
| `request_id` | int | 原样回填请求的 `request_id`（正整数）；无法关联时为 0（不清前端 pending） |

```json
{
  "account_id": "00001",
  "password_type": "U",
  "error_id": 0,
  "error_msg": "",
  "time": 0,
  "request_id": 42
}
```

**单次定音语义**：改密没有异步 RTN，本 RSP 是改密结果的单次答复——`error_id=0` 表示成功、非 0 表示失败（CTP 错误或 td 本地失败），成功与失败都由本帧表达。本 RSP 不含任何密码字段，也不得回显错误请求中的密码值。

---

## DZ_FRAME_TD_TRANSFER_REQ

**语义**：发起出入金请求
**数据流**：形态 1（总则 §4.2）——dzweb → td（payload `account_id` 路由）；前端入口与 dzweb 发送均**未接线**
**Payload**：JSON（TransferReq）
**时序与触发**：用户发起 → td 调用 CTP 请求；响应分两段：`TRANSFER_RSP` 即时返回受理/拒绝结果，`TRANSFER_RTN` 在银行异步结果到达后返回（可能缺失）

---

## DZ_FRAME_TD_TRANSFER_RSP / DZ_FRAME_TD_TRANSFER_RTN

**语义**：出入金即时响应（RSP）/ 银行权威结果（RTN）
**数据流**：形态 4（总则 §4.2）——td → dzweb；消费、镜像 domain、WS 消息均**未接线**
**Payload**：JSON（TransferRsp）
**时序与触发**：
- RSP：td 收到 CTP `OnRsp` 时写，每个被受理的 REQ 必回一条；仅表示"已受理"，不代表银行处理成功
- RTN：td 收到 CTP `OnRtn` 时写，携带银行权威结果；同一笔请求可能缺失
- 最终状态以 RTN 的 `error_id`/`transfer_status` 为准；前端 pending 清除与 RTN 修正语义在接线时按此实现

---

## DZ_FRAME_TD_PASSWORD_UPDATE_REQ

**语义**：修改登录密码（`password_type="U"`）或资金密码（`password_type="A"`）
**数据流**：形态 1（总则 §4.2）——dzweb → td（payload `account_id` 路由）；dzweb 生产者为 `POST /api/td/accounts/{account_id}/password`（rest §2.9.18）；前端入口 = 交易账户行「更多」菜单 →「修改密码」弹窗
**Payload**：JSON（PasswordUpdateReq）
**时序与触发**：用户发起 → dzweb 分配正整数 `request_id` 并写本帧（响应只表示已写入事件通道）→ td 校验后调用 CTP 请求（`ReqUserPasswordUpdate` / `ReqTradingAccountPasswordUpdate`，资金密码带 `CurrencyID`）；td 在账户级短时在途表维护平台 `request_id` 与 CTP `nRequestID`/请求字段的映射，收到终态 `OnRsp`（或命中在途改密请求的 `OnRspError`）后清理。非法请求（解析失败、字段非法、`request_id` 非正整数）或不属于本网关配置的账户：只记日志丢弃，不写 RSP、不通知；已配置账户但无会话、会话未 Ready 或 CTP 同步发送失败：写失败 RSP（`error_id=1` + 可读 `error_msg`）并发失败通知。

---

## DZ_FRAME_TD_PASSWORD_UPDATE_RSP

**语义**：修改密码响应（改密结果的单次定音，无异步 RTN）
**数据流**：形态 4（总则 §4.2）——td → dzweb → 前端；dzweb 不做镜像、不进 snapshot、不进 `td_recent`，原样转发 WS `td_password_update_rsp`（webui-ws §2.2）
**Payload**：JSON（PasswordUpdateRsp）
**时序与触发**：
- td 收到 CTP `OnRspUserPasswordUpdate` / `OnRspTradingAccountPasswordUpdate`（或命中在途改密请求的 `OnRspError`）时写一条；`nRequestID` 命中在途表时回填平台 `request_id`。未命中在途表（迟到/重复/非本会话）：只记 WARN 丢弃，不写 RSP、不通知、不改会话或配置。
- 失败：CTP `ErrorID` 非 0 时 `error_id` 取该码、`error_msg` 为 UTF-8 错误信息；td 本地失败（无会话/未就绪/同步发送失败）`error_id=1`、`error_msg` 为可读原因。成功：`error_id=0`、`error_msg=""`。
- **U 成功**：td 立即更新当前会话内存中的登录密码（后续重登/断线重连的 `ReqUserLogin` 使用新密码），并把新密码写回账户配置 `ext.password` 后原子落盘（契约 td-config §2.5）；**当前会话保持在线、不主动断开**；该内部回写不广播 `RTN_TD_CONFIG`。落盘失败时保留会话与进程内新密码、磁盘配置保持旧值，另发一条 `NOTIFY_UI` 错误通知提示本地配置未同步；改密结果不因落盘失败改判为失败。
- **A 成功**：不改账户配置、不改登录凭据、不影响当前登录会话、不写文件。
- **每次结果通知**：每次改密结果（成功/失败，含本地失败 RSP）由 td 发一条 `NOTIFY_UI`，带 `account_id`、`popup=false`（只进消息中心；不新增 toast 白名单，契约 notify-ui）；正文含账户展示名、结果与可读原因（`error_msg` 优先，缺失时用带错误码的中文兜底），**不含任何密码**。
- **已知边界（ADR 0086 决策 5）**：改密成功响应尚未到达前柜台就断开时，本进程仍不知新密码，重连会用旧密码并可能停在既有登录失败态；不做猜测性写入，由人工按失败提示处理。

**镜像与前端义务**：无镜像域；前端仅按 `request_id` 关联当前改密请求——`request_id=0` 或未匹配到当前请求的结果不修改弹窗 pending/终态；重复/迟到结果幂等，不重复更新终态；`notify_ui` 永不作为 pending 清除信号；10 秒未收到结果只显示「结果未确认」且不自动重试（webui-ws §5 第 21 条）。密码类字段永不出现在 WS 消息、通知、日志、REST 响应与本地存储。

---

## 校验

- `null` 出现在任何位置均非法；未知字段忽略（总则 §8）
- 解码行为提示：`NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT` 对缺失字段回退默认值、对整体 payload 为 `null` 解码为全默认结构（不抛错）；接线时的 handler 必须按本节显式校验（`account_id` 非空、`password_type` 取值等），不得依赖解码错误
- TransferReq：`account_id`/`trade_code`/`trade_amount` 必填；`trade_code` 取值为 `"202001"`/`"202002"`/`"204002"`
- PasswordUpdateReq：`account_id`/`password_type`/`old_password`/`new_password`/`request_id` 必填；`password_type` ∈ {`"U"`, `"A"`}；`request_id` 为 JSON 整数且 1..INT32_MAX；`account_id` 非空且 ≤ 12 字节；`old_password`/`new_password` 非空且各 ≤ 40 字节；`currency_id` 在 `"A"` 时必填、string、非空且 ≤ 3 字节，在 `"U"` 时忽略（不校验）；超长字段一律拒绝，不静默截断
- td 的帧处理校验：解析失败/字段非法/`request_id` 非正整数或账户不在本进程配置 → 只记日志丢弃，不写帧、不通知；已配置但无会话/未就绪/CTP 同步发送失败 → 写失败 RSP（`error_id=1`、可读 `error_msg`）并发失败通知；不等待、不自动重试
- 本组帧非设置类可回滚请求，不适用总则 §8 四件套；失败经对应 RSP/RTN 的 `error_id`/`error_msg` 传达

## 安全约束

- `bank_password`/`future_password`/`old_password`/`new_password` 在事件通道 SHM 内明文传输（与本地 IPC 现状一致）；各进程禁止将 payload 原文落日志，禁止 WS/REST 回显
- RSP/RTN 不含任何密码字段；错误响应体与 `NOTIFY_UI` 通知正文不得回显密码；td 只在内存中保留改密过程中的新密码用于成功后写回配置，日志只记 `account_id`/`password_type`/`request_id`/`error_id` 等非敏感字段；前端密码输入框不回显、不写 localStorage/日志
