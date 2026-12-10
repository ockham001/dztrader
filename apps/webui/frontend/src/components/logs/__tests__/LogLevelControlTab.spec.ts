import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { useLogsStore } from '@/stores/logs'
import { useAuthStore } from '@/stores/auth'
import { useToastStore } from '@/stores/toast'
import LogLevelControlTab from '../LogLevelControlTab.vue'
import type { LogProcess } from '@/types/api'

/**
 * 级别面板（ADR 0080 决策 4 收敛后，本文件是唯一直接钉住该组件行为的用例）。
 *
 * 本组件的 4 处成功回执在本票里被处置掉了，其中 2 处删除（单行级别设置 / 单行 flush）、
 * 2 处改行内结果区（批量计数）——这些断言就是那次处置的证据：
 * - 成功**不再**进 toast（`toast.items` 为空即证据）；
 * - 计数进 `[data-test="log-batch-result"]` 常驻节点，可留存/截图；
 * - 失败反馈（error / warning）**一处未减**。
 *
 * 组件通过 `useAuthStore().isAdmin` 决定是否可改，因此每条用例先把 admin 打开。
 */

const stubs = {
  Icon: { template: '<span class="icon" />' },
  // Dropdown 只做 v-model 转发：本组件按行 / 按批两处用它，行为不是被测对象。
  // 具名让 `findAllComponents({ name: 'Dropdown' })` 能定位到它（行内级别设置走这条事件通道）。
  Dropdown: {
    name: 'Dropdown',
    props: ['modelValue', 'items', 'placeholder', 'disabled'],
    emits: ['update:modelValue'],
    template: '<span class="dropdown-stub">{{ String(modelValue) }}</span>',
  },
}

function proc(name: string, level = 'info', type = '内部'): LogProcess {
  return { name, type, level }
}

function mountTab(procs: LogProcess[] = [proc('dztraderd'), proc('dzweb')]) {
  const store = useLogsStore()
  store.processes = procs
  return mount(LogLevelControlTab, { global: { stubs } })
}

function batchResultNode(wrapper: ReturnType<typeof mountTab>) {
  return wrapper.find('[data-test="log-batch-result"]')
}

beforeEach(() => {
  setActivePinia(createPinia())
  useAuthStore().user = { id: 1, username: 'admin', role: 'admin' } as never
})

afterEach(() => {
  vi.restoreAllMocks()
})

describe('单行操作：成功不弹 toast，失败仍可见（ADR 0080 决策 4）', () => {
  it('行内 flush 成功 → 无任何 toast、无结果区（纯操作回执已删除）', async () => {
    const store = useLogsStore()
    const flush = vi.spyOn(store, 'flushProcess').mockResolvedValue(true)
    const wrapper = mountTab()
    vi.spyOn(store, 'isProcessPending').mockReturnValue(false)
    await flushPromises()

    // 行内 Flush 按钮（每行一个，按 procs 顺序第一个 = dztraderd）
    await wrapper.findAll('button').filter(b => b.text().includes('Flush'))[0]!.trigger('click')
    await flushPromises()

    expect(flush).toHaveBeenCalledWith('dztraderd')
    expect(useToastStore().items).toHaveLength(0)
    expect(batchResultNode(wrapper).exists()).toBe(false)
  })

  it('行内 flush 失败 → error toast 保留（失败反馈不因删了成功回执而消失）', async () => {
    const store = useLogsStore()
    vi.spyOn(store, 'flushProcess').mockResolvedValue(false)
    const wrapper = mountTab()
    vi.spyOn(store, 'isProcessPending').mockReturnValue(false)
    await flushPromises()

    await wrapper.findAll('button').filter(b => b.text().includes('Flush'))[0]!.trigger('click')
    await flushPromises()

    const error = useToastStore().items.find(item => item.level === 'error')
    expect(error?.message).toBe('dztraderd 日志刷新失败')
  })

  it('行内级别设置成功 → 无任何 toast；失败 → error 保留', async () => {
    const store = useLogsStore()
    const setLevel = vi.spyOn(store, 'setProcessLevel').mockResolvedValue(true)
    const wrapper = mountTab()
    vi.spyOn(store, 'isProcessPending').mockReturnValue(false)
    await flushPromises()

    // 行内下拉走 Dropdown 的 update:model-value（stub 不 emit，直接调 emit 通道）。
    // 定位到**行内**那一个而不是工具栏那个：行内下拉在 `.log-control__actions` 里。
    const row = wrapper.findAll('.log-control__actions')[0]!
    const rowDropdown = row.findComponent({ name: 'Dropdown' })
    rowDropdown.vm.$emit('update:modelValue', 'debug')
    await flushPromises()

    expect(setLevel).toHaveBeenCalledWith('dztraderd', 'debug')
    expect(useToastStore().items).toHaveLength(0)

    setLevel.mockResolvedValue(false)
    rowDropdown.vm.$emit('update:modelValue', 'error')
    await flushPromises()
    expect(useToastStore().items.map(item => item.message))
      .toContain('dztraderd 级别设置失败')
  })

  it('批量设置级别全成功 → 计数进常驻结果区，且不弹 toast', async () => {
    const store = useLogsStore()
    vi.spyOn(store, 'batchSetLevel').mockResolvedValue({ ok: 3, fail: 0 })
    store.processes = [proc('a'), proc('b'), proc('c')]
    const wrapper = mount(LogLevelControlTab, { global: { stubs } })
    store.selectedProcesses = new Set(['a', 'b', 'c'])
    await flushPromises()

    await wrapper.findAll('button').find(b => b.text().includes('批量设置级别'))!.trigger('click')
    await flushPromises()

    const node = wrapper.get('[data-test="log-batch-result"]')
    expect(node.text()).toBe('已下发 3 个进程级别为 info')
    expect(node.attributes('role')).toBe('status')
    // 成功回执不进 toast（否则结果区与 toast 两处表达同一件事）
    expect(useToastStore().items).toHaveLength(0)
  })

  it('批量设置级别部分失败 → 计数进结果区 + warning 保留（失败反馈不因有结果区而消失）', async () => {
    const store = useLogsStore()
    vi.spyOn(store, 'batchSetLevel').mockResolvedValue({ ok: 2, fail: 1 })
    store.processes = [proc('a'), proc('b'), proc('c')]
    const wrapper = mount(LogLevelControlTab, { global: { stubs } })
    store.selectedProcesses = new Set(['a', 'b', 'c'])
    await flushPromises()

    await wrapper.findAll('button').find(b => b.text().includes('批量设置级别'))!.trigger('click')
    await flushPromises()

    expect(wrapper.get('[data-test="log-batch-result"]').text()).toBe('已下发 2 个，1 个失败')
    const warning = useToastStore().items.find(item => item.level === 'warning')
    expect(warning?.message).toBe('2 已下发, 1 失败')
  })

  it('批量设置级别全失败 → 只有 error toast，结果区为空', async () => {
    const store = useLogsStore()
    vi.spyOn(store, 'batchSetLevel').mockResolvedValue({ ok: 0, fail: 2 })
    store.processes = [proc('a'), proc('b')]
    const wrapper = mount(LogLevelControlTab, { global: { stubs } })
    store.selectedProcesses = new Set(['a', 'b'])
    await flushPromises()

    await wrapper.findAll('button').find(b => b.text().includes('批量设置级别'))!.trigger('click')
    await flushPromises()

    expect(batchResultNode(wrapper).exists()).toBe(false)
    const error = useToastStore().items.find(item => item.level === 'error')
    expect(error?.message).toBe('批量设置级别失败')
  })

  it('未选进程时批量操作 → warning「请先选择进程」，不动结果区', async () => {
    const wrapper = mountTab()

    await wrapper.findAll('button').find(b => b.text().includes('批量刷新'))!.trigger('click')
    await flushPromises()

    expect(batchResultNode(wrapper).exists()).toBe(false)
    expect(useToastStore().items.map(item => item.message)).toContain('请先选择进程')
  })
})

describe('批量 flush：结果区在每次批量操作开始时清空（不残留上一次的计数）', () => {
  it('先批量设置级别 → 再批量刷新：结果区只剩 flush 的计数', async () => {
    const store = useLogsStore()
    vi.spyOn(store, 'batchSetLevel').mockResolvedValue({ ok: 2, fail: 0 })
    vi.spyOn(store, 'batchFlush').mockResolvedValue({ ok: 2, fail: 0 })
    store.processes = [proc('a'), proc('b')]
    const wrapper = mount(LogLevelControlTab, { global: { stubs } })
    store.selectedProcesses = new Set(['a', 'b'])
    await flushPromises()

    await wrapper.findAll('button').find(b => b.text().includes('批量设置级别'))!.trigger('click')
    await flushPromises()
    expect(wrapper.get('[data-test="log-batch-result"]').text()).toContain('已下发')

    await wrapper.findAll('button').find(b => b.text().includes('批量刷新'))!.trigger('click')
    await flushPromises()
    // 上一条的「已下发」必须消失——组件头注释声明「下一次批量操作开始时清空」
    expect(wrapper.get('[data-test="log-batch-result"]').text()).toBe('已刷新 2 个进程日志')
  })

  it('批量刷新全失败 → 结果区清空，不残留上一条成功计数', async () => {
    const store = useLogsStore()
    vi.spyOn(store, 'batchSetLevel').mockResolvedValue({ ok: 2, fail: 0 })
    vi.spyOn(store, 'batchFlush').mockResolvedValue({ ok: 0, fail: 2 })
    store.processes = [proc('a'), proc('b')]
    const wrapper = mount(LogLevelControlTab, { global: { stubs } })
    store.selectedProcesses = new Set(['a', 'b'])
    await flushPromises()

    await wrapper.findAll('button').find(b => b.text().includes('批量设置级别'))!.trigger('click')
    await flushPromises()
    expect(batchResultNode(wrapper).exists()).toBe(true)

    await wrapper.findAll('button').find(b => b.text().includes('批量刷新'))!.trigger('click')
    await flushPromises()
    expect(batchResultNode(wrapper).exists()).toBe(false)
    expect(useToastStore().items.map(item => item.message)).toContain('批量刷新失败')
  })
})

describe('权限：非管理员看只读提示、批量按钮禁用', () => {
  it('非 admin 显示只读提示且批量设置级别按钮禁用', () => {
    useAuthStore().user = { id: 2, username: 'viewer', role: 'viewer' } as never
    const wrapper = mountTab()
    expect(wrapper.text()).toContain('仅管理员可修改日志级别和刷新日志')
    const batchLevel = wrapper.findAll('button').find(b => b.text().includes('批量设置级别'))!
    expect(batchLevel.attributes('disabled')).toBeDefined()
  })
})
