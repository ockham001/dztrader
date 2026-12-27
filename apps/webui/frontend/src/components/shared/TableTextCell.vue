<script setup lang="ts">
/**
 * 共享表格单元格文本容器（#1175 / ADR 0095）：统一的单元格省略号约定。
 *
 * ## 为什么内层要显式 max-width
 *
 * 仪表盘两表（以及后续原生表）是 `table-layout: auto`：只给 `td/th` 设 `width` 时，浏览器
 * 仍按 nowrap 文本的 min-content 把列撑宽（td 的 width 只是下限），`text-overflow: ellipsis`
 * 不会触发（`overflow: hidden` 也压不住内容最小宽）。内层块拿到
 * `max-width = 列宽 - 24px 内边距` 才能把该列的 min-content 压到列宽之内，让超 640 封顶的
 * 列与用户覆盖真正截断省略；`title` 全文由调用方按截断判定挂在 `td` 上。
 *
 * 行高与表头沿用既有 `white-space: nowrap`；本组件只负责“宽度上限 + 省略号”，不改字号 / 颜色 /
 * 对齐（均继承自 td/th）。
 */
import { computed } from 'vue'
import { COLUMN_CELL_HORIZONTAL_PADDING } from '@/composables/columnWidthEngine'

const props = defineProps<{
  /** 该列当前生效宽度（px，与 th/td 的 `width` 同源：覆盖优先于自适应） */
  width: number
  /**
   * 单元格水平内边距合计（px）；缺省 `COLUMN_CELL_HORIZONTAL_PADDING`（24，仪表盘 / 交易
   * 数据页口径）。原生 `.ds-table` 水平内边距 20px（`NATIVE_TABLE_CELL_HORIZONTAL_PADDING`，
   * `--spacer-8` = 10px ×2）时传 20，使内层 `max-width = 列宽 - 20` 与实际内容宽一致（#1179）。
   */
  horizontalPadding?: number
}>()

const cellStyle = computed(() => ({
  maxWidth: `${Math.max(0, props.width - (props.horizontalPadding ?? COLUMN_CELL_HORIZONTAL_PADDING))}px`,
}))
</script>

<template>
  <span class="ds-table__cell-text" :style="cellStyle"><slot /></span>
</template>
