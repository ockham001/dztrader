# 帧契约：出入金与改密

本文件覆盖 `dztrader::FRAME_TD_TRANSFER_REQ`、`dztrader::FRAME_TD_TRANSFER_RSP`、`dztrader::FRAME_TD_TRANSFER_RTN`、`dztrader::FRAME_TD_PASSWORD_UPDATE_REQ`、`dztrader::FRAME_TD_PASSWORD_UPDATE_RSP`、`dztrader::FRAME_TD_BANK_BALANCE_REQ`、`dztrader::FRAME_TD_BANK_BALANCE_RSP` 七个帧。总则见《帧契约：通用规则》。

七帧均使用 `dztrader::ExtFrameHeader` 扩展头（**无 `instance_id`**），事件通道广播；接收方按 payload `account_id` 过滤（账户 ID = 柜台真实投资者代码，全局唯一，总则 §5）。发送方身份/目标不在帧头承载。

类型层真相源：`libs/platform/include/dztrader/platform/td_account_ops.h`。

**策略侧**：七帧均非策略可见，策略 SDK 在 `dz_next_event` 直接丢弃（《帧契约：策略》拦截清单）。

**实现状态**：

- **改密两帧已接线**（#931）：`PASSWORD_UPDATE_REQ` 由 dzweb `POST /api/td/accounts/{account_id}/password` 写入（rest §2.9.18），td 消费并调用 CTP `ReqUserPasswordUpdate` / `ReqTradingAccountPasswordUpdate`；`PASSWORD_UPDATE_RSP` 由 td 写出、dzweb 转发 WS `td_password_update_rsp`（webui-ws §2.2）。登录密码成功同步配置的语义见契约 td-config §2.5；密码永不出现在 WS/通知/日志/REST 响应。
- **出入金三帧已接线**（#932）：`TRANSFER_REQ` 由 dzweb `POST /api/td/accounts/{account_id}/transfer` 写入（rest §2.9.19），td 消费并调用 CTP `ReqFromBankToFutureByFuture` / `ReqFromFutureToBankByFuture`；两方向 `OnRsp*`/`OnRtn*`/`OnErrRtn*` 全部接线；RSP 仅作即时失败/拒绝通道、RTN 为银行最终结果；结果均带 `request_id`；`TRANSFER_RSP`/`TRANSFER_RTN` 由 dzweb 转发 WS `td_transfer_rsp` / `td_transfer_rtn`（webui-ws §2.2）。转账流水落库 / 运行期查询与历史视图已由 #933 / #935 交付（契约 td-data-sync §4.2、rest §2.9.20）；银行发起 / 冲正回调事件（10 回调）已由 #936 交付（见「银行发起与冲正回调（#936 / ADR 0088 决策 4）」）。
- **银行余额查询两帧已接线**（#934）：`BANK_BALANCE_REQ` 由 dzweb `POST /api/td/accounts/{account_id}/bank-balance` 写入（rest §2.9.21），td 消费并调用 CTP `ReqQueryBankAccountMoneyByFuture`（属 `ReqQuery*`，不进入 `ReqQry*` 查询通道 / QueryLane、不占资金刷新槽位）；接通 `OnRspQueryBankAccountMoneyByFuture` / `OnRtnQueryBankBalanceByFuture` / `OnErrRtnQueryBankBalanceByFuture`（+ 命中在途的 `OnRspError`）；单次定音（成功来自 OnRtn 的银行可用/可取金额）；`BANK_BALANCE_RSP` 由 td 写出、dzweb 转发 WS `td_bank_balance_rsp`（webui-ws §2.2）。结果不落库、不进消息中心、不触发资金刷新；前端入口在出入金弹窗入金/出金表单内；密码不出现在 WS/通知/日志/REST 响应。

---

## 数据结构

### TransferReq

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| `account_id` | string | 是 | 目标交易账户 ID（柜台真实投资者代码）；非空且 ≤ 12 字节（CTP `InvestorIDType[13]`） |
| `trade_code` | string | 是 | CTP 交易代码：只允许 `"202001"`=入金（银行→期货）、`"202002"`=出金（期货→银行）；`"204002"` 已删除 |
| `bank_id` | string | 是 | 银行代码；非空且 ≤ 3 字节（CTP `BankIDType[4]`） |
| `bank_account` | string | 是 | 银行账号；非空且 ≤ 40 字节（CTP `BankAccountType[41]`） |
| `bank_password` | string | 是 | 银行密码（敏感，见"安全约束"）；非空且 ≤ 40 字节（CTP `PasswordType[41]`） |
| `future_password` | string | 是 | 期货资金密码（敏感，见"安全约束"）；非空且 ≤ 40 字节（CTP `PasswordType[41]`） |
| `currency_id` | string | 否 | 币种；可缺省，缺省/空串按 `"CNY"`；非空时 ≤ 3 字节（CTP `CurrencyIDType[4]`） |
| `trade_amount` | number | 是 | 金额；有限 number 且 > 0 |
| `cust_type` | int | 否 | 0=个人（缺省），1=机构；其它值非法 |
| `request_id` | int | 是 | 请求追踪 ID（正整数 1..INT32_MAX）；RSP/RTN 原样回填 |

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

`TRANSFER_RSP`（即时失败/拒绝通道）与 `TRANSFER_RTN`（银行权威最终结果）共用本 schema；语义见下节。

| 字段 | 类型 | 说明 |
|------|------|------|
| `account_id` | string | 目标交易账户 ID（柜台真实投资者代码） |
| `request_id` | int | 原样回填请求的平台追踪 ID（正整数）；`RequestID` 回显 > 0 时直接回填，回显为 0/缺失且无法唯一关联时为 0（不误清前端 pending） |
| `trade_code` | string | 原样回传请求的交易代码 |
| `error_id` | int | 0=成功；非 0 为 CTP 错误码（td 本地失败固定为 1） |
| `error_msg` | string | 错误描述（UTF-8；成功为空串；写帧前对 CTP `ErrorMsg` 中出现的本次密码脱敏为 `******`） |
| `trade_amount` | number | 金额 |
| `transfer_status` | string | CTP `TransferStatus` 原始单字符，值语义以 CTP 官方文档为准（`"1"`=CTP `THOST_FTDC_TRFS_Repealed` 被冲正）；空串=CTP 未返回（`'\0'`） |
| `time` | int | 距午夜秒数；RTN 取 CTP `TradeTime`，-1=缺失/非法、0=午夜；RSP/本地失败无 CTP 时间字段，恒 -1 |

```json
{
  "account_id": "00001",
  "request_id": 42,
  "trade_code": "202001",
  "error_id": 0,
  "error_msg": "",
  "trade_amount": 10000.0,
  "transfer_status": "0",
  "time": 34200
}
```

### TransferRsp / TransferRtn 语义

- **RSP 是即时失败/拒绝通道**：只有失败才写——CTP `OnRspFromBankToFutureByFuture` / `OnRspFromFutureToBankByFuture` 的 `ErrorID != 0`、`OnErrRtnBankToFutureByFuture` / `OnErrRtnFutureToBankByFuture`、命中在途的 `OnRspError`、td 本地失败/拒绝（已配置账户但无会话 / 会话未 Ready / CTP `Req*` 同步返回非 0：`error_id=1` + 可读中文 `error_msg`）。CTP `OnRsp*` 的 `ErrorID == 0` 或响应缺失**不写 RSP**，继续等 RTN；成功结果只由 RTN 表达。
- **RTN 是银行权威最终结果**：`OnRtnFromBankToFutureByFuture` / `OnRtnFromFutureToBankByFuture` 写 RTN；`error_id != 0` 或 `transfer_status == "1"`（CTP `THOST_FTDC_TRFS_Repealed`，被冲正）为失败/被冲正，其余 `error_id == 0` 视为成功。
- **`request_id` 关联**：dzweb 为每笔请求分配唯一正整数 `request_id` 并写入 REQ；td 在账户级短时在途表维护平台 `request_id` 与 CTP `nRequestID`/请求字段（交易代码、金额、银行代码/账号、币种、客户类型）的映射，构造请求时把平台 `request_id` 写入 CTP `CThostFtdcReqTransferField.RequestID` 回显字段。`OnRsp*`/`OnRspError` 按 CTP `nRequestID` 查表回填；`OnRtn*`/`OnErrRtn*` 无 `nRequestID`：`RequestID` 回显值 > 0 时**直接作为 `request_id`**（在途表有唯一条目则一并清理；无在途项时按迟到结果处理，仍走重复终态去重、不影响任何 pending）；只有回显为 0/缺失时才按账户 + 业务键（`trade_code`/`trade_amount`/`bank_id`/`bank_account`/`currency_id`/`cust_type`）唯一匹配；仍无法唯一关联时仍写结果帧但 `request_id=0`、照常发通知、且不清任何在途/前端 pending。在途项在终态结果（RSP 失败 / RTN / `OnErrRtn` 命中）后清理；断线/重连按会话生命周期清理。
- **错误信息脱敏**：CTP `ErrorMsg` 可能回显本次请求的 `bank_password`/`future_password`。td 在写 RSP/RTN 与发 `NOTIFY_UI` 前，把 `ErrorMsg` 中出现的本次两份密码原文子串替换为 `******`；`OnRsp*`/`OnRtn*`/`OnErrRtn*`/`OnRspError` 均覆盖；消费的密码只用于脱敏、不落日志；脱敏后的 `error_msg`（含 `******`）仍优先于空错误码兜底（非空即用，空时才用 `错误码 N`）。
- **幂等**：同一终态结果重复到达（重复 `OnRtn`/`OnErrRtn`/`OnRsp`）td 只记日志丢弃，不重复写帧、不重复通知；迟到且能匹配 `request_id` 的 RTN 仍写帧，前端按 `request_id` 幂等（已在终态不重复改状态；30 秒未确认后迟到的匹配结果仍可更新当前弹窗终态）。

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

### BankBalanceReq

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| `request_id` | int | 是 | 请求追踪 ID（正整数 1..INT32_MAX）；RSP 原样回填 |
| `account_id` | string | 是 | 目标交易账户 ID（柜台真实投资者代码）；非空且 ≤ 12 字节（CTP `InvestorIDType[13]`） |
| `bank_id` | string | 是 | 银行代码；非空且 ≤ 3 字节（CTP `BankIDType[4]`） |
| `bank_account` | string | 是 | 银行账号；非空且 ≤ 40 字节（CTP `BankAccountType[41]`） |
| `bank_password` | string | 是 | 银行密码（敏感，见"安全约束"）；非空且 ≤ 40 字节（CTP `PasswordType[41]`） |
| `future_password` | string | 是 | 期货资金密码（敏感，见"安全约束"）；非空且 ≤ 40 字节（CTP `PasswordType[41]`） |
| `currency_id` | string | 否 | 币种；可缺省，缺省/空串按 `"CNY"`；非空时 ≤ 3 字节（CTP `CurrencyIDType[4]`） |
| `cust_type` | int | 否 | 0=个人（缺省），1=机构；其它值非法 |

```json
{
  "request_id": 42,
  "account_id": "00001",
  "bank_id": "1",
  "bank_account": "6222020200112233",
  "bank_password": "******",
  "future_password": "******",
  "currency_id": "CNY",
  "cust_type": 0
}
```

### BankBalanceRsp

| 字段 | 类型 | 说明 |
|------|------|------|
| `request_id` | int | 原样回填请求的平台追踪 ID（正整数）；`RequestID` 回显 > 0 时直接回填，回显为 0/缺失且无法唯一关联时为 0（不误清前端 pending） |
| `account_id` | string | 目标交易账户 ID（柜台真实投资者代码） |
| `bank_id` | string | 银行代码（回显：优先在途项登记值，其次 CTP 回调结构体字段；无法关联时取 CTP 回调字段） |
| `bank_account` | string | 银行账号（回显规则同上） |
| `currency_id` | string | 币种（回显规则同上） |
| `bank_use_amount` | number\|null | 银行可用金额；成功时来自 `OnRtnQueryBankBalanceByFuture` 的 `BankUseAmount`，失败 / CTP 未给出时为 null |
| `bank_fetch_amount` | number\|null | 银行可取金额；成功时来自 `OnRtnQueryBankBalanceByFuture` 的 `BankFetchAmount`，失败 / CTP 未给出时为 null |
| `error_id` | int | 0=成功；非 0 为 CTP 错误码（td 本地失败固定为 1） |
| `error_msg` | string | 错误描述（UTF-8；成功为空串；写帧前对 CTP `ErrorMsg` 中出现的本次密码脱敏为 `******`） |
| `time` | int | 查询时间，距午夜秒数：取自 OnRtn `TradeTime` 的 `parse_ctp_time`（-1=缺失/非法，0=午夜；OnRtn 的 `error_id != 0` 同样保留该解析值）；OnRsp 错误 / OnErrRtn / 本地失败无 CTP 时间字段，恒 -1 |

```json
{
  "request_id": 42,
  "account_id": "00001",
  "bank_id": "1",
  "bank_account": "6222020200112233",
  "currency_id": "CNY",
  "bank_use_amount": 12345.67,
  "bank_fetch_amount": 12000.0,
  "error_id": 0,
  "error_msg": "",
  "time": 34200
}
```

**单次定音语义**：银行余额查询没有异步 RTN，本 RSP 是查询结果的单次答复——同一请求只写一次，成功与失败都由本帧表达。成功：`error_id=0`，两金额为数值（来自 `OnRtnQueryBankBalanceByFuture` 的 `BankUseAmount` / `BankFetchAmount`），`time` 取 OnRtn `TradeTime` 的 `parse_ctp_time`（-1=缺失/非法，0=午夜）；失败：`error_id != 0`（CTP 错误码；td 本地失败固定 1），两金额 null；OnRtn 的失败结果保留 `time = parse_ctp_time(TradeTime)`，来自 OnRsp 错误 / OnErrRtn / 本地失败的结果 `time=-1`。`OnRspQueryBankAccountMoneyByFuture` 仅 `ErrorID != 0` 才定音，`ErrorID == 0`（或 `pRspInfo` 缺失）继续等 OnRtn、不写帧。

**`request_id` 关联与兜底**：`OnRtnQueryBankBalanceByFuture` / `OnErrRtnQueryBankBalanceByFuture` 无 `nRequestID`，按回显 `RequestID > 0` 直接作为 `request_id`（在途表若有唯一条目则一并清理；无在途项时按迟到结果处理，仍至多写一次帧、不影响任何 pending）；回显为 0/缺失时按业务键 `bank_id` / `bank_account` / `currency_id` / `cust_type` 在在途表中唯一匹配 → 用命中项平台号并清理；仍无法唯一匹配时仍写帧但 `request_id=0`。`OnRspQueryBankAccountMoneyByFuture` / 命中在途的 `OnRspError` 按 CTP `nRequestID` 查在途表回填平台 `request_id`；未命中（迟到/重复/非本会话）只记 WARN 丢弃、不写帧。

**去重**：同一请求只写一次。已结算 `request_id`（> 0）记有界集合（64 条）；再次解析出同一 `request_id`（重复 OnRtn / OnErrRtn / OnRsp / 迟到重复）→ 记日志丢弃，不写第二帧、不重复通知。`request_id=0` 时用内容键（`bank_id` / `bank_account` / `error_id` / 金额位模式 / `time`）去重。

**脱敏**：写 RSP 前把 CTP `ErrorMsg` 中出现的本次 `bank_password` / `future_password` 原文替换为 `******`；消费的密码只用于脱敏、不落日志（在途项存两密码仅用于脱敏）。本 RSP 不含任何密码字段，也不回显请求密码。

---

## dztrader::FRAME_TD_TRANSFER_REQ

**语义**：发起出入金请求
**数据流**：形态 1（总则 §4.2）——dzweb → td（payload `account_id` 路由）；dzweb 生产者为 `POST /api/td/accounts/{account_id}/transfer`（rest §2.9.19）；前端入口 = 交易账户行「更多」菜单 →「出入金」弹窗
**Payload**：JSON（TransferReq）
**时序与触发**：用户发起 → dzweb 校验、分配正整数 `request_id` 并写本帧（响应只表示已写入事件通道）→ td 校验后立即调用对应的 CTP 请求（`trade_code="202001"` → `ReqFromBankToFutureByFuture`，`"202002"` → `ReqFromFutureToBankByFuture`；非法请求/非本网关账户只记日志丢弃，不写帧、不通知；已配置账户但无会话/未 Ready/同步发送失败写失败 RSP + 失败通知）。`TRANSFER_RSP` 是即时失败/拒绝通道（成功不写），`TRANSFER_RTN` 在银行异步结果到达后写（可能缺失）。

---

## dztrader::FRAME_TD_TRANSFER_RSP / dztrader::FRAME_TD_TRANSFER_RTN

**语义**：出入金即时失败/拒绝（RSP）/ 银行权威最终结果（RTN）
**数据流**：形态 4（总则 §4.2）——td → dzweb → 前端；dzweb 原样转发 WS `td_transfer_rsp` / `td_transfer_rtn`（webui-ws §2.2），帧转发、非镜像域、不进 snapshot/`td_recent`、不触发 `data_changed`、不按在线账户过滤
**Payload**：JSON（TransferRsp）
**时序与触发**：
- RSP：仅失败时写（`OnRsp*` 的 `ErrorID != 0`、`OnErrRtn*`、命中在途的 `OnRspError`、td 本地失败/拒绝）；CTP `OnRsp*` 成功或缺失不写 RSP，继续等 RTN；RSP 无 CTP 时间字段，`time` 恒 -1（本地失败 RSP 同样 `time=-1`）。
- RTN：`OnRtn*` 到达时写，携带银行权威最终结果（`time` 取 `parse_ctp_time(TradeTime)`，-1=缺失/非法、0=午夜）；`error_id != 0` 或 `transfer_status == "1"` 为失败/被冲正，其余 `error_id == 0` 视为成功。
- **在途与幂等**：按「TransferRsp / TransferRtn 语义」的 `request_id` 关联顺序回填；在途项在终态结果（RSP 失败 / RTN / `OnErrRtn` 命中）后清理，断线/重连按会话生命周期清理；重复终态结果 td 只记日志丢弃，不重复写帧、不重复通知；迟到且能匹配 `request_id` 的 RTN 仍写帧。
- **每次最终结果通知**：每次最终结果（RSP 拒绝、RTN 成功/失败/被冲正、td 本地失败）由 td 发一条 `NOTIFY_UI`（带 `account_id`、`popup=false`，仅进消息中心；不新增 toast 白名单，契约 notify-ui）；正文含账户展示名、方向（入金/出金）、金额、结果与可读原因（`error_msg` 优先，空时用 `错误码 N` 中文兜底），不含任何密码。
- **置脏资金刷新**：出入金响应 / RTN / `OnErrRtn*` 置脏资金刷新（ADR 0055 保留），两方向均触发。
- **镜像与前端义务**：无镜像域；前端按 `account_id + request_id` 关联当前弹窗请求——`request_id=0` 或未匹配到当前在途请求的结果不修改弹窗 pending/终态；重复/迟到结果幂等，已在终态不重复改状态；30 秒未收到 RTN 只显示「结果未确认，请到转账流水/资金面板核对」、不自动重试、不自动关闭；30 秒未确认后迟到的匹配结果（RTN 或 RSP 失败）仍可更新当前弹窗终态一次；`notify_ui` 永不作为 pending 清除信号；密码不入本地存储/日志/通知/WS/REST（webui-ws §5 第 22 条）。

---

## dztrader::FRAME_TD_PASSWORD_UPDATE_REQ

**语义**：修改登录密码（`password_type="U"`）或资金密码（`password_type="A"`）
**数据流**：形态 1（总则 §4.2）——dzweb → td（payload `account_id` 路由）；dzweb 生产者为 `POST /api/td/accounts/{account_id}/password`（rest §2.9.18）；前端入口 = 交易账户行「更多」菜单 →「修改密码」弹窗
**Payload**：JSON（PasswordUpdateReq）
**时序与触发**：用户发起 → dzweb 分配正整数 `request_id` 并写本帧（响应只表示已写入事件通道）→ td 校验后调用 CTP 请求（`ReqUserPasswordUpdate` / `ReqTradingAccountPasswordUpdate`，资金密码带 `CurrencyID`）；td 在账户级短时在途表维护平台 `request_id` 与 CTP `nRequestID`/请求字段的映射，收到终态 `OnRsp`（或命中在途改密请求的 `OnRspError`）后清理。非法请求（解析失败、字段非法、`request_id` 非正整数）或不属于本网关配置的账户：只记日志丢弃，不写 RSP、不通知；已配置账户但无会话、会话未 Ready 或 CTP 同步发送失败：写失败 RSP（`error_id=1` + 可读 `error_msg`）并发失败通知。

---

## dztrader::FRAME_TD_PASSWORD_UPDATE_RSP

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

## dztrader::FRAME_TD_BANK_BALANCE_REQ

**语义**：查询银行账户余额（银行可用 / 可取金额）
**数据流**：形态 1（总则 §4.2）——dzweb → td（payload `account_id` 路由）；dzweb 生产者为 `POST /api/td/accounts/{account_id}/bank-balance`（rest §2.9.21）；前端入口 = 出入金弹窗入金/出金表单内「查询银行余额」按钮
**Payload**：JSON（BankBalanceReq）
**时序与触发**：用户发起 → dzweb 校验、分配正整数 `request_id` 并写本帧（响应只表示已写入事件通道）→ td 校验后调用 CTP `ReqQueryBankAccountMoneyByFuture`（`CThostFtdcReqQueryAccountField`，属 `ReqQuery*`：**不进入** `ReqQry*` 查询通道 / QueryLane、不占资金刷新槽位，`td_query_lane` 不改；在账户级短时在途表登记平台 `request_id` 与 CTP `nRequestID`，并把平台 `request_id` 写入 `CThostFtdcReqQueryAccountField.RequestID` 供 `OnRtn*`/`OnErrRtn*` 回显）。**每账户同时在途至多一笔**；td 侧 10 秒超时清理在途并取消定时器、**超时不写帧**、记 WARN，之后可再次查询；断线/重连/会话 generation 变化同样清理在途。非法请求（解析失败、字段非法、`request_id` 非正整数）或账户不在本进程配置：只记日志丢弃，不写帧、不通知；已配置账户但无会话 / 会话未 Ready / 本账户已有在途余额查询 / CTP 同步发送返回非 0：写失败 RSP（`error_id=1` + 可读中文 `error_msg`，`time=-1`，两金额 null，回填 `request_id` 与银行字段），**不发通知**。

---

## dztrader::FRAME_TD_BANK_BALANCE_RSP

**语义**：银行余额查询结果（单次定音，无异步 RTN）
**数据流**：形态 4（总则 §4.2）——td → dzweb → 前端；dzweb 原样转发 WS `td_bank_balance_rsp`（webui-ws §2.2），帧转发、非镜像域、不进 snapshot/`td_recent`、不触发 `data_changed`、不按在线账户过滤
**Payload**：JSON（BankBalanceRsp）
**时序与触发**：
- **成功**：`OnRtnQueryBankBalanceByFuture` 到达时写一条（`error_id = pNotify->ErrorID`；`error_id == 0` 时两金额取 `BankUseAmount` / `BankFetchAmount`，`time = parse_ctp_time(TradeTime)`；`error_id != 0` 时金额 null、`error_msg` 取 `ErrorMsg`）。`OnRspQueryBankAccountMoneyByFuture` 只有 `ErrorID != 0` 才定音写失败 RSP；`ErrorID == 0`（或 `pRspInfo` 缺失）**不定音、不写帧、保留在途**，继续等 OnRtn。
- **失败**：`OnRspQueryBankAccountMoneyByFuture` 的 `ErrorID != 0`、`OnErrRtnQueryBankBalanceByFuture`、命中在途余额请求的 `OnRspError`、td 本地失败/拒绝（无会话 / 未 Ready / 已有在途 / CTP `ReqQueryBankAccountMoneyByFuture` 同步返回非 0：`error_id=1` + 可读中文 `error_msg`）；失败时两金额 null、`error_msg` 写帧前对本次两密码脱敏；OnRtn 的失败结果保留 `time = parse_ctp_time(TradeTime)`，OnRsp 错误 / OnErrRtn / 本地失败 `time=-1`。所有回调判空指针（`pReqQueryAccount` / `pNotifyQueryAccount` / `pRspInfo` 为空不崩、按可判定信息处理）。
- **在途与幂等**：每账户同时在途至多一笔；`request_id` 关联顺序（回显 `RequestID > 0` → 业务键 `bank_id`/`bank_account`/`currency_id`/`cust_type` 唯一匹配 → `request_id=0` 兜底）与去重见「BankBalanceRsp」单次定音语义；`OnRspError` 命中在途写失败 RSP 并清理在途；`OnRsp*`/`OnErrRtn*`/`OnRtn*` 命中在途后清理在途项，断线/重连按会话生命周期清理；迟到/重复（未命中在途或已结算 `request_id`）只记日志丢弃，不写第二帧。
- **不落库、不刷新、不通知**：结果不落库（不写 `trade.db` / `platform.db`、不进资金表）、不进消息中心、不触发资金刷新（不置脏资金刷新 / 转账流水查询）、不发 `NOTIFY_UI`。
- **镜像与前端义务**：无镜像域；前端按 `account_id + request_id` 关联当前查询——`request_id=0` 或未匹配到当前请求的结果不修改当前状态；重复/迟到结果幂等，已终态不再改；10 秒未收到结果只显示「结果未确认」且不自动重试（webui-ws §5 第 23 条）；密码不入本地存储/日志/通知/WS/REST。

---

## 校验

- `null` 出现在任何位置均非法；未知字段忽略（总则 §8）
- 解码行为提示：`NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT` 对缺失字段回退默认值、对整体 payload 为 `null` 解码为全默认结构（不抛错）；接线时的 handler 必须按本节显式校验（`account_id` 非空、`password_type` 取值等），不得依赖解码错误
- TransferReq：`account_id` 必填、非空且 ≤ 12 字节（CTP `InvestorIDType[13]`）；`trade_code` 必填、只允许 `"202001"`（入金/银行→期货）与 `"202002"`（出金/期货→银行），`"204002"` 已删除；`bank_id` 必填、非空且 ≤ 3 字节（`BankIDType[4]`）；`bank_account` 必填、非空且 ≤ 40 字节（`BankAccountType[41]`）；`bank_password`/`future_password` 必填、非空且各 ≤ 40 字节（`PasswordType[41]`）；`currency_id` 可缺省，缺省/空串按 `"CNY"`，非空时 ≤ 3 字节（`CurrencyIDType[4]`）；`trade_amount` 必填、有限 number 且 > 0；`cust_type` 可选，取 0/1（缺省 0）；`request_id` 必填、JSON 整数且 1..INT32_MAX；超长/非法字段一律拒绝，不静默截断
- PasswordUpdateReq：`account_id`/`password_type`/`old_password`/`new_password`/`request_id` 必填；`password_type` ∈ {`"U"`, `"A"`}；`request_id` 为 JSON 整数且 1..INT32_MAX；`account_id` 非空且 ≤ 12 字节；`old_password`/`new_password` 非空且各 ≤ 40 字节；`currency_id` 在 `"A"` 时必填、string、非空且 ≤ 3 字节，在 `"U"` 时忽略（不校验）；超长字段一律拒绝，不静默截断
- BankBalanceReq：`request_id` 必填、JSON 整数且 1..INT32_MAX；`account_id` 必填、非空且 ≤ 12 字节；`bank_id` 必填、非空且 ≤ 3 字节；`bank_account` 必填、非空且 ≤ 40 字节；`bank_password`/`future_password` 必填、非空且各 ≤ 40 字节；`currency_id` 可缺省，缺省/空串按 `"CNY"`，非空时 ≤ 3 字节；`cust_type` 可选，JSON 整数且 ∈ {0, 1}（缺省 0）；超长/非法字段一律拒绝，不静默截断
- td 的帧处理校验：解析失败/字段非法/`request_id` 非正整数或账户不在本进程配置 → 只记日志丢弃，不写帧、不通知；已配置但无会话/未就绪/CTP 同步发送失败 → 写失败 RSP（`error_id=1`、可读 `error_msg`）并发失败通知；**银行余额查询例外**：无会话/未就绪/已有在途查询/CTP 同步发送失败同样写 `error_id=1` 失败 RSP（可读中文 `error_msg`），但**不发通知**（银行余额查询结果不进消息中心）；`trade_code` 仅 `202001`/`202002`（`204002` 已删除）；不等待、不自动重试
- 本组帧非设置类可回滚请求，不适用总则 §8 四件套；失败经对应 RSP/RTN 的 `error_id`/`error_msg` 传达

## 安全约束

- `bank_password`/`future_password`/`old_password`/`new_password` 在事件通道 SHM 内明文传输（与本地 IPC 现状一致）；各进程禁止将 payload 原文落日志，禁止 WS/REST 回显；td 日志只记 `account_id`/`trade_code`/`request_id`/`amount`/`error_id`/`ret` 等非敏感字段，禁止打印整 payload。银行余额查询的两密码同样禁止落日志/WS/REST/通知/存储（前端只存非敏感银行字段）；td 写 RSP 前把 CTP `ErrorMsg` 中出现的本次两密码脱敏为 `******`；`BankBalanceRsp` 无任何密码字段
- RSP/RTN 不含任何密码字段；错误响应体与 `NOTIFY_UI` 通知正文不得回显密码：td 在写 RSP/RTN/通知前把 CTP `ErrorMsg` 中出现的本次 `bank_password`/`future_password` 脱敏为 `******`（消费的密码只用于脱敏、不落日志；`OnRsp*`/`OnRtn*`/`OnErrRtn*`/`OnRspError` 均覆盖）；td 只在内存中保留改密过程中的新密码用于成功后写回配置，日志只记 `account_id`/`password_type`/`request_id`/`error_id` 等非敏感字段；前端密码输入框不回显、不写 localStorage/日志

---

## 银行发起与冲正回调（#936 / ADR 0088 决策 4）

> **实现状态**：已由 #936 交付。10 个无本地请求的 CTP 回调作为外部资金变化事件源全量接入；不新增帧，不改本契约既有七帧语义。

- **接入清单（`TdEventType` 131–140 追加编号；SPI 接线 → 事件队列 → td 会话收口）**：
  - 2 个银行发起转账：`OnRtnFromBankToFutureByBank`（131）、`OnRtnFromFutureToBankByBank`（132）；
  - 6 个冲正结果：`OnRtnRepealFromBankToFutureByBank`（133）、`OnRtnRepealFromFutureToBankByBank`（134）、`OnRtnRepealFromBankToFutureByFuture`（135）、`OnRtnRepealFromFutureToBankByFuture`（136）、`OnRtnRepealFromBankToFutureByFutureManual`（137）、`OnRtnRepealFromFutureToBankByFutureManual`（138）；
  - 2 个手工冲正错误：`OnErrRtnRepealBankToFutureByFutureManual`（139）、`OnErrRtnRepealFutureToBankByFutureManual`（140）。
  - 事件字段：银行发起两方向带 `CThostFtdcRspTransferField`，6 个冲正结果带 `CThostFtdcRspRepealField`，2 个手工冲正错误带可空 `CThostFtdcReqRepealField` 与可空 `CThostFtdcRspInfoField`，均带 `account_id`。
- **空指针安全**：8 个 `OnRtn*` 回调（银行发起 2 + 冲正结果 6）的字段指针为空时只记日志丢弃、不入队；2 个 `OnErrRtn*` 允许 `std::optional<CThostFtdcReqRepealField> req_repeal` / `rsp_info` 为空仍入队并按可得信息处理（`rsp_info` 缺失或 `ErrorID == 0` 时按 `error_id=1` 兜底）。
- **每个事件只做三件事**：① 账户处于 **Ready** 时置脏资金刷新（仅 Ready 有效；资金刷新入口见《帧契约：TD 数据同步》§4.1）；② 置脏转账流水查询（合并重查，见《帧契约：TD 数据同步》§4.2）；③ 向消息中心发一条 `NOTIFY_UI`（带 `account_id`、`popup=false`，进消息中心，不新增 toast 白名单，契约 notify-ui）。**不写任何帧**（无 RSP/RTN、不广播 WS 结果消息）、**不碰任何 pending**（不改转账 / 改密请求的在途与前端 pending）、**不改账户状态 / Ready 与登录状态机**（不新增登录步骤或失败态）。
- **去重与会话清理**：同一事件按业务键（事件种类 + 回调业务字段）去重，重复事件只记日志丢弃，**不置脏、不通知**；去重集合随断线 / 重登（会话 generation 变化）清空。
- **冲正与流水口径**：冲正不当作新的入金 / 出金、**不直接写 `transfer_serials` 行**；流水状态以随后 `ReqQryTransferSerial` 查询结果中的 `AvailabilityFlag` 为准（按流水票规则更新）。回调事件本身不直接插入或更新流水表。
- **通知级别与文案**（纯函数构造；`{展示名}` 为账户展示名，`{入金|出金}` 按交易代码方向取「入金」或「出金」，`{amount:.2f}` 为两位小数金额，`{原因}` = `error_msg` 优先、空则 `错误码 N`；`ErrorMsg` 写通知前按回调自带 `BankPassWord`/`Password` 脱敏为 `******`，通知与日志不含密码）：
  - 银行发起成功 **INFO**：`交易账户 {展示名} 银行发起{入金|出金} {amount:.2f} 元成功`
  - 银行发起失败 **ERROR**：`交易账户 {展示名} 银行发起{入金|出金} {amount:.2f} 元失败：{原因}`
  - 银行发起被冲正 **WARN**：`交易账户 {展示名} 银行发起{入金|出金} {amount:.2f} 元已被冲正`
  - 冲正结果成功 **WARN**：`交易账户 {展示名} {入金|出金} {amount:.2f} 元已被冲正`
  - 冲正结果失败 **ERROR**：`交易账户 {展示名} {入金|出金} {amount:.2f} 元冲正失败：{原因}`
  - 手工冲正错误 **ERROR**：`交易账户 {展示名} {入金|出金} {amount:.2f} 元手工冲正失败：{原因}`；`std::optional<CThostFtdcReqRepealField> req_repeal` 缺失无金额时省略金额：`交易账户 {展示名} {入金|出金} 手工冲正失败：{原因}`（`rsp_info` 缺失 / `ErrorID == 0` 时按 `error_id=1`）。
- **未接入的 3 个银行账户管理回调**：`OnRtnOpenAccountByBank`、`OnRtnCancelAccountByBank`、`OnRtnChangeAccountByBank` 本轮不接入（不注册、不入队、不置脏、不通知）。
- **已知限制与真机项**：银行发起 / 冲正回调是否进入 `ReqQryTransferSerial` 流水查询、真实柜台回调时序与字段取值，保留为 #930 的 `⏳` 真机验证项；当前行为只体现为资金刷新 + 流水重查 + 消息中心通知。
- **测试接缝**：`td_events_test` 覆盖 10 个事件类型（131–140）`Field` 映射与释放；`td_api_assembly_test` / 会话场景用例（`TdScenarioFixture` + 假 CTP 库）覆盖 10 回调代表性事件（银行发起两方向、冲正成功 / 失败、手工冲正错误）、空指针、去重、置脏重查、通知、无直接流水落库、无额外帧与不误清 pending；`FakeCtpBackend` 补齐 10 回调注入（仅测试端，不改生产接口）。
