<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref, useId } from 'vue'
import Icon from './Icon.vue'
import { useFocusTrap } from '@/composables/useFocusTrap'
import { useScrollLock } from '@/composables/useScrollLock'

// Modal 的模板根是 <Teleport>（不是元素），Vue 不会把调用方透传的 class / data-* 等 attrs
// 合并到 Teleport 的 children 上。显式关掉自动继承并在遮罩上 v-bind="$attrs"，让
// `<Modal class="...">` 与 Teleport 前一样落到 .modal-overlay（TdInterfaceCard 的
// `.td-card__blocked-modal` 底部面板规则依赖这一点，#1119）。
defineOptions({ inheritAttrs: false })

const props = defineProps<{
  open: boolean
  title: string
}>()

const emit = defineEmits<{
  close: []
}>()

// 标题与弹窗关联：aria-labelledby 指向标题元素，屏幕阅读器进入对话框时报出名称（#206 A）
const titleId = useId()
const dialogEl = ref<HTMLElement | null>(null)

function handleOverlayClick(e: MouseEvent): void {
  if (e.target === e.currentTarget) {
    emit('close')
  }
}

// 焦点管理（#206 A）：打开时焦点移入对话框、Tab / Shift+Tab 在框内循环、关闭还原到触发元素
const trap = useFocusTrap({ active: computed(() => props.open), container: dialogEl })

// body overflow 锁定：打开时禁背景滚动，关闭还原（原有行为，勿改坏）。
// 走引用计数（useScrollLock）：同时打开多个模态时，先关闭的那个不能解掉后关闭者的锁。
useScrollLock(computed(() => props.open))

// Esc 只由最上层对话框响应：多个模态同时打开时（本组件可多层叠加，App.vue 的
// notify alertdialog 也与本组件共用同一个焦点陷阱栈），若每层都关，
// 按一次会同时关掉多层，键盘用户无法预期。
function handleKeydown(e: KeyboardEvent): void {
  if (e.key !== 'Escape' || !props.open) return
  if (!trap.isTopmost()) return
  emit('close')
}

onMounted(() => {
  document.addEventListener('keydown', handleKeydown)
})

onBeforeUnmount(() => {
  document.removeEventListener('keydown', handleKeydown)
})
</script>

<template>
  <!-- Teleport 到 body（#1119）：遮罩是 `position: fixed`，渲染在任何带 `transform` /
       `overflow` 的祖先（侧栏、浮窗、移动 Safari 容器）内时，该祖先会成为 fixed 的包含块
       并把对话框裁切（手机上「关于 DZTrader」等弹窗被裁掉）。挂到 body 后回到视口顶层坐标系，
       保留原有 class / DOM 结构 / aria 关联；调用方透传的 class 等 attrs 经 $attrs 绑回遮罩
       （Teleport 根不会自动继承 attrs；父组件的 scoped id 也不会传到 teleported 节点）。 -->
  <Teleport to="body">
    <!-- 遮罩点击关闭是鼠标便利路径，键盘等效路径是 Esc（handleKeydown）。
         role="presentation" 表明遮罩本身不是可交互元素，避免被读屏当成按钮（#206）。
         例外：调用方可以在 @close 里拒绝关闭（如强制改密场景，契约 rest §1 要求必须
         先改密再登出），此时 Esc 与遮罩点击都不生效——这是设计行为，不是键盘缺陷。 -->
    <div
      v-if="open"
      v-bind="$attrs"
      class="modal-overlay is-open"
      role="presentation"
      @click="handleOverlayClick"
    >
      <div
        ref="dialogEl"
        class="ds-dialog"
        role="dialog"
        aria-modal="true"
        :aria-labelledby="titleId"
        tabindex="-1"
      >
        <div class="ds-dialog__head">
          <span :id="titleId" class="ds-dialog__title">{{ title }}</span>
          <button type="button" class="ds-btn ds-btn--lg ds-btn--icon ds-btn--ghost ds-dialog__close" aria-label="关闭" @click="emit('close')">
            <Icon name="Close" :size="16" />
          </button>
        </div>
        <div class="ds-dialog__body">
          <slot />
        </div>
        <div v-if="$slots.footer" class="ds-dialog__foot">
          <slot name="footer" />
        </div>
      </div>
    </div>
  </Teleport>
</template>
