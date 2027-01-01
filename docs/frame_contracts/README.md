# 帧契约目录

本目录是 dztrader 进程间帧协议与 frontend↔dzweb 协议的**唯一语义真相源**。只规定协议，不约束内部实现。

## 目录地图

| 主题 | 描述 | 覆盖帧 | 类型层真相源 |
|------|------|--------|--------------|
| [general](general.md) | 通用规则 | 帧布局/传输与数据流（§4 链路形态）/请求响应总则 + `QUERY_FULL_SNAPSHOT` | `libs/strategy_api/include/dztrader/structs.h`、`types.h`、`libs/core/.../core_data_type.h` |
| [log](log.md) | 日志 | `SET_LOG_CONFIG`/`FLUSH_LOG`/`RTN_LOG_CONFIG` | `libs/platform/.../log_config.h` |
| [shm](shm.md) | SHM 通道配置 | `SET/RTN_EVENT_SHM_CONFIG`、`SET/RTN_MD_SHM_CONFIG`、`PRELOAD_EVENT/MD_SHM`、`UPDATE_SHM_EVENT/MD_SUBSCRIBER`、`REQUEST/RTN_MD_READER_REGISTER`、`REQUEST/RTN_MD_READER_UNREGISTER` | `libs/platform/.../shm_config.h` |
| [notify-ui](notify-ui.md) | UI 通知 | `NOTIFY_UI` | `libs/platform/.../notify_ui.h` |
| [process](process.md) | 进程 | `REQUEST_PROCESS_CONTROL`、`RTN_PROCESS_STATUS`、`SET/RTN_PROCESS_CONFIG`、`REQUEST/RTN_STRATEGY_REGISTER`、`SET/RTN_STRATEGY_CONSOLE_CONFIG`、`SHUTDOWN` | `libs/platform/.../process.h` |
| [auto-login](auto-login.md) | 自动登录/登出排程 | `SET/RTN_AUTO_LOGIN` | `libs/platform/.../auto_login.h` |
| [progress](progress.md) | 进度推送 | `RTN_PROGRESS` | `libs/platform/.../progress.h` |
| [sysmon](sysmon.md) | 系统监控 | `RTN_SYSMON_SNAPSHOT`、`SET/RTN_SYSMON_CONFIG`、`QUERY_SYSMON_CLOCK` | `libs/platform/.../sysmon.h` |
| [md-subscription](md-subscription.md) | 行情连接与订阅 | `REQUEST_MD_CONNECT/DISCONNECT`、`REQUEST_MD_SUBSCRIBE`、`QUERY/RTN_MD_SUBSCRIPTIONS`、`NOTIFY_MD_STARTED/STOPPED` | `libs/platform/.../subscription_manager.h`、`libs/core/.../core_struct.h` |
| [md-config](md-config.md) | 行情网关配置 | `SET/RTN_MD_CONFIG` | `libs/platform/.../ctp_md_config.h` |
| [md-status](md-status.md) | 行情网关状态 | `RTN_MD_STATUS` | 发送方进程（CTP：`apps/ctp/md/md_state.h`） |
| [account-status](account-status.md) | 账户登录状态 | `ACCOUNT_STATUS`/`TD_QUERY_ACCOUNT_STATUS` | `libs/strategy_api/include/dztrader/structs.h`、`libs/core/.../core_struct.h` |
| [webui-ws](webui-ws.md) | WebSocket 协议（含策略管理/控制台消息、`system_alerts` 镜像域） | frontend ↔ dzweb 的 WS 信封、消息全集、前端行为义务 | `apps/webui/ws_controller.*` |
| [rest](rest.md) | REST API（含策略管理与控制台端点） | frontend ↔ dzweb 的 REST 端点与帧联动 | `apps/webui/*_controller.h` |
| [td-order](td-order.md) | 交易委托请求与撤单 | `TD_ORDER_REQ`/`TD_ORDER_CANCEL_REQ`（basic 帧）；`TD_BATCH_CANCEL_REQ`/`_RSP`（JSON ext 帧） | `libs/core/.../core_struct.h`、`libs/platform/.../td_batch_cancel.h` |
| [td-data-sync](td-data-sync.md) | TD 数据同步 | `ORDER_REPORT`/`TRADE_REPORT`/`POSITION_INFO`/`TRADING_ACCOUNT`（账户级 seq/登录日装载/回补/重置/登录完成协议；dzweb 不保留记录镜像） | `libs/strategy_api/include/dztrader/structs.h` |
| [td-config](td-config.md) | 交易网关配置 | `TD_REQ_MODIFY_CONFIG`/`TD_RTN_CONFIG` | `apps/ctp/td/td_config.h` |
| [td-connection](td-connection.md) | 交易账户连接控制（登录/登出） | `TD_CONNECT`/`TD_DISCONNECT` | 本契约（JSON schema） |
| [td-status](td-status.md) | 交易网关状态 | `TD_RTN_STATUS` | `apps/ctp/td/td_state.h` |
| [td-account-ops](td-account-ops.md) | 出入金、改密与银行余额查询 | `TD_TRANSFER_REQ`/`TD_TRANSFER_RSP`/`TD_TRANSFER_RTN`、`TD_PASSWORD_UPDATE_REQ`/`TD_PASSWORD_UPDATE_RSP`、`TD_BANK_BALANCE_REQ`/`TD_BANK_BALANCE_RSP` | `libs/platform/.../td_account_ops.h` |
| [td-refresh](td-refresh.md) | 交易数据刷新请求 | `TD_REFRESH_REQ` | 本契约（JSON schema） |
| [td-risk-reject](td-risk-reject.md) | 风控拒绝通知 | `TD_RISK_REJECT` | `libs/platform/.../risk_reject.h` |
| [instrument](instrument.md) | 合约信息 | （无帧，DB 查询） | `libs/marketstore/.../instruments.h` |
| [strategy](strategy.md) | 策略帧、策略逻辑持仓镜像与同步、本地调度与策略 I/O 持久化/控制台 | `UI_INPUT`/`OUTPUT_UI`/`SET_LOGICAL_POSITION`/`RTN_LOGICAL_POSITIONS`/`SCHEDULE` | `libs/strategy_api/.../structs.h`、`libs/core/.../core_struct.h` |

## 阅读顺序

先读 [general](general.md)（总则），再按需读各契约。每份契约只写与总则不同的部分；跨契约引用格式：《帧契约：\<主题\>》§N（**禁止以行号引用契约**，见 general §11.2）。

**按节取契约用 `scripts/contract_slice.py`**（#309 AC4）：`python3 scripts/contract_slice.py sysmon §2.9` 输出该节（`--children` 含子节、`--list` 列出全部契约的编号标题）。不要用 `sed -n` 按行号分页——行号在每次改契约后即失效（sysmon.md 已 770+ 行 / 105 KB）。

## 单一真相源原则

| 内容 | 真相源 | 契约角色 |
|------|--------|----------|
| 帧号、帧头布局 | `types.h` / `core_data_type.h` / `structs.h` | 引用，不抄写 |
| struct payload 字段 | 对应头文件（`structs.h`/`core_struct.h`/`platform/*.h`） | 引用，不抄写字段表 |
| JSON payload schema 与校验语义 | **本目录对应契约** | 唯一定义处；代码校验函数引用契约 |
| WS/REST 协议 | 契约 webui-ws 与 rest | 唯一定义处 |

## 范围与遗留

- 本目录覆盖事件通道的低频控制/配置/通知帧。
- 策略帧契约已收录（见 [strategy](strategy.md)）；`OUTPUT_UI` 已有消费方（dzweb 控制台订阅转发 + 主进程持久化策略 I/O 到策略库，契约 strategy / 契约 rest §2.14）；`SET_LOGICAL_POSITION` 由 master 与 dzweb 直接消费（master 维护策略逻辑持仓镜像并经 `dztrader::FRAME_RTN_LOGICAL_POSITIONS` 全量回帧，dzweb 直收原始帧 + 启动同步屏障），评估结果经 WS `system_alerts` 镜像域出口（契约 webui-ws §2.6）、无新增 REST 端点；策略管理 REST/WS 已按契约登记并落地（#1006–#1013），待实现符号标注仍仅余 general 的 planned_widget 标注（#246）。
- **未覆盖**（后续独立契约）：交易帧的其余部分——生命周期通知 `dztrader::FRAME_NOTIFY_TD_STARTED`/`dztrader::FRAME_NOTIFY_TD_STOPPED`（进程级）与 `dztrader::FRAME_NOTIFY_TD_CONNECTED`/`dztrader::FRAME_NOTIFY_TD_DISCONNECTED`（账户级，`instance_id` = 账户 ID）（其余交易帧均已收录：委托见 td-order、账户登录状态见 account-status、TD 推送见 td-data-sync、配置见 td-config、连接控制见 td-connection、状态见 td-status、风控拒绝见 td-risk-reject、出入金与改密见 td-account-ops、交易数据刷新见 td-refresh）；行情/交易数据帧（`TICK`）、`SYS_SCHED`（帧已移除，见 general §10）。

## 变更流程

修改契约必须执行 [general §11.3](general.md) 的变更 checklist（platform 头文件、帧号登记、dzweb 领域服务、前端、测试、契约 webui-ws 与 rest 映射表同步检查）。
