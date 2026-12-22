<script setup lang="ts">
/**
 * 策略管理页（#1006，契约 rest §2.14 / §4）：替换原 `/strategy` 占位页。
 *
 * 本票范围：真实列表（含 enabled=false）+ 状态文本标签 + 管理员添加/编辑元数据 /
 * 启动/停止/移除（#1007）+ 注册等待/成功/失败 + 非管理员只读。文件/日志/简介（#1008）与
 * 配置在线编辑（#1009）经「查看内容」打开的 StrategyContentViewer 提供；
 * 控制台浮窗（#1010–#1013）由独立宿主 StrategyConsoleHost 提供；本页只提供管理员入口。
 *
 * 数据源：store 的 `strategies`（REST GET /api/strategies 首次/刷新 + process_config /
 * process_status 实时镜像合并）。注册 pending 只由匹配当前 request_id 的 WS
 * `strategy_register_result` 清除；PATCH 200 只显示「已提交，等待配置生效」，
 * 生效信号是 process_config 全量镜像。启停/移除的 HTTP 200 只表示已写事件通道，
 * pending 清除与生效反馈以 WS 镜像为准（契约 rest §2.14）。
 */
import { computed, onMounted, ref, watch } from 'vue'
import Modal from '@/components/shared/Modal.vue'
import StrategyContentViewer from '@/components/strategy/StrategyContentViewer.vue'
import StrategyConsoleSettings from '@/components/strategy/StrategyConsoleSettings.vue'
import { useFieldId } from '@/composables/useFieldId'
import { strategyIdFromExe } from '@/composables/strategyIdFromExe'
import { strategyStateDisplay, strategyStateTagClass } from '@/composables/strategyState'
import { useStrategyConsole } from '@/composables/useStrategyConsole'
import { useAuthStore } from '@/stores/auth'
import { useStrategiesStore } from '@/stores/strategies'
import type {
  StrategyCreateBody,
  StrategyItem,
  StrategyPatchBody,
  StrategyRestartPolicy,
} from '@/types/api'

const auth = useAuthStore()
const store = useStrategiesStore()
const fieldId = useFieldId()
const strategyConsole = useStrategyConsole()

const isAdmin = computed(() => auth.isAdmin)
const strategies = computed(() => store.strategies)

onMounted(() => {
  void store.load()
})

function stateDisplay(item: StrategyItem) {
  return strategyStateDisplay(item.state, item.enabled, item.restart_pending)
}

function stateTagClass(item: StrategyItem): string {
  return strategyStateTagClass(stateDisplay(item).tone)
}

function kindText(item: StrategyItem): string {
  if (item.kind === 'python') return 'Python'
  if (item.kind === 'native') return '原生'
  return item.kind || '未知'
}

function pidText(pid: number): string {
  return pid > 0 ? String(pid) : '—'
}

// ===== 启停 / 移除（#1007）=====
function actionBusy(item: StrategyItem): boolean {
  return !!store.actionSubmitting[item.name] || !!store.pendingActions[item.name]
}

/**
 * 启动可用性：运行/启动/停止中、等待重启时不提供并发启动；
 * 其余（已停止 / 已退出 / 崩溃且不挂起重启）可启动。
 */
function canStart(item: StrategyItem): boolean {
  if (actionBusy(item)) return false
  if (item.state === 'Running' || item.state === 'Starting' || item.state === 'Stopping') return false
  if (item.state === 'Crashed' && item.restart_pending) return false
  return true
}

/** 停止可用性：enabled=true 才需要停止（含等待行情源中可取消、挂起重启可取消）；停止中禁用 */
function canStop(item: StrategyItem): boolean {
  if (actionBusy(item)) return false
  if (!item.enabled) return false
  return item.state !== 'Stopping'
}

/** 移除可用性：无在途动作即可（契约允许移除运行中的策略：停进程后只删配置条目） */
function canRemove(item: StrategyItem): boolean {
  return !actionBusy(item)
}

async function runStart(item: StrategyItem): Promise<void> {
  if (!isAdmin.value || !canStart(item)) return
  await store.startStrategy(item.name)
}

async function runStop(item: StrategyItem): Promise<void> {
  if (!isAdmin.value || !canStop(item)) return
  await store.stopStrategy(item.name)
}

const removeOpen = ref(false)
const removeTarget = ref<StrategyItem | null>(null)

function requestRemove(item: StrategyItem): void {
  if (!isAdmin.value || !canRemove(item)) return
  removeTarget.value = item
  removeOpen.value = true
}

function closeRemoveModal(): void {
  removeOpen.value = false
  removeTarget.value = null
}

async function confirmRemove(): Promise<void> {
  const item = removeTarget.value
  if (!item || !isAdmin.value) return
  if (!canRemove(item)) {
    closeRemoveModal()
    return
  }
  removeOpen.value = false
  removeTarget.value = null
  await store.removeStrategy(item.name)
}

// ===== 表单字段状态 =====
interface StrategyFormState {
  name: string
  exe: string
  kind: string
  md_source: string
  work_dir: string
  args: string
  env: string
  restart: string
  python: string
  config_path: string
  readme_path: string
  logs_dir: string
}

function emptyForm(): StrategyFormState {
  return {
    name: '',
    exe: '',
    kind: '',
    md_source: '',
    work_dir: '',
    args: '',
    env: '',
    restart: '',
    python: '',
    config_path: '',
    readme_path: '',
    logs_dir: '',
  }
}

function formFromItem(item: StrategyItem): StrategyFormState {
  return {
    name: item.name,
    exe: item.exe,
    kind: item.kind || 'native',
    md_source: item.md_source,
    work_dir: item.work_dir ?? '',
    args: JSON.stringify(item.args ?? [], null, 2),
    env: JSON.stringify(item.env ?? {}, null, 2),
    restart: JSON.stringify(
      item.restart ?? { enabled: false, max_attempts: 0, backoff_sec: 0 },
      null,
      2,
    ),
    python: item.python ?? '',
    config_path: item.config_path ?? '',
    readme_path: item.readme_path ?? '',
    logs_dir: item.logs_dir ?? '',
  }
}

// ===== JSON 文本域校验（提交前客户端校验形状；失败不发请求）=====
type ParseResult<T> = { ok: true; value: T } | { ok: false; error: string }

function parseJsonText(raw: string, label: string): ParseResult<unknown> {
  try {
    return { ok: true, value: JSON.parse(raw) }
  } catch (e: unknown) {
    const detail = e instanceof Error ? e.message : '解析失败'
    return { ok: false, error: `${label} 不是合法 JSON：${detail}` }
  }
}

function parseArgsField(raw: string): ParseResult<string[]> {
  const parsed = parseJsonText(raw, 'args')
  if (!parsed.ok) return parsed
  if (!Array.isArray(parsed.value) || parsed.value.some(v => typeof v !== 'string')) {
    return { ok: false, error: 'args 必须是 JSON 字符串数组（如 ["--fast"]）' }
  }
  return { ok: true, value: parsed.value as string[] }
}

function parseEnvField(raw: string, allowNull = false): ParseResult<Record<string, string | null>> {
  const parsed = parseJsonText(raw, 'env')
  if (!parsed.ok) return parsed
  const value = parsed.value
  if (value === null || typeof value !== 'object' || Array.isArray(value)) {
    return { ok: false, error: 'env 必须是 JSON 对象（如 {"KEY":"value"}）' }
  }
  const out: Record<string, string | null> = {}
  for (const [k, v] of Object.entries(value as Record<string, unknown>)) {
    if (typeof v === 'string') out[k] = v
    else if (v === null && allowNull) out[k] = null
    else return { ok: false, error: `env 的值必须是字符串（key=${k}）` }
  }
  return { ok: true, value: out }
}

function parseRestartField(raw: string): ParseResult<StrategyRestartPolicy> {
  const parsed = parseJsonText(raw, 'restart')
  if (!parsed.ok) return parsed
  const value = parsed.value
  if (value === null || typeof value !== 'object' || Array.isArray(value)) {
    return { ok: false, error: 'restart 必须是 JSON 对象' }
  }
  const o = value as Record<string, unknown>
  if (typeof o.enabled !== 'boolean') {
    return { ok: false, error: 'restart.enabled 必须是布尔值' }
  }
  if (typeof o.max_attempts !== 'number' || !Number.isInteger(o.max_attempts) || o.max_attempts < 0) {
    return { ok: false, error: 'restart.max_attempts 必须是非负整数' }
  }
  if (typeof o.backoff_sec !== 'number' || !Number.isInteger(o.backoff_sec) || o.backoff_sec < 0) {
    return { ok: false, error: 'restart.backoff_sec 必须是非负整数' }
  }
  return {
    ok: true,
    value: {
      enabled: o.enabled,
      max_attempts: o.max_attempts,
      backoff_sec: o.backoff_sec,
    },
  }
}

// ===== 添加策略 =====
const addOpen = ref(false)
const addForm = ref<StrategyFormState>(emptyForm())
const addFormError = ref<string | null>(null)
/** 本会话操作员是否手工改过策略 ID；改过后入口路径变化不再覆盖 */
const addNameManual = ref(false)

// #1063：入口路径变化时，若策略 ID 仍为自动预填态，按入口文件名去扩展名预填。
// 仅前端 UX：提交仍显式携带 name，主进程校验不因此放宽。
watch(() => addForm.value.exe, (exe) => {
  if (addNameManual.value) return
  addForm.value.name = strategyIdFromExe(exe)
})

function onAddNameInput(): void {
  addNameManual.value = true
}

const addWaiting = computed(() => store.registerPhase === 'waiting')
const addSuccess = computed(() => store.registerPhase === 'success')
const addFailed = computed(() => store.registerPhase === 'failed')
const addLocked = computed(() => store.registerSubmitting || addWaiting.value || addSuccess.value)
const addSubmitLabel = computed(() => {
  if (store.registerSubmitting) return '提交中…'
  if (addWaiting.value) return '等待结果…'
  if (addSuccess.value) return '已注册'
  if (addFailed.value) return '重试'
  return '提交注册'
})

function openAddModal(): void {
  if (!isAdmin.value) return
  store.resetRegisterState()
  addNameManual.value = false
  addForm.value = emptyForm()
  addFormError.value = null
  addOpen.value = true
}

function closeAddModal(): void {
  if (store.registerSubmitting || addWaiting.value) return
  addOpen.value = false
}

function buildCreateBody(form: StrategyFormState): ParseResult<StrategyCreateBody> {
  const name = form.name.trim()
  if (!name) return { ok: false, error: '请填写策略 ID' }
  if (name.includes('/') || name.includes('\\')) {
    return { ok: false, error: '策略 ID 不能包含路径分隔符' }
  }
  const exe = form.exe.trim()
  if (!exe) return { ok: false, error: '请填写入口路径' }
  const mdSource = form.md_source.trim()
  if (!mdSource) return { ok: false, error: '请填写行情源' }
  const kind: 'native' | 'python' = form.kind === 'python' || form.kind === 'native'
    ? form.kind
    : (exe.toLowerCase().endsWith('.py') ? 'python' : 'native')
  const python = form.python.trim()
  if (python && kind !== 'python') {
    return { ok: false, error: '仅 Python 策略可填写 Python 解释器' }
  }
  const body: StrategyCreateBody = { name, exe, kind, md_source: mdSource }
  const workDir = form.work_dir.trim()
  if (workDir) body.work_dir = workDir
  if (python) body.python = python
  const configPath = form.config_path.trim()
  if (configPath) body.config_path = configPath
  const readmePath = form.readme_path.trim()
  if (readmePath) body.readme_path = readmePath
  const logsDir = form.logs_dir.trim()
  if (logsDir) body.logs_dir = logsDir
  if (form.args.trim()) {
    const r = parseArgsField(form.args)
    if (!r.ok) return r
    body.args = r.value
  }
  if (form.env.trim()) {
    const r = parseEnvField(form.env)
    if (!r.ok) return r
    const env: Record<string, string> = {}
    for (const [k, v] of Object.entries(r.value)) {
      // 注册（全量角色）env 值只允许字符串：null 仅用于 PATCH 增量删除
      if (v === null) return { ok: false, error: `env 的值必须是字符串（key=${k}）` }
      env[k] = v
    }
    body.env = env
  }
  if (form.restart.trim()) {
    const r = parseRestartField(form.restart)
    if (!r.ok) return r
    body.restart = r.value
  }
  return { ok: true, value: body }
}

async function submitAdd(): Promise<void> {
  if (store.registerSubmitting || addWaiting.value || addSuccess.value) return
  if (addFailed.value) store.resetRegisterState()
  addFormError.value = null
  const built = buildCreateBody(addForm.value)
  if (!built.ok) {
    addFormError.value = built.error
    return
  }
  const resp = await store.registerStrategy(built.value)
  if (!resp.ok) {
    addFormError.value = resp.message ?? '策略注册请求失败'
  }
}

// ===== 编辑元数据 =====
const editOpen = ref(false)
const editTarget = ref<StrategyItem | null>(null)
const editForm = ref<StrategyFormState>(emptyForm())
const editInitial = ref<StrategyFormState>(emptyForm())
const editFormError = ref<string | null>(null)

const editLocked = computed(() => {
  const id = editTarget.value?.name
  return !!id && !!store.editSubmitting[id]
})

function openEditModal(item: StrategyItem): void {
  if (!isAdmin.value) return
  editTarget.value = item
  editForm.value = formFromItem(item)
  editInitial.value = formFromItem(item)
  editFormError.value = null
  editOpen.value = true
}

function closeEditModal(): void {
  if (editLocked.value) return
  editOpen.value = false
  editTarget.value = null
}

function buildPatch(item: StrategyItem, form: StrategyFormState): ParseResult<StrategyPatchBody> {
  const initial = formFromItem(item)
  const patch: StrategyPatchBody = {}
  const mdSource = form.md_source.trim()
  if (mdSource !== initial.md_source) {
    if (!mdSource) return { ok: false, error: '行情源不能为空' }
    patch.md_source = mdSource
  }
  const workDir = form.work_dir.trim()
  if (workDir !== initial.work_dir) {
    if (!workDir) return { ok: false, error: '工作目录不能为空' }
    patch.work_dir = workDir
  }
  for (const key of ['python', 'config_path', 'readme_path', 'logs_dir'] as const) {
    const next = form[key].trim()
    if (next === initial[key]) continue
    if (key === 'python' && next && item.kind !== 'python') {
      return { ok: false, error: '仅 Python 策略可填写 Python 解释器' }
    }
    // 可选路径 / python：空串表示清除（PATCH ProcessConfig 增量语义）
    patch[key] = next
  }
  if (form.args.trim() !== initial.args.trim()) {
    const r = parseArgsField(form.args)
    if (!r.ok) return r
    patch.args = r.value
  }
  if (form.env.trim() !== initial.env.trim()) {
    // 编辑路径允许 null：增量语义下 null 表示删除该 key（契约 process RFC 7386）。
    const r = parseEnvField(form.env, true)
    if (!r.ok) return r
    const initialEnv = item.env ?? {}
    const envPatch: Record<string, string | null> = {}
    // 增量语义：删除的 key 发 null（RFC 7386 / 契约 process）
    for (const k of Object.keys(initialEnv)) {
      if (!(k in r.value)) envPatch[k] = null
    }
    for (const [k, v] of Object.entries(r.value)) {
      if (initialEnv[k] !== v) envPatch[k] = v
    }
    if (Object.keys(envPatch).length > 0) patch.env = envPatch
  }
  if (form.restart.trim() !== initial.restart.trim()) {
    const r = parseRestartField(form.restart)
    if (!r.ok) return r
    patch.restart = r.value
  }
  if (Object.keys(patch).length === 0) {
    return { ok: false, error: '未修改任何字段' }
  }
  return { ok: true, value: patch }
}

async function submitEdit(): Promise<void> {
  const item = editTarget.value
  if (!item || editLocked.value) return
  editFormError.value = null
  const built = buildPatch(item, editForm.value)
  if (!built.ok) {
    editFormError.value = built.error
    return
  }
  const resp = await store.patchStrategy(item.name, built.value)
  if (!resp.ok) {
    editFormError.value = resp.message ?? '提交修改失败'
    return
  }
  editOpen.value = false
}

// ===== 查看内容 / 在线编辑配置（#1008 / #1009，契约 rest §2.14）=====
const contentOpen = ref(false)
// 按 name 从实时列表派生：策略状态（state / enabled / restart_pending）变化时查看器同步跟随，
// 配置编辑器的可编辑判定与禁用原因随之更新。
const contentTargetName = ref<string | null>(null)
const contentTarget = computed<StrategyItem | null>(() => {
  if (!contentTargetName.value) return null
  return strategies.value.find(item => item.name === contentTargetName.value) ?? null
})

function openContentModal(item: StrategyItem): void {
  if (!isAdmin.value) return
  contentTargetName.value = item.name
  contentOpen.value = true
}

function closeContentModal(): void {
  contentOpen.value = false
  contentTargetName.value = null
}

// ===== 策略控制台入口（#1010，契约 rest §2.14：仅管理员）=====
function openConsole(item: StrategyItem): void {
  if (!isAdmin.value) return
  strategyConsole.openStrategyConsole(item.name)
}

// ===== 保留设置入口（#1011，契约 rest §2.14：登录用户可打开只读，仅 admin 可改）=====
const consoleSettingsOpen = ref(false)

function openConsoleSettings(): void {
  consoleSettingsOpen.value = true
}

function closeConsoleSettings(): void {
  consoleSettingsOpen.value = false
}
</script>

<template>
  <div class="strategy-view">
    <div class="page-header strategy-view__header">
      <h1 class="strategy-view__title">策略管理</h1>
      <p class="strategy-view__subtitle">已注册策略列表与运行状态；添加、编辑、启停与移除仅管理员可用</p>
    </div>

    <div class="strategy-view__toolbar">
      <p v-if="!isAdmin" class="strategy-view__readonly" data-test="strategy-readonly-note">
        仅管理员可添加或编辑策略
      </p>
      <span v-else class="strategy-view__readonly">共 {{ strategies.length }} 个策略</span>
      <div class="strategy-view__actions">
        <button
          type="button"
          class="ds-btn ds-btn--secondary ds-btn--sm"
          :disabled="store.loading"
          data-test="strategy-refresh-btn"
          @click="store.load()"
        >
          {{ store.loading ? '刷新中…' : '刷新' }}
        </button>
        <button
          type="button"
          class="ds-btn ds-btn--secondary ds-btn--sm"
          data-test="strategy-console-settings-btn"
          @click="openConsoleSettings"
        >
          保留设置
        </button>
        <button
          v-if="isAdmin"
          type="button"
          class="ds-btn ds-btn--primary"
          data-test="strategy-add-btn"
          @click="openAddModal"
        >
          添加策略
        </button>
      </div>
    </div>

    <div
      v-if="store.error"
      class="ds-alert ds-alert--danger strategy-view__state"
      role="alert"
      data-test="strategy-load-error"
    >
      <span>{{ store.error }}</span>
      <button
        type="button"
        class="ds-btn ds-btn--secondary ds-btn--sm"
        data-test="strategy-retry-btn"
        @click="store.load()"
      >
        重试
      </button>
    </div>

    <div
      v-if="store.loading && !store.loaded"
      class="ds-card strategy-view__state"
      role="status"
      data-test="strategy-loading"
    >
      正在加载策略列表…
    </div>

    <div
      v-else-if="!store.error && strategies.length === 0"
      class="ds-card strategy-view__state"
      data-test="strategy-empty"
    >
      暂无已注册策略
    </div>

    <div v-if="strategies.length > 0" class="ds-card strategy-view__card">
      <table class="ds-table" data-test="strategy-table">
        <thead>
          <tr>
            <th scope="col">策略 ID</th>
            <th scope="col">类型</th>
            <th scope="col">状态</th>
            <th scope="col">PID</th>
            <th scope="col">状态说明</th>
            <th v-if="isAdmin" scope="col">操作</th>
          </tr>
        </thead>
        <tbody>
          <tr
            v-for="item in strategies"
            :key="item.name"
            data-test="strategy-row"
            :data-strategy-name="item.name"
          >
            <td data-test="strategy-name">{{ item.name }}</td>
            <td>
              <div class="strategy-view__kind">
                <span data-test="strategy-kind">{{ kindText(item) }}</span>
                <span
                  v-if="item.kind === 'python'"
                  class="ds-tag ds-tag--warning"
                  data-test="strategy-python-not-ready"
                >
                  Python SDK 未就绪
                </span>
              </div>
            </td>
            <td>
              <span
                class="ds-tag"
                :class="stateTagClass(item)"
                data-test="strategy-state"
                :data-state-key="stateDisplay(item).key"
              >
                {{ stateDisplay(item).text }}
              </span>
            </td>
            <td data-test="strategy-pid">{{ pidText(item.pid) }}</td>
            <td data-test="strategy-message">{{ item.message || '—' }}</td>
            <td v-if="isAdmin" class="strategy-view__row-actions">
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm"
                data-test="strategy-start-btn"
                :disabled="!canStart(item)"
                @click="runStart(item)"
              >
                启动
              </button>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm"
                data-test="strategy-stop-btn"
                :disabled="!canStop(item)"
                @click="runStop(item)"
              >
                停止
              </button>
              <button
                type="button"
                class="ds-btn ds-btn--danger-subtle ds-btn--sm"
                data-test="strategy-remove-btn"
                :disabled="!canRemove(item)"
                @click="requestRemove(item)"
              >
                移除
              </button>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm"
                data-test="strategy-edit-btn"
                @click="openEditModal(item)"
              >
                编辑元数据
              </button>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm"
                data-test="strategy-content-btn"
                @click="openContentModal(item)"
              >
                查看内容
              </button>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm"
                data-test="strategy-console-btn"
                @click="openConsole(item)"
              >
                控制台
              </button>
              <span
                v-if="store.editFeedback[item.name]"
                class="strategy-view__feedback"
                :class="{ 'strategy-view__feedback--effective': store.editFeedback[item.name].phase === 'effective' }"
                role="status"
                data-test="strategy-edit-feedback"
              >
                {{ store.editFeedback[item.name].message }}
              </span>
              <template v-if="store.actionFeedback[item.name]">
                <span
                  v-if="store.actionFeedback[item.name].phase !== 'failed'"
                  class="strategy-view__feedback"
                  :class="{ 'strategy-view__feedback--effective': store.actionFeedback[item.name].phase === 'effective' }"
                  role="status"
                  data-test="strategy-action-feedback"
                >
                  {{ store.actionFeedback[item.name].message }}
                </span>
                <span
                  v-else
                  class="strategy-view__feedback strategy-view__feedback--failed"
                  role="alert"
                  data-test="strategy-action-error"
                >
                  {{ store.actionFeedback[item.name].message }}
                </span>
              </template>
            </td>
          </tr>
        </tbody>
      </table>
    </div>

    <!-- ===== 添加策略 Modal ===== -->
    <Modal :open="addOpen" title="添加策略" @close="closeAddModal">
      <div class="strategy-form">
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-name')">策略 ID *</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('add-name')"
                v-model="addForm.name"
                type="text"
                placeholder="例如：stg_demo"
                :disabled="addLocked"
                @input="onAddNameInput"
              />
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-exe')">入口路径 *</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('add-exe')"
                v-model="addForm.exe"
                type="text"
                placeholder="入口二进制或 .py 的绝对路径"
                :disabled="addLocked"
              />
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-kind')">类型</label>
          <div class="strategy-form__control">
            <select
              :id="fieldId('add-kind')"
              v-model="addForm.kind"
              class="ds-select"
              :disabled="addLocked"
            >
              <option value="">自动（按入口扩展名推断）</option>
              <option value="native">原生（native）</option>
              <option value="python">Python（python）</option>
            </select>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-md-source')">行情源 *</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('add-md-source')"
                v-model="addForm.md_source"
                type="text"
                placeholder="已注册行情源名，如 dzmd_ctp"
                :disabled="addLocked"
              />
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-work-dir')">工作目录</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('add-work-dir')"
                v-model="addForm.work_dir"
                type="text"
                placeholder="缺省为入口所在目录"
                :disabled="addLocked"
              />
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-args')">启动参数</label>
          <div class="strategy-form__control">
            <textarea
              :id="fieldId('add-args')"
              v-model="addForm.args"
              class="ds-textarea"
              rows="2"
              placeholder="JSON 字符串数组，如 ['--fast']"
              :disabled="addLocked"
              :aria-describedby="fieldId('add-args-hint')"
            ></textarea>
            <p :id="fieldId('add-args-hint')" class="strategy-form__hint">
              JSON 字符串数组；留空使用默认空数组
            </p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-env')">环境变量</label>
          <div class="strategy-form__control">
            <textarea
              :id="fieldId('add-env')"
              v-model="addForm.env"
              class="ds-textarea"
              rows="2"
              placeholder="JSON 对象，如 {'KEY':'value'}"
              :disabled="addLocked"
              :aria-describedby="fieldId('add-env-hint')"
            ></textarea>
            <p :id="fieldId('add-env-hint')" class="strategy-form__hint">
              JSON 对象，值须为字符串（如 {"KEY":"value"}）；留空使用空对象
            </p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-restart')">重启策略</label>
          <div class="strategy-form__control">
            <textarea
              :id="fieldId('add-restart')"
              v-model="addForm.restart"
              class="ds-textarea"
              rows="2"
              placeholder="JSON 对象，如 {'enabled':true,'max_attempts':3,'backoff_sec':5}"
              :disabled="addLocked"
              :aria-describedby="fieldId('add-restart-hint')"
            ></textarea>
            <p :id="fieldId('add-restart-hint')" class="strategy-form__hint">
              JSON 对象，必须含 enabled（布尔）、max_attempts、backoff_sec（非负整数）；留空使用默认
            </p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-python')">Python 解释器</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('add-python')"
                v-model="addForm.python"
                type="text"
                placeholder="仅 Python 策略可填；留空表示不显式指定"
                :disabled="addLocked"
              />
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-config-path')">配置文件路径</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('add-config-path')"
                v-model="addForm.config_path"
                type="text"
                placeholder="可选；留空表示不登记"
                :disabled="addLocked"
              />
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-readme-path')">简介文件路径</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('add-readme-path')"
                v-model="addForm.readme_path"
                type="text"
                placeholder="可选；留空表示不登记"
                :disabled="addLocked"
              />
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-logs-dir')">日志目录</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('add-logs-dir')"
                v-model="addForm.logs_dir"
                type="text"
                placeholder="可选；留空表示不登记"
                :disabled="addLocked"
              />
            </div>
          </div>
        </div>

        <p
          v-if="store.registerPhase === 'waiting'"
          class="strategy-form__status"
          role="status"
          data-test="register-waiting"
        >
          已提交注册请求，等待主进程结果…
        </p>
        <p
          v-if="store.registerPhase === 'success'"
          class="strategy-form__status"
          role="status"
          data-test="register-success"
        >
          策略注册成功
        </p>
        <div
          v-if="store.registerPhase === 'failed'"
          class="ds-alert ds-alert--danger strategy-form__error"
          role="alert"
          data-test="register-failed"
        >
          注册失败：{{ store.registerError }}
        </div>
        <div
          v-if="addFormError"
          class="ds-alert ds-alert--danger strategy-form__error"
          role="alert"
          data-test="strategy-form-error"
        >
          {{ addFormError }}
        </div>
      </div>
      <template #footer>
        <button
          type="button"
          class="ds-btn ds-btn--secondary"
          :disabled="store.registerSubmitting || addWaiting"
          data-test="add-cancel"
          @click="closeAddModal"
        >
          {{ addSuccess ? '关闭' : '取消' }}
        </button>
        <button
          type="button"
          class="ds-btn ds-btn--primary"
          :disabled="addLocked"
          data-test="add-submit"
          @click="submitAdd"
        >
          <span v-if="store.registerSubmitting" class="ds-btn__spinner"></span>
          {{ addSubmitLabel }}
        </button>
      </template>
    </Modal>

    <!-- ===== 编辑元数据 Modal ===== -->
    <Modal :open="editOpen" :title="`编辑元数据: ${editTarget?.name ?? ''}`" @close="closeEditModal">
      <div v-if="editTarget" class="strategy-form">
        <p class="strategy-form__readonly-note">
          name / exe / kind 为不可修改字段（只读）；仅提交发生变化的可改字段
        </p>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-name')">策略 ID</label>
          <div class="strategy-form__control">
            <div class="ds-input is-disabled">
              <input :id="fieldId('edit-name')" :value="editForm.name" type="text" disabled />
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-exe')">入口路径</label>
          <div class="strategy-form__control">
            <div class="ds-input is-disabled">
              <input :id="fieldId('edit-exe')" :value="editForm.exe" type="text" disabled />
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-kind')">类型</label>
          <div class="strategy-form__control">
            <div class="ds-input is-disabled">
              <input :id="fieldId('edit-kind')" :value="editForm.kind" type="text" disabled />
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-md-source')">行情源 *</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('edit-md-source')"
                v-model="editForm.md_source"
                type="text"
                :disabled="editLocked"
              />
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-work-dir')">工作目录</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('edit-work-dir')"
                v-model="editForm.work_dir"
                type="text"
                :disabled="editLocked"
              />
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-args')">启动参数</label>
          <div class="strategy-form__control">
            <textarea
              :id="fieldId('edit-args')"
              v-model="editForm.args"
              class="ds-textarea"
              rows="2"
              :disabled="editLocked"
              :aria-describedby="fieldId('edit-args-hint')"
            ></textarea>
            <p :id="fieldId('edit-args-hint')" class="strategy-form__hint">
              JSON 字符串数组；修改后整体覆盖
            </p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-env')">环境变量</label>
          <div class="strategy-form__control">
            <textarea
              :id="fieldId('edit-env')"
              v-model="editForm.env"
              class="ds-textarea"
              rows="2"
              :disabled="editLocked"
              :aria-describedby="fieldId('edit-env-hint')"
            ></textarea>
            <p :id="fieldId('edit-env-hint')" class="strategy-form__hint">
              JSON 对象；删除 key 或置为 null 将清除该环境变量
            </p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-restart')">重启策略</label>
          <div class="strategy-form__control">
            <textarea
              :id="fieldId('edit-restart')"
              v-model="editForm.restart"
              class="ds-textarea"
              rows="2"
              :disabled="editLocked"
              :aria-describedby="fieldId('edit-restart-hint')"
            ></textarea>
            <p :id="fieldId('edit-restart-hint')" class="strategy-form__hint">
              JSON 对象，必须含 enabled（布尔）、max_attempts、backoff_sec（非负整数）；修改后整体覆盖
            </p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-python')">Python 解释器</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('edit-python')"
                v-model="editForm.python"
                type="text"
                :disabled="editLocked"
              />
            </div>
            <p class="strategy-form__hint">仅 Python 策略可填；留空表示清除显式解释器</p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-config-path')">配置文件路径</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('edit-config-path')"
                v-model="editForm.config_path"
                type="text"
                :disabled="editLocked"
              />
            </div>
            <p class="strategy-form__hint">留空表示清除</p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-readme-path')">简介文件路径</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('edit-readme-path')"
                v-model="editForm.readme_path"
                type="text"
                :disabled="editLocked"
              />
            </div>
            <p class="strategy-form__hint">留空表示清除</p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-logs-dir')">日志目录</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('edit-logs-dir')"
                v-model="editForm.logs_dir"
                type="text"
                :disabled="editLocked"
              />
            </div>
            <p class="strategy-form__hint">留空表示清除</p>
          </div>
        </div>

        <div
          v-if="editFormError"
          class="ds-alert ds-alert--danger strategy-form__error"
          role="alert"
          data-test="strategy-edit-error"
        >
          {{ editFormError }}
        </div>
      </div>
      <template #footer>
        <button
          type="button"
          class="ds-btn ds-btn--secondary"
          :disabled="editLocked"
          data-test="edit-cancel"
          @click="closeEditModal"
        >
          取消
        </button>
        <button
          type="button"
          class="ds-btn ds-btn--primary"
          :disabled="editLocked"
          data-test="edit-submit"
          @click="submitEdit"
        >
          <span v-if="editLocked" class="ds-btn__spinner"></span>
          {{ editLocked ? '提交中…' : '提交修改' }}
        </button>
      </template>
    </Modal>

    <!-- ===== 移除策略确认 Modal（#1007）===== -->
    <Modal :open="removeOpen" title="移除策略" @close="closeRemoveModal">
      <div v-if="removeTarget" class="strategy-form">
        <p class="strategy-form__readonly-note" data-test="strategy-remove-confirm-text">
          确定移除策略 <strong>{{ removeTarget.name }}</strong> 吗？
          将停止运行中的进程并只删除配置条目，不删除磁盘文件。
        </p>
      </div>
      <template #footer>
        <button
          type="button"
          class="ds-btn ds-btn--secondary"
          data-test="remove-cancel-btn"
          @click="closeRemoveModal"
        >
          取消
        </button>
        <button
          type="button"
          class="ds-btn ds-btn--danger"
          data-test="remove-confirm-btn"
          :disabled="removeTarget ? !canRemove(removeTarget) : true"
          @click="confirmRemove"
        >
          确认移除
        </button>
      </template>
    </Modal>

    <!-- ===== 策略控制台保留设置 Modal（#1011：登录用户只读可见，仅 admin 可改）===== -->
    <Modal
      :open="consoleSettingsOpen"
      title="策略控制台保留设置"
      @close="closeConsoleSettings"
    >
      <StrategyConsoleSettings />
    </Modal>

    <!-- ===== 策略只读内容查看 Modal（#1008）===== -->
    <StrategyContentViewer
      v-if="isAdmin"
      :strategy="contentTarget"
      :open="contentOpen"
      @close="closeContentModal"
    />
  </div>
</template>

<style scoped>
.strategy-view {
  flex: 1;
  display: flex;
  flex-direction: column;
  min-height: 0;
  max-width: 1400px;
  width: 100%;
  margin: 0 auto;
  padding: var(--spacer-32) var(--spacer-24);
  overflow-y: auto;
}

.strategy-view__header {
  margin-bottom: var(--spacer-16);
}

.strategy-view__title {
  margin: 0;
  font-size: var(--heading-xl-font-size);
  line-height: var(--heading-xl-line-height);
  font-weight: var(--heading-xl-font-weight);
  color: var(--text-default);
}

.strategy-view__subtitle {
  margin: var(--spacer-8) 0 0;
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-tertiary);
}

.strategy-view__toolbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: var(--spacer-12);
  margin-bottom: var(--spacer-16);
}

.strategy-view__actions {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
}

.strategy-view__readonly {
  margin: 0;
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.strategy-view__state {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-12);
  margin-bottom: var(--spacer-16);
  color: var(--text-secondary);
}

.strategy-view__card {
  overflow-x: auto;
}

.strategy-view__kind {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  align-items: flex-start;
}

.strategy-view__row-actions {
  white-space: normal;
}

.strategy-view__feedback {
  display: inline-block;
  margin-left: var(--spacer-8);
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.strategy-view__feedback--effective {
  color: var(--status-success-default);
}

.strategy-view__feedback--failed {
  color: var(--status-error-default);
}

.strategy-form {
  display: grid;
  gap: var(--spacer-12);
}

.strategy-form__row {
  display: grid;
  grid-template-columns: 140px minmax(0, 1fr);
  gap: var(--spacer-12);
  align-items: start;
}

.strategy-form__label {
  padding-top: var(--spacer-4);
  color: var(--text-default);
  font-size: var(--body-base-font-size);
  line-height: var(--body-base-line-height);
  font-weight: var(--font-weight-medium);
}

.strategy-form__control {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  min-width: 0;
}

.strategy-form__hint {
  margin: 0;
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-form__status {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-base-font-size);
  line-height: var(--body-base-line-height);
}

.strategy-form__error {
  margin: 0;
}

.strategy-form__readonly-note {
  margin: 0;
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

@media (max-width: 767.98px) {
  .strategy-form__row {
    grid-template-columns: minmax(0, 1fr);
    gap: var(--spacer-4);
  }
}
</style>
