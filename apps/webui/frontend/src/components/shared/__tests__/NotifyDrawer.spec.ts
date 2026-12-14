// 消息中心「查看全部」抽屉 + 顶栏未读徽标（ADR 0060 决策 6）
// 覆盖：全量列表、按级别筛选、×N 折叠计数、全部已读、空态、打开即已读。
import { describe, it, expect, beforeEach, vi } from 'vitest'
import { mount } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { nextTick } from 'vue'
import NotifyDrawer from '../NotifyDrawer.vue'
import { useNotifyStore } from '@/stores/notify'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { tdApi } from '@/api/td'

vi.mock('@/api/td', () => ({
  tdApi: { listAccounts: vi.fn() },
}))

vi.mock('@/stores/toast', () => ({
  useToastStore: () => ({
    error: vi.fn(), warning: vi.fn(), info: vi.fn(), persistent: vi.fn(),
    success: vi.fn(), show: vi.fn(), dismiss: vi.fn(), clear: vi.fn(),
  }),
}))

const stubs = {
  Modal: {
    props: ['open', 'title'],
    template: '<div v-if="open" class="modal-stub"><slot /></div>',
  },
  Icon: { props: ['name', 'size'], template: '<span class="icon" />' },
}

function mountDrawer(open = true) {
  return mount(NotifyDrawer, {
    props: { open },
    global: { stubs },
  })
}

describe('NotifyDrawer 消息中心抽屉', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
  })

  it('关闭时不渲染内容', () => {
    const w = mountDrawer(false)
    expect(w.find('.notify-drawer').exists()).toBe(false)
  })

  it('显示全部消息，新的在前', () => {
    const store = useNotifyStore()
    store.push('第一条', 'dztd_ctp', 'info')
    store.push('第二条', 'dztd_ctp', 'warning')
    const w = mountDrawer()
    const rows = w.findAll('.notify-drawer__row')
    expect(rows).toHaveLength(2)
    // 倒序：新的（第二条）在前
    expect(rows[0].text()).toContain('第二条')
    expect(rows[1].text()).toContain('第一条')
  })

  it('按级别筛选只显示该级别', async () => {
    const store = useNotifyStore()
    store.push('信息消息', 'dztd_ctp', 'info')
    store.push('错误消息', 'dztd_ctp', 'error')
    store.push('警告消息', 'dztd_ctp', 'warning')
    const w = mountDrawer()
    expect(w.findAll('.notify-drawer__row')).toHaveLength(3)

    // 点「错误」筛选按钮
    const errorBtn = w.findAll('.notify-drawer__filters button').find(b => b.text().includes('错误'))
    expect(errorBtn).toBeTruthy()
    await errorBtn!.trigger('click')
    await nextTick()
    const rows = w.findAll('.notify-drawer__row')
    expect(rows).toHaveLength(1)
    expect(rows[0].text()).toContain('错误消息')
  })

  it('显示的计数包含各级别条数', () => {
    const store = useNotifyStore()
    store.push('e1', 'a', 'error')
    store.push('e2', 'a', 'error')
    store.push('w1', 'a', 'warning')
    const w = mountDrawer()
    const text = w.find('.notify-drawer__filters').text()
    expect(text).toContain('全部 (3)')
    expect(text).toContain('错误 (2)')
    expect(text).toContain('警告 (1)')
  })

  it('count > 1 时显示 ×N 折叠计数', () => {
    const store = useNotifyStore()
    store.push('平今仓位不足', 'dztd_ctp', 'warning', false, 100, 5)
    const w = mountDrawer()
    expect(w.find('.notify-drawer__row').text()).toContain('×5')
  })

  it('count = 1 时不显示 ×N', () => {
    const store = useNotifyStore()
    store.push('单次事件', 'dztd_ctp', 'warning', false, 100, 1)
    const w = mountDrawer()
    expect(w.find('.notify-drawer__row').text()).not.toContain('×')
  })

  it('空态显示「暂无消息」', () => {
    const w = mountDrawer()
    expect(w.find('[data-test="notify-drawer-empty"]').exists()).toBe(true)
    expect(w.findAll('.notify-drawer__row')).toHaveLength(0)
  })

  it('打开即把消息标为已读', async () => {
    const store = useNotifyStore()
    store.push('未读消息', 'dztd_ctp', 'error')
    expect(store.unreadCount).toBe(1)
    mountDrawer(true)
    await nextTick()
    expect(store.unreadCount).toBe(0)
  })

  it('「全部已读」按钮清未读', async () => {
    const store = useNotifyStore()
    store.push('未读消息', 'dztd_ctp', 'error')
    const w = mountDrawer(true)
    store.push('新来的', 'dztd_ctp', 'error')
    expect(store.unreadCount).toBeGreaterThan(0)
    await w.get('[data-test="notify-drawer-mark-read"]').trigger('click')
    expect(store.unreadCount).toBe(0)
  })

  // ---- #845：元信息行补账户身份（与仪表盘消息面板共用同一个元信息段纯函数）----
  // 抽屉的时间口径是绝对时间 `MM-DD HH:MM:SS`（本地时区），故断言只钉形态与段落顺序。

  it('元信息行按「绝对时间 · 账户 · 来源」渲染，账户用展示名（#845）', async () => {
    vi.mocked(tdApi.listAccounts).mockResolvedValue({
      available: true,
      accounts: [
        { account_id: '00001', account_name: '我的主账户', gateway: 'dztd_ctp', enabled: true },
      ],
    })
    await useTdAccountsStore().init()
    const store = useNotifyStore()
    store.push('账户 我的主账户 查询到 29121 个合约', 'dztd_ctp', 'error', false, 1000, 1, '00001')
    const w = mountDrawer()
    const meta = w.find('.notify-drawer__meta').text()
    expect(meta).toMatch(/^\d{2}-\d{2} \d{2}:\d{2}:\d{2} · 我的主账户 · dztd_ctp$/)
    // 有展示名时不再重复渲染账户 ID
    expect(meta).not.toContain('00001')
  })

  it('账户标识缺失（进程级通知）→ 账户段整段不渲染，也不回落成来源名（#845）', () => {
    const store = useNotifyStore()
    store.push('行情网关重连失败', 'dzmd_ctp', 'warning')
    const w = mountDrawer()
    // 只有两段：回落成来源名会渲染出 `dzmd_ctp · dzmd_ctp`
    expect(w.find('.notify-drawer__meta').text()).toMatch(/^\d{2}-\d{2} \d{2}:\d{2}:\d{2} · dzmd_ctp$/)
  })

  it('账户展示名与 ID 相同 → 只显示一次（#845）', async () => {
    vi.mocked(tdApi.listAccounts).mockResolvedValue({
      available: true,
      accounts: [
        { account_id: '00002', account_name: '00002', gateway: 'dztd_ctp', enabled: true },
      ],
    })
    await useTdAccountsStore().init()
    const store = useNotifyStore()
    store.push('账户 00002 已登出', 'dztd_ctp', 'error', false, 1000, 1, '00002')
    const w = mountDrawer()
    const meta = w.find('.notify-drawer__meta').text()
    expect(meta).toMatch(/^\d{2}-\d{2} \d{2}:\d{2}:\d{2} · 00002 · dztd_ctp$/)
    // 恰好出现一次：拼成「00002（00002）」会变两次
    expect(meta.split('00002')).toHaveLength(2)
  })

  it('注册表镜像未加载 → 账户段回落显示账户 ID（可接受降级，#845）', () => {
    const store = useNotifyStore()
    store.push('账户 00009 已登出', 'dztd_ctp', 'error', false, 1000, 1, '00009')
    const w = mountDrawer()
    expect(w.find('.notify-drawer__meta').text()).toMatch(/ · 00009 · dztd_ctp$/)
  })
})
