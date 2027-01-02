import { describe, it, expect } from 'vitest'
import { nextTick, ref } from 'vue'
import {
  TABLE_ROW_SORT_STORAGE_KEY,
  compareSortText,
  compareSortValues,
  createTableRowSortAdapter,
  cycleRowSort,
  enumSortValue,
  normalizeRowSort,
  numberSortValue,
  sameRowSort,
  serverRowSortQuery,
  sortTableRows,
  textSortValue,
  timeSortValue,
  tradingIntraDaySecond,
  useTableRowSort,
  watchRowSortChange,
} from '../useTableRowSort'
import type {
  TableRowSortState,
  TableRowSortValue,
} from '../useTableRowSort'
import type { TableColumnStateStorage } from '../useTableColumnState'

/** 内存版 localStorage（不挂 jsdom 全局，测试之间天然隔离） */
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

  seed(key: string, value: string): void {
    this.data.set(key, value)
  }
}

const USER_KEY = `${TABLE_ROW_SORT_STORAGE_KEY}:7`

/** 最小行模型：主键 / tie-break 键 / 可改值 */
interface Row {
  id: string
  label: string
  value: number | null
}

const ROWS: readonly Row[] = [
  { id: 'b', label: '乙', value: 2 },
  { id: 'a', label: '甲', value: 10 },
  { id: 'c', label: '丙', value: 2 },
]

function valueOf(row: Row, key: string): TableRowSortValue {
  switch (key) {
    case 'label':
      return textSortValue(row.label)
    case 'value':
      return numberSortValue(row.value)
    default:
      return textSortValue(row.id)
  }
}

describe('行排序纯函数（三态 / 规范化）', () => {
  it('三态循环：升序 → 降序 → 取消回默认；点另一列从升序开始；空 key 原样返回', () => {
    expect(cycleRowSort(null, 'price')).toEqual({ key: 'price', dir: 'asc' })
    expect(cycleRowSort({ key: 'price', dir: 'asc' }, 'price')).toEqual({ key: 'price', dir: 'desc' })
    expect(cycleRowSort({ key: 'price', dir: 'desc' }, 'price')).toBeNull()
    expect(cycleRowSort({ key: 'price', dir: 'desc' }, 'volume')).toEqual({ key: 'volume', dir: 'asc' })
    expect(cycleRowSort(null, '')).toBeNull()
    expect(cycleRowSort({ key: 'price', dir: 'asc' }, '')).toEqual({ key: 'price', dir: 'asc' })
  })

  it('规范化：未知列 / 坏方向 / 坏形状 / 空 key 一律回落 null（不做猜测式迁移）', () => {
    const keys = ['price', 'volume'] as const
    expect(normalizeRowSort({ key: 'price', dir: 'asc' }, keys)).toEqual({ key: 'price', dir: 'asc' })
    expect(normalizeRowSort({ key: 'price', dir: 'desc' }, keys)).toEqual({ key: 'price', dir: 'desc' })
    expect(normalizeRowSort({ key: 'unknown', dir: 'asc' }, keys)).toBeNull()
    expect(normalizeRowSort({ key: 'price', dir: 'up' }, keys)).toBeNull()
    expect(normalizeRowSort({ key: 'price' }, keys)).toBeNull()
    expect(normalizeRowSort({ dir: 'asc' }, keys)).toBeNull()
    expect(normalizeRowSort({ key: '', dir: 'asc' }, keys)).toBeNull()
    expect(normalizeRowSort(null, keys)).toBeNull()
    expect(normalizeRowSort([], keys)).toBeNull()
    expect(normalizeRowSort('price', keys)).toBeNull()
    expect(normalizeRowSort(42, keys)).toBeNull()
  })

  it('sameRowSort：同 key 同方向等价；null 与 null 等价；其余不等价', () => {
    const asc: TableRowSortState = { key: 'price', dir: 'asc' }
    expect(sameRowSort(asc, { key: 'price', dir: 'asc' })).toBe(true)
    expect(sameRowSort(asc, { key: 'price', dir: 'desc' })).toBe(false)
    expect(sameRowSort(asc, { key: 'volume', dir: 'asc' })).toBe(false)
    expect(sameRowSort(null, null)).toBe(true)
    expect(sameRowSort(null, asc)).toBe(false)
    expect(sameRowSort(asc, null)).toBe(false)
  })
})

describe('比较语义（数值 / 文本 / 枚举 / 时间）', () => {
  it('文本按 UTF-8 字节序（= 码点序），不是 JS UTF-16 码元序：非 BMP 字符与 U+FFFF 顺序正确', () => {
    // 独立反例：JS 原生 `<` 按 UTF-16 码元比较会把 U+10000（代理对 D800 DC00）排在 U+FFFF 之前
    expect('\u{10000}' < '\uFFFF').toBe(true)
    // UTF-8 字节序（码点序）：U+10000 > U+FFFF
    expect(compareSortText('\u{10000}', '\uFFFF')).toBe(1)
    expect(compareSortText('\uFFFF', '\u{10000}')).toBe(-1)
    // U+FFFF 是 BMP 单码元：相等后继续比较后续字符（不得按代理对步进跳过后缀）
    expect(compareSortText('\uFFFFa', '\uFFFFb')).toBe(-1)
    expect(compareSortText('\uFFFFb', '\uFFFFa')).toBe(1)
    expect(compareSortText('\uFFFF', '\uFFFFa')).toBe(-1)
    expect(compareSortText('abc', 'abd')).toBe(-1)
    expect(compareSortText('ab', 'abc')).toBe(-1)
    expect(compareSortText('abc', 'abc')).toBe(0)
    // 中文按码点序：甲(U+7532) < 乙(U+4E59)? 乙=U+4E59 < 甲=U+7532
    expect(compareSortText('乙', '甲')).toBe(-1)
  })

  it('数值：按数值比较；null 为空值（最小）——升序最前、降序最后', () => {
    const asc = compareSortValues(numberSortValue(-1.5), numberSortValue(2))
    expect(asc).toBe(-1)
    expect(compareSortValues(numberSortValue(2), numberSortValue(2))).toBe(0)
    expect(compareSortValues(numberSortValue(null), numberSortValue(-100))).toBe(-1)
    expect(compareSortValues(numberSortValue(undefined), numberSortValue(null))).toBe(0)
    expect(compareSortValues(numberSortValue(Number.NaN), numberSortValue(0))).toBe(-1)
    // 非有限值按空值处理（不是无穷排序键）
    expect(compareSortValues(numberSortValue(Number.POSITIVE_INFINITY), numberSortValue(5))).toBe(-1)
    expect(compareSortValues(numberSortValue(5), numberSortValue(Number.POSITIVE_INFINITY))).toBe(1)
  })

  it('文本：null 为空值（最小）', () => {
    expect(compareSortValues(textSortValue(null), textSortValue(''))).toBe(-1)
    expect(compareSortValues(textSortValue(''), textSortValue(null))).toBe(1)
    expect(compareSortValues(textSortValue('a'), textSortValue('a'))).toBe(0)
  })

  it('枚举：按传入定义序；表外取值排整表之后；Unknown 在定义序末位', () => {
    const order = ['Long', 'Short', 'Net', 'Unknown'] as const
    expect(compareSortValues(enumSortValue('Long', order), enumSortValue('Short', order))).toBe(-1)
    expect(compareSortValues(enumSortValue('Net', order), enumSortValue('Unknown', order))).toBe(-1)
    expect(compareSortValues(enumSortValue('Unknown', order), enumSortValue('Odd', order))).toBe(-1)
    expect(compareSortValues(enumSortValue('Odd', order), enumSortValue('Other', order))).toBe(0)
    expect(compareSortValues(enumSortValue('Unknown', order), enumSortValue('Unknown', order))).toBe(0)
  })

  it('时间：交易日内秒 18:00 锚点；21:00 排在次日 01:00 之前；time=-1 按 -1', () => {
    // 21:00 = 75600 → (75600+21600)%86400 = 10800
    expect(tradingIntraDaySecond(21 * 3600)).toBe(10800)
    // 次日 01:00 = 3600 → 25200
    expect(tradingIntraDaySecond(3600)).toBe(25200)
    // 18:00 = 64800 → 0
    expect(tradingIntraDaySecond(18 * 3600)).toBe(0)
    // 00:00 = 0 是合法墙钟时刻 → (0+21600)%86400 = 21600（不是缺失值 -1）
    expect(tradingIntraDaySecond(0)).toBe(21600)
    // 17:59:59 = 64799 → 86399
    expect(tradingIntraDaySecond(64799)).toBe(86399)
    // 缺失 / 非法
    expect(tradingIntraDaySecond(-1)).toBe(-1)
    expect(tradingIntraDaySecond(Number.NaN)).toBe(-1)
    expect(tradingIntraDaySecond(-100)).toBe(-1)

    // 同一交易日内：21:00（10800）< 01:00（25200）——夜盘顺序正确
    expect(compareSortValues(
      timeSortValue('20260808', 21 * 3600),
      timeSortValue('20260808', 3600),
    )).toBe(-1)
    // 先交易日、再交易日内秒
    expect(compareSortValues(
      timeSortValue('20260807', 23 * 3600),
      timeSortValue('20260808', 18 * 3600),
    )).toBe(-1)
    // 无日期列（day = null）：只比交易日内秒
    expect(compareSortValues(
      timeSortValue(null, 9 * 3600),
      timeSortValue(null, 21 * 3600),
    )).toBe(1)
    // time=-1 按 -1：排在 18:00（0）之前
    expect(compareSortValues(
      timeSortValue('20260808', -1),
      timeSortValue('20260808', 18 * 3600),
    )).toBe(-1)
    // 不按墙钟秒：17:59:59 那日交易日内秒 86399，排在 21:00 的 10800 之后
    expect(compareSortValues(
      timeSortValue('20260808', 21 * 3600),
      timeSortValue('20260808', 17 * 3600 + 59 * 60 + 59),
    )).toBe(-1)
    // 缺失时间按 time=-1
    expect(compareSortValues(
      timeSortValue('20260808', null),
      timeSortValue('20260808', -1),
    )).toBe(0)
    // 午夜 00:00 排在 21:00 之后、-1（缺失）之前：21:00(10800) < 00:00(21600)
    expect(timeSortValue('20260808', 0)).toEqual({ kind: 'time', day: '20260808', second: 21600 })
    expect(compareSortValues(
      timeSortValue('20260808', 21 * 3600),
      timeSortValue('20260808', 0),
    )).toBe(-1)
    expect(compareSortValues(
      timeSortValue('20260808', -1),
      timeSortValue('20260808', 0),
    )).toBe(-1)
  })
})

describe('sortTableRows：方向 / tie-break / 实时不移动 / 不改输入', () => {
  it('升序 / 降序按主键；同值恒按业务唯一键升序（与方向无关）', () => {
    const asc = sortTableRows(ROWS, { key: 'value', dir: 'asc' }, valueOf, row => row.id)
    // 值 2：b、c（tie-break id 升序 b<c）；值 10：a
    expect(asc.map(row => row.id)).toEqual(['b', 'c', 'a'])
    const desc = sortTableRows(ROWS, { key: 'value', dir: 'desc' }, valueOf, row => row.id)
    // 值 10：a；值 2：同值 tie-break 恒升序 b、c（不因方向反转）
    expect(desc.map(row => row.id)).toEqual(['a', 'b', 'c'])
  })

  it('数值业务键 tie-break 按数值序（不是文本序）：委托 order_id 2 在 10 之前，降序时也不反转', () => {
    interface OrderRow { id: number; price: number }
    const rows: OrderRow[] = [
      { id: 10, price: 3500 },
      { id: 2, price: 3500 },
      { id: 1, price: 3501 },
    ]
    const valueOfOrder = (row: OrderRow, key: string): TableRowSortValue => (
      key === 'price' ? numberSortValue(row.price) : numberSortValue(null)
    )
    const asc = sortTableRows(rows, { key: 'price', dir: 'asc' }, valueOfOrder, row => row.id)
    expect(asc.map(row => row.id)).toEqual([2, 10, 1])
    const desc = sortTableRows(rows, { key: 'price', dir: 'desc' }, valueOfOrder, row => row.id)
    expect(desc.map(row => row.id)).toEqual([1, 2, 10])
  })

  it('空值（null）升序最前、降序最后', () => {
    const rows: Row[] = [
      { id: 'b', label: 'b', value: 2 },
      { id: 'a', label: 'a', value: null },
      { id: 'c', label: 'c', value: 1 },
    ]
    const asc = sortTableRows(rows, { key: 'value', dir: 'asc' }, valueOf, row => row.id)
    expect(asc.map(row => row.id)).toEqual(['a', 'c', 'b'])
    const desc = sortTableRows(rows, { key: 'value', dir: 'desc' }, valueOf, row => row.id)
    expect(desc.map(row => row.id)).toEqual(['b', 'c', 'a'])
  })

  it('文本主键按 UTF-8 序；降序反转；tie-break 不反转', () => {
    const rows: Row[] = [
      { id: '2', label: '乙', value: 1 },
      { id: '1', label: '甲', value: 1 },
      { id: '0', label: '甲', value: 1 },
    ]
    // 乙(U+4E59) < 甲(U+7532)：升序乙在前；同为甲的 '0'<'1' 由 tie-break 恒升序定序
    const asc = sortTableRows(rows, { key: 'label', dir: 'asc' }, valueOf, row => row.id)
    expect(asc.map(row => row.id)).toEqual(['2', '0', '1'])
    // 降序整体反转主键：甲在前、乙在后；同为甲的 '0'<'1' 仍由 tie-break 恒升序定序
    const desc = sortTableRows(rows, { key: 'label', dir: 'desc' }, valueOf, row => row.id)
    expect(desc.map(row => row.id)).toEqual(['0', '1', '2'])
    const byLabel: Row[] = [
      { id: 'x', label: '甲', value: 1 },
      { id: 'y', label: '乙', value: 1 },
    ]
    expect(sortTableRows(byLabel, { key: 'label', dir: 'asc' }, valueOf, row => row.id).map(r => r.id))
      .toEqual(['y', 'x'])
    expect(sortTableRows(byLabel, { key: 'label', dir: 'desc' }, valueOf, row => row.id).map(r => r.id))
      .toEqual(['x', 'y'])
  })

  it('排序键未变的行不移动（排稳定列时其他字段更新不改行序）；排序键变化的行移动到新位置', () => {
    // 按 label（稳定列）排序：更新 value 不改变行序
    const sortedByLabel = sortTableRows(ROWS, { key: 'label', dir: 'asc' }, valueOf, row => row.id)
    const updated = sortedByLabel.map(row => (row.id === 'a' ? { ...row, value: -99 } : row))
    const again = sortTableRows(updated, { key: 'label', dir: 'asc' }, valueOf, row => row.id)
    expect(again.map(row => row.id)).toEqual(sortedByLabel.map(row => row.id))
    // 按 value（可变列）排序：值变化的行立即归位
    const before = sortTableRows(ROWS, { key: 'value', dir: 'asc' }, valueOf, row => row.id)
    expect(before.map(row => row.id)).toEqual(['b', 'c', 'a'])
    const changed = before.map(row => (row.id === 'a' ? { ...row, value: 0 } : row))
    expect(sortTableRows(changed, { key: 'value', dir: 'asc' }, valueOf, row => row.id).map(row => row.id))
      .toEqual(['a', 'b', 'c'])
  })

  it('不修改输入数组', () => {
    const input = [...ROWS]
    const snapshot = input.map(row => row.id)
    sortTableRows(input, { key: 'value', dir: 'asc' }, valueOf, row => row.id)
    expect(input.map(row => row.id)).toEqual(snapshot)
  })
})

describe('createTableRowSortAdapter：按用户命名空间 + 按页面分条 + 写前重读', () => {
  it('读写按用户命名空间分条（dztrader:table-row-sort:v1:<user_id>）', () => {
    const storage = new MemoryStorage()
    let userId: number | null = 7
    const adapter = createTableRowSortAdapter({ storage, getUserId: () => userId })
    expect(adapter.read('dashboard:positions')).toBeNull()
    adapter.write('dashboard:positions', { key: 'instrument', dir: 'asc' })
    expect(adapter.read('dashboard:positions')).toEqual({ key: 'instrument', dir: 'asc' })
    expect(adapter.read('dashboard:funds')).toBeNull()
    expect(storage.raw(USER_KEY)).toBe('{"dashboard:positions":{"key":"instrument","dir":"asc"}}')

    // 换用户：同一浏览器换用户登录不得读到上一个用户的排序
    userId = 8
    expect(adapter.read('dashboard:positions')).toBeNull()
    adapter.write('dashboard:positions', { key: 'instrument', dir: 'desc' })
    expect(storage.raw(`${TABLE_ROW_SORT_STORAGE_KEY}:8`)).toBe('{"dashboard:positions":{"key":"instrument","dir":"desc"}}')
    expect(storage.raw(USER_KEY)).toBe('{"dashboard:positions":{"key":"instrument","dir":"asc"}}')
    // 回用户 7：自己的状态仍在
    userId = 7
    expect(adapter.read('dashboard:positions')).toEqual({ key: 'instrument', dir: 'asc' })

    // 未识别用户（null）：回落无后缀键
    userId = null
    adapter.write('dashboard:positions', { key: 'instrument', dir: 'asc' })
    expect(storage.raw(TABLE_ROW_SORT_STORAGE_KEY)).toBe('{"dashboard:positions":{"key":"instrument","dir":"asc"}}')
  })

  it('只替换当前页面（写前重读）；写 null 删除该页面条目；全空时删除整个存储键', () => {
    const storage = new MemoryStorage()
    const adapter = createTableRowSortAdapter({ storage, getUserId: () => 7 })
    adapter.write('trading-data:positions', { key: 'price', dir: 'desc' })
    adapter.write('trading-data:funds', { key: 'balance', dir: 'asc' })
    // 另开一个适配器实例模拟同时挂载的另一个 tab：写自己的页面不覆盖别人
    const other = createTableRowSortAdapter({ storage, getUserId: () => 7 })
    other.write('trading-data:funds', { key: 'date', dir: 'asc' })
    expect(adapter.read('trading-data:positions')).toEqual({ key: 'price', dir: 'desc' })
    expect(adapter.read('trading-data:funds')).toEqual({ key: 'date', dir: 'asc' })

    other.write('trading-data:funds', null)
    expect(adapter.read('trading-data:funds')).toBeNull()
    expect(adapter.read('trading-data:positions')).toEqual({ key: 'price', dir: 'desc' })
    adapter.write('trading-data:positions', null)
    expect(storage.raw(USER_KEY)).toBeUndefined()
  })

  it('坏 JSON / 坏条目：读返回原始值由规范化裁决；写入可覆盖损坏数据不崩', () => {
    const storage = new MemoryStorage()
    const adapter = createTableRowSortAdapter({ storage, getUserId: () => 7 })
    storage.seed(USER_KEY, '{not-json')
    expect(adapter.read('dashboard:positions')).toBeNull()
    adapter.write('dashboard:positions', { key: 'instrument', dir: 'asc' })
    expect(adapter.read('dashboard:positions')).toEqual({ key: 'instrument', dir: 'asc' })
    storage.seed(USER_KEY, '[]')
    expect(adapter.read('dashboard:positions')).toBeNull()
  })

  it('无 localStorage（null）：读恒 null、写 no-op，不崩', () => {
    const adapter = createTableRowSortAdapter({ storage: null, getUserId: () => 7 })
    expect(adapter.read('dashboard:positions')).toBeNull()
    adapter.write('dashboard:positions', { key: 'instrument', dir: 'asc' })
    expect(adapter.read('dashboard:positions')).toBeNull()
  })

  it('缺省 storage 从全局 localStorage 读取并按用户命名空间隔离（浏览器环境）', () => {
    const id = 77
    const key = `${TABLE_ROW_SORT_STORAGE_KEY}:${id}`
    localStorage.setItem(key, JSON.stringify({ 'dashboard:positions': { key: 'instrument', dir: 'desc' } }))
    try {
      const adapter = createTableRowSortAdapter({ getUserId: () => id })
      expect(adapter.read('dashboard:positions')).toEqual({ key: 'instrument', dir: 'desc' })
      adapter.write('dashboard:positions', null)
      expect(localStorage.getItem(key)).toBeNull()
    } finally {
      localStorage.removeItem(key)
    }
  })
})

describe('useTableRowSort：三态 / 持久化 / 响应式重排 / 默认序', () => {
  function setup(initial: unknown = null) {
    const storage = new MemoryStorage()
    if (initial !== null) storage.seed(USER_KEY, JSON.stringify(initial))
    const adapter = createTableRowSortAdapter({ storage, getUserId: () => 7 })
    return { storage, adapter }
  }

  function controller(options: {
    adapter: ReturnType<typeof createTableRowSortAdapter>
    rows?: () => readonly Row[]
    keys?: () => readonly string[]
  }) {
    return useTableRowSort<Row>({
      pageId: 'dashboard:positions',
      sortableKeys: options.keys ?? (() => ['label', 'value']),
      rows: options.rows ?? (() => ROWS),
      valueOf,
      tieBreakOf: row => row.id,
      adapter: options.adapter,
    })
  }

  it('未排序：sort 为 null，sortedRows 原样返回源行数组（默认行序不变）；初始化不写存储', () => {
    const { storage, adapter } = setup()
    const rows = [...ROWS]
    const sort = controller({ adapter, rows: () => rows })
    expect(sort.sort.value).toBeNull()
    expect(sort.sortKey.value).toBeNull()
    expect(sort.sortDir.value).toBeNull()
    expect(sort.sortedRows.value).toBe(rows)
    expect(sort.sortedRows.value.map(row => row.id)).toEqual(['b', 'a', 'c'])
    expect(storage.raw(USER_KEY)).toBeUndefined()
  })

  it('toggleSort 三态循环并落盘；取消后回默认顺序并清除存储条目', () => {
    const { storage, adapter } = setup()
    const sort = controller({ adapter })
    sort.toggleSort('value')
    expect(sort.sort.value).toEqual({ key: 'value', dir: 'asc' })
    expect(sort.sortedRows.value.map(row => row.id)).toEqual(['b', 'c', 'a'])
    expect(storage.raw(USER_KEY)).toBe('{"dashboard:positions":{"key":"value","dir":"asc"}}')

    sort.toggleSort('value')
    expect(sort.sort.value).toEqual({ key: 'value', dir: 'desc' })
    expect(sort.sortedRows.value.map(row => row.id)).toEqual(['a', 'b', 'c'])
    expect(JSON.parse(storage.raw(USER_KEY)!)).toEqual({ 'dashboard:positions': { key: 'value', dir: 'desc' } })

    sort.toggleSort('value')
    expect(sort.sort.value).toBeNull()
    expect(sort.sortedRows.value.map(row => row.id)).toEqual(['b', 'a', 'c'])
    expect(storage.raw(USER_KEY)).toBeUndefined()
  })

  it('点另一列从升序开始；不可排序列不出现入口、toggle 为 no-op 且不写存储', () => {
    const { storage, adapter } = setup()
    const sort = useTableRowSort<Row>({
      pageId: 'dashboard:positions',
      sortableKeys: () => ['label', 'value'],
      rows: () => ROWS,
      valueOf,
      tieBreakOf: row => row.id,
      adapter,
    })
    sort.toggleSort('value')
    sort.toggleSort('value')
    expect(sort.sort.value).toEqual({ key: 'value', dir: 'desc' })
    sort.toggleSort('label')
    expect(sort.sort.value).toEqual({ key: 'label', dir: 'asc' })

    sort.clearSort()
    expect(storage.raw(USER_KEY)).toBeUndefined()
    expect(sort.isSortable('value')).toBe(true)
    expect(sort.isSortable('action')).toBe(false)
    expect(sort.ariaSortOf('action')).toBeUndefined()
    sort.toggleSort('action')
    expect(sort.sort.value).toBeNull()
    expect(storage.raw(USER_KEY)).toBeUndefined()
  })

  it('aria-sort 值：可排序列恒有 none/ascending/descending；不可排序列 undefined', () => {
    const { adapter } = setup()
    const sort = controller({ adapter })
    expect(sort.ariaSortOf('value')).toBe('none')
    expect(sort.ariaSortOf('label')).toBe('none')
    expect(sort.ariaSortOf('action')).toBeUndefined()
    expect(sort.directionOf('value')).toBeNull()

    sort.toggleSort('value')
    expect(sort.ariaSortOf('value')).toBe('ascending')
    expect(sort.ariaSortOf('label')).toBe('none')
    expect(sort.directionOf('value')).toBe('asc')
    expect(sort.directionOf('label')).toBeNull()

    sort.toggleSort('value')
    expect(sort.ariaSortOf('value')).toBe('descending')
    expect(sort.directionOf('value')).toBe('desc')

    sort.clearSort()
    expect(sort.ariaSortOf('value')).toBe('none')
    expect(sort.ariaSortOf('label')).toBe('none')
  })

  it('刷新 / 重开页面：从本机存储恢复排序（新控制器同页同适配器）；坏条目回落默认', () => {
    const { adapter } = setup()
    const first = controller({ adapter })
    first.toggleSort('value')
    first.toggleSort('value')
    expect(first.sort.value).toEqual({ key: 'value', dir: 'desc' })

    // 模拟刷新：新组合式实例读同一份本机存储
    const second = controller({ adapter })
    expect(second.sort.value).toEqual({ key: 'value', dir: 'desc' })
    expect(second.sortedRows.value.map(row => row.id)).toEqual(['a', 'b', 'c'])
    expect(second.ariaSortOf('value')).toBe('descending')

    // 持久化里是被删除 / 已不存在的列 key：回落无排序
    const unknown = setup({ 'dashboard:positions': { key: 'removedColumn', dir: 'asc' } })
    expect(controller({ adapter: unknown.adapter }).sort.value).toBeNull()
    // 持久化里方向非法：回落无排序
    const badDir = setup({ 'dashboard:positions': { key: 'value', dir: 'up' } })
    expect(controller({ adapter: badDir.adapter }).sort.value).toBeNull()
  })

  it('页面标识隔离：仪表盘持仓与资金互不串台', () => {
    const { storage, adapter } = setup()
    const positions = controller({ adapter })
    const funds = useTableRowSort<Row>({
      pageId: 'dashboard:funds',
      sortableKeys: () => ['label', 'value'],
      rows: () => ROWS,
      valueOf,
      tieBreakOf: row => row.id,
      adapter,
    })
    positions.toggleSort('value')
    funds.toggleSort('label')
    expect(positions.sort.value).toEqual({ key: 'value', dir: 'asc' })
    expect(funds.sort.value).toEqual({ key: 'label', dir: 'asc' })
    expect(JSON.parse(storage.raw(USER_KEY)!)).toEqual({
      'dashboard:positions': { key: 'value', dir: 'asc' },
      'dashboard:funds': { key: 'label', dir: 'asc' },
    })
    funds.clearSort()
    expect(positions.sort.value).toEqual({ key: 'value', dir: 'asc' })
  })

  it('实时表：行数据变化时按当前值实时重排；排序键未变的行不移动', () => {
    const { adapter } = setup()
    const rows = ref<Row[]>([
      { id: 'b', label: '乙', value: 2 },
      { id: 'a', label: '甲', value: 10 },
      { id: 'c', label: '丙', value: 2 },
    ])
    const sort = controller({ adapter, rows: () => rows.value })
    // 按稳定列 label 排序：WS 只更新 value（单元格值）→ 行序不变
    sort.toggleSort('label')
    const stableBefore = sort.sortedRows.value.map(row => row.id)
    rows.value = rows.value.map(row => (row.id === 'b' ? { ...row, value: -5 } : row))
    expect(sort.sortedRows.value.map(row => row.id)).toEqual(stableBefore)

    // 按可变列 value 排序：值变化的行即时归位
    sort.clearSort()
    sort.toggleSort('value')
    expect(sort.sortedRows.value.map(row => row.id)).toEqual(['b', 'c', 'a'])
    rows.value = rows.value.map(row => (row.id === 'a' ? { ...row, value: 0 } : row))
    // b 上一段已改成 -5：-5 < 0(a) < 2(c) → b、a、c
    expect(sort.sortedRows.value.map(row => row.id)).toEqual(['b', 'a', 'c'])
    // 新行进入也按当前值归位（tie-break id 升序）
    rows.value = [...rows.value, { id: 'd', label: '丁', value: 0 }]
    // a 与 d 同为 0：tie-break id 升序 a < d；b=-5 最前、c=2 最后
    expect(sort.sortedRows.value.map(row => row.id)).toEqual(['b', 'a', 'd', 'c'])
  })

  it('可排序列集合收缩（列被移除）：当前排序列不再可排则回默认（不写存储）', async () => {
    const { storage, adapter } = setup({ 'dashboard:positions': { key: 'value', dir: 'asc' } })
    const keys = ref<readonly string[]>(['label', 'value'])
    const rows = ref<Row[]>([...ROWS])
    const sort = controller({ adapter, keys: () => keys.value, rows: () => rows.value })
    expect(sort.sort.value).toEqual({ key: 'value', dir: 'asc' })
    keys.value = ['label']
    await nextTick()
    expect(sort.sort.value).toBeNull()
    expect(sort.sortedRows.value).toBe(rows.value)
    expect(sort.isSortable('value')).toBe(false)
    expect(sort.ariaSortOf('value')).toBeUndefined()
    // 收敛是渲染层变化，不写存储（旧条目留待下次读取时再经规范化回落）
    expect(JSON.parse(storage.raw(USER_KEY)!)).toEqual({ 'dashboard:positions': { key: 'value', dir: 'asc' } })
  })

})

describe('数值排序键构造与错误兜底', () => {
  it('numberSortValue 拒绝 NaN / Infinity（按空值），保留负数与小数', () => {
    expect(numberSortValue(3.5)).toEqual({ kind: 'number', value: 3.5 })
    expect(numberSortValue(-0.25)).toEqual({ kind: 'number', value: -0.25 })
    expect(numberSortValue(Number.NaN)).toEqual({ kind: 'number', value: null })
    expect(numberSortValue(Number.POSITIVE_INFINITY)).toEqual({ kind: 'number', value: null })
    expect(numberSortValue(null)).toEqual({ kind: 'number', value: null })
    expect(numberSortValue(undefined)).toEqual({ kind: 'number', value: null })
  })

  it('textSortValue / enumSortValue / timeSortValue 构造', () => {
    expect(textSortValue('abc')).toEqual({ kind: 'text', value: 'abc' })
    expect(textSortValue(null)).toEqual({ kind: 'text', value: null })
    expect(enumSortValue('B', ['A', 'B'])).toEqual({ kind: 'enum', rank: 1 })
    expect(enumSortValue('Z', ['A', 'B'])).toEqual({ kind: 'enum', rank: 2 })
    expect(timeSortValue('20260808', 18 * 3600)).toEqual({ kind: 'time', day: '20260808', second: 0 })
    expect(timeSortValue(null, undefined)).toEqual({ kind: 'time', day: null, second: -1 })
    expect(timeSortValue(undefined, 3600)).toEqual({ kind: 'time', day: null, second: 25200 })
  })
})

// ===== #1370：服务端排序模式（serverSorted：游标分页表由服务端 sort/dir 排好序，本模块只维护
// 三态 / 本机按用户持久化 / aria-sort，sortedRows 原样返回源行数组）=====
describe('useTableRowSort：serverSorted 服务端排序模式（#1370）', () => {
  const PAGE_ID = 'trading-data:orders'

  function setup(initial: unknown = null) {
    const storage = new MemoryStorage()
    if (initial !== null) storage.seed(USER_KEY, JSON.stringify(initial))
    const adapter = createTableRowSortAdapter({ storage, getUserId: () => 7 })
    return { storage, adapter }
  }

  it('排序激活时 sortedRows 与源数组同一引用、顺序不变（不做本地重排）；三态 / 指示 / aria 照旧', () => {
    const { storage, adapter } = setup()
    const rows = ref<Row[]>([...ROWS])
    const sort = useTableRowSort<Row>({
      pageId: PAGE_ID,
      sortableKeys: () => ['label', 'value'],
      rows: () => rows.value,
      // 即使传了 valueOf / tieBreakOf，serverSorted 也不得调用本地排序（旧实现会排成 b,c,a）
      valueOf,
      tieBreakOf: row => row.id,
      serverSorted: true,
      adapter,
    })
    expect(sort.sortedRows.value).toBe(rows.value)

    // 升序激活：源行是服务端已排好的顺序（ROWS 的 b,a,c），原样返回、同一引用
    sort.toggleSort('value')
    expect(sort.sort.value).toEqual({ key: 'value', dir: 'asc' })
    expect(sort.sortKey.value).toBe('value')
    expect(sort.sortDir.value).toBe('asc')
    expect(sort.sortedRows.value).toBe(rows.value)
    expect(sort.sortedRows.value.map(row => row.id)).toEqual(['b', 'a', 'c'])
    expect(sort.directionOf('value')).toBe('asc')
    expect(sort.ariaSortOf('value')).toBe('ascending')
    expect(sort.ariaSortOf('label')).toBe('none')
    expect(sort.isSortable('value')).toBe(true)
    expect(storage.raw(USER_KEY)).toBe(`{"${PAGE_ID}":{"key":"value","dir":"asc"}}`)

    // 降序激活：仍是源行数组（服务端重查后的新数组也原样返回）
    sort.toggleSort('value')
    expect(sort.sort.value).toEqual({ key: 'value', dir: 'desc' })
    expect(sort.ariaSortOf('value')).toBe('descending')
    expect(sort.directionOf('value')).toBe('desc')
    expect(sort.sortedRows.value).toBe(rows.value)
    const serverDesc = [rows.value[2]!, rows.value[1]!, rows.value[0]!]
    rows.value = serverDesc
    // ref 赋值后 rows.value 是响应式代理：同一引用指赋值后的 rows.value
    expect(sort.sortedRows.value).toBe(rows.value)
    expect(sort.sortedRows.value.map(row => row.id)).toEqual(['c', 'a', 'b'])

    // 取消：回默认（无排序），仍原样返回源行数组
    sort.toggleSort('value')
    expect(sort.sort.value).toBeNull()
    expect(sort.sortKey.value).toBeNull()
    expect(sort.sortDir.value).toBeNull()
    expect(sort.ariaSortOf('value')).toBe('none')
    expect(sort.directionOf('value')).toBeNull()
    expect(sort.sortedRows.value).toBe(rows.value)
    expect(sort.sortedRows.value.map(row => row.id)).toEqual(['c', 'a', 'b'])
    expect(storage.raw(USER_KEY)).toBeUndefined()
  })

  it('serverSorted 可不传 valueOf / tieBreakOf；持久化恢复 / 未知列 / 坏方向回落与清排序照旧', () => {
    const { storage, adapter } = setup({ [PAGE_ID]: { key: 'value', dir: 'desc' } })
    const rows = ref<Row[]>([...ROWS])
    const sort = useTableRowSort<Row>({
      pageId: PAGE_ID,
      sortableKeys: () => ['label', 'value'],
      rows: () => rows.value,
      serverSorted: true,
      adapter,
    })
    // 持久化恢复：desc 生效，aria-sort 正确，源行原样返回（不调用 valueOf / tieBreakOf）
    expect(sort.sort.value).toEqual({ key: 'value', dir: 'desc' })
    expect(sort.ariaSortOf('value')).toBe('descending')
    expect(sort.directionOf('value')).toBe('desc')
    expect(sort.sortedRows.value).toBe(rows.value)
    expect(sort.sortedRows.value.map(row => row.id)).toEqual(['b', 'a', 'c'])

    // 三态：desc → 取消（清持久化条目）
    sort.toggleSort('value')
    expect(sort.sort.value).toBeNull()
    expect(sort.ariaSortOf('value')).toBe('none')
    expect(sort.sortedRows.value).toBe(rows.value)
    expect(storage.raw(USER_KEY)).toBeUndefined()

    // asc 落盘
    sort.toggleSort('value')
    expect(storage.raw(USER_KEY)).toBe(`{"${PAGE_ID}":{"key":"value","dir":"asc"}}`)

    // 未知持久化列：回落无排序（不本地重排、不调用 valueOf）
    const unknown = setup({ [PAGE_ID]: { key: 'removedColumn', dir: 'asc' } })
    const sortUnknown = useTableRowSort<Row>({
      pageId: PAGE_ID,
      sortableKeys: () => ['label', 'value'],
      rows: () => rows.value,
      serverSorted: true,
      adapter: unknown.adapter,
    })
    expect(sortUnknown.sort.value).toBeNull()
    expect(sortUnknown.ariaSortOf('value')).toBe('none')
    expect(sortUnknown.sortedRows.value).toBe(rows.value)

    // 坏方向：回落无排序
    const badDir = setup({ [PAGE_ID]: { key: 'value', dir: 'up' } })
    const sortBad = useTableRowSort<Row>({
      pageId: PAGE_ID,
      sortableKeys: () => ['label', 'value'],
      rows: () => rows.value,
      serverSorted: true,
      adapter: badDir.adapter,
    })
    expect(sortBad.sort.value).toBeNull()
    expect(sortBad.ariaSortOf('value')).toBe('none')
    expect(sortBad.sortedRows.value).toBe(rows.value)
  })
})

describe('服务端排序共享 helper（#1370：serverRowSortQuery / watchRowSortChange）', () => {
  const FIELDS = { price: 'price', effect: 'position_effect' } as const

  it('serverRowSortQuery：无排序 / 未知列（含原型键）返回空对象；已排序映射白名单字段 + dir', () => {
    expect(serverRowSortQuery(null, FIELDS)).toEqual({})
    expect(serverRowSortQuery({ key: 'unknown', dir: 'asc' }, FIELDS)).toEqual({})
    expect(serverRowSortQuery({ key: 'toString', dir: 'asc' }, FIELDS)).toEqual({})
    expect(serverRowSortQuery({ key: 'price', dir: 'asc' }, FIELDS)).toEqual(
      { sort: 'price', dir: 'asc' },
    )
    expect(serverRowSortQuery({ key: 'effect', dir: 'desc' }, FIELDS)).toEqual(
      { sort: 'position_effect', dir: 'desc' },
    )
  })

  it('watchRowSortChange：非 immediate（首帧不触发），三态切换 / 取消排序各回调一次', async () => {
    const adapter = createTableRowSortAdapter({
      storage: new MemoryStorage(),
      getUserId: () => 7,
    })
    const sort = useTableRowSort<Row>({
      pageId: 'trading-data:orders',
      sortableKeys: () => ['price', 'effect'],
      rows: () => ROWS,
      serverSorted: true,
      adapter,
    })
    const seen: Array<string | null> = []
    watchRowSortChange(sort, () => {
      seen.push(sort.sortKey.value)
    })
    await nextTick()
    expect(seen).toEqual([])
    sort.toggleSort('price')
    await nextTick()
    expect(seen).toEqual(['price'])
    sort.toggleSort('price')
    await nextTick()
    expect(seen).toEqual(['price', 'price'])
    sort.toggleSort('price')
    await nextTick()
    expect(seen).toEqual(['price', 'price', null])
  })
})
