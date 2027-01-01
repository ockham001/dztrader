# 帧契约：账户登录状态

本文件覆盖 `dztrader::FRAME_ACCOUNT_STATUS` 与 `dztrader::FRAME_TD_QUERY_ACCOUNT_STATUS` 两个帧。总则见《帧契约：通用规则》。

两帧均为 **basic 广播帧**（仅 `dztrader::FrameHeader`，无扩展头，无 `instance_id`），走事件通道（总则 §4.1），身份在 payload。帧头无 `instance_id` 的帧不得依赖帧头路由（总则 §5）。

类型层真相源：`libs/strategy_api/include/dztrader/structs.h`（`dztrader::AccountStatus`）、`libs/strategy_api/include/dztrader/types.h`（`dztrader::AccountState` 三态枚举）、`libs/core/include/dztrader/core/core_struct.h`（`dztrader::AccountStatusReq`）。

**实现注记**：字段名 `date`（原 `trading_day`）已随 #243 落地；日切强制重推已随 #253 落地（td 去重缓存扩为「三态 + `date`」，同态但交易日变化必推）。dzweb 不再做交易记录镜像重建（改为在线账户集合 + `data_changed`）。

四端职责：

| 端 | `dztrader::FRAME_ACCOUNT_STATUS`（推送） | `dztrader::FRAME_TD_QUERY_ACCOUNT_STATUS`（查询） |
|---|---|---|
| td 网关 | 写端（权威） | 读端（权威应答） |
| master | 写端（平台兜底 / td 退出代推）+ 读端（建镜像） | 读端（兜底应答） |
| 策略 SDK | 读端（全量透传 → `on_account_status`） | 写端（`dz_query_account_status`） |
| dzweb | 消费（维护在线账户集合与日切感知；Ready/Offline 与日切变化广播 `data_changed`，详见《帧契约：TD 数据同步》§8） | 不消费 |

---

## dztrader::FRAME_ACCOUNT_STATUS

**语义**：账户登录状态推送（td 内部细状态聚合为三态）
**数据流**：形态 5（总则 §4.2）——basic 广播帧（身份在 payload `account_id` + `gateway_name`）；写端 = td 网关（权威回报）与 master（平台兜底应答 / td 退出代推）；读端 = 策略 SDK（全量透传 → `on_account_status`）、master（建镜像）与 dzweb（维护在线账户集合与日切感知，见《帧契约：TD 数据同步》§8）
**Payload**：struct `dztrader::AccountStatus`（104B，真相源：`libs/strategy_api/include/dztrader/structs.h`，非 JSON；字段表不重复）

**三态**（`dztrader::AccountState`，真相源 `libs/strategy_api/include/dztrader/types.h`）：

`dztrader::AccountState::Offline(0)` / `dztrader::AccountState::LoggingIn(1)` / `dztrader::AccountState::Ready(2)`

映射（真相源：`apps/ctp/td/td_state.h` 的 `account_state_of`）：

| 三态 | td 内部态（TdState） |
|---|---|
| Offline | Idle、Disconnected |
| LoggingIn | Connecting、Connected、Authenticating、AuthFailed、Authenticated、LoggingIn、LoginFailed、LoggedIn、Confirming、SettlementConfirmFailed、LoadingInstruments、InstrumentsLoadFailed、PositionQueryFailed、QueryingSettlement（登录全过程，含五个失败态） |
| Ready | Ready（= TdHealth::Up，可下单可查询） |

**触发场景**（写端 = td 网关，场景 8 为 master）：

1. td 启动读完配置：`config_.accounts` 全量各推一条（无会话 = Offline）
2. 三态翻转（状态转移驱动 `ACCOUNT_STATUS` 与快照驱动 `TD_RTN_STATUS` 触发点不同）：内部细状态变化不推；三态去重（per-account 推送缓存）；Offline 例外恒推（断开/删除语义依赖必达）；连接超时经会话状态通知回调走统一写出口推 Offline
3. **会话交易日变化（日切，含日切后重新登录）**：强制重推一次（`date` 更新为新交易日），使 dzweb 感知日切并广播 `data_changed`（`scope="td"`）让前端清空重拉
4. 盘中连接/断开/移除账户：新会话建立即推 LoggingIn；断开删会话前先推 Offline；remove 路径同样推 Offline（退出三路径统一：崩溃/停止/移除均推 Offline + master 清镜像）
5. 盘中配置变更致账户集变化（如新增未连接账户）：全量重推，无会话账户推 Offline（策略立即感知新账户存在且未登录）
6. `QUERY_FULL_SNAPSHOT` 响应（总则 §7）：全量重推，重启自愈
7. `TD_QUERY_ACCOUNT_STATUS` 查询应答（td 权威，应答规则见下节）
8. master 兜底：td 退出（崩溃/停止/移除，经 `notify_td_stopped` 统一）代推 Offline（`gateway_name` = ""，平台生成帧，推完即清镜像，见"镜像"）；`TD_QUERY_ACCOUNT_STATUS` 非空查询镜像未命中回 Offline（`gateway_name` = ""，平台生成帧）

**重推与去重**：启动快照、日切、账户集变化、快照查询响应、状态查询应答为全量重推路径，**绕过三态去重**（全量重推必达——重启快照/日切/查询应答必须到达重启后的新订阅者，稳态 READY 账户也不例外）；仅场景 2 的翻转推送去重。

**交易日去重边界**：日切的"强制重推"以 `date` 变化为准，不引入第四种状态；同一 `date` 内重复触发按场景 2 去重规则处理。**跨日会话已判死**（《帧契约：TD 数据同步》§3/§7「会话不得跨交易日」，#423）：会话存活期内不会出现第二个交易日，实际日切必然伴随重新登录（`Offline → LoggingIn → Ready`），"同态但 `date` 变化"只作为去重判据的防御保留。

**字段语义**：

- `date`：距纪元天数（`dztrader::Date`，语义 = 会话交易日，不是自然日）；Ready 时 = 登录返回交易日，Offline 与 LoggingIn 时 = `dztrader::Date::INVALID`（0；非法/缺失交易日回落 0）
- `gateway_name`：报告该账户状态的网关进程名（如 `dztd_ctp`）；**空串 ⇔ 该帧由平台（master）生成**（查询兜底应答与 td 退出代推两类，均属非权威兜底），非空 ⇔ td 网关权威回报——消费方据此区分权威回报 / 非权威兜底（ADR 0058）。策略侧只读用法与能力边界见"约束"

**约束**：

- basic 广播帧，所有事件通道读者可见；策略侧由 SDK 全量透传（不按策略过滤，见《帧契约：策略》拦截总则）
- `gateway_name` 的能力边界（事实陈述，ADR 0058）：① 只读运行态信息，账户身份恒为 `account_id`；② 不是稳定标识——网关名是运行期实例名（改名 / 换实例 / 账户迁移即变），跨重启不承诺连续；③ 只覆盖「当前有网关在报」的账户，不是账户全集（未启动接口的账户、以及策略重启前的历史帧都拿不到）；④ 不改变下单路由——`TD_ORDER_REQ` / `TD_ORDER_CANCEL_REQ` 是 basic 广播帧，按 payload `account_id` 归属路由，平台不支持按网关下单
- 与 `TD_RTN_STATUS` 并行分工：后者面向 dzweb UI 全量细节（17 态细状态 + 登录信息 + 登录进度 + 最近一次失败 + 结算单未确认标记，`instance_id` = 账户 ID，见《帧契约：交易网关状态》），`ACCOUNT_STATUS` 面向策略/master 三态聚合
- master 兜底与 td 权威应答可能重复，消费方幂等取最新
- 竞态窗口：td 启动快照未到时 master 可能假阴性 Offline（td 快照到达自愈）；td 崩溃到 master 补推之间策略可能已下单（Offline 仅通知，不改变订单路径）。td 退出后 `TD_QUERY_ACCOUNT_STATUS` 查询由 master 兜底回 Offline（`gateway_name` = ""，平台生成帧；td 退出代推帧同样为空串）——不存在静默窗口

**镜像**：不进 dzweb 交易记录镜像；master 维护内存镜像 `网关名→账户集` = **运行中网关当前管理的账户集**（非空 `gateway_name` 且非 Offline 帧加入镜像；Offline 帧从镜像移除——td 断开 / 删账户 / 退出前自推的 Offline 均使账户退出镜像；`gateway_name` 为空的平台生成帧整帧不入镜像，因此 master 兜底应答与 td 退出代推自身的回声都不会污染镜像）。td 退出（崩溃/停止/移除）推 Offline 后清镜像（新语义：已退出的 td 不再"管理"任何账户，保留镜像会抑制 dztrader::FRAME_TD_QUERY_ACCOUNT_STATUS 兜底、dead-td 下策略静默挂死）；重启后 td 快照（LoggingIn/Ready 帧）重建镜像。

dzweb 消费本帧维护**在线账户集合**（Ready = 在线；Offline/LoggingIn 下线）：Ready/Offline 翻转、日切与在线集合变化时广播 `data_changed`（`scope="td"`）让前端清空重拉；dzweb 不保留交易记录镜像，记录由 REST 直查交易库（语义见《帧契约：TD 数据同步》§8）。

---

## dztrader::FRAME_TD_QUERY_ACCOUNT_STATUS

**语义**：账户状态查询请求（策略 SDK `dz_query_account_status` 写入）
**数据流**：形态 5（总则 §4.2）——basic 广播帧；写端 = 策略 SDK；读端 = td 网关（权威应答）+ master（兜底应答）；dzweb 不消费
**Payload**：struct `dztrader::AccountStatusReq`（32B，真相源：`libs/core/include/dztrader/core/core_struct.h`；`account_id` 空串 = 所有账户）

**触发场景**：策略主动查询（唯一触发；无 RTN 配对——应答即 `dztrader::FRAME_ACCOUNT_STATUS` 帧，fire-and-forget）

**应答规则**：

- td（权威）：`account_id` 空 = 对 `config_.accounts` 全量应答；非空且在配置 = 应答该账户（含无会话 Offline）；非空且不在配置 = 不回（归属判断交 master）
- master（兜底）：非空且不在任何镜像 = 回 Offline（`gateway_name` = ""，平台生成帧）；空 `account_id` = 不兜底（全量查询由各 td 权威应答覆盖，td 对自身配置有最终解释权）

**约束**：

- 历史帧不重放（事件通道 Reader 从最新写位置开始）：策略启动时初始状态必须主动查询（`dz_query_account_status`），不能依赖推送回放
- 空 `account_id`（全量查询）master 恒不兜底：master 无账户全集，盲回会制造假阴性；全量查询由各 td 权威应答覆盖
- 无应答超时兜底由策略用 `dz_schedule_after` 自行实现（SDK 不做超时机制）

**镜像**：不进任何镜像（查询帧；应答帧的镜像语义见 `dztrader::FRAME_ACCOUNT_STATUS`）
