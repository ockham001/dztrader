<script setup lang="ts">
/**
 * 策略控制台只读历史面板（#1010，契约 rest §2.14「控制台历史」/ §4）。
 *
 * 本票范围：只读历史回看（游标分页 + 加载 / 空 / 降级 / 错误 / 分页失败 + 截断提示）；
 * 实时输出订阅（#1012）与输入框（#1013）不在此实现。
 *
 * - 打开 / 切换策略时重置并以 `limit=200` 拉第一页；用 `sessionToken` 丢弃过期响应
 *   （切换策略 / 卸载后旧响应不得覆盖新状态）。
 * - 只按策略 ID 查询（`GET /api/strategies/{id}/console/io`）；非管理员不发起请求。
 * - 行渲染：方向标签（「输入」/「输出」文本，不只靠颜色）+ UTC 毫秒时间戳格式化 +
 *   完整原文 `<pre>`（保留空白 / 换行，不截断、不使用 v-html）。
 * - 分页：`next_cursor !== null` 显示「加载更多」，以 `before_id=next_cursor` 追加到列表尾部；
 *   失败保留已有数据并显示可重试错误。
 */
import { computed, onBeforeUnmount, ref, watch } from 'vue'
import { strategiesApi } from '@/api/strategies'
import { formatDateTime } from '@/composables/format'
import {
  strategyConsoleIoErrorText,
  strategyConsoleIoReasonText,
} from '@/composables/strategyErrors'
import { useAuthStore } from '@/stores/auth'
import type { StrategyConsoleIoItem } from '@/types/api'

const props = defineProps<{
  strategyId: string
}>()

/** 与后端默认页大小一致（契约 rest §2.14：缺省 200，允许 1–1000） */
const PAGE_LIMIT = 200

const auth = useAuthStore()
const isAdmin = computed(() => auth.isAdmin)

type Phase = 'idle' | 'loading' | 'ready' | 'degraded' | 'error'

const phase = ref<Phase>('idle')
const items = ref<StrategyConsoleIoItem[]>([])
const nextCursor = ref<string | null>(null)
const degradedReasonText = ref('')
const errorText = ref('')
const loadingMore = ref(false)
const loadMoreError = ref('')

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
    const resp = await strategiesApi.consoleIo(strategyId, { limit: PAGE_LIMIT })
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
    const resp = await strategiesApi.consoleIo(strategyId, {
      beforeId: cursor,
      limit: PAGE_LIMIT,
    })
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

watch(
  [() => props.strategyId, isAdmin],
  () => {
    void loadFirstPage()
  },
  { immediate: true },
)

onBeforeUnmount(() => {
  sessionToken += 1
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
        aria-live="off"
        :aria-label="`策略控制台历史 · ${strategyId}`"
        tabindex="0"
        data-test="strategy-console-log"
      >
        <p
          v-if="items.length === 0"
          class="strategy-console__state"
          data-test="strategy-console-empty"
        >
          暂无控制台历史记录
        </p>
        <ol v-else class="strategy-console__list">
          <li
            v-for="row in items"
            :key="row.id"
            class="strategy-console__item"
            data-test="strategy-console-item"
            :data-direction="row.direction"
            :data-item-id="row.id"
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
