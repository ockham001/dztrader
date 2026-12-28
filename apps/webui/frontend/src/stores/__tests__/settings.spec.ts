import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { setActivePinia, createPinia } from 'pinia'
import { useSettingsStore, settingsPending, EVENT_SHM_KEY, EVENT_SHM_TIMEOUT_MS } from '../settings'
import { PENDING_TIMEOUT } from '@/composables/usePending'
import { useToastStore } from '@/stores/toast'
import { settingsApi } from '@/api/settings'
import { runDataRecovery } from '@/composables/dataRecovery'

// Mock API module（settings store 的所有操作走 settingsApi）
vi.mock('@/api/settings', () => ({
  settingsApi: {
    setEventShmConfig: vi.fn(),
    getMaster: vi.fn(),
    getWebui: vi.fn(),
    setWebui: vi.fn(),
  },
}))

const validPayload = {
  page_size_mb: 32,
  preload_points: { '08:45': { pages: 1, bytes: 0 } },
  check_interval_min: 5,
  check_pages: 1,
  check_bytes: 0,
}

// settingsPending 每用例重置；超时路径会调用 useToastStore，需要 active pinia
describe('useSettingsStore', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    settingsPending.__resetForTests()
    vi.clearAllMocks()
    vi.useFakeTimers()
  })
  afterEach(() => {
    vi.useRealTimers()
  })

  describe('applyEventShmConfig', () => {
    it('合法 payload 全量写入镜像（toEqual 断言）', () => {
      const store = useSettingsStore()
      store.applyEventShmConfig(validPayload)
      expect(store.eventShmConfig).toEqual(validPayload)
    })

    it('非法 payload 逐字段校验：已有合法镜像保持不变', () => {
      const store = useSettingsStore()
      store.applyEventShmConfig(validPayload)
      // 其余字段完整，仅单个字段类型非法 → 证明逐字段校验生效（而非靠缺字段整体拒绝）
      const invalidCases: [string, unknown][] = [
        ['page_size_mb', 'x'],
        ['check_interval_min', null],
        ['check_pages', '5'],
        ['check_bytes', {}],
      ]
      for (const [field, value] of invalidCases) {
        store.applyEventShmConfig({ ...validPayload, [field]: value })
        expect(store.eventShmConfig, `field=${field}`).toEqual(validPayload)
      }
      // preload_points 缺失 / null
      const withoutPreload: Record<string, unknown> = { ...validPayload }
      delete withoutPreload.preload_points
      store.applyEventShmConfig(withoutPreload as never)
      expect(store.eventShmConfig).toEqual(validPayload)
      store.applyEventShmConfig({ ...validPayload, preload_points: null })
      expect(store.eventShmConfig).toEqual(validPayload)
    })

    it('非法 preload_points 形状（条目缺 bytes）→ 镜像不变', () => {
      const store = useSettingsStore()
      store.applyEventShmConfig(validPayload)
      store.applyEventShmConfig({
        page_size_mb: 32,
        preload_points: { '09:00': { pages: 1 } },  // 缺 bytes
        check_interval_min: 5,
        check_pages: 1,
        check_bytes: 0,
      })
      expect(store.eventShmConfig).toEqual(validPayload)
    })

    it('合法 payload 到达清 pending（用导出的 EVENT_SHM_KEY）', () => {
      const { pending } = settingsPending
      const store = useSettingsStore()
      pending[EVENT_SHM_KEY] = true
      store.applyEventShmConfig(validPayload)
      expect(pending[EVENT_SHM_KEY]).toBe(false)
    })

    it('先写合法镜像 → 再喂非法 payload → 镜像不变', () => {
      const store = useSettingsStore()
      store.applyEventShmConfig(validPayload)
      store.applyEventShmConfig({ page_size_mb: 'x' })
      store.applyEventShmConfig(null)
      expect(store.eventShmConfig).toEqual(validPayload)
    })

    it('非法 payload 不清 pending', () => {
      const { pending } = settingsPending
      const store = useSettingsStore()
      pending[EVENT_SHM_KEY] = true
      store.applyEventShmConfig({ page_size_mb: 'x', check_pages: 1 })
      expect(pending[EVENT_SHM_KEY]).toBe(true)
      expect(store.eventShmConfig).toBeNull()
    })
  })

  describe('setEventShmConfig', () => {
    it('HTTP 成功 → pending 保持 true、返回 true；合法 apply 清 pending', async () => {
      vi.mocked(settingsApi.setEventShmConfig).mockResolvedValue({ ok: true })
      const store = useSettingsStore()
      const r = await store.setEventShmConfig({ check_interval_min: 10 })
      expect(r).toBe(true)
      expect(settingsApi.setEventShmConfig).toHaveBeenCalledWith({ check_interval_min: 10 })
      // keepPendingOnSuccess 默认 true: 成功后 pending 仍挂起, 等 WS RTN (applyEventShmConfig) 清
      expect(settingsPending.pending[EVENT_SHM_KEY]).toBe(true)

      store.applyEventShmConfig(validPayload)
      expect(settingsPending.pending[EVENT_SHM_KEY]).toBe(false)
    })

    it('HTTP reject → 返回 false、pending 清 false', async () => {
      vi.mocked(settingsApi.setEventShmConfig).mockRejectedValue(new Error('503'))
      const store = useSettingsStore()
      const r = await store.setEventShmConfig({ check_interval_min: 10 })
      expect(r).toBe(false)
      expect(settingsPending.pending[EVENT_SHM_KEY]).toBe(false)
    })

    it('超时（mock api 挂起, advance 超时+1ms）→ PENDING_TIMEOUT、pending 清 false、toast 一次', async () => {
      vi.mocked(settingsApi.setEventShmConfig).mockImplementation(() => new Promise(() => {}))
      const store = useSettingsStore()
      const p = store.setEventShmConfig({ check_interval_min: 10 })
      expect(settingsPending.pending[EVENT_SHM_KEY]).toBe(true)

      await vi.advanceTimersByTimeAsync(EVENT_SHM_TIMEOUT_MS + 1)
      expect(settingsPending.pending[EVENT_SHM_KEY]).toBe(false)
      const result = await p
      expect(result).toBe(PENDING_TIMEOUT)  // 超时供调用方识别去重双 toast (§7.2)

      const toast = useToastStore()
      expect(toast.items).toHaveLength(1)
      expect(toast.items[0].level).toBe('error')
      expect(toast.items[0].message).toBe('事件通道配置下发超时')
    })

    it('防重入: 已有 pending 时返回 false 且不发重复 HTTP', async () => {
      vi.mocked(settingsApi.setEventShmConfig).mockResolvedValue({ ok: true })
      const store = useSettingsStore()
      // 首次提交 HTTP 成功, keepPendingOnSuccess 保持 pending 挂起
      const r1 = await store.setEventShmConfig({ check_interval_min: 10 })
      expect(r1).toBe(true)
      expect(settingsPending.pending[EVENT_SHM_KEY]).toBe(true)

      const r2 = await store.setEventShmConfig({ check_pages: 2 })
      expect(r2).toBe(false)
      expect(settingsApi.setEventShmConfig).toHaveBeenCalledTimes(1)
    })

    it('空 patch 幂等成功且不下发', async () => {
      const store = useSettingsStore()
      const r = await store.setEventShmConfig({})
      expect(r).toBe(true)
      expect(settingsApi.setEventShmConfig).not.toHaveBeenCalled()
      expect(settingsPending.pending[EVENT_SHM_KEY]).toBeUndefined()
    })
  })

  describe('loadMaster / loadWebui / setWebui', () => {
    const masterView = {
      single_stop_timeout_sec: 5, cleanup_max_page_count: 100, cleanup_max_page_age_hours: 12, meta_file_size: 2097152,
    }
    const webuiView = {
      server_listen: '0.0.0.0', server_port: 8080, token_ttl_sec: 3600,
      refresh_ttl_sec: 604800, jwt_secret_set: true, notify_cache_size: 100,
    }

    it('loadMaster 成功写入、失败置 null', async () => {
      vi.mocked(settingsApi.getMaster).mockResolvedValue(masterView)
      const store = useSettingsStore()
      await store.loadMaster()
      expect(store.master).toEqual(masterView)

      vi.mocked(settingsApi.getMaster).mockRejectedValue(new Error('503'))
      await store.loadMaster()
      expect(store.master).toBeNull()
    })

    it('loadWebui 成功写入、失败置 null', async () => {
      vi.mocked(settingsApi.getWebui).mockResolvedValue(webuiView)
      const store = useSettingsStore()
      await store.loadWebui()
      expect(store.webui).toEqual(webuiView)

      vi.mocked(settingsApi.getWebui).mockRejectedValue(new Error('503'))
      await store.loadWebui()
      expect(store.webui).toBeNull()
    })

    it('setWebui 成功 → 回填 getWebui、返回 true', async () => {
      vi.mocked(settingsApi.setWebui).mockResolvedValue({ ok: true })
      vi.mocked(settingsApi.getWebui).mockResolvedValue({
        ...webuiView, token_ttl_sec: 7200, refresh_ttl_sec: 1209600,
      })
      const store = useSettingsStore()
      const r = await store.setWebui({ token_ttl_sec: 7200, refresh_ttl_sec: 1209600 })
      expect(r).toBe(true)
      expect(settingsApi.setWebui).toHaveBeenCalledWith({ token_ttl_sec: 7200, refresh_ttl_sec: 1209600 })
      // 保存成功后回填镜像 (getWebui 被调)
      expect(settingsApi.getWebui).toHaveBeenCalled()
      expect(store.webui).toEqual({ ...webuiView, token_ttl_sec: 7200, refresh_ttl_sec: 1209600 })
    })

    it('setWebui PUT 成功但回填 GET 失败 → 仍返回 true、webui 置 null', async () => {
      vi.mocked(settingsApi.setWebui).mockResolvedValue({ ok: true })
      vi.mocked(settingsApi.getWebui).mockRejectedValue(new Error('503'))
      const store = useSettingsStore()
      store.webui = { ...webuiView }
      const r = await store.setWebui({ token_ttl_sec: 7200 })
      expect(r).toBe(true)  // 仅 PUT 失败判定保存失败
      expect(settingsApi.getWebui).toHaveBeenCalled()
      expect(store.webui).toBeNull()  // loadWebui 内部 catch 置 null
    })

    it('setWebui PUT 失败 → 返回 false 且不回填', async () => {
      vi.mocked(settingsApi.setWebui).mockRejectedValue(new Error('400'))
      const store = useSettingsStore()
      store.webui = { ...webuiView }
      const r = await store.setWebui({ token_ttl_sec: 7200 })
      expect(r).toBe(false)
      expect(settingsApi.getWebui).not.toHaveBeenCalled()
      expect(store.webui?.token_ttl_sec).toBe(3600)
    })
  })
})

// ===== #1235：断线重连后的数据面恢复（ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条）=====
describe('useSettingsStore #1235 重连数据面恢复', () => {
  const masterView = {
    single_stop_timeout_sec: 5, cleanup_max_page_count: 100, cleanup_max_page_age_hours: 12, meta_file_size: 2097152,
  }
  const webuiView = {
    server_listen: '0.0.0.0', server_port: 8080, token_ttl_sec: 3600,
    refresh_ttl_sec: 604800, jwt_secret_set: true, notify_cache_size: 100,
  }

  beforeEach(() => {
    setActivePinia(createPinia())
    settingsPending.__resetForTests()
    vi.clearAllMocks()
  })

  it('仅实例化不请求（未调用 load 前不算已初始化）', async () => {
    const store = useSettingsStore()
    expect(store.initialized).toBe(false)

    await runDataRecovery()

    expect(settingsApi.getMaster).not.toHaveBeenCalled()
    expect(settingsApi.getWebui).not.toHaveBeenCalled()
  })

  it('调用任一 load 后重连重拉两个端点并更新 master/webui', async () => {
    vi.mocked(settingsApi.getMaster).mockResolvedValue(masterView)
    vi.mocked(settingsApi.getWebui).mockResolvedValue(webuiView)
    const store = useSettingsStore()

    await store.loadMaster()  // 只发起一个 load 也算已初始化
    expect(store.initialized).toBe(true)
    expect(settingsApi.getMaster).toHaveBeenCalledTimes(1)
    expect(settingsApi.getWebui).not.toHaveBeenCalled()

    const nextMaster = { ...masterView, single_stop_timeout_sec: 9 }
    const nextWebui = { ...webuiView, token_ttl_sec: 7200 }
    vi.mocked(settingsApi.getMaster).mockResolvedValue(nextMaster)
    vi.mocked(settingsApi.getWebui).mockResolvedValue(nextWebui)

    await runDataRecovery()

    expect(settingsApi.getMaster).toHaveBeenCalledTimes(2)
    expect(settingsApi.getWebui).toHaveBeenCalledTimes(1)
    expect(store.master).toEqual(nextMaster)
    expect(store.webui).toEqual(nextWebui)
  })

  it('前次失败（值为 null）后重连成功恢复数据', async () => {
    vi.mocked(settingsApi.getMaster).mockRejectedValue(new Error('503'))
    vi.mocked(settingsApi.getWebui).mockRejectedValue(new Error('503'))
    const store = useSettingsStore()

    await store.loadMaster()
    await store.loadWebui()
    expect(store.master).toBeNull()
    expect(store.webui).toBeNull()
    expect(store.initialized).toBe(true)

    vi.mocked(settingsApi.getMaster).mockResolvedValue(masterView)
    vi.mocked(settingsApi.getWebui).mockResolvedValue(webuiView)

    await runDataRecovery()

    expect(store.master).toEqual(masterView)
    expect(store.webui).toEqual(webuiView)
  })
})
