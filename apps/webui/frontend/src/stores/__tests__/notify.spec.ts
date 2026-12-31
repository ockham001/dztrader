import { describe, it, expect, beforeEach, vi, afterEach } from 'vitest'
import { setActivePinia, createPinia } from 'pinia'
import { useNotifyStore } from '../notify'
import { useMarketSourcesStore } from '../marketSources'
import { runDataRecovery } from '@/composables/dataRecovery'
import type { NotifyUiPayload } from '@/types/mirror'

// mock toast store：断言 push 的 toast 分发调用（error/warning/info/persistent）
const toastMocks = vi.hoisted(() => ({
  error: vi.fn(),
  warning: vi.fn(),
  info: vi.fn(),
  persistent: vi.fn(),
  show: vi.fn(),
  success: vi.fn(),
  dismiss: vi.fn(),
  clear: vi.fn(),
  items: [] as unknown[],
}))
vi.mock('../toast', () => ({
  useToastStore: () => toastMocks,
}))

// mock notifications API：重连通知基线补拉（#1236）
const notifyApiMocks = vi.hoisted(() => ({
  list: vi.fn(),
}))
vi.mock('@/api/notifications', () => ({
  notificationsApi: { list: notifyApiMocks.list },
}))

describe('useNotifyStore', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    toastMocks.error.mockClear()
    toastMocks.warning.mockClear()
    toastMocks.info.mockClear()
    toastMocks.persistent.mockClear()
  })

  afterEach(() => {
    vi.useRealTimers()
    vi.restoreAllMocks()
  })

  it('push 缓存条目（含 source/level/timestamp/count）', () => {
    const store = useNotifyStore()
    store.push('订阅失败', 'dzmd_ctp', 'error')
    expect(store.items).toHaveLength(1)
    expect(store.items[0]).toMatchObject({
      source: 'dzmd_ctp',
      message: '订阅失败',
      level: 'error',
      count: 1,
    })
    expect(typeof store.items[0].timestamp).toBe('number')
  })

  // ADR 0080 决策 2：popup 是 toast 的唯一判据——true 才出常驻 toast，且按 level 传递级别
  it('popup=true 按 level 分发到对应常驻 toast', () => {
    const store = useNotifyStore()
    store.push('错误', undefined, 'error', true)
    expect(toastMocks.persistent).toHaveBeenCalledWith('错误', 'error')

    store.push('警告', undefined, 'warning', true)
    expect(toastMocks.persistent).toHaveBeenCalledWith('警告', 'warning')

    store.push('信息', undefined, 'info', true)
    expect(toastMocks.persistent).toHaveBeenCalledWith('信息', 'info')
    // 常驻路径不再调分级瞬时方法
    expect(toastMocks.error).not.toHaveBeenCalled()
    expect(toastMocks.warning).not.toHaveBeenCalled()
    expect(toastMocks.info).not.toHaveBeenCalled()
  })

  it('level 缺失时默认 error', () => {
    const store = useNotifyStore()
    store.push('未分级消息', undefined, undefined, true)
    expect(toastMocks.persistent).toHaveBeenCalledWith('未分级消息', 'error')
    expect(store.items[0].level).toBe('error')
  })

  it('空消息不弹 toast 不缓存', () => {
    const store = useNotifyStore()
    store.push('', 'dzmd_ctp', 'error')
    expect(store.items).toHaveLength(0)
    expect(toastMocks.error).not.toHaveBeenCalled()
  })

  it('缓存只保留最近 100 条', () => {
    const store = useNotifyStore()
    for (let i = 0; i < 105; i++) {
      store.push(`消息 ${i}`, undefined, 'info')
    }
    expect(store.items).toHaveLength(100)
    expect(store.items[0].message).toBe('消息 5')
    expect(store.items[99].message).toBe('消息 104')
  })

  it('clear 清空缓存', () => {
    const store = useNotifyStore()
    store.push('a')
    store.push('b')
    store.clear()
    expect(store.items).toHaveLength(0)
  })

  // ADR 0060 决策 3：popup=true 走**常驻** toast（不遮挡、不打断、无 popup 队列）
  it('popup=true 走常驻 toast，不自动消失', () => {
    const store = useNotifyStore()
    store.push('交易登录失败', 'dztd_ctp', 'error', true)
    expect(toastMocks.persistent).toHaveBeenCalledWith('交易登录失败', 'error')
    // 不调用普通 error（那会 10s 自动消失）
    expect(toastMocks.error).not.toHaveBeenCalled()
  })

  // ADR 0080 决策 1/2：消息中心是必达面，toast 只由 popup=true 触发。
  // 原「popup=false 走普通分级 toast」即被本语义取代——三个级别都必须是零 toast。
  it('popup=false 只进消息中心，不出任何 toast', () => {
    const store = useNotifyStore()
    store.push('下单被拒', 'dztd_ctp', 'warning', false)
    store.push('磁盘空间不足', 'dzsysmon', 'error', false)
    store.push('登录成功', 'dztd_ctp', 'info', false, undefined, undefined, '00001')

    expect(store.items).toHaveLength(3)
    expect(store.unreadCount).toBe(3)
    expect(toastMocks.error).not.toHaveBeenCalled()
    expect(toastMocks.warning).not.toHaveBeenCalled()
    expect(toastMocks.info).not.toHaveBeenCalled()
    expect(toastMocks.persistent).not.toHaveBeenCalled()
  })

  // ADR 0060 决策 4：去重在 dzweb，前端只做「同指纹就地更新，不新增行」
  it('同指纹消息就地更新 count，不新增行、不重复弹 toast', () => {
    const store = useNotifyStore()
    store.push('平今仓位不足', 'dztd_ctp', 'warning', false, 100, 1)
    expect(store.items).toHaveLength(1)
    toastMocks.warning.mockClear()

    // 后端折叠后的第二轮：同指纹、count=3
    store.push('平今仓位不足', 'dztd_ctp', 'warning', false, 130, 3)
    expect(store.items).toHaveLength(1) // 不新增行
    expect(store.items[0].count).toBe(3) // 计数更新
    expect(store.items[0].timestamp).toBe(130 * 1000) // 最后发生时间更新
    expect(toastMocks.warning).not.toHaveBeenCalled() // 不重复提示
  })

  it('不同指纹各自成行', () => {
    const store = useNotifyStore()
    store.push('错误 A', 'dztd_ctp', 'error')
    store.push('错误 B', 'dztd_ctp', 'error')
    expect(store.items).toHaveLength(2)
  })

  it('同文本不同来源不折叠（指纹含来源）', () => {
    const store = useNotifyStore()
    store.push('连接失败', 'dztd_ctp', 'error')
    store.push('连接失败', 'dzmd_ctp', 'error')
    expect(store.items).toHaveLength(2)
  })

  it('同文本不同级别不折叠（指纹含级别）', () => {
    const store = useNotifyStore()
    store.push('连接异常', 'dztd_ctp', 'warning')
    store.push('连接异常', 'dztd_ctp', 'error')
    expect(store.items).toHaveLength(2)
  })

  // ADR 0080 决策 7：account_id 参与折叠指纹——两个账户的同文案消息各自成行。
  // 这是本票「张冠李戴」的直接前端锁：A 账户的折叠广播不得更新到 B 账户的行上。
  it('不同 account_id 的同文案不折叠，折叠广播各行其道', () => {
    const store = useNotifyStore()
    store.push('交易登录成功', 'dztd_ctp', 'info', false, 100, 1, '00001')
    store.push('交易登录成功', 'dztd_ctp', 'info', false, 101, 1, '00002')
    expect(store.items).toHaveLength(2)

    // 账户 A 的后端折叠广播：只更新 A 行
    store.push('交易登录成功', 'dztd_ctp', 'info', false, 130, 3, '00001')
    expect(store.items).toHaveLength(2)
    expect(store.items[0].account_id).toBe('00001')
    expect(store.items[0].count).toBe(3)
    expect(store.items[1].account_id).toBe('00002')
    expect(store.items[1].count).toBe(1)
  })

  it('同 account_id 的同文案才折叠（就地更新 count）', () => {
    const store = useNotifyStore()
    store.push('持仓查询失败', 'dztd_ctp', 'warning', false, 100, 1, '00001')
    store.push('持仓查询失败', 'dztd_ctp', 'warning', false, 130, 2, '00001')
    expect(store.items).toHaveLength(1)
    expect(store.items[0].count).toBe(2)
  })

  // 未读与已读（纯前端内存）
  it('unreadCount 随新消息增长，markAllRead 后归零', () => {
    const store = useNotifyStore()
    expect(store.unreadCount).toBe(0)
    store.push('消息 1', undefined, 'info')
    store.push('消息 2', undefined, 'info')
    expect(store.unreadCount).toBe(2)
    store.markAllRead()
    expect(store.unreadCount).toBe(0)
  })

  // 审查发现：时间戳水位会被折叠「复活」——折叠把旧条目的 timestamp 更新成
  // 比列表末元素更新，水位式判定让老消息重新变未读、徽标卡死且清不掉。
  // 改按 id 记已读后，折叠不影响已读状态。
  it('已读按 id 记：折叠更新旧条目时间戳不会让它重新变未读', () => {
    const store = useNotifyStore()
    store.push('平今仓位不足', 'dztd_ctp', 'warning', false, 100, 1)
    store.markAllRead()
    expect(store.unreadCount).toBe(0)

    // 后端折叠后第二轮：同指纹、timestamp 更新到更晚、count 累加
    store.push('平今仓位不足', 'dztd_ctp', 'warning', false, 500, 2)
    // 折叠只改已有条目的 count/timestamp，id 不变 → 仍是已读
    expect(store.unreadCount).toBe(0)
  })

  it('count>1 的同一轮折叠取较大值（防帧乱序回退）', () => {
    const store = useNotifyStore()
    store.push('持久化失败', 'dztd_ctp', 'error', false, 100, 5)
    expect(store.items[0].count).toBe(5)
    // 同一 epoch 内先到的 count=3 不把已见过的 5 覆盖回去
    store.push('持久化失败', 'dztd_ctp', 'error', false, 130, 3)
    expect(store.items).toHaveLength(1)
    expect(store.items[0].count).toBe(5)
  })

  // 审查 blocker B2 / #530：冷却后后端以 count=1 发的是**新条目**，前端不得按指纹
  // 永久折叠，否则复发事件不弹提示、不计未读（ADR 0060 否决的「彻底静默」）。
  it('count=1 的同文案事件是冷却后新条目：新增行、重新提示、计入未读', () => {
    const store = useNotifyStore()
    store.push('持久化失败', 'dztd_ctp', 'error', true, 100, 5)
    store.markAllRead()
    toastMocks.persistent.mockClear()
    expect(store.items).toHaveLength(1)
    expect(store.unreadCount).toBe(0)

    // 冷却到点：后端新建条目并以 count=1 广播同文案
    store.push('持久化失败', 'dztd_ctp', 'error', true, 700, 1)

    expect(store.items).toHaveLength(2)                     // 新增行，不并进旧行
    expect(store.items[1].count).toBe(1)                    // 新 epoch 的计数从 1 开始
    expect(store.items[1].timestamp).toBe(700 * 1000)
    expect(toastMocks.persistent).toHaveBeenCalledWith('持久化失败', 'error')
    expect(store.unreadCount).toBe(1)
  })

  it('同文案跨 epoch 两行并存时，count>1 折叠更新的是最新一行', () => {
    const store = useNotifyStore()
    store.push('持久化失败', 'dztd_ctp', 'error', false, 100, 5)
    store.push('持久化失败', 'dztd_ctp', 'error', false, 700, 1) // 冷却后新 epoch
    expect(store.items).toHaveLength(2)

    store.push('持久化失败', 'dztd_ctp', 'error', false, 730, 2) // 新 epoch 被折叠
    expect(store.items[0].count).toBe(5) // 旧 epoch 不动
    expect(store.items[1].count).toBe(2) // 最新 epoch 计数更新
    expect(store.items).toHaveLength(2)
  })

  it('clear 清空列表与已读状态（登出时不残留上一会话通知）', () => {
    const store = useNotifyStore()
    store.push('消息 A', 'dztd_ctp', 'error')
    store.markAllRead()
    store.clear()
    expect(store.items).toHaveLength(0)
    expect(store.unreadCount).toBe(0)
  })

  it('applyBaseline 重建列表并把历史视为已读', () => {
    const store = useNotifyStore()
    store.push('旧消息', undefined, 'info') // 制造脏状态
    store.applyBaseline([
      { source: 'dztd_ctp', level: 'error', message: '历史错误', timestamp: 1700000000, popup: false, account_id: '00001' },
      { source: 'dzmd_ctp', level: 'warning', message: '历史警告', timestamp: 1700000100, popup: false, count: 5, account_id: '00002' },
    ])
    expect(store.items).toHaveLength(2)
    expect(store.items[0].message).toBe('历史错误')
    expect(store.items[0].account_id).toBe('00001') // account_id 透传（折叠对齐用）
    expect(store.items[1].count).toBe(5) // count 透传
    expect(store.items[1].account_id).toBe('00002')
    expect(store.unreadCount).toBe(0) // 基线视为已读
  })

  // 双 toast 修复核心断言：push 绝不写任何其他 store 的 error.value
  it('push 不触碰 marketSources.error.value（双 toast 修复）', () => {
    const ms = useMarketSourcesStore()
    const notify = useNotifyStore()
    expect(ms.error).toBeNull()

    notify.push('错误消息', 'dzmd_ctp', 'error', true)
    notify.push('警告消息', 'dzmd_ctp', 'warning', true)
    notify.push('信息消息', 'dzmd_ctp', 'info', true)

    expect(ms.error).toBeNull()
    expect(toastMocks.persistent).toHaveBeenCalledTimes(3)
    // 常驻路径不落下分级瞬时 toast
    expect(toastMocks.error).not.toHaveBeenCalled()
    expect(toastMocks.warning).not.toHaveBeenCalled()
    expect(toastMocks.info).not.toHaveBeenCalled()
  })

  // 契约 notify-ui: payload 为 Unix 秒级 timestamp；store 统一换算为毫秒，缺省回退本地毫秒
  it('timestamp 统一毫秒：payload 秒级 ×1000，缺省为固定墙钟的精确毫秒', () => {
    vi.useFakeTimers()
    vi.setSystemTime(new Date('2026-10-19T12:00:00Z'))
    const store = useNotifyStore()
    const tsSec = 1755300000
    store.push('透传消息', 'dzmd_ctp', 'error', false, tsSec)
    expect(store.items[0].timestamp).toBe(tsSec * 1000)
    store.push('本地时间消息')
    expect(store.items[1].timestamp).toBe(Date.parse('2026-10-19T12:00:00Z'))
  })
})

// ===== #1236：断线重连后的通知基线补拉（ADR 0096 决策 4 / 契约 webui-ws §5 第 26 条）=====
describe('重连通知基线补拉（#1236）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    toastMocks.error.mockClear()
    toastMocks.warning.mockClear()
    toastMocks.info.mockClear()
    toastMocks.persistent.mockClear()
    notifyApiMocks.list.mockReset()
    notifyApiMocks.list.mockResolvedValue([])
  })

  afterEach(() => {
    vi.useRealTimers()
    vi.restoreAllMocks()
  })

  it('登录 applyBaseline 既有语义不回归：重建列表 + 全已读 + 字段最小防御 + 不弹 toast', () => {
    vi.useFakeTimers()
    vi.setSystemTime(new Date('2026-12-29T00:00:00Z'))
    const store = useNotifyStore()
    store.push('旧消息', 'dztd_ctp', 'error', true, 100, 1)
    toastMocks.persistent.mockClear()

    const malformed = {
      source: 123,
      level: 'bogus',
      message: 456,
      timestamp: 'not-a-number',
      popup: 'yes',
      count: 0,
      account_id: 7,
    } as unknown as NotifyUiPayload

    store.applyBaseline([
      { source: 'dztd_ctp', level: 'error', message: '历史错误', timestamp: 1700000000, popup: false, account_id: '00001', count: 2 },
      { source: 'dzmd_ctp', level: 'warning', message: '历史警告', timestamp: 1700000100, popup: true, count: 5 },
      malformed,
    ])

    expect(store.items).toHaveLength(3)
    expect(store.items[0]).toMatchObject({
      source: 'dztd_ctp', message: '历史错误', level: 'error',
      timestamp: 1700000000 * 1000, popup: false, account_id: '00001', count: 2,
    })
    expect(store.items[1]).toMatchObject({
      source: 'dzmd_ctp', message: '历史警告', level: 'warning',
      timestamp: 1700000100 * 1000, popup: true, account_id: undefined, count: 5,
    })
    expect(store.items[2]).toMatchObject({
      source: undefined, message: '', level: 'error',
      timestamp: Date.parse('2026-12-29T00:00:00Z'), popup: false, account_id: undefined, count: 1,
    })
    expect(store.items.some(i => i.message === '旧消息')).toBe(false)
    expect(store.unreadCount).toBe(0)
    expect(store.initialized).toBe(true)
    expect(toastMocks.persistent).not.toHaveBeenCalled()
    expect(toastMocks.error).not.toHaveBeenCalled()
    expect(toastMocks.warning).not.toHaveBeenCalled()
    expect(toastMocks.info).not.toHaveBeenCalled()
  })

  it('mergeBaseline 追加断线新通知并未读；本地已有条目 id/顺序/已读状态保持；不弹 toast', () => {
    const store = useNotifyStore()
    store.push('本地已读', 'dzmd_ctp', 'warning', false, 200, 1)
    store.push('本地未读', 'dztd_ctp', 'error', false, 100, 1, '00001')
    store.markAllRead()
    store.push('本地新未读', 'dzsysmon', 'info', false, 300, 1)
    const idsBefore = store.items.map(i => i.id)
    const snapshotBefore = store.items.map(i => ({ ...i }))
    expect(store.unreadCount).toBe(1)
    toastMocks.persistent.mockClear()
    toastMocks.error.mockClear()
    toastMocks.warning.mockClear()
    toastMocks.info.mockClear()

    store.mergeBaseline([
      // 本地已有的条目（同 fingerprint 同 timestamp）不得重复并入、不得改已读状态
      { source: 'dzmd_ctp', level: 'warning', message: '本地已读', timestamp: 200, popup: false, count: 1 },
      { source: 'dztd_ctp', level: 'error', message: '本地未读', timestamp: 100, popup: false, account_id: '00001', count: 1 },
      // 断线期间的新通知（popup=true 也不得补发旧即时提示）
      { source: 'dztd_ctp', level: 'error', message: '断线新通知', timestamp: 400, popup: true, count: 1 },
    ])

    expect(store.items).toHaveLength(4)
    expect(store.items.slice(0, 3).map(i => i.id)).toEqual(idsBefore)
    expect(store.items.slice(0, 3)).toEqual(snapshotBefore)
    expect(store.items[3]).toMatchObject({
      source: 'dztd_ctp', message: '断线新通知', level: 'error',
      timestamp: 400 * 1000, popup: true, count: 1,
    })
    expect(store.items[3].id).not.toBe(store.items[0].id)
    expect(store.items[3].id).not.toBe(store.items[1].id)
    expect(store.unreadCount).toBe(2) // 原未读保持 + 新条目未读
    expect(store.initialized).toBe(true)
    expect(toastMocks.persistent).not.toHaveBeenCalled()
    expect(toastMocks.error).not.toHaveBeenCalled()
    expect(toastMocks.warning).not.toHaveBeenCalled()
    expect(toastMocks.info).not.toHaveBeenCalled()
  })

  it('连续两次 mergeBaseline 同一基线不重复并入；精确 epoch 匹配 count 取 max', () => {
    const store = useNotifyStore()
    store.push('折叠消息', 'dztd_ctp', 'warning', false, 100, 3)
    store.markAllRead()
    const payloads: NotifyUiPayload[] = [
      { source: 'dztd_ctp', level: 'warning', message: '折叠消息', timestamp: 100, popup: false, count: 5 },
      { source: 'dzmd_ctp', level: 'error', message: '新消息', timestamp: 200, popup: false, count: 1 },
    ]

    store.mergeBaseline(payloads)
    expect(store.items).toHaveLength(2)
    expect(store.items[0].count).toBe(5)
    expect(store.unreadCount).toBe(1)
    const ids = store.items.map(i => i.id)

    store.mergeBaseline(payloads)
    expect(store.items).toHaveLength(2)
    expect(store.items.map(i => i.id)).toEqual(ids)
    expect(store.items[0].count).toBe(5)
    expect(store.unreadCount).toBe(1)
  })

  it('断线期间被 dzweb 折叠：同指纹 count/timestamp 就地更新，已读状态与顺序不变', () => {
    const store = useNotifyStore()
    store.push('平今仓位不足', 'dztd_ctp', 'warning', false, 100, 1)
    store.markAllRead()
    store.push('其它消息', 'dzmd_ctp', 'error', false, 120, 1)
    const targetId = store.items[0].id
    toastMocks.persistent.mockClear()

    store.mergeBaseline([
      { source: 'dztd_ctp', level: 'warning', message: '平今仓位不足', timestamp: 250, popup: true, count: 4 },
    ])

    expect(store.items).toHaveLength(2)
    expect(store.items[0].id).toBe(targetId)
    expect(store.items[0].count).toBe(4)
    expect(store.items[0].timestamp).toBe(250 * 1000)
    expect(store.items[0].message).toBe('平今仓位不足')
    expect(store.unreadCount).toBe(1) // 已读的保持已读，其它本地未读保持
    expect(toastMocks.persistent).not.toHaveBeenCalled()
  })

  it('多 epoch 同指纹：折叠更新落到最新 epoch，旧 epoch 保留，各自已读状态不变', () => {
    const store = useNotifyStore()
    store.push('持久化失败', 'dztd_ctp', 'error', false, 100, 5) // 旧 epoch，已读
    store.markAllRead()
    store.push('持久化失败', 'dztd_ctp', 'error', false, 700, 1) // 新 epoch，未读
    const oldId = store.items[0].id
    const newId = store.items[1].id
    toastMocks.persistent.mockClear()

    store.mergeBaseline([
      // 断线期间新 epoch 又被折叠两次：必须更新最新 epoch 而非旧 epoch
      { source: 'dztd_ctp', level: 'error', message: '持久化失败', timestamp: 730, popup: false, count: 3 },
      // 缓存里旧 epoch 仍在（未变）
      { source: 'dztd_ctp', level: 'error', message: '持久化失败', timestamp: 100, popup: false, count: 5 },
    ])

    expect(store.items).toHaveLength(2)
    expect(store.items[0].id).toBe(oldId)
    expect(store.items[0].timestamp).toBe(100 * 1000)
    expect(store.items[0].count).toBe(5)
    expect(store.items[1].id).toBe(newId)
    expect(store.items[1].timestamp).toBe(730 * 1000)
    expect(store.items[1].count).toBe(3)
    expect(store.unreadCount).toBe(1)
    expect(toastMocks.persistent).not.toHaveBeenCalled()
  })

  it('冷却后的新 epoch（count=1、时间更晚）不并入旧 epoch：追加未读，旧条目保留', () => {
    const store = useNotifyStore()
    store.push('持久化失败', 'dztd_ctp', 'error', false, 100, 2)
    store.markAllRead()
    const oldId = store.items[0].id
    toastMocks.persistent.mockClear()

    store.mergeBaseline([
      { source: 'dztd_ctp', level: 'error', message: '持久化失败', timestamp: 800, popup: true, count: 1 },
    ])

    expect(store.items).toHaveLength(2)
    expect(store.items[0].id).toBe(oldId)
    expect(store.items[0].timestamp).toBe(100 * 1000)
    expect(store.items[0].count).toBe(2)
    expect(store.items[1].message).toBe('持久化失败')
    expect(store.items[1].timestamp).toBe(800 * 1000)
    expect(store.items[1].count).toBe(1)
    expect(store.unreadCount).toBe(1)
    expect(toastMocks.persistent).not.toHaveBeenCalled()
  })

  it('合并后超过 100 条上限：从最旧丢弃，新补拉条目保留且未读', () => {
    const store = useNotifyStore()
    for (let i = 0; i < 95; i++) {
      store.push(`本地 ${i}`, 'dztd_ctp', 'info', false, 100 + i, 1)
    }
    store.markAllRead()
    const payloads: NotifyUiPayload[] = []
    for (let i = 0; i < 10; i++) {
      payloads.push({
        source: 'dzmd_ctp', level: 'warning', message: `断线 ${i}`,
        timestamp: 1000 + i, popup: false, count: 1,
      })
    }

    store.mergeBaseline(payloads)

    expect(store.items).toHaveLength(100)
    expect(store.items[0].message).toBe('本地 5')
    expect(store.items[89].message).toBe('本地 94')
    expect(store.items[90].message).toBe('断线 0')
    expect(store.items[99].message).toBe('断线 9')
    expect(store.unreadCount).toBe(10)

    // 再合并一条已读本地条目的折叠更新：仍保持已读，新补拉条目仍未读
    store.mergeBaseline([
      { source: 'dztd_ctp', level: 'info', message: '本地 10', timestamp: 110, popup: false, count: 2 },
    ])
    expect(store.items).toHaveLength(100)
    expect(store.items.find(i => i.message === '本地 10')?.count).toBe(2)
    expect(store.unreadCount).toBe(10)
  })

  it('未初始化（刚建 store 未 applyBaseline/push）→ 重连恢复不调用 list', async () => {
    const store = useNotifyStore()
    expect(store.initialized).toBe(false)

    await runDataRecovery()

    expect(notifyApiMocks.list).not.toHaveBeenCalled()
    expect(store.items).toHaveLength(0)
  })

  it('applyBaseline 后重连恢复：拉 list 并合并，新通知未读、既有已读保持、不弹 toast', async () => {
    const store = useNotifyStore()
    store.applyBaseline([
      { source: 'dztd_ctp', level: 'error', message: '登录基线', timestamp: 100, popup: false, count: 1 },
    ])
    expect(store.unreadCount).toBe(0)
    const baselineId = store.items[0].id
    toastMocks.persistent.mockClear()

    notifyApiMocks.list.mockResolvedValue([
      { source: 'dztd_ctp', level: 'error', message: '登录基线', timestamp: 100, popup: false, count: 1 },
      { source: 'dzmd_ctp', level: 'warning', message: '重连新通知', timestamp: 200, popup: true, count: 1 },
    ])

    await runDataRecovery()

    expect(notifyApiMocks.list).toHaveBeenCalledTimes(1)
    expect(store.items).toHaveLength(2)
    expect(store.items[0].id).toBe(baselineId)
    expect(store.items[0].message).toBe('登录基线')
    expect(store.unreadCount).toBe(1)
    expect(store.items[1]).toMatchObject({ message: '重连新通知', timestamp: 200 * 1000, count: 1 })
    expect(toastMocks.persistent).not.toHaveBeenCalled()
  })

  it('收到 WS 增量（push）后已初始化：重连恢复拉 list 并把新通知并入', async () => {
    const store = useNotifyStore()
    store.push('实时通知', 'dztd_ctp', 'error', false, 100, 1)
    const liveId = store.items[0].id
    notifyApiMocks.list.mockResolvedValue([
      { source: 'dztd_ctp', level: 'error', message: '实时通知', timestamp: 100, popup: false, count: 1 },
      { source: 'dzmd_ctp', level: 'error', message: '断线通知', timestamp: 200, popup: false, count: 1 },
    ])

    await runDataRecovery()

    expect(notifyApiMocks.list).toHaveBeenCalledTimes(1)
    expect(store.items).toHaveLength(2)
    expect(store.items[0].id).toBe(liveId)
    expect(store.unreadCount).toBe(2)
  })

  it('clear() 登出清空后复位未初始化：重连恢复不请求', async () => {
    const store = useNotifyStore()
    store.applyBaseline([
      { source: 'dztd_ctp', level: 'error', message: '历史', timestamp: 100, popup: false, count: 1 },
    ])
    store.clear()
    expect(store.initialized).toBe(false)

    await runDataRecovery()

    expect(notifyApiMocks.list).not.toHaveBeenCalled()
    expect(store.items).toHaveLength(0)
  })

  it('同一轮重连单飞：在途恢复不叠加 list 请求；结算后下一轮可再次补拉', async () => {
    const store = useNotifyStore()
    store.push('实时通知', 'dztd_ctp', 'error', false, 100, 1)

    let resolveList!: (payloads: NotifyUiPayload[]) => void
    notifyApiMocks.list.mockImplementation(
      () => new Promise<NotifyUiPayload[]>((resolve) => { resolveList = resolve }),
    )

    const first = runDataRecovery()
    const second = runDataRecovery()
    expect(notifyApiMocks.list).toHaveBeenCalledTimes(1)

    resolveList([
      { source: 'dztd_ctp', level: 'error', message: '实时通知', timestamp: 100, popup: false, count: 1 },
    ])
    await Promise.all([first, second])

    notifyApiMocks.list.mockResolvedValue([
      { source: 'dztd_ctp', level: 'error', message: '实时通知', timestamp: 100, popup: false, count: 1 },
      { source: 'dzmd_ctp', level: 'error', message: '第二轮新通知', timestamp: 300, popup: false, count: 1 },
    ])
    await runDataRecovery()

    expect(notifyApiMocks.list).toHaveBeenCalledTimes(2)
    expect(store.items).toHaveLength(2)
    expect(store.unreadCount).toBe(2)
  })

  it('补拉失败：入口吞错（console.warn），不弹 toast、不清空本地通知、不影响已初始化', async () => {
    const warn = vi.spyOn(console, 'warn').mockImplementation(() => {})
    const store = useNotifyStore()
    store.push('实时通知', 'dztd_ctp', 'error', false, 100, 1)
    store.markAllRead()
    notifyApiMocks.list.mockRejectedValue(new Error('network down'))

    await expect(runDataRecovery()).resolves.toBeUndefined()

    expect(warn).toHaveBeenCalledTimes(1)
    expect(store.items).toHaveLength(1)
    expect(store.unreadCount).toBe(0)
    expect(store.initialized).toBe(true)
    expect(toastMocks.persistent).not.toHaveBeenCalled()
    expect(toastMocks.error).not.toHaveBeenCalled()
    expect(toastMocks.warning).not.toHaveBeenCalled()
    expect(toastMocks.info).not.toHaveBeenCalled()
  })

  it('刷新在途期间登出 clear()：旧响应返回后不再并入（不复活已清空通知、不重新置已初始化）', async () => {
    const store = useNotifyStore()
    store.push('会话内通知', 'dztd_ctp', 'error', false, 100, 1)

    let resolveList!: (payloads: NotifyUiPayload[]) => void
    notifyApiMocks.list.mockImplementation(
      () => new Promise<NotifyUiPayload[]>((resolve) => { resolveList = resolve }),
    )
    const pending = runDataRecovery()
    expect(notifyApiMocks.list).toHaveBeenCalledTimes(1)

    // 在途期间登出：清空消息中心并复位初始化
    store.clear()

    resolveList([
      { source: 'dztd_ctp', level: 'error', message: '断线期间通知', timestamp: 200, popup: true, count: 1 },
    ])
    await pending

    expect(store.items).toHaveLength(0)
    expect(store.unreadCount).toBe(0)
    expect(store.initialized).toBe(false)
    expect(toastMocks.persistent).not.toHaveBeenCalled()
  })

  it('本地无该指纹且基线含两个 epoch（新 epoch count>1）：两条都追加未读，不把旧 epoch 改写成新 epoch', () => {
    const store = useNotifyStore()
    store.push('无关本地条目', 'dzsysmon', 'info', false, 50, 1)
    store.markAllRead()

    store.mergeBaseline([
      { source: 'dztd_ctp', level: 'error', message: '持久化失败', timestamp: 100, popup: false, count: 1 },
      { source: 'dztd_ctp', level: 'error', message: '持久化失败', timestamp: 700, popup: false, count: 3 },
    ])

    expect(store.items).toHaveLength(3)
    // 旧 epoch 原样保留为新条目（未被后续基线条目当成折叠候选改写）
    expect(store.items[1]).toMatchObject({
      source: 'dztd_ctp', message: '持久化失败', timestamp: 100 * 1000, count: 1, level: 'error',
    })
    // 新 epoch 单独一条，不并入刚追加的旧 epoch
    expect(store.items[2]).toMatchObject({
      source: 'dztd_ctp', message: '持久化失败', timestamp: 700 * 1000, count: 3, level: 'error',
    })
    expect(store.items[1].id).not.toBe(store.items[2].id)
    expect(store.unreadCount).toBe(2)
  })
})

// ===== #1312：折叠最近明细 recent（契约 notify-ui / ADR 0098 决策 6–7）=====
describe('折叠最近明细 recent（#1312）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    toastMocks.error.mockClear()
    toastMocks.warning.mockClear()
    toastMocks.info.mockClear()
    toastMocks.persistent.mockClear()
  })

  afterEach(() => {
    vi.useRealTimers()
    vi.restoreAllMocks()
  })

  it('push 折叠广播带 recent：就地更新 count/timestamp/recent（秒→毫秒），不新增不重弹 toast', () => {
    const store = useNotifyStore()
    store.push('平今仓位不足', 'dztd_ctp', 'warning', true, 100, 1, '00001')
    expect(store.items).toHaveLength(1)
    expect(store.items[0].recent).toBeUndefined() // 未折叠/旧 payload 不写 recent
    toastMocks.persistent.mockClear()

    store.push('平今仓位不足', 'dztd_ctp', 'warning', true, 130, 2, '00001', [
      { timestamp: 100, message: '平今仓位不足' },
      { timestamp: 130, message: '平今仓位不足（第 2 次）' },
    ])

    expect(store.items).toHaveLength(1) // 不新增行
    expect(store.items[0].count).toBe(2)
    expect(store.items[0].timestamp).toBe(130 * 1000)
    expect(store.items[0].message).toBe('平今仓位不足') // 顶层仍是首条正文
    expect(store.items[0].recent).toEqual([
      { timestamp: 100 * 1000, message: '平今仓位不足' },
      { timestamp: 130 * 1000, message: '平今仓位不足（第 2 次）' },
    ])
    expect(toastMocks.persistent).not.toHaveBeenCalled() // 折叠命中不重复弹 toast
  })

  it('折叠广播未提供 recent → 保留本地已有 recent；新增行带 recent 一并写入', () => {
    const store = useNotifyStore()
    store.push('连接异常', 'dzmd_ctp', 'error', false, 100, 1)
    store.push('连接异常', 'dzmd_ctp', 'error', false, 130, 2, undefined, [
      { timestamp: 100, message: '首次正文' },
      { timestamp: 130, message: '最新正文' },
    ])
    expect(store.items[0].recent).toHaveLength(2)

    // 旧形态折叠广播（无 recent）：只更新 count/timestamp，不清掉本地已有明细
    store.push('连接异常', 'dzmd_ctp', 'error', false, 160, 3)
    expect(store.items).toHaveLength(1)
    expect(store.items[0].count).toBe(3)
    expect(store.items[0].timestamp).toBe(160 * 1000)
    expect(store.items[0].recent).toEqual([
      { timestamp: 100 * 1000, message: '首次正文' },
      { timestamp: 130 * 1000, message: '最新正文' },
    ])

    // 新条目（count=1）带 recent 也写入（转换后）
    store.push('新通知', 'dzmd_ctp', 'info', false, 200, 1, undefined, [
      { timestamp: 200, message: '新通知明细' },
    ])
    expect(store.items).toHaveLength(2)
    expect(store.items[1].recent).toEqual([{ timestamp: 200 * 1000, message: '新通知明细' }])
  })

  it('foldKey 仍按顶层首条 message 对齐（recent 最新文案不同也能折叠到同一行）', () => {
    const store = useNotifyStore()
    store.push('同指纹首条正文', 'dztd_ctp', 'error', false, 100, 1)

    store.push('同指纹首条正文', 'dztd_ctp', 'error', false, 140, 2, undefined, [
      { timestamp: 100, message: '同指纹首条正文' },
      { timestamp: 140, message: '完全不同的最新正文' },
    ])

    expect(store.items).toHaveLength(1)
    expect(store.items[0].count).toBe(2)
    expect(store.items[0].recent?.[1].message).toBe('完全不同的最新正文')

    // 顶层 message 不同（即使 recent 最新文案一致）也不折叠：仍按首条对齐
    store.push('另一个首条正文', 'dztd_ctp', 'error', false, 180, 2, undefined, [
      { timestamp: 180, message: '完全不同的最新正文' },
    ])
    expect(store.items).toHaveLength(2)
  })

  it('applyBaseline 带入 recent（秒→毫秒）；旧条目无 recent 保持缺省；非法项过滤', () => {
    const store = useNotifyStore()
    store.applyBaseline([
      {
        source: 'dztd_ctp', level: 'error', message: '历史错误', timestamp: 1700000200,
        popup: false, count: 3, account_id: '00001',
        recent: [
          { timestamp: 1700000000, message: '第一次错误' },
          { timestamp: 1700000100, message: '第二次错误' },
          { timestamp: 1700000200, message: '第三次错误' },
        ],
      },
      {
        source: 'dzmd_ctp', level: 'info', message: '旧条目', timestamp: 1700000300,
        popup: false, count: 1,
      },
    ])
    expect(store.items[0].recent).toEqual([
      { timestamp: 1700000000 * 1000, message: '第一次错误' },
      { timestamp: 1700000100 * 1000, message: '第二次错误' },
      { timestamp: 1700000200 * 1000, message: '第三次错误' },
    ])
    expect(store.items[1].recent).toBeUndefined()

    // 防御解析：非对象 / 缺字段 / 类型非法项过滤；空 recent 按缺省处理
    store.applyBaseline([
      {
        source: 'dztd_ctp', level: 'error', message: '畸形明细', timestamp: 100,
        popup: false, count: 2,
        recent: [
          { timestamp: 90, message: '合法项' },
          { timestamp: 'bad', message: '时间非法' },
          { timestamp: 95, message: 123 },
          null,
        ] as unknown as NotifyUiPayload['recent'],
      },
      {
        source: 'dztd_ctp', level: 'error', message: '空明细', timestamp: 110,
        popup: false, count: 2, recent: [],
      },
    ])
    expect(store.items[0].recent).toEqual([{ timestamp: 90 * 1000, message: '合法项' }])
    expect(store.items[1].recent).toBeUndefined()
  })

  it('mergeBaseline 精确 epoch 匹配同步 recent；旧基线无 recent 保留本地', () => {
    const store = useNotifyStore()
    store.push('折叠消息', 'dztd_ctp', 'warning', false, 130, 2, undefined, [
      { timestamp: 100, message: '旧正文' },
      { timestamp: 130, message: '第 2 次正文' },
    ])
    const id = store.items[0].id

    store.mergeBaseline([
      {
        source: 'dztd_ctp', level: 'warning', message: '折叠消息', timestamp: 130,
        popup: false, count: 3,
        recent: [
          { timestamp: 100, message: '旧正文' },
          { timestamp: 130, message: '第 2 次正文' },
          { timestamp: 130, message: '第 3 次正文' },
        ],
      },
    ])
    expect(store.items).toHaveLength(1)
    expect(store.items[0].id).toBe(id)
    expect(store.items[0].count).toBe(3)
    expect(store.items[0].recent).toEqual([
      { timestamp: 100 * 1000, message: '旧正文' },
      { timestamp: 130 * 1000, message: '第 2 次正文' },
      { timestamp: 130 * 1000, message: '第 3 次正文' },
    ])

    // 旧基线（无 recent）命中精确 epoch：不覆盖本地已有 recent
    store.mergeBaseline([
      {
        source: 'dztd_ctp', level: 'warning', message: '折叠消息', timestamp: 130,
        popup: false, count: 3,
      },
    ])
    expect(store.items[0].recent).toHaveLength(3)
  })

  it('mergeBaseline 精确 epoch：旧基线（count 更小）带 recent 不覆盖本地较新 recent', () => {
    const store = useNotifyStore()
    store.push('同秒折叠', 'dztd_ctp', 'warning', false, 100, 4, undefined, [
      { timestamp: 90, message: '第 1 次' },
      { timestamp: 100, message: '第 2 次' },
      { timestamp: 100, message: '第 3 次' },
      { timestamp: 100, message: '第 4 次' },
    ])
    const id = store.items[0].id
    // 乱序回包：同指纹同 timestamp、旧基线 count=3 < 本地 4，recent 仅 3 条。
    store.mergeBaseline([
      {
        source: 'dztd_ctp', level: 'warning', message: '同秒折叠', timestamp: 100,
        popup: false, count: 3,
        recent: [
          { timestamp: 90, message: '第 1 次' },
          { timestamp: 100, message: '第 2 次' },
          { timestamp: 100, message: '第 3 次' },
        ],
      },
    ])
    expect(store.items).toHaveLength(1)
    expect(store.items[0].id).toBe(id)
    expect(store.items[0].count).toBe(4)
    expect(store.items[0].recent).toEqual([
      { timestamp: 90 * 1000, message: '第 1 次' },
      { timestamp: 100 * 1000, message: '第 2 次' },
      { timestamp: 100 * 1000, message: '第 3 次' },
      { timestamp: 100 * 1000, message: '第 4 次' },
    ])

    // 同 count 的基线（不旧于本地）仍可补/同步 recent。
    store.mergeBaseline([
      {
        source: 'dztd_ctp', level: 'warning', message: '同秒折叠', timestamp: 100,
        popup: false, count: 4,
        recent: [
          { timestamp: 90, message: '第 1 次' },
          { timestamp: 100, message: '第 2 次' },
          { timestamp: 100, message: '第 3 次' },
          { timestamp: 100, message: '第 4 次（基线）' },
        ],
      },
    ])
    expect(store.items[0].recent?.[3].message).toBe('第 4 次（基线）')
  })

  it('mergeBaseline 折叠候选匹配同步 recent；旧基线无 recent 保留本地；追加条目带 recent', () => {
    const store = useNotifyStore()
    store.push('断线折叠', 'dztd_ctp', 'error', false, 100, 1, undefined, [
      { timestamp: 100, message: '首次正文' },
    ])
    const id = store.items[0].id

    store.mergeBaseline([
      {
        source: 'dztd_ctp', level: 'error', message: '断线折叠', timestamp: 250,
        popup: false, count: 4,
        recent: [
          { timestamp: 100, message: '第一次正文' },
          { timestamp: 250, message: '最新正文' },
        ],
      },
      {
        source: 'dzmd_ctp', level: 'warning', message: '断线新条目', timestamp: 300,
        popup: false, count: 2,
        recent: [
          { timestamp: 280, message: '新条目首次' },
          { timestamp: 300, message: '新条目最新' },
        ],
      },
    ])

    expect(store.items).toHaveLength(2)
    expect(store.items[0].id).toBe(id)
    expect(store.items[0].count).toBe(4)
    expect(store.items[0].timestamp).toBe(250 * 1000)
    expect(store.items[0].recent).toEqual([
      { timestamp: 100 * 1000, message: '第一次正文' },
      { timestamp: 250 * 1000, message: '最新正文' },
    ])
    // 追加新条目：spread base 自然带上 recent（毫秒）
    expect(store.items[1].recent).toEqual([
      { timestamp: 280 * 1000, message: '新条目首次' },
      { timestamp: 300 * 1000, message: '新条目最新' },
    ])
    expect(toastMocks.persistent).not.toHaveBeenCalled()

    // 旧基线（无 recent）命中折叠候选：不覆盖本地已有 recent
    store.push('断线折叠 2', 'dztd_ctp', 'error', false, 100, 1, undefined, [
      { timestamp: 100, message: '本地已有明细' },
    ])
    store.mergeBaseline([
      {
        source: 'dztd_ctp', level: 'error', message: '断线折叠 2', timestamp: 260,
        popup: false, count: 3,
      },
    ])
    expect(store.items.find(i => i.message === '断线折叠 2')?.recent)
      .toEqual([{ timestamp: 100 * 1000, message: '本地已有明细' }])
  })
})
