// 策略控制台实时输出 hub 与边界去重纯函数（#1012，契约 webui-ws §2.3/§5 第 24 条）：
// 覆盖 normalize 合法/非法载荷、监听注册/分发/退订/reset、以及
// findBoundaryDuplicateHistoryId 的方向+内容配对、时间窗（含边界与自定义窗口）、
// 未认领历史行集合（claimed）、取最小时间差、无匹配返回 null。
import { describe, it, expect, vi, afterEach } from 'vitest'
import {
  STRATEGY_CONSOLE_OVERLAP_WINDOW_MS,
  findBoundaryDuplicateHistoryId,
  normalizeStrategyOutputPayload,
  normalizeStrategyOutputUnsubscribedPayload,
  notifyStrategyOutput,
  notifyStrategyOutputUnsubscribed,
  onStrategyOutput,
  onStrategyOutputUnsubscribed,
  resetStrategyConsoleLiveForTest,
  type StrategyConsoleHistoryRow,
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
