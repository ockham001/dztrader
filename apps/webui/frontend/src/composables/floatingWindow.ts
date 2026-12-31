/**
 * 非模态浮窗的**纯逻辑层**（#552）：几何夹紧、贴边吸附、三端形态、位置记忆。
 * #1174 追加可调尺寸的纯几何、尺寸记忆键与存储解析（与位置记忆同形但键位独立）；
 * #1313 追加调用方自定义最小尺寸、最大化几何与最大化状态记忆键 / 解析。
 *
 * 全部是纯函数 / 纯对象，不碰 DOM、不碰 Vue、不读写 localStorage——组件只负责把
 * pointer 事件换算成参数再调这里。这样「拖到屏幕外」「窗口缩小后浮窗消失」「手机变底部面板」
 * 这些真实世界里只在特定窗口尺寸下复现的缺陷，都能在 jsdom 里逐条断言。
 *
 * ## 三端形态的分档与 `useBreakpoint` 的关系
 *
 * 断点值本身**不在这里重新定义**：调用方从 `useBreakpoint()` 拿 `tier`，本文件只把档位
 * 翻译成形态（`formForTier`）。断点数值的唯一真相源仍是 `useBreakpoint.ts` 的 `BREAKPOINTS`
 * 与 `layout.css` 的 `@media`（双源对齐，白名单测试 machine-enforce）。
 */

/** 浮窗形态：桌面自由拖动 / 平板贴边吸附 / 手机底部面板 */
export type FloatingForm = 'floating' | 'edge-snapped' | 'bottom-sheet'

/**
 * 与 `useBreakpoint` 的 `ViewportTier` 同名同序。
 *
 * 刻意**不** import 那份类型：本文件的定位是「不依赖任何 Vue/组件模块的纯逻辑层」，
 * 引入 `useBreakpoint` 的类型会把 Vue 拖进本模块的类型图。同一事实的漂移由编译器兜住——
 * 调用点是 `formForTier(tier.value)`，若 `BREAKPOINTS` 新增档位，`ViewportTier` 就不再可赋给
 * 本类型，`vue-tsc` 立刻报错。所以这里不需要运行时断言，也不需要注释里的「防漂移」承诺。
 */
export type FloatingTier = 'base' | 'sm' | 'md' | 'lg' | 'xl'

/** 浮窗左上角坐标（视口坐标系，CSS px） */
export interface Point {
  x: number
  y: number
}

/** 视口尺寸 */
export interface Size {
  width: number
  height: number
}

/** 浮窗自身尺寸 */
export interface Rect extends Point, Size {}

/**
 * 可调尺寸的视口留白（#1174）：窗口宽高上限 = 视口 − 48。
 *
 * 与 `MIN_VISIBLE_EDGE` 语义独立：后者管「拖出屏幕时至少留多少可见」，这里管「缩放到最大时
 * 与视口边缘的间距」。数值同为 48 只是巧合，不要合并成一个常量。
 * CSS 侧 `layout.css` 的 `.ds-floating-window--floating` 另有 `max-width: calc(100vw - 2 *
 * var(--spacer-20))`（= 视口 − 48）作为横向天花板兜住非可调调用方与亚像素误差；两边数值
 * 刻意保持一致（TS 负责按档位/视口精确夹紧与持久化，CSS 只兜底）。
 */
export const WINDOW_VIEWPORT_MARGIN = 48

/**
 * 可调尺寸的最小宽高（#1174）：小于下限的拖动 / 键盘结果被抬到下限。
 * 视口比它还小时由 `clampWindowSize` 让上限优先（窗口绝不越出视口）。
 */
export const RESIZABLE_MIN_SIZE: Size = { width: 360, height: 320 }

/**
 * 把窗口尺寸夹进合法范围（#1174；#1313 追加调用方自定义最小尺寸）。
 *
 * 宽高各自独立：上限 = `max(0, 视口 − WINDOW_VIEWPORT_MARGIN)`；下限 = `min(最小尺寸, 上限)`。
 * 视口比最小尺寸还小时下限被压到上限（不越界优先）。结果取整像素（拖动 / 缩放产生的浮点
 * 像素不落进存储与内联样式）；NaN 回落下限。
 *
 * `minSize` 默认沿用 `RESIZABLE_MIN_SIZE`（360×320，策略控制台）；文件工作区可传 480×360。
 */
export function clampWindowSize(
  size: Size,
  viewport: Size,
  minSize: Size = RESIZABLE_MIN_SIZE,
): Size {
  return {
    width: clampWindowExtent(size.width, minSize.width, viewport.width),
    height: clampWindowExtent(size.height, minSize.height, viewport.height),
  }
}

function clampWindowExtent(value: number, minSize: number, viewportExtent: number): number {
  const max = Math.max(0, viewportExtent - WINDOW_VIEWPORT_MARGIN)
  const min = Math.min(minSize, max)
  const rounded = Math.round(value)
  if (Number.isNaN(rounded)) return min
  return Math.min(Math.max(rounded, min), max)
}

/**
 * 指针下方浮窗内偏移：拖动时必须保持「抓住的那一点」不动，否则浮窗会瞬移到指针中心。
 */
export function dragOffset(pointer: Point, origin: Point): Point {
  return { x: pointer.x - origin.x, y: pointer.y - origin.y }
}

/**
 * 把浮窗夹回可见区域。
 *
 * 两条必须同时成立：
 *   1. **至少一角留在视口内**——浮窗不能被整块拖出屏幕（否则用户既看不到也点不到标题栏，
 *      只能靠刷新页面找回来）；
 *   2. 不能把标题栏推到**视口上沿之上**——标题栏是唯一的拖动把手与关闭按钮所在，
 *      推到上面等于把出口藏起来。
 *
 * 第 2 条的例外是**浮窗比视口还高**（窄屏 + 浏览器地址栏吃掉高度）：此时 `y` 只能取 0，
 * 让顶部对齐视口上沿，剩余内容在下方溢出——这比「标题栏在视口外」可恢复。
 *
 * 左右方向同理：浮窗比视口宽时贴左，至少保证拖动把手与左半边控件可点。
 *
 * @param rect 期望位置与浮窗尺寸
 * @param viewport 当前视口尺寸（`window.innerWidth` / `innerHeight`）
 */
export function clampToViewport(rect: Rect, viewport: Size): Rect {
  // 保证至少这一部分留在视口内，避免「整块在外」时用户无从找回。
  // 取 min(自身宽度, 一个可用把手的最小宽度)：窄浮窗时用自身宽度即可完全可见。
  const keepVisibleX = Math.min(rect.width, MIN_VISIBLE_EDGE)
  const keepVisibleY = Math.min(rect.height, MIN_VISIBLE_EDGE)

  const minX = -rect.width + keepVisibleX
  const maxX = viewport.width - keepVisibleX
  // 上沿不给负值：标题栏是唯一的拖动把手与关闭按钮所在（见文档第 2 条）
  const minY = 0
  const maxY = viewport.height - keepVisibleY

  const x = clampNumber(rect.x, minX, maxX)
  // 视口比浮窗矮时 maxY 可能小于 minY：此时贴顶（minY 优先），剩余内容向下溢出
  const y = clampNumber(rect.y, minY, Math.max(minY, maxY))

  return { x, y, width: rect.width, height: rect.height }
}

/**
 * 把整块窗口夹进视口（#1174 可调窗口的「窗口不越界」）。
 *
 * 与 `clampToViewport` 的分工：后者是 #552 的既有拖动语义（允许至少 48px 留在视口内即可，
 * 方便把浮窗挪到边上）；本函数是更严格的整窗约束——位置与尺寸都保证窗口四边落在
 * `[0, 视口]` 内。只在可调窗口（`resizable` 的桌面 / 平板形态）上叠加，不改既有固定浮窗行为。
 */
export function containWindow(rect: Rect, viewport: Size): Rect {
  const x = clampNumber(rect.x, 0, Math.max(0, viewport.width - rect.width))
  const y = clampNumber(rect.y, 0, Math.max(0, viewport.height - rect.height))
  return { ...rect, x, y }
}

/**
 * 保证至少留出这么多像素的浮窗在视口内。
 *
 * 取值同时覆盖两件事：抓得住标题栏拖动（~40px），以及看到关闭按钮（在标题栏右端，
 * 需要浮窗右侧有内容）；48 是这两者与既有 44px 触摸目标档位的共同下限。
 */
export const MIN_VISIBLE_EDGE = 48

function clampNumber(value: number, min: number, max: number): number {
  if (Number.isNaN(value)) return min
  return Math.min(Math.max(value, min), max)
}

/** 贴边吸附的触发距离（距视口边小于它即吸附）；取 24px，小于常见浮窗内边距之和 */
export const SNAP_DISTANCE = 24

/**
 * 平板形态的**贴边吸附**：靠近左/右边缘时吸到边，否则保持原位（只夹紧，不吸附）。
 *
 * 只吸左右、不吸上下：上下吸附会把浮窗钉在视口顶部/底部，与「可自由拖动」的手感冲突，
 * 且底部在手机上已经是面板形态的地盘。
 */
export function snapToEdges(rect: Rect, viewport: Size): Rect {
  const clamped = clampToViewport(rect, viewport)
  const margin = FLOATING_MARGIN

  let x = clamped.x
  if (x <= SNAP_DISTANCE) {
    x = margin
  } else if (x + clamped.width >= viewport.width - SNAP_DISTANCE) {
    x = viewport.width - clamped.width - margin
  }
  // 吸附后可能落到视口外（浮窗比视口宽时），再夹一次保证不越界
  return { ...clamped, x: clampNumber(x, 0, Math.max(0, viewport.width - clamped.width)) }
}

/** 浮窗与视口边缘的最小间距（自由拖动形态下也用它兜底「贴边但不贴死」） */
export const FLOATING_MARGIN = 8

/**
 * 把档位翻译成形态（#552 三端）：
 *   - `base` / `sm`（< md=768）：**底部面板**——窄屏上浮窗会遮住半屏还拖不动，改为可上拉全屏、
 *     下滑关闭的面板；
 *   - `md`（768–1023）：浮窗 + **贴边吸附**（平板手持，吸边让内容不被手指挡住，
 *     触摸目标另由 44px 档兜住）；
 *   - `lg` / `xl`（≥1024）：自由拖动。
 */
export function formForTier(tier: FloatingTier): FloatingForm {
  if (tier === 'base' || tier === 'sm') return 'bottom-sheet'
  if (tier === 'md') return 'edge-snapped'
  return 'floating'
}

/**
 * 最大化状态的几何（#1313）：铺满当前视口（左上角贴视口原点）。
 *
 * 与 `clampWindowSize` 的「最大视口 − 48」独立：后者是可调窗口的普通尺寸上限，
 * 最大化是 opt-in 的专注模式，铺满整个视口、不留边距。
 */
export function maximizedRect(viewport: Size): Rect {
  return { x: 0, y: 0, width: viewport.width, height: viewport.height }
}

/**
 * 位置记忆的**档位键**。
 *
 * 票面要求「按窗口尺寸档位存，不做跨设备同步」。这里存的是**档位**（`base`/`sm`/`md`/`lg`/`xl`），
 * 不是折叠成三态形态——两者看似等价，但档位是更细也更忠实的一档：浮窗的合法坐标范围由
 * 视口尺寸决定，`lg` 与 `xl` 的记忆位置在窄屏下必须靠夹紧兜住而不是靠「共用一条记录」；
 * 分开存则每个档位都记得自己那档的合法位置，换档回去时手感是连续的。
 *
 * 手机面板（`base`/`sm`）实际上不落位置（面板高度由停靠态决定，没有 free 坐标可记），
 * 键照样给全，读不到就走默认值——不为此加分支。
 */
export function positionKeyFor(tier: FloatingTier, storageKeyPrefix: string): string {
  return `${storageKeyPrefix}:${tier}`
}

/**
 * 尺寸记忆的**档位键**（#1174）。
 *
 * 沿用位置记忆的 scope + 视口档位规则，但键位独立（`:size:` 段）以免尺寸与位置互相覆盖：
 * 两者是不同的记忆面，位置可以只记坐标、尺寸只记宽高，混在一个键里会让任一方写入冲掉另一方。
 * 手机面板不写尺寸（由停靠态决定），键照样给全、读不到走默认——与位置记忆同一口径。
 */
export function sizeKeyFor(tier: FloatingTier, storageKeyPrefix: string): string {
  return `${storageKeyPrefix}:size:${tier}`
}

/**
 * 最大化状态记忆的**档位键**（#1313）。
 *
 * 沿用位置 / 尺寸记忆的 scope + 视口档位规则，键位独立（`:maximized:` 段），避免最大化
 * 状态写入时冲掉位置或尺寸记忆；手机档（`base`/`sm`）不读不写，键照样给全。
 */
export function maximizedKeyFor(tier: FloatingTier, storageKeyPrefix: string): string {
  return `${storageKeyPrefix}:maximized:${tier}`
}

/**
 * 解析已存最大化状态（#1313）：仅 `'1'` 为 true，其余（null / 空 / 脏值）一律 false，
 * 不抛异常——localStorage 可能被手改成任意文本。
 */
export function parseStoredMaximized(raw: string | null): boolean {
  return raw === '1'
}

/** 序列化最大化状态（与 `parseStoredMaximized` 成对）：`'1'` / `'0'` */
export function serializeStoredMaximized(maximized: boolean): string {
  return maximized ? '1' : '0'
}

/** localStorage 里存的原始形态（可能是历史版本残留 / 手改过的脏值） */
export interface StoredPosition {
  x: number
  y: number
}

/** 解析 JSON 数字对（位置 / 尺寸共用的严格校验；脏值一律 null，不抛异常） */
function parseStoredNumberPair(
  raw: string | null,
  firstKey: string,
  secondKey: string,
): { first: number; second: number } | null {
  if (!raw) return null
  try {
    const parsed: unknown = JSON.parse(raw)
    if (typeof parsed !== 'object' || parsed === null) return null
    const candidate = parsed as Record<string, unknown>
    const first = candidate[firstKey]
    const second = candidate[secondKey]
    if (typeof first !== 'number' || typeof second !== 'number') return null
    if (!Number.isFinite(first) || !Number.isFinite(second)) return null
    return { first, second }
  } catch {
    return null
  }
}

/** 序列化 JSON 数字对（只存整数像素，避免无意义的小数） */
function serializeStoredNumberPair(
  firstKey: string,
  first: number,
  secondKey: string,
  second: number,
): string {
  return JSON.stringify({ [firstKey]: Math.round(first), [secondKey]: Math.round(second) })
}

/**
 * 解析已存位置。任何不可信输入都返回 null（回落到默认位置），**不抛异常**：
 * localStorage 可能被用户在 DevTools 里改成任意文本，抛错会让浮窗打不开。
 */
export function parseStoredPosition(raw: string | null): StoredPosition | null {
  const pair = parseStoredNumberPair(raw, 'x', 'y')
  return pair ? { x: pair.first, y: pair.second } : null
}

/** 序列化位置（与 `parseStoredPosition` 成对；只存整数像素，避免无意义的小数） */
export function serializePosition(point: StoredPosition): string {
  return serializeStoredNumberPair('x', point.x, 'y', point.y)
}

/** localStorage 里存的尺寸原始形态（可能是历史残留 / 手改过的脏值） */
export interface StoredSize {
  width: number
  height: number
}

/**
 * 解析已存尺寸。与 `parseStoredPosition` 同形：任何不可信输入（脏 JSON / 缺字段 / 非数字 /
 * 非有限数 / 非对象）都返回 null（回落到默认尺寸），**不抛异常**。
 */
export function parseStoredSize(raw: string | null): StoredSize | null {
  const pair = parseStoredNumberPair(raw, 'width', 'height')
  return pair ? { width: pair.first, height: pair.second } : null
}

/** 序列化尺寸（与 `parseStoredSize` 成对；只存整数像素，避免无意义的小数） */
export function serializeStoredSize(size: StoredSize): string {
  return serializeStoredNumberPair('width', size.width, 'height', size.height)
}

/**
 * 默认位置：**水平居中、靠上**（用户 2026-12-01 在 8081 验收时选定）。
 *
 * 为什么不是右上角：默认位置只在**第一次**打开时可见（之后由位置记忆接管），它的作用是
 * 让用户第一眼看到浮窗并知道它能拖。右上角贴着顶栏与滚动条，容易与 toast（右下）争位置；
 * 居中偏上落在页面主体上方，最容易被注意到，也不挡左下角的操作区。
 *
 * `y` 取视口高度的 12%（而非固定像素）：小视口下不会被顶栏吃掉，大屏下也不会显空旷。
 * 单位是视口坐标，最终仍由 `clampToViewport` 兜住「浮窗比视口还大」的情形。
 */
export function defaultPosition(rect: Size, viewport: Size): Point {
  return {
    x: Math.max(0, (viewport.width - rect.width) / 2),
    y: Math.max(FLOATING_MARGIN, Math.round(viewport.height * 0.12)),
  }
}

/**
 * 底部面板的**竖向进度 → 高度**映射（手机形态）。
 *
 * 面板有两个停靠高度：收起态（`collapsedHeight`）与展开态（`expandedHeight`，通常接近全屏）。
 * 拖动过程中面板高度在两者之间连续变化，松手后吸附到最近的一侧——上拉超过中点即全屏，
 * 下滑超过中点即收起。
 *
 * `progress` 为 0 = 收起态，1 = 展开态；调用方通常用「手指位移 / 两态高度差」算出。
 */
export function sheetHeightFor(progress: number, collapsedHeight: number, expandedHeight: number): number {
  const p = clampNumber(progress, 0, 1)
  return collapsedHeight + (expandedHeight - collapsedHeight) * p
}

/** 底部面板停靠后的形态 */
export type SheetSnap = 'collapsed' | 'expanded'

/**
 * 松手时吸附到哪一侧：过中点即展开，否则收起。
 *
 * 注意「收起」**不等于**「关闭」：收起态仍是可见的面板（露出标题栏与部分内容），
 * 关闭是另一个手势与判定（见 `shouldCloseSheet`）。
 */
export function sheetSnapFor(progress: number): SheetSnap {
  return clampNumber(progress, 0, 1) >= 0.5 ? 'expanded' : 'collapsed'
}

/**
 * 下滑是否**关闭**面板（票面 AC「下滑关闭」）。
 *
 * 判定依据是**从收起态继续往下拖的距离**（而不是「面板变得很矮就关」）：
 * 用户从展开态往下拖是「想收回去」，只有已经处于收起态、还继续下滑超过阈值才表达
 * 「不要了、关掉」。混为一谈会让「收回去继续看背后的表」变成误关，丢掉面板里正在填的内容。
 *
 * 进度以「收起态 = 0」为基线：从收起态起拖时进度一旦为负，负得越多就是下滑得越远。
 * 展开态起拖的基线偏移由调用方在拖动开始时吸收（`sheetDragStartProgress` 取 0 或 1），
 * 因此本函数只需一个参数。
 */
export function shouldCloseSheet(progress: number): boolean {
  return -progress >= SHEET_CLOSE_OVERSHOOT
}

/**
 * 收起态之下再下滑多少（进度单位）即视为关闭。
 *
 * 取 0.25 而不是更小的值：面板两态高度差通常在 300–500px，0.25 对应约 75–125px 的
 * 额外下滑——足以与「拖动中手抖」区分开，又不至于让用户滑半天关不掉。
 */
export const SHEET_CLOSE_OVERSHOOT = 0.25

/**
 * 由拖动结束时的进度换算「下一步动作」：展开 / 收起 / 关闭。
 *
 * 三态而不是两态，是因为收起态与关闭是两个不同结果（见 `shouldCloseSheet`）。
 */
export function sheetDropAction(progress: number): SheetSnap | 'close' {
  if (shouldCloseSheet(progress)) return 'close'
  return sheetSnapFor(progress)
}
