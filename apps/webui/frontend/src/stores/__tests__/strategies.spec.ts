import { describe, it, expect, vi, beforeEach } from 'vitest'
import { setActivePinia, createPinia } from 'pinia'
import { nextTick } from 'vue'
import { flushPromises } from '@vue/test-utils'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import { useProcessStore } from '@/stores/process'
import { runDataRecovery } from '@/composables/dataRecovery'
import {
  STRATEGY_ACTION_TIMEOUT_MS,
  STRATEGY_REMOVE_FAILED_TEXT,
  STRATEGY_REMOVE_TIMEOUT_TEXT,
  STRATEGY_START_FAILED_TEXT,
  STRATEGY_START_TIMEOUT_TEXT,
  STRATEGY_STOP_FAILED_TEXT,
  STRATEGY_STOP_TIMEOUT_TEXT,
  useStrategiesStore,
} from '../strategies'
import type { StrategyCategory, StrategyItem } from '@/types/api'
import { nonStrategyConfig, strategyConfig } from '@/test-utils/processConfig'

vi.mock('@/api/strategies', () => ({
  strategiesApi: {
    list: vi.fn(),
    create: vi.fn(),
    patch: vi.fn(),
    start: vi.fn(),
    stop: vi.fn(),
    remove: vi.fn(),
  },
}))

function item(name: string, overrides: Partial<StrategyItem> = {}): StrategyItem {
  return {
    name,
    category: 'strategy',
    exe: `/data/${name}`,
    kind: 'native',
    md_source: 'dzmd_ctp',
    work_dir: '/data',
    args: [],
    env: {},
    restart: { enabled: false, max_attempts: 0, backoff_sec: 0 },
    enabled: false,
    state: 'Stopped',
    pid: 0,
    restart_pending: false,
    message: '',
    ...overrides,
  }
}

describe('useStrategiesStore · 列表加载与实时镜像合并（契约 rest §2.14）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
  })

  it('load 拉取 GET /api/strategies：含 enabled=false、按 name 升序、按 category=策略 判据过滤', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([
      item('z_strategy', { enabled: false }),
      // 非策略条目（即使名字像 stg_ 前缀）不入列表
      item('stg_like_md', { category: 'md' as unknown as StrategyCategory }),
      item('a_strategy', { enabled: true, state: 'Running', pid: 1234 }),
    ])
    const store = useStrategiesStore()
    await store.load()

    expect(strategiesApi.list).toHaveBeenCalledTimes(1)
    expect(store.loaded).toBe(true)
    expect(store.loading).toBe(false)
    expect(store.error).toBeNull()
    expect(store.strategies.map(s => s.name)).toEqual(['a_strategy', 'z_strategy'])
    // enabled=false 的策略在列表中
    expect(store.strategies.find(s => s.name === 'z_strategy')!.enabled).toBe(false)
    // 非 category=strategy 的条目被排除
    expect(store.strategies.some(s => s.name === 'stg_like_md')).toBe(false)
  })

  it('load 失败记录可读错误；成功后清空错误', async () => {
    vi.mocked(strategiesApi.list).mockRejectedValueOnce(new ApiError(403, { error: 'admin required' }))
    const store = useStrategiesStore()
    await store.load()
    expect(store.error).toBe('无权限查看策略列表')
    expect(store.loaded).toBe(false)

    vi.mocked(strategiesApi.list).mockResolvedValue([item('stg_demo')])
    await store.load()
    expect(store.error).toBeNull()
    expect(store.loaded).toBe(true)
    expect(store.strategies).toHaveLength(1)
  })

  it('process_status 实时镜像覆盖 REST 快照的状态字段（configs 未初始化也生效）', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([item('stg_demo', { state: 'Stopped', pid: 0 })])
    const store = useStrategiesStore()
    const process = useProcessStore()
    await store.load()

    process.applyProcessStatus({
      name: 'stg_demo', state: 'Crashed', pid: 0, restart_pending: true, message: 'exit_code=1, will restart',
    })
    const live = store.strategies.find(s => s.name === 'stg_demo')!
    expect(live.state).toBe('Crashed')
    expect(live.restart_pending).toBe(true)
    expect(live.message).toBe('exit_code=1, will restart')

    process.applyProcessStatus({ name: 'stg_demo', state: 'Running', pid: 23456, restart_pending: false })
    expect(store.strategies.find(s => s.name === 'stg_demo')!.pid).toBe(23456)
    expect(store.strategies.find(s => s.name === 'stg_demo')!.state).toBe('Running')
  })

  it('process_config 全量镜像比 REST 快照新：覆盖配置字段、追加新策略、移除已消失条目', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([
      item('stg_demo', { enabled: false, args: ['old'] }),
      item('stg_removed', { enabled: false }),
    ])
    const store = useStrategiesStore()
    const process = useProcessStore()
    await store.load()

    process.applyProcessConfig({
      // 非策略进程（合法非策略配置，不含 category）不进入策略列表
      dzmd_ctp: nonStrategyConfig(),
      stg_demo: strategyConfig({
        enabled: true,
        args: ['--fast'],
        env: { KEY: 'v' },
        restart: { enabled: true, max_attempts: 3, backoff_sec: 5 },
      }),
      // 通过 WS 新注册、REST 快照尚未刷新到的策略
      stg_new: strategyConfig({ exe: '/data/stg_new', md_source: 'dzmd_xtp' }),
    })
    process.applyProcessStatus({ name: 'stg_demo', state: 'Running', pid: 99 })

    expect(store.strategies.map(s => s.name)).toEqual(['stg_demo', 'stg_new'])
    const demo = store.strategies.find(s => s.name === 'stg_demo')!
    expect(demo.enabled).toBe(true)
    expect(demo.args).toEqual(['--fast'])
    expect(demo.env).toEqual({ KEY: 'v' })
    expect(demo.restart).toEqual({ enabled: true, max_attempts: 3, backoff_sec: 5 })
    expect(demo.state).toBe('Running')
    expect(demo.pid).toBe(99)
    expect(store.strategies.find(s => s.name === 'stg_new')!.md_source).toBe('dzmd_xtp')
    // REST 中有、但 process_config 全量镜像中已消失 = 已移除
    expect(store.strategies.some(s => s.name === 'stg_removed')).toBe(false)
  })

  it('process_config 全量镜像的缺省可选字段 = 未登记（清除 REST 快照里的旧值）', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([
      item('stg_demo', { python: '/usr/bin/python3', logs_dir: '/old/logs', config_path: '/old/cfg.json' }),
    ])
    const store = useStrategiesStore()
    const process = useProcessStore()
    await store.load()

    process.applyProcessConfig({ stg_demo: strategyConfig() })
    const live = store.strategies.find(s => s.name === 'stg_demo')!
    expect(live.python).toBeUndefined()
    expect(live.logs_dir).toBeUndefined()
    expect(live.config_path).toBeUndefined()
  })
})

describe('useStrategiesStore · 注册 pending 与 WS 结果（契约 rest §2.14 / webui-ws §2.3）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.list).mockResolvedValue([])
  })

  it('create 返回 202 request_id → 记 pending 并进入等待态；未知 request_id 的 WS 结果忽略', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 42 })
    const store = useStrategiesStore()
    const result = await store.registerStrategy({
      exe: '/data/stg_demo', md_source: 'dzmd_ctp',
    })
    expect(result).toEqual({ ok: true, requestId: 42 })
    expect(store.registerPhase).toBe('waiting')
    expect(store.activeRequestId).toBe(42)
    expect(store.pendingRegisters).toEqual({ 42: true })

    // 未知 / 不匹配 request_id 忽略（等待态不清除、不刷新列表）
    expect(store.applyRegisterResult({ request_id: 999, ok: true })).toBe(false)
    // 形状非法的 ok 不得清等待态
    expect(store.applyRegisterResult({ request_id: 42, ok: 'yes' as unknown as boolean })).toBe(false)
    expect(store.applyRegisterResult({ request_id: 42 } as never)).toBe(false)
    expect(store.registerPhase).toBe('waiting')
    expect(strategiesApi.list).not.toHaveBeenCalled()
  })

  it('WS 结果先于 HTTP 202 响应到达时不丢结果（#1077）：在途暂存，202 到达后立即消费', async () => {
    let resolveCreate!: (v: { request_id: number }) => void
    vi.mocked(strategiesApi.create).mockReturnValue(
      new Promise((resolve) => { resolveCreate = resolve }),
    )
    vi.mocked(strategiesApi.list).mockResolvedValue([item('stg_demo')])
    const store = useStrategiesStore()
    const pending = store.registerStrategy({ exe: '/data/stg_demo', md_source: 'dzmd_ctp' })
    // WS 结果可能先于 HTTP 202 响应体到达浏览器（同一事件通道往返）
    expect(store.applyRegisterResult({ request_id: 42, ok: true })).toBe(false)
    expect(store.registerPhase).toBe('idle')
    resolveCreate({ request_id: 42 })
    await expect(pending).resolves.toEqual({ ok: true, requestId: 42 })
    expect(store.registerPhase).toBe('success')
    expect(store.registerError).toBeNull()
    expect(store.pendingRegisters).toEqual({})
    expect(store.activeRequestId).toBeNull()
    await flushPromises()
    expect(strategiesApi.list).toHaveBeenCalledTimes(1)
  })

  it('WS 早到的失败结果同样被消费（#1077）：进入失败态并给出可读原因', async () => {
    let resolveCreate!: (v: { request_id: number }) => void
    vi.mocked(strategiesApi.create).mockReturnValue(
      new Promise((resolve) => { resolveCreate = resolve }),
    )
    const store = useStrategiesStore()
    const pending = store.registerStrategy({ exe: '/data/stg_demo', md_source: 'dzmd_ctp' })
    expect(store.applyRegisterResult({
      request_id: 42, ok: false, code: 'strategy_exists', error: '',
    })).toBe(false)
    resolveCreate({ request_id: 42 })
    await expect(pending).resolves.toEqual({ ok: true, requestId: 42 })
    expect(store.registerPhase).toBe('failed')
    expect(store.registerError).toBe('已存在同名策略')
    expect(store.pendingRegisters).toEqual({})
    expect(strategiesApi.list).not.toHaveBeenCalled()
  })

  it('POST 失败清空在途缓冲（#1077）：dzweb 重启后 request_id 重排也不会误用旧结果', async () => {
    let rejectCreate!: (e: unknown) => void
    vi.mocked(strategiesApi.create).mockReturnValueOnce(
      new Promise((_resolve, reject) => { rejectCreate = reject }),
    )
    const store = useStrategiesStore()
    const first = store.registerStrategy({ exe: '/data/a', md_source: 'dzmd_ctp' })
    expect(store.applyRegisterResult({ request_id: 42, ok: true })).toBe(false)
    rejectCreate(new ApiError(503, { error: 'shm writer not available' }))
    await expect(first).resolves.toEqual({ ok: false, message: '请求未到达主进程，请重试' })

    // 下一次请求即使 request_id 同号，也不得消费上一次失败请求的在途缓冲
    vi.mocked(strategiesApi.create).mockResolvedValueOnce({ request_id: 42 })
    const second = await store.registerStrategy({ exe: '/data/b', md_source: 'dzmd_ctp' })
    expect(second).toEqual({ ok: true, requestId: 42 })
    expect(store.registerPhase).toBe('waiting')
    expect(store.pendingRegisters).toEqual({ 42: true })
  })

  it('在途缓冲上限 8 条（#1077）：超限淘汰最旧，最新结果仍可消费', async () => {
    let resolveCreate!: (v: { request_id: number }) => void
    vi.mocked(strategiesApi.create).mockReturnValue(
      new Promise((resolve) => { resolveCreate = resolve }),
    )
    const store = useStrategiesStore()
    const pending = store.registerStrategy({ exe: '/data/a', md_source: 'dzmd_ctp' })
    for (let id = 1; id <= 9; id += 1) {
      expect(store.applyRegisterResult({ request_id: id, ok: true })).toBe(false)
    }
    // 第 1 条已被淘汰（只剩 2..9）；最新第 9 条仍被消费
    resolveCreate({ request_id: 9 })
    await expect(pending).resolves.toEqual({ ok: true, requestId: 9 })
    expect(store.registerPhase).toBe('success')
  })

  it('匹配的 ok=true 结果清除等待态显示成功并刷新列表', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 42 })
    vi.mocked(strategiesApi.list).mockResolvedValue([item('stg_demo')])
    const store = useStrategiesStore()
    await store.registerStrategy({
      exe: '/data/stg_demo', md_source: 'dzmd_ctp',
    })

    expect(store.applyRegisterResult({ request_id: 42, ok: true })).toBe(true)
    expect(store.registerPhase).toBe('success')
    expect(store.registerError).toBeNull()
    expect(store.pendingRegisters).toEqual({})
    await flushPromises()
    expect(strategiesApi.list).toHaveBeenCalledTimes(1)
    expect(store.strategies.map(s => s.name)).toEqual(['stg_demo'])
  })

  it('匹配的 ok=false 结果进入失败态：优先 error，缺省按 code 映射中文；随后允许重试', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 43 })
    const store = useStrategiesStore()
    await store.registerStrategy({
      exe: '/data/stg_demo', md_source: 'dzmd_ctp',
    })
    expect(store.applyRegisterResult({ request_id: 43, ok: false, code: 'strategy_exists', error: '' })).toBe(true)
    expect(store.registerPhase).toBe('failed')
    expect(store.registerError).toBe('已存在同名策略')
    expect(strategiesApi.list).not.toHaveBeenCalled()

    // 再次提交 = 重试（旧失败态被替换为新的等待态）
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 44 })
    const retry = await store.registerStrategy({
      exe: '/data/stg_demo', md_source: 'dzmd_ctp',
    })
    expect(retry).toEqual({ ok: true, requestId: 44 })
    expect(store.registerPhase).toBe('waiting')
    expect(store.activeRequestId).toBe(44)
    expect(store.applyRegisterResult({
      request_id: 44, ok: false, code: 'strategy_exists', error: 'strategy already exists: stg_demo',
    })).toBe(true)
    expect(store.registerError).toBe('strategy already exists: stg_demo')
  })

  it('并发 pending：非当前等待 request_id 的结果忽略（不清等待态，但移出 pending 映射）', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 42 })
    const store = useStrategiesStore()
    await store.registerStrategy({
      exe: '/data/a', md_source: 'dzmd_ctp',
    })
    // 模拟另一个窗口/请求也处于 pending，但当前界面等待的仍是 42
    store.pendingRegisters = { 42: true, 43: true }

    expect(store.applyRegisterResult({ request_id: 43, ok: true })).toBe(false)
    expect(store.registerPhase).toBe('waiting')
    expect(store.activeRequestId).toBe(42)
    expect(store.pendingRegisters).toEqual({ 42: true })
    expect(strategiesApi.list).not.toHaveBeenCalled()

    expect(store.applyRegisterResult({ request_id: 42, ok: true })).toBe(true)
    expect(store.registerPhase).toBe('success')
  })

  it('等待期间拒绝重复提交；create 失败返回可读错误（4xx 映射 / 503 固定文案）', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValueOnce({ request_id: 50 })
    const store = useStrategiesStore()
    await store.registerStrategy({ exe: '/data/a', md_source: 'dzmd_ctp' })
    const dup = await store.registerStrategy({ exe: '/data/b', md_source: 'dzmd_ctp' })
    expect(dup.ok).toBe(false)
    expect(strategiesApi.create).toHaveBeenCalledTimes(1)

    // 清掉等待态后测 API 失败
    store.applyRegisterResult({ request_id: 50, ok: true })
    store.resetRegisterState()

    vi.mocked(strategiesApi.create).mockRejectedValueOnce(new ApiError(400, {
      error: 'strategy already exists', code: 'strategy_exists',
    }))
    const r1 = await store.registerStrategy({ exe: '/data/a', md_source: 'dzmd_ctp' })
    expect(r1).toEqual({ ok: false, message: '已存在同名策略' })
    expect(store.registerPhase).not.toBe('waiting')

    vi.mocked(strategiesApi.create).mockRejectedValueOnce(new ApiError(503, { error: 'shm writer not available' }))
    const r2 = await store.registerStrategy({ exe: '/data/a', md_source: 'dzmd_ctp' })
    expect(r2).toEqual({ ok: false, message: '请求未到达主进程，请重试' })
  })

  it('resetRegisterState 不重置等待态（只有匹配的 WS 结果才能清除）', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 60 })
    const store = useStrategiesStore()
    await store.registerStrategy({ exe: '/data/a', md_source: 'dzmd_ctp' })
    store.resetRegisterState()
    expect(store.registerPhase).toBe('waiting')
    expect(store.applyRegisterResult({ request_id: 60, ok: false, code: 'invalid_strategy_entry' })).toBe(true)
    expect(store.registerPhase).toBe('failed')
    expect(store.registerError).toBe('策略条目字段非法')
    store.resetRegisterState()
    expect(store.registerPhase).toBe('idle')
    expect(store.registerError).toBeNull()
  })

  it('等待结果超时兜底：超时进入失败态并解锁重试；超时后迟到的 WS 结果忽略', async () => {
    vi.useFakeTimers()
    try {
      vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 70 })
      const store = useStrategiesStore()
      await store.registerStrategy({
        exe: '/data/a', md_source: 'dzmd_ctp',
      })
      expect(store.registerPhase).toBe('waiting')
      vi.advanceTimersByTime(9999)
      expect(store.registerPhase).toBe('waiting')
      vi.advanceTimersByTime(1)
      expect(store.registerPhase).toBe('failed')
      expect(store.registerError).toContain('超时')
      expect(store.pendingRegisters).toEqual({})
      expect(store.activeRequestId).toBeNull()
      // 超时后迟到结果：request_id 已移出 pending → 忽略，不误报成功
      expect(store.applyRegisterResult({ request_id: 70, ok: true })).toBe(false)
      expect(store.registerPhase).toBe('failed')
      // 解锁后可重试
      vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 71 })
      const retry = await store.registerStrategy({
        exe: '/data/a', md_source: 'dzmd_ctp',
      })
      expect(retry).toEqual({ ok: true, requestId: 71 })
      expect(store.registerPhase).toBe('waiting')
      store.applyRegisterResult({ request_id: 71, ok: false, code: 'strategy_exists' })
      expect(store.registerPhase).toBe('failed')
    } finally {
      vi.useRealTimers()
    }
  })
})

describe('useStrategiesStore · 编辑元数据与生效信号（契约 rest §2.14 PATCH）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.list).mockResolvedValue([])
  })

  it('PATCH 200 只显示「已提交，等待配置生效」；process_config 全量出现期望值后才标记已生效', async () => {
    vi.mocked(strategiesApi.patch).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    const process = useProcessStore()

    const result = await store.patchStrategy('stg_demo', { md_source: 'dzmd_xtp', args: ['--fast'] })
    expect(result).toEqual({ ok: true })
    expect(strategiesApi.patch).toHaveBeenCalledWith('stg_demo', { md_source: 'dzmd_xtp', args: ['--fast'] })
    expect(store.editFeedback['stg_demo']).toEqual({ phase: 'submitted', message: '已提交，等待配置生效' })
    expect(store.pendingEdits['stg_demo']).toEqual({ md_source: 'dzmd_xtp', args: ['--fast'] })

    // 旧配置（未包含修改）到达，仍保持已提交
    process.applyProcessConfig({ stg_demo: strategyConfig() })
    await nextTick()
    expect(store.editFeedback['stg_demo'].phase).toBe('submitted')

    // process_config 全量镜像出现期望值 → 生效
    process.applyProcessConfig({
      stg_demo: strategyConfig({ md_source: 'dzmd_xtp', args: ['--fast'] }),
    })
    await nextTick()
    expect(store.editFeedback['stg_demo']).toEqual({ phase: 'effective', message: '配置已生效' })
    expect(store.pendingEdits['stg_demo']).toBeUndefined()
  })

  it('process_config 先于 PATCH 200 响应到达时立即判定已生效（#1077）', async () => {
    let resolvePatch!: (v: { ok: true }) => void
    vi.mocked(strategiesApi.patch).mockReturnValue(new Promise((r) => { resolvePatch = r }))
    const store = useStrategiesStore()
    const process = useProcessStore()
    const pending = store.patchStrategy('stg_demo', { md_source: 'dzmd_xtp' })
    // process_config 镜像可能先于 PATCH 200 响应体到达浏览器（同一事件通道往返）
    process.applyProcessConfig({ stg_demo: strategyConfig({ md_source: 'dzmd_xtp' }) })
    await nextTick()
    expect(store.editFeedback['stg_demo']).toBeUndefined()
    resolvePatch({ ok: true })
    await expect(pending).resolves.toEqual({ ok: true })
    expect(store.editFeedback['stg_demo']).toEqual({ phase: 'effective', message: '配置已生效' })
    expect(store.pendingEdits['stg_demo']).toBeUndefined()
  })

  it('env 增量语义：null 表示删除 key，镜像中该 key 消失即视为生效', async () => {
    vi.mocked(strategiesApi.patch).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    const process = useProcessStore()
    await store.patchStrategy('stg_demo', { env: { OLD_VAR: null, NEW_VAR: '1' } })
    process.applyProcessConfig({
      stg_demo: strategyConfig({ env: { OLD_VAR: 'still-there', NEW_VAR: '1' } }),
    })
    await nextTick()
    expect(store.editFeedback['stg_demo'].phase).toBe('submitted')

    process.applyProcessConfig({ stg_demo: strategyConfig({ env: { NEW_VAR: '1' } }) })
    await nextTick()
    expect(store.editFeedback['stg_demo'].phase).toBe('effective')
  })

  it('可选路径 / python 传空串清除：镜像中字段缺失或为空串即视为生效', async () => {
    vi.mocked(strategiesApi.patch).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    const process = useProcessStore()
    await store.patchStrategy('stg_demo', { logs_dir: '', python: '' })
    process.applyProcessConfig({ stg_demo: strategyConfig() })
    await nextTick()
    expect(store.editFeedback['stg_demo'].phase).toBe('effective')
  })

  it('PATCH 失败返回可读错误且不写「已提交」反馈（immutable_field / admin_required / not_found / 503）', async () => {
    const store = useStrategiesStore()
    const cases: Array<[ApiError, string]> = [
      [new ApiError(400, { error: 'immutable field', code: 'immutable_field' }), '不可修改'],
      [new ApiError(403, { error: 'admin required', code: 'admin_required' }), '仅管理员'],
      [new ApiError(404, { error: 'strategy not found', code: 'strategy_not_found' }), '策略不存在'],
      [new ApiError(503, { error: 'shm writer not available' }), '请求未到达主进程，请重试'],
    ]
    for (const [error, expected] of cases) {
      vi.mocked(strategiesApi.patch).mockRejectedValueOnce(error)
      const result = await store.patchStrategy('stg_demo', { md_source: 'dzmd_xtp' })
      expect(result.ok).toBe(false)
      expect(result.message).toContain(expected)
      expect(store.editFeedback['stg_demo']).toBeUndefined()
      expect(store.pendingEdits['stg_demo']).toBeUndefined()
    }
  })

  it('提交中防重入；结束后 editSubmitting 复位', async () => {
    let resolvePatch!: (v: { ok: true }) => void
    vi.mocked(strategiesApi.patch).mockReturnValue(new Promise((r) => { resolvePatch = r }))
    const store = useStrategiesStore()
    const first = store.patchStrategy('stg_demo', { md_source: 'dzmd_xtp' })
    expect(store.editSubmitting['stg_demo']).toBe(true)
    const second = await store.patchStrategy('stg_demo', { md_source: 'dzmd_ctp' })
    expect(second.ok).toBe(false)
    expect(strategiesApi.patch).toHaveBeenCalledTimes(1)
    resolvePatch({ ok: true })
    await expect(first).resolves.toEqual({ ok: true })
    expect(store.editSubmitting['stg_demo']).toBe(false)
  })

  it('等待配置生效超时兜底：超时清 pending 并显示可见提示；迟到镜像不再改判为已生效', async () => {
    vi.useFakeTimers()
    try {
      vi.mocked(strategiesApi.patch).mockResolvedValue({ ok: true })
      const store = useStrategiesStore()
      const process = useProcessStore()
      await store.patchStrategy('stg_demo', { md_source: 'dzmd_xtp' })
      expect(store.editFeedback['stg_demo'].phase).toBe('submitted')
      vi.advanceTimersByTime(10000)
      expect(store.pendingEdits['stg_demo']).toBeUndefined()
      expect(store.editFeedback['stg_demo'].phase).toBe('failed')
      expect(store.editFeedback['stg_demo'].message).toContain('超时')
      // 迟到镜像：pending 已清，不再把超时提示改回「配置已生效」
      process.applyProcessConfig({ stg_demo: strategyConfig({ md_source: 'dzmd_xtp' }) })
      await nextTick()
      expect(store.editFeedback['stg_demo'].phase).toBe('failed')
    } finally {
      vi.useRealTimers()
    }
  })
})

describe('useStrategiesStore · 启动 / 停止 / 移除动作（契约 rest §2.14 / webui-ws §5 第 1 条）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.list).mockResolvedValue([])
  })

  it('Start：HTTP 200 只进入已提交等待态；process_config enabled=true 且状态进入 Starting/Running 才清除 pending', async () => {
    vi.mocked(strategiesApi.start).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    const process = useProcessStore()

    const result = await store.startStrategy('stg_demo')
    expect(result).toEqual({ ok: true })
    expect(strategiesApi.start).toHaveBeenCalledWith('stg_demo')
    expect(store.actionFeedback['stg_demo']).toEqual({
      phase: 'submitted', action: 'start', message: '已提交，等待启动生效',
    })
    expect(store.pendingActions['stg_demo']).toBe('start')

    // 只有 config enabled=true、状态尚未进入 Starting/Running：仍不算生效
    process.applyProcessConfig({ stg_demo: strategyConfig({ enabled: true }) })
    await nextTick()
    expect(store.pendingActions['stg_demo']).toBe('start')
    expect(store.actionFeedback['stg_demo'].phase).toBe('submitted')

    // 对应状态帧到达 → 生效并清除 pending
    process.applyProcessStatus({ name: 'stg_demo', state: 'Starting', pid: 0 })
    await nextTick()
    expect(store.pendingActions['stg_demo']).toBeUndefined()
    expect(store.actionFeedback['stg_demo']).toEqual({
      phase: 'effective', action: 'start', message: '策略已启动',
    })
  })

  it('Start 对已 enabled=true 的已退出策略：不得因旧镜像立即判生效，须等状态帧进入 Starting/Running', async () => {
    vi.mocked(strategiesApi.start).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    const process = useProcessStore()
    process.applyProcessConfig({ stg_demo: strategyConfig({ enabled: true }) })
    process.applyProcessStatus({ name: 'stg_demo', state: 'Stopped', pid: 0 })
    await nextTick()

    await store.startStrategy('stg_demo')
    // config 镜像本来就是 enabled=true，但状态仍是 Stopped：不得判生效
    expect(store.pendingActions['stg_demo']).toBe('start')
    expect(store.actionFeedback['stg_demo'].phase).toBe('submitted')

    process.applyProcessStatus({ name: 'stg_demo', state: 'Running', pid: 321 })
    await nextTick()
    expect(store.pendingActions['stg_demo']).toBeUndefined()
    expect(store.actionFeedback['stg_demo'].phase).toBe('effective')
  })

  it('Stop：HTTP 200 不算生效；以 process_config 镜像 enabled=false 为清除信号', async () => {
    vi.mocked(strategiesApi.stop).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    const process = useProcessStore()
    process.applyProcessConfig({ stg_demo: strategyConfig({ enabled: true }) })
    process.applyProcessStatus({ name: 'stg_demo', state: 'Running', pid: 12 })
    await nextTick()

    const result = await store.stopStrategy('stg_demo')
    expect(result).toEqual({ ok: true })
    expect(strategiesApi.stop).toHaveBeenCalledWith('stg_demo')
    expect(store.actionFeedback['stg_demo']).toEqual({
      phase: 'submitted', action: 'stop', message: '已提交，等待停止生效',
    })
    expect(store.pendingActions['stg_demo']).toBe('stop')

    // 旧镜像（enabled=true）到达：保持等待态
    process.applyProcessConfig({ stg_demo: strategyConfig({ enabled: true }) })
    await nextTick()
    expect(store.pendingActions['stg_demo']).toBe('stop')
    expect(store.actionFeedback['stg_demo'].phase).toBe('submitted')

    // process_config 镜像 enabled=false → 生效
    process.applyProcessConfig({ stg_demo: strategyConfig({ enabled: false }) })
    await nextTick()
    expect(store.pendingActions['stg_demo']).toBeUndefined()
    expect(store.actionFeedback['stg_demo']).toEqual({
      phase: 'effective', action: 'stop', message: '策略已停止',
    })
  })

  it('Remove：HTTP 200 不算完成；以 process_config 条目消失（从 strategies 列表消失）为权威信号', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([item('stg_demo'), item('stg_keep', { enabled: true, state: 'Running' })])
    vi.mocked(strategiesApi.remove).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    const process = useProcessStore()
    await store.load()
    process.applyProcessConfig({
      stg_demo: strategyConfig(),
      stg_keep: strategyConfig({ enabled: true }),
    })
    await nextTick()

    const result = await store.removeStrategy('stg_demo')
    expect(result).toEqual({ ok: true })
    expect(strategiesApi.remove).toHaveBeenCalledWith('stg_demo')
    expect(store.actionFeedback['stg_demo']).toEqual({
      phase: 'submitted', action: 'remove', message: '已提交，等待移除完成',
    })
    expect(store.pendingActions['stg_demo']).toBe('remove')

    // 全量镜像仍含该条目：未完成
    process.applyProcessConfig({
      stg_demo: strategyConfig(),
      stg_keep: strategyConfig({ enabled: true }),
    })
    await nextTick()
    expect(store.pendingActions['stg_demo']).toBe('remove')

    // 条目从 process_config 消失 → 完成且列表同步移除
    process.applyProcessConfig({ stg_keep: strategyConfig({ enabled: true }) })
    await nextTick()
    expect(store.pendingActions['stg_demo']).toBeUndefined()
    expect(store.actionFeedback['stg_demo']).toEqual({
      phase: 'effective', action: 'remove', message: '策略已移除',
    })
    expect(store.strategies.map(s => s.name)).toEqual(['stg_keep'])
  })

  it('超时兜底：三种动作超时清 pending 并给可见提示；迟到镜像不再改判生效', async () => {
    vi.useFakeTimers()
    try {
      vi.mocked(strategiesApi.start).mockResolvedValue({ ok: true })
      vi.mocked(strategiesApi.stop).mockResolvedValue({ ok: true })
      vi.mocked(strategiesApi.remove).mockResolvedValue({ ok: true })
      const store = useStrategiesStore()
      const process = useProcessStore()

      await store.startStrategy('stg_a')
      await store.stopStrategy('stg_b')
      await store.removeStrategy('stg_c')
      vi.advanceTimersByTime(STRATEGY_ACTION_TIMEOUT_MS - 1)
      expect(store.pendingActions).toEqual({ stg_a: 'start', stg_b: 'stop', stg_c: 'remove' })

      vi.advanceTimersByTime(1)
      expect(store.pendingActions).toEqual({})
      expect(store.actionFeedback['stg_a']).toEqual({
        phase: 'failed', action: 'start', message: STRATEGY_START_TIMEOUT_TEXT,
      })
      expect(store.actionFeedback['stg_b']).toEqual({
        phase: 'failed', action: 'stop', message: STRATEGY_STOP_TIMEOUT_TEXT,
      })
      expect(store.actionFeedback['stg_c']).toEqual({
        phase: 'failed', action: 'remove', message: STRATEGY_REMOVE_TIMEOUT_TEXT,
      })
      for (const text of [STRATEGY_START_TIMEOUT_TEXT, STRATEGY_STOP_TIMEOUT_TEXT, STRATEGY_REMOVE_TIMEOUT_TEXT]) {
        expect(text).toContain('超时')
      }

      // 迟到镜像：pending 已清，不再把超时提示改回「生效」
      process.applyProcessConfig({ stg_b: strategyConfig({ enabled: false }) })
      await nextTick()
      expect(store.actionFeedback['stg_b'].phase).toBe('failed')
    } finally {
      vi.useRealTimers()
    }
  })

  it('HTTP 错误（403 admin_required / 404 strategy_not_found / 503）立即清 pending 并展示可读原因', async () => {
    const store = useStrategiesStore()

    vi.mocked(strategiesApi.start).mockRejectedValueOnce(
      new ApiError(403, { error: 'admin required', code: 'admin_required' }),
    )
    const r1 = await store.startStrategy('stg_a')
    expect(r1).toEqual({ ok: false, message: '仅管理员可执行该操作' })
    expect(store.pendingActions['stg_a']).toBeUndefined()
    expect(store.actionSubmitting['stg_a']).toBe(false)
    expect(store.actionFeedback['stg_a']).toEqual({
      phase: 'failed', action: 'start', message: '仅管理员可执行该操作',
    })
    expect(store.actionFeedback['stg_a'].message).not.toContain('admin_required')

    vi.mocked(strategiesApi.stop).mockRejectedValueOnce(
      new ApiError(404, { error: 'strategy not found', code: 'strategy_not_found' }),
    )
    const r2 = await store.stopStrategy('stg_b')
    expect(r2).toEqual({ ok: false, message: '策略不存在或已被移除' })
    expect(store.pendingActions['stg_b']).toBeUndefined()
    expect(store.actionFeedback['stg_b']).toEqual({
      phase: 'failed', action: 'stop', message: '策略不存在或已被移除',
    })
    expect(store.actionFeedback['stg_b'].message).not.toContain('strategy_not_found')

    vi.mocked(strategiesApi.remove).mockRejectedValueOnce(
      new ApiError(503, { error: 'shm writer not available' }),
    )
    const r3 = await store.removeStrategy('stg_c')
    expect(r3).toEqual({ ok: false, message: '请求未到达主进程，请重试' })
    expect(store.pendingActions['stg_c']).toBeUndefined()
    expect(store.actionFeedback['stg_c']).toEqual({
      phase: 'failed', action: 'remove', message: '请求未到达主进程，请重试',
    })
  })

  it('per-strategy 防重入：提交中与等待生效期间拒绝重复/并发动作', async () => {
    let resolveStart!: (value: { ok: true }) => void
    vi.mocked(strategiesApi.start).mockReturnValue(new Promise((r) => { resolveStart = r }))
    const store = useStrategiesStore()

    const first = store.startStrategy('stg_demo')
    expect(store.actionSubmitting['stg_demo']).toBe(true)
    expect(store.actionFeedback['stg_demo']).toEqual({
      phase: 'submitting', action: 'start', message: '正在提交启动请求…',
    })
    const dup = await store.startStrategy('stg_demo')
    expect(dup).toEqual({ ok: false, message: '已有操作正在处理，请稍候' })
    expect(strategiesApi.start).toHaveBeenCalledTimes(1)

    resolveStart({ ok: true })
    await expect(first).resolves.toEqual({ ok: true })
    expect(store.actionSubmitting['stg_demo']).toBe(false)
    expect(store.pendingActions['stg_demo']).toBe('start')

    // 等待生效期间，其它动作也拒绝，防止并发控制
    const stopWhilePending = await store.stopStrategy('stg_demo')
    expect(stopWhilePending.ok).toBe(false)
    expect(strategiesApi.stop).not.toHaveBeenCalled()
  })
})

describe('useStrategiesStore · 动作 event 对账（契约 webui-ws §5 第 1 条）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.list).mockResolvedValue([])
  })

  it('StartFailed：新到达的 process_status 事件立即清 pending 并置可读失败反馈（不等超时、不回显日志行）', async () => {
    vi.mocked(strategiesApi.start).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    const process = useProcessStore()
    process.applyProcessConfig({ stg_demo: strategyConfig({ enabled: false }) })
    process.applyProcessStatus({ name: 'stg_demo', state: 'Stopped', pid: 0 })
    await nextTick()

    await store.startStrategy('stg_demo')
    expect(store.pendingActions['stg_demo']).toBe('start')
    expect(store.actionFeedback['stg_demo'].phase).toBe('submitted')

    process.applyProcessStatus({
      name: 'stg_demo', state: 'Crashed', pid: 0, event: 'StartFailed', message: 'exit_code=1 spawn failed',
    })
    await nextTick()
    expect(store.pendingActions['stg_demo']).toBeUndefined()
    expect(store.actionFeedback['stg_demo']).toEqual({
      phase: 'failed', action: 'start', message: STRATEGY_START_FAILED_TEXT,
    })
    expect(store.actionFeedback['stg_demo'].message).toBe('启动失败，请查看状态说明或消息中心')
    expect(store.actionFeedback['stg_demo'].message).not.toContain('exit_code')
    expect(store.actionFeedback['stg_demo'].message).not.toContain('StartFailed')
  })

  it('StartSucceeded：新到达的成功事件清 pending 并置生效反馈（即使 config/state 信号未齐）', async () => {
    vi.mocked(strategiesApi.start).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    const process = useProcessStore()
    process.applyProcessConfig({ stg_demo: strategyConfig({ enabled: true }) })
    process.applyProcessStatus({ name: 'stg_demo', state: 'Stopped', pid: 0 })
    await nextTick()

    await store.startStrategy('stg_demo')
    expect(store.pendingActions['stg_demo']).toBe('start')
    expect(store.actionFeedback['stg_demo'].phase).toBe('submitted')

    // state 仍是 Stopped（不满足 Starting/Running 的回退信号），仅靠新事件 StartSucceeded 清除
    process.applyProcessStatus({ name: 'stg_demo', state: 'Stopped', pid: 0, event: 'StartSucceeded' })
    await nextTick()
    expect(store.pendingActions['stg_demo']).toBeUndefined()
    expect(store.actionFeedback['stg_demo']).toEqual({
      phase: 'effective', action: 'start', message: '策略已启动',
    })
  })

  it('StopFailed：新到达的失败事件立即清 pending + 失败反馈（不当作已停止）', async () => {
    vi.mocked(strategiesApi.stop).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    const process = useProcessStore()
    process.applyProcessConfig({ stg_demo: strategyConfig({ enabled: true }) })
    process.applyProcessStatus({ name: 'stg_demo', state: 'Running', pid: 12 })
    await nextTick()

    await store.stopStrategy('stg_demo')
    expect(store.pendingActions['stg_demo']).toBe('stop')

    process.applyProcessStatus({
      name: 'stg_demo', state: 'Running', pid: 12, event: 'StopFailed', message: 'stop rejected',
    })
    await nextTick()
    expect(store.pendingActions['stg_demo']).toBeUndefined()
    expect(store.actionFeedback['stg_demo']).toEqual({
      phase: 'failed', action: 'stop', message: STRATEGY_STOP_FAILED_TEXT,
    })
    expect(store.actionFeedback['stg_demo'].message).toBe('停止失败，请查看状态说明或消息中心')
    expect(store.actionFeedback['stg_demo'].message).not.toContain('StopFailed')
  })

  it('RemoveFailed：新到达的失败事件立即清 pending + 失败反馈；配置条目仍在，不能当移除成功', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([item('stg_demo', { enabled: true, state: 'Running', pid: 7 })])
    vi.mocked(strategiesApi.remove).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    const process = useProcessStore()
    await store.load()
    process.applyProcessConfig({ stg_demo: strategyConfig({ enabled: true }) })
    process.applyProcessStatus({ name: 'stg_demo', state: 'Running', pid: 7 })
    await nextTick()

    await store.removeStrategy('stg_demo')
    expect(store.pendingActions['stg_demo']).toBe('remove')

    process.applyProcessStatus({
      name: 'stg_demo', state: 'Running', pid: 7, event: 'RemoveFailed', message: 'remove rejected',
    })
    await nextTick()
    expect(store.pendingActions['stg_demo']).toBeUndefined()
    expect(store.actionFeedback['stg_demo']).toEqual({
      phase: 'failed', action: 'remove', message: STRATEGY_REMOVE_FAILED_TEXT,
    })
    expect(store.actionFeedback['stg_demo'].message).toBe('移除失败，请查看策略状态说明或消息中心')
    expect(store.actionFeedback['stg_demo'].message).not.toContain('RemoveFailed')
    // 条目仍在：策略列表仍包含它，且反馈不是 effective
    expect(store.strategies.map(s => s.name)).toEqual(['stg_demo'])
    expect(store.actionFeedback['stg_demo'].phase).not.toBe('effective')
  })

  it('陈旧 event 不误清：发起动作前的旧 event（同一 status 对象未更新）与无关策略的新 event 都不触发', async () => {
    vi.mocked(strategiesApi.start).mockResolvedValue({ ok: true })
    vi.mocked(strategiesApi.stop).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    const process = useProcessStore()

    // 镜像里已存在旧的 StartFailed / StopFailed（发起新动作时它们就是基线）
    process.applyProcessConfig({
      stg_a: strategyConfig({ enabled: false }),
      stg_b: strategyConfig({ enabled: true }),
    })
    process.applyProcessStatus({ name: 'stg_a', state: 'Crashed', pid: 0, event: 'StartFailed', message: 'old' })
    process.applyProcessStatus({ name: 'stg_b', state: 'Running', pid: 1, event: 'StopFailed', message: 'old' })
    await nextTick()

    await store.startStrategy('stg_a')
    await store.stopStrategy('stg_b')
    expect(store.pendingActions).toEqual({ stg_a: 'start', stg_b: 'stop' })

    // 无关策略的新状态带 event：不得误清 stg_a / stg_b
    process.applyProcessStatus({ name: 'other', state: 'Running', pid: 2, event: 'StartFailed' })
    await nextTick()
    expect(store.pendingActions).toEqual({ stg_a: 'start', stg_b: 'stop' })
    expect(store.actionFeedback['stg_a'].phase).toBe('submitted')
    expect(store.actionFeedback['stg_b'].phase).toBe('submitted')

    // process_config 变化触发对账：旧 status 对象仍是同一引用 → 旧 event 不误清
    process.applyProcessConfig({
      stg_a: strategyConfig({ enabled: false }),
      stg_b: strategyConfig({ enabled: true }),
      other: strategyConfig({ enabled: false }),
    })
    await nextTick()
    expect(store.pendingActions).toEqual({ stg_a: 'start', stg_b: 'stop' })

    // 其它策略的同步状态变化同样不误清
    process.applyProcessStatus({ name: 'other', state: 'Running', pid: 3 })
    await nextTick()
    expect(store.pendingActions).toEqual({ stg_a: 'start', stg_b: 'stop' })
  })
})

describe('useStrategiesStore · 镜像优先与重连恢复（ADR 0096 决策 2 / 契约 webui-ws §5 第 26 条）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
  })

  it('process_config 镜像到达即就绪：无需 REST 列表即可渲染，loaded=true、无错误', () => {
    const store = useStrategiesStore()
    const process = useProcessStore()

    process.applyProcessConfig({ stg_mirror: strategyConfig({ enabled: true }) })

    expect(strategiesApi.list).not.toHaveBeenCalled()
    expect(store.loaded).toBe(true)
    expect(store.error).toBeNull()
    expect(store.strategies.map(s => s.name)).toEqual(['stg_mirror'])
  })

  it('镜像到达清除旧 REST 列表错误；镜像就绪后一次 GET /api/strategies 失败不再遮住镜像数据', async () => {
    vi.mocked(strategiesApi.list).mockRejectedValueOnce(new ApiError(503, { error: 'shm writer not available' }))
    const store = useStrategiesStore()
    const process = useProcessStore()

    await store.load()
    expect(store.error).toBe('加载策略列表失败，请重试')
    expect(store.loaded).toBe(false)

    // WS 镜像到达：旧 REST 错误立即清除，列表以镜像为准可渲染
    process.applyProcessConfig({ stg_mirror: strategyConfig({ enabled: true }) })
    await nextTick()
    expect(store.error).toBeNull()
    expect(store.loaded).toBe(true)
    expect(store.strategies.map(s => s.name)).toEqual(['stg_mirror'])

    // 镜像已到达后的 REST 刷新失败：不重新设置错误、不遮住镜像策略
    vi.mocked(strategiesApi.list).mockRejectedValueOnce(new ApiError(503, { error: 'shm writer not available' }))
    await store.load()
    expect(store.error).toBeNull()
    expect(store.loaded).toBe(true)
    expect(store.strategies.map(s => s.name)).toEqual(['stg_mirror'])
  })

  it('未初始化不产生恢复请求；已初始化（页面加载过）后重连恢复重拉策略列表 REST 一次', async () => {
    // 未初始化：store 已创建但从未加载、镜像也未到达 → 恢复入口不请求
    const store = useStrategiesStore()
    await runDataRecovery()
    expect(strategiesApi.list).not.toHaveBeenCalled()

    // 页面加载过（已初始化）→ 重连恢复重拉 REST 一次
    vi.mocked(strategiesApi.list).mockResolvedValue([item('stg_rest')])
    await store.load()
    expect(strategiesApi.list).toHaveBeenCalledTimes(1)

    vi.mocked(strategiesApi.list).mockClear()
    vi.mocked(strategiesApi.list).mockResolvedValue([item('stg_rest'), item('stg_new')])
    await runDataRecovery()
    expect(strategiesApi.list).toHaveBeenCalledTimes(1)
    expect(store.strategies.map(s => s.name)).toEqual(['stg_new', 'stg_rest'])
  })
})
