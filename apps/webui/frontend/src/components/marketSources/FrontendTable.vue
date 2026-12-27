<script setup lang="ts">
import { ref, computed } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import Modal from '@/components/shared/Modal.vue'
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
import { isStateIdle } from '@/composables/useProcessState'
import { useFieldId } from '@/composables/useFieldId'
import { useMarketSourcesStore } from '@/stores/marketSources'
import type { MarketSourceView } from '@/stores/marketSources'
import type { BrokerEntry, BrokerFrontend } from '@/types/api'

// FrontendTable — 单个经纪商的前置地址表格 + 添加/删除前置 Modal
// 直接调 store (与现状 CtpCard 一致), props 传 source + broker
const props = defineProps<{
  source: MarketSourceView
  broker: BrokerEntry
}>()

// label↔input 配对（#233）：id 前缀按组件实例区分（每个经纪商一份本组件）
const fieldId = useFieldId()

const store = useMarketSourcesStore()
const src = computed(() => props.source)

// ===== #1179 列宽（共享引擎本地模式：只接列宽，列顺序由声明决定） =====
const enabledColumn: NativeTableColumn = { key: 'enabled', label: '启用', kind: 'text', fixedWidth: 60 }
const addressColumn: NativeTableColumn = { key: 'address', label: '地址', kind: 'code', minWidth: 260 }
const labelColumn: NativeTableColumn = { key: 'label', label: '标签', kind: 'code' }
const actionsColumn: NativeTableColumn = { key: 'actions', label: '操作', kind: 'text', fixedWidth: 90 }
const columns: readonly NativeTableColumn[] = [enabledColumn, addressColumn, labelColumn, actionsColumn]

const loadedRows = computed<BrokerFrontend[]>(() => props.broker.frontends)

/**
 * 行 → 该列展示文本（与模板逐字一致）：地址列按 input 值测宽（带输入控件、声明 minWidth 260
 * 不被压扁）；标签列按展示文本测宽；固定宽列（启用 / 操作）不参与文本测宽。
 */
function frontendCellText(fe: BrokerFrontend, column: NativeTableColumn): string {
  switch (column.key) {
    case 'address':
      return fe.address
    case 'label':
      return fe.label || '—'
    default:
      return ''
  }
}

const columnWidths = useNativeTableColumnWidths<NativeTableColumn, BrokerFrontend>({
  pageId: 'market-sources:frontends',
  columns,
  loadedRows,
  cellText: frontendCellText,
  headerFont: NATIVE_TABLE_HEADER_FONT,
  horizontalPadding: NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
})

// ===== Add frontend modal (F-C10: address + label) =====
const frontendModalOpen = ref(false)
const frontendModalSourceId = ref<number | null>(null)
const frontendModalBrokerName = ref('')
const newFrontendAddress = ref('')
const newFrontendLabel = ref('')
const frontendSubmitting = ref(false)

function openFrontendModal(sourceId: number, brokerName: string): void {
  frontendModalSourceId.value = sourceId
  frontendModalBrokerName.value = brokerName
  newFrontendAddress.value = ''
  newFrontendLabel.value = ''
  frontendModalOpen.value = true
}

function closeFrontendModal(): void {
  frontendModalOpen.value = false
  frontendModalSourceId.value = null
  frontendModalBrokerName.value = ''
  newFrontendAddress.value = ''
  newFrontendLabel.value = ''
  frontendSubmitting.value = false
}

/// F-C10: try/catch 包裹, 失败时保持 Modal 打开
async function confirmAddFrontend(): Promise<void> {
  if (!frontendModalSourceId.value || !frontendModalBrokerName.value || !newFrontendAddress.value.trim()) return
  frontendSubmitting.value = true
  try {
    await store.addFrontend(
      frontendModalSourceId.value,
      frontendModalBrokerName.value,
      newFrontendAddress.value.trim(),
      newFrontendLabel.value.trim(),
    )
    closeFrontendModal()
  } catch {
    frontendSubmitting.value = false
  }
}

// ===== Delete frontend confirmation modal (F-C2: 二次确认) =====
const frontendDeleteModalOpen = ref(false)
const frontendDeleteSourceId = ref<number | null>(null)
const frontendDeleteBrokerName = ref('')
const frontendDeleteAddress = ref('')
const frontendDeleteSubmitting = ref(false)

function openFrontendDeleteModal(sourceId: number, brokerName: string, address: string): void {
  frontendDeleteSourceId.value = sourceId
  frontendDeleteBrokerName.value = brokerName
  frontendDeleteAddress.value = address
  frontendDeleteModalOpen.value = true
}

function closeFrontendDeleteModal(): void {
  frontendDeleteModalOpen.value = false
  frontendDeleteSourceId.value = null
  frontendDeleteBrokerName.value = ''
  frontendDeleteAddress.value = ''
  frontendDeleteSubmitting.value = false
}

async function confirmDeleteFrontend(): Promise<void> {
  if (!frontendDeleteSourceId.value || !frontendDeleteBrokerName.value || !frontendDeleteAddress.value) return
  if (frontendDeleteSubmitting.value) return  // 防重入
  frontendDeleteSubmitting.value = true
  try {
    await store.removeFrontend(frontendDeleteSourceId.value, frontendDeleteBrokerName.value, frontendDeleteAddress.value)
    closeFrontendDeleteModal()
  } catch {
    // 错误已由 store 设置; 保持 Modal 打开让用户看到 toast 并可重试
    frontendDeleteSubmitting.value = false
  }
}

// ===== Frontend address blur handler (F-C2: 失焦且值改变才下发) =====
function onFrontendAddressBlur(
  sourceId: number,
  brokerName: string,
  oldAddress: string,
  event: Event
): void {
  const newAddress = (event.target as HTMLInputElement).value
  if (newAddress === oldAddress) return  // 值未改变不下发
  void store.editFrontend(sourceId, brokerName, oldAddress, newAddress)
}
</script>

<template>
  <div class="card-subsection">
    <div class="card-subsection__row">
      <span class="card-subsection__title">前置地址</span>
      <!-- F-C4: 添加前置受状态保护 (前置列表增删改切换属连接参数变更) -->
      <button
        class="ds-btn ds-btn--tertiary ds-btn--sm"
        type="button"
        :disabled="!isStateIdle(src.process_state, src.loginState) || src.frontendAddPending"
        @click="openFrontendModal(src.id, broker.name)"
      >
        {{ src.frontendAddPending ? '添加中…' : '添加前置' }}
      </button>
    </div>
    <div class="ds-table-card front-table-wrap">
      <table class="ds-table front-table">
        <thead>
          <tr>
            <th class="front-table__col-enable" :style="columnWidths.columnWidthStyle(enabledColumn)">启用</th>
            <th :style="columnWidths.columnWidthStyle(addressColumn)">
              <TableTextCell
                :width="columnWidths.columnWidthOf(addressColumn)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ addressColumn.label }}</TableTextCell>
              <ColumnResizeHandle
                :label="addressColumn.label"
                :width="columnWidths.columnWidthOf(addressColumn)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                test-id="front-table-resize-address"
                @start="columnWidths.startResize($event, addressColumn)"
                @nudge="columnWidths.nudgeWidth($event, addressColumn)"
                @reset="columnWidths.resetColumnWidth(addressColumn)"
              />
            </th>
            <th class="front-table__col-label" :style="columnWidths.columnWidthStyle(labelColumn)">
              <TableTextCell
                :width="columnWidths.columnWidthOf(labelColumn)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ labelColumn.label }}</TableTextCell>
              <ColumnResizeHandle
                :label="labelColumn.label"
                :width="columnWidths.columnWidthOf(labelColumn)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                test-id="front-table-resize-label"
                @start="columnWidths.startResize($event, labelColumn)"
                @nudge="columnWidths.nudgeWidth($event, labelColumn)"
                @reset="columnWidths.resetColumnWidth(labelColumn)"
              />
            </th>
            <th class="front-table__col-actions" :style="columnWidths.columnWidthStyle(actionsColumn)">操作</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="fe in broker.frontends" :key="fe.address">
            <!-- enabled 为 checkbox 语义, 多个前置可同时启用, CTP 自动故障切换 -->
            <td :style="columnWidths.columnWidthStyle(enabledColumn)">
              <label class="ds-check front-table__check" :title="!isStateIdle(src.process_state, src.loginState) ? '需在未登录状态下操作' : ''">
                <input
                  type="checkbox"
                  :checked="fe.enabled"
                  :disabled="!isStateIdle(src.process_state, src.loginState) || src.frontendTogglePending"
                  :aria-label="`启用前置 ${fe.address}`"
                  @change="store.setFrontendEnabled(src.id, broker.name, fe.address, ($event.target as HTMLInputElement).checked)"
                >
                <span class="ds-check__box"></span>
              </label>
            </td>
            <!-- F-C2: 地址可编辑, 失焦且值改变才下发 -->
            <td :style="columnWidths.columnWidthStyle(addressColumn)">
              <input
                class="fe-address-input"
                type="text"
                :value="fe.address"
                :disabled="!isStateIdle(src.process_state, src.loginState) || src.frontendEditPending"
                :title="!isStateIdle(src.process_state, src.loginState) ? '需在未登录状态下操作' : ''"
                :aria-label="`前置地址 ${fe.address}`"
                @blur="onFrontendAddressBlur(src.id, broker.name, fe.address, $event)"
              >
            </td>
            <td
              :style="columnWidths.columnWidthStyle(labelColumn)"
              :title="columnWidths.cellTitle(fe.label || '—', labelColumn)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(labelColumn)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              ><code class="mono front-table__label">{{ fe.label || '—' }}</code></TableTextCell>
            </td>
            <td class="front-table__cell--right" :style="columnWidths.columnWidthStyle(actionsColumn)">
              <button
                class="ds-btn ds-btn--tertiary ds-btn--sm ds-btn--icon ds-btn--danger-icon"
                type="button"
                :disabled="!isStateIdle(src.process_state, src.loginState) || src.frontendRemovePending"
                :title="`删除前置 ${fe.address}`"
                :aria-label="`删除前置 ${fe.address}`"
                @click="openFrontendDeleteModal(src.id, broker.name, fe.address)"
              >
                <span v-if="src.frontendRemovePending" class="ds-btn__spinner"></span>
                <Icon v-else name="Delete" :size="14" />
              </button>
            </td>
          </tr>
          <tr v-if="broker.frontends.length === 0">
            <td colspan="4" class="front-table__empty">暂无前置地址</td>
          </tr>
        </tbody>
      </table>
    </div>
  </div>

  <!-- ===== Add Frontend Modal (F-C10: address + label) ===== -->
  <Modal :open="frontendModalOpen" title="添加前置地址" @close="closeFrontendModal">
    <div class="dialog-form">
      <div class="dialog-row">
        <label class="dialog-row__label" :for="fieldId('frontend-address')">地址</label>
        <div class="ds-input dialog-row__control">
          <input :id="fieldId('frontend-address')" v-model="newFrontendAddress" type="text" placeholder="例如：tcp://180.168.146.187:10211">
        </div>
      </div>
      <div class="dialog-row">
        <label class="dialog-row__label" :for="fieldId('frontend-label')">标签</label>
        <div class="ds-input dialog-row__control">
          <input :id="fieldId('frontend-label')" v-model="newFrontendLabel" type="text" placeholder="例如：电信线路（可选）">
        </div>
      </div>
    </div>
    <template #footer>
      <button class="ds-btn ds-btn--secondary" type="button" @click="closeFrontendModal">取消</button>
      <button class="ds-btn ds-btn--primary" type="button"
        :disabled="frontendSubmitting || !newFrontendAddress.trim()"
        @click="confirmAddFrontend">
        <span v-if="frontendSubmitting" class="ds-btn__spinner"></span>
        {{ frontendSubmitting ? '添加中…' : '添加' }}
      </button>
    </template>
  </Modal>

  <!-- ===== Delete Frontend Confirmation Modal (F-C2: 二次确认) ===== -->
  <Modal :open="frontendDeleteModalOpen" title="确认删除前置地址" @close="closeFrontendDeleteModal">
    <div class="confirm-message">
      确认删除前置地址 <code class="mono confirm-message__code">{{ frontendDeleteAddress }}</code> 吗？
    </div>
    <template #footer>
      <button class="ds-btn ds-btn--secondary" type="button" @click="closeFrontendDeleteModal">取消</button>
      <button class="ds-btn ds-btn--danger" type="button" :disabled="frontendDeleteSubmitting" @click="confirmDeleteFrontend">
        <span v-if="frontendDeleteSubmitting" class="ds-btn__spinner"></span>
        {{ frontendDeleteSubmitting ? '删除中…' : '删除' }}
      </button>
    </template>
  </Modal>
</template>

<style scoped>
/* Sub-section */
.card-subsection {
  margin-top: var(--spacer-16);
}

.card-subsection__row {
  display: flex;
  align-items: center;
  justify-content: space-between;
  margin-bottom: var(--spacer-8);
}

.card-subsection__title {
  font-size: var(--body-xs-font-size);
  font-weight: var(--font-weight-medium, 500);
  color: var(--text-tertiary);
}

/* #1179 原生表格列宽：压过 .ds-table 的 width:100%; min-width:720px（否则宽容器拉伸列、
   突破 640 上限）；表头 position: relative 是共享拖拽手柄的锚点。 */
.front-table {
  width: max-content;
  min-width: 0;
}

.front-table th {
  position: relative;
}

/* ── #346：模板静态内联样式归位（只搬运不改值）── */
/* 列宽已迁入列元数据（#1179；宽度唯一来源）；这里只保留非宽度的对齐样式 */
.front-table__col-actions { text-align: right; }
/* 紧凑 checkbox：压掉 .ds-check 的默认 min-height（原内联 :style minHeight: 'auto'） */
.front-table__check { min-height: auto; }
/* 标签单元格等宽字体小字号（原内联 :style fontSize） */
.front-table__label { font-size: var(--body-sm-font-size); }
.front-table__cell--right { text-align: right; }
/* 空态行（原内联 :style textAlign/color/padding）。
   全局 `.ds-table td:first-child`（c=2,d=1）比单类+[data-v-*]（c=2,d=0）高一段，
   空态 td 恰好是 first-child，故用容器限定提到 c=3，确保 color 仍是原内联的 --text-tertiary。 */
.front-table-wrap .front-table__empty {
  text-align: center;
  color: var(--text-tertiary);
  padding: var(--spacer-16);
}

/* 删除确认框正文（原内联 :style 静态声明） */
.confirm-message { color: var(--text-default); }
.confirm-message__code { font-weight: var(--font-weight-medium); }

/* Frontend address inline-edit input */
.fe-address-input {
  width: 100%;
  border: 1px solid transparent;
  background: transparent;
  padding: var(--spacer-2) var(--spacer-6);
  border-radius: var(--radius-4);
  font-family: var(--code-editor-font-family);
  font-variant-numeric: tabular-nums;
  font-size: var(--body-sm-font-size);
  color: var(--text-default);
  transition: border-color 0.1s ease, background 0.1s ease;
}

.fe-address-input:disabled {
  cursor: not-allowed;
  opacity: 0.7;
}

.fe-address-input:hover:not(:disabled) {
  border-color: var(--border-neutral-l2);
}

/* 行内编辑：键盘焦点由全站 :focus-visible 环负责（#332）；这里只保留「鼠标点进来也
   看得出在编辑」的边框/底色反馈（:focus 而非 :focus-visible，不改点击观感）。
   #332 顺带修掉这里一处悬空 token：`--border-focus-l1` 从未定义、落到 fallback 的
   **绿色**（与全站焦点语言不一致，也和第 6 行「焦点语汇统一」的目标冲突）。
   改走 DESIGN.md「Inputs / Fields」那一条：边框步进到 --border-neutral-l3。
   另一处 `--bg-base-primary` 同样从未定义（解析结果 = transparent），本就与静止态同色，
   删掉即可 —— 改成任何实色都会违反同一条 DESIGN 规则「聚焦时底色不变」。 */
.fe-address-input:focus:not(:disabled) {
  border-color: var(--border-neutral-l3);
  /* 底色不变：DESIGN.md「Inputs / Fields」明写聚焦时 ground 不动（否则打字时闪一下）。
     原先这里写 var(--bg-base-primary)（从未定义 → 解析成 transparent = 与静止态同色），
     若改成 --bg-base-default 反而会在卡片底上闪出一块不透明白格，故直接不写这条。 */
}

/* Dialog form */
.dialog-form {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
}

.dialog-row {
  display: flex;
  align-items: center;
  gap: var(--spacer-12);
}

.dialog-row__label {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
  font-weight: var(--font-weight-medium, 500);
  flex-shrink: 0;
  width: 110px;
  white-space: nowrap;
}

.dialog-row__control {
  flex: 1;
  min-width: 0;
}

/* Spinner: 复用全局 components.css 的 .ds-btn__spinner（P4 T4 去重复，统一 14px） */
</style>
