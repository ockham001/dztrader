<script setup lang="ts">
/**
 * 风控页 · 暂停交易 / 强制登出（合规 5.5.1 / #586 / #587 / ADR 0070 决策 7）。
 *
 * 留证物要求（`docs/compliance/tzqx-0004-acceptance.md` §3 S9）：**功能入口截图** +
 * **「成功通过其暂停交易」截图**（暂停后下一单被拒并显示原因）。因此本卡片必须写清两件事：
 * 1. **暂停只拦报单、不拦撤单**——应急时往往更需要撤单降敞口，一起拦掉会在最需要降风险的
 *    时刻堵死唯一手段；不写清楚，验收方会把「暂停了还能撤单」当成缺陷。
 * 2. 与「禁用账户」的区别：禁用拦的是**连接**（不接受新会话），暂停拦的是**报单**
 *    （会话保持在线，行情/回报/查询/撤单全部正常，盘中可改）。
 *
 * 强制登出复用既有 `TD_DISCONNECT` 链路（契约 rest §2.9.10）：任意非未登录状态可发
 * （含强制中断在途登录），生效信号是进度端点回退。
 *
 * 行为实现全部在 `stores/tdAccounts`（`setTradingPaused` / `logout`），本组件只做入口与
 * 结果提示；与「交易账户」页的按钮共用同一 store 动作，不会出现两套语义。
 */
import { computed } from 'vue'
import SyncSwitch from '@/components/shared/SyncSwitch.vue'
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
import { useAuthStore } from '@/stores/auth'
import { useToastStore } from '@/stores/toast'
import { useTdAccountsStore, tdStateText, type TdAccountRow } from '@/stores/tdAccounts'
import { canLogoutTd } from '@/composables/tdAccountSession'
import { toastTdLogoutResult, toastTradingPausedResult } from '@/composables/tdAccountActions'

const accounts = useTdAccountsStore()
const auth = useAuthStore()
const toast = useToastStore()

const canWrite = computed<boolean>(() => auth.isAdmin)
const rows = computed<TdAccountRow[]>(() => accounts.rows)

// ===== #1179 列宽（共享引擎本地模式：只接列宽，列顺序由声明决定） =====
const accountColumn: NativeTableColumn = { key: 'account', label: '账户', kind: 'text', minWidth: 160 }
const stateColumn: NativeTableColumn = { key: 'state', label: '会话状态', kind: 'text' }
const pauseColumn: NativeTableColumn = { key: 'pause', label: '暂停交易', kind: 'text', minWidth: 220 }
const logoutColumn: NativeTableColumn = { key: 'logout', label: '强制登出', kind: 'text', fixedWidth: 120 }
const columns: readonly NativeTableColumn[] = [accountColumn, stateColumn, pauseColumn, logoutColumn]

/** 账户格展示文本（名称 + 暂停徽章文案；与模板逐字一致） */
function accountText(row: TdAccountRow): string {
  return `${accounts.displayName(row.account_id)}${row.tradingPaused ? ' 已暂停' : ''}`
}

function stateText(row: TdAccountRow): string {
  return tdStateText(row.status?.state)
}

function pauseText(row: TdAccountRow): string {
  return row.tradingPaused ? '暂停中（新报单被拒）' : '正常（可报单）'
}

/** 行 → 该列展示文本（控件 / 固定宽列不参与文本测宽） */
function pauseCellText(row: TdAccountRow, column: NativeTableColumn): string {
  switch (column.key) {
    case 'account':
      return accountText(row)
    case 'state':
      return stateText(row)
    case 'pause':
      return pauseText(row)
    case 'logout':
      return '强制登出'
    default:
      return ''
  }
}

const columnWidths = useNativeTableColumnWidths<NativeTableColumn, TdAccountRow>({
  pageId: 'risk:pause',
  columns,
  loadedRows: rows,
  cellText: pauseCellText,
  headerFont: NATIVE_TABLE_HEADER_FONT,
  horizontalPadding: NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
})

function pausePending(row: TdAccountRow): boolean {
  return accounts.isOpPending(row.gateway, row.account_id, 'toggle_paused')
}

function pauseDisabledTitle(row: TdAccountRow): string {
  if (!canWrite.value) return '仅管理员可暂停 / 恢复交易'
  if (!row.gatewayRunning) return '交易接口未运行，无法写入配置'
  if (accounts.accountPending(row.account_id)) return '该账户有配置写入在进行，请稍后再试'
  if (row.tradingPaused) {
    return `恢复交易 ${accounts.displayName(row.account_id)}（当前新报单被本地拒绝）`
  }
  return `暂停交易 ${accounts.displayName(row.account_id)}（只拦新报单，撤单不受影响）`
}

function logoutDisabledTitle(row: TdAccountRow): string {
  if (!canWrite.value) return '仅管理员可登出交易账户'
  if (!row.gatewayRunning) return '交易接口未运行'
  if (!canLogoutTd(row)) return '当前未登录，无需登出'
  return `强制登出 ${accounts.displayName(row.account_id)}（连接中 / 登录中 / 重连中也可中断）`
}

async function togglePaused(row: TdAccountRow): Promise<void> {
  // 与交易账户页同一套守卫（#587 审查：同一 store 动作不能有两套可用性规则）：
  // 非 admin、网关未运行、该账户已有配置写在途 → 不发请求（服务端预检也会拒，这里只是界面收敛）。
  if (!canWrite.value || !row.gatewayRunning || accounts.accountPending(row.account_id)) return
  const wasPaused = row.tradingPaused
  const result = await accounts.setTradingPaused(row.account_id, !wasPaused)
  toastTradingPausedResult(toast, result)
}

async function forceLogout(row: TdAccountRow): Promise<void> {
  if (!canWrite.value) return
  const result = await accounts.logout(row.account_id)
  toastTdLogoutResult(toast, result)
}
</script>

<template>
  <RiskCard
    title="暂停交易 / 强制登出"
    hint="合规 5.5.1 · 只拦新报单，不拦撤单"
    test-id="risk-pause-panel"
  >
    <p class="risk-pause__explain" data-test="risk-pause-explain">
      暂停后该账户的<strong>新报单在本地被拒绝</strong>（拒单原因见「交易数据」页委托列表），
      会话保持在线；<strong>撤单不受影响</strong>——这是刻意设计：应急时更需要撤单来降低敞口。
      与「禁用账户」不同：禁用拦的是连接（不接受新会话），暂停只拦报单，盘中可改、立即生效。
      强制登出用于「直接断开该账户」这一第二种手段（任意非未登录状态可发，含中断在途登录）。
    </p>

    <div v-if="rows.length === 0" class="risk-pause__empty" data-test="risk-pause-no-account">
      无交易账户（先在「交易账户」页添加账户）
    </div>

    <div v-else class="ds-table-card">
    <table class="ds-table risk-pause__table" data-test="risk-pause-table">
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
              test-id="risk-pause-resize-account"
              @start="columnWidths.startResize($event, accountColumn)"
              @nudge="columnWidths.nudgeWidth($event, accountColumn)"
              @reset="columnWidths.resetColumnWidth(accountColumn)"
            />
          </th>
          <th :style="columnWidths.columnWidthStyle(stateColumn)">
            <TableTextCell
              :width="columnWidths.columnWidthOf(stateColumn)"
              :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
            >{{ stateColumn.label }}</TableTextCell>
            <ColumnResizeHandle
              :label="stateColumn.label"
              :width="columnWidths.columnWidthOf(stateColumn)"
              :min="COLUMN_WIDTH_OVERRIDE_MIN"
              :max="COLUMN_WIDTH_OVERRIDE_MAX"
              test-id="risk-pause-resize-state"
              @start="columnWidths.startResize($event, stateColumn)"
              @nudge="columnWidths.nudgeWidth($event, stateColumn)"
              @reset="columnWidths.resetColumnWidth(stateColumn)"
            />
          </th>
          <th :style="columnWidths.columnWidthStyle(pauseColumn)">
            <TableTextCell
              :width="columnWidths.columnWidthOf(pauseColumn)"
              :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
            >{{ pauseColumn.label }}</TableTextCell>
            <ColumnResizeHandle
              :label="pauseColumn.label"
              :width="columnWidths.columnWidthOf(pauseColumn)"
              :min="COLUMN_WIDTH_OVERRIDE_MIN"
              :max="COLUMN_WIDTH_OVERRIDE_MAX"
              test-id="risk-pause-resize-pause"
              @start="columnWidths.startResize($event, pauseColumn)"
              @nudge="columnWidths.nudgeWidth($event, pauseColumn)"
              @reset="columnWidths.resetColumnWidth(pauseColumn)"
            />
          </th>
          <th :style="columnWidths.columnWidthStyle(logoutColumn)">强制登出</th>
        </tr>
      </thead>
      <tbody>
        <tr
          v-for="row in rows"
          :key="row.account_id"
          :data-test="`risk-pause-row-${row.account_id}`"
        >
          <td
            :style="columnWidths.columnWidthStyle(accountColumn)"
            :title="columnWidths.cellTitle(accountText(row), accountColumn)"
          >
            <TableTextCell
              :width="columnWidths.columnWidthOf(accountColumn)"
              :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
            >
              <span class="risk-pause__name">{{ accounts.displayName(row.account_id) }}</span>
              <span
                v-if="row.tradingPaused"
                class="ds-tag ds-tag--warning risk-pause__paused-tag"
                data-test="risk-pause-badge"
              >已暂停</span>
            </TableTextCell>
          </td>
          <td
            :data-test="`risk-pause-state-${row.account_id}`"
            :style="columnWidths.columnWidthStyle(stateColumn)"
            :title="columnWidths.cellTitle(stateText(row), stateColumn)"
          >
            <TableTextCell
              :width="columnWidths.columnWidthOf(stateColumn)"
              :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
            >{{ stateText(row) }}</TableTextCell>
          </td>
          <td :style="columnWidths.columnWidthStyle(pauseColumn)">
            <div class="risk-pause__control">
              <SyncSwitch
                :label="`暂停交易 ${accounts.displayName(row.account_id)}`"
                :title="pauseDisabledTitle(row)"
                :model-value="row.tradingPaused"
                :pending="pausePending(row)"
                :disabled="!canWrite || !row.gatewayRunning
                  || accounts.accountPending(row.account_id)"
                :data-test="`risk-pause-toggle-${row.account_id}`"
                @change="togglePaused(row)"
              />
              <span class="risk-pause__text">
                {{ pauseText(row) }}
              </span>
            </div>
          </td>
          <td :style="columnWidths.columnWidthStyle(logoutColumn)">
            <button
              class="ds-btn ds-btn--danger-subtle ds-btn--sm"
              type="button"
              :disabled="!canWrite || !row.gatewayRunning || !canLogoutTd(row)
                || accounts.sessionPending(row.account_id, 'logout')"
              :title="logoutDisabledTitle(row)"
              :data-test="`risk-force-logout-${row.account_id}`"
              @click="forceLogout(row)"
            >
              <span
                v-if="accounts.sessionPending(row.account_id, 'logout')"
                class="ds-btn__spinner"
              ></span>
              强制登出
            </button>
          </td>
        </tr>
      </tbody>
    </table>
    </div>
  </RiskCard>
</template>

<style scoped>
.risk-pause__explain {
  margin: 0;
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-tertiary);
}

.risk-pause__explain strong {
  color: var(--text-secondary);
  font-weight: var(--font-weight-strong);
}

.risk-pause__empty {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

.risk-pause__table {
  width: max-content;
  min-width: 0;
}

.risk-pause__table th {
  position: relative;
}

.risk-pause__name {
  color: var(--text-default);
}

.risk-pause__paused-tag {
  margin-left: var(--spacer-8);
}

.risk-pause__control {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
}

.risk-pause__text {
  font-size: var(--body-sm-font-size);
  color: var(--text-secondary);
}
</style>
