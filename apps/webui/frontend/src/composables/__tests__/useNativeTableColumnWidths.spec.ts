import { describe, it, expect, vi } from 'vitest'
import { nextTick, ref } from 'vue'
import {
  NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
  NATIVE_TABLE_HEADER_FONT,
} from '../columnWidthEngine'
import type { ColumnTextMeasure, ColumnWidthKind } from '../columnWidthEngine'
import {
  useNativeTableColumnWidths,
} from '../useNativeTableColumnWidths'
import type { NativeTableColumn } from '../useNativeTableColumnWidths'
import {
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

// 原生表格列宽共享组合式函数（#1179 / ADR 0095）：其余原生表只接列宽（本地模式、无列设置
// 对话框、无显隐 / 排序），复用共享引擎纯函数（`columnWidthEngine`）与受控拖拽 / 键盘 / 重置
// （`useColumnWidths`），持久化并入 `useTableColumnState` 的标准页条对象
// （`dztrader:table-column-state:v1:<user_id>`，页面标识 = 调用方声明的 pageId）。
//
// 断言口径：期望宽度用独立 oracle（每字符 10px）手算字面量（max(表头, 已加载行最宽值,
// 显式 minWidth) + 水平内边距，夹 64–640；列类型不参与）或真实估算公式（8px / 13px），
// 不调用被测实现算期望值。

const STATE_KEY = 'dztrader:table-column-state:v1'
const PAGE = 'risk:stats-accounts'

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

/** 独立 oracle：注入测量函数（每字符 10px），字体参数不参与宽度 */
const TEN_PER_CHAR: ColumnTextMeasure = text => text.length * 10

function col(
  key: string,
  patch: Partial<NativeTableColumn> = {},
): NativeTableColumn {
  return { key, label: key, kind: 'text' as ColumnWidthKind, ...patch }
}

const COLUMNS: readonly NativeTableColumn[] = [
  col('account', { label: '账户', kind: 'text' }),
  col('orders', { label: '报单', kind: 'integer' }),
  col('actions', { label: '操作', kind: 'text', fixedWidth: 120 }),
]
const ROWS: readonly Row[] = [
  { account: 'acc_a', orders: '7' },
  { account: 'account_with_a_very_long_name_0123456789', orders: '123' },
]

function rowText(row: Row, column: NativeTableColumn): string {
  return row[column.key] ?? ''
}

function setup(
  options: {
    storage?: MemoryStorage
    columns?: readonly NativeTableColumn[]
    rows?: readonly Row[]
    horizontalPadding?: number
    measure?: ColumnTextMeasure
    pageId?: string
  } = {},
) {
  const storage = options.storage ?? new MemoryStorage()
  const widths = useNativeTableColumnWidths<NativeTableColumn, Row>({
    pageId: options.pageId ?? PAGE,
    columns: options.columns ?? COLUMNS,
    loadedRows: options.rows ?? ROWS,
    cellText: rowText,
    measureText: options.measure ?? TEN_PER_CHAR,
    horizontalPadding: options.horizontalPadding,
    adapter: createTableColumnStateAdapter({ storage }),
  })
  return {
    storage,
    widths,
    account: COLUMNS[0]!,
    orders: COLUMNS[1]!,
    actions: COLUMNS[2]!,
  }
}

function mouseDown(clientX = 100, button = 0): MouseEvent {
  return new MouseEvent('mousedown', { clientX, button, bubbles: true, cancelable: true })
}

function keydown(key: string): KeyboardEvent {
  return new KeyboardEvent('keydown', { key, bubbles: true, cancelable: true })
}

describe('useNativeTableColumnWidths 默认适配与列元数据（#1179）', () => {
  it('导出原型常量：原生 .ds-table 表头字体 13px/500、单元格水平内边距 20px', () => {
    expect(NATIVE_TABLE_HEADER_FONT).toContain('500 13px')
    expect(NATIVE_TABLE_CELL_HORIZONTAL_PADDING).toBe(20)
  })

  it('默认宽度 = max(表头, 已加载行最宽值, 显式 minWidth) + 水平内边距，夹 64–640', () => {
    // 缺省 horizontalPadding = 24：account 行最宽 40 字符 = 400（表头仅 2 字符 = 20，无显式 minWidth）→ 400 + 24
    expect(setup().widths.columnWidthOf(COLUMNS[0]!)).toBe(400 + 24)
    // orders：行最宽 30（'123'）+ 24 = 54 → 夹到下限 64（列类型不参与宽度）
    expect(setup().widths.columnWidthOf(COLUMNS[1]!)).toBe(64)
  })

  it('horizontalPadding 传 20（原生 .ds-table 10px×2）时按 20 加内边距', () => {
    const { widths } = setup({ horizontalPadding: 20 })
    expect(widths.columnWidthOf(COLUMNS[0]!)).toBe(400 + 20)
    // orders：行最宽 30 + 20 = 50 → 夹到下限 64
    expect(widths.columnWidthOf(COLUMNS[1]!)).toBe(64)
  })

  it('表头 / 行值超过 640 时封顶 640；显式 minWidth 声明提高下限', () => {
    const columns: readonly NativeTableColumn[] = [
      col('long', { label: '超长列', kind: 'text' }),
      col('input', { label: '阈值', kind: 'integer', minWidth: 200 }),
    ]
    const rows: readonly Row[] = [{ long: 'x'.repeat(200), input: '1' }]
    const { widths } = setup({ columns, rows, horizontalPadding: 20 })
    expect(widths.columnWidthOf(columns[0]!)).toBe(640)
    expect(widths.columnWidthOf(columns[1]!)).toBe(200 + 20)
    expect(widths.adaptiveWidthOf(columns[0]!)).toBe(640)
    expect(widths.adaptiveWidthOf(columns[1]!)).toBe(200 + 20)
  })

  it('固定宽列不参与自适应 / 拖拽 / 覆盖（工具列）', () => {
    const { widths, storage } = setup({ horizontalPadding: 20 })
    expect(widths.columnWidthOf(COLUMNS[2]!)).toBe(120)
    expect(widths.adaptiveWidthOf(COLUMNS[2]!)).toBe(120)
    // 模板据此决定是否渲染共享拖拽手柄：固定列 false，其余列 true
    expect(widths.isColumnResizable(COLUMNS[0]!)).toBe(true)
    expect(widths.isColumnResizable(COLUMNS[1]!)).toBe(true)
    expect(widths.isColumnResizable(COLUMNS[2]!)).toBe(false)

    const event = mouseDown(100)
    widths.startResize(event, COLUMNS[2]!)
    expect(widths.isResizing.value).toBe(false)
    expect(event.defaultPrevented).toBe(false)
    expect(widths.nudgeWidth(keydown('ArrowRight'), COLUMNS[2]!)).toBe(false)
    expect(widths.columnWidthOf(COLUMNS[2]!)).toBe(120)
    expect(storage.raw(STATE_KEY)).toBeUndefined()
  })
})

describe('useNativeTableColumnWidths cellTitle 截断判定（#1179）', () => {
  const textColumn = col('message', { label: '状态说明', kind: 'text' })

  function titleWidths(horizontalPadding: number | undefined, text: string) {
    const columns: readonly NativeTableColumn[] = [textColumn]
    const rows: readonly Row[] = [{ message: text }]
    const widths = useNativeTableColumnWidths<NativeTableColumn, Row>({
      pageId: PAGE,
      columns,
      loadedRows: rows,
      cellText: rowText,
      measureText: TEN_PER_CHAR,
      horizontalPadding,
      adapter: createTableColumnStateAdapter({ storage: new MemoryStorage() }),
    })
    return { widths, width: widths.columnWidthOf(textColumn), text }
  }

  it('按水平内边距判定：可用内容宽 = 列宽 - 20，8 字符（80px）不挂 title、9 字符截断才挂', () => {
    // 8 字符 → 内容 80（表头 4 字符 = 40，无显式 minWidth）→ 宽度 80 + 20 = 100；可用内容宽 80
    const fits = titleWidths(20, 'x'.repeat(8))
    expect(fits.width).toBe(100)
    expect(fits.widths.cellTitle(fits.text, textColumn)).toBeUndefined()

    // 100 已是该内容下的自适应宽度（可用内容宽 = 100 - 20 = 80，恰好放下 8 字符）→ 8 字符不截断、9 字符截断
    expect(fits.widths.columnWidthOf(textColumn)).toBe(100)
    expect(fits.widths.cellTitle('x'.repeat(8), textColumn)).toBeUndefined()
    expect(fits.widths.cellTitle('x'.repeat(9), textColumn)).toBe('x'.repeat(9))
  })

  it('缺省 horizontalPadding 24：收窄到下限 64 后可用内容宽 40，8 字符（80 > 40）即截断挂 title', () => {
    const { widths, width, text } = titleWidths(undefined, 'x'.repeat(8))
    expect(width).toBe(104)
    widths.nudgeWidth(keydown('ArrowLeft'), textColumn) // 104 → 88
    widths.nudgeWidth(keydown('ArrowLeft'), textColumn) // 88 → 72
    widths.nudgeWidth(keydown('ArrowLeft'), textColumn) // 72 → 64
    widths.nudgeWidth(keydown('ArrowLeft'), textColumn) // 64 已到覆盖下限 → 保持 64
    widths.nudgeWidth(keydown('ArrowLeft'), textColumn) // 保持 64
    // 64 - 24 = 40 < 80 → 截断
    expect(widths.columnWidthOf(textColumn)).toBe(64)
    expect(widths.cellTitle(text, textColumn)).toBe('x'.repeat(8))
  })

  it('数组文本（多行展示）按行取最宽判定，title 用空格连接全文；空文本恒不挂 title', () => {
    const columns: readonly NativeTableColumn[] = [textColumn]
    const rows: readonly Row[] = [{ message: 'x'.repeat(8) }]
    const widths = useNativeTableColumnWidths<NativeTableColumn, Row>({
      pageId: PAGE,
      columns,
      loadedRows: rows,
      cellText: rowText,
      measureText: TEN_PER_CHAR,
      horizontalPadding: 20,
      adapter: createTableColumnStateAdapter({ storage: new MemoryStorage() }),
    })
    for (let i = 0; i < 5; i += 1) widths.nudgeWidth(keydown('ArrowLeft'), textColumn)
    expect(widths.columnWidthOf(textColumn)).toBe(64) // 100 - 5×16 = 20 → 夹到覆盖下限 64
    // 64 - 20 = 44：'ab' 不截断，'x'.repeat(9) 截断
    expect(widths.cellTitle(['ab', 'cd'], textColumn)).toBeUndefined()
    expect(widths.cellTitle(['ab', 'x'.repeat(9)], textColumn)).toBe(`ab ${'x'.repeat(9)}`)
    expect(widths.cellTitle('', textColumn)).toBeUndefined()
    expect(widths.cellTitle([], textColumn)).toBeUndefined()
  })
})

describe('useNativeTableColumnWidths 列级 cellFont（#1304）', () => {
  it('列元数据 cellFont 覆盖全局 cellFont：测宽与 cellTitle 截断判定同源', () => {
    const fontSensitive: ColumnTextMeasure = (text, font) => (
      text.length * (font.startsWith('500 15px') ? 12 : 8)
    )
    const columns: readonly NativeTableColumn[] = [
      col('strong', { label: '强', kind: 'text', cellFont: '500 15px Test' }),
      col('normal', { label: '普', kind: 'text' }),
    ]
    const rows: readonly Row[] = [{ strong: 'x'.repeat(52), normal: 'x'.repeat(52) }]
    const widths = useNativeTableColumnWidths<NativeTableColumn, Row>({
      pageId: PAGE,
      columns,
      loadedRows: rows,
      cellText: rowText,
      measureText: fontSensitive,
      cellFont: '400 15px Test',
      horizontalPadding: 24,
      adapter: createTableColumnStateAdapter({ storage: new MemoryStorage() }),
    })
    // strong：52×12=624+24 → 封顶 640；normal：52×8=416+24=440
    expect(widths.columnWidthOf(columns[0]!)).toBe(640)
    expect(widths.columnWidthOf(columns[1]!)).toBe(440)
    // 同源判定：strong 640-24=616 < 624 → 截断挂全文；normal 440-24=416 恰好放下 → 不挂
    expect(widths.cellTitle('x'.repeat(52), columns[0]!)).toBe('x'.repeat(52))
    expect(widths.cellTitle('x'.repeat(52), columns[1]!)).toBeUndefined()
  })
})

describe('useNativeTableColumnWidths 覆盖 / 重置 / 持久化（#1179）', () => {
  it('键盘 ArrowRight / ArrowLeft ±16px、夹 64–1200 并立即落盘到 pageId 页条', () => {
    const { widths, storage, orders } = setup({ horizontalPadding: 20 })
    // orders：行最宽 30 + 20 = 50 → 夹到下限 64（列类型不参与宽度）
    expect(widths.columnWidthOf(orders)).toBe(64)
    expect(widths.nudgeWidth(keydown('ArrowRight'), orders)).toBe(true)
    expect(widths.columnWidthOf(orders)).toBe(80)
    expect(widths.hasOverrides.value).toBe(true)
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')).toEqual({
      [PAGE]: {
        version: 1,
        order: ['account', 'orders', 'actions'],
        visible: ['account', 'orders', 'actions'],
        widths: { orders: 80 },
      },
    })
    // 其它键不消费
    expect(widths.nudgeWidth(keydown('Enter'), orders)).toBe(false)
    expect(widths.nudgeWidth(keydown('ArrowLeft'), orders)).toBe(true)
    expect(widths.columnWidthOf(orders)).toBe(64)
    // 夹紧到下限 64：连续 ArrowLeft
    for (let i = 0; i < 20; i += 1) widths.nudgeWidth(keydown('ArrowLeft'), orders)
    expect(widths.columnWidthOf(orders)).toBe(64)
    // 夹紧到上限 1200
    for (let i = 0; i < 100; i += 1) widths.nudgeWidth(keydown('ArrowRight'), orders)
    expect(widths.columnWidthOf(orders)).toBe(1200)
  })

  it('拖拽改宽：拖动中只改内存、松手落盘；纯点击不留覆盖', () => {
    const { widths, storage, account } = setup({ horizontalPadding: 20 })
    const start = widths.columnWidthOf(account) // 400 + 20 = 420
    widths.startResize(mouseDown(100), account)
    expect(widths.isResizing.value).toBe(true)
    expect(storage.raw(STATE_KEY)).toBeUndefined()
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    expect(widths.columnWidthOf(account)).toBe(start + 60)
    // 拖动中未落盘
    expect(storage.raw(STATE_KEY)).toBeUndefined()
    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(widths.isResizing.value).toBe(false)
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')[PAGE].widths).toEqual({
      account: start + 60,
    })
    // 松手后不再改宽
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 400 }))
    expect(widths.columnWidthOf(account)).toBe(start + 60)

    // 纯点击（无移动）且原本无覆盖：不写覆盖
    const fresh = setup({ horizontalPadding: 20 })
    fresh.widths.startResize(mouseDown(100), fresh.orders)
    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(fresh.storage.raw(STATE_KEY)).toBeUndefined()
  })

  it('双击单列重置：只清该列覆盖回自适应；resetColumnWidths 清全部', () => {
    const { widths, storage, account, orders } = setup({ horizontalPadding: 20 })
    widths.nudgeWidth(keydown('ArrowRight'), account)
    widths.nudgeWidth(keydown('ArrowRight'), orders)
    expect(widths.hasOverrides.value).toBe(true)
    widths.resetColumnWidth(account)
    expect(widths.columnWidthOf(account)).toBe(420)
    expect(widths.columnWidthOf(orders)).toBe(80)
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')[PAGE].widths).toEqual({ orders: 80 })
    expect(widths.hasOverrides.value).toBe(true)

    widths.resetColumnWidths()
    expect(widths.columnWidthOf(orders)).toBe(64)
    expect(widths.hasOverrides.value).toBe(false)
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')[PAGE].widths).toEqual({})
    // 无覆盖时重置 no-op（不抛错、状态不变）
    widths.resetColumnWidths()
    widths.resetColumnWidth(account)
    expect(widths.hasOverrides.value).toBe(false)
  })

  it('读持久化页条经 normalizeTableColumnState：未知列忽略、固定宽列覆盖丢弃、越界夹紧、新列回落默认', () => {
    const storage = new MemoryStorage()
    storage.seed(STATE_KEY, JSON.stringify({
      [PAGE]: {
        version: 1,
        order: ['orders', 'ghost'],
        visible: ['orders'],
        widths: {
          orders: 5000,
          ghost: 300,
          actions: 300,
          account: 10,
        },
      },
    }))
    const { widths, account, orders, actions } = setup({ storage, horizontalPadding: 20, rows: [] })
    // orders: 5000 夹到 1200；account: 10 夹到 64；ghost 忽略；固定宽 actions 覆盖丢弃
    expect(widths.columnWidthOf(orders)).toBe(1200)
    expect(widths.columnWidthOf(account)).toBe(64)
    expect(widths.columnWidthOf(actions)).toBe(120)
    expect(widths.hasOverrides.value).toBe(true)
  })

  it('按用户命名空间落盘：id=1 写 :1，id=2 读不到用户 1 的覆盖', () => {
    const storage = new MemoryStorage()
    const userId = ref<number>(1)
    const adapter = () => createUserScopedTableColumnStateAdapter({
      storage,
      getUserId: () => userId.value,
    })
    const first = useNativeTableColumnWidths<NativeTableColumn, Row>({
      pageId: PAGE,
      columns: COLUMNS,
      loadedRows: ROWS,
      cellText: rowText,
      measureText: TEN_PER_CHAR,
      horizontalPadding: 20,
      adapter: adapter(),
    })
    first.nudgeWidth(keydown('ArrowRight'), COLUMNS[1]!)
    expect(JSON.parse(storage.raw(tableColumnStateStorageKey(1)) ?? '{}')[PAGE].widths)
      .toEqual({ orders: 80 })
    expect(storage.raw(tableColumnStateStorageKey(2))).toBeUndefined()
    expect(storage.raw(STATE_KEY)).toBeUndefined()

    userId.value = 2
    const second = useNativeTableColumnWidths<NativeTableColumn, Row>({
      pageId: PAGE,
      columns: COLUMNS,
      loadedRows: ROWS,
      cellText: rowText,
      measureText: TEN_PER_CHAR,
      horizontalPadding: 20,
      adapter: adapter(),
    })
    expect(second.columnWidthOf(COLUMNS[1]!)).toBe(64)
    expect(second.hasOverrides.value).toBe(false)
    second.nudgeWidth(keydown('ArrowRight'), COLUMNS[0]!)
    expect(JSON.parse(storage.raw(tableColumnStateStorageKey(2)) ?? '{}')[PAGE].widths)
      .toEqual({ account: 436 })
    // 用户 1 的覆盖保持不动
    expect(JSON.parse(storage.raw(tableColumnStateStorageKey(1)) ?? '{}')[PAGE].widths)
      .toEqual({ orders: 80 })
    // 本地模式不碰服务端偏好
    expect(userPreferencesApi.get).not.toHaveBeenCalled()
    expect(userPreferencesApi.put).not.toHaveBeenCalled()
  })
})

describe('useNativeTableColumnWidths 响应式列集合与生命周期（#1179）', () => {
  it('列集合变化：先结束半途拖拽，再重载当前页条并按当前列规范化', async () => {
    const storage = new MemoryStorage()
    const columns = ref<readonly NativeTableColumn[]>(COLUMNS)
    const widths = useNativeTableColumnWidths<NativeTableColumn, Row>({
      pageId: PAGE,
      columns,
      loadedRows: ROWS,
      cellText: rowText,
      measureText: TEN_PER_CHAR,
      horizontalPadding: 20,
      adapter: createTableColumnStateAdapter({ storage }),
    })
    widths.nudgeWidth(keydown('ArrowRight'), COLUMNS[1]!)
    expect(widths.hasOverrides.value).toBe(true)

    // 拖拽中途列集合变化：dispose 结束会话（isResizing 复位），按新列重载
    widths.startResize(mouseDown(100), COLUMNS[0]!)
    expect(widths.isResizing.value).toBe(true)
    columns.value = [COLUMNS[0]!, COLUMNS[2]!, col('extra', { label: '新增列', kind: 'code' })]
    await nextTick()
    expect(widths.isResizing.value).toBe(false)
    // orders 已从列集合移除 → 覆盖被规范化丢弃，只剩 account 仍已知（无覆盖 → 自适应）
    expect(widths.hasOverrides.value).toBe(false)
    expect(widths.columnWidthOf(COLUMNS[0]!)).toBe(420)
    const extra = columns.value[2]!
    // 新增列：表头 3 字符 30 + 20 = 50 → 夹到下限 64（列类型 code 不参与宽度）
    expect(widths.columnWidthOf(extra)).toBe(64)
    // 重新写入新列：页条只保留当前列 key
    widths.nudgeWidth(keydown('ArrowRight'), extra)
    expect(JSON.parse(storage.raw(STATE_KEY) ?? '{}')[PAGE].widths).toEqual({ extra: 80 })
  })

  it('dispose 结束半途拖拽并解除 window 监听；onScopeDispose 自动释放', async () => {
    const { widths, account } = setup({ horizontalPadding: 20 })
    const { effectScope } = await import('vue')
    const scope = effectScope()
    scope.run(() => {
      const scoped = useNativeTableColumnWidths<NativeTableColumn, Row>({
        pageId: PAGE,
        columns: COLUMNS,
        loadedRows: ROWS,
        cellText: rowText,
        measureText: TEN_PER_CHAR,
        horizontalPadding: 20,
        adapter: createTableColumnStateAdapter({ storage: new MemoryStorage() }),
      })
      scoped.startResize(mouseDown(100), COLUMNS[0]!)
      expect(scoped.isResizing.value).toBe(true)
      scope.stop()
      expect(scoped.isResizing.value).toBe(false)
    })

    widths.startResize(mouseDown(100), account)
    widths.dispose()
    expect(widths.isResizing.value).toBe(false)
    const before = widths.columnWidthOf(account)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 500 }))
    expect(widths.columnWidthOf(account)).toBe(before)
  })
})
