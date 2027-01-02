<script setup lang="ts">
/**
 * 策略文件工作区预览 / 编辑器（#1313 只读；#1314 文本编辑 / 显式保存 / ETag 冲突；
 * 契约 rest §2.14「策略文件工作区」/ §4）。
 *
 * 一个标签一个预览实例（工作区以 `tab.key` 挂载）：按来源分三条路径——
 * - `path`：根相对路径 → `files/stat` +（文本时）`files/content`（日志用 `tail` 尾部）+
 *   `files/download`；二进制只显示元数据 + 下载（绝不请求 content），symlink 只给禁止提示；
 * - `kind`：旧快捷入口 `entry_source` / `config` / `readme` → `file/stat` +（非二进制时）
 *   `file` + `file/download`；`file` 仍返回 400 `not_text_file` 时回落二进制视图（native exe
 *   不再显示乱码）；
 * - `logs`：根外 `logs_dir`（无 path）→ `logs` 列表 + `logs/content` 尾部 + `logs/download`。
 *
 * 文本：只读态 Markdown 用 SafeMarkdown 渲染、其它用懒加载只读 CodeMirror 6；可编辑态
 * （服务端 `editable:true` 且 path / kind=config）懒加载 `StrategyConfigEditor`，按标签维护
 * `draft` / `baseline` / `etag` 的 dirty 与显式保存（无自动保存）；活动标签拦截 Ctrl/Cmd+S；
 * 409 `etag_mismatch` 进入冲突态（比较 / 重新加载 / 放弃）；可编辑 Markdown 可切换 SafeMarkdown 预览。
 * 日志：只读 `<pre>` 尾部（约 256 KiB，按行对齐）+ 手动刷新 + 下载（无轮询 / 无实时 tail）。
 * 请求竞态以递增序号丢弃过期响应；dirty 通过 `dirty-change` 上报工作区。
 */
import { computed, defineAsyncComponent, onBeforeUnmount, onMounted, ref, watch } from 'vue'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import { formatBytes } from '@/composables/format'
import { useFocusTrap } from '@/composables/useFocusTrap'
import SafeMarkdown from '@/components/strategy/SafeMarkdown.vue'
import {
  CodeViewerError,
  CodeViewerLoading,
  ConfigEditorError,
  ConfigEditorLoading,
} from '@/components/strategy/strategyFileFallbacks'
import {
  detectStrategyFileLanguage,
  type StrategyFileLanguage,
} from '@/components/strategy/strategyFileLanguages'
import {
  StrategyFileIcon,
  strategyFileIconName,
  strategyTabIconName,
} from '@/components/strategy/strategyFileIcons'
import {
  formatStrategyFileMtime,
  STRATEGY_LOG_TAIL_BYTES,
  strategyFileBaseName,
  strategyFileErrorText,
  strategyFileReadOnlyReasonText,
  strategyFileSaveErrorText,
  strategyFileTypeText,
  strategyLineEndingText,
} from '@/components/strategy/strategyFileText'
import { triggerStrategyFileDownload } from '@/components/strategy/strategyFileDownload'
import type { StrategyFileTab } from '@/components/strategy/strategyFileWorkspaceTypes'
import type {
  StrategyFileResponse,
  StrategyLogItem,
  StrategyWorkspaceEntry,
  StrategyWorkspaceContentResponse,
  StrategyWorkspaceStatResponse,
} from '@/types/api'

// 只读 CodeMirror 6 懒加载：只在本组件打开文本标签时才拉取（fallback 有可见文本）。
const StrategyCodeViewer = defineAsyncComponent({
  loader: () => import('@/components/strategy/StrategyCodeViewer.vue'),
  loadingComponent: CodeViewerLoading,
  errorComponent: CodeViewerError,
  delay: 0,
})

// 可编辑 CodeMirror 6 懒加载（#1314）：仅可编辑文本 / Markdown 草稿进入编辑器时才拉取。
const StrategyConfigEditor = defineAsyncComponent({
  loader: () => import('@/components/strategy/StrategyConfigEditor.vue'),
  loadingComponent: ConfigEditorLoading,
  errorComponent: ConfigEditorError,
  delay: 0,
})

type PreviewView =
  | 'loading'
  | 'error'
  | 'text'
  | 'markdown'
  | 'log'
  | 'binary'
  | 'symlink'
  | 'directory'
  | 'logs'

type LogDetailStatus = 'idle' | 'loading' | 'ready' | 'error'

interface DisplayMeta {
  name: string
  type: string
  size?: number
  mtime?: string
  encoding: string
  lineEnding: string
  executable?: boolean
  binary: boolean
  isLog: boolean
  readOnlyReason: string
}

const props = withDefaults(defineProps<{
  strategyId: string
  tab: StrategyFileTab
  /** 是否当前活动标签：仅活动标签响应 Ctrl/Cmd+S（工作区里 v-show 保留多实例） */
  active?: boolean
  /** 工作区级 modal 对话框打开时让位（任一时刻只渲染一个 aria-modal；状态与草稿保留） */
  workspaceModalOpen?: boolean
}>(), {
  active: true,
  workspaceModalOpen: false,
})

const emit = defineEmits<{
  'dirty-change': [dirty: boolean]
  /** 保存成功（含配置 / 工作区保存）；工作区据此刷新已打开的「操作记录」面板（#1316） */
  saved: []
}>()

const isLogsSource = computed(() => props.tab.source === 'logs')

const view = ref<PreviewView>(props.tab.source === 'logs' ? 'logs' : 'loading')
const errorText = ref('')
const downloadError = ref('')
const meta = ref<StrategyWorkspaceStatResponse | null>(
  props.tab.initialEntry ? { ...props.tab.initialEntry } : null,
)
const encoding = ref('')
const lineEnding = ref('')
const content = ref('')
const truncated = ref(false)
const language = ref<StrategyFileLanguage>('plaintext')
const logSize = ref<number | null>(null)

// #1314 编辑 / 显式保存状态（每个标签一份 Preview 实例，互不影响）
const draft = ref('')
const baseline = ref('')
const etag = ref('')
const saving = ref(false)
const saveError = ref('')
const saveSuccess = ref('')
const conflict = ref(false)
const conflictCompareState = ref<'idle' | 'loading' | 'ready' | 'error'>('idle')
const conflictServerContent = ref('')
const conflictError = ref('')
const conflictLastAction = ref<'compare' | 'reload' | ''>('')
const conflictReloading = ref(false)
const markdownPreviewMode = ref(false)
const CONFLICT_MESSAGE = '文件已被其他会话修改，请选择比较、重新加载或放弃本地修改'

// #1315 保存确认：409 confirmation_required（受保护登记 / 日志文件）先强确认再带 confirm:true 重试
const pendingSaveConfirm = ref(false)
const saveConfirmEl = ref<HTMLElement | null>(null)
const saveConfirmCancelEl = ref<HTMLButtonElement | null>(null)
const saveConfirmVisible = computed<boolean>(() => (
  pendingSaveConfirm.value && !props.workspaceModalOpen
))
const saveConfirmTrap = useFocusTrap({
  active: computed(() => saveConfirmVisible.value),
  container: saveConfirmEl,
  initialFocus: saveConfirmCancelEl,
})
const saveConfirmMessage = computed<string>(() => (
  `文件「${meta.value?.name ?? props.tab.label}」属于受保护的登记文件或日志文件，保存需要确认。`
))

// 日志快捷入口（根外 logs_dir）状态
const logs = ref<StrategyLogItem[]>([])
const logsStatus = ref<'idle' | 'loading' | 'ready' | 'error'>('idle')
const logsUnregistered = ref(false)
const logsError = ref('')
const selectedLogName = ref('')
const logDetailStatus = ref<LogDetailStatus>('idle')
const logDetailError = ref('')

let seq = 0
let alive = true
let saveToken = 0
let compareToken = 0
let reloadToken = 0

function isCurrent(token: number): boolean {
  return alive && token === seq
}

const selectedLogItem = computed<StrategyLogItem | null>(() => (
  logs.value.find(item => item.name === selectedLogName.value) ?? null
))

// 服务端 editable 是唯一门禁：仅根内路径与根外 config 快捷入口可保存；
// .log / logs 源 / entry_source / readme 快捷入口始终只读预览。
const editableText = computed<boolean>(() => {
  if (isLogsSource.value) return false
  if (view.value !== 'text' && view.value !== 'markdown') return false
  if (props.tab.source === 'kind' && props.tab.kind !== 'config') return false
  if (props.tab.source === 'logs') return false
  if (props.tab.source !== 'path' && props.tab.source !== 'kind') return false
  const current = meta.value
  if (!current || current.editable !== true) return false
  if (current.is_log === true) return false
  return true
})

const dirty = computed<boolean>(() => editableText.value && draft.value !== baseline.value)

const readOnlyReasonText = computed<string>(() => {
  if (isLogsSource.value) return '日志文件只读预览'
  if (props.tab.source === 'logs') return '日志文件只读预览'
  const current = meta.value
  if (current?.read_only_reason) return strategyFileReadOnlyReasonText(current.read_only_reason)
  if (view.value === 'loading' || view.value === 'error') return ''
  if (editableText.value) return ''
  if (props.tab.source === 'kind' && props.tab.kind !== 'config') return '该登记入口只读'
  if (current?.is_log === true || view.value === 'log') return '日志文件只读预览'
  if (current) return '当前状态不可编辑'
  return ''
})

const displayMeta = computed<DisplayMeta | null>(() => {
  if (isLogsSource.value) {
    const item = selectedLogItem.value
    if (!item) return null
    return {
      name: item.name,
      type: '日志',
      size: item.size,
      mtime: item.mtime,
      encoding: '',
      lineEnding: '',
      binary: false,
      isLog: true,
      readOnlyReason: readOnlyReasonText.value,
    }
  }
  const current = meta.value
  if (!current) return null
  return {
    name: current.name,
    type: strategyFileTypeText(current),
    size: current.size,
    mtime: current.mtime,
    encoding: encoding.value,
    lineEnding: strategyLineEndingText(lineEnding.value),
    executable: typeof current.executable === 'boolean' ? current.executable : undefined,
    binary: current.binary === true,
    isLog: current.is_log === true,
    readOnlyReason: readOnlyReasonText.value,
  }
})

/** 预览元数据行的文件类型图标：与文件树 / 标签页共用 `strategyFileIcons` 的单一映射 */
const metaIconName = computed<string>(() => {
  // 登记快捷入口没有可判扩展名的路径：与快捷入口 / kind 标签页共用同一 kind 解析
  if (props.tab.source === 'kind') return strategyTabIconName(props.tab)
  const current = displayMeta.value
  if (!current) return ''
  return strategyFileIconName(current.name, { isLog: current.isLog, binary: current.binary })
})

const canDownload = computed<boolean>(() => {
  if (view.value === 'symlink' || view.value === 'directory') return false
  if (isLogsSource.value) return selectedLogName.value !== ''
  return props.tab.source === 'path' || props.tab.source === 'kind'
})

const showLogRefresh = computed<boolean>(() => view.value === 'log' || isLogsSource.value)
const logRefreshDisabled = computed<boolean>(() => isLogsSource.value && logsStatus.value === 'loading')
const viewerAriaLabel = computed<string>(() => `只读预览：${displayMeta.value?.name ?? props.tab.label}`)

const showSave = computed<boolean>(() => (
  view.value === 'text' || view.value === 'markdown' || view.value === 'log' || isLogsSource.value
))
const canSave = computed<boolean>(() => editableText.value && dirty.value && !saving.value)
const saveButtonLabel = computed<string>(() => (saving.value ? '保存中…' : '保存'))
const isEditableMarkdown = computed<boolean>(() => editableText.value && view.value === 'markdown')
const editorFormat = computed<string>(() => meta.value?.name || props.tab.path || props.tab.label)
const editorAriaLabel = computed<string>(() => `编辑：${meta.value?.name ?? props.tab.label}`)

function clearConflictCompare(): void {
  compareToken += 1
  conflictCompareState.value = 'idle'
  conflictServerContent.value = ''
}

function resetEditingState(): void {
  saveToken += 1
  reloadToken += 1
  draft.value = ''
  baseline.value = ''
  etag.value = ''
  saving.value = false
  saveError.value = ''
  saveSuccess.value = ''
  conflict.value = false
  conflictError.value = ''
  conflictLastAction.value = ''
  conflictReloading.value = false
  markdownPreviewMode.value = false
  pendingSaveConfirm.value = false
  clearConflictCompare()
}

function syncBaseline(next: string, nextEtag?: string): void {
  draft.value = next
  baseline.value = next
  if (typeof nextEtag === 'string' && nextEtag.length > 0) {
    etag.value = nextEtag
    if (meta.value) meta.value = { ...meta.value, etag: nextEtag }
  }
  saveError.value = ''
  saveSuccess.value = ''
  conflict.value = false
  conflictError.value = ''
  conflictLastAction.value = ''
  markdownPreviewMode.value = false
  clearConflictCompare()
}

function onDraftUpdate(value: string): void {
  if (typeof value !== 'string' || value === draft.value) return
  draft.value = value
  saveSuccess.value = ''
  saveError.value = ''
}

/**
 * 显式保存（无自动保存）：路径走 filesSaveContent，根外 config 走 saveConfig。
 * 409 `confirmation_required`（受保护登记 / 日志文件）不展示为普通错误，改为确认对话框
 * （取消保留草稿与 dirty）；确认后带 `confirm:true` 重试。`PUT /config` 无需 confirm。
 */
async function save(confirmed = false): Promise<void> {
  if (!editableText.value || !dirty.value || saving.value || pendingSaveConfirm.value) return
  const token = ++saveToken
  const currentDraft = draft.value
  const currentEtag = etag.value
  saving.value = true
  saveError.value = ''
  saveSuccess.value = ''
  conflictError.value = ''
  conflictLastAction.value = ''
  try {
    let respEtag = currentEtag
    if (props.tab.source === 'kind' && props.tab.kind === 'config') {
      const resp = await strategiesApi.saveConfig(props.strategyId, {
        content: currentDraft,
        etag: currentEtag,
      })
      if (typeof resp?.etag === 'string' && resp.etag.length > 0) respEtag = resp.etag
    } else {
      const resp = await strategiesApi.filesSaveContent(props.strategyId, {
        path: props.tab.path ?? '',
        content: currentDraft,
        etag: currentEtag,
        ...(confirmed ? { confirm: true } : {}),
      })
      if (typeof resp?.etag === 'string' && resp.etag.length > 0) respEtag = resp.etag
    }
    if (!alive || token !== saveToken) return
    etag.value = respEtag
    if (meta.value) meta.value = { ...meta.value, etag: respEtag }
    baseline.value = currentDraft
    content.value = currentDraft
    conflict.value = false
    conflictError.value = ''
    conflictLastAction.value = ''
    clearConflictCompare()
    saveSuccess.value = '已保存'
    emit('saved')
  } catch (error) {
    if (!alive || token !== saveToken) return
    saveSuccess.value = ''
    const code = error instanceof ApiError && typeof error.body?.code === 'string'
      ? error.body.code
      : ''
    if (code === 'etag_mismatch') {
      conflict.value = true
      saveError.value = ''
      conflictError.value = ''
      conflictLastAction.value = ''
      clearConflictCompare()
    } else if (code === 'confirmation_required') {
      pendingSaveConfirm.value = true
      saveError.value = ''
      conflictError.value = ''
      conflictLastAction.value = ''
    } else {
      saveError.value = strategyFileSaveErrorText(error)
    }
  } finally {
    if (alive && token === saveToken) saving.value = false
  }
}

function cancelSaveConfirm(): void {
  if (!pendingSaveConfirm.value) return
  pendingSaveConfirm.value = false
}

function confirmSaveConfirm(): void {
  if (!pendingSaveConfirm.value || saving.value) return
  pendingSaveConfirm.value = false
  void save(true)
}

/** Esc 只由最上层浮层响应：取消保存确认（保留草稿与 dirty），不重试 */
function onSaveConfirmKeydown(event: KeyboardEvent): void {
  if (event.key !== 'Escape' || !saveConfirmVisible.value) return
  if (!saveConfirmTrap.isTopmost()) return
  cancelSaveConfirm()
}

/** ETag 冲突：比较（只读拉取服务器当前内容，不改本地草稿 / etag） */
async function compareConflict(): Promise<void> {
  if (!conflict.value || conflictCompareState.value === 'loading' || conflictReloading.value) return
  const token = ++compareToken
  conflictCompareState.value = 'loading'
  conflictError.value = ''
  conflictLastAction.value = 'compare'
  try {
    let server = ''
    if (props.tab.source === 'kind' && props.tab.kind === 'config') {
      const resp = await strategiesApi.file(props.strategyId, 'config')
      server = typeof resp?.content === 'string' ? resp.content : ''
    } else {
      const resp = await strategiesApi.filesContent(props.strategyId, { path: props.tab.path ?? '' })
      server = typeof resp?.content === 'string' ? resp.content : ''
    }
    if (!alive || token !== compareToken) return
    conflictServerContent.value = server
    conflictCompareState.value = 'ready'
  } catch (error) {
    if (!alive || token !== compareToken) return
    conflictCompareState.value = 'error'
    conflictError.value = strategyFileErrorText(error)
  }
}

/** ETag 冲突：重新加载（用服务器最新内容 / etag 覆盖草稿与 baseline，清冲突） */
async function reloadFromServer(): Promise<void> {
  if (isLogsSource.value || conflictReloading.value || saving.value) return
  const token = ++reloadToken
  clearConflictCompare()
  conflictReloading.value = true
  conflictError.value = ''
  conflictLastAction.value = 'reload'
  try {
    let serverContent = ''
    let serverEtag = ''
    if (props.tab.source === 'kind' && props.tab.kind === 'config') {
      const resp = await strategiesApi.file(props.strategyId, 'config')
      serverContent = typeof resp?.content === 'string' ? resp.content : ''
      serverEtag = typeof resp?.etag === 'string' ? resp.etag : ''
    } else {
      const resp = await strategiesApi.filesContent(props.strategyId, { path: props.tab.path ?? '' })
      serverContent = typeof resp?.content === 'string' ? resp.content : ''
      serverEtag = typeof resp?.etag === 'string' ? resp.etag : ''
    }
    if (!alive || token !== reloadToken) return
    const nextEtag = serverEtag.length > 0 ? serverEtag : (meta.value?.etag ?? etag.value)
    draft.value = serverContent
    baseline.value = serverContent
    content.value = serverContent
    etag.value = nextEtag
    if (meta.value) meta.value = { ...meta.value, etag: nextEtag }
    conflict.value = false
    saveError.value = ''
      saveSuccess.value = ''
    conflictError.value = ''
    conflictLastAction.value = ''
    clearConflictCompare()
  } catch (error) {
    if (!alive || token !== reloadToken) return
    conflictError.value = strategyFileErrorText(error)
  } finally {
    if (alive && token === reloadToken) conflictReloading.value = false
  }
}

function retryConflictAction(): void {
  if (conflictLastAction.value === 'compare') void compareConflict()
  else if (conflictLastAction.value === 'reload') void reloadFromServer()
}

/** ETag 冲突：放弃本地修改（draft 回退 baseline；保留原 etag / baseline，不覆盖服务器） */
function discardChanges(): void {
  reloadToken += 1
  conflictReloading.value = false
  draft.value = baseline.value
  saveError.value = ''
  saveSuccess.value = ''
  conflict.value = false
  conflictError.value = ''
  conflictLastAction.value = ''
  clearConflictCompare()
}

function toggleMarkdownPreview(): void {
  if (!isEditableMarkdown.value) return
  markdownPreviewMode.value = !markdownPreviewMode.value
}

function isTextLikeView(): boolean {
  return view.value === 'text' || view.value === 'markdown' || view.value === 'log' || isLogsSource.value
}

/** 显式保存快捷键：活动文本 / 日志 tab 拦截浏览器保存；仅可编辑且 dirty 时发保存请求 */
function onWindowKeydown(event: KeyboardEvent): void {
  if (!alive || props.active !== true) return
  const key = typeof event.key === 'string' ? event.key.toLowerCase() : ''
  if (key !== 's' || !(event.ctrlKey || event.metaKey)) return
  if (!isTextLikeView()) return
  event.preventDefault()
  if (!editableText.value || !dirty.value || saving.value) return
  void save()
}

watch(dirty, (value) => {
  emit('dirty-change', value)
}, { immediate: true })

function resetLogSelection(): void {
  selectedLogName.value = ''
  logDetailStatus.value = 'idle'
  logDetailError.value = ''
  content.value = ''
  truncated.value = false
  logSize.value = null
}

function resetState(): void {
  seq += 1
  resetEditingState()
  errorText.value = ''
  downloadError.value = ''
  meta.value = props.tab.initialEntry ? { ...props.tab.initialEntry } : null
  encoding.value = ''
  lineEnding.value = ''
  content.value = ''
  truncated.value = false
  language.value = 'plaintext'
  logSize.value = null
  logs.value = []
  logsStatus.value = 'idle'
  logsUnregistered.value = false
  logsError.value = ''
  resetLogSelection()
  view.value = props.tab.source === 'logs' ? 'logs' : 'loading'
}

function fail(error: unknown): void {
  errorText.value = strategyFileErrorText(error)
  view.value = 'error'
}

function applyStat(stat: StrategyWorkspaceStatResponse, initialEntry?: StrategyWorkspaceEntry): void {
  meta.value = initialEntry ? { ...initialEntry, ...stat } : { ...stat }
  encoding.value = stat.encoding ?? ''
  lineEnding.value = stat.line_ending ?? ''
  if (typeof stat.etag === 'string' && stat.etag.length > 0) etag.value = stat.etag
}

function applyContent(resp: StrategyWorkspaceContentResponse): void {
  content.value = typeof resp?.content === 'string' ? resp.content : ''
  truncated.value = resp?.truncated === true
  if (typeof resp?.etag === 'string' && resp.etag.length > 0) etag.value = resp.etag
  if (meta.value) {
    meta.value = {
      ...meta.value,
      size: typeof resp?.size === 'number' ? resp.size : meta.value.size,
      etag: resp?.etag ?? meta.value.etag,
      encoding: resp?.encoding ?? meta.value.encoding,
      line_ending: resp?.line_ending ?? meta.value.line_ending,
    }
  }
  encoding.value = resp?.encoding || encoding.value
  lineEnding.value = resp?.line_ending || lineEnding.value
}

function renderText(): void {
  const name = meta.value?.name ?? props.tab.label
  const firstLine = content.value.split('\n', 1)[0] ?? ''
  language.value = detectStrategyFileLanguage(name, firstLine)
  const isMarkdown = props.tab.kind === 'readme'
    || (props.tab.source === 'kind' && meta.value?.name?.toLowerCase().endsWith('.md') === true)
    || language.value === 'markdown'
  view.value = isMarkdown ? 'markdown' : 'text'
}

async function loadLogPathContent(token: number): Promise<void> {
  const path = props.tab.path ?? ''
  const resp = await strategiesApi.filesContent(props.strategyId, {
    path,
    tail: STRATEGY_LOG_TAIL_BYTES,
  })
  if (!isCurrent(token)) return
  content.value = typeof resp?.content === 'string' ? resp.content : ''
  truncated.value = resp?.truncated === true
  logSize.value = typeof resp?.size === 'number' ? resp.size : null
  encoding.value = resp?.encoding || encoding.value
  lineEnding.value = resp?.line_ending || lineEnding.value
  if (meta.value && typeof resp?.size === 'number') {
    meta.value = { ...meta.value, size: resp.size }
  }
  view.value = 'log'
}

async function loadPath(token: number): Promise<void> {
  const path = props.tab.path ?? ''
  const initial = props.tab.initialEntry
  // symlink 不跟随：直接给出禁止提示（服务端 403 兜底），不请求 stat / content
  if (initial?.type === 'symlink') {
    meta.value = { ...initial }
    view.value = 'symlink'
    return
  }
  try {
    const stat = await strategiesApi.filesStat(props.strategyId, path)
    if (!isCurrent(token)) return
    applyStat(stat, initial)
    if (stat.type === 'symlink') {
      view.value = 'symlink'
      return
    }
    if (stat.type === 'directory') {
      view.value = 'directory'
      return
    }
    if (stat.binary === true || stat.text === false) {
      view.value = 'binary'
      return
    }
    if (stat.is_log === true || initial?.is_log === true) {
      await loadLogPathContent(token)
      return
    }
    const resp = await strategiesApi.filesContent(props.strategyId, { path })
    if (!isCurrent(token)) return
    applyContent(resp)
    syncBaseline(content.value, resp?.etag)
    renderText()
  } catch (error) {
    if (!isCurrent(token)) return
    fail(error)
  }
}

async function loadKind(token: number): Promise<void> {
  const kind = props.tab.kind
  if (!kind) {
    errorText.value = '缺少文件类型'
    view.value = 'error'
    return
  }
  try {
    const stat = await strategiesApi.fileStat(props.strategyId, kind)
    if (!isCurrent(token)) return
    applyStat(stat)
    if (stat.type === 'symlink') {
      view.value = 'symlink'
      return
    }
    if (stat.type === 'directory') {
      view.value = 'directory'
      return
    }
    if (stat.binary === true || stat.text === false) {
      view.value = 'binary'
      return
    }
    let resp: StrategyFileResponse
    try {
      resp = await strategiesApi.file(props.strategyId, kind)
    } catch (error) {
      if (!isCurrent(token)) return
      if (error instanceof ApiError && error.body?.code === 'not_text_file') {
        // 服务端判定二进制（stat 与 content 之间有竞争）：回落二进制视图，不显示乱码
        if (meta.value) {
          meta.value = { ...meta.value, binary: true, text: false }
        }
        view.value = 'binary'
        return
      }
      throw error
    }
    if (!isCurrent(token)) return
    content.value = typeof resp?.content === 'string' ? resp.content : ''
    truncated.value = resp?.truncated === true
    if (typeof resp?.etag === 'string' && resp.etag.length > 0 && meta.value) {
      meta.value = { ...meta.value, etag: resp.etag }
    }
    const nextEtag = typeof resp?.etag === 'string' && resp.etag.length > 0
      ? resp.etag
      : (meta.value?.etag ?? etag.value)
    syncBaseline(content.value, nextEtag)
    renderText()
  } catch (error) {
    if (!isCurrent(token)) return
    fail(error)
  }
}

async function load(): Promise<void> {
  downloadError.value = ''
  errorText.value = ''
  if (props.tab.source === 'logs') {
    view.value = 'logs'
    await loadLogsList(false)
    return
  }
  const token = ++seq
  view.value = 'loading'
  if (props.tab.source === 'kind') {
    await loadKind(token)
    return
  }
  await loadPath(token)
}

async function loadLogsList(force = false): Promise<void> {
  if (!force && logsStatus.value === 'loading') return
  const token = ++seq
  logsStatus.value = 'loading'
  logsError.value = ''
  try {
    const resp = await strategiesApi.logs(props.strategyId)
    if (!isCurrent(token)) return
    logs.value = Array.isArray(resp?.items) ? resp.items : []
    logsUnregistered.value = false
    logsStatus.value = 'ready'
  } catch (error) {
    if (!isCurrent(token)) return
    if (error instanceof ApiError && error.body?.code === 'file_not_registered') {
      logs.value = []
      logsUnregistered.value = true
      logsError.value = ''
      logsStatus.value = 'ready'
      resetLogSelection()
      return
    }
    logsError.value = strategyFileErrorText(error)
    logsStatus.value = 'error'
  }
}

async function fetchLogContent(name: string): Promise<void> {
  const token = ++seq
  selectedLogName.value = name
  logDetailStatus.value = 'loading'
  logDetailError.value = ''
  content.value = ''
  truncated.value = false
  logSize.value = null
  try {
    const resp = await strategiesApi.logContent(props.strategyId, name)
    if (!isCurrent(token)) return
    content.value = typeof resp?.content === 'string' ? resp.content : ''
    truncated.value = resp?.truncated === true
    logSize.value = typeof resp?.size === 'number' ? resp.size : null
    logDetailStatus.value = 'ready'
  } catch (error) {
    if (!isCurrent(token)) return
    logDetailError.value = strategyFileErrorText(error)
    logDetailStatus.value = 'error'
  }
}

function selectLog(name: string): void {
  void fetchLogContent(name)
}

function reloadSelectedLog(): void {
  if (selectedLogName.value) void fetchLogContent(selectedLogName.value)
}

async function refreshLogs(): Promise<void> {
  if (logsStatus.value === 'loading') return
  await loadLogsList(true)
  if (logsStatus.value === 'ready' && !logsUnregistered.value && selectedLogName.value) {
    await fetchLogContent(selectedLogName.value)
  }
}

function refreshLog(): void {
  if (isLogsSource.value) {
    void refreshLogs()
    return
  }
  if (view.value !== 'log') return
  const token = ++seq
  errorText.value = ''
  void loadLogPathContent(token).catch((error: unknown) => {
    if (isCurrent(token)) errorText.value = strategyFileErrorText(error)
  })
}

async function download(): Promise<void> {
  downloadError.value = ''
  try {
    if (props.tab.source === 'logs') {
      if (!selectedLogName.value) return
      const blob = await strategiesApi.logsDownload(props.strategyId, selectedLogName.value)
      triggerStrategyFileDownload(blob, selectedLogName.value)
      return
    }
    if (props.tab.source === 'kind') {
      if (!props.tab.kind) return
      const blob = await strategiesApi.fileDownload(props.strategyId, props.tab.kind)
      triggerStrategyFileDownload(blob, meta.value?.name || props.tab.label)
      return
    }
    const path = props.tab.path ?? ''
    const blob = await strategiesApi.filesDownload(props.strategyId, path)
    const filename = meta.value?.name || strategyFileBaseName(path) || props.tab.label
    triggerStrategyFileDownload(blob, filename)
  } catch (error) {
    downloadError.value = strategyFileErrorText(error)
  }
}

onMounted(() => {
  alive = true
  window.addEventListener('keydown', onWindowKeydown)
  document.addEventListener('keydown', onSaveConfirmKeydown)
  void load()
})

watch([() => props.strategyId, () => props.tab.key], () => {
  resetState()
  void load()
})

onBeforeUnmount(() => {
  alive = false
  window.removeEventListener('keydown', onWindowKeydown)
  document.removeEventListener('keydown', onSaveConfirmKeydown)
  seq += 1
  saveToken += 1
  compareToken += 1
  reloadToken += 1
})
</script>

<template>
  <div
    class="strategy-file-preview"
    data-test="strategy-file-preview"
    :data-source="tab.source"
    :data-tab-key="tab.key"
  >
    <div v-if="displayMeta" class="strategy-file-preview__meta" data-test="strategy-file-meta">
      <StrategyFileIcon :name="metaIconName" data-test="strategy-file-meta-icon" />
      <span class="strategy-file-preview__meta-name" data-test="strategy-file-meta-name">
        {{ displayMeta.name }}
      </span>
      <span class="strategy-file-preview__meta-tag" data-test="strategy-file-meta-type">
        {{ displayMeta.type }}
      </span>
      <span
        v-if="displayMeta.size !== undefined"
        class="strategy-file-preview__meta-item"
        data-test="strategy-file-meta-size"
      >
        大小：{{ formatBytes(displayMeta.size) }}
      </span>
      <span
        v-if="displayMeta.mtime"
        class="strategy-file-preview__meta-item"
        data-test="strategy-file-meta-mtime"
      >
        修改时间：{{ formatStrategyFileMtime(displayMeta.mtime) }}
      </span>
      <span
        v-if="displayMeta.encoding"
        class="strategy-file-preview__meta-item"
        data-test="strategy-file-meta-encoding"
      >
        编码：{{ displayMeta.encoding }}
      </span>
      <span
        v-if="displayMeta.lineEnding"
        class="strategy-file-preview__meta-item"
        data-test="strategy-file-meta-line-ending"
      >
        行尾：{{ displayMeta.lineEnding }}
      </span>
      <span
        v-if="displayMeta.executable !== undefined"
        class="strategy-file-preview__meta-item"
        data-test="strategy-file-meta-executable"
      >
        {{ displayMeta.executable ? '可执行' : '不可执行' }}
      </span>
      <span
        v-if="displayMeta.readOnlyReason"
        class="strategy-file-preview__meta-tag"
        data-test="strategy-file-meta-readonly-reason"
      >
        {{ displayMeta.readOnlyReason }}
      </span>
      <span
        v-if="displayMeta.isLog"
        class="strategy-file-preview__meta-badge"
        data-test="strategy-file-badge-log"
      >
        LOG
      </span>
      <span
        v-if="displayMeta.binary"
        class="strategy-file-preview__meta-badge"
        data-test="strategy-file-badge-bin"
      >
        BIN
      </span>
    </div>

    <div class="strategy-file-preview__toolbar">
      <button
        v-if="isEditableMarkdown"
        type="button"
        class="ds-btn ds-btn--secondary ds-btn--sm"
        data-test="strategy-file-markdown-toggle"
        :aria-pressed="markdownPreviewMode ? 'true' : 'false'"
        @click="toggleMarkdownPreview"
      >
        {{ markdownPreviewMode ? '编辑' : '预览' }}
      </button>
      <button
        v-if="showSave"
        type="button"
        class="ds-btn ds-btn--secondary ds-btn--sm"
        data-test="strategy-file-save"
        :disabled="!canSave"
        :aria-disabled="canSave ? 'false' : 'true'"
        @click="save()"
      >
        {{ saveButtonLabel }}
      </button>
      <span
        v-if="showSave && !editableText && readOnlyReasonText"
        class="strategy-file-preview__hint"
        data-test="strategy-file-readonly-reason"
      >
        {{ readOnlyReasonText }}
      </span>
      <button
        v-if="showLogRefresh"
        type="button"
        class="ds-btn ds-btn--secondary ds-btn--sm"
        data-test="strategy-log-refresh"
        :disabled="logRefreshDisabled"
        @click="refreshLog"
      >
        刷新
      </button>
      <button
        v-if="canDownload"
        type="button"
        class="ds-btn ds-btn--secondary ds-btn--sm"
        data-test="strategy-file-download"
        @click="download"
      >
        下载
      </button>
    </div>

    <div
      v-if="downloadError"
      class="ds-alert ds-alert--danger strategy-file-preview__alert"
      role="alert"
      data-test="strategy-file-download-error"
    >
      <span>{{ downloadError }}</span>
    </div>

    <div
      v-if="saveError"
      class="ds-alert ds-alert--danger strategy-file-preview__alert"
      role="alert"
      data-test="strategy-file-save-error"
    >
      <span>{{ saveError }}</span>
    </div>

    <div
      v-if="saveSuccess"
      class="strategy-file-preview__note strategy-file-preview__save-success"
      role="status"
      data-test="strategy-file-save-success"
    >
      {{ saveSuccess }}
    </div>

    <div
      v-if="saveConfirmVisible"
      ref="saveConfirmEl"
      class="ds-alert strategy-file-preview__confirm"
      role="dialog"
      aria-modal="true"
      aria-labelledby="strategy-file-save-confirm-title"
      tabindex="-1"
      data-test="strategy-file-save-confirm-dialog"
    >
      <p id="strategy-file-save-confirm-title" class="strategy-file-preview__confirm-title">确认保存</p>
      <p class="strategy-file-preview__confirm-message" data-test="strategy-file-save-confirm-message">
        {{ saveConfirmMessage }}
      </p>
      <div class="strategy-file-preview__confirm-actions">
        <button
          type="button"
          class="ds-btn ds-btn--primary ds-btn--sm"
          data-test="strategy-file-save-confirm-ok"
          @click="confirmSaveConfirm"
        >
          确认保存
        </button>
        <button
          ref="saveConfirmCancelEl"
          type="button"
          class="ds-btn ds-btn--secondary ds-btn--sm"
          data-test="strategy-file-save-confirm-cancel"
          @click="cancelSaveConfirm"
        >
          取消
        </button>
      </div>
    </div>

    <div
      v-if="conflict"
      class="ds-alert ds-alert--danger strategy-file-preview__conflict"
      role="alert"
      data-test="strategy-file-conflict"
    >
      <div class="strategy-file-preview__conflict-head">
        <span>{{ CONFLICT_MESSAGE }}</span>
        <div class="strategy-file-preview__conflict-actions">
          <button
            type="button"
            class="ds-btn ds-btn--secondary ds-btn--sm"
            data-test="strategy-file-conflict-compare"
            :disabled="conflictCompareState === 'loading' || conflictReloading"
            @click="compareConflict"
          >
            {{ conflictCompareState === 'loading' ? '比较中…' : '比较' }}
          </button>
          <button
            type="button"
            class="ds-btn ds-btn--secondary ds-btn--sm"
            data-test="strategy-file-conflict-reload"
            :disabled="conflictReloading"
            @click="reloadFromServer"
          >
            {{ conflictReloading ? '重新加载中…' : '重新加载' }}
          </button>
          <button
            type="button"
            class="ds-btn ds-btn--secondary ds-btn--sm"
            data-test="strategy-file-conflict-discard"
            :disabled="conflictReloading"
            @click="discardChanges"
          >
            放弃
          </button>
        </div>
      </div>
      <div
        v-if="conflictError"
        class="strategy-file-preview__conflict-error"
        role="alert"
        data-test="strategy-file-conflict-error"
      >
        <span>{{ conflictError }}</span>
        <button
          type="button"
          class="ds-btn ds-btn--secondary ds-btn--sm"
          data-test="strategy-file-conflict-retry"
          @click="retryConflictAction"
        >
          重试
        </button>
      </div>
      <div
        v-if="conflictCompareState === 'ready'"
        class="strategy-file-preview__conflict-compare"
      >
        <div class="strategy-file-preview__conflict-side">
          <p class="strategy-file-preview__hint">本地草稿</p>
          <pre
            class="strategy-file-preview__pre strategy-file-preview__conflict-pre"
            data-test="strategy-file-conflict-local"
          >{{ draft }}</pre>
        </div>
        <div class="strategy-file-preview__conflict-side">
          <p class="strategy-file-preview__hint">服务器版本</p>
          <pre
            class="strategy-file-preview__pre strategy-file-preview__conflict-pre"
            data-test="strategy-file-conflict-server"
          >{{ conflictServerContent }}</pre>
        </div>
      </div>
    </div>

    <div class="strategy-file-preview__body">
      <!-- 路径 / 快捷入口文件 -->
      <template v-if="!isLogsSource">
        <div
          v-if="view === 'loading'"
          class="strategy-file-preview__state"
          role="status"
          data-test="strategy-file-loading"
        >
          正在加载文件…
        </div>
        <div
          v-else-if="view === 'error'"
          class="ds-alert ds-alert--danger strategy-file-preview__alert"
          role="alert"
          data-test="strategy-file-error"
        >
          <span>{{ errorText }}</span>
          <button
            type="button"
            class="ds-btn ds-btn--secondary ds-btn--sm"
            data-test="strategy-file-retry"
            @click="load"
          >
            重试
          </button>
        </div>
        <div
          v-else-if="view === 'symlink'"
          class="strategy-file-preview__state"
          role="status"
          data-test="strategy-file-symlink-notice"
        >
          符号链接不可访问（只读安全限制）
        </div>
        <div
          v-else-if="view === 'directory'"
          class="strategy-file-preview__state"
          role="status"
          data-test="strategy-file-directory-notice"
        >
          目录仅可展开浏览，不提供内容预览
        </div>
        <div
          v-else-if="view === 'binary'"
          class="strategy-file-preview__state"
          role="status"
          data-test="strategy-file-binary-notice"
        >
          二进制文件仅显示元数据，可下载
        </div>
        <template v-else-if="view === 'markdown'">
          <p
            v-if="truncated"
            class="strategy-file-preview__note"
            role="status"
            data-test="strategy-file-truncated-note"
          >
            文件超过 1 MiB，仅显示前 1 MiB，完整内容请下载
          </p>
          <template v-if="editableText">
            <SafeMarkdown
              v-if="markdownPreviewMode"
              :source="draft"
              data-test="strategy-file-markdown"
            />
            <StrategyConfigEditor
              v-else
              :model-value="draft"
              :disabled="!editableText"
              :format="editorFormat"
              :aria-label="editorAriaLabel"
              @update:model-value="onDraftUpdate"
            />
          </template>
          <SafeMarkdown
            v-else
            :source="content"
            data-test="strategy-file-markdown"
          />
        </template>
        <template v-else-if="view === 'text'">
          <p
            v-if="truncated"
            class="strategy-file-preview__note"
            role="status"
            data-test="strategy-file-truncated-note"
          >
            文件超过 1 MiB，仅显示前 1 MiB，完整内容请下载
          </p>
          <StrategyConfigEditor
            v-if="editableText"
            :model-value="draft"
            :disabled="!editableText"
            :format="editorFormat"
            :aria-label="editorAriaLabel"
            @update:model-value="onDraftUpdate"
          />
          <StrategyCodeViewer
            v-else
            :content="content"
            :language="language"
            :aria-label="viewerAriaLabel"
          />
        </template>
        <template v-else-if="view === 'log'">
          <div
            v-if="errorText"
            class="ds-alert ds-alert--danger strategy-file-preview__alert"
            role="alert"
            data-test="strategy-log-refresh-error"
          >
            <span>{{ errorText }}</span>
          </div>
          <p
            v-if="truncated"
            class="strategy-file-preview__note"
            role="status"
            data-test="strategy-log-truncated-note"
          >
            已省略更早内容
          </p>
          <p v-if="logSize !== null" class="strategy-file-preview__hint" data-test="strategy-log-size">
            文件大小：{{ formatBytes(logSize) }}
          </p>
          <pre class="strategy-file-preview__pre" data-test="strategy-log-content">{{ content }}</pre>
        </template>
      </template>

      <!-- 日志快捷入口（根外 logs_dir）：列表 + 尾部内容 + 手动刷新 + 下载 -->
      <template v-else>
        <div
          v-if="logsStatus === 'loading' && logs.length === 0"
          class="strategy-file-preview__state"
          role="status"
          data-test="strategy-logs-loading"
        >
          正在加载日志列表…
        </div>
        <div
          v-else-if="logsStatus === 'error'"
          class="ds-alert ds-alert--danger strategy-file-preview__alert"
          role="alert"
          data-test="strategy-logs-error"
        >
          <span>{{ logsError }}</span>
          <button
            type="button"
            class="ds-btn ds-btn--secondary ds-btn--sm"
            data-test="strategy-logs-retry"
            @click="loadLogsList(true)"
          >
            重试
          </button>
        </div>
        <div
          v-else-if="logsUnregistered"
          class="strategy-file-preview__state"
          data-test="strategy-logs-unregistered"
        >
          未登记日志目录
        </div>
        <div
          v-else-if="logsStatus === 'ready' && logs.length === 0"
          class="strategy-file-preview__state"
          data-test="strategy-logs-empty"
        >
          暂无日志文件
        </div>
        <template v-else-if="logsStatus === 'ready' || logs.length > 0">
          <ul class="strategy-file-preview__log-list" data-test="strategy-log-list">
            <li v-for="item in logs" :key="item.name">
              <button
                type="button"
                class="strategy-file-preview__log-item"
                :class="{ 'is-selected': selectedLogName === item.name }"
                :aria-pressed="selectedLogName === item.name ? 'true' : 'false'"
                :data-log-name="item.name"
                data-test="strategy-log-item"
                @click="selectLog(item.name)"
              >
                <span class="strategy-file-preview__log-name" data-test="strategy-log-name">
                  {{ item.name }}
                </span>
                <span class="strategy-file-preview__log-meta" data-test="strategy-log-meta">
                  {{ formatBytes(item.size) }} · {{ formatStrategyFileMtime(item.mtime) }}
                </span>
              </button>
            </li>
          </ul>
          <div
            v-if="!selectedLogName"
            class="strategy-file-preview__state"
            data-test="strategy-log-placeholder"
          >
            选择日志文件查看内容
          </div>
          <template v-else>
            <div
              v-if="logDetailStatus === 'loading'"
              class="strategy-file-preview__state"
              role="status"
              data-test="strategy-log-loading"
            >
              正在加载日志内容…
            </div>
            <div
              v-else-if="logDetailStatus === 'error'"
              class="ds-alert ds-alert--danger strategy-file-preview__alert"
              role="alert"
              data-test="strategy-log-error"
            >
              <span>{{ logDetailError }}</span>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm"
                data-test="strategy-log-retry"
                @click="reloadSelectedLog"
              >
                重试
              </button>
            </div>
            <template v-else-if="logDetailStatus === 'ready'">
              <p
                v-if="truncated"
                class="strategy-file-preview__note"
                role="status"
                data-test="strategy-log-truncated-note"
              >
                已省略更早内容
              </p>
              <pre class="strategy-file-preview__pre" data-test="strategy-log-content">{{ content }}</pre>
            </template>
          </template>
        </template>
      </template>
    </div>
  </div>
</template>

<style scoped>
.strategy-file-preview {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
}

.strategy-file-preview__meta {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--spacer-6) var(--spacer-10);
  padding-bottom: var(--spacer-6);
  border-bottom: 1px solid var(--border-neutral-l1);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  color: var(--text-secondary);
}

.strategy-file-preview__meta-name {
  font-family: var(--code-editor-font-family);
  font-size: var(--body-sm-font-size);
  font-weight: var(--font-weight-medium);
  color: var(--text-default);
  overflow-wrap: anywhere;
}

.strategy-file-preview__meta-tag {
  padding: var(--spacer-2) var(--spacer-6);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-sm);
  background: var(--bg-base-secondary);
  color: var(--text-secondary);
}

.strategy-file-preview__meta-item {
  white-space: nowrap;
}

.strategy-file-preview__meta-badge {
  padding: var(--spacer-2) var(--spacer-6);
  border-radius: var(--radius-sm);
  background: var(--bg-overlay-l2);
  color: var(--text-default);
  font-family: var(--code-terminal-font-family);
  font-weight: var(--font-weight-medium);
}

.strategy-file-preview__toolbar {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  flex-shrink: 0;
}

.strategy-file-preview__body {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
  overflow: auto;
}

.strategy-file-preview__state {
  padding: var(--spacer-16);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  text-align: center;
}

.strategy-file-preview__alert {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  margin-bottom: var(--spacer-8);
}

.strategy-file-preview__note {
  margin: 0 0 var(--spacer-8);
  padding: var(--spacer-6) var(--spacer-10);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-sm);
  background: var(--bg-base-secondary);
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-preview__hint {
  margin: 0;
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-preview__pre {
  flex: 1;
  min-height: 0;
  margin: 0;
  padding: var(--spacer-10);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-md);
  background: var(--bg-base-secondary);
  color: var(--text-default);
  font-family: var(--code-editor-font-family);
  font-size: var(--code-editor-font-size);
  line-height: var(--code-editor-line-height);
  overflow: auto;
  white-space: pre-wrap;
  overflow-wrap: anywhere;
}

.strategy-file-preview__log-list {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  max-height: 30vh;
  margin: 0;
  padding: 0;
  overflow: auto;
  list-style: none;
}

.strategy-file-preview__log-item {
  display: flex;
  align-items: baseline;
  justify-content: space-between;
  gap: var(--spacer-10);
  width: 100%;
  padding: var(--spacer-6) var(--spacer-10);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-sm);
  background: var(--bg-base-secondary);
  color: var(--text-default);
  font-family: var(--font-family-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  text-align: left;
  cursor: pointer;
}

/* #1375：hover 仅细指针设备生效，防触摸粘滞 */
@media (hover: hover) {
  .strategy-file-preview__log-item:hover {
    border-color: var(--border-neutral-l2);
  }
}

.strategy-file-preview__log-item:focus-visible {
  outline: var(--border-width-focus) solid var(--border-focus);
  outline-offset: 2px;
}

.strategy-file-preview__log-item.is-selected {
  border-color: var(--border-brand);
  background: var(--bg-card);
}

.strategy-file-preview__log-name {
  font-family: var(--code-terminal-font-family);
  font-weight: var(--font-weight-medium);
  overflow-wrap: anywhere;
}

.strategy-file-preview__log-meta {
  flex-shrink: 0;
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  white-space: nowrap;
}

.strategy-file-preview__save-success {
  margin-bottom: 0;
  border-color: var(--border-brand);
}

.strategy-file-preview__conflict {
  flex-direction: column;
  align-items: stretch;
  margin-bottom: var(--spacer-8);
}

.strategy-file-preview__conflict-head {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
}

.strategy-file-preview__conflict-actions {
  display: flex;
  flex-wrap: wrap;
  gap: var(--spacer-6);
}

.strategy-file-preview__conflict-error {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
}

.strategy-file-preview__conflict-compare {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: var(--spacer-8);
}

.strategy-file-preview__conflict-side {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  min-width: 0;
}

.strategy-file-preview__conflict-pre {
  max-height: 24vh;
  margin: 0;
  white-space: pre-wrap;
  overflow: auto;
  overflow-wrap: anywhere;
}

.strategy-file-preview__confirm {
  flex-direction: column;
  align-items: stretch;
  gap: var(--spacer-6);
  margin-bottom: var(--spacer-8);
}

.strategy-file-preview__confirm-title {
  margin: 0;
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
}

.strategy-file-preview__confirm-message {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-preview__confirm-actions {
  display: flex;
  flex-wrap: wrap;
  gap: var(--spacer-6);
}
</style>
