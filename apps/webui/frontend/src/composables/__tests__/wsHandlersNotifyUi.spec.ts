import { describe, it, expect, vi, beforeEach } from 'vitest'
import { createPinia, setActivePinia } from 'pinia'
import { mount } from '@vue/test-utils'
import type { WsDataByType, WsServerMessageType } from '@/types/ws'
import NotifyDrawer from '@/components/shared/NotifyDrawer.vue'
import { useNotifyStore } from '@/stores/notify'

// #823 AC「完成后收到消息中心汇总通知」（契约 notify-ui + 契约 rest §2.12.4）。
//
// 后端的发送侧已由 #821 覆盖（apps/webui/tests/data_import_controller_test.cpp 的
// CommitSuccessPushesSummaryNotification 断言 payload 字段）。本套补的是**前端这一半**：
// 把后端真实形状的 notify_ui 增量喂进 WS 处理器，断言它进入消息中心（store + 抽屉渲染），
// 且 popup=false 不产生任何 toast（ADR 0080 决策 1/2）。这样「通知在消息中心可见」是
// 端到端可验证的，不靠人眼。
const registered = new Map<string, (payload: never, instanceId?: string) => void>()

vi.mock('@/composables/wsClient', () => ({
  registerHandler: (type: string, handler: (payload: never, instanceId?: string) => void) => {
    registered.set(type, handler)
  },
  useWebSocket: () => ({ connectionState: { value: 'connected' } }),
}))

// toast 是 popup=true 的唯一出口：这里必须断言「一次都没被调用」（汇总通知只进消息中心）
const toastMocks = vi.hoisted(() => ({
  error: vi.fn(),
  warning: vi.fn(),
  info: vi.fn(),
  persistent: vi.fn(),
  success: vi.fn(),
  show: vi.fn(),
  dismiss: vi.fn(),
  clear: vi.fn(),
  items: [] as unknown[],
}))
vi.mock('@/stores/toast', () => ({ useToastStore: () => toastMocks }))

vi.mock('@/api/td', () => ({ tdApi: { getOrders: vi.fn() } }))

// 模块级副作用：import 即注册（与 main.ts 的真实加载路径一致）
await import('@/composables/wsHandlers')

/** 后端 `commit_notification`（apps/webui/data_import_service.cpp）产出的真实形状 */
const COMMIT_NOTIFICATION: WsDataByType['notify_ui'] = {
  source: 'dzweb',
  level: 'info',
  message: '第三方导入已提交：批次 7，新增 11 / 可补 12 / 无变化 13 / 拒绝 2，' +
    '拒绝原因：field_invalid(price_tick) 2 行',
  timestamp: 1_765_500_000,
  popup: false,
  count: 1,
}

function dispatch<T extends WsServerMessageType>(type: T, payload: WsDataByType[T]): void {
  const handler = registered.get(type)
  if (!handler) throw new Error(`no handler registered for type ${type}`)
  handler(payload as never)
}

const stubs = {
  Modal: {
    props: ['open', 'title'],
    template: '<div v-if="open" class="modal-stub"><slot /></div>',
  },
  Icon: { props: ['name', 'size'], template: '<span class="icon" />' },
}

describe('notify_ui → 消息中心（#823 导入完成汇总通知）', () => {
  beforeEach(() => {
    // 注册表由模块级 import 一次性填充（与 main.ts 的真实加载路径一致），每个用例只重置 store
    setActivePinia(createPinia())
    toastMocks.error.mockClear()
    toastMocks.warning.mockClear()
    toastMocks.info.mockClear()
    toastMocks.persistent.mockClear()
  })

  it('提交成功通知进入消息中心：四类计数与拒绝原因分类都在正文里', () => {
    dispatch('notify_ui', COMMIT_NOTIFICATION)

    const store = useNotifyStore()
    expect(store.items).toHaveLength(1)
    const item = store.items[0]
    expect(item.source).toBe('dzweb')
    expect(item.level).toBe('info')
    expect(item.popup).toBe(false)
    expect(item.count).toBe(1)
    expect(item.message).toContain('第三方导入已提交')
    expect(item.message).toContain('新增 11')
    expect(item.message).toContain('可补 12')
    expect(item.message).toContain('无变化 13')
    expect(item.message).toContain('拒绝 2')
    expect(item.message).toContain('拒绝原因')
    expect(item.message).toContain('field_invalid(price_tick) 2 行')
    // 未读计数由此进：消息中心是必达面（契约 notify-ui「前端义务」）
    expect(store.unreadCount).toBe(1)
  })

  it('popup=false：只进消息中心，不弹任何 toast（ADR 0080 决策 1/2）', () => {
    dispatch('notify_ui', COMMIT_NOTIFICATION)

    expect(toastMocks.persistent).not.toHaveBeenCalled()
    expect(toastMocks.error).not.toHaveBeenCalled()
    expect(toastMocks.warning).not.toHaveBeenCalled()
    expect(toastMocks.info).not.toHaveBeenCalled()
  })

  it('消息中心抽屉渲染出这条汇总通知（用户可回看本次导入做了什么）', () => {
    dispatch('notify_ui', COMMIT_NOTIFICATION)

    const wrapper = mount(NotifyDrawer, {
      props: { open: true },
      global: { stubs },
    })
    const rows = wrapper.findAll('.notify-drawer__row')
    expect(rows).toHaveLength(1)
    const text = rows[0].text()
    expect(text).toContain('第三方导入已提交')
    expect(text).toContain('新增 11')
    expect(text).toContain('拒绝原因')
    wrapper.unmount()
  })

  it('同一形态的重复提交在冷却内折叠：count>1 时就地更新、不新增第二行', () => {
    dispatch('notify_ui', COMMIT_NOTIFICATION)
    dispatch('notify_ui', { ...COMMIT_NOTIFICATION, count: 2 })

    const store = useNotifyStore()
    expect(store.items).toHaveLength(1)
    expect(store.items[0].count).toBe(2)
  })

  // ---- #1312：折叠最近明细 recent 透传（契约 notify-ui / ADR 0098 决策 6–7）----

  it('notify_ui 带 recent：store 条目 recent 就绪（秒→毫秒换算）', () => {
    dispatch('notify_ui', {
      source: 'dzweb',
      level: 'info',
      message: '导入通知首条',
      timestamp: 1_765_500_000,
      popup: false,
      count: 1,
      recent: [{ timestamp: 1_765_500_000, message: '导入通知明细首条' }],
    })

    const store = useNotifyStore()
    expect(store.items).toHaveLength(1)
    expect(store.items[0].recent).toEqual([
      { timestamp: 1_765_500_000 * 1000, message: '导入通知明细首条' },
    ])
  })

  it('count=2 且带 recent 的折叠广播：就地更新、抽屉显示最新文案、不再次弹 toast', () => {
    dispatch('notify_ui', {
      source: 'dzweb',
      level: 'error',
      message: '第三方导入失败',
      timestamp: 1_765_500_000,
      popup: true,
      count: 1,
    })
    expect(toastMocks.persistent).toHaveBeenCalledTimes(1)
    toastMocks.persistent.mockClear()

    dispatch('notify_ui', {
      source: 'dzweb',
      level: 'error',
      message: '第三方导入失败',
      timestamp: 1_765_500_100,
      popup: true,
      count: 2,
      recent: [
        { timestamp: 1_765_500_000, message: '首次导入失败' },
        { timestamp: 1_765_500_100, message: '再次导入失败' },
      ],
    })

    const store = useNotifyStore()
    expect(store.items).toHaveLength(1)
    expect(store.items[0].count).toBe(2)
    expect(store.items[0].timestamp).toBe(1_765_500_100 * 1000)
    expect(store.items[0].recent).toEqual([
      { timestamp: 1_765_500_000 * 1000, message: '首次导入失败' },
      { timestamp: 1_765_500_100 * 1000, message: '再次导入失败' },
    ])
    expect(toastMocks.persistent).not.toHaveBeenCalled()

    const wrapper = mount(NotifyDrawer, {
      props: { open: true },
      global: { stubs },
    })
    const row = wrapper.find('.notify-drawer__row')
    expect(row.text()).toContain('再次导入失败')
    expect(row.text()).toContain('×2')
    expect(row.text()).not.toContain('首次导入失败')
    wrapper.unmount()
  })
})
