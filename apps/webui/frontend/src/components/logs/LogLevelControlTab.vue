<script setup lang="ts">
import { useLogsStore, LOG_LEVELS } from '@/stores/logs'
import { LEVEL_COLORS } from '@/composables/useLogLevelColors'
import { useToastStore } from '@/stores/toast'
import { useAuthStore } from '@/stores/auth'
import Icon from '@/components/shared/Icon.vue'
import Dropdown from '@/components/shared/Dropdown.vue'
import ColumnResizeHandle from '@/components/shared/ColumnResizeHandle.vue'
import TableTextCell from '@/components/shared/TableTextCell.vue'
import {
  COLUMN_WIDTH_OVERRIDE_MAX,
  COLUMN_WIDTH_OVERRIDE_MIN,
  NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
  NATIVE_TABLE_HEADER_FONT,
} from '@/composables/columnWidthEngine'
import { useNativeTableColumnWidths } from '@/composables/useNativeTableColumnWidths'
import type { NativeTableColumn } from '@/composables/useNativeTableColumnWidths'
import type { DropdownItem } from '@/components/shared/Dropdown.vue'
import type { LogProcess } from '@/types/api'

const store = useLogsStore()
const toast = useToastStore()
const auth = useAuthStore()

const isAdmin = () => auth.isAdmin

// ===== 原生表格列宽（#1180 / ADR 0095）=====
// 本表是 `.ds-table`（表头 13px/500，单元格缺省 15px/400），水平内边距 20px。
// 「操作」是固定宽工具列（Dropdown + Flush + pending 文案），不参与自适应 / 拖拽 / 覆盖。
// 固定宽取 320：真实浏览器实测最长状态（级别 warning 含圆点 + gap +「设置中...」）内容 280.43px
// + 左右内边距 20px ≈ 300.43px；300 会被 auto 布局撑到 300.42，320 留出余量。
const NAME_COLUMN: NativeTableColumn = { key: 'name', label: '进程名', kind: 'code' }
// 类型 / 当前级别渲染 `.ds-tag` 标签（12px 字号 + 10px 左右内边距 + 1px 边框 ≈ 22px 装饰宽）：
// 显式最小宽保证去掉类型基线（#1273）后标签不被裁剪；均不大于 text 基线 150，本票宽度不变。
// 「系统监控」4 个汉字标签约 70px → 80；最长级别「critical」12px 实际标签约 74px、15px 估算
// 测宽 64 + 22px 装饰 = 86px → 88。
const TYPE_COLUMN: NativeTableColumn = { key: 'type', label: '类型', kind: 'text', minWidth: 80 }
const LEVEL_COLUMN: NativeTableColumn = { key: 'level', label: '当前级别', kind: 'text', minWidth: 88 }
const ACTIONS_COLUMN: NativeTableColumn = { key: 'actions', label: '操作', kind: 'text', fixedWidth: 320 }
const LEVEL_CONTROL_COLUMNS: readonly NativeTableColumn[] = [
  NAME_COLUMN, TYPE_COLUMN, LEVEL_COLUMN, ACTIONS_COLUMN,
]

function levelControlCellText(proc: LogProcess, column: NativeTableColumn): string {
  switch (column.key) {
    case 'name': return proc.name
    case 'type': return proc.type
    case 'level': return proc.level
    default: return ''
  }
}

const columnWidths = useNativeTableColumnWidths<NativeTableColumn, LogProcess>({
  pageId: 'logs:level-control',
  columns: LEVEL_CONTROL_COLUMNS,
  loadedRows: () => store.processes,
  cellText: levelControlCellText,
  headerFont: NATIVE_TABLE_HEADER_FONT,
  horizontalPadding: NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
})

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
      <table class="ds-table log-control__table">
        <thead>
          <tr>
            <th scope="col" :style="columnWidths.columnWidthStyle(NAME_COLUMN)">
              <TableTextCell
                :width="columnWidths.columnWidthOf(NAME_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ NAME_COLUMN.label }}</TableTextCell>
              <ColumnResizeHandle
                v-if="columnWidths.isColumnResizable(NAME_COLUMN)"
                :label="NAME_COLUMN.label"
                :width="columnWidths.columnWidthOf(NAME_COLUMN)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                test-id="log-level-resize-name"
                @start="columnWidths.startResize($event, NAME_COLUMN)"
                @nudge="columnWidths.nudgeWidth($event, NAME_COLUMN)"
                @reset="columnWidths.resetColumnWidth(NAME_COLUMN)"
              />
            </th>
            <th scope="col" :style="columnWidths.columnWidthStyle(TYPE_COLUMN)">
              <TableTextCell
                :width="columnWidths.columnWidthOf(TYPE_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ TYPE_COLUMN.label }}</TableTextCell>
              <ColumnResizeHandle
                v-if="columnWidths.isColumnResizable(TYPE_COLUMN)"
                :label="TYPE_COLUMN.label"
                :width="columnWidths.columnWidthOf(TYPE_COLUMN)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                test-id="log-level-resize-type"
                @start="columnWidths.startResize($event, TYPE_COLUMN)"
                @nudge="columnWidths.nudgeWidth($event, TYPE_COLUMN)"
                @reset="columnWidths.resetColumnWidth(TYPE_COLUMN)"
              />
            </th>
            <th scope="col" :style="columnWidths.columnWidthStyle(LEVEL_COLUMN)">
              <TableTextCell
                :width="columnWidths.columnWidthOf(LEVEL_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ LEVEL_COLUMN.label }}</TableTextCell>
              <ColumnResizeHandle
                v-if="columnWidths.isColumnResizable(LEVEL_COLUMN)"
                :label="LEVEL_COLUMN.label"
                :width="columnWidths.columnWidthOf(LEVEL_COLUMN)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                test-id="log-level-resize-level"
                @start="columnWidths.startResize($event, LEVEL_COLUMN)"
                @nudge="columnWidths.nudgeWidth($event, LEVEL_COLUMN)"
                @reset="columnWidths.resetColumnWidth(LEVEL_COLUMN)"
              />
            </th>
            <th scope="col" :style="columnWidths.columnWidthStyle(ACTIONS_COLUMN)">操作</th>
          </tr>
        </thead>
        <tbody>
          <tr v-if="store.processes.length === 0">
            <td colspan="4" class="log-control__empty">
              暂无进程数据（等待 WebSocket 推送进程级别信息）
            </td>
          </tr>
          <tr v-for="proc in store.processes" :key="proc.name">
            <td
              data-test="log-level-name"
              :style="columnWidths.columnWidthStyle(NAME_COLUMN)"
              :title="columnWidths.cellTitle(proc.name, NAME_COLUMN)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(NAME_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ proc.name }}</TableTextCell>
            </td>
            <td
              data-test="log-level-type"
              :style="columnWidths.columnWidthStyle(TYPE_COLUMN)"
              :title="columnWidths.cellTitle(proc.type, TYPE_COLUMN)"
            >
              <span class="ds-tag">{{ proc.type }}</span>
            </td>
            <td
              data-test="log-level-level"
              :style="columnWidths.columnWidthStyle(LEVEL_COLUMN)"
              :title="columnWidths.cellTitle(proc.level, LEVEL_COLUMN)"
            >
              <span class="ds-tag" :class="{
                'ds-tag--success': proc.level === 'info',
                'ds-tag--warning': proc.level === 'warning' || proc.level === 'debug',
                'ds-tag--danger': proc.level === 'error' || proc.level === 'critical',
              }">{{ proc.level }}</span>
            </td>
            <td
              data-test="log-level-actions"
              :style="columnWidths.columnWidthStyle(ACTIONS_COLUMN)"
            >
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

/* #1180：原生 .ds-table 默认 width:100%; min-width:720px 会把列拉伸 / 撑破容器，
   这里按列宽内容收缩（压过 .ds-table）并给表头手柄提供绝对定位锚点。 */
.log-control__table {
  width: max-content;
  min-width: 0;
}

.log-control__table th {
  position: relative;
}

/* #346：原模板静态 style 属性的空态归位。 */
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

</style>
