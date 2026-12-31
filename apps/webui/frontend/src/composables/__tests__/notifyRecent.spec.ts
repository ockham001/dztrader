// 通知折叠最近明细的展示口径纯函数（#1312；契约 notify-ui / ADR 0098 决策 7）。
//
// 期望值全部是**手写字面量**——不拿实现自己的输出当 oracle。覆盖：主展示取 recent 末项 /
// 无 recent 回落顶层 message、展开项最新在前、摘要「最近 N 条，共 count 次」、可展开判定。
import { describe, it, expect } from 'vitest'
import {
  notifyCanExpand, notifyDisplayMessage, notifyExpandLabel, notifyRecentItems, notifyRecentSummary,
} from '../notifyRecent'
import type { NotifyRecentItem } from '@/stores/notify'

const RECENT: NotifyRecentItem[] = [
  { timestamp: 100_000, message: '第一次失败' },
  { timestamp: 200_000, message: '第二次失败' },
  { timestamp: 300_000, message: '最近一次失败' },
]

describe('#1312 notifyDisplayMessage 主展示文案', () => {
  it('有非空 recent → 取末项（最新一条）的正文，而不是顶层首条', () => {
    const item = { message: '顶层首条正文', recent: RECENT }
    expect(notifyDisplayMessage(item)).toBe('最近一次失败')
  })

  it('无 recent（旧数据 / 未折叠）→ 回落顶层 message', () => {
    expect(notifyDisplayMessage({ message: '旧数据正文' })).toBe('旧数据正文')
  })

  it('recent 为空数组 → 按无 recent 处理，回落顶层 message', () => {
    expect(notifyDisplayMessage({ message: '空明细正文', recent: [] })).toBe('空明细正文')
  })
})

describe('#1312 notifyRecentItems 展开明细', () => {
  it('按最新在前返回（recent 倒序副本），不修改原数组', () => {
    const original = [...RECENT]
    const items = notifyRecentItems({ recent: original })
    expect(items.map(i => i.message)).toEqual(['最近一次失败', '第二次失败', '第一次失败'])
    expect(items.map(i => i.timestamp)).toEqual([300_000, 200_000, 100_000])
    // 倒序副本：原数组顺序保持不变
    expect(original).toEqual(RECENT)
  })

  it('无 recent / 空 recent → 空数组', () => {
    expect(notifyRecentItems({})).toEqual([])
    expect(notifyRecentItems({ recent: [] })).toEqual([])
  })
})

describe('#1312 notifyRecentSummary 折叠摘要', () => {
  it('count > recent.length → 「最近 N 条，共 count 次」', () => {
    const recent: NotifyRecentItem[] = Array.from({ length: 20 }, (_, i) => ({
      timestamp: (i + 1) * 1000,
      message: `事件 ${i + 1}`,
    }))
    expect(notifyRecentSummary({ count: 25, recent })).toBe('最近 20 条，共 25 次')
    expect(notifyRecentSummary({ count: 5, recent: RECENT })).toBe('最近 3 条，共 5 次')
  })

  it('count 等于 recent.length → 无摘要', () => {
    expect(notifyRecentSummary({ count: 3, recent: RECENT })).toBe('')
    expect(notifyRecentSummary({ count: 1, recent: [RECENT[0]] })).toBe('')
  })

  it('无 recent 或 count=1 → 无摘要', () => {
    expect(notifyRecentSummary({ count: 5 })).toBe('')
    expect(notifyRecentSummary({ count: 1, recent: RECENT })).toBe('')
  })
})

describe('#1312 notifyCanExpand 可展开判定', () => {
  it('有非空 recent → 可展开', () => {
    expect(notifyCanExpand({ recent: RECENT })).toBe(true)
  })

  it('无 recent / 空 recent → 不可展开', () => {
    expect(notifyCanExpand({})).toBe(false)
    expect(notifyCanExpand({ recent: [] })).toBe(false)
  })
})

describe('#1312 notifyExpandLabel 展开/收起按钮文案', () => {
  it('折叠态 → 「展开最近 N 条」（N = recent 长度）', () => {
    expect(notifyExpandLabel({ recent: RECENT }, false)).toBe('展开最近 3 条')
    expect(notifyExpandLabel({ recent: [RECENT[0]] }, false)).toBe('展开最近 1 条')
  })

  it('展开态 → 「收起」', () => {
    expect(notifyExpandLabel({ recent: RECENT }, true)).toBe('收起')
  })

  it('无 recent 时按 0 条兜底（调用方由 notifyCanExpand 门控不渲染）', () => {
    expect(notifyExpandLabel({}, false)).toBe('展开最近 0 条')
  })
})
