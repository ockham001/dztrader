// ===== WS 业务消息处理器注册表 =====
// 注册表分发（模块级副作用：import 即注册）。
// error/pong 为连接协议消息，留在 wsClient.ts 内部处理（不注册）。
import { registerHandler } from './wsClient'
import { LOG_TAIL_SEND_FAILURES_TEXT, SELF_LOG_TAIL_DISABLED_TEXT } from './logTailNotice'
import { clearByPrefix } from './marketSourcePending'
import { notifyOrderTicketReport } from './useOrderTicket'
import { notifyTdPasswordUpdate } from './tdPasswordUpdate'
import { notifyTdTransferRsp, notifyTdTransferRtn } from './tdTransfer'
import { notifyTdBankBalanceRsp } from './tdBankBalance'
import { notifyStrategyOutput, notifyStrategyOutputUnsubscribed } from './strategyConsoleLive'
import { useUserManagementStore } from '@/stores/userManagement'
import { useLogsStore } from '@/stores/logs'
import { useAuthStore } from '@/stores/auth'
import { useMdConfigStore } from '@/stores/mdConfig'
import { useNotifyStore } from '@/stores/notify'
import { useProcessStore } from '@/stores/process'
import { useProgressStore } from '@/stores/progress'
import { useMarketSourcesStore } from '@/stores/marketSources'
import { useSettingsStore } from '@/stores/settings'
import { useStrategiesStore } from '@/stores/strategies'
import { useSystemAlertsStore } from '@/stores/systemAlerts'
import { useSysmonStore } from '@/stores/sysmon'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { useTdOrdersStore } from '@/stores/tdOrders'
import { useTdPositionsStore } from '@/stores/tdPositions'
import { useTdRiskStatsStore } from '@/stores/tdRiskStats'
import { useTdStatsStore } from '@/stores/tdStats'
import { useTdTradesStore } from '@/stores/tdTrades'
import { useTdTradingAccountsStore } from '@/stores/tdTradingAccounts'
import { useToastStore } from '@/stores/toast'
import type {
  ProcessConfigPayload, ProcessStatusPayload, MdConfigPayload, TdConfigPayload, TdStatusPayload,
} from '@/types/api'

// 契约 webui-ws §2.3 `log_tail_unsubscribed.reason` 的两个取值（发送方真相源：
// apps/webui/ws_log_tail.h 的 kReasonSelfLog / kReasonSendFailures）。
const TAIL_REASON_SELF_LOGS = 'self_logs_cannot_be_tailed'
const TAIL_REASON_SEND_FAILURES = 'send failures'

/**
 * 契约 auto-login：排程是**进程级**，md（`dzmd_*`）与 td（`dztd_*`）各有自己的镜像，
 * 帧头 `instance_id` 前缀是唯一区分依据。快照与增量必须走**同一个分流函数**（#530 M5）：
 * 之前 snapshot 分支无条件喂 `mdConfigStore`，重连后 td 镜像不恢复、悬挂 pending 也不清。
 */
function applyAutoLoginBySource(instanceId: string, payload: unknown): void {
  if (instanceId.startsWith('dztd_')) {
    useTdAccountsStore().applyAutoLogin(instanceId, payload)
  } else {
    useMdConfigStore().applyAutoLogin(instanceId, payload)
  }
}

registerHandler('data_changed', (payload) => {
  // 多设备同步：后端数据变更时推送通知，前端按 scope 重新 REST 刷新
  const scope = (payload as { scope?: string } | undefined)?.scope
  if (!scope) return
  if (scope === 'market_sources') {
    // 行情源列表 DB 真相源（契约 rest §2.3/§3）：条目增删改后重新拉取
    // 失败经 store.error → View watch toast 呈现（loadSources 内部已捕获不 rethrow）
    useMarketSourcesStore().loadSources()
    return
  }
  if (scope === 'td') {
    // 契约 webui-ws §2.3：td = 交易数据基线失效（日切 / 在线集合变化 / 账户集合增减）。
    // 前端清空委托/成交/持仓/资金并重拉基线；统计无 WS 推送（§5 第 10 条），同一条消息负责
    // 「标记失效 + 立即重拉」，因此这里追加一次统计重拉而不是替换委托调用。
    void useTdOrdersStore().handleDataChanged(scope)
    void useTdTradesStore().handleDataChanged(scope)
    void useTdPositionsStore().handleDataChanged(scope)
    void useTdTradingAccountsStore().handleDataChanged(scope)
    void useTdStatsStore().handleDataChanged()
    // 合规统计（契约 rest §2.9.14）与父单统计同一失效语义：日切 / 在线集合变化后必须重拉，
    // 否则屏幕上是上一交易日或已离线账户的计数（#587）。
    void useTdRiskStatsStore().handleDataChanged()
    // 契约 webui-ws §2.3：账户注册表集合增减同样广播 scope:"td"（契约 rest §2.9.7 可观察效果），
    // 账户配置页的账户列表以注册表为视角，必须随同重拉（否则新增/删除账户后列表滞后到下次挂载）。
    void useTdAccountsStore().handleDataChanged(scope)
    return
  }
  const userManagement = useUserManagementStore()
  userManagement.refreshByScope(scope)
})

registerHandler('td_order_report', (payload) => {
  // 契约 webui-ws §2.5：委托增量事件，payload 即契约 rest §2.9.3 委托行。
  // store 内部约 10Hz 批量合并（业务键去重 + seq 大者胜 + sort_key 降序插入），
  // 这里只入队，不逐条触发重渲染（ADR 0043 决策 7）。
  useTdOrdersStore().applyOrderEvent(payload)
  // 下单板的等待态清除信号（契约 webui-ws §5 第 17 条：同 order_id 的回报到达即退出
  // 「提交中」）。面板自己按 order_id 过滤，这里不做任何判断——本模块不知道谁在等哪一笔。
  notifyOrderTicketReport(payload)
})

registerHandler('td_trade_report', (payload) => {
  // 契约 webui-ws §2.5：成交增量事件，payload 即契约 rest §2.9.3 成交行。
  // 与委托同型：只入队 + 约 10Hz 批量合并（业务键 = account|date|exchange|trade_id）。
  useTdTradesStore().applyTradeEvent(payload)
})

registerHandler('td_position_info', (payload) => {
  // 契约 webui-ws §2.5：持仓增量事件，payload 即契约 rest §2.9.4 持仓行。
  // 持仓是**绝对态**（无 sort_key）：按业务键 (account, instrument, direction) 覆盖，
  // 同键 seq 大者胜；volume=0 的零帧表示该持仓已消失 → 删行（契约 rest §2.9.1 空语义）。
  useTdPositionsStore().applyPositionEvent(payload)
})

registerHandler('td_trading_account', (payload) => {
  // 契约 webui-ws §2.5：资金增量事件，payload 即契约 rest §2.9.4 资金行。
  // 资金同样是**绝对态**（无 sort_key），业务键 = account_id：同键 seq 大者胜；
  // 同账户 seq 严格回退 = 数据重置 → store 内部清空并重拉基线（契约 webui-ws §5 第 8 条）。
  useTdTradingAccountsStore().applyTradingAccountEvent(payload)
})

registerHandler('td_recent', (payload) => {
  // 契约 webui-ws §2.5：建连补发（snapshot 之后定向一次，无事件也发空数组）。
  // 补发有界，不能替代基线：各 store 只认领自己事件类型后合并 + 重拉 REST 基线（§5 第 7 条）。
  useTdOrdersStore().applyRecent(payload)
  useTdTradesStore().applyRecent(payload)
  useTdPositionsStore().applyRecent(payload)
  useTdTradingAccountsStore().applyRecent(payload)
})

registerHandler('td_rtn_config', (payload, instanceId) => {
  // 契约 webui-ws §2.2：RTN_TD_CONFIG → WS td_rtn_config（data = 脱敏全量配置，契约 td-config §2.4），
  // instance_id = 网关进程名（镜像 domain td_config 的 key）。
  // P4 Task 5 单写化同型：tdAccounts store 为 td_config 域唯一写入点。
  // 该帧是该网关全部写操作 pending 的唯一清除信号（契约 td-config §4「回报先于/等于前端生效信号」）。
  useTdAccountsStore().applyTdConfig(instanceId, payload)
})

registerHandler('td_rtn_status', (payload, instanceId) => {
  // 契约 webui-ws §2.2：RTN_TD_STATUS → WS td_rtn_status（data = 账户级细状态，契约 td-status §2.1），
  // instance_id = 账户 ID（镜像 domain td_status 的 key；ADR 0056 决策 7：不再用复合键）。
  // 细状态是登录态/交易日/登录时间/进度的唯一来源之一（进度以契约 progress 为唯一入口），
  // 不从 td_rtn_config 推导（契约 rest §4 前端义务）。
  useTdAccountsStore().applyTdStatus(instanceId, payload)
})

registerHandler('td_password_update_rsp', (payload) => {
  // 契约 webui-ws §2.2 / §5 第 21 条：改密响应单次定音帧（帧转发非镜像域，不写 store 镜像）。
  // 只有弹窗按 `account_id + request_id` 认领自己的结果；`notify_ui` 永不作 pending 清除信号。
  notifyTdPasswordUpdate(payload)
})

registerHandler('td_transfer_rsp', (payload) => {
  // 契约 webui-ws §2.2 / §5 第 22 条：出入金即时失败/拒绝响应（RSP 仅失败通道；帧转发非镜像域，
  // 不写 store 镜像、不进 snapshot / td_recent、不触发 data_changed）。
  // 只有弹窗按 `account_id + request_id` 认领自己的结果；`notify_ui` 永不作 pending 清除信号。
  notifyTdTransferRsp(payload)
})

registerHandler('td_transfer_rtn', (payload) => {
  // 契约 webui-ws §2.2 / §5 第 22 条：出入金银行权威最终结果（帧转发非镜像域，不写 store 镜像）。
  // 只有弹窗按 `account_id + request_id` 认领自己的结果；`notify_ui` 永不作 pending 清除信号。
  notifyTdTransferRtn(payload)
})

registerHandler('td_bank_balance_rsp', (payload) => {
  // 契约 webui-ws §2.2 / §5 / 契约 td-account-ops：银行余额查询响应（单次定音帧，帧转发非镜像域，
  // 不写 store 镜像、不进 snapshot / td_recent、不触发 data_changed）。
  // 只有弹窗按 `account_id + request_id` 认领自己的结果；`notify_ui` 永不作 pending 清除信号。
  notifyTdBankBalanceRsp(payload)
})

registerHandler('log_line', (payload) => {
  // payload 已由 WsDataByType 判别联合类型化为 { file?; line?: LogLine }
  const data = payload
  if (data?.line) {
    const logs = useLogsStore()
    logs.appendLogLine(data.line)
  }
})

registerHandler('log_tail_unsubscribed', (payload) => {
  const logs = useLogsStore()
  logs.setTailEnabled(false)
  // 契约 webui-ws §2.3：reason ∈ self_logs_cannot_be_tailed | send failures。
  // #207 C2：两种都转成一次性可见提示（旧实现只在 console 记一句，用户看不到原因）。
  // 文案取自 logTailNotice：与 LogViewerTab 的禁用态文案共用同一常量，改一处两处同步。
  const reason = (payload as { reason?: string } | undefined)?.reason
  if (reason === TAIL_REASON_SELF_LOGS) {
    useToastStore().warning(SELF_LOG_TAIL_DISABLED_TEXT)
  } else if (reason === TAIL_REASON_SEND_FAILURES) {
    useToastStore().warning(LOG_TAIL_SEND_FAILURES_TEXT)
  }
})

registerHandler('snapshot', (payload) => {
  // 连接/重连后后端推送的全量镜像快照。结构：{ [instance_id]: { [domain]: payload } }。
  // P6 重连补拉简化（设计 §5.1）：snapshot 领域分发复用与增量帧相同的 apply 函数
  // （process_config/process_status/md_config/md_status/progress），幂等覆盖——
  // md_config/md_status 的 apply 承担"清 pending"副作用（onopen 不再 refreshConfigs/
  // QUERY_ALL 补拉，断线重连期间的挂起 pending 靠这里清除，否则悬挂至超时）。
  // log_config：日志进程列表经 applySnapshot 整体重建（随快照增删，保持列表一致），
  // 并兜底清 set_level pending（契约 webui-ws §6）；md_shm_config 已消费（契约 shm SHM 配置镜像，
  // 分发复用增量帧 apply）；event_shm_config 已消费（契约 shm 事件通道配置镜像，分发复用增量帧 apply）；
  // auto_login 已消费（契约 auto-login 排程镜像）；sysmon_snapshot / sysmon_config 已消费
  //（契约 sysmon 快照域与运行期配置，分发复用增量帧 apply）；system_alerts 已消费
  //（契约 webui-ws §2.6 固定实例 dztraderd 的后台评估载荷镜像，分发复用增量帧 apply）。
  const mirror = (payload ?? {}) as Record<string, Record<string, unknown>>
  const logs = useLogsStore()
  logs.applySnapshot(mirror as Record<string, { log_config?: { level?: string } }>)
  const processStore = useProcessStore()
  const mdConfigStore = useMdConfigStore()
  const progressStore = useProgressStore()
  for (const [instanceId, domains] of Object.entries(mirror)) {
    if (!domains || typeof domains !== 'object') continue
    for (const [domain, value] of Object.entries(domains)) {
      switch (domain) {
        case 'process_status':
          processStore.applyProcessStatus(value as ProcessStatusPayload)
          break
        case 'process_config':
          processStore.applyProcessConfig(value as ProcessConfigPayload)
          break
        case 'strategy_console_config':
          // 契约 webui-ws §2.1: 策略控制台保留配置镜像域，固定挂 dztraderd；
          // 快照分发复用增量帧 apply（全量覆盖 + 结算保存 pending，非法载荷忽略）。
          if (instanceId === 'dztraderd') {
            useStrategiesStore().applyConsoleConfig(value)
          }
          break
        case 'system_alerts':
          // 契约 webui-ws §2.1/§2.6: 后台评估结果镜像域固定挂 dztraderd（重连由 snapshot 恢复）；
          // 分发复用增量帧 apply（全量替换，非法载荷由 store 忽略并保留旧值），其他实例忽略。
          if (instanceId === 'dztraderd') {
            useSystemAlertsStore().applyPayload(value)
          }
          break
        case 'md_config':
          mdConfigStore.applyMdConfig({ source: instanceId, config: value as MdConfigPayload })
          break
        case 'md_status':
          mdConfigStore.applyMdStatus({ source: instanceId, status: value as Record<string, unknown> })
          break
        case 'auto_login':
          // 契约 auto-login / 契约 webui-ws §6：重连后从快照恢复排程镜像并清悬挂 pending。
          // 与增量帧共用分流函数：dztd_* → td store，其余 → md store（#530 M5）。
          applyAutoLoginBySource(instanceId, value)
          break
        case 'md_shm_config':
          // 契约 shm: snapshot 分发复用增量帧 apply（展示镜像 + 清悬挂 pending）
          mdConfigStore.applyMdShmConfig(instanceId, value)
          break
        case 'event_shm_config':
          // 契约 shm: snapshot 分发复用增量帧 apply (挂 dztraderd, 系统设置页展示)
          useSettingsStore().applyEventShmConfig(value)
          break
        case 'progress':
          progressStore.applyProgress(instanceId, value)
          break
        case 'sysmon_snapshot':
          // 契约 sysmon: 快照域固定挂 dzsysmon；重连后恢复顶栏/监控页实时镜像
          useSysmonStore().applySnapshot(value)
          break
        case 'sysmon_config':
          // 契约 sysmon §3: 配置域固定挂 dzsysmon；快照分发复用增量帧 apply
          //（重连后恢复 hide_virtual 开关状态并清悬挂的配置 pending）
          useSysmonStore().applyConfig(value)
          break
        case 'td_config':
          // 契约 td-config §8 / 契约 webui-ws §2.1: 交易网关配置域，key = 网关进程名。
          // 快照分发复用增量帧 apply——重连后恢复配置镜像并清断连期间悬挂的写操作 pending
          //（契约 webui-ws §6：快照是权威状态，悬挂 pending 只等 5s 超时兜底）。
          useTdAccountsStore().applyTdConfig(instanceId, value as TdConfigPayload)
          break
        case 'td_status':
          // 契约 td-status §3 / 契约 webui-ws §2.1: 账户级细状态域，key = 账户 ID。
          // 快照分发复用增量帧 apply（幂等覆盖，重连后恢复登录态/交易日展示）。
          useTdAccountsStore().applyTdStatus(instanceId, value as TdStatusPayload)
          break
        // log_config 已由上方 applySnapshot 整体重建并兜底清 set_level pending
      }
    }
  }
  // 契约 webui-ws §6: 快照分发后清进程类 pending（断连期间挂起的 start/stop/remove
  // 无法配对 event——快照是权威状态，悬挂 pending 只等 30s 超时兜底；
  // 此处按 source: 前缀统一清除，含 timer）。配置类 pending 由 md_config/auto_login
  // apply 承担（见各 store）。
  clearByPrefix('source:')
})

registerHandler('system_alerts', (payload) => {
  // 契约 webui-ws §2.2/§2.6：system_alerts 是固定挂 dztraderd 的镜像域 + 同名全量 WS 消息
  //（无 instance_id）；增量与 snapshot 的 dztraderd.system_alerts 同形状——每次评估产生完整
  // 替换载荷，到达即整份替换（非法载荷由 store 忽略并保留旧值），前端不重算。
  useSystemAlertsStore().applyPayload(payload)
})

registerHandler('log_config', (payload, instanceId) => {
  // 单实例日志配置增量推送（RTN_LOG_CONFIG → WS 消息 log_config）
  // payload 已由 WsDataByType 类型化为 LogConfigPayload（契约单源），instance_id 标识目标进程
  const logs = useLogsStore()
  const data = payload
  if (instanceId && data) {
    logs.applyLogConfig(instanceId, data)
  }
})

// 契约 webui-ws §2.3：payload 携带后端给出的完整中文告警文案（唯一真相源在后端），
// 前端直接取用、不硬编码（#202：旧实现忽略 payload 自写文案，改一端必漂移）
registerHandler('default_password_warning', (payload) => {
  const auth = useAuthStore()
  const message = (payload as { message?: unknown } | null)?.message
  auth.defaultPasswordWarning = typeof message === 'string' && message ? message : null
})

registerHandler('process_status', (payload) => {
  // P4 Task 5 单写:process store 为 process_status 帧唯一写入点
  // P6: event 字段（契约 process）承担进程操作 pending 清理 + Remove 成功卡片移除
  // (原 rtn_process_control 消息后端已不推送, 见 webui-ws.md §5 已知差异关闭)
  // payload 已由 WsDataByType 判别联合类型化为 ProcessStatusPayload（契约单源）
  useProcessStore().applyProcessStatus(payload)
})

registerHandler('process_config', (payload) => {
  // P4 Task 3: process_config 帧接入镜像（P1 后端已推、前端此前未消费）
  // 全量映射 { [进程名]: config, ... }，整体覆盖（覆盖天然含删除，契约 process）
  useProcessStore().applyProcessConfig(payload ?? {})
})

registerHandler('strategy_register_result', (payload) => {
  // 契约 webui-ws §2.3 / 契约 rest §2.14：策略注册结果按 request_id 关联
  // POST /api/strategies 的 pending；只有匹配当前等待 request_id 的结果才清除等待态
  // （ok=true 刷新列表；ok=false 展示失败原因；未知/不匹配忽略）
  useStrategiesStore().applyRegisterResult(payload)
})

registerHandler('strategy_console_config', (payload) => {
  // 契约 webui-ws §2.1/§2.2 / 契约 rest §2.14：策略控制台保留配置镜像域（全量四字段、
  // 整体覆盖、后到覆盖先到；进 snapshot、不进 td_recent、广播给所有连接）。
  // 唯一写入点 strategies store；到达即清保存 pending 并按生效值判定成功/失败。
  useStrategiesStore().applyConsoleConfig(payload)
})

// 契约 webui-ws §2.3 / §5 第 24 条 / 契约 rest §2.14：策略控制台实时输出按连接定向发送，
// 不是镜像域；经模块级 hub 转发给打开该策略控制台的面板（面板按 strategy_id 与订阅态过滤）。
// ack（subscribe/unsubscribe_strategy_output_ack，§2.4）仅表示受理，不注册 handler。
registerHandler('strategy_output', (payload) => {
  notifyStrategyOutput(payload)
})

registerHandler('strategy_output_unsubscribed', (payload) => {
  notifyStrategyOutputUnsubscribed(payload)
})

registerHandler('md_rtn_status', (payload) => {
  // P4 Task 5 单写:mdConfig store 为 md_rtn_status 帧唯一写入点。
  // 契约 md-status 无状态/进度字段——loginState 聚合与登录成功/登出 pending 清除由
  // RTN_PROGRESS（契约 progress）驱动；登录失败不产生 online/offline 转移，改由
  // last_error.timestamp 变化清除 login pending（契约 md-status 失败语义，见 mdConfig watch）。
  // payload 已由 WsDataByType 类型化为 MdRtnStatusPayload（契约单源）
  useMdConfigStore().applyMdStatus(payload)
})

registerHandler('md_shm_config', (payload, instanceId) => {
  // 契约 shm: RTN_MD_SHM_CONFIG → WS md_shm_config（data=ShmConfig 全量, instance_id=行情进程名）
  // 到达清 shm_config pending
  if (instanceId) {
    useMdConfigStore().applyMdShmConfig(instanceId, payload)
  }
})

registerHandler('md_rtn_config', (payload) => {
  // dzmd_ctp 配置变化时推送 (已脱敏, 契约 md-config: brokers/current_broker_name/订阅参数)
  // data: { source: 'dzmd_ctp', config: { brokers: [...], ... } }
  // P4 Task 5 单写:mdConfig store 为 md_rtn_config 帧唯一写入点
  // payload 已由 WsDataByType 判别联合类型化为 MdRtnConfigPayload（契约单源）
  const data = payload
  if (!data?.source || !data?.config) {
    console.warn('md_rtn_config payload invalid', data)
    return
  }
  useMdConfigStore().applyMdConfig(data)
})

registerHandler('auto_login', (payload, instanceId) => {
  // 契约 auto-login: RTN_AUTO_LOGIN → WS auto_login 消息 (data: {enabled, schedules}, 始终全量)
  // P6 修复: 排程/自动登录单一真相源——前端镜像 + 全量提交 SET_AUTO_LOGIN。
  // 分流由 applyAutoLoginBySource 统一承担（快照与增量同源，#530 M5）。
  if (!instanceId) return
  applyAutoLoginBySource(instanceId, payload)
})

registerHandler('notify_ui', (payload) => {
  // 纯通知帧: 仅显示, 不清 pending（契约 notify-ui）
  // pending 清理由对应 RTN 帧承担:
  //   - 配置类 pending → md_rtn_config / auto_login
  //   - 进程类 pending → process_status 的 event 字段（契约 process）
  //   - 登录类 pending → progress 状态转移（契约 progress）
  // data: { source, level, message, timestamp, popup, count?, account_id?, recent? }
  // timestamp 为契约 notify-ui 的 Unix 秒级发送方时间戳，由 notify store 统一换算为毫秒存储
  //   level 为字符串：'info' | 'warning' | 'error'（与 log level 规范全称一致）
  //   popup 是呈现面的唯一判据（ADR 0080 决策 2）：true = 常驻 toast（不自动消失、不遮挡、
  //   不阻断）；false = 只进消息中心（本 store 的 items），不弹任何 toast
  //   count: dzweb 的去重折叠计数（ADR 0060 决策 4）；前端就地更新已有条目，不新增行
  //   account_id: 可选账户维度，参与折叠指纹对齐（ADR 0080 决策 7）
  //   recent: 可选折叠最近明细（最多 20 项、按发生时间升序的 { timestamp, message }，count>1 时
  //   必须存在；由 dzweb 折叠漏斗填写，契约 notify-ui / ADR 0098 决策 6；#1312）
  // 双 toast 修复（设计 §5.4）：notify_ui → useNotifyStore → toast，不写 error.value
  //   （error.value 仅 HTTP 失败链路写入，两通道互斥）
  // payload 已由 WsDataByType 类型化为 NotifyUiPayload（契约单源）
  const data = payload
  // level 已为字符串, 未匹配/缺失时默认 error
  const rawLevel = data?.level
  const level: 'info' | 'warning' | 'error' =
    rawLevel === 'info' ? 'info' : rawLevel === 'warning' ? 'warning' : 'error'
  useNotifyStore().push(
    data?.message ?? '',
    data?.source,
    level,
    data?.popup === true,
    typeof data?.timestamp === 'number' ? data.timestamp : undefined,
    typeof data?.count === 'number' ? data.count : undefined,
    typeof data?.account_id === 'string' ? data.account_id : undefined,
    Array.isArray(data?.recent) ? data.recent : undefined,
  )
})

registerHandler('progress', (payload, instanceId) => {
  // 契约 progress 镜像：单条完整状态，后到覆盖先到（P2 后端已推，前端接入）
  // data: { min, max, current, desc? }，instance_id 标识目标进程
  if (instanceId) {
    useProgressStore().applyProgress(instanceId, payload)
  }
})

registerHandler('event_shm_config', (payload) => {
  // 契约 shm: RTN_EVENT_SHM_CONFIG → WS event_shm_config (data=ShmConfig 全量, 挂 dztraderd)
  // 到达清事件通道配置 pending; 系统设置页展示镜像
  useSettingsStore().applyEventShmConfig(payload)
})

registerHandler('sysmon_snapshot', (payload) => {
  // 契约 sysmon: RTN_SYSMON_SNAPSHOT → WS sysmon_snapshot（固定实例 dzsysmon）
  // 顶栏 CPU 徽章与资源监控页消费同一镜像，刷新基线由发送方推送间隔（默认 5s）决定
  useSysmonStore().applySnapshot(payload)
})

registerHandler('sysmon_config', (payload) => {
  // 契约 sysmon §3: RTN_SYSMON_CONFIG → WS sysmon_config（固定实例 dzsysmon，全量生效配置）
  // 到达即清「显示全部网卡」配置 pending —— REST 只表示已下发，本消息才是生效信号
  //（校验失败时发送方回推旧值，开关因此回弹到真实生效值）
  useSysmonStore().applyConfig(payload)
})
