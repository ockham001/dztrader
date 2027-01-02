import { describe, it, expect, vi, beforeEach } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import BrokerCard from '../BrokerCard.vue'
import { useMarketSourcesStore } from '@/stores/marketSources'
import { makeSource } from '@/composables/marketSourceView'
import type { BrokerEntry } from '@/types/api'

// 最小 stub: Icon/Modal/FrontendTable（FrontendTable 用轻量占位避免依赖表格内部 Modal）
const stubs = {
  Icon: { template: '<span class="icon" />' },
  Modal: { props: ['open'], template: '<div v-if="open"><slot /><slot name="footer" /></div>' },
  FrontendTable: { props: ['source', 'broker'], template: '<div class="fe-stub">前置</div>' },
}

const brokerA: BrokerEntry = {
  name: 'A券商',
  broker_id: '0001',
  account_id: 'u1',
  password: '****',
  product_info: '',
  frontends: [{ address: 'tcp://1.2.3.4:10211', label: '电信', enabled: true }],
}

const brokerB: BrokerEntry = {
  name: 'B券商',
  broker_id: '0002',
  account_id: 'u2',
  password: '****',
  product_info: '',
  frontends: [{ address: 'tcp://5.6.7.8:10211', label: '联通', enabled: true }],
}

function sourceWith(brokers: BrokerEntry[], current: string | null) {
  return makeSource({
    id: 1,
    source_type: 'CTP',
    source_name: 'dzmd_ctp',
    display_name: 'CTP',
    brokers,
    selectedBrokerId: current,
    process_state: 'Running', // 模拟进程运行+未登录(loginState=offline), radio 等操作可用(isStateIdle=true)
  })
}

describe('BrokerCard', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
  })

  it('expanded=true 渲染前置表格与登录字段, expanded=false 只显示折叠摘要', () => {
    const src = sourceWith([brokerA], 'A券商')
    const expanded = mount(BrokerCard, { props: { source: src, broker: brokerA, expanded: true }, global: { stubs } })
    expect(expanded.find('.fe-stub').exists()).toBe(true)
    expect(expanded.text()).toContain('登录字段')

    const collapsed = mount(BrokerCard, { props: { source: src, broker: brokerA, expanded: false }, global: { stubs } })
    expect(collapsed.find('.fe-stub').exists()).toBe(false)
    expect(collapsed.text()).toContain('1 个前置')
  })

  it('点击折叠开关(原生 button)触发 toggle 事件; 点击 header 空白处不切换（#206：头部不再是点击区）', async () => {
    const src = sourceWith([brokerA], 'A券商')
    const w = mount(BrokerCard, { props: { source: src, broker: brokerA, expanded: false }, global: { stubs } })
    // 头部整行不再是交互元素（避免把 radio/删除按钮裹进 disclosure）
    await w.find('.broker-card__header').trigger('click')
    expect(w.emitted('toggle')).toBeUndefined()
    // 展开/收起由经纪商名这段原生 button 承担，键盘 Enter/Space 由浏览器合成为 click
    await w.find('.broker-card__disclosure').trigger('click')
    expect(w.emitted('toggle')).toHaveLength(1)
  })

  it('radio 选中状态反映 selectedBrokerId（可观察的当前态）', () => {
    const src = sourceWith([brokerA], 'A券商')
    const current = mount(BrokerCard, { props: { source: src, broker: brokerA, expanded: true }, global: { stubs } })
    expect((current.find('input[type="radio"]').element as HTMLInputElement).checked).toBe(true)
    expect(current.find('.broker-card__name').text()).toBe('A券商')

    const src2 = sourceWith([brokerA], null)
    const nonCurrent = mount(BrokerCard, { props: { source: src2, broker: brokerA, expanded: false }, global: { stubs } })
    expect((nonCurrent.find('input[type="radio"]').element as HTMLInputElement).checked).toBe(false)
  })

  it('点击 radio 触发 store.selectBroker 且不触发 toggle', async () => {
    const store = useMarketSourcesStore()
    const spy = vi.spyOn(store, 'selectBroker').mockResolvedValue()
    const src = sourceWith([brokerA], null)
    const w = mount(BrokerCard, { props: { source: src, broker: brokerA, expanded: false }, global: { stubs } })
    await w.find('input[type="radio"]').setValue(true)
    expect(spy).toHaveBeenCalledWith(1, 'A券商')
    expect(w.emitted('toggle')).toBeUndefined()
  })

  it('切换中(brokerSelectPending) radio 禁用防重入', () => {
    const src = sourceWith([brokerA], null)
    const w = mount(BrokerCard, {
      props: { source: { ...src, brokerSelectPending: true }, broker: brokerA, expanded: false },
      global: { stubs },
    })
    expect((w.find('input[type="radio"]').element as HTMLInputElement).disabled).toBe(true)
  })

  it('非乐观强制回滚: 点击 radio 后 DOM 立即回到镜像值, 不发请求前不显示选中（回滚由 SyncRadio 承担）', async () => {
    const store = useMarketSourcesStore()
    const spy = vi.spyOn(store, 'selectBroker').mockResolvedValue()
    const src = sourceWith([brokerA], null)  // 镜像未选中 A
    const w = mount(BrokerCard, { props: { source: src, broker: brokerA, expanded: false }, global: { stubs } })
    // 点击 radio: 浏览器置 checked=true 派发 change; 组件把 DOM 回滚到镜像(null) → false
    await w.find('input[type="radio"]').setValue(true)
    expect((w.find('input[type="radio"]').element as HTMLInputElement).checked).toBe(false)
    expect(spy).toHaveBeenCalledWith(1, 'A券商')
  })

  it('切换中(brokerSelectPending): label 带 ds-radio--pending class（spinner 等待态）且 radio 禁用', () => {
    const src = sourceWith([brokerA], null)
    const w = mount(BrokerCard, {
      props: { source: { ...src, brokerSelectPending: true }, broker: brokerA, expanded: false },
      global: { stubs },
    })
    const label = w.find('.broker-card__radio')
    expect(label.classes()).toContain('ds-radio')
    expect(label.classes()).toContain('ds-radio--pending')
    expect(label.classes()).not.toContain('is-pending')
    expect((w.find('input[type="radio"]').element as HTMLInputElement).disabled).toBe(true)
  })

  it('失败/超时保持原选中：请求未确认镜像不变、DOM checked 回到镜像值、无 pending 残留', async () => {
    // store 的 runOp 在内部捕获失败（界面只看到镜像未更新）；这里模拟「请求已结束但镜像不变」
    const store = useMarketSourcesStore()
    vi.spyOn(store, 'selectBroker').mockResolvedValue()
    const src = sourceWith([brokerA], null)
    const w = mount(BrokerCard, { props: { source: src, broker: brokerA, expanded: false }, global: { stubs } })

    await w.find('input[type="radio"]').setValue(true)
    await flushPromises()

    expect((w.find('input[type="radio"]').element as HTMLInputElement).checked).toBe(false)
    expect(w.find('.broker-card__radio').classes()).not.toContain('ds-radio--pending')
  })

  // #1377 审查 finding：同组 radio 原生互斥会先取消原选中项。两张 BrokerCard 共享
  // name=`current-broker-1` 时，点 B 不得先取消 A（等待/失败保持原选中），镜像确认后才切。
  it('同组 radio 非乐观：点 B 不取消 A，等待/失败保持 A 选中，镜像确认 B 后才切换', async () => {
    const store = useMarketSourcesStore()
    const spy = vi.spyOn(store, 'selectBroker').mockResolvedValue()
    const container = document.createElement('div')
    document.body.appendChild(container)
    const hostA = document.createElement('div')
    const hostB = document.createElement('div')
    container.append(hostA, hostB)
    const src = sourceWith([brokerA, brokerB], 'A券商')
    const a = mount(BrokerCard, {
      props: { source: src, broker: brokerA, expanded: false },
      global: { stubs },
      attachTo: hostA,
    })
    const b = mount(BrokerCard, {
      props: { source: src, broker: brokerB, expanded: false },
      global: { stubs },
      attachTo: hostB,
    })
    try {
      const aInput = () => a.find('input[type="radio"]')
      const bInput = () => b.find('input[type="radio"]')
      expect((aInput().element as HTMLInputElement).checked).toBe(true)

      await bInput().trigger('click')
      expect(spy).toHaveBeenCalledWith(1, 'B券商')
      expect((aInput().element as HTMLInputElement).checked).toBe(true)
      expect((bInput().element as HTMLInputElement).checked).toBe(false)

      // 等待期：B 显示 pending，组内仍是 A 选中
      const pendingSource = { ...src, brokerSelectPending: true }
      await a.setProps({ source: pendingSource })
      await b.setProps({ source: pendingSource })
      await b.vm.$nextTick()
      expect(b.find('.broker-card__radio').classes()).toContain('ds-radio--pending')
      expect((aInput().element as HTMLInputElement).checked).toBe(true)
      expect((bInput().element as HTMLInputElement).checked).toBe(false)

      // 失败/超时：pending 清除、镜像仍选 A → A 保持选中
      await a.setProps({ source: src })
      await b.setProps({ source: src })
      await b.vm.$nextTick()
      expect((aInput().element as HTMLInputElement).checked).toBe(true)
      expect((bInput().element as HTMLInputElement).checked).toBe(false)

      // 服务端确认：镜像 selectedBrokerId 变为 B → 才切换
      const confirmed = { ...src, selectedBrokerId: 'B券商' }
      await a.setProps({ source: confirmed })
      await b.setProps({ source: confirmed })
      await b.vm.$nextTick()
      expect((aInput().element as HTMLInputElement).checked).toBe(false)
      expect((bInput().element as HTMLInputElement).checked).toBe(true)
    } finally {
      a.unmount()
      b.unmount()
      container.remove()
    }
  })

  it('删除经纪商二次确认后下发 removeBroker 并关闭 Modal', async () => {
    const store = useMarketSourcesStore()
    const spy = vi.spyOn(store, 'removeBroker').mockResolvedValue()
    const src = sourceWith([brokerA], 'A券商')
    const w = mount(BrokerCard, { props: { source: src, broker: brokerA, expanded: false }, global: { stubs } })

    await w.findAll('button').find(b => b.text() === '删除经纪商')!.trigger('click')
    expect(w.text()).toContain('确认删除经纪商')

    await w.findAll('button').find(b => b.text() === '删除')!.trigger('click')
    await flushPromises()

    expect(spy).toHaveBeenCalledWith(1, 'A券商')
    expect(w.text()).not.toContain('确认删除经纪商')
  })

  it('登录字段失焦且值改变时下发 updateBroker（整条 broker）', async () => {
    const store = useMarketSourcesStore()
    const spy = vi.spyOn(store, 'updateBroker').mockResolvedValue()
    const src = sourceWith([brokerA], 'A券商')
    const w = mount(BrokerCard, { props: { source: src, broker: brokerA, expanded: true }, global: { stubs } })

    const brokerIdInput = w.findAll('.login-field input')[0]
    await brokerIdInput.setValue('0002')
    await brokerIdInput.trigger('blur')

    expect(spy).toHaveBeenCalledWith(1, 'A券商', { ...brokerA, broker_id: '0002' })
  })

  it('登录字段失焦但值未改变时不下发 updateBroker', async () => {
    const store = useMarketSourcesStore()
    const spy = vi.spyOn(store, 'updateBroker').mockResolvedValue()
    const src = sourceWith([brokerA], 'A券商')
    const w = mount(BrokerCard, { props: { source: src, broker: brokerA, expanded: true }, global: { stubs } })

    const brokerIdInput = w.findAll('.login-field input')[0]
    await brokerIdInput.setValue('0001')
    await brokerIdInput.trigger('blur')

    expect(spy).not.toHaveBeenCalled()
  })
})
