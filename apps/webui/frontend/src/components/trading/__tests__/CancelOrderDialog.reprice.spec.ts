import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { DOMWrapper, mount, flushPromises } from '@vue/test-utils'
import { nextTick } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import CancelOrderDialog from '../CancelOrderDialog.vue'
import { ORDER_CANCEL_REPORT_TIMEOUT_MS } from '@/composables/orderCancel'
import { resetOverlayStackForTest } from '@/composables/overlayStack'
import { tdApi } from '@/api/td'
import { notifyOrderTicketReport } from '@/composables/useOrderTicket'
import { ORDER_TICKET_REPORT_TIMEOUT_MS } from '@/composables/orderTicket'
import { makeTdOrderRow } from '@/test-utils/tdOrderRow'
import type { TdOrderRow } from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: { cancelOrder: vi.fn(), placeOrder: vi.fn() },
}))

/** Modal 已 Teleport 到 body（#1119）：对话框内元素不在 wrapper 内，统一从 document.body 查 */
const bodyDom = () => new DOMWrapper(document.body)

function mountDialog(order: TdOrderRow | null = makeTdOrderRow()) {
  return mount(CancelOrderDialog, {
    props: { order },
    attachTo: document.body,
  })
}

/** 填入新价格并点击「撤单并重报」 */
async function repriceWith(price = '3600.5'): Promise<void> {
  await bodyDom().find('[data-test="reprice-price"]').setValue(price)
  await bodyDom().find('[data-test="reprice-submit"]').trigger('click')
  await flushPromises()
}

describe('CancelOrderDialog · 改价入口（#557 票面 AC：只有未成交/部分成交可改价）', () => {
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

  it.each(['NotTraded', 'PartTraded'] as const)('%s：提供新价格输入与「撤单并重报」', (status) => {
    const wrapper = mountDialog(makeTdOrderRow({ status }))
    expect(bodyDom().find('[data-test="reprice-price"]').exists()).toBe(true)
    const submit = bodyDom().find('[data-test="reprice-submit"]')
    expect(submit.exists()).toBe(true)
    expect(submit.text()).toContain('撤单并重报')
    expect(submit.attributes('disabled')).toBeUndefined()
    wrapper.unmount()
  })

  it.each(['Submitting', 'AllTraded', 'Cancelled', 'Rejected', 'PartTradedCancelled', 'Unknown'] as const)(
    '%s：不提供改价入口',
    (status) => {
      const wrapper = mountDialog(makeTdOrderRow({ status }))
      expect(bodyDom().find('[data-test="reprice-price"]').exists()).toBe(false)
      expect(bodyDom().find('[data-test="reprice-submit"]').exists()).toBe(false)
      wrapper.unmount()
    },
  )

  it('Submitting：能撤但还不能改价，单独说明为什么（其余不可撤状态由撤单原因覆盖）', () => {
    const submitting = mountDialog(makeTdOrderRow({ status: 'Submitting' }))
    // 可撤（有撤单按钮）+ 不可改价（有单独说明）
    expect(bodyDom().find('[data-test="cancel-order-submit"]').exists()).toBe(true)
    const blocked = bodyDom().find('[data-test="reprice-blocked"]')
    expect(blocked.exists()).toBe(true)
    expect(blocked.text()).toContain('尚无回报')
    submitting.unmount()

    // 已全部成交：撤单原因已涵盖（改价第一步就是撤单），不再重复一条
    const allTraded = mountDialog(makeTdOrderRow({ status: 'AllTraded', volume_traded: 3 }))
    expect(bodyDom().find('[data-test="reprice-blocked"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="cancel-order-blocked"]').text()).toContain('已全部成交')
    allTraded.unmount()
  })

  it('外部单与本地单一视同仁（#788）：挂单状态照常提供改价入口', () => {
    const wrapper = mountDialog(makeTdOrderRow({ strategy_id: '/external' }))
    expect(bodyDom().find('[data-test="reprice-price"]').exists()).toBe(true)
    expect(bodyDom().find('[data-test="reprice-submit"]').exists()).toBe(true)
    expect(bodyDom().find('[data-test="cancel-order-blocked"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('余量为 0 的部分成交行不提供改价（竞态结果，无可重报数量）', () => {
    const wrapper = mountDialog(makeTdOrderRow({ status: 'PartTraded', volume: 2, volume_traded: 2 }))
    expect(bodyDom().find('[data-test="reprice-submit"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="reprice-blocked"]').text()).toContain('无可重报余量')
    wrapper.unmount()
  })

  it('展示可重报的未成交余量（不是原始委托量）', () => {
    const wrapper = mountDialog(makeTdOrderRow({ volume: 5, volume_traded: 2 }))
    expect(bodyDom().find('[data-test="reprice-remaining"]').text()).toContain('3')
    wrapper.unmount()
  })
})

describe('CancelOrderDialog · 改价串行编排（#557 状态图逐条）', () => {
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

  it('新价格为空时阻止提交（不发撤单请求）', async () => {
    const wrapper = mountDialog()
    await repriceWith('   ')

    expect(tdApi.cancelOrder).not.toHaveBeenCalled()
    expect(bodyDom().find('[data-test="reprice-validation"]').text()).toContain('请填写新价格')
    wrapper.unmount()
  })

  it('新价格非法时阻止提交（不做静默纠正）', async () => {
    const wrapper = mountDialog()
    await repriceWith('1e3')

    expect(tdApi.cancelOrder).not.toHaveBeenCalled()
    expect(bodyDom().find('[data-test="reprice-validation"]').text()).toContain('格式不正确')
    wrapper.unmount()
  })

  it('成功路径：先撤单 → 收到已撤终态后才按余量报新单 → 展示新委托编号', async () => {
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    vi.mocked(tdApi.placeOrder).mockResolvedValue({ ok: true, order_id: 88 })
    const original = makeTdOrderRow({
      order_id: 42,
      status: 'PartTraded',
      volume: 5,
      volume_traded: 2,
      instrument_id: 'rb2601',
      direction: 'Long',
      position_effect: 'Open',
      strategy_id: 'stg_demo',
      account_id: 'acc_a',
    })
    const wrapper = mountDialog(original)

    await repriceWith('3600.5')

    // 撤单阶段：只发了撤单，还没有新单
    expect(tdApi.cancelOrder).toHaveBeenCalledWith(42, { account_id: 'acc_a' })
    expect(tdApi.placeOrder).not.toHaveBeenCalled()
    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('撤单')

    // 收到已撤终态（既有推送，不轮询）：同一笔单的字段除状态外不变
    await wrapper.setProps({ order: { ...original, status: 'Cancelled' } })
    await flushPromises()

    // 新单：其余字段沿用原委托，只有价格新填、手数为余量 3
    expect(tdApi.placeOrder).toHaveBeenCalledWith({
      account_id: 'acc_a',
      instrument_id: 'rb2601',
      direction: 'Long',
      position_effect: 'Open',
      price: 3600.5,
      volume: 3,
      strategy_id: 'stg_demo',
    })
    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('88')
    wrapper.unmount()
  })

  it('外部单改价：重报以显式空串携带原归属（服务端归一为 /external；#788 AC / #1309）', async () => {
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    vi.mocked(tdApi.placeOrder).mockResolvedValue({ ok: true, order_id: 88 })
    const external = makeTdOrderRow({
      order_id: 42,
      status: 'PartTraded',
      volume: 5,
      volume_traded: 2,
      strategy_id: '/external',
    })
    const wrapper = mountDialog(external)

    await repriceWith('3600.5')
    await wrapper.setProps({ order: { ...external, status: 'Cancelled' } })
    await flushPromises()

    expect(tdApi.placeOrder).toHaveBeenCalledWith(expect.objectContaining({
      strategy_id: '',
      volume: 3,
      price: 3600.5,
    }))
    wrapper.unmount()
  })

  it('撤单超时：停在「撤单未确认」，**不自动重报**，并说明账上状态不确定', async () => {
    vi.useFakeTimers()
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    const wrapper = mountDialog()

    await repriceWith('3600.5')
    await vi.advanceTimersByTimeAsync(ORDER_CANCEL_REPORT_TIMEOUT_MS)
    await nextTick()

    const stage = bodyDom().find('[data-test="reprice-stage"]')
    expect(stage.text()).toContain('未确认')
    expect(stage.text()).toContain('未重报')
    expect(stage.text()).not.toContain('撤单失败')
    expect(tdApi.placeOrder).not.toHaveBeenCalled()
    wrapper.unmount()
  })

  it.each([undefined, 500, 502, 504])(
    '撤单请求失败但 HTTP 状态为 %s（无法确定帧是否已写出）→ 不编造「原委托还挂着」',
    async (status) => {
      vi.mocked(tdApi.cancelOrder).mockRejectedValue(
        status === undefined
          ? new Error('network down')
          : { status, body: { error: 'bad gateway' } },
      )
      const wrapper = mountDialog()

      await repriceWith('3600.5')

      const stage = bodyDom().find('[data-test="reprice-stage"]')
      expect(stage.text()).toContain('账上状态不确定')
      // 关键：不得断言原委托仍挂着（帧可能已经写出去，单可能已经撤掉）
      expect(stage.text()).not.toContain('仍按原价挂着')
      expect(tdApi.placeOrder).not.toHaveBeenCalled()
      wrapper.unmount()
    },
  )

  it('撤单被拒（HTTP 拒绝）：停在「撤单未成功、未重报」，并给出可读原因', async () => {
    vi.mocked(tdApi.cancelOrder).mockRejectedValue({
      status: 409,
      body: { error: 'account offline', code: 'account_offline' },
    })
    const wrapper = mountDialog()

    await repriceWith('3600.5')

    const stage = bodyDom().find('[data-test="reprice-stage"]')
    expect(stage.text()).toContain('撤单未成功')
    expect(stage.text()).toContain('未重报')
    expect(stage.text()).toContain('未就绪')
    expect(tdApi.placeOrder).not.toHaveBeenCalled()
    wrapper.unmount()
  })

  it.each([undefined, 500, 502, 504])(
    '下单请求失败但 HTTP 状态为 %s（结果不明）→ 不得断言余量没有挂出',
    async (status) => {
      vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
      vi.mocked(tdApi.placeOrder).mockRejectedValue(
        status === undefined
          ? new Error('network down')
          : { status, body: { error: 'bad gateway' } },
      )
      const wrapper = mountDialog(makeTdOrderRow({ order_id: 42, volume: 5, volume_traded: 2 }))

      await repriceWith('3600.5')
      await wrapper.setProps({ order: makeTdOrderRow({ order_id: 42, status: 'Cancelled' }) })
      await flushPromises()

      const stage = bodyDom().find('[data-test="reprice-stage"]')
      expect(stage.text()).toContain('账上状态不确定')
      // 新单可能真的挂着：「没有挂出」会让操作者再下一笔
      expect(stage.text()).not.toContain('没有挂出')
      expect(stage.text()).not.toContain('重报失败')
      wrapper.unmount()
    },
  )

  it('重报失败：停在「已撤销、重报失败」，与撤单被拒的文案不同', async () => {
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    vi.mocked(tdApi.placeOrder).mockRejectedValue({
      status: 503,
      body: { error: 'shm writer not available' },
    })
    const wrapper = mountDialog()

    await repriceWith('3600.5')
    await wrapper.setProps({ order: makeTdOrderRow({ order_id: 42, status: 'Cancelled' }) })
    await flushPromises()

    const stage = bodyDom().find('[data-test="reprice-stage"]')
    expect(stage.text()).toContain('已撤销')
    expect(stage.text()).toContain('重报失败')
    expect(stage.text()).toContain('通道')
    wrapper.unmount()
  })

  it('等撤单期间该单被成交吃掉（AllTraded）→ 不重报，说明已无余量', async () => {
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    const wrapper = mountDialog()

    await repriceWith('3600.5')
    await wrapper.setProps({
      order: makeTdOrderRow({ order_id: 42, status: 'AllTraded', volume: 3, volume_traded: 3 }),
    })
    await flushPromises()

    expect(tdApi.placeOrder).not.toHaveBeenCalled()
    // 断言到「被全部成交」而不只是「成交」——后者会被「未成交余量」这个词命中，等于没断言
    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('被全部成交')
    wrapper.unmount()
  })

  it.each(['Rejected', 'Unknown'] as const)(
    '等撤单期间该单转 %s → 不重报，且**不得**说成已被成交（对账事实不能编）',
    async (status) => {
      vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
      const wrapper = mountDialog()

      await repriceWith('3600.5')
      await wrapper.setProps({ order: makeTdOrderRow({ order_id: 42, status }) })
      await flushPromises()

      const stage = bodyDom().find('[data-test="reprice-stage"]')
      expect(tdApi.placeOrder).not.toHaveBeenCalled()
      expect(stage.text()).toContain('未重报')
      expect(stage.text()).not.toContain('成交')
      wrapper.unmount()
    },
  )

  it('超时之后迟到的已撤回报：升级成「已错过自动重报」，仍不重报', async () => {
    vi.useFakeTimers()
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 42, volume: 5, volume_traded: 2 }))

    await repriceWith('3600.5')
    await vi.advanceTimersByTimeAsync(ORDER_CANCEL_REPORT_TIMEOUT_MS)
    await nextTick()
    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('未确认')

    // 柜台回报终于到了：撤单其实成功了
    await wrapper.setProps({
      order: makeTdOrderRow({ order_id: 42, status: 'Cancelled', volume: 5, volume_traded: 2 }),
    })
    await flushPromises()

    const stage = bodyDom().find('[data-test="reprice-stage"]')
    expect(stage.text()).toContain('已错过自动重报')
    expect(stage.text()).toContain('3')
    // 超时不自动重报：新单从未发出
    expect(tdApi.placeOrder).not.toHaveBeenCalled()
    wrapper.unmount()
  })

  it('撤单请求一直不返回：超时照样裁定「未确认」，对话框不会卡在改价中', async () => {
    vi.useFakeTimers()
    // HTTP 永不 resolve —— 等待的是柜台终态，不是 HTTP 返回，因此超时必须独立生效
    vi.mocked(tdApi.cancelOrder).mockImplementation(() => new Promise<never>(() => {}))
    const wrapper = mountDialog()

    await repriceWith('3600.5')
    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('撤单')
    expect(bodyDom().find('[data-test="reprice-submit"]').attributes('disabled')).toBeDefined()

    await vi.advanceTimersByTimeAsync(ORDER_CANCEL_REPORT_TIMEOUT_MS)
    await nextTick()

    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('未确认')
    // 超时之后两个动作按钮都恢复可用（否则操作者被永久锁在一个不能重试的对话框里）。
    // 不能拿「关闭按钮还在」当证据：它只要对话框开着就一直渲染。
    expect(bodyDom().find('[data-test="reprice-submit"]').attributes('disabled')).toBeUndefined()
    expect(bodyDom().find('[data-test="cancel-order-submit"]').attributes('disabled')).toBeUndefined()
    expect(tdApi.placeOrder).not.toHaveBeenCalled()
    wrapper.unmount()
  })

  it('编排进行中按钮被禁用，重复点击不会再发一笔撤单', async () => {
    vi.mocked(tdApi.cancelOrder).mockImplementation(() => new Promise<never>(() => {}))
    const wrapper = mountDialog()

    await repriceWith('3600.5')

    const submit = bodyDom().find('[data-test="reprice-submit"]')
    expect(submit.attributes('disabled')).toBeDefined()
    // 普通撤单按钮同样被禁（同一笔单不能被两条路径同时动）
    expect(bodyDom().find('[data-test="cancel-order-submit"]').attributes('disabled')).toBeDefined()

    await submit.trigger('click')
    await flushPromises()
    expect(tdApi.cancelOrder).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('换单时清空改价状态（上一笔的编排不挂到新单上）', async () => {
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 42 }))

    await repriceWith('3600.5')
    expect(bodyDom().find('[data-test="reprice-stage"]').exists()).toBe(true)

    await wrapper.setProps({ order: makeTdOrderRow({ order_id: 43 }) })
    await nextTick()

    expect(bodyDom().find('[data-test="reprice-stage"]').exists()).toBe(false)
    expect((bodyDom().find('[data-test="reprice-price"]').element as HTMLInputElement).value).toBe('')
    wrapper.unmount()
  })

  it('撤单请求返回时已换单：不把这次撤单当成新单的编排（不设超时、不推进阶段）', async () => {
    let resolveCancel: (value: { ok: boolean }) => void = () => {}
    vi.mocked(tdApi.cancelOrder).mockImplementation(() => new Promise((resolve) => {
      resolveCancel = resolve
    }))
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 42 }))

    await repriceWith('3600.5')
    // 换到另一笔单，然后旧请求才返回
    await wrapper.setProps({ order: makeTdOrderRow({ order_id: 43 }) })
    await nextTick()
    resolveCancel({ ok: true })
    await flushPromises()

    expect(bodyDom().find('[data-test="reprice-stage"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('重报请求返回时已换单：新单编号不挂到另一笔委托的对话框上', async () => {
    let resolvePlace: (value: { ok: boolean; order_id: number }) => void = () => {}
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    vi.mocked(tdApi.placeOrder).mockImplementation(() => new Promise((resolve) => {
      resolvePlace = resolve
    }))
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 42 }))

    await repriceWith('3600.5')
    await wrapper.setProps({ order: makeTdOrderRow({ order_id: 42, status: 'Cancelled' }) })
    await flushPromises()
    expect(tdApi.placeOrder).toHaveBeenCalledTimes(1)

    await wrapper.setProps({ order: makeTdOrderRow({ order_id: 43 }) })
    await nextTick()
    resolvePlace({ ok: true, order_id: 88 })
    await flushPromises()

    expect(bodyDom().find('[data-test="reprice-stage"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('新单被柜台拒绝：用新委托编号提示拒单，不把 remark 拼进对话框（ADR 0098 / #1311）', async () => {
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    vi.mocked(tdApi.placeOrder).mockResolvedValue({ ok: true, order_id: 88 })
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 42, volume: 5, volume_traded: 2 }))

    await repriceWith('3600.5')
    await wrapper.setProps({ order: makeTdOrderRow({ order_id: 42, status: 'Cancelled' }) })
    await flushPromises()
    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('88')

    // 新单自己的拒单回报（契约 webui-ws §5 第 17 条：按新 order_id 关联）。
    // 走 `td_order_report` 分发而不是 props——对话框的 order prop 指向**原委托**。
    notifyOrderTicketReport(makeTdOrderRow({
      order_id: 88,
      status: 'Rejected',
      remark: '平今仓位不足',
    }))
    await flushPromises()

    const stage = bodyDom().find('[data-test="reprice-stage"]')
    expect(stage.text()).toContain('88')
    expect(stage.text()).toContain('新单')
    expect(stage.text()).toContain('被拒')
    // 失败原因只来自 NOTIFY_UI（消息中心），前端不再从 ORDER_REPORT 的 remark 现拼提示
    expect(stage.text()).not.toContain('平今仓位不足')
    wrapper.unmount()
  })

  it('重试同一笔委托：上一轮迟到的失败不得清掉本轮守卫、也不得改判本轮状态', async () => {
    vi.useFakeTimers()
    // 第一轮：撤单请求悬着，直到超时
    let resolveFirst: (v: { ok: boolean }) => void = () => {}
    vi.mocked(tdApi.cancelOrder).mockImplementationOnce(() => new Promise((resolve) => {
      resolveFirst = resolve
    }))
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 42 }))

    await repriceWith('3600.5')
    await vi.advanceTimersByTimeAsync(ORDER_CANCEL_REPORT_TIMEOUT_MS)
    await nextTick()
    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('未确认')
    expect(bodyDom().find('[data-test="reprice-submit"]').attributes('disabled')).toBeUndefined()

    // 第二轮：同一笔委托重试，本轮撤单悬着
    vi.mocked(tdApi.cancelOrder).mockImplementationOnce(() => new Promise<never>(() => {}))
    await bodyDom().find('[data-test="reprice-submit"]').trigger('click')
    await flushPromises()
    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('正在撤单')

    // 第一轮的请求这时才失败返回：不得把第二轮的守卫清掉、也不得改判第二轮
    resolveFirst({ ok: true })
    await flushPromises()
    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('正在撤单')

    // 第二轮的守卫仍在：超时照样能收口
    await vi.advanceTimersByTimeAsync(ORDER_CANCEL_REPORT_TIMEOUT_MS)
    await nextTick()
    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('未确认')
    wrapper.unmount()
  })

  it('下单请求一直不返回：重报阶段也有超时兜底，不会永久禁用按钮', async () => {
    vi.useFakeTimers()
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    // placeOrder 永不 resolve
    vi.mocked(tdApi.placeOrder).mockImplementation(() => new Promise<never>(() => {}))
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 42 }))

    await repriceWith('3600.5')
    await wrapper.setProps({ order: makeTdOrderRow({ order_id: 42, status: 'Cancelled' }) })
    await flushPromises()
    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('重报')

    await vi.advanceTimersByTimeAsync(ORDER_TICKET_REPORT_TIMEOUT_MS)
    await nextTick()

    // 收口（不是永久「正在重报」），且**不得**说成重报失败：请求可能已写入事件通道，
    // 柜台可能真有一笔新单挂着（契约 webui-ws §5 第 17/19 条）
    const stage = bodyDom().find('[data-test="reprice-stage"]')
    expect(stage.text()).not.toContain('正在按余量重报')
    expect(stage.text()).toContain('账上状态不确定')
    expect(stage.text()).not.toContain('余量 0 手')
    expect(stage.text()).not.toContain('重报失败')
    wrapper.unmount()
  })

  it('撤单响应在已转已撤之后才失败：不得清掉重报守卫（否则永久卡在「正在重报」）', async () => {
    vi.useFakeTimers()
    let rejectCancel: (e: unknown) => void = () => {}
    vi.mocked(tdApi.cancelOrder).mockImplementation(() => new Promise((_resolve, reject) => {
      rejectCancel = reject
    }))
    // 下单请求悬着，靠超时收口
    vi.mocked(tdApi.placeOrder).mockImplementation(() => new Promise<never>(() => {}))
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 42, volume: 5, volume_traded: 2 }))

    await bodyDom().find('[data-test="reprice-price"]').setValue('3600.5')
    await bodyDom().find('[data-test="reprice-submit"]').trigger('click')
    await nextTick()

    // 撤单推送先到：阶段推进到重报，重报守卫此时武装
    await wrapper.setProps({ order: makeTdOrderRow({ order_id: 42, status: 'Cancelled' }) })
    await flushPromises()
    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('重报')

    // 撤单的 HTTP 这时才失败返回——它只对撤单阶段有意义，不能动重报的守卫
    rejectCancel({ status: 503, body: { error: 'shm write failed' } })
    await flushPromises()

    // 守卫仍在：超时照样收口，按钮不会永久禁用
    await vi.advanceTimersByTimeAsync(ORDER_TICKET_REPORT_TIMEOUT_MS)
    await nextTick()
    const stage = bodyDom().find('[data-test="reprice-stage"]')
    expect(stage.text()).not.toContain('正在按余量重报')
    wrapper.unmount()
  })

  it('下单请求超时之后才成功返回：新委托编号仍要补上（新单确实存在）', async () => {
    vi.useFakeTimers()
    let resolvePlace: (v: { ok: boolean; order_id: number }) => void = () => {}
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    vi.mocked(tdApi.placeOrder).mockImplementation(() => new Promise((resolve) => {
      resolvePlace = resolve
    }))
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 42 }))

    await repriceWith('3600.5')
    await wrapper.setProps({ order: makeTdOrderRow({ order_id: 42, status: 'Cancelled' }) })
    await flushPromises()
    await vi.advanceTimersByTimeAsync(ORDER_TICKET_REPORT_TIMEOUT_MS)
    await nextTick()
    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('不确定')

    // 请求其实被受理了
    resolvePlace({ ok: true, order_id: 88 })
    await flushPromises()

    const stage = bodyDom().find('[data-test="reprice-stage"]')
    expect(stage.text()).toContain('88')
    wrapper.unmount()
  })

  it('新单回报迟迟不来：超时提示未确认，不得说成下单失败，也不得永远停在「已提交」', async () => {
    vi.useFakeTimers()
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    vi.mocked(tdApi.placeOrder).mockResolvedValue({ ok: true, order_id: 88 })
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 42 }))

    await repriceWith('3600.5')
    await wrapper.setProps({ order: makeTdOrderRow({ order_id: 42, status: 'Cancelled' }) })
    await flushPromises()
    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('88')

    await vi.advanceTimersByTimeAsync(ORDER_TICKET_REPORT_TIMEOUT_MS)
    await nextTick()

    const stage = bodyDom().find('[data-test="reprice-stage"]')
    expect(stage.text()).toContain('回报未到')
    // 契约 webui-ws §5 第 17 条：超时只提示未确认，不得判定下单失败
    expect(stage.text()).not.toContain('失败')
    wrapper.unmount()
  })

  it('新单回报在超时之后才是拒单：仍改判为拒单（迟到的结果不丢）', async () => {
    vi.useFakeTimers()
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    vi.mocked(tdApi.placeOrder).mockResolvedValue({ ok: true, order_id: 88 })
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 42 }))

    await repriceWith('3600.5')
    await wrapper.setProps({ order: makeTdOrderRow({ order_id: 42, status: 'Cancelled' }) })
    await flushPromises()
    await vi.advanceTimersByTimeAsync(ORDER_TICKET_REPORT_TIMEOUT_MS)
    await nextTick()
    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('回报未到')

    notifyOrderTicketReport(makeTdOrderRow({
      order_id: 88,
      status: 'Rejected',
      remark: '资金不足',
    }))
    await flushPromises()

    const stage = bodyDom().find('[data-test="reprice-stage"]')
    expect(stage.text()).toContain('88')
    expect(stage.text()).toContain('被拒')
    expect(stage.text()).not.toContain('资金不足')
    wrapper.unmount()
  })

  it('超时之后才到的拒单回报：仍须改判为拒单（面板不能一直说「回报未到」）', async () => {
    vi.useFakeTimers()
    vi.mocked(tdApi.cancelOrder).mockResolvedValue({ ok: true })
    vi.mocked(tdApi.placeOrder).mockResolvedValue({ ok: true, order_id: 88 })
    const wrapper = mountDialog(makeTdOrderRow({ order_id: 42 }))

    await repriceWith('3600.5')
    await wrapper.setProps({ order: makeTdOrderRow({ order_id: 42, status: 'Cancelled' }) })
    await flushPromises()
    await vi.advanceTimersByTimeAsync(ORDER_TICKET_REPORT_TIMEOUT_MS)
    await nextTick()
    expect(bodyDom().find('[data-test="reprice-stage"]').text()).toContain('回报未到')

    notifyOrderTicketReport(makeTdOrderRow({
      order_id: 88,
      status: 'Rejected',
      remark: '资金不足',
    }))
    await flushPromises()

    const stage = bodyDom().find('[data-test="reprice-stage"]')
    expect(stage.text()).toContain('88')
    expect(stage.text()).toContain('被拒')
    expect(stage.text()).not.toContain('资金不足')
    wrapper.unmount()
  })

  it('改价进行中普通撤单按钮也被禁用（同一笔单不能走两条路径）', async () => {
    vi.mocked(tdApi.cancelOrder).mockImplementation(() => new Promise<never>(() => {}))
    const wrapper = mountDialog()

    await repriceWith('3600.5')

    const cancelSubmit = bodyDom().find('[data-test="cancel-order-submit"]')
    expect(cancelSubmit.exists()).toBe(true)
    expect(cancelSubmit.attributes('disabled')).toBeDefined()
    wrapper.unmount()
  })
})
