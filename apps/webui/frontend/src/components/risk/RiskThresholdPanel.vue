<script setup lang="ts">
/**
 * 风控页 · 阈值设置与越限预警（合规 5.3.1 / #585 / #587 / 契约 td-config §2.2、契约 rest §2.9.14）。
 *
 * 留证物要求（`docs/compliance/tzqx-0004-acceptance.md` §3 S6）：
 * - **「设置」与「警示」是两个独立截图对象**：本组件把它们拆成两张卡片——
 *   ① 阈值设置（输入框有值即可单独截）；② 越限预警（当前值 / 阈值 / 已达阈值标记 + 说明）。
 * - 三个阈值指标：报单笔数、报撤单笔数（报单 + 撤单合并）、重复报单笔数（三类重复合计）。
 * - 判据「达到或**超过**」（`>=`）；同一次越限只弹一次（td 侧穿越判据），这条**必须写在 UI 上**
 *   否则验收方反复触发只看到一次弹窗会以为坏了。
 *
 * 阈值是**账户配置**（契约 td-config §2.2），走 `UpdateAccount` 字段级 merge；盘中可改、
 * Accepted 后立即对下一笔生效。**预警受账户级风控总开关控制**（关闭时只统计不弹窗），
 * 所以本卡片同时提供风控总开关，否则验收方设了阈值却永远等不到弹窗。
 *
 * 3 个输入框是「草稿」，只有点保存才写回；生效值以配置镜像（WS `td_rtn_config`）为准——
 * 监控卡片读的是镜像里的真实阈值，因此「配了没生效」在页面上能看出来。
 */
import { computed, reactive, ref, watch } from 'vue'
import Dropdown, { type DropdownItem } from '@/components/shared/Dropdown.vue'
import { useFieldId } from '@/composables/useFieldId'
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
import { useTdAccountsStore, type TdAccountRow } from '@/stores/tdAccounts'
import { useTdRiskStatsStore } from '@/stores/tdRiskStats'
import {
  RISK_METRICS,
  parseRiskThresholdInput,
  riskMetricReached,
  riskThresholdValue,
  type RiskMetric,
} from '@/composables/tdRiskView'
import { TD_UNAVAILABLE_TEXT } from '@/composables/tdOrderView'
import type { TdComplianceThresholds } from '@/types/api'

const accounts = useTdAccountsStore()
const riskStore = useTdRiskStatsStore()
const auth = useAuthStore()
const toast = useToastStore()
const fieldId = useFieldId()

/** 写操作仅 admin（契约 rest §2.9.7 预检 1 是权威边界；这里只是界面层收敛） */
const canWrite = computed<boolean>(() => auth.isAdmin)

const rows = computed<TdAccountRow[]>(() => accounts.rows)

const accountItems = computed<DropdownItem[]>(() => rows.value.map(row => ({
  value: row.account_id,
  label: accounts.displayName(row.account_id),
})))

const selectedId = ref<string>('')

// 默认选中第一个账户；账户集合变化（新增 / 删除）时收敛到合法值
watch(rows, (next) => {
  if (!next.some(row => row.account_id === selectedId.value)) {
    selectedId.value = next[0]?.account_id ?? ''
  }
}, { immediate: true })

const selectedRow = computed<TdAccountRow | null>(
  () => rows.value.find(row => row.account_id === selectedId.value) ?? null,
)

const selectedThresholds = computed<TdComplianceThresholds | null>(
  () => selectedRow.value?.config?.compliance_thresholds ?? null,
)

// 风控开关取既有派生值 `row.riskControlEnabled`（tdAccounts 从配置镜像算一次，交易账户页同源），
// 不在组件里另读 `config.risk_control_enabled`——同一字段两种读法迟早出现两页显示不一致。
const riskControlEnabled = computed<boolean>(() => selectedRow.value?.riskControlEnabled === true)

/** 阈值输入草稿（保存前的本地值；生效值看配置镜像） */
interface ThresholdDraft {
  order_count: string
  order_cancel_count: string
  duplicate_count: string
}

const drafts = reactive<ThresholdDraft>({
  order_count: '0',
  order_cancel_count: '0',
  duplicate_count: '0',
})

function appliedText(key: keyof TdComplianceThresholds): string {
  return String(selectedThresholds.value?.[key] ?? 0)
}

/**
 * 上次从配置镜像载入草稿时的值（区分「用户编辑过」与「配置帧刚更新」）。
 *
 * 不能直接用 `dirty` 判断能否回填：配置帧晚到时 `appliedText()` 已经变成新值，若拿
 * `drafts !== appliedText` 判断，会把这个差异误判成用户编辑，从而拒绝回填——输入框停在
 * 「0」并提示「有未保存的修改」，用户一保存就把已配阈值写回 0（#587 审查实测）。
 */
const loaded = reactive<ThresholdDraft>({
  order_count: '0',
  order_cancel_count: '0',
  duplicate_count: '0',
})

/** 用配置镜像刷新草稿（选中账户变化 / 收到新配置帧时） */
function loadDrafts(): void {
  drafts.order_count = appliedText('order_count')
  drafts.order_cancel_count = appliedText('order_cancel_count')
  drafts.duplicate_count = appliedText('duplicate_count')
  loaded.order_count = drafts.order_count
  loaded.order_cancel_count = drafts.order_cancel_count
  loaded.duplicate_count = drafts.duplicate_count
}

/** 把当前草稿记为「已载入基线」（保存成功后调用：此时草稿 = 刚提交的生效值） */
function markDraftsLoaded(): void {
  loaded.order_count = drafts.order_count
  loaded.order_cancel_count = drafts.order_cancel_count
  loaded.duplicate_count = drafts.duplicate_count
}

/** 草稿自上次载入后未被用户编辑（配置帧可以安全回填） */
function draftsPristine(): boolean {
  return drafts.order_count === loaded.order_count
    && drafts.order_cancel_count === loaded.order_cancel_count
    && drafts.duplicate_count === loaded.duplicate_count
}

/** 草稿与生效值不一致（= 有未保存修改） */
const dirty = computed<boolean>(() =>
  drafts.order_count !== appliedText('order_count')
  || drafts.order_cancel_count !== appliedText('order_cancel_count')
  || drafts.duplicate_count !== appliedText('duplicate_count'))

/**
 * 输入校验错误（null = 合法）：阈值必须是非负整数。
 * 契约 td-config §2.2：负值按校验失败拒绝、不静默归 0——前端在提交前拦住并给可读原因。
 */
const validationError = computed<string | null>(() => {
  for (const key of Object.keys(drafts) as Array<keyof ThresholdDraft>) {
    if (parseRiskThresholdInput(drafts[key]) === null) {
      return '阈值必须是非负整数（0 = 不检查）'
    }
  }
  return null
})

/** 保存中（配置写 pending，等待 WS `td_rtn_config` 清除） */
const savingThresholds = computed<boolean>(() => selectedRow.value !== null
  && accounts.isOpPending(selectedRow.value.gateway, selectedRow.value.account_id, 'save_risk'))

/** 风控开关切换中（与阈值保存共用 save_risk pending key） */
const switchingRiskControl = savingThresholds

// 选中账户变化 → 草稿换成该账户的生效值（不能把上一个账户的草稿带到下一个账户）
watch(selectedId, () => { loadDrafts() }, { immediate: true })

/**
 * 配置镜像变化（WS `td_rtn_config` 覆盖）→ 同步草稿。
 * **只在没有未保存修改时同步**：用户正在输入时被一次无关的配置回报覆盖掉草稿，等于吞掉输入；
 * 有 dirty 时保留草稿，由「生效值」列展示事实，用户可自行决定是否继续编辑。
 */
watch(selectedThresholds, () => {
  if (draftsPristine() && !savingThresholds.value) loadDrafts()
}, { deep: true })

function handleSaveResult(
  result: Awaited<ReturnType<typeof accounts.saveRiskConfig>>,
): void {
  if (!result.ok && (result.kind === 'conflict' || result.kind === 'failed')) {
    toast.error(result.message)
  } else if (!result.ok && result.kind === 'timeout') {
    toast.warning('风控配置请求已下发，但交易接口未在预期时间内回报配置')
  }
  // 成功不弹 toast（ADR 0080 决策 4：纯「请求已发出」不构成系统状态）。
  // 生效信号由配置镜像（WS `td_rtn_config`）回推——「生效值」列就地变化，无需瞬时回执。
}

async function saveThresholds(): Promise<void> {
  const row = selectedRow.value
  if (row === null || !canWrite.value || validationError.value !== null) return
  const orderCount = parseRiskThresholdInput(drafts.order_count)
  const orderCancelCount = parseRiskThresholdInput(drafts.order_cancel_count)
  const duplicateCount = parseRiskThresholdInput(drafts.duplicate_count)
  // validationError 已排除 null；这里再收窄一次，避免把 null 写进协议
  if (orderCount === null || orderCancelCount === null || duplicateCount === null) return
  const result = await accounts.saveRiskConfig(row.account_id, {
    compliance_thresholds: {
      order_count: orderCount,
      order_cancel_count: orderCancelCount,
      duplicate_count: duplicateCount,
    },
  })
  if (result.ok) {
    // 草稿就是刚提交的值：推进基线，配置回报到达时才算「未被用户编辑」，
    // 否则后续外部改配置不再回填、且 dirty 会误报「有未保存的修改」。
    markDraftsLoaded()
  }
  handleSaveResult(result)
}

async function toggleRiskControl(next: boolean): Promise<void> {
  const row = selectedRow.value
  if (row === null || !canWrite.value) return
  const result = await accounts.saveRiskConfig(row.account_id, { risk_control_enabled: next })
  handleSaveResult(result)
}

// === 越限预警（S6「警示」截图对象） ===

/** 选中账户的合规计数；null = 该账户没有上报（无数据，不是 0） */
const accountCounters = computed(() => riskStore.countersOf(selectedId.value))

/** 每个阈值指标的当前值：null = 没数据（显示占位，不伪造 0） */
function currentValue(metric: RiskMetric): number | null {
  // 降级时 store 保留旧值（不伪造 0），但**旧值不是当前值**：统计卡此时已换成降级提示，
  // 预警卡不能拿旧值点亮「已达阈值」——否则一次通信故障会变成一张假的越限证据。
  if (!riskStore.countersReady) return null
  const counters = accountCounters.value
  if (counters === null) return null
  return metric.count(counters)
}

function currentText(metric: RiskMetric): string {
  const value = currentValue(metric)
  return value === null ? TD_UNAVAILABLE_TEXT : String(value)
}

function thresholdText(metric: RiskMetric): string {
  const value = riskThresholdValue(selectedThresholds.value, metric)
  return value === 0 ? '未设置（不检查）' : String(value)
}

function reached(metric: RiskMetric): boolean {
  if (!riskStore.countersReady) return false
  return riskMetricReached(accountCounters.value, selectedThresholds.value, metric)
}

/** 未上报数据的账户（有在线账户但没收到该账户的计数）——监控区显示占位说明 */
const accountAwaitingData = computed<boolean>(() => {
  if (!riskStore.hasData || riskStore.noOnlineAccounts) return false
  return accountCounters.value === null
})

const monitorHint = computed<string>(() => {
  if (!riskStore.available) return riskStore.degradedText
  // 「还没拉到基线」与「确实没有在线账户」是两件事：前者不能显示成后者（#587 审查）
  if (!riskStore.hasData) return '合规统计加载中…'
  if (riskStore.noOnlineAccounts) return '无在线交易账户，暂无当前值'
  if (accountAwaitingData.value) return '该账户尚未上报合规计数（不显示 0 冒充数据）'
  return `当前交易日 ${riskStore.tradingDay ?? TD_UNAVAILABLE_TEXT} · 按柜台报文数计`
})

// ===== #1179 列宽（共享引擎本地模式：两张表各自一个 pageId，互不串台） =====
// ① 阈值设置表
const inputMetricColumn: NativeTableColumn = { key: 'metric', label: '指标', kind: 'text' }
const inputThresholdColumn: NativeTableColumn = {
  key: 'threshold',
  label: '阈值（笔，日累计）',
  kind: 'integer',
  minWidth: 180,
}
const inputAppliedColumn: NativeTableColumn = { key: 'applied', label: '生效值', kind: 'integer' }
const inputColumns: readonly NativeTableColumn[] = [
  inputMetricColumn,
  inputThresholdColumn,
  inputAppliedColumn,
]

/** 阈值设置行 → 该列展示文本（阈值列是输入控件，不参与文本测宽） */
function thresholdInputCellText(metric: RiskMetric, column: NativeTableColumn): string {
  switch (column.key) {
    case 'metric':
      return metric.label
    case 'applied':
      return appliedText(metric.thresholdKey)
    default:
      return ''
  }
}

const inputWidths = useNativeTableColumnWidths<NativeTableColumn, RiskMetric>({
  pageId: 'risk:threshold-inputs',
  columns: inputColumns,
  loadedRows: RISK_METRICS,
  cellText: thresholdInputCellText,
  headerFont: NATIVE_TABLE_HEADER_FONT,
  horizontalPadding: NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
})

// ② 越限预警表
const alertMetricColumn: NativeTableColumn = { key: 'metric', label: '指标', kind: 'text' }
const alertCurrentColumn: NativeTableColumn = { key: 'current', label: '当前值', kind: 'integer' }
const alertThresholdColumn: NativeTableColumn = { key: 'threshold', label: '阈值', kind: 'text' }
// 状态列渲染「已达阈值」`.ds-tag` 标签（4 个汉字 + 22px 标签装饰 ≈ 70px）：显式 minWidth
// 是唯一列最小宽来源（列类型不参与宽度），保证标签不被裁剪。
const alertStateColumn: NativeTableColumn = { key: 'state', label: '状态', kind: 'text', minWidth: 80 }
const alertColumns: readonly NativeTableColumn[] = [
  alertMetricColumn,
  alertCurrentColumn,
  alertThresholdColumn,
  alertStateColumn,
]

/** 状态列展示文本（与模板逐字一致：已达阈值 tag / 未达阈值 note） */
function alertStateText(metric: RiskMetric): string {
  return reached(metric) ? '已达阈值' : '未达阈值'
}

/** 越限预警行 → 该列展示文本 */
function thresholdAlertCellText(metric: RiskMetric, column: NativeTableColumn): string {
  switch (column.key) {
    case 'metric':
      return metric.label
    case 'current':
      return currentText(metric)
    case 'threshold':
      return thresholdText(metric)
    case 'state':
      return alertStateText(metric)
    default:
      return ''
  }
}

const alertWidths = useNativeTableColumnWidths<NativeTableColumn, RiskMetric>({
  pageId: 'risk:threshold-alerts',
  columns: alertColumns,
  loadedRows: RISK_METRICS,
  cellText: thresholdAlertCellText,
  headerFont: NATIVE_TABLE_HEADER_FONT,
  horizontalPadding: NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
})
</script>

<template>
  <div class="risk-threshold">
    <div v-if="rows.length === 0" class="risk-threshold__empty" data-test="risk-threshold-no-account">
      无交易账户（先在「交易账户」页添加账户）
    </div>

    <template v-else>
      <!-- ===== ① 阈值设置（S6 测试点 1/3/5 的截图对象） ===== -->
      <RiskCard
        title="阈值设置"
        hint="合规 5.3.1 · 达到或超过即预警（不拒单）· 0 = 不检查"
        test-id="risk-threshold-config"
      >
        <div class="risk-threshold__toolbar">
          <div class="risk-threshold__field">
            <label class="risk-threshold__field-label" :for="fieldId('account')">账户</label>
            <Dropdown
              :id="fieldId('account')"
              data-test="risk-threshold-account"
              :items="accountItems"
              :model-value="selectedId"
              placeholder="请选择账户"
              @update:model-value="value => { selectedId = String(value) }"
            />
          </div>
          <div class="risk-threshold__switch">
            <span class="risk-threshold__field-label">风控开关</span>
            <SyncSwitch
              data-test="risk-risk-control-switch"
              label="风控开关（拦截规则与阈值预警的总闸）"
              :model-value="riskControlEnabled"
              :pending="switchingRiskControl"
              :disabled="!canWrite"
              :title="!canWrite ? '仅管理员可修改风控开关' : ''"
              @change="toggleRiskControl"
            />
            <span class="risk-threshold__switch-text">
              {{ riskControlEnabled ? '已启用（拦截 + 预警生效）' : '已关闭（不拦截、不预警；统计仍在跑）' }}
            </span>
          </div>
        </div>

        <div class="ds-table-card">
        <table class="ds-table risk-threshold__table" data-test="risk-threshold-inputs">
          <thead>
            <tr>
              <th :style="inputWidths.columnWidthStyle(inputMetricColumn)">
                <TableTextCell
                  :width="inputWidths.columnWidthOf(inputMetricColumn)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ inputMetricColumn.label }}</TableTextCell>
                <ColumnResizeHandle
                  :label="inputMetricColumn.label"
                  :width="inputWidths.columnWidthOf(inputMetricColumn)"
                  :min="COLUMN_WIDTH_OVERRIDE_MIN"
                  :max="COLUMN_WIDTH_OVERRIDE_MAX"
                  test-id="risk-threshold-input-resize-metric"
                  @start="inputWidths.startResize($event, inputMetricColumn)"
                  @nudge="inputWidths.nudgeWidth($event, inputMetricColumn)"
                  @reset="inputWidths.resetColumnWidth(inputMetricColumn)"
                />
              </th>
              <th :style="inputWidths.columnWidthStyle(inputThresholdColumn)">
                <TableTextCell
                  :width="inputWidths.columnWidthOf(inputThresholdColumn)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ inputThresholdColumn.label }}</TableTextCell>
                <ColumnResizeHandle
                  :label="inputThresholdColumn.label"
                  :width="inputWidths.columnWidthOf(inputThresholdColumn)"
                  :min="COLUMN_WIDTH_OVERRIDE_MIN"
                  :max="COLUMN_WIDTH_OVERRIDE_MAX"
                  test-id="risk-threshold-input-resize-threshold"
                  @start="inputWidths.startResize($event, inputThresholdColumn)"
                  @nudge="inputWidths.nudgeWidth($event, inputThresholdColumn)"
                  @reset="inputWidths.resetColumnWidth(inputThresholdColumn)"
                />
              </th>
              <th :style="inputWidths.columnWidthStyle(inputAppliedColumn)">
                <TableTextCell
                  :width="inputWidths.columnWidthOf(inputAppliedColumn)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ inputAppliedColumn.label }}</TableTextCell>
                <ColumnResizeHandle
                  :label="inputAppliedColumn.label"
                  :width="inputWidths.columnWidthOf(inputAppliedColumn)"
                  :min="COLUMN_WIDTH_OVERRIDE_MIN"
                  :max="COLUMN_WIDTH_OVERRIDE_MAX"
                  test-id="risk-threshold-input-resize-applied"
                  @start="inputWidths.startResize($event, inputAppliedColumn)"
                  @nudge="inputWidths.nudgeWidth($event, inputAppliedColumn)"
                  @reset="inputWidths.resetColumnWidth(inputAppliedColumn)"
                />
              </th>
            </tr>
          </thead>
          <tbody>
            <tr
              v-for="metric in RISK_METRICS"
              :key="metric.key"
              :data-test="`risk-threshold-row-${metric.key}`"
            >
              <td
                :style="inputWidths.columnWidthStyle(inputMetricColumn)"
                :title="inputWidths.cellTitle(metric.label, inputMetricColumn)"
              >
                <TableTextCell
                  :width="inputWidths.columnWidthOf(inputMetricColumn)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ metric.label }}</TableTextCell>
              </td>
              <td :style="inputWidths.columnWidthStyle(inputThresholdColumn)">
                <div class="ds-input risk-threshold__input">
                  <input
                    v-model="drafts[metric.thresholdKey]"
                    type="text"
                    inputmode="numeric"
                    pattern="[0-9]*"
                    :disabled="!canWrite || savingThresholds"
                    :aria-label="`${metric.label}阈值`"
                    :data-test="`risk-threshold-input-${metric.key}`"
                  >
                </div>
              </td>
              <td
                class="risk-threshold__applied"
                :data-test="`risk-threshold-applied-${metric.key}`"
                :style="inputWidths.columnWidthStyle(inputAppliedColumn)"
                :title="inputWidths.cellTitle(appliedText(metric.thresholdKey), inputAppliedColumn)"
              >
                <TableTextCell
                  :width="inputWidths.columnWidthOf(inputAppliedColumn)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ appliedText(metric.thresholdKey) }}</TableTextCell>
              </td>
            </tr>
          </tbody>
        </table>
        </div>

        <div class="risk-threshold__actions">
          <button
            class="ds-btn ds-btn--primary ds-btn--sm"
            type="button"
            :disabled="!canWrite || savingThresholds || validationError !== null || !dirty"
            :title="!canWrite
              ? '仅管理员可修改风控配置'
              : (validationError ?? '保存三个阈值并立即生效')"
            data-test="risk-threshold-save"
            @click="saveThresholds"
          >
            <span v-if="savingThresholds" class="ds-btn__spinner"></span>
            保存阈值
          </button>
          <span v-if="validationError" class="risk-threshold__error" role="alert">
            {{ validationError }}
          </span>
          <span v-else-if="dirty" class="risk-threshold__dirty">有未保存的修改</span>
          <span v-else class="risk-threshold__note">
            「生效值」来自交易接口回报的配置；保存后立即对下一笔生效。
          </span>
        </div>
      </RiskCard>

      <!-- ===== ② 越限预警（S6 测试点 2/4/6 的「警示」截图对象） ===== -->
      <RiskCard
        title="越限预警"
        :hint="monitorHint"
        test-id="risk-alert-panel"
      >
        <p v-if="selectedRow" class="risk-threshold__account" data-test="risk-alert-account">
          当前账户：{{ accounts.displayName(selectedRow.account_id) }}（{{ selectedRow.account_id }}）
        </p>
        <div class="ds-table-card">
        <table class="ds-table risk-threshold__table" data-test="risk-alert-table">
          <thead>
            <tr>
              <th :style="alertWidths.columnWidthStyle(alertMetricColumn)">
                <TableTextCell
                  :width="alertWidths.columnWidthOf(alertMetricColumn)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ alertMetricColumn.label }}</TableTextCell>
                <ColumnResizeHandle
                  :label="alertMetricColumn.label"
                  :width="alertWidths.columnWidthOf(alertMetricColumn)"
                  :min="COLUMN_WIDTH_OVERRIDE_MIN"
                  :max="COLUMN_WIDTH_OVERRIDE_MAX"
                  test-id="risk-alert-resize-metric"
                  @start="alertWidths.startResize($event, alertMetricColumn)"
                  @nudge="alertWidths.nudgeWidth($event, alertMetricColumn)"
                  @reset="alertWidths.resetColumnWidth(alertMetricColumn)"
                />
              </th>
              <th class="risk-threshold__col-num" :style="alertWidths.columnWidthStyle(alertCurrentColumn)">
                <TableTextCell
                  :width="alertWidths.columnWidthOf(alertCurrentColumn)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ alertCurrentColumn.label }}</TableTextCell>
                <ColumnResizeHandle
                  :label="alertCurrentColumn.label"
                  :width="alertWidths.columnWidthOf(alertCurrentColumn)"
                  :min="COLUMN_WIDTH_OVERRIDE_MIN"
                  :max="COLUMN_WIDTH_OVERRIDE_MAX"
                  test-id="risk-alert-resize-current"
                  @start="alertWidths.startResize($event, alertCurrentColumn)"
                  @nudge="alertWidths.nudgeWidth($event, alertCurrentColumn)"
                  @reset="alertWidths.resetColumnWidth(alertCurrentColumn)"
                />
              </th>
              <th class="risk-threshold__col-num" :style="alertWidths.columnWidthStyle(alertThresholdColumn)">
                <TableTextCell
                  :width="alertWidths.columnWidthOf(alertThresholdColumn)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ alertThresholdColumn.label }}</TableTextCell>
                <ColumnResizeHandle
                  :label="alertThresholdColumn.label"
                  :width="alertWidths.columnWidthOf(alertThresholdColumn)"
                  :min="COLUMN_WIDTH_OVERRIDE_MIN"
                  :max="COLUMN_WIDTH_OVERRIDE_MAX"
                  test-id="risk-alert-resize-threshold"
                  @start="alertWidths.startResize($event, alertThresholdColumn)"
                  @nudge="alertWidths.nudgeWidth($event, alertThresholdColumn)"
                  @reset="alertWidths.resetColumnWidth(alertThresholdColumn)"
                />
              </th>
              <th :style="alertWidths.columnWidthStyle(alertStateColumn)">
                <TableTextCell
                  :width="alertWidths.columnWidthOf(alertStateColumn)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ alertStateColumn.label }}</TableTextCell>
                <ColumnResizeHandle
                  :label="alertStateColumn.label"
                  :width="alertWidths.columnWidthOf(alertStateColumn)"
                  :min="COLUMN_WIDTH_OVERRIDE_MIN"
                  :max="COLUMN_WIDTH_OVERRIDE_MAX"
                  test-id="risk-alert-resize-state"
                  @start="alertWidths.startResize($event, alertStateColumn)"
                  @nudge="alertWidths.nudgeWidth($event, alertStateColumn)"
                  @reset="alertWidths.resetColumnWidth(alertStateColumn)"
                />
              </th>
            </tr>
          </thead>
          <tbody>
            <tr
              v-for="metric in RISK_METRICS"
              :key="metric.key"
              :data-test="`risk-alert-row-${metric.key}`"
            >
              <td
                :style="alertWidths.columnWidthStyle(alertMetricColumn)"
                :title="alertWidths.cellTitle(metric.label, alertMetricColumn)"
              >
                <TableTextCell
                  :width="alertWidths.columnWidthOf(alertMetricColumn)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ metric.label }}</TableTextCell>
              </td>
              <td
                class="risk-threshold__num"
                :data-test="`risk-current-${metric.key}`"
                :style="alertWidths.columnWidthStyle(alertCurrentColumn)"
                :title="alertWidths.cellTitle(currentText(metric), alertCurrentColumn)"
              >
                <TableTextCell
                  :width="alertWidths.columnWidthOf(alertCurrentColumn)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ currentText(metric) }}</TableTextCell>
              </td>
              <td
                class="risk-threshold__num"
                :data-test="`risk-threshold-value-${metric.key}`"
                :style="alertWidths.columnWidthStyle(alertThresholdColumn)"
                :title="alertWidths.cellTitle(thresholdText(metric), alertThresholdColumn)"
              >
                <TableTextCell
                  :width="alertWidths.columnWidthOf(alertThresholdColumn)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ thresholdText(metric) }}</TableTextCell>
              </td>
              <td
                :style="alertWidths.columnWidthStyle(alertStateColumn)"
                :title="alertWidths.cellTitle(alertStateText(metric), alertStateColumn)"
              >
                <TableTextCell
                  :width="alertWidths.columnWidthOf(alertStateColumn)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >
                  <span
                    v-if="reached(metric)"
                    class="ds-tag ds-tag--danger"
                    :data-test="`risk-reached-${metric.key}`"
                  >已达阈值</span>
                  <span v-else class="risk-threshold__note">未达阈值</span>
                </TableTextCell>
              </td>
            </tr>
          </tbody>
        </table>
        </div>

        <!-- 触发次数与警示形态必须写在 UI 上（验收方会反复触发却只看到一次弹窗） -->
        <p class="risk-threshold__explain" data-test="risk-alert-explain">
          达到或<strong>超过</strong>阈值时，右下角弹出<strong>常驻预警</strong>（不自动消失，可手动关闭）。
          触发判据是「上一笔 &lt; 阈值 ≤ 这一笔」的穿越点：<strong>同一次越限只弹一次</strong>，
          继续增长不再重复弹窗——这是刻意设计，不是故障；阈值调低或风控开关打开时若当前值已越限，
          会立即弹一次。预警<strong>只提示、不拒单</strong>，报单照常发送；关掉风控开关后
          <strong>本地拦截规则也不再生效</strong>（同一个 bool 管「拦截 + 预警」），而报撤单统计
          不受开关影响、始终在跑。
        </p>
      </RiskCard>
    </template>
  </div>
</template>

<style scoped>
.risk-threshold {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-16);
  min-width: 0;
}

.risk-threshold__empty {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

.risk-threshold__toolbar {
  display: flex;
  align-items: flex-end;
  gap: var(--spacer-32);
  flex-wrap: wrap;
}

.risk-threshold__field {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  min-width: 240px;
}

.risk-threshold__switch {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
}

.risk-threshold__field-label {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

.risk-threshold__switch-text {
  font-size: var(--body-sm-font-size);
  color: var(--text-secondary);
}

.risk-threshold__table {
  width: max-content;
  min-width: 0;
}

.risk-threshold__table th {
  position: relative;
}

.risk-threshold__input {
  max-width: 140px;
}

.risk-threshold__applied,
.risk-threshold__num,
.risk-threshold__col-num {
  text-align: right;
  font-variant-numeric: tabular-nums;
}

.risk-threshold__actions {
  display: flex;
  align-items: center;
  gap: var(--spacer-12);
  flex-wrap: wrap;
}

.risk-threshold__note {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

.risk-threshold__dirty {
  font-size: var(--body-sm-font-size);
  color: var(--status-warning-default);
}

.risk-threshold__error {
  font-size: var(--body-sm-font-size);
  color: var(--status-error-default);
}

.risk-threshold__explain {
  margin: 0;
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-tertiary);
}

.risk-threshold__explain strong {
  color: var(--text-secondary);
  font-weight: var(--font-weight-strong);
}
</style>
