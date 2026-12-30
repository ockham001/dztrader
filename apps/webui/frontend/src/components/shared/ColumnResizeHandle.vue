<script setup lang="ts">
/**
 * 共享列宽手柄（#1175 / ADR 0095）：表头右边界上的拖拽 / 键盘微调 / 双击重置入口。
 *
 * 一份实现服务所有接入共享列宽引擎的表格（仪表盘资金 / 委托 #1175 起；交易数据页五表等
 * 后续票接入同一组件）。纯展示组件：宽度与覆盖状态由调用方的列状态控制器持有——
 * - `start`（mousedown，`.prevent.stop`）：开始拖拽；
 * - `nudge`（ArrowLeft / ArrowRight，`.prevent`）：键盘微调 ±16px（外层保留 keydown.stop）；
 * - `reset`（dblclick，`.prevent.stop`）：清除该列覆盖、回到自适应。
 * 另带 `click.stop`，防止点击手柄冒泡触发表头排序。
 * 悬停 `title` 与可访问名都说明「双击恢复自动列宽」（#1304）：双击本身仍是清覆盖回自适应，
 * 该列无覆盖时为 no-op（由调用方的受控 composable 裁决）。
 *
 * 样式只在 `assets/css/components.css` 的 `.ds-col-resizer` 定义（`.ds-*` 只允许在
 * assets/css 定义；本组件无 scoped 样式）。`role="separator"` 是可调列宽的 WAI-ARIA 语义，
 * 键盘入口是 ArrowLeft / ArrowRight。
 */
import {
  COLUMN_WIDTH_OVERRIDE_MAX,
  COLUMN_WIDTH_OVERRIDE_MIN,
} from '@/composables/columnWidthEngine'

withDefaults(defineProps<{
  /** 列标签（表头文本）：用于可访问名 / 悬停提示「调整 <label> 列宽，双击恢复自动列宽」 */
  label: string
  /** 当前列宽（px）：`aria-valuenow` 与表头 / 数据单元格宽度同源 */
  width: number
  /** 覆盖下限（px）；缺省 = 共享引擎 `COLUMN_WIDTH_OVERRIDE_MIN`（64） */
  min?: number
  /** 覆盖上限（px）；缺省 = 共享引擎 `COLUMN_WIDTH_OVERRIDE_MAX`（1200） */
  max?: number
  /** 可选测试钩子（`data-test`） */
  testId?: string // eslint-disable-line vue/require-default-prop -- 可选：不传即不渲染 data-test，undefined 合法
}>(), {
  min: COLUMN_WIDTH_OVERRIDE_MIN,
  max: COLUMN_WIDTH_OVERRIDE_MAX,
})

const emit = defineEmits<{
  start: [event: MouseEvent]
  reset: []
  nudge: [event: KeyboardEvent]
}>()
</script>

<template>
  <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 分隔条无原生元素承载：role="separator" 是 WAI-ARIA 对可调列宽的语义，键盘入口是 ArrowLeft / ArrowRight -->
  <span
    class="ds-col-resizer"
    role="separator"
    aria-orientation="vertical"
    tabindex="0"
    :aria-label="`调整 ${label} 列宽，双击恢复自动列宽`"
    :title="`调整 ${label} 列宽，双击恢复自动列宽`"
    :aria-valuenow="width"
    :aria-valuemin="min"
    :aria-valuemax="max"
    :data-test="testId"
    @mousedown.prevent.stop="emit('start', $event)"
    @dblclick.prevent.stop="emit('reset')"
    @click.stop
    @keydown.stop
    @keydown.left.prevent="emit('nudge', $event)"
    @keydown.right.prevent="emit('nudge', $event)"
  ></span>
</template>
