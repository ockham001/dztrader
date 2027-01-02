import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { nextTick } from 'vue'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import { useAuthStore } from '@/stores/auth'
import { useProcessStore } from '@/stores/process'
import {
  STRATEGY_ACTION_TIMEOUT_MS,
  STRATEGY_REGISTER_TIMEOUT_MS,
  STRATEGY_REMOVE_FAILED_TEXT,
  STRATEGY_START_FAILED_TEXT,
  STRATEGY_START_TIMEOUT_TEXT,
  STRATEGY_STOP_FAILED_TEXT,
  useStrategiesStore,
} from '@/stores/strategies'
import { resetStrategyConsoleForTest, useStrategyConsole } from '@/composables/useStrategyConsole'
import {
  resetStrategyFileWorkspaceForTest,
  useStrategyFileWorkspace,
} from '@/composables/useStrategyFileWorkspace'
import { useToastStore } from '@/stores/toast'
import StrategyView from '../StrategyView.vue'
import type { ProcessConfig, StrategyItem, StrategyProcessConfig } from '@/types/api'
import { nonStrategyConfig, strategyConfig } from '@/test-utils/processConfig'

vi.mock('@/api/strategies', () => ({
  strategiesApi: {
    list: vi.fn(),
    create: vi.fn(),
    patch: vi.fn(),
    start: vi.fn(),
    stop: vi.fn(),
    remove: vi.fn(),
    file: vi.fn(),
    pathBrowse: vi.fn(),
    saveConfig: vi.fn(),
    logs: vi.fn(),
    logContent: vi.fn(),
    consoleConfig: vi.fn(),
    updateConsoleConfig: vi.fn(),
  },
}))

const ModalStub = {
  props: ['open', 'title'],
  emits: ['close'],
  template: '<div v-if="open" class="modal-stub"><slot /><slot name="footer" /></div>',
}

// 路径选择器可控 stub（#1379）：StrategyView 只接线 props / select / close；
// 选择器自身行为由 PathPicker.spec.ts 用真实组件覆盖。
const PathPickerStub = {
  props: ['open', 'mode', 'initialPath', 'title'],
  emits: ['select', 'close'],
  template: '<div v-if="open" class="path-picker-stub"></div>',
}

function makeItem(name: string, overrides: Partial<StrategyItem> = {}): StrategyItem {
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

function baseList(): StrategyItem[] {
  return [
    makeItem('custom_alpha', { kind: 'python', python: '/usr/bin/python3', logs_dir: '/data/custom_alpha/logs' }),
    makeItem('stg_beta', {
      enabled: true, state: 'Running', pid: 4321, message: 'running ok',
      logs_dir: '/data/logs', config_path: '/data/cfg.json',
      readme_path: '/data/README.md',
    }),
    makeItem('stg_disabled', { enabled: false, state: 'Stopped', pid: 0 }),
  ]
}

function configFor(name: string, overrides: Partial<StrategyProcessConfig> = {}): StrategyProcessConfig {
  return strategyConfig({ exe: `/data/${name}`, ...overrides })
}

const BASE_RESTART = { enabled: false, max_attempts: 0, backoff_sec: 0 }

/**
 * 构建与 baseList 对齐的 process_config 全量镜像（#1073）：含已注册行情源 dzmd_ctp / dzmd_xtp
 * 与三个基础策略条目，供「行情源下拉」与列表合并共用（applyProcessConfig 后策略列表以镜像为准）。
 */
function buildProcessConfigs(
  mdSources: string[] = ['dzmd_ctp', 'dzmd_xtp'],
): Record<string, ProcessConfig> {
  const configs: Record<string, ProcessConfig> = {}
  for (const name of mdSources) configs[name] = nonStrategyConfig()
  configs.custom_alpha = configFor('custom_alpha', {
    kind: 'python',
    python: '/usr/bin/python3',
    logs_dir: '/data/custom_alpha/logs',
    restart: { ...BASE_RESTART },
  })
  configs.stg_beta = configFor('stg_beta', {
    enabled: true,
    logs_dir: '/data/logs',
    config_path: '/data/cfg.json',
    readme_path: '/data/README.md',
    restart: { ...BASE_RESTART },
  })
  configs.stg_disabled = configFor('stg_disabled', {
    enabled: false,
    restart: { ...BASE_RESTART },
  })
  return configs
}

/** 用 applyProcessConfig / applyProcessStatus 种子 process 镜像（可附带运行态） */
function seedProcessMirror(statuses: Record<string, 'Running' | 'Stopped'> = {}): void {
  const process = useProcessStore()
  process.applyProcessConfig(buildProcessConfigs())
  for (const [name, state] of Object.entries(statuses)) {
    process.applyProcessStatus({ name, state, pid: state === 'Running' ? 100 : 0 })
  }
}

function setUser(admin: boolean): void {
  const auth = useAuthStore()
  auth.user = {
    id: 1,
    username: admin ? 'admin' : 'bob',
    display_name: admin ? 'Admin' : 'Bob',
    email: 'user@example.com',
    role: admin ? 'admin' : 'user',
    status: 'online',
    created_at: '2026-08-01',
  }
}

async function mountView(admin = true): Promise<VueWrapper> {
  setUser(admin)
  const w = mount(StrategyView, { global: { stubs: { Modal: ModalStub, PathPicker: PathPickerStub } } })
  await flushPromises()
  return w
}

function row(w: VueWrapper, name: string) {
  const el = w.find(`[data-strategy-name="${name}"]`)
  expect(el.exists(), `缺少策略行 ${name}`).toBe(true)
  return el
}

/** 按 label 文本找到配对控件（验证 label for ↔ 控件 id 配对） */
function control(w: VueWrapper, labelText: string) {
  const label = w.findAll('label').find(l => l.text().trim() === labelText)
  expect(label, `缺少 label：${labelText}`).toBeTruthy()
  const id = label!.attributes('for')
  expect(id, `label ${labelText} 缺 for`).toBeTruthy()
  const el = w.find(`[id="${id}"]`)
  expect(el.exists(), `缺少 ${labelText} 对应控件`).toBe(true)
  return el
}

describe('StrategyView · 列表、状态与权限（#1006，契约 rest §2.14 / §4）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
  })

  it('展示全部已注册策略（含 enabled=false）与 Python 标注；刷新按钮重新拉取', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    const w = await mountView(true)
    expect(strategiesApi.list).toHaveBeenCalledTimes(1)
    expect(w.findAll('[data-test="strategy-row"]')).toHaveLength(3)
    expect(w.findAll('[data-test="strategy-name"]').map(e => e.text()))
      .toEqual(['custom_alpha', 'stg_beta', 'stg_disabled'])
    // Python 策略标注「Python SDK 未就绪」
    expect(row(w, 'custom_alpha').find('[data-test="strategy-kind"]').text()).toBe('Python 脚本')
    expect(row(w, 'custom_alpha').find('[data-test="strategy-python-not-ready"]').text())
      .toBe('Python SDK 未就绪')
    expect(row(w, 'stg_beta').find('[data-test="strategy-python-not-ready"]').exists()).toBe(false)
    expect(row(w, 'stg_beta').find('[data-test="strategy-kind"]').text()).toBe('二进制可执行文件')
    // enabled=false 的策略也在列表中
    expect(row(w, 'stg_disabled').find('[data-test="strategy-state"]').text()).toBe('已停止')
    // 管理员可见操作入口
    expect(w.find('[data-test="strategy-add-btn"]').exists()).toBe(true)
    expect(w.findAll('[data-test="strategy-edit-btn"]')).toHaveLength(3)

    await w.find('[data-test="strategy-refresh-btn"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.list).toHaveBeenCalledTimes(2)
    w.unmount()
  })

  it('状态文本标签覆盖契约 rest §4 映射的 7 个分支（不仅靠颜色）', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([
      makeItem('a_running', { enabled: true, state: 'Running', pid: 11 }),
      makeItem('b_starting', { enabled: true, state: 'Starting', pid: 12 }),
      makeItem('c_stopping', { enabled: true, state: 'Stopping', pid: 13 }),
      makeItem('d_restart', { enabled: true, state: 'Crashed', restart_pending: true, pid: 0 }),
      makeItem('e_crashed', { enabled: true, state: 'Crashed', restart_pending: false, pid: 0 }),
      makeItem('f_exited', { enabled: true, state: 'Stopped', pid: 0 }),
      makeItem('g_stopped', { enabled: false, state: 'Stopped', pid: 0 }),
    ])
    const w = await mountView(false)
    const expected: Array<[string, string, string]> = [
      ['a_running', '运行中', 'running'],
      ['b_starting', '启动中（等待行情源）', 'starting'],
      ['c_stopping', '停止中', 'stopping'],
      ['d_restart', '等待重启（重启中）', 'restarting'],
      ['e_crashed', '已崩溃', 'crashed'],
      ['f_exited', '已退出', 'exited'],
      ['g_stopped', '已停止', 'stopped'],
    ]
    for (const [name, text, key] of expected) {
      const stateEl = row(w, name).find('[data-test="strategy-state"]')
      expect(stateEl.text(), `${name} 状态文本`).toBe(text)
      expect(stateEl.attributes('data-state-key'), `${name} 状态键`).toBe(key)
    }
    expect(row(w, 'a_running').find('[data-test="strategy-pid"]').text()).toBe('11')
    expect(row(w, 'g_stopped').find('[data-test="strategy-pid"]').text()).toBe('—')
    w.unmount()
  })

  it('process_status / process_config 实时镜像自动更新列表（无需重新请求 REST）', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    const w = await mountView(true)
    const process = useProcessStore()

    process.applyProcessStatus({
      name: 'stg_beta', state: 'Crashed', pid: 0, restart_pending: true, message: 'exit_code=1',
    })
    await nextTick()
    expect(row(w, 'stg_beta').find('[data-test="strategy-state"]').text()).toBe('等待重启（重启中）')
    expect(row(w, 'stg_beta').find('[data-test="strategy-message"]').text()).toBe('exit_code=1')
    expect(strategiesApi.list).toHaveBeenCalledTimes(1)

    process.applyProcessConfig({
      custom_alpha: configFor('custom_alpha', { kind: 'python' }),
      stg_beta: configFor('stg_beta', { enabled: true }),
      stg_disabled: configFor('stg_disabled', { enabled: true }),
    })
    await nextTick()
    // Stopped && enabled=true → 已退出
    expect(row(w, 'stg_disabled').find('[data-test="strategy-state"]').text()).toBe('已退出')
    w.unmount()
  })

  it('Python 策略启动失败原因（python interpreter not found）在状态说明可见', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([
      makeItem('stg_py', {
        kind: 'python',
        python: '/usr/bin/python3',
        enabled: true,
        state: 'Crashed',
        pid: 0,
        message: 'python interpreter not found | strategy=stg_py',
      }),
    ])
    const w = await mountView(true)
    expect(row(w, 'stg_py').find('[data-test="strategy-message"]').text())
      .toBe('python interpreter not found | strategy=stg_py')
    w.unmount()
  })

  it('非管理员只读：不渲染添加/编辑按钮，显示只读说明，列表仍可见', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    const w = await mountView(false)
    expect(w.findAll('[data-test="strategy-row"]')).toHaveLength(3)
    expect(w.find('[data-test="strategy-add-btn"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-edit-btn"]').exists()).toBe(false)
    // 没有任何添加/编辑入口按钮，且表格不含操作列
    expect(w.findAll('button').some(b => b.text().includes('添加策略') || b.text().includes('编辑元数据'))).toBe(false)
    expect(w.findAll('th').map(t => t.text())).toEqual(['策略ID', '类型', '状态', 'PID', '状态说明'])
    expect(w.find('[data-test="strategy-readonly-note"]').text()).toBe('仅管理员可添加或编辑策略')
    w.unmount()
  })

  it('加载中 / 空列表 / 加载失败态清晰；失败可重试', async () => {
    let resolveList: (items: StrategyItem[]) => void = () => {}
    vi.mocked(strategiesApi.list).mockReturnValueOnce(
      new Promise<StrategyItem[]>((resolve) => { resolveList = resolve }),
    )
    setUser(true)
    const w = mount(StrategyView, { global: { stubs: { Modal: ModalStub, PathPicker: PathPickerStub } } })
    await nextTick()
    expect(w.find('[data-test="strategy-loading"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-loading"]').attributes('role')).toBe('status')
    resolveList([])
    await flushPromises()
    expect(w.find('[data-test="strategy-loading"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-empty"]').text()).toBe('暂无已注册策略')
    w.unmount()

    vi.mocked(strategiesApi.list).mockRejectedValueOnce(new ApiError(500, { error: 'boom' }))
    const w2 = await mountView(true)
    const alert = w2.find('[data-test="strategy-load-error"]')
    expect(alert.exists()).toBe(true)
    expect(alert.attributes('role')).toBe('alert')
    expect(alert.text()).toContain('加载策略列表失败，请重试')

    vi.mocked(strategiesApi.list).mockResolvedValue([makeItem('stg_recovered')])
    await w2.find('[data-test="strategy-retry-btn"]').trigger('click')
    await flushPromises()
    expect(w2.find('[data-test="strategy-load-error"]').exists()).toBe(false)
    expect(w2.find('[data-strategy-name="stg_recovered"]').exists()).toBe(true)
    w2.unmount()
  })

  it('WS 镜像已带策略、列表 REST 失败：镜像策略照常渲染且不显示列表错误（#1234）', async () => {
    const process = useProcessStore()
    process.applyProcessConfig({
      stg_mirror: configFor('stg_mirror', { enabled: true }),
    })
    vi.mocked(strategiesApi.list).mockRejectedValue(new ApiError(500, { error: 'boom' }))
    const w = await mountView(true)

    expect(row(w, 'stg_mirror').exists()).toBe(true)
    expect(w.find('[data-test="strategy-load-error"]').exists()).toBe(false)
    w.unmount()
  })
})

describe('StrategyView · 管理员添加策略（注册等待 / 成功 / 失败）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    seedProcessMirror()
  })

  async function fillAddForm(w: VueWrapper): Promise<void> {
    await control(w, '入口路径 *').setValue('/data/stg_new')
    await control(w, '行情源 *').setValue('dzmd_ctp')
    await control(w, '工作目录').setValue('/data')
    await control(w, '启动参数').setValue('["--fast"]')
    await control(w, '环境变量').setValue('{"KEY":"v"}')
    await control(w, '崩溃后自动重启').setValue(true)
    await control(w, '配置文件路径').setValue('/data/stg_new/config.json')
  }

  it('提交 202 仅等待并保持弹窗打开；匹配 WS ok=true 后立即关闭弹窗、重置表单与注册态并刷新列表，无成功文案与成功 toast', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 77 })
    const toast = useToastStore()
    const w = await mountView(true)
    await w.find('[data-test="strategy-add-btn"]').trigger('click')
    expect(w.find('.modal-stub').exists()).toBe(true)
    await fillAddForm(w)

    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()

    expect(strategiesApi.create).toHaveBeenCalledWith({
      exe: '/data/stg_new',
      md_source: 'dzmd_ctp',
      work_dir: '/data',
      args: ['--fast'],
      env: { KEY: 'v' },
      restart: { enabled: true, max_attempts: 3, backoff_sec: 5 },
      config_path: '/data/stg_new/config.json',
    })
    const waiting = w.find('[data-test="register-waiting"]')
    expect(waiting.exists()).toBe(true)
    expect(waiting.attributes('role')).toBe('status')
    expect(waiting.text()).toBe('已提交注册请求，等待主进程结果…')
    expect(w.find('.modal-stub').exists()).toBe(true)
    expect(w.find('[data-test="add-submit"]').attributes('disabled')).toBeDefined()
    expect(w.find('[data-test="add-cancel"]').attributes('disabled')).toBeDefined()
    // 202 不是注册成功：不得刷新列表 / 不得显示成功
    expect(strategiesApi.list).toHaveBeenCalledTimes(1)
    expect(w.text()).not.toContain('策略注册成功')
    expect(toast.items).toHaveLength(0)

    // 不匹配/未知 request_id 忽略：等待态与弹窗保留
    useStrategiesStore().applyRegisterResult({ request_id: 888, ok: true })
    await flushPromises()
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(true)
    expect(w.find('.modal-stub').exists()).toBe(true)
    expect(strategiesApi.list).toHaveBeenCalledTimes(1)

    // 匹配的 WS 成功结果 → 立即关闭弹窗 + 重置表单与注册态 + 刷新列表
    const store = useStrategiesStore()
    vi.mocked(strategiesApi.list).mockResolvedValue([...baseList(), makeItem('stg_new')])
    store.applyRegisterResult({ request_id: 77, ok: true })
    // 注册态立即重置（同步，不依赖下一次渲染）
    expect(store.registerPhase).toBe('idle')
    expect(store.registerError).toBeNull()
    expect(store.activeRequestId).toBeNull()
    expect(store.pendingRegisters).toEqual({})
    await flushPromises()
    expect(w.find('.modal-stub').exists()).toBe(false)
    expect(w.text()).not.toContain('策略注册成功')
    expect(toast.items).toHaveLength(0)
    expect(strategiesApi.list).toHaveBeenCalledTimes(2)
    // 契约 rest §2.14：成功后同时以 process_config 全量推送完成界面刷新
    useProcessStore().applyProcessConfig({
      ...buildProcessConfigs(),
      stg_new: configFor('stg_new'),
    })
    await nextTick()
    expect(w.find('[data-strategy-name="stg_new"]').exists()).toBe(true)

    // 再次打开为空表单（不残留上次输入、错误与注册态）
    await w.find('[data-test="strategy-add-btn"]').trigger('click')
    await nextTick()
    expect(w.find('.modal-stub').exists()).toBe(true)
    expect((control(w, '入口路径 *').element as HTMLInputElement).value).toBe('')
    expect((control(w, '行情源 *').element as HTMLSelectElement).value).toBe('')
    expect((control(w, '工作目录').element as HTMLInputElement).value).toBe('')
    expect((control(w, '启动参数').element as HTMLTextAreaElement).value).toBe('')
    expect((control(w, '环境变量').element as HTMLTextAreaElement).value).toBe('')
    expect((control(w, '崩溃后自动重启').element as HTMLInputElement).checked).toBe(false)
    expect((control(w, '最大重启次数').element as HTMLInputElement).value).toBe('3')
    expect((control(w, '退避基数（秒）').element as HTMLInputElement).value).toBe('5')
    expect((control(w, '配置文件路径').element as HTMLInputElement).value).toBe('')
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(false)
    expect(w.find('[data-test="register-failed"]').exists()).toBe(false)
    w.unmount()
  })

  it('提交中与等待态弹窗保持打开且禁止关闭；失败后可关闭并重试', async () => {
    let resolveCreate!: (v: { request_id: number }) => void
    vi.mocked(strategiesApi.create)
      .mockReturnValueOnce(new Promise((resolve) => { resolveCreate = resolve }))
      .mockResolvedValueOnce({ request_id: 82 })
    const w = await mountView(true)
    await w.find('[data-test="strategy-add-btn"]').trigger('click')
    await control(w, '入口路径 *').setValue('/data/stg_new')
    await control(w, '行情源 *').setValue('dzmd_ctp')

    await w.find('[data-test="add-submit"]').trigger('click')
    // 提交中：取消/提交禁用，关闭事件被守卫拦下
    expect(w.find('[data-test="add-cancel"]').attributes('disabled')).toBeDefined()
    expect(w.find('[data-test="add-submit"]').attributes('disabled')).toBeDefined()
    await w.findComponent(ModalStub).vm.$emit('close')
    await nextTick()
    expect(w.find('.modal-stub').exists()).toBe(true)

    resolveCreate({ request_id: 81 })
    await flushPromises()
    // 等待态：仍禁止关闭
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(true)
    expect(w.find('[data-test="add-cancel"]').attributes('disabled')).toBeDefined()
    await w.findComponent(ModalStub).vm.$emit('close')
    await nextTick()
    expect(w.find('.modal-stub').exists()).toBe(true)

    // 失败后关闭恢复可用，弹窗保留并允许重试
    useStrategiesStore().applyRegisterResult({ request_id: 81, ok: false, code: 'strategy_exists', error: '' })
    await flushPromises()
    expect(w.find('[data-test="register-failed"]').exists()).toBe(true)
    expect(w.find('[data-test="add-cancel"]').attributes('disabled')).toBeUndefined()
    expect(w.find('.modal-stub').exists()).toBe(true)

    // 失败后可关闭弹窗；重新打开再提交 = 重试（新 request_id 进入等待态）
    await w.findComponent(ModalStub).vm.$emit('close')
    await nextTick()
    expect(w.find('.modal-stub').exists()).toBe(false)
    await w.find('[data-test="strategy-add-btn"]').trigger('click')
    await nextTick()
    await control(w, '入口路径 *').setValue('/data/stg_new')
    await control(w, '行情源 *').setValue('dzmd_ctp')
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.create).toHaveBeenCalledTimes(2)
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(true)
    expect(useStrategiesStore().activeRequestId).toBe(82)
    w.unmount()
  })

  it('等待结果超时：保留弹窗显示超时错误并允许重试；超时后迟到的结果不关闭当前弹窗', async () => {
    vi.useFakeTimers()
    try {
      vi.mocked(strategiesApi.create)
        .mockResolvedValueOnce({ request_id: 83 })
        .mockResolvedValueOnce({ request_id: 84 })
      const w = await mountView(true)
      await w.find('[data-test="strategy-add-btn"]').trigger('click')
      await control(w, '入口路径 *').setValue('/data/stg_new')
      await control(w, '行情源 *').setValue('dzmd_ctp')
      await w.find('[data-test="add-submit"]').trigger('click')
      await flushPromises()
      expect(w.find('[data-test="register-waiting"]').exists()).toBe(true)

      await vi.advanceTimersByTimeAsync(STRATEGY_REGISTER_TIMEOUT_MS)
      await nextTick()
      const failed = w.find('[data-test="register-failed"]')
      expect(failed.exists()).toBe(true)
      expect(failed.attributes('role')).toBe('alert')
      expect(failed.text()).toContain('超时')
      expect(w.find('.modal-stub').exists()).toBe(true)
      expect(w.find('[data-test="add-submit"]').attributes('disabled')).toBeUndefined()
      expect(w.find('[data-test="add-submit"]').text()).toBe('重试')
      expect(strategiesApi.list).toHaveBeenCalledTimes(1)

      // 超时后迟到结果：不关闭、不重置当前弹窗
      useStrategiesStore().applyRegisterResult({ request_id: 83, ok: true })
      await flushPromises()
      expect(w.find('.modal-stub').exists()).toBe(true)
      expect(w.find('[data-test="register-failed"]').exists()).toBe(true)
      expect(w.find('[data-test="register-waiting"]').exists()).toBe(false)
      expect(strategiesApi.list).toHaveBeenCalledTimes(1)

      // 重试 → 新 request_id → 等待态
      await w.find('[data-test="add-submit"]').trigger('click')
      await flushPromises()
      expect(w.find('[data-test="register-waiting"]').exists()).toBe(true)
      // 旧 request_id 的迟到结果仍不关闭当前等待中的弹窗
      useStrategiesStore().applyRegisterResult({ request_id: 83, ok: true })
      await flushPromises()
      expect(w.find('.modal-stub').exists()).toBe(true)
      expect(w.find('[data-test="register-waiting"]').exists()).toBe(true)
      expect(useStrategiesStore().activeRequestId).toBe(84)

      useStrategiesStore().applyRegisterResult({ request_id: 84, ok: true })
      await flushPromises()
      expect(w.find('.modal-stub').exists()).toBe(false)
      expect(useStrategiesStore().registerPhase).toBe('idle')
      w.unmount()
    } finally {
      vi.useRealTimers()
    }
  })

  it('不匹配/迟到的 request_id 结果不关闭、不重置当前弹窗', async () => {
    vi.mocked(strategiesApi.create)
      .mockResolvedValueOnce({ request_id: 85 })
      .mockResolvedValueOnce({ request_id: 86 })
    const w = await mountView(true)
    await w.find('[data-test="strategy-add-btn"]').trigger('click')
    await control(w, '入口路径 *').setValue('/data/stg_new')
    await control(w, '行情源 *').setValue('dzmd_ctp')
    await control(w, '工作目录').setValue('/data')
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(true)

    // 第一次失败 → 重试（新 request_id 86 等待中）
    useStrategiesStore().applyRegisterResult({ request_id: 85, ok: false, code: 'strategy_exists', error: '' })
    await flushPromises()
    expect(w.find('[data-test="register-failed"]').exists()).toBe(true)
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(true)
    expect(useStrategiesStore().activeRequestId).toBe(86)

    // 迟到的旧 id 成功结果 + 未知 id 结果：不关闭、不重置当前等待中的弹窗
    useStrategiesStore().applyRegisterResult({ request_id: 85, ok: true })
    useStrategiesStore().applyRegisterResult({ request_id: 999, ok: true })
    await flushPromises()
    expect(w.find('.modal-stub').exists()).toBe(true)
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(true)
    expect(w.text()).not.toContain('策略注册成功')
    expect(useStrategiesStore().registerPhase).toBe('waiting')
    expect(useStrategiesStore().activeRequestId).toBe(86)
    expect(strategiesApi.list).toHaveBeenCalledTimes(1)
    // 表单保持已填内容（未被重置）
    expect((control(w, '入口路径 *').element as HTMLInputElement).value).toBe('/data/stg_new')
    expect((control(w, '工作目录').element as HTMLInputElement).value).toBe('/data')

    // 匹配 86 成功 → 关闭并重置
    useStrategiesStore().applyRegisterResult({ request_id: 86, ok: true })
    await flushPromises()
    expect(w.find('.modal-stub').exists()).toBe(false)
    expect(useStrategiesStore().registerPhase).toBe('idle')
    w.unmount()
  })

  it('WS ok=false 显示失败原因（优先 error，缺省按 code 映射）并允许重试', async () => {
    vi.mocked(strategiesApi.create)
      .mockResolvedValueOnce({ request_id: 78 })
      .mockResolvedValueOnce({ request_id: 79 })
    const w = await mountView(true)
    await w.find('[data-test="strategy-add-btn"]').trigger('click')
    await fillAddForm(w)
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()

    useStrategiesStore().applyRegisterResult({
      request_id: 78, ok: false, code: 'strategy_exists', error: '',
    })
    await flushPromises()
    const failed = w.find('[data-test="register-failed"]')
    expect(failed.exists()).toBe(true)
    expect(failed.attributes('role')).toBe('alert')
    expect(failed.text()).toContain('已存在同名策略')
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(false)
    expect(strategiesApi.list).toHaveBeenCalledTimes(1)
    expect(w.find('[data-test="add-submit"]').attributes('disabled')).toBeUndefined()
    expect(w.find('[data-test="add-submit"]').text()).toBe('重试')

    // 重试：再次提交 → 新 request_id → 等待态；后端 error 文本优先
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.create).toHaveBeenCalledTimes(2)
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(true)
    useStrategiesStore().applyRegisterResult({
      request_id: 79, ok: false, code: 'strategy_exists', error: 'strategy already exists: stg_new',
    })
    await flushPromises()
    expect(w.find('[data-test="register-failed"]').text()).toContain('strategy already exists: stg_new')
    w.unmount()
  })

  it('客户端校验失败（args/env JSON 与重启策略数字控件）给 role="alert" 可见错误且不发注册请求', async () => {
    const w = await mountView(true)
    await w.find('[data-test="strategy-add-btn"]').trigger('click')
    await control(w, '入口路径 *').setValue('/data/bad')
    await control(w, '行情源 *').setValue('dzmd_ctp')

    await control(w, '启动参数').setValue('["--fast"')
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    let err = w.find('[data-test="strategy-form-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toContain('args')
    expect(strategiesApi.create).not.toHaveBeenCalled()

    await control(w, '启动参数').setValue('')
    await control(w, '环境变量').setValue('["not","object"]')
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    err = w.find('[data-test="strategy-form-error"]')
    expect(err.text()).toContain('env 必须是 JSON 对象')
    expect(strategiesApi.create).not.toHaveBeenCalled()

    // 注册（全量角色）env 值只允许字符串：null 是 PATCH 增量删除语义，不得经添加表单提交
    await control(w, '环境变量').setValue('{"KEY":null}')
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    err = w.find('[data-test="strategy-form-error"]')
    expect(err.text()).toContain('env 的值必须是字符串')
    expect(strategiesApi.create).not.toHaveBeenCalled()

    await control(w, '环境变量').setValue('')
    await control(w, '崩溃后自动重启').setValue(true)
    await control(w, '最大重启次数').setValue('0')
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    expect(w.find('[data-test="strategy-form-error"]').text()).toContain('最大重启次数')
    expect(strategiesApi.create).not.toHaveBeenCalled()
    w.unmount()
  })

  it('提交 API 4xx 显示可读文案（非仅机器码）；503 显示「请求未到达主进程，请重试」', async () => {
    vi.mocked(strategiesApi.create)
      .mockRejectedValueOnce(new ApiError(409, { error: 'strategy exists', code: 'strategy_exists' }))
      .mockRejectedValueOnce(new ApiError(503, { error: 'shm writer not available' }))
    const w = await mountView(true)
    await w.find('[data-test="strategy-add-btn"]').trigger('click')
    await control(w, '入口路径 *').setValue('/data/dup')
    await control(w, '行情源 *').setValue('dzmd_ctp')

    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    let err = w.find('[data-test="strategy-form-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toBe('已存在同名策略')
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(false)

    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    err = w.find('[data-test="strategy-form-error"]')
    expect(err.text()).toBe('请求未到达主进程，请重试')
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(false)
    w.unmount()
  })

  it('Python 解释器非空时照常放入请求体，不再由前端下发 kind（类型由后端按入口文件名派生）', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 91 })
    const w = await mountView(true)
    await w.find('[data-test="strategy-add-btn"]').trigger('click')
    await control(w, '入口路径 *').setValue('/data/stg_py.py')
    await control(w, '行情源 *').setValue('dzmd_ctp')
    await control(w, 'Python 解释器').setValue('/usr/bin/python3')
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.create).toHaveBeenCalledWith({
      exe: '/data/stg_py.py',
      md_source: 'dzmd_ctp',
      python: '/usr/bin/python3',
      restart: { enabled: false, max_attempts: 3, backoff_sec: 5 },
    })
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(true)
    w.unmount()
  })
})

describe('StrategyView · 策略身份由入口文件名派生（#1072，契约 rest §2.14 / §4）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    seedProcessMirror()
  })

  async function openAdd(w: VueWrapper): Promise<void> {
    await w.find('[data-test="strategy-add-btn"]').trigger('click')
  }

  it('① 添加表单无策略 ID / 类型输入，显示「由入口文件名自动解析」说明', async () => {
    const w = await mountView(true)
    await openAdd(w)

    const modal = w.find('.modal-stub')
    expect(modal.exists()).toBe(true)
    const labels = modal.findAll('label').map(l => l.text().trim())
    expect(labels).not.toContain('策略ID *')
    expect(labels).not.toContain('类型')
    expect(labels).toContain('入口路径 *')
    expect(labels).toContain('行情源 *')
    // 类型选择与策略 ID 输入框已移除；也不显示派生 ID 预览
    const mdSource = control(w, '行情源 *')
    expect(mdSource.element.tagName).toBe('SELECT')
    expect(mdSource.classes()).toContain('ds-select')
    expect(modal.findAll('select')).toHaveLength(1)
    expect(modal.find('input[placeholder="例如：stg_demo"]').exists()).toBe(false)
    expect(modal.text()).not.toContain('策略ID *')

    const note = modal.find('[data-test="add-derived-note"]')
    expect(note.exists()).toBe(true)
    expect(note.text()).toBe('策略 ID 与类型由入口文件名自动解析')
    w.unmount()
  })

  it('② 添加提交体不含 name / kind（由后端按入口文件名派生策略 ID 与类型）', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 201 })
    const w = await mountView(true)
    await openAdd(w)
    await control(w, '入口路径 *').setValue('/data/stg_new')
    await control(w, '行情源 *').setValue('dzmd_ctp')
    await control(w, '工作目录').setValue('/data')

    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()

    const body = vi.mocked(strategiesApi.create).mock.calls[0][0]
    expect(body).toEqual({
      exe: '/data/stg_new',
      md_source: 'dzmd_ctp',
      work_dir: '/data',
      restart: { enabled: false, max_attempts: 3, backoff_sec: 5 },
    })
    expect(body).not.toHaveProperty('name')
    expect(body).not.toHaveProperty('kind')
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(true)
    w.unmount()
  })

  it('③ 编辑弹窗只读展示后端派生的策略 ID / 入口路径 / 类型（disabled），PATCH 不含不可改字段', async () => {
    vi.mocked(strategiesApi.patch).mockResolvedValue({ ok: true })
    const w = await mountView(true)
    await row(w, 'custom_alpha').find('[data-test="strategy-edit-btn"]').trigger('click')
    await nextTick()

    const nameInput = control(w, '策略ID')
    const exeInput = control(w, '入口路径')
    const kindInput = control(w, '类型')
    expect(nameInput.attributes('disabled')).toBeDefined()
    expect(exeInput.attributes('disabled')).toBeDefined()
    expect(kindInput.attributes('disabled')).toBeDefined()
    expect((nameInput.element as HTMLInputElement).value).toBe('custom_alpha')
    expect((exeInput.element as HTMLInputElement).value).toBe('/data/custom_alpha')
    expect((kindInput.element as HTMLInputElement).value).toBe('Python 脚本')
    const note = w.find('[data-test="edit-derived-note"]').text()
    expect(note).toContain('策略 ID 与类型由后端根据入口文件名派生')
    expect(note).toContain('入口路径只读且不可修改')

    await control(w, '工作目录').setValue('/data/other')
    await w.find('[data-test="edit-submit"]').trigger('click')
    await flushPromises()

    expect(strategiesApi.patch).toHaveBeenCalledWith('custom_alpha', { work_dir: '/data/other' })
    const payload = vi.mocked(strategiesApi.patch).mock.calls[0][1]
    for (const key of ['name', 'exe', 'kind', 'enabled', 'category', 'display_name']) {
      expect(payload).not.toHaveProperty(key)
    }
    w.unmount()
  })

  it('④ 后端 invalid_strategy_id 展示中文「策略 ID 非法」且不显示等待/成功', async () => {
    vi.mocked(strategiesApi.create).mockRejectedValueOnce(
      new ApiError(400, { error: 'invalid strategy id', code: 'invalid_strategy_id' }),
    )
    const w = await mountView(true)
    await openAdd(w)

    // Windows 设备名由后端判定：前端照常提交（不做第二份校验）
    await control(w, '入口路径 *').setValue('/data/con')
    await control(w, '行情源 *').setValue('dzmd_ctp')
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()

    expect(strategiesApi.create).toHaveBeenCalledWith({
      exe: '/data/con',
      md_source: 'dzmd_ctp',
      restart: { enabled: false, max_attempts: 3, backoff_sec: 5 },
    })
    const err = w.find('[data-test="strategy-form-error"]')
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toBe('策略 ID 非法')
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(false)
    expect(w.text()).not.toContain('策略注册成功')
    expect(w.find('[data-test="add-submit"]').attributes('disabled')).toBeUndefined()
    w.unmount()
  })

  it('⑤ 列表仍显示策略 ID / 类型列与「Python SDK 未就绪」标记', async () => {
    const w = await mountView(true)
    expect(w.findAll('[data-test="strategy-table"] th').map(t => t.text()))
      .toEqual(['策略ID', '类型', '状态', 'PID', '状态说明', '操作'])
    expect(row(w, 'custom_alpha').find('[data-test="strategy-name"]').text()).toBe('custom_alpha')
    expect(row(w, 'custom_alpha').find('[data-test="strategy-kind"]').text()).toBe('Python 脚本')
    expect(row(w, 'custom_alpha').find('[data-test="strategy-python-not-ready"]').text())
      .toBe('Python SDK 未就绪')
    expect(row(w, 'stg_beta').find('[data-test="strategy-kind"]').text()).toBe('二进制可执行文件')
    expect(row(w, 'stg_beta').find('[data-test="strategy-python-not-ready"]').exists()).toBe(false)
    w.unmount()
  })
})

describe('StrategyView · 管理员编辑元数据（PATCH + process_config 生效信号）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    seedProcessMirror()
  })

  it('不可改字段只读禁用；只提交变化字段（空串表达清除）；200 显示等待生效，process_config 后才显示已生效', async () => {
    vi.mocked(strategiesApi.patch).mockResolvedValue({ ok: true })
    const w = await mountView(true)
    await row(w, 'stg_beta').find('[data-test="strategy-edit-btn"]').trigger('click')
    await nextTick()
    expect(w.find('.modal-stub').exists()).toBe(true)

    const nameInput = control(w, '策略ID')
    const exeInput = control(w, '入口路径')
    const kindInput = control(w, '类型')
    expect(nameInput.attributes('disabled')).toBeDefined()
    expect(exeInput.attributes('disabled')).toBeDefined()
    expect(kindInput.attributes('disabled')).toBeDefined()
    expect((nameInput.element as HTMLInputElement).value).toBe('stg_beta')
    expect((exeInput.element as HTMLInputElement).value).toBe('/data/stg_beta')
    expect((kindInput.element as HTMLInputElement).value).toBe('二进制可执行文件')

    await control(w, '行情源 *').setValue('dzmd_xtp')
    await control(w, '日志目录').setValue('')  // 空串表达清除
    await w.find('[data-test="edit-submit"]').trigger('click')
    await flushPromises()

    expect(strategiesApi.patch).toHaveBeenCalledWith('stg_beta', { md_source: 'dzmd_xtp', logs_dir: '' })
    const payload = vi.mocked(strategiesApi.patch).mock.calls[0][1]
    expect(payload).not.toHaveProperty('name')
    expect(payload).not.toHaveProperty('exe')
    expect(payload).not.toHaveProperty('kind')
    expect(payload).not.toHaveProperty('enabled')

    // PATCH 200 关闭表单并显示「已提交，等待配置生效」（不当作成功生效）
    expect(w.find('.modal-stub').exists()).toBe(false)
    const feedback = row(w, 'stg_beta').find('[data-test="strategy-edit-feedback"]')
    expect(feedback.attributes('role')).toBe('status')
    expect(feedback.text()).toBe('已提交，等待配置生效')

    // WS process_config 全量镜像出现期望值 → 配置已生效
    const process = useProcessStore()
    process.applyProcessConfig({
      custom_alpha: configFor('custom_alpha', { kind: 'python' }),
      stg_beta: configFor('stg_beta', { enabled: true, md_source: 'dzmd_xtp' }),
      stg_disabled: configFor('stg_disabled', { enabled: false }),
    })
    await nextTick()
    expect(row(w, 'stg_beta').find('[data-test="strategy-edit-feedback"]').text()).toBe('配置已生效')
    w.unmount()
  })

  it('编辑失败保留 Modal 并显示可读错误（403 admin_required / 503）', async () => {
    vi.mocked(strategiesApi.patch)
      .mockRejectedValueOnce(new ApiError(403, { error: 'admin required', code: 'admin_required' }))
      .mockRejectedValueOnce(new ApiError(503, { error: 'shm writer not available' }))
    const w = await mountView(true)
    await row(w, 'stg_beta').find('[data-test="strategy-edit-btn"]').trigger('click')
    await control(w, '行情源 *').setValue('dzmd_xtp')
    await w.find('[data-test="edit-submit"]').trigger('click')
    await flushPromises()

    expect(w.find('.modal-stub').exists()).toBe(true)
    const err = w.find('[data-test="strategy-edit-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toBe('仅管理员可执行该操作')
    expect(row(w, 'stg_beta').find('[data-test="strategy-edit-feedback"]').exists()).toBe(false)

    await w.find('[data-test="edit-submit"]').trigger('click')
    await flushPromises()
    expect(w.find('[data-test="strategy-edit-error"]').text()).toBe('请求未到达主进程，请重试')
    w.unmount()
  })

  it('未修改任何字段或 JSON 非法时给出可见错误且不发 PATCH', async () => {
    const w = await mountView(true)
    await row(w, 'stg_beta').find('[data-test="strategy-edit-btn"]').trigger('click')

    await w.find('[data-test="edit-submit"]').trigger('click')
    await flushPromises()
    let err = w.find('[data-test="strategy-edit-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toBe('未修改任何字段')
    expect(strategiesApi.patch).not.toHaveBeenCalled()

    await control(w, '启动参数').setValue('not-json')
    await w.find('[data-test="edit-submit"]').trigger('click')
    await flushPromises()
    err = w.find('[data-test="strategy-edit-error"]')
    expect(err.text()).toContain('args')
    expect(strategiesApi.patch).not.toHaveBeenCalled()
    w.unmount()
  })
})

describe('StrategyView · 启停与移除（#1007，契约 rest §2.14 / §4）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
  })

  it('管理员操作列提供启动/停止/移除并与编辑元数据并存；按状态门禁；非管理员不渲染任何写操作按钮', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([
      makeItem('s_running', { enabled: true, state: 'Running', pid: 11 }),
      makeItem('s_starting', { enabled: true, state: 'Starting', pid: 0 }),
      makeItem('s_stopping', { enabled: true, state: 'Stopping', pid: 12 }),
      makeItem('s_restarting', { enabled: true, state: 'Crashed', restart_pending: true, pid: 0 }),
      makeItem('s_crashed', { enabled: true, state: 'Crashed', restart_pending: false, pid: 0 }),
      makeItem('s_exited', { enabled: true, state: 'Stopped', pid: 0 }),
      makeItem('s_stopped', { enabled: false, state: 'Stopped', pid: 0 }),
    ])
    const w = await mountView(true)
    const disabled = (name: string, hook: string) =>
      row(w, name).find(`[data-test="${hook}"]`).attributes('disabled') !== undefined

    for (const name of [
      's_running', 's_starting', 's_stopping', 's_restarting', 's_crashed', 's_exited', 's_stopped',
    ]) {
      expect(row(w, name).find('[data-test="strategy-start-btn"]').exists()).toBe(true)
      expect(row(w, name).find('[data-test="strategy-stop-btn"]').exists()).toBe(true)
      expect(row(w, name).find('[data-test="strategy-remove-btn"]').exists()).toBe(true)
      expect(row(w, name).find('[data-test="strategy-edit-btn"]').exists()).toBe(true)
      expect(row(w, name).find('[data-test="strategy-content-btn"]').exists()).toBe(true)
    }

    // Running：已运行不重复启动；可停止 / 移除
    expect(disabled('s_running', 'strategy-start-btn')).toBe(true)
    expect(disabled('s_running', 'strategy-stop-btn')).toBe(false)
    expect(disabled('s_running', 'strategy-remove-btn')).toBe(false)
    // Starting：启动中避免并发启动；可停止（契约 process：等待行情源可被 Stop 取消）
    expect(disabled('s_starting', 'strategy-start-btn')).toBe(true)
    expect(disabled('s_starting', 'strategy-stop-btn')).toBe(false)
    // Stopping：停止中避免并发启停
    expect(disabled('s_stopping', 'strategy-start-btn')).toBe(true)
    expect(disabled('s_stopping', 'strategy-stop-btn')).toBe(true)
    // Crashed + restart_pending：等待重启中不并发启动；Stop 可取消挂起重启
    expect(disabled('s_restarting', 'strategy-start-btn')).toBe(true)
    expect(disabled('s_restarting', 'strategy-stop-btn')).toBe(false)
    // Crashed + !restart_pending：可启动恢复（不以删除重加代替恢复）；可停止
    expect(disabled('s_crashed', 'strategy-start-btn')).toBe(false)
    expect(disabled('s_crashed', 'strategy-stop-btn')).toBe(false)
    // Stopped + enabled=true（已退出）：可启动 / 可停止
    expect(disabled('s_exited', 'strategy-start-btn')).toBe(false)
    expect(disabled('s_exited', 'strategy-stop-btn')).toBe(false)
    // Stopped + enabled=false（已停止）：可启动；无需停止
    expect(disabled('s_stopped', 'strategy-start-btn')).toBe(false)
    expect(disabled('s_stopped', 'strategy-stop-btn')).toBe(true)
    w.unmount()

    // 非管理员：不渲染任何写操作按钮（添加 / 启停 / 移除 / 编辑元数据）
    const w2 = await mountView(false)
    expect(w2.findAll('[data-test="strategy-row"]')).toHaveLength(7)
    for (const hook of [
      'strategy-add-btn', 'strategy-start-btn', 'strategy-stop-btn',
      'strategy-remove-btn', 'strategy-edit-btn', 'strategy-content-btn',
    ]) {
      expect(w2.find(`[data-test="${hook}"]`).exists()).toBe(false)
    }
    const buttonTexts = w2.findAll('button').map(b => b.text().trim())
    for (const text of ['添加策略', '启动', '停止', '移除', '编辑元数据', '查看内容']) {
      expect(buttonTexts).not.toContain(text)
    }
    expect(w2.find('.modal-stub').exists()).toBe(false)
    w2.unmount()
  })

  it('启动：调用 API，提交中禁用防重入并展示 role="status" 反馈；200 不等于生效，镜像确认后才显示已生效', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([
      makeItem('stg_off', { enabled: false, state: 'Stopped', pid: 0 }),
    ])
    let resolveStart!: (value: { ok: true }) => void
    vi.mocked(strategiesApi.start).mockReturnValue(new Promise((r) => { resolveStart = r }))
    const w = await mountView(true)

    await row(w, 'stg_off').find('[data-test="strategy-start-btn"]').trigger('click')
    expect(strategiesApi.start).toHaveBeenCalledWith('stg_off')
    // 提交中：操作按钮全部禁用（防重入/并发），role="status" 显示提交中
    expect(row(w, 'stg_off').find('[data-test="strategy-start-btn"]').attributes('disabled')).toBeDefined()
    expect(row(w, 'stg_off').find('[data-test="strategy-stop-btn"]').attributes('disabled')).toBeDefined()
    expect(row(w, 'stg_off').find('[data-test="strategy-remove-btn"]').attributes('disabled')).toBeDefined()
    const submitting = row(w, 'stg_off').find('[data-test="strategy-action-feedback"]')
    expect(submitting.attributes('role')).toBe('status')
    expect(submitting.text()).toBe('正在提交启动请求…')

    resolveStart({ ok: true })
    await flushPromises()
    const submitted = row(w, 'stg_off').find('[data-test="strategy-action-feedback"]')
    expect(submitted.attributes('role')).toBe('status')
    expect(submitted.text()).toBe('已提交，等待启动生效')
    // HTTP 200 只表示已写通道：不得显示已生效
    expect(row(w, 'stg_off').text()).not.toContain('策略已启动')
    expect(row(w, 'stg_off').find('[data-test="strategy-start-btn"]').attributes('disabled')).toBeDefined()

    // process_config enabled=true + process_status Starting → 生效信号
    const process = useProcessStore()
    process.applyProcessConfig({ stg_off: configFor('stg_off', { enabled: true }) })
    await nextTick()
    expect(row(w, 'stg_off').find('[data-test="strategy-action-feedback"]').text()).toBe('已提交，等待启动生效')
    process.applyProcessStatus({ name: 'stg_off', state: 'Starting', pid: 0 })
    await nextTick()
    expect(row(w, 'stg_off').find('[data-test="strategy-action-feedback"]').text()).toBe('策略已启动')
    expect(row(w, 'stg_off').find('[data-test="strategy-state"]').text()).toBe('启动中（等待行情源）')
    expect(row(w, 'stg_off').find('[data-test="strategy-start-btn"]').attributes('disabled')).toBeDefined()
    w.unmount()
  })

  it('停止：调用 API 并等待 process_config enabled=false；期间并发动作被禁用，生效后显示已停止', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([
      makeItem('stg_on', { enabled: true, state: 'Running', pid: 42 }),
    ])
    vi.mocked(strategiesApi.stop).mockResolvedValue({ ok: true })
    const w = await mountView(true)
    const stopBtn = row(w, 'stg_on').find('[data-test="strategy-stop-btn"]')
    expect(stopBtn.attributes('disabled')).toBeUndefined()

    await stopBtn.trigger('click')
    await flushPromises()
    expect(strategiesApi.stop).toHaveBeenCalledWith('stg_on')
    expect(row(w, 'stg_on').find('[data-test="strategy-action-feedback"]').text()).toBe('已提交，等待停止生效')
    expect(row(w, 'stg_on').find('[data-test="strategy-start-btn"]').attributes('disabled')).toBeDefined()
    expect(row(w, 'stg_on').find('[data-test="strategy-stop-btn"]').attributes('disabled')).toBeDefined()

    const process = useProcessStore()
    process.applyProcessConfig({ stg_on: configFor('stg_on', { enabled: false }) })
    process.applyProcessStatus({ name: 'stg_on', state: 'Stopping', pid: 42 })
    await nextTick()
    expect(row(w, 'stg_on').find('[data-test="strategy-action-feedback"]').text()).toBe('策略已停止')
    expect(row(w, 'stg_on').find('[data-test="strategy-state"]').text()).toBe('停止中')
    w.unmount()
  })

  it('动作失败：role="alert" 展示可读错误（403 admin_required / 503），解除禁用且不显示已生效', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([
      makeItem('stg_off', { enabled: false, state: 'Stopped', pid: 0 }),
    ])
    vi.mocked(strategiesApi.start)
      .mockRejectedValueOnce(new ApiError(403, { error: 'admin required', code: 'admin_required' }))
      .mockRejectedValueOnce(new ApiError(503, { error: 'shm writer not available' }))
    const w = await mountView(true)

    await row(w, 'stg_off').find('[data-test="strategy-start-btn"]').trigger('click')
    await flushPromises()
    let err = row(w, 'stg_off').find('[data-test="strategy-action-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toBe('仅管理员可执行该操作')
    expect(err.text()).not.toContain('admin_required')
    expect(row(w, 'stg_off').text()).not.toContain('策略已启动')
    expect(row(w, 'stg_off').find('[data-test="strategy-start-btn"]').attributes('disabled')).toBeUndefined()

    await row(w, 'stg_off').find('[data-test="strategy-start-btn"]').trigger('click')
    await flushPromises()
    err = row(w, 'stg_off').find('[data-test="strategy-action-error"]')
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toBe('请求未到达主进程，请重试')
    w.unmount()
  })

  it('等待生效超时：清 pending 并展示 role="alert" 可见提示，动作可重试', async () => {
    vi.useFakeTimers()
    try {
      vi.mocked(strategiesApi.list).mockResolvedValue([
        makeItem('stg_off', { enabled: false, state: 'Stopped', pid: 0 }),
      ])
      vi.mocked(strategiesApi.start).mockResolvedValue({ ok: true })
      const w = await mountView(true)
      await row(w, 'stg_off').find('[data-test="strategy-start-btn"]').trigger('click')
      await flushPromises()
      expect(row(w, 'stg_off').find('[data-test="strategy-action-feedback"]').text()).toBe('已提交，等待启动生效')

      await vi.advanceTimersByTimeAsync(STRATEGY_ACTION_TIMEOUT_MS)
      await nextTick()

      const err = row(w, 'stg_off').find('[data-test="strategy-action-error"]')
      expect(err.exists()).toBe(true)
      expect(err.attributes('role')).toBe('alert')
      expect(err.text()).toBe(STRATEGY_START_TIMEOUT_TEXT)
      expect(err.text()).toContain('超时')
      expect(row(w, 'stg_off').find('[data-test="strategy-start-btn"]').attributes('disabled')).toBeUndefined()
      w.unmount()
    } finally {
      vi.useRealTimers()
    }
  })

  it('移除：先弹 Modal 二次确认并写明影响范围；取消不发请求；确认后调用 DELETE，条目从镜像消失为完成信号', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([
      makeItem('stg_rem', { enabled: true, state: 'Running', pid: 9 }),
    ])
    vi.mocked(strategiesApi.remove).mockResolvedValue({ ok: true })
    const w = await mountView(true)

    await row(w, 'stg_rem').find('[data-test="strategy-remove-btn"]').trigger('click')
    await nextTick()
    expect(w.find('.modal-stub').exists()).toBe(true)
    const confirmText = w.find('[data-test="strategy-remove-confirm-text"]').text()
    expect(confirmText).toContain('stg_rem')
    expect(confirmText).toContain('停止运行中的进程并只删除配置条目，不删除磁盘文件')
    expect(strategiesApi.remove).not.toHaveBeenCalled()

    // 取消：关闭确认框，不发 DELETE
    await w.find('[data-test="remove-cancel-btn"]').trigger('click')
    await nextTick()
    expect(w.find('.modal-stub').exists()).toBe(false)
    expect(strategiesApi.remove).not.toHaveBeenCalled()

    // 再次打开并确认
    await row(w, 'stg_rem').find('[data-test="strategy-remove-btn"]').trigger('click')
    await nextTick()
    await w.find('[data-test="remove-confirm-btn"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.remove).toHaveBeenCalledWith('stg_rem')
    expect(w.find('.modal-stub').exists()).toBe(false)
    expect(row(w, 'stg_rem').find('[data-test="strategy-action-feedback"]').text()).toBe('已提交，等待移除完成')

    // process_config 条目消失（状态权威信号）→ 行消失且 store 反馈生效
    useProcessStore().applyProcessConfig({})
    await nextTick()
    expect(w.find('[data-strategy-name="stg_rem"]').exists()).toBe(false)
    expect(useStrategiesStore().actionFeedback['stg_rem']).toEqual({
      phase: 'effective', action: 'remove', message: '策略已移除',
    })
    w.unmount()
  })
})

describe('StrategyView · 查看内容打开策略文件工作区（#1313，契约 rest §2.14 / §4）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    resetStrategyFileWorkspaceForTest()
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
  })
  afterEach(() => {
    resetStrategyFileWorkspaceForTest()
  })

  it('管理员行操作「查看内容」：设置工作区目标策略 ID；旧 520px Modal / 标签页不再存在', async () => {
    const w = await mountView(true)
    const btn = row(w, 'stg_beta').find('[data-test="strategy-content-btn"]')
    expect(btn.exists()).toBe(true)
    expect(btn.attributes('type')).toBe('button')
    expect(btn.text()).toBe('查看内容')
    const workspace = useStrategyFileWorkspace()
    expect(workspace.targetStrategyId.value).toBeNull()
    expect(workspace.isOpen.value).toBe(false)
    expect(strategiesApi.file).not.toHaveBeenCalled()

    await btn.trigger('click')
    await flushPromises()
    expect(workspace.targetStrategyId.value).toBe('stg_beta')
    expect(workspace.isOpen.value).toBe(true)
    // 旧 Modal 内容查看器退役：页面内不再渲染 viewer / tabpanel / dialog（工作区宿主在 App 顶层）
    expect(w.find('[data-test="strategy-content-viewer"]').exists()).toBe(false)
    expect(w.findAll('[role="tab"]')).toHaveLength(0)
    expect(w.findAll('[role="tabpanel"]')).toHaveLength(0)
    expect(w.find('[role="dialog"]').exists()).toBe(false)
    expect(strategiesApi.file).not.toHaveBeenCalled()
    expect(strategiesApi.logs).not.toHaveBeenCalled()
    expect(strategiesApi.logContent).not.toHaveBeenCalled()
    w.unmount()
  })

  it('打开另一策略覆盖当前工作区目标（单实例）', async () => {
    const w = await mountView(true)
    await row(w, 'stg_beta').find('[data-test="strategy-content-btn"]').trigger('click')
    await row(w, 'stg_disabled').find('[data-test="strategy-content-btn"]').trigger('click')
    await flushPromises()
    expect(useStrategyFileWorkspace().targetStrategyId.value).toBe('stg_disabled')
    expect(useStrategyFileWorkspace().isOpen.value).toBe(true)
    w.unmount()
  })

  it('非管理员不渲染「查看内容」入口，也不设置工作区目标', async () => {
    const w = await mountView(false)
    expect(w.find('[data-test="strategy-content-btn"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-content-viewer"]').exists()).toBe(false)
    expect(w.findAll('[role="tab"]')).toHaveLength(0)
    expect(w.findAll('button').map(b => b.text().trim())).not.toContain('查看内容')
    const workspace = useStrategyFileWorkspace()
    expect(workspace.targetStrategyId.value).toBeNull()
    expect(workspace.isOpen.value).toBe(false)
    expect(strategiesApi.file).not.toHaveBeenCalled()
    w.unmount()
  })
})

describe('StrategyView · 动作失败事件立即清 pending 并展示 role="alert"（#1007，webui-ws §5 第 1 条）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
  })

  it('StartFailed / StopFailed / RemoveFailed 立即清 pending 并展示可读失败反馈（不当作生效）', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([
      makeItem('stg_start', { enabled: false, state: 'Stopped', pid: 0 }),
      makeItem('stg_stop', { enabled: true, state: 'Running', pid: 11 }),
      makeItem('stg_rem', { enabled: true, state: 'Running', pid: 12 }),
    ])
    vi.mocked(strategiesApi.start).mockResolvedValue({ ok: true })
    vi.mocked(strategiesApi.stop).mockResolvedValue({ ok: true })
    vi.mocked(strategiesApi.remove).mockResolvedValue({ ok: true })
    const w = await mountView(true)
    const process = useProcessStore()
    const store = useStrategiesStore()

    // StartFailed：立即清 pending + 失败反馈，不显示已启动
    await row(w, 'stg_start').find('[data-test="strategy-start-btn"]').trigger('click')
    await flushPromises()
    expect(row(w, 'stg_start').find('[data-test="strategy-action-feedback"]').text())
      .toBe('已提交，等待启动生效')
    process.applyProcessStatus({
      name: 'stg_start', state: 'Crashed', pid: 0, event: 'StartFailed', message: 'spawn failed',
    })
    await nextTick()
    let err = row(w, 'stg_start').find('[data-test="strategy-action-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toBe(STRATEGY_START_FAILED_TEXT)
    expect(err.text()).not.toContain('spawn failed')
    expect(row(w, 'stg_start').text()).not.toContain('策略已启动')
    expect(store.pendingActions['stg_start']).toBeUndefined()
    expect(row(w, 'stg_start').find('[data-test="strategy-start-btn"]').attributes('disabled'))
      .toBeUndefined()

    // StopFailed：立即清 pending + 失败反馈，不显示已停止
    await row(w, 'stg_stop').find('[data-test="strategy-stop-btn"]').trigger('click')
    await flushPromises()
    expect(row(w, 'stg_stop').find('[data-test="strategy-action-feedback"]').text())
      .toBe('已提交，等待停止生效')
    process.applyProcessStatus({
      name: 'stg_stop', state: 'Running', pid: 11, event: 'StopFailed', message: 'stop failed',
    })
    await nextTick()
    err = row(w, 'stg_stop').find('[data-test="strategy-action-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toBe(STRATEGY_STOP_FAILED_TEXT)
    expect(row(w, 'stg_stop').text()).not.toContain('策略已停止')
    expect(store.pendingActions['stg_stop']).toBeUndefined()

    // RemoveFailed：立即清 pending + 失败反馈；条目仍在，不当移除成功
    await row(w, 'stg_rem').find('[data-test="strategy-remove-btn"]').trigger('click')
    await nextTick()
    await w.find('[data-test="remove-confirm-btn"]').trigger('click')
    await flushPromises()
    expect(row(w, 'stg_rem').find('[data-test="strategy-action-feedback"]').text())
      .toBe('已提交，等待移除完成')
    process.applyProcessStatus({
      name: 'stg_rem', state: 'Running', pid: 12, event: 'RemoveFailed', message: 'remove failed',
    })
    await nextTick()
    err = row(w, 'stg_rem').find('[data-test="strategy-action-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toBe(STRATEGY_REMOVE_FAILED_TEXT)
    expect(w.find('[data-strategy-name="stg_rem"]').exists()).toBe(true)
    expect(row(w, 'stg_rem').text()).not.toContain('策略已移除')
    expect(store.pendingActions['stg_rem']).toBeUndefined()
    expect(store.actionFeedback['stg_rem'].phase).toBe('failed')
    w.unmount()
  })
})

describe('StrategyView · 策略控制台入口（#1010，契约 rest §2.14：仅管理员）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    resetStrategyConsoleForTest()
  })

  afterEach(() => {
    resetStrategyConsoleForTest()
  })

  it('管理员每行看到「控制台」按钮，点击后 targetStrategyId 为对应策略 ID（不改既有列表请求）', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    const w = await mountView(true)

    const buttons = w.findAll('[data-test="strategy-console-btn"]')
    expect(buttons).toHaveLength(3)
    expect(buttons.map(b => b.text().trim())).toEqual(['控制台', '控制台', '控制台'])

    await row(w, 'stg_beta').find('[data-test="strategy-console-btn"]').trigger('click')
    expect(useStrategyConsole().targetStrategyId.value).toBe('stg_beta')
    expect(useStrategyConsole().isOpen.value).toBe(true)

    await row(w, 'stg_disabled').find('[data-test="strategy-console-btn"]').trigger('click')
    expect(useStrategyConsole().targetStrategyId.value).toBe('stg_disabled')
    expect(strategiesApi.list).toHaveBeenCalledTimes(1)
    w.unmount()
  })

  it('非管理员不渲染控制台按钮，不写控制台目标状态', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    const w = await mountView(false)

    expect(w.find('[data-test="strategy-console-btn"]').exists()).toBe(false)
    expect(w.findAll('button').map(b => b.text().trim())).not.toContain('控制台')
    expect(useStrategyConsole().targetStrategyId.value).toBeNull()
    w.unmount()
  })
})

describe('StrategyView · 保留设置入口（#1011，契约 rest §2.14：登录可见只读 / 仅 admin 可改）', () => {
  const CONFIG = {
    max_rows_per_strategy: 5000,
    max_age_days: 30,
    max_total_rows: 100000,
    cleanup_interval_sec: 3600,
  }

  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.consoleConfig).mockResolvedValue({ ...CONFIG })
  })

  it('普通用户可见「保留设置」入口，打开后只读展示四字段生效值、无编辑表单与保存按钮', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    const w = await mountView(false)

    const btn = w.find('[data-test="strategy-console-settings-btn"]')
    expect(btn.exists()).toBe(true)
    expect(btn.text()).toBe('保留设置')
    // 打开前不挂载设置内容
    expect(w.find('[data-test="console-config-settings"]').exists()).toBe(false)

    await btn.trigger('click')
    await flushPromises()

    expect(w.find('[data-test="console-config-settings"]').exists()).toBe(true)
    expect(w.find('[data-test="console-config-readonly-note"]').exists()).toBe(true)
    expect(w.find('[data-test="console-config-form"]').exists()).toBe(false)
    expect(w.find('[data-test="console-config-save-btn"]').exists()).toBe(false)
    expect(w.findAll('[data-test="console-config-effective-value"]').map(v => v.text()))
      .toEqual(['5000', '30', '100000', '3600'])
    expect(strategiesApi.consoleConfig).toHaveBeenCalledTimes(1)
    w.unmount()
  })

  it('管理员打开同一入口看到可编辑表单与保存按钮，四字段输入均存在', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    const w = await mountView(true)

    const btn = w.find('[data-test="strategy-console-settings-btn"]')
    expect(btn.exists()).toBe(true)
    await btn.trigger('click')
    await flushPromises()

    expect(w.find('[data-test="console-config-form"]').exists()).toBe(true)
    expect(w.find('[data-test="console-config-readonly-note"]').exists()).toBe(false)
    expect(w.find('[data-test="console-config-save-btn"]').exists()).toBe(true)
    for (const field of ['max_rows_per_strategy', 'max_age_days', 'max_total_rows', 'cleanup_interval_sec']) {
      expect(w.find(`[data-test="console-config-input-${field}"]`).exists()).toBe(true)
    }
    w.unmount()
  })
})

describe('StrategyView · 策略表单标准化（#1073，契约 rest §2.14 / DESIGN Strategy management form）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    seedProcessMirror()
  })

  async function openAdd(w: VueWrapper): Promise<void> {
    await w.find('[data-test="strategy-add-btn"]').trigger('click')
  }

  function labelExists(w: VueWrapper, text: string): boolean {
    return w.findAll('label').some(l => l.text().trim() === text)
  }

  // ===== Python 解释器条件显示 =====

  it('添加表单：入口非 .py 不渲染 Python 解释器；小写 .py 出现且可留空，留空提交不含 python', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 301 })
    const w = await mountView(true)
    await openAdd(w)

    expect(labelExists(w, 'Python 解释器')).toBe(false)
    await control(w, '入口路径 *').setValue('/data/stg_native')
    expect(labelExists(w, 'Python 解释器')).toBe(false)

    await control(w, '入口路径 *').setValue('/data/stg_blank.py')
    expect(labelExists(w, 'Python 解释器')).toBe(true)
    await control(w, '行情源 *').setValue('dzmd_ctp')
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()

    expect(strategiesApi.create).toHaveBeenCalledWith({
      exe: '/data/stg_blank.py',
      md_source: 'dzmd_ctp',
      restart: { enabled: false, max_attempts: 3, backoff_sec: 5 },
    })
    expect(vi.mocked(strategiesApi.create).mock.calls[0][0]).not.toHaveProperty('python')
    w.unmount()
  })

  it('添加表单：大写 .PY 同样渲染 Python 解释器，显式填写时提交携带 python', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 302 })
    const w = await mountView(true)
    await openAdd(w)
    await control(w, '入口路径 *').setValue('/data/UPPER.PY')
    expect(labelExists(w, 'Python 解释器')).toBe(true)
    await control(w, '行情源 *').setValue('dzmd_ctp')
    await control(w, 'Python 解释器').setValue('/usr/bin/python3')
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.create).toHaveBeenCalledWith({
      exe: '/data/UPPER.PY',
      md_source: 'dzmd_ctp',
      python: '/usr/bin/python3',
      restart: { enabled: false, max_attempts: 3, backoff_sec: 5 },
    })
    w.unmount()
  })

  it('添加表单：入口从 .py 切回原生后 Python 字段消失，已填解释器不提交', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 303 })
    const w = await mountView(true)
    await openAdd(w)
    await control(w, '入口路径 *').setValue('/data/stg_script.py')
    await control(w, 'Python 解释器').setValue('/usr/bin/python3')
    expect(labelExists(w, 'Python 解释器')).toBe(true)

    await control(w, '入口路径 *').setValue('/data/stg_native')
    expect(labelExists(w, 'Python 解释器')).toBe(false)
    await control(w, '行情源 *').setValue('dzmd_ctp')
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()

    const body = vi.mocked(strategiesApi.create).mock.calls[0][0]
    expect(body).toEqual({
      exe: '/data/stg_native',
      md_source: 'dzmd_ctp',
      restart: { enabled: false, max_attempts: 3, backoff_sec: 5 },
    })
    expect(body).not.toHaveProperty('python')
    w.unmount()
  })

  it('编辑弹窗：Python 条目回填解释器；原生条目不渲染该字段；PATCH 不带未改字段', async () => {
    vi.mocked(strategiesApi.patch).mockResolvedValue({ ok: true })
    const w = await mountView(true)
    await row(w, 'custom_alpha').find('[data-test="strategy-edit-btn"]').trigger('click')
    await nextTick()
    const pyInput = control(w, 'Python 解释器')
    expect((pyInput.element as HTMLInputElement).value).toBe('/usr/bin/python3')
    await control(w, '工作目录').setValue('/data/other')
    await w.find('[data-test="edit-submit"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.patch).toHaveBeenCalledWith('custom_alpha', { work_dir: '/data/other' })
    const payload = vi.mocked(strategiesApi.patch).mock.calls[0][1]
    expect(payload).not.toHaveProperty('python')
    expect(payload).not.toHaveProperty('name')
    w.unmount()

    const w2 = await mountView(true)
    await row(w2, 'stg_beta').find('[data-test="strategy-edit-btn"]').trigger('click')
    await nextTick()
    expect(labelExists(w2, 'Python 解释器')).toBe(false)
    await control(w2, '工作目录').setValue('/data/other')
    await w2.find('[data-test="edit-submit"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.patch).toHaveBeenLastCalledWith('stg_beta', { work_dir: '/data/other' })
    expect(vi.mocked(strategiesApi.patch).mock.calls[1][1]).not.toHaveProperty('python')
    w2.unmount()
  })

  // ===== 行情源下拉 =====

  it('添加表单：行情源为标准下拉，选项来自已注册 dzmd_*（运行中/未运行、按名升序），非 dzmd_* 与策略条目不出现', async () => {
    const process = useProcessStore()
    process.applyProcessConfig({
      ...buildProcessConfigs(),
      dztraderd: nonStrategyConfig(),
      dztd_ctp: nonStrategyConfig(),
      dzmd_nostatus: nonStrategyConfig(),
      dzmd_strategy_entry: strategyConfig({ exe: '/data/dzmd_strategy_entry' }),
    })
    process.applyProcessStatus({ name: 'dzmd_ctp', state: 'Running', pid: 101 })
    process.applyProcessStatus({ name: 'dzmd_xtp', state: 'Stopped', pid: 0 })

    const w = await mountView(true)
    await openAdd(w)
    const select = control(w, '行情源 *')
    expect(select.element.tagName).toBe('SELECT')
    expect(select.classes()).toContain('ds-select')
    expect(select.findAll('option').map(o => o.text())).toEqual([
      '请选择已注册行情源',
      'dzmd_ctp（运行中）',
      'dzmd_nostatus（未运行）',
      'dzmd_xtp（未运行）',
    ])
    expect(select.findAll('option').map(o => o.attributes('value'))).toEqual([
      '', 'dzmd_ctp', 'dzmd_nostatus', 'dzmd_xtp',
    ])
    expect(select.find('option').attributes('disabled')).toBeDefined()
    expect((select.element as HTMLSelectElement).value).toBe('')
    // 不提供自由文本输入（原文本输入框已移除）
    expect(w.find('.modal-stub input[placeholder="已注册行情源名，如 dzmd_ctp"]').exists()).toBe(false)
    w.unmount()
  })

  it('添加表单：选中已登记未运行源显示等待警告、运行中源不警告；提交携带所选 md_source', async () => {
    const process = useProcessStore()
    process.applyProcessStatus({ name: 'dzmd_ctp', state: 'Running', pid: 101 })
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 304 })
    const w = await mountView(true)
    await openAdd(w)
    await control(w, '入口路径 *').setValue('/data/stg_warn')
    expect(w.find('[data-test="add-md-source-warning"]').exists()).toBe(false)

    await control(w, '行情源 *').setValue('dzmd_ctp')
    expect(w.find('[data-test="add-md-source-warning"]').exists()).toBe(false)

    await control(w, '行情源 *').setValue('dzmd_xtp')
    const warning = w.find('[data-test="add-md-source-warning"]')
    expect(warning.exists()).toBe(true)
    expect(warning.attributes('role')).toBe('status')
    expect(warning.text()).toBe('已登记但未运行，启动策略后将等待其就绪')

    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.create).toHaveBeenCalledWith({
      exe: '/data/stg_warn',
      md_source: 'dzmd_xtp',
      restart: { enabled: false, max_attempts: 3, backoff_sec: 5 },
    })
    w.unmount()
  })

  it('添加表单：无已注册行情源时展示空提示且无自由文本入口，未选择源不能提交', async () => {
    useProcessStore().applyProcessConfig({})
    const w = await mountView(true)
    await openAdd(w)
    expect(w.find('[data-test="add-md-source-empty"]').exists()).toBe(true)
    const select = control(w, '行情源 *')
    expect(select.element.tagName).toBe('SELECT')
    expect(select.findAll('option')).toHaveLength(1)
    await control(w, '入口路径 *').setValue('/data/stg_none')
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    const err = w.find('[data-test="strategy-form-error"]')
    expect(err.exists()).toBe(true)
    expect(err.text()).toContain('行情源')
    expect(strategiesApi.create).not.toHaveBeenCalled()
    w.unmount()
  })

  it('添加表单：process_config 镜像尚未初始化时显示加载提示，不误报暂无已注册行情源', async () => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    const w = await mountView(true)
    await openAdd(w)
    expect(w.find('[data-test="add-md-source-loading"]').exists()).toBe(true)
    expect(w.find('[data-test="add-md-source-empty"]').exists()).toBe(false)
    const select = control(w, '行情源 *')
    expect(select.findAll('option')).toHaveLength(1)
    w.unmount()
  })

  it('编辑弹窗：未注册旧值以带警告的选项保留，不改则 PATCH 不含 md_source，改选已注册源则携带新值且旧选项仍可选回', async () => {
    const process = useProcessStore()
    process.applyProcessConfig({
      dzmd_ctp: nonStrategyConfig(),
      stg_legacy: configFor('stg_legacy', {
        md_source: 'dzmd_legacy',
        restart: { ...BASE_RESTART },
      }),
    })
    process.applyProcessStatus({ name: 'dzmd_ctp', state: 'Running', pid: 101 })
    vi.mocked(strategiesApi.list).mockResolvedValue([
      makeItem('stg_legacy', { md_source: 'dzmd_legacy' }),
    ])
    vi.mocked(strategiesApi.patch).mockResolvedValue({ ok: true })
    const w = await mountView(true)

    await row(w, 'stg_legacy').find('[data-test="strategy-edit-btn"]').trigger('click')
    await nextTick()
    const select = control(w, '行情源 *')
    expect(select.element.tagName).toBe('SELECT')
    expect((select.element as HTMLSelectElement).value).toBe('dzmd_legacy')
    expect(select.findAll('option').map(o => o.text())).toEqual([
      'dzmd_legacy（未注册）',
      'dzmd_ctp（运行中）',
    ])
    const legacyWarning = w.find('[data-test="edit-md-source-warning"]')
    expect(legacyWarning.exists()).toBe(true)
    expect(legacyWarning.attributes('role')).toBe('status')
    expect(legacyWarning.text()).toContain('未注册')
    expect(legacyWarning.text()).toContain('启动策略前请改选已注册行情源')

    // 不改行情源：PATCH 不含 md_source（增量语义；未注册旧值不静默丢失）
    await control(w, '工作目录').setValue('/data/other')
    await w.find('[data-test="edit-submit"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.patch).toHaveBeenCalledWith('stg_legacy', { work_dir: '/data/other' })
    expect(vi.mocked(strategiesApi.patch).mock.calls[0][1]).not.toHaveProperty('md_source')

    // 改选已注册源：PATCH 携带新 md_source；未注册旧值仍留在选项里可选回
    await row(w, 'stg_legacy').find('[data-test="strategy-edit-btn"]').trigger('click')
    await nextTick()
    const select2 = control(w, '行情源 *')
    await select2.setValue('dzmd_ctp')
    const legacyOption = select2.findAll('option').find(o => o.attributes('value') === 'dzmd_legacy')
    expect(legacyOption, '编辑弹窗应保留未注册旧值选项').toBeTruthy()
    expect(legacyOption!.attributes('disabled')).toBeUndefined()
    expect(w.find('[data-test="edit-md-source-warning"]').exists()).toBe(false)
    // 旧值仍可选回（带未注册警告），再切回已注册源提交
    await select2.setValue('dzmd_legacy')
    expect((select2.element as HTMLSelectElement).value).toBe('dzmd_legacy')
    expect(w.find('[data-test="edit-md-source-warning"]').text()).toContain('未注册')
    await select2.setValue('dzmd_ctp')
    await w.find('[data-test="edit-submit"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.patch).toHaveBeenLastCalledWith('stg_legacy', { md_source: 'dzmd_ctp' })
    w.unmount()
  })

  it('编辑弹窗：当前值已注册则直接选中；选中未运行源显示等待警告并可提交', async () => {
    const process = useProcessStore()
    process.applyProcessStatus({ name: 'dzmd_ctp', state: 'Running', pid: 101 })
    vi.mocked(strategiesApi.patch).mockResolvedValue({ ok: true })
    const w = await mountView(true)
    await row(w, 'stg_beta').find('[data-test="strategy-edit-btn"]').trigger('click')
    await nextTick()
    const select = control(w, '行情源 *')
    expect(select.element.tagName).toBe('SELECT')
    expect((select.element as HTMLSelectElement).value).toBe('dzmd_ctp')
    expect(w.find('[data-test="edit-md-source-warning"]').exists()).toBe(false)
    await select.setValue('dzmd_xtp')
    const warning = w.find('[data-test="edit-md-source-warning"]')
    expect(warning.exists()).toBe(true)
    expect(warning.text()).toBe('已登记但未运行，启动策略后将等待其就绪')
    await w.find('[data-test="edit-submit"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.patch).toHaveBeenCalledWith('stg_beta', { md_source: 'dzmd_xtp' })
    w.unmount()
  })

  // ===== 重启策略标准控件 =====

  it('添加表单：重启策略为复选框 + 两个数字框，默认关闭 / 3 / 5；关闭时数字框禁用；提交始终携带完整 triple', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 305 })
    const w = await mountView(true)
    await openAdd(w)

    const enabled = control(w, '崩溃后自动重启')
    expect(enabled.element.tagName).toBe('INPUT')
    expect((enabled.element as HTMLInputElement).type).toBe('checkbox')
    expect((enabled.element as HTMLInputElement).checked).toBe(false)
    const max = control(w, '最大重启次数')
    const backoff = control(w, '退避基数（秒）')
    expect((max.element as HTMLInputElement).type).toBe('number')
    expect((max.element as HTMLInputElement).value).toBe('3')
    expect((backoff.element as HTMLInputElement).type).toBe('number')
    expect((backoff.element as HTMLInputElement).value).toBe('5')
    expect(max.attributes('disabled')).toBeDefined()
    expect(backoff.attributes('disabled')).toBeDefined()
    expect(max.attributes('min')).toBe('0')

    await control(w, '入口路径 *').setValue('/data/stg_restart')
    await control(w, '行情源 *').setValue('dzmd_ctp')
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.create).toHaveBeenCalledWith({
      exe: '/data/stg_restart',
      md_source: 'dzmd_ctp',
      restart: { enabled: false, max_attempts: 3, backoff_sec: 5 },
    })
    w.unmount()
  })

  it('添加表单：开启后数字框可编辑，关闭后禁用但保留输入值；提交始终携带完整 triple', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 306 })
    const w = await mountView(true)
    await openAdd(w)
    await control(w, '崩溃后自动重启').setValue(true)
    expect(control(w, '最大重启次数').attributes('disabled')).toBeUndefined()
    expect(control(w, '最大重启次数').attributes('min')).toBe('1')
    expect(control(w, '退避基数（秒）').attributes('disabled')).toBeUndefined()
    await control(w, '最大重启次数').setValue('4')
    await control(w, '退避基数（秒）').setValue('2')

    await control(w, '崩溃后自动重启').setValue(false)
    const max = control(w, '最大重启次数')
    const backoff = control(w, '退避基数（秒）')
    expect(max.attributes('disabled')).toBeDefined()
    expect(max.attributes('min')).toBe('0')
    expect(backoff.attributes('disabled')).toBeDefined()
    expect((max.element as HTMLInputElement).value).toBe('4')
    expect((backoff.element as HTMLInputElement).value).toBe('2')

    await control(w, '入口路径 *').setValue('/data/stg_restart')
    await control(w, '行情源 *').setValue('dzmd_ctp')
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.create).toHaveBeenCalledWith({
      exe: '/data/stg_restart',
      md_source: 'dzmd_ctp',
      restart: { enabled: false, max_attempts: 4, backoff_sec: 2 },
    })
    w.unmount()
  })

  it('添加表单：开启时最大次数须为 ≥1 整数、退避基数须为 ≥0 整数（空串/0/小数/负数被阻止；退避 0 允许）', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 307 })
    const w = await mountView(true)
    await openAdd(w)
    await control(w, '入口路径 *').setValue('/data/stg_restart')
    await control(w, '行情源 *').setValue('dzmd_ctp')
    await control(w, '崩溃后自动重启').setValue(true)

    for (const bad of ['0', '', '1.5', '-1']) {
      await control(w, '最大重启次数').setValue(bad)
      await w.find('[data-test="add-submit"]').trigger('click')
      await flushPromises()
      const err = w.find('[data-test="strategy-form-error"]')
      expect(err.exists(), `max_attempts=${bad} 应被阻止`).toBe(true)
      expect(err.attributes('role')).toBe('alert')
      expect(err.text(), `max_attempts=${bad} 错误文案`).toContain('最大重启次数')
      expect(strategiesApi.create, `max_attempts=${bad} 不应发请求`).not.toHaveBeenCalled()
    }

    await control(w, '最大重启次数').setValue('2')
    for (const bad of ['', '2.5', '-3']) {
      await control(w, '退避基数（秒）').setValue(bad)
      await w.find('[data-test="add-submit"]').trigger('click')
      await flushPromises()
      const err = w.find('[data-test="strategy-form-error"]')
      expect(err.text(), `backoff_sec=${bad} 错误文案`).toContain('退避基数')
      expect(strategiesApi.create).not.toHaveBeenCalled()
    }

    await control(w, '退避基数（秒）').setValue('0')
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.create).toHaveBeenCalledWith({
      exe: '/data/stg_restart',
      md_source: 'dzmd_ctp',
      restart: { enabled: true, max_attempts: 2, backoff_sec: 0 },
    })
    w.unmount()
  })

  it('编辑弹窗：按条目实际 triple 回填；关闭时禁用但保留值；不改不带 restart，改动携带完整 triple；开启+0 被阻止', async () => {
    const process = useProcessStore()
    process.applyProcessConfig({
      ...buildProcessConfigs(),
      stg_beta: configFor('stg_beta', {
        enabled: true,
        logs_dir: '/data/logs',
        config_path: '/data/cfg.json',
        readme_path: '/data/README.md',
        restart: { enabled: true, max_attempts: 4, backoff_sec: 7 },
      }),
    })
    vi.mocked(strategiesApi.patch).mockResolvedValue({ ok: true })
    const w = await mountView(true)
    await row(w, 'stg_beta').find('[data-test="strategy-edit-btn"]').trigger('click')
    await nextTick()

    expect((control(w, '崩溃后自动重启').element as HTMLInputElement).checked).toBe(true)
    const max = control(w, '最大重启次数')
    const backoff = control(w, '退避基数（秒）')
    expect((max.element as HTMLInputElement).value).toBe('4')
    expect((backoff.element as HTMLInputElement).value).toBe('7')
    expect(max.attributes('disabled')).toBeUndefined()
    expect(backoff.attributes('disabled')).toBeUndefined()

    // 只改工作目录：PATCH 不带 restart
    await control(w, '工作目录').setValue('/data/other')
    await w.find('[data-test="edit-submit"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.patch).toHaveBeenCalledWith('stg_beta', { work_dir: '/data/other' })
    expect(vi.mocked(strategiesApi.patch).mock.calls[0][1]).not.toHaveProperty('restart')

    // 关闭自动重启：数字框禁用但保留值；提交完整 triple
    await row(w, 'stg_beta').find('[data-test="strategy-edit-btn"]').trigger('click')
    await nextTick()
    await control(w, '崩溃后自动重启').setValue(false)
    expect(control(w, '最大重启次数').attributes('disabled')).toBeDefined()
    expect((control(w, '最大重启次数').element as HTMLInputElement).value).toBe('4')
    expect((control(w, '退避基数（秒）').element as HTMLInputElement).value).toBe('7')
    await w.find('[data-test="edit-submit"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.patch).toHaveBeenLastCalledWith('stg_beta', {
      restart: { enabled: false, max_attempts: 4, backoff_sec: 7 },
    })

    // 开启且最大次数为 0：被阻止且不发 PATCH
    await row(w, 'stg_beta').find('[data-test="strategy-edit-btn"]').trigger('click')
    await nextTick()
    await control(w, '最大重启次数').setValue('0')
    await w.find('[data-test="edit-submit"]').trigger('click')
    await flushPromises()
    const err = w.find('[data-test="strategy-edit-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toContain('最大重启次数')
    expect(strategiesApi.patch).toHaveBeenCalledTimes(2)
    w.unmount()
  })

  it('编辑弹窗：既有 enabled=true 且 max_attempts=0 的条目改其他字段不被阻塞，不改则不带 restart', async () => {
    const process = useProcessStore()
    process.applyProcessConfig({
      ...buildProcessConfigs(),
      stg_beta: configFor('stg_beta', {
        enabled: true,
        restart: { enabled: true, max_attempts: 0, backoff_sec: 5 },
      }),
    })
    vi.mocked(strategiesApi.patch).mockResolvedValue({ ok: true })
    const w = await mountView(true)
    await row(w, 'stg_beta').find('[data-test="strategy-edit-btn"]').trigger('click')
    await nextTick()
    await control(w, '工作目录').setValue('/data/other')
    await w.find('[data-test="edit-submit"]').trigger('click')
    await flushPromises()
    expect(w.find('[data-test="strategy-edit-error"]').exists()).toBe(false)
    expect(strategiesApi.patch).toHaveBeenCalledWith('stg_beta', { work_dir: '/data/other' })
    expect(vi.mocked(strategiesApi.patch).mock.calls[0][1]).not.toHaveProperty('restart')
    w.unmount()
  })
})

describe('StrategyView · 原生表格列宽（#1179，共享列宽引擎）', () => {
  const STORAGE_KEY = 'dztrader:table-column-state:v1:1'
  const PAGE_ID = 'strategy:list'

  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
  })

  afterEach(() => {
    localStorage.clear()
  })

  function pageWidths(): Record<string, number> {
    const raw = localStorage.getItem(STORAGE_KEY)
    if (raw === null) return {}
    const parsed = JSON.parse(raw) as Record<string, { widths?: Record<string, number> }>
    return parsed[PAGE_ID]?.widths ?? {}
  }

  function headerStyles(w: VueWrapper): string[] {
    return w.findAll('[data-test="strategy-table"] thead th')
      .map(th => (th.element as HTMLElement).style.width)
  }

  function cellStyles(w: VueWrapper, name: string): string[] {
    return row(w, name).findAll('td').map(td => (td.element as HTMLElement).style.width)
  }

  it('默认自适应宽度 + 手柄语义与宽度同源（期望按 8px/13px 估算公式手算字面量）', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    const w = await mountView(true)

    // 新口径：显式 minWidth 是唯一最小宽来源，列类型 kind 不参与宽度
    // name：表头「策略ID」=2×13+2×8=42；行最宽 custom_alpha/stg_disabled=12×8=96；minWidth 0 → 96+20=116
    // kind：表头「类型」=2×13=26；行最宽「Python SDK 未就绪」=6×8+8+3×8+8+3×13=127；minWidth 140 → 140+20=160
    // state：minWidth 148（行文案均小于 148）→ 148+20=168
    // pid：表头 'PID'=3×8=24；行最宽 '4321'=4×8=32 → 32+20=52 夹到下限 64
    // message：表头「状态说明」=4×13=52；行最宽 'running ok'=10×8=80 → 80+20=100；actions 固定 420
    expect(headerStyles(w)).toEqual(['116px', '160px', '168px', '64px', '100px', '420px'])
    expect(cellStyles(w, 'custom_alpha')).toEqual(['116px', '160px', '168px', '64px', '100px', '420px'])

    const expectedHandles: Array<[string, string, number]> = [
      ['name', '策略ID', 116],
      ['kind', '类型', 160],
      ['state', '状态', 168],
      ['pid', 'PID', 64],
      ['message', '状态说明', 100],
    ]
    for (const [key, label, width] of expectedHandles) {
      const handle = w.find(`[data-test="strategy-resize-${key}"]`)
      expect(handle.exists(), `缺少手柄 ${key}`).toBe(true)
      expect(handle.attributes('role')).toBe('separator')
      expect(handle.attributes('aria-label')).toBe(`调整 ${label} 列宽，双击恢复自动列宽`)
      expect(handle.attributes('aria-valuenow')).toBe(String(width))
    }
    // 固定宽操作列无手柄
    const actionsTh = w.findAll('[data-test="strategy-table"] thead th')[5]!
    expect(actionsTh.find('[role="separator"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-resize-actions"]').exists()).toBe(false)
    w.unmount()
  })

  it('超 640 封顶 + title 全文；未截断格无 title；TableTextCell 内层 max-width = 列宽 - 20', async () => {
    const longMessage = 'x'.repeat(90)
    vi.mocked(strategiesApi.list).mockResolvedValue([
      makeItem('long_msg', { message: longMessage }),
      makeItem('short_msg', { message: 'ok' }),
    ])
    const w = await mountView(true)
    expect(headerStyles(w)[4]).toBe('640px')
    const longCell = row(w, 'long_msg').find('[data-test="strategy-message"]')
    expect((longCell.element as HTMLElement).style.width).toBe('640px')
    expect(longCell.attributes('title')).toBe(longMessage)
    expect((longCell.find('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('620px')
    // 短文本不截断 → 不挂 title（title 只在截断时出现）
    expect(row(w, 'short_msg').find('[data-test="strategy-message"]').attributes('title')).toBeUndefined()
    expect(row(w, 'short_msg').find('[data-test="strategy-pid"]').attributes('title')).toBeUndefined()
    w.unmount()
  })

  it('键盘 ArrowRight / ArrowLeft 覆盖 ±16px、夹 64–1200 并落盘到 strategy:list 页条；重挂载仍生效', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    const w = await mountView(true)
    const handle = () => w.find('[data-test="strategy-resize-pid"]')
    expect(pageWidths()).toEqual({})

    await handle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerStyles(w)[3]).toBe('80px')
    expect((row(w, 'stg_beta').find('[data-test="strategy-pid"]').element as HTMLElement).style.width)
      .toBe('80px')
    expect(handle().attributes('aria-valuenow')).toBe('80')
    expect(pageWidths()).toEqual({ pid: 80 })
    const stored = JSON.parse(localStorage.getItem(STORAGE_KEY) ?? '{}') as Record<string, unknown>
    expect(stored[PAGE_ID]).toMatchObject({
      version: 1,
      order: ['name', 'kind', 'state', 'pid', 'message', 'actions'],
    })

    await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerStyles(w)[3]).toBe('64px')
    // 连续 ArrowLeft 夹到 64；连续 ArrowRight 夹到 1200
    for (let i = 0; i < 10; i += 1) await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerStyles(w)[3]).toBe('64px')
    for (let i = 0; i < 80; i += 1) await handle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerStyles(w)[3]).toBe('1200px')

    // 重新挂载（清旧 wrapper）：localStorage 覆盖仍生效
    await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(pageWidths()).toEqual({ pid: 1184 })
    w.unmount()
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    const w2 = await mountView(true)
    expect(headerStyles(w2)[3]).toBe('1184px')
    expect(w2.find('[data-test="strategy-resize-pid"]').attributes('aria-valuenow')).toBe('1184')
    w2.unmount()
  })

  it('双击手柄清除该列覆盖：回到自适应、页条 widths 清空该 key', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    const w = await mountView(true)
    await w.find('[data-test="strategy-resize-name"]').trigger('keydown', { key: 'ArrowRight' })
    expect(headerStyles(w)[0]).toBe('132px')
    expect(pageWidths()).toEqual({ name: 132 })

    await w.find('[data-test="strategy-resize-name"]').trigger('dblclick')
    expect(headerStyles(w)[0]).toBe('116px')
    expect(pageWidths()).toEqual({})
    expect(w.find('[data-test="strategy-resize-name"]').attributes('aria-valuenow')).toBe('116')
    w.unmount()
  })

  it('固定宽操作列 420：th/td 同宽且无手柄；非管理员 5 列顺序与宽度一致', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    const admin = await mountView(true)
    const actionsTh = admin.findAll('[data-test="strategy-table"] thead th')[5]!
    expect((actionsTh.element as HTMLElement).style.width).toBe('420px')
    expect(actionsTh.find('[role="separator"]').exists()).toBe(false)
    const actionsTd = row(admin, 'custom_alpha').findAll('td')[5]!
    expect((actionsTd.element as HTMLElement).style.width).toBe('420px')
    admin.unmount()

    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    const readonly = await mountView(false)
    expect(headerStyles(readonly)).toEqual(['116px', '160px', '168px', '64px', '100px'])
    expect(readonly.findAll('[data-test="strategy-table"] [role="separator"]')).toHaveLength(5)
    readonly.unmount()
  })
})

// 策略表单 6 个路径字段的「浏览」按钮（#1379，契约 rest §2.14「路径浏览」/ §4「路径选择器与路径字段浏览」；
// DESIGN Strategy management form「Path browsing」；ADR 0102）：
// 入口 / Python / 配置 / 简介选文件，工作目录 / 日志目录选目录；编辑态入口路径只读且
// 浏览按钮随之禁用并给出可见原因；选中只回填输入框（不提交），输入框保持可手改。
describe('StrategyView · 路径字段浏览按钮（#1379，契约 rest §2.14 / §4）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    seedProcessMirror()
  })

  async function openAdd(w: VueWrapper): Promise<void> {
    await w.find('[data-test="strategy-add-btn"]').trigger('click')
    await nextTick()
  }

  async function openEdit(w: VueWrapper, name: string): Promise<void> {
    await row(w, name).find('[data-test="strategy-edit-btn"]').trigger('click')
    await nextTick()
  }

  function picker(w: VueWrapper) {
    return w.findComponent(PathPickerStub)
  }

  it('添加表单：原生入口渲染 5 个浏览按钮（无 Python 行）；.py 入口渲染 6 个，文案中文带 aria-label', async () => {
    const w = await mountView(true)
    await openAdd(w)
    const five = [
      'add-exe-browse', 'add-work-dir-browse', 'add-config-path-browse',
      'add-readme-path-browse', 'add-logs-dir-browse',
    ]
    for (const id of five) {
      const btn = w.find(`[data-test="${id}"]`)
      expect(btn.exists(), id).toBe(true)
      expect(btn.text(), id).toBe('浏览')
      expect(btn.attributes('aria-label'), id).toBeTruthy()
      expect(btn.attributes('disabled'), id).toBeUndefined()
    }
    expect(w.find('[data-test="add-python-browse"]').exists()).toBe(false)

    await control(w, '入口路径 *').setValue('/data/stg_demo.py')
    await nextTick()
    const pyBtn = w.find('[data-test="add-python-browse"]')
    expect(pyBtn.exists()).toBe(true)
    expect(pyBtn.text()).toBe('浏览')
    expect(w.findAll('[data-test$="-browse"]')).toHaveLength(6)
    w.unmount()
  })

  it('添加表单：各浏览按钮以正确 mode / initialPath 打开选择器，close 关闭', async () => {
    const w = await mountView(true)
    await openAdd(w)
    await control(w, '入口路径 *').setValue('/data/stg_demo.py')
    await nextTick()
    const rest: Array<[string, string]> = [
      ['Python 解释器', '/usr/bin/python3'],
      ['工作目录', '/data/work'],
      ['配置文件路径', '/data/cfg.json'],
      ['简介文件路径', '/data/README.md'],
      ['日志目录', '/data/logs'],
    ]
    for (const [label, value] of rest) {
      await control(w, label).setValue(value)
    }
    const expected: Array<[string, 'file' | 'dir', string]> = [
      ['add-exe-browse', 'file', '/data/stg_demo.py'],
      ['add-work-dir-browse', 'dir', '/data/work'],
      ['add-python-browse', 'file', '/usr/bin/python3'],
      ['add-config-path-browse', 'file', '/data/cfg.json'],
      ['add-readme-path-browse', 'file', '/data/README.md'],
      ['add-logs-dir-browse', 'dir', '/data/logs'],
    ]
    for (const [testid, mode, value] of expected) {
      await w.find(`[data-test="${testid}"]`).trigger('click')
      await nextTick()
      const p = picker(w)
      expect(p.props('open'), testid).toBe(true)
      expect(p.props('mode'), testid).toBe(mode)
      expect(p.props('initialPath'), testid).toBe(value)
      expect(w.find('[data-test="strategy-path-picker"]').exists(), testid).toBe(true)
      p.vm.$emit('close')
      await nextTick()
      expect(p.props('open'), testid).toBe(false)
    }
    w.unmount()
  })

  it('添加表单：选择器 select 只回填对应输入框（不调用 create），输入框仍可手改', async () => {
    const w = await mountView(true)
    await openAdd(w)
    await control(w, '入口路径 *').setValue('/data/stg_demo.py')
    await nextTick()
    const fields: Array<[string, string, string]> = [
      // 选中入口仍保持 .py 后缀：Python 解释器行不因切换入口而消失，6 个字段都能在同一流程验证
      ['add-exe-browse', '入口路径 *', '/srv/picked-exe.py'],
      ['add-work-dir-browse', '工作目录', '/srv/picked-work'],
      ['add-python-browse', 'Python 解释器', '/srv/picked-python'],
      ['add-config-path-browse', '配置文件路径', '/srv/picked-config.json'],
      ['add-readme-path-browse', '简介文件路径', '/srv/picked-README.md'],
      ['add-logs-dir-browse', '日志目录', '/srv/picked-logs'],
    ]
    for (const [testid, label, picked] of fields) {
      await w.find(`[data-test="${testid}"]`).trigger('click')
      await nextTick()
      const p = picker(w)
      p.vm.$emit('select', picked)
      p.vm.$emit('close')
      await nextTick()
      expect((control(w, label).element as HTMLInputElement).value, label).toBe(picked)
    }
    expect(strategiesApi.create).not.toHaveBeenCalled()

    // 输入框保持可手改
    await control(w, '工作目录').setValue('/manual/typed')
    expect((control(w, '工作目录').element as HTMLInputElement).value).toBe('/manual/typed')
    expect(strategiesApi.create).not.toHaveBeenCalled()
    w.unmount()
  })

  it('编辑表单：入口路径浏览按钮禁用并给出可见原因；其余字段可用且 mode / 初始值正确', async () => {
    const w = await mountView(true)
    await openEdit(w, 'stg_beta')
    const exeBtn = w.find('[data-test="edit-exe-browse"]')
    expect(exeBtn.exists()).toBe(true)
    expect(exeBtn.attributes('disabled')).toBeDefined()
    expect(exeBtn.attributes('title')).toBe('编辑态入口路径不可修改')
    const reason = w.find('[data-test="edit-exe-browse-reason"]')
    expect(reason.exists()).toBe(true)
    expect(reason.text()).toBe('编辑态入口路径不可修改')
    expect(reason.attributes('id')).toBeTruthy()
    expect(exeBtn.attributes('aria-describedby')).toBe(reason.attributes('id'))
    // 原生条目不渲染 Python 行
    expect(w.find('[data-test="edit-python-browse"]').exists()).toBe(false)

    const fields: Array<[string, 'file' | 'dir', string]> = [
      ['edit-work-dir-browse', 'dir', '/data'],
      ['edit-config-path-browse', 'file', '/data/cfg.json'],
      ['edit-readme-path-browse', 'file', '/data/README.md'],
      ['edit-logs-dir-browse', 'dir', '/data/logs'],
    ]
    for (const [testid, mode, value] of fields) {
      const btn = w.find(`[data-test="${testid}"]`)
      expect(btn.exists(), testid).toBe(true)
      expect(btn.attributes('disabled'), testid).toBeUndefined()
      await btn.trigger('click')
      await nextTick()
      const p = picker(w)
      expect(p.props('open'), testid).toBe(true)
      expect(p.props('mode'), testid).toBe(mode)
      expect(p.props('initialPath'), testid).toBe(value)
      p.vm.$emit('close')
      await nextTick()
    }
    w.unmount()

    const w2 = await mountView(true)
    await openEdit(w2, 'custom_alpha')
    const pyBtn = w2.find('[data-test="edit-python-browse"]')
    expect(pyBtn.exists()).toBe(true)
    await pyBtn.trigger('click')
    await nextTick()
    expect(picker(w2).props('mode')).toBe('file')
    expect(picker(w2).props('initialPath')).toBe('/usr/bin/python3')
    w2.unmount()
  })

  it('编辑表单：选择器 select 只回填 editForm 对应字段（不调用 patch），输入框仍可手改', async () => {
    const w = await mountView(true)
    await openEdit(w, 'stg_beta')
    const fields: Array<[string, string, string]> = [
      ['edit-work-dir-browse', '工作目录', '/srv/edited-work'],
      ['edit-config-path-browse', '配置文件路径', '/srv/edited-cfg.json'],
      ['edit-readme-path-browse', '简介文件路径', '/srv/edited-README.md'],
      ['edit-logs-dir-browse', '日志目录', '/srv/edited-logs'],
    ]
    for (const [testid, label, picked] of fields) {
      await w.find(`[data-test="${testid}"]`).trigger('click')
      await nextTick()
      const p = picker(w)
      p.vm.$emit('select', picked)
      p.vm.$emit('close')
      await nextTick()
      expect((control(w, label).element as HTMLInputElement).value, label).toBe(picked)
    }
    expect(strategiesApi.patch).not.toHaveBeenCalled()

    await control(w, '配置文件路径').setValue('/manual/cfg.toml')
    expect((control(w, '配置文件路径').element as HTMLInputElement).value).toBe('/manual/cfg.toml')
    expect(strategiesApi.patch).not.toHaveBeenCalled()
    w.unmount()
  })

  it('添加表单：提交中与等待态（addLocked）浏览按钮全部禁用且不打开选择器', async () => {
    let resolveCreate!: (v: { request_id: number }) => void
    vi.mocked(strategiesApi.create).mockReturnValueOnce(
      new Promise((resolve) => { resolveCreate = resolve }),
    )
    const w = await mountView(true)
    await openAdd(w)
    await control(w, '入口路径 *').setValue('/data/stg_demo.py')
    await nextTick()
    await control(w, '行情源 *').setValue('dzmd_ctp')
    await w.find('[data-test="add-submit"]').trigger('click')
    await nextTick()
    const ids = [
      'add-exe-browse', 'add-work-dir-browse', 'add-python-browse',
      'add-config-path-browse', 'add-readme-path-browse', 'add-logs-dir-browse',
    ]
    for (const id of ids) {
      expect(w.find(`[data-test="${id}"]`).attributes('disabled'), `提交中 ${id}`).toBeDefined()
    }
    resolveCreate({ request_id: 97 })
    await flushPromises()
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(true)
    for (const id of ids) {
      expect(w.find(`[data-test="${id}"]`).attributes('disabled'), `等待态 ${id}`).toBeDefined()
    }
    await w.find('[data-test="add-exe-browse"]').trigger('click')
    await nextTick()
    expect(picker(w).props('open')).toBe(false)
    w.unmount()
  })

  it('编辑表单：提交中（editLocked）浏览按钮全部禁用', async () => {
    let resolvePatch!: (v: { ok: true }) => void
    vi.mocked(strategiesApi.patch).mockReturnValueOnce(
      new Promise((resolve) => { resolvePatch = resolve }),
    )
    const w = await mountView(true)
    await openEdit(w, 'stg_beta')
    await control(w, '行情源 *').setValue('dzmd_xtp')
    await w.find('[data-test="edit-submit"]').trigger('click')
    await nextTick()
    for (const id of [
      'edit-exe-browse', 'edit-work-dir-browse', 'edit-config-path-browse',
      'edit-readme-path-browse', 'edit-logs-dir-browse',
    ]) {
      expect(w.find(`[data-test="${id}"]`).attributes('disabled'), id).toBeDefined()
    }
    resolvePatch({ ok: true })
    await flushPromises()
    w.unmount()
  })
})
