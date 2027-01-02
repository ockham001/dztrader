import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { nextTick } from 'vue'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { DOMWrapper, mount } from '@vue/test-utils'
import type { VueWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import DataView from '../DataView.vue'
import { useDataBrowserStore } from '@/stores/dataBrowser'
import { useDataImportStore } from '@/stores/dataImport'
import { useToastStore } from '@/stores/toast'
import { dataBrowserApi } from '@/api/dataBrowser'
import { COLUMN_WIDTHS_STORAGE_KEY } from '@/composables/dataBrowserColumnWidths'
import { TABLE_COLUMN_STATE_STORAGE_KEY } from '@/composables/useTableColumnState'
import { useAuthStore } from '@/stores/auth'
import { runDataRecovery } from '@/composables/dataRecovery'
import { ApiError } from '@/api/client'
import type { DataBrowserColumn, DataBrowserRow, DataBrowserTable } from '@/types/dataBrowser'
// 样式规则文本断言与交易数据四 tab 共用一份实现（#801 收敛四 tab，#808 纳入本页）。
import { createStyleRuleBody } from '../../components/trading/__tests__/styleRuleBody'
// 页面级夹具（RouterLink 替身 / flush / 登录）与两个子页 spec 共用一份（#846）。
import { RouterLinkStub, flushAsync, loginAs } from './dataPageTestHelpers'
// #1075 窄屏顺序加载：可编程视口桩（matchMedia 宽高条件 + setSize）与 IntersectionObserver 桩。
import { installIntersectionObserver, installViewport } from '@/test-utils/viewportStub'

// 数据管理页（#698 / 契约 rest §2.11 + §4）：表清单/列元数据来自 REST，滚动条映射数据库行号。
//
// 虚拟滚动容器：真实 RecycleScroller 依赖 DOM 尺寸/虚拟化逻辑（jsdom 无布局），
// 以同型 stub 替代（先例 components/logs/__tests__/LogViewerTab.spec.ts）：
// 根节点把原生 scroll 事件转发成组件事件（本页的防抖逻辑挂在这里），
// 并把 items 全量渲染出来——测试要能断言「渲染的是 offset 那一段行」。
// #699：stub 额外暴露 scrollToItem（真实组件同名 API），用于断言过滤/排序变化后
// 滚动位置回到首行——否则深位置过滤后视口会停在旧行号、只看到骨架。
vi.mock('vue-virtual-scroller', async () => {
  const { defineComponent, h, ref } = await import('vue')
  const RecycleScroller = defineComponent({
    name: 'RecycleScroller',
    props: {
      items: { type: Array, default: () => [] },
      itemSize: { type: Number, default: 0 },
      keyField: { type: [String, Function], default: 'id' },
      // #1075：窄屏顺序加载复用同一个 RecycleScroller（page-mode + 页面滚动根）；
      // 既有桌面用例不传这两个 prop，默认值与真实组件一致（false / undefined）。
      pageMode: { type: Boolean, default: false },
      scrollParent: { type: Object, default: undefined },
    },
    emits: ['scroll'],
    setup(props, { slots, emit, expose }) {
      const root = ref<HTMLElement | null>(null)
      expose({
        scrollToItem: (index: number) => {
          if (root.value) root.value.scrollTop = index * (props.itemSize as number)
        },
      })
      return () => h(
        'div',
        {
          ref: root,
          class: 'recycle-scroller-stub',
          onScroll: (event: Event) => { emit('scroll', event) },
        },
        (props.items as unknown[]).map((item, index) => h(
          'div',
          { class: 'recycle-scroller-stub__item' },
          slots.default?.({ item, index, active: true }),
        )),
      )
    },
  })
  return { RecycleScroller }
})

// 表清单 / 行查询走 REST：mock 掉端点模块，用例只观察「发了什么请求」与渲染结果。
vi.mock('@/api/dataBrowser', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/dataBrowser')>()
  return {
    ...actual,
    dataBrowserApi: { tables: vi.fn(), rows: vi.fn(), rowsDelete: vi.fn() },
  }
})

const INSTRUMENTS: DataBrowserTable = {
  name: 'instruments',
  label: '合约信息',
  deletable: true,
  // 删除语义（契约 rest §2.11.5）自 #734 起不再有 UI 载体：表对象没有 delete_hint 字段
  empty_hint: '合约字典为空——td 的 sync_instruments 未开启，登录后才会同步',
  columns: [
    { name: 'instrument_id', type: 'text', primary_key: true, not_null: true },
    { name: 'contract_size', type: 'real', primary_key: false, not_null: true },
  ],
}

/** DataView.vue 源码：样式断言用（scoped style 在 jsdom 里不注入，只能读源文件） */
const dataViewSource = readFileSync(
  join(dirname(fileURLToPath(import.meta.url)), '..', 'DataView.vue'),
  'utf8',
)

/** 布局样式表源码：#1075 顺序加载条件与 dashboard.css 的 `@media` 条件对齐断言用 */
const dashboardCssSource = readFileSync(
  join(dirname(fileURLToPath(import.meta.url)), '..', '..', 'assets', 'css', 'dashboard.css'),
  'utf8',
)

/**
 * 取 DataView.vue scoped style 里某选择器的规则体（选择器按整行字面量匹配）。
 *
 * 实现与交易数据四 tab 共用一份（`components/trading/__tests__/styleRuleBody.ts`：#801 收敛
 * 四 tab，#808 把本页也纳入）：jsdom 不注入 scoped 样式、也没有布局引擎，无法断言「滚动后
 * 列是否真的对齐」，因此横向滚动容器 / 冻结列的 CSS 只做**规则文本**断言（真实渲染与滚动
 * 联动由实机 viewport 验收覆盖）。
 */
const styleRuleBody = createStyleRuleBody(dataViewSource, 'DataView.vue')

// ===== #734 宽表 fixture：instruments 真实 15 列（列序 / 类型与 marketstore 声明一致）=====
const INSTRUMENT_COLUMNS: DataBrowserColumn[] = [
  { name: 'instrument_id', type: 'text', primary_key: true, not_null: true },
  { name: 'exchange_id', type: 'text', primary_key: false, not_null: true },
  { name: 'instrument_name', type: 'text', primary_key: false, not_null: false },
  { name: 'product_class', type: 'text', primary_key: false, not_null: true },
  { name: 'product_id', type: 'text', primary_key: false, not_null: false },
  { name: 'contract_size', type: 'real', primary_key: false, not_null: true },
  { name: 'step_size', type: 'real', primary_key: false, not_null: true },
  { name: 'price_tick', type: 'real', primary_key: false, not_null: true },
  { name: 'list_date', type: 'text', primary_key: false, not_null: true },
  { name: 'last_trade_date', type: 'text', primary_key: false, not_null: true },
  { name: 'option_type', type: 'text', primary_key: false, not_null: false },
  { name: 'option_strike', type: 'real', primary_key: false, not_null: false },
  { name: 'underlying_id', type: 'text', primary_key: false, not_null: false },
  { name: 'updated_at', type: 'text', primary_key: false, not_null: true },
  { name: 'gateway', type: 'text', primary_key: false, not_null: true },
]

const WIDE_INSTRUMENTS: DataBrowserTable = {
  name: 'instruments',
  label: '合约信息',
  deletable: true,
  columns: INSTRUMENT_COLUMNS,
}

/** 宽表行：15 列都有值（列宽 / 横滚用例只关心行能渲染） */
function stubWideRows(total = 30): void {
  vi.mocked(dataBrowserApi.rows).mockImplementation(async ({ offset = 0, limit = PAGE_SIZE }) => ({
    available: true,
    total,
    items: Array.from({ length: Math.max(0, Math.min(limit, total - offset)) }, (_, i) => (
      Object.fromEntries(INSTRUMENT_COLUMNS.map(column => [
        column.name,
        column.type === 'text' ? `${column.name}-${offset + i}` : offset + i,
      ]))
    )),
  }))
}

const SESSIONS: DataBrowserTable = {
  name: 'trading_sessions',
  label: '交易小节',
  deletable: true,
  columns: [
    { name: 'key', type: 'text', primary_key: true, not_null: true },
    { name: 'label', type: 'text', primary_key: false, not_null: true },
  ],
}

const TABLES = [INSTRUMENTS, SESSIONS]

/** 契约默认页大小（与 api/dataBrowser 的 DATA_BROWSER_PAGE_SIZE 一致） */
const PAGE_SIZE = 200

/** 安装默认 mock：instruments 有 1000 行、trading_sessions 有 10 行 */
function stubRowsByTable(): void {
  vi.mocked(dataBrowserApi.rows).mockImplementation(async ({ table, offset = 0, limit = PAGE_SIZE }) => {
    if (table === 'trading_sessions') {
      return {
        available: true,
        total: 10,
        items: Array.from({ length: Math.min(limit, 10) }, (_, i) => ({
          key: `row-${offset + i}`,
          label: `第 ${offset + i} 行`,
        })),
      }
    }
    return {
      available: true,
      total: 1000,
      items: Array.from({ length: Math.min(limit, PAGE_SIZE) }, (_, i) => ({
        instrument_id: `row-${offset + i}`,
        contract_size: offset + i,
      })),
    }
  })
}

/** 挂载页面并等首屏（表清单 + 第一页行）落地 */
async function mountLoadedView(): Promise<VueWrapper> {
  const wrapper = mount(DataView, { global: { stubs: { RouterLink: RouterLinkStub } } })
  await flushAsync()
  return wrapper
}

// ===== #1178 列宽引擎接入辅助 =====

/** #1178 按用户隔离的新列状态键（loginAs 后 auth.user.id = 1） */
const stateStorageKey = (userId: number): string => `${TABLE_COLUMN_STATE_STORAGE_KEY}:${userId}`

/** 某选择器下全部单元格的显式宽度（px） */
function cellWidthsIn(wrapper: VueWrapper, selector: string): number[] {
  return wrapper.findAll(selector).map(
    cell => Number.parseFloat((cell.element as HTMLElement).style.width),
  )
}

/** 表头逐列宽度（px，顺序 = 当前表列声明序） */
function headerWidthsOf(wrapper: VueWrapper): number[] {
  return cellWidthsIn(wrapper, '[data-test="data-columns"] .data-view__cell')
}

/** 第一行数据行的逐列宽度（px） */
function firstRowWidthsOf(wrapper: VueWrapper): number[] {
  return wrapper.find('[data-test="data-row"]').findAll('.data-view__cell').map(
    cell => Number.parseFloat((cell.element as HTMLElement).style.width),
  )
}

/** 某列的表头宽度（px） */
function headerWidthByName(wrapper: VueWrapper, table: DataBrowserTable, name: string): number {
  const index = table.columns.findIndex(column => column.name === name)
  expect(index, `表 ${table.name} 缺少列 ${name}`).toBeGreaterThanOrEqual(0)
  return headerWidthsOf(wrapper)[index]!
}

/** 按表 mock 行查询（分表返回全部已加载行） */
function stubRowsFor(tableRows: Record<string, DataBrowserRow[]>): void {
  vi.mocked(dataBrowserApi.rows).mockImplementation(async ({ table, offset = 0, limit = PAGE_SIZE }) => {
    const rows = tableRows[table] ?? []
    return {
      available: true,
      total: rows.length,
      items: rows.slice(offset, offset + limit),
    }
  })
}

/** 挂载单表列宽探针页（表清单 + 行查询） */
async function mountTable(table: DataBrowserTable, rows: DataBrowserRow[]): Promise<VueWrapper> {
  vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: [table] })
  stubRowsFor({ [table.name]: rows })
  return mountLoadedView()
}

/** 列宽探针列定义（not_null 对列宽无影响，统一 true） */
function probeColumn(
  name: string,
  type: DataBrowserColumn['type'],
  primaryKey = false,
): DataBrowserColumn {
  return { name, type, primary_key: primaryKey, not_null: true }
}

/** 列宽探针表（注册表项最小形状） */
function probeTable(name: string, columns: DataBrowserColumn[]): DataBrowserTable {
  return { name, label: '列宽探针', deletable: false, columns }
}

// ===== #700 删除行用例的辅助函数 =====

/**
 * 小结果集行查询 mock：选择/对话框用例只需少量行。
 * 真实 RecycleScroller 的 stub 会全量渲染 items（骨架也算），1000 行会让每个用例慢 0.5s+。
 */
function stubSmallRows(total: number): void {
  vi.mocked(dataBrowserApi.rows).mockImplementation(async ({ offset = 0, limit = PAGE_SIZE }) => ({
    available: true,
    total,
    items: Array.from(
      { length: Math.max(0, Math.min(limit, total - offset)) },
      (_, i) => ({ instrument_id: `row-${offset + i}`, contract_size: offset + i }),
    ),
  }))
}

/** 勾选表格第 rowIndex 行（行号 = data-row-index，不是已加载数组下标） */
async function toggleRow(wrapper: VueWrapper, rowIndex: number): Promise<void> {
  const box = wrapper.find(`[data-row-index="${rowIndex}"] [data-test="data-row-select"]`)
  expect(box.exists(), `第 ${rowIndex} 行缺少选择框`).toBe(true)
  await box.setValue(true)
  await flushAsync()
}

/** Modal 已 Teleport 到 body（#1119）：对话框内元素不在 wrapper 内，统一从 document.body 查 */
const bodyDom = () => new DOMWrapper(document.body)

// 用例结束确认 Teleport 到 body 的弹窗无残留并兜底清理，避免跨用例 DOM 泄漏（#1119）
afterEach(() => {
  const leaked = document.body.querySelector('[role="dialog"]')
  document.body.querySelectorAll('.modal-overlay').forEach((el) => el.remove())
  document.body.style.overflow = ''
  expect(leaked, '用例结束时 body 留有残留对话框').toBeNull()
})

/** 点击「删除所选」打开统一确认对话框（需已登录 admin 且已选行） */
async function openDeleteDialog(wrapper: VueWrapper): Promise<void> {
  await wrapper.find('[data-test="data-delete-selected"]').trigger('click')
  await flushAsync()
}

/** 手工控制的 promise（pending 用例固定回包时机） */
function deferred<T>(): { promise: Promise<T>; resolve: (value: T) => void } {
  let resolve!: (value: T) => void
  const promise = new Promise<T>(resolved => { resolve = resolved })
  return { promise, resolve }
}

describe('DataView（#698 数据管理页）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    // 列宽覆盖会持久化到 localStorage：用例之间必须隔离（#734）
    localStorage.clear()
    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: TABLES })
    vi.mocked(dataBrowserApi.rowsDelete).mockResolvedValue({ deleted: 1 })
    stubRowsByTable()
  })

  afterEach(() => {
    vi.useRealTimers()
  })

  it('首屏：标题「数据管理」+ 表清单来自 REST + 选第一张表并显示真实表名与总行数', async () => {
    const wrapper = await mountLoadedView()

    expect(wrapper.find('h1').text()).toBe('数据管理')
    // 下拉文案 = 注册表中文标签（不是硬编码）
    expect(wrapper.find('.ds-dropdown__trigger').text()).toContain('合约信息')
    // 标题旁小字 = 真实表名（与 DB Browser 对照）
    expect(wrapper.find('[data-test="data-table-name"]').text()).toBe('instruments')
    // 总行数（AC：显示当前表总行数）
    expect(wrapper.find('[data-test="data-total"]').text()).toBe('共 1000 行')
    expect(dataBrowserApi.tables).toHaveBeenCalledTimes(1)
    expect(vi.mocked(dataBrowserApi.rows)).toHaveBeenCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
    })
    wrapper.unmount()
  })

  it('列由 API 列元数据顺序渲染（不过滤不重排），主键列带标记', async () => {
    const wrapper = await mountLoadedView()

    const headers = wrapper.findAll('[data-test="data-columns"] > span')
    expect(headers).toHaveLength(2)
    expect(headers[0].text()).toContain('instrument_id')
    expect(headers[1].text()).toContain('contract_size')
    // 主键标记来自 primary_key 字段（不是前端按列名猜）
    const pk = wrapper.findAll('[data-test="data-column-pk"]')
    expect(pk).toHaveLength(1)
    expect(headers[0].find('[data-test="data-column-pk"]').exists()).toBe(true)
    expect(pk[0].text()).toBe('主键')
    wrapper.unmount()
  })

  it('Dropdown 选表：切表后重拉 offset=0，表名小字与列头同步更新', async () => {
    const wrapper = await mountLoadedView()

    await wrapper.find('.ds-dropdown__trigger').trigger('click')
    const option = wrapper.findAll('.ds-dropdown__item').find(item => item.text().includes('交易小节'))
    expect(option, '下拉里缺少第二张表的选项').toBeTruthy()
    await option!.trigger('click')
    await flushAsync()

    expect(wrapper.find('[data-test="data-table-name"]').text()).toBe('trading_sessions')
    expect(wrapper.find('.ds-dropdown__trigger').text()).toContain('交易小节')
    expect(vi.mocked(dataBrowserApi.rows)).toHaveBeenLastCalledWith({
      table: 'trading_sessions',
      offset: 0,
      limit: PAGE_SIZE,
    })
    // 列清单换成新表的（来自 responses 前的 tables 端点，不残留旧表列）
    const headers = wrapper.findAll('[data-test="data-columns"] > span')
    expect(headers.map(header => header.text())).toEqual(['key 主键', 'label'])
    wrapper.unmount()
  })

  it('拖拽期间零请求；停顿 150ms 后只发一次，offset = floor(比例 × total)，并渲染该段行', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    expect(rowsMock).toHaveBeenCalledTimes(1)  // 首屏第一页

    const scroller = wrapper.find('.recycle-scroller-stub')
    const scrollerElement = scroller.element as HTMLElement
    vi.useFakeTimers()

    // 拖到 60%：total=1000、行高 36 → scrollTop = 0.6 × 1000 × 36 = 21600 → offset 600
    scrollerElement.scrollTop = 21600
    await scroller.trigger('scroll')
    await vi.advanceTimersByTimeAsync(100)
    // 拖拽中持续来事件：每次重置停顿计时器
    scrollerElement.scrollTop = 21600
    await scroller.trigger('scroll')
    await vi.advanceTimersByTimeAsync(149)

    // 拖拽期间零请求；目标行尚未加载 → 骨架
    expect(rowsMock).toHaveBeenCalledTimes(1)
    expect(wrapper.find('[data-row-index="600"] [data-test="data-skeleton"]').exists()).toBe(true)

    // 停顿满 150ms：只发一次请求，offset 由滚动位置映射数据库行号
    await vi.advanceTimersByTimeAsync(1)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 600,
      limit: PAGE_SIZE,
    })

    // 渲染的是该段行（不是已加载数组的前 200 行）
    const row600 = wrapper.find('[data-row-index="600"]')
    expect(row600.exists()).toBe(true)
    expect(row600.text()).toContain('row-600')
    expect(row600.find('[data-test="data-skeleton"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('停在已加载窗口末尾：松手后补拉，视口内的行不是永久骨架', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    expect(rowsMock).toHaveBeenCalledTimes(1)  // 首屏 [0, 200)

    const scroller = wrapper.find('.recycle-scroller-stub')
    vi.useFakeTimers()

    // 停在数据库第 190 行：视口会看到 200–210 行（尚未加载）——若只按「首行已在窗口内」
    // 去重，这些行会恒为骨架且永不发请求；必须补拉。
    ;(scroller.element as HTMLElement).scrollTop = 190 * 36
    await scroller.trigger('scroll')
    await vi.advanceTimersByTimeAsync(150)
    await flushAsync()

    expect(rowsMock).toHaveBeenCalledTimes(2)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 190,
      limit: PAGE_SIZE,
    })
    const row200 = wrapper.find('[data-row-index="200"]')
    expect(row200.text()).toContain('row-200')
    expect(row200.find('[data-test="data-skeleton"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('滚到底部：offset clamp 到 total-1（不请求越界行号）', async () => {
    const wrapper = await mountLoadedView()
    const scroller = wrapper.find('.recycle-scroller-stub')
    vi.useFakeTimers()

    // 远超内容高度：位置映射必须收敛到最后一行（total-1），不是越界的巨大 offset
    ;(scroller.element as HTMLElement).scrollTop = 10_000_000
    await scroller.trigger('scroll')
    await vi.advanceTimersByTimeAsync(150)
    await flushAsync()

    expect(vi.mocked(dataBrowserApi.rows)).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 999,
      limit: PAGE_SIZE,
    })
    wrapper.unmount()
  })

  it('NULL 显示为 NULL（空串与 NULL 可区分，同页口径一致）', async () => {
    vi.mocked(dataBrowserApi.rows).mockResolvedValue({
      available: true,
      total: 2,
      items: [
        { instrument_id: 'rb1', contract_size: null },
        { instrument_id: '', contract_size: 0 },
      ],
    })
    const wrapper = await mountLoadedView()

    expect(wrapper.find('[data-row-index="0"]').text()).toContain('NULL')
    // 空串不是 NULL：不得渲染成 NULL 字样
    expect(wrapper.find('[data-row-index="1"]').text()).not.toContain('NULL')
    wrapper.unmount()
  })

  it('降级（available:false）：显示降级提示，不渲染空态、不显示 0 行', async () => {
    vi.mocked(dataBrowserApi.rows).mockResolvedValue({ available: false, reason: 'not_found' })
    const wrapper = await mountLoadedView()

    const degraded = wrapper.find('[data-test="data-degraded"]')
    expect(degraded.exists()).toBe(true)
    expect(degraded.text()).toContain('行情库不可用')
    expect(degraded.text()).toContain('尚未建立')
    // 与空表严格区分：不得同时渲染空态，也不得用「共 0 行」冒充
    expect(wrapper.find('[data-test="data-empty"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="data-total"]').exists()).toBe(false)
    expect(wrapper.text()).not.toContain('共 0 行')
    expect(wrapper.find('[data-test="data-row"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('空表（available:true,total=0）：显示注册表的 empty_hint（含 sync_instruments 说明）', async () => {
    vi.mocked(dataBrowserApi.rows).mockResolvedValue({ available: true, total: 0, items: [] })
    const wrapper = await mountLoadedView()

    const empty = wrapper.find('[data-test="data-empty"]')
    expect(empty.exists()).toBe(true)
    // empty_hint 原样来自注册表（合约字典为空 → 解释 sync_instruments 未开启）
    expect(wrapper.find('[data-test="data-empty-hint"]').text()).toContain('sync_instruments')
    // 空表不是降级
    expect(wrapper.find('[data-test="data-degraded"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="data-total"]').text()).toBe('共 0 行')
    expect(wrapper.find('[data-test="data-row"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('无过滤且 total=0：仍走原空态分支（empty_hint），不出现「无匹配行」提示', async () => {
    vi.mocked(dataBrowserApi.rows).mockResolvedValue({ available: true, total: 0, items: [] })
    const wrapper = await mountLoadedView()

    expect(wrapper.find('[data-test="data-empty"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="data-empty-hint"]').text()).toContain('sync_instruments')
    // 「无匹配行」只属于过滤态；无过滤的空表是「表为空」，两者不得混
    expect(wrapper.find('[data-test="data-no-matches"]').exists()).toBe(false)
    // 空表态维持 #698 版式：不渲染表头/过滤行
    expect(wrapper.find('[data-test="data-filter-row"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('有过滤且 total=0：保留表头/过滤行，数据区提示「无匹配行」而非空态', async () => {
    const wrapper = await mountLoadedView()
    vi.useFakeTimers()
    // 过滤后命中 0 行（不是表为空）
    vi.mocked(dataBrowserApi.rows).mockResolvedValue({ available: true, total: 0, items: [] })

    await wrapper.find(TEXT_INPUT).setValue('zzz')
    await wrapper.find(TEXT_INPUT).trigger('keydown', { key: 'Enter' })
    await flushAsync()

    // 过滤行仍在：用户可以在当前结果上继续调整，而不是被迫先全部清空
    expect(wrapper.find('[data-test="data-columns"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="data-filter-row"]').exists()).toBe(true)
    const noMatches = wrapper.find('[data-test="data-no-matches"]')
    expect(noMatches.exists()).toBe(true)
    expect(noMatches.text()).toBe('无匹配行，调整过滤条件或点『清空过滤』')
    // 不显示「表为空 / empty_hint」——那不是本表的事实
    expect(wrapper.find('[data-test="data-empty"]').exists()).toBe(false)
    expect(wrapper.text()).not.toContain('sync_instruments')
    // 页头「共 0 行」与清空按钮保持可用
    expect(wrapper.find('[data-test="data-total"]').text()).toBe('共 0 行')
    expect(wrapper.find('[data-test="data-clear-filters"]').attributes('disabled')).toBeUndefined()

    // 清空过滤后回到无过滤口径：本表实际非空 → 表格恢复
    vi.mocked(dataBrowserApi.rows).mockResolvedValue({
      available: true,
      total: 1000,
      items: Array.from({ length: PAGE_SIZE }, (_, i) => ({
        instrument_id: `row-${i}`,
        contract_size: i,
      })),
    })
    await wrapper.find('[data-test="data-clear-filters"]').trigger('click')
    await flushAsync()
    expect(wrapper.find('[data-test="data-no-matches"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="data-row"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('无 empty_hint 的表为空时回落到通用空态文案（不硬编码 sync_instruments）', async () => {
    vi.mocked(dataBrowserApi.rows).mockImplementation(async ({ table, limit = PAGE_SIZE }) => {
      if (table === 'trading_sessions') return { available: true, total: 0, items: [] }
      return {
        available: true,
        total: 1000,
        items: Array.from({ length: Math.min(limit, PAGE_SIZE) }, (_, i) => ({
          instrument_id: `row-${i}`,
          contract_size: i,
        })),
      }
    })
    const wrapper = await mountLoadedView()

    await wrapper.find('.ds-dropdown__trigger').trigger('click')
    const option = wrapper.findAll('.ds-dropdown__item').find(item => item.text().includes('交易小节'))
    await option!.trigger('click')
    await flushAsync()

    expect(wrapper.find('[data-test="data-empty"]').exists()).toBe(true)
    const hint = wrapper.find('[data-test="data-empty-hint"]').text()
    expect(hint).toBe('当前表没有数据')
    expect(hint).not.toContain('sync_instruments')
    wrapper.unmount()
  })

  it('卸载时取消未到期的滚动停顿计时器（不在卸载后打请求）', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    const scroller = wrapper.find('.recycle-scroller-stub')
    vi.useFakeTimers()

    ;(scroller.element as HTMLElement).scrollTop = 3600
    await scroller.trigger('scroll')
    wrapper.unmount()
    await vi.advanceTimersByTimeAsync(200)

    expect(rowsMock).toHaveBeenCalledTimes(1)  // 仅首屏第一页
  })

  it('行查询失败：显示错误提示，不把已有首屏行清成空态', async () => {
    vi.mocked(dataBrowserApi.rows).mockRejectedValue(new Error('timeout'))
    const wrapper = await mountLoadedView()

    expect(wrapper.find('[data-test="data-rows-error"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="data-degraded"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="data-empty"]').exists()).toBe(false)
    wrapper.unmount()
  })

  // ===== #699：表头排序 + 过滤行（契约 rest §2.11.3 + §4）=====

  /** 文本列过滤输入框（instrument_id） */
  const TEXT_INPUT = '[data-test="data-filter-input-instrument_id"]'
  /** 数值列过滤输入框（contract_size） */
  const NUM_INPUT = '[data-test="data-filter-input-contract_size"]'

  it('过滤行按列类型裁剪运算符：text 6 种、数值 7 种（不出现对方类型运算符）', async () => {
    const wrapper = await mountLoadedView()

    // 过滤行每列一个单元格，运算符下拉是契约 token（显示中文标签、发送 token）
    expect(wrapper.find('[data-test="data-filter-row"]').exists()).toBe(true)
    const textOps = wrapper.findAll('[data-test="data-filter-op-instrument_id"] option')
      .map(option => option.attributes('value'))
    expect(textOps).toEqual(['contains', 'eq', 'ne', 'begins', 'ends', 'is_null'])

    const numericOps = wrapper.findAll('[data-test="data-filter-op-contract_size"] option')
      .map(option => option.attributes('value'))
    expect(numericOps).toEqual(['eq', 'ne', 'gt', 'ge', 'lt', 'le', 'between'])
    // 文本列不出现数值专用运算符，反之亦然
    expect(textOps).not.toContain('between')
    expect(textOps).not.toContain('gt')
    expect(numericOps).not.toContain('contains')
    expect(numericOps).not.toContain('is_null')
    wrapper.unmount()
  })

  it('过滤输入防抖 300ms：连续输入只在停顿后发一次（中间无逐字符请求）', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    expect(rowsMock).toHaveBeenCalledTimes(1)  // 首屏第一页
    vi.useFakeTimers()

    const input = wrapper.find(TEXT_INPUT)
    await input.setValue('r')
    await input.setValue('rb')
    await input.setValue('rb2')

    // 停顿未满 300ms：一次请求都不发（否则 dzweb 单 IO 线程会被逐字符请求挤爆）
    await vi.advanceTimersByTimeAsync(299)
    expect(rowsMock).toHaveBeenCalledTimes(1)

    // 停顿满 300ms：只发一次，且带最后输入的过滤条件、offset=0
    await vi.advanceTimersByTimeAsync(1)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'instrument_id', op: 'contains', value: 'rb2' }],
    })
    wrapper.unmount()
  })

  it('过滤输入回车立即发请求（不等防抖 300ms，且不再补发一次）', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    vi.useFakeTimers()

    const input = wrapper.find(TEXT_INPUT)
    await input.setValue('ag')
    await input.trigger('keydown', { key: 'Enter' })
    await flushAsync()

    expect(rowsMock).toHaveBeenCalledTimes(2)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'instrument_id', op: 'contains', value: 'ag' }],
    })

    // 回车已清掉该列的防抖计时器：300ms 后不得再补一次
    await vi.advanceTimersByTimeAsync(400)
    expect(rowsMock).toHaveBeenCalledTimes(2)
    wrapper.unmount()
  })

  it('视图重挂载（路由离开再回来）：过滤输入按 store.filters 回填，不出现「查询带过滤、输入框空白」', async () => {
    const wrapper = await mountLoadedView()
    vi.useFakeTimers()
    const input = wrapper.find(TEXT_INPUT)
    await input.setValue('rb2')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()

    const store = useDataBrowserStore()
    expect(store.filters).toEqual([
      { column: 'instrument_id', op: 'contains', value: 'rb2' },
    ])
    wrapper.unmount()

    // 模拟路由重新进入：同一 Pinia 实例（store 是单例、条件跨组件生命周期保留）、新组件实例
    const remounted = await mountLoadedView()
    expect(store.filters).toHaveLength(1)
    expect((remounted.find(TEXT_INPUT).element as HTMLInputElement).value).toBe('rb2')
    // 重拉第一页仍带同一过滤条件（不是「输入框空白但查询还在过滤」的错位）
    expect(vi.mocked(dataBrowserApi.rows)).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'instrument_id', op: 'contains', value: 'rb2' }],
    })
    remounted.unmount()
  })

  it('过滤变化后 offset 归零：深位置滚动后输入过滤，新请求从 0 开始且滚动回到首行', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    const scroller = wrapper.find('.recycle-scroller-stub')
    vi.useFakeTimers()

    // 先滚到第 600 行触发一次深位置请求
    ;(scroller.element as HTMLElement).scrollTop = 21600
    await scroller.trigger('scroll')
    await vi.advanceTimersByTimeAsync(150)
    await flushAsync()
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 600,
      limit: PAGE_SIZE,
    })

    const input = wrapper.find(TEXT_INPUT)
    await input.setValue('rb')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()

    // 结果集行号已变：必须从 offset=0 重拉（不是沿用 600）
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'instrument_id', op: 'contains', value: 'rb' }],
    })
    // 视口回到首行：否则深位置过滤后只会看到骨架
    expect((scroller.element as HTMLElement).scrollTop).toBe(0)
    wrapper.unmount()
  })

  it('表头点击三态循环：none→asc→desc→none，显示 ▲/▼ 指示', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    const header = (): ReturnType<VueWrapper['find']> =>
      wrapper.find('[data-test="data-sort-contract_size"]')

    await header().trigger('click')
    await flushAsync()
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
      sort: 'contract_size',
      dir: 'asc',
    })
    expect(header().text()).toContain('▲')

    await header().trigger('click')
    await flushAsync()
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
      sort: 'contract_size',
      dir: 'desc',
    })
    expect(header().text()).toContain('▼')

    // 第三次点击回默认业务键升序：请求里不再带 sort/dir，指示消失
    await header().trigger('click')
    await flushAsync()
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
    })
    expect(header().text()).not.toContain('▲')
    expect(header().text()).not.toContain('▼')
    expect(rowsMock).toHaveBeenCalledTimes(4)  // 首屏 + 三次点击
    wrapper.unmount()
  })

  it('过滤与排序叠加：合并进同一请求（服务端 AND + 排序），不从 offset 600 续用', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    vi.useFakeTimers()

    await wrapper.find('[data-test="data-sort-contract_size"]').trigger('click')
    await flushAsync()

    const input = wrapper.find(TEXT_INPUT)
    await input.setValue('rb')
    await input.trigger('keydown', { key: 'Enter' })
    await flushAsync()

    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
      sort: 'contract_size',
      dir: 'asc',
      filters: [{ column: 'instrument_id', op: 'contains', value: 'rb' }],
    })
    wrapper.unmount()
  })

  it('is_null 隐藏值输入框，选中即按无 value 条件过滤', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    const select = wrapper.find('[data-test="data-filter-op-instrument_id"]')
    expect(wrapper.find(TEXT_INPUT).exists()).toBe(true)

    await select.setValue('is_null')
    await flushAsync()

    expect(wrapper.find(TEXT_INPUT).exists()).toBe(false)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'instrument_id', op: 'is_null' }],
    })
    wrapper.unmount()
  })

  it('between：两个输入框，两端都填才生效（只填一端不发请求）', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    vi.useFakeTimers()

    await wrapper.find('[data-test="data-filter-op-contract_size"]').setValue('between')
    await flushAsync()
    const low = wrapper.find('[data-test="data-filter-low-contract_size"]')
    const high = wrapper.find('[data-test="data-filter-high-contract_size"]')
    expect(low.exists()).toBe(true)
    expect(high.exists()).toBe(true)

    await low.setValue('10')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(1)  // 只填一端 = 不生效，不发请求

    await high.setValue('20')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'contract_size', op: 'between', value: [10, 20] }],
    })

    // 下限 > 上限：闭区间非法，前端兜底不发请求（权威校验在后端 400）
    await low.setValue('30')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)

    // 改回合法区间后重新生效
    await low.setValue('5')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(3)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'contract_size', op: 'between', value: [5, 20] }],
    })
    wrapper.unmount()
  })

  it('数值框空串视为该列无过滤；非数字不发请求（前端兜底，权威校验在后端）', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    vi.useFakeTimers()

    await wrapper.find(NUM_INPUT).setValue('10')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'contract_size', op: 'eq', value: 10 }],
    })

    // 非数字：不发请求（不发非法参数去换后端 400）
    await wrapper.find(NUM_INPUT).setValue('abc')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)

    // 清空：该列回到「无过滤」，请求里不再有 filters
    await wrapper.find(NUM_INPUT).setValue('')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(3)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
    })
    wrapper.unmount()
  })

  it('一键清空过滤：清空全部条件 + 输入框复位 + offset 归零重拉', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    vi.useFakeTimers()

    const clear = (): ReturnType<VueWrapper['find']> =>
      wrapper.find('[data-test="data-clear-filters"]')
    expect(clear().exists()).toBe(true)
    // 无过滤时按钮禁用
    expect(clear().attributes('disabled')).toBeDefined()

    await wrapper.find(TEXT_INPUT).setValue('rb')
    await wrapper.find(TEXT_INPUT).trigger('keydown', { key: 'Enter' })
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)
    expect(clear().attributes('disabled')).toBeUndefined()

    await clear().trigger('click')
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(3)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
    })
    expect((wrapper.find(TEXT_INPUT).element as HTMLInputElement).value).toBe('')
    expect(clear().attributes('disabled')).toBeDefined()
    wrapper.unmount()
  })

  it('504（查询超时）：行错误区显示「排序太慢，请先加过滤」', async () => {
    vi.mocked(dataBrowserApi.rows).mockRejectedValue(
      new ApiError(504, { error: 'query timeout, add filters first', code: 'query_timeout' }),
    )
    const wrapper = await mountLoadedView()

    const error = wrapper.find('[data-test="data-rows-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toBe('排序太慢，请先加过滤')
    wrapper.unmount()
  })

  it('过滤行与表头/数据行共用 .data-view__cell 布局类，虚拟滚动行高仍为 36px', async () => {
    const wrapper = await mountLoadedView()

    const filterCells = wrapper.findAll('[data-test="data-filter-row"] .data-view__cell')
    expect(filterCells).toHaveLength(2)  // 每列一个，与列数一致
    // 列对齐只靠同一组 .data-view__cell：过滤行不得另写一套列宽
    for (const cell of filterCells) expect(cell.classes()).toContain('data-view__cell')
    // 既有行高不变（#698 AC）：虚拟滚动 item-size 仍是 36
    const scroller = wrapper.findComponent({ name: 'RecycleScroller' })
    expect(scroller.props('itemSize')).toBe(36)
    wrapper.unmount()
  })

  // ===== #700：删除行（契约 rest §2.11.4 / §2.11.5 + §4）=====

  it('非 admin：删除入口禁用，并在工具条用可见文案说明原因（不靠 title 属性）', async () => {
    stubSmallRows(3)
    const wrapper = await mountLoadedView()

    const button = wrapper.find('[data-test="data-delete-selected"]')
    expect(button.exists()).toBe(true)
    expect(button.attributes('disabled')).toBeDefined()
    const hint = wrapper.find('[data-test="data-delete-admin-hint"]')
    expect(hint.exists()).toBe(true)
    expect(hint.text()).toBe('仅管理员可删除行')
    wrapper.unmount()
  })

  it('admin：勾选两行显示「已选 2 行」，删除按钮可用且原因文案消失', async () => {
    loginAs('admin')
    stubSmallRows(3)
    const wrapper = await mountLoadedView()

    expect(wrapper.find('[data-test="data-delete-admin-hint"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="data-selected-count"]').text()).toBe('已选 0 行')
    expect(wrapper.find('[data-test="data-delete-selected"]').attributes('disabled')).toBeDefined()

    await toggleRow(wrapper, 0)
    await toggleRow(wrapper, 1)

    expect(wrapper.find('[data-test="data-selected-count"]').text()).toBe('已选 2 行')
    expect(wrapper.find('[data-test="data-delete-selected"]').attributes('disabled')).toBeUndefined()
    wrapper.unmount()
  })

  it('单行对话框显示业务键值（instrument_id = 值），且**没有**「不再提示」', async () => {
    loginAs('admin')
    stubSmallRows(3)
    const wrapper = await mountLoadedView()

    await toggleRow(wrapper, 0)
    await openDeleteDialog(wrapper)

    expect(bodyDom().find('[data-test="data-delete-dialog"]').exists()).toBe(true)
    expect(bodyDom().find('[data-test="data-delete-single-key"]').text())
      .toBe('instrument_id = row-0')
    // 破坏性操作每次都确认：不得出现「不再提示」入口
    expect(bodyDom().get('[data-test="data-delete-dialog"]').text()).not.toContain('不再提示')
    expect(bodyDom().find('[data-test="data-delete-dont-ask"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('批量对话框：「已选 6 行」+ 前 5 个主键 + 「等 6 项」', async () => {
    loginAs('admin')
    stubSmallRows(8)
    const wrapper = await mountLoadedView()

    for (const index of [0, 1, 2, 3, 4, 5]) await toggleRow(wrapper, index)
    await openDeleteDialog(wrapper)

    expect(bodyDom().find('[data-test="data-delete-batch-count"]').text()).toBe('6')
    const preview = bodyDom().findAll('[data-test="data-delete-preview-key"]')
      .map(node => node.text())
    expect(preview).toEqual(['row-0', 'row-1', 'row-2', 'row-3', 'row-4'])
    expect(bodyDom().find('[data-test="data-delete-more"]').text()).toBe('等 6 项')
    expect(bodyDom().get('[data-test="data-delete-dialog"]').text()).not.toContain('不再提示')
    wrapper.unmount()
  })

  it('确认删除：调用删除端点、关闭弹窗、清空选择并按当前查询刷新列表', async () => {
    loginAs('admin')
    stubSmallRows(3)
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    const rowsCallsBefore = rowsMock.mock.calls.length

    await toggleRow(wrapper, 0)
    await toggleRow(wrapper, 1)
    await openDeleteDialog(wrapper)
    await bodyDom().find('[data-test="data-delete-confirm"]').trigger('click')
    await flushAsync()

    // 单行/多选走同一条路径：一次批量请求，body 只含业务键列
    expect(dataBrowserApi.rowsDelete).toHaveBeenCalledTimes(1)
    expect(dataBrowserApi.rowsDelete).toHaveBeenCalledWith('instruments', [
      { instrument_id: 'row-0' },
      { instrument_id: 'row-1' },
    ])
    expect(bodyDom().find('[data-test="data-delete-dialog"]').exists()).toBe(false)
    // 删除成功自行刷新当前查询（本页不广播 data_changed）
    expect(rowsMock.mock.calls.length).toBeGreaterThan(rowsCallsBefore)
    expect(wrapper.find('[data-test="data-selected-count"]').text()).toBe('已选 0 行')
    wrapper.unmount()
  })

  it('pending 期间确认按钮禁用，重复点击不会重复提交', async () => {
    loginAs('admin')
    stubSmallRows(3)
    const wrapper = await mountLoadedView()
    await toggleRow(wrapper, 0)

    const pendingDelete = deferred<{ deleted: number }>()
    vi.mocked(dataBrowserApi.rowsDelete).mockReturnValueOnce(pendingDelete.promise)
    await openDeleteDialog(wrapper)
    const confirm = (): ReturnType<VueWrapper['find']> =>
      bodyDom().find('[data-test="data-delete-confirm"]')

    await confirm().trigger('click')
    await nextTick()
    expect(confirm().attributes('disabled')).toBeDefined()
    await confirm().trigger('click')
    expect(dataBrowserApi.rowsDelete).toHaveBeenCalledTimes(1)

    pendingDelete.resolve({ deleted: 1 })
    await flushAsync()
    expect(bodyDom().find('[data-test="data-delete-dialog"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('删除失败（500 delete_failed）：关闭弹窗并显示「结果未确认」真错误，列表仍被刷新', async () => {
    loginAs('admin')
    stubSmallRows(3)
    const wrapper = await mountLoadedView()
    const rowsCallsBefore = vi.mocked(dataBrowserApi.rows).mock.calls.length
    await toggleRow(wrapper, 0)
    vi.mocked(dataBrowserApi.rowsDelete).mockRejectedValueOnce(
      new ApiError(500, { error: 'delete failed', code: 'delete_failed' }),
    )

    await openDeleteDialog(wrapper)
    await bodyDom().find('[data-test="data-delete-confirm"]').trigger('click')
    await flushAsync()

    expect(bodyDom().find('[data-test="data-delete-dialog"]').exists()).toBe(false)
    const banner = wrapper.find('[data-test="data-delete-error"]')
    expect(banner.exists()).toBe(true)
    expect(banner.text()).toContain('未确认')
    expect(banner.text()).not.toContain('已删除')
    // 结果未知 → 自动刷新（GET），但不重试删除
    expect(vi.mocked(dataBrowserApi.rows).mock.calls.length).toBeGreaterThan(rowsCallsBefore)
    expect(dataBrowserApi.rowsDelete).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('删除成功后按删除前滚动位置重算 offset（不是归零），并定位到该行', async () => {
    loginAs('admin')
    stubSmallRows(200)
    const wrapper = await mountLoadedView()
    const scroller = wrapper.find('.recycle-scroller-stub')
    vi.useFakeTimers()

    // 滚到第 20 行并停顿（触发一次该段加载）
    ;(scroller.element as HTMLElement).scrollTop = 20 * 36
    await scroller.trigger('scroll')
    await vi.advanceTimersByTimeAsync(150)
    await flushAsync()
    vi.useRealTimers()

    await toggleRow(wrapper, 20)
    await openDeleteDialog(wrapper)
    await bodyDom().find('[data-test="data-delete-confirm"]').trigger('click')
    await flushAsync()

    const calls = vi.mocked(dataBrowserApi.rows).mock.calls
    const lastQuery = calls[calls.length - 1][0] as { offset: number }
    expect(lastQuery.offset).toBe(20)
    expect((scroller.element as HTMLElement).scrollTop).toBe(20 * 36)
    wrapper.unmount()
  })

  it('删除成功 → 删除条数进常驻结果节点；与失败条互斥（ADR 0080 决策 4）', async () => {
    loginAs('admin')
    stubSmallRows(3)
    const wrapper = await mountLoadedView()
    vi.mocked(dataBrowserApi.rowsDelete).mockResolvedValueOnce({ deleted: 1 })

    await toggleRow(wrapper, 0)
    await openDeleteDialog(wrapper)
    await bodyDom().find('[data-test="data-delete-confirm"]').trigger('click')
    await flushAsync()

    // 删除条数是用户要留存/核对的信息 → 常驻行内文本（不再走瞬态 toast）
    const result = wrapper.find('[data-test="data-delete-result"]')
    expect(result.exists()).toBe(true)
    expect(result.text()).toBe('已删除 1 行')
    expect(result.attributes('role')).toBe('status')
    // 成功 / 失败互斥：成功时不渲染错误条
    expect(wrapper.find('[data-test="data-delete-error"]').exists()).toBe(false)
    expect(useToastStore().items).toHaveLength(0)
    wrapper.unmount()
  })

  it('deleted=0 → 结果节点说「没有行被删除」，不说成「已删除」', async () => {
    loginAs('admin')
    stubSmallRows(3)
    const wrapper = await mountLoadedView()
    vi.mocked(dataBrowserApi.rowsDelete).mockResolvedValueOnce({ deleted: 0 })

    await toggleRow(wrapper, 0)
    await openDeleteDialog(wrapper)
    await bodyDom().find('[data-test="data-delete-confirm"]').trigger('click')
    await flushAsync()

    const result = wrapper.find('[data-test="data-delete-result"]')
    expect(result.text()).toBe('没有行被删除（可能已被删除）')
    expect(result.text()).not.toContain('已删除 ')
    expect(wrapper.find('[data-test="data-delete-error"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('删除语义提示全链删除：页面不再出现「尽力而为」提示，确认框为中性通用文案', async () => {
    loginAs('admin')
    stubSmallRows(3)
    const wrapper = await mountLoadedView()

    // #734：工具条的逐表提示（原 delete_hint 渲染点）已删除
    expect(wrapper.find('[data-test="data-delete-hint"]').exists()).toBe(false)
    expect(wrapper.text()).not.toContain('尽力而为')
    expect(wrapper.text()).not.toContain('td 下次全量同步')

    await toggleRow(wrapper, 0)
    await openDeleteDialog(wrapper)
    const note = bodyDom().find('[data-test="data-delete-note"]')
    expect(note.exists()).toBe(true)
    // 中性通用提示：不声称「不可撤销」（对 instruments 不成立——td 下次同步会写回），
    // 也不承载任何逐表语义（原 data-delete-semantics 逐表渲染点已删除）
    expect(note.text()).not.toContain('不可撤销')
    expect(note.text()).not.toContain('尽力而为')
    expect(note.text()).not.toContain('永久')
    expect(note.text()).not.toContain('td 下次全量同步')
    expect(note.text()).toContain('请确认')
    expect(bodyDom().find('[data-test="data-delete-semantics"]').exists()).toBe(false)
    wrapper.unmount()
  })
})

// ===== #734：表格可横滚 + 列宽自适应 / 拖拽持久化 / 重置（AC 1–8）=====
describe('DataView（#734 列宽与横向滚动）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
    // #1178：列宽覆盖按用户命名空间持久化（`dztrader:table-column-state:v1:1`）
    loginAs('user')
    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: [WIDE_INSTRUMENTS] })
    vi.mocked(dataBrowserApi.rowsDelete).mockResolvedValue({ deleted: 1 })
    stubWideRows()
  })

  afterEach(() => {
    localStorage.clear()
  })

  it('表头 / 过滤行 / 数据行在同一个横向滚动容器内（不再互为兄弟节点）', async () => {
    const wrapper = await mountLoadedView()
    const scroll = wrapper.find('[data-test="data-grid-scroll"]')
    expect(scroll.exists()).toBe(true)

    for (const selector of [
      '[data-test="data-columns"]',
      '[data-test="data-filter-row"]',
      '[data-test="data-row"]',
    ]) {
      const node = wrapper.find(selector)
      expect(node.exists(), `${selector} 未渲染`).toBe(true)
      expect(node.element.closest('[data-test="data-grid-scroll"]')).toBe(scroll.element)
    }
    // 三行都在同一个 grid 内：横滚只可能有一个滚动源
    expect(wrapper.findAll('[data-test="data-grid-scroll"]')).toHaveLength(1)
    wrapper.unmount()
  })

  it('instruments 15 列：每列有显式宽度（表头/过滤行/数据行同宽），总宽超出视口可横滚', async () => {
    const wrapper = await mountLoadedView()

    const headers = wrapper.findAll('[data-test="data-columns"] .data-view__cell')
    const filterCells = wrapper.findAll('[data-test="data-filter-row"] .data-view__cell')
    const rowCells = wrapper.find('[data-test="data-row"]').findAll('.data-view__cell')
    expect(headers).toHaveLength(15)
    expect(filterCells).toHaveLength(15)
    expect(rowCells).toHaveLength(15)

    const widthOf = (cells: ReturnType<typeof wrapper.findAll>): number[] => cells.map(
      cell => Number.parseFloat((cell.element as HTMLElement).style.width),
    )
    const headerWidths = widthOf(headers)
    // 新口径：max(表头 + 主键徽标 28, 已加载行最宽值, 显式 minWidth 96) + 24 内边距，夹 64–640；
    // 列类型不参与宽度。逐列手算：
    // instrument_id 表头 13×8+28=132（行最宽 16×8=128）→ 156；
    // exchange_id 行 14×8=112 → 136；instrument_name 行 18×8=144 → 168；
    // product_class 行 16×8=128 → 152；product_id 行 13×8=104 → 128；
    // contract_size 表头 13×8=104 → 128；step_size / price_tick 按 minWidth 96 → 120；
    // list_date 行 12×8=96 → 120；last_trade_date 行 18×8=144 → 168；
    // option_type 行 14×8=112 → 136；option_strike 表头 104 → 128；
    // underlying_id 行 16×8=128 → 152；updated_at 行 13×8=104 → 128；
    // gateway 行 10×8=80 < 96 → 120。
    const expectedWidths = [156, 136, 168, 152, 128, 128, 120, 120, 120, 168, 136, 128, 152, 128, 120]
    expect(headerWidths).toEqual(expectedWidths)
    // 每列都有正宽度：不再被 flex: 1 1 120px 压扁（AC1）
    for (const width of headerWidths) {
      expect(width).toBeGreaterThanOrEqual(64)
      expect(width).toBeLessThanOrEqual(640)
    }
    // 15 列总宽 = 2060 > 页面上限 1600px：横向滚动必然出现（AC1）
    expect(headerWidths.reduce((sum, width) => sum + width, 0)).toBe(2060)
    // 15 列总宽 > 页面上限 1600px：横向滚动必然出现（AC1）
    expect(headerWidths.reduce((sum, width) => sum + width, 0)).toBeGreaterThan(1600)
    // 过滤行与数据行逐列同宽（AC2：列始终对齐）
    expect(widthOf(filterCells)).toEqual(headerWidths)
    expect(widthOf(rowCells)).toEqual(headerWidths)

    // 内容驱动：主键文本列（instrument_id 表头+徽标 132）比数值列（contract_size 表头 104）宽（AC4）
    const textWidth = headerWidths[INSTRUMENT_COLUMNS.findIndex(column => column.name === 'instrument_id')]
    const numberWidth = headerWidths[INSTRUMENT_COLUMNS.findIndex(column => column.name === 'contract_size')]
    expect(textWidth).toBe(156)
    expect(numberWidth).toBe(128)
    expect(textWidth).toBeGreaterThan(numberWidth)
    wrapper.unmount()
  })

  it('首列（选择列）横向冻结：表头/过滤行原生 sticky，数据行由 --data-view-scroll-x 反向平移', async () => {
    // 表头 / 过滤行：原生 sticky 贴左 + 不透明背景（内容从冻结列下方滚过）
    const rule = styleRuleBody('.data-view__select-cell')
    expect(rule).toContain('position: sticky')
    expect(rule).toMatch(/left:\s*0/)
    expect(rule).toContain('background: var(--bg-base-default)')

    // 数据行在 RecycleScroller 子树内（祖先 overflow 会让 sticky 失效）：改用 CSS 变量反向平移
    const rowRule = styleRuleBody('.data-view__row .data-view__select-cell')
    expect(rowRule).toContain('transform: translateX(var(--data-view-scroll-x')
    expect(rowRule).toContain('position: relative')

    const wrapper = await mountLoadedView()
    // 三行（表头 / 过滤行 / 数据行）都渲染冻结首列
    for (const selector of ['[data-test="data-columns"]', '[data-test="data-filter-row"]', '[data-test="data-row"]']) {
      expect(wrapper.find(`${selector} .data-view__select-cell`).exists(), selector).toBe(true)
    }
    // 横向滚动把 scrollLeft 写进 CSS 变量（数据行冻结列跟着反向平移，始终停在视口左侧）
    const scroll = wrapper.find('[data-test="data-grid-scroll"]')
    const element = scroll.element as HTMLElement
    element.scrollLeft = 240
    element.dispatchEvent(new Event('scroll'))
    expect(element.style.getPropertyValue('--data-view-scroll-x')).toBe('240px')
    wrapper.unmount()
  })

  it('横向滚动容器本身：overflow-x:auto + overflow-y:hidden（竖向滚动仍归 RecycleScroller）', () => {
    const rule = styleRuleBody('.data-view__scroll')
    expect(rule).toContain('overflow-x: auto')
    expect(rule).toContain('overflow-y: hidden')
    // 内容宽度由 max-content 决定：列宽显式 px 撑出横滚
    expect(styleRuleBody('.data-view__grid')).toContain('width: max-content')
  })

  it('拖拽表头右边界改宽：拖动中实时生效，松手后写入新键 `data-browser:instruments` 页条（#1178）', async () => {
    const wrapper = await mountLoadedView()
    const header = wrapper.find('[data-test="data-columns"] .data-view__cell')
    const resizer = wrapper.find('[data-test="data-column-resize-instrument_id"]')
    expect(resizer.exists()).toBe(true)
    const startWidth = Number.parseFloat((header.element as HTMLElement).style.width)
    // #1178：instrument_id 表头 13×8=104 + 主键徽标 28 = 132（行最宽 16×8=128，minWidth 96）→ 132+24=156
    expect(startWidth).toBe(156)
    const userKey = stateStorageKey(1)
    expect(userKey).toBe('dztrader:table-column-state:v1:1')

    // 按下手柄（真实 MouseEvent：handler 读 clientX / button）
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    await nextTick()
    expect(Number.parseFloat((header.element as HTMLElement).style.width)).toBe(startWidth + 60)
    // 拖动中不写存储（松手才落盘）；旧全局键不参与
    expect(localStorage.getItem(userKey)).toBeNull()
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()

    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(JSON.parse(localStorage.getItem(userKey) ?? '{}')).toEqual({
      'data-browser:instruments': {
        version: 1,
        order: INSTRUMENT_COLUMNS.map(column => column.name),
        visible: INSTRUMENT_COLUMNS.map(column => column.name),
        widths: { instrument_id: startWidth + 60 },
      },
    })
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()
    wrapper.unmount()

    // 刷新页面（重新挂载同一组件 + 同一份 localStorage）：宽度保持（AC5）
    const refreshed = await mountLoadedView()
    const refreshedHeader = refreshed.find('[data-test="data-columns"] .data-view__cell')
    expect(Number.parseFloat((refreshedHeader.element as HTMLElement).style.width)).toBe(startWidth + 60)
    refreshed.unmount()
  })

  it('拖拽手柄的点击 / 键盘微调不触发表头排序（stopPropagation）', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    const callsBefore = rowsMock.mock.calls.length
    const resizer = wrapper.find('[data-test="data-column-resize-instrument_id"]')
    const header = wrapper.find('[data-test="data-columns"] .data-view__cell')
    const startWidth = Number.parseFloat((header.element as HTMLElement).style.width)

    // 点击手柄不排序：排序会触发重查（rows 调用 +1）
    resizer.element.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    await flushAsync()
    expect(rowsMock.mock.calls.length).toBe(callsBefore)
    expect(wrapper.find('[data-test="data-sort-indicator"]').text()).toBe('')

    // 键盘 ArrowRight 加宽 16px 并持久化到新键页条（拖拽的无障碍等价入口）
    resizer.element.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', bubbles: true }))
    await nextTick()
    expect(Number.parseFloat((header.element as HTMLElement).style.width)).toBe(startWidth + 16)
    expect(JSON.parse(localStorage.getItem(stateStorageKey(1)) ?? '{}')['data-browser:instruments'].widths)
      .toEqual({ instrument_id: startWidth + 16 })
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()
    expect(rowsMock.mock.calls.length).toBe(callsBefore)
    wrapper.unmount()
  })

  it('重置列宽：清掉当前表覆盖回到自适应、页条 widths 清空，按钮恢复禁用（AC6）', async () => {
    const wrapper = await mountLoadedView()
    const reset = wrapper.find('[data-test="data-reset-column-widths"]')
    // 无覆盖时按钮禁用
    expect(reset.exists()).toBe(true)
    expect(reset.attributes('disabled')).toBeDefined()
    // #1178：按钮 title 说明改为「按表头与已加载行自适应」
    expect(reset.attributes('title')).toContain('按表头与已加载行自适应')

    const header = wrapper.find('[data-test="data-columns"] .data-view__cell')
    const autoWidth = Number.parseFloat((header.element as HTMLElement).style.width)
    expect(autoWidth).toBe(156)
    const resizer = wrapper.find('[data-test="data-column-resize-instrument_id"]')
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 150 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    await nextTick()
    expect(Number.parseFloat((header.element as HTMLElement).style.width)).toBe(autoWidth + 50)
    expect(reset.attributes('disabled')).toBeUndefined()
    expect(JSON.parse(localStorage.getItem(stateStorageKey(1)) ?? '{}')['data-browser:instruments'].widths)
      .toEqual({ instrument_id: autoWidth + 50 })

    await reset.trigger('click')
    expect(Number.parseFloat((header.element as HTMLElement).style.width)).toBe(autoWidth)
    expect(JSON.parse(localStorage.getItem(stateStorageKey(1)) ?? '{}')['data-browser:instruments'].widths)
      .toEqual({})
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()
    expect(reset.attributes('disabled')).toBeDefined()
    wrapper.unmount()
  })

  it('列宽手柄是同级交互控件（共享 ColumnResizeHandle）：role=separator + aria-valuenow/min/max 随宽度更新（a11y）', async () => {
    const wrapper = await mountLoadedView()
    const resizer = wrapper.find('[data-test="data-column-resize-instrument_id"]')
    // #1178：改用共享手柄（.ds-col-resizer），DataView 不再自带旧 resizer
    expect(resizer.classes()).toContain('ds-col-resizer')
    expect(resizer.attributes('role')).toBe('separator')
    expect(resizer.attributes('aria-orientation')).toBe('vertical')
    expect(resizer.attributes('aria-label')).toBe('调整 instrument_id 列宽，双击恢复自动列宽')
    expect(resizer.attributes('tabindex')).toBe('0')
    const headerWidth = Number.parseFloat(
      (wrapper.find('[data-test="data-columns"] .data-view__cell').element as HTMLElement).style.width,
    )
    expect(headerWidth).toBe(156)
    // 可聚焦 separator 必须能播报当前值 / 边界（WAI-ARIA 1.2）
    expect(resizer.attributes('aria-valuenow')).toBe('156')
    // #1178：覆盖区间由共享手柄默认值提供（64–1200）
    expect(resizer.attributes('aria-valuemin')).toBe('64')
    expect(resizer.attributes('aria-valuemax')).toBe('1200')
    // 手柄不在 role=button 的排序按钮内部（避免嵌套交互控件）
    expect(resizer.element.closest('[role="button"]')).toBeNull()

    // 键盘微调后 aria-valuenow 同步（读屏用户能感知宽度变化）
    resizer.element.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', bubbles: true }))
    await nextTick()
    expect(resizer.attributes('aria-valuenow')).toBe('172')
    wrapper.unmount()
  })

  it('从宽表横滚后切窄表：横向滚动位置与冻结列偏移变量一起归零', async () => {
    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: [WIDE_INSTRUMENTS, SESSIONS] })
    const wrapper = await mountLoadedView()
    const scroll = wrapper.find('[data-test="data-grid-scroll"]')
    const element = scroll.element as HTMLElement
    element.scrollLeft = 300
    element.dispatchEvent(new Event('scroll'))
    expect(element.style.getPropertyValue('--data-view-scroll-x')).toBe('300px')

    await wrapper.find('.ds-dropdown__trigger').trigger('click')
    const option = wrapper.findAll('.ds-dropdown__item').find(item => item.text().includes('交易小节'))
    expect(option, '下拉里缺少第二张表的选项').toBeTruthy()
    await option!.trigger('click')
    await flushAsync()

    expect(element.scrollLeft).toBe(0)
    expect(element.style.getPropertyValue('--data-view-scroll-x')).toBe('0px')
    wrapper.unmount()
  })
})

// ===== #1178：数据浏览器列宽迁入共享引擎（表头 + 已加载行实测 / title / 新键持久化 / 旧键退役）=====
describe('DataView（#1178 数据浏览器列宽迁入共享引擎）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
    // 列宽覆盖写入按用户命名空间的新键 `dztrader:table-column-state:v1:1`
    loginAs('user')
    vi.mocked(dataBrowserApi.rowsDelete).mockResolvedValue({ deleted: 1 })
  })

  afterEach(() => {
    localStorage.clear()
  })

  it('默认宽度按表头 / 已加载行 / 显式 minWidth 实测并夹 64–640（主键徽标 +28 参与；列类型不参与宽度）', async () => {
    const columns = [
      probeColumn('txt_probe', 'text'),
      probeColumn('num_probe', 'real'),
      probeColumn('int_probe', 'integer'),
      probeColumn('header_long_col_name', 'real'),
      probeColumn('row_wide_col', 'real'),
      probeColumn('cjk_col_wide', 'real'),
      probeColumn('capped_col', 'text'),
      probeColumn('pk_flag_column_name', 'real', true),
      probeColumn('no_flag_column_name', 'real', false),
    ]
    const table = probeTable('width_probe', columns)
    const wrapper = await mountTable(table, [{
      txt_probe: '1',
      num_probe: '1',
      int_probe: '1',
      header_long_col_name: '1',
      // 26 个 ASCII = 208px（压过 96px 表头与显式 minWidth 96）
      row_wide_col: 'ABCDEFGHIJKLMNOPQRSTUVWXYZ',
      // 14 个全角字符（成交均价合计金额（含手续费））= 182px
      cjk_col_wide: '成交均价合计金额（含手续费）',
      // 100 个 ASCII = 800px → 824px 封顶 640px
      capped_col: 'x'.repeat(100),
      pk_flag_column_name: '1',
      no_flag_column_name: '1',
    }])

    // 逐列字面量（jsdom 估算 8px/ASCII、13px/非 ASCII + 24 内边距；列类型不参与宽度）：
    // txt_probe / num_probe / int_probe 均按显式 minWidth 96 → 96+24=120；
    // header_long_col_name 表头 20×8=160 → 184；row_wide_col 行 208 → 232；
    // cjk_col_wide 行 14×13=182 → 206；capped_col 行 800+24 封顶 640；
    // pk_flag_column_name 表头 19×8+28=180 → 204（非主键 no_flag_column_name 19×8=152 → 176）。
    expect(headerWidthsOf(wrapper)).toEqual([120, 120, 120, 184, 232, 206, 640, 204, 176])
    for (const name of columns.map(column => column.name)) {
      const width = headerWidthByName(wrapper, table, name)
      expect(width).toBeGreaterThanOrEqual(64)
      expect(width).toBeLessThanOrEqual(640)
    }
    // 主键徽标 +28
    expect(headerWidthByName(wrapper, table, 'pk_flag_column_name'))
      .toBe(headerWidthByName(wrapper, table, 'no_flag_column_name') + 28)
    // 表头 / 过滤行 / 数据行逐列同宽
    expect(cellWidthsIn(wrapper, '[data-test="data-filter-row"] .data-view__cell'))
      .toEqual(headerWidthsOf(wrapper))
    expect(firstRowWidthsOf(wrapper)).toEqual(headerWidthsOf(wrapper))
    wrapper.unmount()
  })

  it('默认宽度封顶 640：超长单元格 title 给全文，未截断单元格不给 title（含 640px 边界）', async () => {
    const columns = [probeColumn('col_a', 'real'), probeColumn('col_b', 'real')]
    const table = probeTable('title_cap', columns)
    // 数据单元格无水平内边距（flex 项显式 px 宽）：可用内容宽 = 列宽 = 640px
    // col_a：81 ASCII = 648px > 640 → 截断；col_b：80 ASCII = 640px == 可用宽 → 不截断
    const over = 'A'.repeat(81)
    const boundary = 'B'.repeat(80)
    const wrapper = await mountTable(table, [
      { col_a: over, col_b: boundary },
      { col_a: 'ok', col_b: 'ok' },
    ])
    // 两列都被 640 封顶
    expect(headerWidthsOf(wrapper)).toEqual([640, 640])

    const row0 = wrapper.find('[data-row-index="0"]').findAll('.data-view__cell')
    expect(row0[0]!.attributes('title')).toBe(over)
    expect(row0[1]!.attributes('title')).toBeUndefined()
    const row1 = wrapper.find('[data-row-index="1"]').findAll('.data-view__cell')
    expect(row1[0]!.attributes('title')).toBeUndefined()
    expect(row1[1]!.attributes('title')).toBeUndefined()
    wrapper.unmount()
  })

  it('过窄覆盖：数据单元格仅在截断时给 title 全文（覆盖读自新键页条）', async () => {
    const table = probeTable('title_narrow', [probeColumn('label_text', 'text')])
    localStorage.setItem(stateStorageKey(1), JSON.stringify({
      'data-browser:title_narrow': {
        version: 1,
        order: ['label_text'],
        visible: ['label_text'],
        widths: { label_text: 64 },
      },
    }))
    const wrapper = await mountTable(table, [
      { label_text: 'ABCDEFGH' }, // 64px == 64 → 不截断（等于可用内容宽）
      { label_text: 'ABC' }, // 24px ≤ 64 → 不截断
      { label_text: 'ABCDEFGHI' }, // 72px > 64 → 截断
    ])
    expect(headerWidthsOf(wrapper)).toEqual([64])
    const cellOf = (rowIndex: number) => (
      wrapper.find(`[data-row-index="${rowIndex}"]`).findAll('.data-view__cell')
    )
    expect(cellOf(0)[0]!.attributes('title')).toBeUndefined()
    expect(cellOf(1)[0]!.attributes('title')).toBeUndefined()
    expect(cellOf(2)[0]!.attributes('title')).toBe('ABCDEFGHI')
    // 覆盖读自新键页条 → 重置按钮可用
    expect(wrapper.find('[data-test="data-reset-column-widths"]').attributes('disabled')).toBeUndefined()
    wrapper.unmount()
  })

  it('键盘 ArrowLeft / ArrowRight ±16px、64–1200 夹紧并写入新键页条', async () => {
    const wrapper = await mountTable(INSTRUMENTS, [
      { instrument_id: 'row-0', contract_size: 0 },
      { instrument_id: 'row-1', contract_size: 1 },
    ])
    const resizer = wrapper.find('[data-test="data-column-resize-instrument_id"]')
    const widthOfHeader = () => Number.parseFloat(
      (wrapper.find('[data-test="data-columns"] .data-view__cell').element as HTMLElement).style.width,
    )
    expect(widthOfHeader()).toBe(156)

    resizer.element.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', bubbles: true }))
    await nextTick()
    expect(widthOfHeader()).toBe(172)
    expect(JSON.parse(localStorage.getItem(stateStorageKey(1)) ?? '{}')['data-browser:instruments'].widths)
      .toEqual({ instrument_id: 172 })

    resizer.element.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowLeft', bubbles: true }))
    await nextTick()
    expect(widthOfHeader()).toBe(156)

    for (let i = 0; i < 20; i += 1) {
      resizer.element.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowLeft', bubbles: true }))
    }
    await nextTick()
    expect(widthOfHeader()).toBe(64)
    for (let i = 0; i < 100; i += 1) {
      resizer.element.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', bubbles: true }))
    }
    await nextTick()
    expect(widthOfHeader()).toBe(1200)
    expect(JSON.parse(localStorage.getItem(stateStorageKey(1)) ?? '{}')['data-browser:instruments'].widths)
      .toEqual({ instrument_id: 1200 })
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()
    wrapper.unmount()
  })

  it('双击列边界手柄只清该列覆盖回自适应；「重置列宽」清空当前表全部覆盖并恢复禁用', async () => {
    const wrapper = await mountTable(INSTRUMENTS, [
      { instrument_id: 'row-0', contract_size: 0 },
    ])
    const headers = () => cellWidthsIn(wrapper, '[data-test="data-columns"] .data-view__cell')
    const resizer = (name: string) => wrapper.find(`[data-test="data-column-resize-${name}"]`)
    expect(headers()).toEqual([156, 128])

    // 两列都改宽：拖拽 instrument_id +40；键盘 contract_size +16
    resizer('instrument_id').element.dispatchEvent(
      new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }),
    )
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 140 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    resizer('contract_size').element.dispatchEvent(
      new KeyboardEvent('keydown', { key: 'ArrowRight', bubbles: true }),
    )
    await nextTick()
    expect(headers()).toEqual([196, 144])
    expect(JSON.parse(localStorage.getItem(stateStorageKey(1)) ?? '{}')['data-browser:instruments'].widths)
      .toEqual({ instrument_id: 196, contract_size: 144 })

    // 双击 instrument_id 手柄（dblclick）：只清该列覆盖，另一列覆盖保留
    resizer('instrument_id').element.dispatchEvent(new MouseEvent('dblclick', { bubbles: true }))
    await nextTick()
    expect(headers()).toEqual([156, 144])
    expect(JSON.parse(localStorage.getItem(stateStorageKey(1)) ?? '{}')['data-browser:instruments'].widths)
      .toEqual({ contract_size: 144 })
    expect(wrapper.find('[data-test="data-reset-column-widths"]').attributes('disabled')).toBeUndefined()

    // 「重置列宽」：清空当前表全部覆盖，按钮恢复禁用
    await wrapper.find('[data-test="data-reset-column-widths"]').trigger('click')
    await nextTick()
    expect(headers()).toEqual([156, 128])
    expect(JSON.parse(localStorage.getItem(stateStorageKey(1)) ?? '{}')['data-browser:instruments'].widths)
      .toEqual({})
    expect(wrapper.find('[data-test="data-reset-column-widths"]').attributes('disabled')).toBeDefined()
    wrapper.unmount()
  })

  it('换用户（id=1 → id=2）不串列宽；两位用户的覆盖写各自后缀键', async () => {
    const auth = useAuthStore()
    const wrapper = await mountTable(INSTRUMENTS, [
      { instrument_id: 'row-0', contract_size: 0 },
    ])
    const resizer = wrapper.find('[data-test="data-column-resize-instrument_id"]')
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 140 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    await nextTick()
    expect(JSON.parse(localStorage.getItem(stateStorageKey(1)) ?? '{}')['data-browser:instruments'].widths)
      .toEqual({ instrument_id: 196 })
    expect(localStorage.getItem(stateStorageKey(2))).toBeNull()
    wrapper.unmount()

    // 同一浏览器换用户 2 后重新挂载：看不到用户 1 的列宽
    auth.user = { ...auth.user!, id: 2 }
    const second = await mountLoadedView()
    expect(headerWidthByName(second, INSTRUMENTS, 'instrument_id')).toBe(156)
    expect(second.find('[data-test="data-reset-column-widths"]').attributes('disabled')).toBeDefined()

    // 用户 2 拖 contract_size：只写 :2 键，用户 1 的 :1 键不变
    const resizer2 = second.find('[data-test="data-column-resize-contract_size"]')
    resizer2.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 120 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    await nextTick()
    expect(JSON.parse(localStorage.getItem(stateStorageKey(2)) ?? '{}')['data-browser:instruments'].widths)
      .toEqual({ contract_size: 148 })
    expect(JSON.parse(localStorage.getItem(stateStorageKey(1)) ?? '{}')['data-browser:instruments'].widths)
      .toEqual({ instrument_id: 196 })
    second.unmount()
  })

  it('旧全局键 `dztrader:data-browser:column-widths:v1` 退役：预置不读、不迁移、操作只写新键', async () => {
    const legacyRaw = JSON.stringify({ instruments: { instrument_id: 300 } })
    localStorage.setItem(COLUMN_WIDTHS_STORAGE_KEY, legacyRaw)
    const wrapper = await mountTable(INSTRUMENTS, [
      { instrument_id: 'row-0', contract_size: 0 },
    ])
    expect(headerWidthByName(wrapper, INSTRUMENTS, 'instrument_id')).toBe(156) // 不是旧键的 300
    expect(localStorage.getItem(stateStorageKey(1))).toBeNull()

    const resizer = wrapper.find('[data-test="data-column-resize-instrument_id"]')
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 140 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    await nextTick()
    expect(headerWidthByName(wrapper, INSTRUMENTS, 'instrument_id')).toBe(196)
    expect(JSON.parse(localStorage.getItem(stateStorageKey(1)) ?? '{}')).toEqual({
      'data-browser:instruments': {
        version: 1,
        order: ['instrument_id', 'contract_size'],
        visible: ['instrument_id', 'contract_size'],
        widths: { instrument_id: 196 },
      },
    })
    // 旧键原样保留（不迁移、不改写、不清除），也没有把 300 搬进新键
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBe(legacyRaw)
    wrapper.unmount()
  })

  it('未知列忽略、新增列回落默认；写回按当前列集合归一化页条', async () => {
    localStorage.setItem(stateStorageKey(1), JSON.stringify({
      'data-browser:instruments': {
        version: 1,
        order: ['gone_column', 'instrument_id'],
        visible: ['gone_column', 'instrument_id'],
        widths: { gone_column: 300, instrument_id: 250 },
      },
    }))
    const wrapper = await mountTable(INSTRUMENTS, [
      { instrument_id: 'row-0', contract_size: 0 },
    ])
    // 当前只剩两列：instrument_id 用覆盖 250；contract_size 是新列 → 自适应 128（表头 13×8=104 + 24）；已消失列不生效
    expect(cellWidthsIn(wrapper, '[data-test="data-columns"] .data-view__cell')).toEqual([250, 128])

    const resizer = wrapper.find('[data-test="data-column-resize-instrument_id"]')
    resizer.element.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', bubbles: true }))
    await nextTick()
    expect(JSON.parse(localStorage.getItem(stateStorageKey(1)) ?? '{}')).toEqual({
      'data-browser:instruments': {
        version: 1,
        order: ['instrument_id', 'contract_size'],
        visible: ['instrument_id', 'contract_size'],
        widths: { instrument_id: 266 },
      },
    })
    wrapper.unmount()
  })

  it('切表后各表独立：trading_sessions 不读 instruments 覆盖，两页条在同一存储键共存', async () => {
    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: [WIDE_INSTRUMENTS, SESSIONS] })
    const wideRows: DataBrowserRow[] = Array.from({ length: 30 }, (_, i) => (
      Object.fromEntries(INSTRUMENT_COLUMNS.map(column => [
        column.name,
        column.type === 'text' ? `${column.name}-${i}` : i,
      ]))
    ))
    const sessionRows: DataBrowserRow[] = Array.from({ length: 10 }, (_, i) => ({
      key: `row-${i}`,
      label: `第 ${i} 行`,
    }))
    stubRowsFor({ instruments: wideRows, trading_sessions: sessionRows })
    const wrapper = await mountLoadedView()

    const instrumentResizer = wrapper.find('[data-test="data-column-resize-instrument_id"]')
    instrumentResizer.element.dispatchEvent(
      new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }),
    )
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 140 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    await nextTick()
    expect(headerWidthByName(wrapper, WIDE_INSTRUMENTS, 'instrument_id')).toBe(196)

    // 切到 trading_sessions
    await wrapper.find('.ds-dropdown__trigger').trigger('click')
    const option = wrapper.findAll('.ds-dropdown__item').find(item => item.text().includes('交易小节'))
    expect(option, '下拉里缺少第二张表的选项').toBeTruthy()
    await option!.trigger('click')
    await flushAsync()

    // 小节两列都用它自己的自适应宽度（key 表头 3×8+主键徽标 28=52、label 表头 40 / 行 50，均取 minWidth 96
    // → 96+24=120），不读 instruments 的 196
    expect(cellWidthsIn(wrapper, '[data-test="data-columns"] .data-view__cell')).toEqual([120, 120])
    expect(wrapper.find('[data-test="data-reset-column-widths"]').attributes('disabled')).toBeDefined()
    expect(Object.keys(JSON.parse(localStorage.getItem(stateStorageKey(1)) ?? '{}')))
      .toEqual(['data-browser:instruments'])

    // 在小节表上键盘调宽 key：两页条共存、互不覆盖
    const sessionsResizer = wrapper.find('[data-test="data-column-resize-key"]')
    sessionsResizer.element.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', bubbles: true }))
    await nextTick()
    expect(cellWidthsIn(wrapper, '[data-test="data-columns"] .data-view__cell')).toEqual([136, 120])
    expect(JSON.parse(localStorage.getItem(stateStorageKey(1)) ?? '{}')).toEqual({
      'data-browser:instruments': {
        version: 1,
        order: INSTRUMENT_COLUMNS.map(column => column.name),
        visible: INSTRUMENT_COLUMNS.map(column => column.name),
        widths: { instrument_id: 196 },
      },
      'data-browser:trading_sessions': {
        version: 1,
        order: ['key', 'label'],
        visible: ['key', 'label'],
        widths: { key: 136 },
      },
    })

    // 切回 instruments：覆盖还在
    await wrapper.find('.ds-dropdown__trigger').trigger('click')
    const back = wrapper.findAll('.ds-dropdown__item').find(item => item.text().includes('合约信息'))
    expect(back, '下拉里缺少 instruments 选项').toBeTruthy()
    await back!.trigger('click')
    await flushAsync()
    expect(headerWidthByName(wrapper, WIDE_INSTRUMENTS, 'instrument_id')).toBe(196)
    wrapper.unmount()
  })

  it('共享手柄接入：复用 .ds-col-resizer、不再保留 DataView 旧 resizer 规则，表头仍是定位锚点', () => {
    expect(dataViewSource).not.toContain('data-view__resizer')
    expect(dataViewSource).toContain('ColumnResizeHandle')
    expect(dataViewSource).toContain('data-view--resizing')
    expect(styleRuleBody('.data-view__cell--head')).toContain('position: relative')
  })
})

// ===== #846：拆路由 + 页面级滚动 + 二级导航 =====
// 「数据提供商凭据」/「第三方导入合约」两块已移出本页：各自的页面级断言随块搬到
// DataProvidersView.spec.ts / DataImportView.spec.ts（不删断言）；本页只留数据浏览器
// 与三块页共享的二级导航。
describe('DataView（#846 数据浏览页骨架）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: [INSTRUMENTS] })
    vi.mocked(dataBrowserApi.rowsDelete).mockResolvedValue({ deleted: 1 })
    stubRowsByTable()
  })

  it('只含数据浏览器：凭据与导入两块不再内联（admin 也看不到）', async () => {
    loginAs('admin')
    const wrapper = await mountLoadedView()

    expect(wrapper.find('.data-view__table').exists()).toBe(true)
    expect(wrapper.find('[data-test="provider-config-card"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="import-wizard"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('页面内二级导航三块入口齐全且顺序固定（数据浏览 / 提供商凭据 / 导入合约）', async () => {
    const wrapper = await mountLoadedView()
    const links = wrapper.findAll('[data-test="data-subnav-item"]')

    expect(links.map(link => link.text())).toEqual(['数据管理', '提供商凭据', '导入合约'])
    expect(links.map(link => link.attributes('href'))).toEqual(['/data', '/data/providers', '/data/import'])
    wrapper.unmount()
  })

  it('根节点自行声明纵向滚动，表格区保留可用最小高度（内容不再被裁掉）', () => {
    expect(styleRuleBody('.data-view')).toContain('overflow-y: auto')
    expect(styleRuleBody('.data-view__table')).toContain('min-height: 280px')
  })
})

// ===== #852：导入向导完成后的常驻结果行 =====
// 向导成功后会 router.push('/data')，本次批次结果经 stores/dataImport 跨路由带到本页，
// 以常驻行内文本呈现（写操作成功不弹 toast，ADR 0080 决策 4）。
describe('DataView（#852 导入结果常驻行）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: [INSTRUMENTS] })
    vi.mocked(dataBrowserApi.rowsDelete).mockResolvedValue({ deleted: 1 })
    stubRowsByTable()
  })

  it('记录过导入结果：常驻行内文本展示 store 的 resultText，且不弹 toast', async () => {
    useDataImportStore().recordCommitted({
      batchId: 7,
      providerName: '掘金量化',
      summary: { insert: 11, fill: 12, unchanged: 13, reject: 2 },
    })
    const wrapper = await mountLoadedView()

    const result = wrapper.get('[data-test="data-import-result"]')
    expect(result.text()).toBe(useDataImportStore().resultText)
    expect(result.text()).toBe(
      '导入已完成（批次 #7，提供商 掘金量化）：新增 11 行 / 可补 12 行 / 无变化 13 行 / 拒绝 2 行。明细见消息中心通知。',
    )
    // 常驻行内文本 = role=status；写操作成功不弹 toast（ADR 0080 决策 4）
    expect(result.attributes('role')).toBe('status')
    expect(useToastStore().items).toHaveLength(0)
    wrapper.unmount()
  })

  it('没有导入结果时不渲染结果行（不占位、不影响数据浏览器）', async () => {
    const wrapper = await mountLoadedView()

    expect(useDataImportStore().resultText).toBe('')
    expect(wrapper.find('[data-test="data-import-result"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('提供商名为空时结果行省掉「提供商」段，不出现空占位', async () => {
    // 目录里拿不到展示名时（空串）不编造名字，也不留「提供商 」空缺
    useDataImportStore().recordCommitted({
      batchId: 9,
      providerName: '',
      summary: { insert: 0, fill: 0, unchanged: 0, reject: 0 },
    })
    const wrapper = await mountLoadedView()

    const text = wrapper.get('[data-test="data-import-result"]').text()
    // 0 行批次必须说明原因（#857 / 契约 §2.12.3）：没有跳过 = 提供商没有返回数据。
    expect(text).toBe(
      '导入已完成（批次 #9）：新增 0 行 / 可补 0 行 / 无变化 0 行 / 拒绝 0 行。'
        + '本次请求范围内 0 行可导入：提供商没有返回数据（没有发生跳过）。'
        + '明细见消息中心通知。',
    )
    expect(text).not.toContain('提供商 掘金')
    wrapper.unmount()
  })

  it('批次 0 行且发生跳过：结果行说「跳过导致」并列出原因，不是提供商没有数据', async () => {
    // #857 核心验收点：0 行批次不能只说「没有数据」——跳过 N 行与拒绝 M 行分开呈现。
    useDataImportStore().recordCommitted({
      batchId: 11,
      providerName: '掘金量化',
      summary: { insert: 0, fill: 0, unchanged: 0, reject: 0 },
      skipped: { virtual_contract: 659, unsupported_exchange: 3 },
    })
    const wrapper = await mountLoadedView()

    const text = wrapper.get('[data-test="data-import-result"]').text()
    expect(text).toContain('拒绝 0 行')
    expect(text).toContain('跳过 662 行（交易所未映射 3 行 / 虚拟 / 连续合约 659 行）')
    expect(text).toContain('跳过导致，不是提供商没有数据')
    wrapper.unmount()
  })
})

// ===== #1074：日期列起止范围筛选（契约 rest §2.11.3 / §2.11.2 / §4）=====
// 日期列识别只看列元数据 format：alpha_code 的列名不带日期语义却声明 format:'date'，
// list_date 的列名带日期语义却没有 format——两者都必须按元数据而非列名处理。
const DATE_LEDGER: DataBrowserTable = {
  name: 'date_ledger',
  label: '日期样本',
  deletable: true,
  columns: [
    { name: 'instrument_id', type: 'text', primary_key: true, not_null: true },
    { name: 'alpha_code', type: 'text', primary_key: false, not_null: true, format: 'date' },
    { name: 'beta_stamp', type: 'text', primary_key: false, not_null: true, format: 'datetime' },
    { name: 'list_date', type: 'text', primary_key: false, not_null: true },
    { name: 'contract_size', type: 'real', primary_key: false, not_null: true },
  ],
}

/** 日期样本表行查询 mock：默认 200 行（深位置滚动 / 选择用例需要） */
function stubDateRows(total = 200): void {
  vi.mocked(dataBrowserApi.rows).mockImplementation(async ({ offset = 0, limit = PAGE_SIZE }) => ({
    available: true,
    total,
    items: Array.from(
      { length: Math.max(0, Math.min(limit, total - offset)) },
      (_, i) => ({
        instrument_id: `row-${offset + i}`,
        alpha_code: '2026-01-01',
        beta_stamp: '2026-01-01T00:00:00Z',
        list_date: '2026-01-01',
        contract_size: offset + i,
      }),
    ),
  }))
}

describe('DataView（#1074 日期列起止范围筛选）', () => {
  /** format:'date' 列（列名 alpha_code 不含日期语义）的起始 / 结束输入框 */
  const DATE_START = '[data-test="data-filter-date-start-alpha_code"]'
  const DATE_END = '[data-test="data-filter-date-end-alpha_code"]'
  /** format:'datetime' 列（beta_stamp）的起始 / 结束输入框 */
  const DATETIME_START = '[data-test="data-filter-date-start-beta_stamp"]'
  const DATETIME_END = '[data-test="data-filter-date-end-beta_stamp"]'

  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: [DATE_LEDGER] })
    vi.mocked(dataBrowserApi.rowsDelete).mockResolvedValue({ deleted: 1 })
    stubDateRows()
  })

  afterEach(() => {
    vi.useRealTimers()
  })

  it('按 format 渲染：日期列无运算符下拉，只有起始/结束两输入；无 format 的列保持下拉 + 单值', async () => {
    const wrapper = await mountLoadedView()

    // 无 format 的列（即使列名叫 list_date）保持原有运算符下拉 + 单值输入
    expect(wrapper.find('[data-test="data-filter-op-list_date"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="data-filter-input-list_date"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="data-filter-op-contract_size"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="data-filter-input-contract_size"]').exists()).toBe(true)

    // format:'date' 的列：无下拉、无单值输入，只有起始/结束两框
    expect(wrapper.find('[data-test="data-filter-op-alpha_code"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="data-filter-input-alpha_code"]').exists()).toBe(false)
    const start = wrapper.find(DATE_START)
    const end = wrapper.find(DATE_END)
    expect(start.exists()).toBe(true)
    expect(end.exists()).toBe(true)
    expect(start.attributes('placeholder')).toBe('YYYY-MM-DD')
    expect(end.attributes('placeholder')).toBe('YYYY-MM-DD')
    expect(start.attributes('aria-label')).toContain('alpha_code')
    expect(start.attributes('aria-label')).toContain('起始')
    expect(end.attributes('aria-label')).toContain('alpha_code')
    expect(end.attributes('aria-label')).toContain('结束')

    // format:'datetime' 的列同样只有两输入框
    expect(wrapper.find('[data-test="data-filter-op-beta_stamp"]').exists()).toBe(false)
    expect(wrapper.find(DATETIME_START).exists()).toBe(true)
    expect(wrapper.find(DATETIME_END).exists()).toBe(true)

    // 两框在同一列向容器内，起始在结束之前（上下两行，不是横向）
    const datesContainer = start.element.closest('.data-view__filter-dates')
    expect(datesContainer).not.toBeNull()
    expect(end.element.closest('.data-view__filter-dates')).toBe(datesContainer)
    expect(datesContainer!.contains(start.element)).toBe(true)
    expect(datesContainer!.contains(end.element)).toBe(true)
    const orderedInputs = wrapper
      .findAll('.data-view__filter-dates input')
      .map(input => input.attributes('data-test'))
    expect(orderedInputs.indexOf('data-filter-date-start-alpha_code'))
      .toBeLessThan(orderedInputs.indexOf('data-filter-date-end-alpha_code'))
    // datetime 列同样起始在结束之前（两列共用同一模板分支）
    const dtContainer = wrapper.find(DATETIME_START).element.closest('.data-view__filter-dates')
    expect(dtContainer).not.toBeNull()
    expect(dtContainer!.contains(wrapper.find(DATETIME_END).element)).toBe(true)
    const orderedDatetimeInputs = Array.from(dtContainer!.querySelectorAll('input')).map(
      input => input.getAttribute('data-test'),
    )
    expect(orderedDatetimeInputs).toEqual([
      'data-filter-date-start-beta_stamp',
      'data-filter-date-end-beta_stamp',
    ])
    wrapper.unmount()
  })

  it('状态映射 + 防抖 300ms：空/空不发日期条件、单起始 ge、两端 between、单结束 le（均 offset 0）', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    expect(rowsMock).toHaveBeenCalledTimes(1)
    vi.useFakeTimers()
    const start = wrapper.find(DATE_START)
    const end = wrapper.find(DATE_END)

    // 只填起始：停顿未满 300ms 不发请求
    await start.setValue('2026-01-01')
    await vi.advanceTimersByTimeAsync(299)
    expect(rowsMock).toHaveBeenCalledTimes(1)
    await vi.advanceTimersByTimeAsync(1)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'date_ledger',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'alpha_code', op: 'ge', value: '2026-01-01' }],
    })

    // 两端都填：between 闭区间（字符串数组，值原样 YYYY-MM-DD）
    await end.setValue('2026-01-31')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(3)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'date_ledger',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'alpha_code', op: 'between', value: ['2026-01-01', '2026-01-31'] }],
    })

    // 清掉起始、只留结束：le
    await start.setValue('')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(4)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'date_ledger',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'alpha_code', op: 'le', value: '2026-01-31' }],
    })

    // 两端都空：无日期条件（filters 不发）
    await end.setValue('')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(5)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'date_ledger',
      offset: 0,
      limit: PAGE_SIZE,
    })
    expect(useDataBrowserStore().filters).toEqual([])
    wrapper.unmount()
  })

  it('日期框回车立即提交（不等防抖 300ms，且不再补发一次）', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    vi.useFakeTimers()

    const start = wrapper.find(DATE_START)
    await start.setValue('2026-02-01')
    await start.trigger('keydown', { key: 'Enter' })
    await flushAsync()

    expect(rowsMock).toHaveBeenCalledTimes(2)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'date_ledger',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'alpha_code', op: 'ge', value: '2026-02-01' }],
    })

    // 回车已清掉该列防抖计时器：300ms 后不得再补一次
    await vi.advanceTimersByTimeAsync(400)
    expect(rowsMock).toHaveBeenCalledTimes(2)
    wrapper.unmount()
  })

  it('起始 > 结束 / 非法日历日 / 坏格式：前端阻止提交，不发请求并保留上一次已提交过滤', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    const store = useDataBrowserStore()
    vi.useFakeTimers()
    const start = wrapper.find(DATE_START)
    const end = wrapper.find(DATE_END)

    await start.setValue('2026-01-10')
    await start.trigger('keydown', { key: 'Enter' })
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)
    expect(store.filters).toEqual([{ column: 'alpha_code', op: 'ge', value: '2026-01-10' }])

    // 起始（2026-01-10）> 结束（2026-01-05）：阻止提交
    await end.setValue('2026-01-05')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)

    // 非法日历日 2026-02-30：阻止提交
    await end.setValue('2026-02-30')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)

    // 坏格式 2026/01/05：阻止提交
    await end.setValue('2026/01/05')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)

    // 不完整格式 2026-1-5：阻止提交
    await end.setValue('2026-1-5')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)
    // 上一次已提交的过滤保留在 store（不是「未提交却清掉旧条件」）
    expect(store.filters).toEqual([{ column: 'alpha_code', op: 'ge', value: '2026-01-10' }])

    // 改成合法结束且 ≥ 起始：between 生效
    await end.setValue('2026-01-20')
    await vi.advanceTimersByTimeAsync(300)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(3)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'date_ledger',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'alpha_code', op: 'between', value: ['2026-01-10', '2026-01-20'] }],
    })
    wrapper.unmount()
  })

  it('datetime 列 UTC 语义由占位符与 title / aria-label 承担（无独立 hint 行），发送原样 YYYY-MM-DD 不做时区换算', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    vi.useFakeTimers()

    // #1230：datetime 不再渲染独立占行的可见 hint，UTC 语义改由占位符与 title / aria-label 承担
    expect(wrapper.find('[data-test="data-filter-date-hint-beta_stamp"]').exists()).toBe(false)
    expect(wrapper.find('.data-view__filter-hint').exists()).toBe(false)

    const dtStart = wrapper.find(DATETIME_START)
    const dtEnd = wrapper.find(DATETIME_END)
    expect(dtStart.exists()).toBe(true)
    expect(dtEnd.exists()).toBe(true)
    expect(dtStart.attributes('placeholder')).toContain('YYYY-MM-DD（UTC）')
    expect(dtEnd.attributes('placeholder')).toContain('YYYY-MM-DD（UTC）')
    for (const input of [dtStart, dtEnd]) {
      expect(input.attributes('title')).toContain('UTC')
      expect(input.attributes('title')).toContain('结束含当天全天')
      expect(input.attributes('aria-label')).toContain('UTC')
      expect(input.attributes('aria-label')).toContain('结束含当天全天')
    }

    // date 列没有 UTC 提示（只有 datetime 需要按 UTC 日界解释）
    expect(wrapper.find('[data-test="data-filter-date-hint-alpha_code"]').exists()).toBe(false)
    expect(wrapper.find(DATE_START).attributes('placeholder')).toBe('YYYY-MM-DD')
    expect(wrapper.find(DATE_START).attributes('aria-label')).not.toContain('UTC')
    expect(wrapper.find(DATE_END).attributes('aria-label')).not.toContain('UTC')

    await dtStart.setValue('2026-03-08')
    await dtStart.trigger('keydown', { key: 'Enter' })
    await flushAsync()
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'date_ledger',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'beta_stamp', op: 'ge', value: '2026-03-08' }],
    })

    await dtEnd.setValue('2026-03-09')
    await dtEnd.trigger('keydown', { key: 'Enter' })
    await flushAsync()
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'date_ledger',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'beta_stamp', op: 'between', value: ['2026-03-08', '2026-03-09'] }],
    })
    wrapper.unmount()
  })

  it('视图重挂载：store.filters 的 between / le / ge 分别回填到起始/结束输入框（不丢值）', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    const store = useDataBrowserStore()
    vi.useFakeTimers()

    await wrapper.find(DATE_START).setValue('2026-01-01')
    await wrapper.find(DATE_END).setValue('2026-01-31')
    await wrapper.find(DATE_END).trigger('keydown', { key: 'Enter' })
    await flushAsync()
    expect(store.filters).toEqual([
      { column: 'alpha_code', op: 'between', value: ['2026-01-01', '2026-01-31'] },
    ])
    wrapper.unmount()

    // between 回填
    const betweenView = await mountLoadedView()
    expect((betweenView.find(DATE_START).element as HTMLInputElement).value).toBe('2026-01-01')
    expect((betweenView.find(DATE_END).element as HTMLInputElement).value).toBe('2026-01-31')
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'date_ledger',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'alpha_code', op: 'between', value: ['2026-01-01', '2026-01-31'] }],
    })

    // 清掉起始 → 只剩结束 = le；重挂载后结束值回填在结束框（不是起始框）
    await betweenView.find(DATE_START).setValue('')
    await betweenView.find(DATE_START).trigger('keydown', { key: 'Enter' })
    await flushAsync()
    expect(store.filters).toEqual([{ column: 'alpha_code', op: 'le', value: '2026-01-31' }])
    betweenView.unmount()

    const leView = await mountLoadedView()
    expect((leView.find(DATE_START).element as HTMLInputElement).value).toBe('')
    expect((leView.find(DATE_END).element as HTMLInputElement).value).toBe('2026-01-31')
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'date_ledger',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'alpha_code', op: 'le', value: '2026-01-31' }],
    })

    // 清掉结束 → 只剩起始 = ge；重挂载后起始值回填在起始框
    await leView.find(DATE_END).setValue('')
    await leView.find(DATE_END).trigger('keydown', { key: 'Enter' })
    await flushAsync()
    await leView.find(DATE_START).setValue('2026-05-05')
    await leView.find(DATE_START).trigger('keydown', { key: 'Enter' })
    await flushAsync()
    expect(store.filters).toEqual([{ column: 'alpha_code', op: 'ge', value: '2026-05-05' }])
    leView.unmount()

    const geView = await mountLoadedView()
    expect((geView.find(DATE_START).element as HTMLInputElement).value).toBe('2026-05-05')
    expect((geView.find(DATE_END).element as HTMLInputElement).value).toBe('')
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'date_ledger',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'alpha_code', op: 'ge', value: '2026-05-05' }],
    })
    geView.unmount()
  })

  it('日期过滤/排序变化重置第一页并清空选择（offset 0 + 已选 0 行 + 视口回顶）', async () => {
    loginAs('admin')
    // 总量 > 单页 200 才能滚到第 20 行触发深位置请求（首屏只加载 0–199）
    stubDateRows(1000)
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    const scroller = wrapper.find('.recycle-scroller-stub')
    vi.useFakeTimers()

    // 深位置滚动（150ms 后加载第 20 行起的一段）并选中第 20 行
    ;(scroller.element as HTMLElement).scrollTop = 20 * 36
    await scroller.trigger('scroll')
    await vi.advanceTimersByTimeAsync(150)
    await flushAsync()
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'date_ledger',
      offset: 20,
      limit: PAGE_SIZE,
    })
    await toggleRow(wrapper, 20)
    expect(wrapper.find('[data-test="data-selected-count"]').text()).toBe('已选 1 行')

    // 日期过滤 → offset 0、清空选择、视口回顶
    await wrapper.find(DATE_START).setValue('2026-01-01')
    await wrapper.find(DATE_START).trigger('keydown', { key: 'Enter' })
    await flushAsync()
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'date_ledger',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'alpha_code', op: 'ge', value: '2026-01-01' }],
    })
    expect(wrapper.find('[data-test="data-selected-count"]').text()).toBe('已选 0 行')
    expect((scroller.element as HTMLElement).scrollTop).toBe(0)

    // 选择一行后点击日期列头排序：保留日期过滤、offset 0、清空选择
    await toggleRow(wrapper, 0)
    expect(wrapper.find('[data-test="data-selected-count"]').text()).toBe('已选 1 行')
    await wrapper.find('[data-test="data-sort-alpha_code"]').trigger('click')
    await flushAsync()
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'date_ledger',
      offset: 0,
      limit: PAGE_SIZE,
      sort: 'alpha_code',
      dir: 'asc',
      filters: [{ column: 'alpha_code', op: 'ge', value: '2026-01-01' }],
    })
    expect(wrapper.find('[data-test="data-selected-count"]').text()).toBe('已选 0 行')
    wrapper.unmount()
  })

  it('一键清空过滤：日期两框一起清空，请求不再带 filters', async () => {
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    vi.useFakeTimers()

    await wrapper.find(DATE_START).setValue('2026-01-01')
    await wrapper.find(DATE_END).setValue('2026-01-31')
    await wrapper.find(DATE_END).trigger('keydown', { key: 'Enter' })
    await flushAsync()
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'date_ledger',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'alpha_code', op: 'between', value: ['2026-01-01', '2026-01-31'] }],
    })

    await wrapper.find('[data-test="data-clear-filters"]').trigger('click')
    await flushAsync()
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'date_ledger',
      offset: 0,
      limit: PAGE_SIZE,
    })
    expect((wrapper.find(DATE_START).element as HTMLInputElement).value).toBe('')
    expect((wrapper.find(DATE_END).element as HTMLInputElement).value).toBe('')
    wrapper.unmount()
  })

  it('日期两框上下排列（列向 flex，间距 4px）', () => {
    const datesRule = styleRuleBody('.data-view__filter-dates')
    expect(datesRule).toContain('display: flex')
    expect(datesRule).toContain('flex-direction: column')
    expect(datesRule).toContain('gap: var(--spacer-4)')
  })
})

// ===== #1230：数据浏览器过滤行压缩与日期提示迁移 =====
describe('DataView（#1230 过滤行压缩与日期提示迁移）', () => {
  // 元数据对齐契约 rest §2.11.2 / apps/webui/data_browser_registry.cpp 的真实注册项
  const SEGMENTS_TABLE: DataBrowserTable = {
    name: 'trading_session_segments',
    label: '小节时段',
    deletable: true,
    columns: [
      { name: 'key', type: 'text', primary_key: true, not_null: true },
      { name: 'seq', type: 'integer', primary_key: true, not_null: true },
      { name: 'begin_sec', type: 'integer', primary_key: false, not_null: true },
      { name: 'end_sec', type: 'integer', primary_key: false, not_null: true },
    ],
  }
  const AUCTION_WINDOWS_TABLE: DataBrowserTable = {
    name: 'auction_windows',
    label: '集合竞价',
    deletable: true,
    columns: [
      { name: 'key', type: 'text', primary_key: true, not_null: true },
      { name: 'seq', type: 'integer', primary_key: true, not_null: true },
      { name: 'kind', type: 'text', primary_key: false, not_null: true },
      { name: 'begin_sec', type: 'integer', primary_key: false, not_null: true },
      { name: 'end_sec', type: 'integer', primary_key: false, not_null: true },
    ],
  }

  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
  })

  it('无日期列的表（trading_session_segments / auction_windows）过滤输入保持基类结构；is_null 格只有下拉不撑高', async () => {
    for (const table of [SEGMENTS_TABLE, AUCTION_WINDOWS_TABLE]) {
      vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: [table] })
      stubRowsFor({
        [table.name]: [{ key: 'k1', seq: 1, kind: 'open', begin_sec: 0, end_sec: 60 }],
      })
      const wrapper = await mountLoadedView()
      // text 列才有 is_null（数值列 7 种运算符不含 is_null）
      const column = (table.columns.find(c => c.type === 'text' && !c.primary_key)
        ?? table.columns.find(c => c.type === 'text'))!.name
      const input = wrapper.find(`[data-test="data-filter-input-${column}"]`)
      expect(input.exists()).toBe(true)
      // #1376：本地过滤 hook 改挂 .ds-input 包裹层，input 自身不再挂本地类
      expect(input.classes()).not.toContain('data-view__filter-input')
      const inputWrap = input.element.closest('.data-view__filter-input')
      expect(inputWrap).not.toBeNull()
      expect(inputWrap!.classList.contains('ds-input')).toBe(true)
      expect(wrapper.find('.data-view__filter-dates').exists()).toBe(false)
      expect(wrapper.find('.data-view__filter-hint').exists()).toBe(false)

      // 普通单值格只有运算符下拉 + 单值输入两个控件，没有额外占位元素
      const cell = input.element.closest('.data-view__cell--filter') as HTMLElement
      expect(cell).not.toBeNull()
      expect(cell.querySelectorAll('select, input')).toHaveLength(2)
      expect(cell.childElementCount).toBe(2)

      // 切到 is_null：该格只剩运算符下拉（不渲染输入、不渲染 hint），行高不会多出占位
      await wrapper.find(`[data-test="data-filter-op-${column}"]`).setValue('is_null')
      await flushAsync()
      expect(wrapper.find(`[data-test="data-filter-input-${column}"]`).exists()).toBe(false)
      expect(cell.querySelectorAll('select, input')).toHaveLength(1)
      expect(cell.querySelector('.data-view__filter-hint')).toBeNull()
      expect(cell.querySelector('.data-view__filter-range')).toBeNull()
      wrapper.unmount()
    }
  })

  it('样式规则：普通过滤输入不 grow、between 横向容器均分宽度、控件 24px、datetime hint 规则已移除', () => {
    const inputRule = styleRuleBody('.data-view__filter-input')
    expect(inputRule).toContain('flex: 0 0 auto')
    expect(inputRule).not.toContain('flex: 1 1 0')
    expect(inputRule).toContain('height: 24px')

    // #1376：24px 紧凑几何落在内层 .ds-select 上，包装层只留宽度 hook
    const selectWrapRule = styleRuleBody('.data-view__filter-select')
    expect(selectWrapRule).toContain('width: 100%')
    expect(selectWrapRule).toContain('min-width: 0')

    const selectRule = styleRuleBody('.data-view__filter-select .ds-select')
    expect(selectRule).toContain('height: 24px')

    const rangeInputRule = styleRuleBody('.data-view__filter-range .data-view__filter-input')
    expect(rangeInputRule).toContain('flex: 1 1 0')

    // datetime 独立提示的模板与样式均已移除
    expect(dataViewSource).not.toContain('.data-view__filter-hint')
    expect(dataViewSource).not.toContain('data-filter-date-hint')

    // 过滤行紧凑高度的组成：两行 24px + 4px 间距 + 上下 4px 内边距 + 1px 底边框
    const filtersRule = styleRuleBody('.data-view__filters')
    expect(filtersRule).toContain('padding-top: var(--spacer-4)')
    expect(filtersRule).toContain('padding-bottom: var(--spacer-4)')
    expect(filtersRule).toContain('border-bottom: 1px solid var(--border-neutral-l1)')
    const cellRule = styleRuleBody('.data-view__cell--filter')
    expect(cellRule).toContain('flex-direction: column')
    expect(cellRule).toContain('gap: var(--spacer-4)')
  })
})

// ===== #1075：窄屏 / 矮屏顺序加载（契约 rest §2.11 / §2.11.1 / §4）=====
// 条件与布局同条件：`(max-width: 1024px)` 或 `(max-height: 600px)` 命中顺序模式；
// 首屏 offset=0、下一页 offset=已加载行数、limit 仍 200；页面级滚动 + 触底自动 + 按钮。
// 桌面宽窗保留随机定位虚拟滚动（不回归）。
describe('DataView（#1075 窄屏顺序加载）', () => {
  type RowsResult = Awaited<ReturnType<typeof dataBrowserApi.rows>>

  let io: ReturnType<typeof installIntersectionObserver>

  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: TABLES })
    vi.mocked(dataBrowserApi.rowsDelete).mockResolvedValue({ deleted: 1 })
    stubRowsByTable()
    io = installIntersectionObserver()
  })

  afterEach(() => {
    vi.useRealTimers()
    vi.unstubAllGlobals()
  })

  /** 当前 RecycleScroller 组件（属性断言：pageMode / scrollParent / items） */
  function scrollerOf(wrapper: VueWrapper) {
    return wrapper.findComponent({ name: 'RecycleScroller' })
  }

  /** 点击底部「加载更多」并等待渲染（按钮不存在时给清晰的断言失败，而不是空指针） */
  async function clickLoadMore(wrapper: VueWrapper): Promise<void> {
    const button = wrapper.find('[data-test="data-load-more"]')
    expect(button.exists(), '缺少「加载更多」按钮').toBe(true)
    await button.trigger('click')
    await flushAsync()
  }

  /** 第 offset 行的分页 mock（total 固定，items 按 offset/limit 切片） */
  function pageRows(offset: number, count: number, prefix = 'row'): DataBrowserRow[] {
    return Array.from({ length: count }, (_, i) => ({
      instrument_id: `${prefix}-${offset + i}`,
      contract_size: offset + i,
    }))
  }

  it('窄屏条件命中：pageMode + 页面滚动根、首屏 offset=0/limit=200、只渲染已加载前缀（无骨架）与计数', async () => {
    installViewport(375)
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)

    expect(wrapper.classes()).toContain('data-view--sequential')
    const scroller = scrollerOf(wrapper)
    expect(scroller.props('pageMode')).toBe(true)
    expect(scroller.props('scrollParent')).toBe(window)
    expect(scroller.props('items')).toHaveLength(PAGE_SIZE)
    expect(wrapper.findAll('[data-test="data-row"]')).toHaveLength(PAGE_SIZE)
    expect(wrapper.find('[data-test="data-skeleton"]').exists()).toBe(false)
    expect(rowsMock).toHaveBeenCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
    })

    expect(wrapper.find('[data-test="data-load-more-foot"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 200 / 共 1000 行')
    const button = wrapper.find('[data-test="data-load-more"]')
    expect(button.text()).toBe('加载更多')
    expect(button.attributes('disabled')).toBeUndefined()
    // #1075 审查收敛：触底提前量取约一屏 px（不用相对 root 宽度的百分比 rootMargin）
    const margins = io.observedOptions().map(options => options.rootMargin)
    expect(margins.length).toBeGreaterThan(0)
    expect(margins.every(margin => (
      margin === `0px 0px ${Math.round(window.innerHeight)}px 0px`
    ))).toBe(true)
    wrapper.unmount()
  })

  it('条件边界：1024 宽 / 600 高命中顺序模式；1025 宽 / 900 高保持桌面', async () => {
    const cases = [
      { width: 1024, height: 768, sequential: true },
      { width: 1400, height: 600, sequential: true },
      { width: 1025, height: 900, sequential: false },
      { width: 1400, height: 900, sequential: false },
    ] as const
    for (const { width, height, sequential } of cases) {
      installViewport(width, height)
      const wrapper = await mountLoadedView()
      const label = `${width}x${height}`
      const scroller = scrollerOf(wrapper)
      expect(scroller.props('pageMode'), label).toBe(sequential)
      expect(wrapper.classes().includes('data-view--sequential'), label).toBe(sequential)
      if (sequential) {
        expect(scroller.props('items'), label).toHaveLength(PAGE_SIZE)
        expect(wrapper.find('[data-test="data-load-more-foot"]').exists(), label).toBe(true)
      } else {
        expect(scroller.props('items'), label).toHaveLength(1000)
        expect(wrapper.find('[data-test="data-load-more-foot"]').exists(), label).toBe(false)
      }
      wrapper.unmount()
    }
  })

  it('动态切换：窄→宽恢复桌面随机定位（拖拽停顿 150ms 发 offset 请求）；宽→窄回到顺序模式', async () => {
    const viewport = installViewport(375)
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    expect(rowsMock).toHaveBeenCalledTimes(1)
    expect(scrollerOf(wrapper).props('pageMode')).toBe(true)

    // 条件解除（宽 / 高都足够）：回到桌面形态，items 恢复 total 长度的行槽
    viewport.setSize(1400, 900)
    await flushAsync()
    expect(wrapper.classes()).not.toContain('data-view--sequential')
    expect(scrollerOf(wrapper).props('pageMode')).toBe(false)
    expect(scrollerOf(wrapper).props('items')).toHaveLength(1000)
    expect(wrapper.find('[data-test="data-load-more-foot"]').exists()).toBe(false)

    // 桌面随机定位：拖动滚动条停顿 150ms 才按行号发请求（桌面既有行为不回归）
    vi.useFakeTimers()
    const scroller = wrapper.find('.recycle-scroller-stub')
    ;(scroller.element as HTMLElement).scrollTop = 600 * 36
    await scroller.trigger('scroll')
    await vi.advanceTimersByTimeAsync(149)
    expect(rowsMock).toHaveBeenCalledTimes(1)
    await vi.advanceTimersByTimeAsync(1)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 600,
      limit: PAGE_SIZE,
    })
    expect(wrapper.find('[data-row-index="600"]').text()).toContain('row-600')

    // 再次命中窄屏条件：进入顺序模式（已加载前缀保留为 200 行）
    viewport.setSize(375, 768)
    await flushAsync()
    expect(wrapper.classes()).toContain('data-view--sequential')
    expect(scrollerOf(wrapper).props('pageMode')).toBe(true)
    expect(wrapper.find('[data-test="data-load-more-foot"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 200 / 共 1000 行')
    wrapper.unmount()
  })

  it('宽屏（1440×900）保持桌面：拖拽期间零请求、停顿 150ms 才按行号请求（不回归）', async () => {
    installViewport(1440, 900)
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    expect(scrollerOf(wrapper).props('pageMode')).toBe(false)
    expect(scrollerOf(wrapper).props('items')).toHaveLength(1000)
    expect(wrapper.find('[data-test="data-load-more-foot"]').exists()).toBe(false)

    vi.useFakeTimers()
    const scroller = wrapper.find('.recycle-scroller-stub')
    ;(scroller.element as HTMLElement).scrollTop = 600 * 36
    await scroller.trigger('scroll')
    await vi.advanceTimersByTimeAsync(149)
    expect(rowsMock).toHaveBeenCalledTimes(1)
    await vi.advanceTimersByTimeAsync(1)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 600,
      limit: PAGE_SIZE,
    })
    wrapper.unmount()
  })

  it('顺序模式忽略 RecycleScroller 的 scroll 事件（不因组件滚动触发行号随机定位请求）', async () => {
    installViewport(375)
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    vi.useFakeTimers()

    const scroller = wrapper.find('.recycle-scroller-stub')
    ;(scroller.element as HTMLElement).scrollTop = 600 * 36
    await scroller.trigger('scroll')
    await vi.advanceTimersByTimeAsync(200)
    await flushAsync()

    expect(rowsMock).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('点击「加载更多」：下一页 offset=200/limit=200 追加渲染，计数更新且保留已选行', async () => {
    installViewport(375)
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)

    await toggleRow(wrapper, 0)
    expect(wrapper.find('[data-test="data-selected-count"]').text()).toBe('已选 1 行')

    await clickLoadMore(wrapper)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 200,
      limit: PAGE_SIZE,
    })
    expect(wrapper.findAll('[data-test="data-row"]')).toHaveLength(400)
    const row200 = wrapper.find('[data-row-index="200"]')
    expect(row200.exists()).toBe(true)
    expect(row200.text()).toContain('row-200')
    expect(row200.find('[data-test="data-skeleton"]').exists()).toBe(false)
    expect(wrapper.find('[data-row-index="399"]').text()).toContain('row-399')
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 400 / 共 1000 行')

    // 加载更多保留已选行：计数仍 1、第 0 行仍勾选、新行未选中
    expect(wrapper.find('[data-test="data-selected-count"]').text()).toBe('已选 1 行')
    const row0Box = wrapper.find('[data-row-index="0"] [data-test="data-row-select"]')
    expect((row0Box.element as HTMLInputElement).checked).toBe(true)
    const row200Box = wrapper.find('[data-row-index="200"] [data-test="data-row-select"]')
    expect(row200Box.exists()).toBe(true)
    expect((row200Box.element as HTMLInputElement).checked).toBe(false)
    wrapper.unmount()
  })

  it('触底自动加载：IntersectionObserver 命中触发下一页；pending 期间连续触发 / 点击只发一次', async () => {
    installViewport(375)
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    expect(rowsMock).toHaveBeenCalledTimes(1)
    const pending = deferred<RowsResult>()
    rowsMock.mockReturnValueOnce(pending.promise)

    io.trigger(true)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 200,
      limit: PAGE_SIZE,
    })
    const button = (): ReturnType<VueWrapper['find']> =>
      wrapper.find('[data-test="data-load-more"]')
    expect(button().attributes('disabled')).toBeDefined()
    expect(button().text()).toBe('加载中…')

    // pending 期间：重复触底 + 点击按钮均不得重复发请求
    io.trigger(true)
    io.trigger(true)
    await button().trigger('click')
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)

    pending.resolve({
      available: true,
      total: 1000,
      items: pageRows(200, PAGE_SIZE),
    })
    await flushAsync()
    expect(button().text()).toBe('加载更多')
    expect(button().attributes('disabled')).toBeUndefined()
    expect(wrapper.findAll('[data-test="data-row"]')).toHaveLength(400)

    // 解析后再触底：下一页 offset = 已加载行数 400
    io.trigger(true)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(3)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 400,
      limit: PAGE_SIZE,
    })
    wrapper.unmount()
  })

  it('「加载更多」按钮 pending：禁用并显示「加载中…」，完成后恢复「加载更多」', async () => {
    installViewport(375)
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    const pending = deferred<RowsResult>()
    rowsMock.mockReturnValueOnce(pending.promise)
    const button = (): ReturnType<VueWrapper['find']> =>
      wrapper.find('[data-test="data-load-more"]')
    expect(button().text()).toBe('加载更多')
    expect(button().attributes('disabled')).toBeUndefined()

    await button().trigger('click')
    await flushAsync()
    expect(button().attributes('disabled')).toBeDefined()
    expect(button().text()).toBe('加载中…')

    pending.resolve({
      available: true,
      total: 1000,
      items: pageRows(200, PAGE_SIZE),
    })
    await flushAsync()
    expect(button().attributes('disabled')).toBeUndefined()
    expect(button().text()).toBe('加载更多')
    wrapper.unmount()
  })

  it('加载更多失败：显示行错误、按钮恢复可重试，重试仍从 offset=200 续拉', async () => {
    installViewport(375)
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    rowsMock.mockRejectedValueOnce(new Error('network'))

    await clickLoadMore(wrapper)
    expect(wrapper.find('[data-test="data-rows-error"]').text()).toBe('行数据加载失败')
    const button = wrapper.find('[data-test="data-load-more"]')
    expect(button.text()).toBe('加载更多')
    expect(button.attributes('disabled')).toBeUndefined()
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 200 / 共 1000 行')

    await button.trigger('click')
    await flushAsync()
    expect(wrapper.find('[data-test="data-rows-error"]').exists()).toBe(false)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 200,
      limit: PAGE_SIZE,
    })
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 400 / 共 1000 行')
    wrapper.unmount()
  })

  it('全部加载完（total=250）：显示「已全部加载」并禁用，不再发请求', async () => {
    installViewport(375)
    stubSmallRows(250)
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 200 / 共 250 行')

    await clickLoadMore(wrapper)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 200,
      limit: PAGE_SIZE,
    })
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 250 / 共 250 行')
    expect(wrapper.findAll('[data-test="data-row"]')).toHaveLength(250)
    const button = wrapper.find('[data-test="data-load-more"]')
    expect(button.text()).toBe('已全部加载')
    expect(button.attributes('disabled')).toBeDefined()

    // 触底也不得再发请求（已全部加载）
    io.trigger(true)
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)
    wrapper.unmount()
  })

  it('过滤 / 排序变化：重置回第一页（offset=0）、清空选择、计数回到 200', async () => {
    installViewport(375)
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    await clickLoadMore(wrapper)
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 400 / 共 1000 行')
    await toggleRow(wrapper, 0)
    expect(wrapper.find('[data-test="data-selected-count"]').text()).toBe('已选 1 行')

    const filterInput = wrapper.find('[data-test="data-filter-input-instrument_id"]')
    await filterInput.setValue('row')
    await filterInput.trigger('keydown', { key: 'Enter' })
    await flushAsync()
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'instrument_id', op: 'contains', value: 'row' }],
    })
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 200 / 共 1000 行')
    expect(wrapper.find('[data-test="data-selected-count"]').text()).toBe('已选 0 行')
    expect(wrapper.findAll('[data-test="data-row"]')).toHaveLength(200)

    // 排序变化同样归零并清选择
    await toggleRow(wrapper, 0)
    expect(wrapper.find('[data-test="data-selected-count"]').text()).toBe('已选 1 行')
    await wrapper.find('[data-test="data-sort-contract_size"]').trigger('click')
    await flushAsync()
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
      sort: 'contract_size',
      dir: 'asc',
      filters: [{ column: 'instrument_id', op: 'contains', value: 'row' }],
    })
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 200 / 共 1000 行')
    expect(wrapper.find('[data-test="data-selected-count"]').text()).toBe('已选 0 行')
    wrapper.unmount()
  })

  it('顺序模式删除：确认后从 offset=0 重拉第一页（不用深锚点）、清空选择、计数回到 200', async () => {
    loginAs('admin')
    installViewport(375)
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    await clickLoadMore(wrapper)
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 400 / 共 1000 行')
    await toggleRow(wrapper, 0)
    expect(wrapper.find('[data-test="data-selected-count"]').text()).toBe('已选 1 行')

    // 桌面形态的深位置锚点：若顺序模式误传 deleteAnchorIndex，刷新会请求 offset 30
    ;(wrapper.find('.recycle-scroller-stub').element as HTMLElement).scrollTop = 30 * 36
    await openDeleteDialog(wrapper)
    await bodyDom().find('[data-test="data-delete-confirm"]').trigger('click')
    await flushAsync()

    expect(dataBrowserApi.rowsDelete).toHaveBeenCalledWith('instruments', [{ instrument_id: 'row-0' }])
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
    })
    expect(wrapper.find('[data-test="data-selected-count"]').text()).toBe('已选 0 行')
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 200 / 共 1000 行')
    expect(wrapper.find('[data-test="data-delete-result"]').text()).toBe('已删除 1 行')
    wrapper.unmount()
  })

  it('过期响应丢弃：加载更多 pending 时过滤，新查询完成后旧响应不覆盖已加载前缀与计数', async () => {
    installViewport(375)
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    const pending = deferred<RowsResult>()
    rowsMock.mockReturnValueOnce(pending.promise)

    const loadMore = wrapper.find('[data-test="data-load-more"]')
    expect(loadMore.exists(), '缺少「加载更多」按钮').toBe(true)
    await loadMore.trigger('click')
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(2)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 200,
      limit: PAGE_SIZE,
    })

    // 新查询（过滤）：mock 切换为带独特标记的新结果集
    rowsMock.mockImplementation(async ({ offset = 0, limit = PAGE_SIZE }) => ({
      available: true,
      total: 1000,
      items: pageRows(offset, Math.max(0, Math.min(limit, 1000 - offset)), 'new'),
    }))
    const filterInput = wrapper.find('[data-test="data-filter-input-instrument_id"]')
    await filterInput.setValue('rb')
    await filterInput.trigger('keydown', { key: 'Enter' })
    await flushAsync()
    expect(rowsMock).toHaveBeenCalledTimes(3)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
      filters: [{ column: 'instrument_id', op: 'contains', value: 'rb' }],
    })
    expect(wrapper.find('[data-row-index="0"]').text()).toContain('new-0')
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 200 / 共 1000 行')

    // 旧的「加载更多」仍在飞但新查询已完成：按钮可用，新查询下一页可继续加载
    // （不在飞标志把点击静默吞掉；旧请求只能按请求序号丢弃）
    await clickLoadMore(wrapper)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 200,
      limit: PAGE_SIZE,
      filters: [{ column: 'instrument_id', op: 'contains', value: 'rb' }],
    })
    expect(wrapper.find('[data-row-index="200"]').text()).toContain('new-200')
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 400 / 共 1000 行')

    // 旧的加载更多响应（独特 old- 标记）迟到：必须被丢弃，不得覆盖 / 追加
    pending.resolve({
      available: true,
      total: 1000,
      items: pageRows(200, PAGE_SIZE, 'old'),
    })
    await flushAsync()
    expect(wrapper.text()).not.toContain('old-')
    expect(wrapper.find('[data-row-index="0"]').text()).toContain('new-0')
    expect(wrapper.find('[data-row-index="199"]').text()).toContain('new-199')
    expect(wrapper.find('[data-row-index="200"]').text()).toContain('new-200')
    expect(wrapper.find('[data-row-index="399"]').text()).toContain('new-399')
    expect(wrapper.findAll('[data-test="data-row"]')).toHaveLength(400)
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 400 / 共 1000 行')
    const buttonAfter = wrapper.find('[data-test="data-load-more"]')
    expect(buttonAfter.text()).toBe('加载更多')
    expect(buttonAfter.attributes('disabled')).toBeUndefined()
    wrapper.unmount()
  })

  it('进入顺序模式且无已加载前缀（桌面深位置删除后缩窄视口）：自动补拉 offset=0 第一页', async () => {
    loginAs('admin')
    const viewport = installViewport(1440, 900)
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)

    // 桌面随机定位到深位置（删除前锚点 = 500 行）。用真实定时器等 150 ms 防抖：
    // fake timers 推进会挂高新渲染 DOM 的 Vue invoker.attached，切换回真实时间后
    // 其事件时间戳更早会被 Vue 忽略（测试时序问题，不是实现缺陷）。
    const scroller = wrapper.find('.recycle-scroller-stub')
    ;(scroller.element as HTMLElement).scrollTop = 500 * 36
    await scroller.trigger('scroll')
    await new Promise(resolve => setTimeout(resolve, 160))
    await flushAsync()
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 500,
      limit: PAGE_SIZE,
    })

    // 桌面删除：refreshAfterDelete(500) 重置行窗口后只加载 [500, 700)，已加载前缀为 0
    await toggleRow(wrapper, 500)
    expect(wrapper.find('[data-test="data-selected-count"]').text()).toBe('已选 1 行')
    await openDeleteDialog(wrapper)
    await bodyDom().find('[data-test="data-delete-confirm"]').trigger('click')
    await flushAsync()
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 500,
      limit: PAGE_SIZE,
    })
    expect(rowsMock.mock.calls.filter(([query]) => query.offset === 0).length).toBe(1)

    // 缩窄视口：没有已加载前缀 → 进入顺序模式时自动补拉第一页
    viewport.setSize(375, 768)
    await flushAsync()
    expect(scrollerOf(wrapper).props('pageMode')).toBe(true)
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
    })
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 200 / 共 1000 行')
    expect(wrapper.find('[data-row-index="0"]').text()).toContain('row-0')
    wrapper.unmount()
  })

  it('加载更多期间 total 变小：保留旧已加载前缀并夹紧计数（已加载 150 / 共 150 行）', async () => {
    installViewport(375)
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)
    // offset=200 已越过新 total=150（契约：offset >= total 回空 items，不是错误）
    rowsMock.mockResolvedValueOnce({ available: true, total: 150, items: [] })

    await clickLoadMore(wrapper)
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 150 / 共 150 行')
    expect(wrapper.findAll('[data-test="data-row"]')).toHaveLength(150)
    expect(wrapper.find('[data-row-index="0"]').text()).toContain('row-0')
    expect(wrapper.find('[data-row-index="149"]').text()).toContain('row-149')
    const button = wrapper.find('[data-test="data-load-more"]')
    expect(button.text()).toBe('已全部加载')
    expect(button.attributes('disabled')).toBeDefined()
    wrapper.unmount()
  })

  it('顺序加载条件与 dashboard.css 布局 @media 同条件对齐（同一字面量，改一处即红）', () => {
    const match = /const SEQUENTIAL_MEDIA_QUERY = '([^']+)'/.exec(dataViewSource)
    expect(match, 'DataView.vue 缺少 SEQUENTIAL_MEDIA_QUERY 常量').not.toBeNull()
    const mediaQuery = match![1]
    expect(mediaQuery).toBe('(max-width: 1024px), (max-height: 600px)')
    expect(dashboardCssSource).toContain(`@media ${mediaQuery}`)
  })

  it('降级（窄屏 available:false）：显示降级提示、无行、无 load-more footer、不显示 0 行', async () => {
    installViewport(375)
    vi.mocked(dataBrowserApi.rows).mockResolvedValue({ available: false, reason: 'not_found' })
    const wrapper = await mountLoadedView()

    expect(wrapper.classes()).toContain('data-view--sequential')
    const degraded = wrapper.find('[data-test="data-degraded"]')
    expect(degraded.exists()).toBe(true)
    expect(degraded.text()).toContain('行情库不可用')
    expect(wrapper.find('[data-test="data-empty"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="data-total"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="data-loaded-count"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="data-load-more-foot"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="data-row"]').exists()).toBe(false)
    expect(wrapper.text()).not.toContain('共 0 行')
    wrapper.unmount()
  })

  it('空表（窄屏 available:true,total=0）：显示空态、无 load-more footer、不显示计数', async () => {
    installViewport(375)
    vi.mocked(dataBrowserApi.rows).mockResolvedValue({ available: true, total: 0, items: [] })
    const wrapper = await mountLoadedView()

    expect(wrapper.classes()).toContain('data-view--sequential')
    expect(wrapper.find('[data-test="data-empty"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="data-empty-hint"]').text()).toContain('sync_instruments')
    expect(wrapper.find('[data-test="data-load-more-foot"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="data-loaded-count"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="data-row"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('首屏错误（窄屏）：rowsError 可见，仍可点「加载更多」从第一页重试', async () => {
    installViewport(375)
    vi.mocked(dataBrowserApi.rows).mockRejectedValueOnce(new Error('network'))
    const wrapper = await mountLoadedView()
    const rowsMock = vi.mocked(dataBrowserApi.rows)

    expect(wrapper.classes()).toContain('data-view--sequential')
    expect(wrapper.find('[data-test="data-rows-error"]').text()).toBe('行数据加载失败')
    expect(wrapper.find('[data-test="data-load-more-foot"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="data-loaded-count"]').exists()).toBe(false)
    const button = wrapper.find('[data-test="data-load-more"]')
    expect(button.exists()).toBe(true)
    expect(button.text()).toBe('加载更多')
    expect(button.attributes('disabled')).toBeUndefined()

    await button.trigger('click')
    await flushAsync()
    expect(rowsMock).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 0,
      limit: PAGE_SIZE,
    })
    expect(wrapper.find('[data-test="data-rows-error"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 200 / 共 1000 行')
    expect(wrapper.find('[data-test="data-row"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('无 IntersectionObserver 时跳过自动触发，按钮仍可加载下一页', async () => {
    vi.stubGlobal('IntersectionObserver', undefined)
    installViewport(375)
    const wrapper = await mountLoadedView()

    expect(scrollerOf(wrapper).props('pageMode')).toBe(true)
    expect(wrapper.find('[data-test="data-load-more-foot"]').exists()).toBe(true)
    await clickLoadMore(wrapper)
    expect(vi.mocked(dataBrowserApi.rows)).toHaveBeenLastCalledWith({
      table: 'instruments',
      offset: 200,
      limit: PAGE_SIZE,
    })
    expect(wrapper.find('[data-test="data-loaded-count"]').text()).toBe('已加载 400 / 共 1000 行')
    wrapper.unmount()
  })

  it('顺序模式样式规则：内容随已加载行撑开、页面滚动、无内层竖向滚动与裁切', () => {
    expect(styleRuleBody('.data-view--sequential')).toContain('overflow-y: visible')

    const tableRule = styleRuleBody('.data-view--sequential .data-view__table')
    expect(tableRule).toContain('flex: none')
    expect(tableRule).toContain('overflow: visible')

    const scrollRule = styleRuleBody('.data-view--sequential .data-view__scroll')
    expect(scrollRule).toContain('flex: none')
    expect(scrollRule).toContain('overflow-y: visible')

    expect(styleRuleBody('.data-view--sequential .data-view__grid')).toContain('height: auto')

    const bodyRule = styleRuleBody('.data-view--sequential .data-view__body')
    expect(bodyRule).toContain('flex: none')
    expect(bodyRule).toContain('overflow: visible')

    expect(styleRuleBody('.data-view--sequential .data-view__scroller')).toContain('height: auto')
  })
})

// ===== #1235：断线重连后的数据面恢复（ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条）=====
describe('DataView（#1235 重连数据面恢复）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: TABLES })
    vi.mocked(dataBrowserApi.rowsDelete).mockResolvedValue({ deleted: 1 })
    stubRowsByTable()
  })

  it('mount 后 runDataRecovery 重拉表清单与当前行，错误 UI 清除且数据恢复', async () => {
    const wrapper = await mountLoadedView()
    expect(dataBrowserApi.tables).toHaveBeenCalledTimes(1)
    expect(wrapper.find('[data-test="data-total"]').text()).toBe('共 1000 行')

    // 连接中断：下一次表清单请求失败 → 页面出现错误条
    vi.mocked(dataBrowserApi.tables).mockRejectedValueOnce(new Error('network'))
    await useDataBrowserStore().init()
    await flushAsync()
    expect(wrapper.find('[data-test="data-tables-error"]').exists()).toBe(true)

    // 重连恢复：表清单与行数据更新，旧错误清除
    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: TABLES })
    vi.mocked(dataBrowserApi.rows).mockResolvedValue({
      available: true,
      total: 3,
      items: Array.from({ length: 3 }, (_, i) => ({
        instrument_id: `fresh-${i}`,
        contract_size: i,
      })),
    })
    await runDataRecovery()
    await flushAsync()

    expect(dataBrowserApi.tables).toHaveBeenCalledTimes(3)
    expect(wrapper.find('[data-test="data-tables-error"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="data-total"]').text()).toBe('共 3 行')
    expect(wrapper.text()).toContain('fresh-0')
    wrapper.unmount()
  })
})
