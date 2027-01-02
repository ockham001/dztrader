<script setup lang="ts">
import { computed, onMounted, onUnmounted, ref, watch } from 'vue'
import VChart from 'vue-echarts'
import { use } from 'echarts/core'
import { CanvasRenderer } from 'echarts/renderers'
import { BarChart } from 'echarts/charts'
import { GridComponent, TooltipComponent, LegendComponent, DataZoomComponent } from 'echarts/components'
import { useLogsStore } from '@/stores/logs'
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
import type { LogAggregate } from '@/types/api'

use([CanvasRenderer, BarChart, GridComponent, TooltipComponent, LegendComponent, DataZoomComponent])

const store = useLogsStore()

// ===== 原生表格列宽（#1180 / ADR 0095）=====
// 错误模板 / 时间列实际渲染是 12px 等宽终端字体（--code-terminal-font-family + --body-sm-font-size），
// 用缺省 15px 单元格字体会高估文本宽，让 title 截断判定与实际省略号不一致，故传本表局部 cellFont。
// 次数列按内容（表头「次数」+ 已加载行最宽值）测宽；计数为短数字，下限 64px。
// 表头沿用 .ds-table 13px/500，水平内边距 20px；「操作」是固定宽 120px 工具列。
const LOG_ANALYSIS_CELL_FONT = '400 12px "JetBrains Mono", ui-monospace, "SF Mono", Menlo, Consolas, monospace'

const MSG_PATTERN_COLUMN: NativeTableColumn = { key: 'msg_pattern', label: '错误模板', kind: 'code' }
const COUNT_COLUMN: NativeTableColumn = { key: 'count', label: '次数', kind: 'integer' }
const FIRST_TS_COLUMN: NativeTableColumn = { key: 'first_ts', label: '首次时间', kind: 'date' }
const LAST_TS_COLUMN: NativeTableColumn = { key: 'last_ts', label: '末次时间', kind: 'date' }
const ACTIONS_COLUMN: NativeTableColumn = { key: 'actions', label: '操作', kind: 'text', fixedWidth: 120 }
const ERROR_AGGREGATE_COLUMNS: readonly NativeTableColumn[] = [
  MSG_PATTERN_COLUMN, COUNT_COLUMN, FIRST_TS_COLUMN, LAST_TS_COLUMN, ACTIONS_COLUMN,
]

function errorAggregateCellText(agg: LogAggregate, column: NativeTableColumn): string {
  switch (column.key) {
    case 'msg_pattern': return agg.msg_pattern
    case 'count': return String(agg.count)
    case 'first_ts': return agg.first_ts.substring(0, 19)
    case 'last_ts': return agg.last_ts.substring(0, 19)
    default: return ''
  }
}

const columnWidths = useNativeTableColumnWidths<NativeTableColumn, LogAggregate>({
  pageId: 'logs:error-aggregate',
  columns: ERROR_AGGREGATE_COLUMNS,
  loadedRows: () => store.aggregate,
  cellText: errorAggregateCellText,
  headerFont: NATIVE_TABLE_HEADER_FONT,
  cellFont: LOG_ANALYSIS_CELL_FONT,
  horizontalPadding: NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
})

const statCards = computed(() => {
  const s = store.stats
  if (!s) return [
    { label: '总行数', value: 0, color: 'var(--text-default)' },
    { label: 'INFO', value: 0, color: 'var(--status-success-default)' },
    { label: 'WARN', value: 0, color: 'var(--status-alert-default)' },
    { label: 'ERROR', value: 0, color: 'var(--status-error-default)' },
  ]
  return [
    { label: '总行数', value: s.total, color: 'var(--text-default)' },
    { label: 'INFO', value: s.by_level['info'] ?? 0, color: 'var(--status-success-default)' },
    { label: 'WARN', value: s.by_level['warning'] ?? 0, color: 'var(--status-alert-default)' },
    { label: 'ERROR', value: s.by_level['error'] ?? 0, color: 'var(--status-error-default)' },
  ]
})

/**
 * 设计 token → 实际颜色值（#1372）。
 * ECharts 用 Canvas 渲染，不能解析 `var(--token)`（zrender 只认具体颜色值，遇到
 * `var(...)` 会静默回退默认色）；从根元素读当前主题下 token 的计算值，token 仍是
 * 唯一来源（与 SysmonHistoryChart 同型做法）。主题切换时重解析，避免图表保留旧主题色。
 */
function resolveThemeToken(token: string): string {
  if (typeof window === 'undefined' || typeof getComputedStyle !== 'function') return 'transparent'
  const value = getComputedStyle(document.documentElement).getPropertyValue(token).trim()
  return value || 'transparent'
}

function currentChartColors(): Record<string, string> {
  return {
    info: resolveThemeToken('--status-success-default'),
    warning: resolveThemeToken('--status-alert-default'),
    error: resolveThemeToken('--status-error-default'),
    // #1373：critical 已收编进 GitHub 日志色板 invalid（不再裸紫色值）
    critical: resolveThemeToken('--log-critical'),
  }
}

const chartColors = ref<Record<string, string>>(currentChartColors())
const refreshChartColors = (): void => {
  chartColors.value = currentChartColors()
}
let chartThemeClassObserver: MutationObserver | undefined
let chartThemeMedia: MediaQueryList | undefined

const chartOption = computed(() => {
  const levels = ['info', 'warning', 'error', 'critical']
  const colors = chartColors.value

  const xData = store.timeline.map(b => b.ts)
  const series = levels.map(lvl => ({
    name: lvl,
    type: 'bar' as const,
    stack: 'total',
    data: store.timeline.map(b => b.counts[lvl] ?? 0),
    itemStyle: { color: colors[lvl] },
  }))

  return {
    tooltip: {
      trigger: 'axis',
      axisPointer: { type: 'shadow' },
    },
    legend: {
      data: levels,
      bottom: 0,
    },
    grid: {
      left: '3%',
      right: '4%',
      bottom: '15%',
      top: '5%',
      containLabel: true,
    },
    xAxis: {
      type: 'category',
      data: xData,
      axisLabel: {
        rotate: xData.length > 20 ? 45 : 0,
        fontSize: 10,
      },
    },
    yAxis: {
      type: 'value',
    },
    dataZoom: [
      { type: 'inside', start: 0, end: 100 },
      { type: 'slider', start: 0, end: 100, height: 20, bottom: 30 },
    ],
    series,
  }
})

const bucketItems: DropdownItem[] = [
  { value: 'minute', label: '分钟' },
  { value: 'hour', label: '小时' },
  { value: 'day', label: '天' },
]

async function handleBucketChange(value: string | number): Promise<void> {
  store.timelineBucket = String(value) as 'minute' | 'hour' | 'day'
  await store.loadTimeline()
}

onMounted(() => {
  refreshChartColors()
  if (typeof MutationObserver === 'function') {
    chartThemeClassObserver = new MutationObserver(refreshChartColors)
    chartThemeClassObserver.observe(document.documentElement, { attributes: true, attributeFilter: ['class'] })
  }
  if (typeof window.matchMedia === 'function') {
    chartThemeMedia = window.matchMedia('(prefers-color-scheme: dark)')
    chartThemeMedia.addEventListener('change', refreshChartColors)
  }
  if (store.selectedFile) {
    store.loadAnalysisData()
  }
})

onUnmounted(() => {
  chartThemeClassObserver?.disconnect()
  chartThemeMedia?.removeEventListener('change', refreshChartColors)
})

watch(() => store.selectedFile, (newFile) => {
  if (newFile) {
    store.loadAnalysisData()
  }
})

watch(() => store.browserTab, (tab) => {
  if (tab === 'analysis' && store.selectedFile) {
    store.loadAnalysisData()
  }
})
</script>

<template>
  <div class="log-analysis">
    <div v-if="!store.selectedFile" class="log-analysis__empty">
      请在左侧选择一个日志文件
    </div>

    <template v-else>
      <div class="log-analysis__cards">
        <div
          v-for="card in statCards"
          :key="card.label"
          class="log-analysis__card"
        >
          <div class="log-analysis__card-value" :style="{ color: card.color }">{{ card.value }}</div>
          <div class="log-analysis__card-label">{{ card.label }}</div>
        </div>
      </div>

      <div class="log-analysis__chart-section">
        <div class="log-analysis__section-header">
          <span class="log-analysis__section-title">时间轴</span>
          <Dropdown
            :items="bucketItems"
            :model-value="store.timelineBucket"
            placeholder="分钟"
            @update:model-value="handleBucketChange"
          />
        </div>
        <div v-if="store.timelineLoading" class="log-analysis__loading">加载中...</div>
        <div v-else-if="store.timeline.length === 0" class="log-analysis__loading">暂无时间轴数据</div>
        <VChart
          v-else
          class="log-analysis__chart"
          :option="chartOption"
          autoresize
        />
      </div>

      <div class="log-analysis__aggregate-section">
        <div class="log-analysis__section-header">
          <span class="log-analysis__section-title">错误聚合</span>
        </div>
        <div v-if="store.aggregateLoading" class="log-analysis__loading">加载中...</div>
        <div v-else-if="store.aggregate.length === 0" class="log-analysis__loading">暂无错误聚合数据</div>
        <table v-else class="ds-table log-analysis__table" data-test="log-analysis-table">
          <thead>
            <tr>
              <th scope="col" :style="columnWidths.columnWidthStyle(MSG_PATTERN_COLUMN)">
                <TableTextCell
                  :width="columnWidths.columnWidthOf(MSG_PATTERN_COLUMN)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ MSG_PATTERN_COLUMN.label }}</TableTextCell>
                <ColumnResizeHandle
                  v-if="columnWidths.isColumnResizable(MSG_PATTERN_COLUMN)"
                  :label="MSG_PATTERN_COLUMN.label"
                  :width="columnWidths.columnWidthOf(MSG_PATTERN_COLUMN)"
                  :min="COLUMN_WIDTH_OVERRIDE_MIN"
                  :max="COLUMN_WIDTH_OVERRIDE_MAX"
                  test-id="log-analysis-resize-msg_pattern"
                  @start="columnWidths.startResize($event, MSG_PATTERN_COLUMN)"
                  @nudge="columnWidths.nudgeWidth($event, MSG_PATTERN_COLUMN)"
                  @reset="columnWidths.resetColumnWidth(MSG_PATTERN_COLUMN)"
                />
              </th>
              <th scope="col" :style="columnWidths.columnWidthStyle(COUNT_COLUMN)">
                <TableTextCell
                  :width="columnWidths.columnWidthOf(COUNT_COLUMN)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ COUNT_COLUMN.label }}</TableTextCell>
                <ColumnResizeHandle
                  v-if="columnWidths.isColumnResizable(COUNT_COLUMN)"
                  :label="COUNT_COLUMN.label"
                  :width="columnWidths.columnWidthOf(COUNT_COLUMN)"
                  :min="COLUMN_WIDTH_OVERRIDE_MIN"
                  :max="COLUMN_WIDTH_OVERRIDE_MAX"
                  test-id="log-analysis-resize-count"
                  @start="columnWidths.startResize($event, COUNT_COLUMN)"
                  @nudge="columnWidths.nudgeWidth($event, COUNT_COLUMN)"
                  @reset="columnWidths.resetColumnWidth(COUNT_COLUMN)"
                />
              </th>
              <th scope="col" :style="columnWidths.columnWidthStyle(FIRST_TS_COLUMN)">
                <TableTextCell
                  :width="columnWidths.columnWidthOf(FIRST_TS_COLUMN)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ FIRST_TS_COLUMN.label }}</TableTextCell>
                <ColumnResizeHandle
                  v-if="columnWidths.isColumnResizable(FIRST_TS_COLUMN)"
                  :label="FIRST_TS_COLUMN.label"
                  :width="columnWidths.columnWidthOf(FIRST_TS_COLUMN)"
                  :min="COLUMN_WIDTH_OVERRIDE_MIN"
                  :max="COLUMN_WIDTH_OVERRIDE_MAX"
                  test-id="log-analysis-resize-first_ts"
                  @start="columnWidths.startResize($event, FIRST_TS_COLUMN)"
                  @nudge="columnWidths.nudgeWidth($event, FIRST_TS_COLUMN)"
                  @reset="columnWidths.resetColumnWidth(FIRST_TS_COLUMN)"
                />
              </th>
              <th scope="col" :style="columnWidths.columnWidthStyle(LAST_TS_COLUMN)">
                <TableTextCell
                  :width="columnWidths.columnWidthOf(LAST_TS_COLUMN)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ LAST_TS_COLUMN.label }}</TableTextCell>
                <ColumnResizeHandle
                  v-if="columnWidths.isColumnResizable(LAST_TS_COLUMN)"
                  :label="LAST_TS_COLUMN.label"
                  :width="columnWidths.columnWidthOf(LAST_TS_COLUMN)"
                  :min="COLUMN_WIDTH_OVERRIDE_MIN"
                  :max="COLUMN_WIDTH_OVERRIDE_MAX"
                  test-id="log-analysis-resize-last_ts"
                  @start="columnWidths.startResize($event, LAST_TS_COLUMN)"
                  @nudge="columnWidths.nudgeWidth($event, LAST_TS_COLUMN)"
                  @reset="columnWidths.resetColumnWidth(LAST_TS_COLUMN)"
                />
              </th>
              <th scope="col" :style="columnWidths.columnWidthStyle(ACTIONS_COLUMN)">操作</th>
            </tr>
          </thead>
          <tbody>
            <template v-for="agg in store.aggregate" :key="agg.msg_pattern">
              <tr>
                <td
                  class="log-analysis__msg-pattern"
                  data-test="log-analysis-msg-pattern"
                  :style="columnWidths.columnWidthStyle(MSG_PATTERN_COLUMN)"
                  :title="columnWidths.cellTitle(agg.msg_pattern, MSG_PATTERN_COLUMN)"
                >
                  <TableTextCell
                    :width="columnWidths.columnWidthOf(MSG_PATTERN_COLUMN)"
                    :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                  >{{ agg.msg_pattern }}</TableTextCell>
                </td>
                <td
                  data-test="log-analysis-count"
                  :style="columnWidths.columnWidthStyle(COUNT_COLUMN)"
                  :title="columnWidths.cellTitle(String(agg.count), COUNT_COLUMN)"
                >
                  <TableTextCell
                    :width="columnWidths.columnWidthOf(COUNT_COLUMN)"
                    :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                  >{{ agg.count }}</TableTextCell>
                </td>
                <td
                  class="log-analysis__ts"
                  data-test="log-analysis-first-ts"
                  :style="columnWidths.columnWidthStyle(FIRST_TS_COLUMN)"
                  :title="columnWidths.cellTitle(agg.first_ts.substring(0, 19), FIRST_TS_COLUMN)"
                >
                  <TableTextCell
                    :width="columnWidths.columnWidthOf(FIRST_TS_COLUMN)"
                    :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                  >{{ agg.first_ts.substring(0, 19) }}</TableTextCell>
                </td>
                <td
                  class="log-analysis__ts"
                  data-test="log-analysis-last-ts"
                  :style="columnWidths.columnWidthStyle(LAST_TS_COLUMN)"
                  :title="columnWidths.cellTitle(agg.last_ts.substring(0, 19), LAST_TS_COLUMN)"
                >
                  <TableTextCell
                    :width="columnWidths.columnWidthOf(LAST_TS_COLUMN)"
                    :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                  >{{ agg.last_ts.substring(0, 19) }}</TableTextCell>
                </td>
                <td
                  data-test="log-analysis-actions"
                  :style="columnWidths.columnWidthStyle(ACTIONS_COLUMN)"
                >
                  <button
                    class="ds-btn ds-btn--secondary ds-btn--sm"
                    type="button"
                    @click="store.togglePatternExpanded(agg.msg_pattern)"
                  >{{ store.expandedPatterns.has(agg.msg_pattern) ? '收起' : '查看样本' }}</button>
                </td>
              </tr>
              <tr v-if="store.expandedPatterns.has(agg.msg_pattern)">
                <td colspan="5" class="log-analysis__samples">
                  <div v-for="(sample, i) in agg.samples" :key="i" class="log-analysis__sample-line">
                    {{ sample }}
                  </div>
                </td>
              </tr>
            </template>
          </tbody>
        </table>
      </div>
    </template>
  </div>
</template>

<style scoped>
.log-analysis {
  flex: 1;
  min-height: 400px;
  min-width: 0;
  display: flex;
  flex-direction: column;
  gap: var(--spacer-16);
  overflow-y: auto;
  padding: var(--spacer-12);
}

.log-analysis__empty {
  padding: var(--spacer-48);
  text-align: center;
  color: var(--text-tertiary);
  font-size: var(--body-base-font-size);
}

.log-analysis__cards {
  display: grid;
  grid-template-columns: repeat(4, 1fr);
  gap: var(--spacer-12);
}

.log-analysis__card {
  padding: var(--spacer-16);
  text-align: center;
  background: var(--bg-overlay-l1);
  border-radius: var(--radius-8);
}

.log-analysis__card-value {
  font-size: var(--font-size-28);
  font-weight: 700;
  font-variant-numeric: tabular-nums;
  line-height: 1.2;
}

.log-analysis__card-label {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
  margin-top: var(--spacer-4);
}

.log-analysis__chart-section {
  padding: var(--spacer-16);
  background: var(--bg-overlay-l1);
  border-radius: var(--radius-8);
}

.log-analysis__section-header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  margin-bottom: var(--spacer-12);
}

.log-analysis__section-title {
  font-size: var(--body-base-font-size);
  font-weight: 600;
  color: var(--text-default);
}

.log-analysis__section-header .ds-dropdown {
  width: auto;
  flex-shrink: 0;
  max-width: 160px;
}

.log-analysis__chart {
  height: 320px;
  width: 100%;
}

.log-analysis__loading {
  height: 200px;
  display: flex;
  align-items: center;
  justify-content: center;
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
}

.log-analysis__aggregate-section {
  padding: var(--spacer-16);
  background: var(--bg-overlay-l1);
  border-radius: var(--radius-8);
  overflow-x: auto;
}

/* #1180：原生 .ds-table 默认 width:100%; min-width:720px 会把列拉伸 / 撑破容器，
   这里按列宽内容收缩（压过 .ds-table）并给表头手柄提供绝对定位锚点。 */
.log-analysis__table {
  width: max-content;
  min-width: 0;
}

.log-analysis__table th {
  position: relative;
}

.log-analysis__msg-pattern {
  font-family: var(--code-terminal-font-family);
  font-size: var(--body-sm-font-size);
}

.log-analysis__ts {
  font-family: var(--code-terminal-font-family);
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
  font-variant-numeric: tabular-nums;
}

.log-analysis__samples {
  background: var(--bg-base-secondary);
  padding: var(--spacer-8) var(--spacer-12);
}

.log-analysis__sample-line {
  font-family: var(--code-terminal-font-family);
  font-size: var(--code-terminal-font-size);
  line-height: var(--code-terminal-line-height);
  color: var(--text-secondary);
  white-space: pre-wrap;
  word-break: break-all;
  padding: var(--spacer-2) 0;
}

@media (max-width: 767.98px) {
  .log-analysis__cards {
    grid-template-columns: repeat(2, 1fr);
  }

  .log-analysis__chart {
    height: 240px;
  }
}
</style>
