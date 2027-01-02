<script setup lang="ts" generic="T extends string">
import { shouldEmitSelection } from '@/composables/selectionGuard'

/**
 * Tabs — 共享页签条（视图分区切换），#1378。
 *
 * 语义与 `SegmentedControl` 同口径：根 `role="group"` + 每项按钮 `aria-pressed`，
 * 不伪造 ARIA tabs（无 `role="tablist"/"tab"`、无 `tabindex`）。外观由 `components.css`
 * 的 `.ds-tabs` / `.ds-tab` / `.ds-tab__count` 共享原子承担；工作区文件页签条
 * （真正 tablist/tab + 键盘漫游）是保留的复合变体，不走本组件。
 *
 * 用法：
 *   <Tabs v-model="tab" :items="items" label="系统设置分区" class="settings-view__tabs" />
 */
type TabItem = {
  value: T
  label: string
  disabled?: boolean
  dataTest?: string
  /** 计数徽标（渲染为共享 `.ds-tab__count`；不承载状态色） */
  count?: string | number
}

const props = withDefaults(
  defineProps<{
    modelValue: T
    items: readonly TabItem[]
    /** 页签条的无障碍名称（渲染为 aria-label） */
    label?: string
    /** 组级禁用：所有页签禁用且不 emit */
    disabled?: boolean
  }>(),
  { label: undefined, disabled: false },
)

const emit = defineEmits<{
  'update:modelValue': [value: T]
}>()

function select(item: TabItem): void {
  if (!shouldEmitSelection(item, props.modelValue, props.disabled)) return
  emit('update:modelValue', item.value)
}
</script>

<template>
  <div
    class="ds-tabs"
    role="group"
    :aria-label="label"
  >
    <button
      v-for="item in items"
      :key="item.value"
      type="button"
      class="ds-tab"
      :class="{ 'is-active': item.value === modelValue }"
      :aria-pressed="item.value === modelValue ? 'true' : 'false'"
      :disabled="disabled || item.disabled"
      :data-test="item.dataTest"
      @click="select(item)"
    >{{ item.label }} <span v-if="item.count !== undefined" class="ds-tab__count">{{ item.count }}</span></button>
  </div>
</template>
