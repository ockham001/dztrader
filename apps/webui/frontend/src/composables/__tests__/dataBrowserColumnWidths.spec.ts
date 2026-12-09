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
  useDataBrowserColumnWidths,
} from '../dataBrowserColumnWidths'
import type { ColumnWidthStorage } from '../dataBrowserColumnWidths'
import type { DataBrowserColumn } from '@/types/dataBrowser'

// 数据浏览器列宽（#734）：默认自适应宽度 / 拖拽覆盖 / localStorage 持久化 / 重置。
//
// 判定重点是「表名 + 列名」两级键（换表不串台、刷新后保持）与坏数据容错：
// localStorage 的内容不可信（旧版本、手改、隐私模式）——坏的宽度必须丢弃而不是照单全收。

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

function column(
  name: string,
  type: DataBrowserColumn['type'] = 'text',
  primaryKey = false,
): DataBrowserColumn {
  return { name, type, primary_key: primaryKey, not_null: true }
}

/** 造一个 widthOf 可用的列宽组合式函数实例（纯内存 storage，不依赖 jsdom 全局） */
function setup(table = 'instruments', columns: DataBrowserColumn[] = [], storage = new MemoryStorage()) {
  const tableName = ref(table)
  const columnList = ref(columns)
  const widths = useDataBrowserColumnWidths({ tableName, columns: columnList, storage })
  return { tableName, columnList, storage, ...widths }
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

  it('长表头按列名长度放大（保证长列名默认不截断）', () => {
    const short = autoColumnWidth(column('id'))
    const long = autoColumnWidth(column('trading_session_segments'))
    expect(long).toBeGreaterThan(short)
  })

  it('主键列额外留出「主键」徽标宽度', () => {
    const plain = autoColumnWidth(column('instrument_id', 'text', false))
    const primary = autoColumnWidth(column('instrument_id', 'text', true))
    expect(primary).toBeGreaterThan(plain)
  })

  it('超长列名被 clamp 到上限（不会把某一列撑到遮屏）', () => {
    expect(autoColumnWidth(column('x'.repeat(200), 'text'))).toBe(COLUMN_MAX_WIDTH)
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
  it('保存后能原样读回（按表名 + 列名两级结构）', () => {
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

describe('useDataBrowserColumnWidths 拖拽 / 持久化 / 重置', () => {
  const INSTRUMENTS_COLUMNS = [column('instrument_id', 'text', true), column('contract_size', 'real')]

  it('默认宽度取自 autoColumnWidth；未拖拽时无覆盖、无持久化记录', () => {
    const { widthOf, hasOverrides, storage } = setup('instruments', INSTRUMENTS_COLUMNS)
    expect(widthOf(INSTRUMENTS_COLUMNS[0])).toBe(autoColumnWidth(INSTRUMENTS_COLUMNS[0]))
    expect(hasOverrides.value).toBe(false)
    expect(storage.raw(COLUMN_WIDTHS_STORAGE_KEY)).toBeUndefined()
  })

  it('拖拽 +40px：拖动中实时生效，鼠标抬起后持久化到 localStorage', () => {
    const { widthOf, hasOverrides, storage, startResize } = setup('instruments', INSTRUMENTS_COLUMNS)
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
    const { widthOf, startResize } = setup('instruments', INSTRUMENTS_COLUMNS)
    const columnUnderTest = INSTRUMENTS_COLUMNS[0]

    startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), columnUnderTest)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: -10_000 }))
    expect(widthOf(columnUnderTest)).toBe(COLUMN_MIN_WIDTH)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 10_000 }))
    expect(widthOf(columnUnderTest)).toBe(COLUMN_MAX_WIDTH)
    window.dispatchEvent(new MouseEvent('mouseup'))
  })

  it('鼠标抬起后解除监听：后续 mousemove 不再改宽度', () => {
    const { widthOf, startResize } = setup('instruments', INSTRUMENTS_COLUMNS)
    const columnUnderTest = INSTRUMENTS_COLUMNS[0]
    startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), columnUnderTest)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 140 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    const committed = widthOf(columnUnderTest)

    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 400 }))
    expect(widthOf(columnUnderTest)).toBe(committed)
  })

  it('非左键按下不进入拖拽', () => {
    const { widthOf, isResizing, startResize } = setup('instruments', INSTRUMENTS_COLUMNS)
    const columnUnderTest = INSTRUMENTS_COLUMNS[0]
    startResize(new MouseEvent('mousedown', { clientX: 100, button: 2 }), columnUnderTest)
    expect(isResizing.value).toBe(false)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 400 }))
    expect(widthOf(columnUnderTest)).toBe(autoColumnWidth(columnUnderTest))
  })

  it('键盘 ArrowRight / ArrowLeft 微调列宽并立即持久化（拖拽的等价入口）', () => {
    const { widthOf, hasOverrides, storage, nudgeWidth } = setup('instruments', INSTRUMENTS_COLUMNS)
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

  it('「表名 + 列名」隔离：换表用各自的覆盖，互不串台', () => {
    const storage = new MemoryStorage()
    const sessionsColumns = [column('key'), column('label')]
    const instrumentsColumns = [column('instrument_id', 'text', true)]
    const { tableName, columnList, widthOf, startResize, resetColumnWidths } = setup(
      'instruments', instrumentsColumns, storage,
    )

    // 在 instruments 上加宽第一列
    startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), instrumentsColumns[0])
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 180 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    const instrumentsWidth = widthOf(instrumentsColumns[0])
    expect(instrumentsWidth).toBeGreaterThan(autoColumnWidth(instrumentsColumns[0]))

    // 换到 trading_sessions：列宽是它自己的默认值（不是 instruments 的覆盖）
    tableName.value = 'trading_sessions'
    columnList.value = sessionsColumns
    expect(widthOf(sessionsColumns[0])).toBe(autoColumnWidth(sessionsColumns[0]))

    // 换回 instruments：覆盖还在
    tableName.value = 'instruments'
    columnList.value = instrumentsColumns
    expect(widthOf(instrumentsColumns[0])).toBe(instrumentsWidth)

    // 重置只清当前表：切回 trading_sessions 时它本来就没有覆盖
    resetColumnWidths()
    expect(widthOf(instrumentsColumns[0])).toBe(autoColumnWidth(instrumentsColumns[0]))
    expect(JSON.parse(storage.raw(COLUMN_WIDTHS_STORAGE_KEY) ?? '{}')).toEqual({})
  })

  it('重置列宽：清掉当前表覆盖、回到自适应并立即持久化；刷新后不恢复', () => {
    const storage = new MemoryStorage()
    const columns = INSTRUMENTS_COLUMNS
    const first = setup('instruments', columns, storage)
    first.startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), columns[0])
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(first.hasOverrides.value).toBe(true)

    first.resetColumnWidths()
    expect(first.widthOf(columns[0])).toBe(autoColumnWidth(columns[0]))
    expect(first.hasOverrides.value).toBe(false)
    expect(storage.raw(COLUMN_WIDTHS_STORAGE_KEY)).toBeUndefined()

    // 模拟刷新：新实例读同一份 storage → 仍是默认宽度
    const refreshed = setup('instruments', columns, storage)
    expect(refreshed.widthOf(columns[0])).toBe(autoColumnWidth(columns[0]))
  })

  it('刷新后保持：新实例从 localStorage 读回上一会话的拖拽结果', () => {
    const storage = new MemoryStorage()
    const columns = INSTRUMENTS_COLUMNS
    const first = setup('instruments', columns, storage)
    first.startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), columns[1])
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    window.dispatchEvent(new MouseEvent('mouseup'))

    // 模拟刷新页面：同表同列的新实例读到持久化宽度
    const refreshed = setup('instruments', columns, storage)
    expect(refreshed.widthOf(columns[1])).toBe(autoColumnWidth(columns[1]) + 60)
  })

  it('dispose 解除全局监听：组件卸载后 mousemove 不再改宽度', () => {
    const { widthOf, startResize, dispose } = setup('instruments', INSTRUMENTS_COLUMNS)
    const columnUnderTest = INSTRUMENTS_COLUMNS[0]
    startResize(new MouseEvent('mousedown', { clientX: 100, button: 0 }), columnUnderTest)
    dispose()
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 300 }))
    expect(widthOf(columnUnderTest)).toBe(autoColumnWidth(columnUnderTest))
  })

  it('columnWidthStyle 返回显式 px 宽度（三处模板共同的列宽来源）', () => {
    const { columnWidthStyle, widthOf } = setup('instruments', INSTRUMENTS_COLUMNS)
    expect(columnWidthStyle(INSTRUMENTS_COLUMNS[0])).toEqual({
      width: `${widthOf(INSTRUMENTS_COLUMNS[0])}px`,
    })
  })
})
