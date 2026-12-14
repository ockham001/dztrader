import { describe, it, expect, vi, afterEach } from 'vitest'
import { nextTick, ref } from 'vue'
import {
  COLUMN_MAX_WIDTH,
  COLUMN_MIN_WIDTH,
  COLUMN_WIDTH_STEP,
  COLUMN_WIDTHS_STORAGE_KEY,
} from '../dataBrowserColumnWidths'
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
  TableColumnState,
  TableColumnStateStorage,
} from '../useTableColumnState'

// 列状态对象（#854）：顺序 / 显隐 / 宽度 / 版本号收敛成**一个可序列化对象**，
// 一次读写、一处版本号。判定重点：
// ① 未知列被忽略、新增列回落默认顺序与可见性（升级不会把状态套到错误的列上）；
// ② 状态变换是纯函数（表驱动覆盖边界），持久化走**注入的假 storage**；
// ③ 列宽从既有「列宽覆盖」并入同一对象，并且旧键的一次性迁移不丢用户已拖好的宽度；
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
  readLegacyWidths?: (pageId: string) => Record<string, number> | null
} = {}) {
  const storage = options.storage ?? new MemoryStorage()
  const adapter = createTableColumnStateAdapter({
    storage,
    readLegacyWidths: options.readLegacyWidths,
  })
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

  it('未覆盖的列返回类型基线自适应宽度；覆盖后返回覆盖值', () => {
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

// ===== 持久化适配器：一次读写、多页面合并、坏数据容错、旧键迁移 =====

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

  it('旧列宽键一次性迁移：新键缺失时用旧键的页面宽度播种（丢失旧的 = 用户已拖好的宽度被静默丢弃）', () => {
    const storage = new MemoryStorage()
    storage.seed(COLUMN_WIDTHS_STORAGE_KEY, JSON.stringify({
      [PAGE]: { date: 200 },
      'instruments': { id: 150 },
    }))
    const adapter = createTableColumnStateAdapter({
      storage,
      readLegacyWidths: pageId => {
        const parsed = JSON.parse(storage.raw(COLUMN_WIDTHS_STORAGE_KEY) ?? '{}') as Record<string, Record<string, number>>
        return parsed[pageId] ?? null
      },
    })

    const raw = adapter.read(PAGE) as TableColumnState
    expect(raw.widths).toEqual({ date: 200 })
    expect(raw.version).toBe(TABLE_COLUMN_STATE_VERSION)
    // 迁移结果经规范化后即完整的默认状态 + 旧宽度（未知列仍会被忽略）
    expect(normalizeTableColumnState(raw, COLUMNS)).toEqual(storedState({ widths: { date: 200 } }))
  })

  it('新键已有状态时不再读取旧键（迁移只做一次）', () => {
    const storage = new MemoryStorage()
    storage.seed(COLUMN_WIDTHS_STORAGE_KEY, JSON.stringify({ [PAGE]: { date: 200 } }))
    const adapter = createTableColumnStateAdapter({ storage })
    adapter.write(PAGE, storedState({ widths: { date: 260 } }))

    const legacyReader = vi.fn(() => ({ date: 200 }))
    const migrating = createTableColumnStateAdapter({ storage, readLegacyWidths: legacyReader })
    expect(migrating.read(PAGE)).toEqual(storedState({ widths: { date: 260 } }))
    expect(legacyReader).not.toHaveBeenCalled()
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
