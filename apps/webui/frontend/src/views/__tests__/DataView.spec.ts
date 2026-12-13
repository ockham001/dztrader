import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { nextTick } from 'vue'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { mount } from '@vue/test-utils'
import type { VueWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import DataView from '../DataView.vue'
import { useDataBrowserStore } from '@/stores/dataBrowser'
import { useAuthStore } from '@/stores/auth'
import { useToastStore } from '@/stores/toast'
import { dataBrowserApi } from '@/api/dataBrowser'
import { dataImportApi } from '@/api/dataImport'
import { dataProvidersApi } from '@/api/dataProviders'
import { COLUMN_WIDTHS_STORAGE_KEY } from '@/composables/dataBrowserColumnWidths'
import { ApiError } from '@/api/client'
import type { DataBrowserColumn, DataBrowserTable } from '@/types/dataBrowser'
import type { ProviderView } from '@/types/dataProvider'
// 样式规则文本断言与交易数据四 tab 共用一份实现（#801 收敛四 tab，#808 纳入本页）。
import { createStyleRuleBody } from '../../components/trading/__tests__/styleRuleBody'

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

// #822：数据提供商凭据配置区块（仅 admin 挂载）也走 REST：mock 掉端点模块，避免真实 fetch，
// 并让「admin 渲染区块 / 非 admin 不渲染」用例可断言请求次数。
vi.mock('@/api/dataProviders', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/dataProviders')>()
  return {
    ...actual,
    dataProvidersApi: { getProviders: vi.fn(), updateProvider: vi.fn() },
  }
})

// #823：导入向导（仅 admin 挂载）挂载即读批次列表（恢复在途批次）：mock 掉端点模块，
// 避免真实 fetch，并让「admin 渲染向导 / 非 admin 不渲染」用例可断言请求次数。
vi.mock('@/api/dataImport', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/dataImport')>()
  return {
    ...actual,
    dataImportApi: {
      createBatch: vi.fn(),
      listBatches: vi.fn(async () => ({ batches: [] })),
      getBatch: vi.fn(),
      commitBatch: vi.fn(),
      cancelBatch: vi.fn(),
    },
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

/** 提供商目录 fixture（#822 / 契约 rest §2.12.1 示例响应的最小可用形状） */
const GM_PROVIDER: ProviderView = {
  id: 'gm',
  name: '掘金量化',
  configured: true,
  config: { token: '****', endpoint: '192.168.0.20:7001' },
  sdk_version: null,
  product_classes: ['futures', 'option'],
  disabled_product_classes: [{ id: 'equity', reason: 'no contract semantics fields' }],
  exchanges: ['SHFE', 'DCE', 'CZCE', 'CFFEX', 'INE', 'GFEX'],
  scopes: ['latest', 'trading_day'],
  modes: ['fill_gaps', 'overwrite'],
}

/** 契约默认页大小（与 api/dataBrowser 的 DATA_BROWSER_PAGE_SIZE 一致） */
const PAGE_SIZE = 200

/**
 * 等待「多级 await 的 store 动作 + Vue 渲染」走完。
 * 不用 flushPromises：滚动防抖用例会安装 fake timers，而 flushPromises 依赖 setTimeout/setImmediate。
 */
async function flushAsync(): Promise<void> {
  for (let i = 0; i < 20; i++) await Promise.resolve()
  await nextTick()
}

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
  const wrapper = mount(DataView)
  await flushAsync()
  return wrapper
}

// ===== #700 删除行用例的辅助函数 =====

/** 登录为指定角色（DataView 的删除入口只读 auth.isAdmin） */
function loginAs(role: 'admin' | 'user'): void {
  useAuthStore().user = {
    id: 1,
    username: role,
    display_name: role,
    email: `${role}@example.com`,
    role,
    status: 'online',
    created_at: '2026-01-01',
  }
}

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
    // #822：admin 用例会挂载提供商配置卡（挂载即 GET 目录），给默认成功响应
    vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({ providers: [GM_PROVIDER] })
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

    expect(wrapper.find('[data-test="data-delete-dialog"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="data-delete-single-key"]').text())
      .toBe('instrument_id = row-0')
    // 破坏性操作每次都确认：不得出现「不再提示」入口
    expect(wrapper.text()).not.toContain('不再提示')
    expect(wrapper.find('[data-test="data-delete-dont-ask"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('批量对话框：「已选 6 行」+ 前 5 个主键 + 「等 6 项」', async () => {
    loginAs('admin')
    stubSmallRows(8)
    const wrapper = await mountLoadedView()

    for (const index of [0, 1, 2, 3, 4, 5]) await toggleRow(wrapper, index)
    await openDeleteDialog(wrapper)

    expect(wrapper.find('[data-test="data-delete-batch-count"]').text()).toBe('6')
    const preview = wrapper.findAll('[data-test="data-delete-preview-key"]')
      .map(node => node.text())
    expect(preview).toEqual(['row-0', 'row-1', 'row-2', 'row-3', 'row-4'])
    expect(wrapper.find('[data-test="data-delete-more"]').text()).toBe('等 6 项')
    expect(wrapper.text()).not.toContain('不再提示')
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
    await wrapper.find('[data-test="data-delete-confirm"]').trigger('click')
    await flushAsync()

    // 单行/多选走同一条路径：一次批量请求，body 只含业务键列
    expect(dataBrowserApi.rowsDelete).toHaveBeenCalledTimes(1)
    expect(dataBrowserApi.rowsDelete).toHaveBeenCalledWith('instruments', [
      { instrument_id: 'row-0' },
      { instrument_id: 'row-1' },
    ])
    expect(wrapper.find('[data-test="data-delete-dialog"]').exists()).toBe(false)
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
      wrapper.find('[data-test="data-delete-confirm"]')

    await confirm().trigger('click')
    await nextTick()
    expect(confirm().attributes('disabled')).toBeDefined()
    await confirm().trigger('click')
    expect(dataBrowserApi.rowsDelete).toHaveBeenCalledTimes(1)

    pendingDelete.resolve({ deleted: 1 })
    await flushAsync()
    expect(wrapper.find('[data-test="data-delete-dialog"]').exists()).toBe(false)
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
    await wrapper.find('[data-test="data-delete-confirm"]').trigger('click')
    await flushAsync()

    expect(wrapper.find('[data-test="data-delete-dialog"]').exists()).toBe(false)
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
    await wrapper.find('[data-test="data-delete-confirm"]').trigger('click')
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
    await wrapper.find('[data-test="data-delete-confirm"]').trigger('click')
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
    await wrapper.find('[data-test="data-delete-confirm"]').trigger('click')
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
    const note = wrapper.find('[data-test="data-delete-note"]')
    expect(note.exists()).toBe(true)
    // 中性通用提示：不声称「不可撤销」（对 instruments 不成立——td 下次同步会写回），
    // 也不承载任何逐表语义（原 data-delete-semantics 逐表渲染点已删除）
    expect(note.text()).not.toContain('不可撤销')
    expect(note.text()).not.toContain('尽力而为')
    expect(note.text()).not.toContain('永久')
    expect(note.text()).not.toContain('td 下次全量同步')
    expect(note.text()).toContain('请确认')
    expect(wrapper.find('[data-test="data-delete-semantics"]').exists()).toBe(false)
    wrapper.unmount()
  })
})

// ===== #734：表格可横滚 + 列宽自适应 / 拖拽持久化 / 重置（AC 1–8）=====
describe('DataView（#734 列宽与横向滚动）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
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
    // 每列都有正宽度：不再被 flex: 1 1 120px 压扁（AC1）
    for (const width of headerWidths) expect(width).toBeGreaterThan(0)
    // 15 列总宽 > 页面上限 1600px：横向滚动必然出现（AC1）
    expect(headerWidths.reduce((sum, width) => sum + width, 0)).toBeGreaterThan(1600)
    // 过滤行与数据行逐列同宽（AC2：列始终对齐）
    expect(widthOf(filterCells)).toEqual(headerWidths)
    expect(widthOf(rowCells)).toEqual(headerWidths)

    // 按列类型自适应：文本列（instrument_id）比数值列（contract_size）宽（AC4）
    const textWidth = headerWidths[INSTRUMENT_COLUMNS.findIndex(column => column.name === 'instrument_id')]
    const numberWidth = headerWidths[INSTRUMENT_COLUMNS.findIndex(column => column.name === 'contract_size')]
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

  it('拖拽表头右边界改宽：拖动中实时生效，松手后按「表名 + 列名」写入 localStorage', async () => {
    const wrapper = await mountLoadedView()
    const header = wrapper.find('[data-test="data-columns"] .data-view__cell')
    const resizer = wrapper.find('[data-test="data-column-resize-instrument_id"]')
    expect(resizer.exists()).toBe(true)
    const startWidth = Number.parseFloat((header.element as HTMLElement).style.width)

    // 按下手柄（真实 MouseEvent：handler 读 clientX / button）
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    await nextTick()
    expect(Number.parseFloat((header.element as HTMLElement).style.width)).toBe(startWidth + 60)
    // 拖动中不写存储（松手才落盘）
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()

    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(JSON.parse(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY) ?? '{}')).toEqual({
      instruments: { instrument_id: startWidth + 60 },
    })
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

    // 键盘 ArrowRight 加宽 16px 并持久化（拖拽的无障碍等价入口）
    resizer.element.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', bubbles: true }))
    await nextTick()
    expect(Number.parseFloat((header.element as HTMLElement).style.width)).toBe(startWidth + 16)
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toContain('instrument_id')
    expect(rowsMock.mock.calls.length).toBe(callsBefore)
    wrapper.unmount()
  })

  it('重置列宽：清掉当前表覆盖回到自适应、清空存储，按钮恢复禁用（AC6）', async () => {
    const wrapper = await mountLoadedView()
    const reset = wrapper.find('[data-test="data-reset-column-widths"]')
    // 无覆盖时按钮禁用
    expect(reset.exists()).toBe(true)
    expect(reset.attributes('disabled')).toBeDefined()

    const header = wrapper.find('[data-test="data-columns"] .data-view__cell')
    const autoWidth = Number.parseFloat((header.element as HTMLElement).style.width)
    const resizer = wrapper.find('[data-test="data-column-resize-instrument_id"]')
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 150 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    await nextTick()
    expect(Number.parseFloat((header.element as HTMLElement).style.width)).toBe(autoWidth + 50)
    expect(reset.attributes('disabled')).toBeUndefined()

    await reset.trigger('click')
    expect(Number.parseFloat((header.element as HTMLElement).style.width)).toBe(autoWidth)
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()
    expect(reset.attributes('disabled')).toBeDefined()
    wrapper.unmount()
  })

  it('列宽手柄是同级交互控件：role=separator + aria-valuenow/min/max 随宽度更新（a11y）', async () => {
    const wrapper = await mountLoadedView()
    const resizer = wrapper.find('[data-test="data-column-resize-instrument_id"]')
    expect(resizer.attributes('role')).toBe('separator')
    expect(resizer.attributes('aria-orientation')).toBe('vertical')
    const headerWidth = Number.parseFloat(
      (wrapper.find('[data-test="data-columns"] .data-view__cell').element as HTMLElement).style.width,
    )
    // 可聚焦 separator 必须能播报当前值 / 边界（WAI-ARIA 1.2）
    expect(resizer.attributes('aria-valuenow')).toBe(String(headerWidth))
    expect(resizer.attributes('aria-valuemin')).toBe('80')
    expect(resizer.attributes('aria-valuemax')).toBe('420')
    // 手柄不在 role=button 的排序按钮内部（避免嵌套交互控件）
    expect(resizer.element.closest('[role="button"]')).toBeNull()

    // 键盘微调后 aria-valuenow 同步（读屏用户能感知宽度变化）
    resizer.element.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', bubbles: true }))
    await nextTick()
    expect(resizer.attributes('aria-valuenow')).toBe(String(headerWidth + 16))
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

// ===== #822：数据提供商凭据配置区块（仅 admin 可见；契约 rest §2.12.1 + §4）=====
// 区块内容（三态 / 占位符回传 / 错误映射）由 components/data/__tests__/ProviderConfigCard.spec.ts
// 覆盖；本页只负责可见性门控与插入位置。
describe('DataView（#822 数据提供商凭据配置）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: [INSTRUMENTS] })
    vi.mocked(dataBrowserApi.rowsDelete).mockResolvedValue({ deleted: 1 })
    stubRowsByTable()
    vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({ providers: [GM_PROVIDER] })
  })

  afterEach(() => {
    localStorage.clear()
  })

  it('admin：渲染提供商配置区块并拉取提供商目录', async () => {
    loginAs('admin')
    const wrapper = await mountLoadedView()

    expect(wrapper.find('[data-test="provider-config-card"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="provider-config-card"]').text()).toContain('掘金量化')
    // #822 配置卡与 #823 导入向导各自自包含地读一次目录（两个独立区块，不共享 store）
    expect(vi.mocked(dataProvidersApi.getProviders)).toHaveBeenCalledTimes(2)
    // 区块在页头之后、表格区之前（契约 rest §4：配置区仅 admin 可见）
    const card = wrapper.find('[data-test="provider-config-card"]').element
    const header = wrapper.find('.page-header').element
    expect(header.compareDocumentPosition(card) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy()
    const table = wrapper.find('.data-view__table').element
    expect(card.compareDocumentPosition(table) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy()
    wrapper.unmount()
  })

  it('非 admin：不渲染提供商配置区块，也不发配置请求（服务端 403 仍兜底）', async () => {
    loginAs('user')
    const wrapper = await mountLoadedView()

    expect(wrapper.find('[data-test="provider-config-card"]').exists()).toBe(false)
    expect(vi.mocked(dataProvidersApi.getProviders)).not.toHaveBeenCalled()
    wrapper.unmount()
  })
})

// #823：第三方导入向导（契约 rest §2.12.2–§2.12.5）。向导自身行为由
// components/data/__tests__/ImportWizardCard.spec.ts 覆盖；本页只负责**可见性门控与插入位置**。
describe('DataView（#823 第三方导入向导）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
    vi.mocked(dataBrowserApi.tables).mockResolvedValue({ tables: [INSTRUMENTS] })
    vi.mocked(dataBrowserApi.rowsDelete).mockResolvedValue({ deleted: 1 })
    stubRowsByTable()
    vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({ providers: [GM_PROVIDER] })
    vi.mocked(dataImportApi.listBatches).mockResolvedValue({ batches: [] })
  })

  afterEach(() => {
    localStorage.clear()
  })

  it('admin：渲染导入向导并读取批次列表（恢复在途批次）', async () => {
    loginAs('admin')
    const wrapper = await mountLoadedView()

    expect(wrapper.find('[data-test="import-wizard"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="import-wizard"]').text()).toContain('从第三方导入合约')
    expect(vi.mocked(dataImportApi.listBatches)).toHaveBeenCalledTimes(1)
    // 向导在凭据配置区块之后、表格区之前（先配凭据、再导入的阅读顺序）
    const wizard = wrapper.find('[data-test="import-wizard"]').element
    const config = wrapper.find('[data-test="provider-config-card"]').element
    expect(config.compareDocumentPosition(wizard) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy()
    const table = wrapper.find('.data-view__table').element
    expect(wizard.compareDocumentPosition(table) & Node.DOCUMENT_POSITION_FOLLOWING).toBeTruthy()
    wrapper.unmount()
  })

  it('非 admin：看不到导入向导，也不发任何导入请求（服务端写端点 403 仍兜底）', async () => {
    loginAs('user')
    const wrapper = await mountLoadedView()

    expect(wrapper.find('[data-test="import-wizard"]').exists()).toBe(false)
    expect(vi.mocked(dataImportApi.listBatches)).not.toHaveBeenCalled()
    expect(vi.mocked(dataImportApi.createBatch)).not.toHaveBeenCalled()
    wrapper.unmount()
  })
})
