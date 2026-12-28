import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { setActivePinia, createPinia } from 'pinia'
import {
  DATA_BROWSER_REASON_TEXT,
  dataBrowserDegradedText,
  useDataBrowserStore,
} from '../dataBrowser'
import { dataBrowserApi } from '@/api/dataBrowser'
import { ApiError, ApiTimeoutError } from '@/api/client'
import { useToastStore } from '@/stores/toast'
import type {
  DataBrowserFilter,
  DataBrowserRowsAvailable,
  DataBrowserRowsDegraded,
  DataBrowserTable,
} from '@/types/dataBrowser'
import { runDataRecovery } from '@/composables/dataRecovery'

vi.mock('@/api/dataBrowser', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/dataBrowser')>()
  return {
    ...actual,
    dataBrowserApi: { tables: vi.fn(), rows: vi.fn(), rowsDelete: vi.fn() },
  }
})

const TABLE_INSTRUMENTS: DataBrowserTable = {
  name: 'instruments',
  label: '合约信息',
  deletable: true,
  empty_hint: '合约字典为空——td 的 sync_instruments 未开启，登录后才会同步',
  columns: [
    { name: 'instrument_id', type: 'text', primary_key: true, not_null: true },
    { name: 'contract_size', type: 'real', primary_key: false, not_null: true },
  ],
}

const TABLE_SESSIONS: DataBrowserTable = {
  name: 'trading_sessions',
  label: '交易小节',
  deletable: true,
  columns: [
    { name: 'key', type: 'text', primary_key: true, not_null: true },
    { name: 'label', type: 'text', primary_key: false, not_null: true },
  ],
}

const TABLES = [TABLE_INSTRUMENTS, TABLE_SESSIONS]

/** 构造可用行响应：行号从 offset 起（便于断言「items[i] 落在 offset+i」） */
function availableRows(total: number, offset: number, count: number): DataBrowserRowsAvailable {
  return {
    available: true,
    total,
    items: Array.from({ length: count }, (_, i) => ({
      instrument_id: `rb${offset + i}`,
      contract_size: offset + i,
    })),
  }
}

function degradedRows(reason: DataBrowserRowsDegraded['reason']): DataBrowserRowsDegraded {
  return { available: false, reason }
}

/** 等待 store 内部多级 await（init → selectTable → loadRows）走完 */
function flushAsync(): Promise<void> {
  return new Promise(resolve => setTimeout(resolve, 0))
}

/** 手工控制的 promise（用于「过期响应」用例固定回包顺序） */
function deferred<T>(): { promise: Promise<T>; resolve: (value: T) => void } {
  let resolve!: (value: T) => void
  const promise = new Promise<T>(resolved => { resolve = resolved })
  return { promise, resolve }
}

describe('useDataBrowserStore（#698 数据浏览器）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: TABLES })
    vi.mocked(dataBrowserApi.rows).mockResolvedValue(availableRows(1000, 0, 200))
  })

  it('init：拉表清单 → 选中注册表第一张表 → 行查询 offset=0（第一页）', async () => {
    const store = useDataBrowserStore()

    await store.init()

    expect(dataBrowserApi.tables).toHaveBeenCalledTimes(1)
    expect(store.tables).toHaveLength(2)
    expect(store.selectedTableName).toBe('instruments')
    expect(store.selectedTable).toMatchObject({ name: 'instruments', label: '合约信息' })
    // 列清单原样来自注册表（顺序不变，含主键标记）
    expect(store.columns.map(column => column.name)).toEqual(['instrument_id', 'contract_size'])
    expect(store.columns[0].primary_key).toBe(true)
    expect(store.emptyHintText).toContain('sync_instruments')
    expect(dataBrowserApi.rows).toHaveBeenCalledTimes(1)
    expect(dataBrowserApi.rows).toHaveBeenCalledWith({
      table: 'instruments',
      offset: 0,
      limit: 200,
    })
    expect(store.total).toBe(1000)
    expect(store.rows).toHaveLength(1000)
    expect(store.rows[0].row).toEqual({ instrument_id: 'rb0', contract_size: 0 })
    expect(store.rows[200].row).toBeNull()
    expect(store.isEmpty).toBe(false)
    expect(store.available).toBe(true)
  })

  it('行窗口按数据库行号填充：items[i] 落在 offset+i，其余位置保持未加载', async () => {
    const store = useDataBrowserStore()
    await store.init()
    vi.mocked(dataBrowserApi.rows).mockResolvedValueOnce(availableRows(1000, 600, 5))

    await store.loadRows(600)

    expect(store.rows).toHaveLength(1000)
    expect(store.rows[600].row).toEqual({ instrument_id: 'rb600', contract_size: 600 })
    expect(store.rows[604].row).toEqual({ instrument_id: 'rb604', contract_size: 604 })
    expect(store.rows[599].row).toBeNull()
    expect(store.rows[605].row).toBeNull()
    // offset 原样发出（不是按已加载数组下标）
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 600,
      limit: 200,
    })
  })

  it('整页已被已加载窗口覆盖才不重复请求；窗口尾部不足一页即补拉', async () => {
    const store = useDataBrowserStore()
    await store.init()
    // 首屏已加载 [0, 200)：同一位置重复松手不重复请求
    await store.loadRows(0)
    expect(dataBrowserApi.rows).toHaveBeenCalledTimes(1)

    // 停在已加载窗口末尾（190）：视口会看到 200+ 行（尚未加载），必须补拉——
    // 只看「首行在窗口内」的旧判据会让这些行恒为骨架且永不请求。
    vi.mocked(dataBrowserApi.rows).mockResolvedValueOnce(availableRows(1000, 190, 200))
    await store.loadRows(190)
    expect(dataBrowserApi.rows).toHaveBeenCalledTimes(2)
    expect(store.rows[200].row).not.toBeNull()
  })

  it('空表：available:true + total=0 → isEmpty（与降级是不同事实）', async () => {
    vi.mocked(dataBrowserApi.rows).mockResolvedValue(availableRows(0, 0, 0))
    const store = useDataBrowserStore()

    await store.init()

    expect(store.available).toBe(true)
    expect(store.total).toBe(0)
    expect(store.rows).toHaveLength(0)
    expect(store.isEmpty).toBe(true)
    expect(store.degradedText).toBe('')
  })

  it('降级：available:false → 清行、total 置 null、给出 reason 文案（不得用 0 冒充）', async () => {
    vi.mocked(dataBrowserApi.rows).mockResolvedValue(degradedRows('not_found'))
    const store = useDataBrowserStore()

    await store.init()

    expect(store.available).toBe(false)
    expect(store.degradedReason).toBe('not_found')
    expect(store.total).toBeNull()
    expect(store.rows).toHaveLength(0)
    expect(store.isEmpty).toBe(false)
    expect(store.degradedText).toContain('行情库不可用')
    expect(store.degradedText).toContain('尚未建立')
  })

  it('降级后再查询可恢复（同一 store 不会把降级粘成永久状态）', async () => {
    vi.mocked(dataBrowserApi.rows).mockResolvedValueOnce(degradedRows('busy'))
    const store = useDataBrowserStore()
    await store.init()
    expect(store.available).toBe(false)

    // 降级时 total 为 null，滚动无可映射位置；手动重拉第一页（同表刷新路径）
    vi.mocked(dataBrowserApi.rows).mockResolvedValueOnce(availableRows(3, 0, 3))
    await store.selectTable('instruments')

    expect(store.available).toBe(true)
    expect(store.total).toBe(3)
    expect(store.rows[0].row).not.toBeNull()
  })

  it('切表：清空旧行、offset 归零、重拉第一页（以新表列为准）', async () => {
    const store = useDataBrowserStore()
    await store.init()
    expect(store.rows[0].row).not.toBeNull()

    vi.mocked(dataBrowserApi.rows).mockResolvedValueOnce(availableRows(5, 0, 5))
    await store.selectTable('trading_sessions')

    expect(store.selectedTableName).toBe('trading_sessions')
    expect(store.columns.map(column => column.name)).toEqual(['key', 'label'])
    expect(store.total).toBe(5)
    expect(store.rows).toHaveLength(5)
    expect(store.rows[0].row).not.toBeNull()
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'trading_sessions',
      offset: 0,
      limit: 200,
    })
  })

  it('过期响应丢弃：先发的慢响应不得覆盖后发查询（以最后一次为准）', async () => {
    const first = deferred<DataBrowserRowsAvailable>()
    const second = deferred<DataBrowserRowsAvailable>()
    vi.mocked(dataBrowserApi.rows)
      .mockReturnValueOnce(first.promise)
      .mockReturnValueOnce(second.promise)
    const store = useDataBrowserStore()

    void store.init()
    await flushAsync()
    expect(dataBrowserApi.rows).toHaveBeenCalledTimes(1)  // instruments 第一页在飞

    void store.selectTable('trading_sessions')
    await flushAsync()
    expect(dataBrowserApi.rows).toHaveBeenCalledTimes(2)

    // 后发的先回：新表结果落地
    second.resolve(availableRows(5, 0, 5))
    await flushAsync()
    expect(store.selectedTableName).toBe('trading_sessions')
    expect(store.total).toBe(5)

    // 先发的后回：序号已过期，必须被丢弃（不能把旧表 1000 行盖上来）
    first.resolve(availableRows(1000, 0, 200))
    await flushAsync()
    expect(store.selectedTableName).toBe('trading_sessions')
    expect(store.total).toBe(5)
    expect(store.rows).toHaveLength(5)
  })

  it('表清单加载失败：记录错误、不发任何行查询', async () => {
    vi.mocked(dataBrowserApi.tables).mockRejectedValueOnce(new Error('boom'))
    const store = useDataBrowserStore()

    await store.init()

    expect(store.tablesError).toContain('加载失败')
    expect(dataBrowserApi.rows).not.toHaveBeenCalled()
  })

  it('行查询失败：记录错误但不把已有窗口清空（不清成「无数据」）', async () => {
    const store = useDataBrowserStore()
    await store.init()
    vi.mocked(dataBrowserApi.rows).mockRejectedValueOnce(new Error('timeout'))

    await store.loadRows(600)

    expect(store.rowsError).toContain('加载失败')
    expect(store.total).toBe(1000)
    expect(store.rows[0].row).not.toBeNull()
  })

  // ===== #699：服务端排序 + 过滤（契约 rest §2.11.3）=====

  it('setSort：三态循环 none→asc→desc→none，每次变化都从 offset=0 重拉', async () => {
    const store = useDataBrowserStore()
    await store.init()
    expect(store.sort).toBeNull()
    expect(dataBrowserApi.rows).toHaveBeenCalledTimes(1)

    await store.setSort('contract_size')
    expect(store.sort).toEqual({ column: 'contract_size', dir: 'asc' })
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: 200,
      sort: 'contract_size',
      dir: 'asc',
    })

    await store.setSort('contract_size')
    expect(store.sort).toEqual({ column: 'contract_size', dir: 'desc' })
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: 200,
      sort: 'contract_size',
      dir: 'desc',
    })

    // 第三次回默认业务键序：请求里不再带 sort/dir
    await store.setSort('contract_size')
    expect(store.sort).toBeNull()
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: 200,
    })
    expect(dataBrowserApi.rows).toHaveBeenCalledTimes(4)
  })

  it('setSort 切到另一列：从 asc 重新开始（不沿用上一列的 desc）', async () => {
    const store = useDataBrowserStore()
    await store.init()
    await store.setSort('contract_size')
    await store.setSort('contract_size')

    await store.setSort('instrument_id')

    expect(store.sort).toEqual({ column: 'instrument_id', dir: 'asc' })
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: 200,
      sort: 'instrument_id',
      dir: 'asc',
    })
  })

  it('过滤变化：清空已加载窗口并从 offset=0 重拉（offset 归零）', async () => {
    const store = useDataBrowserStore()
    await store.init()
    await store.loadRows(600)  // 先滚到深位置：已加载窗口不再是第一页
    expect(dataBrowserApi.rows).toHaveBeenCalledTimes(2)

    await store.setFilter('instrument_id', 'contains', 'rb')

    expect(store.filters).toEqual([{ column: 'instrument_id', op: 'contains', value: 'rb' }])
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: 200,
      filters: [{ column: 'instrument_id', op: 'contains', value: 'rb' }],
    })
    // resetRows 清空旧窗口 → 重新加载的就是第一页
    expect(store.loadedStart).toBe(0)
    expect(store.loadedEnd).toBe(200)
  })

  it('setFilter 同列再次设置：替换而不是追加（同一列最多一个条件）', async () => {
    const store = useDataBrowserStore()
    await store.init()

    await store.setFilter('instrument_id', 'contains', 'rb')
    await store.setFilter('instrument_id', 'begins', 'ag')

    expect(store.filters).toEqual([{ column: 'instrument_id', op: 'begins', value: 'ag' }])
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: 200,
      filters: [{ column: 'instrument_id', op: 'begins', value: 'ag' }],
    })

    // 不同列 → 叠加为两条 AND
    await store.setFilter('contract_size', 'gt', 10)
    expect(store.filters).toEqual([
      { column: 'instrument_id', op: 'begins', value: 'ag' },
      { column: 'contract_size', op: 'gt', value: 10 },
    ])
  })

  it('setFilter 的 is_null 不带 value；between 为两端 number 数组', async () => {
    const store = useDataBrowserStore()
    await store.init()

    await store.setFilter('instrument_id', 'is_null')
    expect(store.filters).toEqual([{ column: 'instrument_id', op: 'is_null' }])
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: 200,
      filters: [{ column: 'instrument_id', op: 'is_null' }],
    })

    await store.setFilter('contract_size', 'between', [10, 20])
    expect(store.filters[1]).toEqual({ column: 'contract_size', op: 'between', value: [10, 20] })
  })

  it('removeFilter：只移除该列条件，其它列仍在，并从 offset=0 重拉', async () => {
    const store = useDataBrowserStore()
    await store.init()
    await store.setFilter('instrument_id', 'contains', 'rb')
    await store.setFilter('contract_size', 'gt', 10)

    await store.removeFilter('instrument_id')

    expect(store.filters).toEqual([{ column: 'contract_size', op: 'gt', value: 10 }])
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: 200,
      filters: [{ column: 'contract_size', op: 'gt', value: 10 }],
    })
  })

  it('clearFilters：清空全部过滤 + offset 归零重拉（请求里不再带 filters）', async () => {
    const store = useDataBrowserStore()
    await store.init()
    await store.setFilter('instrument_id', 'contains', 'rb')
    await store.setFilter('contract_size', 'between', [1, 2])

    await store.clearFilters()

    expect(store.filters).toEqual([])
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: 200,
    })
    expect(store.loadedStart).toBe(0)
  })

  it('setFilters：整体替换过滤条件（同一入口，视图清空/恢复共用）', async () => {
    const store = useDataBrowserStore()
    await store.init()
    await store.setFilter('instrument_id', 'contains', 'rb')

    const next: DataBrowserFilter[] = [{ column: 'contract_size', op: 'le', value: 5 }]
    await store.setFilters(next)

    expect(store.filters).toEqual(next)
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: 200,
      filters: next,
    })
  })

  it('排序与过滤叠加：合并进同一请求（服务端 AND），且都从 offset=0 重拉', async () => {
    const store = useDataBrowserStore()
    await store.init()

    await store.setSort('contract_size')
    await store.setFilter('instrument_id', 'begins', 'rb')

    expect(store.sort).toEqual({ column: 'contract_size', dir: 'asc' })
    expect(store.filters).toHaveLength(1)
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: 200,
      sort: 'contract_size',
      dir: 'asc',
      filters: [{ column: 'instrument_id', op: 'begins', value: 'rb' }],
    })
  })

  it('504：rowsError 提示「排序太慢，请先加过滤」；其它错误保留原文案', async () => {
    const store = useDataBrowserStore()
    await store.init()
    vi.mocked(dataBrowserApi.rows).mockRejectedValueOnce(
      new ApiError(504, { error: 'query timeout, add filters first', code: 'query_timeout' }),
    )

    await store.loadRows(600)
    expect(store.rowsError).toBe('排序太慢，请先加过滤')

    vi.mocked(dataBrowserApi.rows).mockRejectedValueOnce(
      new ApiError(500, { error: 'query failed' }),
    )
    await store.loadRows(600)
    expect(store.rowsError).toBe('行数据加载失败')
    // 错误不清空已有窗口（沿用 #698 行为）
    expect(store.total).toBe(1000)
  })

  it('过滤变化丢弃过期响应：先发的慢响应不得覆盖新过滤结果', async () => {
    const first = deferred<DataBrowserRowsAvailable>()
    const filtered = deferred<DataBrowserRowsAvailable>()
    vi.mocked(dataBrowserApi.rows).mockReturnValueOnce(first.promise)
    const store = useDataBrowserStore()

    void store.init()
    await flushAsync()
    expect(dataBrowserApi.rows).toHaveBeenCalledTimes(1)  // 未过滤的首屏在飞

    vi.mocked(dataBrowserApi.rows).mockReturnValueOnce(filtered.promise)
    void store.setFilter('instrument_id', 'contains', 'rb')
    await flushAsync()
    expect(dataBrowserApi.rows).toHaveBeenCalledTimes(2)
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: 200,
      filters: [{ column: 'instrument_id', op: 'contains', value: 'rb' }],
    })

    // 新过滤结果先回
    filtered.resolve(availableRows(3, 0, 3))
    await flushAsync()
    expect(store.total).toBe(3)

    // 旧的首屏响应后回：序号已过期，必须丢弃（不能把 1000 行盖回来）
    first.resolve(availableRows(1000, 0, 200))
    await flushAsync()
    expect(store.total).toBe(3)
    expect(store.rows).toHaveLength(3)
  })

  it('切表：清空排序与过滤（条件是列作用域的，不把旧列条件带到新表）', async () => {
    const store = useDataBrowserStore()
    await store.init()
    await store.setSort('contract_size')
    await store.setFilter('instrument_id', 'contains', 'rb')

    vi.mocked(dataBrowserApi.rows).mockResolvedValueOnce(availableRows(5, 0, 5))
    await store.selectTable('trading_sessions')

    expect(store.sort).toBeNull()
    expect(store.filters).toEqual([])
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'trading_sessions',
      offset: 0,
      limit: 200,
    })
  })
})

describe('数据浏览器降级文案（契约 rest §2.11.3 的 reason 取值）', () => {
  it.each([
    ['not_found', '尚未建立'],
    ['schema_mismatch', '版本与当前程序不符'],
    ['open_failed', '打开失败'],
    ['busy', '繁忙'],
  ] as const)('%s → 可读中文', (reason, expected) => {
    expect(DATA_BROWSER_REASON_TEXT[reason]).toContain(expected)
    expect(dataBrowserDegradedText(reason)).toContain('行情库不可用')
    expect(dataBrowserDegradedText(reason)).toContain(expected)
  })

  it('无 reason 时也有可读文案（不显示 undefined）', () => {
    expect(dataBrowserDegradedText(null)).toContain('未知原因')
  })
})

// ===== #700：删除行（契约 rest §2.11.4 / §2.11.5 / §4）=====
describe('useDataBrowserStore #700 删除行', () => {
  /** 复合主键表（key + seq）：删除 body 必须同时含两列，前端不得硬编码 */
  const TABLE_SEGMENTS: DataBrowserTable = {
    name: 'trading_session_segments',
    label: '小节时段',
    deletable: true,
    columns: [
      { name: 'key', type: 'text', primary_key: true, not_null: true },
      { name: 'seq', type: 'integer', primary_key: true, not_null: true },
      { name: 'begin_sec', type: 'integer', primary_key: false, not_null: true },
    ],
  }

  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: TABLES })
    vi.mocked(dataBrowserApi.rows).mockResolvedValue(availableRows(1000, 0, 200))
    vi.mocked(dataBrowserApi.rowsDelete).mockResolvedValue({ deleted: 1 })
  })

  afterEach(() => {
    useToastStore().clear()
  })

  it('单行删除：body 恰含业务键列（instruments 只有 instrument_id），成功后刷新并保留排序/过滤', async () => {
    const store = useDataBrowserStore()
    await store.init()
    await store.setSort('contract_size')
    await store.setFilter('instrument_id', 'contains', 'rb')
    const row = store.rows[0].row
    expect(row).not.toBeNull()
    store.toggleRowSelection(row!)
    expect(store.selectedCount).toBe(1)

    vi.mocked(dataBrowserApi.rows).mockResolvedValueOnce(availableRows(999, 0, 200))
    const ok = await store.deleteSelectedRows(0)

    expect(ok).toBe(true)
    expect(dataBrowserApi.rowsDelete).toHaveBeenCalledTimes(1)
    expect(dataBrowserApi.rowsDelete).toHaveBeenCalledWith('instruments', [
      { instrument_id: 'rb0' },
    ])
    // 成功后清选择 + 刷新当前查询：sort/filters **保留**（不归零成分页第一页的默认查询）
    expect(store.selectedCount).toBe(0)
    expect(store.deleteError).toBe('')
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: 200,
      sort: 'contract_size',
      dir: 'asc',
      filters: [{ column: 'instrument_id', op: 'contains', value: 'rb' }],
    })
    expect(store.total).toBe(999)
    expect(store.scrollToRow).toBe(0)
    // 删除条数是常驻结果文案（ADR 0080 决策 4），不再走瞬态 toast
    expect(store.deleteResultText).toBe('已删除 1 行')
    expect(useToastStore().items).toHaveLength(0)
  })

  it('复合主键：body 同时含 key + seq，多选批量只发一次请求（不是 N 次）', async () => {
    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: [TABLE_SEGMENTS] })
    vi.mocked(dataBrowserApi.rows).mockResolvedValue({
      available: true,
      total: 3,
      items: [
        { key: 'morning', seq: 1, begin_sec: 34200 },
        { key: 'morning', seq: 2, begin_sec: 36000 },
        { key: 'night', seq: 1, begin_sec: 72000 },
      ],
    })
    const store = useDataBrowserStore()
    await store.init()
    store.toggleRowSelection(store.rows[0].row!)
    store.toggleRowSelection(store.rows[1].row!)
    expect(store.selectedCount).toBe(2)
    // 复合主键的展示串 = 值拼接（确认对话框可区分两行）
    expect(store.selectedRowKeys.map(item => item.label)).toEqual(['morning / 1', 'morning / 2'])

    vi.mocked(dataBrowserApi.rows).mockResolvedValueOnce({
      available: true,
      total: 1,
      items: [{ key: 'night', seq: 1, begin_sec: 72000 }],
    })
    await store.deleteSelectedRows(0)

    expect(dataBrowserApi.rowsDelete).toHaveBeenCalledTimes(1)
    expect(dataBrowserApi.rowsDelete).toHaveBeenCalledWith('trading_session_segments', [
      { key: 'morning', seq: 1 },
      { key: 'morning', seq: 2 },
    ])
  })

  it('删除成功后按 anchorIndex 重载；total 变小导致锚点越界时再加载 total-1', async () => {
    const store = useDataBrowserStore()
    await store.init()  // total = 1000
    store.toggleRowSelection(store.rows[0].row!)
    // 删除后 total 变小：offset 999 已越界 → 第一次回空 items，第二次拉最后一页
    vi.mocked(dataBrowserApi.rows)
      .mockResolvedValueOnce({ available: true, total: 900, items: [] })
      .mockResolvedValueOnce(availableRows(900, 899, 1))

    await store.deleteSelectedRows(999)

    const calls = vi.mocked(dataBrowserApi.rows).mock.calls
    expect(calls[calls.length - 2][0]).toMatchObject({ table: 'instruments', offset: 999, limit: 200 })
    expect(calls[calls.length - 1][0]).toMatchObject({ table: 'instruments', offset: 899, limit: 200 })
    expect(store.total).toBe(900)
    // 视口定位到 clamp 后的行号，而不是越界的 999
    expect(store.scrollToRow).toBe(899)
  })

  it('切换表时清除上一张表的删除结果文案（表作用域，不跨表残留）', async () => {
    const store = useDataBrowserStore()
    await store.init()
    store.toggleRowSelection(store.rows[0].row!)
    vi.mocked(dataBrowserApi.rowsDelete).mockResolvedValueOnce({ deleted: 2 })
    vi.mocked(dataBrowserApi.rows).mockResolvedValue(availableRows(100, 0, 200))
    await store.deleteSelectedRows(0)
    expect(store.deleteResultText).toBe('已删除 2 行')

    // 换表：上一张表的「已删除 N 行」不再成立，必须清（deleteError 出于同样理由也留到打开对话框时清）
    await store.selectTable(TABLE_SESSIONS.name)
    expect(store.selectedTableName).toBe(TABLE_SESSIONS.name)
    expect(store.deleteResultText).toBe('')
  })

  it('deleted=0 不冒充删除成功：结果文案明确说「没有行被删除（可能已被删除）」', async () => {
    const store = useDataBrowserStore()
    await store.init()
    store.toggleRowSelection(store.rows[0].row!)
    vi.mocked(dataBrowserApi.rowsDelete).mockResolvedValueOnce({ deleted: 0 })
    vi.mocked(dataBrowserApi.rows).mockResolvedValueOnce(availableRows(1000, 0, 200))

    const ok = await store.deleteSelectedRows(0)

    expect(ok).toBe(true)
    // 0 不是错误，也不得说成「已删除」；结果文案是常驻行内文本（ADR 0080 决策 4）
    expect(store.deleteResultText).toBe('没有行被删除（可能已被删除）')
    expect(store.deleteError).toBe('')
    expect(useToastStore().items).toHaveLength(0)
  })

  it.each([
    [new ApiError(403, { error: 'admin required', code: 'admin_required' }), '仅管理员可删除行'],
    [new ApiError(400, { error: 'too many rows', code: 'too_many_rows' }), '一次最多删除 1000 行'],
    [new ApiError(400, { error: 'invalid rows', code: 'invalid_rows' }), '删除请求无效'],
    [new ApiError(400, { error: 'invalid table', code: 'invalid_table' }), '删除请求无效'],
    [
      new ApiError(503, { error: 'market db unavailable', code: 'store_unavailable', reason: 'busy' }),
      '写锁等待超时',
    ],
  ] as const)('失败按 code 展示真错误文案且不自动重试（%#）', async (error, expected) => {
    const store = useDataBrowserStore()
    await store.init()
    store.toggleRowSelection(store.rows[0].row!)
    const rowsCalls = vi.mocked(dataBrowserApi.rows).mock.calls.length
    vi.mocked(dataBrowserApi.rowsDelete).mockRejectedValueOnce(error)

    const ok = await store.deleteSelectedRows(0)

    expect(ok).toBe(false)
    expect(store.deleteError).toContain(expected)
    // 不自动重试删除（只发了这一次），列表也不清空
    expect(dataBrowserApi.rowsDelete).toHaveBeenCalledTimes(1)
    expect(vi.mocked(dataBrowserApi.rows).mock.calls.length).toBe(rowsCalls)
    expect(store.total).toBe(1000)
    expect(store.rows[0].row).not.toBeNull()
    // 选择保留（失败后用户可自行决定是否重新选择/重试）
    expect(store.selectedCount).toBe(1)
  })

  it('500 delete_failed：文案「结果未确认」+ 自动刷新列表（GET），删除请求不重发', async () => {
    const store = useDataBrowserStore()
    await store.init()
    store.toggleRowSelection(store.rows[0].row!)
    const rowsCalls = vi.mocked(dataBrowserApi.rows).mock.calls.length
    vi.mocked(dataBrowserApi.rowsDelete).mockRejectedValueOnce(
      new ApiError(500, { error: 'delete failed', code: 'delete_failed' }),
    )

    const ok = await store.deleteSelectedRows(0)

    expect(ok).toBe(false)
    expect(store.deleteError).toBe('删除结果未确认，请刷新后查看实际数据')
    // 刷新 = GET 行查询（不是重试删除）：rowsDelete 仍只被调用一次
    expect(dataBrowserApi.rowsDelete).toHaveBeenCalledTimes(1)
    expect(vi.mocked(dataBrowserApi.rows).mock.calls.length).toBe(rowsCalls + 1)
  })

  it('超时（ApiTimeoutError）= 结果未确认：说明未确认并刷新列表，不重试删除', async () => {
    const store = useDataBrowserStore()
    await store.init()
    store.toggleRowSelection(store.rows[0].row!)
    const rowsCalls = vi.mocked(dataBrowserApi.rows).mock.calls.length
    vi.mocked(dataBrowserApi.rowsDelete).mockRejectedValueOnce(new ApiTimeoutError(20_000))

    const ok = await store.deleteSelectedRows(0)

    expect(ok).toBe(false)
    expect(store.deleteError).toContain('未确认')
    expect(dataBrowserApi.rowsDelete).toHaveBeenCalledTimes(1)
    expect(vi.mocked(dataBrowserApi.rows).mock.calls.length).toBe(rowsCalls + 1)
  })

  it('无选择时直接返回：不发删除请求', async () => {
    const store = useDataBrowserStore()
    await store.init()

    await expect(store.deleteSelectedRows(0)).resolves.toBe(false)

    expect(dataBrowserApi.rowsDelete).not.toHaveBeenCalled()
  })

  it('删除进行中防重入：第二次调用直接返回 false，只发一次请求', async () => {
    const store = useDataBrowserStore()
    await store.init()
    store.toggleRowSelection(store.rows[0].row!)
    const pendingDelete = deferred<{ deleted: number }>()
    vi.mocked(dataBrowserApi.rowsDelete).mockReturnValueOnce(pendingDelete.promise)
    vi.mocked(dataBrowserApi.rows).mockResolvedValueOnce(availableRows(999, 0, 200))

    const first = store.deleteSelectedRows(0)
    expect(store.deletePending).toBe(true)
    await expect(store.deleteSelectedRows(0)).resolves.toBe(false)

    pendingDelete.resolve({ deleted: 1 })
    await expect(first).resolves.toBe(true)
    expect(dataBrowserApi.rowsDelete).toHaveBeenCalledTimes(1)
    expect(store.deletePending).toBe(false)
  })

  it('选择按业务键值去重（重复勾选 = 取消），切表/过滤/排序变化后清空', async () => {
    const store = useDataBrowserStore()
    await store.init()
    const row0 = store.rows[0].row!
    const row1 = store.rows[1].row!

    store.toggleRowSelection(row0)
    expect(store.isRowSelected(row0)).toBe(true)
    store.toggleRowSelection(row0)  // 再点一次 = 取消
    expect(store.isRowSelected(row0)).toBe(false)
    expect(store.selectedCount).toBe(0)

    store.toggleRowSelection(row0)
    store.toggleRowSelection(row1)  // 不同行各一条（按业务键值身份去重）
    expect(store.selectedCount).toBe(2)
    store.toggleRowSelection(row1)
    expect(store.selectedCount).toBe(1)

    await store.setSort('contract_size')
    expect(store.selectedCount).toBe(0)
    store.toggleRowSelection(row1)
    await store.setFilter('instrument_id', 'contains', 'rb')
    expect(store.selectedCount).toBe(0)
    store.toggleRowSelection(store.rows[2].row!)
    await store.selectTable('trading_sessions')
    expect(store.selectedCount).toBe(0)
  })

  it('主键列来自列元数据 primary_key（不硬编码列名）：复合表两列、单列表一列', async () => {
    const store = useDataBrowserStore()
    await store.init()
    expect(store.primaryKeyColumns.map(column => column.name)).toEqual(['instrument_id'])

    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: [TABLE_SEGMENTS] })
    vi.mocked(dataBrowserApi.rows).mockResolvedValue({ available: true, total: 1, items: [] })
    await store.init()
    expect(store.primaryKeyColumns.map(column => column.name)).toEqual(['key', 'seq'])
  })
})

// ===== #1235：断线重连后的数据面恢复（ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条）=====
describe('useDataBrowserStore #1235 重连数据面恢复', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: TABLES })
    vi.mocked(dataBrowserApi.rows).mockResolvedValue(availableRows(1000, 0, 200))
  })

  it('仅创建 store 未 init → 重连不请求 tables/rows', async () => {
    useDataBrowserStore()

    await runDataRecovery()

    expect(dataBrowserApi.tables).not.toHaveBeenCalled()
    expect(dataBrowserApi.rows).not.toHaveBeenCalled()
  })

  it('init 首次失败仍算已初始化 → 重连成功恢复表清单/行并清除 tablesError', async () => {
    vi.mocked(dataBrowserApi.tables).mockRejectedValueOnce(new Error('network'))
    const store = useDataBrowserStore()

    await store.init()
    expect(store.initialized).toBe(true)
    expect(store.tablesError).toBe('数据表清单加载失败')
    expect(store.tables).toHaveLength(0)
    expect(dataBrowserApi.rows).not.toHaveBeenCalled()

    await runDataRecovery()

    expect(dataBrowserApi.tables).toHaveBeenCalledTimes(2)
    expect(dataBrowserApi.rows).toHaveBeenCalledTimes(1)
    expect(store.tablesError).toBe('')
    expect(store.tables).toHaveLength(2)
    expect(store.selectedTableName).toBe('instruments')
    expect(store.rowsError).toBe('')
    expect(store.rows[0].row).toEqual({ instrument_id: 'rb0', contract_size: 0 })
  })

  it('已有非默认 sort/filters 与选中表时重连按当前查询重拉、错误清除', async () => {
    const store = useDataBrowserStore()
    await store.init()
    await store.selectTable('trading_sessions')
    await store.setSort('label')
    await store.setFilter('label', 'contains', 'x')
    // 制造行错误（最新一次查询失败）
    vi.mocked(dataBrowserApi.rows).mockRejectedValueOnce(new Error('boom'))
    await store.loadRows(400)
    expect(store.rowsError).toBe('行数据加载失败')
    // 再制造表清单错误（重连前页面同时持有旧错误）
    vi.mocked(dataBrowserApi.tables).mockRejectedValueOnce(new Error('down'))
    await store.init()
    expect(store.tablesError).toBe('数据表清单加载失败')
    expect(store.rowsError).toBe('行数据加载失败')

    await runDataRecovery()

    expect(dataBrowserApi.tables).toHaveBeenCalledTimes(3)
    expect(store.tablesError).toBe('')
    expect(store.rowsError).toBe('')
    expect(store.selectedTableName).toBe('trading_sessions')
    expect(store.sort).toEqual({ column: 'label', dir: 'asc' })
    expect(store.filters).toEqual([{ column: 'label', op: 'contains', value: 'x' }])
    expect(dataBrowserApi.rows).toHaveBeenLastCalledWith({
      table: 'trading_sessions',
      offset: 0,
      limit: 200,
      sort: 'label',
      dir: 'asc',
      filters: [{ column: 'label', op: 'contains', value: 'x' }],
    })
  })
})
