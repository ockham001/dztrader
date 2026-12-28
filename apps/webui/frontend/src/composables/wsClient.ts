import { ref, readonly } from 'vue'
import type { Ref } from 'vue'
import { expireSession, readAccessToken, refreshAccessToken } from '@/api/authRefresh'
import type { RefreshOutcome } from '@/api/authRefresh'
import { useMarketSourcesStore } from '@/stores/marketSources'
import { useAuthStore } from '@/stores/auth'
import { runDataRecovery } from '@/composables/dataRecovery'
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
// auth failed 恢复流程进行中（共享刷新在飞）：恢复探活事件在此期间忽略
let authRecoveryInProgress = false
// 已为 auth failed 刷新成功并重连：若新连接再次 auth failed 说明刷新成功但重试仍被拒
// （服务端在 open 之后才发 auth failed，故该标记保留过 onopen；普通 onclose / 探活重建 /
// disconnect() 复位，避免久远失效的旧标记误伤后续会话）
let refreshedForAuthFailed = false
// document/window 恢复探活监听是否已绑定（幂等 guard，随 disconnect 解绑）
let probeListenersBound = false

const MAX_RECONNECT_ATTEMPTS = 5
const HEARTBEAT_INTERVAL_MS = 30_000
const RECONNECT_BASE_DELAY_MS = 3_000
// 重连退避随机抖动上限：在基准延迟上叠加 [0, 50%) 随机量（random=0 退化为精确基准）
const RECONNECT_JITTER_RATIO = 0.5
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

function clearReconnectTimers(): void {
  if (reconnectTimer) {
    clearTimeout(reconnectTimer)
    reconnectTimer = null
  }
  if (recoveryTimer) {
    clearTimeout(recoveryTimer)
    recoveryTimer = null
  }
}

/** 解绑旧 socket 的回调再关闭：防止旧连接的 onopen/onmessage/onerror/onclose 回写全局状态或再调度重连 */
function detachAndCloseSocket(socket: WebSocket | null): void {
  if (!socket) return
  socket.onopen = null
  socket.onmessage = null
  socket.onerror = null
  socket.onclose = null
  try {
    socket.close()
  } catch {
    // 已关闭 / 不可关闭的套接字：忽略
  }
}

function scheduleReconnect(): void {
  if (manualClose) return
  if (reconnectAttempts >= MAX_RECONNECT_ATTEMPTS) {
    connectionState.value = 'failed'
    // 设计 §5.1：failed 终态 30s 后重置退避重试（7×24 下 dzweb 重启可自愈，无需人工刷新）。
    // 契约 webui-ws §6：30s 恢复定时器是固定值，不加抖动。
    if (recoveryTimer) clearTimeout(recoveryTimer)
    recoveryTimer = setTimeout(() => {
      recoveryTimer = null
      reconnectAttempts = 0
      connect()
    }, RECOVERY_DELAY_MS)
    return
  }
  const baseDelay = RECONNECT_BASE_DELAY_MS * Math.pow(2, reconnectAttempts)
  const delay = Math.floor(baseDelay * (1 + Math.random() * RECONNECT_JITTER_RATIO))
  reconnectAttempts++
  connectionState.value = 'reconnecting'
  if (reconnectTimer) clearTimeout(reconnectTimer)
  reconnectTimer = setTimeout(() => {
    reconnectTimer = null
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

/**
 * auth failed 处理（契约 webui-ws §1/§6，ADR 0094）：先静默刷新一次再重连，
 * 只有刷新失败（invalid）或刷新成功但重试仍被拒才清会话并跳登录。
 * 普通连接关闭永不经过此路径（永不清会话）。
 */
async function handleAuthFailed(): Promise<void> {
  if (authRecoveryInProgress) return
  authRecoveryInProgress = true
  try {
    if (refreshedForAuthFailed) {
      // 刷新成功后的新连接再次被拒：不再二次刷新，清会话并停止重连
      refreshedForAuthFailed = false
      expireSession()
      disconnect()
      return
    }

    // 立即静默关闭旧连接：停心跳、清重连/恢复定时器、解绑旧回调，防旧 onclose 再调度
    stopHeartbeat()
    clearReconnectTimers()
    const oldSocket = ws
    ws = null
    detachAndCloseSocket(oldSocket)
    connectionState.value = 'reconnecting'

    let outcome: RefreshOutcome
    try {
      outcome = await refreshAccessToken()
    } catch {
      outcome = { ok: false, reason: 'transient' }
    }

    if (outcome.ok) {
      if (manualClose) return
      // 刷新成功后共享模块已写回新令牌并通知 auth store；用最新令牌立即重连
      refreshedForAuthFailed = true
      reconnectAttempts = 0
      connect()
      return
    }

    if (outcome.reason === 'invalid') {
      // invalid：共享模块已 expireSession() 清会话并跳 /login；只停连。
      // 不得再调 auth.logout()（会 POST /api/auth/logout 吊销刷新令牌）。
      disconnect()
      return
    }

    // transient：不清会话（localStorage / auth store 保持原样），按既有退避重连
    refreshedForAuthFailed = false
    scheduleReconnect()
  } finally {
    authRecoveryInProgress = false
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
      // 鉴权失败 ≠ 普通关闭：先通过共享刷新模块静默刷新一次再重连（#1183，ADR 0094）；
      // 刷新 invalid 由共享模块清会话并跳登录，刷新成功但重试仍被拒才在此处 expireSession。
      // 精确匹配：契约 webui-ws §1 该错误只有这一个固定字面量（无 code 字段），
      // 后面其它 error（bad json 等）文案里可能提到同样的词，不能误判。
      if (message === 'auth failed') {
        void handleAuthFailed()
      }
      return
    }
    const payload: unknown = msg.data ?? msg.payload      // data 键（领域消息）优先，payload 键（控制消息）兜底
    const handler = handlers.get(msg.type)
    if (handler) handler(payload as never, msg.instance_id)
    // 未注册类型静默忽略（对应原 default: break）
  } catch { /* Ignore JSON parse errors */ }
}

function handleVisibilityChange(): void {
  if (document.visibilityState === 'visible') {
    handleRecoveryProbe()
  }
}

function handleFocus(): void {
  handleRecoveryProbe()
}

function handleOnline(): void {
  handleRecoveryProbe()
}

function bindProbeListeners(): void {
  if (probeListenersBound) return
  probeListenersBound = true
  document.addEventListener('visibilitychange', handleVisibilityChange)
  window.addEventListener('focus', handleFocus)
  window.addEventListener('online', handleOnline)
}

function unbindProbeListeners(): void {
  if (!probeListenersBound) return
  probeListenersBound = false
  document.removeEventListener('visibilitychange', handleVisibilityChange)
  window.removeEventListener('focus', handleFocus)
  window.removeEventListener('online', handleOnline)
}

/**
 * 恢复探活（契约 webui-ws §6）：visibilitychange(visible) / focus / online 共用。
 * 未 OPEN 或距上次 pong 超 HEARTBEAT_STALE_MS → 关闭旧连接、重置退避并立即重连；
 * OPEN 且心跳陈旧（> HEARTBEAT_INTERVAL_MS）→ 立即补发一次 ping；心跳新鲜则无动作。
 */
function handleRecoveryProbe(): void {
  if (authRecoveryInProgress || manualClose) return
  const socket = ws
  const now = Date.now()
  if (!socket || socket.readyState !== WebSocket.OPEN || now - lastPongAt > HEARTBEAT_STALE_MS) {
    stopHeartbeat()
    clearReconnectTimers()
    refreshedForAuthFailed = false
    reconnectAttempts = 0
    ws = null
    detachAndCloseSocket(socket)
    connect()
    return
  }
  if (now - lastPongAt > HEARTBEAT_INTERVAL_MS) {
    socket.send(JSON.stringify({ type: 'ping' }))
  }
}

export function connect(): void {
  if (ws && (ws.readyState === WebSocket.OPEN || ws.readyState === WebSocket.CONNECTING)) {
    return
  }

  // 清理可能遗留的重连/恢复定时器（failed 态 30s 恢复定时器与手动 connect 叠加会双建连）
  clearReconnectTimers()

  manualClose = false
  const token = getToken()
  if (!token) {
    connectionState.value = 'failed'
    lastError.value = 'No JWT token'
    return
  }

  // 恢复探活监听跟随客户端生命周期：有 token 真正建连时幂等绑定，disconnect 解绑
  bindProbeListeners()

  connectionState.value = reconnectAttempts > 0 ? 'reconnecting' : 'connecting'

  let socket: WebSocket
  try {
    // 每次建连现读 localStorage 中的最新访问令牌构造 URL（重连 / 刷新后均取新值）
    socket = new WebSocket(buildUrl())
  } catch {
    scheduleReconnect()
    return
  }
  ws = socket
  socket.binaryType = 'arraybuffer'

  socket.onopen = () => {
    if (ws !== socket) return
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
    // 行情源列表 REST 拉取保留（快照 vs REST 职责分工 §5.1：列表以 DB 为真相源，
    // snapshot 不重建列表）；其余已初始化的 REST 基线由下方统一恢复入口重拉（ADR 0096）。
    const store = useMarketSourcesStore()
    store.loadSources().catch((err: unknown) => {
      console.warn('reconnect loadSources failed', err)
    })
    // 角色/状态同步：连接（含被踢后重连）成功后向后端拉取当前登录用户最新信息，
    // 使 isAdmin 等缓存角色与服务端实时一致（角色降级时后端踢 WS 连接 → 重连即刷新）；
    // 401 由 client.ts 的共享刷新重试承接
    useAuthStore().refreshCurrentUser().catch((err: unknown) => {
      console.warn('refresh current user failed', err)
    })
    // 数据面恢复统一入口（ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条 / §6）：
    // 重连成功 = 连接恢复 + 数据面恢复完成。已初始化的 REST 基线 store 在此统一重拉并清旧错，
    // 未初始化（页面未打开）的数据源不请求；同一轮恢复重复触发由入口单飞合并。
    void runDataRecovery()
  }

  socket.onmessage = (event: MessageEvent) => {
    if (ws !== socket) return
    handleMessage(event)
  }

  socket.onerror = () => {
    if (ws !== socket) return
    lastError.value = 'WebSocket error'
  }

  socket.onclose = () => {
    if (ws !== socket) return
    stopHeartbeat()
    ws = null
    // 普通关闭不是认证失效：不清 localStorage / auth store / 不跳转，仅按退避重连
    refreshedForAuthFailed = false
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
  clearReconnectTimers()
  reconnectAttempts = 0
  refreshedForAuthFailed = false
  unbindProbeListeners()
  const socket = ws
  ws = null
  detachAndCloseSocket(socket)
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
