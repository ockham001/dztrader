/**
 * 测试用**视口桩**（`matchMedia` 的最小可编程实现，#854 / #858；#1075 扩展宽高条件与动态切换）。
 *
 * jsdom 没有 `matchMedia`，而 `composables/useBreakpoint` 在 setup 期就调 `window.matchMedia`——
 * 任何挂载「含窄屏行为分支」组件的 spec 不装桩都会直接抛错（`matchMedia is not a function`）。
 * 装一个可编程的桩才能让窄屏档**真的生效**，而不是像 2013 那代实现那样用 `@media` 规则文本做
 * 间接断言（CSS 是否生效无法验证）。
 *
 * #1075：数据浏览页的顺序加载条件与布局同条件 `(max-width: 1024px), (max-height: 600px)`，
 * 因此桩必须应答宽 / 高四个方向与逗号 OR / `and` AND，并支持 `setSize` 动态切换——
 * 否则「宽→窄 / 窄→宽」切换只能靠重新挂载，验证不到 change 监听。
 *
 * 放在 `src/test-utils/` 而不是某个组件的 `__tests__/` 下：消费方既包括各列表 tab 的 spec，也包括
 * 整页壳（`views/__tests__/TradingDataView.spec.ts`，它 `v-show` 挂载全部 tab）。多份逐字副本就是
 * 同一事实多处定义（与 `clipboard.ts` / `exportTestHelpers.ts` / `styleRuleBody.ts` 同一理由）。
 */
import { vi } from 'vitest'

/**
 * 视口控制器（`installViewport` 的返回值）：动态改尺寸并触发 `change` 监听。
 */
export interface ViewportController {
  /** 更新模拟视口尺寸；`height` 缺省沿用当前高度（默认 768，> 600） */
  setSize(width: number, height?: number): void
}

/** 视口查询的一个合取项（`(min-width: Npx)` 等） */
interface ViewportClause {
  minWidth?: number
  maxWidth?: number
  minHeight?: number
  maxHeight?: number
}

/** 查询原文 → OR 分支列表（每项是若干 `and` 条件的合取）；空列表 = 无法解析（按 false） */
function parseViewportQuery(query: string): ViewportClause[] {
  const clauses: ViewportClause[] = []
  for (const rawClause of query.split(',')) {
    const clause: ViewportClause = {}
    let valid = true
    for (const rawPart of rawClause.trim().split(/\s+and\s+/i)) {
      const match = /^\(\s*(min-width|max-width|min-height|max-height)\s*:\s*([0-9.]+)px\s*\)$/
        .exec(rawPart.trim())
      if (!match) {
        valid = false
        break
      }
      const value = Number.parseFloat(match[2]!)
      if (match[1] === 'min-width') clause.minWidth = value
      else if (match[1] === 'max-width') clause.maxWidth = value
      else if (match[1] === 'min-height') clause.minHeight = value
      else clause.maxHeight = value
    }
    if (valid && Object.keys(clause).length > 0) clauses.push(clause)
  }
  // 合取项为空 = 无法解析的查询（如 `(prefers-color-scheme: dark)`）：不命中，保留 #854 既有行为
  return clauses
}

/**
 * 把当前视口（宽度 + 高度，默认 768）装成一个可编程 `matchMedia` 桩。
 *
 * 应答 `min-width` / `max-width` / `min-height` / `max-height`（边界按 ≥ / ≤），支持逗号 OR
 * 与 `and` AND；`useBreakpoint` 的 `min-width` 查询与数据浏览器的
 * `(max-width: 1024px), (max-height: 600px)` 共用同一实现。每次 `matchMedia` 调用返回独立
 * MQL 对象；`setSize` 时命中状态变化的 MQL 触发 `change` 回调 `{ matches, media }`。
 *
 * 每次调用都重新 `stubGlobal`，因此同一用例内可以先宽屏挂载、再 `installViewport(500)`
 * 后重新挂载来断言窄屏行为；恢复由 `vi.unstubAllGlobals()` 负责（放 afterEach）。
 */
export function installViewport(width: number, height = 768): ViewportController {
  let currentWidth = width
  let currentHeight = height

  const matchesQuery = (query: string): boolean => {
    const clauses = parseViewportQuery(query)
    return clauses.some((clause) => {
      if (clause.minWidth !== undefined && currentWidth < clause.minWidth) return false
      if (clause.maxWidth !== undefined && currentWidth > clause.maxWidth) return false
      if (clause.minHeight !== undefined && currentHeight < clause.minHeight) return false
      if (clause.maxHeight !== undefined && currentHeight > clause.maxHeight) return false
      return true
    })
  }

  type ChangeListener = (event: { matches: boolean; media: string }) => void
  interface MqlRecord {
    query: string
    listeners: Set<ChangeListener>
  }
  const records = new Set<MqlRecord>()

  vi.stubGlobal('matchMedia', (query: string) => {
    const record: MqlRecord = { query, listeners: new Set() }
    records.add(record)
    return {
      get matches(): boolean {
        return matchesQuery(query)
      },
      media: query,
      onchange: null,
      addListener: (listener: ChangeListener) => {
        record.listeners.add(listener)
      },
      removeListener: (listener: ChangeListener) => {
        record.listeners.delete(listener)
      },
      addEventListener: (_type: string, listener: ChangeListener) => {
        record.listeners.add(listener)
      },
      removeEventListener: (_type: string, listener: ChangeListener) => {
        record.listeners.delete(listener)
      },
      dispatchEvent: () => false,
    }
  })

  return {
    setSize(nextWidth: number, nextHeight = currentHeight): void {
      const before = new Map<MqlRecord, boolean>()
      for (const record of records) before.set(record, matchesQuery(record.query))
      currentWidth = nextWidth
      currentHeight = nextHeight
      for (const record of records) {
        const next = matchesQuery(record.query)
        if (before.get(record) === next) continue
        const event = { matches: next, media: record.query }
        for (const listener of [...record.listeners]) listener(event)
      }
    },
  }
}

/**
 * 触底自动加载的 `IntersectionObserver` 控制器（`installIntersectionObserver` 的返回值）。
 */
export interface IntersectionObserverController {
  /** 让所有已 observe 目标以 `isIntersecting` 触发一次回调（默认 true） */
  trigger(isIntersecting?: boolean): void
  /** 仍在观察中的观察者构造参数（含 rootMargin；供断言「约一屏」取 px 等） */
  observedOptions(): IntersectionObserverInit[]
}

interface FakeObserverRecord {
  callback: IntersectionObserverCallback
  observed: Set<Element>
  options: IntersectionObserverInit
}

/**
 * 最小 `IntersectionObserver` 桩（#1075 顺序加载触底哨兵）。
 *
 * jsdom 没有 `IntersectionObserver`；测试只需断言「哨兵进入视口 → 触发下一页请求」，
 * 因此仅记录 observe 目标与回调，由用例经 `trigger` 手动驱动。`unobserve` / `disconnect`
 * / `takeRecords` 保留基本语义（组件卸载或切回桌面后旧的观察者不再收到回调）。
 * 恢复由 `vi.unstubAllGlobals()` 负责（放 afterEach）。
 */
export function installIntersectionObserver(): IntersectionObserverController {
  const observers = new Set<FakeObserverRecord>()

  class StubIntersectionObserver {
    readonly root: Element | Document | null
    readonly rootMargin: string
    readonly thresholds: ReadonlyArray<number> = [0]
    private readonly record: FakeObserverRecord

    constructor(callback: IntersectionObserverCallback, options?: IntersectionObserverInit) {
      this.record = { callback, observed: new Set(), options: options ?? {} }
      observers.add(this.record)
      this.root = options?.root ?? null
      this.rootMargin = options?.rootMargin ?? '0px'
    }

    observe(target: Element): void {
      this.record.observed.add(target)
    }

    unobserve(target: Element): void {
      this.record.observed.delete(target)
    }

    disconnect(): void {
      this.record.observed.clear()
      observers.delete(this.record)
    }

    takeRecords(): IntersectionObserverEntry[] {
      return []
    }
  }

  vi.stubGlobal('IntersectionObserver', StubIntersectionObserver)

  return {
    trigger(isIntersecting = true): void {
      for (const record of [...observers]) {
        if (record.observed.size === 0) continue
        const entries = [...record.observed].map(target => ({
          isIntersecting,
          target,
          intersectionRatio: isIntersecting ? 1 : 0,
          boundingClientRect: target.getBoundingClientRect(),
          intersectionRect: target.getBoundingClientRect(),
          rootBounds: null,
          time: 0,
        }))
        record.callback(entries, {} as IntersectionObserver)
      }
    },
    observedOptions(): IntersectionObserverInit[] {
      return [...observers].map(record => record.options)
    },
  }
}
