<script setup lang="ts">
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
</script>

<template>
  <div class="log-control">
    <!-- 页面说明（#847）：级别是进程级全局设置；移除批量后只剩逐进程操作 -->
    <ul class="log-control__note">
      <li>日志级别是进程级全局设置：生效范围是进程（instance_id），不是模块 / logger。</li>
      <li>运行时修改级别影响不到进程内某些转发用的日志通道；策略进程的日志由策略自行管理。</li>
      <li>设置按进程下发，以服务端回报的 log_config 为准（不是本地立刻改）；修改级别与 Flush 都是写操作，仅管理员可用。</li>
    </ul>

    <!-- Admin check: non-admin sees read-only state with the reason -->
    <div v-if="!isAdmin()" class="log-control__admin-warning ds-card">
      <Icon name="Tips" :size="16" />
      <span>只读：修改日志级别与 Flush 是写操作，仅管理员可用</span>
    </div>

    <div class="log-control__toolbar">
      <span class="log-control__hint">进程列表由 WebSocket 实时同步</span>
    </div>

    <!-- Process Table -->
    <div class="log-control__table-wrap">
      <table class="ds-table">
        <thead>
          <tr>
            <th>进程名</th>
            <th class="log-control__col-type">类型</th>
            <th class="log-control__col-level">当前级别</th>
            <th class="log-control__col-actions">操作</th>
          </tr>
        </thead>
        <tbody>
          <tr v-if="store.processes.length === 0">
            <td colspan="4" class="log-control__empty">
              暂无进程数据（等待 WebSocket 推送进程级别信息）
            </td>
          </tr>
          <tr v-for="proc in store.processes" :key="proc.name">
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
                    <Icon name="Refresh" :size="12" />
                    Flush
                  </button>
                  <!-- 改级别走请求下发 + 服务端回报：pending 清除前给出等待态 -->
                  <span v-if="store.isProcessPending(proc.name)" class="log-control__pending" role="status">
                    <span class="icon log-control__icon-spin"><Icon name="Refresh" :size="12" /></span>
                    设置中...
                  </span>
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

.log-control__note {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  margin: 0;
  padding-left: var(--spacer-20);
  font-size: var(--body-sm-font-size);
  color: var(--text-secondary);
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
  gap: var(--spacer-12);
  flex-wrap: wrap;
}

.log-control__hint {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

.log-control__table-wrap {
  overflow-x: auto;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-12);
}

/* #346：原模板静态 style 属性的列宽/空态/勾选行高归位。 */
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

.log-control__pending {
  display: inline-flex;
  align-items: center;
  gap: var(--spacer-4);
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

/* #346：原模板内联的 width/height/display 归位（12px 压住 .icon 的 --icon-size-16 基线）。
   该 span 与 .icon 基线同时命中时靠两段选择器保证确定性（0,2,0），不只依赖样式表顺序。 */
.log-control__actions .log-control__icon-spin {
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
