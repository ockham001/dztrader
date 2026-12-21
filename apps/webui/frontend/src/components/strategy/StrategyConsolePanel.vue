<script setup lang="ts">
/**
 * 策略控制台面板（#1010 历史回看 + #1012 实时输出订阅，契约 rest §2.14 / §4；
 * 契约 webui-ws §2.3 / §3 / §5 第 24 条 / §6）。
 *
 * - 历史回看（#1010）：游标分页 + 加载 / 空 / 降级 / 错误 / 分页失败 + 截断提示；只按策略 ID
 *   查询（`GET /api/strategies/{id}/console/io`）；非管理员不发起请求。
 * - 实时输出（#1012）：打开 / 切换策略先退订旧目标再订阅新目标（单连接至多一个策略订阅），
 *   订阅先于/同时于加载历史；关闭 / 卸载退订；重连（重新 connected）后重新订阅并重拉历史。
 *   收到 `strategy_output_unsubscribed` 清除订阅态并按 reason 展示中文提示（不销毁历史）。
 * - 合并：实时条目经模块级 hub 接收（仅当前策略、仅订阅态），展示行 computed 先对实时条目
 *   按「方向 + 内容 + 时间窗」对历史行做边界去重（一行只消一条），再按最新在前拼接：
 *   实时（接收逆序）+ 历史（服务端最新在前）；历史首屏到达前收到的实时条目保留到历史到达。
 * - 行渲染：方向标签（「输入」/「输出」文本，不只靠颜色）+ UTC 毫秒时间戳格式化 +
 *   完整原文 `<pre>`（保留空白 / 换行，不截断、不使用 v-html）。
 * - 分页：`next_cursor !== null` 显示「加载更多」，以 `before_id=next_cursor` 追加到列表尾部；
 *   失败保留已有数据并显示可重试错误。
 * - 输入框（#1013）不在此实现。
 */
import { computed, onBeforeUnmount, ref, watch } from 'vue'
import { strategiesApi } from '@/api/strategies'
import { formatDateTime } from '@/composables/format'
import {
  strategyConsoleIoErrorText,
  strategyConsoleIoReasonText,
  strategyOutputUnsubscribedReasonText,
} from '@/composables/strategyErrors'
import {
  findBoundaryDuplicateHistoryId,
  onStrategyOutput,
  onStrategyOutputUnsubscribed,
} from '@/composables/strategyConsoleLive'
import { useWebSocket } from '@/composables/wsClient'
import { useAuthStore } from '@/stores/auth'
import type { StrategyConsoleIoItem } from '@/types/api'
import type { StrategyOutputDirection, StrategyOutputPayload } from '@/types/generated'

const props = defineProps<{
  strategyId: string
}>()

const auth = useAuthStore()
const isAdmin = computed(() => auth.isAdmin)
const ws = useWebSocket()

type Phase = 'idle' | 'loading' | 'ready' | 'degraded' | 'error'

interface LiveEntry {
  seq: number
  message: StrategyOutputPayload
}

interface DisplayRow {
  key: string
  direction: StrategyOutputDirection
  ts: number
  content: string
  /** 仅历史行有 id；实时行无 id（契约 webui-ws §5 第 24 条） */
  id: number | null
  live: boolean
}

const phase = ref<Phase>('idle')
const items = ref<StrategyConsoleIoItem[]>([])
const nextCursor = ref<string | null>(null)
const degradedReasonText = ref('')
const errorText = ref('')
const loadingMore = ref(false)
const loadMoreError = ref('')

// 实时输出状态（#1012）
const liveEntries = ref<LiveEntry[]>([])
const liveSubscribed = ref(false)
const liveNotice = ref('')
let liveSeq = 0
// 当前已向服务端建立的订阅目标；null = 未订阅（切换 / 关闭 / 收到服务端退订后清空）
let subscribedStrategyId: string | null = null

// 会话序号：切换策略 / 重置 / 卸载时自增，晚到的旧响应一律丢弃
let sessionToken = 0

function resetState(): void {
  items.value = []
  nextCursor.value = null
  degradedReasonText.value = ''
  errorText.value = ''
  loadingMore.value = false
  loadMoreError.value = ''
}

function resetLiveState(): void {
  liveEntries.value = []
  liveNotice.value = ''
  liveSubscribed.value = false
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
    items.value = items.value.concat(resp.items ?? [])
    nextCursor.value = resp.next_cursor ?? null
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

// 策略输出经模块级 hub 进入面板（wsHandlers → strategyConsoleLive → 本组件）；仅当前策略且
// 订阅态有效时追加，按接收顺序保存（展示 computed 负责边界去重与最新在前排序）。
const offStrategyOutput = onStrategyOutput((payload) => {
  if (!liveSubscribed.value) return
  if (payload.strategy_id !== props.strategyId) return
  liveSeq += 1
  liveEntries.value.push({ seq: liveSeq, message: payload })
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

// 展示行：先对全部实时条目按接收顺序做边界去重（同方向 + 同内容 + 时间窗内对未认领的历史行
// 匹配，命中则跳过该实时行），再拼接实时（逆序 → 最新在前）+ 历史（服务端最新在前）。
const rows = computed<DisplayRow[]>(() => {
  const historyItems = items.value
  const claimed = new Set<number>()
  const liveKept: LiveEntry[] = []
  for (const entry of liveEntries.value) {
    const duplicateId = findBoundaryDuplicateHistoryId(historyItems, entry.message, claimed)
    if (duplicateId !== null) {
      claimed.add(duplicateId)
      continue
    }
    liveKept.push(entry)
  }
  const result: DisplayRow[] = []
  for (const entry of liveKept.reverse()) {
    result.push({
      key: `l-${entry.seq}`,
      direction: entry.message.direction,
      ts: entry.message.ts,
      content: entry.message.content,
      id: null,
      live: true,
    })
  }
  for (const row of historyItems) {
    result.push({
      key: `h-${row.id}`,
      direction: row.direction,
      ts: row.ts,
      content: row.content,
      id: row.id,
      live: false,
    })
  }
  return result
})

onBeforeUnmount(() => {
  sessionToken += 1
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
        class="strategy-console__log"
        role="log"
        aria-live="polite"
        :aria-label="`策略控制台 · ${strategyId}`"
        tabindex="0"
        data-test="strategy-console-log"
      >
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
            class="strategy-console__item"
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
    </template>
  </div>
</template>

<style scoped>
.strategy-console {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
  min-width: 0;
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
  max-height: 60vh;
  overflow-y: auto;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-md);
  background: var(--bg-base-secondary);
}

.strategy-console__log:focus-visible {
  outline: var(--border-width-focus) solid var(--border-focus);
  outline-offset: 2px;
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
</style>
