import { describe, it, expect, vi, beforeEach } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { useSettingsStore } from '@/stores/settings'
import { useAuthStore } from '@/stores/auth'
import SettingsView from '../SettingsView.vue'
import { settingsApi } from '@/api/settings'
import { runDataRecovery } from '@/composables/dataRecovery'

vi.mock('@/api/settings', () => ({
  settingsApi: {
    getMaster: vi.fn(),
    getWebui: vi.fn(),
    setEventShmConfig: vi.fn(),
    setWebui: vi.fn(),
  },
}))

// stub 子组件：避免 Modal/TimePicker/Icon 渲染细节
const sharedStubs = {
  Icon: { template: '<span class="icon" />' },
  Modal: { props: ['open', 'title'], emits: ['close'], template: '<div class="modal-stub"><slot /></div><div class="modal-footer-stub"><slot name="footer" /></div>' },
  TimePicker: { props: ['modelValue'], emits: ['update:modelValue'], template: '<input class="timepicker-stub" />' },
  LogLevelControlTab: { template: '<div class="log-level-panel-stub">日志级别面板</div>' },
}

describe('SettingsView', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    // 默认按管理员视角（三个既有配置页签 + 日志）；非管理员用例自行降级角色
    useAuthStore().user = { id: 1, username: 'admin', role: 'admin' } as never
    // 预置事件通道配置镜像，避免 loadMaster/loadWebui 真实请求
    const store = useSettingsStore()
    vi.spyOn(store, 'loadMaster').mockResolvedValue()
    vi.spyOn(store, 'loadWebui').mockResolvedValue()
  })

  it('渲染四个页签（事件通道 / WebUI / 主进程 / 日志）', () => {
    const w = mount(SettingsView, { global: { stubs: sharedStubs } })
    expect(w.text()).toContain('事件通道')
    expect(w.text()).toContain('WebUI')
    expect(w.text()).toContain('主进程')
    expect(w.text()).toContain('日志')
    // #1378：页签迁到共享 Tabs（按钮组 role=group + aria-pressed）
    const tabsRoot = w.find('.settings-view__tabs')
    expect(tabsRoot.attributes('role')).toBe('group')
    expect(tabsRoot.attributes('aria-label')).toBe('系统设置分区')
    expect(tabsRoot.findAll('.ds-tab')).toHaveLength(4)
    expect(tabsRoot.findAll('.ds-tab[aria-pressed]')).toHaveLength(4)
    expect(tabsRoot.find('.ds-tab.is-active').text().trim()).toBe('事件通道')
  })

  // #847：日志级别控制从日志页移入系统设置，成为「日志」页签
  it('「日志」页签挂载日志级别控制面板', async () => {
    const w = mount(SettingsView, { global: { stubs: sharedStubs } })
    // 默认页签是事件通道，日志面板不预先渲染
    expect(w.find('.log-level-panel-stub').exists()).toBe(false)

    const logTab = w.findAll('button').find(b => b.text().trim() === '日志')
    expect(logTab).toBeTruthy()
    await logTab!.trigger('click')

    expect(w.find('.log-level-panel-stub').exists()).toBe(true)
    expect(w.text()).toContain('日志级别控制')
  })

  // #847 AC5：非管理员不是被路由守卫重定向，而是看到只读的「日志」页签并说明原因
  it('非管理员只看到「日志」页签，直接渲染（只读）日志面板', async () => {
    useAuthStore().user = { id: 2, username: 'viewer', role: 'viewer' } as never
    const w = mount(SettingsView, { global: { stubs: sharedStubs } })

    expect(w.findAll('.ds-tab').map(b => b.text().trim())).toEqual(['日志'])
    // 直接落在日志页签，不需要再点；管理员配置面不渲染
    expect(w.find('.log-level-panel-stub').exists()).toBe(true)
    expect(w.text()).not.toContain('事件通道')
    expect(w.text()).not.toContain('WebUI')
    expect(w.text()).not.toContain('主进程')
  })

  it('主进程配置的元数据文件大小走共享格式化模块（IEC 单位档）', async () => {
    const store = useSettingsStore()
    store.master = {
      single_stop_timeout_sec: 5,
      cleanup_max_page_count: 100,
      cleanup_max_page_age_hours: 12,
      meta_file_size: 2 * 1024 * 1024,
    }
    const w = mount(SettingsView, { global: { stubs: sharedStubs } })
    const masterTab = w.findAll('button').find(b => b.text().trim() === '主进程')
    await masterTab!.trigger('click')
    // #126：与监控页 / 配置页 / 日志页同一实现——IEC 档位（旧实现是十进制 `MB` 标签）
    expect(w.text()).toContain('2.0 MiB')
    expect(w.text()).not.toContain(' MB')
  })

  it('check 字段失焦且值改变时提交 setEventShmConfig', async () => {
    const store = useSettingsStore()
    // 预置镜像，使 check_interval_min 旧值已知
    store.eventShmConfig = {
      page_size_mb: 64, check_interval_min: 5, check_pages: 10, check_bytes: 1024, preload_points: {},
    }
    const setSpy = vi.spyOn(store, 'setEventShmConfig').mockResolvedValue(true)
    const w = mount(SettingsView, { global: { stubs: sharedStubs } })
    // 触发 check_interval_min 输入失焦（值 5→10 改变）
    const input = w.find('input') // 事件通道 tab 第一个数字输入
    await input.setValue('10')
    await input.trigger('change')
    await input.trigger('blur')
    expect(setSpy).toHaveBeenCalledWith({ check_interval_min: 10 })
  })

  it('check 字段失焦值未改变时不提交', async () => {
    const store = useSettingsStore()
    store.eventShmConfig = {
      page_size_mb: 64, check_interval_min: 5, check_pages: 10, check_bytes: 1024, preload_points: {},
    }
    const setSpy = vi.spyOn(store, 'setEventShmConfig').mockResolvedValue(true)
    const w = mount(SettingsView, { global: { stubs: sharedStubs } })
    // check_interval_min 仍是 5（旧值），失焦不提交
    const input = w.find('input')
    await input.setValue('5')
    await input.trigger('change')
    await input.trigger('blur')
    expect(setSpy).not.toHaveBeenCalled()
  })

  it('切换到 WebUI 页签后字段由 store 渲染，保存提交表单值', async () => {
    const store = useSettingsStore()
    // WebUI tab 内容依赖 store.webui 存在（缺省显示"加载中..."），先赋镜像值
    store.webui = {
      server_listen: '0.0.0.0', server_port: 8080, token_ttl_sec: 3600,
      refresh_ttl_sec: 604800,
      jwt_secret_set: true, notify_cache_size: 100,
    }
    const saveSpy = vi.spyOn(store, 'setWebui').mockResolvedValue(true)
    const w = mount(SettingsView, { global: { stubs: sharedStubs } })
    const webuiTab = w.findAll('button').find(b => b.text() === 'WebUI')
    await webuiTab!.trigger('click')
    await w.vm.$nextTick()

    const inputs = w.findAll('input[type="number"]')
    expect((inputs[0].element as HTMLInputElement).value).toBe('3600')
    expect((inputs[1].element as HTMLInputElement).value).toBe('604800')
    expect((inputs[2].element as HTMLInputElement).value).toBe('100')

    await inputs[0].setValue('7200')
    await inputs[2].setValue('200')
    const saveBtn = w.findAll('button').find(b => b.text().includes('保存配置'))
    await saveBtn!.trigger('click')
    await flushPromises()

    expect(saveSpy).toHaveBeenCalledWith({ token_ttl_sec: 7200, refresh_ttl_sec: 604800, notify_cache_size: 200 })
  })

  // #1182：刷新令牌有效期（契约 rest §2.7：默认 604800、范围 3600–2592000）
  it('WebUI 页签渲染刷新令牌有效期控件（默认 604800、范围 3600–2592000）且仅改它即可保存', async () => {
    const store = useSettingsStore()
    store.webui = {
      server_listen: '0.0.0.0', server_port: 8080, token_ttl_sec: 3600,
      refresh_ttl_sec: 604800,
      jwt_secret_set: true, notify_cache_size: 100,
    }
    const saveSpy = vi.spyOn(store, 'setWebui').mockResolvedValue(true)
    const w = mount(SettingsView, { global: { stubs: sharedStubs } })
    const webuiTab = w.findAll('button').find(b => b.text() === 'WebUI')
    await webuiTab!.trigger('click')
    await w.vm.$nextTick()

    // 刷新令牌行紧跟在 Token 有效期行之后（数字输入下标 1）
    const refreshInput = w.findAll('input[type="number"]')[1]
    expect(refreshInput.attributes('min')).toBe('3600')
    expect(refreshInput.attributes('max')).toBe('2592000')
    expect((refreshInput.element as HTMLInputElement).value).toBe('604800')

    const refreshLabel = w.findAll('label.cfg-label').find(l => l.text().trim() === '刷新令牌有效期(秒)')
    expect(refreshLabel).toBeTruthy()
    // a11y（#233）：label for 关联到同一输入框
    expect(refreshLabel!.attributes('for')).toBe(refreshInput.attributes('id'))

    // 仅改 refresh_ttl_sec → dirty 解除保存禁用，保存 payload 带新值
    const saveBtn = w.find('[data-test="webui-save"]')
    expect(saveBtn.attributes('disabled')).toBeDefined()
    await refreshInput.setValue('86400')
    expect(saveBtn.attributes('disabled')).toBeUndefined()

    await saveBtn.trigger('click')
    await flushPromises()
    expect(saveSpy).toHaveBeenCalledWith({ token_ttl_sec: 3600, refresh_ttl_sec: 86400, notify_cache_size: 100 })
  })

  // #207 C1：无改动时保存按钮禁用且不发请求（旧实现只按 webuiSaving 禁用，能白点一次 PUT）
  describe('WebUI 保存的 dirty 判据（#207 C1）', () => {
    function seedWebui(overrides: Partial<{ token_ttl_sec: number; refresh_ttl_sec: number; notify_cache_size: number }> = {}) {
      const store = useSettingsStore()
      store.webui = {
        server_listen: '0.0.0.0', server_port: 8080, token_ttl_sec: 3600,
        refresh_ttl_sec: 604800,
        jwt_secret_set: true, notify_cache_size: 100, ...overrides,
      }
      return store
    }

    async function mountWebuiTab() {
      const w = mount(SettingsView, { global: { stubs: sharedStubs } })
      const webuiTab = w.findAll('button').find(b => b.text() === 'WebUI')
      await webuiTab!.trigger('click')
      await w.vm.$nextTick()
      return w
    }

    it('初值与镜像一致：保存按钮禁用 + 显示「无改动」，点击不发请求', async () => {
      const store = seedWebui()
      const saveSpy = vi.spyOn(store, 'setWebui').mockResolvedValue(true)
      const w = await mountWebuiTab()

      const saveBtn = w.find('[data-test="webui-save"]')
      expect(saveBtn.attributes('disabled')).toBeDefined()
      expect(w.find('[data-test="webui-save-clean"]').exists()).toBe(true)

      await saveBtn.trigger('click')
      await flushPromises()
      expect(saveSpy).not.toHaveBeenCalled()
    })

    it('改动后可保存；改回原值又回到禁用（按生效镜像比较，不是按「是否碰过输入框」）', async () => {
      const store = seedWebui()
      const saveSpy = vi.spyOn(store, 'setWebui').mockResolvedValue(true)
      const w = await mountWebuiTab()

      const input = w.findAll('input[type="number"]')[0]
      await input.setValue('7200')
      expect(w.find('[data-test="webui-save"]').attributes('disabled')).toBeUndefined()
      expect(w.find('[data-test="webui-save-clean"]').exists()).toBe(false)

      // 按**数值**比较输入与镜像：表单是字符串/数字混合态，文本形态差异（前导零、number 回写）
      // 不算改动，只有值真的不同才是 dirty
      await input.setValue('03600')
      expect(w.find('[data-test="webui-save"]').attributes('disabled')).toBeDefined()
      expect(w.find('[data-test="webui-save-clean"]').exists()).toBe(true)
      expect(saveSpy).not.toHaveBeenCalled()
    })

    it('镜像尚未到达（store.webui 为 null）时保存禁用，不凭空发请求', async () => {
      const store = useSettingsStore()
      store.webui = null
      const saveSpy = vi.spyOn(store, 'setWebui').mockResolvedValue(true)
      const w = await mountWebuiTab()

      // 加载中态没有保存按钮
      expect(w.find('[data-test="webui-save"]').exists()).toBe(false)
      expect(saveSpy).not.toHaveBeenCalled()
    })
  })
})

// ===== #1235：断线重连后的数据面恢复（ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条）=====
describe('SettingsView（#1235 重连数据面恢复）', () => {
  it('管理员 mount 后 runDataRecovery 重拉 master/webui 两个端点并更新展示', async () => {
    // 不使用前置 spy：走真实 loadMaster/loadWebui（端点为 mock），以走通恢复注册与刷新
    setActivePinia(createPinia())
    useAuthStore().user = { id: 1, username: 'admin', role: 'admin' } as never
    vi.mocked(settingsApi.getMaster).mockResolvedValue({
      single_stop_timeout_sec: 5, cleanup_max_page_count: 100,
      cleanup_max_page_age_hours: 12, meta_file_size: 2048,
    })
    vi.mocked(settingsApi.getWebui).mockResolvedValue({
      server_listen: '0.0.0.0', server_port: 8080, token_ttl_sec: 3600,
      refresh_ttl_sec: 604800, jwt_secret_set: true, notify_cache_size: 100,
    })
    const w = mount(SettingsView, { global: { stubs: sharedStubs } })
    await flushPromises()
    expect(settingsApi.getMaster).toHaveBeenCalledTimes(1)
    expect(settingsApi.getWebui).toHaveBeenCalledTimes(1)

    vi.mocked(settingsApi.getMaster).mockResolvedValue({
      single_stop_timeout_sec: 7, cleanup_max_page_count: 100,
      cleanup_max_page_age_hours: 12, meta_file_size: 2048,
    })
    vi.mocked(settingsApi.getWebui).mockResolvedValue({
      server_listen: '0.0.0.0', server_port: 8080, token_ttl_sec: 7200,
      refresh_ttl_sec: 604800, jwt_secret_set: true, notify_cache_size: 100,
    })
    await runDataRecovery()
    await flushPromises()

    expect(settingsApi.getMaster).toHaveBeenCalledTimes(2)
    expect(settingsApi.getWebui).toHaveBeenCalledTimes(2)
    expect(useSettingsStore().master?.single_stop_timeout_sec).toBe(7)
    const webuiTab = w.findAll('button').find(b => b.text().trim() === 'WebUI')!
    await webuiTab.trigger('click')
    await w.vm.$nextTick()
    expect((w.findAll('input[type="number"]')[0].element as HTMLInputElement).value).toBe('7200')
    w.unmount()
  })
})
