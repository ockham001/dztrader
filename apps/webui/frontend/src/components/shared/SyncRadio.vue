<script setup lang="ts">
/**
 * SyncRadio — 同步单选框公共组件（非乐观等待语义与 SyncSwitch 同一口径）
 *
 * 用于服务端驱动、需等待确认的单选（如「当前选中经纪商」）：点击未选中项只发请求，
 * 先把原生 radio 的 checked 回滚到镜像值；等待期带 `ds-radio--pending`（共享 CSS 画
 * spinner）且 input 禁用；服务端确认后父组件才更新 `modelValue`，失败/超时保持原选中。
 *
 * 用法：
 *   <SyncRadio :model-value="isCurrent" :pending="pending" name="group" label="当前选中" @change="onSelect" />
 */

const props = defineProps<{
  modelValue: boolean
  pending?: boolean
  disabled?: boolean
  /** 单选框的无障碍名称（纯图形单选没有 label 文本时必须传） */
  label?: string
  /** 同组 radio 的 name（原生互斥语义） */
  name?: string
}>()

const emit = defineEmits<{
  'update:modelValue': [value: boolean]
  change: [value: boolean]
}>()

function onToggle(e: Event): void {
  const target = e.target as HTMLInputElement
  const next = target.checked
  // 不让原生 radio 立即选中 — 等待父组件更新 v-model（服务端确认后才切）
  target.checked = props.modelValue
  if (props.pending || props.disabled) return
  emit('change', next)
}
</script>

<template>
  <label
    class="ds-radio"
    :class="{ 'ds-radio--pending': pending }"
  >
    <input
      type="radio"
      :name="name"
      :checked="modelValue"
      :disabled="disabled || pending"
      :aria-label="props.label"
      @change="onToggle"
    >
    <span class="ds-radio__dot"></span>
  </label>
</template>
