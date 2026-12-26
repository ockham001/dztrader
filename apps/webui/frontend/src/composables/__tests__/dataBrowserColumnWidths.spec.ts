import { describe, it, expect, vi } from 'vitest'
import { ref } from 'vue'
import {
  COLUMN_MAX_WIDTH,
  COLUMN_MIN_WIDTH,
  COLUMN_WIDTH_STEP,
  COLUMN_WIDTHS_STORAGE_KEY,
  autoColumnWidth,
  clampColumnWidth,
  loadColumnWidthOverrides,
  saveColumnWidthOverrides,
  useTableColumnWidths,
} from '../dataBrowserColumnWidths'
import type { ColumnWidthStorage, TableColumnWidthSpec } from '../dataBrowserColumnWidths'
import { ADAPTIVE_COLUMN_WIDTH_MAX } from '../columnWidthEngine'

// 列宽公共实现：默认自适应宽度 / 拖拽覆盖 / 「页面 + 列名」localStorage 持久化 / 重置。
//
// 本模块是**两个页面的同一份实现**（#734 数据查询页 → #793 交易数据页四个列表 tab）：
// 判定重点是 ①「页面 + 列名」两级键（换页/换表不串台、刷新后保持）、② 坏数据容错
// （localStorage 内容不可信：旧版本 / 手改 / 隐私模式，坏的宽度必须丢弃而不是照单全收）、
// ③ 默认宽度只由「列类型 + 表头文本」决定，**不测量行内容**。

/** 内存版 localStorage（不挂 jsdom 的全局实现，测试之间天然隔离） */
class MemoryStorage implements ColumnWidthStorage {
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
}

/** 数据查询页的列：列名即表头文本（DB 列名） */
function column(
  name: string,
  kind: TableColumnWidthSpec['kind'] = 'text',
  primaryKey = false,
): TableColumnWidthSpec {
  return { id: name, label: name, kind, primaryKey }
}

/** 交易数据页的列：`id` = 列 key（持久化身份），`label` = 中文表头 */
function tradingColumn(
  id: string,
  label: string,
  kind: TableColumnWidthSpec['kind'],
): TableColumnWidthSpec {
  return { id, label, kind }
}

/** 数据查询页的页面标识 = 当前表名 */
const DATA_PAGE = 'instruments'
/** 交易数据页委托 tab 的页面标识（页面 + tab 两级） */
const ORDERS_PAGE = 'trading-data:orders'

/** 造一个 widthOf 可用的列宽组合式函数实例（纯内存 storage，不依赖 jsdom 全局） */
function setup(pageId = DATA_PAGE, storage = new MemoryStorage()) {
  const page = ref(pageId)
  const widths = useTableColumnWidths({ pageId: page, storage })
  return { page, storage, ...widths }
}

describe('autoColumnWidth 默认自适应列宽', () => {
  it('按列类型给基线：text > real > integer（短列名不触发表头放大）', () => {
    const text = autoColumnWidth(column('a', 'text'))
    const real = autoColumnWidth(column('a', 'real'))
    const integer = autoColumnWidth(column('a', 'integer'))
    // 三种类型的基线宽度不同，且都落在合法区间内
    expect(text).toBeGreaterThan(real)
    expect(real).toBeGreaterThan(integer)
    for (const width of [text, real, integer]) {
      expect(width).toBeGreaterThanOrEqual(COLUMN_MIN_WIDTH)
      expect(width).toBeLessThanOrEqual(COLUMN_MAX_WIDTH)
    }
  })

  it('交易数据页的短值列类型（date / time / code）窄于自由文本列', () => {
    const text = autoColumnWidth(tradingColumn('strategy', '策略', 'text'))
    const code = autoColumnWidth(tradingColumn('account', '账户', 'code'))
    const date = autoColumnWidth(tradingColumn('date', '日期', 'date'))
    const time = autoColumnWidth(tradingColumn('time', '时间', 'time'))
    expect(text).toBeGreaterThan(code)
    expect(code).toBeGreaterThan(date)
    expect(date).toBeGreaterThan(time)
    // 日期列默认放得下 `2026-12-11`（10 个 ASCII 字符 + 单元格留白），时间列放得下 `09:00:00`
    expect(autoColumnWidth(tradingColumn('date', '日期', 'date'))).toBeGreaterThanOrEqual(100)
    expect(autoColumnWidth(tradingColumn('time', '时间', 'time'))).toBeGreaterThanOrEqual(80)
  })

  it('表头文本长度参与计算（长表头默认不截断）', () => {
    const short = autoColumnWidth(column('id'))
    const long = autoColumnWidth(column('trading_session_segments'))
    expect(long).toBeGreaterThan(short)
  })

  it('中文表头按全角字宽估算：长中文标签把窄类型列放大', () => {
    const shortLabel = autoColumnWidth(tradingColumn('k', '日期', 'date'))
    const longLabel = autoColumnWidth(tradingColumn('k', '成交均价（含手续费）', 'date'))
    expect(longLabel).toBeGreaterThan(shortLabel)
    // 同为 8 个字符：全角按 1.6 倍 ASCII 宽估算，中文表头宽于 ASCII 表头
    expect(autoColumnWidth(tradingColumn('k', '成交均价合计金额', 'integer')))
      .toBeGreaterThan(autoColumnWidth(tradingColumn('k', 'abcdefgh', 'integer')))
  })

  it('主键列额外留出「主键」徽标宽度（表头 + 徽标超过类型基线时放大）', () => {
    // #1175 起默认宽度委托共享引擎：max(表头 + 徽标, 类型基线) + 24——徽标只在「表头 + 28」
    // 超过类型基线时可见。取 code 列（基线 110）：表头 'instrument_id' 13 字符 = 104 < 110，
    // 加徽标 28 = 132 > 110。
    const plain = autoColumnWidth(column('instrument_id', 'code', false))
    const primary = autoColumnWidth(column('instrument_id', 'code', true))
    expect(plain).toBe(110 + 24)
    expect(primary).toBe(132 + 24)
    expect(primary).toBeGreaterThan(plain)
  })

  it('超长列名被 clamp 到上限（不会把某一列撑到遮屏）', () => {
    // #1175：默认宽度上限是自适应上限 640（不是覆盖上限 1200）；覆盖上限只约束拖拽 / 键盘覆盖
    expect(autoColumnWidth(column('x'.repeat(200), 'text'))).toBe(ADAPTIVE_COLUMN_WIDTH_MAX)
    expect(ADAPTIVE_COLUMN_WIDTH_MAX).toBe(640)
    expect(COLUMN_MAX_WIDTH).toBe(1200)
  })
})

describe('clampColumnWidth 宽度收窄', () => {
  it('非法值回落到下限；越界值收窄；小数取整', () => {
    expect(clampColumnWidth(Number.NaN)).toBe(COLUMN_MIN_WIDTH)
    expect(clampColumnWidth(Number.POSITIVE_INFINITY)).toBe(COLUMN_MIN_WIDTH)
    expect(clampColumnWidth(10)).toBe(COLUMN_MIN_WIDTH)
    expect(clampColumnWidth(10_000)).toBe(COLUMN_MAX_WIDTH)
    expect(clampColumnWidth(120.6)).toBe(121)
  })
})

describe('load / save 持久化', () => {
  it('保存后能原样读回（按页面 + 列名两级结构）', () => {
    const storage = new MemoryStorage()
    const overrides = { instruments: { instrument_id: 220 }, trading_sessions: { key: 140 } }
    saveColumnWidthOverrides(overrides, storage)
    expect(storage.raw(COLUMN_WIDTHS_STORAGE_KEY)).toBe(JSON.stringify(overrides))
    expect(loadColumnWidthOverrides(storage)).toEqual(overrides)
  })

  it('无记录 / 空串 / 坏 JSON / 非对象结构一律回落到「无覆盖」', () => {
    const storage = new MemoryStorage()
    expect(loadColumnWidthOverrides(storage)).toEqual({})

    storage.setItem(COLUMN_WIDTHS_STORAGE_KEY, '')
    expect(loadColumnWidthOverrides(storage)).toEqual({})

    storage.setItem(COLUMN_WIDTHS_STORAGE_KEY, '{not json')
    expect(loadColumnWidthOverrides(storage)).toEqual({})

    storage.setItem(COLUMN_WIDTHS_STORAGE_KEY, '[1,2,3]')
    expect(loadColumnWidthOverrides(storage)).toEqual({})

    storage.setItem(COLUMN_WIDTHS_STORAGE_KEY, 'null')
    expect(loadColumnWidthOverrides(storage)).toEqual({})
  })

  it('坏条目逐个丢弃：非对象表项 / 非数字宽度 / 越界宽度按合法区间收窄', () => {
    const storage = new MemoryStorage()
    storage.setItem(COLUMN_WIDTHS_STORAGE_KEY, JSON.stringify({
      instruments: { instrument_id: 220, bad: 'wide', tiny: 1, huge: 9999 },
      broken: 'not-an-object',
      empty: {},
    }))
    expect(loadColumnWidthOverrides(storage)).toEqual({
      instruments: {
        instrument_id: 220,
        tiny: COLUMN_MIN_WIDTH,
        huge: COLUMN_MAX_WIDTH,
      },
    })
  })

  it('storage 抛错（隐私模式 / 配额满）不影响调用方：读回无覆盖、写入静默失败', () => {
    const throwing: ColumnWidthStorage = {
      getItem: vi.fn(() => { throw new Error('denied') }),
      setItem: vi.fn(() => { throw new Error('quota') }),
      removeItem: vi.fn(() => { throw new Error('denied') }),
    }
    expect(loadColumnWidthOverrides(throwing)).toEqual({})
    expect(() => saveColumnWidthOverrides({ instruments: { a: 200 } }, throwing)).not.toThrow()
  })

  it('全空覆盖写回时删除存储键（不留空对象）', () => {
    const storage = new MemoryStorage()
    storage.setItem(COLUMN_WIDTHS_STORAGE_KEY, '{"instruments":{"a":200}}')
    saveColumnWidthOverrides({}, storage)
    expect(storage.raw(COLUMN_WIDTHS_STORAGE_KEY)).toBeUndefined()
  })

  it('storage 为 null（SSR）时读回落空、写入不抛', () => {
    expect(loadColumnWidthOverrides(null)).toEqual({})
    expect(() => saveColumnWidthOverrides({ instruments: { a: 200 } }, null)).not.toThrow()
  })
})

describe('useTableColumnWidths 拖拽 / 持久化 / 重置', () => {
  const INSTRUMENTS_COLUMNS = [column('instrument_id', 'text', true), column('contract_size', 'real')]

  it('默认宽度取自 autoColumnWidth；未拖拽时无覆盖、无持久化记录', () => {
    const { widthOf, hasOverrides, storage } = setup()
    expect(widthOf(INSTRUMENTS_COLUMNS[0])).toBe(autoColumnWidth(INSTRUMENTS_COLUMNS[0]))
    expect(hasOverrides.value).toBe(false)
    expect(storage.raw(COLUMN_WIDTHS_STORAGE_KEY)).toBeUndefined()
  })

  it('拖拽 +40px：拖动中实时生效，鼠标抬起后持久化到 localStorage', () => {
    const { widthOf, hasOverrides, storage, startResize } = setup()
    const columnUnderTest = INSTRUMENTS_COLUMNS[0]
    const startWidth = widthOf(columnUnderTest)

    startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), columnUnderTest)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 140 }))
    // 拖动中（未松手）宽度已经变化，但还没落 localStorage
    expect(widthOf(columnUnderTest)).toBe(startWidth + 40)
    expect(storage.raw(COLUMN_WIDTHS_STORAGE_KEY)).toBeUndefined()

    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(hasOverrides.value).toBe(true)
    expect(JSON.parse(storage.raw(COLUMN_WIDTHS_STORAGE_KEY) ?? '{}')).toEqual({
      instruments: { instrument_id: startWidth + 40 },
    })
  })

  it('拖拽宽度夹在 [MIN, MAX]：狂拉到两端不会越界', () => {
    const { widthOf, startResize } = setup()
    const columnUnderTest = INSTRUMENTS_COLUMNS[0]

    startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), columnUnderTest)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: -10_000 }))
    expect(widthOf(columnUnderTest)).toBe(COLUMN_MIN_WIDTH)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 10_000 }))
    expect(widthOf(columnUnderTest)).toBe(COLUMN_MAX_WIDTH)
    window.dispatchEvent(new MouseEvent('mouseup'))
  })

  it('鼠标抬起后解除监听：后续 mousemove 不再改宽度', () => {
    const { widthOf, startResize } = setup()
    const columnUnderTest = INSTRUMENTS_COLUMNS[0]
    startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), columnUnderTest)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 140 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    const committed = widthOf(columnUnderTest)

    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 400 }))
    expect(widthOf(columnUnderTest)).toBe(committed)
  })

  it('非左键按下不进入拖拽', () => {
    const { widthOf, isResizing, startResize } = setup()
    const columnUnderTest = INSTRUMENTS_COLUMNS[0]
    startResize(new MouseEvent('mousedown', { clientX: 100, button: 2 }), columnUnderTest)
    expect(isResizing.value).toBe(false)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 400 }))
    expect(widthOf(columnUnderTest)).toBe(autoColumnWidth(columnUnderTest))
  })

  it('键盘 ArrowRight / ArrowLeft 微调列宽并立即持久化（拖拽的等价入口）', () => {
    const { widthOf, hasOverrides, storage, nudgeWidth } = setup()
    const columnUnderTest = INSTRUMENTS_COLUMNS[1]
    const startWidth = widthOf(columnUnderTest)

    expect(nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowRight' }), columnUnderTest)).toBe(true)
    expect(widthOf(columnUnderTest)).toBe(startWidth + COLUMN_WIDTH_STEP)
    expect(hasOverrides.value).toBe(true)
    expect(storage.raw(COLUMN_WIDTHS_STORAGE_KEY)).toContain('contract_size')

    expect(nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowLeft' }), columnUnderTest)).toBe(true)
    expect(widthOf(columnUnderTest)).toBe(startWidth)

    // 其它键不消费（调用点可继续处理，不 preventDefault）
    expect(nudgeWidth(new KeyboardEvent('keydown', { key: 'ArrowUp' }), columnUnderTest)).toBe(false)
    expect(widthOf(columnUnderTest)).toBe(startWidth)
  })

  it('「页面 + 列名」隔离：换页面用各自的覆盖，互不串台', () => {
    const storage = new MemoryStorage()
    const sessionsColumns = [column('key'), column('label')]
    const instrumentsColumns = [column('instrument_id', 'text', true)]
    const { page, widthOf, startResize, resetColumnWidths } = setup(DATA_PAGE, storage)

    // 在 instruments 上加宽第一列
    startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), instrumentsColumns[0])
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 180 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    const instrumentsWidth = widthOf(instrumentsColumns[0])
    expect(instrumentsWidth).toBeGreaterThan(autoColumnWidth(instrumentsColumns[0]))

    // 换到 trading_sessions：列宽是它自己的默认值（不是 instruments 的覆盖）
    page.value = 'trading_sessions'
    expect(widthOf(sessionsColumns[0])).toBe(autoColumnWidth(sessionsColumns[0]))

    // 换回 instruments：覆盖还在
    page.value = DATA_PAGE
    expect(widthOf(instrumentsColumns[0])).toBe(instrumentsWidth)

    // 重置只清当前页面：切回 trading_sessions 时它本来就没有覆盖
    resetColumnWidths()
    expect(widthOf(instrumentsColumns[0])).toBe(autoColumnWidth(instrumentsColumns[0]))
    expect(JSON.parse(storage.raw(COLUMN_WIDTHS_STORAGE_KEY) ?? '{}')).toEqual({})
  })

  it('重置列宽：清掉当前页面覆盖、回到自适应并立即持久化；刷新后不恢复', () => {
    const storage = new MemoryStorage()
    const columns = INSTRUMENTS_COLUMNS
    const first = setup(DATA_PAGE, storage)
    first.startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), columns[0])
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(first.hasOverrides.value).toBe(true)

    first.resetColumnWidths()
    expect(first.widthOf(columns[0])).toBe(autoColumnWidth(columns[0]))
    expect(first.hasOverrides.value).toBe(false)
    expect(storage.raw(COLUMN_WIDTHS_STORAGE_KEY)).toBeUndefined()

    // 模拟刷新：新实例读同一份 storage → 仍是默认宽度
    const refreshed = setup(DATA_PAGE, storage)
    expect(refreshed.widthOf(columns[0])).toBe(autoColumnWidth(columns[0]))
  })

  it('刷新后保持：新实例从 localStorage 读回上一会话的拖拽结果', () => {
    const storage = new MemoryStorage()
    const columns = INSTRUMENTS_COLUMNS
    const first = setup(DATA_PAGE, storage)
    first.startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), columns[1])
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    window.dispatchEvent(new MouseEvent('mouseup'))

    // 模拟刷新页面：同页面同列的新实例读到持久化宽度
    const refreshed = setup(DATA_PAGE, storage)
    expect(refreshed.widthOf(columns[1])).toBe(autoColumnWidth(columns[1]) + 60)
  })

  it('dispose 解除全局监听：组件卸载后 mousemove 不再改宽度', () => {
    const { widthOf, startResize, dispose } = setup()
    const columnUnderTest = INSTRUMENTS_COLUMNS[0]
    startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), columnUnderTest)
    dispose()
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 300 }))
    expect(widthOf(columnUnderTest)).toBe(autoColumnWidth(columnUnderTest))
  })

  it('columnWidthStyle 返回显式 px 宽度（三处模板共同的列宽来源）', () => {
    const { columnWidthStyle, widthOf } = setup()
    expect(columnWidthStyle(INSTRUMENTS_COLUMNS[0])).toEqual({
      width: `${widthOf(INSTRUMENTS_COLUMNS[0])}px`,
    })
  })
})

// #793：交易数据页四个列表 tab 与数据查询页共用同一份实现——第二个消费方的验收面。
// 两页的差异只有「页面标识」（页面 / 表名 + tab）与列元数据（列 key + 中文表头 + 列类型），
// 拖拽 / 键盘 / 持久化 / 重置行为逐字相同，因此不需要第二份实现。
describe('交易数据页消费方（#793：与数据查询页共用同一份实现）', () => {
  const ORDERS_COLUMNS = [
    tradingColumn('date', '日期', 'date'),
    tradingColumn('time', '时间', 'time'),
    tradingColumn('account', '账户', 'code'),
    tradingColumn('price', '价格', 'real'),
    tradingColumn('volume', '数量', 'integer'),
  ]

  it('默认宽度按列 key 与中文表头推导（同一张表的列各按类型取基线）', () => {
    const { widthOf } = setup(ORDERS_PAGE)
    // 默认宽度必须等于共用推导函数的输出（不是任意合法值）：换列类型/表头即改变默认宽度
    expect(ORDERS_COLUMNS.map(widthOf)).toEqual(ORDERS_COLUMNS.map(autoColumnWidth))
    // 标识列宽于数字列（账户按 code，数量按 integer）
    expect(widthOf(ORDERS_COLUMNS[2])).toBeGreaterThan(widthOf(ORDERS_COLUMNS[4]))
  })

  it('拖拽后按「页面 + 列 key」持久化，刷新后保持（与数据查询页同一份存储结构）', () => {
    const storage = new MemoryStorage()
    const first = setup(ORDERS_PAGE, storage)
    const dayColumn = ORDERS_COLUMNS[0]
    const startWidth = first.widthOf(dayColumn)

    first.startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), dayColumn)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 140 }))
    window.dispatchEvent(new MouseEvent('mouseup'))

    expect(JSON.parse(storage.raw(COLUMN_WIDTHS_STORAGE_KEY) ?? '{}')).toEqual({
      [ORDERS_PAGE]: { date: startWidth + 40 },
    })
    const refreshed = setup(ORDERS_PAGE, storage)
    expect(refreshed.widthOf(dayColumn)).toBe(startWidth + 40)
  })

  it('多实例同时挂载时先后拖拽不同 tab：两份覆盖都保留（旧快照不得覆盖另一页）', () => {
    // 交易数据页用 v-show 保留四个列表 tab 的面板，四个实例在拖拽前都已载入过同一份覆盖快照；
    // 若落盘时把内存快照整份写回，后拖拽的实例会覆盖先拖拽实例刚写的列宽（刷新后只剩一条）。
    const storage = new MemoryStorage()
    const orders = setup(ORDERS_PAGE, storage)
    const trades = setup('trading-data:trades', storage)
    const ordersColumn = tradingColumn('date', '日期', 'date')
    const tradesColumn = tradingColumn('time', '时间', 'time')
    const ordersStart = orders.widthOf(ordersColumn)
    const tradesStart = trades.widthOf(tradesColumn)

    orders.startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), ordersColumn)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 140 }))
    window.dispatchEvent(new MouseEvent('mouseup'))

    trades.startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), tradesColumn)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 130 }))
    window.dispatchEvent(new MouseEvent('mouseup'))

    expect(JSON.parse(storage.raw(COLUMN_WIDTHS_STORAGE_KEY) ?? '{}')).toEqual({
      [ORDERS_PAGE]: { date: ordersStart + 40 },
      'trading-data:trades': { time: tradesStart + 30 },
    })
  })

  it('同一页面标识下的不同 tab（委托 / 成交 / 持仓 / 资金）互不串台', () => {
    const storage = new MemoryStorage()
    const orders = setup(ORDERS_PAGE, storage)
    const trades = setup('trading-data:trades', storage)
    const columnInBoth = tradingColumn('date', '日期', 'date')

    orders.startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), columnInBoth)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 40 }))
    window.dispatchEvent(new MouseEvent('mouseup'))

    // 只在委托 tab 上生效；成交 tab 的同名列仍是默认宽度
    expect(orders.widthOf(columnInBoth)).toBeLessThan(autoColumnWidth(columnInBoth))
    expect(trades.widthOf(columnInBoth)).toBe(autoColumnWidth(columnInBoth))
    expect(JSON.parse(storage.raw(COLUMN_WIDTHS_STORAGE_KEY) ?? '{}')).toEqual({
      [ORDERS_PAGE]: { date: orders.widthOf(columnInBoth) },
    })
  })
})
