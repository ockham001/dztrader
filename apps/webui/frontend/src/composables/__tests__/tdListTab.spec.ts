import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { createPinia, setActivePinia } from 'pinia'
import {
  COLUMN_RESTORE_UNDO_MS,
  createTdCellTitle,
  handleListUpdate,
  isTdListAccountSelected,
  isTdListLastSelectedAccount,
  jumpListToTop,
  refreshTdList,
  tdListAccountOptions,
  tdListAllAccountsSelected,
  tdListEffectiveAccounts,
  tdListFilterLabel,
  toggleTdListAccount,
  useTdColumnSettings,
} from '../tdListTab'
import type { TdListColumn, TdListTabStore } from '../tdListTab'
import { defaultTableColumnState } from '../useTableColumnState'
import type { TableColumnState } from '../useTableColumnState'
import { useToastStore } from '@/stores/toast'

/**
 * 构造 tab store 的最小替身：只实现 `TdListTabStore` 的公开面（委托与成交共用同一套交互
 * 逻辑，本套直接测纯函数，不经 Vue 组件与 Pinia）。
 *
 * `rows` 不在此类型内（共用逻辑不读行内容），因此这里也不需要构造真实行。
 */
function tabStore(overrides: Partial<TdListTabStore> = {}): TdListTabStore & {
  setAtTop: ReturnType<typeof vi.fn>
  prefetchIfNeeded: ReturnType<typeof vi.fn>
  prefetchNearTop: ReturnType<typeof vi.fn>
  clearNewCount: ReturnType<typeof vi.fn>
  setAccountFilter: ReturnType<typeof vi.fn>
  selectAllAccounts: ReturnType<typeof vi.fn>
  resetAndReload: ReturnType<typeof vi.fn>
} {
  const store = {
    tradingDay: '20260808',
    accountOptions: ['acc_a', 'acc_b'],
    accountFilter: new Set(['acc_a', 'acc_b']),
    loading: false,
    allAccountsSelected: true,
    effectiveAccounts: ['acc_a', 'acc_b'],
    setAccountFilter: vi.fn(async () => {}),
    selectAllAccounts: vi.fn(async () => {}),
    resetAndReload: vi.fn(async () => {}),
    setAtTop: vi.fn(),
    prefetchIfNeeded: vi.fn(),
    prefetchNearTop: vi.fn(),
    clearNewCount: vi.fn(),
    ...overrides,
  }
  return store as unknown as ReturnType<typeof tabStore>
}

describe('tdListTab · 账户筛选文案（契约 rest §2.9.2：空筛选 = 全部在线账户）', () => {
  it('无在线账户 → 账户 0（不说「全部」以免暗示有数据）', () => {
    expect(tdListFilterLabel(tabStore({
      accountOptions: [], effectiveAccounts: [], accountFilter: new Set(), allAccountsSelected: true,
    }))).toBe('账户 0')
  })

  it('全选态 → 全部账户（N）', () => {
    expect(tdListFilterLabel(tabStore())).toBe('全部账户（2）')
  })

  it('部分筛选 → 账户 M/N', () => {
    expect(tdListFilterLabel(tabStore({
      allAccountsSelected: false,
      accountFilter: new Set(['acc_a']),
      effectiveAccounts: ['acc_a'],
    }))).toBe('账户 1/2')
  })

  it('空筛选集合（等价缺省）按全选文案显示，不显示 0/N 的分裂状态', () => {
    expect(tdListFilterLabel(tabStore({
      allAccountsSelected: true,
      accountFilter: new Set(),
      effectiveAccounts: [],
    }))).toBe('全部账户（2）')
  })
})

describe('tdListTab · 账户选项与选中态（契约 webui-ws §5 第 11 条）', () => {
  it('选项 = 账户选项全集排序（未排序的顺序不外泄到 UI）', () => {
    expect(tdListAccountOptions(tabStore({ accountOptions: ['acc_c', 'acc_a', 'acc_b'] })))
      .toEqual(['acc_a', 'acc_b', 'acc_c'])
  })

  it('选项只取账户选项全集，不看 accountFilter', () => {
    // accountFilter 里残留 acc_gone，但在线集合已无它 → 不出现在选项里
    expect(tdListAccountOptions(tabStore({
      accountOptions: ['acc_a'],
      accountFilter: new Set(['acc_a', 'acc_gone']),
      allAccountsSelected: false,
      effectiveAccounts: ['acc_a'],
    }))).toEqual(['acc_a'])
  })

  it('全选态下任何账户都显示为选中', () => {
    const store = tabStore()
    expect(isTdListAccountSelected(store, 'acc_a')).toBe(true)
    expect(isTdListAccountSelected(store, 'acc_b')).toBe(true)
  })

  it('筛选态下只认 accountFilter 里的账户', () => {
    const store = tabStore({
      allAccountsSelected: false,
      accountFilter: new Set(['acc_a']),
      effectiveAccounts: ['acc_a'],
    })
    expect(isTdListAccountSelected(store, 'acc_a')).toBe(true)
    expect(isTdListAccountSelected(store, 'acc_b')).toBe(false)
  })
})

describe('tdListTab · 唯一生效账户禁用取消（契约 rest §2.9.2：空筛选 = 全部）', () => {
  it('唯一生效账户 → 禁用取消（true）', () => {
    const store = tabStore({
      accountOptions: ['acc_a'],
      accountFilter: new Set(['acc_a']),
      allAccountsSelected: true,
      effectiveAccounts: ['acc_a'],
    })
    expect(isTdListLastSelectedAccount(store, 'acc_a')).toBe(true)
  })

  it('多账户全选态 → 不禁用（false）', () => {
    expect(isTdListLastSelectedAccount(tabStore(), 'acc_a')).toBe(false)
  })

  it('多账户部分筛选（生效 2 个）→ 不禁用', () => {
    const store = tabStore({
      allAccountsSelected: false,
      accountFilter: new Set(['acc_a', 'acc_b']),
      effectiveAccounts: ['acc_a', 'acc_b'],
    })
    expect(isTdListLastSelectedAccount(store, 'acc_a')).toBe(false)
  })

  it('多在线账户但已筛到只剩一个 → 该账户禁用取消，其他不禁用', () => {
    const store = tabStore({
      allAccountsSelected: false,
      accountFilter: new Set(['acc_a']),
      effectiveAccounts: ['acc_a'],
    })
    expect(isTdListLastSelectedAccount(store, 'acc_a')).toBe(true)
    expect(isTdListLastSelectedAccount(store, 'acc_b')).toBe(false)
  })
})

describe('tdListTab · 切换账户（不允许取消最后一个）', () => {
  it('全选态取消一个 → setAccountFilter(其余账户)，重置游标由 store 负责', () => {
    const store = tabStore()
    toggleTdListAccount(store, 'acc_b')
    expect(store.setAccountFilter).toHaveBeenCalledWith(['acc_a'])
  })

  it('筛选态再取消一个 → 提交剩余已选账户', () => {
    const store = tabStore({
      allAccountsSelected: false,
      accountFilter: new Set(['acc_a', 'acc_b']),
      effectiveAccounts: ['acc_a', 'acc_b'],
    })
    toggleTdListAccount(store, 'acc_a')
    expect(store.setAccountFilter).toHaveBeenCalledWith(['acc_b'])
  })

  it('取消最后一个账户 → 不发请求（空筛选在契约里 = 全部，会看到更多数据）', () => {
    const store = tabStore({
      accountOptions: ['acc_a'],
      accountFilter: new Set(['acc_a']),
      allAccountsSelected: false,
      effectiveAccounts: ['acc_a'],
    })
    toggleTdListAccount(store, 'acc_a')
    expect(store.setAccountFilter).not.toHaveBeenCalled()
  })
})

describe('tdListTab · 视口判定与预取（顶部判定用可见起始索引）', () => {
  it('visibleStartIndex === 0 才算在顶部（首屏 10 行时 endIndex 也是 9，不能据此误判）', () => {
    const store = tabStore()
    handleListUpdate(store, 0, 9, 0, 9)
    expect(store.setAtTop).toHaveBeenCalledWith(true)
  })

  it('visibleStartIndex > 0 → 不在顶部（即使用户只滚了一行）', () => {
    const store = tabStore()
    handleListUpdate(store, 1, 10, 1, 10)
    expect(store.setAtTop).toHaveBeenCalledWith(false)
  })

  it('同一次 update 同时触发底部预取（visibleEndIndex）与窗口淘汰后的回顶重拉', () => {
    const store = tabStore()
    handleListUpdate(store, 0, 1999, 5, 1999)
    expect(store.prefetchIfNeeded).toHaveBeenCalledWith(1999)
    expect(store.prefetchNearTop).toHaveBeenCalledWith(5)
  })
})

describe('tdListTab · 气泡回顶与刷新', () => {
  it('点击气泡：先置顶 + 清零计数，再滚动到首项（顺序固定）', () => {
    const store = tabStore()
    const scrollToTop = vi.fn()
    jumpListToTop(store, scrollToTop)

    expect(store.setAtTop).toHaveBeenCalledWith(true)
    expect(store.clearNewCount).toHaveBeenCalledTimes(1)
    expect(scrollToTop).toHaveBeenCalledTimes(1)
  })

  it('手动刷新 = 丢弃游标从首页重拉（与日切/data_changed 同一路径）', () => {
    const store = tabStore()
    refreshTdList(store)
    expect(store.resetAndReload).toHaveBeenCalledTimes(1)
  })
})

/**
 * #750 收敛：`tdListEffectiveAccounts` / `tdListAllAccountsSelected` 是列表工厂与历史 tab
 * 适配器共用的同一份实现（`tdPositions` 另有面板口径的同名判定，不在本票范围）。用例直接钉
 * 纯函数的契约，不经 Vue/Pinia——工厂与适配器的口径一致性由这一处保证。
 */
describe('tdListEffectiveAccounts / tdListAllAccountsSelected（#750 共用实现）', () => {
  it('选项全集为空 → 生效账户为空数组且判定为全选（没有可筛对象）', () => {
    expect(tdListEffectiveAccounts([], new Set(), false)).toEqual([])
    expect(tdListAllAccountsSelected([], [])).toBe(true)
    // 半途态：筛过但选项集为空，结果同样是空 + 全选
    expect(tdListEffectiveAccounts([], new Set(['acc_a']), true)).toEqual([])
    expect(tdListAllAccountsSelected([], [])).toBe(true)
  })

  it('未改过筛选 → 选项全集（已升序），且判定为全选', () => {
    expect(tdListEffectiveAccounts(['acc_c', 'acc_a', 'acc_b'], new Set(), false))
      .toEqual(['acc_a', 'acc_b', 'acc_c'])
    expect(tdListAllAccountsSelected(['acc_c', 'acc_a', 'acc_b'], ['acc_a', 'acc_b', 'acc_c']))
      .toBe(true)
    // 同上，但 accountFilter 里只有一个账户：未改过筛选时它与结果无关
    expect(tdListEffectiveAccounts(['acc_a', 'acc_b'], new Set(['acc_b']), false))
      .toEqual(['acc_a', 'acc_b'])
  })

  it('未改过筛选且 accountFilter 含选项外账户 → 仍是选项全集（与勾选集无关）', () => {
    expect(tdListEffectiveAccounts(['acc_a', 'acc_b'], new Set(['acc_gone']), false))
      .toEqual(['acc_a', 'acc_b'])
    expect(tdListAllAccountsSelected(['acc_a', 'acc_b'], ['acc_a', 'acc_b'])).toBe(true)
  })

  it('改过筛选 → 与选项全集求交：只保留交集、去重、升序', () => {
    const effective = tdListEffectiveAccounts(
      ['acc_b', 'acc_a', 'acc_c'],
      new Set(['acc_c', 'acc_gone', 'acc_a', 'acc_a']),
      true,
    )
    expect(effective).toEqual(['acc_a', 'acc_c'])
    expect(tdListAllAccountsSelected(['acc_b', 'acc_a', 'acc_c'], effective)).toBe(false)
  })

  it('改过筛选但勾选集为空 → 空数组（= 契约缺省「全部账户」）且判定为全选', () => {
    const effective = tdListEffectiveAccounts(['acc_a', 'acc_b'], new Set(), true)
    expect(effective).toEqual([])
    expect(tdListAllAccountsSelected(['acc_a', 'acc_b'], effective)).toBe(true)
  })

  it('改过筛选且只选一个 → 判定为不全选', () => {
    const effective = tdListEffectiveAccounts(['acc_a', 'acc_b'], new Set(['acc_b']), true)
    expect(effective).toEqual(['acc_b'])
    expect(tdListAllAccountsSelected(['acc_a', 'acc_b'], effective)).toBe(false)
  })

  it('改过筛选且全选 → 判定为全选（请求会省略 accounts）', () => {
    const effective = tdListEffectiveAccounts(['acc_a', 'acc_b'], new Set(['acc_a', 'acc_b']), true)
    expect(effective).toEqual(['acc_a', 'acc_b'])
    expect(tdListAllAccountsSelected(['acc_a', 'acc_b'], effective)).toBe(true)
  })

  it('无副作用：不原地排序调用方传入的选项全集（纯函数不得修改入参）', () => {
    const options = ['acc_c', 'acc_a', 'acc_b']
    expect(tdListEffectiveAccounts(options, new Set(), false)).toEqual(['acc_a', 'acc_b', 'acc_c'])
    // 入参数组顺序保持不变——原实现 `chosen.sort()` 会原地改写它
    expect(options).toEqual(['acc_c', 'acc_a', 'acc_b'])
  })

  it('无副作用：不原地改写 accountFilter（只读勾选集）', () => {
    const selected = new Set(['acc_b', 'acc_a'])
    tdListEffectiveAccounts(['acc_a', 'acc_b'], selected, true)
    expect([...selected]).toEqual(['acc_b', 'acc_a'])
  })

  it('返回新数组：结果不是入参的同一引用（调用方改结果不会反噬选项全集）', () => {
    // 未改过筛选时 `chosen` 就是入参数组本身，若直接返回同一引用则「纯函数」名不副实：
    // 调用方（工厂 computed / 适配器 getter）拿到的必须是可安全改写的副本
    const options = ['acc_b', 'acc_a']
    const effective = tdListEffectiveAccounts(options, new Set(), false)
    expect(effective).not.toBe(options)
    expect(effective).toEqual(['acc_a', 'acc_b'])

    // 改过筛选分支本来就新建了数组，同样断言非同一引用（防止日后改回共享）
    const selected = new Set(['acc_a', 'acc_b'])
    expect(tdListEffectiveAccounts(options, selected, true)).not.toBe(options)
  })

  it('结果与调用次数无关：两次调用各自返回内容相同的新数组', () => {
    const first = tdListEffectiveAccounts(['acc_b', 'acc_a'], new Set(['acc_a']), true)
    const second = tdListEffectiveAccounts(['acc_b', 'acc_a'], new Set(['acc_a']), true)
    expect(first).toEqual(second)
    expect(first).not.toBe(second)
  })
})

describe('useTdColumnSettings（#858 四张表共用的列设置胶水）', () => {
  const COLUMNS: TdListColumn[] = [
    { key: 'date', label: '日期', className: 'td-x__col', kind: 'date' },
    { key: 'time', label: '时间', className: 'td-x__col', kind: 'time' },
  ]
  const DEFAULTS = defaultTableColumnState(COLUMNS)

  /**
   * 列状态控制器的**最小替身**：只实现胶水实际消费的两个方法（`restoreDefaults` /
   * `applyState`）。这样本用例钉住的是胶水自己的行为，不是 useTableColumnState 的实现。
   */
  function controller(restored: TableColumnState = DEFAULTS) {
    const applied: TableColumnState[] = []
    return {
      applied,
      restoreDefaults: vi.fn(() => restored),
      applyState: vi.fn((next: TableColumnState) => { applied.push(next) }),
    }
  }

  // toast 回执带 8s 自动消失定时器：用假定时器避免留下悬挂 handle
  beforeEach(() => {
    vi.useFakeTimers()
  })
  afterEach(() => {
    vi.useRealTimers()
  })

  it('对话框默认收起，可打开 / 关闭（四张表共用同一个开合状态，不由面板自己持有）', () => {
    setActivePinia(createPinia())
    const { columnSettingsOpen } = useTdColumnSettings(controller())
    expect(columnSettingsOpen.value).toBe(false)
    columnSettingsOpen.value = true
    expect(columnSettingsOpen.value).toBe(true)
    columnSettingsOpen.value = false
    expect(columnSettingsOpen.value).toBe(false)
  })

  it('恢复默认：直接执行一次 + toast 回执带「撤销」，时长比 info 默认更长', () => {
    setActivePinia(createPinia())
    const c = controller()
    const { restoreColumnDefaults } = useTdColumnSettings(c)
    const toast = useToastStore()

    restoreColumnDefaults()

    expect(c.restoreDefaults).toHaveBeenCalledTimes(1)
    expect(toast.items).toHaveLength(1)
    const item = toast.items[0]!
    expect(item.message).toBe('已恢复默认列设置')
    expect(item.action?.label).toBe('撤销')
    // 撤销是唯一回退入口：回执必须比 info 默认 4s 更容易被看见（8s），但不常驻
    expect(COLUMN_RESTORE_UNDO_MS).toBe(8000)
    expect(item.duration).toBe(COLUMN_RESTORE_UNDO_MS)
  })

  it('撤销 = 把恢复前的完整状态原样写回（顺序 / 显隐 / 宽度同一份快照）', () => {
    setActivePinia(createPinia())
    const previous: TableColumnState = {
      ...DEFAULTS,
      order: ['time', 'date'],
      visible: ['time'],
      widths: { time: 200 },
    }
    const c = controller(previous)
    const { restoreColumnDefaults } = useTdColumnSettings(c)
    const toast = useToastStore()

    restoreColumnDefaults()
    toast.runAction(toast.items[0]!.id)

    expect(c.applied).toEqual([previous])
    // 动作执行后回执出队（与委托表用例同一口径）
    expect(toast.items).toHaveLength(0)
  })
})

describe('createTdCellTitle（#1176 五表共用的截断 title 判定）', () => {
  interface Row {
    strategy: string
    account: string
  }
  const COLUMNS: TdListColumn[] = [
    { key: 'strategy', label: '策略', className: 'td-x__col', kind: 'code' },
    { key: 'account', label: '账户', className: 'td-x__col', kind: 'code' },
  ]
  const cells = {
    strategy: (row: Row) => row.strategy,
    account: (row: Row) => row.account,
  }
  /** 列宽按 key 给出（strategy 80 / account 100）；只有列对象进来才知道是哪一列 */
  const widthOf = (column: TdListColumn): number => (column.key === 'strategy' ? 80 : 100)

  it('仅当展示文本超过「列宽 − 24」时返回全文；未截断 / 未知 key / 无映射返回 undefined', () => {
    const title = createTdCellTitle<Row>(COLUMNS, cells, widthOf)
    // strategy 列宽 80 → 阈值 56；jsdom 回落估算 ASCII 10 字符 * 8 = 80 > 56 → 截断给全文
    expect(title({ strategy: 'abcdefghij', account: 'acc' }, 'strategy')).toBe('abcdefghij')
    // 7 字符 * 8 = 56 = 阈值（不 >）→ 未截断
    expect(title({ strategy: 'abcdefg', account: 'acc' }, 'strategy')).toBeUndefined()
    // 未知 key / 没有映射的 key → undefined（不误挂 title）
    expect(title({ strategy: 'abcdefghij', account: 'acc' }, 'missing')).toBeUndefined()
    const noMapping = createTdCellTitle<Row>(COLUMNS, { strategy: cells.strategy }, widthOf)
    expect(noMapping({ strategy: 'abcdefghij', account: 'acc' }, 'account')).toBeUndefined()
  })

  it('截断判定使用与列宽测宽一致的单元格字体（默认 12px / 可显式覆盖）；字体错配会改变截断边界', () => {
    const seen: { text: string; font: string }[] = []
    // 独立 oracle：12px 每字符 7px、其它字号每字符 10px
    const measureText = (text: string, font: string): number => {
      seen.push({ text, font })
      return text.length * (font.includes('12px') ? 7 : 10)
    }
    // 列宽 80 → 阈值 56；6 字符在 12px 下 42（不截断）、在 15px 下 60（会被误判截断）
    const withDefaultFont = createTdCellTitle<Row>(COLUMNS, cells, widthOf, { measureText })
    expect(withDefaultFont({ strategy: 'abcdef', account: 'acc' }, 'strategy')).toBeUndefined()
    // 缺省字体是交易表 12px / 400（不是仪表盘 15px 默认，否则这里会返回 'abcdef'）
    const defaultFont = seen[seen.length - 1]?.font ?? ''
    expect(defaultFont).toContain('12px')
    expect(defaultFont).toContain('400')

    // 显式传 12px（与测宽一致）→ 未截断；错配成 15px → 同输入被判截断（证明字体确实参与判定）
    const with12px = createTdCellTitle<Row>(COLUMNS, cells, widthOf, { measureText, cellFont: '400 12px test' })
    expect(with12px({ strategy: 'abcdef', account: 'acc' }, 'strategy')).toBeUndefined()
    const with15px = createTdCellTitle<Row>(COLUMNS, cells, widthOf, { measureText, cellFont: '400 15px test' })
    expect(with15px({ strategy: 'abcdef', account: 'acc' }, 'strategy')).toBe('abcdef')
    expect(seen.some(entry => entry.font === '400 15px test')).toBe(true)
  })
})
