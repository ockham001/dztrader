<script setup lang="ts">
/**
 * 共享「更多」菜单（#931）。
 *
 * 无障碍模式沿用侧栏用户菜单（Sidebar.vue #206）：
 * - 触发按钮是原生 `<button type="button">`，带 `aria-haspopup="menu"` 与 `aria-expanded`；
 * - 菜单容器 `role="menu"`，菜单项是原生 `<button role="menuitem">`（Tab 可达，Enter/Space
 *   由浏览器转成 click，不再写 keydown.enter 避免双触发）；
 * - Esc 关闭并把焦点还给触发按钮；点击外部关闭；菜单项触发后先收起菜单、把焦点还回
 *   触发按钮再 `emit('select')`——否则随后打开的 Modal 焦点陷阱记录到的还原目标会是
 *   即将被移除的菜单项（见 `useFocusTrap` 调用方约定）；
 * - ArrowDown/ArrowUp/Home/End 在可用项间移动焦点（禁用项跳过）。
 *
 * 菜单用 `position: fixed` + 按触发器 rect 计算定位：调用方（交易账户卡片行）位于
 * `.ds-table-card`（`overflow-x: auto`）内，绝对定位的下拉会被表格裁切。定位值逐实例
 * 计算后经由 computed `:style` 绑定（不是静态字面量）。
 *
 * 菜单项 `disabled` 仍展示（供用户看到不可用原因：原生 `disabled` + `title`），点击不发出
 * `select`、不关闭菜单。
 */
import { computed, nextTick, onBeforeUnmount, onMounted, ref } from 'vue'
import Icon from './Icon.vue'

export interface MoreMenuItem {
  /** 稳定业务键（父组件据此分派动作） */
  key: string
  label: string
  /** 不可用（仍展示；`title` 承载可读原因） */
  disabled?: boolean
  /** 可读原因 / 动作说明（悬停与读屏可用） */
  title?: string
  /** 危险动作（红字） */
  danger?: boolean
}

const props = withDefaults(defineProps<{
  items: MoreMenuItem[]
  /** 触发按钮可访问名（默认「更多操作」） */
  ariaLabel?: string
  /** 触发按钮 title（缺省不显示） */
  triggerTitle?: string
  /** 菜单容器可访问名（默认「更多操作」） */
  menuAriaLabel?: string
  /** 触发按钮 data-test（默认 more-menu-trigger；行级测试传入唯一 id） */
  triggerTestId?: string
}>(), {
  ariaLabel: '更多操作',
  triggerTitle: '',
  menuAriaLabel: '更多操作',
  triggerTestId: 'more-menu-trigger',
})

const emit = defineEmits<{
  select: [key: string]
}>()

const open = ref(false)
const rootEl = ref<HTMLElement | null>(null)
const triggerEl = ref<HTMLButtonElement | null>(null)
const menuEl = ref<HTMLElement | null>(null)
const position = ref({ top: 0, right: 8 })

const menuStyle = computed(() => ({
  top: `${position.value.top}px`,
  right: `${position.value.right}px`,
}))

function updatePosition(): void {
  const rect = triggerEl.value?.getBoundingClientRect()
  if (!rect) return
  const viewportWidth = typeof window !== 'undefined' ? window.innerWidth : 0
  position.value = {
    top: Math.round(rect.bottom + 4),
    right: Math.round(Math.max(8, viewportWidth - rect.right)),
  }
}

function enabledItemButtons(): HTMLButtonElement[] {
  return Array.from(
    menuEl.value?.querySelectorAll<HTMLButtonElement>('[role="menuitem"]:not([disabled])') ?? [],
  )
}

/** 把焦点移到第 index 个可用项（负数从末尾数；越界取模循环） */
function focusEnabledItem(index: number): void {
  const buttons = enabledItemButtons()
  if (buttons.length === 0) return
  const normalized = ((index % buttons.length) + buttons.length) % buttons.length
  buttons[normalized]?.focus()
}

function stepFocus(delta: 1 | -1): void {
  const buttons = enabledItemButtons()
  if (buttons.length === 0) return
  const current = buttons.indexOf(document.activeElement as HTMLButtonElement)
  const next = current < 0
    ? (delta > 0 ? 0 : buttons.length - 1)
    : (current + delta + buttons.length) % buttons.length
  buttons[next]?.focus()
}

async function openMenu(focus: 'first' | 'last' | null = null): Promise<void> {
  updatePosition()
  open.value = true
  await nextTick()
  if (focus === 'first') focusEnabledItem(0)
  else if (focus === 'last') focusEnabledItem(-1)
}

function closeMenu(restoreFocus = false): void {
  if (!open.value) return
  open.value = false
  if (restoreFocus) triggerEl.value?.focus()
}

function toggle(): void {
  if (open.value) closeMenu(false)
  else void openMenu(null)
}

function selectItem(item: MoreMenuItem): void {
  if (item.disabled) return
  closeMenu(true)
  emit('select', item.key)
}

function onTriggerKeydown(e: KeyboardEvent): void {
  if (e.key === 'ArrowDown') {
    e.preventDefault()
    if (open.value) focusEnabledItem(0)
    else void openMenu('first')
  } else if (e.key === 'ArrowUp') {
    e.preventDefault()
    if (open.value) focusEnabledItem(-1)
    else void openMenu('last')
  } else if (e.key === 'Escape' && open.value) {
    e.preventDefault()
    e.stopPropagation()
    closeMenu(true)
  }
}

function onItemKeydown(e: KeyboardEvent): void {
  if (e.key === 'ArrowDown') {
    e.preventDefault()
    stepFocus(1)
  } else if (e.key === 'ArrowUp') {
    e.preventDefault()
    stepFocus(-1)
  } else if (e.key === 'Home') {
    e.preventDefault()
    focusEnabledItem(0)
  } else if (e.key === 'End') {
    e.preventDefault()
    focusEnabledItem(-1)
  } else if (e.key === 'Escape') {
    e.preventDefault()
    e.stopPropagation()
    closeMenu(true)
  } else if (e.key === 'Tab') {
    // Tab 原生移动焦点（不 preventDefault）；收起菜单避免脱离焦点后被遗留
    closeMenu(false)
  }
}

// 点击外部关闭；Esc 作用域与 Sidebar 一致：只在焦点仍落在菜单内或触发按钮上时响应，
// 避免把别的浮层（例如对话框）的 Esc 顺带消费掉。
function handleOutsideClick(e: MouseEvent): void {
  if (!open.value) return
  const target = e.target as Node | null
  if (rootEl.value && target && !rootEl.value.contains(target)) {
    closeMenu(false)
  }
}

function handleGlobalKeydown(e: KeyboardEvent): void {
  if (e.key !== 'Escape' || !open.value) return
  const active = document.activeElement
  const inMenu = active instanceof Node
    && ((menuEl.value?.contains(active) ?? false) || active === triggerEl.value)
  if (!inMenu) return
  closeMenu(true)
}

onMounted(() => {
  // 捕获阶段监听：触发器/菜单项上的 @click.stop 会把点击事件挡住、不冒泡到 document；
  // 冒泡监听收不到「点另一实例触发器」，旧菜单不会关闭（多菜单并存）。捕获阶段先于目标
  // 处理运行：先关掉除被点实例外的已开菜单，再让被点实例的 @click 打开自己（同一时刻至多
  // 一个菜单打开）；点本实例内部（触发器/菜单项/菜单容器）时 contains 命中不误关。
  document.addEventListener('click', handleOutsideClick, true)
  document.addEventListener('keydown', handleGlobalKeydown)
})

onBeforeUnmount(() => {
  document.removeEventListener('click', handleOutsideClick, true)
  document.removeEventListener('keydown', handleGlobalKeydown)
})
</script>

<template>
  <div ref="rootEl" class="more-menu">
    <button
      ref="triggerEl"
      type="button"
      class="ds-btn ds-btn--tertiary ds-btn--icon ds-btn--sm more-menu__trigger"
      :aria-label="props.ariaLabel"
      :title="props.triggerTitle || undefined"
      aria-haspopup="menu"
      :aria-expanded="open"
      :data-test="props.triggerTestId"
      @click.stop="toggle"
      @keydown="onTriggerKeydown"
    >
      <Icon name="More" :size="14" />
    </button>
    <div
      v-if="open"
      ref="menuEl"
      class="ds-menu more-menu__menu"
      role="menu"
      :aria-label="props.menuAriaLabel"
      :style="menuStyle"
    >
      <button
        v-for="item in props.items"
        :key="item.key"
        type="button"
        role="menuitem"
        class="ds-menu__item more-menu__item"
        :class="{ 'ds-menu__item--danger': item.danger === true }"
        :disabled="item.disabled === true"
        :aria-disabled="item.disabled === true ? 'true' : undefined"
        :title="item.title || undefined"
        :data-test="`more-menu-item-${item.key}`"
        @click.stop="selectItem(item)"
        @keydown="onItemKeydown"
      >{{ item.label }}</button>
    </div>
  </div>
</template>

<style scoped>
.more-menu {
  position: relative;
  display: inline-flex;
}

.more-menu__trigger[aria-expanded="true"] {
  background: var(--bg-overlay-l2);
}

/* fixed 定位避开表格容器 overflow 裁切；菜单视觉（背景/边框/阴影）沿用全局 .ds-menu */
.more-menu__menu {
  position: fixed;
  z-index: 200;
  min-width: 160px;
}

/* 菜单项由原生 <button> 承载：覆盖 UA 默认按钮样式，视觉与全局 .ds-menu__item 一致 */
.more-menu__item {
  width: 100%;
  text-align: left;
  background: transparent;
  border: 0;
  font: inherit;
  color: inherit;
  cursor: pointer;

  font-family: var(--body-base-font-family);
  font-size: var(--body-base-font-size);
  font-weight: var(--body-base-font-weight);
  line-height: var(--body-base-line-height);
}

.more-menu__item.ds-menu__item--danger {
  color: var(--status-error-default);
}

.more-menu__item:disabled {
  color: var(--text-disabled);
  cursor: not-allowed;
}

.more-menu__item:disabled:hover {
  background: transparent;
}
</style>
