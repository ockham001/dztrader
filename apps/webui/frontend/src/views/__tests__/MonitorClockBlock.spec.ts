import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { enableAutoUnmount, mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import MonitorView from '../MonitorView.vue'
import { sysmonApi } from '@/api/sysmon'
import { useAuthStore } from '@/stores/auth'
import { sysmonPending, useSysmonStore } from '@/stores/sysmon'
import {
  SYSMON_CLOCK_LIVE,
  makeSysmonConfig,
  makeSysmonSnapshot,
} from '@/test-utils/sysmonSnapshot'

// #450：监控页时钟块（契约 sysmon §2.9 / §2.8 / §3.1）。
// 旧「时间卡片」（#302）随台账删除，改为块内四数字 + 服务器表 + 同步服务一行；口径全部复用
// `composables/sysmonClock.ts`（域状态 / 定档 / 质量判据 / 失败原因 / 每台单元格）。
// 本文件只覆盖**按钮与交互边界**（非 admin / HTTP 失败 / pending / 冷却 / 配置关闭），
// 四数字与空态的渲染断言在 MonitorView.spec.ts（三块行为用例）里，避免同一事实两处维护。

vi.mock('@/api/sysmon', () => ({
  sysmonApi: {
    getSnapshot: vi.fn(),
    setConfig: vi.fn(),
    getConfig: vi.fn(),
    getHistory: vi.fn(),
    probeClock: vi.fn(),
  },
}))

const stubs = { Icon: { template: '<span class="icon" />' } }

/** admin 判定走 auth store 的 isAdmin（role === 'admin'），与网络开关 / 配置编辑同一权限来源 */
function setRole(role: 'admin' | 'user'): void {
  useAuthStore().user = {
    id: 1,
    username: role,
    display_name: role,
    email: `${role}@x.com`,
    role,
    status: 'online',
    created_at: '2026-08-01',
  }
}

async function mountView() {
  const wrapper = mount(MonitorView, { global: { stubs } })
  await flushPromises()
  return wrapper
}

// #371：MonitorView 挂了 1 秒 ticker，用例必须卸载 —— 不卸载时未清理的定时器会在
// 后续用例的 flush 里插入无主更新，实测会让无关用例偶发假红。
enableAutoUnmount(afterEach)

describe('时钟块 · 「立即查询」的交互边界（契约 sysmon §1.1 / §3.1）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    sysmonPending.__resetForTests()
    vi.clearAllMocks()
  })

  afterEach(() => {
    vi.useRealTimers()
  })

  it('非 admin：按钮可见但不可点（避免隐藏造成「功能不存在」的误解），点击不下发', async () => {
    setRole('user')
    vi.mocked(sysmonApi.getSnapshot).mockResolvedValue(makeSysmonSnapshot({ clock: SYSMON_CLOCK_LIVE }))
    const wrapper = await mountView()

    const button = wrapper.find('[data-test="monitor-clock-probe"]')
    expect(button.exists()).toBe(true)
    expect(button.attributes('disabled')).toBeDefined()
    expect(button.attributes('title')).toContain('仅管理员')
    await button.trigger('click')
    await flushPromises()
    expect(sysmonApi.probeClock).not.toHaveBeenCalled()
  })

  it('配置关闭：按钮渲染但置灰（点击无处可点，dzsysmon 会忽略）', async () => {
    setRole('admin')
    vi.mocked(sysmonApi.getSnapshot).mockResolvedValue(makeSysmonSnapshot({ clock: null }))
    const wrapper = await mountView()

    expect(wrapper.find('[data-test="monitor-clock-probe"]').attributes('disabled')).toBeDefined()
    expect(wrapper.find('[data-test="monitor-clock-disabled"]').exists()).toBe(true)
  })

  it('HTTP 失败立即恢复可点，且不伪造冷却（冷却秒数仍为 0）', async () => {
    setRole('admin')
    vi.mocked(sysmonApi.getSnapshot).mockResolvedValue(makeSysmonSnapshot({ clock: SYSMON_CLOCK_LIVE }))
    vi.mocked(sysmonApi.getConfig).mockResolvedValue(
      makeSysmonConfig({ clock: { manual_min_interval_sec: 10 } }),
    )
    vi.mocked(sysmonApi.probeClock).mockRejectedValue(new Error('HTTP 503'))
    const wrapper = await mountView()

    await wrapper.find('[data-test="monitor-clock-probe"]').trigger('click')
    await flushPromises()

    expect(useSysmonStore().clockProbeCooldownSec).toBe(0)
    expect(wrapper.find('[data-test="monitor-clock-probe"]').attributes('disabled')).toBeUndefined()
    expect(wrapper.find('[data-test="monitor-clock-probe"]').text()).toContain('立即查询')
  })

  it('REST 已下发但探测未完成：文案为「查询中…」（冷却文案之外的另一个置灰分支）', async () => {
    setRole('admin')
    vi.mocked(sysmonApi.getSnapshot).mockResolvedValue(makeSysmonSnapshot({ clock: SYSMON_CLOCK_LIVE }))
    // 配置 0 = 不限流：只剩「等快照」一条约束，pending 不被冷却文案盖住
    vi.mocked(sysmonApi.getConfig).mockResolvedValue(
      makeSysmonConfig({ clock: { manual_min_interval_sec: 0 } }),
    )
    // REST 永不 resolve：pending 保持在途，模拟「事件通道已写、探测还在进行」
    vi.mocked(sysmonApi.probeClock).mockImplementation(() => new Promise(() => {}))
    const wrapper = await mountView()

    await wrapper.find('[data-test="monitor-clock-probe"]').trigger('click')
    await flushPromises()

    expect(useSysmonStore().clockProbePending).toBe(true)
    expect(wrapper.find('[data-test="monitor-clock-probe"]').attributes('disabled')).toBeDefined()
    expect(wrapper.find('[data-test="monitor-clock-probe"]').text()).toContain('查询中…')
  })

  it('手动限流 0：快照前进即恢复可点，不进入倒计时', async () => {
    setRole('admin')
    vi.mocked(sysmonApi.getSnapshot).mockResolvedValue(makeSysmonSnapshot({ clock: SYSMON_CLOCK_LIVE }))
    vi.mocked(sysmonApi.getConfig).mockResolvedValue(
      makeSysmonConfig({ clock: { manual_min_interval_sec: 0 } }),
    )
    vi.mocked(sysmonApi.probeClock).mockResolvedValue({ ok: true })
    const wrapper = await mountView()

    await wrapper.find('[data-test="monitor-clock-probe"]').trigger('click')
    await flushPromises()
    expect(useSysmonStore().clockProbePending).toBe(true)

    useSysmonStore().applySnapshot(makeSysmonSnapshot({
      clock: { ...SYSMON_CLOCK_LIVE, last_probe_unix_ms: SYSMON_CLOCK_LIVE.last_probe_unix_ms + 5_000 },
    }))
    await flushPromises()
    expect(useSysmonStore().clockProbeCooldownSec).toBe(0)
    expect(wrapper.find('[data-test="monitor-clock-probe"]').attributes('disabled')).toBeUndefined()
  })
})

describe('时钟块 · 只属于本页（不越界到顶栏 / 无历史曲线）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    sysmonPending.__resetForTests()
    vi.clearAllMocks()
  })

  it('配置关闭态下本视图不出现 NTP 徽章文案（顶栏时钟偏差图标徽章由 Topbar 自己渲染）', async () => {
    vi.mocked(sysmonApi.getSnapshot).mockResolvedValue(makeSysmonSnapshot({ clock: null }))
    const wrapper = await mountView()
    expect(wrapper.find('[data-test="monitor-clock"]').text()).not.toContain('NTP')
  })

  it('时钟维度不在 history v1 里：块内没有曲线 / sparkline（不编造历史）', async () => {
    vi.mocked(sysmonApi.getSnapshot).mockResolvedValue(makeSysmonSnapshot({ clock: SYSMON_CLOCK_LIVE }))
    const wrapper = await mountView()
    expect(wrapper.find('[data-test="monitor-clock"] .sysmon-sparkline').exists()).toBe(false)
    expect(wrapper.find('[data-test="monitor-clock"] .monitor-view__chart').exists()).toBe(false)
  })

})

describe('时钟块 · 原生表格列宽（#1180，共享列宽引擎）', () => {
  const STORAGE_KEY = 'dztrader:table-column-state:v1:1'
  const PAGE_ID = 'monitor:clock-servers'
  // 手算依据（estimateTextWidth 回落：ASCII 8px / 非 ASCII 13px；kind 基线 code 110 / text 150 /
  // real 112 / integer 96；+20 水平内边距；夹 64–640）。SYSMON_CLOCK_LIVE 三台（store 按 host 升序：
  // cn.pool.ntp.org 失败、ntp.aliyun.com / ntp.tencent.com 成功）：
  // host(code 110 / minWidth 170)：表头「服务器」3×13=39；值 'cn.pool.ntp.org' 15×8=120
  //   （'ntp.tencent.com' 同为 120）；采用台测宽 = 'ntp.aliyun.com' 14×8=112 + 采用 2×13=26
  //   + 3 个全角空格 3×13=39（覆盖 chip padding/border + flex gap）= 177；
  //   max(39,177,170)+20 = 197（title 判定同源，命中时返回 'host 采用' 真实文本）
  // status(text 150)：表头「状态」2×13=26；状态文案「正常」=26、「超时未响应」=5×13=65
  //   → max(26,65,150)+20 = 170
  // offset(real 112)：表头「偏差」26；值 '+12.5 ms' 8×8=64（失败台「不可用」=39）
  //   → max(26,64,112)+20 = 132
  // bound(real 112)：表头「误差界」3×13=39；值 '18.3 ms' 7×8=56 → max(39,56,112)+20 = 132
  // rtt(real 112)：表头 'RTT' 3×8=24；值 '24.1 ms' 7×8=56 → max(24,56,112)+20 = 132
  // stratum(integer 96)：表头 'Stratum' 7×8=56；值 '2'/'3'=8、「不可用」=39
  //   → max(56,39,96)+20 = 116
  const COLUMNS: Array<[string, string, number]> = [
    ['host', '服务器', 197],
    ['status', '状态', 170],
    ['offset', '偏差', 132],
    ['bound', '误差界', 132],
    ['rtt', 'RTT', 132],
    ['stratum', 'Stratum', 116],
  ]

  beforeEach(() => {
    setActivePinia(createPinia())
    sysmonPending.__resetForTests()
    vi.clearAllMocks()
    localStorage.clear()
  })

  afterEach(() => {
    localStorage.clear()
  })

  function pageWidths(): Record<string, number> {
    const raw = localStorage.getItem(STORAGE_KEY)
    if (raw === null) return {}
    const parsed = JSON.parse(raw) as Record<string, { widths?: Record<string, number> }>
    return parsed[PAGE_ID]?.widths ?? {}
  }

  function headerWidths(w: VueWrapper): string[] {
    return w.findAll('[data-test="monitor-clock"] thead th')
      .map(th => (th.element as HTMLElement).style.width)
  }

  function row(w: VueWrapper, host: string) {
    return w.find(`[data-test="monitor-clock-server"][data-host="${host}"]`)
  }

  it('默认自适应宽度 + 手柄语义与同源宽度（11px 字体 / 20px 水平内边距手算字面量）', async () => {
    setRole('admin')
    vi.mocked(sysmonApi.getSnapshot).mockResolvedValue(makeSysmonSnapshot({ clock: SYSMON_CLOCK_LIVE }))
    const w = await mountView()

    expect(headerWidths(w)).toEqual(COLUMNS.map(([, , width]) => `${width}px`))
    const rows = w.findAll('[data-test="monitor-clock-server"]')
    expect(rows).toHaveLength(3)
    expect(rows.map(r => r.attributes('data-host')))
      .toEqual(['cn.pool.ntp.org', 'ntp.aliyun.com', 'ntp.tencent.com'])
    // 行头 th 与 5 个 td 的 width 与表头同源（含失败台）
    for (const r of rows) {
      expect(r.findAll('th, td').map(cell => (cell.element as HTMLElement).style.width))
        .toEqual(COLUMNS.map(([, , width]) => `${width}px`))
    }

    // 宽度依据的单元格实际文案：失败台状态 = clockFailureText('timeout')、四项测量 = 「不可用」
    const failed = row(w, 'cn.pool.ntp.org')
    expect(failed.find('[data-test="monitor-clock-server-status"]').text()).toBe('超时未响应')
    expect(failed.find('[data-test="monitor-clock-server-offset"]').text()).toBe('不可用')
    expect(failed.find('[data-test="monitor-clock-server-bound"]').text()).toBe('不可用')
    expect(failed.find('[data-test="monitor-clock-server-rtt"]').text()).toBe('不可用')
    expect(failed.find('[data-test="monitor-clock-server-stratum"]').text()).toBe('不可用')
    const aliyun = row(w, 'ntp.aliyun.com')
    expect(aliyun.find('[data-test="monitor-clock-server-status"]').text()).toBe('正常')
    expect(aliyun.find('[data-test="monitor-clock-server-offset"]').text()).toBe('+12.5 ms')
    expect(aliyun.find('[data-test="monitor-clock-server-bound"]').text()).toBe('18.3 ms')
    expect(aliyun.find('[data-test="monitor-clock-server-rtt"]').text()).toBe('24.1 ms')
    expect(aliyun.find('[data-test="monitor-clock-server-stratum"]').text()).toBe('2')

    // 6 列全部可调（无固定列）：手柄语义 + aria-valuenow 与列宽同源
    for (const [key, label, width] of COLUMNS) {
      const handle = w.find(`[data-test="monitor-clock-resize-${key}"]`)
      expect(handle.exists(), `缺少手柄 ${key}`).toBe(true)
      expect(handle.attributes('role')).toBe('separator')
      expect(handle.attributes('aria-label')).toBe(`调整 ${label} 列宽`)
      expect(handle.attributes('aria-valuenow')).toBe(String(width))
      expect(handle.attributes('aria-valuemin')).toBe('64')
      expect(handle.attributes('aria-valuemax')).toBe('1200')
    }
    w.unmount()
  })

  it('超 640 封顶 + title 全文；未截断格无 title；TableTextCell 内层 max-width = 620px；「采用」chip 仍在', async () => {
    setRole('admin')
    const longHost = 'x'.repeat(90)
    const clock = {
      ...SYSMON_CLOCK_LIVE,
      servers: [
        { host: longHost, ok: true, offset_ms: 1.5, bound_ms: 2.5, rtt_ms: 3.5, stratum: 2, error: null },
        { host: 'ntp.aliyun.com', ok: true, offset_ms: 12.5, bound_ms: 18.3, rtt_ms: 24.1, stratum: 2, error: null },
      ],
    }
    vi.mocked(sysmonApi.getSnapshot).mockResolvedValue(makeSysmonSnapshot({ clock }))
    const w = await mountView()

    // host(code 110)：90 个 x 按 ASCII 8px = 720 > 可容纳 620 → 720+20=740 封顶 640
    expect(headerWidths(w)[0]).toBe('640px')
    const longRow = row(w, longHost)
    const hostTh = longRow.find('th.monitor-view__clock-host')
    expect((hostTh.element as HTMLElement).style.width).toBe('640px')
    // 行头 th 自身挂 title 全文（tr 本就有整行 title，不能把 tr 的 title 当作行头 title）
    expect(hostTh.attributes('title')).toBe(longHost)
    expect((hostTh.find('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('620px')

    // 未截断格不挂 title（分别看行头 th / td 自身属性）
    const shortRow = row(w, 'ntp.aliyun.com')
    expect(shortRow.attributes('title')).toContain('ntp.aliyun.com')
    expect(shortRow.find('th.monitor-view__clock-host').attributes('title')).toBeUndefined()
    expect(shortRow.find('[data-test="monitor-clock-server-status"]').attributes('title')).toBeUndefined()
    expect(shortRow.find('[data-test="monitor-clock-server-offset"]').attributes('title')).toBeUndefined()

    // 「采用」chip 仍在行头，且保持在 TableTextCell 之外（不被主机名省略号吞掉）
    const adopted = w.findAll('[data-test="monitor-clock-adopted"]')
    expect(adopted).toHaveLength(1)
    expect(adopted[0].text()).toBe('采用')
    expect(adopted[0].element.closest('[data-test="monitor-clock-server"]')?.getAttribute('data-host'))
      .toBe('ntp.aliyun.com')
    expect(adopted[0].element.closest('.ds-table__cell-text')).toBeNull()
    w.unmount()
  })

  it('键盘 ArrowRight / ArrowLeft 覆盖 ±16px、夹 64–1200 并落盘到 monitor:clock-servers 页条；重挂载仍生效', async () => {
    setRole('admin')
    vi.mocked(sysmonApi.getSnapshot).mockResolvedValue(makeSysmonSnapshot({ clock: SYSMON_CLOCK_LIVE }))
    const w = await mountView()
    const handle = () => w.find('[data-test="monitor-clock-resize-host"]')
    expect(pageWidths()).toEqual({})

    await handle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w)[0]).toBe('213px')
    expect((row(w, 'ntp.aliyun.com').find('th.monitor-view__clock-host').element as HTMLElement).style.width)
      .toBe('213px')
    expect(handle().attributes('aria-valuenow')).toBe('213')
    expect(pageWidths()).toEqual({ host: 213 })
    const stored = JSON.parse(localStorage.getItem(STORAGE_KEY) ?? '{}') as Record<string, unknown>
    expect(stored[PAGE_ID]).toMatchObject({
      version: 1,
      order: COLUMNS.map(([key]) => key),
    })

    await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(w)[0]).toBe('197px')
    for (let i = 0; i < 10; i += 1) await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(w)[0]).toBe('64px')
    for (let i = 0; i < 80; i += 1) await handle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w)[0]).toBe('1200px')

    await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(pageWidths()).toEqual({ host: 1184 })
    w.unmount()
    vi.mocked(sysmonApi.getSnapshot).mockResolvedValue(makeSysmonSnapshot({ clock: SYSMON_CLOCK_LIVE }))
    const w2 = await mountView()
    expect(headerWidths(w2)[0]).toBe('1184px')
    expect((row(w2, 'ntp.aliyun.com').find('th.monitor-view__clock-host').element as HTMLElement).style.width)
      .toBe('1184px')
    expect(w2.find('[data-test="monitor-clock-resize-host"]').attributes('aria-valuenow')).toBe('1184')
    w2.unmount()
  })

  it('双击手柄清除该列覆盖：回到自适应、页条 widths 清空该 key', async () => {
    setRole('admin')
    vi.mocked(sysmonApi.getSnapshot).mockResolvedValue(makeSysmonSnapshot({ clock: SYSMON_CLOCK_LIVE }))
    const w = await mountView()
    await w.find('[data-test="monitor-clock-resize-host"]').trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w)[0]).toBe('213px')
    expect(pageWidths()).toEqual({ host: 213 })

    await w.find('[data-test="monitor-clock-resize-host"]').trigger('dblclick')
    expect(headerWidths(w)[0]).toBe('197px')
    expect(pageWidths()).toEqual({})
    expect(w.find('[data-test="monitor-clock-resize-host"]').attributes('aria-valuenow')).toBe('197')
    w.unmount()
  })

  it('覆盖优先于自适应且不随新数据变化；双击重置后按新数据重算', async () => {
    setRole('admin')
    vi.mocked(sysmonApi.getSnapshot).mockResolvedValue(makeSysmonSnapshot({ clock: SYSMON_CLOCK_LIVE }))
    const w = await mountView()
    await w.find('[data-test="monitor-clock-resize-status"]').trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w)[1]).toBe('186px')
    expect(pageWidths()).toEqual({ status: 186 })

    // 新快照给 30 个 x 的失败原因（status 自适应应变为 30×8+20=260）；已有覆盖仍优先
    useSysmonStore().applySnapshot(makeSysmonSnapshot({
      clock: {
        ...SYSMON_CLOCK_LIVE,
        servers: [
          { host: 'bad.example', ok: false, offset_ms: null, bound_ms: null, rtt_ms: null, stratum: null, error: 'x'.repeat(30) },
          { host: 'ntp.aliyun.com', ok: true, offset_ms: 12.5, bound_ms: 18.3, rtt_ms: 24.1, stratum: 2, error: null },
        ],
      },
    }))
    await flushPromises()
    expect(headerWidths(w)[1]).toBe('186px')
    expect((row(w, 'bad.example').find('[data-test="monitor-clock-server-status"]').element as HTMLElement).style.width)
      .toBe('186px')

    await w.find('[data-test="monitor-clock-resize-status"]').trigger('dblclick')
    expect(headerWidths(w)[1]).toBe('260px')
    w.unmount()
  })

  it('回归：横向滚动容器包裹表格；窄屏隐藏类仍在；失败台 data-ok / data-host / 状态文案不丢', async () => {
    setRole('admin')
    vi.mocked(sysmonApi.getSnapshot).mockResolvedValue(makeSysmonSnapshot({ clock: SYSMON_CLOCK_LIVE }))
    const w = await mountView()

    const scroll = w.find('[data-test="monitor-clock"] .monitor-view__clock-scroll')
    expect(scroll.exists()).toBe(true)
    expect(scroll.find('table.monitor-view__clock-table').exists()).toBe(true)
    expect(w.find('[data-test="monitor-clock"] .monitor-view__clock-scroll > table.monitor-view__clock-table').exists())
      .toBe(true)

    const headers = w.findAll('[data-test="monitor-clock"] thead th')
    expect(headers).toHaveLength(6)
    // 窄屏按 class 收起次要列：<1280 收 rtt / stratum，<768 再收 bound
    expect(headers[2]!.classes()).toContain('monitor-view__clock-num')
    expect(headers[3]!.classes()).toContain('monitor-view__clock-col-bound')
    expect(headers[4]!.classes()).toContain('monitor-view__clock-col-rtt')
    expect(headers[5]!.classes()).toContain('monitor-view__clock-col-stratum')
    expect(row(w, 'ntp.aliyun.com').find('[data-test="monitor-clock-server-rtt"]').classes())
      .toContain('monitor-view__clock-col-rtt')

    const failed = row(w, 'cn.pool.ntp.org')
    expect(failed.attributes('data-ok')).toBe('false')
    expect(failed.attributes('data-host')).toBe('cn.pool.ntp.org')
    expect(failed.attributes('data-level')).toBe('warn')
    expect(failed.find('[data-test="monitor-clock-server-status"]').text()).toBe('超时未响应')
    expect(row(w, 'ntp.aliyun.com').attributes('data-ok')).toBe('true')
    expect(w.findAll('[data-test="monitor-clock-adopted"]')).toHaveLength(1)
    w.unmount()
  })

  it('无服务器行时不渲染表格与滚动容器（v-if 语义不变）', async () => {
    setRole('admin')
    vi.mocked(sysmonApi.getSnapshot).mockResolvedValue(
      makeSysmonSnapshot({ clock: { ...SYSMON_CLOCK_LIVE, servers: [] } }),
    )
    const w = await mountView()
    expect(w.find('[data-test="monitor-clock"]').exists()).toBe(true)
    expect(w.find('[data-test="monitor-clock"] .monitor-view__clock-scroll').exists()).toBe(false)
    expect(w.find('[data-test="monitor-clock"] .monitor-view__clock-table').exists()).toBe(false)
    expect(w.find('[data-test="monitor-clock"] [data-test="monitor-clock-server"]').exists()).toBe(false)
    w.unmount()
  })
})
