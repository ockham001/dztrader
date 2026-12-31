<script setup lang="ts">
/**
 * 策略文件工作区只读版本（#1313，契约 rest §2.14「策略文件工作区」/ §4；ADR 0099）。
 *
 * 左侧：已登记快捷入口固定分组（仅已登记项；`entry_source` 恒有；根外快捷入口在当前
 * 工作区内打开，不外部跳转）+ 根目录文件树（懒加载子目录、展开/折叠、缓存、刷新清缓存、
 * 名称过滤、隐藏文件切换、类型图标 / 大小 / 修改时间 / `BIN` / `LOG` / 已登记标记）。
 * 右侧：多标签只读预览（每个标签一个 `StrategyFilePreview`，重复打开同一文件复用并聚焦）。
 *
 * 只读边界：本票（#1313）只实现浏览 / 预览 / 下载；不提供编辑 / 写操作入口与 API。
 * 状态门禁以服务端列表响应的 `state` 为准（只读 / 可写徽标与只读提示均来自服务端）。
 * 切换策略由宿主以 `:key="strategyId"` 重挂载（本组件同时 watch strategyId 自重置）。
 */
import { computed, onBeforeUnmount, onMounted, reactive, ref, watch } from 'vue'
import { strategiesApi } from '@/api/strategies'
import { formatBytes } from '@/composables/format'
import StrategyFilePreview from '@/components/strategy/StrategyFilePreview.vue'
import {
  entryIconName,
  StrategyFileIcon,
  strategyFileIconName,
} from '@/components/strategy/strategyFileIcons'
import {
  strategyFileBaseName,
  strategyFileErrorText,
} from '@/components/strategy/strategyFileText'
import type { StrategyFileTab } from '@/components/strategy/strategyFileWorkspaceTypes'
import type {
  StrategyFileKind,
  StrategyWorkspaceEntry,
  StrategyWorkspaceShortcut,
  StrategyWorkspaceState,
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

const activeTab = computed<StrategyFileTab | null>(() => (
  tabs.value.find(tab => tab.key === activeTabKey.value) ?? null
))

function depthClass(depth: number): string {
  return `strategy-file-tree__row--depth-${Math.min(depth, 4)}`
}

function shortcutIconName(shortcut: StrategyWorkspaceShortcut): string {
  if (shortcut.kind === 'log_dir') return 'explorer-type-doc'
  if (shortcut.in_root && shortcut.path) return strategyFileIconName(shortcut.path)
  return 'explorer-file'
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
  if (entry.type === 'directory') {
    toggleDirectory(entry)
    return
  }
  openPathTab(entry.path, entry.name, entry)
}

function openPathTab(
  path: string,
  label?: string,
  initialEntry?: StrategyWorkspaceEntry,
): void {
  const key = `path:${path}`
  if (tabs.value.some(tab => tab.key === key)) {
    activeTabKey.value = key
    return
  }
  tabs.value.push({
    key,
    label: label || strategyFileBaseName(path),
    source: 'path',
    path,
    initialEntry,
  })
  activeTabKey.value = key
}

function openKindTab(kind: StrategyFileKind, label: string): void {
  const key = `kind:${kind}`
  if (tabs.value.some(tab => tab.key === key)) {
    activeTabKey.value = key
    return
  }
  tabs.value.push({ key, label, source: 'kind', kind })
  activeTabKey.value = key
}

function openLogsTab(): void {
  const key = 'logs'
  if (tabs.value.some(tab => tab.key === key)) {
    activeTabKey.value = key
    return
  }
  tabs.value.push({ key, label: '日志', source: 'logs' })
  activeTabKey.value = key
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
  if (tabs.value.some(tab => tab.key === key)) activeTabKey.value = key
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
  activeTabKey.value = nextTab.key
  const buttons = (event.currentTarget as HTMLElement | null)
    ?.querySelectorAll<HTMLElement>('[role="tab"]')
  buttons?.[nextIndex]?.focus()
}

function closeTab(key: string): void {
  const index = tabs.value.findIndex(tab => tab.key === key)
  if (index < 0) return
  tabs.value.splice(index, 1)
  if (activeTabKey.value === key) {
    const next = tabs.value[index] ?? tabs.value[index - 1] ?? null
    activeTabKey.value = next?.key ?? null
  }
}

function onShowHiddenChange(event: Event): void {
  const target = event.target as HTMLInputElement | null
  showHidden.value = target ? target.checked : !showHidden.value
  void reloadTree()
}

onMounted(() => {
  alive = true
  void reloadTree()
})

watch(() => props.strategyId, () => {
  resetWorkspaceState()
  void reloadTree()
})

onBeforeUnmount(() => {
  alive = false
  treeSession += 1
})
</script>

<template>
  <div class="strategy-file-workspace" data-test="strategy-file-workspace" :data-strategy-id="strategyId">
    <header class="strategy-file-workspace__header">
      <span class="strategy-file-workspace__title">策略文件 · {{ strategyId }}</span>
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
    </header>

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
                <StrategyFileIcon :name="shortcutIconName(shortcut)" />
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
            <input
              v-model="filter"
              type="search"
              class="strategy-file-workspace__filter ds-input"
              placeholder="过滤文件"
              aria-label="过滤文件"
              data-test="strategy-file-filter"
            />
            <label class="strategy-file-workspace__hidden-toggle">
              <input
                type="checkbox"
                :checked="showHidden"
                data-test="strategy-file-show-hidden"
                @change="onShowHiddenChange"
              />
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
                <button
                  type="button"
                  class="strategy-file-tree__entry"
                  :class="{ 'is-expanded': isRowEntryExpanded(row) }"
                  :data-test="row.entry.type === 'directory' ? 'strategy-file-tree-dir' : 'strategy-file-tree-file'"
                  :data-entry-path="row.entry.path"
                  :data-entry-type="row.entry.type"
                  :aria-expanded="row.entry.type === 'directory' ? (isRowEntryExpanded(row) ? 'true' : 'false') : undefined"
                  @click="onRowClick(row)"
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
                {{ tab.label }}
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
              <StrategyFilePreview :strategy-id="strategyId" :tab="tab" />
            </div>
          </div>
        </template>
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
  gap: var(--spacer-8);
  flex-shrink: 0;
}

.strategy-file-workspace__title {
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
  color: var(--text-default);
  overflow-wrap: anywhere;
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

.strategy-file-workspace__shortcut:hover {
  border-color: var(--border-neutral-l2);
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
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  cursor: pointer;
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

.strategy-file-tree__entry:hover {
  background: var(--bg-overlay-l2);
}

.strategy-file-tree__entry:focus-visible {
  outline: var(--border-width-focus) solid var(--border-focus);
  outline-offset: 2px;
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
  border-bottom-color: var(--brand-500);
  background: var(--bg-base-secondary);
}

.strategy-file-workspace__tab {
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

.strategy-file-workspace__tab-item.is-active .strategy-file-workspace__tab {
  color: var(--text-brand);
}

.strategy-file-workspace__tab:hover {
  color: var(--text-default);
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

.strategy-file-workspace__tab-close:hover {
  background: var(--bg-overlay-l2);
  color: var(--text-default);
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
</style>
