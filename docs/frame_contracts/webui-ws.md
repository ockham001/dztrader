# WebSocket 协议：frontend ↔ dzweb

本文件规定 WebUI 前端与 dzweb 后端之间的 WebSocket 消息协议（type + payload 结构 + 校验 + 触发场景），与各帧契约同构。总则见《帧契约：通用规则》。

> 本文件覆盖的是**进程间契约投射到 WS 的最终形态**：子进程通过 SHM 上报 RTN 帧 → dzweb 领域服务更新镜像 + WS 推到前端。因此大量消息与对应帧契约的 payload 一致，本文件只描述 WS 信封与差异，payload 字段细节以对应帧契约为准。例外：交易数据事件（§2.5）**不落镜像**，其 payload 形状以契约 rest 为唯一真相源。
>
> 链路定位（总则 §4.2）：§2.2 领域消息 = 形态 1 响应侧 / 形态 4 的 dzweb 出口；§3 C2S 控制消息 = 形态 1/3 的 WS 前端入口（与 REST 等效）。

> **实现注记**：委托事件 `td_order_report`、成交事件 `td_trade_report` 与建连补发 `td_recent` 已随 #246/#248 落地（`td_recent` 的事件集合已含委托与成交两类，同一账户补发环共用 300 条上限）；持仓事件 `td_position_info` 与 `td_recent` 的持仓事件已随 #249 落地；资金事件 `td_trading_account` 与 `td_recent` 的资金事件已随 #250 落地（`td_recent` 事件集合现含委托 / 成交 / 持仓 / 资金四类，共享同一环容量）。账户配置/细状态镜像（`td_config` / `td_status` 两个快照域 + `td_rtn_config` / `td_rtn_status` 两条增量消息）已随 #251 接入（§2.1、§2.2）；账户配置写端点见契约 rest §2.9.7。

---

## 1. 连接与鉴权

- 端点：`/ws?token=<jwt>`（也接受 `Authorization: Bearer <jwt>` 头）。
- 鉴权失败：服务端回 `{"type":"error","payload":{"message":"auth failed"}}` 并关闭连接。**`auth failed` 是认证失效**：客户端应先尝试静默刷新一次（`POST /api/auth/refresh`）再重连，只有刷新失败（刷新令牌过期/吊销/被拒）或刷新成功但重试仍 401 才清会话并跳登录（契约 rest §1/§4，ADR 0094）；普通连接关闭（网络断开、服务端重启、浏览器休眠/页面隐藏导致的断开）不是认证失效，**永不清会话**。
- **凭证有效性随口令变化失效**（契约 rest §1「会话吊销」）：除验签 + `exp` 外，访问令牌（JWT）的 `ver` claim 必须等于该用户当前的 `token_version`；不等（改密 / 管理员重置 / 被禁用）或该用户 `must_change_password=1` 时一律按鉴权失败处理（回 `auth failed` 并断开）。角色降权（至少 admin→非 admin）与登出（持有效刷新令牌）也自增 `token_version` 并使该用户既有刷新令牌失效。已建立的连接不逐帧复核，由服务端在吊销时主动 `shutdown`（契约 rest §2.2 的重置/禁用路径）。
- 建连成功：服务端立即推送**全量镜像快照** `snapshot`（连接/重连的初始基线），随后定向推送一次交易数据补发 td_recent（§2.5），之后以增量消息更新。
- 心跳：客户端每 30s 发 `{"type":"ping"}`，服务端回 `{"type":"pong"}`（无载荷）。服务端不因心跳缺失而踢连接。
- 多客户端：同用户可多连接；领域消息对所有已连接客户端广播；`snapshot`/td_recent/`default_password_warning`/`*_ack`/`error`/`log_line`/`log_tail_unsubscribed`/`strategy_output`/`strategy_output_unsubscribed`/`strategy_register_result`/`pong` 不广播（按连接定向发送；`strategy_register_result` 发给发起 `POST /api/strategies` 的用户的全部已连接 WS 连接；策略控制台订阅的两个 ack 属 `*_ack`）；`strategy_output` 只发给订阅了该策略的连接，非订阅连接零输出（不使用广播）；`strategy_console_config` 与 `data_changed` 对所有客户端广播。
- 服务端**不仲裁并发请求**：多个客户端发出的请求按到达顺序由 dzweb 串行写帧，由目标进程串行应用（总则 §7）。

### 信封格式

| 键 | 说明 |
|---|---|
| `type` | 消息类型（见 §2/§3） |
| `data` | 领域消息载荷（广播帧专用） |
| `payload` | 控制消息载荷（C2S 请求、`*_ack`/`error`/`log_line`/`log_tail_unsubscribed`/`data_changed`/`default_password_warning`/`strategy_output`/`strategy_output_unsubscribed`/`strategy_register_result`、td_recent） |
| `instance_id` | 可选；领域消息的实例归属（`log_config`/`md_shm_config`/`auto_login`/`progress`）；为空时不携带该字段（`event_shm_config` 等挂 `dztraderd` 的消息为空，见 §2.2 表）。**级别由消息类型决定**：进程级消息为进程名，账户级消息（`progress` 的 TD 账户、`td_rtn_status`）为**账户 ID**（总则 §5；不出现 `网关名:账户ID` 复合键，ADR 0056） |
| `seq` | 可选；C2S 消息携带时由 `*_ack`/`error` 回填 |

**`data` 与 `payload` 互斥**：领域消息用 `data`，控制消息用 `payload`，勿混用。

---

## 2. 服务端 → 客户端（S2C）

### 2.1 `snapshot`

**语义**：连接/重连时服务端推送的全量镜像快照，作为初始基线。
**触发**：每次鉴权成功建连后。
**载荷（`data`）**：`MirrorStore` 全量，结构 `{ [instance_id]: { [domain]: payload } }`。

顶层 key 是**一维**的 `instance_id`，进程级与账户级共用同一个键空间（总则 §5）：进程级条目用进程名，账户级条目用**账户 ID**。因此账户 ID 不得等于任何已注册进程名（契约 td-config §7）——否则同名实例的 `progress` 域会互相覆盖。

domain 清单与挂载实例：

| domain | 挂载实例 | payload 结构（= 对应契约的 RTN payload） | 对应契约 |
|---|---|---|---|
| `log_config` | 各进程（含 `dztraderd` 自身） | `{ level, flush_on }` | log |
| `event_shm_config` | 固定 `dztraderd` | SHM 事件通道配置 | shm |
| `md_shm_config` | 各行情进程 | SHM 行情通道配置 | shm |
| `process_config` | 固定 `dztraderd` | `{ [进程名]: config }` 全量映射；含策略条目（带 `category` 与策略专用字段，详见《帧契约：process》） | process |
| `process_status` | 各进程 | `{ name, state, pid, ... }`（含策略条目状态；`restart_pending` 可选、master 权威，详见《帧契约：process》） | process |
| `strategy_console_config` | 固定 `dztraderd` | 全量 `{ max_rows_per_strategy, max_age_days, max_total_rows, cleanup_interval_sec }` | process / rest §2.14 |
| `system_alerts` | 固定 `dztraderd` | 后台评估结果全量载荷（`evaluated_at` / `positions_ready` / `positions_reason?` / `checks{md,td,stg}` / `positions[]`，字段形状见 §2.6） | webui-ws §2.6 |
| `auto_login` | 各行情进程 | `{ enabled, schedules }` | auto-login |
| `progress` | 各进程（TD 账户级为**账户 ID**） | `{ min, max, current, desc }` | progress |
| `md_config` | 各行情进程 | 脱敏行情配置 | md-config |
| `md_status` | 各行情进程 | 行情网关状态 | md-status |
| `sysmon_snapshot` | 固定 `dzsysmon` | 系统监控快照 | sysmon |
| `sysmon_config` | 固定 `dzsysmon` | 系统监控全量生效配置 | sysmon |
| `td_config` | 各交易网关进程 | 脱敏交易网关配置（契约 td-config §2.4） | td-config |
| `td_status` | 各交易网关进程 × 账户 | 账户级细状态（契约 td-status §2.1） | td-status |

> 注：
> - `md_rtn_subscriptions`（契约 md-subscription）为查询响应，**不进镜像**，故不在快照中。
> - **交易记录（委托/成交/持仓/资金）不在快照中**：dzweb 不保留记录镜像（ADR 0043），记录基线一律由 REST 拉取（契约 rest §2.9）；WS 只推增量交易事件（§2.2）与有界建连补发（§2.5）。
> - **快照不承诺完整性**：snapshot 始终是"建连时刻 dzweb 已知镜像"（总则 §7）；尚未上报的进程域由后续增量消息补齐。
> - **快照与增量形状不同**：快照按 `instance_id`/`domain` 嵌套、domain 值为纯 payload；增量消息（§2.2-2.8）多数把 `source`/`name` 内嵌在 payload 中且 `instance_id` 为空。前端为快照与增量各自维护 apply 逻辑（见 §5）。
> - **策略相关域**：`process_config` 域含策略条目（`category` 与策略专用字段），`process_status` 域含策略条目状态（`restart_pending` 为 master 权威的可选字段，详见《帧契约：process》）；`strategy_console_config` 为策略控制台配置镜像域（全量四字段、整体覆盖，对应 REST 映射见《帧契约：rest》§2.14），进 `snapshot`、不进 `td_recent`、广播给所有连接。
> - **`system_alerts`** 是 dzweb **自算**镜像域（不是事件通道 RTN）：挂固定实例 `dztraderd`，进 `snapshot`、不进 `td_recent`、广播给所有连接；**不新增 REST 端点**；字段与语义见 §2.6。

### 2.2 领域消息（广播帧，`data` 键）

| type | 来源帧 | 载荷（`data`） | `instance_id` | 对应契约 |
|---|---|---|---|---|
| `process_status` | `RTN_PROCESS_STATUS` | `{ name, state, pid, message, display_name, event, restart_pending? }`；`event` 恒出现，`null` = 自发状态变化；`state` PascalCase；`restart_pending` 可选 bool（master 权威：退避等待重启期间为 true，其余缺省/false）；策略条目的 `display_name` 为空；`state`/`message` 语义见《帧契约：process》。**形状注**：快照（§2.1）中该域值按帧层 RTN 序列化（`event` 缺失、空 `message`/`display_name` 省略），与增量消息的 `event:null` 形状不同；前端对缺失与 null 均按自发状态处理 | 空（`name` 在 payload 内） | process |
| `process_config` | `RTN_PROCESS_CONFIG` | `{ [进程名]: config }` 全量映射，整体覆盖（条目消失 = 进程已移除）；策略条目含 `category` 与策略专用字段（`exe`/`kind`/`work_dir`/`md_source`/`enabled`/`python`/`config_path`/`readme_path`/`logs_dir`），非策略条目不含这些字段（详见《帧契约：process》） | 空 | process |
| `strategy_console_config` | `RTN_STRATEGY_CONSOLE_CONFIG` | 全量 `{ max_rows_per_strategy, max_age_days, max_total_rows, cleanup_interval_sec }`，整体覆盖（后到覆盖先到） | 空 | process / rest §2.14 |
| `system_alerts` | dzweb 后台评估（非事件通道帧） | 全量评估结果载荷（§2.6：`evaluated_at` / `positions_ready` / `positions_reason?` / `checks{md,td,stg}` / `positions[]`），整体覆盖 | 空（镜像挂固定 `dztraderd`） | webui-ws §2.6 |
| `md_rtn_config` | `RTN_MD_CONFIG` | `{ source: 进程名, config: 脱敏配置 }` | 空（`source` 在 payload 内） | md-config |
| `md_rtn_status` | `RTN_MD_STATUS` | `{ source: 进程名, status: 网关状态 }` | 空（`source` 在 payload 内） | md-status |
| `md_rtn_subscriptions` | `RTN_MD_SUBSCRIPTIONS` | 订阅查询结果，服务端注入 `source` 字段后整体透传 | 空 | md-subscription |
| `notify_ui` | `NOTIFY_UI` | 原 payload 整体透传 `{ source, level, message, timestamp, popup, account_id?, count, recent? }`（`count` 与折叠时的 `recent` 由 dzweb 折叠漏斗填；`account_id` 可选；`recent` 为可选有界数组（最多 20 项、按发生时间升序的 `{ timestamp, message }`），未折叠条目可缺省、`count > 1` 时必须存在，`recent` 已随 #1312 落地；`count` 可大于 `recent.length`；顶层 `message` 保持首条事件正文、顶层 `timestamp` 为最近事件时间；REST 同形见契约 rest §2.6） | 空 | notify-ui |
| `log_config` | `RTN_LOG_CONFIG` | `{ level, flush_on }`，始终全量 | 目标/来源进程名 | log |
| `event_shm_config` | `RTN_EVENT_SHM_CONFIG` | SHM 事件通道配置 | 空（镜像挂 `dztraderd`） | shm |
| `md_shm_config` | `RTN_MD_SHM_CONFIG` | SHM 行情通道配置 | 行情进程名 | shm |
| `auto_login` | `RTN_AUTO_LOGIN` | `{ enabled, schedules }`；dzweb 读取时先校验，非法则记日志并忽略（不更新镜像、不广播） | 行情进程名 | auto-login |
| `progress` | `RTN_PROGRESS` | `{ min, max, current, desc }` | 进程名（进程级）/ **账户 ID**（TD 账户级） | progress |
| `sysmon_snapshot` | `RTN_SYSMON_SNAPSHOT` | 系统监控快照（契约 sysmon §2） | `dzsysmon`（固定；帧头无实例标识） | sysmon |
| `sysmon_config` | `RTN_SYSMON_CONFIG` | 全量生效配置（契约 sysmon §3） | `dzsysmon` | sysmon |
| td_order_report | `ORDER_REPORT` | 契约 rest §2.9.3 的委托行（含 avg_price / price_decimals / avg_price_decimals / seq / sort_key） | 空（account_id 在 payload 内） | td-data-sync |
| td_trade_report | `TRADE_REPORT` | 契约 rest §2.9.3 的成交行 | 空（account_id 在 payload 内） | td-data-sync |
| td_position_info | `POSITION_INFO` | 契约 rest §2.9.4 的持仓行（含 price=持仓均价 / open_price=开仓均价 / price_decimals） | 空（account_id 在 payload 内） | td-data-sync |
| td_trading_account | `TRADING_ACCOUNT` | 契约 rest §2.9.4 的资金行 | 空（account_id 在 payload 内） | td-data-sync |
| `td_rtn_config` | `RTN_TD_CONFIG` | 原 payload 整体透传（脱敏配置，契约 td-config §2.4） | **网关进程名**（如 `dztd_ctp`；镜像 domain `td_config` 的 key） | td-config |
| `td_rtn_status` | `RTN_TD_STATUS` | 原 payload 整体透传（账户级细状态，契约 td-status §2.1） | **账户 ID**（如 `00001`；镜像 domain `td_status` 的 key） | td-status |
| `td_password_update_rsp` | `dztrader::FRAME_TD_PASSWORD_UPDATE_RSP` | 契约 td-account-ops 的 `PasswordUpdateRsp` 对象原样透传（`account_id`/`password_type`/`error_id`/`error_msg`/`time`/`request_id`；**不含任何密码字段**）；仅按 `request_id` 关联改密请求，不进 `td_recent`、不触发 `data_changed` | 空（`account_id` 在 payload 内） | td-account-ops |
| `td_transfer_rsp` | `dztrader::FRAME_TD_TRANSFER_RSP` | 契约 td-account-ops 的 `TransferRsp` 对象原样透传（`account_id`/`request_id`/`trade_code`/`error_id`/`error_msg`/`trade_amount`/`transfer_status`/`time`；无 `bank_balance`、无任何密码字段）；只在 `error_id != 0` 时到达（即时失败/拒绝） | 空（`account_id` 在 payload 内） | td-account-ops |
| `td_transfer_rtn` | `dztrader::FRAME_TD_TRANSFER_RTN` | 同上 `TransferRsp` 对象原样透传；银行最终结果（`error_id != 0` 或 `transfer_status == "1"` 为失败/被冲正），`request_id` 无法唯一关联时为 0 | 空 | td-account-ops |
| `td_bank_balance_rsp` | `dztrader::FRAME_TD_BANK_BALANCE_RSP` | 契约 td-account-ops 的 `dztrader::platform::BankBalanceRsp` 对象原样透传（10 字段：`request_id`/`account_id`/`bank_id`/`bank_account`/`currency_id`/`bank_use_amount`/`bank_fetch_amount`/`error_id`/`error_msg`/`time`；两金额 number 或 null；**不含任何密码字段**）；单次定音（成功来自 OnRtn 金额，失败 `error_id != 0`）；`request_id` 无法唯一关联时为 0 | 空（`account_id` 在 payload 内） | td-account-ops |

- 未被 `process_config` 注册的进程：`process_status` 镜像不写入，但广播仍无条件发出（前端可感知未知进程状态）。
- `md_shm_config` 前端已有消费（展示与编辑，pending 由本消息清除）；`event_shm_config` 前端已消费（系统设置页展示，编辑 pending 由本消息清除，入口契约 rest §2.7 `PUT /api/settings/event-shm-config`）。
- 四类交易事件（td_*）是**帧转发而非镜像域**：不写 `MirrorStore`、不进 `snapshot`；payload 与 REST 行同 schema（唯一真相源：契约 rest §2.9.3 与契约 rest §2.9.4）。转发条件与补发容量见《帧契约：TD 数据同步》§8；WS 时序与合并语义见 §2.5、§5。
- 账户配置与细状态（`td_rtn_config` / `td_rtn_status`）**是镜像域**（`td_config` / `td_status`，进 `snapshot`）：它们与 md 侧的 `md_rtn_config` / `md_rtn_status` 同型——全量覆盖、后到覆盖先到、不进 `td_recent` 补发环。前端基线由 `snapshot` + 增量推送构成，不需要额外的 REST 基线拉取（与交易记录相反：记录不进镜像，配置/状态进镜像）。
- `td_password_update_rsp` 是**帧转发而非镜像域**：不写 `MirrorStore`、不进 `snapshot`、不进 `td_recent`、不广播 `data_changed`、不按在线账户过滤（结果按 `request_id` 归属调用方）；改密结果不依赖 `td_rtn_config`（内部配置回写不广播 `RTN_TD_CONFIG`，契约 td-config §2.5）。
- `td_transfer_rsp` / `td_transfer_rtn` 同样是**帧转发而非镜像域**：不写 `MirrorStore`、不进 `snapshot`、不进 `td_recent`、不广播 `data_changed`、不按在线账户过滤（结果按 `request_id` 归属调用方）。
- `td_bank_balance_rsp` 同样是**帧转发而非镜像域**：不写 `MirrorStore`、不进 `snapshot`、不进 `td_recent`、不广播 `data_changed`、不按在线账户过滤（结果按 `request_id` 归属调用方）；银行余额查询结果不落库、不进消息中心、不触发资金刷新。
- `strategy_console_config` 是**镜像域**：进 `snapshot`、不进 `td_recent`、广播给所有已连接客户端（后到覆盖先到）；载荷为全量四字段对象，对应 REST `GET/PUT /api/strategy-console/config`（《帧契约：rest》§2.14）。
- `system_alerts` 是 dzweb **自算镜像域**（无事件通道帧、无对应 RTN）：挂固定实例 `dztraderd`，进 `snapshot`、不进 `td_recent`、内容变化时向所有已连接客户端广播全量载荷；**不新增 REST 端点**，前端不重算；字段、就绪与降级语义见 §2.6。
- 策略输出与注册结果（`strategy_output` / `strategy_output_unsubscribed` / `strategy_register_result`，§2.3）是按连接定向发送的控制消息，**不是镜像域**：不写 `MirrorStore`、不进 `snapshot`、不进 `td_recent`、不广播。

### 2.3 控制消息（`payload` 键）

| type | 触发 | 载荷 |
|---|---|---|
| `log_line` | 日志 tail 推送（客户端 `subscribe_log` 后逐行推送，单次上限 200 行） | `{ file, line: { n, ts, level, logger, func, file, line, pid, tid, msg, raw, parsed } }` |
| `log_tail_unsubscribed` | 服务端主动退订日志 tail（连续失败 3 次 / 订阅自身日志被拒） | `{ file, reason }`；`reason ∈ self_logs_cannot_be_tailed \| send failures` |
| `strategy_output` | 订阅该策略的连接收到 `OUTPUT_UI`（`direction:"out"`）或 dzweb 接受控制台输入后的回显（`direction:"in"`） | `{ strategy_id, direction, ts, content }`：`direction ∈ "in" \| "out"`；`ts` UTC epoch 毫秒（`out` 取 dzweb 收到并转发 `OUTPUT_UI` 的时刻；`in` 取 dzweb 接受输入的时刻；与策略库落库 `ts`（主进程收到帧的时刻）可能毫秒级不同、不要求相等，口径见《帧契约：strategy》）；`content` 完整原文（可能已在 SDK 写侧按单页上限截断，最大约 1 MiB；落库/转发前非法 UTF-8 字节替换为 U+FFFD）。**只发订阅该策略的连接**，同一策略的多个订阅连接都收到；非订阅连接零输出，不使用广播 |
| `strategy_output_unsubscribed` | 服务端主动退订策略输出（发送失败沿用 log tail 连续失败 3 次口径；策略被移除等） | `{ strategy_id, reason }`；`reason ∈ "send failures" \| "strategy_removed"`；发送后清除该连接对应的策略输出订阅 |
| `strategy_register_result` | 主进程 `RTN_STRATEGY_REGISTER` 结果转推，发给发起 `POST /api/strategies` 的用户的已连接 WS 连接（同用户多连接都收到；按 `request_id` 关联，其他用户不收到） | `{ request_id, ok, code?, error? }`；`ok=true` 时 `code`/`error` 缺失；失败时 `code` 为《帧契约：rest》§1 形状的 snake_case 机器码（如 `invalid_strategy_id` / `strategy_exists` / `invalid_strategy_entry` / `entry_not_executable` / `md_source_not_registered` / `python_not_executable` / `config_persist_failed`），`error` 为人类可读消息；不广播给其他连接 |
| `data_changed` | 后端数据变更（DB 写或交易数据基线事件，如在线账户集合变化/日切），通知前端按 `scope` 重新 REST 刷新 | `{ scope }`；scope 取值见下 |
| td_recent | 鉴权成功建连后（snapshot 之后）定向发送一次（§2.5） | `{ events: [ { type, data } ] }`；`type` 为四类交易事件名之一，`data` 为对应行对象；无事件时 `events` 为空数组（仍发送） |
| `default_password_warning` | admin 用户连接且仍为默认密码且未确认时，定向推送 | `{ message }`；**`message` 是后端给出的完整中文告警文案（唯一真相源 `apps/webui/config.h` 的 `kDefaultPasswordWarningMessage`），前端直接展示、不得自行拼接或硬编码** |
| `error` | 连接协议错误（鉴权失败 / 非法 JSON / 未知 type / 控制消息参数缺失 / 管理操作权限或进程状态预检未通过） | `{ message, seq? }` |
| `pong` | 响应客户端 `ping` | 无载荷 |

- `data_changed` 的 scope 语义（前端只按 scope 重新拉取，不得用本地缓存回填）：`users` / `security_config` / `blacklist` / `whitelist` / `login_history` / `market_sources` / `td`。`td` = 交易数据基线失效——日切、在线账户集合变化、账户注册表集合增减，前端清空委托/成交/持仓/资金/统计并重拉（§5）。新增 scope 必须在本清单登记。
- `strategy_output` / `strategy_output_unsubscribed` / `strategy_register_result` 按连接定向发送、不广播；`strategy_output` 只发订阅该策略的连接（每连接同时至多订阅一个策略，§3）；控制台历史不经 WS，走 REST 直读策略库（《帧契约：rest》§2.14）。
- `strategy_output_unsubscribed` 的 `reason`：`send failures` = 连续发送失败（沿用 log tail 连续失败 3 次口径）；`strategy_removed` = 策略被移除等；发送后该连接的策略输出订阅已清除。

### 2.4 控制消息 ACK（多态 `*_ack`）

响应客户端控制消息，`payload` 携带结果与原始 `seq`。**ack 统一语义：表示请求已被 dzweb 受理（写入事件通道成功），不代表业务结果**；业务结果由对应领域消息/镜像推送表达（下表"业务结果"列）。

| type | 触发 | 载荷 | 业务结果 |
|---|---|---|---|
| `md_connect_ack` | `md_connect` | `{ source, ok }`；`ok=false` 时前端立即提示，不设 pending | 行情进程的 `progress`（登录态） |
| `md_disconnect_ack` | `md_disconnect` | `{ source, ok }`（与 `md_connect_ack` 对称） | 同上 |
| `td_connect_ack` | `td_connect` | `{ account_id, ok }`；`ok=false` 时前端立即提示，不设 pending | 交易账户的 `progress` / `td_rtn_status`（契约 td-connection） |
| `td_disconnect_ack` | `td_disconnect` | `{ account_id, ok }`（与 `td_connect_ack` 对称） | 同上 |
| `subscribe_log_ack` | `subscribe_log` | `{ file }` | `log_line` 逐行推送 |
| `unsubscribe_log_ack` | `unsubscribe_log` | `{}` | — |
| `subscribe_strategy_output_ack` | `subscribe_strategy_output` | `{ strategy_id }` | `strategy_output`（`direction:"out"`）逐条推送 |
| `unsubscribe_strategy_output_ack` | `unsubscribe_strategy_output` | `{}` | — |
| `query_md_subscriptions_ack` | `query_md_subscriptions` | `{ source, ok }`；`ok=false` 时前端立即提示，不设 pending | `md_rtn_subscriptions`（`error=null` 为成功数据，非 null 为查询失败） |

### 2.5 交易数据事件与建连补发（td）

四类交易事件由交易网关的推送帧**转发**而来（《帧契约：TD 数据同步》），不是镜像域：

- **payload 即行对象**：消息载荷（`data`）= 契约 rest §2.9.3 与契约 rest §2.9.4 定义的同一行 schema（含 seq、price_decimals、sort_key 等派生字段）；`instance_id` 为空（account_id 在 payload 内）。
- **转发与容量**：转发条件、在线账户过滤、Offline 清环与每账户补发容量见《帧契约：TD 数据同步》§8；dzweb 不维护记录镜像，前端记录基线由 REST 拉取（契约 rest §2.9）。
- **合并**：前端按业务键去重、同键 seq 大者胜（§5）；委托/成交按 sort_key 降序插入，持仓/资金按业务键覆盖。
- **手动刷新**：资金刷新（标题行「刷新全部在线账户」逐账户发起，契约 rest §2.9.11 / §5 第 15 条）**不产生新消息**——td 处理 `dztrader::FRAME_TD_REFRESH_REQ` 后照常推 `TRADING_ACCOUNT` 帧；前端按同账户新 `seq` 清除该账户 pending（§5）。

**td_recent（建连补发）**：

- 鉴权成功建连后、`snapshot` 之后定向发送一次；载荷 `{"events": [{"type": <四类交易事件名>, "data": <行对象>}, ...]}`。
- 内容 = 各在线账户补发环内容（容量见《帧契约：TD 数据同步》§8），按入环先后从旧到新；不同账户之间顺序不承诺。
- 无事件时仍发送 `{"events": []}`（前端据此确定补发阶段结束）。
- 补发事件与随后到达的实时事件使用同一合并规则；重复/乱序无害（同键 seq 大者胜）。

**恢复**：dzweb 重启后补发环为空——记录基线以 REST 为准，补发只是收敛窗口内的加速。断线重连时服务端重推 `snapshot` + td_recent，前端按 §6 重拉 REST 基线。

**日切 / 在线集合变化**：dzweb 广播 `data_changed{scope:"td"}`（§2.3），前端清空并重拉基线（§5）。

### 2.6 `system_alerts` 镜像域与载荷

**语义**：dzweb 后台评估结果的全量载荷；镜像域 `system_alerts` 固定挂载实例 `dztraderd`，同名 WS 消息 `system_alerts`（`data` 为完整载荷）与连接 `snapshot` 的 `dztraderd.system_alerts` 共用同一形状；**不是事件通道帧、不新增 REST 端点、前端不重算**。

**触发与更新**：

- dzweb 后台按触发源 + **5 秒滑动去抖** + **30 秒周期兜底** 做全量评估（启动后尽快完成首轮），全部在 dzweb 计算；触发表、去抖/兜底与逻辑持仓镜像/启动同步屏障见《帧契约：策略》与 ADR 0091。
- 每次全量评估产生**完整替换载荷**；相对最近一次已发布载荷（忽略 `evaluated_at`）内容发生变化时更新镜像并广播完整载荷（`snapshot` 与增量同形状）；无变化不重复广播，镜像保持最近一次已发布载荷，`snapshot` 可恢复该载荷。
- 检查键 `md` / `td` / `stg` 从非异常（`normal` / `unknown` / 未见）变为 `warn` 时，经既有 `notify_ui` 写一条记录（`source=dzweb`、`level=warning`、`popup=false`、`timestamp` 为当前 Unix 秒、按《帧契约：UI 通知》「文案规范」写中文摘要：同类聚合、不带引导语，如 `交易账户登录未就绪：<账户 ID 列表> 已超过登录宽限期`、`策略持仓不匹配：账户 <账户 ID 列表> 共 <N> 个合约`）；连续 `warn` 不重复写，恢复后再次进入 `warn` 可再写，`unknown` 跃迁不写，不弹 toast。
- 重连由 `snapshot` 恢复最近一份；本域不进 `td_recent`，不新增 REST 基线。

**载荷（`data` / `snapshot` 域值）**：

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| `evaluated_at` | int | 是 | 产生本载荷的全量评估时刻（Unix 毫秒） |
| `positions_ready` | bool | 是 | 持仓评估数据是否就绪：未评估、逻辑持仓镜像未完成启动同步、或交易库不可读/查询失败时为 `false`；仅完整全量评估且交易库可读时为 `true`。`false` 时 `positions` 可为空数组，但**不得**被解读为全部匹配 |
| `positions_reason` | string | 否 | `positions_ready=false` 时的降级原因码（短机器码，说明未评估 / 逻辑持仓未就绪 / 交易库不可读等原因）；`positions_ready=true` 时省略 |
| `checks` | object | 是 | `{ md, td, stg }`，三项始终出现；每项 `{ level, issues }` |
| `checks.{md,td,stg}.level` | string | 是 | `"normal"` \| `"warn"` \| `"unknown"`；由该检查的 `issues` 聚合：任一 `warn` → `warn`；否则任一 `unknown` → `unknown`；否则 `normal`。`unknown` 不得冒充 `normal` |
| `checks.{md,td,stg}.issues` | array\<object\> | 是 | 检查项列表；每项 `{ key, level, text }`：`key` = 稳定 `snake_case` 机器标识；`level` ∈ `"warn"` \| `"unknown"`；`text` = 中文可读展示文案（遵守下方「文案规范」，保留账户 / 合约 / 预期 / 实际等排障细节） |
| `positions` | array\<object\> | 是 | 持仓匹配项列表，按 `(account_id, instrument_id)` 升序；`positions_ready=false` 时可为空数组 |

`positions[]` 条目：

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| `account_id` | string | 是 | 账户 ID |
| `instrument_id` | string | 是 | 合约代码 |
| `actual_net` | int \| null | 是 | 账户实际净仓 = `Σ Long.volume − Σ Short.volume`（`volume` 含冻结、不扣 `frozen_volume`；`Net` 行按行 `volume` 兼容计入）；`Unknown` 方向等不可判定或无快照时为 `null` |
| `strategy_net` | int | 是 | 策略净仓 = 同一 `(account_id, instrument_id)` 上所有策略上报 `net_volume` 之和（多正空负）；无策略上报为 0 |
| `position_diff` | int \| null | 是 | 持仓差值 = `strategy_net − actual_net`（正 = 需买、负 = 需卖，0 即匹配、**无容差**）；`status="unknown"` 或 `actual_net=null` 时为 `null` |
| `status` | string | 是 | `"matched"` \| `"mismatched"` \| `"unknown"`：`matched` = 可判定且 `position_diff == 0`；`mismatched` = 可判定且差值非 0，或 `unknown_direction=true`（保守不匹配）；`unknown` = 账户锚点日无任何持仓与资金记录（无快照）且涉及非零策略逻辑持仓，不冒充匹配 |
| `unknown_direction` | bool | 否 | `Unknown` 方向/无法拆分多空而保守判不匹配时为 `true`；缺省 `false` |

**口径与降级**：

- **行纳入**：`(account_id, instrument_id)` 只要满足「账户存在任一 Long/Short/Unknown/Net 行 `volume > 0`」或「任一策略在该键 `net_volume != 0`」就纳入；锁仓（多空相等、净 0）且所有策略逻辑持仓 0 仍纳入、判 `matched`、不加锁仓标记；未挂策略账户的持仓纳入；仅策略逻辑非零（账户实际 0）作为合成行纳入、判 `mismatched`；账户范围 = 仪表盘账户范围（账户注册表 ∪ 各网关配置镜像 ∩ 已注册交易网关进程；含离线/未启用、排除已删除），按各账户锚点日取最后快照参与，**不标「最后快照」**。
- **降级**：交易库不可读/查询失败、逻辑持仓镜像未完成同步或尚未评估 → `positions_ready=false`（可带 `positions_reason`）、`positions` 为空数组、`checks.stg.level="unknown"`（附原因 issue），**不得伪造 0 或匹配**。
- **`checks.md` / `checks.td`（登录窗口检查）**：仅当对应网关 `auto_login.enabled=true` 且本地时间在任一 `[login_time, logout_time)` 会话区间（含跨午夜 `[login_time, 24:00) ∪ [00:00, logout_time)`）内才检查；从当前区间 `login_time` 起 60 秒宽限；宽限后仍未就绪、区间内掉线/未 Ready → `warn`；进入登录失败态立即 `warn`（不等宽限）；区间外或 `enabled=false` → 无告警；TD 只检查启用账户；无可用排程/状态镜像或尚未完成首轮评估 → `unknown`。
- **`checks.stg`（持仓匹配检查）**：存在 `mismatched` 项 → `warn` 并输出逐项可读 `issues`（账户/合约/实际净仓/策略净仓/差值等）；全部已评估项匹配 → `normal`；存在 `unknown`、逻辑持仓未就绪或 `positions_ready=false` 且无 `warn` → `unknown`。
- **文案规范（#1229）**：`issues[].text` 必须是面向交易员 / 盯盘员的中文可读展示文案——中文自然句、状态用中文界面词（如加载合约、确认结算单、就绪），不得出现 `key=value` / `state=`、英文状态枚举、内部进程名（如网关进程名）或 `GLOSSARY.md` 的避免词；术语按 `GLOSSARY.md`（交易接口、行情源、交易账户、会话区间、登录宽限期、持仓差值、策略净仓等）；保留账户 ID、合约、状态中文名、进度当前 / 总、差值、失败原因等排障细节。未知级 issue 文本同规范（仍只进状态明细、不发通知）。`issues[].key` / `issues[].level` 与载荷结构不变（无新增帧类型、帧号或字段）。

**前端消费**：新增 `system_alerts` store 消费 `snapshot` 的 `dztraderd.system_alerts` 与 `system_alerts` 增量消息，**全量替换**（幂等）；重连由 `snapshot` 恢复；首条到达前后端检查不参与（保持既有进程状态聚合）。顶栏 MD/TD/STG 合并规则与仪表盘持仓表消费义务见 §5 第 25 条；`positions` 字段是仪表盘「策略净仓 / 持仓差值」列的**唯一**数据来源，不改 `/api/td/positions` 行 schema（契约 rest §2.9.4 / §4）。

---

## 3. 客户端 → 服务端（C2S）

C2S 消息格式：`{ "type": ..., "seq": 0, "payload": { ... } }`（`payload` 键包裹全部参数）。`seq` 可选，由 `*_ack`/`error` 回填。

| type | payload | 校验规则（dzweb） | 处理步骤 |
|---|---|---|---|
| `ping` | — | — | 回 `pong` |
| `md_connect` | `{ source }` | `source` 非空、事件通道可用、当前连接为 admin、目标进程在镜像中为 `Running`；否则回 `error`（message 说明原因），不写帧 | 写 `REQUEST_MD_CONNECT`（`instance_id=source`）→ 回 `md_connect_ack{source, ok:true}` |
| `md_disconnect` | `{ source }` | 同 `md_connect`（含 admin 与镜像 `Running` 校验） | 写 `REQUEST_MD_DISCONNECT` → 回 `md_disconnect_ack{source, ok:true}` |
| `td_connect` | `{ account_id }` | `account_id` 非空、事件通道可用、当前连接为 admin、账户在账户注册表中（解析出目标网关）、目标网关在镜像中为 `Running`；否则回 `error`（message 说明原因），不写帧 | 写 `TD_CONNECT`（`instance_id` = 网关名，payload 含 `account_id`）→ 回 `td_connect_ack{account_id, ok:true}` |
| `td_disconnect` | `{ account_id }` | 同 `td_connect`（两动作守卫一致；登出不校验账户是否已登录） | 写 `TD_DISCONNECT` → 回 `td_disconnect_ack{account_id, ok:true}` |
| `subscribe_log` | `{ file }` | `file` 非空；否则回 `error` | 拒绝订阅自身日志（回 `log_tail_unsubscribed{reason:self_logs_cannot_be_tailed}`，不建订阅）；建立本连接日志订阅 → 回 `subscribe_log_ack{file}` |
| `unsubscribe_log` | — | — | 清除本连接订阅 → 回 `unsubscribe_log_ack{}` |
| `subscribe_strategy_output` | `{ strategy_id }` | 当前连接为 **admin**；`strategy_id` 非空；该策略在进程配置镜像中存在（《帧契约：process》）；否则回 `error`（message 说明原因），不建立订阅 | 替换本连接之前的策略输出订阅（同一时刻每连接至多订阅一个策略；切换目标不推退订通知）→ 回 `subscribe_strategy_output_ack{strategy_id}` |
| `unsubscribe_strategy_output` | — | — | 清除本连接的策略输出订阅 → 回 `unsubscribe_strategy_output_ack{}` |
| `query_md_subscriptions` | `{ source, query }` 或 `{ source, instruments }` | `source` 非空；`query` 为字符串或 `instruments` 为数组（二选一，缺一或类型错回 `error`）；dzweb 不校验 `query` 取值与互斥（由目标 md 进程校验，经 `RTN.error` 表达） | 构造 SHM payload（不含 `source`，`source` 作为 `instance_id`）写 `QUERY_MD_SUBSCRIPTIONS` → 回 `query_md_subscriptions_ack{source, ok}` |

未知 `type` / 非法 JSON：回 `error`（message 说明原因，`seq` 回填）。

---

## 4. REST 与 WS 的分工

- WS 是**状态推送通道**（镜像增量 + 快照）；REST 是**请求入口与大数据查询**（见契约 rest）。
- **交易记录**：REST 是唯一基线查询通路（契约 rest §2.9 直查交易库），WS 是增量推送（§2.5）；交易记录不进 `snapshot`、不落镜像。
- 设置类请求统一走 REST：进程启停（`POST /api/market-sources/{id}/start|stop` → `REQUEST_PROCESS_CONTROL`）、行情连接（`POST /api/market-sources/{id}/login|logout` → `REQUEST_MD_CONNECT/DISCONNECT`）、交易账户会话控制（`POST /api/td/accounts/{id}/login|logout` → `TD_CONNECT/DISCONNECT`，契约 td-connection）、行情配置（brokers CRUD → `SET_MD_CONFIG`）、自动登录（`PUT .../auto-login` → `SET_AUTO_LOGIN`）、日志配置（`POST /api/logs/level|flush` → `SET_LOG_CONFIG`/`FLUSH_LOG`）。WS 的 `md_connect`/`md_disconnect`/`td_connect`/`td_disconnect`/`query_md_subscriptions` 为等效便捷通道，两路行为一致。
- **策略管理与策略控制台**（《帧契约：rest》§2.14）：
    - `POST /api/strategies` → `REQUEST_STRATEGY_REGISTER` → `RTN_STRATEGY_REGISTER` → WS `strategy_register_result`（202 + `request_id` 关联，结果发给发起用户的已连接 WS 连接）；
    - `PATCH /api/strategies/{id}` → `SET_PROCESS_CONFIG` → `RTN_PROCESS_CONFIG` → WS `process_config`；
    - 策略启停/移除 `POST /api/strategies/{id}/start|stop`、`DELETE /api/strategies/{id}` → `REQUEST_PROCESS_CONTROL` → `RTN_PROCESS_STATUS`/`RTN_PROCESS_CONFIG` → WS `process_status`/`process_config`；
    - 控制台输入 `POST /api/strategies/{id}/console/input` → `UI_INPUT` + WS `strategy_output`（`direction:"in"`，回显只发订阅连接）；
    - 控制台实时输出：C2S `subscribe_strategy_output` 订阅后，dzweb 只向订阅连接转发 `OUTPUT_UI`（WS `strategy_output`，`direction:"out"`）；未订阅连接不接收；
    - 控制台历史：REST `GET /api/strategies/{id}/console/io` 直读策略库 `strategy.db`（不是 WS 镜像）；
    - 保留配置：`GET/PUT /api/strategy-console/config` ↔ `SET/RTN_STRATEGY_CONSOLE_CONFIG` ↔ WS `strategy_console_config`。
- `md_connect`/`md_disconnect` 与 REST `POST /api/market-sources/{id}/login|logout` 核心守卫一致：admin 角色 + 目标进程镜像 `Running` 预检。镜像未就绪（dzweb 启动初期快照未完成）时预检可能保守拒绝（回 `error`，前端不设 pending）；预检放行后目标进程失效的场景由 pending 超时/progress 推送兜底。
- `td_connect`/`td_disconnect` 与 REST `POST /api/td/accounts/{id}/login|logout` 核心守卫一致：admin + 账户在注册表（解析出目标网关）+ 目标网关镜像 `Running`（契约 td-connection）。
- 前端在 REST 请求成功后**不得假设已生效**：以 WS 领域消息（RTN 推送）为生效信号。

---

## 5. 前端行为义务

以下为跨进程可观察行为义务（视觉细节不属契约）：

1. **pending 生命周期**：设置/控制请求发出后设 pending → 收到对应领域消息（RTN 推送）后清除；`*_ack` 的 `ok=false` 立即清除并提示；**所有请求必须有超时兜底**（建议 5s，超时视为目标进程无响应并提示），总则 §7。
2. **pending 清除信号的唯一来源**：由各契约声明（如进程操作用 `process_status` 的 `event` 字段，日志配置用 `log_config` 推送，行情登录失败用 `md_rtn_status` 的 `last_error` 变化，交易账户会话控制的登录 pending 用 `td_rtn_status` 的 `last_error` 变化——`progress` 回退只覆盖主动中止；见契约 md-status / td-status / td-connection）；`notify_ui` 是纯通知，**永不**清除 pending（契约 notify-ui）。
3. **错误展示来源**：业务失败经 `NOTIFY_UI`（必进消息中心；`popup=true` 时额外出常驻 toast，不打断操作——契约 notify-ui / ADR 0080）或领域消息的错误字段（如 `md_rtn_subscriptions.error`）表达；`error`（WS 协议错误）只表示请求未被受理。`ORDER_REPORT` 只做数据面（更新委托状态 / 关闭下单板等待态），**不派生 toast**（ADR 0098，见第 28 条）。
4. **刷新来源**：镜像数据以 WS 推送为准（不本地缓存镜像）；`data_changed` 只提示按 `scope` 重新 REST 拉取对应列表。交易数据例外：记录基线以 REST 为准（第 7 条）。
5. **幂等覆盖**：所有领域消息按"后到覆盖先到"处理（含快照分发与增量 apply），重复消息无害；对已移除进程的后续 `process_status` 忽略（契约 process）。
6. **订阅查询结果处理**：以 `md_rtn_subscriptions` 的 `error` 字段判定成功/失败（`null`=成功），`truncated=true` 时按契约 md-subscription 的截断语义展示。
7. **交易数据基线**：交易记录（委托/成交/持仓/资金）与统计的基线一律由 REST 拉取（契约 rest §2.9）。`snapshot` 不含交易记录、td_recent 有界——二者都不能替代基线；重连/日切/`data_changed{scope:"td"}` 后必须重拉。
8. **交易事件合并**：按业务键去重 + 同键 `seq` 大者胜（与到达顺序无关）；重复/乱序无害；同一账户检测到 `seq` 回退视为数据重置——清空该账户交易数据并重拉基线。业务键见契约 rest §2.9.6。
9. **排序与分页**：委托/成交按 sort_key 降序维护（增量行按 sort_key 插入，不是简单前插）；滚动到底按 next_cursor 拉取下一页（契约 rest §2.9.2）；筛选、日切或作用域变化后丢弃游标从首页重拉。
10. **日切/账户集合变化**：收到 `data_changed{scope:"td"}`（§2.3）后清空委托/成交/持仓/资金/统计并重拉基线；日切后不得混入上一交易日数据。统计无 WS 推送，按需轮询 REST（契约 rest §2.9.5）。
11. **账户筛选**：账户多选默认全选；**实时视图（仪表盘）**的选项来源——委托/成交/统计用 online_accounts，持仓/资金用返回的账户集合（**仪表盘账户范围**：账户注册表 ∪ 各网关配置镜像 ∩ 已注册交易网关进程，含未登录 / 网关进程未运行的账户；资金行 has_data:false 也进筛选项；#792 / ADR 0079 Amend 起不再与在线集合求交）；**历史视图（交易数据页）**的选项来源是页面级 `GET /api/td/history/accounts`（交易库出现过的账户全集，含已删除账户与 `deleted` 标记，契约 rest §2.9.16），由页面统一下发给各 tab，**不用 online_accounts**（#737 / ADR 0079 决策 1/3）；筛选变化必须重置游标从首页开始。
12. **精度**：价格显示用行内 price_decimals / avg_price_decimals 做 `toFixed`；不得自行推断小数位，也不得依赖服务端字符串舍入（契约 rest §2.9.6）。
13. **降级与精度降级是两件事**（契约 rest §2.9.8）：
    - **功能降级**：列表返回 `available:false` 时展示统一降级提示（不白屏、不用 0 冒充数据），按退避重试；WS 事件照常合并，恢复后重拉基线。
    - **精度降级**：可用响应带可选字段 `market_reason`（行情库不可用）时，**列表照常渲染**（`available` 仍为 true），只额外展示一条**轻提示**说明「价格小数位按价格本身推断、可能有偏差」。**不得**把它渲染成降级/错误态、**不得**清空列表、**不得**进入退避重试（列表本身是好的，重试无意义）；交易库降级时不再叠加这条提示。
14. **非契约范围**：有界窗口容量、虚拟滚动、批量刷新节流、新数据气泡等 UI 性能/交互设计见 ADR 0043 决策 7，由前端实现票落地，不属于本契约语义。
15. **资金手动刷新**：资金面板标题行右侧提供「刷新全部在线账户」按钮；点击时对仪表盘账户范围内所有在线（Ready）且可刷新的账户逐个发 `POST /api/td/trading_accounts/{account_id}/refresh`（契约 rest §2.9.11 按账户端点）→ 每账户独立设 pending；收到**同账户** `td_trading_account` 且 `seq` 前进后清除该账户 pending；每账户超时兜底 3s 清除并提示「刷新超时，稍后自动更新」；离线（非 Ready）账户跳过、不发起刷新；无可刷新账户时标题按钮禁用并给 title；任一账户 pending 时标题按钮显示等待态且避免重复触发；请求失败或基线重置时立即清除对应 pending（避免旋转图标悬挂，错误提示文案由前端决定）。资金表行内 `操作` 列与逐行刷新按钮不再提供。
16. **账户展示名解析**：`account_name` 不进四类交易推送帧、不进交易库（ADR 0056 决策 9），展示名由前端解析层统一映射——来源 = `GET /api/td/accounts`（注册表，含已禁用 / 离线账户；契约 rest §2.9.9）+ `td_rtn_config` 配置镜像（§2.2）；**配置镜像整值覆盖注册表（含空串 = 清空）**——改名只经该帧到达，注册表重拉要等 `data_changed{scope:"td"}`（账户集合变化才广播），以配置镜像为准才能「改名立刻生效」；渲染时按 `account_id` 现查，解析不到回落 `account_id`，不得因名字缺失 / 非法让任何列表失败。`account_name` 只用于展示与表单，不参与路由、筛选等任何业务判定（契约 td-config §8）。
17. **手工下单 pending**：下单成功后以响应携带的 `order_id` 设 pending，清除信号 = 收到**同 `order_id`** 的 `td_order_report`（契约 rest §2.9.12）；超时兜底见第 1 条（建议 5s），超时只提示「委托回报未到，稍后在委托列表确认」，**不得**据此判定下单失败——请求已写入事件通道，柜台结果可能只是晚到。请求失败（HTTP 非 200）立即清除 pending 并按 `code` 分类提示（`account_not_found` / `gateway_not_running` / `account_offline` 是预检拒绝；`invalid_strategy_id` 是策略 ID 非法（第 27 条）；不带 `code` 的 400/503 是请求不可解释或基础设施不可用）。与资金刷新的差别：**下单的后台动作会改变账目**，因此超时文案必须区分「未确认」与「失败」，不得显示成已失败。
18. **手工撤单入口与 pending**：撤单入口只对**非终态**委托开放——四个终态 `AllTraded` / `Cancelled` / `Rejected` / `PartTradedCancelled`（终态集合见契约 rest §2.9.3；新终态同样不按「总数三种」硬编码，判据是终态集合本身）**不提供**入口：不渲染按钮、不给双击/Enter 动作、不设焦点与提示；`Unknown` **仍可打开**撤单窗口并说明「读不懂柜台状态」的原因（读不懂 ≠ 已结束），但 `Unknown` 不在可撤集合内、窗口内不给提交按钮；可撤集合 = `Submitting` / `NotTraded` / `PartTraded`。**窗口在不可撤时仍须展示原因**（不给灰按钮让人猜）。**入口与能力均不得按来源（`strategy_id`）设限**：外部单（`/external`）与其他委托同等可撤，能否撤只取决于 td 侧有没有它的撤单定位上下文（契约 rest §2.9.13「不可撤 / 未知委托编号」、契约 td-order「撤单定位语义」）；归属字段在帧构造时已归一（#787）：WS `td_order_report` 与 REST 基线同值，按第 8 条「同键覆盖」合并即可，合并层不存在按来源（`strategy_id`）的特判。撤单成功后以该 `order_id` 设 pending，清除信号 = 收到**同 `order_id`** 的 `td_order_report` 且该行**状态已离开可撤集合**（正常结局是 `Cancelled`；也可能先成交成 `AllTraded`、或转 `Rejected`／`Unknown`／`PartTradedCancelled`——这几种情形都意味着这一笔已无未成交余量可撤，继续等到超时只会给出误导性的「未确认」）。**只看状态转 `Cancelled` 是不够的**：撤单请求在途时被成交吃掉是真实存在的竞态，此时撤单我方已经无事可做（契约 rest §2.9.13；撤单无独立确认帧，契约 td-data-sync §7）；超时兜底见第 1 条，超时只提示「撤单未确认，稍后在委托列表确认」，**不得**判定撤单失败。柜台拒撤**不推 `td_order_report`**（只进消息中心，契约 td-data-sync §7），该路径的 pending 只能由超时清除——因此超时文案不得显示成撤单失败。请求失败（HTTP 非 200）立即清除 pending 并按 `code` 分类提示（同第 17 条）。

19. **改价（撤单后按余量重报）**：柜台不支持改价，因此改价 = **先撤、等原单确认撤销、再按未成交余量报新单**，由前端**串行编排**，两步都是既有的写端点（契约 rest §2.9.13 撤单、契约 rest §2.9.12 下单）。本契约约束的是可观察顺序与失败分类：
    - **入口**：仅 `NotTraded` / `PartTraded` 提供改价（`Submitting` 只能撤单——它还没有任何回报状态，此时按未确认的成交/价格算出的余量去报真单是危险的）；已撤（`Cancelled`）/全成交（`AllTraded`）/部分成交后撤销（`PartTradedCancelled`）/废单（`Rejected`）/未知（`Unknown`）一律不提供（理由同第 18 条）；**入口不按来源设限**——外部单（`/external`）与其他委托同等可改价。**重报新单沿用原委托归属**：原行为 `/manual` 时显式发送 `/manual`；原行为 `/external`（含 #787 之前落库的显式空串行）时发送**显式空串**，由服务端按历史透传统一归一为 `/external`——不得发送字面 `/external`（契约 rest §2.9.12：手输非空值拒绝任何非 `/manual` 的 `/` 开头值），客户端也不得做缺省回落（`POST` 字段缺省回落为 `/manual`；改价流程必须显式携带该字段）。历史 `/sync` 行目前无生产者（契约 td-order），不具该透传通道，重报按手输规则被拒（400 `invalid_strategy_id`，不改写归属）。
    - **重报数量 = 未成交余量**（`volume − volume_traded`），**不是**原始委托量：用委托量会把已成交部分重复下出去。余量按**收到已撤终态那一刻的行**计算（不是发起改价时的快照）——撤单期间可能又有成交回报让 `volume_traded` 前进。
    - **串行、非并发**：撤单请求发出后**必须**等到该 `order_id` 的 `td_order_report` 呈现 `Cancelled` 才能发新单。**只有 `Cancelled` 能继续**：`AllTraded` / `Rejected` / `Unknown` 同样表示已无未成交余量，此时报新单就是凭空造一笔敞口，只能收口并如实说明。
    - **超时绝不自动重报**：等待撤单确认沿用第 1 条的超时兜底（建议 5s）；超时停在「撤单未确认」，文案只说明未确认与账上状态不确定，**不得**说成撤单失败、**不得**继续重报。
    - **重报阶段同样有超时兜底，且同样只说「未确认」**：下单请求没返回结果时，请求可能已写入事件通道、柜台可能真有一笔新单挂着，因此**不得**说成「重报失败」、**不得**声称余量为 0（那会诱导操作者再下一笔，变成两笔新单）。超时之后才返回的成功响应必须补上新委托编号。**下单请求的失败同样按状态码分档**（与撤单同源）：只有 400/401/403/404/409/503 这类预检拒绝才能说「余量没有挂出」，网络中断与 5xx 一律归入「结果不明」。
    - **超时之后迟到的拒单回报仍须改判**：`reported_unconfirmed` 不是终点——收到该新 `order_id` 的 `Rejected` 时必须如实呈现为拒单，否则面板会一直停在「回报未到」而事实上这笔新单已经废了。
    - **编排的响应归属按「轮次」而不是 `order_id`**：同一笔委托重试时 `order_id` 不变，若只按它判定，上一轮迟到的响应会认成本轮、清掉本轮的守卫并把上一轮的结论盖到本轮上——表现是一次静默跳过的改价且本轮再无超时兜底。
    - **失败必须分清对账后果**，不得合并成一句「改价失败」。这六种是不同的事实，UI 要分别说清：撤单未确认（超时，账上状态不确定）／撤单请求失败但结果不明（网络中断、5xx 等无法证明帧未写出，账上状态同样不确定——**不得**断言原委托还挂着）／撤单未成功、未重报（dzweb 预检拒绝，确定未写帧，原委托仍按原价挂着）／撤单期间被成交吃掉（已无余量；注意与「已撤但余量为 0」区分——后者那一行并没有成交，不得说成成交）／撤单期间转成别的终态如废单或状态未知（未重报，且**不得**说成成交）／已撤销、重报失败（原单已不在账上，余量没有挂出，需操作者自行决定是否重下）。
    - **「确定未撤」的判据是 HTTP 状态码而不是 `code`**：契约 rest §2.9.13 预检 1–5 明确失败时不写帧，因此只有 400/401/403/404/409/503 可以断言原委托原封不动；无 `status` 的网络中断与 500/502/504 一律归入「结果不明」。
    - **超时之后才到的已撤回报不算失败也不触发重报**：它把「账上状态不确定」升级成「撤单已确认、但已错过自动重报」，余量需操作者自行重下——超时不自动重报这条不给迟到回报开口子。
    - **新单是独立的手工单**：按第 17 条以新 `order_id` 关联其回报，并同样受该条的超时兜底约束（回报未到只提示「未确认」，**不得**判定下单失败）。它与对话框当前展示的**原委托**是两个对象，因此新单的行只能经 `td_order_report` 分发到达，不能指望对话框的委托行数据。新单被拒（`Rejected`）时必须在对话框里如实呈现（带上新委托编号），否则面板会一直停在「新单已提交」；超时之后迟到的拒单回报仍须改判。
    - **新单其余字段沿用原委托**（账户、合约、方向、开平、策略标识），只有价格为新填值；新单是一次**独立的**手工单，按第 17 条设 pending 并以新 `order_id` 关联回报。成功后须展示新委托编号。
    - 编排进行中改价与撤单入口**都**禁用（同一笔单不该被两条路径同时动）；换单/关闭对话框即重置编排。不改价原子性：两步之间可能又有成交，这是柜台语义而非缺陷，UI 须如实说明。

20. **仪表盘资金 / 持仓的账户范围与离线行**（#792 / ADR 0079 Amend；契约 rest §2.9.1）：
    - 资金与持仓面板展示**仪表盘账户范围**（与交易账户页同源：账户注册表 ∪ 各网关配置镜像 ∩ 已注册交易网关进程）内的全部账户——不看账户启用状态、不看会话状态、不看网关进程是否 Running。委托 / 成交 / 统计维持在线口径（未登录即清空）。
    - **登出 / 断线 / 登录失败不清行**：该账户的资金 / 持仓行保留（展示各自最新快照），只有**删除账户（含从配置消失）**才移除。行是否是「当前在线」以账户细状态（`td_rtn_status` 的 `state === "Ready"`）为准，状态镜像缺失时回落该 REST 信封 `online_accounts`（首屏窗口）。
    - **离线行只用视觉弱化区分**（字体 / 颜色弱化，复用既有弱化色 token；允许新增行级弱化类），**不得新增状态文案或徽章**——状态列已经表达「未登录 / 失败 / 未启动」，再叠加一个离线标记是同一事实的两种说法。
    - 资金刷新入口在面板标题行（第 15 条）：只对**在线（Ready）**账户发起、离线账户跳过；无可刷新账户时标题按钮禁用并给 title；不再有行内刷新按钮与 `操作` 列。
    - 方向展示统一**红买绿卖**（`Long`→涨色 / `Short`→跌色，`Net` / `Unknown` 显示「净」/「未知」而非占位符），仪表盘与交易数据页共用同一方向色类语义；数据日期列 / 面板日期文案已移除，离线弱化是「这是旧快照」的唯一表达。

21. **交易账户改密**（#931；契约 rest §2.9.18、契约 td-account-ops、契约 notify-ui）：
    - 入口：交易账户行「更多」菜单 →「修改密码」弹窗；仅 admin 且目标网关 Running、账户在线（Ready）时可用，不可用项给可读原因；暂停交易不阻止改密。弹窗字段与二次确认见契约 rest §4。
    - 关联：`POST /api/td/accounts/{account_id}/password` 返回 `request_id`（正整数），结果只认同 `account_id` + 同 `request_id` 的 `td_password_update_rsp`；**`request_id=0` 或未匹配到当前在途改密请求的结果不修改弹窗 pending/终态**（不误清、不误报）。重复/迟到结果幂等，不重复更新终态；`notify_ui`（改密结果消息中心记录）**永不**作为 pending 清除信号。
    - 超时：发出后 10 秒未收到 `td_password_update_rsp` 只显示「结果未确认」，**不自动重试**、不自动关闭弹窗；客户端 HTTP 超时同样只说「结果不明/未确认」，不得说成失败或自动重试（契约 rest §1 客户端超时规则）。未确认后迟到的匹配结果仍可更新弹窗终态。
    - 成功：`error_id==0`；清空旧密码/新密码/确认新密码等敏感字段并展示常驻结果（交易登录密码成功提示当前会话保持在线、下次登录/重连使用新密码；资金密码成功提示不影响登录会话）。失败：`error_id!=0`，优先展示非空 `error_msg`，空时用带错误码的中文兜底；不展示机器码原文或任何密码值。
    - 安全：密码类字段（`old_password`/`new_password`）永不回显、不写入 localStorage/sessionStorage、URL、日志、通知、WS 或 aria 错误文本；弹窗不套用 WebUI 用户口令的 12 位最小长度策略。

22. **交易账户出入金**（#932；契约 rest §2.9.19、契约 td-account-ops、契约 notify-ui）：
    - 入口：交易账户行「更多」菜单 →「出入金」弹窗；仅 admin 且目标网关 Running、账户 Ready 时可用，不可用项给可读原因；暂停交易不阻止出入金。
    - 关联：`POST /api/td/accounts/{account_id}/transfer` 返回 `request_id`（正整数），结果只认同 `account_id` + 同 `request_id` 的 `td_transfer_rsp` / `td_transfer_rtn`；**`request_id=0` 或未匹配到当前在途请求的结果不修改弹窗 pending/终态**（不误清、不误报）；重复/迟到结果幂等，不重复改终态；`notify_ui` 永不作为 pending 清除信号。
    - 时序：HTTP 200 只表示已写入事件通道 → 显示「已提交，等待柜台/银行结果」；`td_transfer_rsp`（`error_id != 0`）立即显示失败；`td_transfer_rtn` 更新终态（`error_id != 0` 或 `transfer_status == "1"` 为失败/被冲正，否则成功）；发出后 30 秒未收到 RTN 显示「结果未确认，请到转账流水/资金面板核对」，**不自动重试**、不自动关闭；未确认后迟到的匹配结果（RTN 或 RSP 失败）仍可更新弹窗终态一次；客户端 HTTP 超时同样只说「结果未确认」，不得说成失败或自动重试（契约 rest §1 客户端超时规则）。
    - 错误：优先展示非空 `error_msg`，空时用带错误码的中文兜底；不展示机器码原文或任何密码值。
    - 安全：`bank_password`/`future_password` 永不回显、不写入 localStorage/sessionStorage、URL、日志、通知、WS 或 aria 错误文本；弹窗关闭/成功后清空敏感字段；非敏感字段（银行代码、银行账号、币种、客户类型）按当前用户 + 账户写 localStorage（用户隔离键）、重开回填、切换账户不串数据。

23. **银行余额查询**（#934；契约 rest §2.9.21、契约 td-account-ops）：
    - 入口：出入金弹窗的入金 / 出金表单内新增「查询银行余额」按钮（**不新增独立 tab / 页面 / 路由 / 面板 / 持久化**）；入口随出入金弹窗同一门禁（仅 admin 且目标网关 Running、账户 Ready 时可用；暂停交易不阻止银行余额查询）。使用当前表单银行字段（银行代码、银行账号、银行密码、资金密码、币种、客户类型）发起，字段校验与转账一致。
    - 关联：`POST /api/td/accounts/{account_id}/bank-balance` 返回 `request_id`（正整数），结果只认同 `account_id` + 同 `request_id` 的 `td_bank_balance_rsp`；**`request_id=0` 或未匹配到当前在途查询的结果不修改当前状态**（不误清、不误报）；重复 / 迟到结果幂等，已终态不重复更新；未确认后迟到的匹配结果可更新当前查询终态一次；任一银行字段变化 / 重新查询后旧请求结果作废并清空。
    - 状态与超时：查询中按钮禁用并显示状态文本（`role=status`）；成功（`error_id==0`）展示银行可用金额、银行可取金额与查询时间（`time` 为距午夜秒数，`-1` 显示 `—`）；失败（`error_id!=0`）优先展示非空 `error_msg`，空时用带错误码的中文兜底（`role=alert`）；发出后 10 秒未收到 `td_bank_balance_rsp` 只显示「结果未确认」、**不自动重试**、按钮恢复可重新查询；客户端 HTTP 超时同样只说「结果未确认」，不得说成失败或自动重试（契约 rest §1 客户端超时规则）；409 `bank_balance_busy` 按失败展示原因并可重试。
    - 安全与无障碍：`bank_password` / `future_password` 永不回显、不写入 localStorage/sessionStorage、URL、日志、通知、WS、REST 响应或 aria 错误文本；非敏感银行字段沿用现有用户隔离键（如 `dztrader:td-transfer-bank:v1:<user_id>`），不新增密码存储；按钮可访问名称「查询银行余额」、状态 `role=status`、错误 `role=alert`、键盘可操作、focus-visible。

24. **策略控制台与策略管理（WS 协议侧）**（#1004；《帧契约：rest》§2.14、§4；《帧契约：process》；《帧契约：strategy》）。本节只写 WS 协议相关的行为义务，UI 视觉/权限/编辑条件见《帧契约：rest》§4：
    - **订阅生命周期**：打开控制台 = `subscribe_strategy_output{strategy_id}`；打开另一策略 = 退订旧目标并订阅新目标（单实例切换）；关闭/销毁控制台 = `unsubscribe_strategy_output`；重连后若控制台仍打开，须重新订阅并重拉历史（§6）；收到 `*_ack` 只表示订阅已受理，不代表已有数据。
    - **非管理员订阅被拒**：订阅被拒（`error`）时不建立订阅、不渲染实时输出。
    - **输出归属、合并与退订**：`strategy_output` 只针对当前订阅策略；历史基线走 REST 游标分页（《帧契约：rest》§2.14），实时增量经 WS 合并，边界重复按方向与内容去重（`strategy_output` 无 `id`，`id` 仅历史行字段）；前端展示按时间正序（最旧在上、最新在下）排列，实时 `strategy_output`（含 `direction="in"` 输入回显）按到达顺序追加到底部，服务端历史接口仍最新在前分页返回；贴底跟随、加载更多置顶锚定与窗口可调尺寸见《帧契约：rest》§4 策略控制台 / `DESIGN.md` 浮窗段；`strategy_output_unsubscribed` 表示订阅已被服务端撤销（发送失败/策略被移除），前端须清除订阅态并按 `reason` 提示；关闭控制台后不再接收该策略输出。
    - **注册结果关联**：`strategy_register_result` 按 `request_id` 与我方 `POST /api/strategies` 的 202 响应关联：`ok=true` 清除 pending，**「添加策略」弹窗立即关闭并重置表单与注册态**（展示口径见《帧契约：rest》§4「添加 / 编辑策略表单」），界面刷新由随后 `process_config`/`process_status` 推送完成，**不弹成功 toast**；`ok=false` 立即清除 pending 并按 `code`/`error` 展示失败原因（不展示机器码原文），保持弹窗打开并允许重试；`request_id` 不匹配或未知的结果忽略、不改变当前弹窗；HTTP 202 等待态与失败（HTTP 4xx/503/超时）保持弹窗打开的既有口径与《帧契约：rest》§4 一致。
    - **保留配置与状态推导**：`strategy_console_config` 是设置保存 pending 的清除信号与镜像全量覆盖来源（后到覆盖先到）；`process_status.restart_pending` 与 `process_config` 策略字段是前端状态推导的权威输入（展示态映射表见《帧契约：rest》§4）。
    - **快照/重连**：`snapshot` 含 `strategy_console_config` 与含策略条目的 `process_config`/`process_status`；重连成功按 §6 恢复控制台订阅与历史。

25. **`system_alerts` 与顶栏 / 仪表盘**（#1117；§2.6；契约 strategy / rest §4）：
    - **store 与恢复**：新增 `system_alerts` store，消费连接 `snapshot` 的 `dztraderd.system_alerts` 与 `system_alerts` 增量消息（同形状、全量替换、幂等）；重连由 `snapshot` 恢复；首条消息到达前保持既有仅进程状态行为，后端检查不参与。
    - **前端不重算**：检查级别、持仓匹配与差值全部由 dzweb 后台评估；顶栏 MD/TD/STG 在进程状态即时聚合（Running 正常 / Starting·Stopping 警告 / Stopped·Crashed 故障 / 无匹配进程未知）基础上合并对应 `checks.{md,td,stg}`，合并优先级 `danger > warn > unknown > normal`；后端检查 `unknown` 而进程正常时最终为 `unknown`，绝不冒充正常；三枚徽章可点击/键盘/触摸打开统一明细面板，列出进程问题与后端检查 `issues`（中文文案），`normal`/`unknown` 有可读说明，支持 Esc 关闭并把焦点还原到触发徽章。
    - **仪表盘持仓表**：`策略净仓` 显示 `strategy_net`、`持仓差值` 显示 `position_diff`，数据来源为 `system_alerts.positions`（不改 `/api/td/positions` 行 schema）；行集合 = 现有实际持仓分组行与 `system_alerts.positions` 的并集（仅策略逻辑非零时生成合成行，账户净仓为 0）；按 `(account_id, instrument_id)` 稳定排序；`positions_ready=false`、项 `status="unknown"` 或评估结果中缺失对应项时两列显示 `—`，不得显示 0 或宣称匹配；`positions` 中未包含的当前实际持仓行按未知显示；非 0 差值沿用既有涨跌色与预警图标，0 无标记，不新增锁仓标记。

26. **重连后的数据面恢复**（#1229；§6；ADR 0096）：重连成功 = 连接恢复 + 数据面恢复完成。前端在连接恢复入口统一触发一次数据面恢复（不为每个组件各挂一份连接状态监听），约束如下：
    - **已初始化 / 活跃 REST 基线重拉并清旧错**：策略列表、数据浏览器、系统设置、访问控制（用户 / 安全配置 / 黑名单 / 白名单 / 登录历史等）、监控历史 / 趋势、日志文件列表与当前内容、数据提供商 / 导入、交易数据页初始化、交易账户注册表等数据源，在自身已初始化（页面已打开 / 已有数据请求）时自动重拉并清除旧错误；未打开（未初始化）的页面不请求、不轮询；同一数据源在一次重连中只刷新一次；各 store 既有退避重试 / 轮询保留。
    - **镜像即用、REST 兜底**：镜像域（含 `process_config` / `process_status` 派生的策略列表）到达即视为对应数据就绪，并清除与之矛盾的旧 REST 错误；一次 `GET /api/strategies` 失败不得遮住已恢复的镜像策略；重连后仍补拉一次策略列表 REST 作刷新与无 WS 兜底；策略卡片错误态提供「重试」。
    - **交易记录**：委托 / 成交 / 持仓 / 资金已初始化 store 在 `snapshot` + `td_recent` 补发之后重拉 REST 基线（权威，第 7 条）；`td_recent` 为空（含 dzweb 重启后）仍以 REST 基线恢复。
    - **通知基线补拉**：重连后重读 `GET /api/notifications`（契约 rest §2.6），把断线期间新产生的通知并入消息中心并标未读；本地已有通知保持原已读 / 未读状态；**不补发旧即时提示**（toast 仍只由实时通知触发）；消息中心必达面、去重 / 冷却与 100 条缓存 + dzweb 重启清空边界不变（契约 notify-ui）；重拉条目的折叠展示按第 28 条（`recent` 最新一条 + 展开；无 `recent` 的旧数据回落顶层 `message`）。
    - **日志**：重连后刷新日志文件列表与当前查看文件内容；已打开的日志 tail 重载当前文件并重新订阅 tail，补齐断线期间写入的行（不得以重连时刻文件末尾为起点静默丢行）；未打开日志页不主动拉取。
    - **策略控制台**：仍打开时重拉最新历史页并重新订阅 `subscribe_strategy_output`（§6）。

27. **手工单策略 ID、下单板默认与标签**（ADR 0100；#1309 / #1306；契约 rest §2.9.12 / §4）：
    - **默认与候选**：下单板字段标签「策略ID」；默认、重新打开与空值提交都发 `/manual`；候选只列运行中策略 ID（取自 `process_config` / `process_status` 镜像或策略列表），不提供历史策略候选；允许手动输入任意合法策略 ID（含未注册 / 未运行）。
    - **合法性与即时提示**：手输值只允许 `/manual` 作为保留值，拒绝 `/external`、`/sync` 及其他任何 `/` 开头值；非保留值须通过与注册同源的策略 ID 命名规则（1–63 字节 ASCII 字母 / 数字 / `_` / `-` / `.`，`.` 分段且每段首尾字母或数字、禁开头 / 结尾 `.` 与连续 `..`，首段不得是 Windows 设备名，不得命中系统保留进程名 / 前缀，`stg.` 开头按普通合法 ID 处理）。前端按同一规则做即时提示 / 阻止提交，后端为权威；`strategy_id` 非 string 属请求体形状错误（字段缺失合法，缺省 → `/manual`），非法值由后端返回 400 `invalid_strategy_id`，按 `code` 分类展示。
    - **大小写规范化**：非保留输入先按 ASCII 小写（仅 A–Z 折叠）匹配已注册策略；命中唯一策略时以注册表规范 ID 提交 / 落库 / 入帧（如输入 Demo_0、注册表为 demo_0 → 落为 demo_0）；未命中且语法合法则允许原样提交，并在下单板即时显示「未匹配到已注册策略，将按原样归属」；不得因大小写命中而接受非法字符。唯一性查重继续 ASCII 小写不敏感；运行态查询 / 帧 `instance_id` / SDK 回报过滤保持精确字节；历史行不回改、不提供历史候选。
    - **标签与只读展示**：仪表盘委托表「来源」、交易数据委托 / 成交「策略」、撤单对话框「策略」、导出表头、下单板字段与策略页名称列 / 编辑弹窗只读策略 ID 字段统一「策略ID」；策略页列表类型列与编辑弹窗只读类型展示 `native` →「二进制可执行文件」、`python` →「Python 脚本」（API / 存储字段名仍为 `strategy_id` / `native` / `python`；列 key 保持 `source` / `strategy` 不变）；通知抽屉中表示通知进程的「来源」保持原语义与标签不改；详情与导出对 `/manual`、`/external` 等保留值原样展示。

28. **通知折叠展示与反馈来源**（ADR 0098；#1310–#1312；契约 notify-ui / rest §2.6 / §4）：
    - **`ORDER_REPORT` 不派生 toast**：`ORDER_REPORT` 是数据面，只更新委托状态与关闭下单板等待态；不得由 `ORDER_REPORT(Rejected)` 的 `remark` 派生「委托被拒」本地 toast，也不得从 `remark` 拼提示；后端异步失败（含 `ReqOrderInsert` 返回非 0、部分 leg 失败、风控拦截、本地拒单 / 无会话等补齐项）一律经 `NOTIFY_UI` 进入消息中心，`popup` 只决定是否常驻 toast；纯前端校验、请求提交失败与等待超时等本地反馈保留。
    - **`recent` 展示**：消息中心与仪表盘消息面板主展示取 `recent` 最新一条（升序数组末项）+ `×count`；无 `recent`（旧数据 / 未折叠）回落顶层 `message` 且不渲染展开入口；可展开查看最近 N 条（明细按最新在前显示每条 `timestamp` 与原始 `message`，时间格式沿用各面既有口径）；`count > recent.length` 时在展开入口旁显示「最近 N 条，共 count 次」；`count > 1` 不重复弹 toast；REST 基线（`GET /api/notifications`）与 WS `notify_ui` 同形（含可选 `recent`），前端不保留两套解析。
    - **重连与阶段门**：重连基线补拉按第 26 条，不补发旧即时提示、本地已读 / 未读保持；无 `recent` 的旧条目按原样展示；账户阶段门保持不变（#1225），登录重放期非 `Ready` 拒单不产生通知。

---

## 6. 重连语义

- **重连成功 = 连接恢复 + 数据面恢复完成**（ADR 0096）：连接恢复 = `onopen`、按最新访问令牌恢复当前用户（遇 401 走共享刷新重试，契约 rest §1）、收到服务端重推的 `snapshot` 与一次 `td_recent`；数据面恢复 = §5 第 26 条的全部义务完成（已初始化 / 活跃 REST 基线重拉并清旧错、镜像即用、通知基线补发合并、已打开日志 tail 补齐、策略控制台重订阅）。
- 客户端退避重连：指数退避并加随机抖动，3s×2ⁿ，最多 5 次；用尽进入 `failed`，30s 后归零重试（7×24 自愈）。每次建连读取最新访问令牌。重连参数为实现细节，非协议。
- 认证失效与普通关闭：`error` 消息 `auth failed` 视为认证失效，先尝试静默刷新一次（`POST /api/auth/refresh`）再重连；只有刷新失败（刷新令牌过期/吊销/被拒）或刷新成功但重试仍 401 才清会话并跳登录（契约 rest §1/§4，ADR 0094）。网络断开、服务端重启、浏览器休眠/页面隐藏导致的普通连接关闭**永不清会话**，按上条退避重连。
- 恢复探活：注册 `visibilitychange`（转为 visible）、`focus`、`online` 监听——WS 未处于 OPEN 或距上次 pong 已超时，立即关闭旧连接并重置退避重连；WS 为 OPEN 但心跳陈旧则立即发一次 ping。监听器生命周期跟随 WS 客户端实例，不重复注册。
- 连接恢复（`onopen`）后：重置退避，并按最新访问令牌刷新当前用户（遇 401 走共享刷新重试，契约 rest §1）；服务端重推 `snapshot` 与一次 td_recent；前端按快照领域分发到各 store（幂等覆盖，并清 pending），并按 §5 第 26 条完成数据面恢复——已初始化 / 活跃的 REST 基线重拉并清旧错（含行情源列表、策略列表、数据浏览器、系统设置、访问控制、监控历史 / 趋势、日志文件与内容、数据提供商 / 导入、交易数据页初始化、交易账户注册表等），通知基线补拉合并标未读且不补发旧即时提示，已打开日志 tail 重载补齐；交易数据基线（委托 / 成交 / 持仓 / 资金 / 统计，契约 rest §2.9）在 `td_recent` 补发后重拉（补发仅作加速、可为空，REST 基线为权威）。
- 连接状态提示沿用现有 AppShell/Topbar 行为；重连/静默刷新期间不强制跳登录页。服务端不因客户端心跳缺失踢线不变（§1）。
- 连接恢复收到 `snapshot` 后：若策略控制台仍打开，须重拉最新历史页并重新发送 `subscribe_strategy_output`（旧连接的策略输出订阅不延续）；`strategy_console_config` 由快照全量补齐。
- `system_alerts` 由 `snapshot` 的 `dztraderd.system_alerts` 全量恢复最近一份已发布载荷；该域没有 `td_recent` 式补发环，也不新增 REST 基线。
- 镜像不被前端本地缓存：断连期间错过的增量消息由重连后的 `snapshot` 全量补齐。交易记录不在镜像中：断连期间错过的交易事件由 td_recent 补发 + REST 基线重拉收敛（补发有界，基线是权威）。
- 既有退避重连、认证失效与普通关闭处理、恢复探活、令牌恢复与 `snapshot` + `td_recent` 语义保持（ADR 0094）；本次口径同步不新增、不修改任何帧类型、帧号或 payload 字段。

---

## 7. 已知差异与遗留

- 高频行情（tick/K 线）**不进** WS 镜像模型：镜像只服务低频状态/配置帧，高频走独立 msgpack 二进制通道（预留，未实现）。
- 历史消息 `rtn_process_control` 已删除：进程操作 pending 由 `process_status` 帧的 `event` 字段清理（契约 process）。
- 快照 `process_status` 域按帧层 RTN 序列化（`event` 缺失），与增量消息的 `event:null` 形状不同；前端对缺失与 null 均按自发状态处理（§2.2 形状注）。
- 交易记录（委托/成交/持仓/资金）**不镜像、不进 snapshot**（ADR 0043）：WS 只推增量交易事件（§2.5）与有界建连补发，记录基线一律由 REST 直查交易库（契约 rest §2.9）。
- 账户配置与细状态进镜像（`td_config` / `td_status`，§2.1/§2.2），随 #251 落地；账户配置页的账户注册表视角（跨网关账户全集 + 唯一性校验）经 REST 读端点提供（契约 rest §2.9），不走 WS。
