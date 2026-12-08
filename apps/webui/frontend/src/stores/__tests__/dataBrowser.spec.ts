import { describe, it, expect, vi, beforeEach } from 'vitest'
import { setActivePinia, createPinia } from 'pinia'
import {
  DATA_BROWSER_REASON_TEXT,
  dataBrowserDegradedText,
  useDataBrowserStore,
} from '../dataBrowser'
import { dataBrowserApi } from '@/api/dataBrowser'
import type {
  DataBrowserRowsAvailable,
  DataBrowserRowsDegraded,
  DataBrowserTable,
} from '@/types/dataBrowser'

vi.mock('@/api/dataBrowser', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/dataBrowser')>()
  return {
    ...actual,
    dataBrowserApi: { tables: vi.fn(), rows: vi.fn() },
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
