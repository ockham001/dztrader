import { describe, it, expect, vi, beforeEach } from 'vitest'
import { nextTick } from 'vue'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import ScheduleManager from '../ScheduleManager.vue'
import { useMarketSourcesStore } from '@/stores/marketSources'
import { RESET_TO_DEFAULT } from '@/stores/marketSources'
import { useToastStore } from '@/stores/toast'
import { makeSource } from '@/composables/marketSourceView'

// 最小 stub: Icon/Modal/TimePicker（Modal 模拟真实 v-if="open" 行为; TimePicker 为受控 input）
const stubs = {
  Icon: { template: '<span class="icon" />' },
  Modal: { props: ['open'], template: '<div v-if="open"><slot /><slot name="footer" /></div>' },
  TimePicker: { props: ['modelValue'], emits: ['update:modelValue'],
    template: '<input class="tp" :value="modelValue" @input="$emit(\'update:modelValue\', $event.target.value)" />' },
}

describe('ScheduleManager', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
  })

  it('login == logout 时不弹非法时段（前端拦截, 不下发）', async () => {
    const store = useMarketSourcesStore()
    const spy = vi.spyOn(store, 'addSchedule').mockResolvedValue()
    const source = makeSource({ id: 1, source_type: 'CTP', source_name: 'dzmd_ctp', display_name: 'CTP' })
    const w = mount(ScheduleManager, { props: { source }, global: { stubs } })
    await w.find('button.ds-btn--tertiary').trigger('click')  // 打开 Modal
    const tps = w.findAll('input.tp')
    await tps[0].setValue('09:00')
    await tps[1].setValue('09:00')
    await w.findAll('button.ds-btn--primary')[0].trigger('click')  // 确认
    await nextTick()
    expect(spy).not.toHaveBeenCalled()
    expect(w.text()).toContain('不能相同')
  })

  it('login < logout 正常下发（同日时段）', async () => {
    const store = useMarketSourcesStore()
    const spy = vi.spyOn(store, 'addSchedule').mockResolvedValue()
    const source = makeSource({ id: 1, source_type: 'CTP', source_name: 'dzmd_ctp', display_name: 'CTP' })
    const w = mount(ScheduleManager, { props: { source }, global: { stubs } })
    await w.find('button.ds-btn--tertiary').trigger('click')
    const tps = w.findAll('input.tp')
    await tps[0].setValue('09:00')
    await tps[1].setValue('15:30')
    await w.findAll('button.ds-btn--primary')[0].trigger('click')
    expect(spy).toHaveBeenCalledWith(1, '09:00', '15:30')
  })

  it('login > logout 跨午夜时段合法，正常下发', async () => {
    const store = useMarketSourcesStore()
    const spy = vi.spyOn(store, 'addSchedule').mockResolvedValue()
    const source = makeSource({ id: 1, source_type: 'CTP', source_name: 'dzmd_ctp', display_name: 'CTP' })
    const w = mount(ScheduleManager, { props: { source }, global: { stubs } })
    await w.find('button.ds-btn--tertiary').trigger('click')
    const tps = w.findAll('input.tp')
    await tps[0].setValue('20:45')
    await tps[1].setValue('02:30')
    await w.findAll('button.ds-btn--primary')[0].trigger('click')

    expect(spy).toHaveBeenCalledWith(1, '20:45', '02:30')
    expect(w.text()).not.toContain('不能相同')
  })

  it('添加成功后关闭 Modal', async () => {
    const store = useMarketSourcesStore()
    vi.spyOn(store, 'addSchedule').mockResolvedValue()
    const source = makeSource({ id: 1, source_type: 'CTP', source_name: 'dzmd_ctp', display_name: 'CTP' })
    const w = mount(ScheduleManager, { props: { source }, global: { stubs } })
    await w.find('button.ds-btn--tertiary').trigger('click')
    expect(w.find('input.tp').exists()).toBe(true)

    await w.findAll('button.ds-btn--primary')[0].trigger('click')
    await flushPromises()
    expect(w.find('input.tp').exists()).toBe(false)
  })

  it('store 拒绝时保持 Modal 打开且可重试', async () => {
    const store = useMarketSourcesStore()
    const spy = vi.spyOn(store, 'addSchedule').mockRejectedValue(new Error('add schedule failed'))
    const source = makeSource({ id: 1, source_type: 'CTP', source_name: 'dzmd_ctp', display_name: 'CTP' })
    const w = mount(ScheduleManager, { props: { source }, global: { stubs } })
    await w.find('button.ds-btn--tertiary').trigger('click')
    const tps = w.findAll('input.tp')
    await tps[0].setValue('09:00')
    await tps[1].setValue('15:30')

    await w.findAll('button.ds-btn--primary')[0].trigger('click')
    await flushPromises()
    expect(spy).toHaveBeenCalledTimes(1)
    expect(w.find('input.tp').exists()).toBe(true)  // 失败不关窗

    await w.findAll('button.ds-btn--primary')[0].trigger('click')
    await flushPromises()
    expect(spy).toHaveBeenCalledTimes(2)  // 可重试
  })

  it('跨午夜时段（login > logout）显示标识', () => {
    const source = makeSource({
      id: 1, source_type: 'CTP', source_name: 'dzmd_ctp', display_name: 'CTP',
      schedules: [
        { id: 0, source_id: 1, login_time: '08:45', logout_time: '15:30' },
        { id: 0, source_id: 1, login_time: '20:45', logout_time: '02:30' },
      ],
    })
    const w = mount(ScheduleManager, { props: { source }, global: { stubs } })
    const items = w.findAll('.schedule-item')
    expect(items[0].find('.schedule-item__overnight').exists()).toBe(false)
    expect(items[1].find('.schedule-item__overnight').exists()).toBe(true)
  })

  it('时段行删除按钮为垃圾桶图标', () => {
    const source = makeSource({
      id: 1, source_type: 'CTP', source_name: 'dzmd_ctp', display_name: 'CTP',
      schedules: [{ id: 0, source_id: 1, login_time: '09:00', logout_time: '15:00' }],
    })
    const w = mount(ScheduleManager, { props: { source }, global: { stubs } })
    expect(w.find('.schedule-item button.ds-btn--danger-icon').exists()).toBe(true)
  })

  it('scheduleRemovePending 时删除按钮 disabled 且图标位变 spinner（与 Task 2 对称）', () => {
    const source = makeSource({
      id: 1, source_type: 'CTP', source_name: 'dzmd_ctp', display_name: 'CTP',
      schedules: [{ id: 0, source_id: 1, login_time: '09:00', logout_time: '15:00' }],
      scheduleRemovePending: true,
    })
    const w = mount(ScheduleManager, { props: { source }, global: { stubs } })
    const btn = w.find('.schedule-item button.ds-btn--danger-icon')
    expect((btn.element as HTMLButtonElement).disabled).toBe(true)
    expect(btn.find('.ds-btn__spinner').exists()).toBe(true)
  })

  it('域内任一操作 pending 时添加时段入口与删除按钮均禁用（autoLoginBusy）', () => {
    const source = makeSource({
      id: 1, source_type: 'CTP', source_name: 'dzmd_ctp', display_name: 'CTP',
      schedules: [{ id: 0, source_id: 1, login_time: '09:00', logout_time: '15:00' }],
      scheduleRemovePending: true,
    })
    const w = mount(ScheduleManager, { props: { source }, global: { stubs } })
    const addBtn = w.findAll('button').find(b => b.text() === '添加时段')
    expect((addBtn!.element as HTMLButtonElement).disabled).toBe(true)
    expect((w.find('.schedule-item button.ds-btn--danger-icon').element as HTMLButtonElement).disabled).toBe(true)
  })

  // ===== #394: 空态语义 + 删空排程的可感知反馈 =====

  it('镜像未到（空排程）显示「等待网关上报排程」，不再出现「未设置时段」', () => {
    const source = makeSource({ id: 1, source_type: 'CTP', source_name: 'dzmd_ctp', display_name: 'CTP' })
    const w = mount(ScheduleManager, { props: { source }, global: { stubs } })
    expect(w.findAll('.schedule-item')).toHaveLength(0)
    expect(w.text()).toContain('等待网关上报排程')
    expect(w.text()).not.toContain('未设置时段')
  })

  it('本次删空排程并成功下发 → 常驻行内提示「已恢复默认排程」（不是瞬态 toast）', async () => {
    const store = useMarketSourcesStore()
    const removeSpy = vi.spyOn(store, 'removeSchedule').mockResolvedValue(RESET_TO_DEFAULT)
    const source = makeSource({
      id: 1, source_type: 'CTP', source_name: 'dzmd_ctp', display_name: 'CTP',
      schedules: [{ id: 0, source_id: 1, login_time: '09:00', logout_time: '15:00' }],
    })
    const w = mount(ScheduleManager, { props: { source }, global: { stubs } })
    await w.find('.schedule-item button.ds-btn--danger-icon').trigger('click')
    await flushPromises()

    expect(removeSpy).toHaveBeenCalledWith(1, '09:00', '15:00')
    // ADR 0080 决策 4：成功回执改常驻行内文本，不留瞬态 toast
    const notice = w.get('[data-test="schedule-restore-notice"]')
    expect(notice.text()).toBe('已恢复默认排程')
    expect(notice.attributes('role')).toBe('status')
    expect(useToastStore().items).toHaveLength(0)
  })

  it('删非最后一条（仍有剩余）→ 不提示「已恢复默认排程」', async () => {
    const store = useMarketSourcesStore()
    vi.spyOn(store, 'removeSchedule').mockResolvedValue(true)
    const source = makeSource({
      id: 1, source_type: 'CTP', source_name: 'dzmd_ctp', display_name: 'CTP',
      schedules: [
        { id: 0, source_id: 1, login_time: '08:45', logout_time: '15:30' },
        { id: 0, source_id: 1, login_time: '20:45', logout_time: '02:30' },
      ],
    })
    const w = mount(ScheduleManager, { props: { source }, global: { stubs } })
    await w.find('.schedule-item button.ds-btn--danger-icon').trigger('click')
    await flushPromises()

    expect(w.find('[data-test="schedule-restore-notice"]').exists()).toBe(false)
  })

  it('提交失败（false）→ 不提示「已恢复默认排程」', async () => {
    const store = useMarketSourcesStore()
    vi.spyOn(store, 'removeSchedule').mockResolvedValue(false)
    const source = makeSource({
      id: 1, source_type: 'CTP', source_name: 'dzmd_ctp', display_name: 'CTP',
      schedules: [{ id: 0, source_id: 1, login_time: '09:00', logout_time: '15:00' }],
    })
    const w = mount(ScheduleManager, { props: { source }, global: { stubs } })
    await w.find('.schedule-item button.ds-btn--danger-icon').trigger('click')
    await flushPromises()

    expect(w.find('[data-test="schedule-restore-notice"]').exists()).toBe(false)
  })

  it('排程上报后列表显示网关默认两条，且上报本身不弹提示（提示只由提交侧删空触发）', () => {
    // 网关回落默认排程并回推 RTN_AUTO_LOGIN 后的聚合视图（镜像已被全量覆盖）
    const source = makeSource({
      id: 1, source_type: 'CTP', source_name: 'dzmd_ctp', display_name: 'CTP',
      auto_login: true,
      schedules: [
        { id: 0, source_id: 1, login_time: '08:45', logout_time: '15:30' },
        { id: 0, source_id: 1, login_time: '20:45', logout_time: '02:30' },
      ],
    })
    const w = mount(ScheduleManager, { props: { source }, global: { stubs } })
    expect(w.findAll('.schedule-item')).toHaveLength(2)
    expect(w.find('[data-test="schedule-restore-notice"]').exists()).toBe(false)
    expect(useToastStore().items).toHaveLength(0)
  })
})
