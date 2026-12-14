import { describe, it, expect } from 'vitest'
import { mount } from '@vue/test-utils'
import TdExportToolbar from '../TdExportToolbar.vue'

// #740：五个交易数据 tab 共用的导出/复制操作条（只做呈现与 emit，状态机在 useTableExport）。
function mountToolbar(props: Record<string, unknown> = {}) {
  return mount(TdExportToolbar, {
    props: {
      exporting: false,
      exportedRows: 0,
      errorText: null,
      selectedCount: 0,
      ...props,
    },
  })
}

describe('TdExportToolbar（#740）', () => {
  it('idle：显示导出 CSV 与复制选中行；无选中时复制按钮禁用', () => {
    const wrapper = mountToolbar()
    const exportButton = wrapper.get('[data-test="td-export-start"]')
    const copyButton = wrapper.get('[data-test="td-copy-selected"]')
    expect(exportButton.text()).toBe('导出 CSV')
    expect(exportButton.attributes('disabled')).toBeUndefined()
    expect(copyButton.attributes('disabled')).toBeDefined()
    expect(wrapper.find('[data-test="td-export-progress"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-export-error"]').exists()).toBe(false)
  })

  it('有选中行时复制按钮可用，且文案带数量', () => {
    const wrapper = mountToolbar({ selectedCount: 3 })
    const copyButton = wrapper.get('[data-test="td-copy-selected"]')
    expect(copyButton.attributes('disabled')).toBeUndefined()
    expect(copyButton.text()).toContain('复制选中行')
    expect(copyButton.text()).toContain('3')
  })

  it('无交易日（exportDisabled）时导出按钮禁用', () => {
    const wrapper = mountToolbar({ exportDisabled: true })
    expect(wrapper.get('[data-test="td-export-start"]').attributes('disabled')).toBeDefined()
  })

  it('导出中：显示「已拉 N 行」进度与取消按钮，导出/复制按钮让位', async () => {
    const wrapper = mountToolbar({ exporting: true, exportedRows: 2500 })
    expect(wrapper.get('[data-test="td-export-progress"]').text()).toContain('已拉 2500 行')
    expect(wrapper.get('[data-test="td-export-progress"]').attributes('role')).toBe('status')
    expect(wrapper.find('[data-test="td-export-start"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-copy-selected"]').exists()).toBe(false)
    await wrapper.get('[data-test="td-export-cancel"]').trigger('click')
    expect(wrapper.emitted('cancel')).toHaveLength(1)
  })

  it('失败：错误文案可见（role=alert），不显示成功类按钮文案之外的信号', () => {
    const wrapper = mountToolbar({ errorText: '导出失败：交易库暂不可用' })
    const error = wrapper.get('[data-test="td-export-error"]')
    expect(error.text()).toBe('导出失败：交易库暂不可用')
    expect(error.attributes('role')).toBe('alert')
    expect(wrapper.find('[data-test="td-export-result"]').exists()).toBe(false)
  })

  it('成功/取消：结果文案常驻可见（role=status），与错误互斥（ADR 0080 决策 4）', () => {
    const ok = mountToolbar({ resultText: '已导出 2 行' })
    const result = ok.get('[data-test="td-export-result"]')
    expect(result.text()).toBe('已导出 2 行')
    expect(result.attributes('role')).toBe('status')
    expect(ok.find('[data-test="td-export-error"]').exists()).toBe(false)

    // 错误优先：同时给两个文案时只渲染错误（失败不得被成功文案盖住）
    const both = mountToolbar({ resultText: '已导出 2 行', errorText: '导出失败：交易库暂不可用' })
    expect(both.find('[data-test="td-export-result"]').exists()).toBe(false)
    expect(both.get('[data-test="td-export-error"]').text()).toBe('导出失败：交易库暂不可用')
  })

  it('结果文案为空串时不渲染结果节点（默认形态不出空节点）', () => {
    const wrapper = mountToolbar({ resultText: '' })
    expect(wrapper.find('[data-test="td-export-result"]').exists()).toBe(false)
  })

  it('结算单模式：不显示「复制选中行」（复制原文是独立按钮）', () => {
    const wrapper = mountToolbar({ showCopySelected: false })
    expect(wrapper.find('[data-test="td-copy-selected"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-export-start"]').exists()).toBe(true)
  })

  it('「列」入口默认不出现（结算单等不可定制列的表不受影响）', () => {
    const wrapper = mountToolbar()
    expect(wrapper.find('[data-test="td-open-column-settings"]').exists()).toBe(false)
  })

  it('可定制列的表打开入口：显示「列」按钮、有可访问名、点击 emit 打开事件', async () => {
    const wrapper = mountToolbar({ showColumnSettings: true })
    const button = wrapper.get('[data-test="td-open-column-settings"]')
    expect(button.text()).toBe('列')
    // WCAG 2.5.3 Label in Name：可访问名必须包含可见文案
    expect(button.attributes('aria-label')).toContain('列')
    await button.trigger('click')
    expect(wrapper.emitted('open-column-settings')).toHaveLength(1)
  })

  it('导出中「列」入口让位（与导出/复制一致，不提供中途改列的入口）', () => {
    const wrapper = mountToolbar({ showColumnSettings: true, exporting: true })
    expect(wrapper.find('[data-test="td-open-column-settings"]').exists()).toBe(false)
  })

  it('点击导出/复制选中行分别 emit 对应事件', async () => {
    const wrapper = mountToolbar({ selectedCount: 2 })
    await wrapper.get('[data-test="td-export-start"]').trigger('click')
    await wrapper.get('[data-test="td-copy-selected"]').trigger('click')
    expect(wrapper.emitted('export')).toHaveLength(1)
    expect(wrapper.emitted('copy-selected')).toHaveLength(1)
  })
})
