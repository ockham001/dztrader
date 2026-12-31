<script setup lang="ts">
/**
 * 策略文件工作区 · 回收站 / 历史面板（#1316，契约 rest §2.14「策略文件工作区」）。
 *
 * 展示版本快照与回收站条目（`id` 倒序），每个 `active` 条目提供「恢复」入口
 * （恢复确认框与提交由工作区统一管理，以纳入单模态互斥 / Esc 栈）。
 */
import { onBeforeUnmount, onMounted, ref } from 'vue'
import { strategiesApi } from '@/api/strategies'
import { formatBytes, formatDateTime } from '@/composables/format'
import {
  strategyFileAuditActionText,
  strategyFileAuditReasonText,
  strategyFileBackupKindText,
  strategyFileBackupStateText,
  strategyFileErrorText,
  strategyFileShortSha,
} from '@/components/strategy/strategyFileText'
import type { StrategyWorkspaceTrashItem } from '@/types/api'

const props = defineProps<{
  strategyId: string
}>()

const emit = defineEmits<{
  restore: [item: StrategyWorkspaceTrashItem]
  close: []
}>()

const status = ref<'loading' | 'ready' | 'error'>('loading')
const loadError = ref('')
const items = ref<StrategyWorkspaceTrashItem[]>([])
let session = 0
let alive = true

async function load(): Promise<void> {
  const current = ++session
  status.value = 'loading'
  loadError.value = ''
  try {
    const resp = await strategiesApi.filesTrash(props.strategyId)
    if (!alive || current !== session) return
    const list = Array.isArray(resp?.items) ? resp.items : []
    items.value = [...list].filter(item => item && typeof item.id === 'number')
      .sort((a, b) => b.id - a.id)
    status.value = 'ready'
  } catch (error) {
    if (!alive || current !== session) return
    loadError.value = strategyFileErrorText(error)
    status.value = 'error'
  }
}

function refresh(): Promise<void> {
  return load()
}

function itemSizeText(size: number | null | undefined): string {
  return typeof size === 'number' && Number.isFinite(size) ? formatBytes(size) : '—'
}

function itemTimeText(value: number | null | undefined): string {
  return typeof value === 'number' ? formatDateTime(value) : '—'
}

function hasExpires(item: StrategyWorkspaceTrashItem): boolean {
  return typeof item.expires_at === 'number'
}

onMounted(() => {
  alive = true
  void load()
})

onBeforeUnmount(() => {
  alive = false
  session += 1
})

defineExpose({ refresh })
</script>

<template>
  <section
    class="strategy-file-trash-panel"
    aria-label="回收站 / 历史"
    data-test="strategy-file-trash-panel"
  >
    <header class="strategy-file-trash-panel__head">
      <h3 class="strategy-file-trash-panel__title">回收站 / 历史</h3>
      <div class="strategy-file-trash-panel__head-actions">
        <button
          type="button"
          class="ds-btn ds-btn--secondary ds-btn--sm"
          data-test="strategy-file-trash-refresh"
          @click="refresh()"
        >
          刷新
        </button>
        <button
          type="button"
          class="ds-btn ds-btn--secondary ds-btn--sm"
          data-test="strategy-file-trash-close"
          @click="emit('close')"
        >
          关闭
        </button>
      </div>
    </header>

    <div
      v-if="status === 'loading'"
      class="strategy-file-trash-panel__placeholder"
      role="status"
      data-test="strategy-file-trash-loading"
    >
      正在加载回收站 / 历史…
    </div>
    <div
      v-else-if="status === 'error'"
      class="ds-alert ds-alert--danger strategy-file-trash-panel__alert"
      role="alert"
      data-test="strategy-file-trash-error"
    >
      <span>{{ loadError }}</span>
      <button
        type="button"
        class="ds-btn ds-btn--secondary ds-btn--sm"
        data-test="strategy-file-trash-retry"
        @click="load()"
      >
        重试
      </button>
    </div>
    <template v-else>
      <div
        v-if="items.length === 0"
        class="strategy-file-trash-panel__placeholder"
        data-test="strategy-file-trash-empty"
      >
        暂无回收站或历史版本
      </div>
      <ul v-else class="strategy-file-trash-panel__list">
        <li
          v-for="item in items"
          :key="item.id"
          class="strategy-file-trash-panel__row"
          data-test="strategy-file-trash-row"
          :data-backup-id="item.id"
          :data-kind="item.kind"
          :data-state="item.state"
        >
          <div class="strategy-file-trash-panel__row-line">
            <span class="strategy-file-trash-panel__kind" data-test="strategy-file-trash-kind">
              {{ strategyFileBackupKindText(item.kind) }}
            </span>
            <span
              class="strategy-file-trash-panel__state"
              :data-state="item.state"
              data-test="strategy-file-trash-state"
            >
              {{ strategyFileBackupStateText(item.state) }}
            </span>
            <span
              class="strategy-file-trash-panel__action"
              :data-action="item.action"
              :title="item.action"
              data-test="strategy-file-trash-action"
            >
              {{ strategyFileAuditActionText(item.action) }}
            </span>
            <button
              v-if="item.state === 'active'"
              type="button"
              class="ds-btn ds-btn--primary ds-btn--sm strategy-file-trash-panel__restore"
              :data-backup-id="item.id"
              data-test="strategy-file-trash-restore"
              @click="emit('restore', item)"
            >
              恢复
            </button>
          </div>
          <dl class="strategy-file-trash-panel__fields">
            <div class="strategy-file-trash-panel__field-item">
              <dt>原路径</dt>
              <dd data-test="strategy-file-trash-path">{{ item.original_path }}</dd>
            </div>
            <div class="strategy-file-trash-panel__field-item">
              <dt>操作人</dt>
              <dd data-test="strategy-file-trash-actor">{{ item.actor }}</dd>
            </div>
            <div class="strategy-file-trash-panel__field-item">
              <dt>大小</dt>
              <dd data-test="strategy-file-trash-size">{{ itemSizeText(item.size) }}</dd>
            </div>
            <div class="strategy-file-trash-panel__field-item">
              <dt>SHA-256</dt>
              <dd data-test="strategy-file-trash-sha" :title="item.sha256">
                {{ strategyFileShortSha(item.sha256) }}
              </dd>
            </div>
            <div class="strategy-file-trash-panel__field-item">
              <dt>创建时间</dt>
              <dd data-test="strategy-file-trash-created">{{ itemTimeText(item.created_at) }}</dd>
            </div>
            <div v-if="hasExpires(item)" class="strategy-file-trash-panel__field-item">
              <dt>过期时间</dt>
              <dd data-test="strategy-file-trash-expires">{{ itemTimeText(item.expires_at) }}</dd>
            </div>
            <div v-if="item.reason" class="strategy-file-trash-panel__field-item">
              <dt>原因</dt>
              <dd
                data-test="strategy-file-trash-reason"
                :data-reason="item.reason"
                :title="item.reason"
              >
                {{ strategyFileAuditReasonText(item.reason) }}
              </dd>
            </div>
          </dl>
        </li>
      </ul>
    </template>
  </section>
</template>

<style scoped>
.strategy-file-trash-panel {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
  overflow: auto;
}

.strategy-file-trash-panel__head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  flex-shrink: 0;
}

.strategy-file-trash-panel__title {
  margin: 0;
  color: var(--text-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
}

.strategy-file-trash-panel__head-actions {
  display: flex;
  flex-wrap: wrap;
  gap: var(--spacer-4);
}

.strategy-file-trash-panel__placeholder {
  padding: var(--spacer-12);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  text-align: center;
}

.strategy-file-trash-panel__alert {
  flex-shrink: 0;
}

.strategy-file-trash-panel__list {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-6);
  margin: 0;
  padding: 0;
  list-style: none;
}

.strategy-file-trash-panel__row {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  padding: var(--spacer-8);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-sm);
  background: var(--bg-base-secondary);
}

.strategy-file-trash-panel__row-line {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--spacer-6);
  color: var(--text-default);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-trash-panel__kind,
.strategy-file-trash-panel__state {
  padding: var(--spacer-2) var(--spacer-4);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-xs);
  color: var(--text-secondary);
}

.strategy-file-trash-panel__state[data-state="active"] {
  border-color: var(--status-success-default);
  color: var(--status-success-default);
}

.strategy-file-trash-panel__action {
  font-weight: var(--font-weight-medium);
}

.strategy-file-trash-panel__restore {
  margin-left: auto;
}

.strategy-file-trash-panel__fields {
  display: flex;
  flex-wrap: wrap;
  gap: var(--spacer-4) var(--spacer-12);
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-trash-panel__field-item {
  display: flex;
  gap: var(--spacer-4);
  min-width: 0;
}

.strategy-file-trash-panel__field-item dt {
  color: var(--text-tertiary);
}

.strategy-file-trash-panel__field-item dd {
  margin: 0;
  overflow-wrap: anywhere;
}
</style>
