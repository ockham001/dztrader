import { describe, it, expect, vi, beforeEach } from 'vitest'
import { setActivePinia, createPinia } from 'pinia'
import { nextTick } from 'vue'
import { flushPromises } from '@vue/test-utils'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import { useProcessStore } from '@/stores/process'
import { useStrategiesStore } from '../strategies'
import type { StrategyItem } from '@/types/api'

vi.mock('@/api/strategies', () => ({
  strategiesApi: {
    list: vi.fn(),
    create: vi.fn(),
    patch: vi.fn(),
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

function strategyConfig(overrides: Record<string, unknown> = {}): Record<string, unknown> {
  return {
    category: 'strategy',
    exe: '/data/stg_demo',
    kind: 'native',
    md_source: 'dzmd_ctp',
    work_dir: '/data',
    args: [],
    env: {},
    restart: { enabled: false, max_attempts: 0, backoff_sec: 0 },
    enabled: false,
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
      item('stg_like_md', { category: 'md' }),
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
      // 非策略进程不进入策略列表
      dzmd_ctp: { category: 'md', args: [] },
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
      name: 'stg_demo', exe: '/data/stg_demo', kind: 'native', md_source: 'dzmd_ctp',
    })
    expect(result).toEqual({ ok: true, requestId: 42 })
    expect(store.registerPhase).toBe('waiting')
    expect(store.activeRequestId).toBe(42)
    expect(store.pendingRegisters).toEqual({ 42: 'stg_demo' })

    // 未知 / 不匹配 request_id 忽略（等待态不清除、不刷新列表）
    expect(store.applyRegisterResult({ request_id: 999, ok: true })).toBe(false)
    // 形状非法的 ok 不得清等待态
    expect(store.applyRegisterResult({ request_id: 42, ok: 'yes' as unknown as boolean })).toBe(false)
    expect(store.applyRegisterResult({ request_id: 42 } as never)).toBe(false)
    expect(store.registerPhase).toBe('waiting')
    expect(strategiesApi.list).not.toHaveBeenCalled()
  })

  it('匹配的 ok=true 结果清除等待态显示成功并刷新列表', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 42 })
    vi.mocked(strategiesApi.list).mockResolvedValue([item('stg_demo')])
    const store = useStrategiesStore()
    await store.registerStrategy({
      name: 'stg_demo', exe: '/data/stg_demo', kind: 'native', md_source: 'dzmd_ctp',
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
      name: 'stg_demo', exe: '/data/stg_demo', kind: 'native', md_source: 'dzmd_ctp',
    })
    expect(store.applyRegisterResult({ request_id: 43, ok: false, code: 'strategy_exists', error: '' })).toBe(true)
    expect(store.registerPhase).toBe('failed')
    expect(store.registerError).toBe('已存在同名策略')
    expect(strategiesApi.list).not.toHaveBeenCalled()

    // 再次提交 = 重试（旧失败态被替换为新的等待态）
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 44 })
    const retry = await store.registerStrategy({
      name: 'stg_demo', exe: '/data/stg_demo', kind: 'native', md_source: 'dzmd_ctp',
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
      name: 'stg_a', exe: '/data/a', kind: 'native', md_source: 'dzmd_ctp',
    })
    // 模拟另一个窗口/请求也处于 pending，但当前界面等待的仍是 42
    store.pendingRegisters = { 42: 'stg_a', 43: 'stg_b' }

    expect(store.applyRegisterResult({ request_id: 43, ok: true })).toBe(false)
    expect(store.registerPhase).toBe('waiting')
    expect(store.activeRequestId).toBe(42)
    expect(store.pendingRegisters).toEqual({ 42: 'stg_a' })
    expect(strategiesApi.list).not.toHaveBeenCalled()

    expect(store.applyRegisterResult({ request_id: 42, ok: true })).toBe(true)
    expect(store.registerPhase).toBe('success')
  })

  it('等待期间拒绝重复提交；create 失败返回可读错误（4xx 映射 / 503 固定文案）', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValueOnce({ request_id: 50 })
    const store = useStrategiesStore()
    await store.registerStrategy({ name: 'stg_a', exe: '/data/a', kind: 'native', md_source: 'dzmd_ctp' })
    const dup = await store.registerStrategy({ name: 'stg_b', exe: '/data/b', kind: 'native', md_source: 'dzmd_ctp' })
    expect(dup.ok).toBe(false)
    expect(strategiesApi.create).toHaveBeenCalledTimes(1)

    // 清掉等待态后测 API 失败
    store.applyRegisterResult({ request_id: 50, ok: true })
    store.resetRegisterState()

    vi.mocked(strategiesApi.create).mockRejectedValueOnce(new ApiError(400, {
      error: 'strategy already exists', code: 'strategy_exists',
    }))
    const r1 = await store.registerStrategy({ name: 'stg_a', exe: '/data/a', kind: 'native', md_source: 'dzmd_ctp' })
    expect(r1).toEqual({ ok: false, message: '已存在同名策略' })
    expect(store.registerPhase).not.toBe('waiting')

    vi.mocked(strategiesApi.create).mockRejectedValueOnce(new ApiError(503, { error: 'shm writer not available' }))
    const r2 = await store.registerStrategy({ name: 'stg_a', exe: '/data/a', kind: 'native', md_source: 'dzmd_ctp' })
    expect(r2).toEqual({ ok: false, message: '请求未到达主进程，请重试' })
  })

  it('resetRegisterState 不重置等待态（只有匹配的 WS 结果才能清除）', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 60 })
    const store = useStrategiesStore()
    await store.registerStrategy({ name: 'stg_a', exe: '/data/a', kind: 'native', md_source: 'dzmd_ctp' })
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
        name: 'stg_a', exe: '/data/a', kind: 'native', md_source: 'dzmd_ctp',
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
        name: 'stg_a', exe: '/data/a', kind: 'native', md_source: 'dzmd_ctp',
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
