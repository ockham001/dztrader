import { describe, it, expect, vi } from 'vitest'
import { nextTick, ref } from 'vue'
import {
  COLUMN_WIDTHS_STORAGE_KEY,
  DATA_BROWSER_PAGE_ID_PREFIX,
  DATA_BROWSER_PK_BADGE_WIDTH,
  dataBrowserColumnWidthMetadata,
  dataBrowserPageId,
  useDataBrowserColumnWidths,
} from '../dataBrowserColumnWidths'
import type { DataBrowserWidthColumn } from '../dataBrowserColumnWidths'
import {
  TABLE_COLUMN_STATE_STORAGE_KEY,
  createTableColumnStateAdapter,
} from '../useTableColumnState'
import type { TableColumnStateStorage } from '../useTableColumnState'
import {
  createUserScopedTableColumnStateAdapter,
  tableColumnStateStorageKey,
} from '../tableColumnStateSync'
import { userPreferencesApi } from '@/api/preferences'

vi.mock('@/api/preferences', () => ({
  userPreferencesApi: { get: vi.fn(), put: vi.fn() },
}))

// 数据浏览器列宽（#1178）：旧全局键 `dztrader:data-browser:column-widths:v1` 退役，
// 列宽迁入共享引擎（`useColumnWidths` / `columnWidthEngine`），持久化并入
// `useTableColumnState` 的**标准页条对象**（`dztrader:table-column-state:v1:<user_id>`，
// 页面标识 `data-browser:<表名>`），读时经 `normalizeTableColumnState` 规范化。
//
// 断言口径：期望宽度用真实公式的手算字面量（jsdom 估算 8px/ASCII、13px/非 ASCII，
// 内容宽 = max(表头 + extraHeaderWidth, 已加载行最宽值, 显式 minWidth) + 24px 内边距，
// 夹 64–640；列类型不参与宽度）或注入独立 oracle，不照抄实现。

const STATE_KEY = 'dztrader:table-column-state:v1'
const LEGACY_WIDTH_KEY = 'dztrader:data-browser:column-widths:v1'
const PAGE = 'data-browser:instruments'

type Row = Record<string, string>

/** 内存版 localStorage（不挂 jsdom 全局实现，测试之间天然隔离） */
class MemoryStorage implements TableColumnStateStorage {
  private readonly data = new Map<string, string>()

  getItem(key: string): string | null {
    return this.data.get(key) ?? null
  }

  setItem(key: string, value: string): void {
    this.data.set(key, value)
  }

  removeItem(key: string): void {
    this.data.delete(key)
  }

  /** 测试断言用：当前原始字符串（无记录 = undefined） */
  raw(key: string): string | undefined {
    return this.data.get(key)
  }

  keys(): string[] {
    return [...this.data.keys()]
  }

  seed(key: string, value: string): void {
    this.data.set(key, value)
  }
}

function col(
  name: string,
  type: DataBrowserWidthColumn['type'] = 'text',
  primaryKey = false,
): DataBrowserWidthColumn {
  return { name, type, primary_key: primaryKey }
}

/** 列状态页条的标准默认结构（独立 oracle：声明顺序 + 全可见 + 无覆盖） */
function columnState(
  keys: readonly string[],
  widths: Record<string, number> = {},
): { version: number; order: string[]; visible: string[]; widths: Record<string, number> } {
  return { version: 1, order: [...keys], visible: [...keys], widths }
}

const INSTRUMENT_COLUMNS: readonly DataBrowserWidthColumn[] = [
  col('instrument_id', 'text', true),
  col('contract_size', 'real'),
]
const INSTRUMENT_ROWS: readonly Row[] = [{ instrument_id: 'row-0', contract_size: '1' }]

const SESSION_COLUMNS: readonly DataBrowserWidthColumn[] = [
  col('key', 'text', true),
  col('label', 'text'),
]
const SESSION_ROWS: readonly Row[] = [{ key: 'row-0', label: '第 0 行' }]

function cellTextOf(row: Row, column: DataBrowserWidthColumn): string {
  return row[column.name] ?? ''
}

/** 给数据浏览器列宽组合式函数造一个直接内存适配器（键 = 无用户后缀的 TABLE_COLUMN_STATE_STORAGE_KEY） */
function instrumentSetup(storage = new MemoryStorage()) {
  const widths = useDataBrowserColumnWidths({
    tableName: 'instruments',
    columns: INSTRUMENT_COLUMNS,
    loadedRows: INSTRUMENT_ROWS,
    cellText: cellTextOf,
    adapter: createTableColumnStateAdapter({ storage }),
  })
  return {
    storage,
    widths,
    instrumentId: INSTRUMENT_COLUMNS[0]!,
    contractSize: INSTRUMENT_COLUMNS[1]!,
  }
}

// ===== 导出常量 / 页面标识 / 列元数据 =====

describe('导出的常量与页面标识（#1178）', () => {
  it('旧全局键保留为已退役常量；页面前缀与主键徽标宽度符合契约', () => {
    expect(COLUMN_WIDTHS_STORAGE_KEY).toBe('dztrader:data-browser:column-widths:v1')
    expect(DATA_BROWSER_PAGE_ID_PREFIX).toBe('data-browser:')
    expect(DATA_BROWSER_PK_BADGE_WIDTH).toBe(28)
    // 新存储键仍由 useTableColumnState 持有（不是本模块的第二份定义）
    expect(TABLE_COLUMN_STATE_STORAGE_KEY).toBe('dztrader:table-column-state:v1')
    expect(tableColumnStateStorageKey(1)).toBe(`${TABLE_COLUMN_STATE_STORAGE_KEY}:1`)
  })

  it('dataBrowserPageId → data-browser:<表名>', () => {
    expect(dataBrowserPageId('instruments')).toBe('data-browser:instruments')
    expect(dataBrowserPageId('trading_sessions')).toBe('data-browser:trading_sessions')
  })
})

describe('dataBrowserColumnWidthMetadata 列元数据（#1178）', () => {
  it('key/label 取列名、kind 取列类型、过滤行控件最小宽 96、主键徽标额外 +28', () => {
    expect(dataBrowserColumnWidthMetadata({
      name: 'instrument_id', type: 'text', primary_key: true,
    })).toEqual({
      key: 'instrument_id',
      label: 'instrument_id',
      kind: 'text',
      minWidth: 96,
      extraHeaderWidth: 28,
    })
    expect(dataBrowserColumnWidthMetadata({
      name: 'contract_size', type: 'real', primary_key: false,
    })).toEqual({
      key: 'contract_size',
      label: 'contract_size',
      kind: 'real',
      minWidth: 96,
      extraHeaderWidth: 0,
    })
    expect(dataBrowserColumnWidthMetadata({
      name: 'qty', type: 'integer', primary_key: false,
    }).kind).toBe('integer')
  })
})

// ===== 默认宽度：表头 + 已加载行最宽值 + 显式 minWidth，夹 64–640 =====

describe('useDataBrowserColumnWidths 默认自适应宽度（#1178）', () => {
  it('按表头 / 已加载行最宽值 / 显式 minWidth 测量（列类型不参与），超 640 封顶', () => {
    const probeColumns: DataBrowserWidthColumn[] = [
      col('txt_probe', 'text'),
      col('num_probe', 'real'),
      col('int_probe', 'integer'),
      col('header_long_col_name', 'real'),
      col('row_wide_col', 'real'),
      col('cjk_col_wide', 'real'),
      col('capped_col', 'text'),
      col('pk_flag_column_name', 'real', true),
      col('no_flag_column_name', 'real', false),
    ]
    const probeRow: Row = {
      txt_probe: '1',
      num_probe: '1',
      int_probe: '1',
      header_long_col_name: '1',
      // 26 个 ASCII = 208px（远宽于 12 字符表头 96px 与显式 minWidth 96px）
      row_wide_col: 'ABCDEFGHIJKLMNOPQRSTUVWXYZ',
      // 14 个全角字符（成交均价合计金额（含手续费））= 182px
      cjk_col_wide: '成交均价合计金额（含手续费）',
      // 100 个 ASCII = 800px → 824px 封顶 640px
      capped_col: 'x'.repeat(100),
      pk_flag_column_name: '1',
      no_flag_column_name: '1',
    }
    const storage = new MemoryStorage()
    const widths = useDataBrowserColumnWidths({
      tableName: 'width_probe',
      columns: probeColumns,
      loadedRows: [probeRow],
      cellText: cellTextOf,
      adapter: createTableColumnStateAdapter({ storage }),
    })

    // 列类型不参与：表头 9 字符 = 72px < 显式 minWidth 96 → 96 + 24
    expect(widths.columnWidthOf(probeColumns[0]!)).toBe(120) // 96 + 24
    expect(widths.columnWidthOf(probeColumns[1]!)).toBe(120) // 96 + 24
    expect(widths.columnWidthOf(probeColumns[2]!)).toBe(120) // 96 + 24
    // 表头 20 字符 = 160px > 显式 minWidth 96 → 160 + 24
    expect(widths.columnWidthOf(probeColumns[3]!)).toBe(184)
    // 已加载行最宽值 208px（ASCII 8px）压过表头与显式 minWidth → 208 + 24
    expect(widths.columnWidthOf(probeColumns[4]!)).toBe(232)
    // 非 ASCII 13px/字符：182px → 182 + 24
    expect(widths.columnWidthOf(probeColumns[5]!)).toBe(206)
    // 超 640 封顶（824 → 640）
    expect(widths.columnWidthOf(probeColumns[6]!)).toBe(640)
    // 主键徽标 +28：同长 19 字符表头 152px，主键 152 + 28 = 180 > 显式 minWidth 96 → 180 + 24 = 204；非主键 152 + 24 = 176
    expect(widths.columnWidthOf(probeColumns[7]!)).toBe(204)
    expect(widths.columnWidthOf(probeColumns[8]!)).toBe(176)
    expect(widths.columnWidthOf(probeColumns[7]!) - widths.columnWidthOf(probeColumns[8]!)).toBe(28)

    for (const column of probeColumns) {
      const width = widths.columnWidthOf(column)
      expect(width).toBeGreaterThanOrEqual(64)
      expect(width).toBeLessThanOrEqual(640)
    }
    expect(widths.columnWidthStyle(probeColumns[0]!)).toEqual({ width: '120px' })
    expect(widths.hasOverrides.value).toBe(false)
    expect(storage.raw(STATE_KEY)).toBeUndefined()
  })

  it('无 loadedRows / cellText 时只按表头 + 显式 minWidth（不测行内容，列类型不参与）', () => {
    const storage = new MemoryStorage()
    const widths = useDataBrowserColumnWidths({
      tableName: 'width_probe',
      columns: INSTRUMENT_COLUMNS,
      adapter: createTableColumnStateAdapter({ storage }),
    })
    // instrument_id：表头 13 字符 104 + 主键徽标 28 = 132 > 显式 minWidth 96 → 132 + 24 = 156
    expect(widths.columnWidthOf(INSTRUMENT_COLUMNS[0]!)).toBe(156)
    // contract_size：表头 104 > 显式 minWidth 96 → 104 + 24 = 128
    expect(widths.columnWidthOf(INSTRUMENT_COLUMNS[1]!)).toBe(128)
  })

  it('measureText / headerFont / cellFont 注入：表头与单元格分别用各自字体测宽', () => {
    const probe = col('h', 'time')
    const measureText = vi.fn((text: string, font: string) => {
      if (font === '400 12px Probe') return text.length * 10
      if (font === '500 14px HeaderProbe') return text.length * 20
      return text.length * 5
    })
    const storage = new MemoryStorage()
    const widths = useDataBrowserColumnWidths({
      tableName: 'font_probe',
      columns: [probe],
      loadedRows: [{ h: 'abcdefghij' }],
      cellText: cellTextOf,
      measureText,
      headerFont: '500 14px HeaderProbe',
      cellFont: '400 12px Probe',
      adapter: createTableColumnStateAdapter({ storage }),
    })
    // 表头 'h' = 20px；单元格 10 字符 × 10px = 100px > 显式 minWidth 96（列类型不参与）→ 100 + 24
    expect(widths.columnWidthOf(probe)).toBe(124)
    expect(measureText).toHaveBeenCalledWith('h', '500 14px HeaderProbe')
    expect(measureText).toHaveBeenCalledWith('abcdefghij', '400 12px Probe')
  })

  it('覆盖优先且不随新数据变化；非覆盖列的自适应随 loadedRows 重算', async () => {
    const columns = [col('a', 'text'), col('b', 'real')]
    const rows = ref<Row[]>([{ a: 'short', b: '1' }])
    const storage = new MemoryStorage()
    const widths = useDataBrowserColumnWidths({
      tableName: 'reactive',
      columns,
      loadedRows: rows,
      cellText: cellTextOf,
      adapter: createTableColumnStateAdapter({ storage }),
    })
    expect(widths.columnWidthOf(columns[0]!)).toBe(120) // 显式 minWidth 96 + 24
    expect(widths.columnWidthOf(columns[1]!)).toBe(120) // 显式 minWidth 96 + 24

    widths.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowRight' }), columns[0]!)
    expect(widths.columnWidthOf(columns[0]!)).toBe(136)

    rows.value = [{ a: 'x'.repeat(100), b: 'y'.repeat(50) }]
    await nextTick()
    // 覆盖不受新数据影响（若是自适应会被 100 字符撑到 640）
    expect(widths.columnWidthOf(columns[0]!)).toBe(136)
    // 未覆盖列按新行最宽值重算：50 个 ASCII = 400px → 400 + 24
    expect(widths.columnWidthOf(columns[1]!)).toBe(424)
    expect(widths.hasOverrides.value).toBe(true)
  })
})

// ===== cellTitle：与测宽同字体，仅截断时返回全文 =====

describe('useDataBrowserColumnWidths cellTitle 截断判定（#1178）', () => {
  it('按当前生效宽度与 cellFont 判定：截断返回全文、未截断 / 空文本返回 undefined', () => {
    const t = col('t', 'real')
    const page = 'data-browser:title_probe'
    const measureText = vi.fn((text: string, font: string) => (
      text.length * (font === '400 12px Probe' ? 10 : 5)
    ))
    const storage = new MemoryStorage()
    storage.seed(STATE_KEY, JSON.stringify({
      [page]: columnState(['t'], { t: 64 }),
    }))
    const widths = useDataBrowserColumnWidths({
      tableName: 'title_probe',
      columns: [t],
      loadedRows: [{ t: 'abcde' }],
      cellText: cellTextOf,
      measureText,
      cellFont: '400 12px Probe',
      adapter: createTableColumnStateAdapter({ storage }),
    })
    expect(widths.columnWidthOf(t)).toBe(64)
    // 数据浏览器单元格无水平内边距（horizontalPadding = 0）：可用内容宽 = 64px
    // 6 字符 = 60 ≤ 64 不截断；7 字符 = 70 > 64 截断
    expect(widths.cellTitle('abcdef', t)).toBeUndefined()
    expect(widths.cellTitle('abcdefg', t)).toBe('abcdefg')
    expect(widths.cellTitle('', t)).toBeUndefined()
    expect(measureText).toHaveBeenCalledWith('abcdefg', '400 12px Probe')

    // 清掉覆盖后按自适应宽度（显式 minWidth 96 + 24 = 120）：7 字符 70px 不再截断
    widths.resetColumnWidth(t)
    expect(widths.columnWidthOf(t)).toBe(120)
    expect(widths.cellTitle('abcdefg', t)).toBeUndefined()
  })
})

// ===== 拖拽 / 键盘 / 重置 / 持久化 =====

describe('useDataBrowserColumnWidths 拖拽 / 键盘 / 重置 / 持久化（#1178）', () => {
  it('拖拽：拖动中只改内存不落盘，松手写新键标准页条结构；鼠标抬起后解除监听', () => {
    const { storage, widths, instrumentId } = instrumentSetup()
    expect(widths.columnWidthOf(instrumentId)).toBe(156)
    expect(widths.hasOverrides.value).toBe(false)

    widths.startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), instrumentId)
    expect(widths.isResizing.value).toBe(true)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 140 }))
    // 拖动中（未松手）宽度已变，但不写存储
    expect(widths.columnWidthOf(instrumentId)).toBe(196)
    expect(storage.raw(STATE_KEY)).toBeUndefined()
    expect(storage.raw(LEGACY_WIDTH_KEY)).toBeUndefined()

    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(widths.isResizing.value).toBe(false)
    expect(widths.hasOverrides.value).toBe(true)
    expect(storage.keys()).toEqual([STATE_KEY])
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')).toEqual({
      [PAGE]: columnState(['instrument_id', 'contract_size'], { instrument_id: 196 }),
    })

    // 鼠标抬起后解除监听：后续 mousemove 不再改宽度
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 400 }))
    expect(widths.columnWidthOf(instrumentId)).toBe(196)
  })

  it('拖拽宽度夹在 64–1200；非左键按下不进入拖拽', () => {
    const { storage, widths, instrumentId } = instrumentSetup()

    widths.startResize(new MouseEvent('mousedown', { clientX: 100, button: 2 }), instrumentId)
    expect(widths.isResizing.value).toBe(false)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 500 }))
    expect(widths.columnWidthOf(instrumentId)).toBe(156)

    widths.startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), instrumentId)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: -10_000 }))
    expect(widths.columnWidthOf(instrumentId)).toBe(64)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 10_000 }))
    expect(widths.columnWidthOf(instrumentId)).toBe(1200)
    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')[PAGE].widths).toEqual({ instrument_id: 1200 })
  })

  it('纯点击（没有移动）不落盘', () => {
    const { storage, widths, instrumentId } = instrumentSetup()
    widths.startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), instrumentId)
    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(widths.columnWidthOf(instrumentId)).toBe(156)
    expect(widths.hasOverrides.value).toBe(false)
    expect(storage.raw(STATE_KEY)).toBeUndefined()
  })

  it('键盘 ArrowRight / ArrowLeft ±16px 并立即持久化；其它键不消费', () => {
    const { storage, widths, instrumentId } = instrumentSetup()
    const right = new KeyboardEvent('keydown', { key: 'ArrowRight', cancelable: true })
    expect(widths.nudgeWidth(right, instrumentId)).toBe(true)
    expect(right.defaultPrevented).toBe(true)
    expect(widths.columnWidthOf(instrumentId)).toBe(172)
    expect(widths.hasOverrides.value).toBe(true)
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')[PAGE].widths).toEqual({ instrument_id: 172 })

    expect(widths.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowLeft' }), instrumentId)).toBe(true)
    expect(widths.columnWidthOf(instrumentId)).toBe(156)
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')[PAGE].widths).toEqual({ instrument_id: 156 })

    expect(widths.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowUp' }), instrumentId)).toBe(false)
    expect(widths.columnWidthOf(instrumentId)).toBe(156)
  })

  it('键盘微调夹在 64–1200', () => {
    const { storage, widths, instrumentId } = instrumentSetup()
    for (let i = 0; i < 20; i += 1) {
      widths.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowLeft' }), instrumentId)
    }
    expect(widths.columnWidthOf(instrumentId)).toBe(64)
    for (let i = 0; i < 100; i += 1) {
      widths.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowRight' }), instrumentId)
    }
    expect(widths.columnWidthOf(instrumentId)).toBe(1200)
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')[PAGE].widths).toEqual({ instrument_id: 1200 })
  })

  it('单列重置只清该列覆盖、回到自适应并立即持久化；无覆盖时单列 / 全部重置都是 no-op', () => {
    const { storage, widths, instrumentId, contractSize } = instrumentSetup()
    widths.startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), instrumentId)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    widths.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowRight' }), contractSize)
    expect(widths.columnWidthOf(instrumentId)).toBe(216)
    expect(widths.columnWidthOf(contractSize)).toBe(144)

    widths.resetColumnWidth(instrumentId)
    expect(widths.columnWidthOf(instrumentId)).toBe(156)
    expect(widths.columnWidthOf(contractSize)).toBe(144)
    expect(widths.hasOverrides.value).toBe(true)
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')[PAGE].widths).toEqual({ contract_size: 144 })

    widths.resetColumnWidth(contractSize)
    expect(widths.columnWidthOf(contractSize)).toBe(128)
    expect(widths.hasOverrides.value).toBe(false)
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')[PAGE].widths).toEqual({})

    const fresh = instrumentSetup()
    fresh.widths.resetColumnWidth(fresh.instrumentId)
    fresh.widths.resetColumnWidths()
    expect(fresh.storage.raw(STATE_KEY)).toBeUndefined()
    expect(fresh.widths.hasOverrides.value).toBe(false)
  })

  it('resetColumnWidths 清空全部覆盖并立即持久化', () => {
    const { storage, widths, instrumentId, contractSize } = instrumentSetup()
    widths.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowRight' }), instrumentId)
    widths.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowRight' }), contractSize)
    expect(widths.hasOverrides.value).toBe(true)

    widths.resetColumnWidths()
    expect(widths.columnWidthOf(instrumentId)).toBe(156)
    expect(widths.columnWidthOf(contractSize)).toBe(128)
    expect(widths.hasOverrides.value).toBe(false)
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')[PAGE].widths).toEqual({})
  })

  it('刷新 / 重挂载（同 storage 新实例）读回上一会话的覆盖', () => {
    const storage = new MemoryStorage()
    const first = instrumentSetup(storage)
    first.widths.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowRight' }), first.contractSize)
    expect(first.widths.columnWidthOf(first.contractSize)).toBe(144)

    const refreshed = instrumentSetup(storage)
    expect(refreshed.widths.columnWidthOf(refreshed.contractSize)).toBe(144)
    expect(refreshed.widths.hasOverrides.value).toBe(true)
  })

  it('dispose 结束半途拖拽并解除全局监听（不落盘）', () => {
    const { storage, widths, instrumentId } = instrumentSetup()
    widths.startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), instrumentId)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 140 }))
    expect(widths.columnWidthOf(instrumentId)).toBe(196)

    widths.dispose()
    expect(widths.isResizing.value).toBe(false)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 400 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(widths.columnWidthOf(instrumentId)).toBe(196)
    expect(storage.raw(STATE_KEY)).toBeUndefined()
  })
})

// ===== 持久化结构 / 归一化 / 旧键退役 / 用户命名空间 =====

describe('useDataBrowserColumnWidths 持久化归一化与旧键退役（#1178）', () => {
  it('未知列忽略、新增列回落自适应；写回时归一化为当前列集合', () => {
    const storage = new MemoryStorage()
    storage.seed(STATE_KEY, JSON.stringify({
      [PAGE]: {
        version: 1,
        order: ['gone_column', 'instrument_id'],
        visible: ['gone_column', 'instrument_id'],
        widths: { gone_column: 300, instrument_id: 250 },
      },
    }))
    const { widths, instrumentId, contractSize } = instrumentSetup(storage)

    expect(widths.columnWidthOf(instrumentId)).toBe(250)
    // contract_size 是新列（持久化里没有）→ 回落默认自适应 128；已消失列不生效
    expect(widths.columnWidthOf(contractSize)).toBe(128)
    expect(widths.hasOverrides.value).toBe(true)

    widths.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowRight' }), instrumentId)
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')).toEqual({
      [PAGE]: columnState(['instrument_id', 'contract_size'], { instrument_id: 266 }),
    })
  })

  it('版本不符回落默认（不猜测迁移）；非法宽度丢弃、越界宽度读时收窄', () => {
    const staleStorage = new MemoryStorage()
    staleStorage.seed(STATE_KEY, JSON.stringify({
      [PAGE]: {
        version: 0,
        order: ['instrument_id', 'contract_size'],
        visible: ['instrument_id', 'contract_size'],
        widths: { instrument_id: 300 },
      },
    }))
    const stale = instrumentSetup(staleStorage)
    expect(stale.widths.columnWidthOf(stale.instrumentId)).toBe(156)
    expect(stale.widths.hasOverrides.value).toBe(false)

    const badStorage = new MemoryStorage()
    badStorage.seed(STATE_KEY, JSON.stringify({
      [PAGE]: {
        version: 1,
        order: ['instrument_id', 'contract_size'],
        visible: ['instrument_id', 'contract_size'],
        widths: { instrument_id: 9999, contract_size: 'wide' },
      },
    }))
    const bad = instrumentSetup(badStorage)
    expect(bad.widths.columnWidthOf(bad.instrumentId)).toBe(1200)
    // 非数字宽度被丢弃 → 回到自适应
    expect(bad.widths.columnWidthOf(bad.contractSize)).toBe(128)
  })

  it('旧全局键预置不读入、不迁移旧值、不写旧键；只写新键', () => {
    const storage = new MemoryStorage()
    const legacyRaw = JSON.stringify({ instruments: { instrument_id: 300 } })
    storage.seed(LEGACY_WIDTH_KEY, legacyRaw)
    const { widths, instrumentId } = instrumentSetup(storage)

    expect(widths.columnWidthOf(instrumentId)).toBe(156) // 不是旧键的 300
    expect(widths.hasOverrides.value).toBe(false)

    widths.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowRight' }), instrumentId)
    expect(widths.columnWidthOf(instrumentId)).toBe(172)
    expect(storage.raw(LEGACY_WIDTH_KEY)).toBe(legacyRaw)
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')).toEqual({
      [PAGE]: columnState(['instrument_id', 'contract_size'], { instrument_id: 172 }),
    })
    expect(storage.keys().sort()).toEqual([LEGACY_WIDTH_KEY, STATE_KEY].sort())
  })

  it('按用户命名空间落盘：id=1 写 :1、id=2 不串列宽', () => {
    const storage = new MemoryStorage()
    const userId = ref<number>(1)
    const adapter = () => createUserScopedTableColumnStateAdapter({
      storage,
      getUserId: () => userId.value,
    })
    const first = useDataBrowserColumnWidths({
      tableName: 'instruments',
      columns: INSTRUMENT_COLUMNS,
      loadedRows: INSTRUMENT_ROWS,
      cellText: cellTextOf,
      adapter: adapter(),
    })
    first.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowRight' }), INSTRUMENT_COLUMNS[0]!)
    expect(first.columnWidthOf(INSTRUMENT_COLUMNS[0]!)).toBe(172)
    expect(JSON.parse(storage.raw(`${STATE_KEY}:1`) ?? '{}')[PAGE].widths)
      .toEqual({ instrument_id: 172 })
    expect(storage.raw(`${STATE_KEY}:2`)).toBeUndefined()
    expect(storage.raw(STATE_KEY)).toBeUndefined()
    expect(storage.raw(LEGACY_WIDTH_KEY)).toBeUndefined()

    userId.value = 2
    const second = useDataBrowserColumnWidths({
      tableName: 'instruments',
      columns: INSTRUMENT_COLUMNS,
      loadedRows: INSTRUMENT_ROWS,
      cellText: cellTextOf,
      adapter: adapter(),
    })
    expect(second.columnWidthOf(INSTRUMENT_COLUMNS[0]!)).toBe(156)
    expect(second.hasOverrides.value).toBe(false)
    second.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowRight' }), INSTRUMENT_COLUMNS[1]!)
    expect(second.columnWidthOf(INSTRUMENT_COLUMNS[1]!)).toBe(144)
    expect(JSON.parse(storage.raw(`${STATE_KEY}:2`) ?? '{}')[PAGE].widths)
      .toEqual({ contract_size: 144 })
    // 用户 1 的列宽不被用户 2 覆盖
    expect(JSON.parse(storage.raw(`${STATE_KEY}:1`) ?? '{}')[PAGE].widths)
      .toEqual({ instrument_id: 172 })
  })
})

// ===== 切表 / 响应式列集合 / 空表名 / 生命周期 =====

describe('useDataBrowserColumnWidths 切表与生命周期（#1178）', () => {
  it('切表重载当前页条：各表独立、hasOverrides 随当前页变化', async () => {
    const storage = new MemoryStorage()
    const tableName = ref('instruments')
    const columns = ref<readonly DataBrowserWidthColumn[]>(INSTRUMENT_COLUMNS)
    const rows = ref<readonly Row[]>(INSTRUMENT_ROWS)
    const widths = useDataBrowserColumnWidths({
      tableName,
      columns,
      loadedRows: rows,
      cellText: cellTextOf,
      adapter: createTableColumnStateAdapter({ storage }),
    })
    widths.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowRight' }), INSTRUMENT_COLUMNS[0]!)
    expect(widths.columnWidthOf(INSTRUMENT_COLUMNS[0]!)).toBe(172)
    expect(widths.hasOverrides.value).toBe(true)

    tableName.value = 'trading_sessions'
    columns.value = SESSION_COLUMNS
    rows.value = SESSION_ROWS
    await nextTick()
    // sessions 用它自己的默认宽度，不读 instruments 的覆盖
    expect(widths.columnWidthOf(SESSION_COLUMNS[0]!)).toBe(120)
    expect(widths.columnWidthOf(SESSION_COLUMNS[1]!)).toBe(120)
    expect(widths.hasOverrides.value).toBe(false)
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')).toEqual({
      [PAGE]: columnState(['instrument_id', 'contract_size'], { instrument_id: 172 }),
    })

    tableName.value = 'instruments'
    columns.value = INSTRUMENT_COLUMNS
    rows.value = INSTRUMENT_ROWS
    await nextTick()
    expect(widths.columnWidthOf(INSTRUMENT_COLUMNS[0]!)).toBe(172)
    expect(widths.hasOverrides.value).toBe(true)
  })

  it('columns 变化（新增 / 删除列）按当前页归一化重载', async () => {
    const storage = new MemoryStorage()
    const columns = ref<readonly DataBrowserWidthColumn[]>(INSTRUMENT_COLUMNS)
    const widths = useDataBrowserColumnWidths({
      tableName: 'instruments',
      columns,
      loadedRows: INSTRUMENT_ROWS,
      cellText: cellTextOf,
      adapter: createTableColumnStateAdapter({ storage }),
    })
    widths.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowRight' }), INSTRUMENT_COLUMNS[0]!)
    expect(widths.columnWidthOf(INSTRUMENT_COLUMNS[0]!)).toBe(172)

    const extraColumn = col('extra_col', 'real')
    columns.value = [...INSTRUMENT_COLUMNS, extraColumn]
    await nextTick()
    expect(widths.columnWidthOf(INSTRUMENT_COLUMNS[0]!)).toBe(172)
    // 新增列不在持久化里 → 回落自适应（显式 minWidth 96 + 24）
    expect(widths.columnWidthOf(extraColumn)).toBe(120)

    columns.value = [INSTRUMENT_COLUMNS[0]!]
    await nextTick()
    expect(widths.columnWidthOf(INSTRUMENT_COLUMNS[0]!)).toBe(172)
    // 写回按当前列集合归一化：contract_size 已从 order / visible / widths 丢弃
    widths.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowRight' }), INSTRUMENT_COLUMNS[0]!)
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')).toEqual({
      [PAGE]: columnState(['instrument_id'], { instrument_id: 188 }),
    })
  })

  it('tableName 为空串：不读也不写持久化；选定表后读对应页条', async () => {
    const storage = new MemoryStorage()
    storage.seed(STATE_KEY, JSON.stringify({
      'data-browser:': columnState(['instrument_id', 'contract_size'], { instrument_id: 300 }),
      [PAGE]: columnState(['instrument_id', 'contract_size'], { instrument_id: 250 }),
    }))
    const tableName = ref('')
    const widths = useDataBrowserColumnWidths({
      tableName,
      columns: INSTRUMENT_COLUMNS,
      loadedRows: INSTRUMENT_ROWS,
      cellText: cellTextOf,
      adapter: createTableColumnStateAdapter({ storage }),
    })
    expect(widths.columnWidthOf(INSTRUMENT_COLUMNS[0]!)).toBe(156)
    expect(widths.hasOverrides.value).toBe(false)

    const before = storage.raw(STATE_KEY)
    widths.nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowRight' }), INSTRUMENT_COLUMNS[0]!)
    expect(storage.raw(STATE_KEY)).toBe(before)

    tableName.value = 'instruments'
    await nextTick()
    expect(widths.columnWidthOf(INSTRUMENT_COLUMNS[0]!)).toBe(250)
    expect(widths.hasOverrides.value).toBe(true)
  })

  it('切表先结束半途拖拽（dispose）：mousemove 不再生效、不落盘', async () => {
    const storage = new MemoryStorage()
    const tableName = ref('instruments')
    const columns = ref<readonly DataBrowserWidthColumn[]>(INSTRUMENT_COLUMNS)
    const rows = ref<readonly Row[]>(INSTRUMENT_ROWS)
    const widths = useDataBrowserColumnWidths({
      tableName,
      columns,
      loadedRows: rows,
      cellText: cellTextOf,
      adapter: createTableColumnStateAdapter({ storage }),
    })
    widths.startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), INSTRUMENT_COLUMNS[0]!)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 140 }))
    expect(widths.columnWidthOf(INSTRUMENT_COLUMNS[0]!)).toBe(196)
    expect(widths.isResizing.value).toBe(true)

    tableName.value = 'trading_sessions'
    columns.value = SESSION_COLUMNS
    rows.value = SESSION_ROWS
    await nextTick()
    expect(widths.isResizing.value).toBe(false)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 400 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(widths.columnWidthOf(SESSION_COLUMNS[0]!)).toBe(120)
    expect(storage.raw(STATE_KEY)).toBeUndefined()
  })
})

// ===== 仅本地、按用户命名空间的列状态适配器 =====

describe('createUserScopedTableColumnStateAdapter 用户命名空间（#1178）', () => {
  it('id=1 写 :1、id=2 写 :2 互不串读；未识别用户回退无后缀键', () => {
    const storage = new MemoryStorage()
    const asOne = createUserScopedTableColumnStateAdapter({ storage, getUserId: () => 1 })
    const asTwo = createUserScopedTableColumnStateAdapter({ storage, getUserId: () => 2 })

    asOne.write(PAGE, columnState(['instrument_id'], { instrument_id: 200 }))
    expect(JSON.parse(storage.raw(`${STATE_KEY}:1`) ?? '{}')).toEqual({
      [PAGE]: columnState(['instrument_id'], { instrument_id: 200 }),
    })
    expect(storage.raw(`${STATE_KEY}:2`)).toBeUndefined()
    expect(storage.raw(STATE_KEY)).toBeUndefined()

    asTwo.write(PAGE, columnState(['instrument_id'], { instrument_id: 300 }))
    expect(asOne.read(PAGE)).toEqual(columnState(['instrument_id'], { instrument_id: 200 }))
    expect(asTwo.read(PAGE)).toEqual(columnState(['instrument_id'], { instrument_id: 300 }))
    expect(JSON.parse(storage.raw(`${STATE_KEY}:2`) ?? '{}')).toEqual({
      [PAGE]: columnState(['instrument_id'], { instrument_id: 300 }),
    })

    for (const unknown of [null, undefined, ''] as const) {
      const asUnknown = createUserScopedTableColumnStateAdapter({
        storage,
        getUserId: () => unknown,
      })
      asUnknown.write('data-browser:sessions', columnState(['key'], { key: 180 }))
      expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')).toEqual({
        'data-browser:sessions': columnState(['key'], { key: 180 }),
      })
      expect(asUnknown.read('data-browser:sessions'))
        .toEqual(columnState(['key'], { key: 180 }))
    }
  })

  it('字符串用户 id 进键后缀（alice）', () => {
    const storage = new MemoryStorage()
    const adapter = createUserScopedTableColumnStateAdapter({
      storage,
      getUserId: () => 'alice',
    })
    adapter.write(PAGE, columnState(['instrument_id'], { instrument_id: 220 }))
    expect(JSON.parse(storage.raw(`${STATE_KEY}:alice`) ?? '{}')).toEqual({
      [PAGE]: columnState(['instrument_id'], { instrument_id: 220 }),
    })
    expect(adapter.read(PAGE)).toEqual(columnState(['instrument_id'], { instrument_id: 220 }))
    expect(tableColumnStateStorageKey('alice')).toBe(`${STATE_KEY}:alice`)
  })

  it('只做本地命名空间：不写旧全局键、不提供 watch、不触碰服务端偏好', () => {
    const storage = new MemoryStorage()
    const adapter = createUserScopedTableColumnStateAdapter({ storage, getUserId: () => 1 })
    const state = columnState(['instrument_id'], { instrument_id: 210 })

    adapter.write(PAGE, state)

    expect(storage.raw(LEGACY_WIDTH_KEY)).toBeUndefined()
    expect(storage.keys()).toEqual([`${STATE_KEY}:1`])
    expect(adapter.watch).toBeUndefined()
    expect(vi.mocked(userPreferencesApi.get)).not.toHaveBeenCalled()
    expect(vi.mocked(userPreferencesApi.put)).not.toHaveBeenCalled()
    expect(adapter.read(PAGE)).toEqual(state)
    expect(vi.mocked(userPreferencesApi.get)).not.toHaveBeenCalled()
    expect(vi.mocked(userPreferencesApi.put)).not.toHaveBeenCalled()
  })
})
