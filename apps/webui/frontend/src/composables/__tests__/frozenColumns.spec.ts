import { describe, it, expect } from 'vitest'
import {
  FROZEN_COLUMN_OFFSET_VAR,
  frozenColumnOffsetStyle,
  frozenColumnOffsets,
} from '../frozenColumns'

// #1231 冻结列偏移 helper：冻结列按渲染顺序连续排列，sticky left 偏移 = 前序冻结列宽度之和；
// CSS 侧 `dashboard.css` 的 `.frozen { left: var(--frozen-column-offset, 0px) }` 消费内联样式变量。
// 判定重点：首列 0、多列累计、非有限 / 负数宽度按 0 计（不写出 NaNpx / 负偏移）。

describe('#1231 frozenColumns 冻结列偏移 helper', () => {
  it('FROZEN_COLUMN_OFFSET_VAR 是 CSS 自定义属性名', () => {
    expect(FROZEN_COLUMN_OFFSET_VAR).toBe('--frozen-column-offset')
  })

  it('frozenColumnOffsets([]) 返回 []', () => {
    expect(frozenColumnOffsets([])).toEqual([])
  })

  it('单列偏移为 0', () => {
    expect(frozenColumnOffsets([120])).toEqual([0])
  })

  it('多列累计前序列宽（首列 0，后列累计）', () => {
    expect(frozenColumnOffsets([120, 140, 150])).toEqual([0, 120, 260])
    expect(frozenColumnOffsets([184, 120, 640, 274])).toEqual([0, 184, 304, 944])
  })

  it('非有限 / 负数宽度按 0 计，不污染后续累计偏移', () => {
    expect(frozenColumnOffsets([Number.NaN, -50, 0, 100, Number.POSITIVE_INFINITY]))
      .toEqual([0, 0, 0, 0, 100])
    expect(frozenColumnOffsets([100, -10, 200])).toEqual([0, 100, 100])
  })

  it('frozenColumnOffsetStyle 返回 --frozen-column-offset 的 px 字符串', () => {
    const style = frozenColumnOffsetStyle(120)
    expect(style).toEqual({ '--frozen-column-offset': '120px' })
    expect(Object.keys(style)).toEqual([FROZEN_COLUMN_OFFSET_VAR])
    expect((style as Record<string, unknown>)['--frozen-column-offset']).toBe('120px')
  })

  it('frozenColumnOffsetStyle：0 输出 0px；负数 / NaN / Infinity 收敛为 0px', () => {
    expect(frozenColumnOffsetStyle(0)).toEqual({ '--frozen-column-offset': '0px' })
    expect(frozenColumnOffsetStyle(-30)).toEqual({ '--frozen-column-offset': '0px' })
    expect(frozenColumnOffsetStyle(Number.NaN)).toEqual({ '--frozen-column-offset': '0px' })
    expect(frozenColumnOffsetStyle(Number.POSITIVE_INFINITY))
      .toEqual({ '--frozen-column-offset': '0px' })
  })
})
