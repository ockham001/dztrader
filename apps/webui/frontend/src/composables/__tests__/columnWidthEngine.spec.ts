import { describe, it, expect, vi, afterEach } from 'vitest'
import { ref } from 'vue'
import type { Ref } from 'vue'
import {
  ADAPTIVE_COLUMN_WIDTH_MAX,
  ADAPTIVE_COLUMN_WIDTH_MIN,
  COLUMN_CELL_HORIZONTAL_PADDING,
  COLUMN_WIDTH_OVERRIDE_MAX,
  COLUMN_WIDTH_OVERRIDE_MIN,
  COLUMN_WIDTH_STEP,
  DASHBOARD_CORE_COLUMN_CELL_FONT,
  DEFAULT_COLUMN_CELL_FONT,
  DEFAULT_COLUMN_HEADER_FONT,
  adaptiveColumnWidth,
  clampAdaptiveColumnWidth,
  clampColumnWidthOverride,
  columnMinWidth,
  columnTextTruncated,
  computeAdaptiveColumnWidths,
  createDefaultColumnTextMeasure,
  defaultColumnTextMeasure,
  estimateTextWidth,
  fixedColumnWidth,
  resolveColumnWidth,
} from '../columnWidthEngine'
import type {
  ColumnCellText,
  ColumnTextMeasure,
  ColumnWidthKind,
  ColumnWidthMetadata,
} from '../columnWidthEngine'
import { useColumnWidths } from '../useColumnWidths'

// 共享列宽引擎（#1175 / ADR 0095）：纯函数测量 / 规范化 / 截断判定 + 受控 composable。
// 判定重点：
// - 自适应公式 = clamp(ceil(max(表头 + extraHeaderWidth, 已加载行该列最宽值, 显式 minWidth) + 内边距), 64, 640)；
//   kind 不参与宽度算术，只按传入行集合；
// - 固定宽列不参与自适应 / 拖拽 / 覆盖；覆盖区间 64–1200 优先于自适应；
// - 测量函数可注入（单测用独立 oracle：每字符 10px），无 canvas 环境（jsdom）确定性估算回落；
// - 截断判定 = 测宽 > 可用内容宽（width - 24），空文本恒 false。
// 断言全部是数值 / 事件结果，不调用被测实现算期望值（oracle 独立）。

/** 表驱动列：只需要列宽元数据字段 */
interface TestColumn extends ColumnWidthMetadata {
  key: string
  label: string
  kind: ColumnWidthKind
}

interface TestRow {
  id: number
  cells: Record<string, string>
}

/** 独立 oracle：注入测量函数（每字符 10px），字体参数不参与宽度 */
const TEN_PER_CHAR: ColumnTextMeasure = (text) => text.length * 10

function column(overrides: Partial<TestColumn> & { key: string }): TestColumn {
  return { label: overrides.key, kind: 'text', ...overrides }
}

describe('columnWidthEngine 常量与默认字体', () => {
  it('自适应 64–640、覆盖 64–1200、步长 16、内边距 24', () => {
    expect(ADAPTIVE_COLUMN_WIDTH_MIN).toBe(64)
    expect(ADAPTIVE_COLUMN_WIDTH_MAX).toBe(640)
    expect(COLUMN_WIDTH_OVERRIDE_MIN).toBe(64)
    expect(COLUMN_WIDTH_OVERRIDE_MAX).toBe(1200)
    expect(COLUMN_WIDTH_STEP).toBe(16)
    expect(COLUMN_CELL_HORIZONTAL_PADDING).toBe(24)
  })

  it('默认字体对应仪表盘表头 11px/500、单元格 15px/400', () => {
    expect(DEFAULT_COLUMN_HEADER_FONT).toContain('500 11px')
    expect(DEFAULT_COLUMN_CELL_FONT).toContain('400 15px')
  })

  it('#1304 仪表盘核心首列字体：15px/500（与 .dashboard-panel__cell-strong 的实际渲染字重一致）', () => {
    expect(DASHBOARD_CORE_COLUMN_CELL_FONT).toContain('500 15px')
    // 与默认单元格字体同字号 / 字族，只有字重不同
    expect(DASHBOARD_CORE_COLUMN_CELL_FONT.replace('500 15px', ''))
      .toBe(DEFAULT_COLUMN_CELL_FONT.replace('400 15px', ''))
  })
})

describe('estimateTextWidth 确定性估算', () => {
  it('ASCII / 半角每字符 8px，非 ASCII 全角每字符 13px', () => {
    expect(estimateTextWidth('')).toBe(0)
    expect(estimateTextWidth('abcd')).toBe(32)
    expect(estimateTextWidth('中')).toBe(13)
    expect(estimateTextWidth('ab中')).toBe(8 + 8 + 13)
    // 多个全角字符 / 全角标点同样按 13px
    expect(estimateTextWidth('账户名称')).toBe(4 * 13)
    expect(estimateTextWidth('（手续费）')).toBe(5 * 13)
  })

  it('混合文本按码点累加、确定性（同输入恒同输出）', () => {
    const text = 'acc_a 主账户'
    const expected = 'acc_a '.length * 8 + '主账户'.length * 13
    expect(estimateTextWidth(text)).toBe(expected)
    // 边界：0x7f（DEL）仍属 ASCII / 半角 → 8px；0x80 起才算非 ASCII 全角
    expect(estimateTextWidth('\x7f')).toBe(8)
    expect(estimateTextWidth('\x80')).toBe(13)
  })
})

describe('defaultColumnTextMeasure 无 canvas 环境（jsdom）回落估算', () => {
  afterEach(() => {
    vi.restoreAllMocks()
    vi.unstubAllGlobals()
  })

  it('模块单例与新建实例在 jsdom 下都与 estimateTextWidth 一致（不依赖 canvas 包）', () => {
    for (const measure of [defaultColumnTextMeasure, createDefaultColumnTextMeasure()]) {
      expect(measure('abcd', DEFAULT_COLUMN_CELL_FONT)).toBe(32)
      expect(measure('账户', DEFAULT_COLUMN_HEADER_FONT)).toBe(26)
      expect(measure('ab中', DEFAULT_COLUMN_CELL_FONT)).toBe(29)
    }
  })

  it('jsdom UA 下即使 canvas 可构造也走确定性估算（不依赖测试环境的 canvas 实现）', () => {
    const measureText = vi.fn(() => ({ width: 7 }))
    vi.spyOn(document, 'createElement').mockImplementation(((tag: string) => {
      if (tag === 'canvas') {
        return { getContext: () => ({ font: '', measureText }) } as unknown as HTMLCanvasElement
      }
      throw new Error(`unexpected createElement(${tag})`)
    }) as typeof document.createElement)

    const measure = createDefaultColumnTextMeasure()
    expect(measure('abcd', DEFAULT_COLUMN_CELL_FONT)).toBe(32)
    expect(measureText).not.toHaveBeenCalled()
  })

  it('浏览器环境用 canvas measureText：按 font + text 缓存、复用同一 context、每次改 font', () => {
    vi.stubGlobal('navigator', { userAgent: 'Mozilla/5.0 (X11; Linux x86_64) Chrome/120' })
    let width = 7
    const measureText = vi.fn((text: string) => ({ width: text.length * width }))
    const context = { font: '', measureText }
    const getContext = vi.fn(() => context)
    vi.spyOn(document, 'createElement').mockImplementation(((tag: string) => {
      if (tag === 'canvas') return { getContext } as unknown as HTMLCanvasElement
      throw new Error(`unexpected createElement(${tag})`)
    }) as typeof document.createElement)

    const measure = createDefaultColumnTextMeasure()
    expect(measure('abcd', 'font-a')).toBe(28)
    expect(context.font).toBe('font-a')
    expect(getContext).toHaveBeenCalledTimes(1)

    // 同 font + text 命中缓存（不再打 canvas）
    width = 99
    expect(measure('abcd', 'font-a')).toBe(28)
    expect(measureText).toHaveBeenCalledTimes(1)

    // 同 text 不同 font 是不同缓存项，且重新设置 ctx.font（本次用改后的 99px/字符）
    expect(measure('abcd', 'font-b')).toBe(396)
    expect(context.font).toBe('font-b')
    expect(measureText).toHaveBeenCalledTimes(2)
    expect(getContext).toHaveBeenCalledTimes(1)
  })

  it('浏览器环境但拿不到 2d context / createElement 抛错：回落确定性估算', () => {
    vi.stubGlobal('navigator', { userAgent: 'Mozilla/5.0 Chrome/120' })
    vi.spyOn(document, 'createElement').mockReturnValue({
      getContext: () => null,
    } as unknown as HTMLCanvasElement)
    expect(createDefaultColumnTextMeasure()('abcd', DEFAULT_COLUMN_CELL_FONT)).toBe(32)

    vi.spyOn(document, 'createElement').mockImplementation(() => {
      throw new Error('canvas disabled')
    })
    expect(createDefaultColumnTextMeasure()('账户', DEFAULT_COLUMN_HEADER_FONT)).toBe(26)
  })
})

describe('clampAdaptiveColumnWidth / clampColumnWidthOverride 规范化', () => {
  it('自适应宽度夹 64–640、取整、非有限值回落下限', () => {
    expect(clampAdaptiveColumnWidth(Number.NaN)).toBe(64)
    expect(clampAdaptiveColumnWidth(Number.POSITIVE_INFINITY)).toBe(64)
    expect(clampAdaptiveColumnWidth(Number.NEGATIVE_INFINITY)).toBe(64)
    expect(clampAdaptiveColumnWidth(-100)).toBe(64)
    expect(clampAdaptiveColumnWidth(64)).toBe(64)
    expect(clampAdaptiveColumnWidth(640)).toBe(640)
    expect(clampAdaptiveColumnWidth(10_000)).toBe(640)
    expect(clampAdaptiveColumnWidth(120.6)).toBe(121)
    expect(clampAdaptiveColumnWidth(120.4)).toBe(120)
  })

  it('覆盖宽度夹 64–1200、取整、非有限值回落下限（不套自适应 640 上限）', () => {
    expect(clampColumnWidthOverride(Number.NaN)).toBe(64)
    expect(clampColumnWidthOverride(Number.POSITIVE_INFINITY)).toBe(64)
    expect(clampColumnWidthOverride(-1)).toBe(64)
    expect(clampColumnWidthOverride(64)).toBe(64)
    expect(clampColumnWidthOverride(640)).toBe(640)
    expect(clampColumnWidthOverride(1200)).toBe(1200)
    expect(clampColumnWidthOverride(10_000)).toBe(1200)
    expect(clampColumnWidthOverride(212.6)).toBe(213)
  })
})

describe('columnMinWidth / fixedColumnWidth', () => {
  it('列最小宽 = 显式声明的 minWidth（缺省 0）；列类型 kind 不参与', () => {
    expect(columnMinWidth(column({ key: 'a' }))).toBe(0)
    expect(columnMinWidth(column({ key: 'a', kind: 'code' }))).toBe(0)
    expect(columnMinWidth(column({ key: 'a', kind: 'time' }))).toBe(0)
    expect(columnMinWidth({ key: 'a', label: 'a' })).toBe(0)
    expect(columnMinWidth({ key: 'a', label: 'a', minWidth: 60 })).toBe(60)
    expect(columnMinWidth({ key: 'a', label: 'a', kind: 'integer', minWidth: 160 })).toBe(160)
    expect(columnMinWidth({ key: 'a', label: 'a', kind: 'code', minWidth: 40 })).toBe(40)
  })

  it('合法固定宽：有限且 > 0 → 取整；未声明 / NaN / 0 / 负数 = null', () => {
    expect(fixedColumnWidth({ key: 'a', label: 'a', fixedWidth: 24 })).toBe(24)
    expect(fixedColumnWidth({ key: 'a', label: 'a', fixedWidth: 42.6 })).toBe(43)
    expect(fixedColumnWidth({ key: 'a', label: 'a' })).toBeNull()
    expect(fixedColumnWidth({ key: 'a', label: 'a', fixedWidth: Number.NaN })).toBeNull()
    expect(fixedColumnWidth({ key: 'a', label: 'a', fixedWidth: 0 })).toBeNull()
    expect(fixedColumnWidth({ key: 'a', label: 'a', fixedWidth: -30 })).toBeNull()
  })
})

describe('adaptiveColumnWidth 默认宽度公式', () => {
  it('kind 无关：同一表头 / 行值下不同列类型得到相同宽度', () => {
    const kinds: readonly ColumnWidthKind[] = ['text', 'code', 'integer', 'real', 'date', 'time']
    for (const kind of kinds) {
      expect(adaptiveColumnWidth(
        column({ key: 'a', label: 'abcdefghij', kind }),
        ['x'.repeat(20)],
        { measureText: TEN_PER_CHAR },
      )).toBe(200 + 24)
    }
  })

  it('无行数据：只按表头 + 显式 minWidth；短表头夹到 64', () => {
    expect(adaptiveColumnWidth(column({ key: 'a', label: 'a', kind: 'text' }), [], { measureText: TEN_PER_CHAR })).toBe(64)
    expect(adaptiveColumnWidth(column({ key: 'b', label: 'b', kind: 'code' }), [], { measureText: TEN_PER_CHAR })).toBe(64)
    expect(adaptiveColumnWidth(column({ key: 'c', label: 'h'.repeat(20), kind: 'date' }), [], { measureText: TEN_PER_CHAR }))
      .toBe(200 + 24)
    expect(adaptiveColumnWidth(column({ key: 'd', label: 'a', kind: 'integer', minWidth: 180 }), [], { measureText: TEN_PER_CHAR }))
      .toBe(180 + 24)
  })

  it('表头参与：长表头把列撑宽（表头 20 字符 = 200 + 24）', () => {
    const wideLabel = adaptiveColumnWidth(
      column({ key: 'a', label: 'h'.repeat(20), kind: 'code' }),
      [],
      { measureText: TEN_PER_CHAR },
    )
    expect(wideLabel).toBe(200 + 24)
  })

  it('已加载行最宽值参与：超过表头时按行值 + 24', () => {
    const columnMeta = column({ key: 'a', label: '短', kind: 'code' })
    // '短' 10；行 'abcdefghij' 100 → max(10, 100) + 24
    expect(adaptiveColumnWidth(columnMeta, ['abcdefghij'], { measureText: TEN_PER_CHAR })).toBe(100 + 24)
    expect(adaptiveColumnWidth(columnMeta, ['a', 'x'.repeat(20), 'bx'], { measureText: TEN_PER_CHAR }))
      .toBe(200 + 24)
  })

  it('数组单元格按行取最宽（不累加）', () => {
    const columnMeta = column({ key: 'a', label: '状态', kind: 'integer' })
    const values: ColumnCellText[] = [['已登录', '结算单未确认'], ['未启动']]
    // 表头 '状态' 20；最宽行 = '结算单未确认' 6 字符 = 60 → max(20, 60) + 24
    expect(adaptiveColumnWidth(columnMeta, values, { measureText: TEN_PER_CHAR }))
      .toBe(60 + 24)
    // 行内一行超过表头时按最宽行
    expect(adaptiveColumnWidth(columnMeta, [['abc', 'x'.repeat(20)]], { measureText: TEN_PER_CHAR }))
      .toBe(200 + 24)
  })

  it('超 640 封顶 640（表头 / 行值都受自适应上限约束）', () => {
    const columnMeta = column({ key: 'a', label: 'h'.repeat(200), kind: 'text' })
    expect(adaptiveColumnWidth(columnMeta, [], { measureText: TEN_PER_CHAR })).toBe(640)
    expect(adaptiveColumnWidth(column({ key: 'b', label: 'b' }), ['x'.repeat(200)], { measureText: TEN_PER_CHAR }))
      .toBe(640)
    // 接近上限：610 + 24 = 634 不触发封顶
    expect(adaptiveColumnWidth(column({ key: 'c', label: 'c' }), ['x'.repeat(61)], { measureText: TEN_PER_CHAR }))
      .toBe(610 + 24)
  })

  it('extraHeaderWidth 参与表头宽（如数据浏览器主键徽标 28px）', () => {
    const base = column({ key: 'a', label: 'h'.repeat(10), kind: 'code' })
    const plain = adaptiveColumnWidth(base, [], { measureText: TEN_PER_CHAR })
    const withBadge = adaptiveColumnWidth({ ...base, extraHeaderWidth: 28 }, [], { measureText: TEN_PER_CHAR })
    expect(plain).toBe(100 + 24)
    expect(withBadge).toBe(100 + 28 + 24)
  })

  it('显式 minWidth 抬高内容宽；它是唯一最小宽来源（kind 不参与取大）', () => {
    const columnMeta = column({ key: 'a', label: 'a', kind: 'integer', minWidth: 180 })
    expect(adaptiveColumnWidth(columnMeta, [], { measureText: TEN_PER_CHAR })).toBe(180 + 24)
    // minWidth 小于表头 / 行值时不影响内容宽
    expect(adaptiveColumnWidth(
      column({ key: 'b', label: 'h'.repeat(20), kind: 'code', minWidth: 40 }),
      [],
      { measureText: TEN_PER_CHAR },
    )).toBe(200 + 24)
    // 显式 minWidth 40 + 24 = 64：只由 minWidth 托底
    expect(adaptiveColumnWidth(
      column({ key: 'c', label: 'a', kind: 'integer', minWidth: 40 }),
      [],
      { measureText: TEN_PER_CHAR },
    )).toBe(64)
  })

  it('horizontalPadding 可覆盖内边距（原生 .ds-table 20px）：表头 / 行宽与截断判定同源', () => {
    const columnMeta = column({ key: 'a', label: '短', kind: 'text', minWidth: 100 })
    expect(adaptiveColumnWidth(columnMeta, [], { measureText: TEN_PER_CHAR, horizontalPadding: 20 }))
      .toBe(100 + 20)
    // 缺省 24
    expect(adaptiveColumnWidth(columnMeta, [], { measureText: TEN_PER_CHAR })).toBe(100 + 24)
    expect(adaptiveColumnWidth(columnMeta, ['x'.repeat(40)], {
      measureText: TEN_PER_CHAR,
      horizontalPadding: 20,
    })).toBe(400 + 20)
    // 截断判定沿用同一内边距：width 100 - 20 = 80，8 字符 80 不截断
    expect(columnTextTruncated('x'.repeat(8), 100, { measureText: TEN_PER_CHAR, horizontalPadding: 20 }))
      .toBe(false)
    expect(columnTextTruncated('x'.repeat(9), 100, { measureText: TEN_PER_CHAR, horizontalPadding: 20 }))
      .toBe(true)
    // 缺省仍 24：width 100 - 24 = 76，8 字符 80 截断
    expect(columnTextTruncated('x'.repeat(8), 100, { measureText: TEN_PER_CHAR })).toBe(true)
  })

  it('默认列宽向上取整：小数测宽在默认宽度下不产生「未截断却挂 title」边界（#1180）', () => {
    // 真实浏览器 canvas 测宽可能带小数（如 137.27px）：round 成 157 时可用宽 = 137 < 137.27，
    // 列在默认宽度下并未截断却被 columnTextTruncated 判成截断。向上取整到 158 后可用宽 138 ≥ 137.27。
    const fractional: ColumnTextMeasure = () => 137.27
    const columnMeta = column({ key: 't', label: 't', kind: 'time' })
    const width = adaptiveColumnWidth(columnMeta, ['x'], {
      measureText: fractional,
      horizontalPadding: 20,
    })
    expect(width).toBe(158)
    expect(columnTextTruncated('x', width, { measureText: fractional, horizontalPadding: 20 })).toBe(false)
    // 整数测宽（jsdom 估算回落）行为不变
    expect(adaptiveColumnWidth(column({ key: 'i', label: 'i', kind: 'time' }), ['abcdefghij'], {
      measureText: TEN_PER_CHAR,
      horizontalPadding: 20,
    })).toBe(100 + 20)
  })

  it('固定宽列：直接返回固定宽（只取整、不夹 64–640、不参与自适应）', () => {
    const fixed = column({ key: 'select', label: '选择', kind: 'code', fixedWidth: 24 })
    expect(adaptiveColumnWidth(fixed, ['x'.repeat(200)], { measureText: TEN_PER_CHAR })).toBe(24)
    const wideFixed = column({ key: 'core', label: '合约代码', kind: 'text', fixedWidth: 900 })
    expect(adaptiveColumnWidth(wideFixed, [], { measureText: TEN_PER_CHAR })).toBe(900)
    expect(adaptiveColumnWidth({ ...fixed, fixedWidth: 36.6 }, [], { measureText: TEN_PER_CHAR })).toBe(37)
    // 非法固定宽（NaN）回退普通自适应公式：label '选择' 20 + 24 → 44 → 夹到 64
    expect(adaptiveColumnWidth({ ...fixed, fixedWidth: Number.NaN }, [], { measureText: TEN_PER_CHAR }))
      .toBe(64)
  })

  it('测量接收表头 / 单元格字体（默认取仪表盘字体；可覆盖）', () => {
    const calls: Array<{ text: string; font: string }> = []
    const measure: ColumnTextMeasure = (text, font) => {
      calls.push({ text, font })
      return text.length * 10
    }
    const columnMeta = column({ key: 'a', label: '表头', kind: 'integer' })
    adaptiveColumnWidth(columnMeta, ['值', ['行一', '行二']], { measureText: measure })
    expect(calls).toEqual([
      { text: '表头', font: DEFAULT_COLUMN_HEADER_FONT },
      { text: '值', font: DEFAULT_COLUMN_CELL_FONT },
      { text: '行一', font: DEFAULT_COLUMN_CELL_FONT },
      { text: '行二', font: DEFAULT_COLUMN_CELL_FONT },
    ])

    calls.length = 0
    adaptiveColumnWidth(columnMeta, [], {
      measureText: measure,
      headerFont: 'header-font',
      cellFont: 'cell-font',
    })
    expect(calls).toEqual([{ text: '表头', font: 'header-font' }])
  })

  it('缺省测量（jsdom 估算回落）与独立估算 oracle 一致', () => {
    const columnMeta = column({ key: 'a', label: '账户', kind: 'code' })
    // 表头 '账户' = 26；行值 'acc_a' 40 / '超长账户名' 65 → max(26, 40, 65) + 24 = 89
    expect(adaptiveColumnWidth(columnMeta, ['acc_a', '超长账户名'])).toBe(89)
    // 行值 'x'.repeat(80) = 640 → 640 + 24 = 664 → 封顶 640
    expect(adaptiveColumnWidth(columnMeta, ['x'.repeat(80)])).toBe(640)
  })
})

describe('computeAdaptiveColumnWidths 批量计算（只按传入的已加载行集合）', () => {
  const columns: readonly TestColumn[] = [
    { key: 'date', label: '日期', kind: 'date' },
    { key: 'account', label: '账户', kind: 'code' },
    { key: 'select', label: '选择', kind: 'code', fixedWidth: 24 },
  ]
  const rows: readonly TestRow[] = [
    { id: 1, cells: { date: '2026-12-27', account: 'acc_a' } },
    { id: 2, cells: { date: '2026-12-28', account: 'x'.repeat(20) } },
  ]

  it('逐列取该列最宽值并套用自适应公式；固定宽列输出固定宽', () => {
    const widths = computeAdaptiveColumnWidths(columns, rows, (row, col) => row.cells[col.key] ?? '', {
      measureText: TEN_PER_CHAR,
    })
    expect([...widths.keys()]).toEqual(['date', 'account', 'select'])
    // date: 表头 '日期' 20；行 '2026-12-27' 10 字符 = 100 → 100 + 24
    expect(widths.get('date')).toBe(100 + 24)
    // account: 表头 20；行 20 字符 = 200 → 200 + 24
    expect(widths.get('account')).toBe(200 + 24)
    expect(widths.get('select')).toBe(24)
  })

  it('只按传入行集合：传入子集时只取子集的最宽值（不按可见行 / 全量行）', () => {
    const subset: readonly TestRow[] = [rows[0]!]
    const subsetWidths = computeAdaptiveColumnWidths(columns, subset, (row, col) => row.cells[col.key] ?? '', {
      measureText: TEN_PER_CHAR,
    })
    // 表头 '账户' 20；子集行 'acc_a' 5 字符 = 50 → 50 + 24
    expect(subsetWidths.get('account')).toBe(50 + 24)
    const emptyWidths = computeAdaptiveColumnWidths<TestColumn, TestRow>(
      columns,
      [],
      (row, col) => row.cells[col.key] ?? '',
      { measureText: TEN_PER_CHAR },
    )
    // 无行数据：只按表头（20）+ 24 → 44 → 夹到 64
    expect(emptyWidths.get('account')).toBe(64)
    expect(emptyWidths.get('date')).toBe(64)
  })

  it('cellText 收到 (row, column) 并以列元数据测量（列集合变化 → 结果随之变化）', () => {
    const calls: Array<[number, string]> = []
    const widths = computeAdaptiveColumnWidths(columns, rows, (row, col) => {
      calls.push([row.id, col.key])
      return col.key === 'account' ? `acct-${row.id}` : ''
    }, { measureText: TEN_PER_CHAR })
    expect(calls).toHaveLength(rows.length * columns.length)
    // 列优先：逐列把已加载行喂给 cellText（每列取自己的最宽值）
    expect(calls).toEqual([
      [1, 'date'], [2, 'date'],
      [1, 'account'], [2, 'account'],
      [1, 'select'], [2, 'select'],
    ])
    // 表头 20；'acct-1' 6 字符 = 60 → 60 + 24
    expect(widths.get('account')).toBe(60 + 24)

    const longerColumns: readonly TestColumn[] = [
      ...columns,
      { key: 'extra', label: '附加列', kind: 'text' },
    ]
    const longer = computeAdaptiveColumnWidths(longerColumns, rows, () => '', { measureText: TEN_PER_CHAR })
    // 表头 '附加列' 30 + 24 = 54 → 夹到 64
    expect(longer.get('extra')).toBe(64)
  })
})

// #1304：列级 `cellFont`（按列实际渲染字体测量 / 截断同源）。浏览器 canvas 按字体测宽；500 字重
// 的核心首列若仍按 400 测宽会偏窄、实际已省略却判成未截断而漏挂 `title`——这里用字重敏感
// oracle（500 15px 每字符 12px / 400 15px 每字符 8px）钉住测宽与截断两条路径同源。
describe('列级 cellFont 测宽与截断同源（#1304）', () => {
  const fontSensitive: ColumnTextMeasure = (text, font) => (
    text.length * (font.startsWith('500 15px') ? 12 : 8)
  )

  it('adaptiveColumnWidth：列元数据 cellFont 优先于 options.cellFont 与默认；500 字重列宽于 400 列', () => {
    const strongColumn = column({
      key: 'instrument', label: '合约代码', kind: 'code', cellFont: '500 15px Test',
    })
    const normalColumn = column({ key: 'source', label: '来源', kind: 'text' })
    const text = 'x'.repeat(52)
    // 52 字符：500 → 624 + 24 → 封顶 640；400 → 416 + 24 = 440
    expect(adaptiveColumnWidth(strongColumn, [text], {
      measureText: fontSensitive, cellFont: '400 15px Test',
    })).toBe(640)
    expect(adaptiveColumnWidth(normalColumn, [text], {
      measureText: fontSensitive, cellFont: '400 15px Test',
    })).toBe(440)

    const fonts: string[] = []
    adaptiveColumnWidth(strongColumn, ['x'], {
      measureText: (input, font) => {
        fonts.push(font)
        return fontSensitive(input, font)
      },
      cellFont: '400 15px Test',
    })
    // 表头仍按表头字体，行值按列自己的 500 字体（不是 options 的 400）
    expect(fonts).toEqual([DEFAULT_COLUMN_HEADER_FONT, '500 15px Test'])
  })

  it('computeAdaptiveColumnWidths：同一表内 500 核心列与 400 普通列逐列取各自字体', () => {
    const strongColumn = column({
      key: 'instrument', label: '合约', kind: 'code', cellFont: '500 15px Test',
    })
    const normalColumn = column({ key: 'source', label: '来源', kind: 'text' })
    const columns: readonly TestColumn[] = [strongColumn, normalColumn]
    const rows: readonly TestRow[] = [{
      id: 1,
      cells: { instrument: 'x'.repeat(52), source: 'x'.repeat(52) },
    }]
    const widths = computeAdaptiveColumnWidths(columns, rows, (row, col) => row.cells[col.key] ?? '', {
      measureText: fontSensitive,
      cellFont: '400 15px Test',
    })
    expect(widths.get('instrument')).toBe(640)
    expect(widths.get('source')).toBe(440)
  })

  it('columnTextTruncated：按列 cellFont 判定（400 下恰好放下、500 下截断）；无 column 时沿用 options.cellFont', () => {
    const strongColumn: ColumnWidthMetadata = {
      key: 'instrument', label: '合约代码', cellFont: '500 15px Test',
    }
    const normalColumn: ColumnWidthMetadata = { key: 'source', label: '来源' }
    // 宽 124 → 可用内容宽 100；9 字符 400=72（不截断）/ 500=108（截断）
    expect(columnTextTruncated('x'.repeat(9), 124, { measureText: fontSensitive, column: normalColumn }))
      .toBe(false)
    expect(columnTextTruncated('x'.repeat(9), 124, { measureText: fontSensitive, column: strongColumn }))
      .toBe(true)
    // 旧调用点（不传 column）继续走 options.cellFont / 默认
    expect(columnTextTruncated('x'.repeat(9), 124, { measureText: fontSensitive, cellFont: '500 15px Test' }))
      .toBe(true)
    expect(columnTextTruncated('x'.repeat(9), 124, { measureText: fontSensitive, column: normalColumn, cellFont: '500 15px Test' }))
      .toBe(true)
  })
})

describe('resolveColumnWidth 优先级与范围', () => {
  const plain = column({ key: 'price', label: '价格', kind: 'real' })
  const fixed = column({ key: 'select', label: '选择', kind: 'code', fixedWidth: 24 })

  it('固定宽 > 覆盖 > 自适应', () => {
    expect(resolveColumnWidth(fixed, 300, 136)).toBe(24)
    expect(resolveColumnWidth(fixed, undefined, 136)).toBe(24)
    expect(resolveColumnWidth(plain, 300, 136)).toBe(300)
    expect(resolveColumnWidth(plain, undefined, 136)).toBe(136)
  })

  it('覆盖值 clamp 64–1200；自适应值原样返回', () => {
    expect(resolveColumnWidth(plain, 10, 136)).toBe(64)
    expect(resolveColumnWidth(plain, 5000, 136)).toBe(1200)
    expect(resolveColumnWidth(plain, Number.NaN, 136)).toBe(64)
    expect(resolveColumnWidth(plain, undefined, 640)).toBe(640)
    // 固定宽 900 也不被覆盖上限夹断（固定宽是声明值不是覆盖值）
    expect(resolveColumnWidth({ ...fixed, fixedWidth: 900 }, 100, 50)).toBe(900)
  })
})

describe('columnTextTruncated 截断判定', () => {
  const opts = { measureText: TEN_PER_CHAR }

  it('测宽 > 可用内容宽（width - 24）才截断；恰好放下不截断', () => {
    // width 124 → 可用内容宽 100；10 字符恰好 100 → 不截断；11 字符 110 → 截断
    expect(columnTextTruncated('x'.repeat(10), 124, opts)).toBe(false)
    expect(columnTextTruncated('x'.repeat(11), 124, opts)).toBe(true)
    // 覆盖窄到 64 → 可用内容宽 40：5 字符 50 → 截断；4 字符 40 → 不截断
    expect(columnTextTruncated('x'.repeat(5), 64, opts)).toBe(true)
    expect(columnTextTruncated('x'.repeat(4), 64, opts)).toBe(false)
    // 超 640 封顶的列：宽 640 → 可用内容宽 616；62 字符 620 → 截断
    expect(columnTextTruncated('x'.repeat(61), 640, opts)).toBe(false)
    expect(columnTextTruncated('x'.repeat(62), 640, opts)).toBe(true)
  })

  it('数组按行取最宽判定', () => {
    expect(columnTextTruncated(['abc', 'x'.repeat(11)], 124, opts)).toBe(true)
    expect(columnTextTruncated(['abc', 'x'.repeat(10)], 124, opts)).toBe(false)
    expect(columnTextTruncated([], 124, opts)).toBe(false)
  })

  it('空文本恒不截断（空串 / 空数组 / 全空行）', () => {
    expect(columnTextTruncated('', 64, opts)).toBe(false)
    expect(columnTextTruncated([], 64, opts)).toBe(false)
    expect(columnTextTruncated(['', ''], 64, opts)).toBe(false)
  })

  it('缺省测量（jsdom 估算回落）：ASCII 8px / 全角 13px', () => {
    // 宽 124 → 可用 100：13 个 ASCII 字符 104 → 截断；12 个 96 → 不截断
    expect(columnTextTruncated('a'.repeat(13), 124)).toBe(true)
    expect(columnTextTruncated('a'.repeat(12), 124)).toBe(false)
    // 8 个全角字符 104 → 截断；7 个 91 → 不截断
    expect(columnTextTruncated('账'.repeat(8), 124)).toBe(true)
    expect(columnTextTruncated('账'.repeat(7), 124)).toBe(false)
  })

  it('接受注入的单元格字体（传给测量函数）', () => {
    const measure = vi.fn((_text: string, _font: string) => 50)
    columnTextTruncated('abc', 100, { measureText: measure, cellFont: 'custom-cell-font' })
    expect(measure).toHaveBeenCalledWith('abc', 'custom-cell-font')
  })
})

// ===== 受控 composable（useColumnWidths）：拖拽 / 键盘 / 单列与全部重置 / 自适应重算 =====

describe('useColumnWidths 共享列宽 composable', () => {
  const COLUMNS: readonly TestColumn[] = [
    { key: 'date', label: '日期', kind: 'date' },
    { key: 'price', label: '价格', kind: 'real' },
    { key: 'select', label: '选择', kind: 'code', fixedWidth: 24 },
  ]
  const ROWS: readonly TestRow[] = [
    { id: 1, cells: { price: '1' } },
    { id: 2, cells: { price: '2' } },
  ]

  interface SetupOptions {
    columns?: Ref<readonly TestColumn[]>
    rows?: Ref<readonly TestRow[]>
    initial?: Record<string, number>
  }

  function setup(options: SetupOptions = {}) {
    const overrides = ref<Record<string, number>>(options.initial ?? {})
    const commits: Array<{ next: Record<string, number>; persist: boolean }> = []
    const columnsRef = options.columns ?? ref<readonly TestColumn[]>(COLUMNS)
    const rowsRef = options.rows ?? ref<readonly TestRow[]>(ROWS)
    const controller = useColumnWidths<TestColumn, TestRow>({
      columns: columnsRef,
      loadedRows: rowsRef,
      cellText: (row, column) => row.cells[column.key] ?? '',
      measureText: TEN_PER_CHAR,
      overrides: () => overrides.value,
      commitWidths: (next, persist) => {
        commits.push({ next, persist })
        overrides.value = next
      },
    })
    return { controller, overrides, commits, columnsRef, rowsRef }
  }

  function mouseDown(clientX = 100, button = 0): MouseEvent {
    return new MouseEvent('mousedown', { clientX, button, bubbles: true, cancelable: true })
  }

  function keydown(key: string): KeyboardEvent {
    return new KeyboardEvent('keydown', { key, bubbles: true, cancelable: true })
  }

  it('自适应宽度按 columns + loadedRows 计算一次；computed 结果随行 / 列变化重算', () => {
    const { controller, rowsRef, columnsRef } = setup()
    // date 表头 '日期' 20 + 24 = 44 → 夹到 64（无 date 行值）
    expect(controller.adaptiveWidthOf(COLUMNS[0]!)).toBe(64)
    // price 表头 '价格' 20；行值 '1' / '2' 均 10 → 20 + 24 = 44 → 夹到 64
    expect(controller.adaptiveWidthOf(COLUMNS[1]!)).toBe(64)
    expect(controller.adaptiveWidths.value.get('select')).toBe(24)

    // 新数据到达：更长的 price 值把自适应该列撑宽
    rowsRef.value = [{ id: 1, cells: { price: 'x'.repeat(30) } }]
    expect(controller.adaptiveWidthOf(COLUMNS[1]!)).toBe(300 + 24)

    // 列集合变化：新增列 / 标签变长时重算
    columnsRef.value = [...COLUMNS, { key: 'extra', label: '附加', kind: 'text' }]
    expect(controller.adaptiveWidths.value.get('extra')).toBe(64)
  })

  it('columnWidthOf：覆盖优先于自适应，固定宽列压过覆盖', () => {
    const { controller } = setup({ initial: { price: 260, select: 300 } })
    expect(controller.columnWidthOf(COLUMNS[1]!)).toBe(260)
    expect(controller.adaptiveWidthOf(COLUMNS[1]!)).toBe(64)
    // 固定宽列忽略覆盖
    expect(controller.columnWidthOf(COLUMNS[2]!)).toBe(24)
    expect(controller.hasOverrides.value).toBe(true)
  })

  it('非左键 / 固定宽列不开始拖拽；左键拖拽 mousedown preventDefault + stopPropagation', () => {
    const { controller, commits } = setup()
    const price = COLUMNS[1]!

    const rightClick = mouseDown(100, 2)
    controller.startResize(rightClick, price)
    expect(controller.isResizing.value).toBe(false)
    expect(rightClick.defaultPrevented).toBe(false)

    const fixedEvent = mouseDown(100, 0)
    controller.startResize(fixedEvent, COLUMNS[2]!)
    expect(controller.isResizing.value).toBe(false)
    expect(fixedEvent.defaultPrevented).toBe(false)

    const leftEvent = mouseDown(100, 0)
    controller.startResize(leftEvent, price)
    expect(controller.isResizing.value).toBe(true)
    expect(leftEvent.defaultPrevented).toBe(true)
    expect(leftEvent.cancelBubble).toBe(true)
    controller.dispose()
    expect(commits).toEqual([])
  })

  it('拖动中只更新内存（persist=false）且宽度 clamp 64–1200；松手落盘 persist=true', () => {
    const { controller, overrides, commits } = setup()
    const price = COLUMNS[1]!
    const start = controller.columnWidthOf(price) // 64
    controller.startResize(mouseDown(100), price)

    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    expect(controller.columnWidthOf(price)).toBe(start + 60)
    expect(overrides.value).toEqual({ price: start + 60 })
    expect(commits).toEqual([{ next: { price: start + 60 }, persist: false }])

    // 拖拉到两端：clamp 64–1200
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: -10_000 }))
    expect(controller.columnWidthOf(price)).toBe(64)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 10_000 }))
    expect(controller.columnWidthOf(price)).toBe(1200)

    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(controller.isResizing.value).toBe(false)
    expect(commits[commits.length - 1]).toEqual({ next: { price: 1200 }, persist: true })
    // 松手后解除监听：后续 mousemove 不再改宽
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 170 }))
    expect(controller.columnWidthOf(price)).toBe(1200)
  })

  it('纯点击（无移动且原本无覆盖）不落盘；已覆盖的列纯点击松手仍提交一次', () => {
    const { controller, overrides, commits } = setup()
    const price = COLUMNS[1]!
    controller.startResize(mouseDown(100), price)
    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(commits).toEqual([])
    expect(overrides.value).toEqual({})

    const withInitial = setup({ initial: { price: 200 } })
    withInitial.controller.startResize(mouseDown(100), COLUMNS[1]!)
    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(withInitial.commits).toEqual([{ next: { price: 200 }, persist: true }])
  })

  it('键盘 ArrowRight / ArrowLeft ±16px 立即 persist；其它键与固定宽列返回 false', () => {
    const { controller, commits } = setup()
    const price = COLUMNS[1]!
    const start = controller.columnWidthOf(price) // 64

    const right = keydown('ArrowRight')
    expect(controller.nudgeWidth(right, price)).toBe(true)
    expect(right.defaultPrevented).toBe(true)
    expect(controller.columnWidthOf(price)).toBe(start + 16)
    expect(commits[commits.length - 1]).toEqual({ next: { price: start + 16 }, persist: true })

    const left = keydown('ArrowLeft')
    expect(controller.nudgeWidth(left, price)).toBe(true)
    expect(controller.columnWidthOf(price)).toBe(start)
    expect(commits).toHaveLength(2)

    const up = keydown('ArrowUp')
    expect(controller.nudgeWidth(up, price)).toBe(false)
    expect(up.defaultPrevented).toBe(false)
    expect(commits).toHaveLength(2)

    // 固定宽列：不消费、不写覆盖
    const fixedKey = keydown('ArrowRight')
    expect(controller.nudgeWidth(fixedKey, COLUMNS[2]!)).toBe(false)
    expect(commits).toHaveLength(2)
    expect(controller.columnWidthOf(COLUMNS[2]!)).toBe(24)
  })

  it('键盘微调到边界夹在 64 / 1200（从自适应起点）', () => {
    const { controller } = setup({ initial: { price: 64 } })
    controller.nudgeWidth(keydown('ArrowLeft'), COLUMNS[1]!)
    expect(controller.columnWidthOf(COLUMNS[1]!)).toBe(64)
    const { controller: wide } = setup({ initial: { price: 1200 } })
    wide.nudgeWidth(keydown('ArrowRight'), COLUMNS[1]!)
    expect(wide.columnWidthOf(COLUMNS[1]!)).toBe(1200)
  })

  it('resetWidth 只清单列并保留其它覆盖；无覆盖时 no-op', () => {
    const { controller, overrides, commits } = setup({ initial: { price: 200, date: 160 } })
    controller.resetWidth(COLUMNS[1]!)
    expect(overrides.value).toEqual({ date: 160 })
    expect(commits).toEqual([{ next: { date: 160 }, persist: true }])
    expect(controller.columnWidthOf(COLUMNS[1]!)).toBe(64)

    commits.length = 0
    controller.resetWidth(COLUMNS[1]!)
    expect(commits).toEqual([])
    expect(overrides.value).toEqual({ date: 160 })
  })

  it('resetWidths 清空全部覆盖并 persist；本来无覆盖时 no-op', () => {
    const { controller, overrides, commits } = setup({ initial: { price: 200, date: 160 } })
    controller.resetWidths()
    expect(overrides.value).toEqual({})
    expect(commits).toEqual([{ next: {}, persist: true }])
    expect(controller.hasOverrides.value).toBe(false)

    commits.length = 0
    controller.resetWidths()
    expect(commits).toEqual([])
  })

  it('dispose 结束半途拖拽并解除 window 监听', () => {
    const { controller, overrides } = setup()
    const price = COLUMNS[1]!
    controller.startResize(mouseDown(100), price)
    expect(controller.isResizing.value).toBe(true)
    controller.dispose()
    expect(controller.isResizing.value).toBe(false)
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 400 }))
    expect(overrides.value).toEqual({})
  })
})
