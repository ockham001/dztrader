import { describe, it, expect } from 'vitest'
import { statusIndicatorState, statusIndicatorText } from '../statusIndicatorText'
import type { StatusIndicatorInput } from '../statusIndicatorText'

// StatusIndicator 状态判定 / 文案推导（#1175 从组件抽出）：StatusIndicator 组件与仪表盘资金表
// 的列宽测量 / 截断 title 共用同一份实现，避免两处优先级映射漂移。
const DEFAULTS: StatusIndicatorInput = {
  current: 0,
  max: 1,
  min: 0,
  idleText: '未登录',
  loadingText: '登录中',
  doneText: '已登录',
  failedText: '失败',
  failed: false,
}

function input(overrides: Partial<StatusIndicatorInput> = {}): StatusIndicatorInput {
  return { ...DEFAULTS, ...overrides }
}

describe('statusIndicatorState 状态判定', () => {
  it('failed 优先于数值区间（失败态数值停在中间值也说失败）', () => {
    expect(statusIndicatorState(input({ current: 0.5, failed: true }))).toBe('failed')
    expect(statusIndicatorState(input({ current: 1, failed: true }))).toBe('failed')
  })

  it('max <= min（含 0）为不确定进度，current 忽略', () => {
    expect(statusIndicatorState(input({ current: 5, max: 0, min: 0 }))).toBe('indeterminate')
    expect(statusIndicatorState(input({ current: 5, max: 2, min: 2 }))).toBe('indeterminate')
  })

  it('数值映射：<= min → idle；>= max → done；中间 → loading', () => {
    expect(statusIndicatorState(input({ current: 0, max: 10, min: 0 }))).toBe('idle')
    expect(statusIndicatorState(input({ current: 10, max: 10, min: 0 }))).toBe('done')
    expect(statusIndicatorState(input({ current: 3, max: 10, min: 0 }))).toBe('loading')
  })

  it('min 非 0 时以 min 为起点（current <= min → idle）', () => {
    expect(statusIndicatorState(input({ current: 2, max: 10, min: 2 }))).toBe('idle')
    expect(statusIndicatorState(input({ current: 3, max: 10, min: 2 }))).toBe('loading')
  })
})

describe('statusIndicatorText 文案推导', () => {
  it('失败态用 failedText（desc 只是阶段文案，不能顶掉失败结论）', () => {
    expect(statusIndicatorText(input({ failed: true, desc: '正在登录', current: 0.5 }))).toBe('失败')
  })

  it('非失败态 desc 优先（含 idle / done / loading / 不确定进度）', () => {
    expect(statusIndicatorText(input({ desc: '正在登录', current: 0 }))).toBe('正在登录')
    expect(statusIndicatorText(input({ desc: '就绪', current: 10, max: 10 }))).toBe('就绪')
    expect(statusIndicatorText(input({ desc: '查询持仓', current: 5, max: 10 }))).toBe('查询持仓')
    expect(statusIndicatorText(input({ desc: '准备', max: 0, min: 0 }))).toBe('准备')
  })

  it('无 desc 时按状态回落三态固定文案；不确定进度复用 loading 文案', () => {
    expect(statusIndicatorText(input({ current: 0, max: 10, min: 0 }))).toBe('未登录')
    expect(statusIndicatorText(input({ current: 10, max: 10, min: 0 }))).toBe('已登录')
    expect(statusIndicatorText(input({ current: 4, max: 10, min: 0 }))).toBe('登录中')
    expect(statusIndicatorText(input({ max: 0, min: 0, loadingText: '处理中' }))).toBe('处理中')
  })

  it('文案来自调用方传入的字段（资金表 idleText「未启动」/ doneText「已登录」口径）', () => {
    expect(statusIndicatorText(input({ current: 0, max: 1, min: 0, idleText: '未启动' }))).toBe('未启动')
    expect(statusIndicatorText(input({ current: 1, max: 1, min: 0, idleText: '未启动' }))).toBe('已登录')
  })
})
