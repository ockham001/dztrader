import { describe, it, expect, vi, beforeEach } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { nextTick } from 'vue'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import { useAuthStore } from '@/stores/auth'
import { useProcessStore } from '@/stores/process'
import { useStrategiesStore } from '@/stores/strategies'
import StrategyView from '../StrategyView.vue'
import type { StrategyItem } from '@/types/api'

vi.mock('@/api/strategies', () => ({
  strategiesApi: {
    list: vi.fn(),
    create: vi.fn(),
    patch: vi.fn(),
  },
}))

const ModalStub = {
  props: ['open', 'title'],
  emits: ['close'],
  template: '<div v-if="open" class="modal-stub"><slot /><slot name="footer" /></div>',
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
    }),
    makeItem('stg_disabled', { enabled: false, state: 'Stopped', pid: 0 }),
  ]
}

function configFor(name: string, overrides: Record<string, unknown> = {}): Record<string, unknown> {
  return {
    category: 'strategy',
    exe: `/data/${name}`,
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
  const w = mount(StrategyView, { global: { stubs: { Modal: ModalStub } } })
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
    expect(row(w, 'custom_alpha').find('[data-test="strategy-kind"]').text()).toBe('Python')
    expect(row(w, 'custom_alpha').find('[data-test="strategy-python-not-ready"]').text())
      .toBe('Python SDK 未就绪')
    expect(row(w, 'stg_beta').find('[data-test="strategy-python-not-ready"]').exists()).toBe(false)
    expect(row(w, 'stg_beta').find('[data-test="strategy-kind"]').text()).toBe('原生')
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

  it('非管理员只读：不渲染添加/编辑按钮，显示只读说明，列表仍可见', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
    const w = await mountView(false)
    expect(w.findAll('[data-test="strategy-row"]')).toHaveLength(3)
    expect(w.find('[data-test="strategy-add-btn"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-edit-btn"]').exists()).toBe(false)
    // 没有任何添加/编辑入口按钮，且表格不含操作列
    expect(w.findAll('button').some(b => b.text().includes('添加策略') || b.text().includes('编辑元数据'))).toBe(false)
    expect(w.findAll('th').map(t => t.text())).toEqual(['策略 ID', '类型', '状态', 'PID', '状态说明'])
    expect(w.find('[data-test="strategy-readonly-note"]').text()).toBe('仅管理员可添加或编辑策略')
    w.unmount()
  })

  it('加载中 / 空列表 / 加载失败态清晰；失败可重试', async () => {
    let resolveList: (items: StrategyItem[]) => void = () => {}
    vi.mocked(strategiesApi.list).mockReturnValueOnce(
      new Promise<StrategyItem[]>((resolve) => { resolveList = resolve }),
    )
    setUser(true)
    const w = mount(StrategyView, { global: { stubs: { Modal: ModalStub } } })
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
})

describe('StrategyView · 管理员添加策略（注册等待 / 成功 / 失败）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
  })

  async function fillAddForm(w: VueWrapper): Promise<void> {
    await control(w, '策略 ID *').setValue('stg_new')
    await control(w, '入口路径 *').setValue('/data/stg_new')
    await control(w, '类型').setValue('native')
    await control(w, '行情源 *').setValue('dzmd_ctp')
    await control(w, '工作目录').setValue('/data')
    await control(w, '启动参数').setValue('["--fast"]')
    await control(w, '环境变量').setValue('{"KEY":"v"}')
    await control(w, '重启策略').setValue('{"enabled":true,"max_attempts":3,"backoff_sec":5}')
    await control(w, '配置文件路径').setValue('/data/stg_new/config.json')
  }

  it('打开表单 → 提交 202 → 显示等待态；只有匹配 WS 结果清除等待态，ok=true 刷新列表', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 77 })
    const w = await mountView(true)
    await w.find('[data-test="strategy-add-btn"]').trigger('click')
    expect(w.find('.modal-stub').exists()).toBe(true)
    await fillAddForm(w)

    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()

    expect(strategiesApi.create).toHaveBeenCalledWith({
      name: 'stg_new',
      exe: '/data/stg_new',
      kind: 'native',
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
    expect(w.find('[data-test="add-submit"]').attributes('disabled')).toBeDefined()
    // 202 不是注册成功：不得刷新列表 / 不得显示成功
    expect(strategiesApi.list).toHaveBeenCalledTimes(1)
    expect(w.find('[data-test="register-success"]').exists()).toBe(false)

    // 不匹配/未知 request_id 忽略：等待态保留
    useStrategiesStore().applyRegisterResult({ request_id: 888, ok: true })
    await flushPromises()
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(true)
    expect(strategiesApi.list).toHaveBeenCalledTimes(1)

    // 匹配的 WS 成功结果 → 成功态 + 刷新列表
    vi.mocked(strategiesApi.list).mockResolvedValue([...baseList(), makeItem('stg_new')])
    useStrategiesStore().applyRegisterResult({ request_id: 77, ok: true })
    await flushPromises()
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(false)
    expect(w.find('[data-test="register-success"]').text()).toBe('策略注册成功')
    expect(strategiesApi.list).toHaveBeenCalledTimes(2)
    expect(w.find('[data-strategy-name="stg_new"]').exists()).toBe(true)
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

  it('客户端 JSON 校验失败给 role="alert" 可见错误且不发注册请求', async () => {
    const w = await mountView(true)
    await w.find('[data-test="strategy-add-btn"]').trigger('click')
    await control(w, '策略 ID *').setValue('stg_bad')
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
    await control(w, '重启策略').setValue('{"enabled":true,"max_attempts":1}')
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    expect(w.find('[data-test="strategy-form-error"]').text()).toContain('restart')
    expect(strategiesApi.create).not.toHaveBeenCalled()
    w.unmount()
  })

  it('提交 API 4xx 显示可读文案（非仅机器码）；503 显示「请求未到达主进程，请重试」', async () => {
    vi.mocked(strategiesApi.create)
      .mockRejectedValueOnce(new ApiError(409, { error: 'strategy exists', code: 'strategy_exists' }))
      .mockRejectedValueOnce(new ApiError(503, { error: 'shm writer not available' }))
    const w = await mountView(true)
    await w.find('[data-test="strategy-add-btn"]').trigger('click')
    await control(w, '策略 ID *').setValue('stg_dup')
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

  it('kind 缺省按入口扩展名推断（.py → python，其余 native）', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 91 })
    const w = await mountView(true)
    await w.find('[data-test="strategy-add-btn"]').trigger('click')
    await control(w, '策略 ID *').setValue('stg_py')
    await control(w, '入口路径 *').setValue('/data/stg_py.py')
    await control(w, '行情源 *').setValue('dzmd_ctp')
    await control(w, 'Python 解释器').setValue('/usr/bin/python3')
    // kind 保持「自动」（默认空值）
    await w.find('[data-test="add-submit"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.create).toHaveBeenCalledWith({
      name: 'stg_py',
      exe: '/data/stg_py.py',
      kind: 'python',
      md_source: 'dzmd_ctp',
      python: '/usr/bin/python3',
    })
    expect(w.find('[data-test="register-waiting"]').exists()).toBe(true)
    w.unmount()
  })
})

describe('StrategyView · 管理员编辑元数据（PATCH + process_config 生效信号）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.list).mockResolvedValue(baseList())
  })

  it('不可改字段只读禁用；只提交变化字段（空串表达清除）；200 显示等待生效，process_config 后才显示已生效', async () => {
    vi.mocked(strategiesApi.patch).mockResolvedValue({ ok: true })
    const w = await mountView(true)
    await row(w, 'stg_beta').find('[data-test="strategy-edit-btn"]').trigger('click')
    await nextTick()
    expect(w.find('.modal-stub').exists()).toBe(true)

    const nameInput = control(w, '策略 ID')
    const exeInput = control(w, '入口路径')
    const kindInput = control(w, '类型')
    expect(nameInput.attributes('disabled')).toBeDefined()
    expect(exeInput.attributes('disabled')).toBeDefined()
    expect(kindInput.attributes('disabled')).toBeDefined()
    expect((nameInput.element as HTMLInputElement).value).toBe('stg_beta')
    expect((exeInput.element as HTMLInputElement).value).toBe('/data/stg_beta')
    expect((kindInput.element as HTMLInputElement).value).toBe('native')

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
