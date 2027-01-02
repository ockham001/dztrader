<script setup lang="ts">
import { useSyncToggle } from '@/composables/useSyncToggle'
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

/**
 * 同组 radio 的原生互斥会在点击时先把**原选中项**取消（浏览器默认动作），若只回滚被点的
 * input，旧项会保持未选 → 等待期/失败后组内无选中。这里按 `data-sync-checked`（各
 * SyncRadio 的权威 `modelValue`）把同 root 下同名组的 SyncRadio 全部恢复到确认态。
 */
function restoreGroup(target: HTMLInputElement): void {
  if (!props.name) return
  interface RadioGroupRoot {
    querySelectorAll?: (selector: string) => { length: number; [index: number]: HTMLInputElement }
  }
  const root = target.getRootNode() as unknown as RadioGroupRoot | null
  if (!root || typeof root.querySelectorAll !== 'function') return
  const inputs = root.querySelectorAll('input[type="radio"][data-sync-radio]')
  for (let i = 0; i < inputs.length; i++) {
    const el = inputs[i]
    if (el.name === props.name) el.checked = el.dataset.syncChecked === 'true'
  }
}

const { onToggle } = useSyncToggle(props, (value) => emit('change', value), {
  afterRollback: restoreGroup,
})

function onClick(e: MouseEvent): void {
  // 阻止原生 radio 组互斥先把同组原选中项取消（非乐观：失败/超时保持原选中）。
  e.preventDefault()
  // 某些运行环境在 click 派发前已执行原生互斥（或被点的 checked 已置位）：显式回滚被点项
  // 并按镜像恢复同组原选中项，随后才决定是否发请求。
  const target = e.currentTarget as HTMLInputElement
  target.checked = props.modelValue
  restoreGroup(target)
  if (props.pending || props.disabled) return
  if (props.modelValue) return
  emit('change', true)
}
</script>

<template>
  <label
    class="ds-radio"
    :class="{ 'ds-radio--pending': pending }"
  >
    <input
      type="radio"
      data-sync-radio
      :data-sync-checked="modelValue ? 'true' : 'false'"
      :name="name"
      :checked="modelValue"
      :disabled="disabled || pending"
      :aria-label="props.label"
      @click="onClick"
      @change="onToggle"
    >
    <span class="ds-radio__dot"></span>
  </label>
</template>
