import { describe, it, expect, beforeEach, afterEach, vi } from 'vitest'
import { nextTick } from 'vue'
import { setActivePinia, createPinia } from 'pinia'
import { useLogsStore, logPending } from '../logs'
import { useSystemStore } from '@/stores/system'
import { useProcessStore } from '@/stores/process'
import { useToastStore } from '@/stores/toast'
import * as logsApi from '@/api/logs'
import { runDataRecovery } from '@/composables/dataRecovery'
import type { LogFile, LogLine, LogContent, LogStats, LogAggregate, TimelineBucket } from '@/types/api'
import { nonStrategyConfig, strategyConfig } from '@/test-utils/processConfig'

const mkFile = (i: number): LogFile => ({
  name: `f${i}.log`, logger: 'dztraderd', size: 1, mtime: '', path: `/logs/f${i}.log`,
})

const mkLine = (n: number, over: Partial<LogLine> = {}): LogLine => ({
  n,
  ts: '2026-12-28T10:00:00.000000000+08:00',
  level: 'info',
  logger: 'dztraderd',
  func: 'main',
  file: 'main.cpp',
  line: n,
  pid: '1',
  tid: '2',
  msg: `line ${n}`,
  raw: `line ${n}`,
  parsed: true,
  ...over,
})

/** 让出若干微任务，等 mock 的已决 Promise 链走完（本文件用 fake timers，不能用 setTimeout 版 flushPromises） */
async function drainMicrotasks(): Promise<void> {
  for (let i = 0; i < 10; i++) await Promise.resolve()
}

// Mock the API module
vi.mock('@/api/logs', () => ({
  logsApi: {
    files: vi.fn(),
    content: vi.fn(),
    stats: vi.fn(),
    aggregate: vi.fn(),
    timeline: vi.fn(),
    setLevel: vi.fn(),
    flush: vi.fn(),
  },
}))

describe('useLogsStore', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    // logPending 领域独立实例（pending + timers）——每个用例前重置
    logPending.__resetForTests()
    vi.useFakeTimers()
  })
  afterEach(() => {
    vi.useRealTimers()
  })

  it('starts with empty state', () => {
    const store = useLogsStore()
    expect(store.files).toEqual([])
    expect(store.lines).toEqual([])
    expect(store.selectedFile).toBe('')
    expect(store.tailEnabled).toBe(false)
    expect(store.browserTab).toBe('viewer')
  })

  it('loadFiles fetches and stores files', async () => {
    const mockFiles = [
      { name: 'dztraderd.log', logger: 'dztraderd', size: 1024, mtime: '2026-07-13T14:00:00', path: '/tmp/dztraderd.log' },
    ]
    vi.mocked(logsApi.logsApi.files).mockResolvedValue(mockFiles)

    const store = useLogsStore()
    await store.loadFiles(true)

    expect(store.files).toEqual(mockFiles)
    expect(store.filesLoading).toBe(false)
  })

  it('loadContent fetches and stores content', async () => {
    const mockContent = {
      lines: [
        { n: 1, ts: '2026-07-13T14:23:45.000000000+08:00', level: 'info', logger: 'dztraderd', func: 'main', file: 'main.cpp', line: 42, pid: '1', tid: '2', msg: 'hello', raw: 'raw line', parsed: true },
      ],
      total: 1,
    }
    vi.mocked(logsApi.logsApi.content).mockResolvedValue(mockContent)

    const store = useLogsStore()
    store.selectedFile = 'dztraderd.log'
    await store.loadContent()

    expect(store.lines).toHaveLength(1)
    expect(store.lines[0].level).toBe('info')
    expect(store.totalLines).toBe(1)
  })

  it('appendLogLine adds a line for real-time tail', () => {
    const store = useLogsStore()
    const line = { n: 99, ts: '', level: 'warning', logger: '', func: '', file: '', line: 0, pid: '', tid: '', msg: 'tail', raw: 'tail', parsed: true }
    store.appendLogLine(line)
    expect(store.lines).toHaveLength(1)
    expect(store.totalLines).toBe(1)
  })

  it('appendLogLine caps at 10000 entries', () => {
    const store = useLogsStore()
    // Add 10005 lines
    for (let i = 0; i < 10005; i++) {
      store.appendLogLine({
        n: i, ts: '', level: 'info', logger: '', func: '', file: '',
        line: 0, pid: '', tid: '', msg: `line ${i}`, raw: '', parsed: true,
      })
    }
    // Array should be capped at 10000
    expect(store.lines.length).toBe(10000)
    // Oldest 5 should be removed (first entry is now n=5)
    expect(store.lines[0].n).toBe(5)
    // totalLines tracks total received, not array size
    expect(store.totalLines).toBe(10005)
  })

  it('setProcessLevel dispatch: pending 保持直到 log_config 推送（契约 log）', async () => {
    vi.mocked(logsApi.logsApi.setLevel).mockResolvedValue({
      results: [{ name: 'dztraderd', ok: true, old: 'info', new: 'warning' }],
    })
    const store = useLogsStore()
    store.processes = [{ name: 'dztraderd', type: '主进程', level: 'info' }]
    const { pending } = logPending
    const p = store.setProcessLevel('dztraderd', 'warning')
    const ok = await p
    expect(ok).toBe(true)
    // 实参锚定：单目标只发本进程（契约 rest POST /api/logs/level）
    expect(logsApi.logsApi.setLevel).toHaveBeenCalledWith(['dztraderd'], 'warning')
    // HTTP 成功≠已生效: pending 保持（keepPendingOnSuccess），级别不乐观更新
    expect(pending['logs:dztraderd:set_level']).toBe(true)
    expect(store.processes[0].level).toBe('info')
    // log_config WS 推送（RTN_LOG_CONFIG）到达: 更新级别 + 清 pending
    store.applyLogConfig('dztraderd', { level: 'warning' })
    expect(store.processes[0].level).toBe('warning')
    await vi.advanceTimersByTimeAsync(300)
    expect(pending['logs:dztraderd:set_level']).toBe(false)
  })

  it('setProcessLevel ok=false 立即清 pending（无 RTN 会来）', async () => {
    vi.mocked(logsApi.logsApi.setLevel).mockResolvedValue({
      results: [{ name: 'dztraderd', ok: false, old: 'info', new: 'warning' }],
    })
    const store = useLogsStore()
    store.processes = [{ name: 'dztraderd', type: '主进程', level: 'info' }]
    const { pending } = logPending
    const ok = await store.setProcessLevel('dztraderd', 'warning')
    expect(ok).toBe(false)
    expect(store.processes[0].level).toBe('info')
    await vi.advanceTimersByTimeAsync(300)
    expect(pending['logs:dztraderd:set_level']).toBe(false)
  })

  it('setProcessLevel HTTP reject: 返回 false、清 pending、级别不乐观更新', async () => {
    vi.mocked(logsApi.logsApi.setLevel).mockRejectedValue(new Error('503'))
    const store = useLogsStore()
    store.processes = [{ name: 'dztraderd', type: '主进程', level: 'info' }]
    const { pending } = logPending
    const ok = await store.setProcessLevel('dztraderd', 'warning')
    expect(ok).toBe(false)
    expect(store.processes[0].level).toBe('info')
    // minPendingMs=300 防闪烁：pending 在满 300ms 后清除
    expect(pending['logs:dztraderd:set_level']).toBe(true)
    await vi.advanceTimersByTimeAsync(300)
    expect(pending['logs:dztraderd:set_level']).toBe(false)
  })

  it('setProcessLevel 超时兜底（10s）：pending 清、级别不变、toast 一次', async () => {
    vi.mocked(logsApi.logsApi.setLevel).mockImplementation(() => new Promise(() => {}))
    const store = useLogsStore()
    store.processes = [{ name: 'dztraderd', type: '主进程', level: 'info' }]
    const { pending } = logPending
    const p = store.setProcessLevel('dztraderd', 'warning')
    expect(pending['logs:dztraderd:set_level']).toBe(true)
    await vi.advanceTimersByTimeAsync(10_001)
    expect(await p).toBe(false)  // 超时无 RTN，按失败返回
    expect(pending['logs:dztraderd:set_level']).toBe(false)
    expect(store.processes[0].level).toBe('info')
    const toast = useToastStore()
    expect(toast.items).toHaveLength(1)
    expect(toast.items[0].level).toBe('error')
    expect(toast.items[0].message).toBe('dztraderd 日志级别设置超时')
  })

  it('flushProcess 直接返回结果，不设 pending（契约 log：FLUSH 无反馈）', async () => {
    vi.mocked(logsApi.logsApi.flush).mockResolvedValue({
      results: [{ name: 'dztraderd', ok: true }],
    })
    const store = useLogsStore()
    const { pending } = logPending
    const ok = await store.flushProcess('dztraderd')
    expect(ok).toBe(true)
    expect(logsApi.logsApi.flush).toHaveBeenCalledWith(['dztraderd'])
    expect(pending['logs:dztraderd:flush']).toBeUndefined()  // 不设 pending
  })

  // #847：批量选择能力已删除（散落在卡片里的勾选列 / 批量下拉 / 批量按钮 / 已选计数），
  // 逐进程 set_level / flush 链路不受影响。这里守住「不残留批量 API」这一条。
  it('不暴露批量选择状态与批量动作（#847）', () => {
    const store = useLogsStore()
    for (const key of [
      'selectedProcesses', 'batchLevel', 'batchSetLevel', 'batchFlush',
      'toggleProcessSelection', 'selectAllProcesses', 'clearProcessSelection',
    ]) {
      expect(key in store).toBe(false)
    }
  })

  it('applySnapshot builds process list from WS mirror', () => {
    const store = useLogsStore()
    store.applySnapshot({
      dztraderd: { log_config: { level: 'info' } },
      dzmd_ctp: { log_config: { level: 'debug' } },
    })
    expect(store.processes).toHaveLength(2)
    expect(store.processes[0]).toEqual({ name: 'dztraderd', type: '主进程', level: 'info' })
    expect(store.processes[1]).toEqual({ name: 'dzmd_ctp', type: '行情源', level: 'debug' })
  })

  it('applySnapshot 清除挂起的 set_level pending（契约 webui-ws §6 并清 pending）', async () => {
    vi.mocked(logsApi.logsApi.setLevel).mockResolvedValue({
      results: [{ name: 'dztraderd', ok: true, old: 'info', new: 'warning' }],
    })
    const store = useLogsStore()
    const { pending } = logPending
    await store.setProcessLevel('dztraderd', 'warning')  // ok=true → pending 保持等 RTN
    expect(pending['logs:dztraderd:set_level']).toBe(true)
    // 重连快照到达（断连期间 RTN 已被 dzweb 镜像吸收）：重建列表 + 清 pending
    store.applySnapshot({ dztraderd: { log_config: { level: 'warning' } } })
    expect(store.processes[0].level).toBe('warning')
    await vi.advanceTimersByTimeAsync(300)
    expect(pending['logs:dztraderd:set_level']).toBe(false)
  })

  it('applyLogConfig updates existing process level', () => {
    const store = useLogsStore()
    store.applySnapshot({ dztraderd: { log_config: { level: 'info' } } })
    store.applyLogConfig('dztraderd', { level: 'warning' })
    expect(store.processes[0].level).toBe('warning')
  })

  it('applyLogConfig appends a new process not in snapshot', () => {
    const store = useLogsStore()
    store.applySnapshot({})
    store.applyLogConfig('dzmd_ctp', { level: 'debug' })
    expect(store.processes).toHaveLength(1)
    expect(store.processes[0]).toEqual({ name: 'dzmd_ctp', type: '行情源', level: 'debug' })
  })

  describe('进程类型推导（#207 A2）', () => {
    it('覆盖全部进程类别：主进程 / 行情源 / 交易 / 系统监控 / WebUI / 策略', () => {
      const system = useSystemStore()
      system.processName = 'dzweb'
      useProcessStore().applyProcessConfig({
        dztraderd: nonStrategyConfig(),
        dzmd_ctp: nonStrategyConfig(),
        dzmd_ctp_2: nonStrategyConfig(),
        dztd_ctp: nonStrategyConfig(),
        dzsysmon: nonStrategyConfig(),
        dzweb: nonStrategyConfig(),
        stg_demo: strategyConfig(),
      })
      const store = useLogsStore()
      store.applySnapshot({
        dztraderd: { log_config: { level: 'info' } },
        dzmd_ctp: { log_config: { level: 'info' } },
        dzmd_ctp_2: { log_config: { level: 'info' } },
        dztd_ctp: { log_config: { level: 'info' } },
        dzsysmon: { log_config: { level: 'info' } },
        dzweb: { log_config: { level: 'info' } },
        stg_demo: { log_config: { level: 'info' } },
      })
      expect(store.processes.map(p => [p.name, p.type])).toEqual([
        ['dztraderd', '主进程'],
        ['dzmd_ctp', '行情源'],
        ['dzmd_ctp_2', '行情源'],
        ['dztd_ctp', '交易'],
        ['dzsysmon', '系统监控'],
        ['dzweb', 'WebUI'],
        ['stg_demo', '策略'],
      ])
    })

    it('无法识别的进程名回退「未知」', () => {
      const store = useLogsStore()
      store.applySnapshot({ some_tool: { log_config: { level: 'info' } } })
      expect(store.processes[0].type).toBe('未知')
    })

    it('WebUI 自进程名优先于类别前缀：改名后仍识别为 WebUI（#199 分类收敛后的既有语义）', () => {
      const system = useSystemStore()
      system.processName = 'dzmd_webui'  // 部署时把 dzweb 改名成与行情前缀相同的名字
      const store = useLogsStore()
      store.applySnapshot({ dzmd_webui: { log_config: { level: 'info' } } })
      expect(store.processes[0].type).toBe('WebUI')
    })

    it('竞态：快照先到（后端进程名未就绪）→ system-info 到达后重算既有列表类型', async () => {
      const system = useSystemStore()
      system.processName = ''  // /api/system/info 尚未返回
      const store = useLogsStore()
      store.applySnapshot({ dzweb: { log_config: { level: 'info' } } })
      expect(store.processes[0].type).toBe('未知')

      // system.init() 完成：进程名就绪 → 既有列表重算，无需刷新/重连
      system.processName = 'dzweb'
      await nextTick()
      expect(store.processes[0].type).toBe('WebUI')
      // 增量推送只更新 level，不得把类型改坏
      store.applyLogConfig('dzweb', { level: 'debug' })
      expect(store.processes[0]).toEqual({ name: 'dzweb', type: 'WebUI', level: 'debug' })
    })

    it('日志页策略推导以 process_config category 为判据：非 stg_ 策略 ID 也识别为「策略」', () => {
      useProcessStore().applyProcessConfig({ alpha: strategyConfig({ exe: '/data/alpha' }) })
      const store = useLogsStore()
      store.applySnapshot({ alpha: { log_config: { level: 'info' } } })
      expect(store.processes[0]).toEqual({ name: 'alpha', type: '策略', level: 'info' })
    })

    it('stg_demo 无 category（或仅非策略 config）在日志页为「未知」', () => {
      useProcessStore().applyProcessConfig({ stg_demo: nonStrategyConfig({ display_name: 'demo' }) })
      const store = useLogsStore()
      store.applySnapshot({ stg_demo: { log_config: { level: 'info' } } })
      expect(store.processes[0]).toEqual({ name: 'stg_demo', type: '未知', level: 'info' })
    })

    it('竞态：日志快照先到（process_config 未到）→ process_config 到达后重算为「策略」', async () => {
      useProcessStore().applyProcessConfig({})
      const store = useLogsStore()
      store.applySnapshot({ stg_demo: { log_config: { level: 'info' } } })
      expect(store.processes[0]).toEqual({ name: 'stg_demo', type: '未知', level: 'info' })

      // process_config 晚于日志快照到达：既有列表重算 type，无需刷新/重连
      useProcessStore().applyProcessConfig({ stg_demo: strategyConfig() })
      await nextTick()
      expect(store.processes[0]).toEqual({ name: 'stg_demo', type: '策略', level: 'info' })
      // 增量推送只更新 level，不得把类型改坏
      store.applyLogConfig('stg_demo', { level: 'debug' })
      expect(store.processes[0]).toEqual({ name: 'stg_demo', type: '策略', level: 'debug' })
    })

    it('非策略条目（dzmd_ctp / dztd_ctp / dzsysmon）仍按命名归类且不被误判为策略', () => {
      useProcessStore().applyProcessConfig({
        dzmd_ctp: nonStrategyConfig({ display_name: 'CTP 行情' }),
        dztd_ctp: nonStrategyConfig(),
        dzsysmon: nonStrategyConfig(),
      })
      const store = useLogsStore()
      store.applySnapshot({
        dzmd_ctp: { log_config: { level: 'info' } },
        dztd_ctp: { log_config: { level: 'info' } },
        dzsysmon: { log_config: { level: 'info' } },
      })
      expect(store.processes.map(p => [p.name, p.type])).toEqual([
        ['dzmd_ctp', '行情源'],
        ['dztd_ctp', '交易'],
        ['dzsysmon', '系统监控'],
      ])
    })
  })

  it('selectFile stores path and logger', async () => {
    vi.mocked(logsApi.logsApi.content).mockResolvedValue({ lines: [], total: 0 })
    const store = useLogsStore()
    await store.selectFile('dzweb/dzweb_2026-07-16.log', 'dzweb')
    expect(store.selectedFile).toBe('dzweb/dzweb_2026-07-16.log')
    expect(store.selectedLogger).toBe('dzweb')
  })

  it('loadContent sends from_end=true', async () => {
    vi.mocked(logsApi.logsApi.content).mockResolvedValue({ lines: [], total: 0 })
    const store = useLogsStore()
    store.selectedFile = 'dztraderd.log'
    await store.loadContent()
    expect(logsApi.logsApi.content).toHaveBeenCalledWith(
      expect.objectContaining({ from_end: true })
    )
  })

  describe('loadFiles 分页 / 失败 / refreshFiles', () => {
    // 本组使用 once 队列；每例显式 reset，避免未消费的 once 值跨用例泄漏
    beforeEach(() => {
      vi.mocked(logsApi.logsApi.files).mockReset()
    })

    it('loadFiles(false) 追加下一页并推进 offset 与 filesHasMore', async () => {
      const first = Array.from({ length: 30 }, (_, i) => mkFile(i))
      const second = [mkFile(30), mkFile(31)]
      vi.mocked(logsApi.logsApi.files)
        .mockResolvedValueOnce(first)
        .mockResolvedValueOnce(second)
      const store = useLogsStore()
      await store.loadFiles(true)
      expect(store.files).toHaveLength(30)
      expect(store.filesHasMore).toBe(true)
      await store.loadFiles(false)
      expect(store.files).toHaveLength(32)
      expect(store.filesHasMore).toBe(false)  // 2 < FILE_PAGE_SIZE
      expect(logsApi.logsApi.files).toHaveBeenNthCalledWith(1, {
        logger: undefined, date: undefined, limit: 30, offset: 0,
      })
      expect(logsApi.logsApi.files).toHaveBeenNthCalledWith(2, {
        logger: undefined, date: undefined, limit: 30, offset: 30,
      })
      // 已无更多：追加不再发请求
      await store.loadFiles(false)
      expect(logsApi.logsApi.files).toHaveBeenCalledTimes(2)
    })

    it('loadFiles 失败：reset 清空列表、追加失败保留原列表', async () => {
      const store = useLogsStore()
      vi.mocked(logsApi.logsApi.files).mockRejectedValueOnce(new Error('503'))
      await store.loadFiles(true)
      expect(store.files).toEqual([])
      expect(store.filesLoading).toBe(false)

      vi.mocked(logsApi.logsApi.files).mockResolvedValueOnce([mkFile(1), mkFile(2)])
      await store.loadFiles(true)
      expect(store.files).toHaveLength(2)
      store.filesHasMore = true  // 2 条不足一页；显式允许追加以触达失败分支
      vi.mocked(logsApi.logsApi.files).mockRejectedValueOnce(new Error('503'))
      await store.loadFiles(false)
      expect(store.files).toHaveLength(2)  // 追加失败不清已有
      expect(store.filesLoading).toBe(false)
    })

    it('refreshFiles：选中文件不在新列表时清空选中', async () => {
      const store = useLogsStore()
      vi.mocked(logsApi.logsApi.files)
        .mockResolvedValueOnce([mkFile(1)])   // loadFiles
        .mockResolvedValueOnce([mkFile(2)])   // refreshFiles
      await store.loadFiles(true)
      expect(store.files.map(f => f.path)).toEqual(['/logs/f1.log'])
      store.selectedFile = '/logs/f1.log'
      store.selectedLogger = 'dztraderd'
      await store.refreshFiles()
      expect(store.files.map(f => f.path)).toEqual(['/logs/f2.log'])
      expect(store.selectedFile).toBe('')
      expect(store.selectedLogger).toBe('')
    })

    it('refreshFiles：失败保持原列表与选中', async () => {
      const store = useLogsStore()
      vi.mocked(logsApi.logsApi.files).mockResolvedValueOnce([mkFile(1)])
      await store.loadFiles(true)
      store.selectedFile = '/logs/f1.log'
      store.selectedLogger = 'dztraderd'
      vi.mocked(logsApi.logsApi.files).mockRejectedValueOnce(new Error('503'))
      await store.refreshFiles()
      expect(store.files).toHaveLength(1)
      expect(store.selectedFile).toBe('/logs/f1.log')
      expect(store.selectedLogger).toBe('dztraderd')
      expect(store.filesLoading).toBe(false)
    })
  })

  describe('分析数据（loadStats / loadAggregate / loadTimeline / loadAnalysisData）', () => {
    const statsView: LogStats = { by_level: { info: 1 }, total: 1, timespan: '1m' }
    const aggregateView: LogAggregate[] = [
      { msg_pattern: 'boom', count: 2, first_ts: 'a', last_ts: 'b', samples: [] },
    ]
    const timelineView: TimelineBucket[] = [
      { ts: '2026-01-01T00:00:00', counts: { info: 1 } },
    ]

    it('三个查询成功写入并按 file/bucket 查询', async () => {
      vi.mocked(logsApi.logsApi.stats).mockResolvedValue(statsView)
      vi.mocked(logsApi.logsApi.aggregate).mockResolvedValue(aggregateView)
      vi.mocked(logsApi.logsApi.timeline).mockResolvedValue(timelineView)
      const store = useLogsStore()
      store.selectedFile = 'a.log'
      await store.loadStats()
      await store.loadAggregate()
      await store.loadTimeline()
      expect(store.stats).toEqual(statsView)
      expect(store.aggregate).toEqual(aggregateView)
      expect(store.timeline).toEqual(timelineView)
      // stats 记录所属文件（#853：空态归因只在同一文件时采信统计）
      expect(store.statsFile).toBe('a.log')
      expect(store.statsLoading).toBe(false)
      expect(store.aggregateLoading).toBe(false)
      expect(store.timelineLoading).toBe(false)
      expect(logsApi.logsApi.stats).toHaveBeenCalledWith({ file: 'a.log' })
      expect(logsApi.logsApi.aggregate).toHaveBeenCalledWith({ file: 'a.log' })
      expect(logsApi.logsApi.timeline).toHaveBeenCalledWith({ file: 'a.log', bucket: 'minute' })
    })

    it('三个查询失败回退（null / []）并复位 loading', async () => {
      vi.mocked(logsApi.logsApi.stats).mockRejectedValue(new Error('503'))
      vi.mocked(logsApi.logsApi.aggregate).mockRejectedValue(new Error('503'))
      vi.mocked(logsApi.logsApi.timeline).mockRejectedValue(new Error('503'))
      const store = useLogsStore()
      store.selectedFile = 'a.log'
      store.stats = statsView
      store.aggregate = aggregateView
      store.timeline = timelineView
      await store.loadStats()
      await store.loadAggregate()
      await store.loadTimeline()
      expect(store.stats).toBeNull()
      expect(store.statsFile).toBe('')
      expect(store.aggregate).toEqual([])
      expect(store.timeline).toEqual([])
      expect(store.statsLoading).toBe(false)
      expect(store.aggregateLoading).toBe(false)
      expect(store.timelineLoading).toBe(false)
    })

    it('loadAnalysisData 并发触发三者（全部在途后才写入）', async () => {
      let resolveStats!: (v: LogStats) => void
      let resolveAggregate!: (v: LogAggregate[]) => void
      let resolveTimeline!: (v: TimelineBucket[]) => void
      vi.mocked(logsApi.logsApi.stats).mockImplementation(
        () => new Promise<LogStats>(res => { resolveStats = res }))
      vi.mocked(logsApi.logsApi.aggregate).mockImplementation(
        () => new Promise<LogAggregate[]>(res => { resolveAggregate = res }))
      vi.mocked(logsApi.logsApi.timeline).mockImplementation(
        () => new Promise<TimelineBucket[]>(res => { resolveTimeline = res }))
      const store = useLogsStore()
      store.selectedFile = 'a.log'
      const p = store.loadAnalysisData()
      await Promise.resolve()
      expect(logsApi.logsApi.stats).toHaveBeenCalledTimes(1)
      expect(logsApi.logsApi.aggregate).toHaveBeenCalledTimes(1)
      expect(logsApi.logsApi.timeline).toHaveBeenCalledTimes(1)
      expect(store.statsLoading).toBe(true)
      expect(store.aggregateLoading).toBe(true)
      expect(store.timelineLoading).toBe(true)
      resolveStats(statsView)
      resolveAggregate(aggregateView)
      resolveTimeline(timelineView)
      await p
      expect(store.stats).toEqual(statsView)
      expect(store.aggregate).toEqual(aggregateView)
      expect(store.timeline).toEqual(timelineView)
    })
  })

  // #853：窄屏把四个筛选条件收进「筛选」按钮，口径必须只有一份——这里钉住
  // 「已生效条件」派生与文件筛选动作（侧栏与窄屏弹层共用同一实现）。
  describe('筛选条件派生与文件筛选动作（#853）', () => {
    it('activeFilters 按 logger / 日期 / 级别 / 关键字派生（默认级别 info 即一条）', () => {
      const store = useLogsStore()
      expect(store.activeFilters.map(f => f.key)).toEqual(['level'])
      expect(store.activeFilters[0]!.label).toBe('级别 ≥ info')
      expect(store.hasFileFilters).toBe(false)

      store.fileLoggerFilter = 'dzweb'
      store.fileDateFilter = '2026-12-13'
      store.keyword = 'timeout'
      expect(store.activeFilters.map(f => f.key)).toEqual(['logger', 'date', 'level', 'keyword'])
      expect(store.activeFilters.map(f => f.label)).toEqual([
        'Logger：dzweb', '日期：2026-12-13', '级别 ≥ info', '关键字：timeout',
      ])
      expect(store.hasFileFilters).toBe(true)

      store.levelFilter = ''
      expect(store.activeFilters.map(f => f.key)).toEqual(['logger', 'date', 'keyword'])
    })

    it('loggerFilterItems 只有一份「全部 Logger + 选项」（侧栏与窄屏弹层共用）', () => {
      const store = useLogsStore()
      store.files = [mkFile(1), { ...mkFile(2), logger: 'dzmd_ctp' }]
      expect(store.loggerFilterItems).toEqual([
        { value: '', label: '全部 Logger' },
        { value: 'dztraderd', label: 'dztraderd' },
        { value: 'dzmd_ctp', label: 'dzmd_ctp' },
      ])
    })

    it('applyFileLoggerFilter 写入筛选值并从首页重拉', async () => {
      vi.mocked(logsApi.logsApi.files).mockResolvedValue([])
      const store = useLogsStore()
      await store.applyFileLoggerFilter('dzweb')
      expect(store.fileLoggerFilter).toBe('dzweb')
      expect(logsApi.logsApi.files).toHaveBeenCalledWith({
        logger: 'dzweb', date: undefined, limit: 30, offset: 0,
      })
    })

    it('applyFileDateFilter 写入筛选值并从首页重拉', async () => {
      vi.mocked(logsApi.logsApi.files).mockResolvedValue([])
      const store = useLogsStore()
      store.fileLoggerFilter = 'dzweb'
      await store.applyFileDateFilter('2026-12-13')
      expect(store.fileDateFilter).toBe('2026-12-13')
      expect(logsApi.logsApi.files).toHaveBeenCalledWith({
        logger: 'dzweb', date: '2026-12-13', limit: 30, offset: 0,
      })
    })

    it('clearFileFilters 同时清空两个文件筛选且只重拉一次', async () => {
      vi.mocked(logsApi.logsApi.files).mockResolvedValue([])
      const store = useLogsStore()
      store.fileLoggerFilter = 'dzweb'
      store.fileDateFilter = '2026-12-13'
      await store.clearFileFilters()
      expect(store.fileLoggerFilter).toBe('')
      expect(store.fileDateFilter).toBe('')
      expect(logsApi.logsApi.files).toHaveBeenCalledTimes(1)
      expect(logsApi.logsApi.files).toHaveBeenCalledWith({
        logger: undefined, date: undefined, limit: 30, offset: 0,
      })
    })

    it('hasContentFilters 与 activeFilters 同一组判据（级别 / 关键字）', () => {
      const store = useLogsStore()
      // 默认级别 info 就在筛内容
      expect(store.hasContentFilters).toBe(true)
      store.levelFilter = ''
      expect(store.hasContentFilters).toBe(false)
      store.keyword = 'timeout'
      expect(store.hasContentFilters).toBe(true)
    })

    it('stats 记录所属文件：请求在途时切文件，旧结果不冒充当前文件', async () => {
      let resolveStats!: (v: LogStats) => void
      vi.mocked(logsApi.logsApi.stats).mockImplementation(
        () => new Promise<LogStats>(res => { resolveStats = res }))
      const store = useLogsStore()
      store.selectedFile = 'a.log'
      const pending = store.loadStats()
      await Promise.resolve()
      store.selectedFile = 'b.log'
      resolveStats({ by_level: {}, total: 7, timespan: '' })
      await pending
      // 结果属于 a.log：调用方据此判断「这份统计不能用于当前文件」
      expect(store.statsFile).toBe('a.log')
      expect(store.stats?.total).toBe(7)
    })
  })

  // #1236 / ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条：重连后日志文件列表与当前文件内容刷新
  describe('重连数据面恢复：日志列表与当前文件内容（#1236）', () => {
    beforeEach(() => {
      vi.mocked(logsApi.logsApi.files).mockReset()
      vi.mocked(logsApi.logsApi.content).mockReset()
    })

    it('仅创建 store（未初始化）时 runDataRecovery 不请求 files/content', async () => {
      const store = useLogsStore()
      expect(store.initialized).toBe(false)
      await runDataRecovery()
      expect(logsApi.logsApi.files).not.toHaveBeenCalled()
      expect(logsApi.logsApi.content).not.toHaveBeenCalled()
    })

    it('loadFiles 首次失败也算已初始化，重连仍刷新文件列表（未选文件不请求 content）', async () => {
      vi.mocked(logsApi.logsApi.files).mockRejectedValueOnce(new Error('503'))
      const store = useLogsStore()
      await store.loadFiles(true)
      expect(store.initialized).toBe(true)
      expect(store.files).toEqual([])

      vi.mocked(logsApi.logsApi.files).mockResolvedValueOnce([mkFile(1)])
      await runDataRecovery()
      expect(logsApi.logsApi.files).toHaveBeenCalledTimes(2)
      expect(store.files.map(f => f.path)).toEqual(['/logs/f1.log'])
      expect(logsApi.logsApi.content).not.toHaveBeenCalled()
    })

    it('selectFile / refreshFiles / loadContent（有选中文件）的真实请求入口置 initialized；无选中文件的 loadContent 不置', async () => {
      const empty = useLogsStore()
      await empty.loadContent()
      expect(empty.initialized).toBe(false)

      vi.mocked(logsApi.logsApi.content).mockResolvedValue({ lines: [], total: 0 })
      await empty.selectFile('/logs/f1.log', 'dztraderd')
      expect(empty.initialized).toBe(true)

      // 全新 store：refreshFiles 入口也算已初始化
      setActivePinia(createPinia())
      vi.mocked(logsApi.logsApi.files).mockResolvedValue([])
      const refreshed = useLogsStore()
      expect(refreshed.initialized).toBe(false)
      await refreshed.refreshFiles()
      expect(refreshed.initialized).toBe(true)
    })

    it('已初始化后重连：保留已加载数量/筛选/选中，刷新列表并静默重载当前文件内容', async () => {
      const store = useLogsStore()
      const page1 = Array.from({ length: 30 }, (_, i) => mkFile(i))
      const page2 = Array.from({ length: 5 }, (_, i) => mkFile(30 + i))
      vi.mocked(logsApi.logsApi.files)
        .mockResolvedValueOnce(page1)
        .mockResolvedValueOnce(page2)
      await store.loadFiles(true)
      await store.loadFiles(false)
      expect(store.files).toHaveLength(35)

      store.fileLoggerFilter = 'dzweb'
      store.fileDateFilter = '2026-12-28'
      store.selectedFile = '/logs/f1.log'
      store.selectedLogger = 'dzweb'
      store.levelFilter = 'warning'
      store.keyword = 'timeout'
      vi.mocked(logsApi.logsApi.content).mockResolvedValueOnce({ lines: [mkLine(1, { msg: 'old' })], total: 1 })
      await store.loadContent()

      const refreshed = [...page1, ...page2]
      const newLines = [mkLine(1, { msg: 'old' }), mkLine(2, { msg: 'during disconnect' })]
      vi.mocked(logsApi.logsApi.files).mockResolvedValueOnce(refreshed)
      vi.mocked(logsApi.logsApi.content).mockResolvedValueOnce({ lines: newLines, total: 2 })

      await runDataRecovery()

      expect(logsApi.logsApi.files).toHaveBeenLastCalledWith({
        logger: 'dzweb', date: '2026-12-28', limit: 35, offset: 0,
      })
      expect(logsApi.logsApi.content).toHaveBeenLastCalledWith({
        file: '/logs/f1.log', limit: 500, from_end: true, level: 'warning', keyword: 'timeout',
      })
      expect(store.files).toEqual(refreshed)
      expect(store.lines).toEqual(newLines)
      expect(store.totalLines).toBe(2)
      expect(store.selectedFile).toBe('/logs/f1.log')
      expect(store.fileLoggerFilter).toBe('dzweb')
      expect(store.fileDateFilter).toBe('2026-12-28')
      expect(store.levelFilter).toBe('warning')
      expect(store.keyword).toBe('timeout')
      expect(store.contentLoading).toBe(false)
    })

    it('重连时内容重载失败保留旧 lines/totalLines（不清空已显示数据）', async () => {
      const store = useLogsStore()
      vi.mocked(logsApi.logsApi.files).mockResolvedValueOnce([mkFile(1)])
      await store.loadFiles(true)
      store.selectedFile = '/logs/f1.log'
      const oldLines = [mkLine(1, { msg: 'old' })]
      vi.mocked(logsApi.logsApi.content).mockResolvedValueOnce({ lines: oldLines, total: 7 })
      await store.loadContent()

      vi.mocked(logsApi.logsApi.files).mockResolvedValueOnce([mkFile(1)])
      vi.mocked(logsApi.logsApi.content).mockRejectedValueOnce(new Error('503'))
      await runDataRecovery()

      expect(store.lines).toEqual(oldLines)
      expect(store.totalLines).toBe(7)
      expect(store.contentLoading).toBe(false)
      expect(store.selectedFile).toBe('/logs/f1.log')
    })

    it('重连时列表刷新失败保留旧列表与选中，当前文件内容仍重载', async () => {
      const store = useLogsStore()
      vi.mocked(logsApi.logsApi.files).mockResolvedValueOnce([mkFile(1)])
      await store.loadFiles(true)
      store.selectedFile = '/logs/f1.log'
      store.selectedLogger = 'dztraderd'
      vi.mocked(logsApi.logsApi.content).mockResolvedValueOnce({ lines: [mkLine(1)], total: 1 })
      await store.loadContent()

      vi.mocked(logsApi.logsApi.files).mockRejectedValueOnce(new Error('503'))
      const newLines = [mkLine(1), mkLine(2, { msg: 'after reconnect' })]
      vi.mocked(logsApi.logsApi.content).mockResolvedValueOnce({ lines: newLines, total: 2 })
      await runDataRecovery()

      expect(store.files.map(f => f.path)).toEqual(['/logs/f1.log'])
      expect(store.selectedFile).toBe('/logs/f1.log')
      expect(store.selectedLogger).toBe('dztraderd')
      expect(store.lines).toEqual(newLines)
      expect(store.totalLines).toBe(2)
      expect(logsApi.logsApi.content).toHaveBeenCalledTimes(2)
    })

    it('重连内容重载不置 contentLoading（静默刷新，不闪加载态）', async () => {
      const store = useLogsStore()
      vi.mocked(logsApi.logsApi.files).mockResolvedValueOnce([mkFile(1)])
      await store.loadFiles(true)
      store.selectedFile = '/logs/f1.log'
      const oldLines = [mkLine(1)]
      vi.mocked(logsApi.logsApi.content).mockResolvedValueOnce({ lines: oldLines, total: 1 })
      await store.loadContent()

      let resolveContent!: (v: LogContent) => void
      vi.mocked(logsApi.logsApi.files).mockResolvedValueOnce([mkFile(1)])
      vi.mocked(logsApi.logsApi.content).mockImplementationOnce(
        () => new Promise<LogContent>(res => { resolveContent = res }))
      const recovery = runDataRecovery()
      await drainMicrotasks()

      expect(logsApi.logsApi.content).toHaveBeenCalledTimes(2)
      expect(store.contentLoading).toBe(false)
      expect(store.lines).toEqual(oldLines)

      const newLines = [mkLine(1), mkLine(2)]
      resolveContent({ lines: newLines, total: 2 })
      await recovery
      expect(store.contentLoading).toBe(false)
      expect(store.lines).toEqual(newLines)
      expect(store.totalLines).toBe(2)
    })

    it('未选文件时重连只刷新文件列表、不请求 content', async () => {
      const store = useLogsStore()
      vi.mocked(logsApi.logsApi.files).mockResolvedValueOnce([mkFile(1)])
      await store.loadFiles(true)
      vi.mocked(logsApi.logsApi.files).mockResolvedValueOnce([mkFile(1), mkFile(2)])
      await runDataRecovery()
      expect(logsApi.logsApi.files).toHaveBeenCalledTimes(2)
      expect(logsApi.logsApi.content).not.toHaveBeenCalled()
      expect(store.files).toHaveLength(2)
    })

    it('refreshFiles 因选中文件消失清空 selectedFile 时重连不请求 content', async () => {
      const store = useLogsStore()
      vi.mocked(logsApi.logsApi.files).mockResolvedValueOnce([mkFile(1)])
      await store.loadFiles(true)
      store.selectedFile = '/logs/f1.log'
      store.selectedLogger = 'dztraderd'
      vi.mocked(logsApi.logsApi.content).mockResolvedValueOnce({ lines: [mkLine(1)], total: 1 })
      await store.loadContent()

      vi.mocked(logsApi.logsApi.files).mockResolvedValueOnce([mkFile(2)])
      vi.mocked(logsApi.logsApi.content).mockClear()
      await runDataRecovery()

      expect(store.files.map(f => f.path)).toEqual(['/logs/f2.log'])
      expect(store.selectedFile).toBe('')
      expect(store.selectedLogger).toBe('')
      expect(logsApi.logsApi.content).not.toHaveBeenCalled()
    })

    it('同一轮重连单飞：并发 runDataRecovery 只刷新一次', async () => {
      const store = useLogsStore()
      vi.mocked(logsApi.logsApi.files).mockResolvedValueOnce([mkFile(1)])
      await store.loadFiles(true)
      store.selectedFile = '/logs/f1.log'
      vi.mocked(logsApi.logsApi.content).mockResolvedValueOnce({ lines: [mkLine(1)], total: 1 })
      await store.loadContent()

      vi.mocked(logsApi.logsApi.files).mockResolvedValue([mkFile(1)])
      vi.mocked(logsApi.logsApi.content).mockResolvedValue({ lines: [mkLine(1)], total: 1 })
      await Promise.all([runDataRecovery(), runDataRecovery()])

      expect(logsApi.logsApi.files).toHaveBeenCalledTimes(2)
      expect(logsApi.logsApi.content).toHaveBeenCalledTimes(2)
    })
  })
})
