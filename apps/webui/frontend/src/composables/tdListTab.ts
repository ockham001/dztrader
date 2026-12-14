/**
 * 交易列表 tab 的**共用交互逻辑**（委托 tab 与成交 tab 是同一交互的两份渲染配置）。
 *
 * 与 `createTdListStore` 同一条理由（#248 设计 §4.1 / 冻结取舍 5）：账户筛选、视口位置判定、
 * 底部预取、气泡回顶这些行为在委托与成交之间**逐字相同**，差别只有「哪一份 store」。复制
 * 两份实现会让一侧的修复悄悄漏掉另一侧。
 *
 * 本模块只依赖 store 的**公开面**（不 import 具体 store），因此两份配置共用它时不会互相耦合。
 */
import { computed } from 'vue'
import type { CSSProperties } from 'vue'
import { useTableColumnWidths } from './dataBrowserColumnWidths'
import { tableColumnWidthSpec } from './useTableColumnState'
import type { TdListStoreView } from './tdListStore'
import type { ColumnWidthKind, TableColumnWidthSpec } from './dataBrowserColumnWidths'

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
 * `className` 只承载**语义样式**（右对齐 / 次要色 / 方向色等），**不再承载列宽**：列宽自
 * #793 起由共用实现 `composables/dataBrowserColumnWidths` 的行内 `columnWidthStyle()` 给出，
 * 表头与数据行同源（`widthOf` + `columnWidthStyle`），拖拽改宽时两处一起变。
 *
 * `kind` 是列宽推导的**类型基线**（见 {@link tdListColumnWidthSpec}），与行内容无关。
 */
export interface TdListColumn {
  key: string
  label: string
  className: string
  kind: ColumnWidthKind
  /**
   * 该列在窄屏（<768，即 md 档以下）**默认不渲染**、只在导出里保留（#848）。
   *
   * 语义是「窄屏档的默认可见性」，与用户的显隐偏好是两层（显隐偏好存在列状态对象的
   * `visible` 里：#854）：窄屏隐藏**只影响渲染**——导出层（`exportColumnsFromTable`）
   * 不读本标记，CSV / TSV 始终含全部列（否则同一份数据在不同设备导出不同列，比看不到更糟）。
   *
   * 渲染有两代实现：#854 起委托表由 `useTableColumnState` 按 `useBreakpoint` 的 md 档计算
   * 显隐（不再用 CSS 类）；其余三张表在 #858 接入前仍走 {@link TD_LIST_NARROW_HIDDEN_CLASS}
   * + 各 tab 的 `@media (max-width: 767.98px)`。两代都从本标记取唯一真相。
   */
  hiddenBelow?: 'md'
}

/**
 * 窄屏隐藏列在表格里的类名（表头由 {@link tdListNarrowHiddenClass} 按列标记给出，数据行按列
 * key 静态绑定同一常量）。各 tab 的 `@media (max-width: 767.98px)` 只写一条
 * `display: none`，断点数值与本仓 `useBreakpoint` 的 md=768 同源。
 */
export const TD_LIST_NARROW_HIDDEN_CLASS = 'td-list__col--narrow-hidden'

/**
 * 列描述 → 窄屏隐藏类名（空串 = 该列在所有宽度都渲染）。
 *
 * 判定唯一来源是 `COLUMNS` 里的 `hiddenBelow` 标记；数据行的单元格是逐列硬编码的，因此按
 * {@link TD_LIST_NARROW_HIDDEN_CLASS} 常量静态绑定同一类名（两处不会各自漂移）。新增第二个
 * 窄屏隐藏列时**必须同时给该行单元格绑定同一常量**——表头会自动跟随 `hiddenBelow`，数据行不会；
 * 当前由四个 tab spec 的窄屏用例同时钉住表头与数据行。
 */
export function tdListNarrowHiddenClass(column: TdListColumn): string {
  return column.hiddenBelow === 'md' ? TD_LIST_NARROW_HIDDEN_CLASS : ''
}

/**
 * 列描述 → 列宽推导入参（共用实现的唯一差异面）：交易数据页用**列 key** 作持久化身份、
 * 中文 `label` 作表头文本参与默认宽度计算。数据查询页有同名适配（`DataView.vue`
 * 的 `columnWidthSpec`），两处都是纯映射、不含第二份宽度算法。
 */
export function tdListColumnWidthSpec(column: TdListColumn): TableColumnWidthSpec {
  return tableColumnWidthSpec(column)
}

/**
 * 交易数据页列表 tab 的列宽入口（#793）：把「页面标识 + 列数组」绑成一组模板直接可用的窄接口。
 *
 * 四个列表 tab 的列宽接线**逐字相同**（页面标识 + 列数组 → 共用实现；表头/数据行消费同一份
 * 宽度；数据行按列 key 取 style），差异只有页面标识与列数组本身——因此接线只保留这一份，
 * tab 里不再各写一遍（与 `handleListUpdate` / `useRowSelection` 同一条理由）。
 *
 * **#854 起委托表改用 {@link useTableColumnState}**（顺序 / 显隐 / 宽度收敛成一个状态对象，
 * 一次读写、一处版本号）；本入口仍被成交 / 持仓 / 资金三个 tab 使用，**#858 把三表接入同一
 * 状态对象后退役**——不要在新代码里接它，也不要给两张表各留一套列状态。
 *
 * 返回值语义：
 * - `columnStyleOf` / `columnWidthOf`：表头单元格的列宽 style 与当前 px 数（`aria-valuenow`）；
 * - `cellStyle`：数据行单元格按列 key 取**同一份**列宽 style（表头与行同源）；
 * - `startColumnResize` / `nudgeColumnWidth` / `isColumnResizing` / `disposeColumnWidths`：
 *   拖拽与键盘微调的三个入口 + 卸载清理。
 */
export function useTdListColumnWidths(pageId: string, columns: readonly TdListColumn[]) {
  const {
    widthOf,
    columnWidthStyle,
    isResizing,
    startResize,
    nudgeWidth,
    dispose,
  } = useTableColumnWidths({ pageId: computed(() => pageId) })

  /** 列 key → 列描述（数据行在模板里按 key 取列宽） */
  const columnByKey = new Map(columns.map(column => [column.key, column]))

  function columnWidthOf(column: TdListColumn): number {
    return widthOf(tdListColumnWidthSpec(column))
  }

  function columnStyleOf(column: TdListColumn): CSSProperties {
    return columnWidthStyle(tdListColumnWidthSpec(column))
  }

  /**
   * 数据行单元格的列宽 style。列 key 来自与列数组同一份字面量，查不到是编程错误
   * （不是运行期数据问题），当场抛错而不是渲染一列无宽度的单元格。
   */
  function cellStyle(key: string): CSSProperties {
    const column = columnByKey.get(key)
    if (column === undefined) throw new Error(`unknown column: ${key}`)
    return columnStyleOf(column)
  }

  function startColumnResize(event: MouseEvent, column: TdListColumn): void {
    startResize(event, tdListColumnWidthSpec(column))
  }

  function nudgeColumnWidth(event: KeyboardEvent, column: TdListColumn): boolean {
    return nudgeWidth(event, tdListColumnWidthSpec(column))
  }

  return {
    isColumnResizing: isResizing,
    columnWidthOf,
    columnStyleOf,
    cellStyle,
    startColumnResize,
    nudgeColumnWidth,
    disposeColumnWidths: dispose,
  }
}
