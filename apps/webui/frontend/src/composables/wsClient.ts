import { ref, readonly } from 'vue'
import type { Ref } from 'vue'
import { redirectToLogin } from '@/api/client'
import { readAccessToken } from '@/api/authRefresh'
import { useMarketSourcesStore } from '@/stores/marketSources'
import { useAuthStore } from '@/stores/auth'
import type { WsDataByType, WsServerMessageType, WsServerMessage } from '@/types/ws'

export type WsConnectionState = 'disconnected' | 'connecting' | 'connected' | 'reconnecting' | 'failed'
// handler 泛型：payload 类型按消息 type 经 WsDataByType 收敛（判别联合）
export type WsHandler<T extends WsServerMessageType = WsServerMessageType> =
  (payload: WsDataByType[T], instanceId?: string) => void

// 业务消息处理注册表：由 wsHandlers.ts 在模块加载时集中注册（注册表分发，替代原 switch）
// pong/error 为连接协议消息，留在本模块内部处理（不注册）
// 运行时以 string key 存储，注册处经泛型固化类型，分发处桥接 cast
const handlers = new Map<string, WsHandler>()

export function registerHandler<T extends WsServerMessageType>(type: T, handler: WsHandler<T>): void {
  handlers.set(type, handler as WsHandler)
}

export function unregisterHandler(type: string): void {
  handlers.delete(type)
}

// Module-level singleton state
let ws: WebSocket | null = null
let heartbeatTimer: ReturnType<typeof setInterval> | null = null
let reconnectTimer: ReturnType<typeof setTimeout> | null = null
let recoveryTimer: ReturnType<typeof setTimeout> | null = null
let reconnectAttempts = 0
let seqCounter = 0
let manualClose = false
let lastPongAt = 0  // 最近一次收到 pong 的时刻（onopen 重置，探活基准）

const MAX_RECONNECT_ATTEMPTS = 5
const HEARTBEAT_INTERVAL_MS = 30_000
const RECONNECT_BASE_DELAY_MS = 3_000
const RECOVERY_DELAY_MS = 30_000
const HEARTBEAT_STALE_MS = 2 * HEARTBEAT_INTERVAL_MS + 5_000
// 半开连接探活阈值：超过此时长未收到 pong 判定连接死亡，主动 close 走重连。
// 仅靠 onclose 无法感知半开（对端不可达但 TCP 未断），心跳必须双向校验

const connectionState = ref<WsConnectionState>('disconnected')
const lastError = ref<string | null>(null)

function getToken(): string {
  return readAccessToken() ?? ''
}

function buildUrl(): string {
  const token = getToken()
  const proto = window.location.protocol === 'https:' ? 'wss:' : 'ws:'
  return `${proto}//${window.location.host}/ws?token=${encodeURIComponent(token)}`
}

function startHeartbeat(): void {
  stopHeartbeat()
  heartbeatTimer = setInterval(() => {
    if (ws && ws.readyState === WebSocket.OPEN) {
      // 探活：距上次 pong 超过阈值 → 判定半开，强制断开触发重连路径
      if (Date.now() - lastPongAt > HEARTBEAT_STALE_MS) {
        ws.close()
        return
      }
      ws.send(JSON.stringify({ type: 'ping' }))
    }
  }, HEARTBEAT_INTERVAL_MS)
}

function stopHeartbeat(): void {
  if (heartbeatTimer) {
    clearInterval(heartbeatTimer)
    heartbeatTimer = null
  }
}

function scheduleReconnect(): void {
  if (manualClose) return
  if (reconnectAttempts >= MAX_RECONNECT_ATTEMPTS) {
    connectionState.value = 'failed'
    // 设计 §5.1：failed 终态 30s 后重置退避重试（7×24 下 dzweb 重启可自愈，无需人工刷新）
    if (recoveryTimer) clearTimeout(recoveryTimer)
    recoveryTimer = setTimeout(() => { reconnectAttempts = 0; connect() }, RECOVERY_DELAY_MS)
    return
  }
  const delay = RECONNECT_BASE_DELAY_MS * Math.pow(2, reconnectAttempts)
  reconnectAttempts++
  connectionState.value = 'reconnecting'
  reconnectTimer = setTimeout(() => {
    connect()
  }, delay)
}

function handleMessage(event: MessageEvent): void {
  // Blob — convert to text then parse
  if (event.data instanceof Blob) {
    event.data.text().then((text) => {
      handleTextMessage(text)
    }).catch((err: unknown) => {
      console.warn('ws blob decode failed', err)
    })
    return
  }

  // Text message
  if (typeof event.data === 'string') {
    handleTextMessage(event.data)
  }
}

function handleTextMessage(text: string): void {
  try {
    const msg = JSON.parse(text) as WsServerMessage
    if (msg.type === 'pong') {                       // 心跳应答（探活基准）
      lastPongAt = Date.now()
      return
    }
    if (msg.type === 'error') {                          // 连接协议错误
      const message = msg.payload && typeof msg.payload === 'object' && 'message' in msg.payload
        ? String((msg.payload as { message: unknown }).message)
        : null
      if (message !== null) lastError.value = message
      // 鉴权失败 = token 已失效：清会话（唯一实现 = auth store 的 logout）并断开连接，
      // 然后回登录页。否则会陷在「连接被拒 → 退避重连 → 再被拒」的循环里，
      // 且 /login 被路由守卫弹回面板（issue #118）。
      // 精确匹配：契约 webui-ws §1 该错误只有这一个固定字面量（无 code 字段），
      // 后面其它 error（bad json 等）文案里可能提到同样的词，不能误判。
      if (message === 'auth failed') {
        useAuthStore().logout()
        disconnect()
        redirectToLogin()
      }
      return
    }
    const payload: unknown = msg.data ?? msg.payload      // data 键（领域消息）优先，payload 键（控制消息）兜底
    const handler = handlers.get(msg.type)
    if (handler) handler(payload as never, msg.instance_id)
    // 未注册类型静默忽略（对应原 default: break）
  } catch { /* Ignore JSON parse errors */ }
}

export function connect(): void {
  if (ws && (ws.readyState === WebSocket.OPEN || ws.readyState === WebSocket.CONNECTING)) {
    return
  }

  // 清理可能遗留的重连/恢复定时器（failed 态 30s 恢复定时器与手动 connect 叠加会双建连）
  if (reconnectTimer) {
    clearTimeout(reconnectTimer)
    reconnectTimer = null
  }
  if (recoveryTimer) {
    clearTimeout(recoveryTimer)
    recoveryTimer = null
  }

  manualClose = false
  const token = getToken()
  if (!token) {
    connectionState.value = 'failed'
    lastError.value = 'No JWT token'
    return
  }

  connectionState.value = reconnectAttempts > 0 ? 'reconnecting' : 'connecting'

  try {
    ws = new WebSocket(buildUrl())
  } catch {
    scheduleReconnect()
    return
  }

  ws.binaryType = 'arraybuffer'

  ws.onopen = () => {
    connectionState.value = 'connected'
    reconnectAttempts = 0
    lastError.value = null
    lastPongAt = Date.now()  // 新连接重置探活基准
    startHeartbeat()
    // 重连补拉简化（P6，设计 §5.1）：后端连接即推全量 snapshot，snapshot 领域分发
    // 复用增量帧同一 apply 函数（process_config/process_status/md_config/md_status/progress），
    // 已承接配置镜像恢复与"清 pending"副作用，故不再需要：
    //   - refreshConfigs()（逐 source GET config 补拉 md_rtn_config）→ 冗余
    //   - marketSourcesApi.refresh()（触发后端 QUERY_ALL）→ 冗余
    // 仅保留行情源列表 REST 拉取（快照 vs REST 职责分工 §5.1：列表以 DB 为真相源，
    // snapshot 不重建列表）
    const store = useMarketSourcesStore()
    store.loadSources().catch((err: unknown) => {
      console.warn('reconnect loadSources failed', err)
    })
    // 角色/状态同步：连接（含被踢后重连）成功后向后端拉取当前登录用户最新信息，
    // 使 isAdmin 等缓存角色与服务端实时一致（角色降级时后端踢 WS 连接 → 重连即刷新）
    useAuthStore().refreshCurrentUser().catch((err: unknown) => {
      console.warn('refresh current user failed', err)
    })
  }

  ws.onmessage = handleMessage

  ws.onerror = () => {
    lastError.value = 'WebSocket error'
  }

  ws.onclose = () => {
    stopHeartbeat()
    ws = null
    if (!manualClose) {
      scheduleReconnect()
    } else {
      connectionState.value = 'disconnected'
    }
  }
}

export function disconnect(): void {
  manualClose = true
  stopHeartbeat()
  if (reconnectTimer) {
    clearTimeout(reconnectTimer)
    reconnectTimer = null
  }
  if (recoveryTimer) {
    clearTimeout(recoveryTimer)
    recoveryTimer = null
  }
  reconnectAttempts = 0
  if (ws) {
    ws.close()
    ws = null
  }
  connectionState.value = 'disconnected'
}

function send(message: Record<string, unknown>): void {
  if (ws && ws.readyState === WebSocket.OPEN) {
    ws.send(JSON.stringify(message))
  }
}

export function mdConnect(source: string): void {
  seqCounter++
  send({ type: 'md_connect', seq: seqCounter, payload: { source } })
}

export function mdDisconnect(source: string): void {
  seqCounter++
  send({ type: 'md_disconnect', seq: seqCounter, payload: { source } })
}

/**
 * 交易账户会话控制（契约 webui-ws §3 / 契约 td-connection，admin）：
 * 账户级寻址（payload `account_id`），dzweb 经账户注册表解析目标网关。
 * 前端控制入口以 REST 为主（契约 webui-ws §4），本组消息为等效便捷通道。
 */
export function tdConnect(accountId: string): void {
  seqCounter++
  send({ type: 'td_connect', seq: seqCounter, payload: { account_id: accountId } })
}

export function tdDisconnect(accountId: string): void {
  seqCounter++
  send({ type: 'td_disconnect', seq: seqCounter, payload: { account_id: accountId } })
}

export function subscribeLog(file: string): void {
  seqCounter++
  send({ type: 'subscribe_log', seq: seqCounter, payload: { file } })
}

export function unsubscribeLog(): void {
  seqCounter++
  send({ type: 'unsubscribe_log', seq: seqCounter })
}

/**
 * 策略控制台实时输出订阅（契约 webui-ws §3 / §2.3，仅 admin）：
 * 单连接同时至多订阅一个策略，重复发送即替换旧目标（切换不推退订通知）。
 * 订阅成功仅回 ack（表示已受理），实时数据由 `strategy_output` 推送。
 */
export function subscribeStrategyOutput(strategyId: string): void {
  seqCounter++
  send({ type: 'subscribe_strategy_output', seq: seqCounter, payload: { strategy_id: strategyId } })
}

export function unsubscribeStrategyOutput(): void {
  seqCounter++
  send({ type: 'unsubscribe_strategy_output', seq: seqCounter })
}

export function useWebSocket(): {
  connectionState: Readonly<Ref<WsConnectionState>>
  lastError: Readonly<Ref<string | null>>
  connect: typeof connect
  disconnect: typeof disconnect
  mdConnect: typeof mdConnect
  mdDisconnect: typeof mdDisconnect
  tdConnect: typeof tdConnect
  tdDisconnect: typeof tdDisconnect
  subscribeLog: typeof subscribeLog
  unsubscribeLog: typeof unsubscribeLog
  subscribeStrategyOutput: typeof subscribeStrategyOutput
  unsubscribeStrategyOutput: typeof unsubscribeStrategyOutput
} {
  return {
    connectionState: readonly(connectionState),
    lastError: readonly(lastError),
    connect,
    disconnect,
    mdConnect,
    mdDisconnect,
    tdConnect,
    tdDisconnect,
    subscribeLog,
    unsubscribeLog,
    subscribeStrategyOutput,
    unsubscribeStrategyOutput,
  }
}
