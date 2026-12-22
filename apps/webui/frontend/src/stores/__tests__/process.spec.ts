import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { setActivePinia, createPinia } from 'pinia'
import { useProcessStore } from '../process'
import { marketSourcePending, __resetForTests } from '@/composables/marketSourcePending'
import { useToastStore } from '@/stores/toast'
import { marketSourcesApi } from '@/api/marketSources'
import type { NonStrategyProcessConfig } from '@/types/api'

// Mock API module（process store 的 start/stop/removeSource 走 marketSourcesApi）
vi.mock('@/api/marketSources', () => ({
  marketSourcesApi: {
    start: vi.fn(),
    stop: vi.fn(),
    remove: vi.fn(),
  },
}))

function nonStrategyConfig(overrides: Partial<NonStrategyProcessConfig> = {}): NonStrategyProcessConfig {
  return {
    args: [],
    env: {},
    restart: { enabled: false, max_attempts: 0, backoff_sec: 5 },
    ...overrides,
  }
}

// 行情源领域共享 pending（marketSourcePending）+ timers，每个用例前重置；
// 超时路径会调用 useToastStore，需要 active pinia

describe('useProcessStore', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    __resetForTests()
    vi.clearAllMocks()
    vi.useFakeTimers()
  })
  afterEach(() => {
    vi.useRealTimers()
  })

  describe('applyProcessStatus', () => {
    it('写入完整条目（name → ProcessStatusPayload）', () => {
      const store = useProcessStore()
      store.applyProcessStatus({ name: 'dzmd_ctp', state: 'Running', pid: 1234 })
      expect(store.statuses['dzmd_ctp']).toEqual({ name: 'dzmd_ctp', state: 'Running', pid: 1234 })
    })

    it('后到完整覆盖先到（含 state 归 Stopped / pid 归 0）', () => {
      const store = useProcessStore()
      store.applyProcessStatus({ name: 'dzmd_ctp', state: 'Running', pid: 1234, display_name: 'CTP' })
      store.applyProcessStatus({ name: 'dzmd_ctp', state: 'Stopped', pid: 0 })
      expect(store.statuses['dzmd_ctp']).toEqual({ name: 'dzmd_ctp', state: 'Stopped', pid: 0 })
    })

    it('不同 name 互不影响', () => {
      const store = useProcessStore()
      store.applyProcessStatus({ name: 'dzmd_ctp', state: 'Running', pid: 1 })
      store.applyProcessStatus({ name: 'dzmd_other', state: 'Stopped', pid: 0 })
      expect(Object.keys(store.statuses)).toEqual(['dzmd_ctp', 'dzmd_other'])
      expect(store.statuses['dzmd_ctp'].state).toBe('Running')
    })

    it('非法 payload（缺 name / 非对象）忽略不写', () => {
      const store = useProcessStore()
      store.applyProcessStatus({} as never)
      store.applyProcessStatus({ state: 'Running', pid: 1 } as never)
      store.applyProcessStatus(null as never)
      expect(Object.keys(store.statuses)).toHaveLength(0)
    })

    // 契约 process: 已移除进程（configs 有条目且不含该进程）的晚到 status 忽略（不重建镜像）
    it('configs 非空且不含该进程时忽略（已移除进程不重建镜像）', () => {
      const store = useProcessStore()
      store.applyProcessConfig({ dzmd_ctp: nonStrategyConfig() })
      store.applyProcessStatus({ name: 'dzmd_removed', state: 'Stopped', pid: 0 })
      expect(store.statuses['dzmd_removed']).toBeUndefined()
    })

    // 顺序竞态兜底：快照/启动初期 configs 尚空时放行，由后续全量覆盖收敛
    it('configs 为空时放行（process_status 先于 process_config 到达的竞态）', () => {
      const store = useProcessStore()
      store.applyProcessStatus({ name: 'dzmd_ctp', state: 'Running', pid: 1234 })
      expect(store.statuses['dzmd_ctp']).toEqual({ name: 'dzmd_ctp', state: 'Running', pid: 1234 })
    })
  })

  describe('applyProcessConfig', () => {
    it('全量覆盖写入（key = 进程名）', () => {
      const store = useProcessStore()
      store.applyProcessConfig({
        dzmd_ctp: nonStrategyConfig({ restart: { enabled: true, max_attempts: 5, backoff_sec: 0 } }),
        dzmd_other: nonStrategyConfig({ restart: { enabled: false, max_attempts: 0, backoff_sec: 5 } }),
      })
      expect(store.configs['dzmd_ctp']).toEqual(nonStrategyConfig({
        restart: { enabled: true, max_attempts: 5, backoff_sec: 0 },
      }))
      expect(store.configs['dzmd_other']).toEqual(nonStrategyConfig({
        restart: { enabled: false, max_attempts: 0, backoff_sec: 5 },
      }))
    })

    it('覆盖天然含删除：后到全量不含的条目消失（契约 process: 条目消失 = 进程已移除）', () => {
      const store = useProcessStore()
      store.applyProcessConfig({
        dzmd_ctp: nonStrategyConfig({ args: ['--v1'] }),
        dzmd_other: nonStrategyConfig({ args: ['--other'] }),
      })
      store.applyProcessConfig({ dzmd_ctp: nonStrategyConfig({ args: ['--v2'] }) })
      expect(store.configs['dzmd_ctp']).toEqual(nonStrategyConfig({ args: ['--v2'] }))
      expect(store.configs['dzmd_other']).toBeUndefined()
      expect(Object.keys(store.configs)).toEqual(['dzmd_ctp'])
    })

    it('非法 payload 忽略不写', () => {
      const store = useProcessStore()
      store.applyProcessConfig(null as never)
      store.applyProcessConfig('bad' as never)
      store.applyProcessConfig([] as never)      // 数组 payload 忽略
      store.applyProcessConfig([{ a: 1 }] as never)
      expect(Object.keys(store.configs)).toHaveLength(0)
    })

    // 契约 process: 条目消失 = 进程已移除——状态镜像必须同步清理，否则
    // 前端聚合（顶栏服务徽章 #199）会把已删除进程的旧状态继续当作现状
    it('全量覆盖时同步清理已移除进程的状态镜像', () => {
      const store = useProcessStore()
      store.applyProcessConfig({
        dzmd_ctp: nonStrategyConfig(),
        dzmd_other: nonStrategyConfig({ display_name: 'other' }),
      })
      store.applyProcessStatus({ name: 'dzmd_ctp', state: 'Running', pid: 1 })
      store.applyProcessStatus({ name: 'dzmd_other', state: 'Running', pid: 2 })

      store.applyProcessConfig({ dzmd_ctp: nonStrategyConfig({ args: ['--changed'] }) })

      expect(store.statuses['dzmd_other']).toBeUndefined()
      expect(store.statuses['dzmd_ctp'].state).toBe('Running')  // 仍注册的进程状态保留
    })

    it('全量覆盖为空时清空全部状态镜像（全部进程已移除）', () => {
      const store = useProcessStore()
      store.applyProcessConfig({ dzmd_ctp: nonStrategyConfig() })
      store.applyProcessStatus({ name: 'dzmd_ctp', state: 'Running', pid: 1 })

      store.applyProcessConfig({})

      expect(Object.keys(store.statuses)).toHaveLength(0)
    })
  })

  describe('start', () => {
    it('HTTP 成功不清 pending（等 rtn_process_control 清，keepPendingOnSuccess 语义）', async () => {
      vi.mocked(marketSourcesApi.start).mockResolvedValue({ ok: true, source: 'dzmd_ctp' })
      const store = useProcessStore()
      const result = await store.start(1, 'dzmd_ctp')
      expect(result).toBe(true)
      expect(marketSourcesApi.start).toHaveBeenCalledWith(1, undefined)  // 无 data
      const { pending } = marketSourcePending
      expect(pending['source:1:start']).toBe(true)  // 成功保持挂起

      // process_status 带 event 到达 → resolve 清 pending（契约 process）
      store.applyProcessStatus({ name: 'dzmd_ctp', state: 'Running', pid: 1, event: 'StartSucceeded' })
      await vi.advanceTimersByTimeAsync(0)
      expect(pending['source:1:start']).toBe(false)
    })

    it('HTTP 失败清 pending 并返回 false', async () => {
      vi.mocked(marketSourcesApi.start).mockRejectedValue(new Error('start failed'))
      const store = useProcessStore()
      const result = await store.start(1, 'dzmd_ctp')
      expect(result).toBe(false)
      expect(marketSourcePending.pending['source:1:start']).toBe(false)
    })

    // 超时兜底: distinguishTimeout+opLabel → resolve PENDING_TIMEOUT(truthy) 返回 true,
    // 聚合层 runOp 据此跳过 error(§7.2 双 toast 去重)；toast 文案为可读 opLabel
    it('超时兜底（30s）清 pending、返回 true 并 toast「行情源启动超时」一次', async () => {
      vi.mocked(marketSourcesApi.start).mockImplementation(() => new Promise(() => {}))
      const store = useProcessStore()
      const toast = useToastStore()
      const errorSpy = vi.spyOn(toast, 'error')
      const p = store.start(1, 'dzmd_ctp')
      expect(marketSourcePending.pending['source:1:start']).toBe(true)
      await vi.advanceTimersByTimeAsync(30_001)
      expect(marketSourcePending.pending['source:1:start']).toBe(false)
      const result = await p
      expect(result).toBe(true)  // PENDING_TIMEOUT truthy → 跳过 error
      expect(errorSpy).toHaveBeenCalledTimes(1)  // 单 toast（去重）
      expect(errorSpy).toHaveBeenCalledWith(expect.stringContaining('行情源启动超时'))
    })

    it('start 透传 data（display_name，addAndStartSource 路径）', async () => {
      vi.mocked(marketSourcesApi.start).mockResolvedValue({ ok: true, source: 'dzmd_ctp' })
      const store = useProcessStore()
      await store.start(1, 'dzmd_ctp', { display_name: 'CTP主行情' })
      expect(marketSourcesApi.start).toHaveBeenCalledWith(1, { display_name: 'CTP主行情' })
      store.applyProcessStatus({ name: 'dzmd_ctp', state: 'Running', pid: 1, event: 'StartSucceeded' })
      await vi.advanceTimersByTimeAsync(0)
    })

    it('同 key 已 pending 时防重入：不重复发 HTTP 并返回 false', async () => {
      vi.mocked(marketSourcesApi.start).mockImplementation(() => new Promise(() => {}))
      const store = useProcessStore()
      const p1 = store.start(1, 'dzmd_ctp')
      const p2 = store.start(1, 'dzmd_ctp')
      await vi.advanceTimersByTimeAsync(0)  // 冲刷微任务，让 p1 的 HTTP 调用发出
      expect(marketSourcesApi.start).toHaveBeenCalledTimes(1)
      expect(await p2).toBe(false)
      // 收尾：推进 30s 让 p1 走超时兜底 settle，不残留挂起 promise/timer
      await vi.advanceTimersByTimeAsync(30_001)
      expect(await p1).toBe(true)  // 超时（PENDING_TIMEOUT truthy）→ 跳过 error（§7.2）
      expect(marketSourcePending.pending['source:1:start']).toBe(false)
    })
  })

  describe('stop', () => {
    it('HTTP 成功不清 pending，RTN Stop resolve 清除', async () => {
      vi.mocked(marketSourcesApi.stop).mockResolvedValue({ ok: true })
      const store = useProcessStore()
      const result = await store.stop(1, 'dzmd_ctp')
      expect(result).toBe(true)
      expect(marketSourcesApi.stop).toHaveBeenCalledWith(1)
      const { pending } = marketSourcePending
      expect(pending['source:1:stop']).toBe(true)
      store.applyProcessStatus({ name: 'dzmd_ctp', state: 'Stopping', pid: 1, event: 'StopSucceeded' })
      await vi.advanceTimersByTimeAsync(0)
      expect(pending['source:1:stop']).toBe(false)
    })

    it('HTTP 失败清 pending 并返回 false', async () => {
      vi.mocked(marketSourcesApi.stop).mockRejectedValue(new Error('stop failed'))
      const store = useProcessStore()
      expect(await store.stop(1, 'dzmd_ctp')).toBe(false)
      expect(marketSourcePending.pending['source:1:stop']).toBe(false)
    })

    // 超时兜底: distinguishTimeout+opLabel → resolve PENDING_TIMEOUT(truthy) 返回 true,
    // 聚合层 runOp 据此跳过 error(§7.2 双 toast 去重)；toast 文案为可读 opLabel
    it('超时兜底（30s）清 pending、返回 true 并 toast「行情源停止超时」一次', async () => {
      vi.mocked(marketSourcesApi.stop).mockImplementation(() => new Promise(() => {}))
      const store = useProcessStore()
      const toast = useToastStore()
      const errorSpy = vi.spyOn(toast, 'error')
      const p = store.stop(1, 'dzmd_ctp')
      expect(marketSourcePending.pending['source:1:stop']).toBe(true)
      await vi.advanceTimersByTimeAsync(30_001)
      expect(marketSourcePending.pending['source:1:stop']).toBe(false)
      const result = await p
      expect(result).toBe(true)  // PENDING_TIMEOUT truthy → 跳过 error
      expect(errorSpy).toHaveBeenCalledTimes(1)  // 单 toast（去重）
      expect(errorSpy).toHaveBeenCalledWith(expect.stringContaining('行情源停止超时'))
    })
  })

  describe('removeSource', () => {
    it('HTTP 成功不清 pending，RTN Remove resolve 清除', async () => {
      vi.mocked(marketSourcesApi.remove).mockResolvedValue({ ok: true, id: 1 })
      const store = useProcessStore()
      const result = await store.removeSource(1, 'dzmd_ctp')
      expect(result).toBe(true)
      expect(marketSourcesApi.remove).toHaveBeenCalledWith(1)
      const { pending } = marketSourcePending
      expect(pending['source:1:remove']).toBe(true)
      store.applyProcessStatus({ name: 'dzmd_ctp', state: 'Stopped', pid: 0, event: 'RemoveSucceeded' })
      await vi.advanceTimersByTimeAsync(0)
      expect(pending['source:1:remove']).toBe(false)
    })

    it('HTTP 失败清 pending 并返回 false', async () => {
      vi.mocked(marketSourcesApi.remove).mockRejectedValue(new Error('remove failed'))
      const store = useProcessStore()
      expect(await store.removeSource(1, 'dzmd_ctp')).toBe(false)
      expect(marketSourcePending.pending['source:1:remove']).toBe(false)
    })

    // 超时兜底: distinguishTimeout+opLabel → resolve PENDING_TIMEOUT(truthy) 返回 true,
    // 聚合层 runOp 据此跳过 error(§7.2 双 toast 去重)；toast 文案为可读 opLabel
    it('超时兜底（30s）清 pending、返回 true 并 toast「行情源删除超时」一次', async () => {
      vi.mocked(marketSourcesApi.remove).mockImplementation(() => new Promise(() => {}))
      const store = useProcessStore()
      const toast = useToastStore()
      const errorSpy = vi.spyOn(toast, 'error')
      const p = store.removeSource(1, 'dzmd_ctp')
      expect(marketSourcePending.pending['source:1:remove']).toBe(true)
      await vi.advanceTimersByTimeAsync(30_001)
      expect(marketSourcePending.pending['source:1:remove']).toBe(false)
      const result = await p
      expect(result).toBe(true)  // PENDING_TIMEOUT truthy → 跳过 error
      expect(errorSpy).toHaveBeenCalledTimes(1)  // 单 toast（去重）
      expect(errorSpy).toHaveBeenCalledWith(expect.stringContaining('行情源删除超时'))
    })
  })

  describe('applyProcessStatus event 处理（契约 process）', () => {
    it('失败路径（event=*Failed）fail 清 pending, 不弹 toast（反馈由 NOTIFY_UI 弹窗承载）', async () => {
      vi.mocked(marketSourcesApi.start).mockResolvedValue({ ok: true, source: 'dzmd_ctp' })
      const store = useProcessStore()
      await store.start(1, 'dzmd_ctp')
      expect(marketSourcePending.pending['source:1:start']).toBe(true)

      const toast = useToastStore()
      const errorSpy = vi.spyOn(toast, 'error')
      store.applyProcessStatus({ name: 'dzmd_ctp', state: 'Crashed', pid: 0, message: 'process start failed', event: 'StartFailed' })
      await vi.advanceTimersByTimeAsync(0)
      expect(marketSourcePending.pending['source:1:start']).toBe(false)
      expect(errorSpy).not.toHaveBeenCalled()  // 契约 notify-ui: 失败弹窗由 NOTIFY_UI 帧承载
    })

    it('event 缺失（自发状态变化）不清 pending', async () => {
      vi.mocked(marketSourcesApi.start).mockResolvedValue({ ok: true, source: 'dzmd_ctp' })
      const store = useProcessStore()
      await store.start(1, 'dzmd_ctp')
      expect(marketSourcePending.pending['source:1:start']).toBe(true)
      store.applyProcessStatus({ name: 'dzmd_ctp', state: 'Crashed', pid: 0, message: 'exit_code=1' })
      await vi.advanceTimersByTimeAsync(0)
      expect(marketSourcePending.pending['source:1:start']).toBe(true)  // 自发变化不清 pending
    })

    it('未知 event 不清 pending（状态仍按完整状态写入）', async () => {
      vi.mocked(marketSourcesApi.start).mockResolvedValue({ ok: true, source: 'dzmd_ctp' })
      const store = useProcessStore()
      await store.start(1, 'dzmd_ctp')
      expect(marketSourcePending.pending['source:1:start']).toBe(true)

      store.applyProcessStatus({ name: 'dzmd_ctp', state: 'Running', pid: 1, event: 'Unknown' as never })
      // 未知 event 不参与 pending 清理；status 镜像照常覆盖（契约 process 单条完整状态）
      expect(marketSourcePending.pending['source:1:start']).toBe(true)
      expect(store.statuses['dzmd_ctp']).toEqual({
        name: 'dzmd_ctp', state: 'Running', pid: 1, event: 'Unknown',
      })
      marketSourcePending.resolve('source:1:start')
    })

    it('未记录 target 的 event 不清其他 source 的 pending', async () => {
      vi.mocked(marketSourcesApi.start).mockResolvedValue({ ok: true, source: 'dzmd_xtp' })
      const store = useProcessStore()
      await store.start(2, 'dzmd_xtp')
      expect(marketSourcePending.pending['source:2:start']).toBe(true)

      store.applyProcessStatus({ name: 'never-ran', state: 'Running', pid: 1, event: 'StartSucceeded' })
      // 守卫按 name→id 映射命中；未记录 target 不得清任何 pending，也不新增 key
      expect(marketSourcePending.pending['source:2:start']).toBe(true)
      expect(Object.keys(marketSourcePending.pending)).toEqual(['source:2:start'])
      expect(store.statuses['never-ran'].state).toBe('Running')
      marketSourcePending.resolve('source:2:start')
    })

    it('event=null（自发状态变化）不清 pending（契约 webui-ws §2.2）', async () => {
      vi.mocked(marketSourcesApi.start).mockResolvedValue({ ok: true, source: 'dzmd_ctp' })
      const store = useProcessStore()
      await store.start(1, 'dzmd_ctp')
      expect(marketSourcePending.pending['source:1:start']).toBe(true)

      store.applyProcessStatus({ name: 'dzmd_ctp', state: 'Crashed', pid: 0, event: null })
      expect(marketSourcePending.pending['source:1:start']).toBe(true)
      expect(store.statuses['dzmd_ctp'].state).toBe('Crashed')
      marketSourcePending.resolve('source:1:start')
    })

    // 回归（Remove 流程）：configs 已无该进程（RTN_PROCESS_CONFIG 先到）时，
    // RemoveSucceeded 仍必须清 remove pending（镜像不重建，副作用保留）
    it('已移除进程的 RemoveSucceeded 清 pending 但不重建镜像', async () => {
      vi.mocked(marketSourcesApi.remove).mockResolvedValue({ ok: true, id: 1 })
      const store = useProcessStore()
      store.applyProcessConfig({ dzmd_ctp: nonStrategyConfig() })
      await store.removeSource(1, 'dzmd_ctp')
      expect(marketSourcePending.pending['source:1:remove']).toBe(true)
      // 模拟 Remove 帧序：先 118（条目消失）再 116（RemoveSucceeded）
      store.applyProcessConfig({})
      store.applyProcessStatus({ name: 'dzmd_ctp', state: 'Stopping', pid: 1234, event: 'RemoveSucceeded' })
      await vi.advanceTimersByTimeAsync(0)
      expect(marketSourcePending.pending['source:1:remove']).toBe(false)  // pending 已清
      expect(store.statuses['dzmd_ctp']).toBeUndefined()           // 镜像不重建
    })
  })
})
