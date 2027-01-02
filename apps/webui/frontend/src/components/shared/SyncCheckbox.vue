<script setup lang="ts">
/**
 * SyncCheckbox — 同步复选框公共组件（非乐观等待语义与 SyncSwitch 同一口径）
 *
 * 用于服务端驱动、需等待确认的复选框：点击只发出请求值，不先翻视觉状态；
 * 等待期带 `ds-check--pending`（共享 CSS 画 spinner）且 input 禁用；服务端确认后
 * 父组件才更新 `modelValue`，失败/超时保持原状态。
 *
 * 用法：
 *   <SyncCheckbox :model-value="enabled" :pending="pending" label="启用前置" @change="onToggle" />
 */

const props = defineProps<{
  modelValue: boolean
  pending?: boolean
  disabled?: boolean
  /** 复选框的无障碍名称（纯图形/表格单元格内没有 label 文本时必须传） */
  label?: string
}>()

const emit = defineEmits<{
  'update:modelValue': [value: boolean]
  change: [value: boolean]
}>()

function onToggle(e: Event): void {
  const target = e.target as HTMLInputElement
  const next = target.checked
  // 不让原生 checkbox 立即改变 — 等待父组件更新 v-model（服务端确认后才切）
  target.checked = props.modelValue
  if (props.pending || props.disabled) return
  emit('change', next)
}
</script>

<template>
  <label
    class="ds-check"
    :class="{ 'ds-check--pending': pending }"
  >
    <input
      type="checkbox"
      :checked="modelValue"
      :disabled="disabled || pending"
      :aria-label="props.label"
      @change="onToggle"
    >
    <span class="ds-check__box"></span>
  </label>
</template>
