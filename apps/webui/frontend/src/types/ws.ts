// ===== WebSocket 消息类型（服务端 → 客户端 / 客户端 → 服务端）=====
// 自 composables/useWebSocket.ts 的 ServerMessage 迁入并扩展（P3 Task 1）
// 判别联合：data 类型经 WsDataByType 按 type 映射；真源 = 契约单源（schema → types/generated.ts）。
import type {
  ProcessStatusPayload, ProcessConfigPayload, ProgressStatus, LogConfigPayload, AutoLoginPayload, NotifyUiPayload,
  MdRtnConfigPayload, MdRtnStatusPayload, ShmConfigView, LogLine,
  SysmonSnapshotPayload, SysmonConfigPayload,
  TdOrderRow, TdTradeRow, TdPositionRow, TdTradingAccountRow, TdRecentPayload,
  TdConfigPayload, TdStatusPayload, TdPasswordUpdateRsp, TdTransferRsp, TdBankBalanceRsp,
  StrategyRegisterResult, StrategyConsoleConfig,
  SystemAlertsPayload,
  StrategyOutputPayload, StrategyOutputUnsubscribedPayload,
  SubscribeStrategyOutputAck, UnsubscribeStrategyOutputAck,
} from './generated'

// 服务端 → 客户端每类消息的 data 载荷类型（判别联合核心）
// 已收敛的用生成领域类型；未迁移的复杂域暂以 unknown，随 P1 迁移逐步收敛。
// 注：`*_ack` 为控制消息（契约 webui-ws §2.4，payload 键），条目仅用于 type 全集完整性，
// 前端当前不注册 ack handler（业务结果由领域消息/镜像推送表达，契约 §2.4）。
export interface WsDataByType {
  snapshot: unknown                              // 结构特殊：Record<instance_id, Partial<DomainPayloads>>（镜像）
  process_status: ProcessStatusPayload
  process_config: ProcessConfigPayload
  md_rtn_config: MdRtnConfigPayload
  md_rtn_status: MdRtnStatusPayload
  md_rtn_subscriptions: unknown                  // 待迁（契约 md-subscription）
  notify_ui: NotifyUiPayload
  log_config: LogConfigPayload
  log_line: { file?: string; line?: LogLine }    // 契约 webui-ws log_line（file + 单条 line）
  log_tail_unsubscribed: unknown
  data_changed: unknown
  default_password_warning: { message: string }  // 契约 webui-ws §2.3：文案由后端下发
  error: { message: string }
  pong: void
  event_shm_config: ShmConfigView
  md_shm_config: ShmConfigView
  auto_login: AutoLoginPayload
  progress: ProgressStatus
  // 契约 sysmon: 快照域（固定实例 dzsysmon）与运行期配置，前端消费随资源监控页票接入
  sysmon_snapshot: SysmonSnapshotPayload
  sysmon_config: SysmonConfigPayload
  // 契约 webui-ws §2.5 交易数据：四类增量事件（payload 即契约 rest §2.9.3/§2.9.4 行）+ 建连补发。
  // 委托/成交事件由 tdOrders/tdTrades 两份 `createTdListStore` 配置按业务键+seq 合并；
  // 持仓与资金是**绝对态**（无 sort_key），由独立的 `tdPositions` / `tdTradingAccounts` store
  // 按业务键（持仓 = account|instrument|direction，资金 = account_id）覆盖合并。
  td_order_report: TdOrderRow
  td_trade_report: TdTradeRow
  td_position_info: TdPositionRow
  td_trading_account: TdTradingAccountRow
  td_recent: TdRecentPayload
  // 契约 webui-ws §2.2 交易配置/细状态（镜像域，进 snapshot；全量覆盖、后到覆盖先到）：
  // - td_rtn_config：data = 脱敏全量配置（契约 td-config §2.4），instance_id = 网关进程名；
  // - td_rtn_status：data = 账户级细状态（契约 td-status §2.1），instance_id = 账户 ID。
  // 二者与 md_rtn_config / md_rtn_status 同型，不进 td_recent 补发环。
  td_rtn_config: TdConfigPayload
  td_rtn_status: TdStatusPayload
  // 契约 webui-ws §2.2/§5 第 21 条 / 契约 td-account-ops：改密响应（单次定音帧，帧转发非镜像域；
  // 不进 snapshot / td_recent，按 account_id + request_id 归属调用方）
  td_password_update_rsp: TdPasswordUpdateRsp
  // 契约 webui-ws §2.2/§5 第 22 条 / 契约 td-account-ops：出入金响应（rsp = 即时失败通道，
  // rtn = 银行最终结果；帧转发非镜像域，不进 snapshot / td_recent，按 account_id + request_id
  // 归属调用方，request_id=0 忽略）
  td_transfer_rsp: TdTransferRsp
  td_transfer_rtn: TdTransferRsp
  // 契约 webui-ws §2.2/§5 / 契约 td-account-ops：银行余额查询响应（单次定音帧，帧转发非镜像域；
  // 不进 snapshot / td_recent，按 account_id + request_id 归属调用方，request_id=0 忽略）
  td_bank_balance_rsp: TdBankBalanceRsp
  // 契约 webui-ws §2.3 / 契约 rest §2.14：策略注册结果（按 request_id 关联 POST /api/strategies）
  strategy_register_result: StrategyRegisterResult
  // 契约 webui-ws §2.1/§2.2 / 契约 rest §2.14：策略控制台保留配置镜像域（全量四字段、整体覆盖，
  // 后到覆盖先到；进 snapshot、不进 td_recent、广播给所有连接；保存 pending 的唯一清除信号）
  strategy_console_config: StrategyConsoleConfig
  // 契约 webui-ws §2.1/§2.2/§2.6：system_alerts 为固定挂载 dztraderd 的镜像域 + 同名 WS 全量消息
  // （连接 snapshot 的 dztraderd.system_alerts 与增量共用同一载荷）；前端全量替换、不重算、
  // 不进 td_recent；首条到达前后端检查不参与顶栏服务徽章合并
  system_alerts: SystemAlertsPayload
  // 契约 webui-ws §2.3 / 契约 rest §2.14：策略控制台实时输出（按连接定向发送、只发订阅该策略的
  // 连接；不是镜像域，不进 snapshot / td_recent、不广播；无 id，历史行 id 仅 REST 行字段）
  strategy_output: StrategyOutputPayload
  // 契约 webui-ws §2.3：服务端主动退订策略输出（发送失败 / 策略被移除），发送后该连接订阅已清除
  strategy_output_unsubscribed: StrategyOutputUnsubscribedPayload
  // 契约 webui-ws §2.4 控制消息 ACK（payload 键）
  md_connect_ack: { source: string; ok: boolean }
  md_disconnect_ack: { source: string; ok: boolean }
  // 契约 webui-ws §2.4 交易账户会话控制 ACK（契约 td-connection）：ack 仅表示已写通道，
  // 业务结果看该账户的 progress / td_rtn_status。
  td_connect_ack: { account_id: string; ok: boolean }
  td_disconnect_ack: { account_id: string; ok: boolean }
  subscribe_log_ack: { file: string }
  unsubscribe_log_ack: Record<string, never>
  subscribe_strategy_output_ack: SubscribeStrategyOutputAck
  unsubscribe_strategy_output_ack: UnsubscribeStrategyOutputAck
  query_md_subscriptions_ack: { source: string; ok: boolean }
}

// 服务端 → 客户端消息 type 联合（= WsDataByType 的 key）
export type WsServerMessageType = keyof WsDataByType

// 按 type 分布的真判别联合：值层面 `msg.type === 'x'` 才能把 msg.data 收窄到
// WsDataByType['x']。若写成单一 interface + 泛型默认值，data 类型是联合索引
// （含 unknown 键）→ 收窄失效。
export type WsServerMessage<T extends WsServerMessageType = WsServerMessageType> =
  T extends WsServerMessageType
    ? {
        type: T
        data?: WsDataByType[T]   // 领域消息（data 键）
        payload?: unknown        // 控制消息（payload 键）
        instance_id?: string
        seq?: number
      }
    : never

// 客户端 → 服务端
export type WsClientMessageType = 'ping' | 'md_connect' | 'md_disconnect'
  | 'td_connect' | 'td_disconnect'
  | 'subscribe_log' | 'unsubscribe_log'
  | 'subscribe_strategy_output' | 'unsubscribe_strategy_output'
  | 'query_md_subscriptions'

export interface WsClientMessage { type: WsClientMessageType; seq?: number; payload?: Record<string, unknown> }
