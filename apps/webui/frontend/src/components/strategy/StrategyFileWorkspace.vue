<script setup lang="ts">
/**
 * 策略文件工作区（#1313 只读浏览 / 预览 / 下载；#1314 文本编辑 / 显式保存 / ETag 冲突；
 * 契约 rest §2.14「策略文件工作区」/ §4；ADR 0099）。
 *
 * 左侧：已登记快捷入口固定分组（仅已登记项；`entry_source` 恒有；根外快捷入口在当前
 * 工作区内打开，不外部跳转）+ 根目录文件树（懒加载子目录、展开/折叠、缓存、刷新清缓存、
 * 名称过滤、隐藏文件切换、类型图标 / 大小 / 修改时间 / `BIN` / `LOG` / 已登记标记）。
 * 右侧：多标签预览 / 编辑（每个标签一个 `StrategyFilePreview`，重复打开同一文件复用并聚焦）；
 * 标签 dirty 圆点来自子预览的 `dirty-change` 上报；关闭 / 切换 dirty 标签前以
 * 内联 `role="dialog"` 确认（`useFocusTrap` 焦点移入 / 框内循环 / 关闭还原 + Esc 取消；
 * 确认关闭丢弃草稿，确认切换保留原标签草稿与 dirty）。
 *
 * 边界：文件管理写操作归 #1315（#1380 起改为同目录重命名 + 每行「⋯」菜单：文件 = 重命名 / 下载 / 删除，
 * 目录 = 重命名 / 删除；F2 在行聚焦时打开重命名；删除进回收站可恢复，受保护登记集合走强确认）、
 * 操作记录 / 回收站历史 / 恢复归 #1316（本组件只接文本保存与未保存确认的对话框）；
 * #1381 起工具栏移到内容标题行右侧（图标按钮组 + 更多菜单，去掉与浮窗标题栏重复的标题）、
 * 支持从本机拖入与粘贴上传（落点规则 / 整批预检 / 批量冲突对话框的替换与取消，受保护项仍强确认），
 * 单文件上传对话框与拖入 / 粘贴共用 `strategyFileUpload.ts` 的同一批量上传引擎（不产生第二套实现）；
 * 状态门禁以服务端响应的 `state` / `editable` / `read_only_reason` 为准。
 * 切换策略由宿主以 `:key="strategyId"` 重挂载（本组件同时 watch strategyId 自重置）。
 */
import { computed, onBeforeUnmount, onMounted, reactive, ref, watch } from 'vue'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import { formatBytes } from '@/composables/format'
import { useFocusTrap, type FocusTrapHandle } from '@/composables/useFocusTrap'
import StrategyFileAuditPanel from '@/components/strategy/StrategyFileAuditPanel.vue'
import StrategyFilePreview from '@/components/strategy/StrategyFilePreview.vue'
import StrategyFileTrashPanel from '@/components/strategy/StrategyFileTrashPanel.vue'
import Icon from '@/components/shared/Icon.vue'
import MoreMenu, { type MoreMenuItem } from '@/components/shared/MoreMenu.vue'
import { triggerStrategyFileDownload } from '@/components/strategy/strategyFileDownload'
import {
  findUploadConflict,
  joinDirectoryPath,
  parentDirectory,
  type UploadBatchItem,
  type UploadConflictRow,
} from '@/components/strategy/strategyFileUpload'
import {
  entryIconName,
  StrategyFileIcon,
  strategyShortcutIconName,
  strategyTabIconName,
} from '@/components/strategy/strategyFileIcons'
import {
  strategyFileBaseName,
  strategyFileErrorText,
  strategyFileOperationErrorText,
} from '@/components/strategy/strategyFileText'
import type { StrategyFileTab } from '@/components/strategy/strategyFileWorkspaceTypes'
import type {
  StrategyFileBackupKind,
  StrategyFileKind,
  StrategyWorkspaceEntry,
  StrategyWorkspaceShortcut,
  StrategyWorkspaceState,
  StrategyWorkspaceTrashItem,
} from '@/types/api'

const props = defineProps<{
  strategyId: string
}>()

type TreeDirStatus = 'loading' | 'ready' | 'error'

interface TreeRow {
  key: string
  depth: number
  entry?: StrategyWorkspaceEntry
  status?: 'loading' | 'error'
  dirPath?: string
  message?: string
}

const workspaceState = ref<StrategyWorkspaceState | null>(null)
const shortcuts = ref<StrategyWorkspaceShortcut[]>([])
const entriesByDir = ref<Record<string, StrategyWorkspaceEntry[]>>({})
const dirStatus = reactive<Record<string, TreeDirStatus>>({})
const dirError = reactive<Record<string, string>>({})
const rootStatus = ref<'loading' | 'ready' | 'error'>('loading')
const rootError = ref('')
const expandedPaths = ref<string[]>([])
const showHidden = ref(false)
const filter = ref('')
const tabs = ref<StrategyFileTab[]>([])
const activeTabKey = ref<string | null>(null)
// 每个标签的 dirty（由子 Preview 的 dirty-change 事件上报；不保存任何文件内容）
const dirtyByTab = reactive<Record<string, boolean>>({})
interface PendingUnsaved {
  kind: 'close' | 'switch'
  label: string
  targetLabel?: string
  apply: () => void
}
const pendingUnsaved = ref<PendingUnsaved | null>(null)
const unsavedDialogEl = ref<HTMLElement | null>(null)
const unsavedCancelEl = ref<HTMLButtonElement | null>(null)

// #1315 文件管理：操作错误提示与新建 / 上传 / 重命名 / 强确认对话框（#1380）
const operationError = ref('')
type CreateKind = 'file' | 'directory'
const createDialog = ref<{ kind: CreateKind } | null>(null)
const createPath = ref('')
const createSubmitting = ref(false)
const createDialogEl = ref<HTMLElement | null>(null)
const createInputEl = ref<HTMLInputElement | null>(null)
const uploadDialog = ref(false)
const uploadFile = ref<File | null>(null)
const uploadTarget = ref('')
const uploadSubmitting = ref(false)
const uploadDialogEl = ref<HTMLElement | null>(null)
const uploadTargetEl = ref<HTMLInputElement | null>(null)
// #1381 选中目录 / 拖入与粘贴 / 批量冲突对话框
const selectedEntryPath = ref<string | null>(null)
const dragOverDirectory = ref<string | null>(null)
const isDragOver = ref(false)
interface UploadBatch {
  items: UploadBatchItem[]
  /** 来源是否为上传对话框（决定成功结束后是否关闭对话框） */
  dialog: boolean
  nextIndex: number
  succeeded: boolean
  failed: boolean
}
interface ConflictDialogState {
  conflicts: UploadConflictRow[]
  batch: UploadBatch
}
const conflictDialog = ref<ConflictDialogState | null>(null)
const conflictDialogEl = ref<HTMLElement | null>(null)
const conflictCancelEl = ref<HTMLButtonElement | null>(null)
const renameDialog = ref<{ path: string; name: string; directory: string } | null>(null)
const renameName = ref('')
const renameSubmitting = ref(false)
const renameDialogEl = ref<HTMLElement | null>(null)
const renameInputEl = ref<HTMLInputElement | null>(null)
interface PendingConfirm {
  message: string
  run: () => Promise<void> | void
  /** 取消时中止批次（#1381）；未提供时仅关闭确认框 */
  cancel?: () => void
}
const pendingConfirm = ref<PendingConfirm | null>(null)
const confirmDialogEl = ref<HTMLElement | null>(null)
const confirmCancelEl = ref<HTMLButtonElement | null>(null)

// #1316 操作记录 / 回收站面板与恢复确认框
type WorkspacePanel = 'audit' | 'trash'
const activePanel = ref<WorkspacePanel | null>(null)
const auditPanelRef = ref<InstanceType<typeof StrategyFileAuditPanel> | null>(null)
const trashPanelRef = ref<InstanceType<typeof StrategyFileTrashPanel> | null>(null)
const restoreDialog = ref<{
  backupId: number
  originalPath: string
  kind: StrategyFileBackupKind
} | null>(null)
const restoreTarget = ref('')
const restoreSubmitting = ref(false)
const restoreDialogEl = ref<HTMLElement | null>(null)
const restoreInputEl = ref<HTMLInputElement | null>(null)

type ActiveDialog = 'unsaved' | 'confirm' | 'conflict' | 'create' | 'upload' | 'rename' | 'restore'
/** 任一时刻只渲染一个 modal 对话框：强确认 / 未保存优先，其次输入对话框（底层状态保留）。 */
const visibleDialog = computed<ActiveDialog | null>(() => {
  if (pendingConfirm.value !== null) return 'confirm'
  if (pendingUnsaved.value !== null) return 'unsaved'
  if (conflictDialog.value !== null) return 'conflict'
  if (createDialog.value !== null) return 'create'
  if (uploadDialog.value) return 'upload'
  if (renameDialog.value !== null) return 'rename'
  if (restoreDialog.value !== null) return 'restore'
  return null
})
/** 操作类模态（输入 / 强确认）打开期间不让背景标签交互弹出第二层模态 */
const operationDialogOpen = computed<boolean>(() => (
  pendingConfirm.value !== null
  || conflictDialog.value !== null
  || createDialog.value !== null
  || uploadDialog.value
  || renameDialog.value !== null
  || restoreDialog.value !== null
))

// 各对话框的焦点管理（A9）：仅当前唯一可见的对话框激活焦点陷阱，
// 打开时移入焦点、框内循环、关闭 / 让位时还原触发元素。
const unsavedTrap = useFocusTrap({
  active: computed(() => visibleDialog.value === 'unsaved'),
  container: unsavedDialogEl,
  initialFocus: unsavedCancelEl,
})
const createTrap = useFocusTrap({
  active: computed(() => visibleDialog.value === 'create'),
  container: createDialogEl,
  initialFocus: createInputEl,
})
const uploadTrap = useFocusTrap({
  active: computed(() => visibleDialog.value === 'upload'),
  container: uploadDialogEl,
  initialFocus: uploadTargetEl,
})
const renameTrap = useFocusTrap({
  active: computed(() => visibleDialog.value === 'rename'),
  container: renameDialogEl,
  initialFocus: renameInputEl,
})
const confirmTrap = useFocusTrap({
  active: computed(() => visibleDialog.value === 'confirm'),
  container: confirmDialogEl,
  initialFocus: confirmCancelEl,
})
const conflictTrap = useFocusTrap({
  active: computed(() => visibleDialog.value === 'conflict'),
  container: conflictDialogEl,
  initialFocus: conflictCancelEl,
})
const restoreTrap = useFocusTrap({
  active: computed(() => visibleDialog.value === 'restore'),
  container: restoreDialogEl,
  initialFocus: restoreInputEl,
})

/** Esc 只由 overlayStack 真实栈顶响应（一次只关最顶层；焦点陷阱负责还原触发元素）。 */
const dialogClosers: Array<{ trap: FocusTrapHandle; close: () => void }> = [
  { trap: confirmTrap, close: cancelConfirm },
  { trap: unsavedTrap, close: cancelUnsaved },
  { trap: conflictTrap, close: cancelConflictDialog },
  { trap: createTrap, close: closeCreateDialog },
  { trap: uploadTrap, close: closeUploadDialog },
  { trap: renameTrap, close: closeRenameDialog },
  { trap: restoreTrap, close: closeRestoreDialog },
]

function onDialogKeydown(event: KeyboardEvent): void {
  if (event.key !== 'Escape') return
  for (const entry of dialogClosers) {
    if (entry.trap.isTopmost()) {
      entry.close()
      return
    }
  }
}

let treeSession = 0
let alive = true
const dirRequests: Record<string, number> = {}

const visibleShortcuts = computed<StrategyWorkspaceShortcut[]>(() => (
  shortcuts.value.filter(shortcut => shortcut.registered !== false)
))

const stateLabel = computed<string>(() => {
  if (workspaceState.value === 'read_only') return '只读'
  if (workspaceState.value === 'writable') return '可写'
  return ''
})

/** 当前选中项所在目录（无选中 = 根目录；选中文件 = 其父目录；#1381 落点规则） */
const selectedDirectory = computed<string>(() => {
  const selected = selectedEntryPath.value
  if (!selected) return ''
  const entry = findLoadedEntry(selected)
  if (entry?.type === 'directory') return entry.path
  return parentDirectory(selected)
})

/** 拖入落点（拖到目录行 → 该目录；否则选中目录；无选中 → 根目录） */
function resolveDropTarget(directoryFromEvent: string | null): string {
  return directoryFromEvent ?? selectedDirectory.value
}
const dropTargetDirectory = computed<string>(() => resolveDropTarget(dragOverDirectory.value))
const dropTargetLabel = computed<string>(() => dropTargetDirectory.value || '根目录')

const toolbarMenuItems = computed<MoreMenuItem[]>(() => [
  {
    key: 'audit',
    label: activePanel.value === 'audit' ? '操作记录（已打开）' : '操作记录',
    icon: 'history',
    testId: 'strategy-file-action-audit',
  },
  {
    key: 'trash',
    label: activePanel.value === 'trash' ? '回收站 / 历史（已打开）' : '回收站 / 历史',
    icon: 'Delete',
    testId: 'strategy-file-action-trash',
  },
])

function onToolbarMenuSelect(key: string): void {
  if (key === 'audit' || key === 'trash') togglePanel(key)
}

const activeTab = computed<StrategyFileTab | null>(() => (
  tabs.value.find(tab => tab.key === activeTabKey.value) ?? null
))

const unsavedMessage = computed<string>(() => {
  const pending = pendingUnsaved.value
  if (!pending) return ''
  if (pending.kind === 'close') {
    return `文件「${pending.label}」有未保存的修改，关闭将丢弃这些修改。`
  }
  if (pending.targetLabel) {
    return `文件「${pending.label}」有未保存的修改，确认切换到「${pending.targetLabel}」？`
  }
  return `文件「${pending.label}」有未保存的修改，确认继续切换？`
})

const unsavedConfirmText = computed<string>(() => (
  pendingUnsaved.value?.kind === 'close' ? '丢弃并关闭' : '确认切换'
))

function depthClass(depth: number): string {
  return `strategy-file-tree__row--depth-${Math.min(depth, 4)}`
}

function iconForEntry(entry: StrategyWorkspaceEntry): string {
  return entryIconName(entry, expandedPaths.value.includes(entry.path))
}

function isRowEntryExpanded(row: TreeRow): boolean {
  return row.entry !== undefined && expandedPaths.value.includes(row.entry.path)
}

function onRowClick(row: TreeRow): void {
  if (row.entry) onEntryClick(row.entry)
}

function retryRow(row: TreeRow): void {
  if (row.dirPath) void loadDirectory(row.dirPath, treeSession)
}

const treeRows = computed<TreeRow[]>(() => {
  const rows: TreeRow[] = []
  const query = filter.value.trim().toLowerCase()
  const matches = (entry: StrategyWorkspaceEntry): boolean => (
    !query || entry.name.toLowerCase().includes(query)
  )
  const visit = (dirPath: string, depth: number): void => {
    const entries = entriesByDir.value[dirPath] ?? []
    for (const entry of entries) {
      if (!matches(entry)) continue
      rows.push({ key: `entry:${entry.path}`, depth, entry })
      if (entry.type !== 'directory' || !expandedPaths.value.includes(entry.path)) continue
      const status = dirStatus[entry.path]
      if (status === 'error') {
        rows.push({
          key: `error:${entry.path}`,
          depth: depth + 1,
          status: 'error',
          dirPath: entry.path,
          message: dirError[entry.path] ?? '',
        })
      } else if (status !== 'ready') {
        rows.push({
          key: `loading:${entry.path}`,
          depth: depth + 1,
          status: 'loading',
          dirPath: entry.path,
        })
      } else {
        visit(entry.path, depth + 1)
      }
    }
  }
  visit('', 0)
  return rows
})

function resetWorkspaceState(): void {
  treeSession += 1
  workspaceState.value = null
  shortcuts.value = []
  entriesByDir.value = {}
  for (const key of Object.keys(dirStatus)) delete dirStatus[key]
  for (const key of Object.keys(dirError)) delete dirError[key]
  rootStatus.value = 'loading'
  rootError.value = ''
  expandedPaths.value = []
  showHidden.value = false
  filter.value = ''
  tabs.value = []
  activeTabKey.value = null
  for (const key of Object.keys(dirtyByTab)) delete dirtyByTab[key]
  pendingUnsaved.value = null
  operationError.value = ''
  selectedEntryPath.value = null
  dragOverDirectory.value = null
  isDragOver.value = false
  conflictDialog.value = null
  createDialog.value = null
  createPath.value = ''
  createSubmitting.value = false
  uploadDialog.value = false
  uploadFile.value = null
  uploadTarget.value = ''
  uploadSubmitting.value = false
  renameDialog.value = null
  renameName.value = ''
  renameSubmitting.value = false
  pendingConfirm.value = null
  activePanel.value = null
  restoreDialog.value = null
  restoreTarget.value = ''
  restoreSubmitting.value = false
}

async function loadDirectory(path: string, session: number): Promise<void> {
  const requestId = (dirRequests[path] = (dirRequests[path] ?? 0) + 1)
  dirStatus[path] = 'loading'
  dirError[path] = ''
  try {
    const resp = await strategiesApi.files(props.strategyId, {
      path,
      showHidden: showHidden.value,
    })
    if (!alive || session !== treeSession || dirRequests[path] !== requestId) return
    entriesByDir.value = {
      ...entriesByDir.value,
      [path]: Array.isArray(resp.entries) ? resp.entries : [],
    }
    if (resp.state === 'read_only' || resp.state === 'writable') workspaceState.value = resp.state
    dirStatus[path] = 'ready'
  } catch (error) {
    if (!alive || session !== treeSession || dirRequests[path] !== requestId) return
    dirError[path] = strategyFileErrorText(error)
    dirStatus[path] = 'error'
  }
}

async function reloadTree(): Promise<void> {
  const session = ++treeSession
  rootStatus.value = 'loading'
  rootError.value = ''
  const expanded = [...expandedPaths.value]
  entriesByDir.value = {}
  for (const key of Object.keys(dirStatus)) delete dirStatus[key]
  for (const key of Object.keys(dirError)) delete dirError[key]
  dirStatus[''] = 'loading'
  for (const path of expanded) dirStatus[path] = 'loading'
  try {
    const resp = await strategiesApi.files(props.strategyId, {
      path: '',
      showHidden: showHidden.value,
    })
    if (!alive || session !== treeSession) return
    workspaceState.value = resp.state === 'read_only' || resp.state === 'writable'
      ? resp.state
      : null
    shortcuts.value = Array.isArray(resp.shortcuts) ? resp.shortcuts : []
    entriesByDir.value = { '': Array.isArray(resp.entries) ? resp.entries : [] }
    dirStatus[''] = 'ready'
    rootStatus.value = 'ready'
  } catch (error) {
    if (!alive || session !== treeSession) return
    rootError.value = strategyFileErrorText(error)
    rootStatus.value = 'error'
    delete dirStatus['']
    return
  }
  for (const path of expanded) {
    await loadDirectory(path, session)
  }
}

function toggleDirectory(entry: StrategyWorkspaceEntry): void {
  if (entry.type !== 'directory') return
  if (expandedPaths.value.includes(entry.path)) {
    expandedPaths.value = expandedPaths.value.filter(path => path !== entry.path)
    return
  }
  expandedPaths.value = [...expandedPaths.value, entry.path]
  const status = dirStatus[entry.path]
  if (status !== 'ready' && status !== 'loading') {
    void loadDirectory(entry.path, treeSession)
  }
}

function onEntryClick(entry: StrategyWorkspaceEntry): void {
  selectedEntryPath.value = entry.path
  if (entry.type === 'directory') {
    toggleDirectory(entry)
    return
  }
  openPathTab(entry.path, entry.name, entry)
}

function onTabDirtyChange(key: string, dirty: boolean): void {
  if (dirty) dirtyByTab[key] = true
  else delete dirtyByTab[key]
}

function activeTabIsDirty(): boolean {
  return activeTabKey.value !== null && dirtyByTab[activeTabKey.value] === true
}

/** 切换活动标签：活动标签 dirty 时先弹确认；确认后切换（原标签草稿与 dirty 保留） */
function requestActivateTab(key: string, after?: () => void): void {
  if (pendingUnsaved.value || operationDialogOpen.value) return
  if (!tabs.value.some(tab => tab.key === key)) return
  if (activeTabKey.value === key) {
    after?.()
    return
  }
  if (activeTabIsDirty()) {
    const source = activeTab.value
    const target = tabs.value.find(tab => tab.key === key)
    pendingUnsaved.value = {
      kind: 'switch',
      label: source?.label ?? '',
      targetLabel: target?.label,
      apply: () => {
        activeTabKey.value = key
        after?.()
      },
    }
    return
  }
  activeTabKey.value = key
  after?.()
}

/** 打开标签（新文件或已有标签）：从 dirty 活动标签打开新标签前先弹确认 */
function ensureTabOpen(tab: StrategyFileTab): void {
  if (pendingUnsaved.value || operationDialogOpen.value) return
  if (tabs.value.some(item => item.key === tab.key)) {
    requestActivateTab(tab.key)
    return
  }
  if (activeTabIsDirty()) {
    const source = activeTab.value
    pendingUnsaved.value = {
      kind: 'switch',
      label: source?.label ?? '',
      targetLabel: tab.label,
      apply: () => {
        tabs.value.push(tab)
        activeTabKey.value = tab.key
      },
    }
    return
  }
  tabs.value.push(tab)
  activeTabKey.value = tab.key
}

function openPathTab(
  path: string,
  label?: string,
  initialEntry?: StrategyWorkspaceEntry,
): void {
  ensureTabOpen({
    key: `path:${path}`,
    label: label || strategyFileBaseName(path),
    source: 'path',
    path,
    initialEntry,
  })
}

function openKindTab(kind: StrategyFileKind, label: string): void {
  ensureTabOpen({ key: `kind:${kind}`, label, source: 'kind', kind })
}

function openLogsTab(): void {
  ensureTabOpen({ key: 'logs', label: '日志', source: 'logs' })
}

function openShortcut(shortcut: StrategyWorkspaceShortcut): void {
  if (shortcut.kind === 'log_dir' || shortcut.key === 'logs') {
    openLogsTab()
    return
  }
  if (shortcut.in_root && typeof shortcut.path === 'string' && shortcut.path.length > 0) {
    openPathTab(shortcut.path, shortcut.label)
    return
  }
  const kind = shortcut.key as StrategyFileKind
  openKindTab(kind, shortcut.label)
}

function activateTab(key: string): void {
  requestActivateTab(key)
}

/** 标签列表键盘漫游（WAI-ARIA tabs）：ArrowLeft/Right 循环、Home/End 到两端并聚焦活动标签 */
function onTablistKeydown(event: KeyboardEvent): void {
  if (tabs.value.length === 0) return
  const currentIndex = tabs.value.findIndex(tab => tab.key === activeTabKey.value)
  let nextIndex = -1
  if (event.key === 'ArrowRight') nextIndex = (currentIndex + 1) % tabs.value.length
  else if (event.key === 'ArrowLeft') {
    nextIndex = (currentIndex - 1 + tabs.value.length) % tabs.value.length
  } else if (event.key === 'Home') nextIndex = 0
  else if (event.key === 'End') nextIndex = tabs.value.length - 1
  if (nextIndex < 0 || nextIndex >= tabs.value.length) return
  event.preventDefault()
  const nextTab = tabs.value[nextIndex]
  const buttons = (event.currentTarget as HTMLElement | null)
    ?.querySelectorAll<HTMLElement>('[role="tab"]')
  requestActivateTab(nextTab.key, () => {
    buttons?.[nextIndex]?.focus()
  })
}

function closeTabNow(key: string): void {
  const index = tabs.value.findIndex(tab => tab.key === key)
  if (index < 0) return
  tabs.value.splice(index, 1)
  delete dirtyByTab[key]
  if (activeTabKey.value === key) {
    const next = tabs.value[index] ?? tabs.value[index - 1] ?? null
    activeTabKey.value = next?.key ?? null
  }
}

/** 关闭标签：dirty 标签先确认（丢弃草稿关闭）；确认后自动选中相邻标签不再二次确认 */
function closeTab(key: string): void {
  if (pendingUnsaved.value || operationDialogOpen.value) return
  const index = tabs.value.findIndex(tab => tab.key === key)
  if (index < 0) return
  const tab = tabs.value[index]
  if (dirtyByTab[key] === true) {
    pendingUnsaved.value = {
      kind: 'close',
      label: tab.label,
      apply: () => closeTabNow(key),
    }
    return
  }
  closeTabNow(key)
}

function confirmUnsaved(): void {
  const pending = pendingUnsaved.value
  if (!pending) return
  pendingUnsaved.value = null
  pending.apply()
}

function cancelUnsaved(): void {
  pendingUnsaved.value = null
}

// ===== #1315 文件管理（新建 / 上传 / 同目录重命名 / 下载 / 删除，以服务端 state 为门禁权威；#1380）=====
function findLoadedEntry(path: string): StrategyWorkspaceEntry | undefined {
  for (const entries of Object.values(entriesByDir.value)) {
    const found = entries.find(entry => entry.path === path)
    if (found) return found
  }
  return undefined
}

function isEntryExe(entry: StrategyWorkspaceEntry): boolean {
  return entry.read_only_reason === 'entry_exe'
    || (entry.executable === true && entry.binary === true)
}

function isProtectedEntry(entry: StrategyWorkspaceEntry): boolean {
  return isEntryExe(entry) || entry.is_log === true || entry.registered === true
}

function directoryContainsProtected(dirPath: string): boolean {
  const prefix = `${dirPath}/`
  for (const entries of Object.values(entriesByDir.value)) {
    for (const entry of entries) {
      if (entry.path.startsWith(prefix)
        && (entry.registered === true || entry.is_log === true)) return true
    }
  }
  return false
}

function showOperationError(error: unknown, context: 'general' | 'upload' = 'general'): void {
  operationError.value = strategyFileOperationErrorText(error, context)
}

/** 删除 / 重命名成功后关闭受影响的已打开标签（精确路径或目录前缀），并修正活动标签 */
function closeTabsUnderPath(path: string): void {
  const prefix = `${path}/`
  const removedKeys = tabs.value
    .filter(tab => tab.source === 'path' && typeof tab.path === 'string'
      && (tab.path === path || tab.path.startsWith(prefix)))
    .map(tab => tab.key)
  if (removedKeys.length === 0) return
  const activeIndex = tabs.value.findIndex(tab => tab.key === activeTabKey.value)
  const activeRemoved = activeTabKey.value !== null && removedKeys.includes(activeTabKey.value)
  tabs.value = tabs.value.filter(tab => !removedKeys.includes(tab.key))
  for (const key of removedKeys) delete dirtyByTab[key]
  if (activeRemoved) {
    const fallback = tabs.value[Math.min(activeIndex, tabs.value.length - 1)] ?? null
    activeTabKey.value = fallback?.key ?? null
  }
}

/** 删除命中选中项或其祖先时清空选中（#1381 落点规则） */
function clearSelectionUnderPath(path: string): void {
  const selected = selectedEntryPath.value
  if (!selected) return
  if (selected === path || selected.startsWith(`${path}/`)) selectedEntryPath.value = null
}

/** 重命名命中选中项（或其祖先目录）时同步选中路径（#1381） */
function renameSelectionPath(from: string, to: string): void {
  const selected = selectedEntryPath.value
  if (!selected) return
  if (selected === from) selectedEntryPath.value = to
  else if (selected.startsWith(`${from}/`)) selectedEntryPath.value = `${to}${selected.slice(from.length)}`
}

function confirmOk(): void {
  const pending = pendingConfirm.value
  if (!pending) return
  pendingConfirm.value = null
  void Promise.resolve(pending.run()).catch((error: unknown) => { showOperationError(error) })
}

function cancelConfirm(): void {
  const pending = pendingConfirm.value
  pendingConfirm.value = null
  pending?.cancel?.()
}

// --- 新建空文件 / 目录（两态皆可）---
function openCreateDialog(kind: CreateKind): void {
  if (pendingUnsaved.value || pendingConfirm.value || conflictDialog.value !== null) return
  closeUploadDialog()
  closeRenameDialog()
  closeRestoreDialog()
  operationError.value = ''
  createPath.value = ''
  createDialog.value = { kind }
}

function closeCreateDialog(): void {
  createDialog.value = null
  createSubmitting.value = false
}

async function submitCreate(): Promise<void> {
  const dialog = createDialog.value
  if (!dialog || createSubmitting.value) return
  const path = createPath.value.trim()
  if (!path) {
    operationError.value = '请输入根相对路径'
    return
  }
  createSubmitting.value = true
  try {
    await strategiesApi.filesCreate(props.strategyId, { path, kind: dialog.kind })
    operationError.value = ''
    createDialog.value = null
    await reloadTree()
  } catch (error) {
    showOperationError(error)
  } finally {
    createSubmitting.value = false
  }
}

// --- 上传（#1381：单文件对话框与拖入 / 粘贴走同一批量引擎；冲突统一走冲突对话框）---
function uploadOverwriteMessage(path: string, entry: StrategyWorkspaceEntry): string {
  if (isEntryExe(entry)) {
    return `将覆盖入口可执行文件「${path}」，可能影响策略启动；已有执行权限位将保留。`
  }
  if (entry.is_log === true) {
    return `将覆盖日志文件「${path}」，历史日志内容将被替换，覆盖后不可撤销。`
  }
  if (entry.registered === true) {
    return `将覆盖已登记文件「${path}」，可能影响策略运行与登记路径。`
  }
  return `目标「${path}」已存在，覆盖后不可撤销。`
}

function openUploadDialog(): void {
  if (pendingUnsaved.value || pendingConfirm.value || conflictDialog.value !== null) return
  closeCreateDialog()
  closeRenameDialog()
  closeRestoreDialog()
  operationError.value = ''
  uploadFile.value = null
  uploadTarget.value = ''
  uploadDialog.value = true
}

function closeUploadDialog(): void {
  uploadDialog.value = false
  uploadSubmitting.value = false
  uploadFile.value = null
  uploadTarget.value = ''
}

function onUploadFileChange(event: Event): void {
  const input = event.target as HTMLInputElement | null
  const file = input?.files?.[0] ?? null
  uploadFile.value = file
  if (file) uploadTarget.value = file.name
}

function submitUpload(): void {
  if (!uploadDialog.value || uploadSubmitting.value) return
  const file = uploadFile.value
  if (!file) {
    operationError.value = '请选择要上传的文件'
    return
  }
  const path = uploadTarget.value.trim()
  if (!path) {
    operationError.value = '请输入目标路径'
    return
  }
  operationError.value = ''
  const existing = findLoadedEntry(path)
  if (workspaceState.value === 'read_only' && existing) {
    operationError.value = '只读状态不可覆盖已有文件'
    return
  }
  const item: UploadBatchItem = { file, path, confirm: false }
  if (existing) {
    openConflictDialog([item], [{ path, entry: existing }], true)
    return
  }
  beginUploadBatch([item], true)
}

function makeUploadBatch(items: UploadBatchItem[], dialog: boolean): UploadBatch {
  return { items, dialog, nextIndex: 0, succeeded: false, failed: false }
}

function beginUploadBatch(items: UploadBatchItem[], dialog: boolean): void {
  if (uploadSubmitting.value) return
  operationError.value = ''
  void continueUploadBatch(makeUploadBatch(items, dialog))
}

async function continueUploadBatch(batch: UploadBatch): Promise<void> {
  uploadSubmitting.value = true
  while (batch.nextIndex < batch.items.length) {
    const index = batch.nextIndex
    const item = batch.items[index]
    try {
      await strategiesApi.filesUpload(props.strategyId, item.path, item.file, item.confirm)
      batch.succeeded = true
      batch.nextIndex = index + 1
    } catch (error) {
      if (!item.confirm && error instanceof ApiError && error.body?.code === 'confirmation_required') {
        item.confirm = true
        uploadSubmitting.value = false
        pendingConfirm.value = {
          message: '该操作涉及受保护文件，需要确认后才能继续。',
          run: async () => { await continueUploadBatch(batch) },
          cancel: () => { void finishUploadBatch(batch) },
        }
        return
      }
      if (!item.confirm && error instanceof ApiError && error.body?.code === 'file_exists') {
        uploadSubmitting.value = false
        conflictDialog.value = {
          conflicts: [{ path: item.path }],
          batch,
        }
        return
      }
      showOperationError(error, 'upload')
      batch.failed = true
      batch.nextIndex = index + 1
    }
  }
  await finishUploadBatch(batch)
}

async function finishUploadBatch(batch: UploadBatch): Promise<void> {
  uploadSubmitting.value = false
  if (batch.dialog && batch.succeeded && !batch.failed) closeUploadDialog()
  if (batch.succeeded) {
    await reloadTree()
    if (activePanel.value === 'audit') void auditPanelRef.value?.refresh()
  }
}

function openConflictDialog(
  items: UploadBatchItem[],
  conflicts: UploadConflictRow[],
  dialog: boolean,
): void {
  conflictDialog.value = { conflicts, batch: makeUploadBatch(items, dialog) }
}

function protectedConflictRows(rows: UploadConflictRow[]): UploadConflictRow[] {
  return rows.filter(row => row.entry !== undefined && isProtectedEntry(row.entry))
}

function conflictProtectedMessage(rows: UploadConflictRow[]): string {
  return rows
    .map(row => (row.entry ? uploadOverwriteMessage(row.path, row.entry) : ''))
    .filter(text => text.length > 0)
    .join('\n')
}

function confirmConflictReplace(): void {
  const dialog = conflictDialog.value
  if (!dialog) return
  conflictDialog.value = null
  const batch = dialog.batch
  // 只对本地已知条目置 confirm=true：服务端 409 file_exists 产生的未知冲突条目保持
  // confirm=false 重试，由服务端对受保护目标返回 confirmation_required 再走强确认，
  // 避免竞态目标实为受保护（exe / 日志 / 已登记）时绕过强确认。
  const knownConflictPaths = new Set(
    dialog.conflicts.filter(row => row.entry !== undefined).map(row => row.path),
  )
  for (const item of batch.items) {
    if (knownConflictPaths.has(item.path)) item.confirm = true
  }
  const protectedRows = protectedConflictRows(dialog.conflicts)
  if (protectedRows.length > 0) {
    pendingConfirm.value = {
      message: conflictProtectedMessage(protectedRows),
      run: async () => { await continueUploadBatch(batch) },
      cancel: () => { void finishUploadBatch(batch) },
    }
    return
  }
  void continueUploadBatch(batch)
}

function cancelConflictDialog(): void {
  const dialog = conflictDialog.value
  if (!dialog) return
  conflictDialog.value = null
  void finishUploadBatch(dialog.batch)
}

async function listDirectoryForUpload(dir: string): Promise<StrategyWorkspaceEntry[]> {
  try {
    const resp = await strategiesApi.files(props.strategyId, { path: dir, showHidden: true })
    if (resp.state === 'read_only' || resp.state === 'writable') workspaceState.value = resp.state
    return Array.isArray(resp.entries) ? resp.entries : []
  } catch (error) {
    // fail-closed：仅当该目录已加载过才回落缓存；未加载目录无法判冲突，上抛让整批中止
    const cached = entriesByDir.value[dir]
    if (cached !== undefined) return cached
    throw error
  }
}

/** 拖入 / 粘贴整批预检：按父目录查服务端最新目录列表判冲突；只读态有冲突整批放弃 */
async function handleIncomingFiles(
  files: File[],
  targetDirectory: string,
): Promise<void> {
  if (files.length === 0 || uploadSubmitting.value) return
  if (visibleDialog.value !== null) return
  const items: UploadBatchItem[] = files.map(file => ({
    file,
    path: joinDirectoryPath(targetDirectory, file.name),
    confirm: false,
  }))
  operationError.value = ''
  uploadSubmitting.value = true
  let entries: StrategyWorkspaceEntry[]
  try {
    entries = await listDirectoryForUpload(targetDirectory)
    if (!alive) return
  } catch (error) {
    showOperationError(error, 'upload')
    return
  } finally {
    uploadSubmitting.value = false
  }
  const conflicts: UploadConflictRow[] = []
  for (const item of items) {
    const entry = findUploadConflict(entries, item.path)
    if (entry) conflicts.push({ path: item.path, entry })
  }
  if (conflicts.length === 0) {
    beginUploadBatch(items, false)
    return
  }
  if (workspaceState.value === 'read_only') {
    operationError.value = '只读状态不可覆盖已有文件'
    return
  }
  openConflictDialog(items, conflicts, false)
}

function clearDragState(): void {
  dragOverDirectory.value = null
  isDragOver.value = false
}

function directoryPathFromTarget(target: EventTarget | null): string | null {
  const element = target instanceof Element ? target : null
  const dirRow = element?.closest('[data-entry-type="directory"][data-entry-path]')
  const path = dirRow?.getAttribute('data-entry-path')
  return typeof path === 'string' && path.length > 0 ? path : null
}

function onWorkspaceDragOver(event: DragEvent): void {
  const dataTransfer = event.dataTransfer
  if (!dataTransfer) return
  const types = Array.from(dataTransfer.types ?? [])
  const files = Array.from(dataTransfer.files ?? [])
  if (!types.includes('Files') && files.length === 0) return
  event.preventDefault()
  if (visibleDialog.value !== null || uploadSubmitting.value) return
  dragOverDirectory.value = directoryPathFromTarget(event.target)
  isDragOver.value = true
}

function onWorkspaceDragLeave(event: DragEvent): void {
  const current = event.currentTarget instanceof HTMLElement ? event.currentTarget : null
  const related = event.relatedTarget instanceof Node ? event.relatedTarget : null
  if (current && related && current.contains(related)) return
  clearDragState()
}

function onWorkspaceDrop(event: DragEvent): void {
  const dataTransfer = event.dataTransfer
  const files = Array.from(dataTransfer?.files ?? [])
  const types = Array.from(dataTransfer?.types ?? [])
  const targetDirectory = resolveDropTarget(directoryPathFromTarget(event.target))
  clearDragState()
  if (files.length === 0) {
    if (types.includes('Files')) event.preventDefault()
    return
  }
  event.preventDefault()
  if (visibleDialog.value !== null || uploadSubmitting.value) return
  void handleIncomingFiles(files, targetDirectory)
}

function isEditableTarget(target: EventTarget | null): boolean {
  if (!(target instanceof HTMLElement)) return false
  const tag = target.tagName
  if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT') return true
  if (target.isContentEditable) return true
  if (target.closest('[contenteditable="true"]')) return true
  return target.closest('.cm-editor') !== null
}

function onWindowPaste(event: ClipboardEvent): void {
  const files = Array.from(event.clipboardData?.files ?? [])
  if (files.length === 0) return
  if (isEditableTarget(event.target)) return
  if (visibleDialog.value !== null || uploadSubmitting.value) {
    event.preventDefault()
    return
  }
  event.preventDefault()
  void handleIncomingFiles(files, selectedDirectory.value)
}

// --- 行内「⋯」菜单（#1380；文件 = 重命名 / 下载 / 删除，目录 = 重命名 / 删除）---

function renameBlockedReason(entry: StrategyWorkspaceEntry): string {
  if (entry.type === 'symlink') return '符号链接不可重命名'
  if (workspaceState.value !== 'writable') return '运行中 / 受保护策略只读，不能重命名'
  return ''
}

function downloadBlockedReason(entry: StrategyWorkspaceEntry): string {
  if (entry.type === 'symlink') return '符号链接不可下载'
  return ''
}

function deleteBlockedReason(entry: StrategyWorkspaceEntry): string {
  if (entry.type === 'symlink') return '符号链接不可删除'
  if (workspaceState.value !== 'writable') return '运行中 / 受保护策略只读，不能删除'
  return ''
}

function rowMenuItems(entry: StrategyWorkspaceEntry): MoreMenuItem[] {
  const renameBlocked = renameBlockedReason(entry)
  const deleteBlocked = deleteBlockedReason(entry)
  const items: MoreMenuItem[] = [
    {
      key: 'rename',
      label: '重命名',
      icon: 'Edit-2',
      disabled: renameBlocked !== '',
      title: renameBlocked || `重命名 ${entry.name}`,
    },
  ]
  if (entry.type !== 'directory') {
    const downloadBlocked = downloadBlockedReason(entry)
    items.push({
      key: 'download',
      label: '下载',
      icon: 'download',
      disabled: downloadBlocked !== '',
      title: downloadBlocked || `下载 ${entry.name}`,
    })
  }
  items.push({
    key: 'delete',
    label: '删除',
    icon: 'Delete',
    danger: true,
    separatorBefore: true,
    disabled: deleteBlocked !== '',
    title: deleteBlocked || `删除 ${entry.name}`,
  })
  return items
}

function rowMenuTriggerTestId(path: string): string {
  return `strategy-file-row-more-${path}`
}

function onRowMenuSelect(row: TreeRow, key: string): void {
  if (!row.entry) return
  onEntryMenuAction(row.entry, key)
}

function onEntryMenuAction(entry: StrategyWorkspaceEntry, key: string): void {
  if (key === 'rename') openRenameDialog(entry)
  else if (key === 'download') void downloadEntry(entry)
  else if (key === 'delete') openDeleteDialog(entry)
}

/** 行聚焦 F2：打开该行重命名（仅行按钮聚焦时生效，不是全局快捷键） */
function onEntryKeydown(event: KeyboardEvent, entry: StrategyWorkspaceEntry): void {
  if (event.key !== 'F2') return
  if (workspaceState.value !== 'writable' || entry.type === 'symlink') return
  if (pendingUnsaved.value || pendingConfirm.value || conflictDialog.value !== null
    || renameDialog.value !== null) return
  event.preventDefault()
  openRenameDialog(entry)
}

async function downloadEntry(entry: StrategyWorkspaceEntry): Promise<void> {
  if (entry.type === 'directory' || entry.type === 'symlink') return
  operationError.value = ''
  try {
    const blob = await strategiesApi.filesDownload(props.strategyId, entry.path)
    triggerStrategyFileDownload(blob, entry.name)
  } catch (error) {
    operationError.value = strategyFileErrorText(error)
  }
}

// --- 删除（仅可写态；先确认并说明进回收站可恢复；受保护登记集合走强确认，其余由服务端 409 确认流程处理）---
function deleteConfirmMessage(entry: StrategyWorkspaceEntry): string {
  if (isEntryExe(entry)) {
    return `将删除入口可执行文件「${entry.name}」，策略将无法按登记路径启动；将移入回收站，可恢复。`
  }
  if (entry.is_log === true) {
    return `将删除日志文件「${entry.name}」，历史日志内容将移入回收站，可恢复。`
  }
  if (entry.registered === true) {
    return `将删除已登记文件「${entry.name}」，策略登记路径将失效；将移入回收站，可恢复。`
  }
  if (entry.type === 'directory') {
    const extra = directoryContainsProtected(entry.path) ? '（目录内含受保护项）' : ''
    return `将递归删除目录「${entry.name}」及其全部内容${extra}；将移入回收站，可恢复。`
  }
  return `确认删除「${entry.name}」？将移入回收站，可恢复。`
}

function deleteNeedsConfirm(entry: StrategyWorkspaceEntry): boolean {
  return isProtectedEntry(entry)
    || (entry.type === 'directory' && directoryContainsProtected(entry.path))
}

function openDeleteDialog(entry: StrategyWorkspaceEntry): void {
  if (workspaceState.value !== 'writable' || entry.type === 'symlink'
    || pendingUnsaved.value || pendingConfirm.value || conflictDialog.value !== null) return
  closeRestoreDialog()
  operationError.value = ''
  const confirmed = deleteNeedsConfirm(entry)
  pendingConfirm.value = {
    message: deleteConfirmMessage(entry),
    run: async () => { await runDelete(entry.path, confirmed) },
  }
}

async function runDelete(path: string, confirmed: boolean): Promise<void> {
  try {
    await strategiesApi.filesDelete(
      props.strategyId,
      confirmed ? { path, confirm: true } : { path },
    )
    operationError.value = ''
    closeTabsUnderPath(path)
    clearSelectionUnderPath(path)
    await reloadTree()
    if (activePanel.value === 'trash') void trashPanelRef.value?.refresh()
  } catch (error) {
    if (!confirmed && error instanceof ApiError && error.body?.code === 'confirmation_required') {
      pendingConfirm.value = {
        message: '该操作涉及受保护文件，需要确认后才能继续。',
        run: async () => { await runDelete(path, true) },
      }
      return
    }
    showOperationError(error)
  }
}

// --- 同目录重命名（仅可写态；对话框只改文件名；本地受保护源先强确认，其余服务端 409 确认流程处理）---
function renameConfirmMessage(from: string, to: string, entry: StrategyWorkspaceEntry | undefined): string {
  if (entry && isEntryExe(entry)) {
    return `将重命名入口可执行文件「${from}」为「${to}」，可能影响策略启动与执行权限位，需要确认。`
  }
  if (entry?.is_log === true) {
    return `将重命名日志文件「${from}」为「${to}」，日志登记路径可能受影响，需要确认。`
  }
  if (entry?.registered === true) {
    return `将重命名已登记文件「${from}」为「${to}」，策略登记路径将失效，需要确认。`
  }
  if (entry?.type === 'directory' && directoryContainsProtected(from)) {
    return `目录「${from}」含已登记项，重命名为「${to}」可能影响策略登记路径，需要确认。`
  }
  return `将重命名「${from}」为「${to}」，需要确认。`
}

function openRenameDialog(entry: StrategyWorkspaceEntry): void {
  if (workspaceState.value !== 'writable' || entry.type === 'symlink') return
  if (pendingUnsaved.value || pendingConfirm.value || conflictDialog.value !== null) return
  closeCreateDialog()
  closeUploadDialog()
  closeRestoreDialog()
  operationError.value = ''
  renameDialog.value = {
    path: entry.path,
    name: entry.name,
    directory: parentDirectory(entry.path),
  }
  renameName.value = entry.name
}

function closeRenameDialog(): void {
  renameDialog.value = null
  renameName.value = ''
  renameSubmitting.value = false
}

function validateRenameName(name: string): string {
  if (name.length === 0) return '请输入文件名'
  if (name.includes('/') || name.includes('\\')) return '文件名不能包含目录分隔符 / 或 \\'
  if (name === '.' || name === '..') return '文件名不能为 . 或 ..'
  return ''
}

async function submitRename(): Promise<void> {
  const dialog = renameDialog.value
  if (!dialog || renameSubmitting.value) return
  const name = renameName.value
  const validation = validateRenameName(name)
  if (validation) {
    operationError.value = validation
    return
  }
  const target = joinDirectoryPath(dialog.directory, name)
  const entry = findLoadedEntry(dialog.path)
  const sourceProtected = entry
    ? isProtectedEntry(entry)
      || (entry.type === 'directory' && directoryContainsProtected(dialog.path))
    : false
  // 本地只预判可识别的受保护源（含登记路径祖先目录）；目标受保护（如缺失的登记文件名）
  // 由服务端 409 confirmation_required 走同一强确认重试流程。
  if (sourceProtected) {
    pendingConfirm.value = {
      message: renameConfirmMessage(dialog.path, target, entry),
      run: async () => { await runRename(dialog.path, name, true) },
    }
    return
  }
  await runRename(dialog.path, name, false)
}

async function runRename(path: string, name: string, confirmed: boolean): Promise<void> {
  renameSubmitting.value = true
  try {
    const response = await strategiesApi.filesRename(
      props.strategyId,
      confirmed ? { path, name, confirm: true } : { path, name },
    )
    operationError.value = ''
    const newPath = typeof response?.path === 'string' && response.path.length > 0
      ? response.path
      : joinDirectoryPath(parentDirectory(path), name)
    closeTabsUnderPath(path)
    if (newPath !== path) closeTabsUnderPath(newPath)
    renameSelectionPath(path, newPath)
    closeRenameDialog()
    await reloadTree()
    if (activePanel.value === 'audit') void auditPanelRef.value?.refresh()
  } catch (error) {
    if (!confirmed && error instanceof ApiError && error.body?.code === 'confirmation_required') {
      pendingConfirm.value = {
        message: '该操作涉及受保护文件，需要确认后才能继续。',
        run: async () => { await runRename(path, name, true) },
      }
      return
    }
    showOperationError(error)
  } finally {
    renameSubmitting.value = false
  }
}

// ===== #1316 操作记录 / 回收站面板与恢复 =====
function togglePanel(panel: WorkspacePanel): void {
  activePanel.value = activePanel.value === panel ? null : panel
}

function closePanel(): void {
  activePanel.value = null
}

const restoreMessage = computed<string>(() => {
  const dialog = restoreDialog.value
  if (!dialog) return ''
  const kindText = dialog.kind === 'version' ? '版本快照' : '回收站条目'
  return `将从${kindText}恢复文件「${dialog.originalPath}」。默认恢复到原路径；`
    + '若目标路径已存在则不会覆盖，可填写新的目标路径。'
})

function openRestoreDialog(item: StrategyWorkspaceTrashItem): void {
  if (pendingUnsaved.value || operationDialogOpen.value) return
  closeCreateDialog()
  closeUploadDialog()
  closeRenameDialog()
  operationError.value = ''
  restoreTarget.value = ''
  restoreDialog.value = {
    backupId: item.id,
    originalPath: item.original_path,
    kind: item.kind,
  }
}

function closeRestoreDialog(): void {
  restoreDialog.value = null
  restoreTarget.value = ''
  restoreSubmitting.value = false
}

async function submitRestore(): Promise<void> {
  const dialog = restoreDialog.value
  if (!dialog || restoreSubmitting.value) return
  const target = restoreTarget.value.trim()
  restoreSubmitting.value = true
  try {
    await strategiesApi.filesRestore(
      props.strategyId,
      target ? { backup_id: dialog.backupId, target } : { backup_id: dialog.backupId },
    )
    operationError.value = ''
    closeRestoreDialog()
    const restoredPath = target || dialog.originalPath
    if (restoredPath && !restoredPath.startsWith('kind:') && !restoredPath.startsWith('logs:')) {
      closeTabsUnderPath(restoredPath)
    }
    await reloadTree()
    if (activePanel.value === 'trash') await trashPanelRef.value?.refresh()
  } catch (error) {
    showOperationError(error)
  } finally {
    restoreSubmitting.value = false
  }
}

function onTabSaved(): void {
  if (activePanel.value === 'audit') void auditPanelRef.value?.refresh()
}

function onShowHiddenChange(event: Event): void {
  const target = event.target as HTMLInputElement | null
  showHidden.value = target ? target.checked : !showHidden.value
  void reloadTree()
}

onMounted(() => {
  alive = true
  document.addEventListener('keydown', onDialogKeydown)
  window.addEventListener('paste', onWindowPaste)
  void reloadTree()
})

watch(() => props.strategyId, () => {
  resetWorkspaceState()
  void reloadTree()
})

onBeforeUnmount(() => {
  alive = false
  treeSession += 1
  document.removeEventListener('keydown', onDialogKeydown)
  window.removeEventListener('paste', onWindowPaste)
})
</script>

<template>
  <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 拖入不是点击控件：dragover/drop 是被动接收本地文件的落点；键盘等效入口由工具栏「上传」按钮与上传对话框提供（#1381） -->
  <div
    class="strategy-file-workspace"
    :class="{ 'is-dragging': isDragOver }"
    data-test="strategy-file-workspace"
    :data-strategy-id="strategyId"
    @dragover="onWorkspaceDragOver"
    @dragleave="onWorkspaceDragLeave"
    @drop="onWorkspaceDrop"
  >
    <header class="strategy-file-workspace__header">
      <div class="strategy-file-workspace__header-state">
        <span
          v-if="stateLabel"
          class="strategy-file-workspace__state"
          :data-state="workspaceState ?? ''"
          data-test="strategy-file-state"
        >
          {{ stateLabel }}
        </span>
        <span
          v-if="workspaceState === 'read_only'"
          class="strategy-file-workspace__readonly"
          role="status"
          data-test="strategy-file-readonly-notice"
        >
          策略运行或受保护：当前为只读状态
        </span>
      </div>
      <div
        class="strategy-file-workspace__toolbar"
        role="toolbar"
        aria-label="工作区文件操作"
        data-test="strategy-file-toolbar"
      >
        <button
          type="button"
          class="ds-btn ds-btn--secondary ds-btn--icon ds-btn--sm"
          aria-label="新建文件"
          title="新建文件"
          data-test="strategy-file-action-new-file"
          @click="openCreateDialog('file')"
        >
          <Icon name="AddFile" :size="14" />
        </button>
        <button
          type="button"
          class="ds-btn ds-btn--secondary ds-btn--icon ds-btn--sm"
          aria-label="新建目录"
          title="新建目录"
          data-test="strategy-file-action-new-dir"
          @click="openCreateDialog('directory')"
        >
          <Icon name="AddFolder" :size="14" />
        </button>
        <button
          type="button"
          class="ds-btn ds-btn--secondary ds-btn--icon ds-btn--sm"
          aria-label="上传"
          title="上传"
          data-test="strategy-file-action-upload"
          @click="openUploadDialog"
        >
          <Icon name="file-upload" :size="14" />
        </button>
        <MoreMenu
          :items="toolbarMenuItems"
          aria-label="工作区更多操作"
          menu-aria-label="工作区更多操作"
          trigger-test-id="strategy-file-action-more"
          @select="onToolbarMenuSelect"
        />
      </div>
    </header>

    <div
      v-if="isDragOver"
      class="strategy-file-workspace__drop-hint"
      role="status"
      data-test="strategy-file-drop-hint"
    >
      松开即可上传到：{{ dropTargetLabel }}
    </div>

    <div
      v-if="operationError"
      class="ds-alert ds-alert--danger strategy-file-workspace__operation-error"
      role="alert"
      data-test="strategy-file-operation-error"
    >
      <span>{{ operationError }}</span>
    </div>

    <div class="strategy-file-workspace__body">
      <aside class="strategy-file-workspace__sidebar">
        <section class="strategy-file-workspace__shortcuts" data-test="strategy-file-shortcuts">
          <h3 class="strategy-file-workspace__group-title">已登记快捷入口</h3>
          <ul class="strategy-file-workspace__shortcut-list">
            <li v-for="shortcut in visibleShortcuts" :key="shortcut.key">
              <button
                type="button"
                class="strategy-file-workspace__shortcut"
                data-test="strategy-file-shortcut"
                :data-shortcut-key="shortcut.key"
                @click="openShortcut(shortcut)"
              >
                <StrategyFileIcon :name="strategyShortcutIconName(shortcut)" />
                <span class="strategy-file-workspace__shortcut-label">{{ shortcut.label }}</span>
              </button>
            </li>
          </ul>
          <p
            v-if="visibleShortcuts.length === 0"
            class="strategy-file-workspace__hint"
            data-test="strategy-file-shortcuts-empty"
          >
            暂无已登记快捷入口
          </p>
        </section>

        <section class="strategy-file-workspace__tree" data-test="strategy-file-tree">
          <div class="strategy-file-workspace__tree-head">
            <h3 class="strategy-file-workspace__group-title">根目录</h3>
            <button
              type="button"
              class="ds-btn ds-btn--secondary ds-btn--sm"
              data-test="strategy-file-tree-refresh"
              @click="reloadTree"
            >
              刷新
            </button>
          </div>
          <div class="strategy-file-workspace__controls">
            <div class="ds-input strategy-file-workspace__filter">
              <input
                v-model="filter"
                type="search"
                placeholder="过滤文件"
                aria-label="过滤文件"
                data-test="strategy-file-filter"
              />
            </div>
            <label class="ds-check strategy-file-workspace__hidden-toggle">
              <input
                type="checkbox"
                :checked="showHidden"
                data-test="strategy-file-show-hidden"
                @change="onShowHiddenChange"
              />
              <span class="ds-check__box"></span>
              <span>显示隐藏文件</span>
            </label>
          </div>

          <div
            v-if="rootStatus === 'loading'"
            class="strategy-file-workspace__placeholder"
            role="status"
            data-test="strategy-file-tree-loading"
          >
            正在加载文件列表…
          </div>
          <div
            v-else-if="rootStatus === 'error'"
            class="ds-alert ds-alert--danger strategy-file-workspace__alert"
            role="alert"
            data-test="strategy-file-tree-error"
          >
            <span>{{ rootError }}</span>
            <button
              type="button"
              class="ds-btn ds-btn--secondary ds-btn--sm"
              data-test="strategy-file-tree-retry"
              @click="reloadTree"
            >
              重试
            </button>
          </div>
          <template v-else>
            <div
              v-if="treeRows.length === 0"
              class="strategy-file-workspace__placeholder"
              data-test="strategy-file-tree-empty"
            >
              {{ filter.trim() ? '没有匹配的文件' : '目录为空' }}
            </div>
            <div
              v-for="row in treeRows"
              :key="row.key"
              class="strategy-file-tree__row"
              :class="depthClass(row.depth)"
            >
              <template v-if="row.entry">
                <div class="strategy-file-tree__line">
                <button
                  type="button"
                  class="strategy-file-tree__entry"
                  :class="{
                    'is-expanded': isRowEntryExpanded(row),
                    'is-selected': selectedEntryPath === row.entry.path,
                    'is-drop-target': row.entry.type === 'directory' && isDragOver
                      && dragOverDirectory === row.entry.path,
                  }"
                  :data-test="row.entry.type === 'directory' ? 'strategy-file-tree-dir' : 'strategy-file-tree-file'"
                  :data-entry-path="row.entry.path"
                  :data-entry-type="row.entry.type"
                  :aria-expanded="row.entry.type === 'directory' ? (isRowEntryExpanded(row) ? 'true' : 'false') : undefined"
                  :aria-current="selectedEntryPath === row.entry.path ? 'true' : undefined"
                  @click="onRowClick(row)"
                  @keydown="onEntryKeydown($event, row.entry)"
                >
                  <span
                    v-if="row.entry.type === 'directory'"
                    class="strategy-file-tree__chevron"
                    aria-hidden="true"
                  >{{ isRowEntryExpanded(row) ? '▾' : '▸' }}</span>
                  <StrategyFileIcon :name="iconForEntry(row.entry)" />
                  <span class="strategy-file-tree__name" data-test="strategy-file-entry-name">
                    {{ row.entry.name }}
                  </span>
                  <span
                    v-if="row.entry.binary"
                    class="strategy-file-tree__badge"
                    data-test="strategy-file-badge-bin"
                  >BIN</span>
                  <span
                    v-if="row.entry.is_log"
                    class="strategy-file-tree__badge"
                    data-test="strategy-file-badge-log"
                  >LOG</span>
                  <span
                    v-if="row.entry.registered"
                    class="strategy-file-tree__badge strategy-file-tree__badge--registered"
                    data-test="strategy-file-badge-registered"
                  >已登记</span>
                  <span
                    v-if="row.entry.size !== undefined || row.entry.mtime"
                    class="strategy-file-tree__metas"
                  >
                    <span
                      v-if="row.entry.size !== undefined"
                      class="strategy-file-tree__meta"
                      data-test="strategy-file-entry-size"
                    >{{ formatBytes(row.entry.size) }}</span>
                    <span
                      v-if="row.entry.mtime"
                      class="strategy-file-tree__meta"
                      data-test="strategy-file-entry-mtime"
                    >{{ row.entry.mtime }}</span>
                  </span>
                </button>
                <span
                  class="strategy-file-tree__menu"
                  :data-entry-path="row.entry.path"
                >
                  <MoreMenu
                    :items="rowMenuItems(row.entry)"
                    :aria-label="`更多操作：${row.entry.name}`"
                    :menu-aria-label="`${row.entry.name} 的更多操作`"
                    :trigger-test-id="rowMenuTriggerTestId(row.entry.path)"
                    :trigger-entry-path="row.entry.path"
                    @select="onRowMenuSelect(row, $event)"
                  />
                </span>
                </div>
              </template>
              <template v-else-if="row.status === 'loading'">
                <div
                  class="strategy-file-tree__status"
                  role="status"
                  data-test="strategy-file-dir-loading"
                  :data-dir-path="row.dirPath"
                >
                  正在加载目录…
                </div>
              </template>
              <template v-else>
                <div
                  class="ds-alert ds-alert--danger strategy-file-tree__status"
                  role="alert"
                  data-test="strategy-file-dir-error"
                  :data-dir-path="row.dirPath"
                >
                  <span>{{ row.message }}</span>
                  <button
                    type="button"
                    class="ds-btn ds-btn--secondary ds-btn--sm"
                    data-test="strategy-file-dir-retry"
                    @click="retryRow(row)"
                  >
                    重试
                  </button>
                </div>
              </template>
            </div>
          </template>
        </section>
      </aside>

      <main class="strategy-file-workspace__main">
        <div
          v-if="conflictDialog && visibleDialog === 'conflict'"
          ref="conflictDialogEl"
          class="strategy-file-workspace__action-panel"
          role="dialog"
          aria-modal="true"
          aria-labelledby="strategy-file-conflict-title"
          tabindex="-1"
          data-test="strategy-file-conflict-dialog"
        >
          <p id="strategy-file-conflict-title" class="strategy-file-workspace__action-title">
            同名文件已存在
          </p>
          <p class="strategy-file-workspace__confirm-message" data-test="strategy-file-conflict-message">
            以下 {{ conflictDialog.conflicts.length }} 个目标已存在，替换将覆盖原文件且不可撤销。
          </p>
          <ul class="strategy-file-workspace__conflict-list" data-test="strategy-file-conflict-list">
            <li
              v-for="row in conflictDialog.conflicts"
              :key="row.path"
              class="strategy-file-workspace__conflict-item"
              data-test="strategy-file-conflict-item"
              :data-conflict-path="row.path"
            >
              <span class="strategy-file-workspace__conflict-path">{{ row.path }}</span>
              <span
                v-if="row.entry && isProtectedEntry(row.entry)"
                class="strategy-file-workspace__conflict-badge"
              >受保护</span>
            </li>
          </ul>
          <div class="strategy-file-workspace__action-actions">
            <button
              type="button"
              class="ds-btn ds-btn--primary ds-btn--sm"
              data-test="strategy-file-conflict-replace"
              @click="confirmConflictReplace"
            >
              替换
            </button>
            <button
              ref="conflictCancelEl"
              type="button"
              class="ds-btn ds-btn--secondary ds-btn--sm"
              data-test="strategy-file-conflict-cancel"
              @click="cancelConflictDialog"
            >
              取消
            </button>
          </div>
        </div>
        <div
          v-else-if="createDialog && visibleDialog === 'create'"
          ref="createDialogEl"
          class="strategy-file-workspace__action-panel"
          role="dialog"
          aria-modal="true"
          aria-labelledby="strategy-file-create-title"
          tabindex="-1"
          data-test="strategy-file-create-dialog"
        >
          <p id="strategy-file-create-title" class="strategy-file-workspace__action-title">
            {{ createDialog.kind === 'directory' ? '新建目录' : '新建文件' }}
          </p>
          <label class="strategy-file-workspace__action-label" for="strategy-file-create-path">
            根相对路径
          </label>
          <div class="ds-input strategy-file-workspace__action-input">
            <input
              id="strategy-file-create-path"
              ref="createInputEl"
              v-model="createPath"
              type="text"
              :placeholder="createDialog.kind === 'directory' ? 'dir/name' : 'name'"
              data-test="strategy-file-create-input"
            />
          </div>
          <div class="strategy-file-workspace__action-actions">
            <button
              type="button"
              class="ds-btn ds-btn--primary ds-btn--sm"
              data-test="strategy-file-create-submit"
              :disabled="createSubmitting"
              @click="submitCreate()"
            >
              确定
            </button>
            <button
              type="button"
              class="ds-btn ds-btn--secondary ds-btn--sm"
              data-test="strategy-file-create-cancel"
              @click="closeCreateDialog"
            >
              取消
            </button>
          </div>
        </div>
        <div
          v-else-if="uploadDialog && visibleDialog === 'upload'"
          ref="uploadDialogEl"
          class="strategy-file-workspace__action-panel"
          role="dialog"
          aria-modal="true"
          aria-labelledby="strategy-file-upload-title"
          tabindex="-1"
          data-test="strategy-file-upload-dialog"
        >
          <p id="strategy-file-upload-title" class="strategy-file-workspace__action-title">上传文件</p>
          <label class="strategy-file-workspace__action-label" for="strategy-file-upload-file">
            选择文件
          </label>
          <input
            id="strategy-file-upload-file"
            type="file"
            class="strategy-file-workspace__action-input"
            data-test="strategy-file-upload-input"
            @change="onUploadFileChange"
          />
          <label class="strategy-file-workspace__action-label" for="strategy-file-upload-target">
            目标路径（根相对）
          </label>
          <div class="ds-input strategy-file-workspace__action-input">
            <input
              id="strategy-file-upload-target"
              ref="uploadTargetEl"
              v-model="uploadTarget"
              type="text"
              placeholder="dir/name"
              data-test="strategy-file-upload-target"
            />
          </div>
          <div class="strategy-file-workspace__action-actions">
            <button
              type="button"
              class="ds-btn ds-btn--primary ds-btn--sm"
              data-test="strategy-file-upload-submit"
              :disabled="uploadSubmitting"
              @click="submitUpload"
            >
              上传
            </button>
            <button
              type="button"
              class="ds-btn ds-btn--secondary ds-btn--sm"
              data-test="strategy-file-upload-cancel"
              @click="closeUploadDialog"
            >
              取消
            </button>
          </div>
        </div>
        <div
          v-else-if="renameDialog && visibleDialog === 'rename'"
          ref="renameDialogEl"
          class="strategy-file-workspace__action-panel"
          role="dialog"
          aria-modal="true"
          aria-labelledby="strategy-file-rename-title"
          tabindex="-1"
          data-test="strategy-file-rename-dialog"
        >
          <p
            id="strategy-file-rename-title"
            class="strategy-file-workspace__action-title"
            data-test="strategy-file-rename-title"
          >
            重命名「{{ renameDialog.name }}」
          </p>
          <p class="strategy-file-workspace__confirm-message" data-test="strategy-file-rename-location">
            当前路径：{{ renameDialog.path }}（所在目录：{{ renameDialog.directory || '根目录' }}；仅修改文件名，同目录生效）
          </p>
          <label class="strategy-file-workspace__action-label" for="strategy-file-rename-input">
            文件名
          </label>
          <div class="ds-input strategy-file-workspace__action-input">
            <input
              id="strategy-file-rename-input"
              ref="renameInputEl"
              v-model="renameName"
              type="text"
              :placeholder="renameDialog.name"
              data-test="strategy-file-rename-input"
              @keydown.enter.prevent="submitRename()"
            />
          </div>
          <div class="strategy-file-workspace__action-actions">
            <button
              type="button"
              class="ds-btn ds-btn--primary ds-btn--sm"
              data-test="strategy-file-rename-submit"
              :disabled="renameSubmitting"
              @click="submitRename()"
            >
              确定
            </button>
            <button
              type="button"
              class="ds-btn ds-btn--secondary ds-btn--sm"
              data-test="strategy-file-rename-cancel"
              @click="closeRenameDialog"
            >
              取消
            </button>
          </div>
        </div>
        <div
          v-else-if="restoreDialog && visibleDialog === 'restore'"
          ref="restoreDialogEl"
          class="strategy-file-workspace__action-panel"
          role="dialog"
          aria-modal="true"
          aria-labelledby="strategy-file-restore-title"
          tabindex="-1"
          data-test="strategy-file-restore-dialog"
        >
          <p id="strategy-file-restore-title" class="strategy-file-workspace__action-title">恢复文件</p>
          <p class="strategy-file-workspace__confirm-message" data-test="strategy-file-restore-message">
            {{ restoreMessage }}
          </p>
          <label class="strategy-file-workspace__action-label" for="strategy-file-restore-target">
            目标路径（留空恢复原路径）
          </label>
          <div class="ds-input strategy-file-workspace__action-input">
            <input
              id="strategy-file-restore-target"
              ref="restoreInputEl"
              v-model="restoreTarget"
              type="text"
              placeholder="留空恢复原路径"
              data-test="strategy-file-restore-target"
            />
          </div>
          <div class="strategy-file-workspace__action-actions">
            <button
              type="button"
              class="ds-btn ds-btn--primary ds-btn--sm"
              data-test="strategy-file-restore-submit"
              :disabled="restoreSubmitting"
              @click="submitRestore()"
            >
              确认恢复
            </button>
            <button
              type="button"
              class="ds-btn ds-btn--secondary ds-btn--sm"
              data-test="strategy-file-restore-cancel"
              @click="closeRestoreDialog"
            >
              取消
            </button>
          </div>
        </div>
        <div
          v-else-if="pendingConfirm && visibleDialog === 'confirm'"
          ref="confirmDialogEl"
          class="strategy-file-workspace__confirm"
          role="dialog"
          aria-modal="true"
          aria-labelledby="strategy-file-confirm-title"
          tabindex="-1"
          data-test="strategy-file-confirm-dialog"
        >
          <p id="strategy-file-confirm-title" class="strategy-file-workspace__confirm-title">确认操作</p>
          <p class="strategy-file-workspace__confirm-message" data-test="strategy-file-confirm-message">
            {{ pendingConfirm.message }}
          </p>
          <div class="strategy-file-workspace__confirm-actions">
            <button
              type="button"
              class="ds-btn ds-btn--primary ds-btn--sm"
              data-test="strategy-file-confirm-ok"
              @click="confirmOk"
            >
              确认
            </button>
            <button
              ref="confirmCancelEl"
              type="button"
              class="ds-btn ds-btn--secondary ds-btn--sm"
              data-test="strategy-file-confirm-cancel"
              @click="cancelConfirm"
            >
              取消
            </button>
          </div>
        </div>
        <div
          v-else-if="pendingUnsaved && visibleDialog === 'unsaved'"
          ref="unsavedDialogEl"
          class="strategy-file-workspace__unsaved"
          role="dialog"
          aria-modal="true"
          aria-labelledby="strategy-file-unsaved-title"
          tabindex="-1"
          data-test="strategy-file-unsaved-dialog"
          :data-unsaved-kind="pendingUnsaved.kind"
        >
          <p id="strategy-file-unsaved-title" class="strategy-file-workspace__unsaved-title">未保存的修改</p>
          <p class="strategy-file-workspace__unsaved-message" data-test="strategy-file-unsaved-message">
            {{ unsavedMessage }}
          </p>
          <div class="strategy-file-workspace__unsaved-actions">
            <button
              type="button"
              class="ds-btn ds-btn--primary ds-btn--sm"
              data-test="strategy-file-unsaved-confirm"
              @click="confirmUnsaved"
            >
              {{ unsavedConfirmText }}
            </button>
            <button
              ref="unsavedCancelEl"
              type="button"
              class="ds-btn ds-btn--secondary ds-btn--sm"
              data-test="strategy-file-unsaved-cancel"
              @click="cancelUnsaved"
            >
              取消
            </button>
          </div>
        </div>
        <StrategyFileAuditPanel
          v-if="activePanel === 'audit'"
          ref="auditPanelRef"
          :strategy-id="strategyId"
          @close="closePanel"
        />
        <StrategyFileTrashPanel
          v-else-if="activePanel === 'trash'"
          ref="trashPanelRef"
          :strategy-id="strategyId"
          @restore="openRestoreDialog"
          @close="closePanel"
        />
        <div
          v-show="activePanel === null"
          class="strategy-file-workspace__content"
        >
        <div
          v-if="!activeTab"
          class="strategy-file-workspace__empty"
          data-test="strategy-file-empty"
        >
          选择左侧文件或快捷入口以只读查看
        </div>
        <template v-else>
          <div
            class="strategy-file-workspace__tabs"
            role="tablist"
            aria-label="已打开的文件"
            tabindex="-1"
            data-test="strategy-file-tablist"
            @keydown="onTablistKeydown"
          >
            <div
              v-for="tab in tabs"
              :key="tab.key"
              class="strategy-file-workspace__tab-item"
              :class="{ 'is-active': activeTabKey === tab.key }"
            >
              <button
                type="button"
                role="tab"
                class="strategy-file-workspace__tab"
                :aria-selected="activeTabKey === tab.key ? 'true' : 'false'"
                :tabindex="activeTabKey === tab.key ? 0 : -1"
                data-test="strategy-file-tab"
                :data-tab-key="tab.key"
                @click="activateTab(tab.key)"
              >
                <StrategyFileIcon :name="strategyTabIconName(tab)" />
                <span class="strategy-file-workspace__tab-label">{{ tab.label }}</span>
                <span
                  v-if="dirtyByTab[tab.key]"
                  class="strategy-file-workspace__tab-dirty"
                  data-test="strategy-file-tab-dirty"
                  :data-tab-key="tab.key"
                  role="img"
                  aria-label="未保存"
                  title="未保存"
                >●</span>
              </button>
              <button
                type="button"
                class="strategy-file-workspace__tab-close"
                :aria-label="`关闭 ${tab.label}`"
                data-test="strategy-file-tab-close"
                :data-tab-key="tab.key"
                @click.stop="closeTab(tab.key)"
              >
                ×
              </button>
            </div>
          </div>
          <div class="strategy-file-workspace__panels">
            <div
              v-for="tab in tabs"
              v-show="activeTabKey === tab.key"
              :key="tab.key"
              class="strategy-file-workspace__panel"
              role="tabpanel"
              data-test="strategy-file-tab-panel"
              :data-tab-key="tab.key"
            >
              <StrategyFilePreview
                :strategy-id="strategyId"
                :tab="tab"
                :active="activeTabKey === tab.key"
                :workspace-modal-open="visibleDialog !== null"
                @dirty-change="onTabDirtyChange(tab.key, $event)"
                @saved="onTabSaved"
              />
            </div>
          </div>
        </template>
        </div>
      </main>
    </div>
  </div>
</template>

<style scoped>
.strategy-file-workspace {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
}

.strategy-file-workspace__header {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  flex-shrink: 0;
}

.strategy-file-workspace__header-state {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--spacer-8);
  min-width: 0;
}

.strategy-file-workspace__toolbar {
  display: flex;
  flex-shrink: 0;
  align-items: center;
  gap: var(--spacer-4);
}

.strategy-file-workspace__drop-hint {
  flex-shrink: 0;
  padding: var(--spacer-4) var(--spacer-8);
  border: 1px dashed var(--border-brand);
  border-radius: var(--radius-sm);
  background: var(--bg-overlay-l2);
  color: var(--text-default);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-workspace.is-dragging {
  outline: 1px dashed var(--border-brand);
  outline-offset: var(--spacer-2);
}

.strategy-file-workspace__state {
  padding: var(--spacer-2) var(--spacer-6);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-sm);
  background: var(--bg-base-secondary);
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-workspace__readonly {
  padding: var(--spacer-2) var(--spacer-8);
  border: 1px solid var(--status-warning-default);
  border-radius: var(--radius-sm);
  background: var(--status-warning-surface-l1);
  color: var(--text-default);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-workspace__body {
  flex: 1;
  min-height: 0;
  display: flex;
  gap: var(--spacer-10);
}

.strategy-file-workspace__sidebar {
  flex: 0 0 240px;
  min-width: 0;
  min-height: 0;
  display: flex;
  flex-direction: column;
  gap: var(--spacer-10);
  padding-right: var(--spacer-8);
  border-right: 1px solid var(--border-neutral-l1);
  overflow: auto;
}

.strategy-file-workspace__shortcuts,
.strategy-file-workspace__tree {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-6);
  min-width: 0;
}

.strategy-file-workspace__group-title {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  font-weight: var(--font-weight-medium);
}

.strategy-file-workspace__shortcut-list {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  margin: 0;
  padding: 0;
  list-style: none;
}

.strategy-file-workspace__shortcut {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  width: 100%;
  padding: var(--spacer-6) var(--spacer-8);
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
  .strategy-file-workspace__shortcut:hover {
    border-color: var(--border-neutral-l2);
  }
}

.strategy-file-workspace__shortcut:focus-visible {
  outline: var(--border-width-focus) solid var(--border-focus);
  outline-offset: 2px;
}

.strategy-file-workspace__shortcut-label {
  min-width: 0;
  overflow-wrap: anywhere;
}

.strategy-file-workspace__hint {
  margin: 0;
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-workspace__tree-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
}

.strategy-file-workspace__controls {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
}

.strategy-file-workspace__filter {
  width: 100%;
  min-width: 0;
}

.strategy-file-workspace__hidden-toggle {
  display: flex;
  align-items: center;
  gap: var(--spacer-6);
  min-height: 0;
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

@media (pointer: coarse) {
  .strategy-file-workspace__hidden-toggle { min-height: 44px; }
}

.strategy-file-workspace__placeholder {
  padding: var(--spacer-12);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  text-align: center;
}

.strategy-file-workspace__alert {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  margin-bottom: var(--spacer-8);
}

.strategy-file-tree__row {
  min-width: 0;
}

.strategy-file-tree__row--depth-1 {
  padding-left: var(--spacer-12);
}

.strategy-file-tree__row--depth-2 {
  padding-left: var(--spacer-24);
}

.strategy-file-tree__row--depth-3 {
  padding-left: var(--spacer-32);
}

.strategy-file-tree__row--depth-4 {
  padding-left: var(--spacer-40);
}

.strategy-file-tree__entry {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--spacer-6);
  width: 100%;
  padding: var(--spacer-4) var(--spacer-6);
  border: 1px solid transparent;
  border-radius: var(--radius-sm);
  background: transparent;
  color: var(--text-default);
  font-family: var(--font-family-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  text-align: left;
  cursor: pointer;
}

/* #1375：hover 仅细指针设备生效，防触摸粘滞 */
@media (hover: hover) {
  .strategy-file-tree__entry:hover {
    background: var(--bg-overlay-l2);
  }
}

.strategy-file-tree__entry:focus-visible {
  outline: var(--border-width-focus) solid var(--border-focus);
  outline-offset: 2px;
}

.strategy-file-tree__entry.is-selected {
  border-color: var(--border-brand);
  background: var(--bg-overlay-l2);
}

.strategy-file-tree__entry.is-drop-target {
  border-color: var(--border-brand);
  background: var(--bg-overlay-l2);
}

.strategy-file-tree__chevron {
  flex-shrink: 0;
  width: var(--spacer-10);
  color: var(--icon-secondary);
  text-align: center;
}

.strategy-file-tree__name {
  min-width: 0;
  flex: 1 1 60px;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.strategy-file-tree__metas {
  display: flex;
  flex: 1 0 100%;
  min-width: 0;
  gap: var(--spacer-6);
  padding-left: var(--spacer-16);
}

.strategy-file-tree__badge {
  flex-shrink: 0;
  padding: var(--spacer-1) var(--spacer-4);
  border-radius: var(--radius-xs);
  background: var(--bg-overlay-l3);
  color: var(--text-secondary);
  font-family: var(--code-terminal-font-family);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-tree__badge--registered {
  border: 1px solid var(--border-neutral-l1);
  background: var(--bg-base-secondary);
}

.strategy-file-tree__meta {
  flex: 0 1 auto;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  white-space: nowrap;
}

.strategy-file-tree__status {
  min-width: 0;
  padding: var(--spacer-4) var(--spacer-6);
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-workspace__main {
  flex: 1;
  min-width: 0;
  min-height: 0;
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
}

.strategy-file-workspace__content {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
}

.strategy-file-workspace__empty {
  flex: 1;
  min-height: 0;
  display: flex;
  align-items: center;
  justify-content: center;
  padding: var(--spacer-16);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  text-align: center;
}

.strategy-file-workspace__tabs {
  display: flex;
  flex-wrap: wrap;
  gap: var(--spacer-4);
  flex-shrink: 0;
  border-bottom: 1px solid var(--border-neutral-l1);
}

.strategy-file-workspace__tab-item {
  display: flex;
  align-items: center;
  gap: var(--spacer-2);
  border-bottom: 2px solid transparent;
  border-radius: var(--radius-sm) var(--radius-sm) 0 0;
}

.strategy-file-workspace__tab-item.is-active {
  border-bottom-color: var(--border-brand);
  background: var(--bg-base-secondary);
}

.strategy-file-workspace__tab {
  display: inline-flex;
  align-items: center;
  gap: var(--spacer-4);
  padding: var(--spacer-6) var(--spacer-4) var(--spacer-6) var(--spacer-10);
  border: none;
  background: transparent;
  color: var(--text-secondary);
  font-family: var(--font-family-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
  cursor: pointer;
}

.strategy-file-workspace__tab-dirty {
  color: var(--status-warning-default);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-workspace__unsaved {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-6);
  padding: var(--spacer-10);
  border: 1px solid var(--status-warning-default);
  border-radius: var(--radius-md);
  background: var(--status-warning-surface-l1);
  color: var(--text-default);
}

.strategy-file-workspace__unsaved-title {
  margin: 0;
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
}

.strategy-file-workspace__unsaved-message {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-workspace__unsaved-actions {
  display: flex;
  flex-wrap: wrap;
  gap: var(--spacer-6);
}

.strategy-file-workspace__tab-item.is-active .strategy-file-workspace__tab {
  color: var(--text-brand);
}

/* #1378：hover 仅细指针设备生效，防触摸粘滞 */
@media (hover: hover) {
  .strategy-file-workspace__tab:hover {
    color: var(--text-default);
  }
}

.strategy-file-workspace__tab:focus-visible,
.strategy-file-workspace__tab-close:focus-visible {
  outline: var(--border-width-focus) solid var(--border-focus);
  outline-offset: 2px;
}

.strategy-file-workspace__tab-close {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  width: var(--spacer-24);
  height: var(--spacer-24);
  padding: 0;
  border: none;
  border-radius: var(--radius-sm);
  background: transparent;
  color: var(--text-tertiary);
  font-size: var(--body-md-font-size);
  line-height: var(--body-md-line-height);
  cursor: pointer;
}

/* #1378：hover 仅细指针设备生效，防触摸粘滞 */
@media (hover: hover) {
  .strategy-file-workspace__tab-close:hover {
    background: var(--bg-overlay-l2);
    color: var(--text-default);
  }
}

.strategy-file-workspace__panels {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
}

.strategy-file-workspace__panel {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
}

.strategy-file-workspace__operation-error {
  margin-bottom: var(--spacer-8);
}

.strategy-file-tree__line {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--spacer-4);
  min-width: 0;
}

.strategy-file-tree__line > .strategy-file-tree__entry {
  flex: 1 1 auto;
  width: auto;
  min-width: 0;
}

.strategy-file-tree__menu {
  display: inline-flex;
  flex-shrink: 0;
  opacity: 0;
  pointer-events: none;
}

/* #1380：桌面细指针在行 hover 时显形（包 hover 媒体防触摸粘滞） */
@media (hover: hover) {
  .strategy-file-tree__line:hover .strategy-file-tree__menu {
    opacity: 1;
    pointer-events: auto;
  }
}

/* 键盘聚焦到行内任意元素（行按钮 / 菜单触发器）时显形 */
.strategy-file-tree__line:focus-within .strategy-file-tree__menu {
  opacity: 1;
  pointer-events: auto;
}

/* 触屏（无 hover）常显 */
@media (hover: none) {
  .strategy-file-tree__menu {
    opacity: 1;
    pointer-events: auto;
  }
}

.strategy-file-workspace__action-panel {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-6);
  flex-shrink: 0;
  padding: var(--spacer-10);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-md);
  background: var(--bg-base-secondary);
}

.strategy-file-workspace__action-title {
  margin: 0;
  color: var(--text-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
}

.strategy-file-workspace__action-label {
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-workspace__action-input {
  min-width: 0;
}

.strategy-file-workspace__action-actions {
  display: flex;
  flex-wrap: wrap;
  gap: var(--spacer-6);
}

.strategy-file-workspace__conflict-list {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  max-height: 160px;
  margin: 0;
  padding: 0;
  overflow: auto;
  list-style: none;
}

.strategy-file-workspace__conflict-item {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--spacer-6);
  min-width: 0;
}

.strategy-file-workspace__conflict-path {
  min-width: 0;
  overflow-wrap: anywhere;
  color: var(--text-default);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-workspace__conflict-badge {
  flex-shrink: 0;
  padding: var(--spacer-1) var(--spacer-4);
  border-radius: var(--radius-xs);
  background: var(--bg-overlay-l3);
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-workspace__confirm {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-6);
  flex-shrink: 0;
  padding: var(--spacer-10);
  border: 1px solid var(--status-warning-default);
  border-radius: var(--radius-md);
  background: var(--status-warning-surface-l1);
  color: var(--text-default);
}

.strategy-file-workspace__confirm-title {
  margin: 0;
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
}

.strategy-file-workspace__confirm-message {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-file-workspace__confirm-actions {
  display: flex;
  flex-wrap: wrap;
  gap: var(--spacer-6);
}

/* #1378：工作区文件页签条触屏 44px 命中区（桌面几何不变） */
@media (pointer: coarse) {
  .strategy-file-workspace__tab {
    min-height: 44px;
  }

  .strategy-file-workspace__tab-close {
    min-width: 44px;
    min-height: 44px;
  }
}
</style>
