<script setup lang="ts">
/**
 * 风控页 · 报撤单 / 重复报单统计（合规 5.2.2 / 5.2.3 / #585 / #587 / 契约 rest §2.9.14）。
 *
 * 留证物要求（`docs/compliance/tzqx-0004-acceptance.md` §3 S4/S5）：
 * - **报单笔数与撤单笔数必须是两个独立数字**（S4 要拍两张截图，不能只给合计）；
 * - **重复报单三类分开**（S5 要拍三张：重复开仓单 / 重复平仓单 / 重复撤单）；
 * - 文档二措辞是「**实时**统计」——本页以 ≤1Hz 轮询刷新（store 负责），不是日终批量。
 *
 * 两个计数口径必须标注（ADR 0070 决策 3）：本卡片的数字按**柜台报文数（一个 leg 算一笔）**；
 * 「交易数据」页统计条的 `total_orders` 按**父单（order_id）**计。一笔 AUTO 拆 3 leg 时，
 * 委托数 +1、报文数 +3——两个数字不同是正常的，不存在哪个错了。
 *
 * 数据来源与生命周期全部由 `stores/tdRiskStats` / `stores/tdStats` 承担；本组件只渲染
 * （`init/dispose` 在 `views/RiskView.vue` 统一做，避免同一 store 被多张卡片重复挂载）。
 */
import { computed } from 'vue'
import RiskCard from '@/components/risk/RiskCard.vue'
import TableTextCell from '@/components/shared/TableTextCell.vue'
import ColumnResizeHandle from '@/components/shared/ColumnResizeHandle.vue'
import { useNativeTableColumnWidths } from '@/composables/useNativeTableColumnWidths'
import type { NativeTableColumn } from '@/composables/useNativeTableColumnWidths'
import {
  COLUMN_WIDTH_OVERRIDE_MAX,
  COLUMN_WIDTH_OVERRIDE_MIN,
  NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
  NATIVE_TABLE_HEADER_FONT,
} from '@/composables/columnWidthEngine'
import { useTdRiskStatsStore } from '@/stores/tdRiskStats'
import { useTdStatsStore } from '@/stores/tdStats'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { TD_UNAVAILABLE_TEXT } from '@/composables/tdOrderView'
import type { TdRiskStatsAccount } from '@/types/api'

const riskStore = useTdRiskStatsStore()
const tdStats = useTdStatsStore()
const tdAccounts = useTdAccountsStore()

/** 计数展示：无数据（没拉到 / 老网关无计数器 / 尚未收到状态帧）一律占位，不显示 0 冒充数据 */
function countText(value: number | undefined): string {
  if (value === undefined || value === null) return TD_UNAVAILABLE_TEXT
  return String(value)
}

/**
 * 计数器整组不可用时显示占位：`available:false` 已在卡片顶部换成降级提示；
 * `awaitingAccountData`（有在线账户但没有任何 `ext.compliance` 上报）时 totals 是 0，
 * 但「0」不代表当日 0 笔——契约 §2.9.14 明确「没有数据」与「数据是 0」可区分。
 */
const countersPlaceholder = computed<boolean>(() => !riskStore.countersReady)

const orderText = computed<string>(() =>
  countersPlaceholder.value ? TD_UNAVAILABLE_TEXT : countText(riskStore.totals?.order_count))

const cancelText = computed<string>(() =>
  countersPlaceholder.value ? TD_UNAVAILABLE_TEXT : countText(riskStore.totals?.cancel_count))

const duplicateOpenText = computed<string>(() => countersPlaceholder.value
  ? TD_UNAVAILABLE_TEXT
  : countText(riskStore.totals?.duplicate_open_count))

const duplicateCloseText = computed<string>(() => countersPlaceholder.value
  ? TD_UNAVAILABLE_TEXT
  : countText(riskStore.totals?.duplicate_close_count))

const duplicateCancelText = computed<string>(() => countersPlaceholder.value
  ? TD_UNAVAILABLE_TEXT
  : countText(riskStore.totals?.duplicate_cancel_count))

/** 父单口径委托数（「交易数据」页统计条同源）；null = 还没拉到，显示占位 */
const parentOrderText = computed<string>(() => countText(tdStats.values?.total_orders))

const accountRows = computed(() => riskStore.accounts)

// ===== #1179 列宽（共享引擎本地模式：只接列宽，列顺序由声明决定） =====
const accountColumn: NativeTableColumn = { key: 'account', label: '账户', kind: 'text' }
const orderColumn: NativeTableColumn = { key: 'order', label: '报单', kind: 'integer' }
const cancelColumn: NativeTableColumn = { key: 'cancel', label: '撤单', kind: 'integer' }
const duplicateOpenColumn: NativeTableColumn = { key: 'dup_open', label: '重复开仓', kind: 'integer' }
const duplicateCloseColumn: NativeTableColumn = { key: 'dup_close', label: '重复平仓', kind: 'integer' }
const duplicateCancelColumn: NativeTableColumn = { key: 'dup_cancel', label: '重复撤单', kind: 'integer' }
const columns: readonly NativeTableColumn[] = [
  accountColumn,
  orderColumn,
  cancelColumn,
  duplicateOpenColumn,
  duplicateCloseColumn,
  duplicateCancelColumn,
]

/** 行 → 该列展示文本（与模板逐字一致） */
function statsCellText(account: TdRiskStatsAccount, column: NativeTableColumn): string {
  switch (column.key) {
    case 'account':
      return tdAccounts.displayName(account.account_id)
    case 'order':
      return String(account.order_count)
    case 'cancel':
      return String(account.cancel_count)
    case 'dup_open':
      return String(account.duplicate_open_count)
    case 'dup_close':
      return String(account.duplicate_close_count)
    case 'dup_cancel':
      return String(account.duplicate_cancel_count)
    default:
      return ''
  }
}

const columnWidths = useNativeTableColumnWidths<NativeTableColumn, TdRiskStatsAccount>({
  pageId: 'risk:stats-accounts',
  columns,
  loadedRows: accountRows,
  cellText: statsCellText,
  headerFont: NATIVE_TABLE_HEADER_FONT,
  horizontalPadding: NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
})
</script>

<template>
  <RiskCard
    title="报撤单统计"
    hint="合规 5.2.2 / 5.2.3 · 按柜台报文数计（一个 leg 算一笔）"
    test-id="risk-stats"
  >
    <!-- 传输失败：独立提示条（旧值仍在时继续展示旧值；原始错误放 title 供排障，不静默空白） -->
    <div
      v-if="riskStore.error"
      class="risk-stats__degraded"
      role="status"
      :title="riskStore.error"
      data-test="risk-stats-error"
    >合规统计请求失败，正在自动重试</div>

    <!-- 降级：只显示文案，绝不显示 0（契约 rest §2.9.14 / webui-ws §5 第 13 条） -->
    <div
      v-if="!riskStore.available"
      class="risk-stats__degraded"
      role="status"
      data-test="risk-stats-degraded"
    >{{ riskStore.degradedText }}</div>

    <div
      v-else-if="!riskStore.hasData"
      class="risk-stats__empty"
      data-test="risk-stats-pending"
    >合规统计加载中…</div>

    <div
      v-else-if="riskStore.noOnlineAccounts"
      class="risk-stats__empty"
      data-test="risk-stats-no-account"
    >无在线交易账户（统计口径 = 当前交易日 + 在线账户）</div>

    <template v-else>
      <!-- S4：报单笔数与撤单笔数**两个独立数字**（留证物要分开截两张图） -->
      <div class="risk-stats__numbers">
        <div class="risk-stats__metric" data-test="risk-order-count-block">
          <span class="risk-stats__label">报单笔数</span>
          <b class="risk-stats__num" data-test="risk-order-count">{{ orderText }}</b>
          <span class="risk-stats__unit">笔</span>
        </div>
        <div class="risk-stats__metric" data-test="risk-cancel-count-block">
          <span class="risk-stats__label">撤单笔数</span>
          <b class="risk-stats__num" data-test="risk-cancel-count">{{ cancelText }}</b>
          <span class="risk-stats__unit">笔</span>
        </div>
      </div>

      <!-- 两个计数口径的标注（ADR 0070 决策 3）：报文数 vs 委托数必须写清楚，否则运维会
           以为其中一个数字错了。 -->
      <p class="risk-stats__caliber" data-test="risk-stats-caliber">
        口径：以上按<strong>柜台报文数</strong>（一个 leg 算一笔）计。
        与「交易数据」页的<strong>委托数</strong>（父单口径 {{ parentOrderText }} 笔）不同是正常的：
        一笔 AUTO 委托拆 3 笔报文时，委托数 +1、报文数 +3——两个口径分别服务「列表行数」与「报文举证」。
        计数随每笔报 / 撤单实时增长（≤1Hz 轮询），不是日终批量统计。
      </p>

      <!-- S5：重复报单三类**分别展示**（留证物要三张截图） -->
      <div class="risk-stats__dup" data-test="risk-dup-block">
        <span class="risk-stats__dup-title">重复报单（合规 5.2.3）：</span>
        <span class="risk-stats__dup-item">
          重复开仓单 <b data-test="risk-dup-open">{{ duplicateOpenText }}</b> 笔
        </span>
        <span class="risk-stats__dup-sep">·</span>
        <span class="risk-stats__dup-item">
          重复平仓单 <b data-test="risk-dup-close">{{ duplicateCloseText }}</b> 笔
        </span>
        <span class="risk-stats__dup-sep">·</span>
        <span class="risk-stats__dup-item">
          重复撤单 <b data-test="risk-dup-cancel">{{ duplicateCancelText }}</b> 笔
        </span>
      </div>
      <p class="risk-stats__hint">
        判定键 = 合约 + 买卖方向 + 委托数量 + 委托价格四元组全等；日累计、日切清零；
        同一父单拆出的 leg 之间不算重复。重复计数在风控开关关闭期间不新增（已累计值不归零）。
      </p>

      <div
        v-if="riskStore.awaitingAccountData"
        class="risk-stats__empty"
        data-test="risk-stats-awaiting"
      >在线账户尚未上报合规计数（不显示 0 冒充数据，等待状态帧后自动刷新）</div>

      <div v-if="accountRows.length > 0" class="ds-table-card">
      <table
        class="ds-table risk-stats__table"
        data-test="risk-stats-accounts"
      >
        <thead>
          <tr>
            <th :style="columnWidths.columnWidthStyle(accountColumn)">
              <TableTextCell
                :width="columnWidths.columnWidthOf(accountColumn)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ accountColumn.label }}</TableTextCell>
              <ColumnResizeHandle
                :label="accountColumn.label"
                :width="columnWidths.columnWidthOf(accountColumn)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                test-id="risk-stats-resize-account"
                @start="columnWidths.startResize($event, accountColumn)"
                @nudge="columnWidths.nudgeWidth($event, accountColumn)"
                @reset="columnWidths.resetColumnWidth(accountColumn)"
              />
            </th>
            <th class="risk-stats__col-num" :style="columnWidths.columnWidthStyle(orderColumn)">
              <TableTextCell
                :width="columnWidths.columnWidthOf(orderColumn)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ orderColumn.label }}</TableTextCell>
              <ColumnResizeHandle
                :label="orderColumn.label"
                :width="columnWidths.columnWidthOf(orderColumn)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                test-id="risk-stats-resize-order"
                @start="columnWidths.startResize($event, orderColumn)"
                @nudge="columnWidths.nudgeWidth($event, orderColumn)"
                @reset="columnWidths.resetColumnWidth(orderColumn)"
              />
            </th>
            <th class="risk-stats__col-num" :style="columnWidths.columnWidthStyle(cancelColumn)">
              <TableTextCell
                :width="columnWidths.columnWidthOf(cancelColumn)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ cancelColumn.label }}</TableTextCell>
              <ColumnResizeHandle
                :label="cancelColumn.label"
                :width="columnWidths.columnWidthOf(cancelColumn)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                test-id="risk-stats-resize-cancel"
                @start="columnWidths.startResize($event, cancelColumn)"
                @nudge="columnWidths.nudgeWidth($event, cancelColumn)"
                @reset="columnWidths.resetColumnWidth(cancelColumn)"
              />
            </th>
            <th class="risk-stats__col-num" :style="columnWidths.columnWidthStyle(duplicateOpenColumn)">
              <TableTextCell
                :width="columnWidths.columnWidthOf(duplicateOpenColumn)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ duplicateOpenColumn.label }}</TableTextCell>
              <ColumnResizeHandle
                :label="duplicateOpenColumn.label"
                :width="columnWidths.columnWidthOf(duplicateOpenColumn)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                test-id="risk-stats-resize-dup_open"
                @start="columnWidths.startResize($event, duplicateOpenColumn)"
                @nudge="columnWidths.nudgeWidth($event, duplicateOpenColumn)"
                @reset="columnWidths.resetColumnWidth(duplicateOpenColumn)"
              />
            </th>
            <th class="risk-stats__col-num" :style="columnWidths.columnWidthStyle(duplicateCloseColumn)">
              <TableTextCell
                :width="columnWidths.columnWidthOf(duplicateCloseColumn)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ duplicateCloseColumn.label }}</TableTextCell>
              <ColumnResizeHandle
                :label="duplicateCloseColumn.label"
                :width="columnWidths.columnWidthOf(duplicateCloseColumn)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                test-id="risk-stats-resize-dup_close"
                @start="columnWidths.startResize($event, duplicateCloseColumn)"
                @nudge="columnWidths.nudgeWidth($event, duplicateCloseColumn)"
                @reset="columnWidths.resetColumnWidth(duplicateCloseColumn)"
              />
            </th>
            <th class="risk-stats__col-num" :style="columnWidths.columnWidthStyle(duplicateCancelColumn)">
              <TableTextCell
                :width="columnWidths.columnWidthOf(duplicateCancelColumn)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ duplicateCancelColumn.label }}</TableTextCell>
              <ColumnResizeHandle
                :label="duplicateCancelColumn.label"
                :width="columnWidths.columnWidthOf(duplicateCancelColumn)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                test-id="risk-stats-resize-dup_cancel"
                @start="columnWidths.startResize($event, duplicateCancelColumn)"
                @nudge="columnWidths.nudgeWidth($event, duplicateCancelColumn)"
                @reset="columnWidths.resetColumnWidth(duplicateCancelColumn)"
              />
            </th>
          </tr>
        </thead>
        <tbody>
          <tr
            v-for="account in accountRows"
            :key="account.account_id"
            :data-test="`risk-account-row-${account.account_id}`"
          >
            <td
              :style="columnWidths.columnWidthStyle(accountColumn)"
              :title="columnWidths.cellTitle(tdAccounts.displayName(account.account_id), accountColumn)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(accountColumn)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ tdAccounts.displayName(account.account_id) }}</TableTextCell>
            </td>
            <td
              class="risk-stats__num-cell"
              :style="columnWidths.columnWidthStyle(orderColumn)"
              :title="columnWidths.cellTitle(String(account.order_count), orderColumn)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(orderColumn)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ account.order_count }}</TableTextCell>
            </td>
            <td
              class="risk-stats__num-cell"
              :style="columnWidths.columnWidthStyle(cancelColumn)"
              :title="columnWidths.cellTitle(String(account.cancel_count), cancelColumn)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(cancelColumn)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ account.cancel_count }}</TableTextCell>
            </td>
            <td
              class="risk-stats__num-cell"
              :style="columnWidths.columnWidthStyle(duplicateOpenColumn)"
              :title="columnWidths.cellTitle(String(account.duplicate_open_count), duplicateOpenColumn)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(duplicateOpenColumn)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ account.duplicate_open_count }}</TableTextCell>
            </td>
            <td
              class="risk-stats__num-cell"
              :style="columnWidths.columnWidthStyle(duplicateCloseColumn)"
              :title="columnWidths.cellTitle(String(account.duplicate_close_count), duplicateCloseColumn)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(duplicateCloseColumn)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ account.duplicate_close_count }}</TableTextCell>
            </td>
            <td
              class="risk-stats__num-cell"
              :style="columnWidths.columnWidthStyle(duplicateCancelColumn)"
              :title="columnWidths.cellTitle(String(account.duplicate_cancel_count), duplicateCancelColumn)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(duplicateCancelColumn)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ account.duplicate_cancel_count }}</TableTextCell>
            </td>
          </tr>
        </tbody>
      </table>
      </div>
    </template>
  </RiskCard>
</template>

<style scoped>
.risk-stats__numbers {
  display: flex;
  gap: var(--spacer-32);
  flex-wrap: wrap;
}

.risk-stats__metric {
  display: flex;
  align-items: baseline;
  gap: var(--spacer-8);
}

.risk-stats__label {
  font-size: var(--body-base-font-size);
  color: var(--text-secondary);
}

/* 两个数字是留证物主体：大字号 + tabular-nums，截图后一眼可读 */
.risk-stats__num {
  font-size: var(--heading-xl-font-size);
  line-height: var(--heading-xl-line-height);
  font-weight: var(--font-weight-strong);
  color: var(--text-default);
  font-variant-numeric: tabular-nums;
}

.risk-stats__unit {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

.risk-stats__caliber,
.risk-stats__hint {
  margin: 0;
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-tertiary);
}

.risk-stats__caliber strong {
  color: var(--text-secondary);
  font-weight: var(--font-weight-strong);
}

.risk-stats__dup {
  display: flex;
  align-items: baseline;
  flex-wrap: wrap;
  gap: var(--spacer-8);
  font-size: var(--body-base-font-size);
  color: var(--text-secondary);
}

.risk-stats__dup-title {
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
}

/* 三个重复计数是 S5 的留证物主体：数字加重、可分别截 */
.risk-stats__dup-item b {
  font-size: var(--heading-sm-font-size);
  color: var(--text-default);
  font-variant-numeric: tabular-nums;
}

.risk-stats__dup-sep {
  color: var(--text-tertiary);
}

.risk-stats__degraded {
  font-size: var(--body-sm-font-size);
  color: var(--status-warning-default);
}

.risk-stats__empty {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

.risk-stats__table {
  width: max-content;
  min-width: 0;
}

.risk-stats__table th {
  position: relative;
}

.risk-stats__col-num,
.risk-stats__num-cell {
  text-align: right;
  font-variant-numeric: tabular-nums;
}
</style>
