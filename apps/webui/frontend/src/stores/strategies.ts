import { defineStore } from 'pinia'
import { computed, ref, watch } from 'vue'
import { strategiesApi } from '@/api/strategies'
import { isStrategyConfig } from '@/composables/processNaming'
import {
  strategyLoadErrorText,
  strategyRegisterResultText,
  strategyApiErrorText,
} from '@/composables/strategyErrors'
import { useProcessStore } from '@/stores/process'
import type {
  ProcessStatusPayload,
  StrategyCreateBody,
  StrategyItem,
  StrategyPatchBody,
  StrategyRegisterResult,
  StrategyRestartPolicy,
} from '@/types/api'

// 策略管理领域（#1006，契约 rest §2.14 / §4、契约 webui-ws §2.3）：
// - 列表数据源：REST GET /api/strategies（首次 / 刷新快照）+ process_config / process_status
//   实时镜像（由 processStore 消费并持有）。本 store 不新建真相源：把 REST 快照与 processStore
//   镜像合并成 `strategies`（按 name 升序），WS 状态/配置变化自动反映到列表。
// - 策略条目唯一判据是 process_config 的 `category === 'strategy'`（不按名称前缀）。
// - 注册 pending：POST /api/strategies 返回 202 {request_id} 仅记等待态；
//   只有匹配当前 pending request_id 的 WS strategy_register_result 才清除等待态
//   （ok=true 刷新列表；ok=false 展示失败原因并允许重试；未知/不匹配 request_id 忽略）。
// - 编辑元数据：PATCH 200 只表示已写事件通道 → 显示「已提交，等待配置生效」；
//   以 WS process_config 全量镜像中出现对应期望值作为生效信号。

export type RegisterPhase = 'idle' | 'waiting' | 'success' | 'failed'

/** 注册结果 / 配置生效等待超时（契约 webui-ws §5 第 1 条：所有请求必须有超时兜底） */
export const STRATEGY_REGISTER_TIMEOUT_MS = 10_000
export const STRATEGY_PATCH_TIMEOUT_MS = 10_000
export const STRATEGY_REGISTER_TIMEOUT_TEXT = '未收到主进程注册结果（超时），请刷新列表确认后重试'
export const STRATEGY_PATCH_TIMEOUT_TEXT = '等待配置生效超时，请查看消息中心通知或稍后刷新'

export interface EditFeedback {
  phase: 'submitted' | 'effective' | 'failed'
  message: string
}

function normalizeArgs(value: unknown): string[] {
  return Array.isArray(value) ? value.filter((v): v is string => typeof v === 'string') : []
}

function normalizeEnv(value: unknown): Record<string, string | null> {
  const out: Record<string, string | null> = {}
  if (!value || typeof value !== 'object' || Array.isArray(value)) return out
  for (const [k, v] of Object.entries(value as Record<string, unknown>)) {
    if (typeof v === 'string') out[k] = v
    else if (v === null) out[k] = null
  }
  return out
}

function normalizeRestart(value: unknown): StrategyRestartPolicy {
  if (value && typeof value === 'object' && !Array.isArray(value)) {
    const o = value as Record<string, unknown>
    return {
      enabled: o.enabled === true,
      max_attempts: typeof o.max_attempts === 'number' ? o.max_attempts : 0,
      backoff_sec: typeof o.backoff_sec === 'number' ? o.backoff_sec : 0,
    }
  }
  return { enabled: false, max_attempts: 0, backoff_sec: 0 }
}

function optionalString(value: unknown, fallback?: string): string | undefined {
  if (typeof value === 'string') return value
  return fallback
}

/**
 * 把 REST 快照条目与（可选的）process_config 配置、process_status 状态合并成列表条目。
 * 覆盖顺序：REST 快照 ← process_config（配置权威）← process_status（状态权威）。
 */
function buildStrategyItem(
  name: string,
  base: Partial<StrategyItem>,
  config: Record<string, unknown> | undefined,
  status: ProcessStatusPayload | undefined,
): StrategyItem {
  const cfg = config ?? {}
  // process_config 全量镜像在场时，可选字段缺省即「未登记」（不得回落到 REST 旧快照的残留值）
  const hasConfig = config !== undefined
  return {
    name,
    category: typeof cfg.category === 'string' ? cfg.category : (base.category ?? 'strategy'),
    exe: typeof cfg.exe === 'string' ? cfg.exe : (base.exe ?? ''),
    kind: typeof cfg.kind === 'string' ? cfg.kind : (base.kind ?? 'native'),
    md_source: typeof cfg.md_source === 'string' ? cfg.md_source : (base.md_source ?? ''),
    work_dir: typeof cfg.work_dir === 'string' ? cfg.work_dir : (base.work_dir ?? ''),
    args: cfg.args !== undefined ? normalizeArgs(cfg.args) : (base.args ?? []),
    env: cfg.env !== undefined ? normalizeEnv(cfg.env) : (base.env ?? {}),
    restart: cfg.restart !== undefined ? normalizeRestart(cfg.restart) : (base.restart ?? normalizeRestart(undefined)),
    enabled: typeof cfg.enabled === 'boolean' ? cfg.enabled : (base.enabled ?? false),
    python: hasConfig ? optionalString(cfg.python, undefined) : base.python,
    config_path: hasConfig ? optionalString(cfg.config_path, undefined) : base.config_path,
    readme_path: hasConfig ? optionalString(cfg.readme_path, undefined) : base.readme_path,
    logs_dir: hasConfig ? optionalString(cfg.logs_dir, undefined) : base.logs_dir,
    state: status?.state ?? base.state ?? 'Stopped',
    pid: typeof status?.pid === 'number' ? status.pid : (base.pid ?? 0),
    restart_pending: typeof status?.restart_pending === 'boolean'
      ? status.restart_pending
      : (base.restart_pending ?? false),
    message: status?.message ?? base.message ?? '',
  }
}

/** PATCH 的每个字段是否已在 process_config 镜像中体现（生效信号） */
function patchApplied(config: Record<string, unknown>, patch: StrategyPatchBody): boolean {
  for (const key of ['md_source', 'work_dir', 'python', 'config_path', 'readme_path', 'logs_dir'] as const) {
    if (!(key in patch)) continue
    const expected = patch[key] ?? ''
    const actual = typeof config[key] === 'string' ? config[key] : ''
    if (actual !== expected) return false
  }
  if (patch.args !== undefined) {
    if (!Array.isArray(config.args)) return false
    const actual = config.args as unknown[]
    if (actual.length !== patch.args.length) return false
    for (let i = 0; i < patch.args.length; i++) {
      if (actual[i] !== patch.args[i]) return false
    }
  }
  if (patch.env !== undefined) {
    const env = config.env && typeof config.env === 'object' && !Array.isArray(config.env)
      ? config.env as Record<string, unknown>
      : {}
    for (const [k, v] of Object.entries(patch.env)) {
      if (v === null) {
        if (k in env) return false
      } else if (env[k] !== v) {
        return false
      }
    }
  }
  if (patch.restart !== undefined) {
    const r = config.restart && typeof config.restart === 'object' && !Array.isArray(config.restart)
      ? config.restart as Record<string, unknown>
      : null
    if (!r) return false
    if (r.enabled !== patch.restart.enabled
      || r.max_attempts !== patch.restart.max_attempts
      || r.backoff_sec !== patch.restart.backoff_sec) return false
  }
  return true
}

export const useStrategiesStore = defineStore('strategies', () => {
  const processStore = useProcessStore()

  // ===== REST 列表快照 =====
  const items = ref<StrategyItem[]>([])
  const loading = ref(false)
  const loaded = ref(false)
  const error = ref<string | null>(null)

  /**
   * 合并后的策略列表（全部已注册策略，含 enabled=false，按 name 升序）。
   * REST 快照是基线；process_config / process_status 实时镜像覆盖其上。
   */
  const strategies = computed<StrategyItem[]>(() => {
    const map = new Map<string, StrategyItem>()
    for (const it of items.value) {
      if (it.category !== 'strategy') continue
      map.set(it.name, { ...it })
    }
    const configs = processStore.configs
    const statuses = processStore.statuses
    if (processStore.configsInitialized) {
      // process_config 全量镜像比 REST 快照更新：条目消失 = 策略已移除；新条目 = 刚注册
      for (const name of [...map.keys()]) {
        if (!(name in configs)) map.delete(name)
      }
      for (const [name, cfg] of Object.entries(configs)) {
        if (!isStrategyConfig(cfg)) continue
        map.set(name, buildStrategyItem(name, map.get(name) ?? {}, cfg, statuses[name]))
      }
    } else {
      for (const [name, status] of Object.entries(statuses)) {
        const base = map.get(name)
        if (base) map.set(name, buildStrategyItem(name, base, undefined, status))
      }
    }
    return [...map.values()].sort((a, b) => a.name.localeCompare(b.name))
  })

  async function load(): Promise<void> {
    loading.value = true
    error.value = null
    try {
      items.value = await strategiesApi.list()
      loaded.value = true
    } catch (e: unknown) {
      error.value = strategyLoadErrorText(e)
    } finally {
      loading.value = false
    }
  }

  // ===== 注册（POST /api/strategies + WS strategy_register_result）=====
  const registerSubmitting = ref(false)
  const registerPhase = ref<RegisterPhase>('idle')
  const registerError = ref<string | null>(null)
  /** request_id → 策略名（全部尚未收到结果的注册请求） */
  const pendingRegisters = ref<Record<number, string>>({})
  /** 当前界面等待的 request_id（只有与它匹配的 WS 结果才清除等待态） */
  const activeRequestId = ref<number | null>(null)
  /** 当前等待的注册结果超时定时器（超时兜底；结果到达 / 超时后清除） */
  let registerTimer: ReturnType<typeof setTimeout> | null = null

  function clearRegisterTimer(): void {
    if (registerTimer !== null) {
      clearTimeout(registerTimer)
      registerTimer = null
    }
  }

  async function registerStrategy(
    body: StrategyCreateBody,
  ): Promise<{ ok: boolean; requestId?: number; message?: string }> {
    if (registerSubmitting.value || registerPhase.value === 'waiting') {
      return { ok: false, message: '已有注册请求等待主进程结果，请稍候' }
    }
    registerSubmitting.value = true
    registerError.value = null
    try {
      const resp = await strategiesApi.create(body)
      const requestId = resp?.request_id
      if (typeof requestId !== 'number' || !Number.isInteger(requestId) || requestId <= 0) {
        const message = '主进程未返回有效请求 ID，请重试'
        registerError.value = message
        return { ok: false, message }
      }
      pendingRegisters.value = { ...pendingRegisters.value, [requestId]: body.name }
      activeRequestId.value = requestId
      registerPhase.value = 'waiting'
      clearRegisterTimer()
      registerTimer = setTimeout(() => {
        registerTimer = null
        if (activeRequestId.value !== requestId || registerPhase.value !== 'waiting') return
        const nextPending = { ...pendingRegisters.value }
        delete nextPending[requestId]
        pendingRegisters.value = nextPending
        activeRequestId.value = null
        registerPhase.value = 'failed'
        registerError.value = STRATEGY_REGISTER_TIMEOUT_TEXT
      }, STRATEGY_REGISTER_TIMEOUT_MS)
      return { ok: true, requestId }
    } catch (e: unknown) {
      const message = strategyApiErrorText(e)
      registerError.value = message
      return { ok: false, message }
    } finally {
      registerSubmitting.value = false
    }
  }

  /**
   * WS `strategy_register_result` 唯一入口：按 request_id 匹配 pending。
   * - 未知 request_id：忽略（返回 false，不改任何状态）。
   * - 已知但不属于当前等待的 request：移出 pending 映射但忽略其展示结果。
   * - 匹配当前等待：ok=true → 成功态 + 刷新列表；ok=false → 失败态 + 可读原因（可重试）。
   */
  function applyRegisterResult(payload: StrategyRegisterResult | null | undefined): boolean {
    if (!payload || typeof payload !== 'object') return false
    const requestId = payload.request_id
    if (typeof requestId !== 'number' || !Number.isInteger(requestId)) return false
    if (typeof payload.ok !== 'boolean') return false
    if (!Object.prototype.hasOwnProperty.call(pendingRegisters.value, requestId)) return false
    const next = { ...pendingRegisters.value }
    delete next[requestId]
    pendingRegisters.value = next
    if (activeRequestId.value !== requestId) return false
    clearRegisterTimer()
    activeRequestId.value = null
    if (payload.ok === true) {
      registerPhase.value = 'success'
      registerError.value = null
      void load()
      return true
    }
    registerPhase.value = 'failed'
    registerError.value = strategyRegisterResultText(payload)
    return true
  }

  /** 重置终态（成功/失败）反馈；等待态只能由匹配的 WS 结果清除，不在此重置 */
  function resetRegisterState(): void {
    if (registerPhase.value === 'waiting') return
    clearRegisterTimer()
    registerPhase.value = 'idle'
    registerError.value = null
    activeRequestId.value = null
  }

  // ===== 编辑元数据（PATCH /api/strategies/{id}）=====
  const editSubmitting = ref<Record<string, boolean>>({})
  const editFeedback = ref<Record<string, EditFeedback>>({})
  /** strategy id → 已提交但尚未在 process_config 镜像中生效的 patch */
  const pendingEdits = ref<Record<string, StrategyPatchBody>>({})
  /** 每个策略等待配置生效的超时定时器（超时兜底；生效 / 超时 / 失败后清除） */
  const editTimers = new Map<string, ReturnType<typeof setTimeout>>()

  function clearEditTimer(id: string): void {
    const timer = editTimers.get(id)
    if (timer !== undefined) {
      clearTimeout(timer)
      editTimers.delete(id)
    }
  }

  async function patchStrategy(
    id: string,
    patch: StrategyPatchBody,
  ): Promise<{ ok: boolean; message?: string }> {
    if (editSubmitting.value[id]) return { ok: false, message: '正在提交修改，请稍候' }
    editSubmitting.value = { ...editSubmitting.value, [id]: true }
    try {
      await strategiesApi.patch(id, patch)
      pendingEdits.value = { ...pendingEdits.value, [id]: patch }
      editFeedback.value = {
        ...editFeedback.value,
        [id]: { phase: 'submitted', message: '已提交，等待配置生效' },
      }
      clearEditTimer(id)
      editTimers.set(
        id,
        setTimeout(() => {
          editTimers.delete(id)
          if (!pendingEdits.value[id]) return
          const nextPending = { ...pendingEdits.value }
          delete nextPending[id]
          pendingEdits.value = nextPending
          editFeedback.value = {
            ...editFeedback.value,
            [id]: { phase: 'failed', message: STRATEGY_PATCH_TIMEOUT_TEXT },
          }
        }, STRATEGY_PATCH_TIMEOUT_MS),
      )
      return { ok: true }
    } catch (e: unknown) {
      return { ok: false, message: strategyApiErrorText(e) }
    } finally {
      editSubmitting.value = { ...editSubmitting.value, [id]: false }
    }
  }

  // 生效信号 = WS process_config 全量镜像出现对应期望值（不把 PATCH 200 当成功生效）
  watch(
    () => processStore.configs,
    (configs) => {
      for (const [id, patch] of Object.entries(pendingEdits.value)) {
        const cfg = configs[id]
        if (!cfg) continue
        if (!patchApplied(cfg as Record<string, unknown>, patch)) continue
        const nextPending = { ...pendingEdits.value }
        delete nextPending[id]
        pendingEdits.value = nextPending
        clearEditTimer(id)
        editFeedback.value = {
          ...editFeedback.value,
          [id]: { phase: 'effective', message: '配置已生效' },
        }
      }
    },
  )

  function clearEditFeedback(id: string): void {
    const next = { ...editFeedback.value }
    delete next[id]
    editFeedback.value = next
  }

  return {
    items,
    loading,
    loaded,
    error,
    strategies,
    load,
    registerSubmitting,
    registerPhase,
    registerError,
    pendingRegisters,
    activeRequestId,
    registerStrategy,
    applyRegisterResult,
    resetRegisterState,
    editSubmitting,
    editFeedback,
    pendingEdits,
    patchStrategy,
    clearEditFeedback,
  }
})
