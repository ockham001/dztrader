<script setup lang="ts">
import { ref, computed, onMounted, onUnmounted } from 'vue'
import { useLogsStore } from '@/stores/logs'
import { useSystemStore } from '@/stores/system'
import { formatBytes } from '@/composables/format'
import { useWebSocket } from '@/composables/wsClient'
import Dropdown from '@/components/shared/Dropdown.vue'
import DatePicker from '@/components/shared/DatePicker.vue'
import Tabs from '@/components/shared/Tabs.vue'
import LogViewerTab from '@/components/logs/LogViewerTab.vue'
import LogAnalysisTab from '@/components/logs/LogAnalysisTab.vue'

const store = useLogsStore()
const system = useSystemStore()
const ws = useWebSocket()

/** 日志浏览视图页签（#1378）：共享 Tabs */
const BROWSER_TAB_ITEMS: ReadonlyArray<{ value: 'viewer' | 'analysis'; label: string }> = [
  { value: 'viewer', label: '查看' },
  { value: 'analysis', label: '分析' },
]

const logBrowserEl = ref<HTMLElement | null>(null)
const sidebarFlex = ref(240)
interface DragInfo { startPos: number; startWidth: number }
const dragInfo = ref<DragInfo | null>(null)

async function handleSelectFile(path: string, logger: string): Promise<void> {
  if (store.tailEnabled) {
    ws.unsubscribeLog()
    store.setTailEnabled(false)
  }
  await store.selectFile(path, logger)
}

// ── 日志文件列表键盘导航（#206 B3）──────────────────────────────────────────
// 采用 ARIA Listbox 模式（APG 单选 listbox）：容器本身是唯一的 Tab 停靠点
// （tabindex=0），组内移动交给方向键，当前项由 aria-activedescendant 指示。
// 这样整个列表在 Tab 序列里只占一格——若每个 option 各带 tabindex，
// Tab 要按 N 次才穿过列表，且与「一个 listbox 是一个复合控件」的语义冲突。
//
// 键盘事件全部挂在**容器**上：option 已退出 Tab 序列（tabindex=-1），
// 键盘用户的焦点永远在容器，挂在 option 上的 keydown 是不可达的死路径。
// 因此 Enter/Space 也由容器处理——选中当前 activedescendant 项。

/** 列表项 DOM id：必须全局唯一且稳定（同一路径重复渲染时按 index 兜底） */
function fileOptionId(index: number): string {
  return `log-file-option-${index}`
}

/** 键盘导航的当前项索引：优先已选中文件，否则首个 */
const activeFileIndex = computed(() => {
  const idx = store.files.findIndex(f => f.path === store.selectedFile)
  return idx >= 0 ? idx : 0
})

/** 选中当前 activedescendant 项（Enter/Space 的等效动作） */
async function selectActiveFile(): Promise<void> {
  const file = store.files[activeFileIndex.value]
  if (file) await handleSelectFile(file.path, file.logger)
}

/** 方向键 / Home / End 移动当前项；Enter / Space 选中（单选 listbox 即移动即选中） */
async function onFileListKeydown(e: KeyboardEvent): Promise<void> {
  const total = store.files.length
  if (total === 0) return
  const current = activeFileIndex.value
  let next = current
  switch (e.key) {
    case 'ArrowDown': next = Math.min(total - 1, current + 1); break
    case 'ArrowUp': next = Math.max(0, current - 1); break
    case 'Home': next = 0; break
    case 'End': next = total - 1; break
    case 'Enter':
    case ' ':
      e.preventDefault()
      await selectActiveFile()
      return
    default: return
  }
  e.preventDefault()
  const file = store.files[next]
  if (file) await handleSelectFile(file.path, file.logger)
}

async function handleLoggerFilterChange(value: string | number): Promise<void> {
  await store.applyFileLoggerFilter(String(value))
}

async function handleDateFilterChange(value: string): Promise<void> {
  await store.applyFileDateFilter(value)
}

async function handleClearFileFilters(): Promise<void> {
  await store.clearFileFilters()
}

async function handleRefreshFiles(): Promise<void> {
  await store.refreshFiles()
}

function loadMoreFiles(): void {
  store.loadFiles(false)
}

function onSplitterDown(e: MouseEvent): void {
  if (!logBrowserEl.value) return
  e.preventDefault()
  dragInfo.value = { startPos: e.clientX, startWidth: sidebarFlex.value }
  window.addEventListener('mousemove', onSplitterMove)
  window.addEventListener('mouseup', onSplitterUp)
}

function onSplitterMove(e: MouseEvent): void {
  const di = dragInfo.value
  if (!di) return
  const delta = e.clientX - di.startPos
  const maxX = logBrowserEl.value ? logBrowserEl.value.clientWidth * 0.6 : 500
  sidebarFlex.value = Math.max(150, Math.min(maxX, di.startWidth + delta))
}

function onSplitterUp(): void {
  dragInfo.value = null
  window.removeEventListener('mousemove', onSplitterMove)
  window.removeEventListener('mouseup', onSplitterUp)
}

/// 从文件名提取最新日期（格式：logger_YYYY-MM-DD.log）
function extractLatestDate(filenames: { name: string }[]): string {
  let latest = ''
  for (const f of filenames) {
    const base = f.name.replace(/\.log$/, '')
    const match = base.match(/_(\d{4}-\d{2}-\d{2})$/)
    if (match && match[1] > latest) {
      latest = match[1]
    }
  }
  return latest
}

onMounted(async () => {
  if (store.files.length === 0) {
    await store.loadFiles(true)
    // 默认设置为列表中最新文件的日期
    if (!store.fileDateFilter && store.files.length > 0) {
      const latestDate = extractLatestDate(store.files)
      if (latestDate) {
        store.fileDateFilter = latestDate
        await store.loadFiles(true)
      }
    }
  }
})

onUnmounted(() => {
  onSplitterUp()
})
</script>

<template>
  <div class="logs-view">
    <div class="page-header">
      <h1 class="page-title">日志</h1>
    </div>

    <!-- #847：级别控制已移入系统设置「日志」页签；本页只负责看日志 -->
    <div class="section-gap">
      <div class="ds-card">
        <div class="log-browser__header">
          <div class="ds-card__title log-browser__title">日志浏览器</div>
          <Tabs
            v-model="store.browserTab"
            :items="BROWSER_TAB_ITEMS"
            label="日志浏览视图"
            class="log-browser__tabs"
          />
        </div>
        <div ref="logBrowserEl" class="log-browser" :style="{ '--log-browser-sidebar-width': `${sidebarFlex}px` }">
          <div class="log-browser__sidebar">
            <div class="log-browser__toolbar">
              <div class="log-browser__toolbar-spacer"></div>
              <button
                class="ds-btn ds-btn--secondary ds-btn--icon log-browser__refresh-btn"
                type="button"
                aria-label="刷新文件列表"
                :disabled="store.filesLoading"
                @click="handleRefreshFiles"
                title="刷新文件列表"
              >
                <span class="icon log-browser__refresh-icon" data-icon></span>
              </button>
            </div>
            <div class="log-browser__filter">
              <Dropdown
                :items="store.loggerFilterItems"
                :model-value="store.fileLoggerFilter"
                placeholder="全部 Logger"
                @update:model-value="handleLoggerFilterChange"
              />
            </div>
            <div class="log-browser__date-filter">
              <DatePicker
                :model-value="store.fileDateFilter"
                @update:model-value="handleDateFilterChange"
              />
            </div>
            <div
              class="log-browser__file-list"
              role="listbox"
              aria-label="日志文件"
              tabindex="0"
              :aria-activedescendant="store.files.length > 0 ? fileOptionId(activeFileIndex) : undefined"
              @keydown="onFileListKeydown"
            >
              <!-- 点击是鼠标便利路径；键盘等效路径全部在容器上（role=listbox 的
                   @keydown：方向键移动 + Enter/Space 选中），option 自身退出 Tab 序列
                   故不该有自己的 keydown（挂了也是不可达的死路径）。 -->
              <!-- eslint-disable-next-line vuejs-accessibility/click-events-have-key-events -- option 的键盘路径由 listbox 容器统一处理 -->
              <div
                v-for="(f, index) in store.files"
                :id="fileOptionId(index)"
                :key="f.path"
                class="log-browser__file-item"
                :class="{ 'is-selected': f.path === store.selectedFile }"
                role="option"
                tabindex="-1"
                :aria-selected="f.path === store.selectedFile"
                @click="handleSelectFile(f.path, f.logger)"
              >
                <div class="log-browser__file-name">
                  {{ f.name }}
                  <span v-if="system.isSelf(f.logger)" class="log-browser__dzweb-badge">WebUI</span>
                </div>
                <div class="log-browser__file-meta">
                  <span>{{ formatBytes(f.size) }}</span>
                  <span>{{ f.mtime.substring(0, 10) }}</span>
                </div>
              </div>
              <div v-if="store.filesLoading" class="log-browser__file-empty">加载中...</div>
              <!-- #853：空列表要能区分「筛得太窄」与「本来就没有文件」 -->
              <div
                v-if="!store.filesLoading && store.files.length === 0"
                class="log-browser__file-empty"
                data-test="log-files-empty"
              >
                <template v-if="store.hasFileFilters">
                  <div>没有匹配当前筛选条件的日志文件</div>
                  <button
                    class="ds-btn ds-btn--secondary ds-btn--sm log-browser__file-empty-action"
                    type="button"
                    @click="handleClearFileFilters"
                  >清除筛选</button>
                </template>
                <template v-else>暂无日志文件</template>
              </div>
            </div>
            <button
              v-if="store.filesHasMore && !store.filesLoading"
              class="ds-btn ds-btn--secondary ds-btn--sm log-browser__load-more"
              type="button"
              @click="loadMoreFiles"
            >加载更多</button>
          </div>

          <!-- 拖拽分隔条：纯鼠标横向调宽便利路径，键盘用户无需它也能看到全部内容
               （列表与正文各自可滚动），故不做 role/tabindex 伪装成可聚焦控件。
               键盘可调的等效交互登记在后续票（#206 范围外）。 -->
          <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 拖拽把手，键盘等效交互走后续票 -->
          <div class="splitter-v log-splitter" @mousedown="onSplitterDown"></div>

          <div class="log-browser__content">
            <LogViewerTab v-show="store.browserTab === 'viewer'" />
            <LogAnalysisTab v-show="store.browserTab === 'analysis'" />
          </div>
        </div>
      </div>
    </div>
  </div>
</template>

<style scoped>
/* ── #346：模板静态内联样式归位（只搬运不改值）── */
.logs-view {
  flex: 1;
  overflow: auto;
  max-width: 1400px;
  width: 100%;
  margin: 0 auto;
  padding: var(--spacer-32) var(--spacer-24);
}

/* 页面主标题（原内联 heading-xl 三元组 + 去默认 margin） */
.page-title {
  margin: 0;
  font-size: var(--heading-xl-font-size);
  line-height: var(--heading-xl-line-height);
  font-weight: var(--heading-xl-font-weight);
  color: var(--text-default);
}

.page-header {
  margin-bottom: var(--spacer-24);
}

.section-gap {
  margin-bottom: var(--spacer-24);
}

.log-browser__header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  margin-bottom: var(--spacer-16);
}

/* 原内联 margin-bottom: 0（压在 .ds-card__title 的默认 margin 上） */
.log-browser__title {
  margin-bottom: 0;
}

/* 原内联 margin-bottom: 0（压在 .ds-tabs 上） */
.log-browser__tabs {
  margin-bottom: 0;
}

.log-browser {
  display: grid;
  /* 拖拽前的初始侧栏宽度；运行时由模板 :style 覆盖为实测 px。
     在 CSS 侧声明默认值是为了让 token 引用有定义处（tokenContrast.spec.ts 检查 2）。 */
  --log-browser-sidebar-width: 240px;

  grid-template-columns: minmax(200px, var(--log-browser-sidebar-width)) 6px minmax(300px, 1fr);
  overflow: hidden;
  min-height: 500px;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-12);
  background: var(--bg-base-secondary);
}

.log-splitter {
  width: 6px;
  cursor: col-resize;
  flex-shrink: 0;
  margin: 0;
  position: relative;
  background: transparent;
  transition: background-color 120ms;
  z-index: 5;
}

.log-splitter::before {
  content: '';
  position: absolute;
  z-index: -1;
  left: -7px;
  right: -7px;
  top: 0;
  bottom: 0;
}

.log-splitter::after {
  content: '';
  position: absolute;
  top: 50%;
  left: 50%;
  transform: translate(-50%, -50%);
  width: 2px;
  height: 32px;
  border-radius: var(--radius-1);
  background: var(--border-neutral-l1);
  transition: background-color 120ms;
}

.log-splitter:hover {
  background: var(--bg-brand);
}

.log-splitter:hover::after {
  background: var(--bg-brand);
}

.log-browser__sidebar {
  display: flex;
  flex-direction: column;
  overflow: hidden;
  min-width: 0;
  border-right: 1px solid var(--border-neutral-l1);
}

.log-browser__toolbar {
  display: flex;
  align-items: center;
  padding: var(--spacer-8) var(--spacer-8) 0;
}

.log-browser__toolbar-spacer {
  flex: 1;
}

.log-browser__refresh-btn {
  flex-shrink: 0;
  height: 32px;
  width: 32px;
}

/* 刷新图标：逐实例固定的尺寸与图标地址（原模板内联 :style），进类后可被主题变量统一覆盖。
   用「按钮类 + 图标类」两段选择器：全局 `.ds-btn .icon` 也是两段特异度，仅靠 scoped 的
   [data-v-*] 会打平、依赖样式表顺序；显式多一段类确保 14px 稳定压过按钮内图标基线 16px。 */
.log-browser__refresh-btn .log-browser__refresh-icon {
  width: var(--icon-size-14);
  height: var(--icon-size-14);

  --icon-url: url('/icons/builtin/Refresh.svg');
}

.log-browser__filter {
  display: flex;
  align-items: center;
  padding: var(--spacer-8);
  position: relative;
  z-index: 10;
}

.log-browser__filter .ds-dropdown {
  width: 100%;
  flex-shrink: 0;
}

.log-browser__date-filter {
  padding: 0 var(--spacer-8) var(--spacer-8);
}

.log-browser__file-list {
  flex: 1;
  overflow-y: auto;
  padding: var(--spacer-4);
  border-top: 1px solid var(--border-neutral-l1);
}

.log-browser__file-item {
  padding: var(--spacer-8);
  border-radius: var(--radius-8);
  cursor: pointer;
  transition: background 0.1s ease;
}

.log-browser__file-item:hover {
  background: var(--bg-overlay-l1);
}

.log-browser__file-item.is-selected {
  background: var(--bg-overlay-l2);
}

.log-browser__file-name {
  font-size: var(--body-sm-font-size);
  color: var(--text-default);
  font-family: var(--code-terminal-font-family);
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.log-browser__dzweb-badge {
  display: inline-block;
  font-size: var(--font-size-9);
  padding: var(--spacer-1) var(--spacer-4);
  margin-left: var(--spacer-4);
  border-radius: var(--radius-3);
  background: var(--bg-overlay-l2);
  color: var(--text-tertiary);
  vertical-align: middle;
}

.log-browser__file-meta {
  display: flex;
  gap: var(--spacer-8);
  font-size: var(--font-size-10);
  color: var(--text-tertiary);
  margin-top: var(--spacer-2);
}

.log-browser__file-empty {
  padding: var(--spacer-16);
  text-align: center;
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
}

.log-browser__file-empty-action {
  margin-top: var(--spacer-8);
}

.log-browser__load-more {
  margin: var(--spacer-8);
  justify-content: center;
}

.log-browser__content {
  display: flex;
  flex-direction: column;
  overflow: hidden;
  min-width: 0;
  border: none;
  border-radius: 0;
  background: transparent;
}

/* ===== 响应式：窄屏单列布局 ===== */
@media (max-width: 1024px) {
  .log-browser {
    display: flex !important;
    flex-direction: column;
    overflow: visible !important;
    gap: var(--spacer-8);
    padding: var(--spacer-8);
    min-height: auto !important;
  }

  .log-splitter {
    display: none !important;
  }

  .log-browser__sidebar {
    border-right: none;
    flex: none !important;
    min-height: auto;
  }

  .log-browser__content {
    flex: none !important;
    min-height: 400px;
    border: 1px solid var(--border-neutral-l1);
    border-radius: var(--radius-12);
    background: var(--bg-base-secondary);
    overflow: hidden;
  }
}

/* ===== #853：手机（<768）侧栏的 logger / 日期筛选让位给查看器的「筛选」按钮 =====
   收起的**行为分支**（按钮 vs 展开的面板）走 useBreakpoint 的 md=768，本段只负责
   把桌面形态的这两个控件从布局里移走——两处对同一宽度（767.98 / 768）给出同一判断。 */
@media (max-width: 767.98px) {
  .log-browser__filter,
  .log-browser__date-filter {
    display: none;
  }
}
</style>
