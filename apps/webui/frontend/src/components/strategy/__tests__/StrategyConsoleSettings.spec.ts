import { describe, it, expect, vi, beforeEach } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { nextTick } from 'vue'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import { useAuthStore } from '@/stores/auth'
import {
  STRATEGY_CONSOLE_CONFIG_CLAMPED_TEXT,
  STRATEGY_CONSOLE_CONFIG_FAILED_TEXT,
  STRATEGY_CONSOLE_CONFIG_PENDING_TEXT,
  STRATEGY_CONSOLE_CONFIG_SUCCESS_TEXT,
  useStrategiesStore,
} from '@/stores/strategies'
import StrategyConsoleSettings from '../StrategyConsoleSettings.vue'
import type { StrategyConsoleConfig } from '@/types/api'

// 策略控制台保留设置（#1011，契约 rest §2.14 / §4）：
// 登录用户只读、admin 可改；客户端校验正整数；PUT 200 仅进 pending，
// WS strategy_console_config 才是生效信号（成功回填 / 被拒保留旧值 / 钳制说明）。
vi.mock('@/api/strategies', () => ({
  strategiesApi: {
    list: vi.fn(),
    consoleConfig: vi.fn(),
    updateConsoleConfig: vi.fn(),
  },
}))

const CONFIG: StrategyConsoleConfig = {
  max_rows_per_strategy: 5000,
  max_age_days: 30,
  max_total_rows: 100000,
  cleanup_interval_sec: 3600,
}

const NEXT: StrategyConsoleConfig = {
  max_rows_per_strategy: 2000,
  max_age_days: 7,
  max_total_rows: 50000,
  cleanup_interval_sec: 300,
}

const FIELDS = [
  'max_rows_per_strategy',
  'max_age_days',
  'max_total_rows',
  'cleanup_interval_sec',
] as const

function setUser(admin: boolean): void {
  const auth = useAuthStore()
  auth.user = {
    id: admin ? 1 : 2,
    username: admin ? 'admin' : 'bob',
    display_name: admin ? 'Admin' : 'Bob',
    email: 'user@example.com',
    role: admin ? 'admin' : 'user',
    status: 'online',
    created_at: '2026-08-01',
  }
}

async function mountSettings(admin = true): Promise<VueWrapper> {
  setUser(admin)
  const w = mount(StrategyConsoleSettings)
  await flushPromises()
  return w
}

function fieldInput(w: VueWrapper, field: (typeof FIELDS)[number]) {
  return w.find(`[data-test="console-config-input-${field}"]`)
}

function effectiveValues(w: VueWrapper): string[] {
  return w.findAll('[data-test="console-config-effective-value"]').map(v => v.text().trim())
}

function fillForm(w: VueWrapper, cfg: StrategyConsoleConfig): Promise<void> {
  return (async () => {
    for (const field of FIELDS) {
      await fieldInput(w, field).setValue(String(cfg[field]))
    }
  })()
}

/** 触发保存（表单 submit 事件；与既有 OrderTicketPanel / LoginView 测试同一惯例） */
async function submitForm(w: VueWrapper): Promise<void> {
  await w.find('[data-test="console-config-form"]').trigger('submit')
  await flushPromises()
}

describe('StrategyConsoleSettings · 只读 / 镜像就绪态（#1011，契约 rest §2.14 / §4）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.consoleConfig).mockResolvedValue({ ...CONFIG })
  })

  it('普通登录用户只读查看四字段生效值（含单位/含义说明），无输入表单与保存按钮', async () => {
    const w = await mountSettings(false)

    expect(w.find('[data-test="console-config-readonly-note"]').exists()).toBe(true)
    expect(w.find('[data-test="console-config-form"]').exists()).toBe(false)
    expect(w.find('[data-test="console-config-save-btn"]').exists()).toBe(false)
    expect(w.findAll('input')).toHaveLength(0)
    expect(effectiveValues(w)).toEqual(['5000', '30', '100000', '3600'])
    // 单位与含义说明可见
    const text = w.text()
    expect(text).toContain('单策略最多保留条数（条）')
    expect(text).toContain('最长保留天数（天）')
    expect(text).toContain('全部策略最多保留条数（条）')
    expect(text).toContain('清理间隔（秒）')
    expect(text).toContain('超过此天数的 I/O 历史按记录时间（ts）删除')
    expect(strategiesApi.consoleConfig).toHaveBeenCalledTimes(1)
    w.unmount()
  })

  it('GET 未返回时显示加载态，不伪造任何生效值', async () => {
    let resolveConfig!: (cfg: StrategyConsoleConfig) => void
    vi.mocked(strategiesApi.consoleConfig).mockImplementation(
      () => new Promise<StrategyConsoleConfig>(resolve => { resolveConfig = resolve }),
    )
    setUser(false)
    const w = mount(StrategyConsoleSettings)
    await nextTick()

    expect(w.find('[data-test="console-config-loading"]').exists()).toBe(true)
    expect(w.findAll('[data-test="console-config-effective-value"]')).toHaveLength(0)
    expect(w.find('[data-test="console-config-unavailable"]').exists()).toBe(false)

    resolveConfig({ ...CONFIG })
    await flushPromises()
    expect(w.find('[data-test="console-config-loading"]').exists()).toBe(false)
    expect(effectiveValues(w)).toEqual(['5000', '30', '100000', '3600'])
    w.unmount()
  })

  it('GET 503 镜像未就绪：展示不可用态、不伪造数据；重试成功后展示生效值', async () => {
    vi.mocked(strategiesApi.consoleConfig).mockRejectedValueOnce(
      new ApiError(503, { error: 'strategy console config not available' }),
    )
    const w = await mountSettings(false)

    const unavailable = w.find('[data-test="console-config-unavailable"]')
    expect(unavailable.exists()).toBe(true)
    expect(unavailable.text()).toContain('保留配置暂不可用')
    expect(unavailable.text()).toContain('尚未就绪')
    expect(w.findAll('[data-test="console-config-effective-value"]')).toHaveLength(0)
    expect(w.find('[data-test="console-config-form"]').exists()).toBe(false)

    vi.mocked(strategiesApi.consoleConfig).mockResolvedValue({ ...CONFIG })
    await w.find('[data-test="console-config-retry-btn"]').trigger('click')
    await flushPromises()

    expect(w.find('[data-test="console-config-unavailable"]').exists()).toBe(false)
    expect(effectiveValues(w)).toEqual(['5000', '30', '100000', '3600'])
    expect(strategiesApi.consoleConfig).toHaveBeenCalledTimes(2)
    w.unmount()
  })

  it('已有 WS 镜像时 GET 503 保留镜像并提示刷新失败（不退回不可用态）', async () => {
    const store = useStrategiesStore()
    store.applyConsoleConfig({ ...CONFIG })
    vi.mocked(strategiesApi.consoleConfig).mockRejectedValue(
      new ApiError(503, { error: 'strategy console config not available' }),
    )
    const w = await mountSettings(false)

    expect(w.find('[data-test="console-config-unavailable"]').exists()).toBe(false)
    expect(effectiveValues(w)).toEqual(['5000', '30', '100000', '3600'])
    const refreshError = w.find('[data-test="console-config-refresh-error"]')
    expect(refreshError.exists()).toBe(true)
    expect(refreshError.text()).toContain('保留配置尚未就绪')
    w.unmount()
  })
})

describe('StrategyConsoleSettings · admin 编辑、校验与保存（#1011，契约 rest §2.14）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.consoleConfig).mockResolvedValue({ ...CONFIG })
    vi.mocked(strategiesApi.updateConsoleConfig).mockResolvedValue({ ok: true })
  })

  it('admin 可见四字段可编辑表单，label for 与控件 id 配对', async () => {
    const w = await mountSettings(true)

    expect(w.find('[data-test="console-config-form"]').exists()).toBe(true)
    expect(w.find('[data-test="console-config-save-btn"]').exists()).toBe(true)
    for (const field of FIELDS) {
      const input = fieldInput(w, field)
      expect(input.exists()).toBe(true)
      expect((input.element as HTMLInputElement).value).toBe(String(CONFIG[field]))
    }
    // label for ↔ 控件 id 配对
    const labels = w.findAll('label')
    expect(labels).toHaveLength(4)
    for (const label of labels) {
      const id = label.attributes('for')
      expect(id).toBeTruthy()
      expect(w.find(`[id="${id}"]`).exists()).toBe(true)
    }
    w.unmount()
  })

  it('客户端校验正整数：空 / 非整数 / ≤0 给字段级错误且不发 PUT 请求', async () => {
    const w = await mountSettings(true)

    // 空
    await fieldInput(w, 'max_rows_per_strategy').setValue('')
    await submitForm(w)
    let err = w.find('[data-test="console-config-error-max_rows_per_strategy"]')
    expect(err.exists()).toBe(true)
    expect(err.text()).toContain('不能为空')
    expect(strategiesApi.updateConsoleConfig).not.toHaveBeenCalled()

    // 非整数（小数）
    await fieldInput(w, 'max_age_days').setValue('1.5')
    await submitForm(w)
    err = w.find('[data-test="console-config-error-max_age_days"]')
    expect(err.exists()).toBe(true)
    expect(err.text()).toContain('须为正整数')
    expect(strategiesApi.updateConsoleConfig).not.toHaveBeenCalled()

    // 负数
    await fieldInput(w, 'max_total_rows').setValue('-10')
    await submitForm(w)
    err = w.find('[data-test="console-config-error-max_total_rows"]')
    expect(err.exists()).toBe(true)
    expect(err.text()).toContain('须为正整数')
    expect(strategiesApi.updateConsoleConfig).not.toHaveBeenCalled()

    // 0（正整数要求 > 0）
    await fieldInput(w, 'cleanup_interval_sec').setValue('0')
    await submitForm(w)
    err = w.find('[data-test="console-config-error-cleanup_interval_sec"]')
    expect(err.exists()).toBe(true)
    expect(err.text()).toContain('大于 0')
    expect(strategiesApi.updateConsoleConfig).not.toHaveBeenCalled()

    // 非数字文本
    await fieldInput(w, 'max_rows_per_strategy').setValue('abc')
    await submitForm(w)
    expect(w.find('[data-test="console-config-error-max_rows_per_strategy"]').text())
      .toContain('须为正整数')
    expect(strategiesApi.updateConsoleConfig).not.toHaveBeenCalled()
    w.unmount()
  })

  it('保存：PUT 200 进入 pending（不乐观更新）；WS strategy_console_config 到达后清除 pending、展示成功并回填生效值', async () => {
    const w = await mountSettings(true)
    const store = useStrategiesStore()

    await fillForm(w, NEXT)
    await submitForm(w)

    expect(strategiesApi.updateConsoleConfig).toHaveBeenCalledWith(NEXT)
    expect(store.consoleConfigPending).toBe(true)
    const pending = w.find('[data-test="console-config-pending"]')
    expect(pending.exists()).toBe(true)
    expect(pending.text()).toBe(STRATEGY_CONSOLE_CONFIG_PENDING_TEXT)
    expect(w.find('[data-test="console-config-save-btn"]').attributes('disabled'))
      .toBeDefined()
    // HTTP 200 不代表已生效：生效值仍是旧值
    expect(effectiveValues(w)).toEqual(['5000', '30', '100000', '3600'])

    store.applyConsoleConfig({ ...NEXT })
    await nextTick()
    await flushPromises()

    expect(store.consoleConfigPending).toBe(false)
    expect(w.find('[data-test="console-config-pending"]').exists()).toBe(false)
    const success = w.find('[data-test="console-config-success"]')
    expect(success.exists()).toBe(true)
    expect(success.text()).toBe(STRATEGY_CONSOLE_CONFIG_SUCCESS_TEXT)
    expect(w.find('[data-test="console-config-error"]').exists()).toBe(false)
    expect(effectiveValues(w)).toEqual(['2000', '7', '50000', '300'])
    for (const field of FIELDS) {
      expect((fieldInput(w, field).element as HTMLInputElement).value).toBe(String(NEXT[field]))
    }
    expect(w.find('[data-test="console-config-save-btn"]').attributes('disabled'))
      .toBeUndefined()
    w.unmount()
  })

  it('主进程拒绝/保留旧值：WS 回推旧值清 pending、展示失败与保留原配置、表单回填旧值', async () => {
    const w = await mountSettings(true)
    const store = useStrategiesStore()

    await fillForm(w, NEXT)
    await submitForm(w)
    expect(store.consoleConfigPending).toBe(true)

    // 主进程校验失败/持久化失败后回推全量旧值
    store.applyConsoleConfig({ ...CONFIG })
    await nextTick()
    await flushPromises()

    expect(store.consoleConfigPending).toBe(false)
    const error = w.find('[data-test="console-config-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toBe(STRATEGY_CONSOLE_CONFIG_FAILED_TEXT)
    expect(error.text()).toContain('保留原配置')
    expect(w.find('[data-test="console-config-success"]').exists()).toBe(false)
    expect(effectiveValues(w)).toEqual(['5000', '30', '100000', '3600'])
    for (const field of FIELDS) {
      expect((fieldInput(w, field).element as HTMLInputElement).value).toBe(String(CONFIG[field]))
    }
    w.unmount()
  })

  it('cleanup_interval_sec 低于 60 时提示将被钳为 60；请求按输入发送，回推钳制值视为成功', async () => {
    const w = await mountSettings(true)
    const store = useStrategiesStore()
    const requested: StrategyConsoleConfig = { ...NEXT, cleanup_interval_sec: 30 }

    await fillForm(w, requested)
    const clampHint = w.find('[data-test="console-config-clamp-hint"]')
    expect(clampHint.exists()).toBe(true)
    expect(clampHint.text()).toContain('60')

    await submitForm(w)
    // 请求按输入发（不预先钳制）
    expect(strategiesApi.updateConsoleConfig).toHaveBeenCalledWith(requested)

    // 主进程钳为 60 后回推全量生效值
    store.applyConsoleConfig({ ...requested, cleanup_interval_sec: 60 })
    await nextTick()
    await flushPromises()

    expect(w.find('[data-test="console-config-error"]').exists()).toBe(false)
    const success = w.find('[data-test="console-config-success"]')
    expect(success.exists()).toBe(true)
    expect(success.text()).toBe(STRATEGY_CONSOLE_CONFIG_CLAMPED_TEXT)
    expect(effectiveValues(w)).toEqual(['2000', '7', '50000', '60'])
    expect((fieldInput(w, 'cleanup_interval_sec').element as HTMLInputElement).value).toBe('60')
    expect(w.find('[data-test="console-config-clamp-hint"]').exists()).toBe(false)
    w.unmount()
  })

  it('保存 HTTP 失败（如 503/400）：展示可读错误、不进入 pending、保留原值', async () => {
    vi.mocked(strategiesApi.updateConsoleConfig).mockRejectedValueOnce(
      new ApiError(503, { error: 'shm writer not available' }),
    )
    const w = await mountSettings(true)
    const store = useStrategiesStore()

    await fillForm(w, NEXT)
    await submitForm(w)

    expect(store.consoleConfigPending).toBe(false)
    const error = w.find('[data-test="console-config-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toBe('请求未到达主进程，请重试')
    expect(effectiveValues(w)).toEqual(['5000', '30', '100000', '3600'])
    for (const field of FIELDS) {
      expect((fieldInput(w, field).element as HTMLInputElement).value).toBe(String(CONFIG[field]))
    }
    w.unmount()
  })

  it('关闭/重开以当前生效值为准：未保存的编辑不保留，重开回填最新生效值', async () => {
    const w = await mountSettings(true)
    await fieldInput(w, 'max_rows_per_strategy').setValue('999')
    expect((fieldInput(w, 'max_rows_per_strategy').element as HTMLInputElement).value).toBe('999')
    w.unmount()

    // 期间主进程推送了新的生效值
    const store = useStrategiesStore()
    store.applyConsoleConfig({ ...NEXT })
    vi.mocked(strategiesApi.consoleConfig).mockResolvedValue({ ...NEXT })

    const reopened = await mountSettings(true)
    expect(effectiveValues(reopened)).toEqual(['2000', '7', '50000', '300'])
    for (const field of FIELDS) {
      expect((fieldInput(reopened, field).element as HTMLInputElement).value)
        .toBe(String(NEXT[field]))
    }
    reopened.unmount()
  })
})
