<script setup lang="ts">
/**
 * 共享列头排序按钮 + 方向指示（#1369；契约 rest §4「行排序」；DESIGN.md `Tables > Row sorting`）。
 *
 * 一套列头 UI 服务所有接入行排序的表（本票四张全量加载表；#1370 / #1371 复用同一组件）。
 * 职责边界：
 * - **只负责列头内的排序触发区与可见方向指示**：`aria-sort` 由外层列头元素（`th`，或带
 *   `role="columnheader"` 的表头格）承载，值来自 `useTableRowSort().ariaSortOf(key)`——
 *   `aria-sort` 只能挂在列头语义上，挂在本按钮内层是无效 ARIA；
 * - **与列宽手柄分离**：本组件与共享 `ColumnResizeHandle` 是**同级**（不嵌套交互控件），
 *   点这里只排序、拖手柄只改列宽（手柄自带 `stopPropagation` / `click.stop`）；
 * - 不可排序列（工具列 / 操作列）**不使用本组件**（不渲染排序入口、不挂 `aria-sort`）；
 * - 视觉指示为 ▲ 升序 / ▼ 降序 / 空（未排序列），指示器 `aria-hidden`，方向语义由列头的
 *   `aria-sort` 表达。
 *
 * 样式只在 `assets/css/components.css` 的 `.ds-sort-header*` 定义（`.ds-*` 只允许在
 * assets/css 定义；本组件无 scoped 样式）。按钮内右侧为指示器预留 12px（`--spacer-10`，
 * `padding-right`），仪表盘表头另经列元数据 `extraHeaderWidth`（`SORT_HEADER_EXTRA_WIDTH`
 * = 12px，与这里同值）把该宽度计入默认列宽，交易数据页表头的列宽公式自带的 24px 内边距已
 * 覆盖（不压缩标签文本、声明宽 == 渲染宽）。
 */
import { computed } from 'vue'
import type { RowSortDirection } from '@/composables/useTableRowSort'

const props = withDefaults(defineProps<{
  /** 列标签（表头文本，也是按钮的可访问名）；默认插槽可覆盖标签内容（如 `TableTextCell`） */
  label: string
  /** 当前排序方向（`null` = 未按该列排序，不显示指示器） */
  direction?: RowSortDirection | null
  /** 可选测试钩子（`data-test`） */
  testId?: string // eslint-disable-line vue/require-default-prop -- 可选：不传即不渲染 data-test，undefined 合法
}>(), {
  direction: null,
})

const emit = defineEmits<{
  sort: []
}>()

/** 方向指示符（可见指示；▲ 升序 / ▼ 降序 / 空串未排序） */
const indicator = computed<string>(() => (
  props.direction === 'asc' ? '▲' : props.direction === 'desc' ? '▼' : ''
))
</script>

<template>
  <button
    type="button"
    class="ds-sort-header"
    :class="{ 'ds-sort-header--active': direction !== null }"
    :data-test="testId"
    title="点击排序：升序 → 降序 → 默认"
    @click.stop="emit('sort')"
  >
    <span class="ds-sort-header__label"><slot>{{ label }}</slot></span>
    <span
      class="ds-sort-header__indicator"
      aria-hidden="true"
    >{{ indicator }}</span>
  </button>
</template>
