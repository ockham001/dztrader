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
 * 菜单用 `position: fixed` + 按触发器 rect 计算定位：调用方（交易账户卡片行、策略文件
 * 工作区行等）位于 `overflow` 容器（如 `.ds-table-card`）内，绝对定位的下拉会被裁切。定位值逐实例
 * 计算后经由 computed `:style` 绑定（不是静态字面量）；#1380 增强：
 * - 靠底边时向上翻转（先量菜单高度，下方放不下且上方更宽裕 → 放到触发器上方）；
 * - 水平 / 垂直都夹在视口内（8px 边距）；窗口 resize / 滚动时重新计算；
 * - 菜单项可选图标（共享 `Icon`，装饰性 `aria-hidden`）与分隔线（`role="separator"`，
 *   非 menuitem、不进入键盘焦点序列）；触发按钮 `aria-controls` 指向菜单 id；
 * - 焦点归还语义保持不变：选择项与 Esc 归还触发按钮；点击外部 / Tab 收起不抢焦点。
 *
 * 菜单项 `disabled` 仍展示（供用户看到不可用原因：原生 `disabled` + `title`），点击不发出
 * `select`、不关闭菜单。
 */
import { computed, nextTick, onBeforeUnmount, onMounted, ref, useId } from 'vue'
import Icon from './Icon.vue'

export interface MoreMenuItem {
  /** 稳定业务键（父组件据此分派动作） */
  key: string
  label: string
  /** 可选菜单项图标名（`public/icons/builtin/<Name>.svg`，大小写精确） */
  icon?: string
  /** 不可用（仍展示；`title` 承载可读原因） */
  disabled?: boolean
  /** 可读原因 / 动作说明（悬停与读屏可用） */
  title?: string
  /** 危险动作（红字） */
  danger?: boolean
  /** 在该项之前渲染一条 `role="separator"` 分隔线（首项忽略；不进入菜单项焦点序列） */
  separatorBefore?: boolean
  /** 可选自定义 data-test（缺省 `more-menu-item-<key>`；#1381 工作区工具栏菜单沿用既有入口 test id） */
  testId?: string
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
  /** 触发按钮附加 `data-entry-path`（行级测试定位用；可选） */
  triggerEntryPath?: string
}>(), {
  ariaLabel: '更多操作',
  triggerTitle: '',
  menuAriaLabel: '更多操作',
  triggerTestId: 'more-menu-trigger',
  triggerEntryPath: undefined,
})

const emit = defineEmits<{
  select: [key: string]
}>()

const open = ref(false)
const rootEl = ref<HTMLElement | null>(null)
const triggerEl = ref<HTMLButtonElement | null>(null)
const menuEl = ref<HTMLElement | null>(null)
const menuId = `more-menu-${useId()}`
const position = ref({ top: 0, left: 0 })

/** 菜单与视口边缘的最小间距（px） */
const VIEWPORT_MARGIN = 8
/** 菜单与触发按钮之间的间距（px） */
const TRIGGER_GAP = 4

const menuStyle = computed(() => ({
  top: `${position.value.top}px`,
  left: `${position.value.left}px`,
}))

function updatePosition(): void {
  const trigger = triggerEl.value
  const menu = menuEl.value
  const rect = trigger?.getBoundingClientRect()
  if (!rect) return
  const viewportWidth = typeof window !== 'undefined' ? window.innerWidth : 0
  const viewportHeight = typeof window !== 'undefined' ? window.innerHeight : 0
  const menuRect = menu?.getBoundingClientRect()
  const menuWidth = menuRect?.width ?? menu?.offsetWidth ?? 0
  const menuHeight = menuRect?.height ?? menu?.offsetHeight ?? 0

  // 水平：默认与触发按钮右缘对齐；随后夹在 [margin, 视口宽 − margin − 菜单宽]
  const maxLeft = Math.max(VIEWPORT_MARGIN, viewportWidth - VIEWPORT_MARGIN - menuWidth)
  const left = Math.min(Math.max(rect.right - menuWidth, VIEWPORT_MARGIN), maxLeft)

  // 垂直：默认在触发按钮下方；下方放不下且上方更宽裕时向上翻转；最终夹在视口内
  const belowTop = rect.bottom + TRIGGER_GAP
  const spaceBelow = viewportHeight - rect.bottom - TRIGGER_GAP - VIEWPORT_MARGIN
  const spaceAbove = rect.top - TRIGGER_GAP - VIEWPORT_MARGIN
  let top = belowTop
  if (menuHeight > 0 && spaceBelow < menuHeight && spaceAbove > spaceBelow) {
    top = rect.top - TRIGGER_GAP - menuHeight
  }
  const maxTop = Math.max(VIEWPORT_MARGIN, viewportHeight - VIEWPORT_MARGIN - menuHeight)
  top = Math.min(Math.max(top, VIEWPORT_MARGIN), maxTop)

  position.value = {
    top: Math.round(top),
    left: Math.round(left),
  }
}

let viewportListenersAttached = false

function attachViewportListeners(): void {
  if (viewportListenersAttached || typeof window === 'undefined') return
  viewportListenersAttached = true
  window.addEventListener('resize', updatePosition)
  window.addEventListener('scroll', updatePosition, true)
}

function detachViewportListeners(): void {
  if (!viewportListenersAttached || typeof window === 'undefined') return
  viewportListenersAttached = false
  window.removeEventListener('resize', updatePosition)
  window.removeEventListener('scroll', updatePosition, true)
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
  attachViewportListeners()
  await nextTick()
  // v-if 渲染后菜单才有真实宽高：此时重新测量并做向上翻转 / 视口夹紧
  updatePosition()
  if (focus === 'first') focusEnabledItem(0)
  else if (focus === 'last') focusEnabledItem(-1)
}

function closeMenu(restoreFocus = false): void {
  if (!open.value) return
  open.value = false
  detachViewportListeners()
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
  detachViewportListeners()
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
      :aria-controls="menuId"
      :data-test="props.triggerTestId"
      :data-entry-path="props.triggerEntryPath"
      @click.stop="toggle"
      @keydown="onTriggerKeydown"
    >
      <Icon name="More" :size="14" />
    </button>
    <div
      v-if="open"
      :id="menuId"
      ref="menuEl"
      class="ds-menu more-menu__menu"
      role="menu"
      :aria-label="props.menuAriaLabel"
      :style="menuStyle"
    >
      <template v-for="(item, index) in props.items" :key="item.key">
        <div
          v-if="item.separatorBefore === true && index > 0"
          class="more-menu__separator"
          role="separator"
        ></div>
        <button
          type="button"
          role="menuitem"
          class="ds-menu__item more-menu__item"
          :class="{ 'ds-menu__item--danger': item.danger === true }"
          :disabled="item.disabled === true"
          :aria-disabled="item.disabled === true ? 'true' : undefined"
          :title="item.title || undefined"
          :data-test="item.testId ?? `more-menu-item-${item.key}`"
          @click.stop="selectItem(item)"
          @keydown="onItemKeydown"
        >
          <span
            v-if="item.icon"
            class="more-menu__item-icon"
            aria-hidden="true"
          >
            <Icon :name="item.icon" :size="14" />
          </span>
          <span class="more-menu__item-label">{{ item.label }}</span>
        </button>
      </template>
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

.more-menu__item-icon {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  flex-shrink: 0;
  color: var(--icon-secondary);
}

.more-menu__item.ds-menu__item--danger .more-menu__item-icon {
  color: var(--status-error-default);
}

.more-menu__item-label {
  min-width: 0;
}

.more-menu__separator {
  height: 1px;
  margin: var(--spacer-4) 0;
  background: var(--border-neutral-l1);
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

/* #1380：触屏粗指针 44px 最小命中区（触发器复用 .ds-btn coarse 但在此显式声明本组件几何） */
@media (pointer: coarse) {
  .more-menu__trigger {
    min-width: 44px;
    min-height: 44px;
  }

  .more-menu__item {
    min-height: 44px;
  }
}
</style>
