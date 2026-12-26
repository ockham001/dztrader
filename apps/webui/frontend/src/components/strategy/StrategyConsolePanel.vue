<script setup lang="ts">
/**
 * 策略控制台面板（#1010 历史回看 + #1012 实时输出订阅 + #1013 输入区 + #1173 正序展示与贴底跟随，
 * 契约 rest §2.14 / §4；契约 webui-ws §2.3 / §3 / §5 第 24 条 / §6）。
 *
 * - 历史回看（#1010）：游标分页 + 加载 / 空 / 降级 / 错误 / 分页失败 + 截断提示；只按策略 ID
 *   查询（`GET /api/strategies/{id}/console/io`）；非管理员不发起请求。服务端仍按 id 倒序
 *   （最新在前）分页返回，前端展示统一按时间正序（最旧在上、最新在下）。
 * - 实时输出（#1012）：打开 / 切换策略先退订旧目标再订阅新目标（单连接至多一个策略订阅），
 *   订阅先于/同时于加载历史；关闭 / 卸载退订；重连（重新 connected）后重新订阅并重拉历史。
 *   收到 `strategy_output_unsubscribed` 清除订阅态并按 reason 展示中文提示（不销毁历史）。
 * - 合并与顺序（#1173）：实时条目经模块级 hub 接收（仅当前策略、仅订阅态），展示行 computed
 *   调用 `mergeStrategyConsoleRows` 纯函数：实时条目按「方向 + 内容 + 时间窗」对历史行做边界
 *   去重（一行只消一条），历史页反转为时间正序，实时条目（含 direction="in" 输入回显）按
 *   到达顺序追加到底部；历史首屏到达前收到的实时条目保留，历史到达后按去重结果展示。
 * - 贴底跟随（#1173）：维护「是否在底部」（`scrollHeight - scrollTop - clientHeight <= 24px`）。
 *   在底部时新输出 / 回显到达后自动滚到底（`scrollTop = scrollHeight`）；用户上翻后不抢滚动并
 *   显示「回到底部」入口（有新输出时带条数提示）；点击入口或手动滚回底部（scroll 事件距底 ≤ 阈值）
 *   恢复跟随并清提示。打开 / 切换策略 / 重试首屏成功进入 ready、发送输入、自身回显（匹配当前
 *   待回显内容且当前策略 / 订阅态）到达时强制回底并恢复跟随；边界去重掉的消息不算新输出。
 * - 行渲染：方向标签（「输入」/「输出」文本，不只靠颜色）+ UTC 毫秒时间戳格式化 +
 *   完整原文 `<pre>`（保留空白 / 换行，不截断、不使用 v-html）；行按方向带背景色与提示符
 *   强调色（文本标签仍是主指示，颜色只是辅助）。
 * - 分页（#1173）：`next_cursor !== null` 显示「加载更多」，位于日志滚动区顶部（所有日志行之前），
 *   以 `before_id=next_cursor` 加载更早一页插到日志顶部；失败保留已有数据并在顶部显示可重试
 *   错误（与加载更多按钮相邻）；插入前记录 scrollHeight / scrollTop，DOM 更新后恢复视口锚点
 *   （旧 scrollTop + 新增 scrollHeight）并按新距离重算是否在底部（不强制拉到底部）。
 * - 控制台输入（#1013）：仅管理员面板内渲染；仅 `state=Running && enabled=true` 可用，否则
 *   textarea / 发送按钮禁用并展示可见中文原因（aria-describedby 关联）。发送经
 *   `POST /api/strategies/{id}/console/input`，content 原样发送（不 trim、不按换行拆分、不做
 *   命令解析）；Enter 在 textarea 内换行，Ctrl/Cmd+Enter 或按钮提交。发送后不乐观追加行：
 *   回显只来自 WS `strategy_output`（direction="in"，内容匹配当前待回显内容）；回显可先于
 *   HTTP 200 到达。HTTP 成功清空输入并等待回显（10s 超时提示、不自动重发）；HTTP 失败保留
 *   输入并展示错误；切换策略 / 卸载清理状态与定时器、忽略旧请求响应。
 * - 可调尺寸布局（#1174）：面板铺满浮窗内容区（flex 列 + 可收缩）；日志区自适应填满剩余
 *   高度并内部滚动（取消旧的视口百分比上限）；输入区固定底部（flex-shrink: 0 + margin-top: auto）。
 */
import { computed, nextTick, onBeforeUnmount, ref, watch } from 'vue'
import { strategiesApi } from '@/api/strategies'
import { formatDateTime } from '@/composables/format'
import {
  strategyConsoleInputDisabledReason,
  strategyConsoleInputErrorText,
  strategyConsoleIoErrorText,
  strategyConsoleIoReasonText,
  strategyOutputUnsubscribedReasonText,
} from '@/composables/strategyErrors'
import {
  STRATEGY_CONSOLE_BOTTOM_THRESHOLD_PX,
  mergeStrategyConsoleRows,
  onStrategyOutput,
  onStrategyOutputUnsubscribed,
  type StrategyConsoleDisplayRow,
  type StrategyConsoleLiveEntry,
} from '@/composables/strategyConsoleLive'
import { useFieldId } from '@/composables/useFieldId'
import { useWebSocket } from '@/composables/wsClient'
import { useAuthStore } from '@/stores/auth'
import type { StrategyConsoleIoItem, StrategyItem } from '@/types/api'

const props = defineProps<{
  strategyId: string
  /** 当前策略状态（可选）：缺省视为状态未知 → 输入区禁用并显示可见原因 */
  strategy?: Pick<StrategyItem, 'state' | 'enabled' | 'restart_pending'> | null
}>()

const auth = useAuthStore()
const isAdmin = computed(() => auth.isAdmin)
const ws = useWebSocket()
const fieldId = useFieldId()

type Phase = 'idle' | 'loading' | 'ready' | 'degraded' | 'error'

const phase = ref<Phase>('idle')
const items = ref<StrategyConsoleIoItem[]>([])
const nextCursor = ref<string | null>(null)
const degradedReasonText = ref('')
const errorText = ref('')
const loadingMore = ref(false)
const loadMoreError = ref('')

// 贴底跟随状态（#1173）
/** 日志滚动区元素（phase=ready 时存在） */
const logEl = ref<HTMLElement | null>(null)
/** 是否处于底部（距底 ≤ 24px）：true = 新输出 / 回显自动跟随滚到底 */
const atBottom = ref(true)
/** 用户上翻期间到达的新输出条数（回到底部入口提示；点击 / 滚回底部 / 强制回底清零） */
const unseenCount = ref(0)

// 实时输出状态（#1012）
const liveEntries = ref<StrategyConsoleLiveEntry[]>([])
const liveSubscribed = ref(false)
const liveNotice = ref('')
let liveSeq = 0
// 当前已向服务端建立的订阅目标；null = 未订阅（切换 / 关闭 / 收到服务端退订后清空）
let subscribedStrategyId: string | null = null

// 会话序号：切换策略 / 重置 / 卸载时自增，晚到的旧响应一律丢弃
let sessionToken = 0

// 控制台输入（#1013）
const CONSOLE_INPUT_ECHO_TIMEOUT_MS = 10_000
const inputFieldId = fieldId('console-input')
const inputReasonId = fieldId('console-input-reason')
const inputText = ref('')
const inputSubmitting = ref(false)
const awaitingEcho = ref(false)
const inputError = ref('')
const echoTimedOut = ref(false)
/** 当前等待回显的输入内容与请求序号（同一时刻至多一笔待回显） */
let pendingEchoContent: string | null = null
let pendingEchoRequestId = 0
/** 输入请求序号：切换策略 / 卸载 / 重置时自增，晚到的旧请求响应一律丢弃 */
let inputSeq = 0
let echoTimer: ReturnType<typeof setTimeout> | null = null

const inputDisabledReason = computed(() => strategyConsoleInputDisabledReason(props.strategy))
const inputEnabled = computed(() => inputDisabledReason.value === '' && isAdmin.value)
const inputControlsDisabled = computed(
  () => !inputEnabled.value || inputSubmitting.value || awaitingEcho.value,
)
const inputSendDisabled = computed(
  () => inputControlsDisabled.value || inputText.value.length === 0,
)

function resetState(): void {
  items.value = []
  nextCursor.value = null
  degradedReasonText.value = ''
  errorText.value = ''
  loadingMore.value = false
  loadMoreError.value = ''
  // 打开 / 切换策略 / 重连重载历史时重置贴底状态（ready 后强制回底）
  atBottom.value = true
  unseenCount.value = 0
}

function resetLiveState(): void {
  liveEntries.value = []
  liveNotice.value = ''
  liveSubscribed.value = false
}

/** 日志滚动区是否位于底部：距底 ≤ 阈值（24px） */
function isLogAtBottom(el: HTMLElement): boolean {
  return el.scrollHeight - el.scrollTop - el.clientHeight <= STRATEGY_CONSOLE_BOTTOM_THRESHOLD_PX
}

/** 按当前滚动几何重算是否在底部（scroll 事件 / 加载更早一页锚定后） */
function reconcileAtBottom(el: HTMLElement): void {
  if (isLogAtBottom(el)) {
    atBottom.value = true
    unseenCount.value = 0
  } else {
    atBottom.value = false
  }
}

/** 强制滚到底部并恢复跟随、清空新输出提示（日志区尚未渲染时只重置状态） */
function scrollLogToBottom(): void {
  atBottom.value = true
  unseenCount.value = 0
  const el = logEl.value
  if (!el) return
  el.scrollTop = el.scrollHeight
}

/** 日志滚动事件入口：滚回底部（距底 ≤ 阈值）恢复跟随并清提示，上翻后不抢滚动 */
function onLogScroll(): void {
  const el = logEl.value
  if (el) reconcileAtBottom(el)
}

/** 「回到底部」入口点击：滚到底、隐藏入口并恢复跟随 */
function backToBottom(): void {
  scrollLogToBottom()
}

function clearEchoTimer(): void {
  if (echoTimer !== null) {
    clearTimeout(echoTimer)
    echoTimer = null
  }
}

/** 清空输入区全部状态并递增请求序号（旧请求响应据此丢弃） */
function resetInputState(): void {
  inputSeq += 1
  clearEchoTimer()
  pendingEchoContent = null
  pendingEchoRequestId = 0
  inputText.value = ''
  inputSubmitting.value = false
  awaitingEcho.value = false
  inputError.value = ''
  echoTimedOut.value = false
}

/**
 * 发送控制台输入（契约 rest §2.14「控制台输入」）：
 * - 不乐观追加行：回显只来自 WS `strategy_output`（direction="in"）；
 * - 发请求前先记下待回显内容与请求序号：回显若先于 HTTP 200 到达也能清掉等待；
 * - HTTP 200 清空输入；回显未到则启动 10s 超时定时器并显示等待提示（不自动重发）；
 * - HTTP 失败保留输入并展示错误（超时只说结果未确认，不说已失败）。
 */
async function sendInput(): Promise<void> {
  if (
    !inputEnabled.value
    || inputSubmitting.value
    || awaitingEcho.value
    || inputText.value.length === 0
  ) return
  // 发送输入强制回到底部并恢复跟随（即使此前已上翻）
  scrollLogToBottom()
  const strategyId = props.strategyId
  const contentToSend = inputText.value
  const requestId = ++inputSeq
  inputSubmitting.value = true
  inputError.value = ''
  echoTimedOut.value = false
  clearEchoTimer()
  pendingEchoContent = contentToSend
  pendingEchoRequestId = requestId
  try {
    await strategiesApi.consoleInput(strategyId, contentToSend)
    if (requestId !== inputSeq || strategyId !== props.strategyId) return
    inputSubmitting.value = false
    inputText.value = ''
    // 回显若已先到（pendingEchoContent 已被清空）则直接结束，不进入等待态
    if (pendingEchoContent !== null && pendingEchoRequestId === requestId) {
      awaitingEcho.value = true
      echoTimer = setTimeout(() => {
        echoTimer = null
        if (requestId !== inputSeq || strategyId !== props.strategyId) return
        if (pendingEchoContent === null || pendingEchoRequestId !== requestId) return
        pendingEchoContent = null
        pendingEchoRequestId = 0
        awaitingEcho.value = false
        echoTimedOut.value = true
      }, CONSOLE_INPUT_ECHO_TIMEOUT_MS)
    }
  } catch (error: unknown) {
    if (requestId !== inputSeq || strategyId !== props.strategyId) return
    inputSubmitting.value = false
    awaitingEcho.value = false
    clearEchoTimer()
    pendingEchoContent = null
    pendingEchoRequestId = 0
    inputError.value = strategyConsoleInputErrorText(error)
  }
}

/** textarea 内 Enter 换行不提交；Ctrl/Cmd+Enter 发送 */
function onInputKeydown(event: KeyboardEvent): void {
  if (event.key !== 'Enter') return
  if (!event.ctrlKey && !event.metaKey) return
  event.preventDefault()
  void sendInput()
}

/** 本连接仍有策略输出订阅时发退订（切换旧目标 / 关闭 / 卸载 / 失去管理员资格） */
function unsubscribeStrategyOutputIfNeeded(): void {
  if (subscribedStrategyId !== null) {
    ws.unsubscribeStrategyOutput()
    subscribedStrategyId = null
  }
  liveSubscribed.value = false
}

function isCurrent(token: number, strategyId: string): boolean {
  return token === sessionToken && strategyId === props.strategyId && isAdmin.value
}

async function loadFirstPage(): Promise<void> {
  if (!isAdmin.value || !props.strategyId) {
    sessionToken += 1
    resetState()
    phase.value = 'idle'
    return
  }
  const token = ++sessionToken
  const strategyId = props.strategyId
  resetState()
  phase.value = 'loading'
  try {
    const resp = await strategiesApi.consoleIo(strategyId)
    if (!isCurrent(token, strategyId)) return
    if (!resp.available) {
      degradedReasonText.value = strategyConsoleIoReasonText(resp.reason)
      phase.value = 'degraded'
      return
    }
    items.value = Array.isArray(resp.items) ? resp.items : []
    nextCursor.value = resp.next_cursor ?? null
    phase.value = 'ready'
    // 首屏（打开 / 切换 / 重试 / 重连）进入 ready：DOM 更新后强制滚到底部、恢复跟随并清提示
    await nextTick()
    if (!isCurrent(token, strategyId) || phase.value !== 'ready') return
    scrollLogToBottom()
  } catch (error: unknown) {
    if (!isCurrent(token, strategyId)) return
    errorText.value = strategyConsoleIoErrorText(error)
    phase.value = 'error'
  }
}

async function loadMore(): Promise<void> {
  if (!isAdmin.value || phase.value !== 'ready' || loadingMore.value) return
  const cursor = nextCursor.value
  if (cursor === null || cursor === '') return
  const token = sessionToken
  const strategyId = props.strategyId
  loadingMore.value = true
  loadMoreError.value = ''
  try {
    const resp = await strategiesApi.consoleIo(strategyId, { beforeId: cursor })
    if (!isCurrent(token, strategyId)) return
    if (!resp.available) {
      // 既有数据保留；把降级原因作为分页错误展示，允许重试
      loadMoreError.value = strategyConsoleIoReasonText(resp.reason)
      return
    }
    // 更早一页插到日志顶部（展示仍为最旧→最新）：插入前记录滚动几何，DOM 更新后恢复视口锚点
    // （旧 scrollTop + 新增 scrollHeight，已读内容不跳动），并按新距离重算是否在底部
    const el = logEl.value
    const previousScrollHeight = el?.scrollHeight ?? 0
    const previousScrollTop = el?.scrollTop ?? 0
    items.value = items.value.concat(resp.items ?? [])
    nextCursor.value = resp.next_cursor ?? null
    if (el) {
      await nextTick()
      if (logEl.value === el) {
        el.scrollTop = previousScrollTop + (el.scrollHeight - previousScrollHeight)
        reconcileAtBottom(el)
      }
    }
  } catch (error: unknown) {
    if (!isCurrent(token, strategyId)) return
    loadMoreError.value = strategyConsoleIoErrorText(error)
  } finally {
    if (token === sessionToken && strategyId === props.strategyId) {
      loadingMore.value = false
    }
  }
}

function retryLoadMore(): void {
  loadMoreError.value = ''
  void loadMore()
}

// 展示行（#1173）：历史（服务端最新在前）反转成正序 + 实时输出（含输入回显）按到达顺序追加
// 到底部；边界重复按方向 + 内容 + 时间窗去重（一行历史只消一条实时）。顺序与去重收敛在
// mergeStrategyConsoleRows 纯函数（composables/strategyConsoleLive.ts）。
const rows = computed<StrategyConsoleDisplayRow[]>(() => (
  mergeStrategyConsoleRows(items.value, liveEntries.value)
))

// 策略输出经模块级 hub 进入面板（wsHandlers → strategyConsoleLive → 本组件）；仅当前策略且
// 订阅态有效时按到达顺序追加到底部（边界去重由 rows 的纯函数负责）。
const offStrategyOutput = onStrategyOutput((payload) => {
  if (!liveSubscribed.value) return
  if (payload.strategy_id !== props.strategyId) return
  // 自身回显匹配（仅当前策略、当前订阅态、direction="in" 且内容等于待回显内容）：清等待态；
  // 仍照常推入 liveEntries，行由 rows 去重 / 展示（不额外追加、不重复显示）
  const isSelfEcho = payload.direction === 'in'
    && pendingEchoContent !== null
    && payload.content === pendingEchoContent
  if (isSelfEcho) {
    clearEchoTimer()
    pendingEchoContent = null
    pendingEchoRequestId = 0
    awaitingEcho.value = false
  }
  liveSeq += 1
  const entry: StrategyConsoleLiveEntry = { seq: liveSeq, message: payload }
  liveEntries.value.push(entry)
  // 自身回显：立即恢复跟随并清提示，DOM 更新后再滚到底（即使被边界去重也强制回底）。
  if (isSelfEcho) {
    atBottom.value = true
    unseenCount.value = 0
    void nextTick(scrollLogToBottom)
    return
  }
  // computed 同步重算：被边界去重掉的实时条目不在 rows 中，不算新输出、不触发自动滚动。
  // 行与提示计数在同一次渲染里更新；滚动仍留在 nextTick（等 DOM 高度更新后再设 scrollTop）。
  const displayed = rows.value.some(row => row.key === `l-${entry.seq}`)
  if (!displayed) return
  if (atBottom.value) {
    void nextTick(scrollLogToBottom)
  } else {
    unseenCount.value += 1
  }
})

const offStrategyOutputUnsubscribed = onStrategyOutputUnsubscribed((payload) => {
  if (payload.strategy_id !== props.strategyId) return
  // 服务端已清除本连接的该策略订阅（发送失败 / 策略被移除）：本地同步清订阅态并提示，
  // 历史列表保留；后续同策略的迟到实时消息不再渲染。
  subscribedStrategyId = null
  liveSubscribed.value = false
  liveNotice.value = `策略 ${payload.strategy_id} 实时输出已停止：${strategyOutputUnsubscribedReasonText(payload.reason)}`
})

// 契约 webui-ws §5 第 24 条：单实例生命周期——非 admin 或空目标退订并清空；管理员打开 / 切换
// 策略先退订旧目标，再订阅新目标并加载历史（订阅先于/同时于加载）。
watch(
  [() => props.strategyId, isAdmin],
  () => {
    resetInputState()
    if (!isAdmin.value || !props.strategyId) {
      unsubscribeStrategyOutputIfNeeded()
      resetLiveState()
      void loadFirstPage()
      return
    }
    unsubscribeStrategyOutputIfNeeded()
    resetLiveState()
    ws.subscribeStrategyOutput(props.strategyId)
    subscribedStrategyId = props.strategyId
    liveSubscribed.value = true
    void loadFirstPage()
  },
  { immediate: true },
)

// 契约 webui-ws §6：重连成功（旧连接的订阅不延续）后，控制台仍打开则重新订阅并重拉历史。
// 触发点取 connectionState 变为 connected：服务端握手先推 snapshot 再处理 C2S 订阅，与本连接
// 重订阅/重拉历史的可观察结果等价；prev 守卫避免首连重复（立即 watch 已处理打开/切换）。
watch(
  () => ws.connectionState.value,
  (state, prev) => {
    if (state === 'connected' && prev && prev !== 'connected' && isAdmin.value && props.strategyId) {
      ws.subscribeStrategyOutput(props.strategyId)
      subscribedStrategyId = props.strategyId
      liveSubscribed.value = true
      liveNotice.value = ''
      void loadFirstPage()
    }
  },
)

onBeforeUnmount(() => {
  sessionToken += 1
  inputSeq += 1
  clearEchoTimer()
  pendingEchoContent = null
  pendingEchoRequestId = 0
  if (subscribedStrategyId !== null) {
    ws.unsubscribeStrategyOutput()
    subscribedStrategyId = null
  }
  liveSubscribed.value = false
  offStrategyOutput()
  offStrategyOutputUnsubscribed()
})

function directionLabel(direction: string): string {
  if (direction === 'in') return '输入'
  if (direction === 'out') return '输出'
  return direction || '未知'
}

function directionClass(direction: string): string {
  return direction === 'in'
    ? 'strategy-console__direction--in'
    : 'strategy-console__direction--out'
}

function itemClass(direction: string): string {
  return direction === 'in'
    ? 'strategy-console__item--in'
    : 'strategy-console__item--out'
}

function formatTimestamp(ts: number): string {
  return formatDateTime(ts)
}
</script>

<template>
  <div v-if="isAdmin" class="strategy-console" data-test="strategy-console-panel">
    <p class="strategy-console__truncated-note" data-test="strategy-console-truncated-note">
      单条输出可能已在策略 SDK 写侧按单页上限截断
    </p>

    <div
      v-if="liveNotice"
      class="ds-alert ds-alert--warning strategy-console__alert"
      role="status"
      data-test="strategy-console-live-unsubscribed"
    >
      <span>{{ liveNotice }}</span>
    </div>

    <div
      v-if="phase === 'loading'"
      class="strategy-console__state"
      role="status"
      data-test="strategy-console-loading"
    >
      正在加载控制台历史…
    </div>

    <div
      v-else-if="phase === 'error'"
      class="ds-alert ds-alert--danger strategy-console__alert"
      role="alert"
      data-test="strategy-console-error"
    >
      <span>{{ errorText }}</span>
      <button
        type="button"
        class="ds-btn ds-btn--secondary ds-btn--sm"
        data-test="strategy-console-retry-btn"
        @click="loadFirstPage"
      >
        重试
      </button>
    </div>

    <div
      v-else-if="phase === 'degraded'"
      class="ds-alert ds-alert--warning strategy-console__alert"
      role="status"
      data-test="strategy-console-degraded"
    >
      <span>控制台历史暂不可用：{{ degradedReasonText }}</span>
      <button
        type="button"
        class="ds-btn ds-btn--secondary ds-btn--sm"
        data-test="strategy-console-degraded-retry-btn"
        @click="loadFirstPage"
      >
        重试
      </button>
    </div>

    <template v-else-if="phase === 'ready'">
      <div
        ref="logEl"
        class="strategy-console__log"
        role="log"
        aria-live="polite"
        :aria-label="`策略控制台 · ${strategyId}`"
        tabindex="0"
        data-test="strategy-console-log"
        @scroll="onLogScroll"
      >
        <div
          v-if="loadMoreError || nextCursor !== null"
          class="strategy-console__log-top"
        >
          <div
            v-if="loadMoreError"
            class="ds-alert ds-alert--danger strategy-console__alert"
            role="alert"
            data-test="strategy-console-load-more-error"
          >
            <span>{{ loadMoreError }}</span>
            <button
              type="button"
              class="ds-btn ds-btn--secondary ds-btn--sm"
              data-test="strategy-console-load-more-retry"
              :disabled="loadingMore"
              @click="retryLoadMore"
            >
              重试
            </button>
          </div>
          <div v-if="nextCursor !== null" class="strategy-console__more">
            <button
              type="button"
              class="ds-btn ds-btn--secondary ds-btn--sm"
              data-test="strategy-console-load-more"
              :disabled="loadingMore"
              @click="loadMore"
            >
              {{ loadingMore ? '加载中…' : '加载更多' }}
            </button>
          </div>
        </div>
        <p
          v-if="rows.length === 0"
          class="strategy-console__state"
          data-test="strategy-console-empty"
        >
          暂无控制台历史记录
        </p>
        <ol v-else class="strategy-console__list">
          <li
            v-for="row in rows"
            :key="row.key"
            :class="['strategy-console__item', itemClass(row.direction)]"
            data-test="strategy-console-item"
            :data-direction="row.direction"
            :data-item-id="row.id ?? undefined"
            :data-live="row.live ? 'true' : undefined"
          >
            <div class="strategy-console__meta">
              <span
                class="strategy-console__direction"
                :class="directionClass(row.direction)"
                data-test="strategy-console-direction"
              >
                {{ directionLabel(row.direction) }}
              </span>
              <time class="strategy-console__time" data-test="strategy-console-time">
                {{ formatTimestamp(row.ts) }}
              </time>
            </div>
            <div class="strategy-console__line">
              <span class="strategy-console__prompt" aria-hidden="true">&gt;</span>
              <pre class="strategy-console__content" data-test="strategy-console-content">{{ row.content }}</pre>
            </div>
          </li>
        </ol>
      </div>

      <div v-if="!atBottom" class="strategy-console__back-to-bottom">
        <button
          type="button"
          class="ds-btn ds-btn--secondary ds-btn--sm"
          data-test="strategy-console-back-to-bottom"
          @click="backToBottom"
        >
          {{ unseenCount > 0 ? `回到底部（${unseenCount} 条新输出）` : '回到底部' }}
        </button>
      </div>
    </template>

    <form
      class="strategy-console__input-form"
      data-test="strategy-console-input-form"
      @submit.prevent="sendInput"
    >
      <label class="strategy-console__input-label" :for="inputFieldId" data-test="strategy-console-input-label">
        控制台输入
      </label>
      <textarea
        :id="inputFieldId"
        v-model="inputText"
        class="strategy-console__textarea"
        data-test="strategy-console-input"
        rows="3"
        placeholder="Enter 换行，Ctrl/Cmd+Enter 发送"
        :disabled="inputControlsDisabled"
        :aria-describedby="inputDisabledReason ? inputReasonId : undefined"
        @keydown="onInputKeydown"
      />
      <p
        v-if="inputDisabledReason"
        :id="inputReasonId"
        class="strategy-console__input-reason"
        role="status"
        data-test="strategy-console-input-disabled-reason"
      >
        {{ inputDisabledReason }}
      </p>
      <div
        v-if="inputError"
        class="ds-alert ds-alert--danger strategy-console__alert"
        role="alert"
        data-test="strategy-console-input-error"
      >
        <span>{{ inputError }}</span>
      </div>
      <p
        v-if="awaitingEcho"
        class="strategy-console__hint"
        role="status"
        data-test="strategy-console-input-waiting"
      >
        已发送，等待回显…
      </p>
      <p
        v-if="echoTimedOut"
        class="strategy-console__hint"
        role="status"
        data-test="strategy-console-input-echo-timeout"
      >
        已发送，但未在 10 秒内收到回显，请稍后查看历史或重连后再试
      </p>
      <div class="strategy-console__input-actions">
        <button
          type="submit"
          class="ds-btn ds-btn--primary ds-btn--sm"
          data-test="strategy-console-input-send"
          :disabled="inputSendDisabled"
        >
          发送
        </button>
      </div>
    </form>
  </div>
</template>

<style scoped>
.strategy-console {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
  flex: 1;
  min-width: 0;
  min-height: 0;
}

.strategy-console__truncated-note {
  margin: 0;
  padding: var(--spacer-6) var(--spacer-8);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-sm);
  background: var(--bg-base-secondary);
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-console__state {
  margin: 0;
  padding: var(--spacer-16);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  text-align: center;
}

.strategy-console__alert {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  margin: 0;
}

.strategy-console__log {
  flex: 1 1 auto;
  min-height: 0;
  overflow-y: auto;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-md);
  background: var(--bg-base-secondary);
}

.strategy-console__log:focus-visible {
  outline: var(--border-width-focus) solid var(--border-focus);
  outline-offset: 2px;
}

.strategy-console__log-top {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-6);
  padding: var(--spacer-8) var(--spacer-10);
  border-bottom: 1px solid var(--border-neutral-l1);
}

.strategy-console__list {
  display: flex;
  flex-direction: column;
  margin: 0;
  padding: 0;
  list-style: none;
}

.strategy-console__item {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  padding: var(--spacer-8) var(--spacer-10);
  border-bottom: 1px solid var(--border-neutral-l1);
}

.strategy-console__item:last-child {
  border-bottom: none;
}

.strategy-console__item--in {
  background: var(--status-primary-surface-l1);
}

.strategy-console__item--out {
  background: var(--status-success-surface-l1);
}

.strategy-console__item--in .strategy-console__prompt {
  color: var(--status-primary-on-surface);
}

.strategy-console__item--out .strategy-console__prompt {
  color: var(--status-success-on-surface);
}

.strategy-console__meta {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
}

.strategy-console__direction {
  display: inline-flex;
  align-items: center;
  padding: var(--spacer-2) var(--spacer-6);
  border-radius: var(--radius-sm);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  font-weight: var(--font-weight-medium);
}

.strategy-console__direction--in {
  background: var(--status-primary-surface-l1);
  color: var(--status-primary-on-surface);
}

.strategy-console__direction--out {
  background: var(--status-success-surface-l1);
  color: var(--status-success-on-surface);
}

.strategy-console__time {
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-console__line {
  display: flex;
  align-items: flex-start;
  gap: var(--spacer-6);
  min-width: 0;
}

.strategy-console__prompt {
  flex-shrink: 0;
  color: var(--text-tertiary);
  font-family: var(--code-terminal-font-family);
  font-size: var(--code-terminal-font-size);
  line-height: var(--code-terminal-line-height);
}

.strategy-console__content {
  flex: 1;
  min-width: 0;
  margin: 0;
  color: var(--text-default);
  font-family: var(--code-terminal-font-family);
  font-size: var(--code-terminal-font-size);
  line-height: var(--code-terminal-line-height);
  white-space: pre-wrap;
  overflow-wrap: anywhere;
}

.strategy-console__more {
  display: flex;
  justify-content: center;
}

.strategy-console__back-to-bottom {
  display: flex;
  justify-content: flex-end;
  flex-shrink: 0;
}

.strategy-console__input-form {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-6);
  flex-shrink: 0;
  margin-top: auto;
  padding: var(--spacer-8) var(--spacer-10);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-md);
  background: var(--bg-base-secondary);
}

.strategy-console__input-label {
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
}

.strategy-console__textarea {
  width: 100%;
  min-height: 4.5rem;
  padding: var(--spacer-6) var(--spacer-8);
  border: 1px solid var(--border-neutral-l2);
  border-radius: var(--radius-sm);
  background: var(--bg-base-secondary);
  color: var(--text-default);
  font-family: var(--code-terminal-font-family);
  font-size: var(--code-terminal-font-size);
  line-height: var(--code-terminal-line-height);
  resize: vertical;
}

.strategy-console__textarea:focus-visible {
  outline: var(--border-width-focus) solid var(--border-focus);
  outline-offset: 2px;
}

.strategy-console__textarea:disabled {
  opacity: 0.6;
  cursor: not-allowed;
}

.strategy-console__input-reason {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-console__hint {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-console__input-actions {
  display: flex;
  justify-content: flex-end;
}
</style>
