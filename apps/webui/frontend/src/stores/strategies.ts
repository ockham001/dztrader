import { defineStore } from 'pinia'
import { computed, ref, watch } from 'vue'
import { strategiesApi } from '@/api/strategies'
import { registerDataRecoverySource } from '@/composables/dataRecovery'
import { isStrategyConfig } from '@/composables/processNaming'
import {
  strategyLoadErrorText,
  strategyRegisterResultText,
  strategyApiErrorText,
  strategyConsoleConfigLoadErrorText,
  strategyConsoleConfigSaveErrorText,
} from '@/composables/strategyErrors'
import { useProcessStore } from '@/stores/process'
import type {
  StrategyProcessConfig,
  ProcessStatusPayload,
  StrategyConsoleConfig,
  StrategyCreateBody,
  StrategyItem,
  StrategyPatchBody,
  StrategyRegisterResult,
} from '@/types/api'

// 策略管理领域（#1006，契约 rest §2.14 / §4、契约 webui-ws §2.3）：
// - 列表数据源：REST GET /api/strategies（首次 / 刷新快照）+ process_config / process_status
//   实时镜像（由 processStore 消费并持有）。本 store 不新建真相源：把 REST 快照与 processStore
//   镜像合并成 `strategies`（按 name 升序），WS 状态/配置变化自动反映到列表。
//   镜像即用、REST 作兜底（ADR 0096 决策 2 / 契约 webui-ws §5 第 26 条）：process_config 全量
//   镜像到达即视为就绪（loaded）并清除旧 REST 错误；镜像就绪后一次 REST 失败不得遮住镜像数据；
//   重连时由统一恢复入口补拉一次 REST 作刷新与无 WS 兜底。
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
export const STRATEGY_ACTION_TIMEOUT_MS = 10_000
export const STRATEGY_REGISTER_TIMEOUT_TEXT = '未收到主进程注册结果（超时），请刷新列表确认后重试'
export const STRATEGY_PATCH_TIMEOUT_TEXT = '等待配置生效超时，请查看消息中心通知或稍后刷新'
export const STRATEGY_START_TIMEOUT_TEXT = '等待策略启动生效超时，请查看消息中心通知或稍后刷新'
export const STRATEGY_STOP_TIMEOUT_TEXT = '等待策略停止生效超时，请查看消息中心通知或稍后刷新'
export const STRATEGY_REMOVE_TIMEOUT_TEXT = '等待策略移除完成超时，请查看消息中心通知或稍后刷新'
export const STRATEGY_START_FAILED_TEXT = '启动失败，请查看状态说明或消息中心'
export const STRATEGY_STOP_FAILED_TEXT = '停止失败，请查看状态说明或消息中心'
export const STRATEGY_REMOVE_FAILED_TEXT = '移除失败，请查看策略状态说明或消息中心'

export interface EditFeedback {
  phase: 'submitted' | 'effective' | 'failed'
  message: string
}

export type StrategyAction = 'start' | 'stop' | 'remove'

export type StrategyActionPhase = 'submitting' | 'submitted' | 'effective' | 'failed'

export interface StrategyActionFeedback {
  phase: StrategyActionPhase
  action: StrategyAction
  message: string
}

// ===== 策略控制台保留配置（#1011，契约 rest §2.14 / 契约 webui-ws §2.2）=====
export type ConsoleConfigFeedbackPhase = 'submitting' | 'pending' | 'success' | 'failed'

export interface ConsoleConfigFeedback {
  phase: ConsoleConfigFeedbackPhase
  message: string
}

/** 保留配置保存等待 WS 生效信号的超时兜底（契约 webui-ws §5 第 1 条） */
export const STRATEGY_CONSOLE_CONFIG_TIMEOUT_MS = 10_000
/** 主进程对 cleanup_interval_sec 的最小钳制值（契约 process「strategy_console 配置段」） */
export const STRATEGY_CONSOLE_CONFIG_MIN_INTERVAL_SEC = 60
export const STRATEGY_CONSOLE_CONFIG_PENDING_TEXT = '已提交，等待主进程生效…'
export const STRATEGY_CONSOLE_CONFIG_SUCCESS_TEXT = '保存成功，保留配置已生效'
export const STRATEGY_CONSOLE_CONFIG_CLAMPED_TEXT = '保存成功，保留配置已生效（清理间隔按最小 60 秒钳制）'
export const STRATEGY_CONSOLE_CONFIG_FAILED_TEXT = '保存失败，已保留原配置（主进程拒绝非法值或持久化失败，请查看消息中心通知）'
export const STRATEGY_CONSOLE_CONFIG_TIMEOUT_TEXT = '等待保留配置生效超时，请查看消息中心通知或稍后刷新'

function isPositiveInteger(value: unknown): value is number {
  return typeof value === 'number' && Number.isInteger(value) && value > 0
}

/** 保留配置形状校验（全量四字段且均为正整数；非法载荷防御性忽略，不写不清 pending） */
function isStrategyConsoleConfig(value: unknown): value is StrategyConsoleConfig {
  if (!value || typeof value !== 'object' || Array.isArray(value)) return false
  const v = value as Record<string, unknown>
  return isPositiveInteger(v.max_rows_per_strategy)
    && isPositiveInteger(v.max_age_days)
    && isPositiveInteger(v.max_total_rows)
    && isPositiveInteger(v.cleanup_interval_sec)
}

function sameConsoleConfig(a: StrategyConsoleConfig, b: StrategyConsoleConfig): boolean {
  return a.max_rows_per_strategy === b.max_rows_per_strategy
    && a.max_age_days === b.max_age_days
    && a.max_total_rows === b.max_total_rows
    && a.cleanup_interval_sec === b.cleanup_interval_sec
}

/** 提交值是否被主进程钳制后生效（仅 cleanup_interval_sec < 60 → 60，其余三字段一致） */
function isClampedConsoleConfig(submitted: StrategyConsoleConfig, effective: StrategyConsoleConfig): boolean {
  return submitted.cleanup_interval_sec < STRATEGY_CONSOLE_CONFIG_MIN_INTERVAL_SEC
    && effective.cleanup_interval_sec === STRATEGY_CONSOLE_CONFIG_MIN_INTERVAL_SEC
    && submitted.max_rows_per_strategy === effective.max_rows_per_strategy
    && submitted.max_age_days === effective.max_age_days
    && submitted.max_total_rows === effective.max_total_rows
}

const ACTION_LABEL: Record<StrategyAction, string> = {
  start: '启动',
  stop: '停止',
  remove: '移除',
}

function actionSubmittedText(action: StrategyAction): string {
  if (action === 'remove') return '已提交，等待移除完成'
  return `已提交，等待${ACTION_LABEL[action]}生效`
}

function actionEffectiveText(action: StrategyAction): string {
  if (action === 'remove') return '策略已移除'
  return `策略已${ACTION_LABEL[action]}`
}

function actionTimeoutText(action: StrategyAction): string {
  if (action === 'remove') return STRATEGY_REMOVE_TIMEOUT_TEXT
  if (action === 'start') return STRATEGY_START_TIMEOUT_TEXT
  return STRATEGY_STOP_TIMEOUT_TEXT
}

/**
 * 把 REST 快照条目与（可选的）process_config 配置、process_status 状态合并成列表条目。
 * 覆盖顺序：REST 快照 ← process_config（配置权威）← process_status（状态权威）。
 */
function buildStrategyItem(
  name: string,
  base: Partial<StrategyItem>,
  config: StrategyProcessConfig | undefined,
  status: ProcessStatusPayload | undefined,
): StrategyItem {
  // process_config 全量镜像在场时，可选字段缺省即「未登记」（不得回落到 REST 旧快照的残留值）
  const hasConfig = config !== undefined
  return {
    name,
    category: config?.category ?? base.category ?? 'strategy',
    exe: config?.exe ?? base.exe ?? '',
    kind: config?.kind ?? base.kind ?? 'native',
    md_source: config?.md_source ?? base.md_source ?? '',
    work_dir: config?.work_dir ?? base.work_dir ?? '',
    args: config ? config.args : (base.args ?? []),
    env: config ? config.env : (base.env ?? {}),
    restart: config ? config.restart : (base.restart ?? { enabled: false, max_attempts: 0, backoff_sec: 0 }),
    enabled: config?.enabled ?? base.enabled ?? false,
    python: hasConfig ? config.python : base.python,
    config_path: hasConfig ? config.config_path : base.config_path,
    readme_path: hasConfig ? config.readme_path : base.readme_path,
    logs_dir: hasConfig ? config.logs_dir : base.logs_dir,
    state: status?.state ?? base.state ?? 'Stopped',
    pid: typeof status?.pid === 'number' ? status.pid : (base.pid ?? 0),
    restart_pending: typeof status?.restart_pending === 'boolean'
      ? status.restart_pending
      : (base.restart_pending ?? false),
    message: status?.message ?? base.message ?? '',
  }
}

/** PATCH 的每个字段是否已在 process_config 镜像中体现（生效信号） */
function patchApplied(config: StrategyProcessConfig, patch: StrategyPatchBody): boolean {
  for (const key of ['md_source', 'work_dir', 'python', 'config_path', 'readme_path', 'logs_dir'] as const) {
    if (!(key in patch)) continue
    const expected = patch[key] ?? ''
    const actual = config[key] ?? ''
    if (actual !== expected) return false
  }
  if (patch.args !== undefined) {
    const actual = config.args
    if (actual.length !== patch.args.length) return false
    for (let i = 0; i < patch.args.length; i++) {
      if (actual[i] !== patch.args[i]) return false
    }
  }
  if (patch.env !== undefined) {
    const env = config.env
    for (const [k, v] of Object.entries(patch.env)) {
      if (v === null) {
        if (k in env) return false
      } else if (env[k] !== v) {
        return false
      }
    }
  }
  if (patch.restart !== undefined) {
    const r = config.restart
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
  /** REST 基线最近一次加载成功 */
  const restLoaded = ref(false)
  /** REST 基线最近一次失败文案（镜像已就绪时由 error 计算属性屏蔽，不代表列表不可用） */
  const restError = ref<string | null>(null)
  /** 页面是否请求过列表（init 判定：曾加载过） */
  const loadRequested = ref(false)

  /** process_config 全量镜像已到达（策略列表的镜像真相源就绪） */
  const mirrorReady = computed<boolean>(() => processStore.configsInitialized)
  /** 策略列表就绪：REST 已加载 或 WS 镜像已到达（ADR 0096 决策 2） */
  const loaded = computed<boolean>(() => restLoaded.value || mirrorReady.value)
  /** 列表错误：镜像就绪后清除与之矛盾的旧 REST 错误，一次 REST 失败也不遮住镜像数据 */
  const error = computed<string | null>(() => (mirrorReady.value ? null : restError.value))
  /** 数据源是否已初始化（页面加载过或镜像已到达）：重连恢复入口据此决定是否重拉 */
  const initialized = computed<boolean>(() => loadRequested.value || mirrorReady.value)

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
    loadRequested.value = true
    loading.value = true
    restError.value = null
    try {
      items.value = await strategiesApi.list()
      restLoaded.value = true
    } catch (e: unknown) {
      // 镜像已就绪时列表以镜像为准：REST 刷新失败不设置错误，不得遮住已恢复的镜像数据
      if (!mirrorReady.value) restError.value = strategyLoadErrorText(e)
    } finally {
      loading.value = false
    }
  }

  // 重连数据面恢复（ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条）：已初始化时重拉列表 REST 一次
  registerDataRecoverySource({
    id: 'strategies',
    isInitialized: () => initialized.value,
    refresh: () => load(),
  })

  // ===== 注册（POST /api/strategies + WS strategy_register_result）=====
  const registerSubmitting = ref(false)
  const registerPhase = ref<RegisterPhase>('idle')
  const registerError = ref<string | null>(null)
  /** request_id → 尚未收到结果的注册请求（仅跟踪 request_id；策略 ID 由后端派生） */
  const pendingRegisters = ref<Record<number, true>>({})
  /** 当前界面等待的 request_id（只有与它匹配的 WS 结果才清除等待态） */
  const activeRequestId = ref<number | null>(null)
  /**
   * WS 结果先于 HTTP 202 响应到达的竞态缓冲（#1077）：request_id → 结果。
   * 仅 POST 在途（`registerSubmitting`）时收录；拿到 request_id 后立即消费。
   * 上限 8 条防止无界增长；POST 失败 / resetRegisterState / 下次提交入口都会清空
   * （dzweb 重启后 request_id 会重排，不能依赖「旧条目不会被未来请求命中」）。
   */
  const earlyRegisterResults = new Map<number, StrategyRegisterResult>()
  const MAX_EARLY_REGISTER_RESULTS = 8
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
    earlyRegisterResults.clear()
    try {
      const resp = await strategiesApi.create(body)
      const requestId = resp?.request_id
      if (typeof requestId !== 'number' || !Number.isInteger(requestId) || requestId <= 0) {
        const message = '主进程未返回有效请求 ID，请重试'
        registerError.value = message
        return { ok: false, message }
      }
      pendingRegisters.value = { ...pendingRegisters.value, [requestId]: true }
      activeRequestId.value = requestId
      registerPhase.value = 'waiting'
      // #1077：WS 广播可能先于 HTTP 202 响应体到达（同一事件通道往返，实测偶发）；
      // 若结果已在在途缓冲里，直接消费，避免误判「未收到主进程注册结果」超时。
      const early = earlyRegisterResults.get(requestId)
      if (early !== undefined) {
        earlyRegisterResults.delete(requestId)
        applyRegisterResult(early)
        return { ok: true, requestId }
      }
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
      earlyRegisterResults.clear()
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
    if (!Object.prototype.hasOwnProperty.call(pendingRegisters.value, requestId)) {
      // #1077：POST 在途时 WS 结果可能先到（先于 HTTP 202 的 request_id 可知）；暂存待匹配。
      if (registerSubmitting.value) {
        earlyRegisterResults.set(requestId, payload)
        while (earlyRegisterResults.size > MAX_EARLY_REGISTER_RESULTS) {
          const oldest = earlyRegisterResults.keys().next().value
          if (oldest === undefined) break
          earlyRegisterResults.delete(oldest)
        }
      }
      return false
    }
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
    earlyRegisterResults.clear()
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
      // #1077：process_config 全量镜像可能先于 PATCH 200 响应体到达（同一事件通道往返，实测偶发）；
      // 落 pending 后立即对当前镜像对一次账，避免已生效的修改被误判超时。
      reconcilePendingEdits()
      return { ok: true }
    } catch (e: unknown) {
      return { ok: false, message: strategyApiErrorText(e) }
    } finally {
      editSubmitting.value = { ...editSubmitting.value, [id]: false }
    }
  }

  // 生效信号 = WS process_config 全量镜像出现对应期望值（不把 PATCH 200 当成功生效）
  function reconcilePendingEdits(): void {
    const configs = processStore.configs
    for (const [id, patch] of Object.entries(pendingEdits.value)) {
      const cfg = configs[id]
      if (!cfg || !isStrategyConfig(cfg)) continue
      if (!patchApplied(cfg, patch)) continue
      const nextPending = { ...pendingEdits.value }
      delete nextPending[id]
      pendingEdits.value = nextPending
      clearEditTimer(id)
      editFeedback.value = {
        ...editFeedback.value,
        [id]: { phase: 'effective', message: '配置已生效' },
      }
    }
  }

  watch(
    () => processStore.configs,
    () => {
      reconcilePendingEdits()
    },
  )

  function clearEditFeedback(id: string): void {
    const next = { ...editFeedback.value }
    delete next[id]
    editFeedback.value = next
  }

  // ===== 启动 / 停止 / 移除（POST start、POST stop、DELETE）=====
  // HTTP 200 只表示已写事件通道，不得当作生效：
  // - Start pending 清除信号：process_config 镜像 enabled=true 且 process_status 进入
  //   Starting / Running（契约 process：帧顺序先 config 后 status）；或该策略新到达的
  //   process_status 事件 StartSucceeded（成功）/ StartFailed（立即失败反馈）
  // - Stop pending 清除信号：process_config 镜像 enabled=false
  //   （另：新到达的 StopFailed 立即清 pending 并置失败反馈）
  // - Remove pending 清除信号：process_config 全量镜像中条目消失（即从 strategies 列表消失）；
  //   另：新到达的 RemoveFailed 立即清 pending 并置失败反馈（条目仍在，不当移除成功）
  // 事件只认「相对发起动作时基线已更新」的 process_status 对象（防陈旧 event 误清）。
  // 超时兜底清 pending 并给可见提示；HTTP 失败（403/404/503）立即清 pending 并展示可读原因。
  const actionSubmitting = ref<Record<string, boolean>>({})
  const actionFeedback = ref<Record<string, StrategyActionFeedback>>({})
  /** strategy id → 已提交但尚未被 WS 镜像确认的启停/移除动作 */
  const pendingActions = ref<Record<string, StrategyAction>>({})
  /** 每个策略等待动作生效的超时定时器（超时兜底；生效 / 超时 / 失败后清除） */
  const actionTimers = new Map<string, ReturnType<typeof setTimeout>>()
  /**
   * 发起动作时该策略的 process_status 对象基线。
   * 只有 `processStore.statuses[id]` 相对它是**新对象**（applyProcessStatus 覆盖写入）时，
   * 才把其中的 event 当作本次动作的响应；同一对象未更新 / 无关策略状态变化不误清。
   */
  const actionBaselines = new Map<string, ProcessStatusPayload | undefined>()

  function clearActionTimer(id: string): void {
    const timer = actionTimers.get(id)
    if (timer !== undefined) {
      clearTimeout(timer)
      actionTimers.delete(id)
    }
  }

  function setActionFeedback(
    id: string,
    action: StrategyAction,
    phase: StrategyActionPhase,
    message: string,
  ): void {
    actionFeedback.value = {
      ...actionFeedback.value,
      [id]: { phase, action, message },
    }
  }

  function finishActionEffective(id: string, action: StrategyAction): void {
    clearActionPending(id)
    setActionFeedback(id, action, 'effective', actionEffectiveText(action))
  }

  function finishActionFailed(id: string, action: StrategyAction, message: string): void {
    clearActionPending(id)
    setActionFeedback(id, action, 'failed', message)
  }

  function clearActionPending(id: string): void {
    const nextPending = { ...pendingActions.value }
    delete nextPending[id]
    pendingActions.value = nextPending
    actionBaselines.delete(id)
    clearActionTimer(id)
  }

  async function runAction(
    id: string,
    action: StrategyAction,
    request: () => Promise<unknown>,
  ): Promise<{ ok: boolean; message?: string }> {
    if (actionSubmitting.value[id] || pendingActions.value[id]) {
      return { ok: false, message: '已有操作正在处理，请稍候' }
    }
    // 在写事件通道之前记下当前 status 对象：随后到达的 process_status 才是本次动作的响应
    const baselineStatus = processStore.statuses[id]
    actionSubmitting.value = { ...actionSubmitting.value, [id]: true }
    setActionFeedback(id, action, 'submitting', `正在提交${ACTION_LABEL[action]}请求…`)
    try {
      await request()
      pendingActions.value = { ...pendingActions.value, [id]: action }
      actionBaselines.set(id, baselineStatus)
      setActionFeedback(id, action, 'submitted', actionSubmittedText(action))
      clearActionTimer(id)
      actionTimers.set(
        id,
        setTimeout(() => {
          actionTimers.delete(id)
          if (pendingActions.value[id] !== action) return
          finishActionFailed(id, action, actionTimeoutText(action))
        }, STRATEGY_ACTION_TIMEOUT_MS),
      )
      // 帧可能先于 HTTP 响应到达：挂上 pending 后立即对账一次
      reconcileActionPending()
      return { ok: true }
    } catch (e: unknown) {
      const message = strategyApiErrorText(e)
      if (pendingActions.value[id] === action) {
        clearActionPending(id)
      } else {
        clearActionTimer(id)
      }
      setActionFeedback(id, action, 'failed', message)
      return { ok: false, message }
    } finally {
      actionSubmitting.value = { ...actionSubmitting.value, [id]: false }
    }
  }

  function startStrategy(id: string): Promise<{ ok: boolean; message?: string }> {
    return runAction(id, 'start', () => strategiesApi.start(id))
  }

  function stopStrategy(id: string): Promise<{ ok: boolean; message?: string }> {
    return runAction(id, 'stop', () => strategiesApi.stop(id))
  }

  function removeStrategy(id: string): Promise<{ ok: boolean; message?: string }> {
    return runAction(id, 'remove', () => strategiesApi.remove(id))
  }

  /**
   * 用 WS 镜像对账 pending 动作（进程状态/配置镜像变化时调用）：
   * 1. 新到达的 process_status（相对发起动作时基线已更新）带 event：
   *    StartSucceeded → 生效；StartFailed / StopFailed / RemoveFailed → 立即失败并清 pending；
   * 2. 镜像出现配置/状态生效信号（Start: enabled=true + Starting/Running；Stop: enabled=false；
   *    Remove: process_config 条目消失）→ 生效并清 pending。
   */
  function reconcileActionPending(): void {
    for (const [id, action] of Object.entries(pendingActions.value)) {
      if (pendingActions.value[id] !== action) continue
      const cfg = processStore.configs[id]
      const strategyCfg = cfg && isStrategyConfig(cfg) ? cfg : undefined
      const status = processStore.statuses[id]
      const statusChanged = status !== undefined && status !== actionBaselines.get(id)
      if (statusChanged) {
        const event = status.event
        if (action === 'start' && event === 'StartFailed') {
          finishActionFailed(id, action, STRATEGY_START_FAILED_TEXT)
          continue
        }
        if (action === 'start' && event === 'StartSucceeded') {
          finishActionEffective(id, action)
          continue
        }
        if (action === 'stop' && event === 'StopFailed') {
          finishActionFailed(id, action, STRATEGY_STOP_FAILED_TEXT)
          continue
        }
        if (action === 'remove' && event === 'RemoveFailed') {
          finishActionFailed(id, action, STRATEGY_REMOVE_FAILED_TEXT)
          continue
        }
      }
      let effective = false
      if (action === 'start') {
        effective = strategyCfg?.enabled === true
          && (status?.state === 'Starting' || status?.state === 'Running')
      } else if (action === 'stop') {
        effective = strategyCfg?.enabled === false
      } else if (action === 'remove') {
        effective = processStore.configsInitialized && !(id in processStore.configs)
      }
      if (effective) finishActionEffective(id, action)
    }
  }

  // process_config 每次全量替换 ref；process_status 是对象属性写入，需要 deep watch。
  watch(
    () => processStore.configs,
    () => reconcileActionPending(),
  )
  watch(
    () => processStore.statuses,
    () => reconcileActionPending(),
    { deep: true },
  )

  // ===== 策略控制台保留配置（#1011，契约 rest §2.14 / 契约 webui-ws §2.2）=====
  // 镜像：WS strategy_console_config（含 snapshot 域 dztraderd.strategy_console_config）
  // 全量覆盖「后到覆盖先到」；GET /api/strategy-console/config 只作首屏/手动刷新基线，
  // 不替代镜像，也不清除保存 pending（pending 唯一清除信号是 WS 消息）。
  const consoleConfig = ref<StrategyConsoleConfig | null>(null)
  const consoleConfigLoading = ref(false)
  const consoleConfigLoadError = ref<string | null>(null)
  const consoleConfigSubmitting = ref(false)
  const consoleConfigPending = ref(false)
  const consoleConfigFeedback = ref<ConsoleConfigFeedback | null>(null)
  /** 已提交但尚未被 WS 镜像确认的保留配置（用于到达时比较生效值） */
  const pendingConsoleConfig = ref<StrategyConsoleConfig | null>(null)
  /** WS 镜像到达计数：用于识别「WS 先于 PUT HTTP 响应到达」的竞态并即时对账 */
  let consoleConfigArrival = 0
  let consoleConfigTimer: ReturnType<typeof setTimeout> | null = null

  function clearConsoleConfigTimer(): void {
    if (consoleConfigTimer !== null) {
      clearTimeout(consoleConfigTimer)
      consoleConfigTimer = null
    }
  }

  /**
   * 按当前生效值结算保存 pending：与提交值一致 → 成功；仅清理间隔被钳制到 60 → 成功并说明；
   * 其余不一致（主进程拒绝非法值/持久化失败后回推旧值）→ 失败并保留原配置。
   */
  function settleConsoleConfigPending(effective: StrategyConsoleConfig): void {
    const submitted = pendingConsoleConfig.value
    clearConsoleConfigTimer()
    consoleConfigPending.value = false
    pendingConsoleConfig.value = null
    if (submitted && sameConsoleConfig(submitted, effective)) {
      consoleConfigFeedback.value = { phase: 'success', message: STRATEGY_CONSOLE_CONFIG_SUCCESS_TEXT }
    } else if (submitted && isClampedConsoleConfig(submitted, effective)) {
      consoleConfigFeedback.value = { phase: 'success', message: STRATEGY_CONSOLE_CONFIG_CLAMPED_TEXT }
    } else {
      consoleConfigFeedback.value = { phase: 'failed', message: STRATEGY_CONSOLE_CONFIG_FAILED_TEXT }
    }
  }

  /**
   * WS `strategy_console_config`（及 snapshot 同域）唯一写入点：
   * - 形状非法（非对象/缺字段/非正整数）→ 防御性忽略，不写镜像、不清 pending；
   * - 合法 → 全量覆盖镜像（后到覆盖先到），并作为保存 pending 的唯一生效信号结算。
   */
  function applyConsoleConfig(payload: unknown): boolean {
    if (!isStrategyConsoleConfig(payload)) return false
    const next: StrategyConsoleConfig = {
      max_rows_per_strategy: payload.max_rows_per_strategy,
      max_age_days: payload.max_age_days,
      max_total_rows: payload.max_total_rows,
      cleanup_interval_sec: payload.cleanup_interval_sec,
    }
    consoleConfig.value = next
    consoleConfigLoadError.value = null
    consoleConfigArrival += 1
    if (consoleConfigPending.value) settleConsoleConfigPending(next)
    return true
  }

  /**
   * 读取 `GET /api/strategy-console/config` 镜像（任意已认证）：仅作首屏/刷新基线；
   * 失败（503 镜像未就绪 / 超时 / 其他）只写 loadError，绝不用 0 或默认值伪造数据，
   * 已有 WS 镜像时保留原镜像。
   */
  async function loadConsoleConfig(): Promise<void> {
    if (consoleConfigLoading.value) return
    const arrivalsBefore = consoleConfigArrival
    consoleConfigLoading.value = true
    consoleConfigLoadError.value = null
    try {
      const resp = await strategiesApi.consoleConfig()
      // 请求在途期间已有 WS 镜像到达：WS 推送更新，丢弃过期的 GET 基线（不回写旧值/旧错误）
      if (consoleConfigArrival !== arrivalsBefore) return
      if (isStrategyConsoleConfig(resp)) {
        consoleConfig.value = {
          max_rows_per_strategy: resp.max_rows_per_strategy,
          max_age_days: resp.max_age_days,
          max_total_rows: resp.max_total_rows,
          cleanup_interval_sec: resp.cleanup_interval_sec,
        }
      } else {
        consoleConfigLoadError.value = '保留配置响应格式无效'
      }
    } catch (e: unknown) {
      if (consoleConfigArrival !== arrivalsBefore) return
      consoleConfigLoadError.value = strategyConsoleConfigLoadErrorText(e)
    } finally {
      consoleConfigLoading.value = false
    }
  }

  /**
   * 保存保留配置（`PUT /api/strategy-console/config`，admin）：
   * HTTP 200 只表示已写事件通道 → 进入 pending；以 WS `strategy_console_config` 为生效信号
   * 清除 pending 并判定成功/失败；超时兜底转失败态；HTTP 失败立即清并展示可读原因。
   */
  async function saveConsoleConfig(
    body: StrategyConsoleConfig,
  ): Promise<{ ok: boolean; message?: string }> {
    if (consoleConfigPending.value || consoleConfigSubmitting.value) {
      return { ok: false, message: '正在保存保留配置，请稍候' }
    }
    const arrivalsBefore = consoleConfigArrival
    consoleConfigSubmitting.value = true
    consoleConfigFeedback.value = { phase: 'submitting', message: '正在提交保留配置…' }
    try {
      await strategiesApi.updateConsoleConfig(body)
      pendingConsoleConfig.value = { ...body }
      clearConsoleConfigTimer()
      consoleConfigPending.value = true
      consoleConfigFeedback.value = { phase: 'pending', message: STRATEGY_CONSOLE_CONFIG_PENDING_TEXT }
      consoleConfigTimer = setTimeout(() => {
        consoleConfigTimer = null
        if (!consoleConfigPending.value) return
        consoleConfigPending.value = false
        pendingConsoleConfig.value = null
        consoleConfigFeedback.value = { phase: 'failed', message: STRATEGY_CONSOLE_CONFIG_TIMEOUT_TEXT }
      }, STRATEGY_CONSOLE_CONFIG_TIMEOUT_MS)
      // WS 帧可能先于 PUT HTTP 响应到达：若等待 HTTP 期间已有 WS 到达，按当前镜像即时对账
      if (consoleConfigArrival > arrivalsBefore && consoleConfig.value) {
        settleConsoleConfigPending(consoleConfig.value)
      }
      return { ok: true }
    } catch (e: unknown) {
      const message = strategyConsoleConfigSaveErrorText(e)
      consoleConfigFeedback.value = { phase: 'failed', message }
      return { ok: false, message }
    } finally {
      consoleConfigSubmitting.value = false
    }
  }

  return {
    items,
    loading,
    loaded,
    error,
    initialized,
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
    actionSubmitting,
    actionFeedback,
    pendingActions,
    startStrategy,
    stopStrategy,
    removeStrategy,
    consoleConfig,
    consoleConfigLoading,
    consoleConfigLoadError,
    consoleConfigSubmitting,
    consoleConfigPending,
    consoleConfigFeedback,
    loadConsoleConfig,
    saveConsoleConfig,
    applyConsoleConfig,
  }
})
