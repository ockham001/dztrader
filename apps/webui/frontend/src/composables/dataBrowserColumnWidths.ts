// 数据浏览器列宽的**薄兼容层**（#734 数据查询页 → #793 交易数据页 → #1175 共享列宽引擎）：
// 保留旧导出面服务数据查询页（`views/DataView.vue`），但**纯函数测量 / 规范化 / 截断判定**
// 的唯一实现已迁到 `composables/columnWidthEngine.ts`——本模块只剩薄委托与旧持久化 composable。
//
// ## 现状（#1175 / ADR 0095）
// - `clampColumnWidth` 委托引擎 `clampColumnWidthOverride`（覆盖区间 64–1200）；
// - `autoColumnWidth` 委托引擎 `adaptiveColumnWidth`（无行数据：表头 + 主键徽标 + 类型基线，
//   夹 64–640）；旧 `headerTextWidth` / `COLUMN_BASE_WIDTHS` 等重复实现已删除；
// - 交易数据页五表与仪表盘资金 / 委托两表**不消费本模块的持久化**（走 `useTableColumnState`
//   的列状态对象，经共享引擎 `useColumnWidths`）；它们只经 re-export 拿常量（覆盖范围）——
//   #1175 起仪表盘直接从引擎导入，交易数据页旧 import 仍指向本模块（同一份常量）；
// - **剩余旧实现**：`useTableColumnWidths` 持久化（旧全局键 `dztrader:data-browser:column-widths:v1`，
//   无用户隔离）仍只服务数据查询页，待 #1178：数据浏览器迁入共享引擎（页面标识
//   `data-browser:<表名>`、按用户隔离本地存储）后旧键与旧 composable 退役，不迁移旧数据。
//
// ## 容器无关
// 本模块不读 DOM、不依赖 store，输入是当前页面标识 ref，列元数据由调用点在
// `widthOf(column)` / `columnWidthStyle(column)` 里逐列传入；事件处理只改内存状态；
// localStorage 通过参数注入，单元测试无需挂载组件。

import type { CSSProperties, Ref } from 'vue'
import { computed, ref } from 'vue'
import {
  COLUMN_WIDTH_OVERRIDE_MAX,
  COLUMN_WIDTH_OVERRIDE_MIN,
  COLUMN_WIDTH_STEP as ENGINE_COLUMN_WIDTH_STEP,
  adaptiveColumnWidth,
  clampColumnWidthOverride,
} from './columnWidthEngine'
import type { ColumnWidthKind } from './columnWidthEngine'

export type { ColumnWidthKind }

/**
 * localStorage 键（带版本号：列宽口径变更时升版本，旧键自然失效，不做迁移）。
 *
 * 字面量里的 `data-browser` 是 #734 的历史命名：本模块从数据查询页抽成两页共用后**保留原键名**；
 * #1175 起它只剩数据浏览器一个消费方，**目标口径**（ADR 0095 / #1178）是随迁入共享引擎退役，
 * 旧数据不迁移。
 */
export const COLUMN_WIDTHS_STORAGE_KEY = 'dztrader:data-browser:column-widths:v1'

/** 列宽下限（覆盖区间，与共享引擎同一常量：64px） */
export const COLUMN_MIN_WIDTH = COLUMN_WIDTH_OVERRIDE_MIN
/** 列宽上限（覆盖区间，与共享引擎同一常量：1200px） */
export const COLUMN_MAX_WIDTH = COLUMN_WIDTH_OVERRIDE_MAX
/** 键盘微调步长（ArrowLeft / ArrowRight），无障碍等价入口（共享引擎 16px） */
export const COLUMN_WIDTH_STEP = ENGINE_COLUMN_WIDTH_STEP

/** 主键徽标「主键」的额外宽度（数据查询页专有：表头旁多一个徽标） */
const PK_BADGE_WIDTH = 28

/**
 * 列宽推导的输入：**与具体页面无关**的列元数据。
 *
 * `id` 是持久化身份（数据查询页 = DB 列名；交易数据页 = 列 key），`label` 是表头文本
 * （参与默认宽度计算，保证长表头默认不截断）。
 */
export interface TableColumnWidthSpec {
  /** 列身份 = 持久化的列名（页面内唯一） */
  id: string
  /** 表头文本（中文标签 / DB 列名） */
  label: string
  /** 列类型（决定缺省最小宽） */
  kind: ColumnWidthKind
  /** 主键徽标（只有数据查询页有；缺省 false） */
  primaryKey?: boolean
}

/** 「页面 → 列名 → 宽度」的本地覆盖（只在用户拖拽/键盘微调后出现） */
export type ColumnWidthOverrides = Record<string, Record<string, number>>

/** localStorage 的最小读写接口（测试注入桩；默认用 window.localStorage） */
export type ColumnWidthStorage = Pick<Storage, 'getItem' | 'setItem' | 'removeItem'>

/** 宽度收窄到合法覆盖区间（64–1200）并取整（非法值回落到下限） */
export function clampColumnWidth(value: number): number {
  return clampColumnWidthOverride(value)
}

/**
 * 默认（自适应）列宽：委托共享引擎 `adaptiveColumnWidth`（无行数据 = 表头 + 主键徽标 +
 * 类型基线，夹 64–640）。数据查询页不按行内容测量（#1178 迁入引擎时统一处理）。
 */
export function autoColumnWidth(column: TableColumnWidthSpec): number {
  return adaptiveColumnWidth(
    {
      key: column.id,
      label: column.label,
      kind: column.kind,
      extraHeaderWidth: column.primaryKey ? PK_BADGE_WIDTH : 0,
    },
    [],
  )
}

/** 默认 storage：浏览器/jsdom 里是 localStorage，不可用（SSR / 隐私模式抛错）时返回 null */
function defaultStorage(): ColumnWidthStorage | null {
  try {
    return typeof localStorage === 'undefined' ? null : localStorage
  } catch {
    return null
  }
}

/**
 * 读取本地覆盖：坏 JSON / 非法结构 / 非数字宽度全部丢弃（持久化数据不可信，宁缺勿错）。
 * 读失败（storage 抛错）按「没有任何覆盖」处理。
 */
export function loadColumnWidthOverrides(
  storage: ColumnWidthStorage | null = defaultStorage(),
): ColumnWidthOverrides {
  if (storage === null) return {}
  let raw: string | null
  try {
    raw = storage.getItem(COLUMN_WIDTHS_STORAGE_KEY)
  } catch {
    return {}
  }
  if (raw === null || raw === '') return {}
  let parsed: unknown
  try {
    parsed = JSON.parse(raw)
  } catch {
    return {}
  }
  if (typeof parsed !== 'object' || parsed === null || Array.isArray(parsed)) return {}
  const overrides: ColumnWidthOverrides = {}
  for (const [page, widths] of Object.entries(parsed as Record<string, unknown>)) {
    if (typeof widths !== 'object' || widths === null || Array.isArray(widths)) continue
    const entry: Record<string, number> = {}
    for (const [column, width] of Object.entries(widths as Record<string, unknown>)) {
      if (typeof width !== 'number' || !Number.isFinite(width)) continue
      entry[column] = clampColumnWidthOverride(width)
    }
    if (Object.keys(entry).length > 0) overrides[page] = entry
  }
  return overrides
}

/** 写入本地覆盖；全空时删除存储键。写失败（配额满 / 隐私模式）只影响持久化，不影响本次会话 */
export function saveColumnWidthOverrides(
  overrides: ColumnWidthOverrides,
  storage: ColumnWidthStorage | null = defaultStorage(),
): void {
  if (storage === null) return
  try {
    if (Object.keys(overrides).length === 0) {
      storage.removeItem(COLUMN_WIDTHS_STORAGE_KEY)
      return
    }
    storage.setItem(COLUMN_WIDTHS_STORAGE_KEY, JSON.stringify(overrides))
  } catch {
    // 持久化是尽力而为：本次会话的拖拽结果仍然生效（内存状态已更新）
  }
}

/** 组合式函数的输入：当前页面标识（数据查询页 = 表名；旧交易数据页 `trading-data:<tab>` 已迁出） */
export interface TableColumnWidthsOptions {
  /** 页面标识：持久化的第一级键（页面之间互不串台） */
  pageId: Ref<string>
  /** 可选注入（单测用）；缺省 = window.localStorage */
  storage?: ColumnWidthStorage | null
}

/** 拖拽会话：起点 X 与起点宽度（mousemove 只做差值，不累乘） */
interface ResizeSession {
  page: string
  column: string
  startX: number
  startWidth: number
}

/**
 * 数据浏览器列宽组合式函数（旧键 / 旧持久化，待 #1178 迁入共享引擎后退役）：
 * `widthOf` / `columnWidthStyle` 供模板消费，`startResize` / `nudgeWidth` /
 * `resetColumnWidths` 是三个改宽入口，`hasOverrides` 驱动「重置列宽」按钮的禁用态。
 *
 * 拖拽监听挂在 window 上（鼠标移出表头后仍跟手），鼠标抬起即解除；`dispose()` 由视图在
 * 组件卸载前调用，避免拉宽到一半离开页面留下全局监听。
 */
export function useTableColumnWidths(options: TableColumnWidthsOptions) {
  const storage = options.storage === undefined ? defaultStorage() : options.storage
  const overrides = ref<ColumnWidthOverrides>(loadColumnWidthOverrides(storage))
  /** 是否正在拖拽（视图据此切换光标、禁掉文本选择） */
  const isResizing = ref(false)

  let session: ResizeSession | null = null

  /** 某列当前宽度：本地覆盖优先，否则默认自适应 */
  function widthOf(column: TableColumnWidthSpec): number {
    const saved = overrides.value[options.pageId.value]?.[column.id]
    return saved === undefined ? autoColumnWidth(column) : clampColumnWidth(saved)
  }

  /** 列宽 style：模板各处（表头 / 数据行）共用，避免各拼一次 `...px` */
  function columnWidthStyle(column: TableColumnWidthSpec): CSSProperties {
    return { width: `${widthOf(column)}px` }
  }

  /** 当前页面是否有本地覆盖（「重置列宽」按钮的禁用依据） */
  const hasOverrides = computed<boolean>(() => {
    const page = options.pageId.value
    return Object.keys(overrides.value[page] ?? {}).length > 0
  })

  /**
   * 落盘：**写前重读 storage，只替换当前页面标识的条目**。
   *
   * 同一个键下按页面标识分条，单个实例也可能为多个页面写（`DataView` 切换表名时 `pageId`
   * 是个 ref，前后是不同的页面标识）：如果直接把内存快照整份写回，后一次写入会用它载入时的
   * 旧快照覆盖别的页面刚写的列宽——表现为「拖了两个表的列宽，刷新后只剩最后一个」。因此这里以
   * storage 的最新内容为基底做单页合并。
   */
  function persist(): void {
    const page = options.pageId.value
    const stored = loadColumnWidthOverrides(storage)
    const current = overrides.value[page]
    if (current === undefined || Object.keys(current).length === 0) delete stored[page]
    else stored[page] = current
    overrides.value = stored
    saveColumnWidthOverrides(overrides.value, storage)
  }

  /** 写一列的覆盖（只在内存里；持久化由 persist 在事件结束时做） */
  function applyWidth(page: string, column: string, width: number): void {
    overrides.value = {
      ...overrides.value,
      [page]: { ...(overrides.value[page] ?? {}), [column]: clampColumnWidth(width) },
    }
  }

  function handleMouseMove(event: MouseEvent): void {
    if (session === null) return
    event.preventDefault()
    applyWidth(session.page, session.column, session.startWidth + (event.clientX - session.startX))
  }

  function handleMouseUp(): void {
    if (session === null) return
    const { page, column } = session
    session = null
    isResizing.value = false
    removeWindowListeners()
    // 纯点击（没有移动）且该列原本无覆盖时不落存储：避免留下一条等于默认值的记录
    if (overrides.value[page]?.[column] !== undefined) persist()
  }

  function addWindowListeners(): void {
    window.addEventListener('mousemove', handleMouseMove)
    window.addEventListener('mouseup', handleMouseUp)
  }

  function removeWindowListeners(): void {
    window.removeEventListener('mousemove', handleMouseMove)
    window.removeEventListener('mouseup', handleMouseUp)
  }

  /** 表头列边界按下：开始拖拽（`preventDefault` 防止拖选文本，`stopPropagation` 防止触发表头排序） */
  function startResize(event: MouseEvent, column: TableColumnWidthSpec): void {
    if (event.button !== 0) return
    event.preventDefault()
    event.stopPropagation()
    session = {
      page: options.pageId.value,
      column: column.id,
      startX: event.clientX,
      startWidth: widthOf(column),
    }
    isResizing.value = true
    addWindowListeners()
  }

  /**
   * 键盘微调：ArrowLeft 收窄 / ArrowRight 加宽（拖拽的无障碍等价入口）。
   * 只处理这两个键，其余键返回 false 表示未消费（由调用点决定是否继续处理）。
   */
  function nudgeWidth(event: KeyboardEvent, column: TableColumnWidthSpec): boolean {
    const delta = event.key === 'ArrowLeft'
      ? -COLUMN_WIDTH_STEP
      : event.key === 'ArrowRight' ? COLUMN_WIDTH_STEP : 0
    if (delta === 0) return false
    event.preventDefault()
    applyWidth(options.pageId.value, column.id, widthOf(column) + delta)
    persist()
    return true
  }

  /** 重置当前页面的列宽覆盖：回到默认自适应并立即持久化（#734 AC6） */
  function resetColumnWidths(): void {
    const page = options.pageId.value
    if (overrides.value[page] === undefined) return
    const next = { ...overrides.value }
    delete next[page]
    overrides.value = next
    persist()
  }

  /** 视图卸载前调用：结束半途的拖拽、解除全局监听 */
  function dispose(): void {
    session = null
    isResizing.value = false
    removeWindowListeners()
  }

  return {
    widthOf,
    columnWidthStyle,
    hasOverrides,
    isResizing,
    startResize,
    nudgeWidth,
    resetColumnWidths,
    dispose,
  }
}
