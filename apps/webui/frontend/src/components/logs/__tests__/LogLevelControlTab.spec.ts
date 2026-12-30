import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { useLogsStore, logPending } from '@/stores/logs'
import { useAuthStore } from '@/stores/auth'
import { useToastStore } from '@/stores/toast'
import LogLevelControlTab from '../LogLevelControlTab.vue'
import type { LogProcess } from '@/types/api'

/**
 * 日志级别面板（#847：从日志页整体移入系统设置「日志」页签）。
 *
 * 本文件钉住三件事：
 * - 页面说明如实：级别是**进程级全局设置**（不是模块 / logger），运行时改级别影响不到
 *   进程内某些转发用的日志通道，下发后以服务端 `log_config` 回报为准；
 * - 批量选择已整体移除（勾选列 / 批量下拉 / 批量按钮 / 已选计数 / 结果区），不得回潮；
 * - 逐进程改级别与逐行 Flush 保留：成功不弹 toast、失败可见、提交期有等待态
 *   （ADR 0080 决策 4 / 契约 log）。
 *
 * 组件通过 `useAuthStore().isAdmin` 决定是否可改，因此每条用例先把 admin 打开。
 */

const stubs = {
  Icon: { template: '<span class="icon" />' },
  // Dropdown 只做 v-model 转发：行内级别设置走这条事件通道。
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

function mountPanel(procs: LogProcess[] = [proc('dztraderd'), proc('dzweb')]) {
  const store = useLogsStore()
  store.processes = procs
  return mount(LogLevelControlTab, { global: { stubs } })
}

function rowActions(wrapper: ReturnType<typeof mountPanel>) {
  return wrapper.findAll('.log-control__actions')
}

function flushButton(row: ReturnType<typeof rowActions>[number]) {
  return row.findAll('button').find(b => b.text().includes('Flush'))!
}

beforeEach(() => {
  setActivePinia(createPinia())
  logPending.__resetForTests()
  useAuthStore().user = { id: 1, username: 'admin', role: 'admin' } as never
})

afterEach(() => {
  vi.restoreAllMocks()
})

describe('页面说明：生效粒度是进程，写操作仅管理员（#847）', () => {
  it('写明进程级全局设置、不是模块，并说明转发通道与生效回报', () => {
    const wrapper = mountPanel()
    const text = wrapper.text()
    expect(text).toContain('进程级全局设置')
    expect(text).toContain('生效范围是进程')
    expect(text).toContain('不是模块')
    // 后端事实：运行时改级别影响不到进程内某些转发用的日志通道
    expect(text).toContain('转发用的日志通道')
    // 逐进程下发后以服务端回报为准（不是本地立刻改）
    expect(text).toContain('log_config')
    // 写操作仅管理员可用
    expect(text).toContain('仅管理员')
  })
})

describe('批量选择已整体移除（#847）', () => {
  it('没有勾选列 / 批量下拉 / 批量按钮 / 已选计数 / 结果区', () => {
    const wrapper = mountPanel()
    expect(wrapper.findAll('input[type="checkbox"]')).toHaveLength(0)
    const text = wrapper.text()
    expect(text).not.toContain('批量')
    expect(text).not.toContain('已选')
    expect(wrapper.find('[data-test="log-batch-result"]').exists()).toBe(false)
  })

  it('表头只剩进程名 / 类型 / 当前级别 / 操作四列', () => {
    const wrapper = mountPanel()
    expect(wrapper.findAll('thead th').map(th => th.text()))
      .toEqual(['进程名', '类型', '当前级别', '操作'])
  })

  it('空态跨满四列（colspan 不再是五列）', () => {
    const wrapper = mountPanel([])
    const empty = wrapper.find('.log-control__empty')
    expect(empty.exists()).toBe(true)
    expect(empty.attributes('colspan')).toBe('4')
    expect(empty.text()).toContain('暂无进程数据')
  })
})

describe('逐进程操作：成功不弹 toast，失败仍可见（ADR 0080 决策 4）', () => {
  it('行内 flush 成功 → 无任何 toast', async () => {
    const store = useLogsStore()
    const flush = vi.spyOn(store, 'flushProcess').mockResolvedValue(true)
    const wrapper = mountPanel()
    await flushPromises()

    await flushButton(rowActions(wrapper)[0]!).trigger('click')
    await flushPromises()

    expect(flush).toHaveBeenCalledWith('dztraderd')
    expect(useToastStore().items).toHaveLength(0)
  })

  it('行内 flush 失败 → error toast 保留（失败反馈必须可见）', async () => {
    const store = useLogsStore()
    vi.spyOn(store, 'flushProcess').mockResolvedValue(false)
    const wrapper = mountPanel()
    await flushPromises()

    await flushButton(rowActions(wrapper)[0]!).trigger('click')
    await flushPromises()

    const error = useToastStore().items.find(item => item.level === 'error')
    expect(error?.message).toBe('dztraderd 日志刷新失败')
  })

  it('行内级别设置成功 → 无任何 toast；失败 → error 保留', async () => {
    const store = useLogsStore()
    const setLevel = vi.spyOn(store, 'setProcessLevel').mockResolvedValue(true)
    const wrapper = mountPanel()
    await flushPromises()

    // 行内下拉走 Dropdown 的 update:model-value（stub 不 emit，直接调 emit 通道）
    const rowDropdown = rowActions(wrapper)[0]!.findComponent({ name: 'Dropdown' })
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
})

describe('提交等待态（改级别走请求下发 + 服务端回报）', () => {
  it('该行 pending 时显示「设置中」并禁用下拉与 Flush', async () => {
    const wrapper = mountPanel()
    // 真实 pending 状态（store 的 isProcessPending 直接读它），而非打桩——
    // 这样等待态的渲染与禁用判据走的是生产路径。
    logPending.pending['logs:dztraderd:set_level'] = true
    await flushPromises()

    const row = rowActions(wrapper)[0]!
    expect(row.text()).toContain('设置中')
    expect(row.findComponent({ name: 'Dropdown' }).props('disabled')).toBe(true)
    expect(flushButton(row).attributes('disabled')).toBeDefined()
  })

  it('无 pending 时不显示等待态', async () => {
    const wrapper = mountPanel()
    await flushPromises()

    const row = rowActions(wrapper)[0]!
    expect(row.text()).not.toContain('设置中')
    expect(row.findComponent({ name: 'Dropdown' }).props('disabled')).toBe(false)
    expect(flushButton(row).attributes('disabled')).toBeUndefined()
  })
})

describe('权限：非管理员看到只读态并说明原因（#847）', () => {
  it('非 admin → 只读提示，且所有写控件禁用', () => {
    useAuthStore().user = { id: 2, username: 'viewer', role: 'viewer' } as never
    const wrapper = mountPanel()

    const text = wrapper.text()
    expect(text).toContain('只读')
    // 说明原因：写操作仅管理员可用
    expect(text).toContain('仅管理员')
    for (const row of rowActions(wrapper)) {
      expect(row.findComponent({ name: 'Dropdown' }).props('disabled')).toBe(true)
      expect(flushButton(row).attributes('disabled')).toBeDefined()
    }
  })

  it('admin → 不出现只读提示', () => {
    const wrapper = mountPanel()
    expect(wrapper.text()).not.toContain('只读')
  })
})

describe('策略进程：日志由策略自行管理，不提供级别 / Flush 控件', () => {
  it('策略行只有说明文字', () => {
    const wrapper = mountPanel([proc('stg_demo', 'info', '策略')])
    const row = rowActions(wrapper)[0]!
    expect(row.text()).toContain('策略日志由策略自行管理')
    expect(row.findComponent({ name: 'Dropdown' }).exists()).toBe(false)
    expect(row.findAll('button')).toHaveLength(0)
  })
})

describe('LogLevelControlTab · 原生表格列宽（#1180，共享列宽引擎）', () => {
  const STORAGE_KEY = 'dztrader:table-column-state:v1:1'
  const PAGE_ID = 'logs:level-control'
  // 估算回落（jsdom）：ASCII 8px / 非 ASCII 13px；列宽 = clamp(max(表头, 行最宽, 显式 minWidth) + 20, 64, 640)
  // （列类型不参与宽度）
  // name（无 minWidth）：表头「进程名」=3×13=39；行 dztraderd=9×8=72 / dzweb=5×8=40 → max(39, 72)+20=92
  // type（minWidth 80）：表头「类型」=2×13=26；行「内部」=2×13=26 → 80+20=100
  // level（minWidth 88）：表头「当前级别」=4×13=52；行 info=4×8=32 → 88+20=108
  // actions 固定宽 320（不参与自适应 / 拖拽 / 覆盖；真实浏览器最长状态 warning（含圆点）+「设置中...」内容 280.43px）
  const EXPECTED_WIDTHS = ['92px', '100px', '108px', '320px']

  beforeEach(() => {
    localStorage.clear()
  })

  afterEach(() => {
    localStorage.clear()
  })

  function pageWidths(): Record<string, number> {
    const raw = localStorage.getItem(STORAGE_KEY)
    if (raw === null) return {}
    const parsed = JSON.parse(raw) as Record<string, { widths?: Record<string, number> }>
    return parsed[PAGE_ID]?.widths ?? {}
  }

  function headerWidths(wrapper: ReturnType<typeof mountPanel>): string[] {
    return wrapper.findAll('thead th').map(th => (th.element as HTMLElement).style.width)
  }

  function rowCellWidths(wrapper: ReturnType<typeof mountPanel>, rowIndex = 0): string[] {
    return wrapper.findAll('tbody tr')[rowIndex]!.findAll('td')
      .map(td => (td.element as HTMLElement).style.width)
  }

  it('默认自适应宽度 + 手柄语义与同源宽度（手算 92/100/108/320）', async () => {
    const w = mountPanel()
    await flushPromises()

    expect(w.find('table').classes()).toEqual(expect.arrayContaining(['ds-table', 'log-control__table']))
    expect(headerWidths(w)).toEqual(EXPECTED_WIDTHS)
    expect(rowCellWidths(w, 0)).toEqual(EXPECTED_WIDTHS)
    expect(rowCellWidths(w, 1)).toEqual(EXPECTED_WIDTHS)

    const handles: Array<[string, string, number]> = [
      ['name', '进程名', 92],
      ['type', '类型', 100],
      ['level', '当前级别', 108],
    ]
    for (const [key, label, width] of handles) {
      const handle = w.find(`[data-test="log-level-resize-${key}"]`)
      expect(handle.exists(), `缺少手柄 ${key}`).toBe(true)
      expect(handle.attributes('role')).toBe('separator')
      expect(handle.attributes('aria-label')).toBe(`调整 ${label} 列宽，双击恢复自动列宽`)
      expect(handle.attributes('aria-valuenow')).toBe(String(width))
    }
    // 固定宽操作列：无手柄
    const actionsTh = w.findAll('thead th')[3]!
    expect(actionsTh.find('[role="separator"]').exists()).toBe(false)
    expect(w.find('[data-test="log-level-resize-actions"]').exists()).toBe(false)
    // 表头文本走 TableTextCell（内层 max-width = 列宽 - 20）
    expect((w.findAll('thead th')[0]!.find('.ds-table__cell-text').element as HTMLElement).style.maxWidth)
      .toBe('72px')
    w.unmount()
  })

  it('超 640 封顶 + title 全文；未截断格无 title；TableTextCell 内层 max-width = 列宽 - 20', async () => {
    const longName = 'x'.repeat(90)
    const w = mountPanel([proc(longName), proc('short')])
    await flushPromises()

    // 90 ASCII = 720 → +20 = 740 → clamp 640
    expect(headerWidths(w)[0]).toBe('640px')
    const rows = w.findAll('tbody tr')
    const longCell = rows[0]!.findAll('td')[0]!
    expect((longCell.element as HTMLElement).style.width).toBe('640px')
    expect(longCell.attributes('title')).toBe(longName)
    expect((longCell.find('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('620px')

    // 短值不截断 → 不挂 title
    const shortCell = rows[1]!.findAll('td')[0]!
    expect(shortCell.attributes('title')).toBeUndefined()
    // 类型 / 当前级别是 ds-tag 标签（不包 TableTextCell），短值未截断不挂 title
    expect(rows[0]!.findAll('td')[1]!.find('.ds-table__cell-text').exists()).toBe(false)
    expect(rows[0]!.findAll('td')[1]!.attributes('title')).toBeUndefined()
    expect(rows[0]!.findAll('td')[2]!.attributes('title')).toBeUndefined()
    w.unmount()
  })

  it('键盘 ArrowRight / ArrowLeft 覆盖 ±16px、夹 64–1200 并落盘到 level-control 页条；重挂载仍生效', async () => {
    const w = mountPanel()
    await flushPromises()
    const handle = () => w.find('[data-test="log-level-resize-name"]')
    expect(pageWidths()).toEqual({})

    await handle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w)[0]).toBe('108px')
    expect((w.findAll('tbody tr')[0]!.findAll('td')[0]!.element as HTMLElement).style.width)
      .toBe('108px')
    expect(handle().attributes('aria-valuenow')).toBe('108')
    expect(pageWidths()).toEqual({ name: 108 })
    const stored = JSON.parse(localStorage.getItem(STORAGE_KEY) ?? '{}') as Record<string, unknown>
    expect(stored[PAGE_ID]).toMatchObject({
      version: 1,
      order: ['name', 'type', 'level', 'actions'],
      widths: { name: 108 },
    })

    await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(w)[0]).toBe('92px')
    for (let i = 0; i < 10; i += 1) await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(w)[0]).toBe('64px')
    for (let i = 0; i < 80; i += 1) await handle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w)[0]).toBe('1200px')

    await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(pageWidths()).toEqual({ name: 1184 })
    w.unmount()
    const w2 = mountPanel()
    await flushPromises()
    expect(headerWidths(w2)[0]).toBe('1184px')
    expect(w2.find('[data-test="log-level-resize-name"]').attributes('aria-valuenow')).toBe('1184')
    w2.unmount()
  })

  it('双击手柄清除该列覆盖：回到自适应、页条 widths 清空该 key', async () => {
    const w = mountPanel()
    await flushPromises()
    await w.find('[data-test="log-level-resize-type"]').trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w)[1]).toBe('116px')
    expect(pageWidths()).toEqual({ type: 116 })

    await w.find('[data-test="log-level-resize-type"]').trigger('dblclick')
    expect(headerWidths(w)[1]).toBe('100px')
    expect(pageWidths()).toEqual({})
    expect(w.find('[data-test="log-level-resize-type"]').attributes('aria-valuenow')).toBe('100')
    w.unmount()
  })
})
