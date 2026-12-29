import { describe, it, expect, vi, afterEach } from 'vitest'
import { effectScope, nextTick, ref } from 'vue'
import type { MaybeRefOrGetter, Ref } from 'vue'
import {
  COLUMN_WIDTH_OVERRIDE_MAX as COLUMN_MAX_WIDTH,
  COLUMN_WIDTH_OVERRIDE_MIN as COLUMN_MIN_WIDTH,
  COLUMN_WIDTH_STEP,
} from '../columnWidthEngine'
import { COLUMN_WIDTHS_STORAGE_KEY } from '../dataBrowserColumnWidths'
import {
  TABLE_COLUMN_STATE_STORAGE_KEY,
  TABLE_COLUMN_STATE_VERSION,
  createTableColumnStateAdapter,
  defaultTableColumnState,
  moveTableColumn,
  normalizeTableColumnState,
  setTableColumnVisibility,
  setTableColumnWidth,
  tableColumnWidth,
  clearTableColumnWidths,
  useTableColumnState,
} from '../useTableColumnState'
import type {
  TableColumnStateAdapter,
  TableColumnState,
  TableColumnStateStorage,
} from '../useTableColumnState'

// 列状态对象（#854）：顺序 / 显隐 / 宽度 / 版本号收敛成**一个可序列化对象**，
// 一次读写、一处版本号。判定重点：
// ① 未知列被忽略、新增列回落默认顺序与可见性（升级不会把状态套到错误的列上）；
// ② 状态变换是纯函数（表驱动覆盖边界），持久化走**注入的假 storage**；
// ③ 列宽从既有「列宽覆盖」并入同一对象；旧列宽键的迁移代码已随旧实现退役（#858），
//    用例钉住「旧键不再被读取」这一新口径；
// ④ 「一次读写」：一次提交只写一次 storage，且多页面/多实例写回时互不覆盖。

/** 内存版 localStorage（不挂 jsdom 全局，测试之间天然隔离；同时记录读写次数） */
class MemoryStorage implements TableColumnStateStorage {
  private readonly data = new Map<string, string>()

  reads = 0
  writes = 0

  getItem(key: string): string | null {
    this.reads += 1
    return this.data.get(key) ?? null
  }

  setItem(key: string, value: string): void {
    this.writes += 1
    this.data.set(key, value)
  }

  removeItem(key: string): void {
    this.writes += 1
    this.data.delete(key)
  }

  raw(key: string): string | undefined {
    return this.data.get(key)
  }

  /** 预置原始值（模拟上一版本 / 手改过的持久化数据） */
  seed(key: string, value: string): void {
    this.data.set(key, value)
  }
}

/** 委托表列（形状与 OrdersTab 的 COLUMNS 同：[key / label / kind]，含一列窄屏默认隐藏） */
interface TestColumn {
  key: string
  label: string
  kind: 'text' | 'code' | 'integer' | 'real' | 'date' | 'time'
  hiddenBelow?: 'md'
  defaultVisible?: boolean
  minWidth?: number
  fixedWidth?: number
  extraHeaderWidth?: number
}

const COLUMNS: readonly TestColumn[] = [
  { key: 'date', label: '日期', kind: 'date' },
  { key: 'time', label: '时间', kind: 'time' },
  { key: 'account', label: '账户名称', kind: 'code' },
  { key: 'accountId', label: '账户 ID', kind: 'code', hiddenBelow: 'md' },
  { key: 'price', label: '价格', kind: 'real' },
]

const PAGE = 'trading-data:orders'

/** 生效状态（存储里的完整状态对象，用于预置） */
function storedState(overrides: Partial<TableColumnState> = {}): TableColumnState {
  return {
    version: TABLE_COLUMN_STATE_VERSION,
    order: COLUMNS.map(column => column.key),
    visible: COLUMNS.map(column => column.key),
    widths: {},
    ...overrides,
  }
}

/** 造一个注入假 storage 的适配器 + 组合式函数实例（不依赖 jsdom 全局） */
function setup(options: {
  storage?: MemoryStorage
  columns?: readonly TestColumn[]
  pageId?: string
  isNarrow?: () => boolean
} = {}) {
  const storage = options.storage ?? new MemoryStorage()
  const adapter = createTableColumnStateAdapter({ storage })
  const narrow = ref(false)
  const controller = useTableColumnState({
    pageId: options.pageId ?? PAGE,
    columns: options.columns ?? COLUMNS,
    adapter,
    isNarrow: options.isNarrow ?? (() => narrow.value),
  })
  return { storage, adapter, controller, narrow }
}

// ===== 默认状态 =====

describe('defaultTableColumnState 默认列状态', () => {
  it('顺序 = 声明顺序，全部可见，无宽度覆盖，版本号为当前版本', () => {
    expect(defaultTableColumnState(COLUMNS)).toEqual({
      version: TABLE_COLUMN_STATE_VERSION,
      order: ['date', 'time', 'account', 'accountId', 'price'],
      visible: ['date', 'time', 'account', 'accountId', 'price'],
      widths: {},
    })
  })

  it('空列数组 → 空状态（不抛错）', () => {
    expect(defaultTableColumnState([])).toEqual({
      version: TABLE_COLUMN_STATE_VERSION,
      order: [],
      visible: [],
      widths: {},
    })
  })
})

// ===== 规范化：未知列 / 新增列 / 版本 / 坏数据 =====

describe('normalizeTableColumnState 规范化（表驱动）', () => {
  const cases: {
    name: string
    raw: unknown
    expected: TableColumnState
  }[] = [
    {
      name: '无持久化状态 → 默认状态',
      raw: null,
      expected: defaultTableColumnState(COLUMNS),
    },
    {
      name: '非对象（字符串）→ 默认状态',
      raw: 'garbage',
      expected: defaultTableColumnState(COLUMNS),
    },
    {
      name: '数组 → 默认状态',
      raw: [1, 2, 3],
      expected: defaultTableColumnState(COLUMNS),
    },
    {
      name: '版本号不符（旧版本）→ 默认状态（不做猜测式迁移）',
      raw: { version: TABLE_COLUMN_STATE_VERSION + 1, order: ['price'], visible: [], widths: { price: 100 } },
      expected: defaultTableColumnState(COLUMNS),
    },
    {
      name: '缺少版本号 → 默认状态',
      raw: { order: ['price'], visible: ['price'], widths: {} },
      expected: defaultTableColumnState(COLUMNS),
    },
  ]

  for (const testCase of cases) {
    it(testCase.name, () => {
      expect(normalizeTableColumnState(testCase.raw, COLUMNS)).toEqual(testCase.expected)
    })
  }

  it('未知列 → 忽略（order / visible / widths 三处都不得残留）', () => {
    const state = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: ['date', 'ghost', 'time', 'account', 'accountId', 'price'],
      visible: ['date', 'ghost', 'time', 'price'],
      widths: { ghost: 300, date: 200 },
    }, COLUMNS)

    expect(state.order).toEqual(['date', 'time', 'account', 'accountId', 'price'])
    expect(state.visible).toEqual(['date', 'time', 'price'])
    expect(state.widths).toEqual({ date: 200 })
    expect(JSON.stringify(state)).not.toContain('ghost')
  })

  it('新增列 → 回落默认顺序（追加到末尾）与默认可见性（可见）', () => {
    // 旧的持久化状态是「四列版本」，此后代码新增了 accountId 列
    const state = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: ['date', 'time', 'account', 'price'],
      visible: ['date', 'time', 'account', 'price'],
      widths: { date: 160 },
    }, COLUMNS)

    expect(state.order).toEqual(['date', 'time', 'account', 'price', 'accountId'])
    expect(state.visible).toEqual(['date', 'time', 'account', 'price', 'accountId'])
    // 既有列的显隐与宽度不因新增列而漂移
    expect(state.widths).toEqual({ date: 160 })
  })

  it('新增列在列数组中间声明时仍追加到末尾（既有列相对顺序不变）', () => {
    const state = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: ['price', 'date'],
      visible: ['price'],
      widths: {},
    }, COLUMNS)
    expect(state.order).toEqual(['price', 'date', 'time', 'account', 'accountId'])
    // 旧状态里没出现过的列（time / account / accountId）都是新增列 → 默认可见
    expect(state.visible).toEqual(['price', 'time', 'account', 'accountId'])
  })

  it('已存在但被用户隐藏的列保持隐藏（不得被当成新增列置为可见）', () => {
    const state = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: COLUMNS.map(column => column.key),
      visible: ['date', 'time', 'price'],
      widths: {},
    }, COLUMNS)
    expect(state.visible).toEqual(['date', 'time', 'price'])
  })

  it('visible 字段缺失 / 非数组（旧版本或损坏）→ 回落默认全部可见，不得把列全判成隐藏', () => {
    const missing = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: ['price', 'date', 'time', 'account', 'accountId'],
      widths: { date: 200 },
    }, COLUMNS)
    expect(missing.visible).toEqual(missing.order)
    expect(missing.widths).toEqual({ date: 200 })

    const broken = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: COLUMNS.map(column => column.key),
      visible: 'garbage',
      widths: {},
    }, COLUMNS)
    expect(broken.visible).toEqual(broken.order)

    // 数组里混入非字符串（手改坏）= 整段字段不可信 → 回落默认可见，不得判成「隐藏全部」
    const mixed = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: COLUMNS.map(column => column.key),
      visible: [1, 2],
      widths: {},
    }, COLUMNS)
    expect(mixed.visible).toEqual(mixed.order)
  })

  it('显式空 visible（用户隐藏了全部列）是合法状态，不被当成字段损坏', () => {
    const state = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: COLUMNS.map(column => column.key),
      visible: [],
      widths: {},
    }, COLUMNS)
    expect(state.visible).toEqual([])
  })

  it('重复的列 key 去重，visible 收敛为 order 顺序', () => {
    const state = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: ['price', 'date', 'price', 'time'],
      visible: ['time', 'price', 'time'],
      widths: {},
    }, COLUMNS)
    expect(state.order).toEqual(['price', 'date', 'time', 'account', 'accountId'])
    expect(state.visible).toEqual(['price', 'time', 'account', 'accountId'])
  })

  it('宽度越界 / 非法值：clamp（超上限、低于下限）并丢弃非数字', () => {
    const state = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: COLUMNS.map(column => column.key),
      visible: COLUMNS.map(column => column.key),
      widths: { date: 9999, time: 1, account: 'wide', price: Number.NaN },
    }, COLUMNS)
    expect(state.widths).toEqual({ date: COLUMN_MAX_WIDTH, time: COLUMN_MIN_WIDTH })
  })

  it('order 只有部分列时，缺失列按声明顺序补齐（不丢列）', () => {
    const state = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: ['price'],
      visible: ['price'],
      widths: {},
    }, COLUMNS)
    expect(state.order).toEqual(['price', 'date', 'time', 'account', 'accountId'])
  })
})

// ===== 纯函数变换：顺序 / 显隐 / 宽度 / 恢复默认 =====

describe('moveTableColumn 列顺序变换', () => {
  const base = defaultTableColumnState(COLUMNS)

  const cases: {
    name: string
    key: string
    delta: -1 | 1
    expectedOrder: string[]
  }[] = [
    {
      name: '上移中间列',
      key: 'account',
      delta: -1,
      expectedOrder: ['date', 'account', 'time', 'accountId', 'price'],
    },
    {
      name: '下移中间列',
      key: 'account',
      delta: 1,
      expectedOrder: ['date', 'time', 'accountId', 'account', 'price'],
    },
    {
      name: '首列上移 = 不动',
      key: 'date',
      delta: -1,
      expectedOrder: ['date', 'time', 'account', 'accountId', 'price'],
    },
    {
      name: '末列下移 = 不动',
      key: 'price',
      delta: 1,
      expectedOrder: ['date', 'time', 'account', 'accountId', 'price'],
    },
    {
      name: '未知列 = 不动',
      key: 'ghost',
      delta: -1,
      expectedOrder: ['date', 'time', 'account', 'accountId', 'price'],
    },
    {
      name: '被隐藏的列同样参与排序',
      key: 'accountId',
      delta: -1,
      expectedOrder: ['date', 'time', 'accountId', 'account', 'price'],
    },
  ]

  for (const testCase of cases) {
    it(testCase.name, () => {
      const next = moveTableColumn(base, testCase.key, testCase.delta)
      expect(next.order).toEqual(testCase.expectedOrder)
      // 纯函数：不得修改入参
      expect(base.order).toEqual(COLUMNS.map(column => column.key))
    })
  }

  it('移动不改变可见性集合与宽度覆盖', () => {
    const state: TableColumnState = { ...base, visible: ['date', 'price'], widths: { date: 200 } }
    const next = moveTableColumn(state, 'price', -1)
    expect(next.visible).toEqual(['date', 'price'])
    expect(next.widths).toEqual({ date: 200 })
  })
})

describe('setTableColumnVisibility 显隐变换', () => {
  const base = defaultTableColumnState(COLUMNS)

  it('隐藏已有列并保持 order 顺序', () => {
    const next = setTableColumnVisibility(base, 'account', false)
    expect(next.visible).toEqual(['date', 'time', 'accountId', 'price'])
    expect(next.order).toEqual(COLUMNS.map(column => column.key))
  })

  it('重新显示已隐藏的列会回到 order 中的位置', () => {
    const hidden = setTableColumnVisibility(base, 'time', false)
    const shown = setTableColumnVisibility(hidden, 'time', true)
    expect(shown.visible).toEqual(COLUMNS.map(column => column.key))
  })

  it('重复设置同一状态不产生重复项；未知列 = 不动', () => {
    const hidden = setTableColumnVisibility(base, 'time', false)
    expect(setTableColumnVisibility(hidden, 'time', false).visible).toEqual(hidden.visible)
    expect(setTableColumnVisibility(base, 'ghost', false)).toEqual(base)
  })

  it('允许隐藏全部列（可逆；导出仍恒全列）', () => {
    let state = base
    for (const column of COLUMNS) state = setTableColumnVisibility(state, column.key, false)
    expect(state.visible).toEqual([])
  })
})

describe('列宽变换与默认宽度', () => {
  const base = defaultTableColumnState(COLUMNS)

  it('写入宽度会 clamp 到合法区间并取整', () => {
    const next = setTableColumnWidth(base, 'date', COLUMN_MAX_WIDTH + 100)
    expect(next.widths.date).toBe(COLUMN_MAX_WIDTH)
    expect(setTableColumnWidth(base, 'date', 12).widths.date).toBe(COLUMN_MIN_WIDTH)
    expect(setTableColumnWidth(base, 'date', 212.6).widths.date).toBe(213)
  })

  it('未覆盖的列返回默认自适应宽度；覆盖后返回覆盖值', () => {
    const dateColumn = COLUMNS[0]!
    const auto = tableColumnWidth(base, dateColumn)
    expect(auto).toBeGreaterThan(0)
    expect(tableColumnWidth(setTableColumnWidth(base, 'date', auto + 24), dateColumn)).toBe(auto + 24)
  })

  it('clearTableColumnWidths 清空所有宽度覆盖，保留顺序与显隐', () => {
    const state: TableColumnState = {
      ...base,
      visible: ['date'],
      widths: { date: 200, price: 180 },
    }
    const cleared = clearTableColumnWidths(state)
    expect(cleared.widths).toEqual({})
    expect(cleared.order).toEqual(state.order)
    expect(cleared.visible).toEqual(['date'])
  })

})

// ===== 持久化适配器：一次读写、多页面合并、坏数据容错、旧键不再读取 =====

describe('createTableColumnStateAdapter localStorage 适配器', () => {
  it('无记录 → null（不是抛错，也不是默认对象）', () => {
    const storage = new MemoryStorage()
    expect(createTableColumnStateAdapter({ storage }).read(PAGE)).toBeNull()
  })

  it('一次读、一次写：读取只 getItem 一次，写入只 setItem/removeItem 一次', () => {
    const storage = new MemoryStorage()
    const adapter = createTableColumnStateAdapter({ storage })
    const state = storedState({ widths: { date: 200 } })

    adapter.read(PAGE)
    expect(storage.reads).toBe(1)

    adapter.write(PAGE, state)
    expect(storage.writes).toBe(1)
    expect(adapter.read(PAGE)).toEqual(state)
  })

  it('写回时以 storage 最新内容为基底合并：两个页面实例互不覆盖', () => {
    const storage = new MemoryStorage()
    const orders = createTableColumnStateAdapter({ storage })
    const trades = createTableColumnStateAdapter({ storage })

    orders.write(PAGE, storedState({ widths: { date: 200 } }))
    trades.write('trading-data:trades', storedState({ widths: { price: 180 } }))

    expect(orders.read(PAGE)).toEqual(storedState({ widths: { date: 200 } }))
    expect(trades.read('trading-data:trades')).toEqual(storedState({ widths: { price: 180 } }))
  })

  it('写入 null 删除该页面；全空时删除存储键', () => {
    const storage = new MemoryStorage()
    const adapter = createTableColumnStateAdapter({ storage })
    adapter.write(PAGE, storedState())
    adapter.write(PAGE, null)
    expect(storage.raw(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeUndefined()
  })

  it('坏 JSON / 非对象整份丢弃（持久化数据不可信）', () => {
    const storage = new MemoryStorage()
    storage.seed(TABLE_COLUMN_STATE_STORAGE_KEY, '{not json')
    expect(createTableColumnStateAdapter({ storage }).read(PAGE)).toBeNull()

    storage.seed(TABLE_COLUMN_STATE_STORAGE_KEY, '[1,2]')
    expect(createTableColumnStateAdapter({ storage }).read(PAGE)).toBeNull()
  })

  it('storage 读写抛错（隐私模式 / 配额满）不崩：读按无记录、写静默失败', () => {
    const broken: TableColumnStateStorage = {
      getItem: () => { throw new Error('denied') },
      setItem: () => { throw new Error('quota') },
      removeItem: () => { throw new Error('quota') },
    }
    const adapter = createTableColumnStateAdapter({ storage: broken })
    expect(adapter.read(PAGE)).toBeNull()
    expect(() => adapter.write(PAGE, storedState())).not.toThrow()
  })

  it('没有 localStorage 的环境（SSR / 隐私模式）：缺省适配器读 null、写 no-op，不崩', () => {
    vi.stubGlobal('localStorage', undefined)
    try {
      const adapter = createTableColumnStateAdapter()
      expect(adapter.read(PAGE)).toBeNull()
      expect(() => adapter.write(PAGE, storedState())).not.toThrow()
    } finally {
      vi.unstubAllGlobals()
    }
  })

  it('只认新键：旧列宽键（#793 / 已退役）里同 pageId 的条目不再被读入（#858 收口）', () => {
    const storage = new MemoryStorage()
    // 旧键里存在该页面已拖好的宽度 —— 旧实现退役后不得有任何一条读取路径把它带进新状态
    storage.seed(COLUMN_WIDTHS_STORAGE_KEY, JSON.stringify({ [PAGE]: { date: 200 } }))
    const adapter = createTableColumnStateAdapter({ storage })
    // 比原迁移用例更强：断言「读出来就是 null（= 交给默认状态）」，而不是「旧宽度被并入」
    expect(adapter.read(PAGE)).toBeNull()
    expect(normalizeTableColumnState(adapter.read(PAGE), COLUMNS)).toEqual(storedState())
  })
})

// ===== 组合式函数：加载 / 生效顺序 / 显隐 / 窄屏 / 宽度 / 恢复默认 =====

describe('useTableColumnState 组合式函数', () => {
  afterEach(() => {
    vi.restoreAllMocks()
  })

  it('挂载即按页面标识载入持久化状态（生效顺序跟随 state.order）', () => {
    const storage = new MemoryStorage()
    storage.seed(TABLE_COLUMN_STATE_STORAGE_KEY, JSON.stringify({
      [PAGE]: storedState({ order: ['price', 'date', 'time', 'account', 'accountId'], visible: ['price', 'date'] }),
    }))
    const { controller } = setup({ storage })

    expect(controller.orderedColumns.value.map(column => column.key))
      .toEqual(['price', 'date', 'time', 'account', 'accountId'])
    expect(controller.visibleColumns.value.map(column => column.key)).toEqual(['price', 'date'])
    expect(controller.visibleKeys.value).toEqual(['price', 'date'])
  })

  it('cellStyle：可见列给出「显式 px 宽度 + flex order」，隐藏列 display:none', () => {
    const storage = new MemoryStorage()
    storage.seed(TABLE_COLUMN_STATE_STORAGE_KEY, JSON.stringify({
      [PAGE]: storedState({
        order: ['price', 'date', 'time', 'account', 'accountId'],
        visible: ['price', 'date', 'time'],
        widths: { price: 300 },
      }),
    }))
    const { controller } = setup({ storage })

    expect(controller.cellStyle('price')).toEqual({ width: '300px', order: 1 })
    expect(controller.cellStyle('date')).toMatchObject({ order: 2 })
    // 隐藏列不参与渲染
    expect(controller.cellStyle('account')).toEqual({ display: 'none' })
    // 未知列是编程错误（列 key 与列数组同源），当场抛错
    expect(() => controller.cellStyle('ghost')).toThrow(/unknown column/)
  })

  it('窄屏（<md）：hiddenBelow 列即使「可见」也不渲染；宽屏恢复——隐藏只影响渲染', () => {
    const narrow = ref(true)
    const { controller } = setup({ isNarrow: () => narrow.value })
    // 默认状态里 accountId 是可见的（用户偏好），但窄屏按 hiddenBelow 不渲染
    expect(controller.visibleKeys.value).toContain('accountId')
    expect(controller.visibleColumns.value.map(column => column.key)).not.toContain('accountId')
    expect(controller.cellStyle('accountId')).toEqual({ display: 'none' })
    expect(controller.narrowHiddenKeys.value).toEqual(['accountId'])

    narrow.value = false
    expect(controller.visibleColumns.value.map(column => column.key)).toContain('accountId')
    expect(controller.cellStyle('accountId')).toMatchObject({ order: 4 })
  })

  it('操作（上移 / 显隐）立即更新生效顺序并各写一次 storage', () => {
    const storage = new MemoryStorage()
    const { controller } = setup({ storage })
    storage.writes = 0

    controller.moveColumnUp('account')
    expect(controller.orderedColumns.value.map(column => column.key))
      .toEqual(['date', 'account', 'time', 'accountId', 'price'])
    expect(storage.writes).toBe(1)

    controller.setColumnVisible('time', false)
    expect(controller.visibleColumns.value.map(column => column.key)).toEqual(['date', 'account', 'accountId', 'price'])
    expect(storage.writes).toBe(2)

    // 落盘的是同一个状态对象：一次读写、一处版本号
    const raw = JSON.parse(storage.raw(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}') as Record<string, TableColumnState>
    expect(raw[PAGE]).toEqual(controller.state.value)
    expect(raw[PAGE]!.version).toBe(TABLE_COLUMN_STATE_VERSION)
    expect(Object.keys(raw)).toEqual([PAGE])
  })

  it('canMoveColumnUp/Down 边界：首列不能上移、末列不能下移、未知列都不可', () => {
    const { controller } = setup()
    expect(controller.canMoveColumnUp('date')).toBe(false)
    expect(controller.canMoveColumnDown('date')).toBe(true)
    expect(controller.canMoveColumnDown('price')).toBe(false)
    expect(controller.canMoveColumnUp('price')).toBe(true)
    expect(controller.canMoveColumnUp('ghost')).toBe(false)
    expect(controller.canMoveColumnDown('ghost')).toBe(false)
  })

  it('拖拽改宽：拖动中只改内存、松手落盘；键盘微调立即落盘；重置列宽清空覆盖', async () => {
    const storage = new MemoryStorage()
    const { controller } = setup({ storage })
    const dateColumn = COLUMNS[0]!
    const startWidth = controller.columnWidthOf(dateColumn)
    storage.writes = 0

    controller.startColumnResize(
      new MouseEvent('mousedown', { clientX: 100, button: 0 }) as unknown as MouseEvent,
      dateColumn,
    )
    expect(controller.isColumnResizing.value).toBe(true)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    await nextTick()
    expect(controller.columnWidthOf(dateColumn)).toBe(startWidth + 60)
    // 拖动中不写存储
    expect(storage.writes).toBe(0)

    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(controller.isColumnResizing.value).toBe(false)
    expect(storage.writes).toBe(1)
    expect(controller.hasWidthOverrides.value).toBe(true)

    // 键盘 ArrowRight 微调 +16px（拖拽的无障碍等价入口）
    const handled = controller.nudgeColumnWidth({ key: 'ArrowRight', preventDefault: vi.fn() } as unknown as KeyboardEvent, dateColumn)
    expect(handled).toBe(true)
    expect(controller.columnWidthOf(dateColumn)).toBe(startWidth + 60 + COLUMN_WIDTH_STEP)
    expect(storage.writes).toBe(2)

    controller.resetColumnWidths()
    expect(controller.hasWidthOverrides.value).toBe(false)
    expect(controller.columnWidthOf(dateColumn)).toBe(startWidth)
  })

  it('disposeColumnWidths 结束半途拖拽并解除 window 监听', () => {
    const { controller } = setup()
    const addSpy = vi.spyOn(window, 'addEventListener')
    const removeSpy = vi.spyOn(window, 'removeEventListener')
    controller.startColumnResize(new MouseEvent('mousedown', { clientX: 0, button: 0 }), COLUMNS[0]!)
    expect(addSpy).toHaveBeenCalled()
    controller.disposeColumnWidths()
    expect(controller.isColumnResizing.value).toBe(false)
    expect(removeSpy).toHaveBeenCalled()
  })

  it('恢复默认：返回上一状态用于撤销，写入一次；applyState 可原样撤销', () => {
    const storage = new MemoryStorage()
    const { controller } = setup({ storage })
    controller.moveColumnUp('price')
    controller.setColumnVisible('time', false)
    controller.nudgeColumnWidth(
      { key: 'ArrowRight', preventDefault: vi.fn() } as unknown as KeyboardEvent,
      COLUMNS[0]!,
    )
    const before = controller.state.value
    storage.writes = 0

    const previous = controller.restoreDefaults()
    expect(previous).toEqual(before)
    expect(controller.state.value).toEqual(defaultTableColumnState(COLUMNS))
    expect(storage.writes).toBe(1)

    controller.applyState(previous)
    expect(controller.state.value).toEqual(before)
    expect(storage.writes).toBe(2)
  })

  it('hydrate 供 #859 注入服务端状态（原始 JSON 也要过同一套规范化）', () => {
    const { controller } = setup()
    controller.hydrate({
      version: TABLE_COLUMN_STATE_VERSION,
      order: ['price', 'ghost', 'date'],
      visible: ['price'],
      widths: { ghost: 300 },
    })
    expect(controller.orderedColumns.value.map(column => column.key)).toEqual(['price', 'date', 'time', 'account', 'accountId'])
    expect(controller.visibleKeys.value).toEqual(['price', 'time', 'account', 'accountId'])
    expect(controller.state.value.widths).toEqual({})
  })

  it('不同页面标识互不干扰（页面 + 列数组同一份实现，状态按页面隔离）', () => {
    const storage = new MemoryStorage()
    const orders = setup({ storage, pageId: 'trading-data:orders' }).controller
    const positions = setup({ storage, pageId: 'trading-data:positions' }).controller

    orders.moveColumnUp('price')
    expect(positions.orderedColumns.value.map(column => column.key))
      .toEqual(['date', 'time', 'account', 'accountId', 'price'])
  })

  it('storage 损坏时回落默认状态并继续可用（不白屏）', () => {
    const storage = new MemoryStorage()
    storage.seed(TABLE_COLUMN_STATE_STORAGE_KEY, 'not-json')
    const { controller } = setup({ storage })
    expect(controller.state.value).toEqual(defaultTableColumnState(COLUMNS))
    controller.moveColumnDown('date')
    expect(controller.state.value.order[0]).toBe('time')
  })
})

// ===== 远端注入（#859）：服务端状态异步到达，独占 hydrate 出口 =====

describe('useTableColumnState 远端注入（#859）', () => {
  /** 远端注入回调签名（与 TableColumnStateAdapter.watch 的 onRemote 同型） */
  type RemoteInject = (raw: unknown) => void

  /** 带 watch 的假适配器：记录订阅、暴露 emit 与 cancel spy */
  function syncedAdapter(read: () => unknown = () => null): {
    adapter: TableColumnStateAdapter
    emit: (raw: unknown) => void
    cancel: ReturnType<typeof vi.fn>
  } {
    let callbacks: RemoteInject[] = []
    const cancel = vi.fn(() => { callbacks = [] })
    const adapter: TableColumnStateAdapter = {
      read: vi.fn(read),
      write: vi.fn(),
      watch: vi.fn((_pageId: string, callback: RemoteInject) => {
        callbacks.push(callback)
        return cancel
      }),
    }
    return {
      adapter,
      emit: raw => { for (const callback of [...callbacks]) callback(raw) },
      cancel,
    }
  }

  /** 服务端回读组合出的原始值（order / visible 远端，widths 本地） */
  const REMOTE_RAW = {
    version: TABLE_COLUMN_STATE_VERSION,
    order: ['price', 'date', 'time', 'account', 'accountId'],
    visible: ['price', 'date'],
    widths: { price: 300 },
  }

  const DEFAULT_ORDER = ['date', 'time', 'account', 'accountId', 'price']

  it('用户未操作时远端到达即 hydrate（服务端优先，仍过同一套规范化）', () => {
    const { adapter, emit } = syncedAdapter()
    const controller = useTableColumnState({
      pageId: PAGE, columns: COLUMNS, adapter, isNarrow: () => false,
    })
    expect(controller.state.value.order).toEqual(DEFAULT_ORDER)

    emit(REMOTE_RAW)

    expect(controller.state.value.order).toEqual(REMOTE_RAW.order)
    expect(controller.visibleKeys.value).toEqual(['price', 'date'])
    expect(controller.state.value.widths).toEqual({ price: 300 })
  })

  it('远端到达前用户改过顺序：远端回调不覆盖用户刚做的操作', () => {
    const { adapter, emit } = syncedAdapter()
    const controller = useTableColumnState({
      pageId: PAGE, columns: COLUMNS, adapter, isNarrow: () => false,
    })

    controller.moveColumnUp('price')
    const userOrder = [...controller.state.value.order]

    emit(REMOTE_RAW)

    expect(controller.state.value.order).toEqual(userOrder)
  })

  it('远端到达前用户改过显隐：远端回调同样不覆盖', () => {
    const { adapter, emit } = syncedAdapter()
    const controller = useTableColumnState({
      pageId: PAGE, columns: COLUMNS, adapter, isNarrow: () => false,
    })

    controller.setColumnVisible('time', false)
    const userVisible = [...controller.visibleKeys.value]

    emit(REMOTE_RAW)

    expect(controller.visibleKeys.value).toEqual(userVisible)
  })

  it('仅改列宽不算「改过顺序 / 显隐」：远端仍注入顺序与显隐', () => {
    const { adapter, emit } = syncedAdapter()
    const controller = useTableColumnState({
      pageId: PAGE, columns: COLUMNS, adapter, isNarrow: () => false,
    })

    controller.nudgeColumnWidth(
      { key: 'ArrowRight', preventDefault: vi.fn() } as unknown as KeyboardEvent,
      COLUMNS[0]!,
    )

    emit(REMOTE_RAW)

    expect(controller.state.value.order).toEqual(REMOTE_RAW.order)
    expect(controller.visibleKeys.value).toEqual(['price', 'date'])
  })

  it('hydrate 触发的 commit 不被标记成「用户已改」：第二次远端仍可注入', () => {
    const { adapter, emit } = syncedAdapter()
    const controller = useTableColumnState({
      pageId: PAGE, columns: COLUMNS, adapter, isNarrow: () => false,
    })

    emit(REMOTE_RAW)
    emit({
      ...REMOTE_RAW,
      order: ['accountId', 'account', 'time', 'date', 'price'],
    })

    expect(controller.state.value.order)
      .toEqual(['accountId', 'account', 'time', 'date', 'price'])
  })

  it('远端结构版本不符 → 按「无状态」回落默认（不猜测迁移）', () => {
    const { adapter, emit } = syncedAdapter()
    const controller = useTableColumnState({
      pageId: PAGE, columns: COLUMNS, adapter, isNarrow: () => false,
    })

    emit({
      version: TABLE_COLUMN_STATE_VERSION + 1,
      order: ['price', 'date'],
      visible: ['price'],
      widths: { price: 300 },
    })

    expect(controller.state.value).toEqual(defaultTableColumnState(COLUMNS))
  })

  it('作用域销毁时取消订阅；无 scope 时调用不告警', () => {
    const warn = vi.spyOn(console, 'warn').mockImplementation(() => {})
    try {
      // 非组件作用域（没有 effect scope）调用：不注册清理，也不触发 Vue 的告警
      const outsideScope = syncedAdapter()
      useTableColumnState({
        pageId: PAGE, columns: COLUMNS, adapter: outsideScope.adapter, isNarrow: () => false,
      })
      expect(warn).not.toHaveBeenCalled()

      const { adapter, emit, cancel } = syncedAdapter()
      const scope = effectScope()
      const controller = scope.run(() => useTableColumnState({
        pageId: PAGE, columns: COLUMNS, adapter, isNarrow: () => false,
      }))!
      expect(warn).not.toHaveBeenCalled()

      scope.stop()
      expect(cancel).toHaveBeenCalledTimes(1)
      emit(REMOTE_RAW)
      expect(controller.state.value.order).toEqual(DEFAULT_ORDER)
    } finally {
      warn.mockRestore()
    }
  })

  it('无 watch 的适配器：不订阅、写入路径与 #858 完全一致', () => {
    const storage = new MemoryStorage()
    const adapter = createTableColumnStateAdapter({ storage })
    const writeSpy = vi.spyOn(adapter, 'write')
    const controller = useTableColumnState({
      pageId: PAGE, columns: COLUMNS, adapter, isNarrow: () => false,
    })

    expect('watch' in adapter).toBe(false)
    controller.moveColumnUp('account')
    expect(writeSpy).toHaveBeenCalledTimes(1)
    expect(controller.state.value.order[1]).toBe('account')
  })
})

// ===== 响应式列集合（#1122：仪表盘「操作」列按 admin 条件动态出现 / 消失）=====

describe('useTableColumnState 响应式列集合（#1122）', () => {
  const ACTION_COLUMN: TestColumn = { key: 'action', label: '操作', kind: 'integer' }

  function setupReactive(initial: readonly TestColumn[] = COLUMNS) {
    const storage = new MemoryStorage()
    const adapter = createTableColumnStateAdapter({ storage })
    const writeSpy = vi.spyOn(adapter, 'write')
    const columns = ref<readonly TestColumn[]>(initial)
    const scope = effectScope()
    const controller = scope.run(() => useTableColumnState({
      pageId: PAGE,
      columns,
      adapter,
      isNarrow: () => false,
    }))!
    return { storage, adapter, writeSpy, columns, controller, scope }
  }

  it('新增可用列：追加到生效顺序末尾并默认可见，既有顺序与显隐不漂移，且不写存储', async () => {
    const { controller, columns, writeSpy, scope } = setupReactive()
    controller.setColumnVisible('time', false)
    controller.moveColumnUp('price')
    writeSpy.mockClear()

    columns.value = [...COLUMNS, ACTION_COLUMN]
    await nextTick()

    expect(controller.state.value.order).toEqual(['date', 'time', 'account', 'price', 'accountId', 'action'])
    expect(controller.state.value.visible).toEqual(['date', 'account', 'price', 'accountId', 'action'])
    expect(writeSpy).not.toHaveBeenCalled()
    scope.stop()
  })

  it('可用列消失：从 order / visible / widths 三处丢弃，剩余列状态保持', async () => {
    const { controller, columns, writeSpy, scope } = setupReactive()
    const account = COLUMNS.find(column => column.key === 'account')!
    controller.nudgeColumnWidth(new KeyboardEvent('keydown', { key: 'ArrowRight' }), account)
    expect(controller.state.value.widths.account).toBeGreaterThan(0)
    writeSpy.mockClear()

    columns.value = COLUMNS.filter(column => column.key !== 'account')
    await nextTick()

    expect(controller.state.value.order).toEqual(['date', 'time', 'accountId', 'price'])
    expect(controller.state.value.visible).toEqual(['date', 'time', 'accountId', 'price'])
    expect(controller.state.value.widths).toEqual({})
    expect(writeSpy).not.toHaveBeenCalled()
    scope.stop()
  })

  it('恢复默认使用当前可用列集合（不是初始列数组）', async () => {
    const { controller, columns, scope } = setupReactive()
    columns.value = [...COLUMNS, ACTION_COLUMN]
    await nextTick()

    controller.restoreDefaults()
    expect(controller.state.value.order).toEqual([
      'date', 'time', 'account', 'accountId', 'price', 'action',
    ])
    scope.stop()
  })

  it('可用列集合变化不算「用户已改列」：之后远端到达仍可 hydrate', async () => {
    const writeSpy = vi.fn()
    let remote: ((raw: unknown) => void) | null = null
    const adapter: TableColumnStateAdapter = {
      read: () => null,
      write: writeSpy,
      watch: (_pageId, callback) => {
        remote = callback
        return () => { remote = null }
      },
    }
    const columns = ref<readonly TestColumn[]>(COLUMNS)
    const scope = effectScope()
    const controller = scope.run(() => useTableColumnState({
      pageId: PAGE, columns, adapter, isNarrow: () => false,
    }))!

    columns.value = [...COLUMNS, ACTION_COLUMN]
    await nextTick()
    expect(controller.state.value.order).toEqual([
      'date', 'time', 'account', 'accountId', 'price', 'action',
    ])
    expect(writeSpy).not.toHaveBeenCalled()

    remote!({
      version: TABLE_COLUMN_STATE_VERSION,
      order: ['price', 'date', 'time', 'account', 'accountId', 'action'],
      visible: ['price', 'action'],
      widths: {},
    })
    expect(controller.state.value.order).toEqual([
      'price', 'date', 'time', 'account', 'accountId', 'action',
    ])
    expect(controller.visibleKeys.value).toEqual(['price', 'action'])
    scope.stop()
  })
})

// ===== #1175：defaultVisible 默认可见性 / 固定宽列 / 共享引擎按行测宽 / 单列重置 =====

describe('#1175 defaultVisible 默认可见性', () => {
  const HIDDEN_COLUMNS: readonly TestColumn[] = [
    ...COLUMNS,
    { key: 'longTotal', label: '多总', kind: 'integer', defaultVisible: false },
  ]
  const DEFAULT_ORDER = [...COLUMNS.map(column => column.key), 'longTotal']
  const DEFAULT_VISIBLE = COLUMNS.map(column => column.key)

  it('默认状态：order 含全部列（含默认隐藏列），visible 只含 defaultVisible !== false 的列', () => {
    expect(defaultTableColumnState(HIDDEN_COLUMNS)).toEqual({
      version: TABLE_COLUMN_STATE_VERSION,
      order: DEFAULT_ORDER,
      visible: DEFAULT_VISIBLE,
      widths: {},
    })
  })

  it('新增列按 defaultVisible 决定可见性：旧状态里没出现过的默认隐藏列追加到 order 末尾但不进 visible', () => {
    const state = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: COLUMNS.map(column => column.key),
      visible: COLUMNS.map(column => column.key),
      widths: { date: 160 },
    }, HIDDEN_COLUMNS)
    expect(state.order).toEqual(DEFAULT_ORDER)
    expect(state.visible).toEqual(DEFAULT_VISIBLE)
    expect(state.widths).toEqual({ date: 160 })
  })

  it('新增列在列数组中间声明时仍追加到末尾；默认隐藏的新增列不可见', () => {
    const middleColumns: readonly TestColumn[] = [
      { key: 'date', label: '日期', kind: 'date' },
      { key: 'hiddenMid', label: '隐藏中列', kind: 'integer', defaultVisible: false },
      { key: 'price', label: '价格', kind: 'real' },
      { key: 'shownNew', label: '新增可见', kind: 'text' },
    ]
    const state = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: ['price', 'date'],
      visible: ['price'],
      widths: {},
    }, middleColumns)
    expect(state.order).toEqual(['price', 'date', 'hiddenMid', 'shownNew'])
    // price 旧状态里出现过且在 visible → 可见；date 出现过但不在 visible → 保持隐藏；
    // hiddenMid 新增 + defaultVisible=false → 隐藏；shownNew 新增 + 缺省 true → 可见
    expect(state.visible).toEqual(['price', 'shownNew'])
  })

  it('持久化已有 visible 优先：旧状态里显式隐藏的列保持隐藏、显式显示的默认隐藏列保持可见', () => {
    const state = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: DEFAULT_ORDER,
      visible: ['date', 'time', 'account', 'accountId', 'longTotal'],
      widths: {},
    }, HIDDEN_COLUMNS)
    expect(state.visible).toEqual(['date', 'time', 'account', 'accountId', 'longTotal'])
    // price 在 order 里出现过但不在 visible → 保持隐藏；longTotal 被用户勾显 → 保持可见
    expect(state.visible).not.toContain('price')
    expect(state.visible).toContain('longTotal')
  })

  it('旧状态里已有默认隐藏列但未勾显（order 有、visible 无）→ 保持隐藏，不被当成新增列置可见', () => {
    const state = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: DEFAULT_ORDER,
      visible: DEFAULT_VISIBLE,
      widths: {},
    }, HIDDEN_COLUMNS)
    expect(state.visible).toEqual(DEFAULT_VISIBLE)
    expect(state.visible).not.toContain('longTotal')
  })

  it('visible 字段缺失 / 非数组 / 混入非字符串 → 回落默认可见性（defaultVisible，不是全部可见）', () => {
    const raws: unknown[] = [
      { version: TABLE_COLUMN_STATE_VERSION, order: DEFAULT_ORDER, widths: { price: 240 } },
      { version: TABLE_COLUMN_STATE_VERSION, order: DEFAULT_ORDER, visible: 'garbage', widths: {} },
      { version: TABLE_COLUMN_STATE_VERSION, order: DEFAULT_ORDER, visible: [1, 2], widths: {} },
    ]
    for (const raw of raws) {
      const state = normalizeTableColumnState(raw, HIDDEN_COLUMNS)
      expect(state.order).toEqual(DEFAULT_ORDER)
      expect(state.visible).toEqual(DEFAULT_VISIBLE)
      expect(state.visible).not.toContain('longTotal')
    }
    // 宽度仍被保留（回落只影响显隐字段）
    expect(normalizeTableColumnState(raws[0], HIDDEN_COLUMNS).widths).toEqual({ price: 240 })
  })

  it('显式空 visible（用户隐藏全部列）仍是合法状态，默认隐藏列也不复活', () => {
    const state = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: DEFAULT_ORDER,
      visible: [],
      widths: {},
    }, HIDDEN_COLUMNS)
    expect(state.visible).toEqual([])
  })

  it('restoreDefaults 回到默认状态（含默认隐藏列保持隐藏）；applyState 撤销可恢复', () => {
    const storage = new MemoryStorage()
    const adapter = createTableColumnStateAdapter({ storage })
    const controller = useTableColumnState({
      pageId: PAGE,
      columns: HIDDEN_COLUMNS,
      adapter,
      isNarrow: () => false,
    })
    controller.setColumnVisible('longTotal', true)
    controller.moveColumnUp('price')
    controller.nudgeColumnWidth(
      { key: 'ArrowRight', preventDefault: vi.fn() } as unknown as KeyboardEvent,
      COLUMNS[0]!,
    )
    expect(controller.visibleKeys.value).toContain('longTotal')
    const before = controller.state.value

    const previous = controller.restoreDefaults()
    expect(previous).toEqual(before)
    expect(controller.state.value).toEqual(defaultTableColumnState(HIDDEN_COLUMNS))
    expect(controller.visibleColumns.value.map(column => column.key)).toEqual(DEFAULT_VISIBLE)

    controller.applyState(previous)
    expect(controller.visibleKeys.value).toContain('longTotal')
    expect(controller.visibleKeys.value).toContain('price')
  })
})

// #1177：仪表盘持仓表的实际列集合——账户默认可见，12 个多空持仓列 defaultVisible=false。
describe('#1177 仪表盘持仓表列集合（dashboard:positions）', () => {
  const POSITION_PAGE = 'dashboard:positions'
  const POSITION_DETAIL_KEYS = [
    'longTotal', 'longToday', 'longYesterday', 'longFrozen', 'longOpenPrice', 'longPrice',
    'shortTotal', 'shortToday', 'shortYesterday', 'shortFrozen', 'shortOpenPrice', 'shortPrice',
  ] as const
  const POSITION_COLUMNS: readonly TestColumn[] = [
    { key: 'account', label: '账户', kind: 'code' },
    ...POSITION_DETAIL_KEYS.map((key): TestColumn => (
      { key, label: key, kind: key.endsWith('Price') ? 'real' : 'integer', defaultVisible: false }
    )),
  ]
  const POSITION_ORDER = ['account', ...POSITION_DETAIL_KEYS]

  it('默认状态：order 含 13 列，visible 仅账户列；多空列默认隐藏但仍可勾回', () => {
    expect(defaultTableColumnState(POSITION_COLUMNS)).toEqual({
      version: TABLE_COLUMN_STATE_VERSION,
      order: POSITION_ORDER,
      visible: ['account'],
      widths: {},
    })
  })

  it('恢复默认按 defaultVisible 收敛（已勾出的多空列重新隐藏）并返回上一状态供撤销', () => {
    const storage = new MemoryStorage()
    const adapter = createTableColumnStateAdapter({ storage })
    const controller = useTableColumnState({
      pageId: POSITION_PAGE,
      columns: POSITION_COLUMNS,
      adapter,
      isNarrow: () => false,
    })
    controller.setColumnVisible('longTotal', true)
    controller.setColumnVisible('account', false)
    controller.moveColumnUp('shortTotal')
    const before = controller.state.value
    expect(controller.visibleKeys.value).toEqual(['longTotal'])

    const previous = controller.restoreDefaults()
    expect(previous).toEqual(before)
    expect(controller.state.value).toEqual(defaultTableColumnState(POSITION_COLUMNS))
    expect(controller.visibleColumns.value.map(column => column.key)).toEqual(['account'])
    // 默认顺序回到声明顺序（账户在前、随后多 6 列、空 6 列）
    expect(controller.orderedColumns.value.map(column => column.key)).toEqual(POSITION_ORDER)

    controller.applyState(previous)
    expect(controller.visibleKeys.value).toEqual(['longTotal'])
    expect(controller.orderedColumns.value.map(column => column.key)).toEqual([
      'account', 'longTotal', 'longToday', 'longYesterday', 'longFrozen', 'longOpenPrice',
      'shortTotal', 'longPrice', 'shortToday', 'shortYesterday', 'shortFrozen', 'shortOpenPrice',
      'shortPrice',
    ])
  })
})

describe('#1175 fixedWidth 固定宽列', () => {
  const FIXED_COLUMNS: readonly TestColumn[] = [
    ...COLUMNS,
    { key: 'select', label: '选择', kind: 'code', fixedWidth: 24 },
  ]

  function setupFixed(seed?: Record<string, unknown>) {
    const storage = new MemoryStorage()
    if (seed !== undefined) storage.seed(TABLE_COLUMN_STATE_STORAGE_KEY, JSON.stringify({ [PAGE]: seed }))
    const adapter = createTableColumnStateAdapter({ storage })
    const controller = useTableColumnState({
      pageId: PAGE,
      columns: FIXED_COLUMNS,
      adapter,
      isNarrow: () => false,
    })
    return { storage, controller }
  }

  it('normalize 丢弃固定宽列的 widths 覆盖，保留其它列覆盖', () => {
    const state = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: FIXED_COLUMNS.map(column => column.key),
      visible: FIXED_COLUMNS.map(column => column.key),
      widths: { select: 300, date: 200, price: 5000 },
    }, FIXED_COLUMNS)
    expect(state.widths).toEqual({ date: 200, price: COLUMN_MAX_WIDTH })
    expect(state.widths).not.toHaveProperty('select')
  })

  it('固定宽压过覆盖与自适应（纯函数 + 控制器）', () => {
    const selectColumn = FIXED_COLUMNS[FIXED_COLUMNS.length - 1]!
    const base = defaultTableColumnState(FIXED_COLUMNS)
    expect(tableColumnWidth({ ...base, widths: { select: 300 } }, selectColumn)).toBe(24)
    expect(tableColumnWidth(base, selectColumn)).toBe(24)

    const { controller } = setupFixed({
      version: TABLE_COLUMN_STATE_VERSION,
      order: FIXED_COLUMNS.map(column => column.key),
      visible: FIXED_COLUMNS.map(column => column.key),
      widths: { select: 300, date: 200 },
    })
    // 持久化残留的固定列覆盖在载入规范化时被丢弃
    expect(controller.state.value.widths).toEqual({ date: 200 })
    expect(controller.adaptiveWidthOf(selectColumn)).toBe(24)
    expect(controller.columnWidthOf(selectColumn)).toBe(24)
    expect(controller.cellStyle('select')).toEqual({ width: '24px', order: 6 })
  })

  it('固定宽列不参与拖拽 / 键盘覆盖：不进入拖拽会话、不写覆盖、不持久化', () => {
    const { storage, controller } = setupFixed({
      version: TABLE_COLUMN_STATE_VERSION,
      order: FIXED_COLUMNS.map(column => column.key),
      visible: FIXED_COLUMNS.map(column => column.key),
      widths: {},
    })
    const selectColumn = FIXED_COLUMNS[FIXED_COLUMNS.length - 1]!
    const dateColumn = FIXED_COLUMNS[0]!
    storage.writes = 0

    const down = new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true, cancelable: true })
    controller.startColumnResize(down, selectColumn)
    expect(controller.isColumnResizing.value).toBe(false)
    expect(down.defaultPrevented).toBe(false)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 300 }))
    expect(controller.columnWidthOf(selectColumn)).toBe(24)
    expect(controller.state.value.widths).toEqual({})

    const left = { key: 'ArrowLeft', preventDefault: vi.fn() } as unknown as KeyboardEvent
    const right = { key: 'ArrowRight', preventDefault: vi.fn() } as unknown as KeyboardEvent
    expect(controller.nudgeColumnWidth(left, selectColumn)).toBe(false)
    expect(controller.nudgeColumnWidth(right, selectColumn)).toBe(false)
    expect(controller.state.value.widths).toEqual({})
    expect(storage.writes).toBe(0)

    // 非固定列仍可正常键盘覆盖（对照：不是整张表都禁用了覆盖）
    expect(controller.nudgeColumnWidth(
      { key: 'ArrowRight', preventDefault: vi.fn() } as unknown as KeyboardEvent,
      dateColumn,
    )).toBe(true)
    expect(controller.state.value.widths).toEqual({ date: 64 + COLUMN_WIDTH_STEP })
  })
})

describe('#1175 共享引擎按已加载行测宽（loadedRows + cellText + 注入 measure）', () => {
  interface TestRow {
    id: number
    cells: Record<string, string>
  }
  /** 独立 oracle：每字符 10px；列宽 = clamp(max(表头, 行最宽, 显式 minWidth) + 24, 64, 640) */
  const measure = (text: string): number => text.length * 10

  function setupAdaptive(columns: Ref<readonly TestColumn[]>, rows: Ref<readonly TestRow[]>) {
    const storage = new MemoryStorage()
    const adapter = createTableColumnStateAdapter({ storage })
    const controller = useTableColumnState<TestColumn, TestRow>({
      pageId: PAGE,
      columns,
      adapter,
      isNarrow: () => false,
      loadedRows: rows,
      cellText: (row, column) => row.cells[column.key] ?? '',
      measureText: measure,
    })
    return { storage, controller }
  }

  it('无行数据：按表头 + 显式 minWidth（列类型不参与；日期/时间/价格 20+24 夹 64，账户名称 40+24=64，账户 ID 50+24=74）', () => {
    const columns = ref<readonly TestColumn[]>(COLUMNS)
    const rows = ref<readonly TestRow[]>([])
    const { controller } = setupAdaptive(columns, rows)
    expect(COLUMNS.map(column => controller.columnWidthOf(column))).toEqual([
      64, 64, 64, 74, 64,
    ])
    expect(COLUMNS.map(column => controller.adaptiveWidthOf(column))).toEqual([
      64, 64, 64, 74, 64,
    ])
  })

  it('已加载行该列最宽值撑宽列宽；其它列不受影响', () => {
    const columns = ref<readonly TestColumn[]>(COLUMNS)
    const rows = ref<readonly TestRow[]>([
      { id: 1, cells: { price: '1', account: 'acc_a' } },
      { id: 2, cells: { price: 'x'.repeat(20), account: 'acc_b' } },
    ])
    const { controller } = setupAdaptive(columns, rows)
    // price：行最宽 20 字符 = 200 > 表头 20 → 200 + 24
    expect(controller.columnWidthOf(COLUMNS[4]!)).toBe(224)
    // account：行值 5 字符 = 50 > 表头 40 → 50 + 24 = 74
    expect(controller.columnWidthOf(COLUMNS[2]!)).toBe(74)
    expect(controller.columnWidthOf(COLUMNS[0]!)).toBe(64)
  })

  it('loadedRows 变化 → 自适应重算（只按已加载行集合）', async () => {
    const columns = ref<readonly TestColumn[]>(COLUMNS)
    const rows = ref<readonly TestRow[]>([{ id: 1, cells: { price: '1' } }])
    const { controller } = setupAdaptive(columns, rows)
    expect(controller.columnWidthOf(COLUMNS[4]!)).toBe(64)

    rows.value = [{ id: 1, cells: { price: 'x'.repeat(30) } }]
    await nextTick()
    expect(controller.columnWidthOf(COLUMNS[4]!)).toBe(300 + 24)
    expect(controller.adaptiveWidthOf(COLUMNS[4]!)).toBe(300 + 24)
    expect(controller.columnWidthOf(COLUMNS[0]!)).toBe(64)
  })

  it('覆盖优先于自适应且不随新数据变化（新数据只撑宽未覆盖列）', async () => {
    const columns = ref<readonly TestColumn[]>(COLUMNS)
    const rows = ref<readonly TestRow[]>([{ id: 1, cells: { price: '1' } }])
    const { storage, controller } = setupAdaptive(columns, rows)
    const priceColumn = COLUMNS[4]!
    controller.nudgeColumnWidth(
      { key: 'ArrowRight', preventDefault: vi.fn() } as unknown as KeyboardEvent,
      priceColumn,
    )
    expect(controller.columnWidthOf(priceColumn)).toBe(64 + COLUMN_WIDTH_STEP)
    const storedAfterNudge = storage.raw(TABLE_COLUMN_STATE_STORAGE_KEY)
    expect(JSON.parse(storedAfterNudge ?? '{}')[PAGE].widths).toEqual({ price: 64 + COLUMN_WIDTH_STEP })
    storage.writes = 0

    // 新数据到达：自适应涨到 300 + 24，覆盖值仍是 80
    rows.value = [{ id: 2, cells: { price: 'x'.repeat(30), account: 'x'.repeat(20) } }]
    await nextTick()
    expect(controller.adaptiveWidthOf(priceColumn)).toBe(324)
    expect(controller.columnWidthOf(priceColumn)).toBe(64 + COLUMN_WIDTH_STEP)
    // account 未被覆盖 → 跟随新数据从 64 涨到 224
    expect(controller.columnWidthOf(COLUMNS[2]!)).toBe(224)
    // 覆盖不因数据变化重写存储
    expect(storage.writes).toBe(0)
    expect(storage.raw(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(storedAfterNudge)
  })

  it('headerFont / cellFont 透传到测量函数（交易五表按 12px 单元格字体现测，不沿用仪表盘 15px）', () => {
    const seen: { text: string; font: string }[] = []
    const storage = new MemoryStorage()
    const adapter = createTableColumnStateAdapter({ storage })
    const controller = useTableColumnState<TestColumn, TestRow>({
      pageId: PAGE,
      columns: COLUMNS,
      adapter,
      isNarrow: () => false,
      loadedRows: [{ id: 1, cells: { price: '1' } }],
      cellText: (row, column) => row.cells[column.key] ?? '',
      headerFont: '500 11px test-header',
      cellFont: '400 12px test-cell',
      measureText: (text, font) => {
        seen.push({ text, font })
        return text.length * 10
      },
    })
    // 触发一次自适应计算：表头文本走 headerFont、已加载行文本走 cellFont
    expect(controller.columnWidthOf(COLUMNS[0]!)).toBe(64)
    expect(seen.find(entry => entry.text === '日期')?.font).toBe('500 11px test-header')
    expect(seen.find(entry => entry.text === '1')?.font).toBe('400 12px test-cell')
  })

  it('列集合变化 → 自适应重算（新增列获得自己的默认宽度）', async () => {
    const columns = ref<readonly TestColumn[]>(COLUMNS)
    const rows = ref<readonly TestRow[]>([{ id: 1, cells: { price: '1' } }])
    const { controller } = setupAdaptive(columns, rows)

    const extra: TestColumn = { key: 'extra', label: '附加列', kind: 'text' }
    columns.value = [...COLUMNS, extra]
    await nextTick()
    // 新列：表头 3 字符 = 30 + 24 = 54 → 夹到下限 64（列类型不参与）；既有列宽度不变
    expect(controller.columnWidthOf(extra)).toBe(64)
    expect(controller.columnWidthOf(COLUMNS[4]!)).toBe(64)
  })

  it('resetColumnWidth 单列清除：只清该列覆盖并落盘，保留其它覆盖、顺序与显隐', () => {
    const storage = new MemoryStorage()
    const adapter = createTableColumnStateAdapter({ storage })
    const controller = useTableColumnState<TestColumn, TestRow>({
      pageId: PAGE,
      columns: COLUMNS,
      adapter,
      isNarrow: () => false,
      loadedRows: [{ id: 1, cells: { price: 'x'.repeat(20) } }],
      cellText: (row, column) => row.cells[column.key] ?? '',
      measureText: measure,
    })
    const dateColumn = COLUMNS[0]!
    const priceColumn = COLUMNS[4]!
    const nudge = (column: TestColumn) => controller.nudgeColumnWidth(
      { key: 'ArrowRight', preventDefault: vi.fn() } as unknown as KeyboardEvent,
      column,
    )
    nudge(dateColumn) // 64 → 80（表头 20 + 24 = 44 夹到下限 64）
    nudge(priceColumn) // 224 → 240
    controller.moveColumnUp('price')
    controller.setColumnVisible('time', false)
    const movedOrder = [...controller.state.value.order]
    const movedVisible = [...controller.state.value.visible]
    storage.writes = 0

    controller.resetColumnWidth(priceColumn)
    // 只清 price 的覆盖：回到自适应 224；date 覆盖保留
    expect(controller.state.value.widths).toEqual({ date: 80 })
    expect(controller.columnWidthOf(priceColumn)).toBe(224)
    expect(controller.columnWidthOf(dateColumn)).toBe(80)
    expect(controller.hasWidthOverrides.value).toBe(true)
    expect(controller.state.value.order).toEqual(movedOrder)
    expect(controller.state.value.visible).toEqual(movedVisible)
    expect(storage.writes).toBe(1)
    const saved = JSON.parse(storage.raw(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')
    expect(saved[PAGE]).toMatchObject({
      order: movedOrder,
      visible: movedVisible,
      widths: { date: 80 },
    })

    // 清除最后一列覆盖 → 覆盖为空、hasWidthOverrides false
    controller.resetColumnWidth(dateColumn)
    expect(controller.state.value.widths).toEqual({})
    expect(controller.hasWidthOverrides.value).toBe(false)
    expect(storage.writes).toBe(2)
    expect(JSON.parse(storage.raw(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')[PAGE].widths).toEqual({})

    // 无覆盖时再重置 = no-op（不再写存储）
    controller.resetColumnWidth(dateColumn)
    expect(storage.writes).toBe(2)
  })
})

describe('#1231 固定核心列纳入列宽引擎', () => {
  const CORE_PAGE = 'dashboard:positions'
  const CORE_COLUMNS: readonly TestColumn[] = [
    { key: 'contract', label: '合约代码', kind: 'code' },
    { key: 'positionDelta', label: '持仓差值', kind: 'integer' },
    { key: 'accountNet', label: '账户净仓', kind: 'integer' },
    { key: 'strategyNet', label: '策略净仓', kind: 'integer' },
  ]
  const FIXED_COLUMNS: readonly TestColumn[] = [
    ...COLUMNS,
    { key: 'select', label: '选择', kind: 'code', fixedWidth: 24 },
  ]

  interface TestRow {
    id: number
    cells: Record<string, string>
  }
  /** 独立 oracle：每字符 10px；自适应 = clamp(max(表头, 行最宽, 显式 minWidth) + 24, 64, 640) */
  const measure = (text: string): number => text.length * 10
  const ROWS: readonly TestRow[] = [
    {
      id: 1,
      cells: {
        contract: 'IF2406',
        positionDelta: '12345',
        accountNet: '9'.repeat(70),
        strategyNet: 'x'.repeat(25),
      },
    },
    {
      id: 2,
      cells: {
        contract: 'RB2501_LONG_NAME',
        positionDelta: '1',
        accountNet: '0',
        strategyNet: 'abc',
      },
    },
  ]
  /** 核心列自适应 oracle（ROWS）：184（合约 160+24）/ 74（持仓差值 50+24）/ 640（行最宽 700+24 封顶）/ 274（策略净仓 250+24） */
  const CORE_WIDTHS = [184, 74, 640, 274] as const
  /** 无行数据 oracle（只按表头，列类型不参与）：四列表头均 40+24=64 */
  const CORE_WIDTHS_NO_ROWS = [64, 64, 64, 64] as const

  const arrow = (key: 'ArrowLeft' | 'ArrowRight'): KeyboardEvent => (
    { key, preventDefault: vi.fn() } as unknown as KeyboardEvent
  )

  function setupCore(options: {
    storage?: MemoryStorage
    columns?: MaybeRefOrGetter<readonly TestColumn[]>
    fixedCoreColumns?: MaybeRefOrGetter<readonly TestColumn[]>
    rows?: MaybeRefOrGetter<readonly TestRow[]>
  } = {}) {
    const storage = options.storage ?? new MemoryStorage()
    const adapter = createTableColumnStateAdapter({ storage })
    const controller = useTableColumnState<TestColumn, TestRow>({
      pageId: CORE_PAGE,
      columns: options.columns ?? COLUMNS,
      fixedCoreColumns: options.fixedCoreColumns ?? CORE_COLUMNS,
      adapter,
      isNarrow: () => false,
      loadedRows: options.rows ?? [],
      cellText: (row, column) => row.cells[column.key] ?? '',
      measureText: measure,
    })
    return { storage, adapter, controller }
  }

  it('normalizeTableColumnState 3 参：保留核心列 widths（夹 64–1200），丢弃未知 / 固定宽列覆盖；核心 key 在 order/visible 被忽略', () => {
    const raw = {
      version: TABLE_COLUMN_STATE_VERSION,
      order: [...CORE_COLUMNS.map(column => column.key), ...FIXED_COLUMNS.map(column => column.key), 'ghost'],
      visible: ['contract', 'positionDelta', ...FIXED_COLUMNS.map(column => column.key), 'ghost'],
      widths: {
        contract: 200,
        positionDelta: 12,
        accountNet: 5000,
        strategyNet: 320,
        select: 300,
        ghost: 400,
        date: 180,
      },
    }
    const state = normalizeTableColumnState(raw, FIXED_COLUMNS, CORE_COLUMNS)
    expect(state.widths).toEqual({
      contract: 200,
      positionDelta: COLUMN_MIN_WIDTH,
      accountNet: COLUMN_MAX_WIDTH,
      strategyNet: 320,
      date: 180,
    })
    expect(state.widths).not.toHaveProperty('select')
    expect(state.widths).not.toHaveProperty('ghost')
    const adjustableKeys = FIXED_COLUMNS.map(column => column.key)
    expect(state.order).toEqual(adjustableKeys)
    expect(state.visible).toEqual(adjustableKeys)
    for (const column of CORE_COLUMNS) {
      expect(state.order).not.toContain(column.key)
      expect(state.visible).not.toContain(column.key)
    }
  })

  it('2 参 normalize 行为不变：核心列 key 在 order/visible/widths 按未知列丢弃；第 3 参下 defaultVisible 等行为不变', () => {
    const raw = {
      version: TABLE_COLUMN_STATE_VERSION,
      order: ['contract', ...COLUMNS.map(column => column.key)],
      visible: ['contract', ...COLUMNS.map(column => column.key)],
      widths: { contract: 200, date: 180, unknown: 300 },
    }
    const twoArg = normalizeTableColumnState(raw, COLUMNS)
    expect(twoArg.order).toEqual(COLUMNS.map(column => column.key))
    expect(twoArg.visible).toEqual(COLUMNS.map(column => column.key))
    expect(twoArg.widths).toEqual({ date: 180 })
    expect(normalizeTableColumnState(raw, COLUMNS, [])).toEqual(twoArg)

    const extraHidden: TestColumn = { key: 'extraHidden', label: '新增隐藏', kind: 'text', defaultVisible: false }
    const extraVisible: TestColumn = { key: 'extraVisible', label: '新增可见', kind: 'text' }
    const withExtras = [...COLUMNS, extraHidden, extraVisible]
    const withCore = normalizeTableColumnState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: COLUMNS.map(column => column.key),
      visible: ['date'],
      widths: { contract: 200 },
    }, withExtras, CORE_COLUMNS)
    expect(withCore.order).toEqual([...COLUMNS.map(column => column.key), 'extraHidden', 'extraVisible'])
    expect(withCore.visible).toEqual(['date', 'extraVisible'])
    expect(withCore.widths).toEqual({ contract: 200 })
  })

  it('控制器：核心列自适应宽度按表头 / 行最宽 / 显式 minWidth 夹 64–640（loadedRows + cellText + 注入 measure）', () => {
    const { controller } = setupCore({ rows: ROWS })
    expect(CORE_COLUMNS.map(column => controller.adaptiveWidthOf(column))).toEqual([...CORE_WIDTHS])
    expect(CORE_COLUMNS.map(column => controller.columnWidthOf(column))).toEqual([...CORE_WIDTHS])
    const noRows = setupCore({ rows: [] }).controller
    expect(CORE_COLUMNS.map(column => noRows.adaptiveWidthOf(column)))
      .toEqual([...CORE_WIDTHS_NO_ROWS])
    expect(CORE_COLUMNS.map(column => noRows.columnWidthOf(column)))
      .toEqual([...CORE_WIDTHS_NO_ROWS])
  })

  it('控制器：核心列 style 仅 width（无 order / display）、isColumnVisible 恒 true；不进 orderedColumns / visibleColumns / visibleKeys / 列设置动作', () => {
    const { controller } = setupCore({ rows: ROWS })
    const contract = CORE_COLUMNS[0]!
    const accountNet = CORE_COLUMNS[2]!
    expect(controller.columnStyleOf(contract)).toEqual({ width: '184px' })
    expect(controller.cellStyle(contract.key)).toEqual({ width: '184px' })
    expect(controller.columnStyleOf(accountNet)).toEqual({ width: '640px' })
    expect(controller.cellStyle(accountNet.key)).toEqual({ width: '640px' })
    expect(controller.cellStyle(contract.key)).not.toHaveProperty('order')
    expect(controller.cellStyle(contract.key)).not.toHaveProperty('display')
    expect(controller.columnStyleOf(contract)).not.toHaveProperty('order')
    expect(controller.columnStyleOf(contract)).not.toHaveProperty('display')
    for (const column of CORE_COLUMNS) {
      expect(controller.isColumnVisible(column.key)).toBe(true)
    }
    expect(controller.isColumnVisible('ghost')).toBe(false)
    expect(() => controller.cellStyle('ghost')).toThrow('unknown column: ghost')

    const adjustableKeys = COLUMNS.map(column => column.key)
    expect(controller.state.value.order).toEqual(adjustableKeys)
    expect(controller.state.value.visible).toEqual(adjustableKeys)
    expect(controller.orderedColumns.value.map(column => column.key)).toEqual(adjustableKeys)
    expect(controller.visibleColumns.value.map(column => column.key)).toEqual(adjustableKeys)
    expect(controller.visibleKeys.value).toEqual(adjustableKeys)
    expect(controller.narrowHiddenKeys.value).toEqual(['accountId'])
    for (const column of CORE_COLUMNS) {
      expect(controller.state.value.order).not.toContain(column.key)
      expect(controller.state.value.visible).not.toContain(column.key)
    }

    // 隐藏可调列不影响核心列渲染；核心列不能通过列设置动作改显隐 / 排序
    controller.setColumnVisible('date', false)
    expect(controller.isColumnVisible(contract.key)).toBe(true)
    expect(controller.cellStyle(contract.key)).toEqual({ width: '184px' })
    expect(controller.isColumnVisible('date')).toBe(false)
    expect(controller.cellStyle('date')).toEqual({ display: 'none' })
    const orderBefore = [...controller.state.value.order]
    controller.moveColumnUp(contract.key)
    controller.setColumnVisible(contract.key, false)
    expect(controller.state.value.order).toEqual(orderBefore)
    expect(controller.isColumnVisible(contract.key)).toBe(true)
  })

  it('核心列可键盘微调 / 拖拽覆盖：nudge 返回 true、±16、startColumnResize 进入会话、widths 只本地持久化', () => {
    const { storage, controller } = setupCore({ rows: ROWS })
    const contract = CORE_COLUMNS[0]!
    storage.writes = 0

    expect(controller.hasWidthOverrides.value).toBe(false)
    expect(controller.nudgeColumnWidth(arrow('ArrowRight'), contract)).toBe(true)
    expect(controller.columnWidthOf(contract)).toBe(184 + COLUMN_WIDTH_STEP)
    expect(controller.state.value.widths).toEqual({ contract: 200 })
    expect(controller.hasWidthOverrides.value).toBe(true)
    expect(storage.writes).toBe(1)
    const saved = JSON.parse(storage.raw(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')
    expect(saved[CORE_PAGE].widths).toEqual({ contract: 200 })

    expect(controller.nudgeColumnWidth(arrow('ArrowLeft'), contract)).toBe(true)
    expect(controller.columnWidthOf(contract)).toBe(184)

    // startColumnResize 对核心列不是固定宽 no-op：进入拖拽会话
    const down = new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true, cancelable: true })
    controller.startColumnResize(down, contract)
    expect(controller.isColumnResizing.value).toBe(true)
    expect(down.defaultPrevented).toBe(true)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 150 }))
    expect(controller.columnWidthOf(contract)).toBe(184 + 50)
    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(controller.isColumnResizing.value).toBe(false)
    expect(controller.state.value.widths).toEqual({ contract: 234 })
    expect(JSON.parse(storage.raw(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')[CORE_PAGE].widths)
      .toEqual({ contract: 234 })
  })

  it('核心列覆盖计入 hasWidthOverrides；resetColumnWidth / resetColumnWidths / restoreDefaults 清理核心与可调覆盖', () => {
    const { storage, controller } = setupCore({ rows: ROWS })
    const contract = CORE_COLUMNS[0]!
    const date = COLUMNS[0]!
    expect(controller.hasWidthOverrides.value).toBe(false)

    controller.nudgeColumnWidth(arrow('ArrowRight'), contract)
    expect(controller.state.value.widths).toEqual({ contract: 200 })
    expect(controller.hasWidthOverrides.value).toBe(true)
    storage.writes = 0
    controller.resetColumnWidth(contract)
    expect(controller.state.value.widths).toEqual({})
    expect(controller.columnWidthOf(contract)).toBe(184)
    expect(controller.hasWidthOverrides.value).toBe(false)
    expect(storage.writes).toBe(1)
    expect(JSON.parse(storage.raw(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')[CORE_PAGE].widths).toEqual({})

    // resetColumnWidths：核心 + 可调覆盖一起清空
    controller.nudgeColumnWidth(arrow('ArrowRight'), contract)
    controller.nudgeColumnWidth(arrow('ArrowRight'), date)
    expect(controller.state.value.widths).toEqual({ contract: 200, date: 80 })
    controller.resetColumnWidths()
    expect(controller.state.value.widths).toEqual({})
    expect(controller.columnWidthOf(contract)).toBe(184)
    expect(controller.columnWidthOf(date)).toBe(64)
    expect(controller.hasWidthOverrides.value).toBe(false)
    expect(JSON.parse(storage.raw(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')[CORE_PAGE].widths).toEqual({})

    // restoreDefaults：清空核心覆盖并恢复默认顺序 / 显隐
    controller.nudgeColumnWidth(arrow('ArrowRight'), contract)
    controller.nudgeColumnWidth(arrow('ArrowRight'), date)
    controller.moveColumnDown('date')
    controller.setColumnVisible('time', false)
    const before = controller.state.value
    const previous = controller.restoreDefaults()
    expect(previous).toEqual(before)
    expect(controller.state.value).toEqual(defaultTableColumnState(COLUMNS))
    expect(controller.state.value.widths).toEqual({})
    expect(controller.columnWidthOf(contract)).toBe(184)
    expect(controller.hasWidthOverrides.value).toBe(false)
  })

  it('初始化 / hydrate：远端 raw（order/visible + 本地 widths）按 3 参 normalize 保留合法核心 widths、丢弃未知 / 固定宽 key', () => {
    const storage = new MemoryStorage()
    storage.seed(TABLE_COLUMN_STATE_STORAGE_KEY, JSON.stringify({
      [CORE_PAGE]: {
        version: TABLE_COLUMN_STATE_VERSION,
        order: ['contract', ...FIXED_COLUMNS.map(column => column.key), 'ghost'],
        visible: ['contract', ...FIXED_COLUMNS.map(column => column.key), 'ghost'],
        widths: { contract: 236, select: 300, ghost: 400, date: 180 },
      },
    }))
    let onRemote: ((raw: unknown) => void) | undefined
    const local = createTableColumnStateAdapter({ storage })
    const watchAdapter: TableColumnStateAdapter = {
      read: pageId => local.read(pageId),
      write: (pageId, state) => local.write(pageId, state),
      watch: (_pageId, callback) => {
        onRemote = callback
        return () => {}
      },
    }
    const controller = useTableColumnState<TestColumn, TestRow>({
      pageId: CORE_PAGE,
      columns: FIXED_COLUMNS,
      fixedCoreColumns: CORE_COLUMNS,
      adapter: watchAdapter,
      isNarrow: () => false,
      loadedRows: [],
      cellText: (row, column) => row.cells[column.key] ?? '',
      measureText: measure,
    })
    const adjustableKeys = FIXED_COLUMNS.map(column => column.key)
    expect(controller.state.value.widths).toEqual({ contract: 236, date: 180 })
    expect(controller.state.value.order).toEqual(adjustableKeys)
    expect(controller.state.value.visible).toEqual(adjustableKeys)
    expect(controller.columnWidthOf(CORE_COLUMNS[0]!)).toBe(236)

    // 远端到达（sync 适配器组装 order/visible + 本地 widths）：order/visible 生效、核心 widths 保留
    onRemote!({
      version: TABLE_COLUMN_STATE_VERSION,
      order: ['contract', ...FIXED_COLUMNS.map(column => column.key).reverse()],
      visible: ['price', 'select', 'contract'],
      widths: { contract: 236, select: 300, ghost: 400, date: 180 },
    })
    const reversed = FIXED_COLUMNS.map(column => column.key).reverse()
    expect(controller.state.value.order).toEqual(reversed)
    expect(controller.state.value.visible).toEqual(['select', 'price'])
    expect(controller.state.value.widths).toEqual({ contract: 236, date: 180 })
    expect(controller.orderedColumns.value.map(column => column.key)).toEqual(reversed)
  })

  it('applyState：按 3 参 normalize 保留核心 widths、丢弃未知 key，核心 key 不进 order/visible', () => {
    const { controller } = setupCore({ rows: [] })
    const reversed = COLUMNS.map(column => column.key).reverse()
    controller.applyState({
      version: TABLE_COLUMN_STATE_VERSION,
      order: [...reversed, 'contract'],
      visible: ['price', 'contract'],
      widths: { contract: 260, unknown: 300, date: 170 },
    })
    expect(controller.state.value.order).toEqual(reversed)
    expect(controller.state.value.visible).toEqual(['price'])
    expect(controller.state.value.widths).toEqual({ contract: 260, date: 170 })
    expect(controller.columnWidthOf(CORE_COLUMNS[0]!)).toBe(260)
    expect(controller.cellStyle(CORE_COLUMNS[0]!.key)).toEqual({ width: '260px' })
  })

  it('watch：可调列集合变化不影响核心列 widths、核心列不混入 order/visible；核心列集合变化也收敛', async () => {
    const storage = new MemoryStorage()
    const columns = ref<readonly TestColumn[]>(COLUMNS)
    const core = ref<readonly TestColumn[]>(CORE_COLUMNS)
    const rows = ref<readonly TestRow[]>(ROWS)
    const adapter = createTableColumnStateAdapter({ storage })
    const controller = useTableColumnState<TestColumn, TestRow>({
      pageId: CORE_PAGE,
      columns,
      fixedCoreColumns: core,
      adapter,
      isNarrow: () => false,
      loadedRows: rows,
      cellText: (row, column) => row.cells[column.key] ?? '',
      measureText: measure,
    })
    const contract = CORE_COLUMNS[0]!
    controller.nudgeColumnWidth(arrow('ArrowRight'), contract)
    expect(controller.state.value.widths).toEqual({ contract: 200 })
    const stored = storage.raw(TABLE_COLUMN_STATE_STORAGE_KEY)

    // 新增可调列：核心列 widths 保留，核心列不混入 order / visible
    const extra: TestColumn = { key: 'extra', label: '附加列', kind: 'text' }
    columns.value = [...COLUMNS, extra]
    await nextTick()
    expect(controller.state.value.widths).toEqual({ contract: 200 })
    expect(controller.state.value.order).toEqual([...COLUMNS.map(column => column.key), 'extra'])
    expect(controller.state.value.visible).toEqual([...COLUMNS.map(column => column.key), 'extra'])
    for (const column of CORE_COLUMNS) {
      expect(controller.state.value.order).not.toContain(column.key)
      expect(controller.state.value.visible).not.toContain(column.key)
    }
    expect(controller.columnWidthOf(contract)).toBe(200)
    // 列集合收敛不落盘
    expect(storage.raw(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(stored)

    // 移除可调列：核心列 widths 仍在；被移除列从 order / visible 丢弃
    const kept = COLUMNS.filter(column => column.key !== 'time')
    columns.value = kept
    await nextTick()
    expect(controller.state.value.widths).toEqual({ contract: 200 })
    expect(controller.state.value.order).toEqual(kept.map(column => column.key))
    expect(controller.state.value.visible).toEqual(kept.map(column => column.key))
    expect(controller.isColumnVisible(contract.key)).toBe(true)

    // 固定核心列集合变化：被移除核心列的 widths 经同一套 normalize 丢弃
    core.value = CORE_COLUMNS.slice(1)
    await nextTick()
    expect(controller.state.value.widths).toEqual({})
    expect(controller.state.value.order).toEqual(kept.map(column => column.key))
    expect(controller.hasWidthOverrides.value).toBe(false)
  })

  it('核心列与可调列同 key 时以可调列为准：不重复、按可调列显隐与 order，自适应仍用可调列元数据', () => {
    // 核心列标签 8 字符 = 80 + 24 = 104，可调列「日期」2 字符 = 20 + 24 → 64；
    // 若误用核心列元数据会得到 104，可区分
    const sharedCore: readonly TestColumn[] = [{ key: 'date', label: '日期核心日期核心', kind: 'date' }]
    const { controller } = setupCore({ fixedCoreColumns: sharedCore, rows: [] })
    expect(controller.state.value.order).toEqual(COLUMNS.map(column => column.key))
    expect(controller.state.value.visible).toEqual(COLUMNS.map(column => column.key))
    expect(controller.cellStyle('date')).toEqual({ width: '64px', order: 1 })
    expect(controller.isColumnVisible('date')).toBe(true)
    controller.setColumnVisible('date', false)
    expect(controller.isColumnVisible('date')).toBe(false)
    expect(controller.cellStyle('date')).toEqual({ display: 'none' })
    expect(controller.columnWidthOf(COLUMNS[0]!)).toBe(64)
  })

  it('setTableColumnWidth 第 4 参 fixedCoreKeys：可写核心 key（clamp 64–1200）；未传时核心 / 未知 key 仍 no-op', () => {
    const base = defaultTableColumnState(COLUMNS)
    const coreKeys = CORE_COLUMNS.map(column => column.key)
    expect(setTableColumnWidth(base, 'contract', 300, coreKeys)).toEqual({
      ...base,
      widths: { contract: 300 },
    })
    expect(setTableColumnWidth(base, 'contract', 5000, coreKeys).widths)
      .toEqual({ contract: COLUMN_MAX_WIDTH })
    expect(setTableColumnWidth(base, 'contract', 10, coreKeys).widths)
      .toEqual({ contract: COLUMN_MIN_WIDTH })
    expect(setTableColumnWidth(base, 'contract', 300)).toBe(base)
    expect(setTableColumnWidth(base, 'contract', 300, ['positionDelta'])).toBe(base)
    expect(setTableColumnWidth(base, 'date', 200).widths).toEqual({ date: 200 })
    expect(setTableColumnWidth(base, 'ghost', 300, coreKeys)).toBe(base)
  })
})
