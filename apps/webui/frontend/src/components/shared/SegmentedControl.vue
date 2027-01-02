<script setup lang="ts" generic="T extends string | number">
import { shouldEmitSelection } from '@/composables/selectionGuard'

/**
 * SegmentedControl — 共享分段控件（模式切换），#1378。
 *
 * 语义沿用 #323 的决定：模式切换是**按钮组**（`role="group"` + `aria-pressed`），
 * 不伪造 ARIA tabs（无 `role="tablist"/"tab"`、无 `tabindex`）——按钮不是跳转目的地，
 * 选中态只宣称「按下」这一个事实。外观由 `components.css` 的 `.ds-segmented` /
 * `.ds-segmented__item` 共享原子承担；调用点的本地类只做布局 hook。
 *
 * 用法：
 *   <SegmentedControl v-model="viewMode" :options="VIEW_MODE_OPTIONS" label="监控视图" />
 */
type SegmentedOption = {
  value: T
  label: string
  disabled?: boolean
  dataTest?: string
}

const props = withDefaults(
  defineProps<{
    modelValue: T
    options: readonly SegmentedOption[]
    /** 按钮组的无障碍名称（渲染为 aria-label） */
    label?: string
    /** 关联外部可见标签（渲染为 aria-labelledby） */
    labelledby?: string
    /** 组级禁用：所有选项禁用且不 emit */
    disabled?: boolean
  }>(),
  { label: undefined, labelledby: undefined, disabled: false },
)

const emit = defineEmits<{
  'update:modelValue': [value: T]
}>()

function select(option: SegmentedOption): void {
  if (!shouldEmitSelection(option, props.modelValue, props.disabled)) return
  emit('update:modelValue', option.value)
}
</script>

<template>
  <div
    class="ds-segmented"
    role="group"
    :aria-label="label"
    :aria-labelledby="labelledby"
  >
    <button
      v-for="option in options"
      :key="option.value"
      type="button"
      class="ds-segmented__item"
      :class="{ 'is-active': option.value === modelValue }"
      :aria-pressed="option.value === modelValue ? 'true' : 'false'"
      :disabled="disabled || option.disabled"
      :data-test="option.dataTest"
      @click="select(option)"
    >{{ option.label }}</button>
  </div>
</template>
