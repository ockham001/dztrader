# ADR 0087: td-ctp 出入金协议重定——RSP 即时失败通道与独立银行余额查询

## Status

Accepted（2026-12-16，设计会话；用户逐条拍板）

## Context

现有《帧契约：出入金与改密》早于 CTP 明细核对：把 OnRsp 当作每个被受理请求的即时受理回执，并让 TransferReq 以 trade_code="204002" 承载银行余额查询、TransferRsp 携带恒 0 的 bank_balance；RSP/RTN 都没有 request_id，无法关联并发请求；202002（期货→银行）与 OnErrRtn* 也未接线。

CTP 的实际语义：OnRspFromBankToFutureByFuture / OnRspFromFutureToBankByFuture 是错误/拒绝应答，成功结果只走 OnRtn*（银行权威）；OnErrRtn* 是异步错误回报且没有 nRequestID；204002 使用不同的请求结构（ReqQueryAccountField，无金额），余额由 OnRtnQueryBankBalanceByFuture 的银行可用/可取金额返回，且 ReqQueryBankAccountMoneyByFuture 属 ReqQuery*，不占 ReqQry* 查询流控。

## Decision

1. RSP 重定为“即时失败/拒绝通道”：CTP OnRsp*（含 OnErrRtn* 与 td 本地拒绝）只承载失败，失败经 error_id/error_msg 表达，不承诺每个已被受理的请求都回 RSP；成功结果只由 RTN（OnRtn* 银行权威回报）表达。前端收到 RSP 错误立即失败，等待 RTN 作为最终结果；超时只显示未确认，不自动重试。
2. 请求/响应全面携带 request_id：TransferReq 已有，TransferRsp、TRANSFER_RTN 与 PasswordUpdateReq/Rsp 补齐；dzweb 生成并在途关联，td 按 nRequestID（有则用）或业务键回填，前端按 request_id 认领并丢弃重复/迟到结果。
3. TransferReq 的 trade_code 收窄为 202001（入金）/202002（出金）；删除 TransferRsp 的 bank_balance 字段；204002 不再属于转账协议。PasswordUpdateReq 在 password_type="A" 时必填 currency_id（CTP 资金密码修改要求 CurrencyID 必填；平台不持有账户币种，由请求显式携带）。
4. 银行余额查询使用独立请求/响应帧（不复用 TransferReq/Rsp）：请求含 request_id 及账户、银行账号/密码、资金密码、币种等 CTP 所需字段；响应只回一次（OnRsp 错误、OnErrRtn 错误或 OnRtn 成功/失败），成功时给出银行可用金额与银行可取金额并带 request_id。该查询属 ReqQuery*，不走 ReqQry* 账户查询通道/QueryLane；每账户同时至多一笔，结果不落库，只在出入金弹窗中展示并带查询时间，超时不自动重试。
5. 202002 方向（OnRspFromFutureToBankByFuture / OnRtnFromFutureToBankByFuture）与两方向 OnErrRtn* 全部接线；银行发起/冲正回调另见 ADR 0088。

## 为什么不用另一种方案

- **继续复用 TransferReq/Rsp 的 204002 与 bank_balance**：请求字段结构不同（余额查询无金额），RSP 语义与结果字段也不同；硬塞会让“转账失败/余额成功”混在同一 schema，且无法表达可用/可取两值。
- **保持 RSP=必回复的受理回执**：与 CTP “OnRsp 仅错误通道、成功走 OnRtn”的事实冲突，前端会等一个不会来的 RSP 或把 RSP 错误误判为受理。
- **银行余额查询走同步 REST 等待**：CTP 结果异步经 OnRtn，等待时长不可控；沿用统一的“REST 写帧 + WS 异步结果 + request_id”才与现有异步动作一致。

## Consequences

- 契约：重写 td-account-ops 的 RSP/RTN 时序、校验与安全约束，新增银行余额查询帧并登记帧号；rest 新增端点与前端义务，webui-ws 新增银行余额查询结果事件。
- 类型/测试：td_account_ops.h 与 GoldenJson 更新；新增余额查询负载结构；td 请求处理、SPI 回调（含 OnErrRtn、202002）与假 CTP 后端补齐；前端 WS 类型与 schema 生成物同步。
- 兼容：按用户拍板不保留旧契约兼容；帧号/类型以新契约为准。
