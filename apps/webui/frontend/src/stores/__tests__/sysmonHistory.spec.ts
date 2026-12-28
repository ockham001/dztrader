import { describe, it, expect, vi, beforeEach } from 'vitest'
import { setActivePinia, createPinia } from 'pinia'
import {
  SYSMON_HISTORY_LEVELS,
  SYSMON_HISTORY_METRICS,
  SYSMON_HISTORY_RANGES,
  historyUnavailableText,
  useSysmonHistoryStore,
} from '../sysmonHistory'
import { sysmonApi } from '@/api/sysmon'
import type { SysmonHistoryAvailable, SysmonHistoryResponse } from '@/types/api'
import { runDataRecovery } from '@/composables/dataRecovery'

vi.mock('@/api/sysmon', () => ({
  sysmonApi: { getSnapshot: vi.fn(), setConfig: vi.fn(), getHistory: vi.fn() },
}))

/** 构造一条有 n 个点的可用响应（min/max/avg/last 各不相同便于断言包络） */
function makeAvailable(overrides: Partial<SysmonHistoryAvailable> = {}): SysmonHistoryAvailable {
  return {
    available: true,
    level: 'raw',
    metric: 'cpu.usage_ratio',
    from: 1_790_000_000,
    to: 1_790_000_600,
    interval_sec: 60,
    truncated: false,
    series: [
      {
        dimension: '',
        points: [
          { ts: 1_790_000_000, min: 0.1, max: 0.5, avg: 0.3, last: 0.2, n: 5 },
          { ts: 1_790_000_060, min: 0.2, max: 0.9, avg: 0.4, last: 0.6, n: 5 },
        ],
      },
    ],
    marks: [],
    gaps: [],
    ...overrides,
  }
}

function makeUnavailable(
  reason: 'not_found' | 'schema_mismatch' | 'open_failed',
): SysmonHistoryResponse {
  return { available: false, reason }
}

describe('useSysmonHistoryStore', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
  })

  it('load 发起查询并进入 ready（有数据）', async () => {
    vi.mocked(sysmonApi.getHistory).mockResolvedValue(makeAvailable())
    const store = useSysmonHistoryStore()

    await store.load()
    expect(sysmonApi.getHistory).toHaveBeenCalledTimes(1)
    expect(store.state).toBe('ready')
    expect(store.available).toBe(true)
    expect(store.points).toHaveLength(2)
    expect(store.effectiveLevel).toBe('raw')
    expect(store.intervalSec).toBe(60)
    expect(store.truncated).toBe(false)
  })

  it('空序列进入 empty 而不是 ready（「无数据」与「不可用」是不同事实）', async () => {
    vi.mocked(sysmonApi.getHistory).mockResolvedValue(
      makeAvailable({ series: [{ dimension: '', points: [] }], interval_sec: null }),
    )
    const store = useSysmonHistoryStore()
    await store.load()
    expect(store.state).toBe('empty')
    expect(store.available).toBe(true)
    expect(store.points).toHaveLength(0)
    expect(store.intervalSec).toBeNull()
  })

  it('可用但 series 缺失也按 empty 处理（防御异常响应）', async () => {
    vi.mocked(sysmonApi.getHistory).mockResolvedValue(
      makeAvailable({ series: [] }),
    )
    const store = useSysmonHistoryStore()
    await store.load()
    expect(store.state).toBe('empty')
  })

  it.each(['not_found', 'schema_mismatch', 'open_failed'] as const)(
    '降级为 unavailable 并保留原因：%s',
    async (reason) => {
      vi.mocked(sysmonApi.getHistory).mockResolvedValue(makeUnavailable(reason))
      const store = useSysmonHistoryStore()
      await store.load()
      // 降级不是错误：state 是 unavailable，error 保持 null
      expect(store.state).toBe('unavailable')
      expect(store.available).toBe(false)
      expect(store.unavailableReason).toBe(reason)
      expect(store.error).toBeNull()
      // 不可用时绝不产出伪造数据
      expect(store.points).toHaveLength(0)
      expect(store.marks).toHaveLength(0)
      expect(store.gaps).toHaveLength(0)
      expect(store.intervalSec).toBeNull()
      expect(store.effectiveRange).toBeNull()
    },
  )

  it('HTTP 失败记入 error 并回到 idle（可重试）', async () => {
    vi.mocked(sysmonApi.getHistory).mockRejectedValue(new Error('HTTP 500'))
    const store = useSysmonHistoryStore()
    await store.load()
    expect(store.error).toBe('HTTP 500')
    expect(store.state).toBe('idle')
    expect(store.available).toBe(false)
  })

  it('查询参数携带默认范围与粒度（to = now，from = now - 6h）', async () => {
    vi.mocked(sysmonApi.getHistory).mockResolvedValue(makeAvailable())
    const store = useSysmonHistoryStore()
    const before = Math.floor(Date.now() / 1000)
    await store.load()
    const after = Math.floor(Date.now() / 1000)

    const params = vi.mocked(sysmonApi.getHistory).mock.calls[0][0]
    expect(params?.metric).toBe(SYSMON_HISTORY_METRICS[0].key)
    expect(params?.level).toBe('auto')
    expect(params?.to).toBeGreaterThanOrEqual(before)
    expect(params?.to).toBeLessThanOrEqual(after)
    expect(params?.from).toBe((params?.to ?? 0) - SYSMON_HISTORY_RANGES[2].seconds)
    // 标量指标不带 dimension（后端会回 400）
    expect(params?.dimension).toBeUndefined()
  })

  it('setMetric / setRange / setLevel 变更后重新查询', async () => {
    vi.mocked(sysmonApi.getHistory).mockResolvedValue(makeAvailable())
    const store = useSysmonHistoryStore()
    await store.load()
    expect(sysmonApi.getHistory).toHaveBeenCalledTimes(1)

    await store.setMetric(SYSMON_HISTORY_METRICS[1].key)
    expect(store.metricKey).toBe(SYSMON_HISTORY_METRICS[1].key)
    expect(sysmonApi.getHistory).toHaveBeenCalledTimes(2)

    await store.setRange(SYSMON_HISTORY_RANGES[0].seconds)
    expect(store.rangeSeconds).toBe(SYSMON_HISTORY_RANGES[0].seconds)
    expect(sysmonApi.getHistory).toHaveBeenCalledTimes(3)

    await store.setLevel('minute')
    expect(store.level).toBe('minute')
    expect(sysmonApi.getHistory).toHaveBeenCalledTimes(4)
  })

  it('值未变化时不重复查询（避免无意义请求）', async () => {
    vi.mocked(sysmonApi.getHistory).mockResolvedValue(makeAvailable())
    const store = useSysmonHistoryStore()
    await store.load()
    expect(sysmonApi.getHistory).toHaveBeenCalledTimes(1)

    await store.setMetric(store.metricKey)
    await store.setRange(store.rangeSeconds)
    await store.setLevel(store.level)
    expect(sysmonApi.getHistory).toHaveBeenCalledTimes(1)
  })

  it('丢弃过期响应（快速切换时前一次请求后返回不覆盖新结果）', async () => {
    let resolveFirst: ((value: SysmonHistoryResponse) => void) | undefined
    const first = new Promise<SysmonHistoryResponse>((resolve) => { resolveFirst = resolve })
    vi.mocked(sysmonApi.getHistory)
      .mockReturnValueOnce(first)
      .mockResolvedValueOnce(makeAvailable({ metric: 'memory.used_ratio' }))

    const store = useSysmonHistoryStore()
    const firstLoad = store.load()
    await store.setMetric('memory.used_ratio')  // 第二次先完成
    expect(store.state).toBe('ready')

    // 第一次（慢）此时才返回：不得覆盖已生效的新结果
    resolveFirst?.(makeAvailable({ series: [{ dimension: '', points: [] }] }))
    await firstLoad
    expect(store.state).toBe('ready')
    expect(store.points).toHaveLength(2)
  })

  it('标记与缺口透传，截断标志透传', async () => {
    vi.mocked(sysmonApi.getHistory).mockResolvedValue(
      makeAvailable({
        truncated: true,
        marks: [{ ts: 1_790_000_120, kind: 'restart', detail: 'recover' }],
        gaps: [{ from: 1_790_000_120, to: 1_790_000_600, kind: 'restart' }],
      }),
    )
    const store = useSysmonHistoryStore()
    await store.load()
    expect(store.truncated).toBe(true)
    expect(store.marks).toHaveLength(1)
    expect(store.marks[0].kind).toBe('restart')
    expect(store.gaps).toHaveLength(1)
    expect(store.gaps[0].kind).toBe('restart')
  })

  it('历史查询失败后可重试成功（状态从 idle 恢复到 ready）', async () => {
    // 可观察行为：失败不是终态，重试能把视图恢复正常（而不是卡在错误态）
    vi.mocked(sysmonApi.getHistory).mockRejectedValueOnce(new Error('HTTP 500'))
    const store = useSysmonHistoryStore()
    await store.load()
    expect(store.state).toBe('idle')
    expect(store.error).toBe('HTTP 500')

    vi.mocked(sysmonApi.getHistory).mockResolvedValueOnce(makeAvailable())
    await store.load()
    expect(store.state).toBe('ready')
    expect(store.error).toBeNull()
    expect(store.points).toHaveLength(2)
  })

  it('有效范围秒数反映截断后的实际覆盖（供视图提示用户）', async () => {
    const fullRange = { from: 1_790_000_000, to: 1_790_021_600 }  // 6 小时
    vi.mocked(sysmonApi.getHistory).mockResolvedValue(
      makeAvailable({ from: fullRange.from, to: fullRange.to }),
    )
    const store = useSysmonHistoryStore()
    await store.load()
    expect(store.effectiveRangeSeconds).toBe(21_600)

    // 截断后 from 前移：实际覆盖变短，视图据此显示「实际覆盖最近 X」
    vi.mocked(sysmonApi.getHistory).mockResolvedValue(
      makeAvailable({ from: fullRange.to - 900, to: fullRange.to, truncated: true }),
    )
    await store.load()
    expect(store.effectiveRangeSeconds).toBe(900)
    expect(store.truncated).toBe(true)
  })

})

describe('历史视图的选项常量', () => {
  it('指标键与契约（libs/sysmonstore 宽表逻辑键）一致', () => {
    // 后端对未注册的指标键回 400，因此这些键必须是真实存在的宽表逻辑键
    expect(SYSMON_HISTORY_METRICS.map(m => m.key)).toEqual([
      'cpu.usage_ratio',
      'cpu.load_average.one',
      'cpu.load_average.five',
      'cpu.load_average.fifteen',
      'cpu.context_switches_per_sec',
      'cpu.interrupts_per_sec',
      'memory.used_ratio',
      'memory.used_bytes',
      'memory.available_bytes',
      'swap.used_ratio',
      'shm_dir.total_bytes',
      'shm_dir.page_files',
    ])
    // 每个指标都必须声明展示形态（视图据 format 决定百分比/容量/计数/数值）
    for (const metric of SYSMON_HISTORY_METRICS) {
      expect(['ratio', 'bytes', 'count', 'number']).toContain(metric.format)
      expect(metric.label.length).toBeGreaterThan(0)
    }
    // 计数类指标必须用 count 档（AC3：计数取整带千分位，不能与负载共用 number 档）
    const pageFiles = SYSMON_HISTORY_METRICS.find(metric => metric.key === 'shm_dir.page_files')
    expect(pageFiles?.format).toBe('count')
  })

  it('时间范围与粒度选项非空且粒度含 auto/raw/minute', () => {
    expect(SYSMON_HISTORY_RANGES.length).toBeGreaterThanOrEqual(3)
    for (const range of SYSMON_HISTORY_RANGES) {
      expect(range.seconds).toBeGreaterThan(0)
    }
    expect(SYSMON_HISTORY_LEVELS.map(l => l.value)).toEqual(['auto', 'raw', 'minute'])
  })

  it('不可用原因都有对应文案（三种降级路径不出现空文案）', () => {
    for (const reason of ['not_found', 'schema_mismatch', 'open_failed'] as const) {
      expect(historyUnavailableText(reason).length).toBeGreaterThan(0)
    }
  })
})

// ===== #1235：断线重连后的数据面恢复（ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条）=====
describe('useSysmonHistoryStore #1235 重连数据面恢复', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
  })

  it('仅实例化未 load → 重连不查询', async () => {
    useSysmonHistoryStore()

    await runDataRecovery()

    expect(sysmonApi.getHistory).not.toHaveBeenCalled()
  })

  it('load 后重连按当前 metric/range/level 重拉', async () => {
    vi.mocked(sysmonApi.getHistory).mockResolvedValue(makeAvailable())
    const store = useSysmonHistoryStore()
    await store.load()
    expect(store.initialized).toBe(true)
    await store.setMetric(SYSMON_HISTORY_METRICS[1].key)
    await store.setRange(SYSMON_HISTORY_RANGES[0].seconds)
    await store.setLevel('minute')
    expect(sysmonApi.getHistory).toHaveBeenCalledTimes(4)

    await runDataRecovery()

    expect(sysmonApi.getHistory).toHaveBeenCalledTimes(5)
    const params = vi.mocked(sysmonApi.getHistory).mock.calls[4][0]
    expect(params?.metric).toBe(SYSMON_HISTORY_METRICS[1].key)
    expect(params?.level).toBe('minute')
    expect(params?.from).toBe((params?.to ?? 0) - SYSMON_HISTORY_RANGES[0].seconds)
  })

  it('失败（state=idle + error）后重连成功恢复 response/state 并清 error', async () => {
    vi.mocked(sysmonApi.getHistory).mockRejectedValue(new Error('HTTP 500'))
    const store = useSysmonHistoryStore()
    await store.load()
    expect(store.state).toBe('idle')
    expect(store.error).toBe('HTTP 500')
    expect(store.response).toBeNull()

    vi.mocked(sysmonApi.getHistory).mockResolvedValue(makeAvailable())
    await runDataRecovery()

    expect(store.state).toBe('ready')
    expect(store.response).not.toBeNull()
    expect(store.error).toBeNull()
    expect(store.points).toHaveLength(2)
  })
})
