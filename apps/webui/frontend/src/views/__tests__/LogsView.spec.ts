import { describe, it, expect, vi, beforeEach } from 'vitest'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { useLogsStore } from '@/stores/logs'
import { useSystemStore } from '@/stores/system'
import * as logsApi from '@/api/logs'
import { runDataRecovery } from '@/composables/dataRecovery'
import LogsView from '../LogsView.vue'
// @media 整段规则文本断言与 DataSubNav / ImportWizardCard 共用一份实现（#846 的 createMediaBlock；
// 交易数据四 tab 自 #858 起窄屏改走 useBreakpoint 行为分支，不再做 @media 规则文本断言）
import { createMediaBlock } from '../../components/trading/__tests__/styleRuleBody'

const logsViewSource = readFileSync(
  join(dirname(fileURLToPath(import.meta.url)), '..', 'LogsView.vue'),
  'utf8',
)

// mock wsClient（LogsView 引用 useWebSocket，其内部触碰真实 WebSocket，须隔离）
vi.mock('@/composables/wsClient', () => ({
  useWebSocket: () => ({
    connectionState: { value: 'disconnected' },
    lastError: { value: null },
    connect: vi.fn(),
    disconnect: vi.fn(),
    mdConnect: vi.fn(),
    mdDisconnect: vi.fn(),
    subscribeLog: vi.fn(),
    unsubscribeLog: vi.fn(),
  }),
}))

// #1236：真实 loadFiles / 重连刷新会经 logsApi 发请求，mock 掉避免触真实 HTTP
vi.mock('@/api/logs', () => ({
  logsApi: {
    files: vi.fn().mockResolvedValue([]),
    content: vi.fn().mockResolvedValue({ lines: [], total: 0 }),
    stats: vi.fn(),
    aggregate: vi.fn(),
    timeline: vi.fn(),
    setLevel: vi.fn(),
    flush: vi.fn(),
  },
}))

// stub 重子组件与共享组件（各自已有独立测试）
const sharedStubs = {
  Icon: { template: '<span class="icon" />' },
  Dropdown: { props: ['modelValue'], template: '<span class="dropdown-stub">{{ String(modelValue) }}</span>' },
  DatePicker: { props: ['modelValue'], template: '<input class="datepicker-stub" />' },
  LogViewerTab: { template: '<div class="tab-viewer-stub">查看面板</div>' },
  LogAnalysisTab: { template: '<div class="tab-analysis-stub">分析面板</div>' },
}

describe('LogsView', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.spyOn(useLogsStore(), 'loadFiles').mockResolvedValue()
    vi.spyOn(useLogsStore(), 'refreshFiles').mockResolvedValue()
    vi.spyOn(useSystemStore(), 'init').mockResolvedValue()
  })

  // #847：级别控制整体移入系统设置；日志页只剩浏览，移除区块后日志浏览器不再被推低
  it('只渲染查看/分析面板，不再有级别控制区块', async () => {
    const w = mount(LogsView, { global: { stubs: sharedStubs } })
    await flushPromises()
    expect(w.text()).toContain('查看面板')
    expect(w.text()).toContain('分析面板')
    expect(w.text()).not.toContain('日志级别控制')
    // 日志浏览器成为页面唯一卡片（级别控制区块连同类卡一起移除）
    expect(w.findAll('.ds-card')).toHaveLength(1)
  })

  it('日志文件大小走共享格式化模块（IEC 单位档，不再用 KB/MB）', async () => {
    const store = useLogsStore()
    store.files = [
      { name: 'a.log', logger: 'dzweb', size: 2 * 1024 * 1024, mtime: '2026-10-26 15:00:00', path: '/logs/a.log' },
      { name: 'b.log', logger: 'dzweb', size: 1536, mtime: '2026-10-26 15:00:00', path: '/logs/b.log' },
      { name: 'c.log', logger: 'dzweb', size: 512, mtime: '2026-10-26 15:00:00', path: '/logs/c.log' },
    ]
    const w = mount(LogsView, { global: { stubs: sharedStubs } })
    await flushPromises()
    const meta = w.findAll('.log-browser__file-meta')
    expect(meta).toHaveLength(3)
    // #126：与监控页 / 配置页同一实现——IEC 档位，`B` 档取整、≥KiB 固定 1 位小数
    expect(meta[0].text()).toContain('2.0 MiB')
    expect(meta[1].text()).toContain('1.5 KiB')
    expect(meta[2].text()).toContain('512 B')
    // 旧实现的十进制标签 KB/MB 不再出现
    expect(w.text()).not.toContain('KB')
    expect(w.text()).not.toContain('MB')
  })

  it('点击页签切换 browserTab', async () => {
    const store = useLogsStore()
    const w = mount(LogsView, { global: { stubs: sharedStubs } })
    await flushPromises()
    // #1378：页签迁到共享 Tabs（按钮组 role=group + aria-pressed）
    const tabsRoot = w.find('.log-browser__tabs')
    expect(tabsRoot.attributes('role')).toBe('group')
    expect(tabsRoot.attributes('aria-label')).toBe('日志浏览视图')
    expect(tabsRoot.findAll('.ds-tab')).toHaveLength(2)
    expect(tabsRoot.find('.ds-tab.is-active').text().trim()).toBe('查看')
    expect(tabsRoot.find('.ds-tab[aria-pressed="true"]').text().trim()).toBe('查看')
    const analysisTab = w.findAll('button').find(b => b.text().trim() === '分析')
    await analysisTab!.trigger('click')
    expect(store.browserTab).toBe('analysis')
  })
})
// 日志文件列表键盘可达（#206 B3）：列表项原为 div + @click，键盘用户无法查看任何日志
// （本页没有替代路径），故按 listbox/option 语义 + Enter/Space 选择。
describe('LogsView 日志文件列表键盘可达（#206）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.spyOn(useLogsStore(), 'loadFiles').mockResolvedValue()
    vi.spyOn(useLogsStore(), 'refreshFiles').mockResolvedValue()
    vi.spyOn(useSystemStore(), 'init').mockResolvedValue()
  })

  function seedFiles() {
    const store = useLogsStore()
    store.files = [
      { name: 'a.log', logger: 'dzweb', size: 1024, mtime: '2026-10-26 15:00:00', path: '/logs/a.log' },
      { name: 'b.log', logger: 'dzmd_ctp', size: 2048, mtime: '2026-10-26 15:00:00', path: '/logs/b.log' },
    ]
    return store
  }

  it('文件项暴露 listbox/option 语义，选中态经 aria-selected 表达', async () => {
    const store = seedFiles()
    const w = mount(LogsView, { global: { stubs: sharedStubs } })
    await flushPromises()

    const list = w.find('.log-browser__file-list')
    expect(list.attributes('role')).toBe('listbox')
    // 单一 tab 停靠点在容器上（APG 单选 listbox）：整组在 Tab 序列里只占一格
    expect(list.attributes('tabindex')).toBe('0')
    expect(list.attributes('aria-label')).toBe('日志文件')
    // 当前项经 aria-activedescendant 指到具体的 option id
    const activeId = list.attributes('aria-activedescendant')
    expect(activeId).toBeTruthy()

    const items = w.findAll('.log-browser__file-item')
    expect(items).toHaveLength(2)
    for (const item of items) {
      expect(item.attributes('role')).toBe('option')
      // option 由 activedescendant 指示，自身不进 Tab 序列（-1 仍可被脚本聚焦）
      expect(item.attributes('tabindex')).toBe('-1')
      expect(item.attributes('id')).toBeTruthy()
    }
    expect(items[0].attributes('id')).toBe(activeId)

    // 未选中时两项都是 false（不是缺省属性）
    expect(items[0].attributes('aria-selected')).toBe('false')

    store.selectedFile = '/logs/b.log'
    await flushPromises()
    const after = w.findAll('.log-browser__file-item')
    expect(after[0].attributes('aria-selected')).toBe('false')
    expect(after[1].attributes('aria-selected')).toBe('true')
    // activedescendant 跟随选中项
    expect(w.find('.log-browser__file-list').attributes('aria-activedescendant')).toBe(after[1].attributes('id'))
  })

  it('方向键在文件项之间移动并选中（listbox 键盘语义）', async () => {
    const store = seedFiles()
    const selectSpy = vi.spyOn(store, 'selectFile').mockImplementation(async (path, logger) => {
      store.selectedFile = path
      store.selectedLogger = logger
    })
    const w = mount(LogsView, { global: { stubs: sharedStubs } })
    await flushPromises()

    const list = w.find('.log-browser__file-list')
    // 初始无选中 → activedescendant 落在首项；ArrowDown 选第二项
    await list.trigger('keydown', { key: 'ArrowDown' })
    await flushPromises()
    expect(selectSpy).toHaveBeenLastCalledWith('/logs/b.log', 'dzmd_ctp')

    // 已在末项，再 ArrowDown 不越界（仍停在末项）
    await list.trigger('keydown', { key: 'ArrowDown' })
    await flushPromises()
    expect(selectSpy).toHaveBeenCalledTimes(2)

    // Home 回到首项
    await list.trigger('keydown', { key: 'Home' })
    await flushPromises()
    expect(selectSpy).toHaveBeenLastCalledWith('/logs/a.log', 'dzweb')
    expect(store.selectedFile).toBe('/logs/a.log')

    // End 到末项
    await list.trigger('keydown', { key: 'End' })
    await flushPromises()
    expect(store.selectedFile).toBe('/logs/b.log')
  })

  it('Enter 与 Space 在容器上选中当前项（键盘用户的真实路径）', async () => {
    const store = seedFiles()
    const selectSpy = vi.spyOn(store, 'selectFile').mockImplementation(async (path, logger) => {
      store.selectedFile = path
      store.selectedLogger = logger
    })
    const w = mount(LogsView, { global: { stubs: sharedStubs } })
    await flushPromises()

    const list = w.find('.log-browser__file-list')
    // 无选中时 activedescendant 在首项，Enter 选它
    await list.trigger('keydown', { key: 'Enter' })
    await flushPromises()
    expect(selectSpy).toHaveBeenCalledWith('/logs/a.log', 'dzweb')
    expect(store.selectedFile).toBe('/logs/a.log')

    // Space 选中「当前」项——先移到第二项再按 Space
    await list.trigger('keydown', { key: 'ArrowDown' })
    await flushPromises()
    expect(store.selectedFile).toBe('/logs/b.log')
    await list.trigger('keydown', { key: ' ' })
    await flushPromises()
    expect(store.selectedFile).toBe('/logs/b.log')

    // 结构约束：option 不进 Tab 序列（tabindex=-1），整个列表只有容器一个 tab 停靠点。
    // 这是「键盘焦点永远在容器」的前提，也是 option 不该自带 keydown 的原因。
    // （不能用「对 option 派发 keydown 看是否选中」来断言——VTU 派发的事件会冒泡到
    // 容器的 handler，那样测出来的是容器路径，与 option 无关。）
    for (const option of w.findAll('.log-browser__file-item')) {
      expect(option.attributes('tabindex')).toBe('-1')
    }
    expect(list.attributes('tabindex')).toBe('0')
  })

  it('鼠标点击仍能选中（原有路径未被键盘改动破坏）', async () => {
    const store = seedFiles()
    vi.spyOn(store, 'selectFile').mockResolvedValue()
    const w = mount(LogsView, { global: { stubs: sharedStubs } })
    await flushPromises()

    await w.findAll('.log-browser__file-item')[1].trigger('click')
    await flushPromises()
    expect(store.selectFile).toHaveBeenCalledWith('/logs/b.log', 'dzmd_ctp')
  })
})

// #853：窄屏把侧栏的 logger / 日期筛选收进查看器的「筛选」按钮，文件列表为空时
// 必须能区分「筛选过窄」与「本来就没有日志文件」。
describe('LogsView 窄屏筛选归属与文件列表空态（#853）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.spyOn(useLogsStore(), 'loadFiles').mockResolvedValue()
    vi.spyOn(useLogsStore(), 'refreshFiles').mockResolvedValue()
    vi.spyOn(useSystemStore(), 'init').mockResolvedValue()
  })

  it('手机（<768）侧栏的 logger / 日期筛选让位给查看器的「筛选」按钮', async () => {
    const mediaBlock = createMediaBlock(logsViewSource, 'LogsView.vue')
    const mobile = mediaBlock('(max-width: 767.98px)')
    // 布局重排走 CSS 媒体查询（与 useBreakpoint 的 md=768 行为分支同一宽度）
    expect(mobile).toContain('.log-browser__filter')
    expect(mobile).toContain('.log-browser__date-filter')
    expect(mobile).toContain('display: none')

    // 模板真的用这两个类名承载控件：类名改名会让上面的媒体查询静默失效（文本断言仍绿）
    const w = mount(LogsView, { global: { stubs: sharedStubs } })
    await flushPromises()
    expect(w.find('.log-browser__filter').exists()).toBe(true)
    expect(w.find('.log-browser__date-filter').exists()).toBe(true)
    w.unmount()
  })

  it('文件列表为空且文件筛选生效时说明是筛得太窄，并给出一键清除', async () => {
    const store = useLogsStore()
    store.fileLoggerFilter = 'dzweb'
    const clearSpy = vi.spyOn(store, 'clearFileFilters').mockResolvedValue()

    const w = mount(LogsView, { global: { stubs: sharedStubs } })
    await flushPromises()

    const empty = w.find('[data-test="log-files-empty"]')
    expect(empty.exists()).toBe(true)
    expect(empty.text()).toContain('没有匹配当前筛选条件的日志文件')
    const clearBtn = empty.findAll('button').find(b => b.text().trim() === '清除筛选')
    expect(clearBtn).toBeTruthy()
    await clearBtn!.trigger('click')
    await flushPromises()
    expect(clearSpy).toHaveBeenCalledTimes(1)
  })

  it('没有文件筛选时展示「暂无日志文件」，不把空列表说成筛选所致', async () => {
    const store = useLogsStore()
    store.fileLoggerFilter = ''
    store.fileDateFilter = ''

    const w = mount(LogsView, { global: { stubs: sharedStubs } })
    await flushPromises()

    const empty = w.find('[data-test="log-files-empty"]')
    expect(empty.text()).toContain('暂无日志文件')
    expect(empty.text()).not.toContain('筛选')
    expect(empty.findAll('button').find(b => b.text().trim() === '清除筛选')).toBeUndefined()
  })
})

// #1236 / ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条：日志页初始化与重连刷新
describe('LogsView 重连数据面恢复（#1236）', () => {
  const fileA = { name: 'a.log', logger: 'dzweb', size: 1024, mtime: '2026-12-28 10:00:00', path: '/logs/a.log' }
  const fileB = { name: 'b.log', logger: 'dzweb', size: 2048, mtime: '2026-12-28 10:05:00', path: '/logs/b.log' }

  beforeEach(() => {
    setActivePinia(createPinia())
    vi.mocked(logsApi.logsApi.files).mockReset()
    vi.mocked(logsApi.logsApi.content).mockReset()
    vi.mocked(logsApi.logsApi.files).mockResolvedValue([fileA])
    vi.mocked(logsApi.logsApi.content).mockResolvedValue({ lines: [], total: 0 })
    vi.spyOn(useSystemStore(), 'init').mockResolvedValue()
  })

  it('未挂载日志页（store 未初始化）时 runDataRecovery 不请求日志接口', async () => {
    const store = useLogsStore()
    expect(store.initialized).toBe(false)
    await runDataRecovery()
    expect(logsApi.logsApi.files).not.toHaveBeenCalled()
    expect(logsApi.logsApi.content).not.toHaveBeenCalled()
  })

  it('日志页挂载（真实 loadFiles 路径）后已初始化，重连重新拉取文件列表并更新界面', async () => {
    const store = useLogsStore()
    const w = mount(LogsView, { global: { stubs: sharedStubs } })
    await flushPromises()

    expect(store.initialized).toBe(true)
    expect(store.files.map(f => f.path)).toEqual(['/logs/a.log'])
    expect(logsApi.logsApi.files).toHaveBeenCalledTimes(1)

    vi.mocked(logsApi.logsApi.files).mockResolvedValue([fileA, fileB])
    await runDataRecovery()
    await flushPromises()

    expect(logsApi.logsApi.files).toHaveBeenCalledTimes(2)
    expect(store.files.map(f => f.path)).toEqual(['/logs/a.log', '/logs/b.log'])
    expect(w.findAll('.log-browser__file-item')).toHaveLength(2)
    w.unmount()
  })

  it('打开文件后重连：刷新列表并重载当前文件内容', async () => {
    const store = useLogsStore()
    const w = mount(LogsView, { global: { stubs: sharedStubs } })
    await flushPromises()

    vi.mocked(logsApi.logsApi.content).mockResolvedValue({
      lines: [{
        n: 1, ts: '2026-12-28T10:00:00.000000000+08:00', level: 'info', logger: 'dzweb',
        func: 'f', file: 'a.cpp', line: 1, pid: '1', tid: '2', msg: 'old', raw: 'old', parsed: true,
      }],
      total: 1,
    })
    await store.selectFile('/logs/a.log', 'dzweb')
    expect(logsApi.logsApi.content).toHaveBeenCalledTimes(1)

    vi.mocked(logsApi.logsApi.content).mockResolvedValue({
      lines: [{
        n: 2, ts: '2026-12-28T10:01:00.000000000+08:00', level: 'info', logger: 'dzweb',
        func: 'f', file: 'a.cpp', line: 2, pid: '1', tid: '2', msg: 'offline', raw: 'offline', parsed: true,
      }],
      total: 2,
    })
    await runDataRecovery()
    await flushPromises()

    expect(logsApi.logsApi.files).toHaveBeenCalledTimes(2)
    expect(logsApi.logsApi.content).toHaveBeenCalledTimes(2)
    expect(store.lines.map(l => l.msg)).toEqual(['offline'])
    expect(store.totalLines).toBe(2)
    w.unmount()
  })
})
