import { describe, it, expect, vi } from 'vitest'
import { ref } from 'vue'
import {
  CSV_BOM,
  EXPORT_PAGE_SIZE,
  ExportCancelledError,
  collectPagedRows,
  csvText,
  degradedReasonText,
  escapeCsvField,
  escapeTsvField,
  exportColumnsFromTable,
  exportFilename,
  tsvText,
  useRowSelection,
  useTableExport,
} from '../tableExport'
import type { ExportColumn, ExportPage, ExportPageQuery, ExportRunContext } from '../tableExport'

// #740：交易数据页导出/复制的纯函数与通用 composable 判据（先例 sysmonHistoryCsv.spec.ts）。
interface Row { id: number; name: string; price: number | null }

const COLUMNS: ExportColumn<Row>[] = [
  { label: '编号', value: row => String(row.id) },
  { label: '名称', value: row => row.name },
  { label: '价格', value: row => (row.price === null ? null : row.price.toFixed(2)) },
]

const ROWS: Row[] = [
  { id: 1, name: 'rb2601', price: 3512.5 },
  { id: 2, name: '含,逗号', price: null },
]

/** 固定文件名时间戳用（本地时间，避免依赖运行机时区偏移之外的东西） */
const FIXED_NOW = new Date(2026, 11, 10, 8, 5, 9)

function page(items: Row[], nextCursor: string | null): ExportPage<Row> {
  return { items, next_cursor: nextCursor }
}

function runContext(overrides: Partial<ExportRunContext> = {}): ExportRunContext {
  return { reportRows: vi.fn(), isCancelled: () => false, ...overrides }
}

/** composable 依赖替身：全部可观测，不依赖真实定时器/剪贴板/DOM */
function deps() {
  return {
    download: vi.fn(),
    copy: vi.fn(async (_text: string) => true),
    // 成功/取消回执不再走 toast（ADR 0080 决策 4），端口只剩失败通道 error
    toast: { error: vi.fn() },
    now: () => FIXED_NOW,
  }
}

describe('escapeCsvField / csvText（#740：RFC 4180 + CRLF + Excel BOM）', () => {
  it('普通字段不加引号；逗号 / 双引号 / 换行时双引号包裹且内部双引号翻倍', () => {
    expect(escapeCsvField('plain')).toBe('plain')
    expect(escapeCsvField('a,b')).toBe('"a,b"')
    expect(escapeCsvField('a"b')).toBe('"a""b"')
    expect(escapeCsvField('a\nb')).toBe('"a\nb"')
    expect(escapeCsvField('a\r\nb')).toBe('"a\r\nb"')
    // 既有先例（sysmonHistoryCsv）的同一口径：竖线等其它字符不触发包裹
    expect(escapeCsvField('a|b')).toBe('a|b')
  })

  it('表头用页面中文标签，BOM 前缀 + 表头 + 每行 CRLF 结尾', () => {
    const csv = csvText(COLUMNS, ROWS)
    expect(csv.startsWith(CSV_BOM)).toBe(true)
    const lines = csv.slice(CSV_BOM.length).split('\r\n')
    expect(lines[0]).toBe('编号,名称,价格')
    expect(lines[1]).toBe('1,rb2601,3512.50')
    // 逗号字段被包裹；null 导出为空字段（不写 0）
    expect(lines[2]).toBe('2,"含,逗号",')
    expect(lines[3]).toBe('')
    expect(csv).not.toContain(',0,')
  })

  it('行数与输入一致（不丢行、不合并行）；空序列只导出表头', () => {
    const many = csvText(COLUMNS, Array.from({ length: 5 }, (_, i) => ({
      id: i, name: `n${i}`, price: i,
    })))
    expect(many.slice(CSV_BOM.length).split('\r\n').filter(Boolean)).toHaveLength(6)
    const empty = csvText(COLUMNS, [])
    expect(empty).toBe(`${CSV_BOM}编号,名称,价格\r\n`)
  })

  it('单元格内含 CRLF 时整体被引号包裹，不破坏行数', () => {
    const csv = csvText(COLUMNS, [{ id: 1, name: 'a\r\nb', price: null }])
    // 行数由解析器决定，这里断言原始形态：换行被包裹在引号里
    expect(csv).toContain('"a\r\nb"')
  })
})

describe('exportColumnsFromTable（#740 / #854：CSV 列 = 列状态对象的生效顺序，恒为全列）', () => {
  const tableColumns = [
    { key: 'id', label: '编号' },
    { key: 'name', label: '名称' },
  ]

  it('表头直接取页面列标签，取值按 key 绑定（不写第二份中文标签）', () => {
    const columns = exportColumnsFromTable(tableColumns, {
      id: (row: Row) => String(row.id),
      name: (row: Row) => row.name,
    })
    expect(columns.map(column => column.label)).toEqual(['编号', '名称'])
    expect(columns.map(column => column.value(ROWS[0]!))).toEqual(['1', 'rb2601'])
  })

  it('列顺序 = 传入列数组的顺序（生效顺序由列状态对象给出，本函数不自行排序）', () => {
    const reordered = [
      { key: 'name', label: '名称' },
      { key: 'id', label: '编号' },
    ]
    const columns = exportColumnsFromTable(reordered, {
      id: (row: Row) => String(row.id),
      name: (row: Row) => row.name,
    })
    expect(columns.map(column => column.label)).toEqual(['名称', '编号'])
    // CSV / TSV 表头跟随同一份顺序；隐藏列由调用方照常传入（导出恒全列，不读显隐）
    const csvHeader = csvText(columns, [ROWS[0]!]).replace(/^\uFEFF/, '').split('\r\n')[0]
    expect(csvHeader).toBe('名称,编号')
    expect(tsvText(columns, [ROWS[0]!]).split('\r\n')[0]).toBe('名称\t编号')
  })

  it('列缺取值函数 = 编程错误，当场抛错（不静默导出一列空字段）', () => {
    expect(() => exportColumnsFromTable(tableColumns, {
      id: (row: Row) => String(row.id),
    })).toThrow('missing export cell for column: name')
  })
})

describe('degradedReasonText（#740：降级文案唯一映射）', () => {
  it('rest §2.9.8 五码映射为可读中文（不带「正在重试」——导出失败不会自动重试）', () => {
    expect(degradedReasonText('busy')).toBe('交易库繁忙')
    expect(degradedReasonText('not_found')).toBe('交易库尚未建立')
    expect(degradedReasonText('schema_mismatch')).toBe('交易库版本与当前程序不符')
  })

  it('空/未知码回落「未知原因」，不把机器码丢给用户', () => {
    expect(degradedReasonText(null)).toBe('未知原因')
    expect(degradedReasonText('')).toBe('未知原因')
    expect(degradedReasonText('some_future_code')).toBe('未知原因')
  })
})

describe('useRowSelection（#740：四个列表 tab 共用的行选择状态机）', () => {
  function selectable() {
    const rows = ref<Row[]>([...ROWS, { id: 3, name: 'ag2601', price: 2 }])
    const selection = useRowSelection<Row>(() => rows.value, row => String(row.id))
    return { rows, selection }
  }

  it('单行切换 / 全选 / 取消全选 / 清空，及 allSelected、someSelected 判定', () => {
    const { selection } = selectable()
    expect(selection.allSelected.value).toBe(false)
    expect(selection.someSelected.value).toBe(false)
    expect(selection.selectedRows.value).toEqual([])

    selection.toggleRowSelection(ROWS[0]!)
    expect(selection.selectedRows.value.map(row => row.id)).toEqual([1])
    expect(selection.someSelected.value).toBe(true)

    selection.toggleSelectAll()
    expect(selection.selectedRows.value).toHaveLength(3)
    expect(selection.allSelected.value).toBe(true)
    expect(selection.someSelected.value).toBe(false)

    selection.toggleSelectAll()
    expect(selection.selectedRows.value).toEqual([])

    selection.toggleRowSelection(ROWS[1]!)
    selection.clearSelection()
    expect(selection.selectedRows.value).toEqual([])
    expect(selection.selectedKeys.value.size).toBe(0)
  })

  it('行源变化后按业务键重新求交（已消失的旧选择不再计入）', () => {
    const { rows, selection } = selectable()
    selection.toggleSelectAll()
    expect(selection.selectedRows.value).toHaveLength(3)
    rows.value = [ROWS[0]!]
    expect(selection.selectedRows.value.map(row => row.id)).toEqual([1])
    expect(selection.allSelected.value).toBe(true)
  })

  it('空行源时 allSelected 为 false（表头复选框不显示为全选）', () => {
    const selection = useRowSelection<Row>(() => [], row => String(row.id))
    expect(selection.allSelected.value).toBe(false)
    selection.toggleSelectAll()
    expect(selection.selectedKeys.value.size).toBe(0)
  })
})

describe('escapeTsvField / tsvText（#740：复制选中行，可直接粘进 Excel）', () => {
  it('制表 / 换行替换为空格（粘贴后不破坏表格结构），其它字段原样', () => {
    expect(escapeTsvField('plain')).toBe('plain')
    expect(escapeTsvField('a\tb')).toBe('a b')
    expect(escapeTsvField('a\nb')).toBe('a b')
    expect(escapeTsvField('a\r\nb')).toBe('a b')
    // 逗号不是 TSV 分隔符：不得替换（与 CSV 转义口径不同）
    expect(escapeTsvField('a,b')).toBe('a,b')
  })

  it('带表头、以制表分隔、CRLF 行尾；空行序列返回空串（调用方据此禁用按钮）', () => {
    expect(tsvText(COLUMNS, [])).toBe('')
    const tsv = tsvText(COLUMNS, ROWS)
    expect(tsv.split('\r\n')).toEqual([
      '编号\t名称\t价格',
      '1\trb2601\t3512.50',
      '2\t含,逗号\t',
    ])
  })
})

describe('exportFilename（#740：{tab名}-{交易日}-{时间戳}.csv）', () => {
  it('中文 tab 名 + 交易日 + 本地时间戳', () => {
    expect(exportFilename('委托', '20261009', FIXED_NOW)).toBe(
      '委托-20261009-20261210-080509.csv',
    )
    expect(exportFilename('结算单', '20261009', FIXED_NOW)).toBe(
      '结算单-20261009-20261210-080509.csv',
    )
  })

  it('Windows 非法字符折叠为 `-`；非法交易日回落 unknown-day（不把非法字符带进文件名）', () => {
    expect(exportFilename('a/b:c*?', '20261009', FIXED_NOW)).toBe(
      'a-b-c-20261009-20261210-080509.csv',
    )
    expect(exportFilename('委托', '2026-10-09', FIXED_NOW)).toBe(
      '委托-unknown-day-20261210-080509.csv',
    )
    expect(exportFilename('///', '20261009', FIXED_NOW)).toBe(
      'export-20261009-20261210-080509.csv',
    )
  })
})

describe('collectPagedRows（#740：按游标拉全量，页大小 = 契约允许的最大 1000）', () => {
  it('首页 limit=1000 且不带 cursor，之后按 next_cursor 翻直到 null', async () => {
    const fetchPage = vi.fn(async (query: ExportPageQuery): Promise<ExportPage<Row>> => {
      if (query.cursor === undefined) return page([ROWS[0]!], 'c1')
      return page([ROWS[1]!], null)
    })
    const rows = await collectPagedRows(fetchPage, runContext())
    expect(fetchPage.mock.calls.map(call => call[0])).toEqual([
      { limit: EXPORT_PAGE_SIZE },
      { limit: EXPORT_PAGE_SIZE, cursor: 'c1' },
    ])
    expect(EXPORT_PAGE_SIZE).toBe(1000)
    expect(rows).toHaveLength(2)
  })

  it('每页后回报已拉行数（进度提示的数据源）', async () => {
    const reportRows = vi.fn()
    const fetchPage = vi.fn(async (query: ExportPageQuery) =>
      (query.cursor === undefined ? page([ROWS[0]!], 'c1') : page([ROWS[1]!], null)))
    await collectPagedRows(fetchPage, runContext({ reportRows }))
    expect(reportRows.mock.calls).toEqual([[1], [2]])
  })

  it('收集器抛出的错误（含降级原因）原样传播，不被吞成空结果（库读不了 ≠ 没有数据）', async () => {
    const fetchPage = vi.fn(async (): Promise<ExportPage<Row>> => {
      throw new Error('交易库繁忙')
    })
    await expect(collectPagedRows(fetchPage, runContext())).rejects.toThrow('交易库繁忙')
  })

  it('取消后抛出 ExportCancelledError（不产出半份文件）', async () => {
    const fetchPage = vi.fn(async (): Promise<ExportPage<Row>> => page(ROWS, 'c1'))
    const ctx = runContext({ isCancelled: () => true })
    await expect(collectPagedRows(fetchPage, ctx)).rejects.toBeInstanceOf(ExportCancelledError)
  })
})

describe('useTableExport（#740：五个 tab 共用的导出/复制 composable）', () => {
  function controller(collect: () => Promise<readonly Row[]>, overrides = deps()) {
    const ctl = useTableExport<Row>({
      tabLabel: '委托',
      tradingDay: () => '20261009',
      columns: () => COLUMNS,
      collect: async () => collect(),
    }, overrides)
    return { ctl, overrides }
  }

  it('成功：下载文件名 = tab-交易日-时间戳.csv，内容含中文表头与全部行，提示「已导出 N 行」', async () => {
    const { ctl, overrides } = controller(async () => ROWS)
    await ctl.startExport()
    expect(overrides.download).toHaveBeenCalledTimes(1)
    const [filename, text] = overrides.download.mock.calls[0]!
    expect(filename).toBe('委托-20261009-20261210-080509.csv')
    expect(text).toContain(`${CSV_BOM}编号,名称,价格`)
    expect(text).toContain('1,rb2601,3512.50')
    expect(ctl.resultText.value).toBe('已导出 2 行')
    expect(ctl.exporting.value).toBe(false)
    expect(ctl.collectedRows.value).toBe(0)
    expect(ctl.errorText.value).toBeNull()
  })

  it('空结果也生成文件（只有表头），不把「没有数据」报成失败', async () => {
    const { ctl, overrides } = controller(async () => [])
    await ctl.startExport()
    const [, text] = overrides.download.mock.calls[0]!
    expect(text).toBe(`${CSV_BOM}编号,名称,价格\r\n`)
    expect(ctl.resultText.value).toBe('已导出 0 行')
    expect(overrides.toast.error).not.toHaveBeenCalled()
  })

  it('失败：可见错误文案（「导出失败：…」），不下载、不说成成功', async () => {
    const { ctl, overrides } = controller(async () => {
      throw new Error('交易库暂不可用')
    })
    await ctl.startExport()
    expect(ctl.errorText.value).toBe('导出失败：交易库暂不可用')
    expect(overrides.toast.error).toHaveBeenCalledWith('导出失败：交易库暂不可用')
    expect(overrides.download).not.toHaveBeenCalled()
    expect(ctl.resultText.value).toBe('')
    expect(ctl.exporting.value).toBe(false)
  })

  it('取消：提示已取消（不下载、不写错误态），且导出状态复位', async () => {
    let ctlRef: ReturnType<typeof controller>['ctl'] | null = null
    const { ctl, overrides } = controller(async () => {
      ctlRef!.cancelExport()
      throw new ExportCancelledError()
    })
    ctlRef = ctl
    await ctl.startExport()
    expect(overrides.download).not.toHaveBeenCalled()
    expect(ctl.resultText.value).toBe('已取消导出（已拉 0 行，未生成文件）')
    expect(overrides.toast.error).not.toHaveBeenCalled()
    expect(ctl.errorText.value).toBeNull()
    expect(ctl.exporting.value).toBe(false)
  })

  it('导出中重复点击不并发发起第二次导出', async () => {
    let release: (() => void) | null = null
    const { ctl, overrides } = controller(() => new Promise<readonly Row[]>((resolve) => {
      release = () => resolve(ROWS)
    }))
    const first = ctl.startExport()
    expect(ctl.exporting.value).toBe(true)
    await ctl.startExport()
    release!()
    await first
    expect(overrides.download).toHaveBeenCalledTimes(1)
    expect(ctl.exporting.value).toBe(false)
  })

  it('没有交易日时导出不可用且给出可见失败提示（不静默）', async () => {
    const overrides = deps()
    const ctl = useTableExport<Row>({
      tabLabel: '委托',
      tradingDay: () => null,
      columns: () => COLUMNS,
      collect: async () => ROWS,
    }, overrides)
    expect(ctl.canExport.value).toBe(false)
    await ctl.startExport()
    expect(overrides.download).not.toHaveBeenCalled()
    expect(overrides.toast.error).toHaveBeenCalledWith('导出失败：未选择交易日')
    expect(ctl.errorText.value).toBe('导出失败：未选择交易日')
  })

  it('复制选中行：TSV 带表头；成功提示「已复制 N 行」', async () => {
    const overrides = deps()
    const ctl = useTableExport<Row>({
      tabLabel: '委托', tradingDay: () => '20261009', columns: () => COLUMNS,
      collect: async () => ROWS,
    }, overrides)
    await ctl.copyRows(ROWS)
    expect(overrides.copy).toHaveBeenCalledTimes(1)
    const text = overrides.copy.mock.calls[0]![0] as string
    expect(text.split('\r\n')).toEqual(['编号\t名称\t价格', '1\trb2601\t3512.50', '2\t含,逗号\t'])
    expect(ctl.resultText.value).toBe('已复制 2 行')
  })

  it('复制失败必须可见，文案不得说成成功；空选择不写剪贴板', async () => {
    const overrides = deps()
    overrides.copy.mockResolvedValue(false)
    const ctl = useTableExport<Row>({
      tabLabel: '委托', tradingDay: () => '20261009', columns: () => COLUMNS,
      collect: async () => ROWS,
    }, overrides)
    await ctl.copyRows([])
    expect(overrides.copy).not.toHaveBeenCalled()
    await ctl.copyRows(ROWS)
    expect(overrides.toast.error).toHaveBeenCalledWith('复制失败：浏览器不允许访问剪贴板')
    expect(ctl.resultText.value).toBe('')
  })
})
