import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { readFileSync } from 'node:fs'
import { join } from 'node:path'
import { useLogsStore } from '@/stores/logs'
import { useAuthStore } from '@/stores/auth'
import LogAnalysisTab from '../LogAnalysisTab.vue'
import type { LogAggregate } from '@/types/api'

/**
 * 日志分析面板（错误聚合表接入共享列宽引擎：#1180 / ADR 0095；S2 接缝）。
 *
 * 覆盖：
 * - 默认按表头 + 已加载行自适应并夹 64–640（jsdom 估算回落 ASCII 8px / 非 ASCII 13px，
 *   原生 .ds-table 水平内边距 20px），超 640 省略号 + 截断时挂 title；
 * - 键盘 ArrowLeft / ArrowRight 覆盖 ±16px（夹 64–1200），按用户命名空间落盘到
 *   `logs:error-aggregate` 页条，重挂载仍生效；双击手柄清除覆盖回到自适应；
 * - 固定宽「操作」列 120px 不参与自适应 / 拖拽 / 覆盖；
 * - 既有交互不回归：查看样本 / 收起切换样本行；空态保持原样。
 */

vi.mock('vue-echarts', () => ({
  default: { name: 'VChart', template: '<div class="vchart-stub" />' },
}))

const stubs = {
  Dropdown: {
    name: 'Dropdown',
    props: ['modelValue', 'items', 'placeholder'],
    template: '<span class="dropdown-stub" />',
  },
}

function agg(overrides: Partial<LogAggregate> = {}): LogAggregate {
  return {
    msg_pattern: 'timeout',
    count: 3,
    first_ts: '2026-12-27T10:00:00.123Z',
    last_ts: '2026-12-27T10:05:00.456Z',
    samples: ['sample line'],
    ...overrides,
  }
}

function mountAnalysis(aggregates: LogAggregate[] = [agg()]): VueWrapper {
  const store = useLogsStore()
  store.selectedFile = 'a.log'
  store.aggregate = aggregates
  store.aggregateLoading = false
  store.timeline = []
  store.timelineLoading = false
  return mount(LogAnalysisTab, { global: { stubs } })
}

beforeEach(() => {
  setActivePinia(createPinia())
  localStorage.clear()
  useAuthStore().user = { id: 1, username: 'tester', role: 'user' } as never
  const store = useLogsStore()
  vi.spyOn(store, 'loadAnalysisData').mockResolvedValue(undefined)
})

afterEach(() => {
  localStorage.clear()
  vi.restoreAllMocks()
})

describe('LogAnalysisTab · 原生表格列宽（#1180，共享列宽引擎）', () => {
  const STORAGE_KEY = 'dztrader:table-column-state:v1:1'
  const PAGE_ID = 'logs:error-aggregate'
  // 估算回落（jsdom）：ASCII 8px / 非 ASCII 13px；列宽 = clamp(max(表头, 行最宽, 显式 minWidth) + 20, 64, 640)
  // （列类型不参与宽度；msg_pattern / count / first_ts / last_ts 均未声明 minWidth）
  // msg_pattern：表头「错误模板」=4×13=52；行 'timeout'=7×8=56 → max(52, 56)+20=76
  // count：表头「次数」=2×13=26；行 '3'=8 → max(26, 8)+20=46 → 夹下限 64
  // first_ts / last_ts：表头「首次时间/末次时间」=4×13=52；
  //   substring(0, 19) 为 19 个 ASCII 字符 = 152 → 152+20=172
  // actions 固定宽 120（不参与自适应 / 拖拽 / 覆盖）
  const EXPECTED_WIDTHS = ['76px', '64px', '172px', '172px', '120px']

  function pageWidths(): Record<string, number> {
    const raw = localStorage.getItem(STORAGE_KEY)
    if (raw === null) return {}
    const parsed = JSON.parse(raw) as Record<string, { widths?: Record<string, number> }>
    return parsed[PAGE_ID]?.widths ?? {}
  }

  function headerWidths(wrapper: VueWrapper): string[] {
    return wrapper.findAll('[data-test="log-analysis-table"] thead th')
      .map(th => (th.element as HTMLElement).style.width)
  }

  function rowCellWidths(wrapper: VueWrapper, rowIndex = 0): string[] {
    return wrapper.findAll('[data-test="log-analysis-table"] tbody tr')[rowIndex]!
      .findAll('td').map(td => (td.element as HTMLElement).style.width)
  }

  it('默认自适应宽度 + 手柄语义与同源宽度（手算 76/64/172/172/120）', async () => {
    const w = mountAnalysis()
    await flushPromises()

    expect(w.find('table').classes()).toEqual(expect.arrayContaining(['ds-table', 'log-analysis__table']))
    expect(headerWidths(w)).toEqual(EXPECTED_WIDTHS)
    expect(rowCellWidths(w, 0)).toEqual(EXPECTED_WIDTHS)

    const handles: Array<[string, string, number]> = [
      ['msg_pattern', '错误模板', 76],
      ['count', '次数', 64],
      ['first_ts', '首次时间', 172],
      ['last_ts', '末次时间', 172],
    ]
    for (const [key, label, width] of handles) {
      const handle = w.find(`[data-test="log-analysis-resize-${key}"]`)
      expect(handle.exists(), `缺少手柄 ${key}`).toBe(true)
      expect(handle.attributes('role')).toBe('separator')
      expect(handle.attributes('aria-label')).toBe(`调整 ${label} 列宽，双击恢复自动列宽`)
      expect(handle.attributes('aria-valuenow')).toBe(String(width))
    }
    // 固定宽操作列：无手柄、不包 TableTextCell
    const actionsTh = w.findAll('[data-test="log-analysis-table"] thead th')[4]!
    expect(actionsTh.find('[role="separator"]').exists()).toBe(false)
    expect(w.find('[data-test="log-analysis-resize-actions"]').exists()).toBe(false)
    const actionsTd = w.findAll('tbody tr')[0]!.findAll('td')[4]!
    expect((actionsTd.element as HTMLElement).style.width).toBe('120px')
    expect(actionsTd.find('.ds-table__cell-text').exists()).toBe(false)
    w.unmount()
  })

  it('超 640 封顶 + title 全文；未截断格无 title；TableTextCell 内层 max-width = 列宽 - 20', async () => {
    const longPattern = 'x'.repeat(90)
    const w = mountAnalysis([
      agg({ msg_pattern: longPattern, count: 42 }),
      agg({ msg_pattern: 'short', count: 7 }),
    ])
    await flushPromises()

    // 90 ASCII = 720 → +20 = 740 → clamp 640
    expect(headerWidths(w)[0]).toBe('640px')
    const rows = w.findAll('tbody tr')
    const longCell = rows[0]!.findAll('td')[0]!
    expect((longCell.element as HTMLElement).style.width).toBe('640px')
    expect(longCell.attributes('title')).toBe(longPattern)
    expect((longCell.find('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('620px')

    // 短值不截断 → 不挂 title（19 字符时间 = 152 恰等于可用宽 172-20，按 > 判据不算截断）
    const shortRow = rows[1]!.findAll('td')
    expect(shortRow[0]!.attributes('title')).toBeUndefined()
    expect(shortRow[1]!.attributes('title')).toBeUndefined()
    expect(shortRow[2]!.attributes('title')).toBeUndefined()
    expect(shortRow[3]!.attributes('title')).toBeUndefined()
    w.unmount()
  })

  it('键盘 ArrowRight / ArrowLeft 覆盖 ±16px、夹 64–1200 并落盘到 error-aggregate 页条；重挂载仍生效', async () => {
    const w = mountAnalysis()
    await flushPromises()
    const handle = () => w.find('[data-test="log-analysis-resize-count"]')
    expect(pageWidths()).toEqual({})

    await handle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w)[1]).toBe('80px')
    expect((w.findAll('tbody tr')[0]!.findAll('td')[1]!.element as HTMLElement).style.width)
      .toBe('80px')
    expect(handle().attributes('aria-valuenow')).toBe('80')
    expect(pageWidths()).toEqual({ count: 80 })
    const stored = JSON.parse(localStorage.getItem(STORAGE_KEY) ?? '{}') as Record<string, unknown>
    expect(stored[PAGE_ID]).toMatchObject({
      version: 1,
      order: ['msg_pattern', 'count', 'first_ts', 'last_ts', 'actions'],
      widths: { count: 80 },
    })

    await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(w)[1]).toBe('64px')
    for (let i = 0; i < 10; i += 1) await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(w)[1]).toBe('64px')
    for (let i = 0; i < 80; i += 1) await handle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w)[1]).toBe('1200px')

    await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(pageWidths()).toEqual({ count: 1184 })
    w.unmount()
    const w2 = mountAnalysis()
    await flushPromises()
    expect(headerWidths(w2)[1]).toBe('1184px')
    expect(w2.find('[data-test="log-analysis-resize-count"]').attributes('aria-valuenow')).toBe('1184')
    w2.unmount()
  })

  it('双击手柄清除该列覆盖：回到自适应、页条 widths 清空该 key', async () => {
    const w = mountAnalysis()
    await flushPromises()
    await w.find('[data-test="log-analysis-resize-first_ts"]').trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w)[2]).toBe('188px')
    expect(pageWidths()).toEqual({ first_ts: 188 })

    await w.find('[data-test="log-analysis-resize-first_ts"]').trigger('dblclick')
    expect(headerWidths(w)[2]).toBe('172px')
    expect(pageWidths()).toEqual({})
    expect(w.find('[data-test="log-analysis-resize-first_ts"]').attributes('aria-valuenow')).toBe('172')
    w.unmount()
  })
})

describe('LogAnalysisTab · 既有交互回归（#1180 接入列宽后）', () => {
  it('错误聚合「查看样本 / 收起」切换样本行并调用 store.togglePatternExpanded', async () => {
    const store = useLogsStore()
    const toggle = vi.spyOn(store, 'togglePatternExpanded')
    const w = mountAnalysis([agg({ samples: ['first sample', 'second sample'] })])
    await flushPromises()

    const button = () => w.find('[data-test="log-analysis-actions"] button')
    expect(button().text()).toBe('查看样本')
    expect(w.find('.log-analysis__samples').exists()).toBe(false)

    await button().trigger('click')
    expect(toggle).toHaveBeenCalledWith('timeout')
    expect(store.expandedPatterns.has('timeout')).toBe(true)
    expect(button().text()).toBe('收起')
    const samplesCell = w.find('td.log-analysis__samples')
    expect(samplesCell.exists()).toBe(true)
    expect(samplesCell.attributes('colspan')).toBe('5')
    expect(samplesCell.text()).toContain('first sample')
    expect(samplesCell.text()).toContain('second sample')

    await button().trigger('click')
    expect(store.expandedPatterns.has('timeout')).toBe(false)
    expect(w.find('.log-analysis__samples').exists()).toBe(false)
    expect(button().text()).toBe('查看样本')
    w.unmount()
  })

  it('错误聚合空态与时间轴空态保持原样', async () => {
    const w = mountAnalysis([])
    await flushPromises()

    expect(w.find('[data-test="log-analysis-table"]').exists()).toBe(false)
    expect(w.text()).toContain('暂无错误聚合数据')
    expect(w.text()).toContain('暂无时间轴数据')
    w.unmount()
  })
})

// #1372：图表色不再硬编码旧状态色 hex（与同页 statCards 的 --status-* token 不一致）；
// ECharts Canvas 不认 var()，故从根元素解析当前主题的 token 计算值。
// #1373：critical 的裸 #b000ff 一并收编为 --log-critical（日志色板统一 GitHub 色板）。
describe('LogAnalysisTab · 图表颜色走 CSS token（#1372 / #1373）', () => {
  it('不再残留旧状态色 hex 与 #b000ff，改为从 --status-* / --log-critical token 解析', () => {
    const src = readFileSync(join(__dirname, '../LogAnalysisTab.vue'), 'utf8')
    expect(src, '仍硬编码旧状态色 hex').not.toMatch(/#(?:15A877|FEA900|E8463A)\b/i)
    expect(src, 'critical 仍硬编码 #b000ff').not.toMatch(/#b000ff\b/i)
    for (const token of [
      '--status-success-default',
      '--status-alert-default',
      '--status-error-default',
    ]) {
      expect(src, `图表色未消费 ${token}`).toContain(`resolveThemeToken('${token}')`)
    }
    expect(src, 'critical 图表色未走 --log-critical').toContain(
      "critical: resolveThemeToken('--log-critical')",
    )
  })
})
