// App.vue 的通知呈现（ADR 0060 决策 3 / ADR 0080 决策 1/2）
// 覆盖：popup=true 走**常驻 toast**（不自动消失）且**不再渲染**全屏遮罩弹窗；
// popup=false 只进消息中心（items），**不出任何 toast**（含不排自动消失定时器）。
// 原先的 alertdialog + 焦点陷阱 + 滚动锁实现随遮罩弹窗一并删除——它阻挡行情/持仓，
// 与盯盘场景冲突；焦点口径改由 ToastContainer 的普通可关闭卡片承担。
import { describe, it, expect, beforeEach, afterEach, vi } from 'vitest'
import { readFileSync } from 'node:fs'
import { join } from 'node:path'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { useNotifyStore } from '@/stores/notify'
import { useToastStore } from '@/stores/toast'
import { useMarketSourcesStore } from '@/stores/marketSources'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { useSysmonStore } from '@/stores/sysmon'
import App from '../App.vue'

vi.mock('vue-router', () => ({
  useRoute: () => ({ meta: { public: true } }),
}))

vi.mock('@/composables/wsClient', () => ({
  useWebSocket: () => ({
    connectionState: { value: 'disconnected' },
    lastError: { value: null },
    connect: vi.fn(),
    disconnect: vi.fn(),
  }),
}))

vi.mock('@/api/notifications', () => ({
  notificationsApi: { list: vi.fn().mockResolvedValue([]) },
}))

const stubs = {
  AppShell: { template: '<div class="shell-stub"><slot /></div>' },
  ToastContainer: { template: '<div class="toast-stub" />' },
  // #552：浮窗宿主与本 spec 的通知语义无关；且它内部用 useBreakpoint（需 matchMedia 桩），
  // 与本文件既有的「壳层/容器一律 stub」口径一致。
  FloatingWindowHost: { template: '<div class="floating-host-stub" />' },
  // #1010：策略控制台独立宿主同理（内部同样使用 FloatingWindow / matchMedia / Teleport）。
  StrategyConsoleHost: { template: '<div class="strategy-console-host-stub" />' },
  ChangePasswordModal: { props: ['open', 'forced'], template: '<div class="chpwd-stub" />' },
  Icon: { props: ['name', 'size'], template: '<span class="icon" />' },
  RouterView: { template: '<div class="route-stub" />' },
}

let wrapper: VueWrapper | null = null

afterEach(() => {
  wrapper?.unmount()
  wrapper = null
  document.body.style.overflow = ''
})

describe('App 通知呈现（ADR 0060）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
  })

  it('popup=true 不再渲染全屏遮罩弹窗', async () => {
    const notify = useNotifyStore()
    wrapper = mount(App, { global: { stubs }, attachTo: document.body })
    notify.push('磁盘空间不足', 'dzsysmon', 'error', true)
    await flushPromises()
    // 遮罩弹窗已删除：既无 overlay、也无 alertdialog 角色
    expect(wrapper.find('.popup-overlay').exists()).toBe(false)
    expect(wrapper.find('[role="alertdialog"]').exists()).toBe(false)
  })

  it('popup=true 产生**常驻** toast（duration=0，不自动消失）', async () => {
    const notify = useNotifyStore()
    const toast = useToastStore()
    wrapper = mount(App, { global: { stubs }, attachTo: document.body })
    notify.push('交易登录失败', 'dztd_ctp', 'error', true)
    await flushPromises()
    expect(toast.items).toHaveLength(1)
    expect(toast.items[0].message).toBe('交易登录失败')
    expect(toast.items[0].duration).toBe(0) // 常驻：不排定时器
    expect(toast.items[0].timer).toBeNull()
  })

  // ADR 0080 决策 2：popup 是 toast 的唯一判据——false 连自动消失的分级 toast 都不出。
  // 分级时长（error 10s 等）仍在 toast store 里供其它业务 toast 使用，由 toast.spec 覆盖，
  // 本 app 层不再断言时长。
  it('popup=false 只进消息中心、不出 toast', async () => {
    const notify = useNotifyStore()
    const toast = useToastStore()
    wrapper = mount(App, { global: { stubs }, attachTo: document.body })
    notify.push('下单被拒', 'dztd_ctp', 'error', false)
    notify.push('磁盘空间不足', 'dzsysmon', 'warning', false)
    notify.push('登录成功', 'dztd_ctp', 'info', false)
    await flushPromises()
    expect(toast.items).toHaveLength(0)
    expect(toast.queue).toHaveLength(0)
    expect(notify.items).toHaveLength(3)
    expect(notify.unreadCount).toBe(3)
  })

  // #539 M2：原断言只查 `.popup-overlay` 不存在，而这个元素在 ADR 0060 决策 3 里已被**整段删除**
  // —— 全仓零生产引用，断言恒真。本用例真正要钉的是「双通道互斥」：`notify_ui` 只走 toast，
  // 绝不写任何 store 的 `error.value`（否则同一次失败会既有 HTTP 错误行又有通知 toast）。
  it('notify_ui 不写任何 store 的 error.value（双通道互斥）', async () => {
    const notify = useNotifyStore()
    const marketSources = useMarketSourcesStore()
    const tdAccounts = useTdAccountsStore()
    const sysmon = useSysmonStore()
    expect(marketSources.error).toBeNull()
    expect(tdAccounts.error).toBeNull()
    expect(sysmon.error).toBeNull()

    wrapper = mount(App, { global: { stubs }, attachTo: document.body })
    notify.push('订阅失败', 'dzmd_ctp', 'error', true)
    await flushPromises()

    expect(marketSources.error).toBeNull()
    expect(tdAccounts.error).toBeNull()
    expect(sysmon.error).toBeNull()
    // 互斥的另一半：只产出一条通知，不因「写 store」再触发第二条 toast
    expect(useNotifyStore().items).toHaveLength(1)
  })

  // #1312：折叠广播（count>1、带 recent）就地更新已有行，不新增第二条常驻 toast
  it('popup=true 的折叠广播（count>1、带 recent）不新增第二条常驻 toast', async () => {
    const notify = useNotifyStore()
    const toast = useToastStore()
    wrapper = mount(App, { global: { stubs }, attachTo: document.body })
    notify.push('交易登录失败', 'dztd_ctp', 'error', true, 100, 1)
    await flushPromises()
    expect(toast.items).toHaveLength(1)

    notify.push('交易登录失败', 'dztd_ctp', 'error', true, 130, 2, undefined, [
      { timestamp: 100, message: '交易登录失败' },
      { timestamp: 130, message: '交易登录失败（再次）' },
    ])
    await flushPromises()

    expect(notify.items).toHaveLength(1)
    expect(notify.items[0].count).toBe(2)
    expect(notify.items[0].recent).toEqual([
      { timestamp: 100 * 1000, message: '交易登录失败' },
      { timestamp: 130 * 1000, message: '交易登录失败（再次）' },
    ])
    expect(toast.items).toHaveLength(1)
  })
})

// #552：浮窗宿主必须挂在**壳层之外**，否则路由切换（AppShell 内的 router-view 换页）
// 会连带重建它，浮窗内容丢失。
//
// 为什么只能做源码断言：本 spec 的 route 桩是 `meta.public = true`，App.vue 对 public 路由
// **整块跳过 AppShell**（只渲染 router-view），所以 DOM 里根本没有壳层可供比较「兄弟 vs 后代」。
// 而这条性质的载体就是模板结构本身——宿主写在 `<AppShell>` 标签对之内还是之外。
describe('#552 浮窗宿主挂载位置（壳层之外 → 跨路由常驻）', () => {
  it('源码护栏：FloatingWindowHost 不写在 <AppShell> 的默认 slot 里', () => {
    const source = readFileSync(join(__dirname, '..', 'App.vue'), 'utf8')
    const shellOpen = source.indexOf('<AppShell')
    const shellClose = source.indexOf('</AppShell>')
    const hostAt = source.indexOf('<FloatingWindowHost')
    expect(shellOpen).toBeGreaterThan(-1)
    expect(shellClose).toBeGreaterThan(shellOpen)
    expect(hostAt).toBeGreaterThan(-1)
    // 宿主在 AppShell 标签对之外 —— 挪进 slot 会静默毁掉跨路由常驻
    expect(hostAt > shellClose || hostAt < shellOpen).toBe(true)
  })

  it('宿主已挂载：App 渲染时不抛错（需 matchMedia 桩的组件已被 stub）', async () => {
    wrapper = mount(App, { global: { stubs }, attachTo: document.body })
    await flushPromises()
    expect(wrapper.find('.floating-host-stub').exists()).toBe(true)
  })

  it('源码护栏：StrategyConsoleHost 不写在 <AppShell> 的默认 slot 里', () => {
    const source = readFileSync(join(__dirname, '..', 'App.vue'), 'utf8')
    const shellOpen = source.indexOf('<AppShell')
    const shellClose = source.indexOf('</AppShell>')
    const hostAt = source.indexOf('<StrategyConsoleHost')
    expect(shellOpen).toBeGreaterThan(-1)
    expect(shellClose).toBeGreaterThan(shellOpen)
    expect(hostAt).toBeGreaterThan(-1)
    expect(hostAt > shellClose || hostAt < shellOpen).toBe(true)
  })

  it('控制台宿主已挂载：App 渲染时渲染 stub（需 matchMedia 桩的组件已被 stub）', async () => {
    wrapper = mount(App, { global: { stubs }, attachTo: document.body })
    await flushPromises()
    expect(wrapper.find('.strategy-console-host-stub').exists()).toBe(true)
  })
})
