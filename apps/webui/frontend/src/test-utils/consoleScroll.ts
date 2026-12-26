/**
 * 策略控制台滚动几何测试接缝（spec #1169 S2 / #1173）。
 *
 * jsdom 不实现布局：元素的 `scrollHeight` / `clientHeight` 恒为 0、`scrollTop` 写入无效，
 * 因而无法验证 StrategyConsolePanel 的贴底跟随（距底 ≤ 24px）、用户上翻不抢滚动与加载更早
 * 一页的视口锚定（`scrollTop = 旧值 + ΔscrollHeight`）。本模块用 `Object.defineProperty`
 * 在 `Element.prototype` 上模拟日志滚动区几何：
 * - 仅对 `data-test="strategy-console-log"` 生效：`scrollHeight = 当前日志行数 × 40`、
 *   `clientHeight = 100`、`scrollTop` 存入 `WeakMap`（getter/setter 可读写）；
 * - 其余元素委托 jsdom 原始 descriptor（install 时从 `Element.prototype` 捕获），不影响其它组件。
 *
 * 为什么必须装在原型而不是逐元素：日志滚动区只在 `phase === 'ready'` 后才渲染；打开 / 切换 /
 * 重试首屏的「强制回底」（`scrollTop = scrollHeight`）发生在 ready 的同一次 DOM 更新之后，
 * 逐元素安装来不及观测首屏行为，且切换 / 重试会重建日志元素。
 *
 * 用法（各 spec 的 `beforeAll` / `afterAll`）：
 *   beforeAll(() => installConsoleScrollGeometry())
 *   afterAll(() => restoreConsoleScrollGeometry())
 * 安装幂等（重复 install 不覆盖首次捕获的原始 descriptor）；restore 用 install 时捕获的原始
 * descriptor 逐项精确还原，并清空捕获状态以便再次安装。
 */
export const CONSOLE_ROW_HEIGHT = 40
export const CONSOLE_CLIENT_HEIGHT = 100

interface RawScrollDescriptors {
  scrollTop?: PropertyDescriptor
  scrollHeight?: PropertyDescriptor
  clientHeight?: PropertyDescriptor
}

/** scrollTop 模拟值（按日志元素实例隔离） */
const scrollTopStore = new WeakMap<Element, number>()

/** install 时捕获的 jsdom 原始 descriptor；null = 当前未安装 */
let rawScrollDescriptors: RawScrollDescriptors | null = null

function isConsoleLogElement(el: Element): boolean {
  return el.getAttribute('data-test') === 'strategy-console-log'
}

function rawDescriptor(kind: keyof RawScrollDescriptors): PropertyDescriptor | undefined {
  return rawScrollDescriptors?.[kind]
}

function callRawGetter(descriptor: PropertyDescriptor | undefined, el: Element): number {
  const getter = descriptor?.get
  if (typeof getter !== 'function') return 0
  return (getter.call(el) as number | undefined) ?? 0
}

const consoleScrollHeightGetter = function (this: Element): number {
  if (!isConsoleLogElement(this)) return callRawGetter(rawDescriptor('scrollHeight'), this)
  return this.querySelectorAll('[data-test="strategy-console-item"]').length * CONSOLE_ROW_HEIGHT
} as unknown as () => number

const consoleClientHeightGetter = function (this: Element): number {
  if (!isConsoleLogElement(this)) return callRawGetter(rawDescriptor('clientHeight'), this)
  return CONSOLE_CLIENT_HEIGHT
} as unknown as () => number

const consoleScrollTopGetter = function (this: Element): number {
  if (!isConsoleLogElement(this)) return callRawGetter(rawDescriptor('scrollTop'), this)
  return scrollTopStore.get(this) ?? 0
} as unknown as () => number

const consoleScrollTopSetter = function (this: Element, value: number): void {
  if (!isConsoleLogElement(this)) {
    const setter = rawDescriptor('scrollTop')?.set
    if (typeof setter === 'function') setter.call(this, value)
    return
  }
  scrollTopStore.set(this, value)
} as unknown as (value: number) => void

/** 安装滚动几何模拟（幂等：已安装时保留首次捕获的原始 descriptor，不再覆盖） */
export function installConsoleScrollGeometry(): void {
  if (rawScrollDescriptors !== null) return
  rawScrollDescriptors = {
    scrollTop: Object.getOwnPropertyDescriptor(Element.prototype, 'scrollTop'),
    scrollHeight: Object.getOwnPropertyDescriptor(Element.prototype, 'scrollHeight'),
    clientHeight: Object.getOwnPropertyDescriptor(Element.prototype, 'clientHeight'),
  }
  Object.defineProperty(Element.prototype, 'scrollHeight', {
    configurable: true,
    get: consoleScrollHeightGetter,
  })
  Object.defineProperty(Element.prototype, 'clientHeight', {
    configurable: true,
    get: consoleClientHeightGetter,
  })
  Object.defineProperty(Element.prototype, 'scrollTop', {
    configurable: true,
    get: consoleScrollTopGetter,
    set: consoleScrollTopSetter,
  })
}

/** 还原 jsdom 原始 descriptor（用 install 时捕获的原始值；未安装时无操作） */
export function restoreConsoleScrollGeometry(): void {
  if (rawScrollDescriptors === null) return
  const descriptors = rawScrollDescriptors
  if (descriptors.scrollHeight) {
    Object.defineProperty(Element.prototype, 'scrollHeight', descriptors.scrollHeight)
  }
  if (descriptors.clientHeight) {
    Object.defineProperty(Element.prototype, 'clientHeight', descriptors.clientHeight)
  }
  if (descriptors.scrollTop) {
    Object.defineProperty(Element.prototype, 'scrollTop', descriptors.scrollTop)
  }
  rawScrollDescriptors = null
}
