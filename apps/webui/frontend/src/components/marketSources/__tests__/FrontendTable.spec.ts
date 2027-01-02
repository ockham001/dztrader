import { describe, it, expect, vi, beforeEach } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import FrontendTable from '../FrontendTable.vue'
import { useMarketSourcesStore } from '@/stores/marketSources'
import { makeSource } from '@/composables/marketSourceView'
import type { MarketSourceView } from '@/stores/marketSources'
import type { BrokerEntry } from '@/types/api'

// 最小 stub: Icon（占位 span）; Modal（模拟 v-if="open", 渲染 body + footer slot）
const stubs = {
  Icon: { template: '<span class="icon" />' },
  Modal: { props: ['open'], template: '<div v-if="open"><slot /><slot name="footer" /></div>' },
}

const broker: BrokerEntry = {
  name: 'A券商',
  broker_id: '0001',
  account_id: 'u1',
  password: '****',
  product_info: '',
  frontends: [
    { address: 'tcp://1.2.3.4:10211', label: '电信', enabled: true },
    { address: 'tcp://5.6.7.8:10211', label: '联通', enabled: false },
  ],
}

// patch 用 Partial<MarketSourceView> 保证 makeSource(Partial) 参数类型兼容（type-check 门禁）
function sourceWith(patch: Partial<MarketSourceView> = {}) {
  return makeSource({
    id: 1,
    source_type: 'CTP',
    source_name: 'dzmd_ctp',
    display_name: 'CTP',
    brokers: [broker],
    selectedBrokerId: null,
    process_state: 'Running',  // 运行+未登录 → isStateIdle=true, 删除可用
    ...patch,
  })
}

describe('FrontendTable', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    localStorage.clear()
  })

  it('每行渲染一个垃圾桶图标删除按钮, 默认无 spinner', () => {
    const src = sourceWith()
    const w = mount(FrontendTable, { props: { source: src, broker }, global: { stubs } })
    expect(w.findAll('button.ds-btn--danger-icon')).toHaveLength(2)
    expect(w.findAll('.ds-btn__spinner')).toHaveLength(0)
  })

  it('点击删除按钮打开二次确认 Modal（含地址文案）', async () => {
    const src = sourceWith()
    const w = mount(FrontendTable, { props: { source: src, broker }, global: { stubs } })
    await w.findAll('button.ds-btn--danger-icon')[0].trigger('click')
    expect(w.text()).toContain('确认删除前置地址')
    expect(w.text()).toContain('tcp://1.2.3.4:10211')
  })

  it('frontendRemovePending 时按钮 disabled 且图标位变 spinner', () => {
    const src = sourceWith({ frontendRemovePending: true })
    const w = mount(FrontendTable, { props: { source: src, broker }, global: { stubs } })
    const btn = w.findAll('button.ds-btn--danger-icon')[0]
    expect((btn.element as HTMLButtonElement).disabled).toBe(true)
    expect(btn.find('.ds-btn__spinner').exists()).toBe(true)
  })

  it('确认删除后下发 removeFrontend 并关闭 Modal', async () => {
    const store = useMarketSourcesStore()
    const spy = vi.spyOn(store, 'removeFrontend').mockResolvedValue()
    const src = sourceWith()
    const w = mount(FrontendTable, { props: { source: src, broker }, global: { stubs } })

    await w.findAll('button.ds-btn--danger-icon')[0].trigger('click')
    await w.findAll('button').find(b => b.text() === '删除')!.trigger('click')
    await flushPromises()

    expect(spy).toHaveBeenCalledWith(1, 'A券商', 'tcp://1.2.3.4:10211')
    expect(w.text()).not.toContain('确认删除前置地址')
  })

  it('勾选/取消启用前置下发 setFrontendEnabled（含地址与原值）', async () => {
    const store = useMarketSourcesStore()
    const spy = vi.spyOn(store, 'setFrontendEnabled').mockResolvedValue()
    const src = sourceWith()
    const w = mount(FrontendTable, { props: { source: src, broker }, global: { stubs } })

    const boxes = w.findAll('input[type="checkbox"]')
    await boxes[0].setValue(false)
    expect(spy).toHaveBeenCalledWith(1, 'A券商', 'tcp://1.2.3.4:10211', false)

    await boxes[1].setValue(true)
    expect(spy).toHaveBeenLastCalledWith(1, 'A券商', 'tcp://5.6.7.8:10211', true)
  })

  // #1377：服务端驱动复选框走 SyncCheckbox 非乐观契约（等待镜像确认，不先翻视觉状态）
  it('非乐观：点击后 DOM checked 立即回镜像值，镜像更新后才翻转', async () => {
    const store = useMarketSourcesStore()
    const spy = vi.spyOn(store, 'setFrontendEnabled').mockResolvedValue()
    const w = mount(FrontendTable, { props: { source: sourceWith(), broker }, global: { stubs } })
    const box = w.find('input[aria-label="启用前置 tcp://1.2.3.4:10211"]')
    expect((box.element as HTMLInputElement).checked).toBe(true)

    await box.setValue(false)
    // 父组件镜像未更新前：原生 checkbox 被回滚到镜像值
    expect((box.element as HTMLInputElement).checked).toBe(true)
    expect(spy).toHaveBeenCalledWith(1, 'A券商', 'tcp://1.2.3.4:10211', false)

    // 镜像更新（WS 回推）后才真正翻转
    await w.setProps({
      broker: {
        ...broker,
        frontends: [
          { address: 'tcp://1.2.3.4:10211', label: '电信', enabled: false },
          broker.frontends[1],
        ],
      },
    })
    expect((box.element as HTMLInputElement).checked).toBe(false)
  })

  it('pending：根 label 带 ds-check--pending 且 input 禁用（等待态 spinner）', () => {
    const src = sourceWith({ frontendTogglePending: true })
    const w = mount(FrontendTable, { props: { source: src, broker }, global: { stubs } })
    const input = w.find('input[aria-label="启用前置 tcp://1.2.3.4:10211"]')
      .element as HTMLInputElement
    const label = input.closest('label')
    expect(label?.classList.contains('ds-check--pending')).toBe(true)
    expect(label?.classList.contains('ds-check--dense')).toBe(true)
    expect(label?.classList.contains('front-table__check')).toBe(true)
    expect(input.disabled).toBe(true)
  })

  it('失败/超时保持原值：请求未确认镜像不变、DOM 保持原值且无 pending 残留', async () => {
    // store 的 runOp 在内部捕获失败（界面只看到镜像未更新）；这里模拟「请求已结束但镜像不变」
    const store = useMarketSourcesStore()
    vi.spyOn(store, 'setFrontendEnabled').mockResolvedValue()
    const w = mount(FrontendTable, { props: { source: sourceWith(), broker }, global: { stubs } })
    const box = w.find('input[aria-label="启用前置 tcp://1.2.3.4:10211"]')

    await box.setValue(false)
    await flushPromises()

    expect((box.element as HTMLInputElement).checked).toBe(true)
    expect(box.element.closest('label')?.classList.contains('ds-check--pending')).toBe(false)
  })

  it('地址失焦且值改变时下发 editFrontend', async () => {
    const store = useMarketSourcesStore()
    const spy = vi.spyOn(store, 'editFrontend').mockResolvedValue()
    const src = sourceWith()
    const w = mount(FrontendTable, { props: { source: src, broker }, global: { stubs } })

    const address = w.findAll('.fe-address-input input')[0]
    await address.setValue('tcp://1.2.3.4:10212')
    await address.trigger('blur')

    expect(spy).toHaveBeenCalledWith(
      1, 'A券商', 'tcp://1.2.3.4:10211', 'tcp://1.2.3.4:10212',
    )
  })

  it('地址失焦但值未改变时不下发 editFrontend', async () => {
    const store = useMarketSourcesStore()
    const spy = vi.spyOn(store, 'editFrontend').mockResolvedValue()
    const src = sourceWith()
    const w = mount(FrontendTable, { props: { source: src, broker }, global: { stubs } })

    const address = w.findAll('.fe-address-input input')[0]
    await address.setValue('tcp://1.2.3.4:10211')
    await address.trigger('blur')

    expect(spy).not.toHaveBeenCalled()
  })

  it('添加前置：地址必填，成功后下发并关闭 Modal', async () => {
    const store = useMarketSourcesStore()
    const spy = vi.spyOn(store, 'addFrontend').mockResolvedValue()
    const src = sourceWith()
    const w = mount(FrontendTable, { props: { source: src, broker }, global: { stubs } })

    await w.findAll('button').find(b => b.text() === '添加前置')!.trigger('click')
    const address = w.find('input[placeholder*="tcp://"]')
    expect(address.exists()).toBe(true)
    expect(w.findAll('button').find(b => b.text() === '添加')!.attributes('disabled')).toBeDefined()

    await address.setValue('tcp://9.9.9.9:10211')
    await w.find('input[placeholder*="电信线路"]').setValue('备用')
    await w.findAll('button').find(b => b.text() === '添加')!.trigger('click')
    await flushPromises()

    expect(spy).toHaveBeenCalledWith(1, 'A券商', 'tcp://9.9.9.9:10211', '备用')
    expect(w.find('input[placeholder*="tcp://"]').exists()).toBe(false)
  })
})

// #1179：行情源前置表接入共享列宽引擎（S2 接缝：DOM / inline style / aria / title / localStorage；
// 真实像素布局由 L1 浏览器取证，jsdom 只按确定性估算（ASCII 8px、非 ASCII 13px）断言）。
describe('FrontendTable · 列宽接入共享列宽引擎（#1179）', () => {
  const STATE_KEY = 'dztrader:table-column-state:v1'
  const PAGE = 'market-sources:frontends'
  const LONG_LABEL = 'x'.repeat(90)

  function mountTable(entry: BrokerEntry = broker) {
    return mount(FrontendTable, { props: { source: sourceWith(), broker: entry }, global: { stubs } })
  }

  function headWidths(w: ReturnType<typeof mountTable>): string[] {
    return w.findAll('thead th').map(th => (th.element as HTMLElement).style.width)
  }

  function rowWidths(w: ReturnType<typeof mountTable>, rowIndex = 0): string[] {
    return w.findAll('tbody tr')[rowIndex]
      .findAll('td')
      .map(td => (td.element as HTMLElement).style.width)
  }

  function storedWidths(): Record<string, number> | undefined {
    const raw = localStorage.getItem(STATE_KEY)
    if (raw === null) return undefined
    const map = JSON.parse(raw) as Record<string, { widths?: Record<string, number> }>
    return map[PAGE]?.widths
  }

  beforeEach(() => {
    setActivePinia(createPinia())
    localStorage.clear()
  })

  it('默认自适应宽度：启用 60 / 地址 280（minWidth 260 + 20）/ 标签 64（表头/行 26 + 20 = 46，夹下限）/ 操作 90', () => {
    const w = mountTable()
    // 表头与数据格同源
    expect(headWidths(w)).toEqual(['60px', '280px', '64px', '90px'])
    expect(rowWidths(w)).toEqual(['60px', '280px', '64px', '90px'])
    // 共享手柄 aria-valuenow 与列宽同源
    expect(w.find('[data-test="front-table-resize-address"]').attributes('aria-valuenow')).toBe('280')
    expect(w.find('[data-test="front-table-resize-label"]').attributes('aria-valuenow')).toBe('64')
  })

  it('固定列（启用 60 / 操作 90）无手柄、不包文本容器；控件列地址不被压扁（≥ 280）', () => {
    const w = mountTable()
    const ths = w.findAll('thead th')
    expect(ths[0].find('[role="separator"]').exists()).toBe(false)
    expect(ths[0].find('.ds-table__cell-text').exists()).toBe(false)
    expect(ths[3].find('[role="separator"]').exists()).toBe(false)
    expect(ths[3].find('.ds-table__cell-text').exists()).toBe(false)
    expect(ths[1].find('[role="separator"]').exists()).toBe(true)
    expect(ths[2].find('[role="separator"]').exists()).toBe(true)

    // 地址输入控件列：保持原样、不包 TableTextCell，宽度 ≥ minWidth 260 + 20
    const addressTd = w.findAll('tbody tr')[0].findAll('td')[1]
    expect(addressTd.find('.fe-address-input').exists()).toBe(true)
    expect(addressTd.find('.ds-table__cell-text').exists()).toBe(false)
    expect(Number.parseFloat((addressTd.element as HTMLElement).style.width)).toBeGreaterThanOrEqual(280)
  })

  it('超 640 封顶 + title：长标签列 640px、该格 title 全文、内层 max-width 620px；短文本格无 title', () => {
    const longBroker: BrokerEntry = {
      ...broker,
      frontends: [
        { address: 'tcp://1.2.3.4:10211', label: LONG_LABEL, enabled: true },
        { address: 'tcp://5.6.7.8:10211', label: '电信', enabled: false },
      ],
    }
    const w = mountTable(longBroker)
    expect(headWidths(w)).toEqual(['60px', '280px', '640px', '90px'])
    expect(rowWidths(w)).toEqual(['60px', '280px', '640px', '90px'])

    const rows = w.findAll('tbody tr')
    const longTd = rows[0].findAll('td')[2]
    expect(longTd.attributes('title')).toBe(LONG_LABEL)
    expect((longTd.find('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('620px')
    // 短标签不截断 → 不挂 title
    expect(rows[1].findAll('td')[2].attributes('title')).toBeUndefined()
    // 控件列 / 固定列不挂 title
    expect(rows[0].findAll('td')[1].attributes('title')).toBeUndefined()
    expect(rows[0].findAll('td')[0].attributes('title')).toBeUndefined()
  })

  it('键盘 ArrowRight/ArrowLeft：±16px、aria-valuenow 与 td 同步、落盘当前页条、夹 64–1200、重挂载仍生效', async () => {
    const w = mountTable()
    const handle = w.find('[data-test="front-table-resize-label"]')

    await handle.trigger('keydown', { key: 'ArrowRight' })
    expect(handle.attributes('aria-valuenow')).toBe('80')
    expect(headWidths(w)).toEqual(['60px', '280px', '80px', '90px'])
    expect(rowWidths(w)).toEqual(['60px', '280px', '80px', '90px'])
    expect(storedWidths()).toEqual({ label: 80 })

    await handle.trigger('keydown', { key: 'ArrowLeft' })
    expect(handle.attributes('aria-valuenow')).toBe('64')
    expect(headWidths(w)[2]).toBe('64px')
    expect(storedWidths()).toEqual({ label: 64 })

    // 连续触发夹 64–1200
    for (let i = 0; i < 10; i += 1) await handle.trigger('keydown', { key: 'ArrowLeft' })
    expect(handle.attributes('aria-valuenow')).toBe('64')
    expect(storedWidths()).toEqual({ label: 64 })
    for (let i = 0; i < 80; i += 1) await handle.trigger('keydown', { key: 'ArrowRight' })
    expect(handle.attributes('aria-valuenow')).toBe('1200')
    expect(storedWidths()).toEqual({ label: 1200 })

    // 重挂载后覆盖仍生效（从本地页条读回）
    w.unmount()
    const w2 = mountTable()
    expect(headWidths(w2)[2]).toBe('1200px')
    expect(rowWidths(w2)[2]).toBe('1200px')
    expect(w2.find('[data-test="front-table-resize-label"]').attributes('aria-valuenow')).toBe('1200')
  })

  it('双击手柄重置：宽度回自适应 64px、页条 widths 清空该 key', async () => {
    const w = mountTable()
    const handle = w.find('[data-test="front-table-resize-label"]')
    await handle.trigger('keydown', { key: 'ArrowRight' })
    expect(headWidths(w)[2]).toBe('80px')
    expect(storedWidths()).toEqual({ label: 80 })

    await handle.trigger('dblclick')
    expect(headWidths(w)[2]).toBe('64px')
    expect(rowWidths(w)[2]).toBe('64px')
    expect(handle.attributes('aria-valuenow')).toBe('64')
    expect(storedWidths()).toEqual({})
  })
})
