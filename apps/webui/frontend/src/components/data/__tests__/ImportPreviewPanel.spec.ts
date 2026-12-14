import { describe, it, expect } from 'vitest'
import { mount } from '@vue/test-utils'
import ImportPreviewPanel from '../ImportPreviewPanel.vue'
import type { ImportPreview } from '@/types/dataImport'

// 预览面板（#823 / 契约 rest §2.12.3）：四类计数 + 可补字段 + 拒绝原因分类 + 拒绝明细。
// 用户就在这一步决定「提交还是取消」，因此断言数字与口径文案本身，而不是只断言「没崩」。
function preview(overrides: Partial<ImportPreview> = {}): ImportPreview {
  return {
    insert: 11,
    fill: 12,
    unchanged: 13,
    reject: 2,
    fill_fields: [{ column: 'contract_size', rows: 7 }],
    reject_reasons: [
      { code: 'field_invalid', field: 'price_tick', rows: 1 },
      { code: 'field_too_long', rows: 1 },
    ],
    rejects: [
      { instrument_id: 'MA601', reason: 'invalid field: price_tick' },
      { instrument_id: 'rb2601', reason: 'field too long: instrument_name' },
    ],
    market_version: 'mv-abc123',
    computed_at: '2026-12-13T08:00:00Z',
    ...overrides,
  }
}

describe('ImportPreviewPanel（#823 预览：四类计数 + 拒绝原因分类）', () => {
  it('四类计数按契约顺序展示，数字精确（新增 / 可补 / 无变化 / 拒绝）', () => {
    const wrapper = mount(ImportPreviewPanel, { props: { preview: preview(), mode: 'fill_gaps' } })

    expect(wrapper.get('[data-test="import-preview-insert"]').text()).toContain('新增')
    expect(wrapper.get('[data-test="import-preview-insert"]').text()).toContain('11')
    expect(wrapper.get('[data-test="import-preview-fill"]').text()).toContain('12')
    expect(wrapper.get('[data-test="import-preview-unchanged"]').text()).toContain('13')
    expect(wrapper.get('[data-test="import-preview-reject"]').text()).toContain('2')

    // 补缺模式的 fill 口径 = 有空字段可补（覆盖模式是「值将被替换」，见下一例）
    expect(wrapper.get('[data-test="import-preview-fill"]').text()).toContain('有空字段可补')
    wrapper.unmount()
  })

  it('覆盖模式的「可补」口径换成「值将被替换」（同一个数字、不同语义）', () => {
    const wrapper = mount(ImportPreviewPanel, { props: { preview: preview(), mode: 'overwrite' } })

    expect(wrapper.get('[data-test="import-preview-fill"]').text()).toContain('值将被替换')
    wrapper.unmount()
  })

  it('可补字段按列聚合展示（列名等宽，便于与 DB Browser 对照）', () => {
    const wrapper = mount(ImportPreviewPanel, { props: { preview: preview(), mode: 'fill_gaps' } })

    expect(wrapper.get('[data-test="import-preview-fill-field-contract_size"]').text())
      .toContain('contract_size')
    expect(wrapper.get('[data-test="import-preview-fill-field-contract_size"]').text())
      .toContain('7 行')
    wrapper.unmount()
  })

  it('拒绝原因按固定词表译成中文，并保留原始 code / field 供追溯', () => {
    const wrapper = mount(ImportPreviewPanel, { props: { preview: preview(), mode: 'fill_gaps' } })

    const reasons = wrapper.get('[data-test="import-preview-reject-reasons"]')
    expect(reasons.text()).toContain('字段非法或缺失')
    expect(reasons.text()).toContain('字段超长')
    expect(reasons.text()).toContain('field_invalid')
    expect(reasons.text()).toContain('price_tick')

    // 拒绝明细：前 100 条以内全部渲染；明显标出这是「服务端最多回传 100 条」
    const rejects = wrapper.get('[data-test="import-preview-rejects"]')
    expect(rejects.findAll('[data-test="import-preview-reject-row"]')).toHaveLength(2)
    expect(rejects.text()).toContain('MA601')
    expect(rejects.text()).toContain('前 100 条')
    wrapper.unmount()
  })

  it('没有可补字段 / 没有拒绝行时给明确空态（0 不是错误，不用红色）', () => {
    const wrapper = mount(ImportPreviewPanel, {
      props: {
        preview: preview({ fill_fields: [], reject: 0, reject_reasons: [], rejects: [] }),
        mode: 'fill_gaps',
      },
    })

    expect(wrapper.get('[data-test="import-preview-fill-fields"]').text()).toContain('没有可补的字段')
    expect(wrapper.get('[data-test="import-preview-reject-reasons"]').text()).toContain('没有拒绝行')
    expect(wrapper.find('[data-test="import-preview-rejects"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('展示库版本与计算时间：让用户知道预览会随库变化而失效', () => {
    const wrapper = mount(ImportPreviewPanel, { props: { preview: preview(), mode: 'fill_gaps' } })

    const meta = wrapper.get('.import-preview__meta').text()
    expect(meta).toContain('mv-abc123')
    expect(meta).toContain('重新预览')
    wrapper.unmount()
  })

  // ===== #857：跳过统计与拒绝分开呈现；0 行必须说清是跳过导致还是提供商无数据 =====

  it('跳过原因独立成块：与拒绝原因分开、按五码词表译成中文并保留原始 code', () => {
    const wrapper = mount(ImportPreviewPanel, {
      props: {
        preview: preview(),
        mode: 'fill_gaps',
        skipped: { virtual_contract: 659, unsupported_exchange: 3, unmapped: 5 },
      },
    })

    const skipped = wrapper.get('[data-test="import-preview-skipped"]')
    // 跳过总数含全部上报行；词表外的 code 原样展示（服务端扩展词表时不吞原因）
    expect(skipped.get('[data-test="import-preview-skipped-title"]').text())
      .toContain('跳过 667 行')
    expect(wrapper.get('[data-test="import-preview-skip-virtual_contract"]').text())
      .toContain('虚拟 / 连续合约')
    expect(wrapper.get('[data-test="import-preview-skip-virtual_contract"]').text())
      .toContain('virtual_contract')
    expect(wrapper.get('[data-test="import-preview-skip-virtual_contract"]').text())
      .toContain('659 行')
    expect(wrapper.get('[data-test="import-preview-skip-unsupported_exchange"]').text())
      .toContain('交易所未映射')
    expect(wrapper.get('[data-test="import-preview-skip-unmapped"]').text())
      .toContain('unmapped')

    // 跳过不挤进四类计数卡（不合并成同一个数字）：计数卡里没有「跳过」字样
    expect(wrapper.get('[data-test="import-preview-reject"]').text()).toContain('2')
    expect(wrapper.get('[data-test="import-preview-reject"]').text()).not.toContain('跳过')
    expect(wrapper.get('[data-test="import-preview-insert"]').text()).not.toContain('跳过')
    // 有跳过但预览仍有行：0 行说明不出现
    expect(wrapper.find('[data-test="import-preview-zero-reason"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('没有跳过时给明确空态（跳过 0 行，不是隐藏原因）', () => {
    const wrapper = mount(ImportPreviewPanel, { props: { preview: preview(), mode: 'fill_gaps' } })

    const skipped = wrapper.get('[data-test="import-preview-skipped"]')
    expect(skipped.get('[data-test="import-preview-skipped-title"]').text())
      .toContain('跳过 0 行')
    expect(skipped.text()).toContain('没有跳过行')
    wrapper.unmount()
  })

  it('预览 0 行且发生跳过：明确说「跳过导致」，不是提供商没有数据', () => {
    const wrapper = mount(ImportPreviewPanel, {
      props: {
        preview: preview({
          insert: 0,
          fill: 0,
          unchanged: 0,
          reject: 0,
          fill_fields: [],
          reject_reasons: [],
          rejects: [],
        }),
        mode: 'fill_gaps',
        skipped: { virtual_contract: 659 },
      },
    })

    const note = wrapper.get('[data-test="import-preview-zero-reason"]').text()
    expect(note).toContain('0 行')
    expect(note).toContain('跳过')
    expect(note).toContain('不是提供商没有数据')
    wrapper.unmount()
  })

  it('预览 0 行且没有跳过：明确说「提供商没有返回数据」', () => {
    const wrapper = mount(ImportPreviewPanel, {
      props: {
        preview: preview({
          insert: 0,
          fill: 0,
          unchanged: 0,
          reject: 0,
          fill_fields: [],
          reject_reasons: [],
          rejects: [],
        }),
        mode: 'fill_gaps',
      },
    })

    const note = wrapper.get('[data-test="import-preview-zero-reason"]').text()
    expect(note).toContain('提供商在该请求范围内确实没有返回数据')
    expect(note).toContain('没有发生跳过')
    wrapper.unmount()
  })
})
