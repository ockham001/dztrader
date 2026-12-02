import { describe, it, expect, vi, beforeEach } from 'vitest'
import { createPinia, setActivePinia } from 'pinia'
import { useOrderCancelDialog } from '../useOrderCancelDialog'
import { useTdOrdersStore } from '@/stores/tdOrders'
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

describe('useOrderCancelDialog（#556 两页共用的撤单对话框语义）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
  })

  it('初始为关闭态：selectedOrder 为 null，isOpen 为 false', () => {
    const dialog = useOrderCancelDialog()
    expect(dialog.selectedOrder.value).toBeNull()
    expect(dialog.isOpen.value).toBe(false)
  })

  it('open 后指向该行；close 后回到关闭态', () => {
    const dialog = useOrderCancelDialog()
    dialog.open(row({ order_id: 42 }))

    expect(dialog.selectedOrder.value?.order_id).toBe(42)
    expect(dialog.isOpen.value).toBe(true)

    dialog.close()
    expect(dialog.selectedOrder.value).toBeNull()
    expect(dialog.isOpen.value).toBe(false)
  })

  it('store 里的活行更新后 selectedOrder 跟着变（撤单结果经 WS 推送实时反映）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 42, seq: 1 })]))
    const store = useTdOrdersStore()
    await store.init()

    const dialog = useOrderCancelDialog()
    dialog.open(store.rows[0])
    expect(dialog.selectedOrder.value?.status).toBe('NotTraded')

    // 推送到达：同业务键、seq 更大 → 合并覆盖
    store.applyRowEvent(row({ order_id: 42, status: 'Cancelled', seq: 2 }))
    // 批量合并有约 10Hz 节流，测试直接驱动合并即可（store 的定时器行为由 tdOrders.spec 覆盖）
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
    expect(dialog.isOpen.value).toBe(true)
    expect(dialog.selectedOrder.value?.order_id).toBe(42)
    // 快照是副本：后续对原行的改动不会渗进对话框
    expect(dialog.selectedOrder.value).toEqual(row({ order_id: 42 }))
  })

  it('快照是深拷贝：打开后修改原行对象不影响对话框展示', () => {
    const dialog = useOrderCancelDialog()
    const original = row({ order_id: 42, status: 'NotTraded' })
    dialog.open(original)
    original.status = 'Cancelled'
    expect(dialog.selectedOrder.value?.status).toBe('NotTraded')
  })
})
