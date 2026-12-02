import { describe, it, expect, vi, beforeEach } from 'vitest'
import { createPinia, setActivePinia } from 'pinia'
import { useOrderCancelDialog } from '../useOrderCancelDialog'
import { useTdOrdersStore } from '@/stores/tdOrders'
import { useAuthStore } from '@/stores/auth'
import { tdApi } from '@/api/td'
import type { TdOrderRow } from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: { getOrders: vi.fn() },
}))

function row(overrides: Partial<TdOrderRow> = {}): TdOrderRow {
  return {
    account_id: 'acc_a',
    date: '20260808',
    order_id: 42,
    strategy_id: '/manual',
    instrument_id: 'rb2601',
    exchange_id: 'SHFE',
    direction: 'Long',
    position_effect: 'Open',
    price_type: 'Limit',
    status: 'NotTraded',
    price: 3512.5,
    volume: 3,
    volume_traded: 0,
    remark: '',
    time: 32400,
    avg_price: null,
    price_decimals: 1,
    avg_price_decimals: 3,
    seq: 1,
    sort_key: 'k-000042',
    ...overrides,
  }
}

function listResponse(items: TdOrderRow[]) {
  return {
    available: true as const,
    trading_day: '20260808',
    online_accounts: ['acc_a'],
    items,
    next_cursor: null,
  }
}

/** 以指定角色落一次登录态（`isAdmin` 读 `user.role`，由 localStorage 恢复） */
function seedRole(role: 'admin' | 'user'): void {
  localStorage.setItem('user_info', JSON.stringify({ role, username: role }))
  useAuthStore().restoreUser()
}

describe('useOrderCancelDialog（#556 两页共用的撤单对话框语义）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    localStorage.clear()
    seedRole('admin')
  })

  it('初始为关闭态：selectedOrder 为 null', () => {
    const dialog = useOrderCancelDialog()
    expect(dialog.selectedOrder.value).toBeNull()
  })

  it('open 后指向该行；close 后回到关闭态', () => {
    const dialog = useOrderCancelDialog()
    dialog.open(row({ order_id: 42 }))

    expect(dialog.selectedOrder.value?.order_id).toBe(42)

    dialog.close()
    expect(dialog.selectedOrder.value).toBeNull()
  })

  // ===== admin 条件（#556：两页行为一致，因此判定也只有一份）=====

  it('admin 可撤', () => {
    const dialog = useOrderCancelDialog()
    expect(dialog.canCancel.value).toBe(true)
  })

  it('非 admin 不提供撤单入口，且 open 不打开对话框（服务端 403 是权威边界）', () => {
    seedRole('user')
    const dialog = useOrderCancelDialog()

    expect(dialog.canCancel.value).toBe(false)
    dialog.open(row())
    expect(dialog.selectedOrder.value).toBeNull()
  })

  it('角色降级后 canCancel 实时跟随（不是打开时快照）', () => {
    const dialog = useOrderCancelDialog()
    expect(dialog.canCancel.value).toBe(true)

    seedRole('user')
    expect(dialog.canCancel.value).toBe(false)
  })

  // ===== 活行 vs 快照 =====

  it('store 里的活行更新后 selectedOrder 跟着变（撤单结果经 WS 推送实时反映）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 42, seq: 1 })]))
    const store = useTdOrdersStore()
    await store.init()

    const dialog = useOrderCancelDialog()
    dialog.open(store.rows[0])
    expect(dialog.selectedOrder.value?.status).toBe('NotTraded')

    // 推送到达：同业务键、seq 更大 → 合并覆盖（批量节流由 store 自行调度）
    store.applyOrderEvent(row({ order_id: 42, status: 'Cancelled', seq: 2 }))
    await vi.waitFor(() => {
      expect(dialog.selectedOrder.value?.status).toBe('Cancelled')
    }, { timeout: 1000, interval: 20 })
  })

  it('活行被有界窗口淘汰时回落打开时的快照，而不是把对话框关掉', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 42 })]))
    const store = useTdOrdersStore()
    await store.init()

    const dialog = useOrderCancelDialog()
    dialog.open(store.rows[0])

    // 模拟窗口内不再有这一行（例如重拉基线后该行滑出窗口）
    store.rows = []
    expect(dialog.selectedOrder.value?.order_id).toBe(42)
    expect(dialog.selectedOrder.value).toEqual(row({ order_id: 42 }))
  })

  it('快照是副本：打开后修改原行对象不影响对话框展示', () => {
    const dialog = useOrderCancelDialog()
    const original = row({ order_id: 42, status: 'NotTraded' })
    dialog.open(original)
    original.status = 'Cancelled'
    expect(dialog.selectedOrder.value?.status).toBe('NotTraded')
  })
})
