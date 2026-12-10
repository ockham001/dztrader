<script setup lang="ts">
import { ref } from 'vue'
import { useLogsStore, LOG_LEVELS } from '@/stores/logs'
import { LEVEL_COLORS } from '@/composables/useLogLevelColors'
import { useToastStore } from '@/stores/toast'
import { useAuthStore } from '@/stores/auth'
import Icon from '@/components/shared/Icon.vue'
import Dropdown from '@/components/shared/Dropdown.vue'
import type { DropdownItem } from '@/components/shared/Dropdown.vue'
import type { LogProcess } from '@/types/api'

const store = useLogsStore()
const toast = useToastStore()
const auth = useAuthStore()

const isAdmin = () => auth.isAdmin

/**
 * 批量操作的结果区（ADR 0080 决策 4）。
 *
 * 计数是用户要**留存/核对**的信息（「已下发 N 个进程级别为 X」），不是「请求已发出」的
 * 回执——瞬态 toast 会自己消失，用户看不清也没法截图。因此改常驻行内文本：下一次批量操作
 * 开始时清空，失败分支的文案仍走 toast.error / toast.warning（失败反馈一律保留）。
 */
const batchResultText = ref<string>('')

const levelItems: DropdownItem[] = LOG_LEVELS.map(lvl => ({
  value: lvl,
  label: lvl,
  dot: LEVEL_COLORS[lvl] ?? 'var(--text-tertiary)',
}))

// Check if a process is a strategy (controls disabled per spec §5.5/§6.4)
function isStrategy(proc: LogProcess): boolean {
  return proc.type === '策略'
}

// === Per-row level change ===
async function handleLevelChange(proc: LogProcess, value: string | number): Promise<void> {
  const level = String(value)
  // 成功回执不弹 toast（ADR 0080 决策 4：纯「请求已发出」不构成系统状态）；
  // 失败仍保留 toast.error（失败反馈必须可见）
  if (!await store.setProcessLevel(proc.name, level)) {
    toast.error(`${proc.name} 级别设置失败`)
  }
}

// === Per-row flush ===
async function handleFlush(proc: LogProcess): Promise<void> {
  // 同上：成功不弹，失败保留
  if (!await store.flushProcess(proc.name)) {
    toast.error(`${proc.name} 日志刷新失败`)
  }
}

// === Batch set level ===
async function handleBatchSetLevel(): Promise<void> {
  if (store.selectedProcesses.size === 0) {
    toast.warning('请先选择进程')
    return
  }
  batchResultText.value = ''
  const result = await store.batchSetLevel()
  if (result.fail === 0) {
    batchResultText.value = `已下发 ${result.ok} 个进程级别为 ${store.batchLevel}`
  } else if (result.ok > 0) {
    // 部分失败：计数进结果区留档，同时保留 warning（失败反馈不因有结果区而消失）
    batchResultText.value = `已下发 ${result.ok} 个，${result.fail} 个失败`
    toast.warning(`${result.ok} 已下发, ${result.fail} 失败`)
  } else {
    toast.error('批量设置级别失败')
  }
}

// === Batch flush ===
async function handleBatchFlush(): Promise<void> {
  if (store.selectedProcesses.size === 0) {
    toast.warning('请先选择进程')
    return
  }
  batchResultText.value = ''
  const result = await store.batchFlush()
  if (result.fail === 0) {
    batchResultText.value = `已刷新 ${result.ok} 个进程日志`
  } else if (result.ok > 0) {
    batchResultText.value = `已刷新 ${result.ok} 个，${result.fail} 个失败`
    toast.warning(`${result.ok} 成功, ${result.fail} 失败`)
  } else {
    toast.error('批量刷新失败')
  }
}

// === Select all ===
function handleSelectAll(event: Event): void {
  if ((event.target as HTMLInputElement).checked) {
    store.selectAllProcesses()
  } else {
    store.clearProcessSelection()
  }
}
</script>

<template>
  <div class="log-control">
    <!-- Admin check: non-admin sees read-only -->
    <div v-if="!isAdmin()" class="log-control__admin-warning ds-card">
      <Icon name="Tips" :size="16" />
      <span>仅管理员可修改日志级别和刷新日志</span>
    </div>

    <!-- Toolbar -->
    <div class="log-control__toolbar">
      <div class="log-control__batch">
        <button
          class="ds-btn ds-btn--secondary ds-btn--sm"
          type="button"
          :disabled="!isAdmin()"
          @click="handleBatchFlush"
        >
          <Icon name="Refresh" :size="14" />
          批量刷新
        </button>
        <span class="log-control__batch-label">已选 {{ store.selectedProcesses.size }} 个</span>
        <Dropdown
          :items="levelItems"
          v-model="store.batchLevel"
          :disabled="!isAdmin()"
          placeholder="级别"
        />
        <button
          class="ds-btn ds-btn--primary ds-btn--sm"
          type="button"
          :disabled="!isAdmin() || store.selectedProcesses.size === 0"
          @click="handleBatchSetLevel"
        >批量设置级别</button>
      </div>
      <span class="log-control__batch-label">进程列表由 WebSocket 实时同步</span>
    </div>

    <!-- 批量操作结果区（ADR 0080 决策 4）：计数要能留存/截图，不用瞬态 toast 承载。
         role=status（非 alert）：这是成功计数，不是失败告警。 -->
    <div
      v-if="batchResultText"
      class="log-control__batch-result"
      role="status"
      data-test="log-batch-result"
    >{{ batchResultText }}</div>

    <!-- Process Table -->
    <div class="log-control__table-wrap">
      <table class="ds-table">
        <thead>
          <tr>
            <th class="log-control__col-check">
              <label class="ds-check ds-check--all">
                <input
                  type="checkbox"
                  aria-label="全选进程"
                  :checked="store.selectedProcesses.size === store.processes.length && store.processes.length > 0"
                  :indeterminate.prop="store.selectedProcesses.size > 0 && store.selectedProcesses.size < store.processes.length"
                  :disabled="!isAdmin()"
                  @change="handleSelectAll"
                >
                <span class="ds-check__box"></span>
              </label>
            </th>
            <th>进程名</th>
            <th class="log-control__col-type">类型</th>
            <th class="log-control__col-level">当前级别</th>
            <th class="log-control__col-actions">操作</th>
          </tr>
        </thead>
        <tbody>
          <tr v-if="store.processes.length === 0">
            <td colspan="5" class="log-control__empty">
              暂无进程数据（等待 WebSocket 推送进程级别信息）
            </td>
          </tr>
          <tr v-for="proc in store.processes" :key="proc.name">
            <td>
              <label v-if="!isStrategy(proc)" class="ds-check log-control__check">
                <input
                  type="checkbox"
                  :aria-label="`选择进程 ${proc.name}`"
                  :checked="store.selectedProcesses.has(proc.name)"
                  :disabled="!isAdmin()"
                  @change="store.toggleProcessSelection(proc.name)"
                >
                <span class="ds-check__box"></span>
              </label>
            </td>
            <td>{{ proc.name }}</td>
            <td>
              <span class="ds-tag">{{ proc.type }}</span>
            </td>
            <td>
              <span class="ds-tag" :class="{
                'ds-tag--success': proc.level === 'info',
                'ds-tag--warning': proc.level === 'warning' || proc.level === 'debug',
                'ds-tag--danger': proc.level === 'error' || proc.level === 'critical',
              }">{{ proc.level }}</span>
            </td>
            <td>
              <div class="log-control__actions">
                <template v-if="isStrategy(proc)">
                  <span class="log-control__strategy-hint">策略日志由策略自行管理</span>
                </template>
                <template v-else>
                  <Dropdown
                    :items="levelItems"
                    :model-value="proc.level"
                    :disabled="!isAdmin() || store.isProcessPending(proc.name)"
                    placeholder="级别"
                    @update:model-value="(v: string | number) => handleLevelChange(proc, v)"
                  />
                  <button
                    class="ds-btn ds-btn--secondary ds-btn--sm"
                    type="button"
                    :disabled="!isAdmin() || store.isProcessPending(proc.name)"
                    @click="handleFlush(proc)"
                  >
                    <span v-if="store.isProcessPending(proc.name)" class="icon log-level__icon-spin">
                      <Icon name="Refresh" :size="12" />
                    </span>
                    <Icon v-else name="Refresh" :size="12" />
                    Flush
                  </button>
                </template>
              </div>
            </td>
          </tr>
        </tbody>
      </table>
    </div>
  </div>
</template>

<style>
@keyframes log-control-spin {
  to { transform: rotate(360deg); }
}
</style>

<style scoped>
.log-control {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-16);
}

.log-control__admin-warning {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: var(--spacer-12) var(--spacer-16);
  color: var(--status-warning-default);
  font-size: var(--body-sm-font-size);
}

.log-control__toolbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-12);
  flex-wrap: wrap;
}

.log-control__batch {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  flex-wrap: wrap;
}

.log-control__batch-label {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

.log-control__batch-result {
  font-size: var(--body-sm-font-size);
  color: var(--status-success-default);
}

.log-control__batch .ds-dropdown {
  width: auto;
  flex-shrink: 0;
  max-width: 160px;
}

.log-control__table-wrap {
  overflow-x: auto;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-12);
}

/* #346：原模板静态 style 属性的列宽/空态/勾选行高归位。 */
.log-control__col-check {
  width: 40px;
}

.log-control__col-type {
  width: 100px;
}

.log-control__col-level {
  width: 120px;
}

.log-control__col-actions {
  width: 200px;
}

.log-control__empty {
  text-align: center;
  color: var(--text-tertiary);
  padding: var(--spacer-24);
}

.log-control__check {
  min-height: auto;
}

.log-control__actions {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
}

.log-control__actions .ds-dropdown {
  width: auto;
  flex-shrink: 0;
  max-width: 160px;
}

.log-control__strategy-hint {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
  font-style: italic;
}

/* #346：原模板内联的 width/height/display 归位（12px 压住 .icon 的 --icon-size-16 基线）。
   该 span 在 .ds-btn 按钮内，同时命中 assets/css 的 `.ds-btn .icon`（0,2,0：inline-block +
   16px）—— 只写单类会被打平，胜负取决于 CSS 加载顺序；原先内联样式必胜，这里用
   .log-control__actions 后代限定提高到 (0,3,0) 保持确定性。 */
.log-control__actions .log-level__icon-spin {
  animation: log-control-spin 0.6s linear infinite;
  display: inline-flex;
  align-items: center;
  justify-content: center;
  width: var(--icon-size-12);
  height: var(--icon-size-12);
}

/* Responsive */
@media (max-width: 767.98px) {
  .log-control__toolbar {
    flex-direction: column;
    align-items: flex-start;
  }
}
</style>
