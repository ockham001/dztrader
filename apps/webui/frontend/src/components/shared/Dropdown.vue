<script setup lang="ts">
import { ref, computed, onMounted, onUnmounted } from 'vue'

export interface DropdownItem {
  value: string | number
  label: string
  /** Optional status dot color (any CSS color, e.g. 'var(--status-error-default)') */
  dot?: string
  /**
   * 不可选条目（仍展示，供用户看到「为什么它不在可选集合里」，如未就绪账户）。
   * 点击不选中、不关闭菜单；渲染为原生 `disabled` + `aria-disabled`。
   */
  disabled?: boolean
}

const props = withDefaults(defineProps<{
  items: DropdownItem[]
  modelValue?: string | number // eslint-disable-line vue/require-default-prop -- v-model 双向绑定，父组件保证传入或 undefined 合法
  placeholder?: string
  disabled?: boolean
  /** When set, overrides selectedLabel (e.g. "切换中…" during pending) */
  loadingText?: string
  /**
   * 触发器按钮的 id，供外部 `<label for>` 关联（#233）。
   * 组件根节点是非可标注的 `<div>`，attr fallthrough 只会落到 div 上、
   * `for` 指过去不成立；可标注元素是内部的 `<button>`，故须显式接收后绑到按钮。
   */
  id?: string // eslint-disable-line vue/require-default-prop -- 可选：调用方不关联 label 时合法
}>(), {
  placeholder: '请选择',
  disabled: false,
  loadingText: '',
})

const emit = defineEmits<{
  'update:modelValue': [value: string | number]
}>()

const isOpen = ref(false)

const selectedItem = computed(() => {
  return props.items.find(i => i.value === props.modelValue) ?? null
})

const selectedLabel = computed(() => {
  // loadingText 优先 (pending 时强制显示切换中文案, 不显示旧选中)
  if (props.loadingText) return props.loadingText
  return selectedItem.value ? selectedItem.value.label : props.placeholder
})

function toggle(): void {
  isOpen.value = !isOpen.value
}

function close(): void {
  isOpen.value = false
}

function select(item: DropdownItem): void {
  // 不可选条目：只让用户看到原因，点击不产生选中（#554 账户下拉把未就绪账户一并列出）
  if (item.disabled) return
  if (item.value === props.modelValue) {
    close()
    return
  }
  emit('update:modelValue', item.value)
  close()
}

function handleClickOutside(e: MouseEvent): void {
  const target = e.target as HTMLElement
  if (!target.closest('.ds-dropdown')) {
    close()
  }
}

onMounted(() => {
  document.addEventListener('click', handleClickOutside)
})
onUnmounted(() => {
  document.removeEventListener('click', handleClickOutside)
})
</script>

<template>
  <div class="ds-dropdown" :class="{ 'is-open': isOpen, 'is-disabled': props.disabled }">
    <button class="ds-dropdown__trigger" type="button" :id="props.id" :disabled="props.disabled" @click.stop="!props.disabled && toggle()">
      <span
        v-if="selectedItem?.dot"
        class="ds-dropdown__trigger-dot"
        :style="{ background: selectedItem.dot }"
        aria-hidden="true"
      ></span>
      <span class="ds-dropdown__trigger-label">{{ selectedLabel }}</span>
      <span class="icon ds-dropdown__trigger-icon" data-icon aria-hidden="true"></span>
    </button>
    <div class="ds-dropdown__menu" role="menu">
      <button
        v-for="item in items"
        :key="item.value"
        class="ds-dropdown__item"
        :class="{ 'is-selected': item.value === modelValue, 'is-disabled': item.disabled }"
        type="button"
        role="menuitem"
        :disabled="item.disabled === true"
        :aria-disabled="item.disabled === true ? 'true' : undefined"
        @click="select(item)"
      >
        <span
          v-if="item.dot"
          class="ds-dropdown__item-dot"
          :style="{ background: item.dot }"
          aria-hidden="true"
        ></span>
        <span class="ds-dropdown__item-label">{{ item.label }}</span>
        <span class="icon ds-dropdown__item-check" data-icon aria-hidden="true"></span>
      </button>
    </div>
  </div>
</template>

<style scoped>
/* #346：模板 :style 里的静态图标尺寸与图标地址归位。只搬运不改值。
   宽度/高度沿用 .icon 的 --icon-size-16 基线；--icon-url 逐实例固定，故进类。
   scoped 的 [data-v-*] 只提升特异性，不影响外部改写的值。 */
.ds-dropdown__trigger-icon {
  width: var(--icon-size-16);
  height: var(--icon-size-16);

  --icon-url: url('/icons/builtin/chevron_up_large.svg');
}

.ds-dropdown__item-check {
  width: var(--icon-size-14);
  height: var(--icon-size-14);

  --icon-url: url('/icons/builtin/check.svg');
}
</style>
