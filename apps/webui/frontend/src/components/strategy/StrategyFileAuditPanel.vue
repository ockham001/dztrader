<script setup lang="ts">
/**
 * 策略文件工作区 · 操作记录面板（#1316，契约 rest §2.14「策略文件工作区」）。
 *
 * 独立管理加载 / 失败重试 / 空态 / 刷新；列表按 `id` 倒序展示，`next_cursor` 非空时
 * 以 `before_id=next_cursor` 加载更多并追加（按 id 去重、保持倒序）。
 */
import { onBeforeUnmount, onMounted, ref } from 'vue'
import { strategiesApi } from '@/api/strategies'
import { formatBytes, formatDateTime } from '@/composables/format'
import {
  strategyFileAuditActionText,
  strategyFileAuditReasonText,
  strategyFileAuditResultText,
  strategyFileErrorText,
  strategyFileShortSha,
} from '@/components/strategy/strategyFileText'
import type { StrategyWorkspaceAuditItem } from '@/types/api'

const props = defineProps<{
  strategyId: string
}>()

const emit = defineEmits<{
  close: []
}>()

const status = ref<'loading' | 'ready' | 'error'>('loading')
const loadError = ref('')
const items = ref<StrategyWorkspaceAuditItem[]>([])
const nextCursor = ref<string | null>(null)
const loadingMore = ref(false)
const moreError = ref('')
let session = 0
let alive = true

function mergeItems(
  existing: StrategyWorkspaceAuditItem[],
  incoming: StrategyWorkspaceAuditItem[],
): StrategyWorkspaceAuditItem[] {
  const byId = new Map<number, StrategyWorkspaceAuditItem>()
  for (const item of [...existing, ...incoming]) {
    if (item && typeof item.id === 'number') byId.set(item.id, item)
  }
  return [...byId.values()].sort((a, b) => b.id - a.id)
}

function cursorOf(value: string | null | undefined): string | null {
  return typeof value === 'string' && value.length > 0 ? value : null
}

async function loadInitial(): Promise<void> {
  const current = ++session
  status.value = 'loading'
  loadError.value = ''
  moreError.value = ''
  loadingMore.value = false
  try {
    const resp = await strategiesApi.filesAudit(props.strategyId)
    if (!alive || current !== session) return
    items.value = mergeItems([], Array.isArray(resp?.items) ? resp.items : [])
    nextCursor.value = cursorOf(resp?.next_cursor)
    status.value = 'ready'
  } catch (error) {
    if (!alive || current !== session) return
    loadError.value = strategyFileErrorText(error)
    status.value = 'error'
  }
}

async function loadMore(): Promise<void> {
  const cursor = nextCursor.value
  if (loadingMore.value || cursor === null) return
  const current = session
  loadingMore.value = true
  moreError.value = ''
  try {
    const resp = await strategiesApi.filesAudit(props.strategyId, { beforeId: cursor })
    if (!alive || current !== session) return
    items.value = mergeItems(
      items.value,
      Array.isArray(resp?.items) ? resp.items : [],
    )
    nextCursor.value = cursorOf(resp?.next_cursor)
  } catch (error) {
    if (!alive || current !== session) return
    moreError.value = strategyFileErrorText(error)
  } finally {
    if (current === session) loadingMore.value = false
  }
}

function refresh(): Promise<void> {
  return loadInitial()
}

function itemSizeText(size: number | null | undefined): string {
  return typeof size === 'number' && Number.isFinite(size) ? formatBytes(size) : '—'
}

function itemSha(item: StrategyWorkspaceAuditItem): string {
  return strategyFileShortSha(item.sha256)
}

onMounted(() => {
  alive = true
  void loadInitial()
})

onBeforeUnmount(() => {
  alive = false
  session += 1
})

defineExpose({ refresh })
</script>

<template>
  <section
    class="strategy-file-audit-panel"
    aria-label="操作记录"
    data-test="strategy-file-audit-panel"
  >
    <header class="strategy-file-audit-panel__head">
      <h3 class="strategy-file-audit-panel__title">操作记录</h3>
      <div class="strategy-file-audit-panel__head-actions">
        <button
          type="button"
          class="ds-btn ds-btn--secondary ds-btn--sm"
          data-test="strategy-file-audit-refresh"
          @click="refresh()"
        >
          刷新
        </button>
        <button
          type="button"
          class="ds-btn ds-btn--secondary ds-btn--sm"
          data-test="strategy-file-audit-close"
          @click="emit('close')"
        >
          关闭
        </button>
      </div>
    </header>

    <div
      v-if="status === 'loading'"
      class="strategy-file-audit-panel__placeholder"
      role="status"
      data-test="strategy-file-audit-loading"
    >
      正在加载操作记录…
    </div>
    <div
      v-else-if="status === 'error'"
      class="ds-alert ds-alert--danger strategy-file-audit-panel__alert"
      role="alert"
      data-test="strategy-file-audit-error"
    >
      <span>{{ loadError }}</span>
      <button
        type="button"
        class="ds-btn ds-btn--secondary ds-btn--sm"
        data-test="strategy-file-audit-retry"
        @click="loadInitial()"
      >
        重试
      </button>
    </div>
    <template v-else>
      <div
        v-if="items.length === 0"
        class="strategy-file-audit-panel__placeholder"
        data-test="strategy-file-audit-empty"
      >
        暂无操作记录
      </div>
      <template v-else>
        <ul class="strategy-file-audit-panel__list">
          <li
            v-for="item in items"
            :key="item.id"
            class="strategy-file-audit-panel__row"
            data-test="strategy-file-audit-row"
            :data-audit-id="item.id"
          >
            <div class="strategy-file-audit-panel__row-line">
              <span class="strategy-file-audit-panel__field" data-test="strategy-file-audit-time">
                {{ formatDateTime(item.ts) }}
              </span>
              <span
                class="strategy-file-audit-panel__badge"
                :data-result="item.result"
                data-test="strategy-file-audit-result"
              >
                {{ strategyFileAuditResultText(item.result) }}
              </span>
              <span
                class="strategy-file-audit-panel__action"
                :data-action="item.action"
                :title="item.action"
                data-test="strategy-file-audit-action"
              >
                {{ strategyFileAuditActionText(item.action) }}
              </span>
            </div>
            <dl class="strategy-file-audit-panel__fields">
              <div class="strategy-file-audit-panel__field-item">
                <dt>路径</dt>
                <dd data-test="strategy-file-audit-path">{{ item.path }}</dd>
              </div>
              <div class="strategy-file-audit-panel__field-item">
                <dt>操作人</dt>
                <dd data-test="strategy-file-audit-actor">{{ item.actor }}</dd>
              </div>
              <div class="strategy-file-audit-panel__field-item">
                <dt>大小</dt>
                <dd data-test="strategy-file-audit-size">{{ itemSizeText(item.size) }}</dd>
              </div>
              <div class="strategy-file-audit-panel__field-item">
                <dt>SHA-256</dt>
                <dd
                  data-test="strategy-file-audit-sha"
                  :title="item.sha256 ?? ''"
                >
                  {{ itemSha(item) }}
                </dd>
              </div>
              <div
                v-if="item.reason"
                class="strategy-file-audit-panel__field-item"
              >
                <dt>原因</dt>
                <dd
                  data-test="strategy-file-audit-reason"
                  :data-reason="item.reason"
                  :title="item.reason"
                >
                  {{ strategyFileAuditReasonText(item.reason) }}
                </dd>
              </div>
            </dl>
          </li>
        </ul>
        <div
          v-if="moreError"
          class="ds-alert ds-alert--danger strategy-file-audit-panel__alert"
          role="alert"
          data-test="strategy-file-audit-more-error"
        >
          <span>{{ moreError }}</span>
        </div>
        <button
          v-if="nextCursor !== null"
          type="button"
          class="ds-btn ds-btn--secondary ds-btn--sm strategy-file-audit-panel__more"
          data-test="strategy-file-audit-more"
          :disabled="loadingMore"
          @click="loadMore()"
        >
          {{ loadingMore ? '加载中…' : '加载更多' }}
        </button>
      </template>
    </template>
  </section>
</template>

<style scoped>
.strategy-file-audit-panel {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
  overflow: auto;
}

.strategy-file-audit-panel__head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  flex-shrink: 0;
}

.strategy-file-audit-panel__title {
  margin: 0;
  color: var(--text-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
}

.strategy-file-audit-panel__head-actions {
  display: flex;
  flex-wrap: wrap;
  gap: var(--spacer-4);
}

.strategy-file-audit-panel__placeholder {
  padding: var(--spacer-12);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  text-align: center;
}

.strategy-file-audit-panel__alert {
  flex-shrink: 0;
}

.strategy-file-audit-panel__list {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-6);
  margin: 0;
  padding: 0;
  list-style: none;
}

.strategy-file-audit-panel__row {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  padding: var(--spacer-8);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-sm);
  background: var(--bg-base-secondary);
}

.strategy-file-audit-panel__row-line {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--spacer-6);
  color: var(--text-default);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-audit-panel__badge {
  padding: var(--spacer-2) var(--spacer-4);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-xs);
  color: var(--text-secondary);
}

.strategy-file-audit-panel__badge[data-result="failed"] {
  border-color: var(--status-error-default);
  color: var(--status-error-default);
}

.strategy-file-audit-panel__action {
  color: var(--text-default);
  font-weight: var(--font-weight-medium);
}

.strategy-file-audit-panel__fields {
  display: flex;
  flex-wrap: wrap;
  gap: var(--spacer-4) var(--spacer-12);
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-audit-panel__field-item {
  display: flex;
  gap: var(--spacer-4);
  min-width: 0;
}

.strategy-file-audit-panel__field-item dt {
  color: var(--text-tertiary);
}

.strategy-file-audit-panel__field-item dd {
  margin: 0;
  overflow-wrap: anywhere;
}

.strategy-file-audit-panel__more {
  align-self: flex-start;
  flex-shrink: 0;
}
</style>
