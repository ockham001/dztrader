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
})
