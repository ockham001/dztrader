<script setup lang="ts">
/**
 * 策略管理页（#1006，契约 rest §2.14 / §4）：替换原 `/strategy` 占位页。
 *
 * 本票范围：真实列表（含 enabled=false）+ 状态文本标签 + 管理员添加/编辑元数据 /
 * 启动/停止/移除（#1007）+ 注册等待/失败（匹配 request_id 的 ok=true 到达即关闭弹窗并重置）
 * + 非管理员只读。「查看内容」打开的旧 520px Modal 已在 #1313 退役：原四个入口改为
 * App 顶层非模态浮窗「策略文件工作区」（独立宿主 StrategyFileHost + 入口状态
 * `useStrategyFileWorkspace`），本页只负责管理员入口；控制台浮窗（#1010–#1013）由独立
 * 宿主 StrategyConsoleHost 提供。
 *
 * 数据源：store 的 `strategies`（REST GET /api/strategies 首次/刷新 + process_config /
 * process_status 实时镜像合并）。注册 pending 只由匹配当前 request_id 的 WS
 * `strategy_register_result` 清除，ok=true 到达即关闭「添加策略」弹窗并重置表单与注册态
 * （不展示成功文案、不弹成功 toast）；PATCH 200 只显示「已提交，等待配置生效」，
 * 生效信号是 process_config 全量镜像。启停/移除的 HTTP 200 只表示已写事件通道，
 * pending 清除与生效反馈以 WS 镜像为准（契约 rest §2.14）。
 */
import { computed, onMounted, ref, watch } from 'vue'
import Modal from '@/components/shared/Modal.vue'
import Icon from '@/components/shared/Icon.vue'
import ColumnResizeHandle from '@/components/shared/ColumnResizeHandle.vue'
import TableTextCell from '@/components/shared/TableTextCell.vue'
import PathPicker from '@/components/strategy/PathPicker.vue'
import StrategyConsoleSettings from '@/components/strategy/StrategyConsoleSettings.vue'
import {
  COLUMN_WIDTH_OVERRIDE_MAX,
  COLUMN_WIDTH_OVERRIDE_MIN,
  NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
  NATIVE_TABLE_HEADER_FONT,
} from '@/composables/columnWidthEngine'
import { useFieldId } from '@/composables/useFieldId'
import { isStrategyConfig } from '@/composables/processNaming'
import { strategyStateDisplay, strategyStateTagClass } from '@/composables/strategyState'
import { useNativeTableColumnWidths } from '@/composables/useNativeTableColumnWidths'
import type { NativeTableColumn } from '@/composables/useNativeTableColumnWidths'
import { useStrategyConsole } from '@/composables/useStrategyConsole'
import { openStrategyFileWorkspace } from '@/composables/useStrategyFileWorkspace'
import { useAuthStore } from '@/stores/auth'
import { useProcessStore } from '@/stores/process'
import { useStrategiesStore } from '@/stores/strategies'
import type {
  StrategyCreateBody,
  StrategyItem,
  StrategyPatchBody,
  StrategyRestartPolicy,
} from '@/types/api'

const auth = useAuthStore()
const store = useStrategiesStore()
const processStore = useProcessStore()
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
  if (item.kind === 'python') return 'Python 脚本'
  if (item.kind === 'native') return '二进制可执行文件'
  return item.kind || '未知'
}

function pidText(pid: number): string {
  return pid > 0 ? String(pid) : '—'
}

// ===== 原生表格列宽（#1179 / ADR 0095）=====
const NAME_COLUMN: NativeTableColumn = { key: 'name', label: '策略ID', kind: 'code' }
// 类型列在 Python 行第二行渲染「Python SDK 未就绪」`.ds-tag`（约 130px）；
// 状态列渲染状态 `.ds-tag`，最长「启动中（等待行情源）」约 142px。显式 minWidth 是唯一列最小宽
// 来源（列类型不参与宽度），保证标签不被裁剪：类型 140 / 状态 148。
const KIND_COLUMN: NativeTableColumn = { key: 'kind', label: '类型', kind: 'text', minWidth: 140 }
const STATE_COLUMN: NativeTableColumn = { key: 'state', label: '状态', kind: 'text', minWidth: 148 }
const PID_COLUMN: NativeTableColumn = { key: 'pid', label: 'PID', kind: 'integer' }
const MESSAGE_COLUMN: NativeTableColumn = { key: 'message', label: '状态说明', kind: 'text' }
const ACTIONS_COLUMN: NativeTableColumn = { key: 'actions', label: '操作', kind: 'text', fixedWidth: 420 }

/** 列顺序与表体一致：非管理员不含「操作」列（固定宽工具列） */
const strategyColumns = computed<readonly NativeTableColumn[]>(() => (
  isAdmin.value
    ? [NAME_COLUMN, KIND_COLUMN, STATE_COLUMN, PID_COLUMN, MESSAGE_COLUMN, ACTIONS_COLUMN]
    : [NAME_COLUMN, KIND_COLUMN, STATE_COLUMN, PID_COLUMN, MESSAGE_COLUMN]
))

function strategyCellText(item: StrategyItem, column: NativeTableColumn): string | readonly string[] {
  switch (column.key) {
    case 'name': return item.name
    case 'kind': return item.kind === 'python' ? [kindText(item), 'Python SDK 未就绪'] : kindText(item)
    case 'state': return stateDisplay(item).text
    case 'pid': return pidText(item.pid)
    case 'message': return item.message || '—'
    default: return ''
  }
}

const columnWidths = useNativeTableColumnWidths<NativeTableColumn, StrategyItem>({
  pageId: 'strategy:list',
  columns: strategyColumns,
  loadedRows: () => strategies.value,
  cellText: strategyCellText,
  headerFont: NATIVE_TABLE_HEADER_FONT,
  horizontalPadding: NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
})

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
  exe: string
  md_source: string
  work_dir: string
  args: string
  env: string
  restart_enabled: boolean
  restart_max_attempts: number | string
  restart_backoff_sec: number | string
  python: string
  config_path: string
  readme_path: string
  logs_dir: string
}

const DEFAULT_RESTART_MAX_ATTEMPTS = 3
const DEFAULT_RESTART_BACKOFF_SEC = 5

function emptyForm(): StrategyFormState {
  return {
    exe: '',
    md_source: '',
    work_dir: '',
    args: '',
    env: '',
    restart_enabled: false,
    restart_max_attempts: DEFAULT_RESTART_MAX_ATTEMPTS,
    restart_backoff_sec: DEFAULT_RESTART_BACKOFF_SEC,
    python: '',
    config_path: '',
    readme_path: '',
    logs_dir: '',
  }
}

function formFromItem(item: StrategyItem): StrategyFormState {
  return {
    exe: item.exe,
    md_source: item.md_source,
    work_dir: item.work_dir ?? '',
    args: JSON.stringify(item.args ?? [], null, 2),
    env: JSON.stringify(item.env ?? {}, null, 2),
    restart_enabled: item.restart?.enabled ?? false,
    restart_max_attempts: item.restart?.max_attempts ?? DEFAULT_RESTART_MAX_ATTEMPTS,
    restart_backoff_sec: item.restart?.backoff_sec ?? DEFAULT_RESTART_BACKOFF_SEC,
    python: item.python ?? '',
    config_path: item.config_path ?? '',
    readme_path: item.readme_path ?? '',
    logs_dir: item.logs_dir ?? '',
  }
}

// ===== 已注册行情源下拉（契约 rest §2.14 / DESIGN Strategy management form）=====
interface MdSourceOption {
  name: string
  running: boolean
}

const MD_SOURCE_WAIT_WARNING = '已登记但未运行，启动策略后将等待其就绪'

/**
 * 已注册行情源 = process_config 镜像中以 `dzmd_` 开头且非策略条目的条目（与后端
 * md_source_registered 预检同口径），按 name 升序；仅 state=Running 视为运行中。
 */
const mdSourceOptions = computed<MdSourceOption[]>(() => {
  const options: MdSourceOption[] = []
  for (const [name, config] of Object.entries(processStore.configs)) {
    if (!name.startsWith('dzmd_') || isStrategyConfig(config)) continue
    options.push({ name, running: processStore.statuses[name]?.state === 'Running' })
  }
  options.sort((a, b) => (a.name < b.name ? -1 : a.name > b.name ? 1 : 0))
  return options
})
// process_config 快照尚未到达时不得把「尚未加载」误报成「暂无已注册行情源」或「未注册旧值」
const mdSourcesReady = computed(() => processStore.configsInitialized)

// ===== Python 解释器条件显示（仅入口扩展名 .py，大小写不敏感）=====
function isPythonEntryPath(exe: string): boolean {
  return exe.trim().toLowerCase().endsWith('.py')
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

/** 非负整数解析：数字输入框清空得到空串、小数/负数/非数字一律视为非法（不把空串当 0） */
function parseNonNegativeInt(raw: number | string): number | null {
  const text = typeof raw === 'number' ? String(raw) : raw.trim()
  if (!/^\d+$/.test(text)) return null
  const value = Number(text)
  return Number.isSafeInteger(value) ? value : null
}

/** 重启策略标准控件校验：两数字框始终为非负整数；开启自动重启时 max_attempts 必须 ≥ 1 */
function parseRestartFields(form: StrategyFormState): ParseResult<StrategyRestartPolicy> {
  const maxAttempts = parseNonNegativeInt(form.restart_max_attempts)
  if (maxAttempts === null) {
    return { ok: false, error: '最大重启次数必须是非负整数' }
  }
  const backoffSec = parseNonNegativeInt(form.restart_backoff_sec)
  if (backoffSec === null) {
    return { ok: false, error: '退避基数（秒）必须是非负整数' }
  }
  if (form.restart_enabled && maxAttempts < 1) {
    return { ok: false, error: '开启自动重启时最大重启次数必须至少为 1' }
  }
  return {
    ok: true,
    value: {
      enabled: form.restart_enabled,
      max_attempts: maxAttempts,
      backoff_sec: backoffSec,
    },
  }
}

// ===== 添加策略 =====
const addOpen = ref(false)
const addForm = ref<StrategyFormState>(emptyForm())
const addFormError = ref<string | null>(null)

const addIsPython = computed(() => isPythonEntryPath(addForm.value.exe))
// 入口从 .py 切回原生时清空已填解释器（提交时也会按扩展名忽略）
watch(addIsPython, (isPython) => {
  if (!isPython) addForm.value.python = ''
})

const addMdSourceWarning = computed(() => {
  const src = addForm.value.md_source
  if (!src) return ''
  const option = mdSourceOptions.value.find(o => o.name === src)
  return option && !option.running ? MD_SOURCE_WAIT_WARNING : ''
})

const addWaiting = computed(() => store.registerPhase === 'waiting')
const addFailed = computed(() => store.registerPhase === 'failed')
const addLocked = computed(() => store.registerSubmitting || addWaiting.value)
const addSubmitLabel = computed(() => {
  if (store.registerSubmitting) return '提交中…'
  if (addWaiting.value) return '等待结果…'
  if (addFailed.value) return '重试'
  return '提交注册'
})

function openAddModal(): void {
  if (!isAdmin.value) return
  store.resetRegisterState()
  addForm.value = emptyForm()
  addFormError.value = null
  addOpen.value = true
}

function closeAddModal(): void {
  if (store.registerSubmitting || addWaiting.value) return
  addOpen.value = false
}

/**
 * 成功即关（#1172，契约 rest §2.14 / §4、契约 webui-ws §2.3）：匹配当前 request_id 的
 * WS `strategy_register_result{ok:true}` 到达后，store 置 `success` 的同一时刻关闭「添加策略」
 * 弹窗、清空表单并重置注册态（下次打开为空表单）；不展示弹窗内成功文案、不弹成功 toast
 * （列表刷新由 store 的 load() 与随后 process_config / process_status 推送完成）。
 * 不匹配 / 迟到的 request_id 在 store 内被忽略，不会触发这里的迁移。
 */
watch(
  () => store.registerPhase,
  (phase) => {
    if (phase !== 'success') return
    addOpen.value = false
    addForm.value = emptyForm()
    addFormError.value = null
    store.resetRegisterState()
  },
  { flush: 'sync' },
)

function buildCreateBody(form: StrategyFormState): ParseResult<StrategyCreateBody> {
  const exe = form.exe.trim()
  if (!exe) return { ok: false, error: '请填写入口路径' }
  const mdSource = form.md_source.trim()
  if (!mdSource) return { ok: false, error: '请选择已注册行情源' }
  const python = isPythonEntryPath(exe) ? form.python.trim() : ''
  const body: StrategyCreateBody = { exe, md_source: mdSource }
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
  // 提交始终显式携带完整 restart 三元组（即使关闭自动重启也带保留值）
  const restart = parseRestartFields(form)
  if (!restart.ok) return restart
  body.restart = restart.value
  return { ok: true, value: body }
}

async function submitAdd(): Promise<void> {
  if (store.registerSubmitting || addWaiting.value) return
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

// 编辑弹窗：当前值若不在已注册列表，保留为带「（未注册）」标注的选项（即使切换后也可选回）
const editLegacyMdSource = computed(() => {
  const src = editTarget.value?.md_source ?? ''
  if (!src) return ''
  return mdSourceOptions.value.some(o => o.name === src) ? '' : src
})

const editMdSourceOptions = computed<Array<MdSourceOption & { legacy: boolean }>>(() => {
  const options = mdSourceOptions.value.map(o => ({ ...o, legacy: false }))
  if (editLegacyMdSource.value && !options.some(o => o.name === editLegacyMdSource.value)) {
    options.unshift({ name: editLegacyMdSource.value, running: false, legacy: true })
  }
  return options
})

const editMdSourceWarning = computed(() => {
  const src = editForm.value.md_source
  if (!src || !mdSourcesReady.value) return ''
  if (editLegacyMdSource.value && src === editLegacyMdSource.value) {
    return `当前行情源 ${src} 未注册：保留当前值不修改则不变更；启动策略前请改选已注册行情源`
  }
  const option = mdSourceOptions.value.find(o => o.name === src)
  return option && !option.running ? MD_SOURCE_WAIT_WARNING : ''
})

function editMdSourceOptionText(option: MdSourceOption & { legacy: boolean }): string {
  const state = !mdSourcesReady.value
    ? '加载中'
    : option.legacy ? '未注册' : option.running ? '运行中' : '未运行'
  return `${option.name}（${state}）`
}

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
  // 重启策略仅在三元组变化时校验并整体覆盖下发（未改动的旧条目不被无关字段编辑阻塞）
  const restartChanged = form.restart_enabled !== initial.restart_enabled
    || String(form.restart_max_attempts).trim() !== String(initial.restart_max_attempts)
    || String(form.restart_backoff_sec).trim() !== String(initial.restart_backoff_sec)
  if (restartChanged) {
    const r = parseRestartFields(form)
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

// ===== 查看内容：策略文件工作区入口（#1313，契约 rest §2.14；旧 Modal 退役）=====
function openContentWorkspace(item: StrategyItem): void {
  if (!isAdmin.value) return
  openStrategyFileWorkspace(item.name)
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

// ===== 路径字段浏览（#1379，契约 rest §2.14「路径浏览」/ §4「路径选择器与路径字段浏览」；ADR 0102）=====
// 添加 / 编辑表单的 6 个路径字段各带「浏览」按钮：入口 / Python / 配置 / 简介选文件，
// 工作目录 / 日志目录选目录；选择器只 emit `select` 回填对应输入框（不自动提交、仍可手改），
// 编辑态入口路径只读、其浏览按钮随字段禁用并给可见原因。
type PathPickerTarget = 'add' | 'edit'
type PathPickerField = 'exe' | 'work_dir' | 'python' | 'config_path' | 'readme_path' | 'logs_dir'

const pathPickerOpen = ref(false)
const pathPickerTarget = ref<PathPickerTarget | null>(null)
const pathPickerField = ref<PathPickerField | null>(null)
const pathPickerMode = ref<'file' | 'dir'>('file')
const EDIT_EXE_BROWSE_REASON = '编辑态入口路径不可修改'

const pathPickerInitialPath = computed(() => {
  const field = pathPickerField.value
  if (field === null) return ''
  if (pathPickerTarget.value === 'add') return addForm.value[field]
  if (pathPickerTarget.value === 'edit') return editForm.value[field]
  return ''
})

function openPathPicker(
  target: PathPickerTarget,
  field: PathPickerField,
  mode: 'file' | 'dir',
): void {
  // 被锁定（提交中 / 等待态）的表单不打开选择器；编辑态入口路径只读不可改
  if (target === 'add') {
    if (addLocked.value) return
  } else if (editLocked.value) {
    return
  }
  if (target === 'edit' && field === 'exe') return
  pathPickerTarget.value = target
  pathPickerField.value = field
  pathPickerMode.value = mode
  pathPickerOpen.value = true
}

function closePathPicker(): void {
  pathPickerOpen.value = false
  pathPickerTarget.value = null
  pathPickerField.value = null
}

/** 选择器选中只回填对应输入框（不自动提交；输入框仍可手改）；关闭由 close 事件驱动 */
function onPathPicked(path: string): void {
  const field = pathPickerField.value
  if (field === null) return
  if (pathPickerTarget.value === 'add') {
    addForm.value[field] = path
  } else if (pathPickerTarget.value === 'edit') {
    editForm.value[field] = path
  }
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
      <table class="ds-table strategy-view__table" data-test="strategy-table">
        <thead>
          <tr>
            <th scope="col" :style="columnWidths.columnWidthStyle(NAME_COLUMN)">
              <TableTextCell
                :width="columnWidths.columnWidthOf(NAME_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ NAME_COLUMN.label }}</TableTextCell>
              <ColumnResizeHandle
                v-if="columnWidths.isColumnResizable(NAME_COLUMN)"
                :label="NAME_COLUMN.label"
                :width="columnWidths.columnWidthOf(NAME_COLUMN)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                test-id="strategy-resize-name"
                @start="columnWidths.startResize($event, NAME_COLUMN)"
                @nudge="columnWidths.nudgeWidth($event, NAME_COLUMN)"
                @reset="columnWidths.resetColumnWidth(NAME_COLUMN)"
              />
            </th>
            <th scope="col" :style="columnWidths.columnWidthStyle(KIND_COLUMN)">
              <TableTextCell
                :width="columnWidths.columnWidthOf(KIND_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ KIND_COLUMN.label }}</TableTextCell>
              <ColumnResizeHandle
                v-if="columnWidths.isColumnResizable(KIND_COLUMN)"
                :label="KIND_COLUMN.label"
                :width="columnWidths.columnWidthOf(KIND_COLUMN)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                test-id="strategy-resize-kind"
                @start="columnWidths.startResize($event, KIND_COLUMN)"
                @nudge="columnWidths.nudgeWidth($event, KIND_COLUMN)"
                @reset="columnWidths.resetColumnWidth(KIND_COLUMN)"
              />
            </th>
            <th scope="col" :style="columnWidths.columnWidthStyle(STATE_COLUMN)">
              <TableTextCell
                :width="columnWidths.columnWidthOf(STATE_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ STATE_COLUMN.label }}</TableTextCell>
              <ColumnResizeHandle
                v-if="columnWidths.isColumnResizable(STATE_COLUMN)"
                :label="STATE_COLUMN.label"
                :width="columnWidths.columnWidthOf(STATE_COLUMN)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                test-id="strategy-resize-state"
                @start="columnWidths.startResize($event, STATE_COLUMN)"
                @nudge="columnWidths.nudgeWidth($event, STATE_COLUMN)"
                @reset="columnWidths.resetColumnWidth(STATE_COLUMN)"
              />
            </th>
            <th scope="col" :style="columnWidths.columnWidthStyle(PID_COLUMN)">
              <TableTextCell
                :width="columnWidths.columnWidthOf(PID_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ PID_COLUMN.label }}</TableTextCell>
              <ColumnResizeHandle
                v-if="columnWidths.isColumnResizable(PID_COLUMN)"
                :label="PID_COLUMN.label"
                :width="columnWidths.columnWidthOf(PID_COLUMN)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                test-id="strategy-resize-pid"
                @start="columnWidths.startResize($event, PID_COLUMN)"
                @nudge="columnWidths.nudgeWidth($event, PID_COLUMN)"
                @reset="columnWidths.resetColumnWidth(PID_COLUMN)"
              />
            </th>
            <th scope="col" :style="columnWidths.columnWidthStyle(MESSAGE_COLUMN)">
              <TableTextCell
                :width="columnWidths.columnWidthOf(MESSAGE_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ MESSAGE_COLUMN.label }}</TableTextCell>
              <ColumnResizeHandle
                v-if="columnWidths.isColumnResizable(MESSAGE_COLUMN)"
                :label="MESSAGE_COLUMN.label"
                :width="columnWidths.columnWidthOf(MESSAGE_COLUMN)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                test-id="strategy-resize-message"
                @start="columnWidths.startResize($event, MESSAGE_COLUMN)"
                @nudge="columnWidths.nudgeWidth($event, MESSAGE_COLUMN)"
                @reset="columnWidths.resetColumnWidth(MESSAGE_COLUMN)"
              />
            </th>
            <th v-if="isAdmin" scope="col" :style="columnWidths.columnWidthStyle(ACTIONS_COLUMN)">操作</th>
          </tr>
        </thead>
        <tbody>
          <tr
            v-for="item in strategies"
            :key="item.name"
            data-test="strategy-row"
            :data-strategy-name="item.name"
          >
            <td
              data-test="strategy-name"
              :style="columnWidths.columnWidthStyle(NAME_COLUMN)"
              :title="columnWidths.cellTitle(item.name, NAME_COLUMN)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(NAME_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ item.name }}</TableTextCell>
            </td>
            <td
              :style="columnWidths.columnWidthStyle(KIND_COLUMN)"
              :title="columnWidths.cellTitle(strategyCellText(item, KIND_COLUMN), KIND_COLUMN)"
            >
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
            <td
              :style="columnWidths.columnWidthStyle(STATE_COLUMN)"
              :title="columnWidths.cellTitle(stateDisplay(item).text, STATE_COLUMN)"
            >
              <span
                class="ds-tag"
                :class="stateTagClass(item)"
                data-test="strategy-state"
                :data-state-key="stateDisplay(item).key"
              >
                {{ stateDisplay(item).text }}
              </span>
            </td>
            <td
              data-test="strategy-pid"
              :style="columnWidths.columnWidthStyle(PID_COLUMN)"
              :title="columnWidths.cellTitle(pidText(item.pid), PID_COLUMN)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(PID_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ pidText(item.pid) }}</TableTextCell>
            </td>
            <td
              data-test="strategy-message"
              :style="columnWidths.columnWidthStyle(MESSAGE_COLUMN)"
              :title="columnWidths.cellTitle(item.message || '—', MESSAGE_COLUMN)"
            >
              <TableTextCell
                :width="columnWidths.columnWidthOf(MESSAGE_COLUMN)"
                :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
              >{{ item.message || '—' }}</TableTextCell>
            </td>
            <td v-if="isAdmin" class="strategy-view__row-actions" :style="columnWidths.columnWidthStyle(ACTIONS_COLUMN)">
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
                @click="openContentWorkspace(item)"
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
        <p class="strategy-form__readonly-note" data-test="add-derived-note">
          策略 ID 与类型由入口文件名自动解析
        </p>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-exe')">入口路径 *</label>
          <div class="strategy-form__control">
            <div class="strategy-form__path">
              <div class="ds-input strategy-form__input">
                <input
                  :id="fieldId('add-exe')"
                  v-model="addForm.exe"
                  type="text"
                  placeholder="入口二进制或 .py 的绝对路径"
                  :disabled="addLocked"
                />
              </div>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm strategy-form__browse"
                :disabled="addLocked"
                data-test="add-exe-browse"
                aria-label="浏览入口路径"
                @click="openPathPicker('add', 'exe', 'file')"
              >
                浏览
              </button>
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-md-source')">行情源 *</label>
          <div class="strategy-form__control">
            <div class="ds-select-wrap">
              <select
                :id="fieldId('add-md-source')"
                v-model="addForm.md_source"
                class="ds-select"
                :disabled="addLocked"
                data-test="add-md-source-select"
              >
                <option value="" disabled>请选择已注册行情源</option>
                <option v-for="option in mdSourceOptions" :key="option.name" :value="option.name">
                  {{ option.name }}（{{ option.running ? '运行中' : '未运行' }}）
                </option>
              </select>
              <Icon name="chevron_down_large" :size="16" class="ds-select__icon" />
            </div>
            <p
              v-if="!mdSourcesReady"
              class="strategy-form__hint"
              role="status"
              data-test="add-md-source-loading"
            >
              正在加载已注册行情源…
            </p>
            <p
              v-else-if="mdSourceOptions.length === 0"
              class="strategy-form__hint"
              data-test="add-md-source-empty"
            >
              暂无已注册行情源，请先在行情源管理页添加
            </p>
            <p
              v-if="addMdSourceWarning"
              class="strategy-form__hint strategy-form__hint--warning"
              role="status"
              data-test="add-md-source-warning"
            >
              {{ addMdSourceWarning }}
            </p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-work-dir')">工作目录</label>
          <div class="strategy-form__control">
            <div class="strategy-form__path">
              <div class="ds-input strategy-form__input">
                <input
                  :id="fieldId('add-work-dir')"
                  v-model="addForm.work_dir"
                  type="text"
                  placeholder="缺省为入口所在目录"
                  :disabled="addLocked"
                />
              </div>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm strategy-form__browse"
                :disabled="addLocked"
                data-test="add-work-dir-browse"
                aria-label="浏览工作目录"
                @click="openPathPicker('add', 'work_dir', 'dir')"
              >
                浏览
              </button>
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
          <span class="strategy-form__label">重启策略</span>
          <div class="strategy-form__control">
            <label class="ds-check" :for="fieldId('add-restart-enabled')">
              <input
                :id="fieldId('add-restart-enabled')"
                v-model="addForm.restart_enabled"
                type="checkbox"
                :disabled="addLocked"
                data-test="add-restart-enabled"
              />
              <span class="ds-check__box"></span>
              <span>崩溃后自动重启</span>
            </label>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-restart-max-attempts')">最大重启次数</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('add-restart-max-attempts')"
                v-model="addForm.restart_max_attempts"
                type="number"
                :min="addForm.restart_enabled ? 1 : 0"
                step="1"
                :disabled="addLocked || !addForm.restart_enabled"
                data-test="add-restart-max-attempts"
                :aria-describedby="fieldId('add-restart-max-attempts-hint')"
              />
            </div>
            <p :id="fieldId('add-restart-max-attempts-hint')" class="strategy-form__hint">
              开启时至少 1 次；关闭时禁用但保留当前输入值
            </p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-restart-backoff-sec')">退避基数（秒）</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('add-restart-backoff-sec')"
                v-model="addForm.restart_backoff_sec"
                type="number"
                min="0"
                step="1"
                :disabled="addLocked || !addForm.restart_enabled"
                data-test="add-restart-backoff-sec"
                :aria-describedby="fieldId('add-restart-backoff-sec-hint')"
              />
            </div>
            <p :id="fieldId('add-restart-backoff-sec-hint')" class="strategy-form__hint">
              第 N 次等待 N × 基数秒，最少 1 秒；须为非负整数
            </p>
          </div>
        </div>
        <div v-if="addIsPython" class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-python')">Python 解释器</label>
          <div class="strategy-form__control">
            <div class="strategy-form__path">
              <div class="ds-input strategy-form__input">
                <input
                  :id="fieldId('add-python')"
                  v-model="addForm.python"
                  type="text"
                  placeholder="留空表示自动解析"
                  :disabled="addLocked"
                  data-test="add-python"
                />
              </div>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm strategy-form__browse"
                :disabled="addLocked"
                data-test="add-python-browse"
                aria-label="浏览 Python 解释器"
                @click="openPathPicker('add', 'python', 'file')"
              >
                浏览
              </button>
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-config-path')">配置文件路径</label>
          <div class="strategy-form__control">
            <div class="strategy-form__path">
              <div class="ds-input strategy-form__input">
                <input
                  :id="fieldId('add-config-path')"
                  v-model="addForm.config_path"
                  type="text"
                  placeholder="可选；留空表示不登记"
                  :disabled="addLocked"
                />
              </div>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm strategy-form__browse"
                :disabled="addLocked"
                data-test="add-config-path-browse"
                aria-label="浏览配置文件路径"
                @click="openPathPicker('add', 'config_path', 'file')"
              >
                浏览
              </button>
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-readme-path')">简介文件路径</label>
          <div class="strategy-form__control">
            <div class="strategy-form__path">
              <div class="ds-input strategy-form__input">
                <input
                  :id="fieldId('add-readme-path')"
                  v-model="addForm.readme_path"
                  type="text"
                  placeholder="可选；留空表示不登记"
                  :disabled="addLocked"
                />
              </div>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm strategy-form__browse"
                :disabled="addLocked"
                data-test="add-readme-path-browse"
                aria-label="浏览简介文件路径"
                @click="openPathPicker('add', 'readme_path', 'file')"
              >
                浏览
              </button>
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('add-logs-dir')">日志目录</label>
          <div class="strategy-form__control">
            <div class="strategy-form__path">
              <div class="ds-input strategy-form__input">
                <input
                  :id="fieldId('add-logs-dir')"
                  v-model="addForm.logs_dir"
                  type="text"
                  placeholder="可选；留空表示不登记"
                  :disabled="addLocked"
                />
              </div>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm strategy-form__browse"
                :disabled="addLocked"
                data-test="add-logs-dir-browse"
                aria-label="浏览日志目录"
                @click="openPathPicker('add', 'logs_dir', 'dir')"
              >
                浏览
              </button>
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
          取消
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
        <p class="strategy-form__readonly-note" data-test="edit-derived-note">
          策略 ID 与类型由后端根据入口文件名派生；入口路径只读且不可修改；仅提交发生变化的可改字段
        </p>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-name')">策略ID</label>
          <div class="strategy-form__control">
            <div class="ds-input is-disabled">
              <input :id="fieldId('edit-name')" :value="editTarget.name" type="text" disabled />
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-exe')">入口路径</label>
          <div class="strategy-form__control">
            <div class="strategy-form__path">
              <div class="ds-input is-disabled strategy-form__input">
                <input :id="fieldId('edit-exe')" :value="editTarget.exe" type="text" disabled />
              </div>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm strategy-form__browse"
                disabled
                data-test="edit-exe-browse"
                aria-label="浏览入口路径"
                :title="EDIT_EXE_BROWSE_REASON"
                :aria-describedby="fieldId('edit-exe-browse-reason')"
              >
                浏览
              </button>
            </div>
            <p
              :id="fieldId('edit-exe-browse-reason')"
              class="strategy-form__hint"
              data-test="edit-exe-browse-reason"
            >
              {{ EDIT_EXE_BROWSE_REASON }}
            </p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-kind')">类型</label>
          <div class="strategy-form__control">
            <div class="ds-input is-disabled">
              <input :id="fieldId('edit-kind')" :value="kindText(editTarget)" type="text" disabled />
            </div>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-md-source')">行情源 *</label>
          <div class="strategy-form__control">
            <div class="ds-select-wrap">
              <select
                :id="fieldId('edit-md-source')"
                v-model="editForm.md_source"
                class="ds-select"
                :disabled="editLocked"
                data-test="edit-md-source-select"
              >
                <option
                  v-for="option in editMdSourceOptions"
                  :key="option.name"
                  :value="option.name"
                >
                  {{ editMdSourceOptionText(option) }}
                </option>
              </select>
              <Icon name="chevron_down_large" :size="16" class="ds-select__icon" />
            </div>
            <p
              v-if="editMdSourceWarning"
              class="strategy-form__hint strategy-form__hint--warning"
              role="status"
              data-test="edit-md-source-warning"
            >
              {{ editMdSourceWarning }}
            </p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-work-dir')">工作目录</label>
          <div class="strategy-form__control">
            <div class="strategy-form__path">
              <div class="ds-input strategy-form__input">
                <input
                  :id="fieldId('edit-work-dir')"
                  v-model="editForm.work_dir"
                  type="text"
                  :disabled="editLocked"
                />
              </div>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm strategy-form__browse"
                :disabled="editLocked"
                data-test="edit-work-dir-browse"
                aria-label="浏览工作目录"
                @click="openPathPicker('edit', 'work_dir', 'dir')"
              >
                浏览
              </button>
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
          <span class="strategy-form__label">重启策略</span>
          <div class="strategy-form__control">
            <label class="ds-check" :for="fieldId('edit-restart-enabled')">
              <input
                :id="fieldId('edit-restart-enabled')"
                v-model="editForm.restart_enabled"
                type="checkbox"
                :disabled="editLocked"
                data-test="edit-restart-enabled"
              />
              <span class="ds-check__box"></span>
              <span>崩溃后自动重启</span>
            </label>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-restart-max-attempts')">最大重启次数</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('edit-restart-max-attempts')"
                v-model="editForm.restart_max_attempts"
                type="number"
                :min="editForm.restart_enabled ? 1 : 0"
                step="1"
                :disabled="editLocked || !editForm.restart_enabled"
                data-test="edit-restart-max-attempts"
                :aria-describedby="fieldId('edit-restart-max-attempts-hint')"
              />
            </div>
            <p :id="fieldId('edit-restart-max-attempts-hint')" class="strategy-form__hint">
              开启时至少 1 次；关闭时禁用但保留当前输入值
            </p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-restart-backoff-sec')">退避基数（秒）</label>
          <div class="strategy-form__control">
            <div class="ds-input">
              <input
                :id="fieldId('edit-restart-backoff-sec')"
                v-model="editForm.restart_backoff_sec"
                type="number"
                min="0"
                step="1"
                :disabled="editLocked || !editForm.restart_enabled"
                data-test="edit-restart-backoff-sec"
                :aria-describedby="fieldId('edit-restart-backoff-sec-hint')"
              />
            </div>
            <p :id="fieldId('edit-restart-backoff-sec-hint')" class="strategy-form__hint">
              第 N 次等待 N × 基数秒，最少 1 秒；须为非负整数
            </p>
          </div>
        </div>
        <div v-if="editTarget.kind === 'python'" class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-python')">Python 解释器</label>
          <div class="strategy-form__control">
            <div class="strategy-form__path">
              <div class="ds-input strategy-form__input">
                <input
                  :id="fieldId('edit-python')"
                  v-model="editForm.python"
                  type="text"
                  :disabled="editLocked"
                  data-test="edit-python"
                />
              </div>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm strategy-form__browse"
                :disabled="editLocked"
                data-test="edit-python-browse"
                aria-label="浏览 Python 解释器"
                @click="openPathPicker('edit', 'python', 'file')"
              >
                浏览
              </button>
            </div>
            <p class="strategy-form__hint">留空表示清除显式解释器（自动解析）</p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-config-path')">配置文件路径</label>
          <div class="strategy-form__control">
            <div class="strategy-form__path">
              <div class="ds-input strategy-form__input">
                <input
                  :id="fieldId('edit-config-path')"
                  v-model="editForm.config_path"
                  type="text"
                  :disabled="editLocked"
                />
              </div>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm strategy-form__browse"
                :disabled="editLocked"
                data-test="edit-config-path-browse"
                aria-label="浏览配置文件路径"
                @click="openPathPicker('edit', 'config_path', 'file')"
              >
                浏览
              </button>
            </div>
            <p class="strategy-form__hint">留空表示清除</p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-readme-path')">简介文件路径</label>
          <div class="strategy-form__control">
            <div class="strategy-form__path">
              <div class="ds-input strategy-form__input">
                <input
                  :id="fieldId('edit-readme-path')"
                  v-model="editForm.readme_path"
                  type="text"
                  :disabled="editLocked"
                />
              </div>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm strategy-form__browse"
                :disabled="editLocked"
                data-test="edit-readme-path-browse"
                aria-label="浏览简介文件路径"
                @click="openPathPicker('edit', 'readme_path', 'file')"
              >
                浏览
              </button>
            </div>
            <p class="strategy-form__hint">留空表示清除</p>
          </div>
        </div>
        <div class="strategy-form__row">
          <label class="strategy-form__label" :for="fieldId('edit-logs-dir')">日志目录</label>
          <div class="strategy-form__control">
            <div class="strategy-form__path">
              <div class="ds-input strategy-form__input">
                <input
                  :id="fieldId('edit-logs-dir')"
                  v-model="editForm.logs_dir"
                  type="text"
                  :disabled="editLocked"
                />
              </div>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm strategy-form__browse"
                :disabled="editLocked"
                data-test="edit-logs-dir-browse"
                aria-label="浏览日志目录"
                @click="openPathPicker('edit', 'logs_dir', 'dir')"
              >
                浏览
              </button>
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

    <!-- ===== 共享路径选择器（#1379：只读浏览服务器路径；选中只回填对应输入框、不自动提交）===== -->
    <PathPicker
      :open="pathPickerOpen"
      :mode="pathPickerMode"
      :initial-path="pathPickerInitialPath"
      data-test="strategy-path-picker"
      @select="onPathPicked"
      @close="closePathPicker"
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

/* #1179：原生 .ds-table 默认 width:100%; min-width:720px 会把列拉伸 / 撑破容器，
   这里按列宽内容收缩（压过 .ds-table）并给表头手柄提供绝对定位锚点。 */
.strategy-view__table {
  width: max-content;
  min-width: 0;
}

.strategy-view__table th {
  position: relative;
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

.strategy-form__hint--warning {
  color: var(--status-warning-on-surface);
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

/* #1379：路径字段输入框与「浏览」按钮并排；窄屏允许换行，触屏 44px 由共享 .ds-btn 规则覆盖 */
.strategy-form__path {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: var(--spacer-8);
  min-width: 0;
}

.strategy-form__input {
  flex: 1 1 180px;
  min-width: 0;
}

.strategy-form__browse {
  flex: 0 0 auto;
}

@media (max-width: 767.98px) {
  .strategy-form__row {
    grid-template-columns: minmax(0, 1fr);
    gap: var(--spacer-4);
  }
}
</style>
