# dztd_ctp（交易网关）架构设计

本文档描述 dztd_ctp 交易进程的架构设计与核心机制。要点：**一进程管理多账户**（每账户一组 CTP API + SPI），仅事件通道（无行情通道），登录流程含认证 / 结算确认 / 合约加载，查询受 CTP 流控约束。

## 并发与调度

### 线程划分

**主线程**：承载全部逻辑——处理各账户 SPI 转发的事件、处理 event 通道帧、驱动定时任务，集中管理全部账户会话。

**账户 SPI 回调线程**（CTP SDK 内部，每账户一个）：交易回调（`OnRtnOrder` / `OnRtnTrade` / `OnRspQry*` 等）打包入共享事件队列，转发主线程。N 个账户即 N 个 SPI 线程，均写入同一队列。

### 事件汇入：单队列 + 单信号量

- 进程内只创建一个命名信号量，共享事件队列和 event 通道共用它；主线程一次唤醒即可同时响应两类事件源，定时调度复用它的超时等待。
- 共享事件队列为**多写者单读者**模型：N 个账户 SPI 线程写入（进程内互斥锁保护），主线程独占读取。
- 实时写入优先于后台维护：两者竞争时，实时写入优先，后台维护不得长时间占用。

### 定时调度机制

- 定时器队列是**定时调度的核心宿主**，承载全部延时 / 周期任务（固定时间点、固定时间间隔），如自动登录 / 登出排程（契约 auto-login）。
- **内置默认排程**：日盘 `08:45→15:45`、夜盘 `20:45→02:33`，`enabled` 默认开启，装好即按此节奏自动登录 / 登出。默认表定义在 `apps/ctp/common/default_auto_login.h`（与行情网关共用同一处定义、各取自己那份，避免两边漂移）；平台层配置类只接受调用方注入的默认表，不知道 CTP 时刻。
- **空表 = 未配置，不是清空**：配置文件缺 `auto_login` section、或 `schedules` 为空数组时，网关归一为上述默认表并材料化到配置文件（内存 / 上报 / 文件三者恒等）；**关闭自动登录只能用 `enabled=false`**，删空时段表达的是"恢复默认"。运维写入自定义排程后以配置为准，不再回落到默认表。完整语义见契约 auto-login「持久化与默认值」。
- 复用主循环信号量的超时等待按点唤醒，无独立线程。
- 无到期定时器时不设超时，仅由事件唤醒，CPU 接近零。
- 所有定时任务共享同一宿主机制，不各自开辟独立线程或单独轮询。

## SHM 通道

仅事件通道，无行情通道。

### event 通道：多写者模型

- 写入端由**进程锁（崩溃安全）**保护跨进程写入互斥。
- 进程内读取与写入均由主线程独占，读取端无锁；跨进程读写安全由通道内建发布机制保证：帧完整写入后才原子发布写位置，读取只消费已发布的帧。
- 维护为**被动响应**：按到达帧处理，无独立定时维护。
- **被动预加载**：收到 `PRELOAD_EVENT_SHM` 广播后执行。

## 会话组件拆分（#972 / ADR 0089）

`AccountSession` 按 [ADR 0089](../adr/0089-td-account-session-responsibility-split.md) 拆为六个职责子组件，分六批行为等价迁移落地（#974 `FundOperations` → #975 `PersistCoordinator` → #976 `PositionBook` → #977 `QueryChannel` → #978 `LoginFlow` → #979 `OrderManager`）。六个组件都是普通具体类（无虚接口、无运行时多态、无事件总线），各自拥有状态与实现，构造时按需注入共享会话事实与兄弟组件引用；跨组件调用走公开窄接口或由组合根显式编排，新增的每事件路径不引入 `std::function`、堆分配或容器查找（既有 notify / 工厂回调缝沿用，ADR 0089 决策 3）。

### 组件职责边界

| 组件 | 实现文件 | 职责边界与自有状态 |
|---|---|---|
| `LoginFlow` | `apps/ctp/td/td_login_flow.h`、`apps/ctp/td/td_login_flow.cpp` | CTP API / SPI 生命周期、状态机推进、认证 / 登录 / 结算确认 / 合约加载 / 持仓聚合 / 持仓明细（best-effort）/ 资金 / 结算单查询与登录收尾、相关看门狗与失败出口；负责「何时进入 Ready」及断线 / 登出时的阶段清理（`disconnect()` 依次清理各兄弟组件）。自有 `TdSpi`、连接参数、登录链定时器与超时、结算确认重试 / 代际、结算单正文分片、`sync_instruments_`。 |
| `QueryChannel` | `apps/ctp/td/td_query_channel.h`、`apps/ctp/td/td_query_channel.cpp` | `QueryPacer` / `QueryLane`、全部 `ReqQry*` 的发送节奏 / 在途 / 超时 / 重试与失败退避、运行期资金刷新与转账流水查询通道（含置脏合并、退避与超时）；响应数据解析与领域状态归各自组件。自有 `QueryPacer` / `QueryLane`、查询代际、各查询在途 `request_id` 与定时器。 |
| `OrderManager` | `apps/ctp/td/td_order_manager.h`、`apps/ctp/td/td_order_manager.cpp` | 下单校验与规划、单笔 / 批量撤单、委托 / 成交 / 错误回报、重放过滤、父单聚合、成交均价、合规计数与暂停交易、回放缓冲、`OrderRef` 映射与会话坐标；发起预冻结 / 释放并消费持仓变更。自有 `OrderRefMap`、`session_front_id_` / `session_session_id_`、`ReportFilter`、`OrderTradeAvgTracker`、`ComplianceStats`、`trading_paused_`、待推队列与回放缓冲。 |
| `FundOperations` | `apps/ctp/td/td_fund_operations.h`、`apps/ctp/td/td_fund_operations.cpp` | 出入金、改密、银行余额、银行发起 / 冲正回调的请求、在途表、去重、结果帧、通知与密码回写；不承载查询通道与订单状态。自有改密 / 出入金 / 银行余额在途表与去重集合、银行事件去重、余额超时定时器、`login_password_sync_`、`query_dirty_`。 |
| `PositionBook` | `apps/ctp/td/td_position_book.h`、`apps/ctp/td/td_position_book.cpp` | `PositionHolding` 集合、预冻结 / 释放与冻结对账、聚合持仓查询累加器、持仓明细查询累加 / 对账 / 降级、持仓基准就绪、持仓重建、跨日持仓迁移与查询重试 / 超时状态。自有 `holdings_`、基准就绪 / 查询在途 / 重试与超时状态、`position_query_ok_` 与未知方向粘滞。 |
| `PersistCoordinator` | `apps/ctp/td/td_persist_coordinator.h`、`apps/ctp/td/td_persist_coordinator.cpp` | 两个 `PersistWriter` 的写入路由（`persist_order` / `persist_trade` / `persist_position` / `persist_position_rebuild` / `persist_trading_account` / `persist_settlement_statement` / `persist_transfer_serial`）、登录 flush 屏障、合约装载批量缓冲、登录日装载读取（`read_day_load`）与写入器生命周期配合；保留 `PersistWriters` 的外部所有权（只持引用）。自有合约待写缓冲 / 上限与只读连接提供者。 |

### 依赖方向与共享会话事实

组件间依赖单向、无环，均不存 `AccountSession*` 回指：

- 组合根 `AccountSession` 持有全部六个组件；组件边如下：
  - `LoginFlow` → `FundOperations`、`PersistCoordinator`、`QueryChannel`、`OrderManager`、`PositionBook`（均持引用）。
  - `OrderManager` → `PersistCoordinator`、`QueryChannel`（持引用）；`PositionBook&` 只作方法参数（`place_order` / `on_rtn_order` / `on_rtn_trade` / `on_rsp_order_insert` / `on_err_rtn_order_insert` / `replay_buffered_reports`），不存成员——头文件只前向声明 `PositionBook`，源文件才取完整定义。
  - `PositionBook` → `PersistCoordinator`、`QueryChannel`（持引用）；`ReportFilter` 只作只读方法参数（`handle_query_response` / `apply_position_query`），不持成员——由 `LoginFlow` 传入 `order_manager_.report_filter()`。
  - `FundOperations`、`QueryChannel`、`PersistCoordinator` 不持其它组件引用；`FundOperations` 的 `session_session_id` 是只读引用，由组合根绑定 `order_manager_.session_session_id()`（装配期绑定，不构成组件所有权边）。
- 头文件 include 与依赖同向：只有 `td_login_flow.h` 包含全部其余五个组件头；`OrderManager` / `PositionBook` 各自包含其依赖的 `PersistCoordinator` / `QueryChannel` 头；`td_order_manager.h` 不包含 `td_position_book.h`，`td_position_book.h` 不包含 `td_order_manager.h`。
- 成员声明 / 初始化顺序为 `persist_` → `query_channel_` → `order_manager_` → `fund_ops_` → `position_book_` → `login_flow_`，析构逆序；`fund_ops_` 与 `login_flow_` 绑定的引用都在其前构造。

**共享会话事实**仍由组合根持有（20 个 `_` 后缀成员），只以引用 / 指针注入需要的组件，不复制状态：`account_id_`、`account_display_name_`、`event_writer_`、`timer_queue_`、`notify_`、`api_`、`state_machine_`、`rules_snapshot_`、`retired_rules_snapshot_`、`request_id_`、`trading_day_`、`seq_counter_`、`unknown_enum_counts_`、`unknown_enum_last_report_s_`、`finalizer_`、`instrument_exchange_map_`、`alive_token_`、`generation_`、`broker_id_`、`password_`（共 20 项）。注入去向：

| 共享事实 | 注入去向 |
|---|---|
| `account_id_`、`notify_` | 六组件全部 |
| `account_display_name_` | `LoginFlow`、`FundOperations` |
| `broker_id_` | `LoginFlow`、`QueryChannel`、`OrderManager`、`FundOperations` |
| `password_` | `LoginFlow`（`password`）、`FundOperations`（`login_password`） |
| `event_writer_` | `OrderManager`、`FundOperations`、`PositionBook`；组合根自身写 `dztrader::FRAME_TRADING_ACCOUNT` 帧 |
| `timer_queue_` | `LoginFlow`、`QueryChannel`、`FundOperations`、`PositionBook` |
| `api_` | `LoginFlow`（负责创建 / 释放）、`QueryChannel`、`OrderManager`、`FundOperations`、`PositionBook` |
| `state_machine_` | `LoginFlow`、`QueryChannel`、`OrderManager`、`PositionBook`；`FundOperations` 只读 |
| `finalizer_` | `LoginFlow`、`PositionBook` |
| `trading_day_` | `LoginFlow`、`OrderManager`、`FundOperations`、`PositionBook`、`PersistCoordinator` |
| `request_id_` | `LoginFlow`、`QueryChannel`、`OrderManager`、`FundOperations` |
| `seq_counter_` | `OrderManager`、`PositionBook` |
| `generation_`、`alive_token_` | `LoginFlow`（可写）、`QueryChannel`、`FundOperations`、`PositionBook` |
| `instrument_exchange_map_` | `LoginFlow`（装载写入）、`OrderManager`（只读）、`PositionBook`（只读） |
| `rules_snapshot_`、`retired_rules_snapshot_` | `LoginFlow` 只读消费 `rules_snapshot_`；`retired_rules_snapshot_` 仅组合根持有，规则变更时由 `set_trading_rules` / `rebuild_instrument_rules` 双缓冲重挂 `InstrumentBrief::resolved_rules` |
| `unknown_enum_counts_`、`unknown_enum_last_report_s_` | `OrderManager`、`PositionBook`（按值传入 `kUnknownEnumReportIntervalS`） |

组合根负责跨域编排（ADR 0089 决策 3），典型路径：

- `on_rsp_user_login`：`login_flow_.on_rsp_user_login` 判定需日初基准后，按 `set_trading_day` → `order_manager_.load_trading_day_baseline()` → `login_flow_.finish_login` 顺序执行；交易日解析 / 拒绝归 `LoginFlow`，基准应用归 `OrderManager`。
- `set_trading_day`：`order_manager_.on_trading_day_update` → 写共享交易日 → `position_book_.on_day_switch`。
- `on_rsp_error`：先让 `fund_ops_` 处理改密 / 出入金 / 银行余额三类在途错误并应用脏标记，未消费再按 `query_channel_` 在途 `request_id` 路由到 `LoginFlow` / `PositionBook` / 组合根的资金与流水处理。
- `apply_fund_dirty`：消费 `fund_ops_.take_query_dirty()`，依次置脏 `query_channel_` 的资金刷新与转账流水查询。
- `on_rsp_qry_trading_account`：响应经 `apply_trading_account_row`（资金行唯一写入点——以 `position_book_.query_ok()` 守卫，取 `seq_counter_`、写 `dztrader::FRAME_TRADING_ACCOUNT` 帧、交 `persist_.persist_trading_account`）写库 / 推帧；登录分支在 `is_last` 时再交 `login_flow_.on_login_account_query_last` 收口。
- `place_order` / `on_rtn_order` / `on_rtn_trade` 等入口把组合根的 `position_book_` 作为参数传给 `OrderManager`；`on_rsp_qry_investor_position` 适配器转发 `LoginFlow`，由 `LoginFlow` 经 `PositionBook::handle_query_response(f, order_manager_.report_filter())` 收口并在成功后发起资金查询。

### `AccountSession` 的最终定位

- **公开入口转发**：`open` / `disconnect` / `place_order` / `cancel_order` / `cancel_parent_legs` / `cancel_orders_batch` / `request_password_update` / `request_transfer` / `request_bank_balance` / `request_fund_refresh` / `set_trading_paused` / `set_compliance_config` / `set_sync_instruments` 等公开方法与测试入口（`*_for_test`）保留原签名并薄转发到对应组件；公开 C API、帧与通知语义不变。
- **CTP 回调适配器**：全部 `on_*` 入口保留在 `AccountSession`——多数直接转发给 `LoginFlow` / `OrderManager` / `FundOperations`，部分在边界做 `try/catch` 并调用 `apply_fund_dirty()`（`FundOperations` 回调），`on_rsp_user_login` / `on_rsp_error` / `on_rsp_qry_trading_account` / `on_rsp_qry_transfer_serial` 等保留跨域编排。
- **组合根**：持有并装配六个组件与 20 个共享会话事实；管理规则快照双缓冲（`set_trading_rules` / `rebuild_instrument_rules`）；成员声明 / 初始化顺序保证引用绑定。
- **跨域编排**：承担上节所列跨组件顺序与路由（登录收尾 / 日切 / `OnRspError` / 资金脏标记 / 资金行写入），不引入事件总线或异步队列。
- **不再持有领域状态**：最终 26 个成员 = 6 个组件实例 + 20 个共享会话事实；订单、查询、资金、持仓、持久化各自的在途表 / 缓冲 / 定时器 / 领域状态都在对应组件内。

### 拆分前后对比

拆分前基线 `98de6ef5`（六批迁移前），拆分后 `e699f5ea`（#979 squash、六批全部落地）。成员口径 = `AccountSession` 顶层带 `_` 后缀的成员字段（不含成员函数、静态常量与嵌套 struct 字段）；行数口径 = `wc -l`（可用 `git show <sha>:<path>` 复核）。

| 指标 | 拆分前（`98de6ef5`） | 拆分后（`e699f5ea`） | 变化 |
|---|---|---|---|
| `AccountSession` 成员数 | 116 | 26（6 组件成员 + 20 共享会话事实） | −90 |
| `apps/ctp/td/td_account_session.h` 行数 | 1828 | 842 | −986 |
| `apps/ctp/td/td_account_session.cpp` 行数 | 6075 | 1022 | −5053 |

注：拆分前成员数以 `98de6ef5` 头文件顶层字段实数为准（116）；#972 各批交接记录里的 111 来自旧计数脚本，该脚本漏计 5 个顶层字段（`account_state_cb_`、`login_password_sync_`、`read_db_provider_`、`order_action_ref_`、`query_lane_timer_deadline_`），拆分后 26 不受影响（= 6 个组件实例 + 20 个共享会话事实）。

拆分后六组件文件行数（`e699f5ea`，头文件 + 源文件）：`LoginFlow` 542 + 1435、`QueryChannel` 206 + 473、`OrderManager` 514 + 1824、`FundOperations` 340 + 1322、`PositionBook` 338 + 682、`PersistCoordinator` 174 + 181。

## 会话与账户

### 多账户会话模型

- **零账户运行**：账户是交易接口内部的配置项（持久化在本进程配置文件，契约 td-config §6）；接口生命周期由交易账户页显式管理（动态创建 / 启动 / 移除，ADR 0053），进程可在没有任何账户时启动与运行，等待后续添加账户。
- **生命周期的平台侧归属**：动态注册 / 移除由 master 的进程配置驱动（契约 process / rest §2.10），本进程不感知自己是被 REST「添加交易接口」动态创建，还是由 `dztraderd.json` 预注册——两条路径的启动行为一致（配置文件缺失 → 默认值自愈；首帧 `report_full_snapshot` 提供零账户配置快照）。移除接口前平台要求账户已清空（`gateway_has_accounts`），本进程只按 `RemoveAccount` 删除自身配置条目。
- 一进程多账户：每账户一个 CTP Trader API + SPI + `AccountSession`（组合根：持有 `TdStateMachine` 独立状态机实例、`account_id_` 等共享会话事实与六个职责子组件，见上节《会话组件拆分（#972 / ADR 0089）》）。
- **账户隔离**：账户级 `instance_id` = 账户 ID（全局唯一，跨全部接口类型，总则 §5），不携带进程名；状态、进度、回报按账户隔离，单账户失败不影响其他账户。
- 主线程集中管理全部账户会话，状态机不依赖 CTP SDK、可独立测试。

### 登录流程

实现主体在 `LoginFlow`（`apps/ctp/td/td_login_flow.h` / `apps/ctp/td/td_login_flow.cpp`）：CTP API/SPI 生命周期、状态机推进、看门狗与失败出口、断线 / 登出清理；`AccountSession` 保留 `open` / `disconnect` 转发与 `on_rsp_user_login` 的交易日 / 日初基准 / 登录收尾跨域编排。

连接 → 认证（`ReqAuthenticate`）→ 登录（`ReqUserLogin`）→ 结算确认（`ReqSettlementInfoConfirm`）→ 合约加载（`ReqQryInstrument`）→ 持仓聚合 / 持仓明细（`ReqQryInvestorPositionDetail`，仅有持仓时追加，best-effort 非致命）→ 资金查询 → 结算单查询（`ReqQrySettlementInfo`，状态 `QueryingSettlement`，9/10「查询结算单...」）→ Ready。状态保护：仅特定状态可发起下一步；合约加载受流控约束重试。

- **登录链失败不在同一次链内自动重试；排程在下一个登录时刻自动恢复**（#406 → #791）：认证失败停在 `AuthFailed`、登录失败停在 `LoginFailed`、结算确认失败停在 `SettlementConfirmFailed`、合约加载失败停在 `InstrumentsLoadFailed`、持仓基准查询失败停在 `PositionQueryFailed`（#494 / #495 / #496 / #790 起五段都不再回退；**结算确认超时是例外**——超时重发一次后继续登录并置「结算单未确认」标记，见下）。#791 起排程把停在失败态的账户视为「未登录」，在**下一个登录时刻**对它们自动执行既有恢复两段式「先 `disconnect_account_by_id`（推 Idle / Offline、销毁会话）再 `connect_account_by_id`」（`recover_failed_login_sessions`，`apps/ctp/td/td_api_scheduled.cpp`）。判定拆成两个独立判据而不是改「是否已登录」的口径：登录时刻/登出时刻仍走共享排程真相源（`apps/ctp/common/trading_calendar.h`），**登出判据保持「存在任意会话」**（失败态会话也要在登出时刻清理），恢复另用「存在失败态会话」判据走 `evaluate_td_sched_decision` 的 `Recover`（`apps/ctp/td/td_api_pure.cpp`）——**不是**把 `is_logged_in` 改成「会话就绪」直接喂原评估器。进行中（连接中 → 收尾查询）与就绪会话不打断，**不做周期性定时重试、不加失败计数器**——排程每天多个登录时刻本身就是重试节奏。柜台锁号（`ErrorID` = 75 / 143 / 4060）命中时置进程级标记并**停止自动登录与自动恢复**，只能人工处理（契约 td-connection「登录失败自动恢复 / 柜台锁号停止重试」）。失败后账户在帧侧仍显示 `LoggingIn`（`account_state_of` 把链上全部中间态与五个失败态都映射为 `LoggingIn`）；手动恢复路径 = 先登出、再登录（ADR 0051 决策 4）——md 侧有 `can_login()` 重登能力（契约 md-status 失败语义），td 手动登录仍只在完全未登录时可用（失败态需先登出），自动恢复由排程承担。
- **登录失败停在 5/10 并上浮**（#407 → #495）：五条失败路径（柜台拒绝 / 交易日无效 / 当日基准装载失败 / 登录超时 / **发送被拒**）统一经 `notify_login_failed()` 出口——先 `on_login_failed(code, message, error_id)` 转状态（停在 `LoginFailed`，5/10「登录失败」，**不回退**到 `Authenticated`(4) 或 `Connected`(2)）并写 `last_error`，再以 `dztrader::NotifyLevel::Error` + 常驻 toast（`popup=true`）推送 `NOTIFY_UI`。正文带上**具体场景**，不用状态机的通用文案「交易登录失败」——只说失败不说原因，用户拿不到可用信息；超时用「交易登录超时」前缀（与 `auth_failed_message` 同构，ADR 0059 决策 5）。文案构造在 `login_failed_message(code, reason, lockout)`（纯函数可单测；`lockout` = 命中柜台锁号三码，命中时改说「已停止自动重试，需人工检查配置」，#808）。段内原因码五种：`login_rejected`（带 CTP `error_id`；缺 `rsp_info` 时 `-1`）/ `login_timeout` / `login_parse_error`（交易日无效或响应缺登录数据）/ `day_load_failed` / `login_send_failed`（`ReqUserLogin` 返回非 0，非柜台裁决）。状态机拒绝转移（非 `LoggingIn`，如前置已断线或已登出）时不推送，避免推一条对不上界面状态的告警。
- **登录链后段失败同样必须让用户看得见，且停在自己那一段**（#488 + #496 + #790）：结算单确认失败停在 `SettlementConfirmFailed`（7/10「结算单确认失败」）、合约加载失败停在 `InstrumentsLoadFailed`（8/10「合约加载失败」）、持仓基准查询失败停在 `PositionQueryFailed`（8/10「持仓查询失败」）——#496 之前结算/合约两者都回滚到 `LoggedIn`（6/10「已登录」），**和「登录成功、正在初始化」是同一个状态**，前端无法区分；#790 之前持仓查询失败停在 `LoadingInstruments`（看起来仍在初始化）、不写原因。失败出口统一：`notify_settlement_confirm_failed(code, reason, error_id)`（结算确认**柜台明确拒绝** / 经 `OnRspError` 拒绝 / 发送被拒 → `settlement_rejected`）、`notify_instruments_load_failed(code, reason, error_id)`（合约查询发送被拒 / `on_rsp_error` 的合约错误响应 / 合约加载 `is_last` 带错误 → 同为 `instruments_rejected`；查询超时无响应（默认 5 分钟）→ `instruments_timeout`）与 `notify_position_query_failed(code, reason, error_id)`（发送被拒 / `OnRspError` / `is_last` 带错误（`rsp_info` 存在且 `ErrorID != 0`）/ 未知持仓方向 → `position_rejected`；单次尝试 5 分钟超时 → `position_timeout`；缺 `rsp_info` 按无错误处理，不是失败——#885）。三个出口都是：先取消对应定时器，再转状态（含写 `last_error`），再以 `dztrader::NotifyLevel::Error` + 常驻 toast 推送，正文 = 具体场景 + 「本次登录不再重试，下一个登录时刻将自动登出重登」（#791 起恢复由排程自动执行，#808 文案与行为对齐；该承诺以自动登录排程启用为前提——排程关闭时没有「下一个登录时刻」，恢复需人工登出重登），由纯函数 `settlement_confirm_failed_message()` / `instruments_load_failed_message()` / `position_query_failed_message()` 构造。此前结算/合约两处状态机的 `TdNotification` 在**全部 5 个调用点被丢弃**，失败完全无痕（与 #407 修的是同一类缺陷，只是位置在登录链后段）。状态机拒绝转移（非 `Confirming` / 非 `LoadingInstruments`）时同样不推送。
- **结算确认有 60 秒看门狗，超时后重发一次**（#488 / #790）：柜台不回 `OnRspSettlementInfoConfirm` 时状态机会停在 `Confirming`（7/10）——定时器（`kSettlementConfirmTimeout`）到期**不再判失败**，而是保持 `Confirming` 重发一次（`kSettlementConfirmMaxAttempts = 2`，重新武装看门狗）；两次尝试均无响应时调用 `on_settlement_unconfirmed()`：继续登录（`Confirming` → `LoadingInstruments`）并在状态帧上置 `settlement_unconfirmed = true`，**不写 `last_error`、不弹失败 toast**（降级运行由状态帧标记表达，卡片与资金行状态列显示「结算单未确认」）。取值依据是实测：同一丢包前置上该响应耗时 13.5 s / 4.3 s，60 s 留 4.4 倍余量；但 2026-12-11 现场实测有 75–199 秒的迟到成功响应，单次看门狗必然误判。**迟到响应接受判据 = 会话代际 + 同一会话交易日**（不再用请求号）：同代际、状态仍为 `Confirming` 的成功响应被接受并推进登录链；响应 `ConfirmDate` 与会话交易日一致时正常收口，不一致或为空时只记 WARN 并照常接受（任一方为空视为可接受；`ConfirmDate` 语义待实机确认，严格丢弃会把夜盘登录误判成未确认）。只有柜台明确拒绝（响应 `ErrorID != 0` / 经 `OnRspError` 拒绝，错误码保留）才停 `SettlementConfirmFailed`。`ReqSettlementInfoConfirm` 返回非 0 也先转 `Confirming` 再发送，使「发送被拒 / 响应被拒」共用同一失败出口（此前只记日志，状态停在 6/10 且回调永不到来）。
- **结算单查询段没有失败态**（#739）：登录收尾最后的 `ReqQrySettlementInfo` 期间状态为 `QueryingSettlement`（9/10「查询结算单...」）；查询失败 / 超时**不中断登录**——只记 WARN + 一条 `popup=false` 的 `NOTIFY_UI` 通知（正文「结算单查询失败，不影响登录」），随后照常转 `Ready`。不写 `last_error`、不改变账户状态，`TD_FAILED_STATES` 不增加成员（契约 td-status §2.2/§2.5）。状态转移只有两跳：`LoadingInstruments -> QueryingSettlement`（发送时）、`QueryingSettlement -> Ready`（收口时，成功 / 失败 / 超时都走同一出口）。
- **连接超时不进失败态，且会拆除会话**（#495 / ADR 0059 决策 7）：30 秒未收到 `OnFrontConnected` 时状态机回 `Idle`（仍是 Offline 三态、仍是唯一允许直接发起登录的端点），`on_connect_timeout()` 写 `last_error.code` = `connect_timeout` 并推出 `NOTIFY_UI` 通知（`connect_timeout_message()`：账户保持在未登录、可直接重新登录——**不说**「本次登录不再重试，下一个登录时刻将自动登出重登」，那是链内失败的后果；连接超时回未登录可直接重发，不必等排程）。此前这条路径既不写 `last_error`、也**丢弃了状态机返回的通知**（`on_connect_timeout()` 的返回值未接），用户事后在卡片上看不到原因。通知沿用状态机的 ERROR + 常驻 toast（比 md 同路径的 WARN + 不出 toast 更醒目）：连接超时是用户主动发起登录后 30 s 无回应，值得打断；自动调度补登路径的连不上另有日志可查。给它失败态会把「从未连上」报成「登录中」，改变 `ACCOUNT_STATUS` 对策略侧的语义。**会话随后由主循环 sweep 拆除**（`reap_terminated_sessions()`，判据 = 状态回 `Idle`；不在定时器回调里自毁，那会在成员函数栈帧内 delete this）：不拆会让下一次 `TD_CONNECT` 被 `connect_account_by_id` 的幂等守卫静默跳过，而 `Idle` 下登出按钮又不可用，账户既登录不了也登不出。拆除走 `disconnect_account_by_id`（推终态 + erase），`last_error` 不在拆除时清空。
- **失败原因持久化**（#427 → #494，契约 td-status §2.5）：`RTN_TD_STATUS` 带 `last_error`（`code` / `message` / `error_id` / `timestamp`），前端在账户卡片持久展示「上次失败：原因（时间）」，并在 `last_error.timestamp` 变化时立即清登录 pending（不再等兜底超时）。清空时机：下一次登录尝试被受理、转 `Ready`；进入 `Idle`（登出）**不清空**——保留供回看。`code` 是机器码，展示层按 `message` 优先、空则按 `code` 映射中文，**不外泄**机器码。
- **状态帧自带 `account_id`**（#508）：`update_status` 是唯一写帧点，经纯函数 `td_status_payload_for` 取状态机快照的副本填上账户标识再序列化（不修改状态机自身状态）——状态机刻意不持有 account_id（per-account 实例由 `AccountSession` 管理），写帧点补一次即覆盖主循环 sweep / `report_state` / 快照三条路径。此前该字段恒为空串，而前端按「空 = 非法帧」整帧丢弃（契约 td-status §3 的自校验位点），导致交易日 / 登录时间 / 上次失败三处在 UI 上**从来不显示**，只有 `progress` 域（独立帧）正常。
- **合约加载与资金查询的看门狗必须覆盖流控重试**（#508）：`ReqQryInstrument` / `ReqQryTradingAccount` 返回 `-3`（流控）时只排 1.5 s 重试、**不武装** 5 分钟看门狗，持续流控会让账户永久停在 8/10（既不失败也不就绪、用户看到「加载合约…」无上限）。现由 `arm_instruments_load_watchdog()` / `arm_account_query_watchdog()` 收口：**幂等**——看门狗量的是「这一整段加载/查询过程」的总时长，流控重试不续命，所以每条重试路径都武装也不会把 deadline 往后推。
- **认证失败停在 3/10 并上浮**（#489 并入 #494）：`AuthFailed` 是第一个落地的失败态（ADR 0059 决策 1）——认证被拒 / 10 秒超时都停在 3/10「认证失败」，**不回退**到 `Connected`（2）；段内原因进 `last_error`（`auth_rejected` 带 CTP `error_id` / `auth_timeout` 的 `error_id` 为 0）。两处调用点（`on_rsp_authenticate` 的失败分支与 10 秒超时定时器回调）此前**丢弃状态机返回的通知**，账户静默停在 2/10；现在统一经 `notify_auth_failed()` 出口：转状态（含写 `last_error`）+ `dztrader::NotifyLevel::Error` 常驻 toast。超时与柜台拒绝同等对待（ADR 0059 决策 5），只靠 `code` 区分。文案由纯函数 `auth_failed_message(code, reason, lockout)` 构造（#808 起锁号三码命中改说「已停止自动重试，需人工检查配置」）。另两段失败态（`SettlementConfirmFailed` / `InstrumentsLoadFailed`）由 #496 补齐、持仓基准查询失败态（`PositionQueryFailed`）由 #790 补齐，五条路径都不再回退。
- **手动登录/登出入口**（#409 / ADR 0051，契约 td-connection）：恢复路径 = **先登出、再登录**（#406 拍板；#791 起下一个登录时刻由排程自动执行该两段式，柜台锁号三码命中则停止自动恢复）。`TD_CONNECT` / `TD_DISCONNECT` 由 dzweb 生产：REST `POST /api/td/accounts/{account_id}/login|logout`、WS `td_connect/td_disconnect`（守卫 = admin + 账户注册表解析网关 + 网关 Running + 写通道）；前端账户行内「登录 / 登出」双按钮。**登录仅在完全未登录（progress 到 min）可用；登出在任意非未登录状态可用**（连接中/登录中/重连中/失败态/就绪 = 强制中断）。触及连接参数的 `UpdateAccount` 在有活跃会话时仍拒绝，提示「请先登出再修改配置」；只改 `account_name` 的改名不受此保护（ADR 0056 决策 3）——该提示现在可执行。
- **状态即时推送**（#409 补齐）：`RTN_TD_STATUS` / `RTN_PROGRESS` 不再只在启动快照与配置变更时推送——主循环每轮用 `td_status_publish_key`（`state` / `progress_current` / `date` / `login_time` / `last_error.timestamp`）对比上次推送，任一状态字段变化即推（`publish_changed_states()`）；新建会话与登出（会话销毁前）也各推一次终态。此前缺口正是 WebUI 的登录按钮 / pending 无法随登录结果翻转的原因，详见 `docs/frame_contracts/td-status.md` 触发场景 1。
- 本进程不发起柜台登出请求：用户的「登出」（任意非未登录状态可发）即彻底释放 CTP SDK API（直接断开），回 Idle；不存在"已登出、连接保留"的稳定状态（契约 td-connection）。
- 例外：若收到服务器主动登出的回调，状态已偏离预期，属异常情况，非本进程主动为之。此时保留前置连接，由自动调度重新登录恢复，并记录错误日志、上报告警，供排查。

### 账户改密（#931 / ADR 0086）

实现归 `FundOperations`（`apps/ctp/td/td_fund_operations.h` / `apps/ctp/td/td_fund_operations.cpp`）：请求构造、在途表、结果帧、通知与密码回写；`AccountSession` 只保留入口 / 回调适配与 `OnRspError` 路由的 `FundOperations` 分支。

- **入口与帧**：dzweb `POST /api/td/accounts/{account_id}/password` 写 `dztrader::FRAME_TD_PASSWORD_UPDATE_REQ`（JSON ext 帧、无 `instance_id`、按 payload `account_id` 路由；契约 td-account-ops）；td 结果写 `dztrader::FRAME_TD_PASSWORD_UPDATE_RSP`，dzweb 转发 WS `td_password_update_rsp`。改密两帧、出入金三帧与银行余额查询两帧均已接线；转账流水落库 / 运行期查询与历史视图已由 #933 / #935 交付（见《帧契约：TD 数据同步》§4.2、契约 rest §2.9.20）；银行发起 / 冲正回调事件（10 回调）已由 #936 交付（见「银行发起与冲正回调（#936 / ADR 0088 决策 4）」）。
- **请求校验**（`parse_td_password_update_req`，`td_api_pure`）：显式校验 `account_id` 非空且 ≤ 12 字节、`password_type` ∈ {`"U"`,`"A"`}、旧/新密码非空且各 ≤ 40 字节（CTP `PasswordType[41]`，不静默截断）、`request_id` 为 JSON 整数且 1..INT32_MAX、`"A"` 时 `currency_id` 非空且 ≤ 3 字节（`"U"` 时忽略）；未知字段忽略。解析失败或账户不在本进程配置：只记日志丢弃（不写帧、不通知）。已配置但无会话 / 会话未 Ready / CTP 同步返回非 0：写失败 RSP（`error_id=1`、可读中文 `error_msg`）并发失败 `NOTIFY_UI`。
- **CTP 调用与在途映射**：Ready 会话分配 `ctp_request_id = ++request_id_`，在会话在途表登记 `ctp_request_id → {平台 request_id, password_type, new_password, generation}`；`U` 调 `ReqUserPasswordUpdate`（`BrokerID`/`UserID=account_id_`/`OldPassword`/`NewPassword`），`A` 调 `ReqTradingAccountPasswordUpdate`（`BrokerID`/`AccountID=account_id_`/`OldPassword`/`NewPassword`/`CurrencyID`）。`OnRspUserPasswordUpdate` / `OnRspTradingAccountPasswordUpdate`（以及命中在途改密请求的 `OnRspError`）按 CTP `nRequestID` 查表回填平台 `request_id` 并清理项；成功 `error_id=0`、`error_msg=""`，失败 `error_id` 取 CTP `ErrorID`（或本地 1）、`error_msg` 转 UTF-8；未命中在途表（迟到/重复/非本会话）只记 WARN 丢弃，不写 RSP/不通知/不改状态。断线/重连生命周期清空在途表；带 `generation` 的项在响应对不上当前代际时同样按未命中处理。
- **U 成功同步（`TdApi::sync_account_password`）**：先 `password_ = new_password`（后续同会话断线重连与同进程内登出的重登 `ReqUserLogin` 用新密码）；再以候选配置（仅改该账户 `ext.password`）→ `validate` → `TdConfig::save` 原子落盘 → `config_ = 候选`；**不经过外部 `UpdateAccount` 的 Idle 状态保护、不调用配置上报、不广播 `RTN_TD_CONFIG`**。落盘失败：保留会话内存与进程内 `config_` 新密码、磁盘保持旧值、发 `NOTIFY_UI` ERROR（`account_id`、`popup=false`）「交易账户 {展示名} 登录密码已修改但本地配置未保存，请手工更新配置再重启」，改密结果仍为成功。`A` 成功不改会话/配置/不写文件。
- **结果与通知**：每次命中在途表的改密结果（成功/失败）写一条 RSP 并发一条 `NOTIFY_UI`（`account_id`、`popup=false`，进消息中心，不新增 toast 白名单）；文案含账户展示名与结果/原因（`error_msg` 优先，空则 `错误码 N`），不含任何密码。仅按 `request_id` 关联，`request_id=0` 不清前端 pending。
- **安全与已知边界**：密码只经 SHM 帧明文传输，不进日志/RSP/通知/WS；会话日志只记 `account_id`/`password_type`/`request_id`/`error_id`/`ret`。改密成功响应到达前柜台断开时，重连仍用旧密码并停在既有登录失败态（ADR 0086 决策 5）；真实柜台改密/断线行为保留为 #930 的 `⏳` 真机验证项。
- **测试接缝**：`td_api_pure_test` 覆盖请求校验表；`td_api_assembly_test`（真实 `TdApi` + 假 CTP 库）覆盖 U/A 成功与拒绝、`nRequestID` 回填和多请求关联、`OnRspError`、本地发送失败/未就绪、配置落盘失败（保留内存、磁盘旧值、错误通知、不广播 `RTN_TD_CONFIG`）、断线重连与同进程重登用新密码、未命中在途表丢弃；`FakeCtpBackend` 新增两类请求记录/返回码队列与两类 `OnRsp` 回调（仅测试端，不改生产接口）。

### 账户出入金（#932 / ADR 0087）

实现归 `FundOperations`：请求构造、在途表、去重、结果帧与通知；`AccountSession` 只保留入口 / 回调适配、异常边界与 `apply_fund_dirty`。

- **入口与帧**：dzweb `POST /api/td/accounts/{account_id}/transfer` 写 `dztrader::FRAME_TD_TRANSFER_REQ`（JSON ext 帧、无 `instance_id`、按 payload `account_id` 路由；契约 td-account-ops）；td 结果写 `dztrader::FRAME_TD_TRANSFER_RSP`（即时失败/拒绝）与 `dztrader::FRAME_TD_TRANSFER_RTN`（银行最终结果），dzweb 原样转发 WS `td_transfer_rsp` / `td_transfer_rtn`（帧转发、非镜像域、不进 snapshot/`td_recent`/`data_changed`）。
- **请求校验**（`parse_td_transfer_req`，`td_api_pure`）：显式校验 `account_id` 非空且 ≤ 12 字节（`InvestorIDType[13]`）、`trade_code` 仅 `"202001"`（入金/银行→期货）与 `"202002"`（出金/期货→银行）（`"204002"` 已删除）、`bank_id` 非空且 ≤ 3 字节（`BankIDType[4]`）、`bank_account` 非空且 ≤ 40 字节（`BankAccountType[41]`）、`bank_password`/`future_password` 非空且各 ≤ 40 字节（`PasswordType[41]`）、`currency_id` 可缺省（缺省/空串按 `"CNY"`，非空时 ≤ 3 字节 `CurrencyIDType[4]`）、`trade_amount` 有限且 > 0、`cust_type` ∈ {0,1}（缺省 0）、`request_id` 为 JSON 整数且 1..INT32_MAX；不静默截断，未知字段忽略。解析失败/字段非法/`request_id` 非正整数或账户不在本进程配置：只记日志丢弃（不写帧、不通知）。已配置但无会话 / 会话未 Ready / CTP 同步返回非 0：写失败 RSP（`error_id=1`、可读中文 `error_msg`，1 为 td 本地失败固定码）并发失败 `NOTIFY_UI`。
- **CTP 请求字段与在途映射**：Ready 会话分配 `ctp_request_id = ++request_id_`，在账户级短时在途表登记 `ctp_request_id → {平台 request_id, trade_code, trade_amount, bank_id, bank_account, currency_id, cust_type}`；`"202001"` 调 `ReqFromBankToFutureByFuture`，`"202002"` 调 `ReqFromFutureToBankByFuture`，请求字段填充 `TradeCode`/`BankID`/`BankBranchID`/`BrokerID`/`BrokerBranchID`/`TradeDate`/`TradeTime`/`TradingDay`/`LastFragment`/`SessionID`/`BankAccount`/`BankPassWord`/`AccountID`/`Password`/`UserID`/`CustType`/`CurrencyID`/`TradeAmount`/`RequestID=平台 request_id` 等；`BankBranchID`/`BrokerBranchID` 缺省 `"0000"`，`LastFragment=THOST_FTDC_LF_Yes`、`VerifyCertNoFlag=THOST_FTDC_YNI_No`、`BankPwdFlag`/`SecuPwdFlag=THOST_FTDC_BPWDF_NoCheck`，这些固定/默认字段与标志位的真机取值确认归 #930（`⏳`）。两方向 `OnRspFromBankToFutureByFuture` / `OnRspFromFutureToBankByFuture`（及命中在途出入金请求的 `OnRspError`）按 CTP `nRequestID` 查表回填；两方向 `OnRtnFromBankToFutureByFuture` / `OnRtnFromFutureToBankByFuture` 与 `OnErrRtnBankToFutureByFuture` / `OnErrRtnFutureToBankByFuture` 无 `nRequestID`：`RequestID` 回显值 > 0 时直接作为 `request_id`（在途表有唯一条目则一并清理；无在途项时按迟到结果处理，仍走重复终态去重、不影响任何 pending）；只有回显为 0/缺失时才按账户 + 业务键（`trade_code`/`trade_amount`/`bank_id`/`bank_account`/`currency_id`/`cust_type`）唯一匹配；仍无法唯一关联时写帧但 `request_id=0`（照常通知、不清任何在途/前端 pending）。在途项在终态结果（RSP 失败 / RTN / `OnErrRtn` 命中）后清理；断线/重连按会话生命周期清理。
- **RSP 仅失败、RTN 终态**：`OnRsp*` 的 `ErrorID == 0` 或响应缺失不写 RSP，继续等 RTN；`OnRsp*` 的 `ErrorID != 0`、`OnErrRtn*`、命中在途的 `OnRspError`、td 本地失败/拒绝才写 RSP；RSP/本地失败无 CTP 时间字段，`time` 恒 -1，RTN 的 `time` 取 `parse_ctp_time(TradeTime)`（-1=缺失/非法，0=午夜）。RTN 是银行权威最终结果：`error_id != 0` 或 `transfer_status == "1"`（`THOST_FTDC_TRFS_Repealed`，被冲正）为失败/被冲正，其余 `error_id == 0` 视为成功。每次最终结果（RSP 拒绝、RTN 成功/失败/被冲正、本地失败）由 td 发一条 `NOTIFY_UI`（`account_id`、`popup=false`，进消息中心，不新增 toast 白名单）；正文含账户展示名、方向（入金/出金）、金额、结果与可读原因（`error_msg` 优先，空则 `错误码 N`），不含任何密码。出入金响应/RTN/`OnErrRtn*` 置脏资金刷新（ADR 0055 保留），两方向均触发；本端出入金 RSP/RTN 结果被会话接受时同时置脏转账流水查询（#933，ADR 0088 决策 3，见《帧契约：TD 数据同步》§4.2）。
- **幂等与安全**：同一终态结果重复到达（重复 `OnRtn`/`OnErrRtn`/`OnRsp`）只记日志丢弃，不重复写帧、不重复通知；迟到且能匹配 `request_id` 的 RTN 仍写帧。td 在写 RSP/RTN 与通知前，把 CTP `ErrorMsg` 中出现的本次 `bank_password`/`future_password` 脱敏为 `******`（消费的密码只用于脱敏、不落日志；`OnRsp*`/`OnRtn*`/`OnErrRtn*`/`OnRspError` 均覆盖；脱敏后的 `******` 仍优先于空错误码兜底）。`bank_password`/`future_password` 只经 SHM 帧明文传输，不进日志/RSP/通知/WS/REST；日志只记 `account_id`/`trade_code`/`request_id`/`amount`/`error_id`/`ret`，禁止打印整 payload。真实柜台出入金与回调时序（含银行发起/冲正）保留为 #930 的 `⏳` 真机验证项。
- **测试接缝**：`td_api_pure_test` 覆盖 `parse_td_transfer_req` 校验表；`td_api_assembly_test`（真实 `TdApi` + 假 CTP 库）覆盖两方向发送、`nRequestID` 与 `RequestID` 回显/业务键关联、RSP 仅失败 / RTN 终态、`OnErrRtn*`、`OnRspError`、本地失败/未就绪、幂等与迟到、每次最终结果通知；`FakeCtpBackend` 补齐两类请求记录/返回码队列与两方向 `OnRsp`/`OnRtn`/`OnErrRtn` 回调（仅测试端，不改生产接口）。新接入的银行发起 / 冲正 10 回调经下节假 CTP / 装配与场景用例覆盖。

### 银行余额查询（#934 / ADR 0087 决策 4）

实现归 `FundOperations`：请求构造、单在途表、10 秒超时与去重、结果帧；`AccountSession` 只保留入口 / 回调适配与异常边界。

- **入口与帧**：dzweb `POST /api/td/accounts/{account_id}/bank-balance` 写 `dztrader::FRAME_TD_BANK_BALANCE_REQ`（JSON ext 帧、无 `instance_id`、按 payload `account_id` 路由；契约 td-account-ops）；td 结果写 `dztrader::FRAME_TD_BANK_BALANCE_RSP`，dzweb 转发 WS `td_bank_balance_rsp`（帧转发、非镜像域、不进 snapshot/`td_recent`/`data_changed`）。结果不落库、不进消息中心、不触发资金刷新、不发 `NOTIFY_UI`。
- **请求校验**（`parse_td_bank_balance_req`，`td_api_pure`）：显式校验 `request_id` 为 JSON 整数且 1..INT32_MAX、`account_id` 非空且 ≤ 12 字节（`InvestorIDType[13]`）、`bank_id` 非空且 ≤ 3 字节（`BankIDType[4]`）、`bank_account` 非空且 ≤ 40 字节（`BankAccountType[41]`）、`bank_password`/`future_password` 非空且各 ≤ 40 字节（`PasswordType[41]`）、`currency_id` 可缺省（缺省/空串按 `"CNY"`，非空时 ≤ 3 字节）、`cust_type` ∈ {0,1}（缺省 0）；不静默截断，未知字段忽略。解析失败/字段非法/账户不在本进程配置：只记日志丢弃（不写帧、不通知）。已配置但无会话 / 会话未 Ready / 本账户已有在途余额查询 / CTP 同步发送返回非 0：写失败 RSP（`error_id=1`、可读中文 `error_msg`、`time=-1`、两金额 null，回填 `request_id` 与银行字段），**不发通知**。
- **CTP 调用与三回调**：Ready 会话分配 `ctp_request_id = ++request_id_`（与出入金/改密共用 `request_id_` 计数器），调 `ReqQueryBankAccountMoneyByFuture(CThostFtdcReqQueryAccountField*, ctp_request_id)`，平台 `request_id` 写入 `f.RequestID` 供回显；`TradeCode="204002"` 等固定字段与 `RequestID` 回显归 #930 的 `⏳` 真机验证项。接通 `OnRspQueryBankAccountMoneyByFuture`（按 `nRequestID` 查在途表；未命中只记 WARN 丢弃；命中且 `ErrorID == 0` 或 `pRspInfo` 缺失**不定音、不写帧、保留在途**，继续等 OnRtn；命中且 `ErrorID != 0` 清理在途并写失败 RSP）、`OnRtnQueryBankBalanceByFuture`（`error_id = pNotify->ErrorID`；`error_id == 0` 时两金额取 `BankUseAmount`/`BankFetchAmount`、`time = parse_ctp_time(TradeTime)`；否则金额 null、`error_msg` 取 `ErrorMsg`；写 RSP 一次）、`OnErrRtnQueryBankBalanceByFuture`（无 `nRequestID`；`error_id = (pRspInfo && ErrorID != 0) ? ErrorID : 1`；`error_msg` 脱敏；`time=-1`；两金额 null；写失败 RSP 一次），以及命中在途余额请求的 `OnRspError`（写失败 RSP 并清理在途，与转账/改密同口径）；所有回调判空指针。
- **单在途与 10 秒超时**：每账户同时在途至多一笔（td 侧在途表）；10 秒超时清理在途并取消定时器、超时**不写帧**、记 WARN，之后可再次查询；断线/重连/会话 generation 变化同样清理在途。同一请求只写一次 RSP：已结算 `request_id`（> 0）记 64 条有界集合去重（重复回调只记日志丢弃）；`request_id=0` 时用内容键去重。
- **`request_id` 关联与 0 兜底**：`OnRtn*`/`OnErrRtn*` 回显 `RequestID > 0` 直接作 `request_id`（在途表有唯一条目则一并清理；无在途项按迟到结果处理）；回显 0/缺失时按业务键 `bank_id`/`bank_account`/`currency_id`/`cust_type` 在在途表唯一匹配；仍无法唯一匹配时仍写帧但 `request_id=0`。`bank_id`/`bank_account`/`currency_id` 回显优先在途项登记值、其次 CTP 回调字段。`OnRsp*`/`OnRspError` 按 CTP `nRequestID` 回填平台 `request_id`。
- **不占 QueryLane**：`ReqQueryBankAccountMoneyByFuture` 属 `ReqQuery*`（非 `ReqQry*`），**不进入** `QueryLane` / `ReqQry*` 查询通道、不占资金刷新或转账流水查询槽位；`td_query_lane` 不改。td 不落库（不写 `trade.db`/`platform.db`、不进资金表）、不置脏资金刷新或转账流水查询、不进消息中心、不发 `NOTIFY_UI`。
- **安全**：`bank_password`/`future_password` 只经 SHM 帧明文传输，不进日志/RSP/WS/REST；td 在写 RSP 前把 CTP `ErrorMsg` 中出现的本次两密码脱敏为 `******`（在途项存两密码仅用于脱敏）；RSP 不含任何密码字段。
- **测试接缝**：`td_api_pure_test` 覆盖 `parse_td_bank_balance_req` 校验表；`td_api_assembly_test`（真实 `TdApi` + 假 CTP 库）覆盖成功 `OnRsp(0)+OnRtn` 金额、`OnRsp` 错误、`OnErrRtn` 错误、本地未就绪/发送失败、单在途、`request_id` 回显/业务键回退/0 兜底、重复/迟到只写一次、密码脱敏、不落库/不刷新资金/不通知；`td_bank_balance_test`（会话层，`TdScenarioFixture` + 假 CTP 库）覆盖 10 秒超时清理后可重查、`OnRsp` 0 保留在途 / `OnRspError` 清理、迟到与 0 内容键去重、业务键唯一匹配、不占 QueryLane、空指针回调与断线清理；`td_events_test` 覆盖三新事件 `Field` 与释放；`FakeCtpBackend` 补齐 `ReqQueryBankAccountMoneyByFuture` 请求记录/返回码队列与三回调（仅测试端，`td_fake_ctp_lib_test` 覆盖默认 happy path 与回调注入）。真实柜台余额字段/币种/权限与返回时序保留为 #930 的 `⏳` 真机验证项。

### 银行发起与冲正回调（#936 / ADR 0088 决策 4）

实现归 `FundOperations`（`on_bank_transfer_rtn` / `on_bank_repeal_rtn` / `on_bank_manual_repeal_err` 等）：事件去重、置脏与通知；`AccountSession` 只保留 10 个回调适配转发并调用 `apply_fund_dirty`。

- **事件源与接线**：10 个无本地请求的 CTP 回调作为外部资金变化事件源全量接入——2 个银行发起（`OnRtnFromBankToFutureByBank`、`OnRtnFromFutureToBankByBank`）、6 个冲正结果（`OnRtnRepealFromBankToFutureByBank`、`OnRtnRepealFromFutureToBankByBank`、`OnRtnRepealFromBankToFutureByFuture`、`OnRtnRepealFromFutureToBankByFuture`、`OnRtnRepealFromBankToFutureByFutureManual`、`OnRtnRepealFromFutureToBankByFutureManual`）、2 个手工冲正错误（`OnErrRtnRepealBankToFutureByFutureManual`、`OnErrRtnRepealFutureToBankByFutureManual`）。`TdEventType` 按上述顺序追加 131–140；SPI 回调接线 → 事件队列 → td 会话收口（8 个 `OnRtn*` 空指针丢弃；2 个 `OnErrRtn*` 允许 `std::optional<CThostFtdcReqRepealField> req_repeal` / `rsp_info` 为空仍入队）。字段与编号清单见契约 td-account-ops「银行发起与冲正回调（#936 / ADR 0088 决策 4）」。
- **每个事件只做三件事**：账户 Ready 时置脏资金刷新（仅 Ready 有效）→ 置脏转账流水查询（合并重查）→ 向消息中心发一条 `NOTIFY_UI`（带 `account_id`、`popup=false`，进消息中心，不新增 toast 白名单）。**不写任何帧**（无 RSP/RTN/WS 结果消息）、**不碰任何 pending**、**不改账户状态 / Ready 与登录状态机**；不直接写 `transfer_serials` 行，流水以随后 `ReqQryTransferSerial` 查询结果的 `AvailabilityFlag` 为准；冲正不当作新的入金 / 出金。
- **去重**：同一事件按业务键去重，重复只记日志丢弃（不置脏、不通知）；去重集合随断线 / 重登清空。
- **通知级别与文案**：银行发起成功 `INFO`、失败 `ERROR`、被冲正 `WARN`；冲正结果成功 `WARN`、失败 `ERROR`；手工冲正错误 `ERROR`。正文含账户展示名、方向（入金 / 出金）、金额（手工冲正错误无 `std::optional<CThostFtdcReqRepealField> req_repeal` 时省略金额）与可读原因（`error_msg` 优先，空则 `错误码 N`；手工冲正错误 `rsp_info` 缺失 / `ErrorID == 0` 按 `error_id=1`）；`ErrorMsg` 写通知前按回调自带 `BankPassWord`/`Password` 脱敏为 `******`，通知与日志不含密码。逐字模板见契约 td-account-ops「银行发起与冲正回调（#936 / ADR 0088 决策 4）」。
- **未接入与已知限制**：`OnRtnOpenAccountByBank`、`OnRtnCancelAccountByBank`、`OnRtnChangeAccountByBank` 3 个银行账户管理回调不接入。银行发起 / 冲正回调是否进入 `ReqQryTransferSerial` 流水查询、真实柜台回调时序与字段取值保留为 #930 的 `⏳` 真机验证项；当前行为只体现为资金刷新 + 流水重查 + 消息中心通知。
- **测试接缝**：`td_events_test` 覆盖 10 新事件（131–140）`Field` 与释放；`td_api_assembly_test` / 会话场景用例（`TdScenarioFixture` + 假 CTP 库）覆盖 10 回调代表性事件（银行发起两方向、冲正成功 / 失败、手工冲正错误）、空指针、去重、置脏重查、通知、无直接流水落库、无额外帧与不误清 pending；`FakeCtpBackend` 补齐 10 回调注入（仅测试端，不改生产接口）。真实柜台回调时序与字段取值归 #930 的 `⏳` 项。

### 登录日装载（重放基准）

读取由 `PersistCoordinator::read_day_load` 提供；基准应用（seq 播种、`ReportFilter` 与 `OrderRef` 映射重建、均价播种）在 `OrderManager::load_trading_day_baseline`；登录响应解析 / 失败出口在 `LoginFlow`，装载编排在 `AccountSession::on_rsp_user_login`。

登录成功（含盘中重连、删户重加、盘中换柜台）后、处理首条重放回报之前，从交易库装载**当前交易日**作为重放基准（`apps/ctp/td/td_day_load.{h,cpp}`；ADR 0045 决策 5；《帧契约：TD 数据同步》§3）：

- **只装当日**：订单最新态（`order_ref` → 既有 `order_id` 的匹配基准，键带柜台会话维度；`OrderSysID` 作撤单定位字段，并作成交回报的跨会话反查键，CTP 扩展字段从 `ext` JSON 恢复）与当日成交（去重键基准）。**不装历史**——历史委托 / 成交只在交易库，内存里不留（全史预扫已在 #246 删除）。多 leg 父单的 `ext.legs` 数组在这里逐 leg 恢复（见「OrderRef / 撤单定位重建」）。
- **seq 播种**：`seq_counter_ = max(当日四表 MAX(seq), 无会话取号器已分配值, 当前内存 seq_counter_)`。四表共享取号、跨日累积，`MAX(seq)` 不带日过滤。无会话取号器（`AccountSeqAllocator`）每次取号都吸收库内进展，避免同账户先有会话推进 seq 后旧种子撞号。保留当前内存 `seq_counter_`：CTP 自动重连复用同一 `AccountSession`，异步 Writer 落后时库内 `MAX(seq)` 可能仍停留在旧值，纳入内存值防止重载日初基准把 seq 拉回。
- **失败即登录失败**：装载失败（只读连接不可用 / 查询异常）按登录失败路径处理（`on_login_failed`，状态机停在 `LoginFailed` 5/10「登录失败」，原因码 `day_load_failed`），不带着空基准进入重放——空基准会把整段重放当成新数据，重复落库与重复推帧。
- **交易日解析失败即登录失败**：登录响应里的 `TradingDay` 解析不出有效交易日（哨兵 `INT32_MIN` / `dztrader::Date::INVALID`（= 0）/ 非正数）时同样走 `on_login_failed`，不进入 `LoggedIn`，对齐 md 的 `LoginParseError` 口径。会话交易日是本会话全部业务数据的时间锚（订单 / 成交 / 持仓 / 资金的 `date`、`ACCOUNT_STATUS` 帧的 `date`、回报交易日校验全取它）；容忍它缺失会导致数据盖上无效日期、而状态帧 `date` 回落 0，日切感知（`ACCOUNT_STATUS` 的 `date` 变化）随之失真。判定在 `trading_day_usable()`（`td_account_session_pure`，纯函数可单测）。
- **主线程同步装载**：登录频率低、当日行量级小，同步装载消除"装载 / 重放"竞态；热路径不查库（读连接归装载与只读查询方，写归 Writer 线程）。
- **内存只保留当日**：订单最新态、成交去重键、**每单成交累计（均价）**、OrderRef 映射、当前持仓 / 资金。历史增长不影响进程内存。
- **均价基准重建**：装载当日成交后按 `order_id` 聚合 `Σ价×量 / Σ量` 播种 `OrderTradeAvgTracker`，并用该聚合值覆盖装载委托的 `avg_price`（当日无成交的委托保留库内值），见下节「成交均价」。
- **OrderRef / 撤单定位重建（#553 / #583 / #810）**：`OrderRefMap` 是进程内内存映射，td 进程重启后为空。装载时从当日委托行重建（`rebuild_order_mappings`）：`order_ref` → 既有 `order_id` 的映射（CTP 重放旧委托时复用原 `order_id`，不再被误判为外部单）、策略标识回填，以及**撤单定位上下文**（`OrderRef` / `OrderSysID` / `ExchangeID` / `InstrumentID`；`FrontID`/`SessionID` 留 0——撤单优先走与会话无关的方式 A，旧会话值不能用于新会话）。**映射键带柜台会话维度 `(FrontID, SessionID, order_ref)`**（#810）：CTP 的 `OrderRef` 唯一性作用域就是这两个会话字段，同一 `OrderRef` 在两会话是两笔不同委托；不带会话维度时后写覆盖前写，重放时新单命中旧 `order_id` 被判重复 `kSkip` 吞掉（#803 隔离栈 + 真柜台实测 `orders=9` 只落 3 行），或旧单被认成新 `order_id` 致 `order_sys_id` 错配（撤单撤错单）。会话坐标随委托行持久化（`orders.ext` 的 `front_id` / `session_id`，leg 数组元素同键），重建时按行恢复；历史行没有这两个键 → 落「会话未知」档，查询顺序是**精确会话 → 会话未知**，所以老数据的重放仍命中旧 `order_id`；两级都未命中且回报自带坐标恰为 0 时，再做一次「该 `order_ref` 跨会话唯一」的反查（唯一才命中，有歧义按外部单处理）。因此重启前的挂单仍可撤——定位走与会话无关的方式 A。重建判据是**「该行有没有定位字段」**（父单或任一 leg 的 `order_ref` / `OrderSysID` 非空），与委托来源无关——带定位字段的外部单同样重建、因此重启后仍可撤；没有定位字段的行才跳过。重建只在内存映射为空（进程重启）时执行：盘中重连的映射被保留且比异步持久化的库行新，不得被旧行覆盖。
  **leg 粒度（#583 / ADR 0067 决策 4）**：撤销定位上下文按 leg 存储（父单 → N 条 leg 各一条）。多 leg 父单的当日委托行在 `orders.ext.legs` 数组里带全部 leg 的柜台身份（`order_ref` / `order_sys_id`）与参与聚合 / 冻结重建的事实（状态、量、时间）；装载按数组**逐 leg** 重建映射与定位上下文，不再只建主 leg。单 leg 父单 / 老版本写端没有数组时回落到单值 `order_ref` / `order_sys_id` 键（向后兼容）。

### 成交均价

均价累计与回填由 `OrderManager`（`OrderTradeAvgTracker`、`refresh_order_avg`）维护；日切基准清空在 `OrderManager::on_trading_day_update`（由 `AccountSession::set_trading_day` 编排调用），登录日装载重建在 `OrderManager::load_trading_day_baseline`。

成交均价（`ORDER_REPORT.avg_price` / `orders.avg_price`）是**派生字段**：柜台（CTP）不提供，由本进程从成交回报实时累计（`OrderTradeAvgTracker`，`Σ价×量 / Σ量`，double 全精度；《帧契约：TD 数据同步》§3）：

- **顺序无关**：每笔成交先累计再判断是否刷新委托行——成交先于委托回报到达时只累计，委托回报到达时带走累计值（`to_order_record` 本身不填 `avg_price`，由 `OrderManager` 在本进程内回填）；委托回报尚未到达的成交不会凭空生成委托行。
- **每笔成交刷新委托行**：累计均价相对基准行**变化**时，用基准行的其余字段（`update_time` / `volume_traded` / `volume_canceled` / `status` 保持基准值）+ 新 `avg_price` + **新 `seq`** 生成一条完整 `ORDER_REPORT` 推帧并落库；均价未变化不推、不落、不分配 seq。保持其余字段不变是为了让后续重放对比仍判「相同」而被吞，不会把同一条柜台回报重复落库。**「变化」判定带浮点容差**（`avg_price_unchanged`）：累计值每次由 `Σ价×量 / Σ量` 全量重算，同价多笔成交会有 1 ULP 级漂移（例如 `3512.3` 三笔后为 `3512.3000000000006`），裸相等会把「未变化」误判成变化、多推帧并多取 seq；容差只用于该判定，落库与推帧仍写全精度累计值。
- **无成交语义**：帧 / DB 值为 0；REST / WS JSON 为 `null`（序列化与显示精度是视图层语义，ADR 0043）。拒单与无会话拒单恒无成交，`avg_price = 0`。
- **跨日 GFD 委托的已知限制**：累计只含当前会话交易日的成交——登录日装载只装当日（契约 §3 明文），日切时由 `OrderManager::on_trading_day_update` 清空基准并在登录日装载时重建，昨日成交部分不回填——跨日未成交完的委托在日切后只反映当日段的均价，直到该单再次成交。历史回看页（后续）按 `trades` 重算不受此限。
- **对统计计数器的影响（已消除）**：均价变化时产生的刷新 `ORDER_REPORT` 在委托已终态后仍会到达；dzweb 统计计数器按每账户 `order_id` 单调水位判首见，该帧是「见过的委托」，不会重复计 total / volume（ADR 0050，契约 rest §2.9.5）。刷新帧形态本身不变。

### 查询通道（登录 + 运行期资金刷新 / 转账流水查询，ADR 0055 / ADR 0088）

> **实现状态**：全部落地——查询闸门（QueryPacer，#457）、运行期资金刷新（四类触发源 / 合并 / 写路径 / 失败退避，#458）、UI 手动刷新帧（#459）、运行期转账流水查询（#933，ADR 0088 决策 3）。

通道本体归 `QueryChannel`（`apps/ctp/td/td_query_channel.h` / `apps/ctp/td/td_query_channel.cpp`）：`QueryPacer` / `QueryLane`、`ReqQry*` 发送节奏 / 在途 / 超时 / 重试与失败退避、运行期资金刷新与转账流水查询；登录链何时发起哪一步查询、各步看门狗与流控重试由 `LoginFlow` 驱动；响应解析与领域落库编排在 `AccountSession`（`on_rsp_qry_trading_account` / `on_rsp_qry_transfer_serial`）与各领域组件。

CTP 的 `ReqQry*` 在同一 API 实例上共用查询流控：同时至多 1 笔在途、前置按每秒限额。td 因此给**每个账户一条查询通道**（`QueryPacer` + 运行期 `QueryLane`）：（银行余额查询的 `ReqQueryBankAccountMoneyByFuture` 属 `ReqQuery*`，**不进入**本通道 / QueryLane，见上节「银行余额查询」）

- **登录链（#457 / #739）**：结算确认后查合约、合约加载后查持仓聚合、聚合快照含持仓时追加查持仓明细（`ReqQryInvestorPositionDetail`，非致命）、明细收口后查资金、资金收口后查结算单原文（`ReqQrySettlementInfo`，状态转 `QueryingSettlement`（9/10「查询结算单...」））；五笔共享同一闸门（`QueryPacer`：发送间隔 ≥ 查询通道最小间隔，配置项见契约 td-config），不足间隔用 `TimerQueue` 延后发送。持仓明细查询同样经 `QueryChannel` 发送（`defer_query_if_pacer_busy(..., "position_detail")` / `send_position_detail_query` / `note_position_detail_query_done`）+ 独立 `request_id` + 10s 看门狗；发送被拒 / 超时 / `OnRspError` / 对账失败只记 WARN 并回退聚合批次，**不阻塞登录、不写 `last_error`、不占用聚合查询重试预算**（明细分片错误仍 WARN/ERROR 日志留证；`is_last` 成功但零行或行不合法都按回退处理）。明细收口（成功或降级）后才发起资金查询。结算单查询同样经 `QueryChannel` 发送（`defer_query_if_pacer_busy(..., "settlement")` / `send_settlement_query` / `finish_settlement_query`）+ 独立 `request_id` + 10s 看门狗、不接运行期 `QueryLane`；发送返回 `-3`（流控）时 WARN + 1.5s 重试（最多 2 次），其它非 0 视为失败。**结算单查询失败不阻塞登录**：失败 / 超时只记 WARN + 一条 `popup=false` 通知（「结算单查询失败，不影响登录」），随后照常转 `Ready`；不写 `last_error`（契约 td-status §2.2/§2.5）。持仓基准建立与盘中增量见《持仓维护与偏移转换》——**无周期重查**（ADR 0049）。
- **运行期资金刷新（#458，已落地）**：账户 Ready 后，`OnRtnOrder`（任意状态）/ `OnRtnTrade` / 出入金 `RSP`/`RTN` 置脏；银行发起 / 冲正回调（10 回调，#936，ADR 0088 决策 4）同样置脏（仅 Ready 有效，重复事件不置脏）；窗口内事件合并，空闲且满足间隔时发一笔，发送后到达的事件在收口后补一笔（不丢）。**无周期查询、无轮询**——只有事件与绝对时间定时器（`TimerQueue`，主循环 `next_timeout` 驱动）。UI 手动刷新帧 `dztrader::FRAME_TD_REFRESH_REQ`（契约 td-refresh）同样走该置脏入口（#459 已落地：dzweb 端点 + 前端刷新入口；入口位置见契约 rest §2.9.11 / webui-ws §5 第 15 条）。
- **运行期转账流水查询（#933，ADR 0088 决策 3）**：账户进入 Ready 后置脏一次（不加入登录状态机 / 登录收尾链，不新增登录进度或失败态）；运行期本端出入金 `RSP`/`RTN` 等被会话接受的结果合并置脏（去重 / 迟到 / 不匹配事件不置脏）；银行发起 / 冲正回调（10 回调，#936）按同一置脏入口合并重查（重复事件丢弃不置脏，回调不直接写流水行）。`QueryKind::TransferSerial` 排在资金刷新之后，共用账户级「1 笔在途 + 最小间隔」查询通道，独立 `request_id` 与超时；`ReqQryTransferSerial` 仅带账户身份（`BrokerID`/`AccountID`），无日期过滤；成功响应分片逐行 upsert 到 `transfer_serials`（无 `seq`、不推帧、不进登录日装载、不参与 `MAX(seq)` 水位），空结果（`nullptr` + `is_last`）视为成功；失败 10s 超时 / 有界退避 ≤3 次，耗尽后丢弃本次待查（下一事件重触发，无周期轮询），WARN + 每账户 5 分钟限频 ERROR 通知（`popup=false`），**不改变账户状态 / 就绪**。详见《帧契约：TD 数据同步》§4.2。
- **失败**：有界退避（≤3 次，10s 超时；#458 已落地），失败不改变账户状态、不阻塞交易；`OnRspError` 入队并按在途 `nRequestID` 路由（#457 已落地，查询被流控拒绝不再悬挂到超时）。**诊断日志（#1310 / ADR 0098 决策 5）**：`OnRspError` 未匹配请求记 WARN `td rsp error unmatched`，旧代际迟到（`query_generation_current()` 为 false）记 WARN `td rsp error stale generation`（均含 `account` / `state` / `request_id` / `error_id` / `error`）；两者只记日志、不产生 `NOTIFY_UI`。

## 交易委托与回报

订单域由 `OrderManager`（`apps/ctp/td/td_order_manager.h` / `apps/ctp/td/td_order_manager.cpp`）实现；`AccountSession` 保留入口 / 回调薄转发，并把 `PositionBook&` 作为方法参数传入。

- 接收策略广播的 `TD_ORDER_REQ` / `TD_ORDER_CANCEL_REQ`（basic 帧，按 payload `account_id` 归属过滤，见《帧契约：交易委托请求》）。
- 委托 / 成交回报（`OnRtnOrder` / `OnRtnTrade`）经 event 通道广播（`ORDER_REPORT` / `TRADE_REPORT`），供策略与前端消费；每笔状态变化按业务键 upsert 交易库，帧与 DB 行同 `seq`（《帧契约：TD 数据同步》§1）。
- **下单失败补齐通知（#1310 / ADR 0098）**：本地拒单 / 发送失败（整笔与部分 leg）/ 映射失败 / 风控拦截 / 无会话均至少产生一条 `NOTIFY_UI`（WARNING；正文含账户展示名、账户 ID（与展示名不同时括注）、合约、订单号 / 订单引用、原因，可得则得），文案由纯函数 `order_failed_message` 构造；通知正文用用户可读中文原因（未就绪为「交易未就绪」、整笔发送失败为「委托发送失败：接口返回 <ret>」，不把 remark 的英文状态枚举 / `ret=` 机读形态带进正文）。本地拒单与整笔 `ReqOrderInsert` 返回非 0 经统一出口 `OrderManager::reject_order(..., popup, order_ref, notification_reason)` 在既有 `ORDER_REPORT(REJECTED)` + 落库（try/catch）之后发恰好一条通知，补齐路径经新增 `OrderManager::notify_order_failed`（WARN，**不设** `Ready` 阶段门）出口；既有 `OrderManager::notify_order_rejected`（含 #1225 非 `Ready` 抑制）保留，只服务四类 CTP 拒单 / 撤单回调；撤单被拒 `popup=false` 保留。风控拦截仍写 `dztrader::FRAME_TD_RISK_REJECT`，通知仅由统一出口发一次（一条、不重复）。部分 leg 发送 / 映射失败不推整笔 `REJECTED` 帧（既有语义，已发出 leg 照常聚合），只在分支处发一条通知。`popup` 逐站点显式声明：风控拦截、整笔 `ReqOrderInsert` 返回非 0、部分 leg 发送失败为 `/*popup=*/true`（表 C 3 处）；不支持的枚举、未就绪、暂停交易、未知合约、规划失败 / 空规划、`api_` 未初始化、整笔与部分 leg 映射失败及无会话为 `/*popup=*/false`（只进消息中心，不进正向计数）——逐站点见契约 notify-ui「toast 白名单」表 C。定位不到本地委托仍不伪造 `ORDER_REPORT` 委托回报行 / 订单行；映射失败分支为防御路径（公开 `place_order` 前置枚举闸门与 `to_input_order_field` 判定集相同），文案由纯函数单测覆盖。
- **拒单通知的账户阶段门（#1226 / ADR 0093 Amend）**：只有账户处于 `Ready` 后收到的四类 CTP 拒单回调（`OnRspOrderInsert` / `OnErrRtnOrderInsert` / `OnRspOrderAction` / `OnErrRtnOrderAction`，`ErrorID != 0`）才发 `NOTIFY_UI`（下单拒单一律 WARN + `popup=true`、带 `account_id` 与账户展示名 / 可得合约与订单引用 / 原始错误码与原文；撤单被拒 `popup=false` 只进消息中心）。登录链未 `Ready` 期间（`Confirming` / `LoadingInstruments` / `QueryingSettlement` 等中间态、断线后的 `Disconnected` / `Idle` / `Connecting`、登录失败态等）只保留既有 ERROR/WARN 日志与委托回报处理：能定位本地委托的下单拒单照旧写 `Rejected` 委托回报与委托行、释放预冻结、按既有路径分配 seq / 推帧 / 落库，查不到本地委托或缺失 `input_order` 仍只留既有 WARN / ERROR、不伪造委托行；统一出口 `OrderManager::notify_order_rejected` 在非 `Ready` 时抑制通知并补一行 DEBUG（账户、当前状态、popup）。判据只看账户当前状态是否为 `Ready`，不追溯事件来源（迟到至 `Ready` 之后的重放按实时事件处理），不追溯清理消息中心旧条目。该阶段门只约束四类 CTP 回调拒单（`notify_order_rejected`）；#1310 补齐路径经 `notify_order_failed`（及无会话分支的 `NotifyUi::warn`），不受阶段门约束（ADR 0098 决策 2）。
- **订单回报诊断日志（#1310 / ADR 0098 决策 5）**：`OnRtnOrder` 的 `StatusMsg` 非空时在订单号解析后、重放过滤前记一条 WARN `td rtn order status msg`（含 `account` / `order_id` / `order_ref` / `status` / `detail="<StatusMsg>"`）；只记日志、不产生 `NOTIFY_UI`（本轮不发通知）。
- **成交去重键**：`(account_id, date, exchange_id, trade_id)`——`trade_id` 仅交易所内唯一，含 `exchange_id` 才不丢多交易所同号成交。
- **成交均价刷新**：每笔成交更新的累计均价若变化，同一委托会额外产生一条 `ORDER_REPORT`（新 `seq`、委托行同 `seq`）；消费方按业务键 + `seq` 合并即为幂等（见上节「成交均价」）。
- **撤单定位与多 leg 撤单（#553 / #583）**：`TD_ORDER_CANCEL_REQ` 的 payload 是 `account_id` + `order_id`（前者路由、后者定位父单），网关按 `CancelContext` 构造 CTP 撤单请求：**方式 A（`OrderSysID` + `ExchangeID`，与会话无关）优先**，该字段不可用（刚提交、回报未到）才退方式 B（`OrderRef` + `FrontID` + `SessionID`）。公共必填字段（`BrokerID`/`InvestorID`/`UserID`/`InstrumentID`/`ExchangeID`/`ActionFlag`/`OrderActionRef` 递增）与定位语义见《帧契约：交易委托请求》「撤单定位语义与必填字段义务」。**撤单粒度 = 该父单的全部未终态 leg**（ADR 0067 决策 5）：`CancelContext` 按 leg 存储，一次撤单对每条未终态 leg 各发一次 `ReqOrderAction`；已终态 leg 跳过（正常路径，不占柜台流控），全部终态则不发送。`OrderManager::cancel_order` 内部返回三态（全部发出 / 部分发出 / 无可撤）；`AccountSession::cancel_order` 只做薄转发，公开 C API 不变。两种定位方式都不可用、或缺公共必填字段 → 该 leg **本地失败**（记 ERROR 含现场、不发半填请求、不产生 `ORDER_REPORT`），其余 leg 照常撤。定位上下文三个来源：下单成功（每条 leg 各一条：`OrderRef` + 本会话 `FrontID`/`SessionID` + `ExchangeID`/`InstrumentID`）、柜台回报（本地单按回报 `OrderRef` 定位到该 leg 原样覆盖并补 `OrderSysID`；**外部单的首条回报同样插入其定位上下文**——本地单与外部单因此走同一条登记路径）、登录日装载（进程重启后从当日委托行按 leg 数组重建，判据是「该行有没有定位字段」而非来源，见上节）。因此 td 重连与进程重启后重启前的挂单仍可撤，且能一次撤掉该父单的全部在飞 leg。
- **暂停交易只拦报单、不拦撤单（#586 / 合规 §5.5.1 / ADR 0070 决策 7）**：账户级 `trading_paused` 在 `place_order` 的**就绪检查之后、风控检查之前**被检查（`OrderManager::trading_paused_`，由 `TdApi` 在会话建立与配置保存成功后经 `effective_trading_paused` 下发到 `AccountSession::set_trading_paused` 并转发）。命中时推 `ORDER_REPORT(status=Rejected)`、落库、`remark` = 「账户已暂停交易」，并发一条 WARN `NOTIFY_UI`（`popup=false`，只进消息中心；含账户展示名 / 账户 ID、合约、订单号、原因「账户已暂停交易」；由 `OrderManager::reject_order(..., /*popup=*/false)` 出口发一条，#1310），**不写** `dztrader::FRAME_TD_RISK_REJECT`（暂停不是风控拦截规则），**不计入**合规报单笔数（一个报文都没发出去，§5.2.2 的举证面是柜台报文数）。`cancel_order` / `cancel_parent_legs` / `cancel_orders_batch` 刻意**不看**该标志——应急时往往更需要撤单降敞口。另一条「强制账号退出」手段复用既有 `TD_DISCONNECT` 链路（契约 rest §2.9.10 的统一登出端点），不新增 op。有效值映射在纯函数 `effective_trading_paused`（配置里找不到该账户 = 暂停，fail-closed），可单测。
- **批量撤单（#586 / 合规 §5.5.2 / 契约 td-order「批量撤单」）**：`TD_BATCH_CANCEL_REQ`（JSON ext 帧）按 `{account_id, instrument_id?}` 条件选范围，td 回 `TD_BATCH_CANCEL_RSP` 报**父单粒度**的 `{matched, accepted, skipped, failed}` + leg 级 `leg_failed`。范围来自 `ReportFilter::parents_in_batch_cancel_scope`（当日 + 合约过滤，**不按终态筛**——终态父单要留在范围里才能计入「已跳过」）；每个父单复用 `cancel_parent_legs`（与单笔撤单**同一份**逐 leg 发送实现，不复制）。分类：至少一条 leg 发出 → `accepted`；没有可撤 leg（全终态 / 本地拒单从未发出）→ `skipped`；有可撤 leg 却一条都没发出，**或该父单根本没有撤单定位上下文** → `failed`（后者一条都没尝试，归进 `skipped` 会让用户以为「已结束」）。不变量 `matched == accepted + skipped + failed` 恒成立。未就绪 / 活委托基准不可用时**不发送任何请求**并回 `error_id != 0`（`executed == false`），不把 0 冒充成「匹配到 0 笔」。`account_id` 不属于本进程配置时**不回 RSP**（该请求属于另一个网关，回了会让 dzweb 收到重复 RSP）。
- **无会话拒单**（#13）：账户已配置但当前无运行会话（从未连接 / 连接前窗口）时下单，仍分配账户级 `seq`、落库并推 `ORDER_REPORT`（`REJECTED`），否则 `seq=0` 会被消费端水位当作"快照已含"静默吞掉。**已知限制**：此时没有会话交易日可用，`date` 取本地自然日、`time` 取本地时钟秒——与真实交易日可能相差一天（夜盘跨越午夜时），且该行不参与当日登录日装载；后续由 `ReqQryOrder` 对账或历史回看页校正。**补齐通知（#1310）**：无会话分支在既有 `ORDER_REPORT(REJECTED)` + 落库之后追加一条 WARN `NOTIFY_UI`（`popup=false`、payload 显式带 `account_id`；含账户展示名 / 账户 ID、合约、订单号、原因「账户未连接」），不伪造额外委托回报行或订单行。

## 持仓维护与偏移转换

持仓与基准由 `PositionBook`（`apps/ctp/td/td_position_book.h` / `apps/ctp/td/td_position_book.cpp`）拥有；`OrderManager` 以方法参数 `PositionBook&` 驱动预冻结 / 释放与回报持仓分支；`ReportFilter` 由 `LoginFlow` 以 `order_manager_.report_filter()` 传入。

持仓在进程内**自维护**：聚合查询建基准 + 成交/委托回报增量更新（决策见 [ADR 0008](../adr/0008-td-position-model.md)）；ADR 0092 Amend 起在登录基准链追加**内部** CTP 持仓明细查询（`ReqQryInvestorPositionDetail`，新事件 141；仅用于逐笔成本批次，不恢复公开 `DzPositionDetail`）。

- **模型**（`apps/ctp/td/td_position.{h,cpp}`，纯 C++ 内部结构）：按合约 `PositionHolding` 维护多/空两侧 `PositionSide {today, yd, price, open_price, frozen_td, frozen_yd, seq}`（`volume = today + yd` 派生）、今/昨两桶的 `PositionOpenLot {volume, open_price, position_price}` 成本批次队列与活动平仓挂单表（按合约隔离）。任一业务字段（含 `open_price`）变化才取新 seq 推 2002 + `Kind::Position` upsert，未变化不推不落；原 `PositionMirror` 删除（差异/seq 职责并入 `PositionSide`）。公开 `DzPositionDetail` 保持删除；内部 `ReqQryInvestorPositionDetail` 链路（事件 141、SPI 回调、响应与降级收口）重新接入仅用于成本批次建桶（ADR 0008 Amend）。
- **查询建基准**：`ReqQryInvestorPosition` 响应按 (instrument, direction) 多行合并，`is_last` 一次性应用（volume/yd/两套均价以快照为准；frozen 不由快照覆盖）。**只在登录 / 重连时发起**——这是持仓的唯一权威初始值。两套均价分别由 CTP 金额换算（ADR 0092）：`price`（持仓均价）= `PositionCost / (量 × 合约乘数)`，`open_price`（开仓均价）= `OpenCost / (量 × 合约乘数)`；合约乘数取自合约查询映射，缺乘数时两价留 0。**今昨口径**：`today = TodayPosition`、`yd = Position - TodayPosition`（`YdPosition` 是交易日开始时的静态昨仓，平昨后不减少，不得用于当前昨仓）。两套成本按今/昨两桶保留：SHFE/INE 分今昨行逐行归桶；非 SHFE/INE 单行同时含今昨时用 `PreSettlementPrice` 拆出今仓成本（`PositionCost − 昨仓量 × 昨结算 × 乘数`），今仓开仓成本取同值、昨仓开仓成本 = `OpenCost − 今仓成本`，拆不开时按量比例分摊降级。差异侧推 2002 + `Kind::Position` upsert，消失 side 发 volume=0 帧（只推零帧、不 upsert，行由重灌 DELETE 兜底）；首个成功查询强制 `PositionRebuild` 重灌，后续查询仅在存在差异/消失时重灌（重连即是新基准，见下）。就绪前成交/委托的持仓增量一律不应用，首个成功查询统一重建。
- **基准查询失败即登录失败**：重试 3 次、间隔 3 秒；仍失败则停在当前进度、不转 Ready、推 ERROR 通知，由用户处理。`is_last` 正常到达但零行 = **成功**（空账户合法，"查不到"不是失败）。
- **成交增量**：OPEN 增今仓并以成交价追加今仓成本批次；平仓递减今昨——SHFE/INE 按标志（`CloseToday` 只平今，普通 `Close`/`CloseYesterday` 只平昨），其余交易所的任意平仓标志均按先开先平（昨仓先于今仓、昨仓耗尽后溢至今仓，见 ADR 0049 Amend）——同时从对应桶的成本批次队头按先开先平扣减 `volume` 并扣除该批次的两套成本；两套均价每次按剩余批次重算，量归零时清零，异常负值夹到 0 + WARN。登录缓冲重放阶段（kReplay）只应用委托状态、跳过成交，避免与查询快照双重计数。
- **双均价与明细对账**：聚合快照成功后追加 `ReqQryInvestorPositionDetail`（`is_last` 收口；`Volume` 是平仓后剩余手数，0 行忽略）。按 (合约, 方向) 对账：今/昨量、开仓成本加权均价与聚合一致、无重复 key（`OpenDate+TradeID+HedgeFlag+TradeType`）/非法行时，用逐笔批次建桶——昨仓每笔 `position_price` 取聚合昨仓成本价（昨结算价），今仓取开仓价；同日内按 `OpenDate` + `TradeID` 稳定排序（CTP 明细不含开仓时刻，TradeID 是同日内近似序）。任一 key 对账失败、明细拒绝/超时/`OnRspError`/发送被拒/零行都**逐 key 或整轮回退聚合单批**并记 WARN，不阻塞登录。回退路径保留已知限制：对昨仓做**部分**平仓时按桶内均价扣减，开仓均价可能与逐笔批次口径有微小差异（持仓均价不受此限；回退时同一会话内新开的今仓仍保留逐笔队列，先开先平精确）。`OpenCost` 不可用或乘数缺失时 `open_price = 0`（未知，不伪造）。DCE 组合持仓（`Volume` 按先单一后组合、`TimeFirstVolume` 按先开先平）与组合行跳过/单腿口径仍属既有边界，本接入按聚合对账口径使用 `Volume`。
- **冻结**：只由活动平仓挂单（含外部单）本地推导 `volume - volume_traded`，按与成交相同的交易所顺序分配到今昨桶（SHFE/INE 按标志、普通 `Close` 只冻昨；其余交易所先冻昨、耗尽后溢至今）、按量夹取；拒绝/撤单/全成释放。登录种入按当前交易日过滤，CTP 冻结总量不符仅 WARN。
- **日切**：today→yd、清挂单冻结，变化侧按上规则推帧/落库。**会话不得跨交易日**（ADR 0049 决策 5 / 契约 td-data-sync §3 §7）：`OrderManager::on_rtn_order` / `on_rtn_trade` 在入口（登录缓冲重放之前）校验回报自带的 `TradingDay` 能否自证等于会话交易日（`AccountSession` 仅薄转发）——空值 / 无法解析 / 不相等一律记 ERROR（`reason=empty/unparsable/mismatch`，会话未建立为 `session_unknown`）+ 推 ERROR 常驻 toast 通知，并经 `OrderManager::request_cross_day_logout` 置登出请求；`TdApi::dispatch` 在本次事件处理完、用完会话后经 `AccountSession::take_cross_day_logout_request`（薄转发 `order_manager_`）取走请求，走既有 `disconnect_account_by_id`（推 Offline + erase）主动登出，重登由自动调度在下一个 `login_time` 触发。被拒回报**丢弃**（不分配 seq / 不推帧 / 不落库）；同一会话只登出一次。判定纯逻辑在 `judge_report_trading_day`（`td_account_session_pure`，可单测）。
- **无周期查询**（[ADR 0049](../adr/0049-position-pure-incremental-no-periodic-query.md)）：持仓不再有任何定时重查，取消 60s 周期查询与其配置项、以及登录失败后的两条补查重试链。代价是**失去自愈**——增量累积误差、私有流缺口会持续到下一次登录的基准查询。相应地，正确性依赖两条前提：会话不跨交易日（期权行权/履约/到期、盘后自动组合零回调，只能由次日登录吸收）、私有流按投资者级推送（外部单与自营单同权实时进账）。
- **外部单与自营单同权**：`OrderRef` 在本地映射中找不到的**委托**回报、或映射里没有策略归属的**成交**回报，按外部单处理（策略标识 `/external`），走与自营单完全相同的持仓路径，不做 `FrontID/SessionID` 过滤；套保仓（`HedgeFlag != 投机`）全部计入，不静默丢弃。**假设失效的运行期告警**（ADR 0049 / 契约 td-data-sync §7）：登录重放里新出现的外部委托，若其柜台时间不晚于本会话最后一条**实时**回报的柜台时间——说明那一刻本会话已在收实时流、按投资者级假设该单本应已实时到达并落库（落库即命中重放过滤器被吞，走不到告警）——记 ERROR 并累计计数，通知按 5 分钟窗口限频。晚于最后实时回报的记录可能是断线窗口内别的终端下的单，不告警（只会漏报、不会误报）。判据基准存在 `OrderManager`（`order_ref_map_` 与实时回报时间基准）里，**只有会话存活期间的 CTP 自动重连**才保留它；调度登出会重建 `AccountSession` 及其 `OrderManager`，此时无从比较（保守静默）。外部单的映射条目同样带会话维度（回报自带 `FrontID`/`SessionID`），因此两套栈的同号外部单不会互相覆盖（#810）。**成交回报没有 `FrontID`/`SessionID` 字段**（CTP `CThostFtdcTradeField`），因此成交侧定位先按**跨会话唯一的 `OrderSysID`** 反查、再退到「该 `OrderRef` 跨会话只对应唯一 `order_id`」时才采用的唯一性反查；两者都不成立（两会话同号且各有 `order_id`）时按外部单处理——有歧义不猜。
- **期权**：**支持**持仓统计与普通报单（买卖开平，与期货同构）；**不支持**发起行权 / 自对冲 / 放弃行权指令。
- **套利 / 组合合约**：`product_class == dztrader::ProductClass::Spread` 的持仓行**不推帧、不落库**（DEBUG 日志），成交照常记录但不参与持仓统计；单腿合约是普通期货合约，照常增量维护。判定取登录期合约查询映射的 `product_class`（合约查询先于持仓查询；合约表未命中的持仓行按普通合约处理，属已知漏判面）。不支持组合动作（`ReqCombActionInsert`）与郑商所套利/套保确认（`ReqSpdApply` / `ReqHedgeCfm`）。
- **`PosiDirection` 为净持仓（`'1'`）的行：跳过该行 + 记 WARN**，不产生持仓记录——**不按未知方向处置**（"未知方向作废整轮快照"是给读不懂的码的防线，`PD_Net` 是合法枚举，升级它会让账户登录不上），也不静默归为多头（会凭空造多头持仓）。CTP 持仓查询实际按多/空返回（实测组合持仓行方向也是 `'2'`/`'3'`），此值为死分支。
- **交割不支持**（不处理交割配对产生的持仓变化）。
- **下单**：**AUTO 开平解析已完整接入**（#580 骨架 / #581 多 leg / ADR 0069）：策略发 `dztrader::PositionEffect::Auto` 时由 `plan_order` 按三层配置拍平出的 AUTO 顺序表解析成实际开平；出厂默认 `[平昨, 平今, 开仓]`（ADR 0069 决策 4），`split_today_yd == false` 的合约（非 SHFE/INE）在运行时塌缩成 `[平仓, 开仓]`（决策 7），组合/套利、期权、TAS、未识别产品类型 fail-closed 本地拒单且**原因可区分**（决策 11，四类各自的机读码/文案见 `td_order_plan.h` 的 `PlanError`）。**完整多 leg 拆单已接入**（#581）：一笔 AUTO 委托按顺序表最多拆成 3 个 leg（平今 / 平昨 / 补开仓），每个 leg 独立分配 `OrderRef` / `RequestID` / 撤单定位坐标，逐笔发送；未平完的量由表尾 `Open` 接住（决策 9，不存在「部分平仓后拒单」），市价单走同一套规则（决策 10，代价是 N 笔独立市价单的成交价可能离散且 FOK 语义失效）。父单聚合（ADR 0067）：`order_id` 是父单，`orders` 表与策略侧只看到一条，`status` 是 N 个 leg 的**转移函数**输出（终态吸收；满成判据用 Σ成交 vs **Σ leg 委托量**而非父单量），新增终态 `dztrader::OrderStatus::PartTradedCancelled`（部分成交后全部 leg 结束）。**同一父单在一个处理轮次内的多条 leg 变化只推一帧**（`queue_order_report` / `flush_pending_order_reports`，ADR 0067 决策 8）；重放过滤器改**按 leg 比**（`order_ref`，同一父单内），后到 leg 的 `UpdateTime` 早于别的 leg 时不再被误吞（决策 9）。旧的独立拆单实现已删除（ADR 0069 Consequences，`git grep` 该实现零命中）。`position_effect` 对外保留用户传入的 `AUTO`（leg 的真实开平是 td 内部事实）。**指令检查已接线**（#584 / 合规 §5.4.1）：开关与阈值全部来自拍平结果——`ResolvedRules::risk_enabled` 关闭时一条分支跳过全部拦截规则，开启时逐条检查「价格是 `price_tick` 整数倍」与「单笔手数 ≤ 有效上限（配置 `max_order_volume` 与合约 `MaxLimitOrderVolume` / `MaxMarketOrderVolume` 取更严者）」，另有配置阈值 `max_order_value`（单笔金额；市价单无发单前金额，跳过并由手数上限兜底）。**所有阈值默认 0 = 不检查**（编译期 `static_assert` 守卫），风控拦截（#584 起接线；#1310 补齐通知）在 UI 上留三重记录：`ORDER_REPORT(status=Rejected)`（委托列表出现失败行，ADR 0070 决策 5 的「下单失败」）+ `dztrader::FRAME_TD_RISK_REJECT`（错误提示，契约 td-risk-reject；dzweb 侧消费尚未接线）+ 一条 WARN `NOTIFY_UI`（`popup=true`，一条不重复；由统一出口 `OrderManager::reject_order(..., /*popup=*/true)` 在既有 `ORDER_REPORT` + 落库后发，帧写入本身不发通知；逐站点登记见契约 notify-ui 表 C C1）。**合约表是下单热路径的唯一静态规则来源**（#578）：每合约存一个 `InstrumentBrief`（`exchange_id` / `product_code` / `price_tick` / `volume_multiple` / 四个下单量 / `is_trading` / `split_today_yd`），一次查表拿全，不再二次查询。`split_today_yd` 在装载时按交易所白名单 `{SHFE, INE}` 预计算（ADR 0069 决策 6）——**下单路径零次交易所判断**；未识别交易所记 ERROR（每轮装载一条，不逐行刷屏）并按「不支持今昨拆分」处理（fail-closed，不猜）。四个下单量、`is_trading`、`product_code` 均为 CTP 原值直拷贝（0 保持 0，是否拦截由风控规则决定）；`is_trading` 是**装载时刻快照**、不随盘中变化更新（契约 instrument §8 把它归为盘中动态数据、不入静态表），消费方不得当实时状态用；`PositionDateType` 是柜台设置值，**不参与**拆分判据。结构尺寸 `static_assert` 守卫上限 112B（`InstrumentBrief` 含 `const ResolvedRules* resolved_rules` 指针，当前实测 112B），超过 ADR 0068 决策 5 的 64B 目标的部分全部来自本票显式要求的热路径字段（`product_code` 32B + 四个下单量 16B + 两个 bool），理由登记在 `td_ctp_mapping.h`；两条装载期 map（合约表 / 持仓表）按实测 17465 条同量级 `reserve()`。
- **leg 明细持久化与重启恢复（#583 / ADR 0067 决策 4）**：`orders` 表仍是每个父单一行；拆单后的 leg 明细只进 `orders.ext.legs` 数组，**不新增表**（新增表要动 `tdstore::tables()` 的固定数组与多处表数断言——ADR 0067 决策 4 已否决）。数组元素 = `{order_ref, order_sys_id, effect, status, volume, volume_traded, volume_canceled, time, insert_time, update_time, front_id, session_id}`（`front_id` / `session_id` = 该 leg 的柜台会话坐标，#810；`0` / 缺键 = 会话未知）：柜台身份用于重启后撤单与重放识别，状态 / 量 / 时间用于父单聚合与冻结重建、重放去重。ADR 0067 决策 4 只列最小键集（5 个），`status` / `volume_canceled` / `time` / `insert_time` / `update_time` 是本实现为「跳过已终态 leg」「冻结重建」「逐 leg 重放去重」补的必需事实（决策 9 的对比集也含 `volume_canceled`）；ADR 一经 Accepted 不修改，**完整键集以本条为准**。**只在多 leg 时写**（单 leg 由既有单值 `order_ref` / `order_sys_id` 键完整表达）；老读端遇未知键取零值不崩（ADR 0041 决策 3）。写端 = 父单聚合行（`refresh_parent_aggregate` 从 leg 槽回填 `OrderRecord::legs`，随既有订单落库通路写入，无第二条通路）；读端 = 登录日装载（逐 leg 重建重放槽、`OrderRef` 映射与撤单定位上下文）。**不 bump `kTdSchemaVersion`**：新键走 `ext`，DDL 零改动。

### 快照生命周期（#249 锁定的行为）

下列行为由 `apps/ctp/tests/td_persist_writer_test.cpp`（写入器层）、`td_data_sync_integration_test.cpp`（Writer 时序）与 `td_position_lifecycle_test.cpp`（**会话层**：真 `AccountSession` + 真 SQLite + 真 persist 线程）断言**库内容**覆盖，是《帧契约：TD 数据同步》§3 / §7 与 ADR 0045 / ADR 0046 / ADR 0049 的可执行形态（改坏任一条应红）：

- **登录不清零、不预置 0**：新会话登录后、首个完整成功持仓查询之前，`positions` 当日**没有行**，上一次已知快照（前一日行，含跨会话 / 删户重加 / 换柜台）原样保留；不写 `volume=0` 占位行。
- **查询失败不改表**：持仓查询 `is_last` 带 `ErrorID` 时，当日既有行的 `seq` 与内容完全不变（既不删也不改），资金行同样不写——锚点日停在上一成功日（ADR 0046）。
- **整组原子替换的作用域 = 该账户 + 当日**：完整成功查询在单事务内删该账户当日行 + 写快照组；其他账户的当日行、同账户的历史交易日行都不动。响应里消失的合约行被删除（不产生幽灵持仓）。
- **首个成功查询强制重灌，后续查询无差异不重建**：`position_baseline_ready_` 之前由 `PositionRebuild` 整组重灌；之后（重连带来新基准时）无差异且无消失的一轮查询不产生 `PositionRebuild`（DB 各行的 `seq` 不变，即无新写入）。
- **`volume=0` 增量可查**：全平时日内增量走单行 upsert，落库是**存在的一行 `volume=0`**（不是跳过、不是删行）——「当日全平」与「从未成功查询过」因此在库里可区分。
- **日切 today→yd 只碰当日行**：日切后当日行落成 `today_volume=0 / yd_volume=原今仓`，上一交易日的行保持它自己当时的今昨拆分（历史行不可变）。
- **删户重加 / 盘中换柜台**：同一 `account_id` 二次登录后再次整组重建，当日结果是**整组替换**——无重复行（唯一键）、不残留上一轮独有的合约、历史交易日行不变。

> **测试边界（`td_position_lifecycle_test`）**：该目标驱动真 `AccountSession` + 真 SQLite 临时库 + 真 `PersistWriter` 线程，经 `TestHarness` 构造工厂注入假 CTP 库（ADR 0085 / #908）：不调用生产 `open()`，出站请求记录在 `FakeCtpBackend` 的对应请求 vector 中、返回码按用例配置，常规响应由用例经公开 `on_*` 注入。主要覆盖**持仓查询响应分支**（`AccountSession::on_rsp_qry_investor_position` → `LoginFlow` → `PositionBook::handle_query_response` / `apply_position_query`）与登录链各段失败出口，同时也驱动成功登录链走到 Ready 与两写入者 flush 屏障（`LoginSuccessAndInstrumentQueryNotifyOnceAsInfo` / `ReadyOnlyAfterBothWritersCommitted`）；登录链的 flush/Ready 纯逻辑语义另由 `td_login_finalize_test`（纯逻辑）与 `td_data_sync_integration_test`（Writer 时序）覆盖。**发送点覆盖（#488 / #790 / #885 / #908）**：结算确认 / 认证 / 登录 / 合约 / 持仓 / 资金 / 结算单查询的发送都走假 CTP 库的真实出站调用点（`Req*` 记录与返回码由 `FakeCtpBackend` 断言），失败出口的调用点因此都可在真会话上驱动——结算确认：响应被拒 / 发送被拒 / 首次超时重发 / 两次超时继续登录 + 标记 / 迟到成功响应被接受（含陌生 request_id）/ 跨交易日与跨代际响应被忽略 / 经 `OnRspError` 拒绝保留错误码；认证：响应被拒 / 超时 / 迟到响应；登录：响应被拒 / 发送被拒 / 超时 / 迟到响应；合约加载四条（发送被拒 / `on_rsp_error` 错误响应 / `is_last` 失败 / 加载超时）；持仓查询：重试耗尽转 `PositionQueryFailed`、非末片错误粘滞、零行 + 末片 + 空 `rsp_info` / 显式干净 `rsp_info` 均判成功、空 `rsp_info` 实盘形态默认覆盖全量夹具；持仓明细（事件 141）：逐笔批次对账成功（cu2701 与快期一致）、拒绝 / 量不一致 / 超时 / `OnRspError` / 发送失败回退聚合；资金查询：运行期刷新、流控重试与看门狗；结算单查询：发送被拒 / 超时仍到 Ready、分片归档。超时与看门狗都缩短时长后用真 `TimerQueue::tick()` 执行排定的回调本身，不只验「定时器排上了」；另有 `notify_` 抛异常被 catch 用例（见 `TdPositionLifecycleTest.SettlementConfirm*` / `PositionQuery*` / `InstrumentQuery*` / `InstrumentsLoad*` / `NotifyThrow*` / `OnRspErrorHandlerCatchesSettlementSendException`）。**仍未覆盖**：`disconnect()` 里的看门狗取消（本目标未调用 `disconnect()`；生产 `open()`/`disconnect()` 装配链路由 `td_api_assembly_test`（#911）经真实事件通道帧间接覆盖）。认证**发送**被拒的静默分支仍未上浮（未开票，同 #489 形态）；登录发送被拒已由 #495 补上 `login_send_failed` 码与用例。

> **场景测试边界（`td_login_chain_test` / `td_query_channel_test`，#909）**：两个目标与上段同一套装配（真 `AccountSession` + 假 CTP 库 + `TestHarness`），但不再由用例手工拼 `on_*` 响应，而是由测试后端的默认 happy path / 故障注入 / 显式脚本生成柜台侧回调，经 `TestHarness` 的测试端泵（`pump_one` / `pump_until` / `pump_all`）按虚拟时钟到期时刻交付到公开 `on_*` 入口——无 sleep、无真实时间等待、不读私有成员。测试后端（`FakeCtpBackend`，仅测试端、不进生产）提供：拒绝（`FakeStep::reject`）、通用错误 `OnRspError`（`FakeStep::rsp_error`）、超时（`FakeStep::timeout`）、迟到/延迟响应与断线（`FakeStep::with_delay` / `FakeStep::disconnect`）、乱序（`FakeStep::reversed` / 分片种子顺序）、`-1`/`-2`/`-3` 同步返回码 FIFO 队列、整段流程脚本（`set_flow_script`）与任意回调注入（`inject_callback` / `inject_front_connected` / `inject_front_disconnected`）；默认应答延迟 1100ms（= 查询最小发送间隔）使默认登录链在虚拟时钟推进中天然满足 `QueryPacer` 间隔。`td_login_chain_test` 覆盖连接/认证/登录/结算确认/合约加载/持仓/资金/结算单查询到 Ready 的完整链路、各步拒绝、除持仓查询 5 分钟看门狗外的各步超时（该看门狗无既有缩时入口，本票未扩大生产测试入口；持仓重试耗尽由错误响应驱动）、认证/登录/结算确认/结算单查询的迟到响应、无效交易日、锁号提示与恢复路径、断线重连与显式脚本；`td_query_channel_test` 覆盖串行在途、最小发送间隔、分页与 `bIsLast`（含乱序分片）、`OnRspError` 路由、`-2`/`-3` 与失败重发/看门狗降级/运行时资金刷新退避。生产行为零变化：本票仅扩展测试端假 CTP 库/夹具并新增测试目标，未新增生产测试入口。

> **场景测试边界（`td_order_report_test` / `td_session_lifecycle_test`，#910）**：两个目标沿用上段同一套装配（真 `AccountSession` + 假 CTP 库 + `TestHarness` 测试端泵/虚拟时钟），把报单/撤单回报与会话生命周期也收进「测试后端脚本或故障注入构造、由泵交付公开 `on_*`」的测试面。测试后端（`FakeCtpBackend`，仅测试端、不进生产）在 #909 基础上新增 `FakeRequestKind::kOrderInsert` / `kOrderAction`（返回码复用既有 `order_insert_*` / `cancel_*` 队列）、`FakeStep::reject` 的同步拒单回调（`OnRspOrderInsert` / `OnRspOrderAction` 并回显最近请求字段）、`FakeStep::err_rtn` 的交易所异步错误回报（`OnErrRtnOrderInsert` / `OnErrRtnOrderAction`）、`inject_rtn_order` / `inject_rtn_trade` 注入助手与 6 类报单回报 `FakeCallbackKind`，由 `TestHarness::dispatch` 映射到公开 `on_*`；报单/撤单受理成功（happy）不产生即时回调（委托/成交流回报由用例注入）。`td_order_report_test` 覆盖报单录入/撤单同步拒绝（ADR 0093 口径：下单拒单一律 WARN + `popup=true`，正文带账户展示名、可得合约与订单引用、CTP 原始错误码与原文；覆盖普通错误码与资金不足、跨会话唯一匹配回落、无匹配/多义定位失败只通知、`input_order` 缺失仍通知、缺 `rsp_info`/`ErrorID=0` 不通知与撤单被拒只进消息中心；#1226 起覆盖非 `Ready` 阶段门：四类拒单回调零通知、能定位本地委托仍写 `Rejected` 行/释放预冻结/推帧落库、查不到本地委托或缺失 `input_order` 只留日志且零通知、抑制时 DEBUG 留痕；装配面 `account_id`/`popup` 由 `td_api_assembly_test` 核对）、异步错误回报（脚本步骤与显式注入两路）、`OnRtnOrder` / `OnRtnTrade` 生命周期（挂单→部分成交→全成、部分成交后撤单终态、成交落库/均价/持仓与重复 TradeID 去重、成交先于委托按唯一 OrderRef 归属）、外部单识别（`/external` 归属、撤单方式 A、外部成交、未知 OrderRef 的异步拒单不建外部单）、未知 OrderStatus 映射与跨交易日委托/成交回报丢弃；`td_session_lifecycle_test` 覆盖断线/重连（Ready 后重连重建、断线前在途查询迟到响应丢弃、重复断线与 Idle 断线、`disconnect()` 登出与 `disconnect(false)`、失败态重连恢复、带 `auth_code` 的 `open()` 重新认证）、日切与跨交易日登出（新交易日重登新日行/旧日行保留/合规清零、`set_trading_day` 活持仓 today→yd 迁移、Ready 与 LoadingInstruments 阶段跨日回报丢弃及同日缓冲对照、空/非法/SessionUnknown 交易日）、多账户/多会话隔离（双会话独立登录/落库/帧/通知归属、失败隔离、共享 `TimerQueue` 的 0 秒超时隔离、共享 `OrderIdMeta` 下 #810 会话键同 OrderRef 不串、独立虚拟时钟与返回码）、连接超时与查询看门狗（`open()` 后 30 秒连接定时器武装/断线取消与 `expire_connect_timeout_for_test` 收口、0 秒缩时看门狗经 `TimerQueue::tick()` 收口、断线取消资金/结算单查询看门狗与认证超时、持仓查询 5 分钟窗口与 3 秒重试预算耗尽）。覆盖边界：持仓查询 5 分钟超时 `kPositionQueryTimeout` 与 3 秒重试定时器无既有缩时入口，只断言排定窗口/取消/不提前触发（不新增/不扩大 `*_for_test`、不 sleep；1.5 秒流控重试定时器由 #909 的 `td_login_chain_test` / `td_query_channel_test` 既有用例覆盖）；真实 `TdSpi → 事件队列 → TdApi` 装配、`TdApi` 事件路由/三态推送/断开由 `td_api_assembly_test`（#911）覆盖；`TdApi` 自动重登排程（依赖真实墙钟登录时刻表）仍未覆盖（#911 不新增生产测试入口）。生产行为零变化：本票仅扩展测试端假 CTP 库/夹具并新增测试目标，未新增生产测试入口。

> **装配与 L3 专项测试边界（`td_api_assembly_test` / `td_l3_concurrency_test`，#911）**：两个新目标编译生产 `TdApi` 编排/配置/调度/持久化/会话实现（与 `dztd_ctp` 同源，去 `td_main.cpp`），只链假 CTP 库 `dztd_ctp_fake`（不链真实 `thosttraderapi_se`、Windows 不复制 DLL）。**不新增任何 `TdApi` 测试专用方法**：`td_api_assembly_fixture.h` 只在测试侧经静态工厂 `factory_backend()` 取回链接期假 CTP 库的后端（请求记录 / `registered_spi` / `Init` / `RegisterFront` / `Release`；经可重入锁串行化 `TdApi` 工作线程与测试线程访问）并配置 `GetApiVersion` 版本串；测试配置显式关闭 `auto_login` 排程（避免依赖真实墙钟时刻）；入站是真实 SHM 事件通道帧（`dztrader::FRAME_TD_CONNECT` / `dztrader::FRAME_TD_DISCONNECT` / `dztrader::FRAME_TD_ORDER_REQ` / `dztrader::FRAME_SHUTDOWN`），出站断言真实 `dztrader::FRAME_TD_RTN_STATUS` / `dztrader::FRAME_ACCOUNT_STATUS` / `dztrader::FRAME_ORDER_REPORT` / `dztrader::FRAME_TRADE_REPORT` 帧与 SQLite 行，回调经真实 `TdSpi` 虚方法 → 共享 MPMC 事件队列 → `TdApi::run()` 的 `process_event`/`dispatch` 驱动。`td_api_assembly_test`（2 例）：① `TD_CONNECT` → 生产 `open()`（静态工厂创建假 API、`GetApiVersion`、`RegisterSpi`/`Subscribe*`/`RegisterFront`/`Init`）→ 认证/登录/结算确认/合约/持仓/资金/结算单查询全链 → Ready（`TdSpi::OnRspUserLogin` 解析交易日经 status.date 间接验证；三态帧 LoggingIn/Ready/Offline 均断言）→ `TD_DISCONNECT` 驱动生产 `disconnect()`（`RegisterSpi(nullptr)` + `Release`）→ Offline/Idle → `dztrader::FRAME_SHUTDOWN` 退出；② `TD_ORDER_REQ` 帧 → `place_order` → 真实 `ReqOrderInsert` 记录，真实 `TdSpi::OnRtnOrder`/`OnRtnTrade` → `TdApi` 分发 → 订单/成交帧与落库均价刷新。`td_l3_concurrency_test`（2 例，pilot 中唯一新增真实回调线程的地方）：① 4 个真实回调线程并发经真实 `TdSpi` 推送 64 条外部单 `OnRtnOrder`，验证共享队列不丢/不重/不串账户（帧数、unique order_id、SQLite OrderSysID 去重计数）；② 两个真实回调线程以条件变量确定性握手制造「成交先于委托回报 + 延迟重复成交 + 跨单乱序」，验证终态/均价/TradeID 去重确定性收敛。等待均为有界条件等待 + 事件通道信号量唤醒（不用 `sleep_for` 作同步）；常规场景单测保持单线程确定性无 sleep，既有持久化/日志屏障集成用例（`td_day_load_test` / `td_persist_writer_test` / `td_login_finalize_test` / `td_position_lifecycle_test` 的两处慢提交窗口）的线程与轮询边界为试点前既有、本票未扩大。覆盖边界：`TdApi` 自动登录/登出排程（依赖真实墙钟时刻表）与自动重登恢复未纳入装配用例；持仓查询 5 分钟看门狗等既有边界不变。

### 已知限制（持仓）

- **今昨冻结未拆分落库**：**交易库 `positions` 表只有 `frozen_volume` 单列**（schema v3 只把 `instruments` 迁出交易库，这张表不变）。td 内存里冻结是 `frozen_td` / `frozen_yd` 拆分维护的（按交易所平仓扣减顺序分配：SHFE/INE 按标志，其余先昨后今溢出），但落库与 `POSITION_INFO` 帧只带合计值；读端（REST / WebUI）只看得到总冻结，无法分别展示今/昨冻结。窗口 = 本轮 schema。
- **旧会话残留写入无自愈路径**：跨进程旧会话已入队未提交的 persist 任务可能晚于新会话整组替换落地 → 当日持仓回到旧值，**要等到下一次完整成功查询（下一次登录 / 重连）才被替换**；不丢行、不产生键冲突（《帧契约：TD 数据同步》§7、ADR 0049）。
- 其余持仓准确性边界（增量累积误差与私有流缺口无自愈、期权行权/履约/到期与盘后自动组合依赖次日登录吸收、套利组合行不统计、资金刷新的事件缺失窗口）见《帧契约：TD 数据同步》§7。

### 资金快照（#250 / ADR 0055 锁定的行为）

资金查询有两个触发面、一个写入点：登录收尾链（`on_rsp_qry_investor_position` 经 `LoginFlow` 交 `PositionBook::handle_query_response` 收口 → `LoginFlow` 发起 `ReqQryTradingAccount`）与运行期按需刷新（委托 / 成交 / 出入金事件 + UI 手动刷新，见上节）；响应统一走 `AccountSession::on_rsp_qry_trading_account`（经 `apply_trading_account_row`）写库 / 推帧（`dztrader::FRAME_TRADING_ACCOUNT`）。行为由 `td_position_lifecycle_test.cpp`（会话层）、`td_persist_writer_test.cpp`（写入器层）断言库内容：

- **按 `(account_id, date)` 多日累积**：每个交易日一行最新快照；同账户同日重复查询是 upsert（覆盖余额类列与 `seq`，不追加行），历史交易日行不被改写（`SameDayFundQueryUpsertsInsteadOfAppending` / `DaySwitchFundQueriesCoexistAsTwoDayRows`）。
- **资金行只在持仓查询成功后写入**：`AccountSession::apply_trading_account_row`（由 `on_rsp_qry_trading_account` 调用）以 `position_book_.query_ok()` 守卫（`position_query_ok_` 归 `PositionBook`）——持仓查询失败时资金行不落库、不推帧，锚点日（两张快照表 `MAX(date)`，ADR 0046）不会被资金行单独推进。
- **无周期查询、事件驱动刷新**（ADR 0049 / ADR 0055）：登录收尾后由委托 / 成交 / 出入金变化与 UI 手动刷新触发按需查询；同一账户任意两笔查询间隔 ≥ 查询通道最小间隔（契约 td-config）、窗口内事件合并；失败有界退避、不改变账户状态。事件缺失（断线 / 私有流缺口）时资金停在最近一次成功查询（已知限制，契约 td-data-sync §7）。

## 配置（契约 td-config / td-status）

配置与状态 payload 都是**通用层 + 柜台 `ext` 分层**：新增接口类型只换 `ext`，通用层（`account_id` / `account_name` / `enabled` / `trading_paused` / `risk_control_enabled` / `sync_instruments` / `compliance_thresholds`；状态帧的 `state` / `date` / `login_time` / `progress_*`）不变。`account_id` 是柜台真实投资者代码（CTP 的 `UserID` 与 `InvestorID` 同值），`account_name` 是选填展示名（空 = 回落 `account_id`，ADR 0056）。**账户币种不在平台配置里**：资金回报自带的 `CurrencyID` 当前**未映射**，平台内币种为未知；`SetAccountCurrency` op 已删除（[ADR 0065](../adr/0065-account-currency-not-platform-config.md)）。类型层真相源 `apps/ctp/td/td_config.h` 与 `td_state.h`，JSON schema 以契约为唯一语义真相源。

### 配置结构与持久化

- **文件形态 = 帧形态**：`td` section 与 `RTN_TD_CONFIG` payload 同形（顶层查询通道最小间隔（契约 td-config §2.4）/ `ext` / `accounts[]`；账户 `ext` 内是 `broker_id` / `password` / `product_info` / `frontends` / `auth_code` / `app_id` / `flow_dir`）。不做「文件旧形 / 帧新形」双序列化——同一事实两处定义必然漂移。代价：**旧扁平格式（连接参数直接在账户对象上）不再兼容**，开发期无迁移义务。持仓查询间隔已随 [ADR 0049](../adr/0049-position-pure-incremental-no-periodic-query.md) 删除；qry_account_interval_s / qry_flush_interval_ms 已随 [ADR 0055](../adr/0055-td-query-channel-event-driven-fund-refresh.md) 删除。
- **启动加载两级语义**（契约 td-config §6）：文件 / `td` section **缺失** → 用默认值 + 原子修复文件（自愈，首次启动的正常形态，写失败只记 ERROR 不阻断）；内容**非法或不可用**（JSON 解析失败 / section 类型不符 / 文件存在但无法打开或读取 / 含已删除的 `ext.user_id` / CTP `account_id` 超 12 字节）→ 记 CRITICAL 后**退出非零码**，不回落默认值、不写回覆盖原文件。理由：账户连接参数是运维资产，静默清空比启动失败更危险，且自愈后的空账户集无法与"本来就空"区分。旧扁平格式因未知字段被忽略（总则 §8）不会触发解码失败，但账户 `ext` 为空 → `validate()` 以 `broker_id empty` 拒绝 → 同样致命退出；含 `ext.user_id` 的旧配置在 `load()` 阶段即按内容非法拒绝（ADR 0056 硬切，补救步骤见下条）。
- **旧配置补救（ADR 0056 硬切）**：上述两类旧配置（账户 `ext` 含已删除的 `user_id` / 旧扁平格式致 `ext` 为空）启动即被「内容非法」拒绝，可执行补救：① 停机——部署环境停 master，开发环境 `./scripts/run-dev.sh --stop`；只停该网关用 `POST /api/td/gateways/{name}/stop`（admin，契约 rest §2.10；ADR 0053 明确不提供持久停止的 UI 按钮）。进程已因内容非法退出时可直接跳下一步；② 编辑 `$DZTRADER_HOME/configs/<网关进程名>.json`（默认 `dztd_ctp.json`），删掉整个 `td` section（其它 section 保留；也可删整份文件——其它 section 会各自自愈为默认值）；③ 重启——`td` section 缺失走**自愈**路径，进程用默认值重建该 section 并原子写回，此时账户集为空（有意不静默保留旧账户）；重启入口 = 交易接口卡片「启动进程」或重启 master；④ 在交易账户页重新添加账户，`account_id` 填柜台真实投资者代码（CTP 上限 12 字节），`account_name` 选填。
- **启动主动推一次**：`run()` 首次进入即 `report_full_snapshot()`（首帧 `report_config()`），供 dzweb 账户注册表启动快照（契约 td-config §4 场景 2）。配置在 `td_main` 中先于 `TdApi` 构造加载，推的是已加载的当前值。
- **op 收敛**：进程级柜台特有配置统一走 `SetExt`（字段级补丁），旧 `SetLockMode` 已删除，不留双实现；`ext.rules`（全局层交易规则）是本进程唯一形态——`ext.enable_lock_mode` 已随 ADR 0068 决策 10 / #584 删除（其「平仓不足反向开仓」语义由 AUTO 顺序表尾部的 `Open` 唯一表达），旧配置 / 旧请求里的该键按总则 §8 忽略，旧 `SetExt` 请求带该键记一条 WARN。账户级 op（`AddAccount` / `UpdateAccount` / `SetAccountEnabled` / `SetAccountRiskControl`）与 `SetQryIntervals` 语义见契约 §2.1；旧 `SetAccountCurrency` 已随 ADR 0065 删除（账户币种不属平台配置）。
- **三层交易规则与拍平**（#579 / [ADR 0068](../adr/0068-trading-rules-tiered-config.md)）：AUTO 开平顺序表与风控阈值支持「全局（`ext.rules`）→ 品种（`ProductID`，`SetProductRules`）→ 合约（`InstrumentID`，`SetInstrumentRules`）」三层覆盖，**每层每字段用 `std::optional` 表达「没写」**——用结构体默认值表达「没写」会让品种层只配一项就把其余字段静默清零。合并顺序 `合约 > 品种 > 全局 > 出厂默认`（AUTO 表出厂默认 `[平昨, 平今, 开仓]`；阈值缺省 `0` = 不检查）。
  - **拍平排在配置保存成功之后**：先拍平后保存失败会留下「行为已变但配置回滚」的分裂态。提交时序收敛在 `td_config_commit.h` 的 `commit_config_change`（应用 → 校验 → 持久化 → 内存生效 → 拍平/拆会话），失败路径不改内存、不拍平。
  - **扁平结果用指针间接、规则块不可变**：每合约的 `InstrumentBrief` 只多一个 `const ResolvedRules*`（112B，`static_assert` 守卫），指向 `TradingRulesSnapshot` 内部按内容去重 intern 的块（`RulesArena`）。17465 条合约通常只解析出 1~几十个不同块。配置变更 = 整表换指针，**已生成的块从不修改**；只有拍平的输入真的变了（三层规则或任一账户的风控开关，用配置前后对比判定）才重拍——与规则无关的配置 op 不为整表重挂付主循环时间——正在处理的那笔下单看到的永远是完整的一份旧规则或新规则。拍平在同一次处理轮次内完成（一次给每个已装载合约重挂指针；期间不处理回报）。
  - **盘中改配置只管下一笔下单**（ADR 0068 决策 13）：规则在 `place_order` 入口读、不在委托生命周期里回读，在飞委托的回报与撤单不受影响。
  - **规则块的消费方**：`AUTO 顺序表` 自 #580 起由 `place_order` → `plan_order` 真实消费（下单热路径一次指针解引用取全）；风控开关与两个阈值自 #584 起由 `place_order` → `check_order_risk` 消费（`RiskContext` 一次填全，风控层不再查表）。测试经 `instrument_brief_for_test` 的 `resolved_rules` 断言「值来自拍平而非现场推导」。
- **状态保护**（契约 td-config §2.1）：`UpdateAccount` 仅当请求触及连接参数（`ext` 内任何键）时拒绝——只改 `account_name` 等通用层字段任意会话状态可改（ADR 0056 决策 3）。`RemoveAccount` **不受状态保护**：配置持久化成功后，若目标账户仍有活跃会话，立即销毁会话并推终态 Offline（ADR 0045 决策 5；交易数据不删）。其余 op 不受状态保护。
- **失败四件套**（总则 §8）：回滚旧值 + 日志 + `NOTIFY_UI` 错误通知（默认只进消息中心）+ 回 `RTN_TD_CONFIG` 旧值，清前端 pending。
- **唯一性边界**：本进程只查自身配置文件内 `account_id` 重复与 `account_name` 的展平唯一（与 `account_id` 同一命名空间、NFC 比较），**不是**跨网关防线——跨网关唯一性由 dzweb 权威校验（契约 td-config §5 / §7，ADR 0045 / ADR 0056）。

### 状态上报

- 账户级细状态 `RTN_STATUS` 的 `instance_id = account_id`（总则 §5 / ADR 0056，不携带进程名、不用复合键），**账户身份就是 `account_id`**。
- `date` 是**会话交易日**（登录响应确定），断线（`Disconnected`，SDK 自动重连中）期间不清空——它是本交易日全部业务数据的时间锚；进入 `Idle` 才清 `date` / `login_time` / `ext.sys_version`（`ext.api_version` 是进程生命周期常量，保留）。
- 日切（会话交易日变化，含日切后重新登录）以新 `date` 全量推送；前端以字段值变化为准，不自行推断清空时机。
- 未知枚举计数挂在 `ext.unknown_*`（口径见《帧契约：交易网关状态》§2.3）。

### 未知枚举：为什么 CTP 侧没有编译期防线（issue #367 故事 12）

本仓**放弃**用编译器抓「CTP 枚举新增值没被映射」，因为 `-Wswitch` 在 CTP 侧**永不生效**（实测确认，不是可以选的）：

- **CTP 侧**：枚举是 `char` 的 typedef 加 `char` 字面量宏（如 `#define THOST_FTDC_OST_AllTraded '0'`）。对 `char` 做 `switch` 时 `-Wswitch` 永远不可能触发——这是硬限制，换编译器/换开关都不行。
- **自有枚举**：`dztrader::OrderStatus` / `dztrader::Direction` / `dztrader::PriceType` / `dztrader::PositionEffect` 等自 ADR 0101 起是 `enum class`（`-Wswitch` / `-Wswitch-enum` 对无 `default` 的 `switch` 可报漏项）；映射层为兜住 CTP 的未知码仍在 `default` 里显式处理，所以运行期防线仍必须保留。

因此本仓的映射层策略是**运行期显式化 + 计数可观测**，而不是只靠编译期检测：

- 回报方向（柜台 → 平台）：读不懂的值落成对应枚举的 `Unknown` 值（`dztrader::OrderStatus::Unknown` 等），原始字符登记到 `UnknownEnumSink`，由 `OrderManager::report_unknown_enums`（共享实现 `report_unknown_enum_sink`，`PositionBook` 查询路径复用）记 ERROR 日志 + 按种类计数（进 `RTN_STATUS.ext`）+ `notify_ui(popup=false)`；通知限频（5 分钟内最多一次），计数不受限频影响。**不触发任何查询**——取消周期查询后不存在"重查纠正"路径（[ADR 0049](../adr/0049-position-pure-incremental-no-periodic-query.md)），可观测性由计数与通知承接。
- 出账方向（平台 → 柜台）：映射函数返回 `std::nullopt`，`place_order` 本地拒单——**绝不**兜底成某个看起来最像的真实值（兜底等于向交易所发错误指令：止损单变限价单、平仓单变开仓单）。
- 未知开平标志的成交/委托**不参与持仓增量与活动委托表**（当开仓会放大敞口，当平仓会平掉对方真实持仓，两者都是撒谎）。

**CTP 侧无论如何都拿不到编译期防线**（自有枚举的 `enum class` 已由 ADR 0101 落地，不再需要「改成真枚举」的另票）。改动映射层时请照此约定：`default` 只有两种合法行为——返回对应枚举的 `Unknown` 并上报，或者返回失败由调用方拒单。

## 持久化（trade.db + market.db）

写入路由、合约装载批量缓冲、登录 flush 屏障与登录日装载读取归 `PersistCoordinator`（`apps/ctp/td/td_persist_coordinator.h` / `apps/ctp/td/td_persist_coordinator.cpp`）；两个 `PersistWriter` 由外部（`TdApi`）持有并跨账户共享，`PersistCoordinator` 只持 `PersistWriters` 引用。

本进程有**两个独立的持久化写入者**（`apps/ctp/td/td_persist_writer.{h,cpp}`，`PersistRole::Trade` / `PersistRole::Market`，
#643 / [ADR 0073](../adr/0073-market-db-split-and-version-policy.md) 决策 6）：

| 写入者 | 库 | 写什么 |
|---|---|---|
| 交易写入者 | `$DZTRADER_HOME/db/trade.db` | `orders` / `trades` / `positions` / `trading_accounts` / `settlement_statements` / `transfer_serials` 六张账户交易表（schema v6；#739 新增结算单归档表、#933 新增转账流水表、ADR 0092 在 `positions` 新增 `open_price` 开仓均价） |
| 行情写入者 | `$DZTRADER_HOME/db/market.db` | 合约字典 `instruments`（schema v2） |

**`trade.db` 不是交易真相源**（真相在柜台回报与 td 内存态）：持久化失败只降级，不阻塞交易、帧推送与 WebSocket。
schema 与业务键见 [ADR 0041](../adr/0041-sqlite-only-trade-store-schema-v1.md)，失败策略见
[ADR 0042](../adr/0042-persist-failure-backpressure-and-retry.md)，账户快照生命周期见
[ADR 0045](../adr/0045-trading-account-identity-lifecycle-and-accuracy.md)，分库与写入者拓扑见
[ADR 0073](../adr/0073-market-db-split-and-version-policy.md)。

**为什么拆两个写入者**（两条理由都**不是**「跨文件不原子」）：① 登录收尾「已提交」屏障的语义是「此前全部任务已
提交」、跨表合一，拆库后单个哨兵不再覆盖合约字典，故屏障改为两个哨兵并行等待（见「登录 flush 屏障」）；② 损坏
重建只能按库隔离——共用一套路径会让一个库的损坏误伤另一个。合约批次的写种类从交易写入者的语句映射里**移除**，
不留两套。

### 写入模型

- **每库一个 Writer 线程**（`apps/ctp/td/td_persist_writer.{h,cpp}`）：两个实例各自持有独立队列、线程、SQLite 连接
  与 `busy_timeout` 状态，互不共享——任一库的卡顿、损坏、重建都不影响另一个库的写入。本进程全部账户共用同一对
  写入者；主线程只做内存入队，Writer 线程独占各自连接与预编译语句并串行提交——单写者按序提交是账户级 `seq`
  前缀不变量的前提（《帧契约：TD 数据同步》§2）。
- **任务类型**：交易写入者认委托 / 成交 / 持仓单行 upsert / 资金单行 upsert / **结算单单行 upsert（`SettlementStatement`，PK `(account_id, date)`，登录链写入，同账户同日覆盖）** / **转账流水单行 upsert（`TransferSerial`，#933，按 `(account_id, date, serial_key)` 业务键逐行 upsert，`status` 随 `AvailabilityFlag` 覆盖最新态）** / 持仓整组重建；行情写入者只认
  **合约字典整批**。两个角色的写种类**互不相交**（只有 `FlushSignal` 屏障哨兵共用）；入队不属于本角色的写种类
  时记 ERROR 后丢弃——路由错误不得让数据写进错误的库。行的 upsert 由对应存储层的表声明单源生成幂等 SQL
  （同键覆盖最新态）；`PositionRebuild` 在批内**原位**先 `DELETE` 该账户当日持仓行再写入本组，单事务原子替换
  （只碰当日行，历史交易日行不可变，ADR 0045）。业务侧何时产生哪种任务（持仓基准重建、日切等）见「持仓维护与
  偏移转换」。
- **合约加载攒批（#624 / ADR 0071 决策 5）**：登录装载的合约行**不再逐行入队**，而是在会话内的待写缓冲里攒齐，`is_last` 时以 `PersistTask::Kind::InstrumentBatch` **一次性入队整批**（#975 起在 `PersistCoordinator`：`apps/ctp/td/td_persist_coordinator.cpp` 的 `flush_instrument_persist_buffer`），交给**行情写入者**。收益全部来自 `synchronous=FULL` 下「一批 = 一次 fsync」：逐行入队时消费者比生产者快、批次永远只有约 10 行，29811 行 ≈ 2981 次 fsync ≈ 107s（实盘实测）；攒成一批后同样数据量只提交一次事务（基准 0.4s）。三条附带约定：**缓冲上限 10 万行（约 20MB）**，超限即分批 flush（正常路径永不触发）；**失败路径也 flush**（柜台中途报错时已攒的行本身有效）；**`generation_` 变化时清空缓冲**（断连重连后陈旧行不得落库）。`orders` / `trades` 的逐条入队**刻意不动**——它们是真低频（实盘当日 59 条回报）。
- **多账户写入去重（#624 / 契约 td-config §2.2 的 `sync_instruments`）**：`instruments` 是登录时全量覆盖的字典表，而行情写入者是多账户共享的；多账户同时登录会让同一 `instrument_id` 被写 N 遍、`updated_at` 被反复刷新。因此账户级新增 `sync_instruments`（bool，**默认 false**）：`true` 的账户落库（写入 `market.db`），`false` 的账户**照常查合约、照常填内存合约表**（下单要用），只是不持久化。通常只配一个账户为 `true`，其余作备用。它在会话建立时下发（`TdApi::connect_account_by_id`），状态存于 `LoginFlow::sync_instruments_`（`AccountSession::set_sync_instruments` / `sync_instruments` 薄转发），**改后下一次登录生效**。
- **建连**：首次建连（`open()`）与 Writer 线程重连都经各自建库门面——交易写入者走 `tdstore::ensure_trade_db`
  幂等门面（建库职责归 master，td 侧兜底：缺失库补建 / 旧版本 / 坏库改名重建），行情写入者**只打开既有库**
  （不建库、不改名重建，见「坏库重建」）。随后以读写方式打开并设 `busy_timeout=15s`、WAL、`synchronous=FULL`、
  缓存 8MB、`temp_store=memory`；WAL 切换遇锁视为可重试的建连失败。`open()` 失败不抛异常（只记 ERROR + 通知），
  由 Writer 线程按退避重连（ADR 0042 决策 3）。
- **两个库都无迁移链**：DDL 由各自存储层（`tdstore` / `marketstore`）的表声明单源生成，`user_version` 不符或库
  损坏即旧库改名保留 + 新建空库（旧 dev 库、旧 `td.db` 直接丢弃，ADR 0041 决策 5 / ADR 0073 决策 4）。**当前版本：
  交易库 v6（六张交易表，新增 `settlement_statements`、`transfer_serials`，`positions` 新增 `open_price`；`instruments` 自 #645 起不在其中）、行情库 v2（三张交易小节表 + `instruments`）**。
  行内容 = 帧业务字段 + `seq` + `gateway`（写入来源 td 实例名，仅审计，不进唯一键）+ `ext`（柜台差异 JSON）；
  `date` 存 `YYYYMMDD`、时间为交易所真实时钟秒。

### trades.ext（成交结算三字段，#802）

- **键集**：`settlement_id` / `broker_order_seq` / `sequence_no`（常量单一来源 `td_persist_records.h` 的 `kTradeExtSettlementId` / `kTradeExtBrokerOrderSeq` / `kTradeExtSequenceNo`，写端 `build_trade_ext` 在 `td_persist_rows.cpp`）。值 = CTP `CThostFtdcTradeField` 的 `SettlementID`（结算编号）/ `BrokerOrderSeq`（经纪公司报单编号）/ `SequenceNo`（序号）原值，三者均为 `int`（来源 `third_party/ctp/.../ThostFtdcUserApiStruct.h`，linux / windows 两份一致）。
- **用途**：`TradeID` 单独不足以定位一笔成交——柜台侧结算要与交易所组合（#786 Out of Scope 明示的后续票）。本票**只做持久化**，成交明细查询与读端另票。
- **空值口径**：`0` = 柜台未给 → **不写键**（与 `orders.ext` 的缺省值不写键同惯例；读端缺键取 0）。不新增列、**不升 schema 版本**（#802 当时交易库 v4 不变；后续表数与版本升位见 #739 / #933 的 schema 变更）。

### transfer_serials.ext（转账流水 27 键，#933）

- **键集（27 个）**：`plate_serial`（int）、`trade_date`（str）、`trading_day`（str）、`trade_time`（str）、`trade_code`（str）、`session_id`（int）、`bank_id`（str）、`bank_branch_id`（str）、`bank_acc_type`（str）、`bank_account`（str）、`bank_serial`（str）、`broker_id`（str）、`broker_branch_id`（str）、`future_acc_type`（str）、`investor_id`（str）、`future_serial`（int）、`id_card_type`（str）、`identified_card_no`（str）、`currency_id`（str）、`trade_amount`（double）、`cust_fee`（double）、`broker_fee`（double）、`availability_flag`（str 单字符）、`operator_code`（str）、`bank_new_account`（str）、`error_id`（int）、`error_msg`（str）。值为 CTP `CThostFtdcTransferSerialField` 原文（CTP 6.7.13 无 `LongCustomerName` 字段，不写 long_customer_name；`AccountID` 由公共列 `account_id` 承载，不重复进 `ext`）；**绝不含任何密码字段**。
- **公共列映射与原始值保留**：`date` = `TradingDay`（无效回退 `TradeDate`，两者都无效跳过该行并 WARN）；`time` = `TradeTime` 墙钟秒 0..86399（缺失 / 非法 = -1）；`direction` = `TradeCode` 映射（`202001`/`102001`→`in`，`202002`/`102002`→`out`，其余→`unknown`）；`amount` = `TradeAmount`（double 全精度，非有限值跳过该行并 WARN）；`status` = `AvailabilityFlag` 映射（`'1'`→`valid`，`'2'`→`reversed`，`'0'`→`unconfirmed`，其余→`unknown`）。映射列的 CTP 原文（`trading_day` / `trade_date` / `trade_time` / `trade_code` / `trade_amount` / `availability_flag`）同样保留在 `ext` 中。
- **内部列与写入**：`serial_key` = `trade_code + "|" + plate_serial + "|" + bank_serial + "|" + future_serial` 的派生业务键（唯一索引 `(account_id, date, serial_key)` 与全序游标用；**不对外返回**）；`gateway` 为写入来源 td 实例名（审计列，不进唯一键）。每行经 `PersistTask::Kind::TransferSerial` 逐行 upsert；该表无共享 `seq`、不推帧、不进登录日装载、不参与 `MAX(seq)` 水位。

### 提交、积压与重试

- **单事务批提交**：每个 Writer 线程把队列排空为一批，按任务原始序在单事务内执行；**提交成功才出队**并放行批内 flush 哨兵。失败则整批回滚、批保留在 Writer 线程，按退避序列主动重试**同一批**：1s → 2s → 5s → 10s → 30s（末值封顶），不依赖下一次业务事件触发（ADR 0042 决策 2）。
- **队列不设上限、入队不阻塞**：调用线程只做内存入队；积压达阈值（默认 10 万条）时发一次 WARN 通知（只进消息中心、不出 toast）+ 日志，回落到阈值一半以下后重新武装（迟滞）。这是内存兜底告警，不是对交易链路的背压（ADR 0042 决策 1）。
- **重试期间新任务继续入队**，FIFO 不被破坏；DB 修复后自动追平。打开失败、锁等待、磁盘满等连接 / 执行错误走同一退避重试路径；`busy_timeout=15s` 吸收与并发只读连接（dzweb / SDK）的锁等待（ADR 0042 决策 3；《帧契约：TD 数据同步》§5）。这个 15 s 是**写端**档位：写锁在 SQLite 里是库级全局的，写者越多单次事务等待越久（10 写者实测最坏 6.08 s），读端保持 200ms 不受影响（WAL 下读者不参与写者竞争）。

### 坏库重建

- **按库隔离**：建库/写事务命中主 result code `SQLITE_CORRUPT`（11）/ `SQLITE_NOTADB`（26）（覆盖文件头非法、非 SQLite 文件）→ 关闭连接，由下一轮建连按角色处理。
  - **交易写入者**：经 `ensure_trade_db` 重建——旧库（含 `-wal` / `-shm` 伴生文件）改名 `.old-<timestamp>` 保留 + 新建空库，记 ERROR 并通知。**schema 版本不符（含升到 v6 的旧 v5 库）走同一路径**：旧库改名保留、新建空库、不做迁移（ADR 0041 决策 5 / ADR 0073 Amend (#933) / ADR 0092）。
  - **行情写入者**：**只降级、不重建**——`market.db` 是多写入者文件（td 写合约、master 建库并播种小节、第三方导入子进程 `dzdp_*` 也写——ADR 0082），改名重建只能由 master 执行（ADR 0073 决策 4）。写入者关闭连接、退避重连；master 建好/重建后按路径重新打开并追平积压。
  - 两者都**不在同一坏文件上无限重试**（ADR 0042 决策 3），且**一个库的损坏不触发另一个库的重建**（#643 AC）。
- `SQLITE_BUSY` / `SQLITE_LOCKED` 属锁竞争（可重试），**不**判定为损坏库——避免并发读者持锁时把健康库改名；建库门面探测遇 busy / locked 抛可重试错误。
- 同一批连续损坏重建设有上限（当前 3 次），达上限后只退避重试，防止坏盘无限改名（`.old-*` 副本风暴）。
- 重建后交易路径照常可用；重建前的历史查询缺口由备份 / 归档兜底（本轮不实现）。

### 通知分级

只定义通知语义，不新增持久化状态字段 / 常驻横幅（ADR 0042 决策 4）。**两个写入者的失败文案按库区分**——交易库
保存失败是「交易数据保存失败」，行情库是「合约字典保存失败」，两者不能共用一句话，否则运维分不清该修哪个库
（与契约 rest §2.9.8 两套原因码同一口径）：

- **首次失败**：ERROR + 常驻 toast（`popup=true`）1 次；
- **持续失败**：每 5 分钟最多 1 次 **ERROR**（级别由 ADR 0060 决策 5 收敛为单一级别；dzweb 按指纹折叠成一条 ×N、不重复出 toast。去重冷却默认 10 分钟，见 ADR 0061）；
- **恢复**（失败后首次提交成功）：INFO 1 次，不出 toast（只进消息中心）。

日志与通知同级、不按条 / 按批刷屏（被限频的失败只留 DEBUG 轨迹）；通知回调为空时只写日志。回调可能从 Writer 线程（失败 / 恢复）或调用 `enqueue` 的线程（积压告警）触发，实现须线程安全。

### 登录 flush 屏障

`PersistCoordinator::run_login_flush_barrier` 在登录收尾链 `kReplay → kFlush → kReady` 的 `kFlush` 阶段被 `LoginFlow` 调用：对**两个写入者各入队一个 flush 哨兵**，两个都等到此前任务
全部提交后才推进 Ready——`sync_instruments=true` 的账户登录 Ready 之后立刻查合约一定查得到（《帧契约：合约信息》
§10 的落库承诺）。两个等待**并行**（不是串行），**总超时 5s**：串行最坏会变成 10s，而超时仍照常推进 Ready 并记
ERROR + 常驻 toast 通知（ADR 0042 决策 5）。因此 **Ready 的语义是"登录完成、可交易"，不再承诺"DB 已稳定"**；失败批的
哨兵在重试期间保持 pending，持久化降级不阻塞交易、帧推送与 WS（《帧契约：TD 数据同步》§4）。登录收尾的结算单归档写入也在 `kFlush` 之前入队，因此被同一屏障覆盖（结算单落库承诺与其它登录日写入相同；查询失败 / 超时不改变屏障语义）。

### 退出与已知限制

- `stop()`：**两个写入者各自**通知 Writer 停止，对失败批做最后一次立即重试；成功则继续排空队列后退出；仍失败只记 ERROR 并退出——未提交的内存积压丢弃，登记为已知限制（ADR 0042 决策 6）。等待 Writer 退出设 30s 上限（大事务 fsync 兜底；超时则快速退出进程、跳过析构）；正常路径必须显式 `stop()`，析构仅作 best-effort 兜底。
- **关停时必须先析构 `TdApi` 再 `spdlog::shutdown()`**（共享冷路径进程壳 `apps/ctp/common/gateway_process.h` 负责关停顺序：先 `api.reset()` 再 `spdlog::shutdown()`）：`~TdApi` → `PersistWriter::stop()` 在"已经停止"的确认路径上会打 info 日志，而 shutdown 之后 default logger 为 null → SIGSEGV（退出码 11）。后果是 master 把正常关停上报成 `Crashed` 并弹「child crashed」错误通知（#440 E2E 实测；`SmokeTest` 已加 Crashed 回归断言：逐轮 drain 记录 Crashed、不依赖与快照兜底 Stopped 的先后，并在收尾留 1s 晚到观察窗）。md 侧同型风险已在 #449 对齐修复（共享进程壳同样先析构 `MdApi`；`~MdApi` 入口的关停日志让该守卫对 md 同样可红），删掉共享壳里的 `api.reset()` 会使守卫变红。
- 坏库重建后历史查询缺口由备份 / 归档兜底（本轮不实现，ADR 0042）。
- **行情库不可用不阻塞交易**：`market.db` 缺失 / 版本不符 / 损坏时，行情写入者退避重连（只降级、不重建），六张交易表照常写入、交易与帧推送不受影响；合约数据在内存里仍可用于下单，只是暂不落盘（ADR 0073 决策 4/6）。
- 跨进程旧会话已入队未提交的任务可能晚于新会话的整组替换落地：当日持仓回到旧值后**无自愈路径**，需等下一次完整成功查询（下一次登录 / 重连）替换，不丢行、不产生键冲突（《帧契约：TD 数据同步》§7；ADR 0049）。

### order_id 与外部标识

- `order_id` 唯一来源是**共享 shm 计数器**（`CHANNEL_NAME_ORDER_ID`）：td 无私有计数器；master 启动时按库内 `MAX(order_id)`（走 `idx_orders_order_id`）播种，td 侧 `OrderIdMeta::ensure_at_least` 仅作幂等兜底（ADR 0041 决策 6）。
- `OrderIdMeta` 只保留 `open_or_create` / `generate` / `ensure_at_least` / `current`（#245 收口；旧 `open_only` / `order_id()` / `name()` 已删除）。
- 柜台外部标识（CTP `order_ref` / FrontID / SessionID / OrderSysID 等）只作为 `ext` 中的**引用**：用于登录重放匹配（`order_ref`）、撤单定位（`order_ref` / `order_sys_id`）、排查对账；不建唯一约束、不参与 upsert 键 / 去重，任何路径不得用它反改 `order_id`（ADR 0041 决策 6 / ADR 0045）。

## 实例身份与改名/多实例

- **身份派生**：实例名由可执行文件名（去掉启动扩展名 `exe_stem`）在运行时派生，不提供 `--name` 覆盖；命名约束（交易网关前缀必须为 `dztd_`、第一段保留 `ctp`、若带 `_` 后缀则后缀非空且仅 `[A-Za-z0-9_-]`、总长 ≤ 63 字节、拒绝 `.` / 空白 / 路径分隔符）见总则 §5。非法名字启动即失败并输出明确原因（不静默截断），退出码为启动失败的 1；`--recover` 与既有启动/关停语义不变（自动重启仍追加 `--recover`，正常退出仍打印 `stop` 并返回 0）。TTS 变体 `dztd_ctp_tts` 同样遵循该规则。
- **改名即新实例**：新名字对应新的 `$DZTRADER_HOME/configs/<name>.json` 与新的 flow 根目录 `$DZTRADER_HOME/flow/<name>`（每账户默认子目录 `flow/<name>/<account_id>`，账户显式配置 `ext.flow_dir` 时以该目录为准）；**不自动复制配置、不自动迁移 flow、不自动回退旧名字**。配置缺失时按既有契约自愈为空账户默认配置；需要沿用账户时显式复制旧配置为新名字的配置文件并编辑（同时处理下列 `account_id` 与 `ext.flow_dir` 约束）。
- **操作清单**：
  1. **复制 exe 与运行库**：新 exe 放在 App Root 或其一层的可执行文件扫描位置（根目录 + 一级子目录，根目录优先、同 stem 去重），保留可执行位；Linux 下必须真复制而非符号链接（`/proc/self/exe` 会解析到链接目标，实例身份回落到旧名字）。CTP 运行库（Linux `.so` / Windows `.dll`）必须与 exe 同目录；`dztd_ctp_tts` 使用自己的子目录布局，复制新实例时连同该目录的 exe 与运行库一起复制。
  2. **master 动态注册与启动**：master 不会自动启动只有二进制的新名字，首次需经 WebUI（交易接口页添加/启动）或 `REQUEST_PROCESS_CONTROL` 的 `Start` 动态注册并启动；旧 `$DZTRADER_HOME/configs/dztraderd.json` 条目需移除或替换，避免 master 重启后仍尝试旧可执行文件。
  3. **账户唯一性与重复下单风险**：本进程只校验自身配置内 `account_id` 重复，跨网关唯一性由 dzweb 校验（手工复制配置文件可绕过）；**不要**把同一份含账户的配置复制给两个并行 td 实例——同一 `account_id` 并行登录会绕过全局唯一约束，并在帧路由层导致重复下单。新实例应从空账户开始，或只保留不与其它实例冲突的账户。
  4. **`ext.flow_dir` 不得共享**：两个实例不得指向同一个 `ext.flow_dir`；默认（留空）按实例名自动构造 `$DZTRADER_HOME/flow/<name>/<account_id>/`，复制配置后已显式配置的 `ext.flow_dir` 必须改为独立目录或清空。
  5. **命名限制**：遵守总则 §5 的前缀、`ctp` 第一段、后缀字符集、63 字节上限与禁用字符规则；常见合法/非法名字示例见下。

```text
合法：dztd_ctp、dztd_ctp_v769、dztd_ctp_tts（md 侧同类：dzmd_ctp、dzmd_ctp_02）
非法：dztd_ctp_v7.6.9（点号，拒绝而非截断）、dztd_v769_ctp（第一段不是 ctp）
```

## 设计原则

- **锁选型对齐并发模型**：单写者用轻量自旋锁（进程内跨线程互斥）；多写者用崩溃安全的进程锁（跨进程互斥）；读取端无锁。锁不跨出通道边界。
- **实时写入优先于后台维护**：两者竞争时，实时写入优先，后台维护不得长时间占用。
- **主动与被动职责分明**：维护要么由定时器主动触发、要么按到达帧被动响应，由主线程集中承载，不混淆。
- **宁多勿少，容错优先**：具不确定性的操作采用乐观策略，宁可多发 / 多收也不漏，正确性优先于资源精确。
- **多账户隔离**：账户状态与回报互不干扰，单账户异常不影响其他账户的登录、查询与交易。
- **异常自愈并记录告警**：非本进程原因的异常，由自动调度恢复，同时记录日志、上报告警，供排查而非静默或阻塞。
- **无轮询**：一切事件源均由信号量或回调驱动，绝不采用轮询。
- **事件驱动、单一宿主**：全部延时调度由统一宿主承载，复用信号量超时唤醒，无多余线程。
