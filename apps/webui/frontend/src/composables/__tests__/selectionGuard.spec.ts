import { describe, it, expect } from 'vitest'
import { shouldEmitSelection } from '../selectionGuard'

// #1378：分段控件/页签共享的选择守卫（纯函数，独立于 .vue 组件）。
// 四条否定/肯定路径各钉一条：未选中且可用才 emit，其余都不 emit。
describe('shouldEmitSelection', () => {
  it('可用且未选中的选项触发选中', () => {
    expect(shouldEmitSelection({ value: 'history' }, 'realtime', false)).toBe(true)
  })

  it('点击当前值不触发', () => {
    expect(shouldEmitSelection({ value: 'realtime' }, 'realtime', false)).toBe(false)
  })

  it('项禁用不触发（即使它不是当前值）', () => {
    expect(shouldEmitSelection({ value: 'config', disabled: true }, 'realtime', false)).toBe(false)
  })

  it('组禁用时任何选项都不触发', () => {
    expect(shouldEmitSelection({ value: 'history' }, 'realtime', true)).toBe(false)
  })

  it('数值泛型值按严格相等比较（0 与 1 不串）', () => {
    expect(shouldEmitSelection({ value: 1 }, 0, false)).toBe(true)
    expect(shouldEmitSelection({ value: 0 }, 0, false)).toBe(false)
  })
})
