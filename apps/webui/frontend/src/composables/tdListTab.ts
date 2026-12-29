/**
 * 交易列表 tab 的**共用交互逻辑**（委托 tab 与成交 tab 是同一交互的两份渲染配置）。
 *
 * 与 `createTdListStore` 同一条理由（#248 设计 §4.1 / 冻结取舍 5）：账户筛选、视口位置判定、
 * 底部预取、气泡回顶这些行为在委托与成交之间**逐字相同**，差别只有「哪一份 store」。复制
 * 两份实现会让一侧的修复悄悄漏掉另一侧。
 *
 * 各 tab 交互函数只依赖 store 的**公开面**（不 import 具体 store），因此两份配置共用它时不会
 * 互相耦合。唯一的例外是列设置胶水 {@link useTdColumnSettings}（#858）：它需要一个全局 toast
 * 回执来承载「恢复默认」的撤销入口，因此 import 了全局 toast store——那是 UI 呈现面，不与任何
 * 列表 store 的配置语义耦合。
 *
 * 另一份共用胶水是列宽截断判定 {@link createTdCellTitle}（#1176）：五表的数据单元格 `title`
 * 都用它，保证「截断才给全文」在同一次字体口径下判定，不各写一份。
 */
import { ref } from 'vue'
import type { Ref } from 'vue'
import { useToastStore } from '@/stores/toast'
import type { TdListStoreView } from './tdListStore'
import type { ColumnWidthKind } from './columnWidthEngine'
import type { TableColumnStateController } from './useTableColumnState'
import { TRADING_COLUMN_CELL_FONT, columnTextTruncated } from './columnWidthEngine'
import type { ColumnTextMeasure } from './columnWidthEngine'

/**
 * tab 渲染所需的 store 公开面：直接由工厂的公开 API 派生（Pinia setup store 会把 ref 解包
 * 成普通值，{@link TdListStoreView} 就表达这个形变）。不手写第二份字段清单——否则工厂
 * 加/改名时组件会静默漂移。
 *
 * 只取**与行类型无关**的字段（`rows` 由组件直接读 store，不在共用逻辑里）；`resetAndReload`
 * 收窄成无参形态：`seed` 是 store 内部的重连接口（`td_recent` 补发），tab 永远不传。
 */
export type TdListTabStore = Pick<
  TdListStoreView,
  | 'tradingDay'
  | 'accountOptions'
  | 'accountFilter'
  | 'loading'
  | 'allAccountsSelected'
  | 'effectiveAccounts'
  | 'setAccountFilter'
  | 'selectAllAccounts'
  | 'prefetchIfNeeded'
  | 'prefetchNearTop'
  | 'setAtTop'
  | 'clearNewCount'
> & {
  resetAndReload: () => Promise<void>
}

/**
 * 视口滚动（RecycleScroller 的 update 事件）：更新「是否在顶部」并触发预取。
 *
 * 顶部判定用**首个可见行索引**（visibleStartIndex === 0 才是真的在顶部），
 * 不能用 endIndex——首屏只有 10 行时 endIndex 也是 9，会把"用户在顶部"误判成"不在顶部"。
 */
export function handleListUpdate(
  store: TdListTabStore,
  _startIndex: number,
  _endIndex: number,
  visibleStartIndex: number,
  visibleEndIndex: number,
): void {
  store.setAtTop(visibleStartIndex <= 0)
  store.prefetchIfNeeded(visibleEndIndex)
  store.prefetchNearTop(visibleStartIndex)
}

/** 点击气泡：回到顶部并清零计数（新行已在窗口内，滚动即可见） */
export function jumpListToTop(store: TdListTabStore, scrollToTop: () => void): void {
  store.setAtTop(true)
  store.clearNewCount()
  scrollToTop()
}

/**
 * 账户筛选按钮文案：空筛选 = 契约 rest §2.9.2 缺省语义「全部账户」，
 * 此时显示「全部」而不是 0/N。
 *
 * #737：选项全集改读 `store.accountOptions`（历史列表注入历史账户集合；实时 store 的
 * accountOptions 回落 = 信封 online_accounts，行为等价）。
 */
export function tdListFilterLabel(store: TdListTabStore): string {
  const total = store.accountOptions.length
  if (total === 0) return '账户 0'
  if (store.allAccountsSelected || store.effectiveAccounts.length === 0) return `全部账户（${total}）`
  return `账户 ${store.effectiveAccounts.length}/${total}`
}

/** 账户选项：选项全集排序（历史列表 = 历史账户集合；实时 = 在线集合，契约 webui-ws §5 第 11 条） */
export function tdListAccountOptions(store: TdListTabStore): string[] {
  return [...store.accountOptions].sort()
}

/** 账户是否被选中（未改过筛选时视为全选） */
export function isTdListAccountSelected(store: TdListTabStore, account: string): boolean {
  if (store.allAccountsSelected) return true
  return store.accountFilter.has(account)
}

/**
 * 唯一生效账户时禁用取消——取消它会让筛选变成 0 个账户，而空筛选在契约里 = 全部账户
 * （契约 rest §2.9.2），用户会因此看到比原来更多的数据。判定用「当前生效筛选只剩这一个」，
 * 覆盖两种来源：只剩一个账户（默认全选），或用户已筛到只剩它。
 */
export function isTdListLastSelectedAccount(store: TdListTabStore, account: string): boolean {
  return store.effectiveAccounts.length === 1 && store.effectiveAccounts[0] === account
}

/**
 * 筛选后**实际参与查询的账户**（`createTdListStore` 工厂与历史 tab 适配器共用同一实现）。
 *
 * 语义（三条，缺一不可）：
 * - 选项全集为空 → 返回空数组（没有可比对的集合）；
 * - 未改过筛选（`filterTouched === false`）→ 选项全集即全集（账户集合变化自动跟随全选）；
 * - 改过筛选 → 勾选集与选项全集**求交**（已删除/离线的历史账户不会被选项全集剔掉以外的东西
 *   放过——选项全集是唯一裁决者）。
 *
 * 输出恒为**字典序升序**，且**不修改任何入参数组**：纯函数不应有副作用，因此排序前先复制
 * （调用方可能直接把 props/响应里的数组传进来）。
 *
 * 空数组的现实含义是契约 rest §2.9.2 的缺省语义「全部账户」——请求省略 accounts 时由
 * {@link tdListAllAccountsSelected} 判定，两者口径必须一致。
 *
 * #750 收敛：此前工厂闭包与历史 tab 适配器各有一份内联实现，两侧口径必须逐字一致，否则
 * 「UI 显示筛了 2/N、请求却没带 accounts」这类分裂状态会随一侧的修补悄悄回归。
 *
 * 范围说明：本函数收敛的是**列表工厂与历史 tab 适配器**这一对（#737 / #738 遗留）。
 * `stores/tdPositions.ts` 里另有一份同口径的实现（面板净仓口径，`filterTouched` 分支不排序），
 * 那是另一个消费面、不在 #750 写作用域内，未在此收敛。
 */
export function tdListEffectiveAccounts(
  accountOptions: string[],
  accountFilter: Set<string>,
  filterTouched: boolean,
): string[] {
  if (accountOptions.length === 0) return []
  const chosen = filterTouched
    ? [...accountFilter].filter(account => accountOptions.includes(account))
    : accountOptions
  // 复制后排序：`chosen` 在未改过筛选时就是入参数组本身，原地排序会把副作用泄给调用方
  return [...chosen].sort()
}

/**
 * 是否**全选**（决定请求是否省略 accounts 参数）：工厂与历史 tab 适配器共用同一实现。
 *
 * 空筛选等价于全选：契约 rest §2.9.2 缺省 = 该作用域全部账户，两者不能出现「UI 说筛了、
 * 请求却没带」的分裂状态；选项全集为空也算全选（没有可筛的对象）。
 *
 * 与 {@link tdListEffectiveAccounts} 配套使用：`effectiveAccounts` 传 {@link tdListEffectiveAccounts}
 * 的结果。#750 收敛：两处调用点共用同一份判定。
 */
export function tdListAllAccountsSelected(
  accountOptions: string[],
  effectiveAccounts: string[],
): boolean {
  const total = accountOptions.length
  if (total === 0) return true
  const effective = effectiveAccounts.length
  return effective === 0 || effective === total
}

/**
 * 切换单个账户（重置游标重拉由 store 负责）。
 *
 * 不允许取消最后一个账户：空列表在契约里的语义是「缺省 = 全部账户」（rest §2.9.2），
 * 用户取消到 0 个却看到全部数据会非常反直觉。要回到全部请用「全选」。
 */
export function toggleTdListAccount(store: TdListTabStore, account: string): void {
  const next = store.allAccountsSelected
    ? store.accountOptions.filter(item => item !== account)
    : store.accountOptions.filter(item => (
        item === account ? !store.accountFilter.has(item) : store.accountFilter.has(item)
      ))
  if (next.length === 0) return
  void store.setAccountFilter(next)
}

/** 手动刷新：丢弃游标从首页重拉（与日切/data_changed 同一路径） */
export function refreshTdList(store: TdListTabStore): void {
  void store.resetAndReload()
}

/**
 * 表格列描述（表头与行共用同一组类）。
 *
 * `className` 只承载**语义样式**（右对齐 / 次要色 / 方向色等），**不承载列宽**：列宽自 #1175
 * 起由共享列宽引擎 `composables/columnWidthEngine` 的默认公式给出（clamp(ceil(max(表头宽 +
 * extraHeaderWidth, 已加载行最宽值, 显式 minWidth) + 内边距), 64–640px)；未接行测量的表缺省
 * 只按表头 + 显式 `minWidth`），由列状态对象 `composables/useTableColumnState`（经
 * `composables/useColumnWidths`）叠加用户拖拽 / 键盘覆盖（64–1200px）；表头与数据行同源
 * （同一个 `cellStyle()` 同时给宽度与 flex order），拖拽改宽时两处一起变。
 *
 * `kind` 是列类型元数据（保留类型信息），不参与默认宽 / 最小宽计算（#1275）。
 */
export interface TdListColumn {
  key: string
  label: string
  className: string
  kind: ColumnWidthKind
  /**
   * 该列在窄屏（<768，即 md 档以下）**默认不渲染**、只在导出里保留（#848）；通用渲染规则
   * 保留在 `useTableColumnState`，但 #1233 起交易数据页五表（含账户 ID 列）不再声明它。
   * 账户 ID 列的表格内查看入口见 #889（`TdAccountCell` 详情弹窗），本标记仍只控制渲染。
   *
   * 语义是「窄屏档的默认可见性」，与用户的显隐偏好是两层（显隐偏好存在列状态对象的
   * `visible` 里：#854）：窄屏隐藏**只影响渲染**——导出层（`exportColumnsFromTable`）
   * 不读本标记，CSV / TSV 始终含全部列（否则同一份数据在不同设备导出不同列，比看不到更糟）。
   *
   * 渲染只有一代实现：`useTableColumnState` 按 `useBreakpoint` 的 md 档计算显隐（#854 委托表、
   * #858 成交 / 持仓 / 资金三表），不再有 `@media` + 类名那一代。
   */
  hiddenBelow?: 'md'
  /**
   * 默认可见性（#1175；ADR 0095 决策 5，缺省 true）：默认状态与规范化按它决定「新列 / 缺失列」
   * 的可见性；持久化里已有 `visible` 仍优先。仪表盘持仓表 12 个多空列按 #1177 声明
   * `defaultVisible=false` 默认隐藏。
   */
  defaultVisible?: boolean
  /** 显式最小列宽（px）：唯一列最小宽来源（缺省 0）；带输入控件 / 复合渲染的列声明；列类型不参与 */
  minWidth?: number
  /**
   * 固定宽列（px）：工具列 / 操作列不参与自适应与拖拽，覆盖值忽略 / 丢弃（ADR 0095 决策 4）；
   * 固定核心列不声明 `fixedWidth`，走 `useTableColumnState` 的 `fixedCoreColumns`（自适应 / 可覆盖，#1231）
   */
  fixedWidth?: number
  /** 表头额外宽度（px）：如表头主键徽标 / 图标占位；参与默认宽度测量 */
  extraHeaderWidth?: number
}

/**
 * 「恢复默认」撤销回执的常驻时长：比 info 默认 4s 长一倍——撤销是唯一入口，用户要先看见
 * 「恢复默认已发生」再决定是否回退，4s 内来不及判断；8s 仍不常驻，避免遮挡表格右下角。
 */
export const COLUMN_RESTORE_UNDO_MS = 8000

/** 交易列表 tab 单元格截断 `title` 的可选口径（与 `useTableColumnState` 的 `cellFont` / `measureText` 同形） */
export interface TdCellTitleOptions {
  /**
   * 单元格字体（**必须**与 `useTableColumnState({ cellFont })` 一致）；缺省 = 交易五表 12px
   * 单元格字体 `TRADING_COLUMN_CELL_FONT`。真实浏览器 canvas 测宽按字体：若这里落回仪表盘 15px
   * 默认字体，未封顶/未覆盖列的最宽单元格也会被判成截断（15px 测宽恒大于 12px 列宽），
   * 「未截断不给 title」随即失效（#1176 审查 blocking）。
   */
  cellFont?: string
  /** 文字测量函数（单测注入独立 oracle）；缺省 = 共享引擎 canvas / 确定性估算回落 */
  measureText?: ColumnTextMeasure
}

/**
 * 交易列表五表共用的数据单元格 `title` 判定（#1176 / ADR 0095）：展示文本复用各表 `EXPORT_CELLS`
 * （与模板 / 导出逐字一致），列宽取当前生效宽度（覆盖 > 自适应），按共享引擎
 * {@link columnTextTruncated} 在**与测宽一致的单元格字体**下判定；仅截断时返回全文，未截断返回
 * `undefined`（不压掉行级 title）。
 *
 * 账户名称列由 `TdAccountCell` 自带含全名的 title，调用方不要为 `account` 调用本函数；未知列或
 * 没有展示文本映射的 key 返回 `undefined`。
 *
 * 口径说明：引擎的列宽公式含 24px 水平留白（`COLUMN_CELL_HORIZONTAL_PADDING`）；五表是 flex
 * 行表（水平间距在行 padding / gap 上，单元格没有独立 padding），该 24px 余量同时覆盖行 gap 与
 * 图标 / 标签装饰，`title` 判定沿用同一保守阈值（宁可多挂 title，不会漏挂）。
 */
export function createTdCellTitle<TRow>(
  columns: readonly TdListColumn[],
  cells: Readonly<Record<string, (row: TRow) => string>>,
  columnWidthOf: (column: TdListColumn) => number,
  options: TdCellTitleOptions = {},
): (row: TRow, key: string) => string | undefined {
  const columnByKey = new Map<string, TdListColumn>(columns.map(column => [column.key, column]))
  const cellFont = options.cellFont ?? TRADING_COLUMN_CELL_FONT
  return (row, key) => {
    const column = columnByKey.get(key)
    if (column === undefined) return undefined
    const text = cells[key]?.(row)
    if (text === undefined) return undefined
    return columnTextTruncated(text, columnWidthOf(column), { cellFont, measureText: options.measureText })
      ? text
      : undefined
  }
}

/**
 * 列表 tab 的**列设置胶水**（#858）：对话框开合 +「恢复默认」的 toast 撤销入口。
 *
 * 五张表格的这段逻辑逐字相同（状态裁决在 `TableColumnStateController`、呈现与事件在
 * `TdColumnSettingsDialog`），复制五份就会出现「某张表的撤销时长 / 文案漂移」这类静默分裂，
 * 因此只保留这一份。tab 里只需：
 *
 * ```ts
 * const { columnSettingsOpen, restoreColumnDefaults } = useTdColumnSettings(columnState)
 * ```
 *
 * 「恢复默认」直接执行、**不弹二次确认**（可逆、不破坏数据；父规范 #842 拍板），执行后以既有
 * toast 提供撤销入口——撤销 = 把恢复前的完整状态原样写回（顺序 / 显隐 / 宽度同一份快照）。
 */
export function useTdColumnSettings(
  controller: Pick<TableColumnStateController<TdListColumn>, 'restoreDefaults' | 'applyState'>,
): {
  /** 列设置对话框是否打开（默认收起：面板常驻会挤压表格宽度） */
  columnSettingsOpen: Ref<boolean>
  /** 恢复默认列设置，并以 toast 提供撤销入口 */
  restoreColumnDefaults: () => void
} {
  const columnSettingsOpen = ref(false)
  const toast = useToastStore()

  function restoreColumnDefaults(): void {
    const previous = controller.restoreDefaults()
    toast.show('已恢复默认列设置', 'info', COLUMN_RESTORE_UNDO_MS, {
      label: '撤销',
      run: () => controller.applyState(previous),
    })
  }

  return { columnSettingsOpen, restoreColumnDefaults }
}
