import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { DOMWrapper, mount, flushPromises } from '@vue/test-utils'
import { nextTick } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import CancelOrderDialog from '../CancelOrderDialog.vue'
import { ORDER_CANCEL_REPORT_TIMEOUT_MS } from '@/composables/orderCancel'
import { resetOverlayStackForTest, overlayStackDepth } from '@/composables/overlayStack'
import { tdApi } from '@/api/td'
import { ApiTimeoutError, API_TIMEOUT_MS } from '@/api/client'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { makeTdOrderRow } from '@/test-utils/tdOrderRow'
import type { TdOrderRow } from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: { cancelOrder: vi.fn() },
}))

/** Modal 已 Teleport 到 body（#1119）：对话框内元素不在 wrapper 内，统一从 document.body 查 */
const bodyDom = () => new DOMWrapper(document.body)

function mountDialog(order: TdOrderRow | null = makeTdOrderRow()) {
  return mount(CancelOrderDialog, {
    props: { order },
    attachTo: document.body,
  })
}

describe('CancelOrderDialog · 信息与可撤判定（#556 契约 rest §2.9.13 / webui-ws §5 第 18 条）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    resetOverlayStackForTest()
  })
  afterEach(() => {
    // 用例结束确认 Teleport 到 body 的弹窗无残留并兜底清理，避免跨用例 DOM 泄漏（#1119）
    const leaked = document.body.querySelector('[role="dialog"]')
    document.body.querySelectorAll('.modal-overlay').forEach((el) => el.remove())
    document.body.style.overflow = ''
    expect(leaked, '用例结束时 body 留有残留对话框').toBeNull()
  })

  it('显示这一单的完整信息：合约、账户、方向、开平、委托价、已成交/总量、状态、策略ID、委托编号', () => {
    const wrapper = mountDialog(makeTdOrderRow({
      account_id: 'acc_a',
      instrument_id: 'rb2601',
      direction: 'Long',
      position_effect: 'Open',
      price: 3512.5,
      volume: 3,
      volume_traded: 1,
      status: 'PartTraded',
      strategy_id: 'stg_demo',
      order_id: 42,
    }))
    // Modal 已 Teleport 到 body（#1119）：对话框文本须从 body 下的对话框取
    const text = bodyDom().get('[role="dialog"]').text()

    expect(text).toContain('rb2601')
    expect(text).toContain('acc_a')
    expect(text).toContain('买')
    expect(text).toContain('开仓')
    expect(text).toContain('3512.5')
    expect(text).toContain('1 / 3')
    expect(text).toContain('部分成交')
    expect(text).toContain('stg_demo')
    expect(text).toContain('42')
    // #1306：归属字段标签统一「策略ID」（旧标签「策略」不再出现）
    const strategyFact = bodyDom().get('[data-test="cancel-order-strategy"]').element.closest('.cancel-order__fact')
    expect(strategyFact?.querySelector('.cancel-order__key')?.textContent).toBe('策略ID')
    wrapper.unmount()
  })

  it('账户列显示展示名而不是裸 id（ADR 0056 决策 9）', async () => {
    useTdAccountsStore().applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{ account_id: 'acc_a', account_name: '主账户', enabled: true, ext: { broker_id: '9999', password: '****' } }],
      ext: {},
    })
    const wrapper = mountDialog(makeTdOrderRow({ account_id: 'acc_a' }))
    await nextTick()

    // Modal 已 Teleport 到 body（#1119）：对话框文本须从 body 下的对话框取
    const text = bodyDom().get('[role="dialog"]').text()
    expect(text).toContain('主账户')
    expect(text).not.toContain('acc_a')
    wrapper.unmount()
  })

  it.each(['Submitting', 'NotTraded', 'PartTraded'] as const)(
    '%s：提供撤单按钮',
    (status) => {
      const wrapper = mountDialog(makeTdOrderRow({ status }))
      const button = bodyDom().find('[data-test="cancel-order-submit"]')
      expect(button.exists()).toBe(true)
      expect(button.text()).toContain('撤单')
      expect(button.attributes('disabled')).toBeUndefined()
      // 可撤时不显示不可撤原因（不是「有原因还有按钮」的自相矛盾界面）
      expect(bodyDom().find('[data-test="cancel-order-blocked"]').exists()).toBe(false)
      wrapper.unmount()
    },
  )

  it.each([
    ['AllTraded', '已全部成交'],
    ['Cancelled', '已撤单'],
    ['Rejected', '废单'],
    ['PartTradedCancelled', '部分成交后已撤销'],
    ['Unknown', '状态未知'],
  ] as const)('%s：不提供撤单按钮，并说明原因（「%s」）', (status, hint) => {
    const wrapper = mountDialog(makeTdOrderRow({ status, volume_traded: 3 }))
    expect(bodyDom().find('[data-test="cancel-order-submit"]').exists()).toBe(false)
    const blocked = bodyDom().find('[data-test="cancel-order-blocked"]')
    expect(blocked.exists()).toBe(true)
    expect(blocked.text()).toContain(hint)
    wrapper.unmount()
  })

  it('外部单与本地单一视同仁（#788）：挂单状态照常提供撤单按钮', () => {
    const wrapper = mountDialog(makeTdOrderRow({ status: 'NotTraded', strategy_id: '/external' }))
    const submit = bodyDom().find('[data-test="cancel-order-submit"]')
    expect(submit.exists()).toBe(true)
    expect(submit.attributes('disabled')).toBeUndefined()
    expect(bodyDom().find('[data-test="cancel-order-blocked"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('Unknown 的窗口照常渲染（#788）：不给提交按钮，但必须展示不可撤原因', () => {
    const wrapper = mountDialog(makeTdOrderRow({ status: 'Unknown' }))
    expect(bodyDom().find('[data-test="cancel-order-submit"]').exists()).toBe(false)
    const blocked = bodyDom().find('[data-test="cancel-order-blocked"]')
    expect(blocked.exists()).toBe(true)
    expect(blocked.text()).toContain('状态未知')
    // 「读不懂状态」≠「已结束」：窗口能开，原因要能读到（不是灰按钮）
    expect(blocked.text()).toContain('不可撤单')
    wrapper.unmount()
  })

  it('order 为 null 时不渲染对话框（关闭态）', () => {
    const wrapper = mountDialog(null)
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="cancel-order-submit"]').exists()).toBe(false)
    wrapper.unmount()
  })
})

describe('CancelOrderDialog · 提交与等待态', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    resetOverlayStackForTest()
  })
  afterEach(() => {
    vi.useRealTimers()
    // 用例结束确认 Teleport 到 body 的弹窗无残留并兜底清理，避免跨用例 DOM 泄漏（#1119）
    const leaked = document.body.querySelector('[role="dialog"]')
    document.body.querySelectorAll('.modal-overlay').forEach((el) => el.remove())
    document.body.style.overflow = ''
    expect(leaked, '用例结束时 body 留有残留对话框').toBeNull()
  })

  it('点击撤单发出请求（端点取 order.account_id，不是对话框自己猜的账户）', async () => {
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 42, account_id: 'acc_a' }))

    await bodyDom().find('[data-test="cancel-order-submit"]').trigger('click')
    await flushPromises()

    expect(tdApi.cancelOrder).toHaveBeenCalledWith(42, { account_id: 'acc_a' })
    wrapper.unmount()
  })

  it('提交后按钮进入等待态并禁止重复点击（同一笔单不能被撤两次）', async () => {
    vi.mocked(tdApi.cancelOrder).mockImplementation(() => new Promise<never>(() => {}))
    const wrapper = mountDialog()

    const button = bodyDom().find('[data-test="cancel-order-submit"]')
    await button.trigger('click')
    await nextTick()

    const waiting = bodyDom().find('[data-test="cancel-order-submit"]')
    expect(waiting.attributes('disabled')).toBeDefined()
    expect(waiting.text()).toContain('撤单中')

    // 再点一次不再发请求
    await waiting.trigger('click')
    await flushPromises()
    expect(tdApi.cancelOrder).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('请求被服务端拒绝时给出可读原因并退出等待态（可重试）', async () => {
    vi.mocked(tdApi.cancelOrder).mockRejectedValue({
      status: 409,
      body: { error: 'account offline', code: 'account_offline' },
    })
    const wrapper = mountDialog()

    await bodyDom().find('[data-test="cancel-order-submit"]').trigger('click')
    await flushPromises()

    const error = bodyDom().find('[data-test="cancel-order-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('交易账户未就绪')
    // 退出等待态：按钮回到可点（失败不是「已发出」）
    expect(bodyDom().find('[data-test="cancel-order-submit"]').attributes('disabled')).toBeUndefined()
    wrapper.unmount()
  })

  it('撤单请求挂死时由请求超时复位（#572）：按钮不会永久禁用', async () => {
    vi.useFakeTimers()
    // 网络层黑洞：fetch 永不 settle（_previous_#556 的缺陷形态）
    vi.mocked(tdApi.cancelOrder).mockRejectedValue(
      new ApiTimeoutError(API_TIMEOUT_MS),
    )
    const wrapper = mountDialog()

    await bodyDom().find('[data-test="cancel-order-submit"]').trigger('click')
    await flushPromises()
    await vi.advanceTimersByTimeAsync(10)
    await nextTick()

    // 请求失败（超时）→ submitting 复位 → 按钮恢复可点
    const submit = bodyDom().find('[data-test="cancel-order-submit"]')
    expect(submit.attributes('disabled')).toBeUndefined()
    expect(bodyDom().find('[data-test="cancel-order-error"]').exists()).toBe(true)
    // **超时必须说「结果不明」，不能说「失败」**（#572 / 契约 webui-ws §5 第 18 条）：
    // 请求可能已被柜台受理，说成失败会让操作者再撤/再下一笔。
    const text = bodyDom().find('[data-test="cancel-order-error"]').text()
    expect(text).toContain('账上状态不确定')
    expect(text).not.toContain('失败')
    wrapper.unmount()
  })

  it('请求成功后按 order_id 设 pending：超时前一直等待，超时后提示未确认并退出等待态', async () => {
    vi.useFakeTimers()
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 7 }))

    await bodyDom().find('[data-test="cancel-order-submit"]').trigger('click')
    await flushPromises()

    // 已发出、等回报：等待态持续（不是发完就完——撤单结果只能靠回报）
    expect(bodyDom().find('[data-test="cancel-order-waiting"]').exists()).toBe(true)

    await vi.advanceTimersByTimeAsync(ORDER_CANCEL_REPORT_TIMEOUT_MS)
    await nextTick()

    const timeout = bodyDom().find('[data-test="cancel-order-timeout"]')
    expect(timeout.exists()).toBe(true)
    expect(timeout.text()).toContain('撤单未确认')
    // 不得说成失败（契约 webui-ws §5 第 18 条）
    expect(timeout.text()).not.toContain('失败')
    wrapper.unmount()
  })

  it('同 order_id 的回报转 Cancelled 时退出等待态（不轮询，只认推送）', async () => {
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 7, status: 'NotTraded' }))
    await bodyDom().find('[data-test="cancel-order-submit"]').trigger('click')
    await flushPromises()
    expect(bodyDom().find('[data-test="cancel-order-waiting"]').exists()).toBe(true)

    // 推送到达：整行改为已撤（父组件通过 prop 更新，store 是唯一数据源）
    await wrapper.setProps({ order: makeTdOrderRow({ order_id: 7, status: 'Cancelled' }) })
    await nextTick()

    expect(bodyDom().find('[data-test="cancel-order-waiting"]').exists()).toBe(false)
    // 状态转已撤后不再提供撤单入口，且原因随之更新
    expect(bodyDom().find('[data-test="cancel-order-submit"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="cancel-order-blocked"]').text()).toContain('已撤单')
    wrapper.unmount()
  })

  it('同一 order_id 的中间状态回报不退出等待态（撤单还没生效）', async () => {
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 7, status: 'NotTraded', seq: 1 }))
    await bodyDom().find('[data-test="cancel-order-submit"]').trigger('click')
    await flushPromises()

    // 同一笔单的另一种可撤状态（部分成交）：撤单仍在途，不能提前退出等待
    await wrapper.setProps({ order: makeTdOrderRow({ order_id: 7, status: 'PartTraded', volume_traded: 1, seq: 2 }) })
    await nextTick()

    expect(bodyDom().find('[data-test="cancel-order-waiting"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it.each(['AllTraded', 'Rejected', 'Unknown', 'Cancelled', 'PartTradedCancelled'] as const)(
    '撤单在途时该单转 %s（已无未成交余量）→ 退出等待态，不给误导性的「未确认」',
    async (status) => {
      vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
      const wrapper = mountDialog(makeTdOrderRow({ order_id: 7, status: 'NotTraded', seq: 1 }))
      await bodyDom().find('[data-test="cancel-order-submit"]').trigger('click')
      await flushPromises()
      expect(bodyDom().find('[data-test="cancel-order-waiting"]').exists()).toBe(true)

      await wrapper.setProps({
        order: makeTdOrderRow({ order_id: 7, status, volume_traded: 3, seq: 2 }),
      })
      await nextTick()

      expect(bodyDom().find('[data-test="cancel-order-waiting"]').exists()).toBe(false)
      wrapper.unmount()
    },
  )

  it('换单（父组件切到另一笔委托）时重置等待态，不会把上一笔的状态挂到新单上', async () => {
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 7, status: 'NotTraded' }))
    await bodyDom().find('[data-test="cancel-order-submit"]').trigger('click')
    await flushPromises()
    expect(bodyDom().find('[data-test="cancel-order-waiting"]').exists()).toBe(true)

    await wrapper.setProps({ order: makeTdOrderRow({ order_id: 8, status: 'NotTraded' }) })
    await nextTick()

    expect(bodyDom().find('[data-test="cancel-order-waiting"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="cancel-order-submit"]').attributes('disabled')).toBeUndefined()
    wrapper.unmount()
  })

  it('关闭对话框后父组件把 order 置 null 时释放滚动锁与浮层注册（不回归模态语义）', async () => {
    const wrapper = mountDialog()
    await nextTick()
    expect(document.body.style.overflow).toBe('hidden')

    await bodyDom().find('[data-test="cancel-order-close"]').trigger('click')
    await flushPromises()
    expect(wrapper.emitted('close')).toHaveLength(1)

    // 关闭由父组件执行（受控组件：本组件只发信号，不自己改 prop）
    await wrapper.setProps({ order: null })
    await nextTick()

    expect(document.body.style.overflow).toBe('')
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)

    wrapper.unmount()
    expect(overlayStackDepth()).toBe(0)
  })
})
