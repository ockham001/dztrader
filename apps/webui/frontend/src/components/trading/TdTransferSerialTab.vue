<script setup lang="ts">
/**
 * 当日转账流水 tab（#933；契约 rest §2.9.20 / 设计 §4）。
 *
 * 数据来源：纯 REST 直查 `GET /api/td/transfers?accounts=<accountId>`（**不传 date**，
 * 缺省 = 服务端当前交易日）。本组件**不注册任何 WS 订阅**、不轮询、不自动重试：
 * - 状态互斥：加载中 / 失败（含重试按钮）/ 降级（`available:false`，用现有原因码文案）/
 *   空（确实无流水）/ 正常表格——降级与失败都不得当作空态，也不能用 0 冒充无数据；
 * - 请求代次守卫 `requestSeq`：账户切换或重新加载时，迟到响应直接丢弃；
 * - 手动「刷新」按钮（加载中禁用）；失败后只显示「重试」，不自动定时重试；
 * - 展示列：时间（`formatTdTime`，-1 → —）、方向/状态（`tdTransferSerialView` 映射）、
 *   金额（`formatTdMoney`）、银行账号、平台/银行/期货流水号与错误信息（`ext` 安全取值，
 *   缺失统一 —）；行 key 用 `tdTransferSerialRowKey`。
 */
import { computed, onBeforeUnmount, onMounted, ref, watch } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import ColumnResizeHandle from '@/components/shared/ColumnResizeHandle.vue'
import TableTextCell from '@/components/shared/TableTextCell.vue'
import { tdApi } from '@/api/td'
import { ApiError, ApiTimeoutError } from '@/api/client'
import {
  COLUMN_WIDTH_OVERRIDE_MAX,
  COLUMN_WIDTH_OVERRIDE_MIN,
  NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
} from '@/composables/columnWidthEngine'
import { useNativeTableColumnWidths } from '@/composables/useNativeTableColumnWidths'
import type { NativeTableColumn } from '@/composables/useNativeTableColumnWidths'
import { formatTdMoney } from '@/composables/tdFundView'
import { TD_UNAVAILABLE_TEXT, formatTdTime } from '@/composables/tdOrderView'
import { formatTdDate } from '@/composables/tdPositionView'
import {
  tdTransferDirectionText,
  tdTransferSerialDegradedText,
  tdTransferSerialExtText,
  tdTransferSerialRowKey,
  tdTransferStatusText,
} from '@/composables/tdTransferSerialView'
import type { TdDegradedReason, TdTransferSerialRow } from '@/types/api'

const props = withDefaults(defineProps<{
  accountId: string
  accountName?: string
}>(), {
  accountName: '',
})

const loading = ref(true)
const error = ref<string | null>(null)
const degradedReason = ref<TdDegradedReason | null>(null)
const rows = ref<TdTransferSerialRow[]>([])
const tradingDay = ref<string | null>(null)

/** 请求代次：账户切换/重新加载时递增，迟到响应不得覆盖新状态 */
let requestSeq = 0
let disposed = false

const accountDisplay = computed<string>(() => (
  props.accountName.trim() !== '' ? props.accountName.trim() : props.accountId
))
const degradedText = computed<string>(() => tdTransferSerialDegradedText(degradedReason.value))
const tradingDayText = computed<string>(() => (
  tradingDay.value !== null ? formatTdDate(tradingDay.value) : TD_UNAVAILABLE_TEXT
))

// ===== 原生表格列宽（#1179 / ADR 0095）=====
// 本表字号 11px（--body-xs-font-size，表头 / 单元格同），不是 .ds-table 默认 13/15：
// 按共享引擎的默认字体测宽会高估，这里传本表实际字体与 20px 水平内边距（10px×2）。
const TRANSFER_SERIAL_HEADER_FONT = '500 11px "SF Pro Text", "PingFang SC", system-ui, -apple-system, "Segoe UI", Roboto, sans-serif'
const TRANSFER_SERIAL_CELL_FONT = '400 11px "SF Pro Text", "PingFang SC", system-ui, -apple-system, "Segoe UI", Roboto, sans-serif'

const TIME_COLUMN: NativeTableColumn = { key: 'time', label: '时间', kind: 'time' }
const DIRECTION_COLUMN: NativeTableColumn = { key: 'direction', label: '方向', kind: 'text' }
const AMOUNT_COLUMN: NativeTableColumn = { key: 'amount', label: '金额', kind: 'real' }
const STATUS_COLUMN: NativeTableColumn = { key: 'status', label: '状态', kind: 'text' }
const BANK_ACCOUNT_COLUMN: NativeTableColumn = { key: 'bank_account', label: '银行账号', kind: 'code' }
const PLATE_SERIAL_COLUMN: NativeTableColumn = { key: 'plate_serial', label: '平台流水号', kind: 'code' }
const BANK_SERIAL_COLUMN: NativeTableColumn = { key: 'bank_serial', label: '银行流水号', kind: 'code' }
const FUTURE_SERIAL_COLUMN: NativeTableColumn = { key: 'future_serial', label: '期货流水号', kind: 'code' }
const ERROR_MSG_COLUMN: NativeTableColumn = { key: 'error_msg', label: '错误信息', kind: 'text' }
const TRANSFER_SERIAL_COLUMNS: readonly NativeTableColumn[] = [
  TIME_COLUMN, DIRECTION_COLUMN, AMOUNT_COLUMN, STATUS_COLUMN, BANK_ACCOUNT_COLUMN,
  PLATE_SERIAL_COLUMN, BANK_SERIAL_COLUMN, FUTURE_SERIAL_COLUMN, ERROR_MSG_COLUMN,
]

function transferSerialCellText(
  row: TdTransferSerialRow,
  column: NativeTableColumn,
): string {
  switch (column.key) {
    case 'time': return formatTdTime(row.time)
    case 'direction': return tdTransferDirectionText(row.direction)
    case 'amount': return formatTdMoney(row.amount)
    case 'status': return tdTransferStatusText(row.status)
    case 'bank_account':
    case 'plate_serial':
    case 'bank_serial':
    case 'future_serial':
    case 'error_msg':
      return tdTransferSerialExtText(row, column.key)
    default: return ''
  }
}

const columnWidths = useNativeTableColumnWidths<NativeTableColumn, TdTransferSerialRow>({
  pageId: 'trading-accounts:transfer-serials',
  columns: TRANSFER_SERIAL_COLUMNS,
  loadedRows: () => rows.value,
  cellText: transferSerialCellText,
  headerFont: TRANSFER_SERIAL_HEADER_FONT,
  cellFont: TRANSFER_SERIAL_CELL_FONT,
  horizontalPadding: NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
})

/** 失败文案：服务端返回的人类可读错误优先，否则给通用中文错误（不回显底层英文堆栈） */
function loadErrorText(e: unknown): string {
  if (e instanceof ApiError) {
    const serverText = typeof e.body?.error === 'string' ? e.body.error.trim() : ''
    if (serverText !== '') return `查询当日流水失败：${serverText}`
    return `查询当日流水失败（HTTP ${e.status}）`
  }
  if (e instanceof ApiTimeoutError) return '查询当日流水超时，请稍后重试'
  return '查询当日流水失败，请稍后重试'
}

/**
 * 拉取当前账户的当日流水（挂载、切账户、手动刷新/重试共用同一入口）。
 * 缺省 date 由服务端解释为当前交易日——这里**不传 date**（契约 rest §2.9.20）。
 */
async function load(): Promise<void> {
  if (disposed) return
  const seq = ++requestSeq
  const accountId = props.accountId
  loading.value = true
  error.value = null
  degradedReason.value = null
  if (accountId === '') {
    rows.value = []
    tradingDay.value = null
    loading.value = false
    return
  }
  try {
    const response = await tdApi.getTransfers({ accounts: [accountId] })
    if (disposed || seq !== requestSeq) return
    if (response.available === false) {
      // 降级不是失败（200 + available:false），但也不是空：清空行并展示降级文案，不自动重试
      degradedReason.value = response.reason
      rows.value = []
      tradingDay.value = null
      return
    }
    rows.value = response.items
    tradingDay.value = response.trading_day
  } catch (e) {
    if (disposed || seq !== requestSeq) return
    rows.value = []
    tradingDay.value = null
    error.value = loadErrorText(e)
  } finally {
    if (!disposed && seq === requestSeq) loading.value = false
  }
}

/** 手动刷新 / 失败重试：加载中忽略，不并发重复请求 */
function refresh(): void {
  if (loading.value) return
  void load()
}

watch(() => props.accountId, () => {
  void load()
})

onMounted(() => {
  void load()
})

onBeforeUnmount(() => {
  disposed = true
  requestSeq += 1
})
</script>

<template>
  <div
    class="td-transfer-serials"
    data-test="td-transfer-serials"
    :aria-busy="loading ? 'true' : undefined"
  >
    <div class="td-transfer-serials__toolbar">
      <div class="td-transfer-serials__meta">
        <span data-test="td-transfer-serials-account">账户：{{ accountDisplay }}</span>
        <span data-test="td-transfer-serials-trading-day">交易日：{{ tradingDayText }}</span>
      </div>
      <button
        type="button"
        class="ds-btn ds-btn--secondary ds-btn--sm"
        data-test="td-transfer-serials-refresh"
        :disabled="loading"
        @click="refresh"
      >刷新</button>
    </div>

    <!-- 互斥状态：加载中 → 降级 → 失败 → 空 → 表格（顺序固定，避免空/错误互相冒充） -->
    <div
      v-if="loading"
      class="td-transfer-serials__loading"
      role="status"
      data-test="td-transfer-serials-loading"
    >加载中...</div>

    <div
      v-else-if="degradedReason !== null"
      class="td-transfer-serials__degraded"
      role="status"
      data-test="td-transfer-serials-degraded"
    >
      <Icon name="Tips" :size="14" />
      <span>{{ degradedText }}</span>
    </div>

    <div
      v-else-if="error !== null"
      class="td-transfer-serials__error"
      role="alert"
      data-test="td-transfer-serials-error"
    >
      <span>{{ error }}</span>
      <button
        type="button"
        class="ds-btn ds-btn--secondary ds-btn--sm"
        data-test="td-transfer-serials-retry"
        @click="refresh"
      >重试</button>
    </div>

    <div
      v-else-if="rows.length === 0"
      class="td-transfer-serials__empty ds-empty"
      role="status"
      data-test="td-transfer-serials-empty"
    >
      <div class="ds-empty__icon"><Icon name="Bar-list" :size="20" /></div>
      <p class="ds-empty__title">当日暂无转账流水</p>
      <p class="ds-empty__desc">当前交易日还没有该账户的出入金流水记录</p>
    </div>

    <div v-else class="td-transfer-serials__table-wrap">
      <table class="td-transfer-serials__table" aria-label="当日转账流水">
        <thead>
          <tr>
            <th
              v-for="column in TRANSFER_SERIAL_COLUMNS"
              :key="column.key"
              scope="col"
              :style="columnWidths.columnWidthStyle(column)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(column)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ column.label }}</TableTextCell>
              <ColumnResizeHandle
                v-if="columnWidths.isColumnResizable(column)"
                :label="column.label"
                :width="columnWidths.columnWidthOf(column)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                :test-id="`td-transfer-serial-resize-${column.key}`"
                @start="columnWidths.startResize($event, column)"
                @nudge="columnWidths.nudgeWidth($event, column)"
                @reset="columnWidths.resetColumnWidth(column)"
              />
            </th>
          </tr>
        </thead>
        <tbody>
          <tr
            v-for="row in rows"
            :key="tdTransferSerialRowKey(row)"
            data-test="td-transfer-serial-row"
          >
            <td
              data-test="td-transfer-serial-time"
              :style="columnWidths.columnWidthStyle(TIME_COLUMN)"
              :title="columnWidths.cellTitle(formatTdTime(row.time), TIME_COLUMN)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(TIME_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ formatTdTime(row.time) }}</TableTextCell>
            </td>
            <td
              data-test="td-transfer-serial-direction"
              :style="columnWidths.columnWidthStyle(DIRECTION_COLUMN)"
              :title="columnWidths.cellTitle(tdTransferDirectionText(row.direction), DIRECTION_COLUMN)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(DIRECTION_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ tdTransferDirectionText(row.direction) }}</TableTextCell>
            </td>
            <td
              class="td-transfer-serials__num"
              data-test="td-transfer-serial-amount"
              :style="columnWidths.columnWidthStyle(AMOUNT_COLUMN)"
              :title="columnWidths.cellTitle(formatTdMoney(row.amount), AMOUNT_COLUMN)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(AMOUNT_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ formatTdMoney(row.amount) }}</TableTextCell>
            </td>
            <td
              data-test="td-transfer-serial-status"
              :style="columnWidths.columnWidthStyle(STATUS_COLUMN)"
              :title="columnWidths.cellTitle(tdTransferStatusText(row.status), STATUS_COLUMN)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(STATUS_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ tdTransferStatusText(row.status) }}</TableTextCell>
            </td>
            <td
              data-test="td-transfer-serial-bank-account"
              :style="columnWidths.columnWidthStyle(BANK_ACCOUNT_COLUMN)"
              :title="columnWidths.cellTitle(tdTransferSerialExtText(row, 'bank_account'), BANK_ACCOUNT_COLUMN)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(BANK_ACCOUNT_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ tdTransferSerialExtText(row, 'bank_account') }}</TableTextCell>
            </td>
            <td
              data-test="td-transfer-serial-plate-serial"
              :style="columnWidths.columnWidthStyle(PLATE_SERIAL_COLUMN)"
              :title="columnWidths.cellTitle(tdTransferSerialExtText(row, 'plate_serial'), PLATE_SERIAL_COLUMN)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(PLATE_SERIAL_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ tdTransferSerialExtText(row, 'plate_serial') }}</TableTextCell>
            </td>
            <td
              data-test="td-transfer-serial-bank-serial"
              :style="columnWidths.columnWidthStyle(BANK_SERIAL_COLUMN)"
              :title="columnWidths.cellTitle(tdTransferSerialExtText(row, 'bank_serial'), BANK_SERIAL_COLUMN)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(BANK_SERIAL_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ tdTransferSerialExtText(row, 'bank_serial') }}</TableTextCell>
            </td>
            <td
              data-test="td-transfer-serial-future-serial"
              :style="columnWidths.columnWidthStyle(FUTURE_SERIAL_COLUMN)"
              :title="columnWidths.cellTitle(tdTransferSerialExtText(row, 'future_serial'), FUTURE_SERIAL_COLUMN)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(FUTURE_SERIAL_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ tdTransferSerialExtText(row, 'future_serial') }}</TableTextCell>
            </td>
            <td
              data-test="td-transfer-serial-error-msg"
              :style="columnWidths.columnWidthStyle(ERROR_MSG_COLUMN)"
              :title="columnWidths.cellTitle(tdTransferSerialExtText(row, 'error_msg'), ERROR_MSG_COLUMN)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(ERROR_MSG_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ tdTransferSerialExtText(row, 'error_msg') }}</TableTextCell>
            </td>
          </tr>
        </tbody>
      </table>
    </div>
  </div>
</template>

<style scoped>
.td-transfer-serials {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
  min-width: 0;
}

.td-transfer-serials__toolbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  flex-wrap: wrap;
}

.td-transfer-serials__meta {
  display: flex;
  align-items: center;
  gap: var(--spacer-12);
  flex-wrap: wrap;
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.td-transfer-serials__loading {
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.td-transfer-serials__degraded {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-warning-default);
  border-radius: var(--radius-8);
  background: var(--status-warning-surface-l1);
  color: var(--status-warning-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.td-transfer-serials__error {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  flex-wrap: wrap;
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-error-default);
  border-radius: var(--radius-8);
  background: var(--status-error-surface-l1);
  color: var(--status-error-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.td-transfer-serials__empty {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: var(--spacer-4);
  padding: var(--spacer-24) var(--spacer-12);
  text-align: center;
  color: var(--text-tertiary);
}

.td-transfer-serials__table-wrap {
  min-width: 0;
  overflow-x: auto;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
}

/* #1179：按列宽内容收缩（列宽由共享引擎按 11px 字体自适应 / 覆盖），并给表头手柄提供锚点 */
.td-transfer-serials__table {
  width: max-content;
  min-width: 0;
  border-collapse: collapse;
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  font-variant-numeric: tabular-nums;
}

.td-transfer-serials__table th,
.td-transfer-serials__table td {
  padding: var(--spacer-6) var(--spacer-8);
  text-align: left;
  white-space: nowrap;
  border-bottom: 1px solid var(--border-neutral-l1);
}

.td-transfer-serials__table th {
  position: relative;
  color: var(--text-tertiary);
  font-weight: var(--font-weight-medium);
  background: var(--bg-base-secondary);
}

.td-transfer-serials__table td {
  color: var(--text-default);
}

.td-transfer-serials__table tbody tr:last-child td {
  border-bottom: none;
}

.td-transfer-serials__table tbody tr:hover {
  background: var(--bg-overlay-l1);
}

.td-transfer-serials__num {
  text-align: right;
}
</style>
