// 策略控制台实时输出 hub、边界去重与展示行合成纯函数（#1012 / #1173，契约 webui-ws §2.3/§5 第 24 条）：
// 覆盖 normalize 合法/非法载荷、监听注册/分发/退订/reset、以及
// findBoundaryDuplicateHistoryId 的方向+内容配对、时间窗（含边界与自定义窗口）、
// 未认领历史行集合（claimed）、取最小时间差、无匹配返回 null；
// mergeStrategyConsoleRows 的历史倒序→正序、实时按到达顺序追加、边界去重与正序合成。
import { describe, it, expect, vi, afterEach } from 'vitest'
import {
  STRATEGY_CONSOLE_BOTTOM_THRESHOLD_PX,
  STRATEGY_CONSOLE_OVERLAP_WINDOW_MS,
  findBoundaryDuplicateHistoryId,
  mergeStrategyConsoleRows,
  normalizeStrategyOutputPayload,
  normalizeStrategyOutputUnsubscribedPayload,
  notifyStrategyOutput,
  notifyStrategyOutputUnsubscribed,
  onStrategyOutput,
  onStrategyOutputUnsubscribed,
  resetStrategyConsoleLiveForTest,
  type StrategyConsoleHistoryRow,
  type StrategyConsoleLiveEntry,
} from '../strategyConsoleLive'
import type { StrategyOutputPayload } from '@/types/generated'

afterEach(() => {
  resetStrategyConsoleLiveForTest()
  vi.restoreAllMocks()
})

describe('normalizeStrategyOutputPayload（契约 webui-ws §2.3）', () => {
  it('合法载荷归一（in/out、ts 整数、content 可为空串）', () => {
    expect(normalizeStrategyOutputPayload({
      strategy_id: 'stg_x', direction: 'out', ts: 1700000000123, content: 'hello',
    })).toEqual({ strategy_id: 'stg_x', direction: 'out', ts: 1700000000123, content: 'hello' })
    expect(normalizeStrategyOutputPayload({
      strategy_id: 'stg_x', direction: 'in', ts: 0, content: '',
    })).toEqual({ strategy_id: 'stg_x', direction: 'in', ts: 0, content: '' })
  })

  it.each<[string, unknown]>([
    ['null', null],
    ['数组', []],
    ['字符串', 'strategy_output'],
    ['缺字段', { strategy_id: 'stg_x', direction: 'out', ts: 1 }],
    ['strategy_id 空串', { strategy_id: '', direction: 'out', ts: 1, content: 'x' }],
    ['strategy_id 非字符串', { strategy_id: 1, direction: 'out', ts: 1, content: 'x' }],
    ['direction 非法', { strategy_id: 'stg_x', direction: 'side', ts: 1, content: 'x' }],
    ['ts 非 number', { strategy_id: 'stg_x', direction: 'out', ts: '1', content: 'x' }],
    ['ts NaN', { strategy_id: 'stg_x', direction: 'out', ts: Number.NaN, content: 'x' }],
    ['ts Infinity', { strategy_id: 'stg_x', direction: 'out', ts: Number.POSITIVE_INFINITY, content: 'x' }],
    ['ts 非整数', { strategy_id: 'stg_x', direction: 'out', ts: 1.5, content: 'x' }],
    ['content 非字符串', { strategy_id: 'stg_x', direction: 'out', ts: 1, content: null }],
  ])('非法载荷丢弃：%s', (_label, raw) => {
    expect(normalizeStrategyOutputPayload(raw)).toBeNull()
  })
})

describe('normalizeStrategyOutputUnsubscribedPayload（契约 webui-ws §2.3）', () => {
  it('合法载荷归一；未知 reason 原样透传（允许文案映射兜底）', () => {
    expect(normalizeStrategyOutputUnsubscribedPayload({
      strategy_id: 'stg_x', reason: 'send failures',
    })).toEqual({ strategy_id: 'stg_x', reason: 'send failures' })
    expect(normalizeStrategyOutputUnsubscribedPayload({
      strategy_id: 'stg_x', reason: 'strategy_removed',
    })).toEqual({ strategy_id: 'stg_x', reason: 'strategy_removed' })
    expect(normalizeStrategyOutputUnsubscribedPayload({
      strategy_id: 'stg_x', reason: 'brand_new_reason',
    })).toEqual({ strategy_id: 'stg_x', reason: 'brand_new_reason' })
  })

  it.each<[string, unknown]>([
    ['null', null],
    ['数组', []],
    ['缺 reason', { strategy_id: 'stg_x' }],
    ['strategy_id 空串', { strategy_id: '', reason: 'send failures' }],
    ['reason 空串', { strategy_id: 'stg_x', reason: '' }],
    ['reason 非字符串', { strategy_id: 'stg_x', reason: 1 }],
  ])('非法载荷丢弃：%s', (_label, raw) => {
    expect(normalizeStrategyOutputUnsubscribedPayload(raw)).toBeNull()
  })
})

describe('实时输出事件 hub（wsHandlers → 面板）', () => {
  it('监听注册/退订：notify 归一后分发，非法载荷不调用监听器', () => {
    const received: StrategyOutputPayload[] = []
    const listener = vi.fn((payload: StrategyOutputPayload) => received.push(payload))
    const off = onStrategyOutput(listener)

    notifyStrategyOutput({ strategy_id: 'stg_x', direction: 'out', ts: 1700000000123, content: 'one' })
    notifyStrategyOutput({ strategy_id: '', direction: 'out', ts: 1, content: 'bad' })
    notifyStrategyOutput('not-object')

    expect(listener).toHaveBeenCalledTimes(1)
    expect(received).toEqual([
      { strategy_id: 'stg_x', direction: 'out', ts: 1700000000123, content: 'one' },
    ])

    off()
    notifyStrategyOutput({ strategy_id: 'stg_x', direction: 'out', ts: 2, content: 'after-off' })
    expect(listener).toHaveBeenCalledTimes(1)
  })

  it('退订通知监听：合法/未知 reason 分发，非法载荷不调用；多监听器互不干扰', () => {
    const first = vi.fn()
    const second = vi.fn()
    const offFirst = onStrategyOutputUnsubscribed(first)
    onStrategyOutputUnsubscribed(second)

    notifyStrategyOutputUnsubscribed({ strategy_id: 'stg_x', reason: 'send failures' })
    notifyStrategyOutputUnsubscribed({ strategy_id: 'stg_x', reason: 'brand_new_reason' })
    notifyStrategyOutputUnsubscribed({ strategy_id: 'stg_x', reason: '' })

    expect(first).toHaveBeenCalledTimes(2)
    expect(first).toHaveBeenNthCalledWith(1, { strategy_id: 'stg_x', reason: 'send failures' })
    expect(first).toHaveBeenNthCalledWith(2, { strategy_id: 'stg_x', reason: 'brand_new_reason' })
    expect(second).toHaveBeenCalledTimes(2)

    offFirst()
    notifyStrategyOutputUnsubscribed({ strategy_id: 'stg_x', reason: 'strategy_removed' })
    expect(first).toHaveBeenCalledTimes(2)
    expect(second).toHaveBeenCalledTimes(3)
  })

  it('resetStrategyConsoleLiveForTest 清空所有监听器', () => {
    const outputListener = vi.fn()
    const unsubscribedListener = vi.fn()
    onStrategyOutput(outputListener)
    onStrategyOutputUnsubscribed(unsubscribedListener)

    resetStrategyConsoleLiveForTest()
    notifyStrategyOutput({ strategy_id: 'stg_x', direction: 'out', ts: 1, content: 'x' })
    notifyStrategyOutputUnsubscribed({ strategy_id: 'stg_x', reason: 'send failures' })

    expect(outputListener).not.toHaveBeenCalled()
    expect(unsubscribedListener).not.toHaveBeenCalled()
  })
})

describe('findBoundaryDuplicateHistoryId（边界去重纯函数）', () => {
  const history: StrategyConsoleHistoryRow[] = [
    { id: 10, direction: 'out', ts: 100_000, content: 'same' },
    { id: 9, direction: 'out', ts: 99_500, content: 'same' },
    { id: 8, direction: 'in', ts: 100_000, content: 'same' },
    { id: 7, direction: 'out', ts: 100_000, content: 'other' },
  ]
  const live = { direction: 'out' as const, ts: 100_100, content: 'same' }

  it('默认窗口常量 = 5000ms', () => {
    expect(STRATEGY_CONSOLE_OVERLAP_WINDOW_MS).toBe(5000)
  })

  it('方向与内容都相同且窗口内：取时间差最小的未认领历史行 id', () => {
    // id 10 差 100ms；id 9 差 600ms → 取更近的 10
    expect(findBoundaryDuplicateHistoryId(history, live, new Set())).toBe(10)
    // 认领 10 后，同一 live 可匹配 id 9（仍按未认领集合计算）
    expect(findBoundaryDuplicateHistoryId(history, live, new Set([10]))).toBe(9)
  })

  it('方向不同 / 内容不同不配对', () => {
    expect(findBoundaryDuplicateHistoryId(
      history, { direction: 'in', ts: 100_000, content: 'same' }, new Set(),
    )).toBe(8)
    expect(findBoundaryDuplicateHistoryId(
      history, { direction: 'out', ts: 100_000, content: 'nope' }, new Set(),
    )).toBeNull()
  })

  it('时间差超过窗口不配对；等于窗口算配对；支持自定义窗口', () => {
    const far = { direction: 'out' as const, ts: 160_000, content: 'same' }
    expect(findBoundaryDuplicateHistoryId(history, far, new Set())).toBeNull()

    const edge = { direction: 'out' as const, ts: 105_000, content: 'same' }
    // 与 id 10 差 5000ms（等于默认窗口）→ 配对（注意 id 9 差 5500ms 超窗）
    expect(findBoundaryDuplicateHistoryId(history, edge, new Set())).toBe(10)

    const customWindow = { direction: 'out' as const, ts: 100_050, content: 'same' }
    expect(findBoundaryDuplicateHistoryId(history, customWindow, new Set(), 60)).toBe(10)
    expect(findBoundaryDuplicateHistoryId(
      history, { direction: 'out', ts: 100_200, content: 'same' }, new Set(), 60,
    )).toBeNull()
  })

  it('全部匹配行已认领 / 历史为空 → null', () => {
    const onlyOne: StrategyConsoleHistoryRow[] = [
      { id: 1, direction: 'out', ts: 100_000, content: 'same' },
    ]
    expect(findBoundaryDuplicateHistoryId(onlyOne, live, new Set([1]))).toBeNull()
    expect(findBoundaryDuplicateHistoryId([], live, new Set())).toBeNull()
  })
})

describe('mergeStrategyConsoleRows（展示顺序 + 边界去重纯函数，#1173）', () => {
  function historyRow(
    id: number,
    overrides: Partial<StrategyConsoleHistoryRow> = {},
  ): StrategyConsoleHistoryRow {
    return { id, direction: 'out', ts: 100_000 + id, content: `h-${id}`, ...overrides }
  }

  function liveEntry(
    seq: number,
    overrides: Partial<StrategyOutputPayload> = {},
  ): StrategyConsoleLiveEntry {
    return {
      seq,
      message: {
        strategy_id: 'stg_x',
        direction: 'out',
        ts: 100_000,
        content: `l-${seq}`,
        ...overrides,
      },
    }
  }

  it('贴底跟随阈值常量 = 24px', () => {
    expect(STRATEGY_CONSOLE_BOTTOM_THRESHOLD_PX).toBe(24)
  })

  it('历史（服务端按 id 倒序返回）反转为时间正序：最旧在上、最新在下，行形状与 key 保持', () => {
    const history: StrategyConsoleHistoryRow[] = [
      historyRow(3, { direction: 'out', ts: 300, content: 'newest' }),
      historyRow(2, { direction: 'in', ts: 200, content: 'middle' }),
      historyRow(1, { direction: 'out', ts: 100, content: 'oldest' }),
    ]
    const rows = mergeStrategyConsoleRows(history, [])
    expect(rows.map(row => row.key)).toEqual(['h-1', 'h-2', 'h-3'])
    expect(rows.map(row => row.id)).toEqual([1, 2, 3])
    expect(rows.map(row => row.content)).toEqual(['oldest', 'middle', 'newest'])
    expect(rows.map(row => row.direction)).toEqual(['out', 'in', 'out'])
    expect(rows.map(row => row.ts)).toEqual([100, 200, 300])
    expect(rows.every(row => row.live === false)).toBe(true)
  })

  it('实时条目（含 direction="in" 回显）按到达顺序追加到底部，key=l-<seq> 且 id=null', () => {
    const history = [
      historyRow(2, { ts: 200, content: 'h-2' }),
      historyRow(1, { ts: 100, content: 'h-1' }),
    ]
    const liveEntries: StrategyConsoleLiveEntry[] = [
      liveEntry(1, { direction: 'out', ts: 201, content: 'live-a' }),
      liveEntry(2, { direction: 'in', ts: 202, content: 'echo-b' }),
    ]
    const rows = mergeStrategyConsoleRows(history, liveEntries)
    expect(rows.map(row => row.key)).toEqual(['h-1', 'h-2', 'l-1', 'l-2'])
    expect(rows.map(row => row.content)).toEqual(['h-1', 'h-2', 'live-a', 'echo-b'])
    expect(rows.map(row => row.direction)).toEqual(['out', 'out', 'out', 'in'])
    expect(rows.slice(2).map(row => row.live)).toEqual([true, true])
    expect(rows.slice(2).map(row => row.id)).toEqual([null, null])
  })

  it('无匹配历史时重复实时行都保留，且按到达顺序排列', () => {
    const liveEntries = [
      liveEntry(1, { ts: 100, content: 'dup' }),
      liveEntry(2, { ts: 110, content: 'dup' }),
    ]
    const rows = mergeStrategyConsoleRows([], liveEntries)
    expect(rows.map(row => row.key)).toEqual(['l-1', 'l-2'])
    expect(rows.map(row => row.content)).toEqual(['dup', 'dup'])
  })

  it('实时先到：按到达顺序保留；历史到达后命中的实时被去重、未命中的追加在历史之后', () => {
    const T = 1_700_000_000_000
    const liveEntries = [
      liveEntry(1, { ts: T + 30, content: 'boundary' }),
      liveEntry(2, { ts: T + 40, content: 'fresh-live' }),
    ]
    // 历史首屏到达前：仅实时行，按到达顺序排列
    expect(mergeStrategyConsoleRows([], liveEntries).map(row => row.key))
      .toEqual(['l-1', 'l-2'])
    // 历史到达后：boundary 被 id=5 历史行认领（不显示），fresh-live 保留在历史之后
    const history = [historyRow(5, { ts: T, content: 'boundary' })]
    const rows = mergeStrategyConsoleRows(history, liveEntries)
    expect(rows.map(row => row.key)).toEqual(['h-5', 'l-2'])
    expect(rows.map(row => row.content)).toEqual(['boundary', 'fresh-live'])
  })

  it('方向不同不误吞：同内容同时间窗但 direction 不同的实时行保留', () => {
    const T = 1_700_000_000_000
    const history = [historyRow(7, { direction: 'in', ts: T, content: 'echo' })]
    const liveEntries = [liveEntry(1, { direction: 'out', ts: T, content: 'echo' })]
    const rows = mergeStrategyConsoleRows(history, liveEntries)
    expect(rows.map(row => row.key)).toEqual(['h-7', 'l-1'])
    expect(rows.map(row => row.direction)).toEqual(['in', 'out'])
  })

  it('一行历史只消一条实时：窗口内同方向同内容两条实时只去重先到达的一条，另一条保留', () => {
    const T = 1_700_000_000_000
    const history = [historyRow(7, { direction: 'in', ts: T, content: 'echo' })]
    const liveEntries = [
      liveEntry(1, { direction: 'in', ts: T + 5, content: 'echo' }),
      liveEntry(2, { direction: 'in', ts: T + 6, content: 'echo' }),
      liveEntry(3, { direction: 'out', ts: T, content: 'echo' }),
      liveEntry(4, { direction: 'out', ts: T + 60_000, content: 'echo' }),
    ]
    const rows = mergeStrategyConsoleRows(history, liveEntries)
    // h-7 认领 seq1；seq2（同内容第二条 in）、seq3（out 方向不同）、seq4（窗口外）保留
    expect(rows.map(row => row.key)).toEqual(['h-7', 'l-2', 'l-3', 'l-4'])
    expect(rows.map(row => row.direction)).toEqual(['in', 'in', 'out', 'out'])
    expect(rows.slice(1).every(row => row.live)).toBe(true)
  })
})
