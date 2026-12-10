<script setup lang="ts">
/**
 * 交易数据 tab 的共用导出/复制操作条（#740）。
 *
 * 五个 tab（委托 / 成交 / 持仓 / 资金 / 结算单）共用同一份按钮与进度结构：
 * - idle：`导出 CSV` + （可选）`复制选中行`（无选中时禁用）；
 * - exporting：`正在导出：已拉 N 行` + `取消`（导出中不再显示导出/复制按钮）；
 * - 失败：可见的错误文案（`role="alert"`），文案由 `tableExport` 统一加「导出失败：」前缀；
 * - 成功 / 取消：可见的结果文案（`role="status"`，`resultText`）——带行数的回执要能留存/
 *   截图，因此是常驻行内文本而非瞬态 toast（ADR 0080 决策 4）。
 *
 * 本组件只负责呈现与 emit，状态机在 `composables/tableExport.ts` 的 `useTableExport`
 * （唯一实现，五个 tab 共用）。
 */
withDefaults(defineProps<{
  /** 导出进行中 */
  exporting: boolean
  /** 已拉行数（进度提示） */
  exportedRows: number
  /** 导出失败文案（null = 无错误） */
  errorText: string | null
  /** 成功 / 取消结果文案（空串 = 不显示） */
  resultText?: string
  /** 已选中行数（0 = 复制按钮禁用） */
  selectedCount: number
  /** 导出按钮是否禁用（无交易日等） */
  exportDisabled?: boolean
  /** 是否显示「复制选中行」（结算单 tab 只复制原文，不参与行复制） */
  showCopySelected?: boolean
}>(), {
  exportDisabled: false,
  showCopySelected: true,
  resultText: '',
})

defineEmits<{
  export: []
  cancel: []
  'copy-selected': []
}>()
</script>

<template>
  <div class="td-export-toolbar">
    <template v-if="exporting">
      <span class="td-export-toolbar__progress" role="status" data-test="td-export-progress">
        正在导出：已拉 {{ exportedRows }} 行
      </span>
      <button
        class="ds-btn ds-btn--secondary ds-btn--sm"
        type="button"
        data-test="td-export-cancel"
        @click="$emit('cancel')"
      >取消</button>
    </template>
    <template v-else>
      <span
        v-if="errorText !== null"
        class="td-export-toolbar__error"
        role="alert"
        data-test="td-export-error"
      >{{ errorText }}</span>
      <span
        v-else-if="resultText"
        class="td-export-toolbar__result"
        role="status"
        data-test="td-export-result"
      >{{ resultText }}</span>
      <button
        class="ds-btn ds-btn--secondary ds-btn--sm"
        type="button"
        data-test="td-export-start"
        :disabled="exportDisabled"
        @click="$emit('export')"
      >导出 CSV</button>
      <button
        v-if="showCopySelected"
        class="ds-btn ds-btn--secondary ds-btn--sm"
        type="button"
        data-test="td-copy-selected"
        :disabled="selectedCount === 0"
        @click="$emit('copy-selected')"
      >复制选中行<template v-if="selectedCount > 0">（{{ selectedCount }}）</template></button>
    </template>
  </div>
</template>

<style scoped>
.td-export-toolbar {
  display: inline-flex;
  align-items: center;
  gap: var(--spacer-8);
  flex-wrap: wrap;
}

.td-export-toolbar__progress {
  font-size: var(--body-xs-font-size);
  color: var(--text-secondary);
  font-variant-numeric: tabular-nums;
}

.td-export-toolbar__error {
  font-size: var(--body-xs-font-size);
  color: var(--status-error-default);
}

.td-export-toolbar__result {
  font-size: var(--body-xs-font-size);
  color: var(--status-success-default);
  font-variant-numeric: tabular-nums;
}
</style>
