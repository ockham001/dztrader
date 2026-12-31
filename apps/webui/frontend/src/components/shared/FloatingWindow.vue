<script setup lang="ts">
/**
 * 非模态浮窗（#552）——**基础设施组件**，不含任何业务内容：内容由调用方经默认 slot 传入。
 *
 * ## 非模态的定义（票面明确的三条，都是可选项里的必需品）
 *
 * 1. **无遮罩**：背后页面照常可见可点，不渲染任何覆盖层；
 * 2. **不锁 body 滚动**：不调用 `useScrollLock`（那是模态的语义）；
 * 3. **打开时不抢焦点**：不调用 `useFocusTrap`，不 `focus()` 任何元素。
 *
 * 因此语义上是 `role="dialog"` 但**不带** `aria-modal`——读屏软件据此知道「这是一个对话区，
 * 但背后的东西仍可操作」（票面 AC）。刻意不复用 `Modal.vue`：它的焦点陷阱是模态栈的单例，
 * 浮窗接进去会污染 Esc 语义（按一次关两层）与关闭时的焦点恢复。
 *
 * ## 形状（三端）
 *
 * 形态由 `useBreakpoint()` 的档位决定（`formForTier`）：
 *   - ≥lg：自由拖动浮窗，位置记忆；
 *   - md：浮窗 + 左右贴边吸附；
 *   - <md：底部面板，可上拉全屏 / 下滑收起，**不可自由拖动**。
 *
 * ## 可调尺寸（#1174，opt-in）
 *
 * `resizable` 默认 false（下单板等固定尺寸调用方不受影响）。开启后桌面 / 平板可拖右边缘、
 * 下边缘、右下角改尺寸（最小 360×320、最大视口 − 48），也可用手柄方向键微调；尺寸按窗口
 * scope + 视口档位记本机 localStorage（键 `<scope>:size:<tier>`）。手机底部面板即使开启也
 * 保持停靠 / 展开行为、不渲染缩放手柄；标题栏固定，内容区在可调形态下为裁掉溢出的 flex 列。
 *
 * ## 最大化 / 还原（#1313，opt-in）
 *
 * `maximizable` 默认 false（策略控制台 / 下单板不启用）。桌面 / 平板形态标题栏出现最大化
 * 按钮：最大化铺满视口（`left:0; top:0; width/height = 视口`），期间禁用拖动 / 缩放 /
 * 方向键；还原回到最大化前几何（位置 + 尺寸偏好），重置同时退出最大化；最大化状态按
 * scope + 档位记本机 localStorage（键 `<scope>:maximized:<tier>`）。手机底部面板不渲染
 * 最大化控件、也不读不写最大化记忆。
 *
 * ## 层级
 *
 * `.ds-floating-window` 的 z-index 登记在 `layout.css`（600）——高于侧栏 300 / 顶栏 90 /
 * 下拉 200–210，低于模态遮罩 1000 与 toast 9999。见 `DESIGN.md`「Non-modal floating window」。
 */
import { computed, onBeforeUnmount, onMounted, ref, watch } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import { useBreakpoint } from '@/composables/useBreakpoint'
import { useDrag } from '@/composables/useDrag'
import {
  FLOATING_WINDOW_DEFAULT_SIZE,
  FLOATING_WINDOW_STORAGE_PREFIX,
  defaultPosition,
  initialMaximized,
  initialPosition,
  initialSize,
  rememberMaximized,
  rememberPosition,
  rememberSize,
} from '@/composables/useFloatingWindow'
import { useViewportSize } from '@/composables/useViewportSize'
import { registerOverlay, type OverlayHandle } from '@/composables/overlayStack'
import {
  RESIZABLE_MIN_SIZE,
  clampToViewport,
  clampWindowSize,
  containWindow,
  dragOffset,
  formForTier,
  maximizedRect,
  sheetDropAction,
  sheetHeightFor,
  snapToEdges,
  type Point,
  type Rect,
  type Size,
} from '@/composables/floatingWindow'

const props = withDefaults(defineProps<{
  /**
   * 浮窗标题（可访问名来源）。`role="dialog"` 必须有可访问名，否则读屏只报「对话区」——
   * 用户不知道打开的是什么。
   */
  title: string
  /** 是否打开（v-model 由父组件持有，便于将来多个入口共用） */
  open: boolean
  /**
   * 浮窗尺寸（桌面/平板形态；手机是底部面板，尺寸由停靠态驱动）。
   * 不传 = 通用默认尺寸（#552）；下单板这类内容密度高的调用方可以传更紧凑的尺寸。
   */
  size?: Size // eslint-disable-line vue/require-default-prop -- 可选：不传即通用默认尺寸
  /**
   * 位置记忆的 localStorage 前缀（#1010）：多个浮窗共用本组件时传独立 scope，
   * 否则会互相覆盖同一份 `dzfloating:<tier>` 记忆。不传 = 默认 `dzfloating`（既有行为）。
   */
  storageScope?: string // eslint-disable-line vue/require-default-prop -- 可选：不传即通用前缀
  /**
   * 是否允许调尺寸（#1174）：opt-in 能力，默认 false（既有调用方保持固定尺寸）。
   * 手机底部面板形态下即使开启也不可调、不渲染缩放手柄。
   */
  resizable?: boolean // 可选：不传即不可调（默认 false，见 withDefaults）
  /**
   * 可调尺寸的最小宽高（#1313）：不传 = 通用最小值 `RESIZABLE_MIN_SIZE`（360×320）；
   * 文件工作区传 480×360。只在可调形态生效。
   */
  minSize?: Size // eslint-disable-line vue/require-default-prop -- 可选：不传即通用最小尺寸
  /**
   * 是否允许最大化 / 还原（#1313）：opt-in 能力，默认 false（策略控制台 / 下单板不渲染
   * 最大化控件、行为不变）。仅在桌面 / 平板形态启用，手机底部面板不渲染也不读写记忆。
   */
  maximizable?: boolean // 可选：不传即不启用（默认 false，见 withDefaults）
}>(), { resizable: false, maximizable: false })

const emit = defineEmits<{
  'update:open': [value: boolean]
  close: []
}>()

const { tier } = useBreakpoint()
const viewport = useViewportSize()

/** 形态：三端各自成立（桌面自由拖动 / 平板贴边 / 手机底部面板） */
const form = computed(() => formForTier(tier.value))

/** 最大化是否可用（#1313）：显式 opt-in 且处于桌面 / 平板形态（手机底部面板不启用） */
const maximizeEnabled = computed(() => props.maximizable && form.value !== 'bottom-sheet')

/** 是否处于最大化态（#1313）；手机档即使状态残留也不生效（`maximizedActive` 兜住） */
const isMaximized = ref(false)

/** 最大化仅桌面 / 平板生效：手机底部面板保持原有停靠 / 展开行为 */
const maximizedActive = computed(() => isMaximized.value && maximizeEnabled.value)

/** 手机形态禁止自由拖动（票面：底部面板不可自由拖动）；最大化时同样禁用拖动 */
const draggable = computed(() => form.value !== 'bottom-sheet' && !maximizedActive.value)

/** 默认尺寸：调用方可覆盖（#554 下单板用紧凑尺寸）；手机由面板高度驱动 */
const fallbackSize = computed<Size>(() => props.size ?? FLOATING_WINDOW_DEFAULT_SIZE)

/** 可调尺寸开关：显式 opt-in 且处于桌面 / 平板形态（手机底部面板保持现有停靠 / 展开行为） */
const resizeEnabled = computed(() => props.resizable && form.value !== 'bottom-sheet')

/** 可调尺寸的最小宽高（#1313）：调用方可覆盖；默认沿用 RESIZABLE_MIN_SIZE（360×320） */
const effectiveMinSize = computed<Size>(() => props.minSize ?? RESIZABLE_MIN_SIZE)

/** 缩放交互开关：最大化期间缩放手柄不渲染、键盘 / 指针缩放均不可用 */
const resizeInteractive = computed(() => resizeEnabled.value && !maximizedActive.value)

/**
 * 用户偏好的尺寸（#1174）：记住原始意图而不是「每次按视口夹紧后的结果」——否则视口先
 * 缩小再放大时会被上次的夹紧值粘住（默认 560×600 在 600 高视口夹成 552，回到高视口应回 600）。
 */
const preferredSize = ref<Size | null>(null)

/** 最大化前的几何快照（#1313）：还原回到位置 + 尺寸偏好；只在本次最大化周期内有效 */
const restorePos = ref<Point | null>(null)
const restoreSize = ref<Size | null>(null)

/** 浮窗自身尺寸：可调形态按当前视口夹紧，不可调形态保持既有固定尺寸 */
const selfSize = computed<Size>(() => {
  if (!resizeEnabled.value) return fallbackSize.value
  return clampWindowSize(preferredSize.value ?? fallbackSize.value, viewport.value, effectiveMinSize.value)
})

/** 位置记忆前缀：调用方传独立 scope 时隔离读写，缺省保持 `dzfloating` 不变 */
const positionStorageScope = computed<string | undefined>(() => {
  const scope = typeof props.storageScope === 'string' ? props.storageScope.trim() : ''
  return scope || FLOATING_WINDOW_STORAGE_PREFIX
})

/**
 * 首次打开时初始化尺寸偏好（#1174）：优先本档位尺寸记忆，否则默认尺寸。
 *
 * `initialSize` 返回未夹紧的原始偏好（记忆或默认）；显示尺寸在 `selfSize` 里按当前视口夹紧，
 * 视口变高后才能回到用户尺寸，而不是被上次的夹紧值粘住。
 */
function ensurePreferredSize(): void {
  if (!resizeEnabled.value || preferredSize.value !== null) return
  preferredSize.value = initialSize(tier.value, fallbackSize.value, positionStorageScope.value)
}

/** 当前左上角（视口坐标）。null = 还没定位（首帧），由 `ensurePosition` 补上 */
const pos = ref<Point | null>(null)

/** 底部面板停靠态（手机） */
const sheetSnap = ref<'collapsed' | 'expanded'>('collapsed')
/** 底部面板拖动中的进度（0=收起 1=展开）；null = 未在拖动 */
const sheetProgress = ref<number | null>(null)

/**
 * 把当前位置按形态规则收敛到合法范围（#552；#1174 可调窗口再叠加整窗不越界）。
 *
 * - `snap=false`：拖动 / 位置键盘微调途中只做夹紧（不触发平板贴边吸附）；
 * - 可调窗口（桌面 / 平板 `resizeEnabled`）：在既有 `clampToViewport` / `snapToEdges` 之后
 *   再经 `containWindow` 保证窗口四边不越出视口（AC「窗口不越界」）；固定尺寸调用方保持
 *   #552 的既有语义（至少 48px 可见即可），行为不变。
 */
function normalize(point: Point, options: { snap?: boolean } = {}): Point {
  const snap = options.snap ?? true
  const rect: Rect = { ...point, ...selfSize.value }
  const settled = snap && form.value === 'edge-snapped'
    ? snapToEdges(rect, viewport.value)
    : clampToViewport(rect, viewport.value)
  if (!resizeEnabled.value) return { x: settled.x, y: settled.y }
  const contained = containWindow(settled, viewport.value)
  return { x: contained.x, y: contained.y }
}

/** 首次定位：记忆位置优先，否则默认位置；再按当前形态收敛一次 */
function ensurePosition(): void {
  if (pos.value === null) {
    pos.value = normalize(
      initialPosition(tier.value, selfSize.value, viewport.value, positionStorageScope.value),
    )
    return
  }
  pos.value = normalize(pos.value)
}

// 打开时定位（含「关闭再打开，位置恢复」：pos 保留在上一次，normalize 只做夹紧）
watch(() => props.open, (isOpen) => {
  if (isOpen) {
    // 先初始化尺寸偏好，再按（可能已夹紧的）尺寸定位
    ensurePreferredSize()
    ensurePosition()
    // 最大化记忆按当前 scope + 档位读取；手机底部面板不读不写（保持底部面板）
    isMaximized.value = maximizeEnabled.value
      ? initialMaximized(tier.value, positionStorageScope.value)
      : false
    restorePos.value = null
    restoreSize.value = null
  }
}, { immediate: true })

// 窗口尺寸变化 / 跨断点换形态后重新夹紧：否则缩小窗口后浮窗可能整块落在视口外
watch([viewport, form], () => {
  if (!props.open) return
  if (!maximizeEnabled.value && isMaximized.value) {
    // 切到手机底部面板：退出最大化态但不写该档位记忆（手机档不记忆最大化；桌面档的
    // 最大化记忆保持原样，重新打开桌面档时仍按记忆恢复）
    isMaximized.value = false
    restorePos.value = null
    restoreSize.value = null
  }
  // 手机形态打开后旋转到桌面 / 平板时补上尺寸记忆读取；已初始化时是 no-op
  // （与位置记忆同口径：同一挂载实例跨档位不重读新档位记录，重新打开才按当前档位读取）
  ensurePreferredSize()
  ensurePosition()
})

// ---- 关闭顺序登记：让 Esc 只关最上层（模态与浮窗共用一条栈）----
//
// 同一条 watch 兼任**焦点归还**：焦点归还必须在 `open` 真的变 false 时做，而不是只在
// `requestClose()` 里做——父组件也可以直接关闭（宿主收到 `update:open`、或侧栏再点一次入口
// 走 `toggle()`），那条路径不经过 `requestClose()`，只挂在那里会让焦点照样掉到 body
// （审查实测）。这里统一成一个关闭入口。
let overlayHandle: OverlayHandle | null = null
watch(() => props.open, (isOpen, wasOpen) => {
  if (isOpen) {
    overlayHandle?.unregister()
    overlayHandle = registerOverlay()
    return
  }
  overlayHandle?.unregister()
  overlayHandle = null
  // 只在 true→false 的真实转换上归还焦点：immediate 首跑时 wasOpen 是 undefined，
  // 若无条件调用，挂载即「关闭」的实例会去动一次焦点（打开时不抢焦点的定义就破了）。
  if (wasOpen === true) restoreFocusOnClose()
}, { immediate: true })

// ---- Esc：只在本层是最上层时关闭自己 ----
//
// 监听挂在 **document** 上而不是浮窗根节点的 `@keydown`：浮窗是**非模态**的，打开时不抢
// 焦点（票面三条定义之一），因此焦点通常还在背后的页面里——挂在根节点上的处理器根本收不到
// 按键（事件冒泡的目标不是浮窗）。这不是「更保守的写法」，而是非模态语义的必然结果：
// 想听到 Esc 就必须在文档级听。
//
// 与 `Modal.vue` 同一形态（它也在 document 上听并用 isTopmost 判作用域），差别只在：
// 浮窗不进焦点陷阱栈，所以读的是 `overlayStack` 的会话顺序（见该文件「为什么顺序不按
// z-index 排」）。
function onKeydown(event: KeyboardEvent): void {
  if (event.key !== 'Escape') return
  if (!props.open) return
  if (!overlayHandle?.isTopmost()) return
  requestClose()
}

onMounted(() => {
  document.addEventListener('keydown', onKeydown)
})

onBeforeUnmount(() => {
  document.removeEventListener('keydown', onKeydown)
  // 卸载即关闭：漏掉这一步会让死令牌压在栈顶，下层浮层的 Esc 永久失效
  // （见 overlayStack 的调用方义务）。watch 的关闭分支不会在卸载时触发。
  overlayHandle?.unregister()
  overlayHandle = null
})

/**
 * 关闭前的焦点归属（#552 AC「关闭后焦点回到触发元素」）。
 *
 * 非模态不抢焦点，但用户**可能主动点进浮窗**（占位输入框、关闭按钮、重置按钮）。
 * 此时浮窗被 `v-if` 卸载，浏览器会把焦点丢给 `document.body`——键盘用户被抛回文档开头，
 * 要重按十几次 Tab 才能回侧栏入口。所以关闭时：焦点若仍在浮窗内，就归还给打开它的
 * 触发元素（没记录到就退回面板本身所在的宿主容器）。
 *
 * 与 `useFocusTrap.restoreFocus()` 是同一件事实的两种情形，但不共用一个实现：焦点陷阱的
 * 触发器捕获时机是「active 翻 true 的那一刻移动焦点」，而浮窗从不动焦点、无从捕获，
 * 只能在**用户真的把焦点放进来之后**记住来源（见 `onFocusIn`）。两者语义不同，不要合并。
 */
const rootEl = ref<HTMLElement | null>(null)
/** 焦点最近一次落在「浮窗外」的元素；浮窗内关闭时归还到这里 */
let focusBeforeEntry: HTMLElement | null = null

function onFocusIn(event: FocusEvent): void {
  const related = event.relatedTarget
  // 只有「从外部进入浮窗」才记来源；浮窗内部互相 Tab 不覆盖
  if (!(related instanceof HTMLElement) || rootEl.value?.contains(related)) return
  focusBeforeEntry = related
}

/** 若关闭时焦点在浮窗内，把它归还给进入前的元素（不可用时退回 body 上的首个可聚焦元素） */
function restoreFocusOnClose(): void {
  const active = document.activeElement
  const focusIsInside = active instanceof HTMLElement && rootEl.value?.contains(active) === true
  if (!focusIsInside) return

  const target = focusBeforeEntry
  focusBeforeEntry = null
  if (target && target.isConnected) {
    target.focus()
  }
  // 目标已不可用时不强行聚焦（避免把焦点胡乱丢给别的控件）：焦点落回 body，
  // 由用户下一次 Tab 从文档开头开始——这是浏览器默认行为，不算回归。
}

function requestClose(): void {
  // 焦点归还不在这里做：`open` 变 false 的 watch 是唯一关闭入口（父组件也可能直接关），
  // 两处都做会在同一次关闭里跑两遍、且第一遍看到的是「浮窗还没卸载」的中间态。
  emit('update:open', false)
  emit('close')
}

// ---- 拖动（桌面/平板）----
const dragOrigin = ref<Point | null>(null)
const dragStart = ref<Point | null>(null)

const drag = useDrag({
  onStart(event) {
    if (!pos.value) return
    dragOrigin.value = { x: event.clientX, y: event.clientY }
    dragStart.value = { ...pos.value }
  },
  onMove(pointer) {
    if (!dragOrigin.value || !dragStart.value) return
    // 用纯函数算偏移，与 floatingWindow.spec 断言的是同一份实现
    const offset = dragOffset(pointer, dragOrigin.value)
    const next: Point = {
      x: dragStart.value.x + offset.x,
      y: dragStart.value.y + offset.y,
    }
    // 拖动中实时夹紧：不允许把标题栏拖出视口（否则松手后用户找不到把手）
    pos.value = normalize(next, { snap: false })
  },
  onEnd() {
    dragOrigin.value = null
    dragStart.value = null
    if (!pos.value) return
    // 松手时按形态收敛并**记住位置**（票面：关闭再打开，位置恢复）
    const finalPoint = normalize(pos.value)
    pos.value = finalPoint
    if (draggable.value) {
      rememberPosition(tier.value, finalPoint, positionStorageScope.value)
    }
  },
}, draggable)

// ---- 缩放（#1174，仅 resizable 的桌面 / 平板形态）：Pointer Events + pointer capture ----
// 与位置拖动共用 `useDrag` 的事件生命周期：右边缘只改宽、下边缘只改高、右下角同时改宽高；
// 尺寸几何走 `clampWindowSize` 纯函数，位置始终按既有 `normalize`（含平板贴边吸附与整窗
// 不越界）收敛。**只有被拖轴会更新 / 写入偏好**——短视口下没拖的轴保留用户偏好（例如默认
// 高度 600 被视口夹成 552 时，拖右边缘只改宽，视口变高后高度仍能回到 600）。
type ResizeAxis = 'width' | 'height' | 'both'

const resizeAxis = ref<ResizeAxis | null>(null)
const resizeOrigin = ref<Point | null>(null)
/** 拖动开始时显示的尺寸（夹紧后）与用户偏好（未夹紧） */
const resizeStartDisplayed = ref<Size | null>(null)
const resizeStartPreferred = ref<Size | null>(null)
/** 本次按下是否真的产生了尺寸偏好变化（纯点击不写记忆） */
let resizeChanged = false

const resizeDrag = useDrag({
  onStart(event) {
    resizeOrigin.value = { x: event.clientX, y: event.clientY }
    resizeStartDisplayed.value = { ...selfSize.value }
    resizeStartPreferred.value = { ...(preferredSize.value ?? fallbackSize.value) }
    resizeChanged = false
  },
  onMove(pointer) {
    if (!resizeOrigin.value || !resizeStartDisplayed.value || !resizeStartPreferred.value
      || !resizeAxis.value) return
    const offset = dragOffset(pointer, resizeOrigin.value)
    const axis = resizeAxis.value
    const draggedX = (axis === 'width' || axis === 'both') && offset.x !== 0
    const draggedY = (axis === 'height' || axis === 'both') && offset.y !== 0
    // 未拖的轴沿用用户偏好（不被当前视口的夹紧值固化）；拖了的轴从当前显示尺寸起算，
    // 只夹绝对下限（不按视口上限固化偏好，自愈式夹紧留给 selfSize 显示层）。
    const nextPreferred: Size = {
      width: draggedX
        ? Math.max(effectiveMinSize.value.width, Math.round(resizeStartDisplayed.value.width + offset.x))
        : resizeStartPreferred.value.width,
      height: draggedY
        ? Math.max(effectiveMinSize.value.height, Math.round(resizeStartDisplayed.value.height + offset.y))
        : resizeStartPreferred.value.height,
    }
    if (nextPreferred.width !== resizeStartPreferred.value.width
      || nextPreferred.height !== resizeStartPreferred.value.height) {
      preferredSize.value = nextPreferred
      resizeChanged = true
    }
    // 尺寸变化后位置按既有夹紧规则重夹（平板贴边吸附也走这一条）
    if (pos.value) pos.value = normalize(pos.value)
  },
  onEnd() {
    resizeOrigin.value = null
    resizeStartDisplayed.value = null
    resizeStartPreferred.value = null
    resizeAxis.value = null
    const changed = resizeChanged
    resizeChanged = false
    // 纯点击（没有产生尺寸变化）不写记忆，也不改动位置记忆。
    if (!resizeEnabled.value || !changed || !preferredSize.value) return
    if (pos.value) {
      pos.value = normalize(pos.value)
      rememberPosition(tier.value, pos.value, positionStorageScope.value)
    }
    // 持久化未夹紧的用户偏好：短视口下被夹紧的轴不会把用户意图固化（视口变高后恢复）。
    rememberSize(tier.value, preferredSize.value, positionStorageScope.value)
  },
}, computed(() => resizeInteractive.value))

function onResizePointerDown(axis: ResizeAxis, event: PointerEvent): void {
  if (!resizeInteractive.value) return
  // 先记下当前把手对应的轴，再交给 useDrag（onStart 记录起点、onMove 读取该轴）
  resizeAxis.value = axis
  resizeDrag.onPointerDown(event)
}

// ---- 底部面板拖动（手机）：上拉展开 / 下滑收起 ----
const sheetDragOrigin = ref<number | null>(null)
const sheetDragStartProgress = ref(0)

/** 面板收起态高度（视口的一小部分，留出背后页面可见） */
const sheetCollapsedHeight = computed(() => Math.round(viewport.value.height * 0.45))
/** 面板展开态高度（几乎全屏，留出顶栏位置以便知道自己在哪个页面） */
const sheetExpandedHeight = computed(() => Math.round(viewport.value.height * 0.92))

/** 当前面板高度：拖动中用进度算，否则用停靠态 */
const sheetHeight = computed(() => {
  if (sheetProgress.value !== null) {
    return sheetHeightFor(sheetProgress.value, sheetCollapsedHeight.value, sheetExpandedHeight.value)
  }
  return sheetSnap.value === 'expanded' ? sheetExpandedHeight.value : sheetCollapsedHeight.value
})

const sheetDrag = useDrag({
  onStart(event) {
    sheetDragOrigin.value = event.clientY
    sheetDragStartProgress.value = sheetSnap.value === 'expanded' ? 1 : 0
  },
  onMove(pointer) {
    if (sheetDragOrigin.value === null) return
    // 向上拖动（clientY 减小）→ 面板变高 → 进度增大
    const delta = sheetDragOrigin.value - pointer.y
    const range = sheetExpandedHeight.value - sheetCollapsedHeight.value
    if (range <= 0) return
    // 进度**不夹到 0**：从收起态继续下滑时进度会变负，那一段正是「下滑关闭」的判据
    // （见 shouldCloseSheet）。夹到 0 会让关闭手势无法表达。
    sheetProgress.value = Math.min(1, sheetDragStartProgress.value + delta / range)
  },
  onEnd() {
    if (sheetProgress.value !== null) {
      const action = sheetDropAction(sheetProgress.value)
      if (action === 'close') {
        requestClose()
      } else {
        sheetSnap.value = action
      }
    }
    sheetProgress.value = null
    sheetDragOrigin.value = null
  },
}, computed(() => form.value === 'bottom-sheet'))

// ---- 键盘可达：纯键盘用户不能被一个只能鼠标拖动的窗口困住 ----
// 依据是**父票 #549 的 user story 70**（「拖动把手可以用键盘操作，**或至少提供位置重置入口**」），
// 不在 #552 票面正文里——本票把它当无障碍底线一并做掉。
// 两条都做：方向键微调（每次 10px，Shift 50px）满足前者，独立的重置按钮满足后者。
// 不引入全局快捷键：#549 拍板记录明确反对（浏览器可用的组合键有限，误触代价是真钱）。
const KEYBOARD_STEP = 10
const KEYBOARD_STEP_LARGE = 50

function onHandleKeydown(event: KeyboardEvent): void {
  if (!draggable.value || !pos.value) return
  const step = event.shiftKey ? KEYBOARD_STEP_LARGE : KEYBOARD_STEP
  let next: Point | null = null
  if (event.key === 'ArrowLeft') next = { x: pos.value.x - step, y: pos.value.y }
  else if (event.key === 'ArrowRight') next = { x: pos.value.x + step, y: pos.value.y }
  else if (event.key === 'ArrowUp') next = { x: pos.value.x, y: pos.value.y - step }
  else if (event.key === 'ArrowDown') next = { x: pos.value.x, y: pos.value.y + step }
  if (!next) return
  // 阻止方向键滚动背后的页面——焦点在把手上时方向键属于浮窗
  event.preventDefault()
  pos.value = normalize(next, { snap: false })
  rememberPosition(tier.value, pos.value, positionStorageScope.value)
}

/**
 * 缩放手柄的键盘等效（#1174）：沿对应轴 ±10px（Shift ±50px），夹紧后写回位置与尺寸记忆。
 * 与拖动同一口径：只改本次方向键对应的轴（横向键不碰高度偏好、纵向键不碰宽度偏好），
 * 写回未夹紧的用户偏好（显示层按视口夹紧）。
 */
function onResizeKeydown(event: KeyboardEvent, axis: ResizeAxis): void {
  if (!resizeInteractive.value) return
  const step = event.shiftKey ? KEYBOARD_STEP_LARGE : KEYBOARD_STEP
  let dx = 0
  let dy = 0
  if (event.key === 'ArrowLeft') dx = -step
  else if (event.key === 'ArrowRight') dx = step
  else if (event.key === 'ArrowUp') dy = -step
  else if (event.key === 'ArrowDown') dy = step
  else return
  // 按轴生效：右边缘只响应左右键、下边缘只响应上下键、右下角四向都响应；无关键不 preventDefault
  const horizontal = dx !== 0
  if (horizontal && axis === 'height') return
  if (!horizontal && axis === 'width') return
  event.preventDefault()
  const currentDisplayed = selfSize.value
  const currentPreferred = preferredSize.value ?? fallbackSize.value
  const nextPreferred: Size = {
    width: dx !== 0
      ? Math.max(effectiveMinSize.value.width, Math.round(currentDisplayed.width + dx))
      : currentPreferred.width,
    height: dy !== 0
      ? Math.max(effectiveMinSize.value.height, Math.round(currentDisplayed.height + dy))
      : currentPreferred.height,
  }
  preferredSize.value = nextPreferred
  if (!pos.value) pos.value = defaultPosition(selfSize.value, viewport.value)
  pos.value = normalize(pos.value)
  rememberPosition(tier.value, pos.value, positionStorageScope.value)
  rememberSize(tier.value, nextPreferred, positionStorageScope.value)
}

/** 位置重置入口：键盘用户被困在屏幕边缘时的兜底（票面要求的可发现路径之一） */
function resetPosition(): void {
  if (maximizeEnabled.value) {
    // 重置兼退出最大化并持久化非最大化态（重置写 '0'）；手机档不写最大化记忆
    isMaximized.value = false
    restorePos.value = null
    restoreSize.value = null
    rememberMaximized(tier.value, false, positionStorageScope.value)
  }
  if (resizeEnabled.value) {
    // 可调形态：「重置位置与尺寸」把尺寸恢复默认并写回未夹紧的默认偏好（短视口下重置
    // 不能把夹紧值固化），按显示尺寸把位置放回默认位置、两份记忆都写回——重置必须忽略
    // 记忆，否则等于什么都没做。
    preferredSize.value = fallbackSize.value
    pos.value = normalize(defaultPosition(selfSize.value, viewport.value))
    if (pos.value) {
      rememberPosition(tier.value, pos.value, positionStorageScope.value)
    }
    rememberSize(tier.value, fallbackSize.value, positionStorageScope.value)
    return
  }
  // 重置必须回到**默认位置**，不能走 initialPosition()——它优先读记忆位置，
  // 于是「重置」会还原到最后一次拖到的位置，等于什么都没做（审查实测）。
  const fallback = defaultPosition(selfSize.value, viewport.value)
  pos.value = normalize(fallback)
  if (draggable.value && pos.value) {
    // 把默认位置也写回记忆：用户显式重置过，下次打开就该在这里
    rememberPosition(tier.value, pos.value, positionStorageScope.value)
  }
}

/** 最大化 / 还原的几何切换（#1313）：最大化不动位置 / 尺寸记忆键，还原回到快照或回落记忆 */
function restoreFromMaximize(): void {
  isMaximized.value = false
  const savedPos = restorePos.value
  const savedSize = restoreSize.value
  restorePos.value = null
  restoreSize.value = null
  if (resizeEnabled.value) {
    if (savedSize) {
      preferredSize.value = { ...savedSize }
    } else {
      // 没有保存的前值（如打开时即处于最大化记忆）：回落到本档位尺寸记忆 / 默认尺寸
      preferredSize.value = null
      ensurePreferredSize()
    }
  }
  if (savedPos) {
    pos.value = normalize(savedPos)
  } else {
    // 没有保存的前值：回落到本档位位置记忆 / 默认位置
    pos.value = normalize(
      initialPosition(tier.value, selfSize.value, viewport.value, positionStorageScope.value),
    )
  }
}

/** 最大化按钮入口：opt-in + 桌面 / 平板形态；最大化前后都不写位置 / 尺寸记忆 */
function toggleMaximize(): void {
  if (!maximizeEnabled.value) return
  if (isMaximized.value) {
    restoreFromMaximize()
    rememberMaximized(tier.value, false, positionStorageScope.value)
    return
  }
  ensurePreferredSize()
  if (!pos.value) ensurePosition()
  if (!pos.value) return
  restorePos.value = { ...pos.value }
  restoreSize.value = { ...(preferredSize.value ?? fallbackSize.value) }
  isMaximized.value = true
  rememberMaximized(tier.value, true, positionStorageScope.value)
}

/** 浮窗的行内样式：位置与尺寸必须逐实例计算（不受 token 红线约束，见豁免注释） */
const paneStyle = computed(() => {
  if (form.value === 'bottom-sheet') {
    return { height: `${sheetHeight.value}px` }
  }
  if (maximizedActive.value) {
    // 最大化铺满视口（#1313）：位置贴原点、宽高跟随当前视口
    const rect = maximizedRect(viewport.value)
    return {
      left: `${rect.x}px`,
      top: `${rect.y}px`,
      width: `${rect.width}px`,
      height: `${rect.height}px`,
    }
  }
  if (!pos.value) return {}
  const base = {
    left: `${pos.value.x}px`,
    top: `${pos.value.y}px`,
    width: `${selfSize.value.width}px`,
  }
  // 仅可调形态写高度：不可调调用方（如下单板）保持既有固定尺寸，不引入高度内联
  if (resizeEnabled.value) return { ...base, height: `${selfSize.value.height}px` }
  return base
})

const rootClass = computed(() => [
  'ds-floating-window',
  `ds-floating-window--${form.value}`,
  {
    'is-open': props.open,
    'is-dragging': drag.isDragging(),
    'is-resizing': resizeDrag.isDragging(),
    'is-sheet-dragging': sheetProgress.value !== null,
    'is-resizable': resizeEnabled.value,
    'is-fill-body': props.resizable,
    'is-maximized': maximizedActive.value,
  },
])
</script>

<template>
  <!-- Teleport 到 body（#530 B1 同一口径）：浮窗必须脱离任何带 `backdrop-filter` / `transform`
       的祖先，否则 `position: fixed` 会以该祖先为包含块、被裁成一条窄带。挂到 body 也让
       它天然跨路由常驻（路由切换只换 #app 内的 router-view）。 -->
  <!-- 浮窗的位置/尺寸必须逐实例计算（拖动结果），因此是动态内联样式而非静态类。
       扫描器放行纯动态值（`:style="paneStyle"` 整体绑定），见 #346 的口径。 -->
  <Teleport to="body">
    <div
      v-if="open"
      ref="rootEl"
      :class="rootClass"
      :style="paneStyle"
      :data-maximized="maximizedActive ? 'true' : undefined"
      role="dialog"
      :aria-label="title"
      data-test="floating-window"
      @focusin="onFocusIn"
    >
      <!-- 标题栏是拖动把手：Pointer Events + pointer capture（见 useDrag 文件头）。
           键盘等效：把手本身可聚焦（tabindex=0）并响应方向键微调（onHandleKeydown）。
           `tabindex="0"` 不是装饰：裸 div 不可聚焦，keydown 只会从内部按钮冒泡上来，
           于是「按方向键移动浮窗」在真实浏览器里对纯键盘用户永远不可达（审查实测）。 -->
      <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 拖动把手不是可点击控件，click 语义不适用；键盘等效交互由把手自身的 keydown 方向键（tabindex=0 可聚焦）+ 独立的位置重置按钮提供 -->
      <div
        class="ds-floating-window__handle"
        :class="{ 'is-draggable': draggable }"
        :tabindex="draggable ? 0 : undefined"
        :aria-label="draggable ? '拖动浮窗（方向键移动）' : undefined"
        @pointerdown="drag.onPointerDown"
        @keydown="onHandleKeydown"
      >
        <span class="ds-floating-window__title">{{ title }}</span>
        <!-- data-no-drag：把手上的控件不启动拖动（useDrag 按这个属性跳过），
             否则点「关闭」会先被当成拖动起点、松手才触发 click，手感像卡住。 -->
        <button
          type="button"
          class="ds-floating-window__btn"
          :aria-label="resizeEnabled ? '重置浮窗位置与尺寸' : '重置浮窗位置'"
          :title="resizeEnabled ? '重置位置与尺寸' : '重置位置'"
          data-no-drag
          data-test="floating-window-reset"
          @click="resetPosition"
        >
          <Icon name="Refresh-2" :size="14" />
        </button>
        <button
          v-if="maximizeEnabled"
          type="button"
          class="ds-floating-window__btn"
          :aria-label="maximizedActive ? '还原浮窗' : '最大化浮窗'"
          :title="maximizedActive ? '还原' : '最大化'"
          :aria-pressed="maximizedActive ? 'true' : 'false'"
          data-no-drag
          data-test="floating-window-maximize"
          @click="toggleMaximize"
        >
          <Icon :name="maximizedActive ? 'arrow-minimize' : 'Expand'" :size="14" />
        </button>
        <button
          type="button"
          class="ds-floating-window__btn"
          aria-label="关闭浮窗"
          data-no-drag
          data-test="floating-window-close"
          @click="requestClose"
        >
          <Icon name="Close" :size="14" />
        </button>
      </div>

      <div class="ds-floating-window__body">
        <slot />
      </div>

      <!-- 缩放手柄（#1174）：仅 opt-in 的桌面 / 平板形态渲染；手机底部面板保持停靠 / 展开行为。
           拖动走 useDrag（Pointer Events + pointer capture）；键盘等效由手柄自身方向键提供
           （tabindex=0 可聚焦，右边缘只左右键、下边缘只上下键、右下角四向）。 -->
      <template v-if="resizeInteractive">
        <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 缩放手柄不是可点击控件，click 语义不适用；键盘等效交互由把手自身的 keydown 方向键（tabindex=0 可聚焦）提供 -->
        <div
          class="ds-floating-window__resize-handle ds-floating-window__resize-handle--right"
          data-test="floating-window-resize-right"
          tabindex="0"
          aria-label="调整浮窗宽度（左右方向键）"
          @pointerdown="onResizePointerDown('width', $event)"
          @keydown="onResizeKeydown($event, 'width')"
        ></div>
        <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 缩放手柄不是可点击控件，click 语义不适用；键盘等效交互由把手自身的 keydown 方向键（tabindex=0 可聚焦）提供 -->
        <div
          class="ds-floating-window__resize-handle ds-floating-window__resize-handle--bottom"
          data-test="floating-window-resize-bottom"
          tabindex="0"
          aria-label="调整浮窗高度（上下方向键）"
          @pointerdown="onResizePointerDown('height', $event)"
          @keydown="onResizeKeydown($event, 'height')"
        ></div>
        <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 缩放手柄不是可点击控件，click 语义不适用；键盘等效交互由把手自身的 keydown 方向键（tabindex=0 可聚焦）提供 -->
        <div
          class="ds-floating-window__resize-handle ds-floating-window__resize-handle--corner"
          data-test="floating-window-resize-corner"
          tabindex="0"
          aria-label="调整浮窗大小（方向键）"
          @pointerdown="onResizePointerDown('both', $event)"
          @keydown="onResizeKeydown($event, 'both')"
        ></div>
      </template>

      <!-- 手机形态的拖动条：上拉展开 / 下滑收起（不可自由拖动）。
           桌面/平板不渲染它——形态切换是唯一的入口，不给用户两个把手。 -->
      <div
        v-if="form === 'bottom-sheet'"
        class="ds-floating-window__sheet-grip"
        :class="{ 'is-expanded': sheetSnap === 'expanded' }"
        data-test="floating-window-grip"
        @pointerdown="sheetDrag.onPointerDown"
      >
        <span class="ds-floating-window__grip-bar" aria-hidden="true"></span>
      </div>
    </div>
  </Teleport>
</template>

<style scoped>
/* 浮窗本体：非模态——无遮罩、不锁滚动、打开不抢焦点（见文件头）。
   层级 600 高于侧栏 300 / 顶栏 90 / 下拉 200–210，低于模态遮罩 1000 与 toast 9999。
   position/inset/z-index 等**静态**定位声明在 assets/css/layout.css 的
   `.ds-floating-window`（布局属性归 CSS）；本 scoped 块只管视觉。 */
.ds-floating-window {
  display: flex;
  flex-direction: column;
  /* 浮层阴影走 --shadow-overlay（DESIGN.md：新浮层不跟随 --shadow-sm/lg/xl 三个遗留 token） */
  box-shadow: var(--shadow-overlay);
  background: var(--bg-elevated);
  border: var(--border-width-default) solid var(--border-neutral-l2);
  border-radius: var(--radius-12);
  color: var(--text-default);
  overflow: hidden;
}

/* 最大化铺满视口（#1313）：去圆角与边框，并解除桌面 / 平板形态的 max-width 视口留白上限，
   否则铺满视口的宽度会被 layout.css 的 `max-width: calc(100vw - 2 * --spacer-20)` 截回。 */
.ds-floating-window.is-maximized {
  max-width: none;
  border: none;
  border-radius: 0;
}

/* 拖动中禁用内部文本选择与过渡，避免「跟手」被 transition 拖慢 */
.ds-floating-window.is-dragging {
  transition: none;
  user-select: none;
}

/* 缩放中同样禁用文本选择与过渡（与拖动一致） */
.ds-floating-window.is-resizing {
  transition: none;
  user-select: none;
}

.ds-floating-window__handle {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: var(--spacer-8) var(--spacer-12);
  border-bottom: var(--border-width-default) solid var(--border-neutral-l1);
  /* 触摸目标 ≥44px（平板形态要求）：高度不足时由 min-height 撑住 */
  min-height: var(--spacer-40);
  flex-shrink: 0;
}

.ds-floating-window__handle.is-draggable {
  cursor: move;
  /* 拖动时整页不反蓝；Pointer Events 已 preventDefault 掉选择，这条兜住双击等路径 */
  touch-action: none;
}

.ds-floating-window__title {
  flex: 1;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
}

.ds-floating-window__btn {
  flex-shrink: 0;
  display: inline-flex;
  align-items: center;
  justify-content: center;
  /* 44px 触摸目标（平板/手机形态）；桌面看起来偏大但保证三端一致可点 */
  width: var(--spacer-40);
  height: var(--spacer-40);
  background: transparent;
  border: none;
  border-radius: var(--radius-8);
  color: var(--icon-secondary);
  cursor: pointer;
  transition: background-color 120ms cubic-bezier(.2, 0, 0, 1), color 120ms cubic-bezier(.2, 0, 0, 1);
}

.ds-floating-window__btn:hover {
  background: var(--bg-overlay-l2);
  color: var(--icon-default);
}

.ds-floating-window__body {
  flex: 1;
  min-height: 0;
  overflow-y: auto;
  padding: var(--spacer-12);
}

/* 可调尺寸调用方（#1174）：内容区改成裁掉溢出的 flex 列，由内部面板自己滚动
   （标题栏固定、日志区自适应、输入区固定底部）。桌面 / 平板可拖；手机底部面板不可拖，但
   同样需要铺满停靠高度——否则面板的 flex 布局在块级 body 下失效、日志不再内部滚动。
   不可调调用方（下单板等）保持既有 body 行为。 */
.ds-floating-window.is-fill-body .ds-floating-window__body {
  display: flex;
  flex-direction: column;
  overflow: hidden;
}

/* 缩放手柄（#1174）：根内绝对定位；尺寸只用 token，不引入字面 px。
   右边缘手柄宽 --spacer-8(10px) 小于标题栏右侧 padding --spacer-12(14px)，不会盖住关闭 /
   重置按钮，因此可以贯穿整条右边缘（不留顶部死区）。 */
.ds-floating-window__resize-handle {
  position: absolute;
  touch-action: none;
}

.ds-floating-window__resize-handle--right {
  top: 0;
  right: 0;
  bottom: 0;
  width: var(--spacer-8);
  cursor: ew-resize;
}

.ds-floating-window__resize-handle--bottom {
  right: 0;
  bottom: 0;
  left: 0;
  height: var(--spacer-8);
  cursor: ns-resize;
}

.ds-floating-window__resize-handle--corner {
  right: 0;
  bottom: 0;
  width: var(--spacer-12);
  height: var(--spacer-12);
  cursor: nwse-resize;
}

.ds-floating-window__resize-handle:focus-visible {
  outline: var(--border-width-focus) solid var(--border-focus);
  outline-offset: calc(var(--border-width-focus) * -1);
}

/* 平板 / 手机触摸主指针：缩放手柄命中区抬到 ≥44px（视觉仍是透明细条），
   右边缘下移让开标题栏（padding 10×2 + 44 按钮 + 1px 边框 ≈ --spacer-64）；
   精细指针（桌面鼠标）保持 10–14px 细条。 */
@media (pointer: coarse) {
  .ds-floating-window__resize-handle--right {
    top: var(--spacer-64);
    width: var(--spacer-40);
  }

  .ds-floating-window__resize-handle--bottom {
    height: var(--spacer-40);
  }

  .ds-floating-window__resize-handle--corner {
    width: var(--spacer-40);
    height: var(--spacer-40);
  }
}

/* 手机形态的拖动条（只在底部面板渲染） */
.ds-floating-window__sheet-grip {
  flex-shrink: 0;
  display: flex;
  align-items: center;
  justify-content: center;
  min-height: var(--spacer-40);
  cursor: grab;
  touch-action: none;
}

.ds-floating-window__sheet-grip:active {
  cursor: grabbing;
}

.ds-floating-window__grip-bar {
  width: var(--spacer-32);
  height: var(--border-width-focus);
  border-radius: var(--radius-full);
  background: var(--border-neutral-l3);
}

.is-sheet-dragging .ds-floating-window__sheet-grip {
  cursor: grabbing;
}
</style>
