<script setup lang="ts">
import { ref, computed, watch, onMounted, onUnmounted, nextTick } from 'vue'
import { RecycleScroller } from 'vue-virtual-scroller'
import type { RecycleScrollerExposed } from 'vue-virtual-scroller'
import 'vue-virtual-scroller/dist/vue-virtual-scroller.css'
import { useLogsStore } from '@/stores/logs'
import { useSystemStore } from '@/stores/system'
import { useWebSocket } from '@/composables/wsClient'
import { SELF_LOG_TAIL_DISABLED_TEXT } from '@/composables/logTailNotice'
import { LOG_LEVELS, type LogFilterKey } from '@/stores/logs'
import { LEVEL_COLORS, levelColor } from '@/composables/useLogLevelColors'
import { useBreakpoint } from '@/composables/useBreakpoint'
import { copyTextToClipboard } from '@/composables/clipboard'
import { tsvText, type ExportColumn } from '@/composables/tableExport'
import { registerDataRecoverySource } from '@/composables/dataRecovery'
import { useToastStore } from '@/stores/toast'
import Dropdown from '@/components/shared/Dropdown.vue'
import type { DropdownItem } from '@/components/shared/Dropdown.vue'
import DatePicker from '@/components/shared/DatePicker.vue'
import type { LogLine } from '@/types/api'

const store = useLogsStore()
const system = useSystemStore()
const ws = useWebSocket()
const toast = useToastStore()
const scroller = ref<RecycleScrollerExposed | null>(null)

// #853：窄屏（<768）把四个筛选条件收进一个「筛选」按钮。
// 行为分支（按钮 vs 展开的筛选控件）读 useBreakpoint 的 md 档；布局重排（侧栏的
// logger / 日期控件隐藏）走 `views/LogsView.vue` 的 CSS @media 767.98px——两者对同一宽度
// 给同一判断，不新增断点。chips 一行与触摸目标由本组件样式 / 全局触摸规则承担。
const { isMobile } = useBreakpoint()

/** 实时开关被禁用的原因（#207 C2）：只在「选中文件是 WebUI 自身日志」时成立。
 *  文案与 wsHandlers 的退订 toast 共用同一常量（composables/logTailNotice）。 */
const tailDisabledReason = computed<string>(() => {
  if (!store.selectedFile) return ''
  if (system.isSelf(store.selectedLogger)) {
    return SELF_LOG_TAIL_DISABLED_TEXT
  }
  return ''
})

function levelTagClass(level: string): string {
  return `log-level-tag log-level-${level}`
}

function highlightMessage(msg: string): string {
  const escaped = msg
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
  const pattern = /(\d{4}-\d{2}-\d{2}[T ]\d{2}:\d{2}:\d{2}(?:\.\d+)?)|(\b\w+:\/\/\S+)|(\b\w*Exception\b)|(\b0x[0-9a-fA-F]+\b)|(\w+)=|("(?:[^"\\]|\\.)*")|('(?:[^'\\]|\\.)*')|(\d+\.?\d*)/g
  return escaped.replace(pattern, (match, date, url, exception, hex, kvKey, dstr, sstr, num) => {
    if (date !== undefined) return `<span class="log-date">${date}</span>`
    if (url !== undefined) return `<span class="log-url">${url}</span>`
    if (exception !== undefined) return `<span class="log-exception">${exception}</span>`
    if (hex !== undefined) return `<span class="log-hex">${hex}</span>`
    if (kvKey !== undefined) return `<span class="log-kv-key">${kvKey}</span>=`
    if (dstr !== undefined) return `<span class="log-string">${dstr}</span>`
    if (sstr !== undefined) return `<span class="log-string">${sstr}</span>`
    if (num !== undefined) return `<span class="log-number">${num}</span>`
    return match
  })
}

function highlightKeyword(text: string): string {
  if (!store.keyword) return text
  const kw = store.keyword.replace(/[.*+?^${}()|[\]\\]/g, '\\$&')
  return text.replace(
    new RegExp(`(${kw})`, 'gi'),
    '<span class="log-highlight">$1</span>'
  )
}

const STRATEGY_LEVEL_RE = /\b(trace|debug|info|warn|warning|error|fatal|critical)\b/i
function detectStrategyLevel(raw: string): string {
  const match = raw.match(STRATEGY_LEVEL_RE)
  if (!match) return ''
  return match[1].toLowerCase()
}

function lineLevel(line: LogLine): string {
  if (line.parsed) return line.level
  return detectStrategyLevel(line.raw)
}

function isErrorLine(line: LogLine): boolean {
  const lvl = lineLevel(line)
  return lvl === 'error' || lvl === 'critical'
}

// ── #853 窄屏筛选：四个条件（logger / 日期 / 级别 / 关键字）收进「筛选」按钮 ──────
// 面板是**页内展开的 disclosure**（非模态）：不劫持焦点、不锁背景滚动。
// 不做绝对定位弹层的原因：祖先 `.log-viewer-panel` 是 `overflow: hidden`（定高虚拟滚动的
// 前提），绝对定位子层会被裁掉；改成 visible 会动到桌面形态，违反「桌面不变」。
const filterPanelOpen = ref(false)
const filterToggleEl = ref<HTMLButtonElement | null>(null)
const activeFilterCount = computed(() => store.activeFilters.length)

function toggleFilterPanel(): void {
  filterPanelOpen.value = !filterPanelOpen.value
}

function closeFilterPanel(): void {
  filterPanelOpen.value = false
}

/** 弹层外点击收起（保持与 Dropdown / DatePicker 的既有交互一致） */
function onFilterPanelOutsideClick(e: MouseEvent): void {
  const target = e.target as HTMLElement | null
  if (!target?.closest('.log-filter')) closeFilterPanel()
}

/** Esc 收起并把焦点还给触发按钮（非模态面板不抢焦点，但关闭后不该把焦点丢在虚空） */
function onFilterPanelKeydown(e: KeyboardEvent): void {
  if (e.key !== 'Escape') return
  closeFilterPanel()
  filterToggleEl.value?.focus()
}

watch(filterPanelOpen, (open) => {
  if (open) {
    document.addEventListener('click', onFilterPanelOutsideClick)
    document.addEventListener('keydown', onFilterPanelKeydown)
  } else {
    document.removeEventListener('click', onFilterPanelOutsideClick)
    document.removeEventListener('keydown', onFilterPanelKeydown)
  }
})

/** 跨到桌面档时收起：桌面不渲染该面板，避免回来时残留展开态 */
watch(isMobile, (mobile) => {
  if (!mobile) closeFilterPanel()
})

/** 移除单个已生效条件：文件条件走 store 动作（与桌面侧栏同一实现），
 *  内容条件与控件同一条路径（含「改筛选即停实时」的既有约定）。 */
async function removeFilter(key: LogFilterKey): Promise<void> {
  if (key === 'logger') {
    await store.applyFileLoggerFilter('')
    return
  }
  if (key === 'date') {
    await store.applyFileDateFilter('')
    return
  }
  if (key === 'level') {
    await applyLevelFilter('')
    return
  }
  await applyKeywordFilter('')
}

async function handleLoggerFilterChange(value: string | number): Promise<void> {
  await store.applyFileLoggerFilter(String(value))
}

async function handleDateFilterChange(value: string): Promise<void> {
  await store.applyFileDateFilter(value)
}

/** 改内容筛选 = 停实时（否则新过滤与追加的实时行会混在一起） */
function stopTailForFilterChange(): void {
  if (!store.tailEnabled) return
  ws.unsubscribeLog()
  store.setTailEnabled(false)
}

async function applyLevelFilter(value: string): Promise<void> {
  store.levelFilter = value
  stopTailForFilterChange()
  await store.loadContent()
}

async function applyKeywordFilter(value: string): Promise<void> {
  store.keyword = value
  stopTailForFilterChange()
  await store.loadContent()
}

function toggleTail(): void {
  if (store.tailEnabled) {
    store.setTailEnabled(false)
    ws.unsubscribeLog()
  } else {
    if (!store.selectedFile) return
    store.setTailEnabled(true)
    ws.subscribeLog(store.selectedFile)
    nextTick(() => scrollToBottom())
  }
}

function scrollToBottom(): void {
  if (scroller.value && store.lines.length > 0) {
    scroller.value.scrollToItem(store.lines.length - 1)
  }
}

async function refreshContent(): Promise<void> {
  await store.loadContent()
  nextTick(() => scrollToBottom())
}

const levelItems: DropdownItem[] = [
  { value: '', label: '全部级别' },
  ...LOG_LEVELS.map(lvl => ({
    value: lvl,
    label: lvl,
    dot: LEVEL_COLORS[lvl] ?? 'var(--text-tertiary)',
  })),
]

async function handleLevelChange(value: string | number): Promise<void> {
  await applyLevelFilter(String(value))
}

// 过滤输入按契约 rest §4 防抖 300ms 后才发请求（保护 dzweb 单线程 IO）
let keywordTimer: ReturnType<typeof setTimeout> | null = null
function handleKeywordInput(event: Event): void {
  const value = (event.target as HTMLInputElement).value
  if (keywordTimer) clearTimeout(keywordTimer)
  keywordTimer = setTimeout(() => {
    keywordTimer = null
    void applyKeywordFilter(value)
  }, 300)
}

/** 选中文件在文件列表里的字节数（不在列表里 = null）：文件空态的**主判据**。
 *  `stats` 只数可解析行，纯未解析格式（策略日志）会得到 0，不能据它断言文件为空。 */
const selectedFileSize = computed<number | null>(() => {
  const file = store.files.find(item => item.path === store.selectedFile)
  return file ? file.size : null
})

/** 只信任**属于当前文件**的统计（切文件到新统计到达之间是上一文件的，不能拿来下结论） */
const statsForSelectedFile = computed(() =>
  store.stats && store.statsFile === store.selectedFile ? store.stats : null,
)

/** 该文件确实没有任何内容：大小为 0，或（不在文件列表时）未筛选统计为 0 */
const selectedFileEmpty = computed<boolean>(() => {
  if (selectedFileSize.value !== null) return selectedFileSize.value === 0
  return statsForSelectedFile.value?.total === 0
})

/** 内容为空时是「筛选过窄」还是「文件本身没内容」（#853）。
 *  有内容筛选且文件非空 → 归因于筛选并给「清除筛选条件」；两者都未知时按筛选口径提示，
 *  宁可多说一句，也不让用户以为文件坏了。 */
const filteredEmpty = computed<boolean>(() => {
  if (!store.selectedFile || store.lines.length > 0) return false
  if (!store.hasContentFilters) return false
  return !selectedFileEmpty.value
})

async function clearContentFilters(): Promise<void> {
  stopTailForFilterChange()
  store.levelFilter = ''
  store.keyword = ''
  await store.loadContent()
}

/** 复制列 = 查看器一行展示的五个字段（级别按行派生，未解析行用 raw 兜底）。
 *  时间取**完整**时间戳：表格里为省宽只显示时分秒，粘出去要能定位到哪一刻。
 *  转义 / 表头 / CRLF 全部走 `tableExport.tsvText`（与交易数据「复制选中行」同一实现）。 */
const COPY_COLUMNS: readonly ExportColumn<LogLine>[] = [
  { label: '序号', value: line => String(line.n) },
  { label: '时间', value: line => line.ts },
  { label: '级别', value: line => lineLevel(line) },
  { label: 'Logger', value: line => line.logger },
  { label: '消息', value: line => (line.parsed ? line.msg : line.raw) },
]

/** 复制「当前筛选结果」= 当前查看器里的行（filtered rows，制表符分隔）：
 *  不另做全量导出（本票明确不做 CSV 导出，避免诱导在表格软件里分析日志）。
 *  成功不弹 toast（ADR 0080 决策 4：「已复制」是纯操作回执）；失败必须可见。 */
async function copyFilteredResult(): Promise<void> {
  const text = tsvText(COPY_COLUMNS, store.lines)
  if (!text) return
  if (!await copyTextToClipboard(text)) {
    toast.error('复制失败：浏览器不允许访问剪贴板')
  }
}

watch(() => store.lines.length, () => {
  if (store.tailEnabled) {
    nextTick(() => scrollToBottom())
  }
})

watch(() => store.contentLoading, (loading, prev) => {
  if (!loading && prev) {
    nextTick(() => scrollToBottom())
  }
})

/** 重连数据面恢复注销函数（#1236：组件卸载后不再触发重订阅） */
let disposeRecovery: (() => void) | null = null

onMounted(() => {
  // #1236 / ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条：
  // 已打开 tail（tailEnabled 且已选文件）时，重连后重订阅当前文件（恢复 log_line 实时流）；
  // 订阅绑定连接（契约 webui-ws §3 subscribe_log），断线即随旧连接失效，故重连必须重建。
  // 当前文件内容由 logs store 的 'logs' 恢复源静默重载，这里不重复发内容请求。
  disposeRecovery = registerDataRecoverySource({
    id: 'log-tail',
    isInitialized: () => store.tailEnabled && !!store.selectedFile,
    refresh: () => {
      if (!store.tailEnabled || !store.selectedFile) return
      ws.subscribeLog(store.selectedFile)
      nextTick(() => scrollToBottom())
    },
  })
  if (store.tailEnabled && store.selectedFile) {
    ws.subscribeLog(store.selectedFile)
  }
})

onUnmounted(() => {
  disposeRecovery?.()
  disposeRecovery = null
  // M14: 清理未触发的关键字防抖定时器（避免卸载后改共享 store 状态）
  if (keywordTimer) {
    clearTimeout(keywordTimer)
    keywordTimer = null
  }
  // #853：面板打开时挂的两个 document 监听随组件一起摘掉
  document.removeEventListener('click', onFilterPanelOutsideClick)
  document.removeEventListener('keydown', onFilterPanelKeydown)
  if (store.tailEnabled) {
    ws.unsubscribeLog()
  }
})

function formatTs(ts: string): string {
  if (ts.length > 19) return ts.substring(11, 19)
  return ts
}
</script>

<template>
  <div class="log-viewer-panel">
    <div class="log-viewer__toolbar">
      <div class="log-viewer__toolbar-row log-viewer__toolbar-row--filters">
        <!-- #853：窄屏（<768）四个筛选条件收进一个带计数的按钮；桌面形态不变 -->
        <div v-if="isMobile" class="log-filter" :class="{ 'is-open': filterPanelOpen }">
          <button
            ref="filterToggleEl"
            class="ds-btn ds-btn--secondary ds-btn--sm log-filter__toggle"
            type="button"
            data-test="log-filter-toggle"
            :aria-controls="filterPanelOpen ? 'log-filter-panel' : undefined"
            :aria-expanded="filterPanelOpen"
            @click="toggleFilterPanel"
          >
            筛选
            <span class="log-filter__count" data-test="log-filter-count">{{ activeFilterCount }}</span>
            <span class="log-filter__sr-only">个筛选条件已生效</span>
          </button>
          <div
            v-if="filterPanelOpen"
            id="log-filter-panel"
            class="log-filter__panel"
            role="group"
            aria-label="日志筛选条件"
            data-test="log-filter-panel"
          >
            <div class="log-filter__field">
              <label class="log-filter__field-label" for="log-filter-logger">Logger</label>
              <Dropdown
                id="log-filter-logger"
                :items="store.loggerFilterItems"
                :model-value="store.fileLoggerFilter"
                placeholder="全部 Logger"
                @update:model-value="handleLoggerFilterChange"
              />
            </div>
            <div class="log-filter__field">
              <span class="log-filter__field-label">日期</span>
              <DatePicker
                :model-value="store.fileDateFilter"
                @update:model-value="handleDateFilterChange"
              />
            </div>
            <div class="log-filter__field">
              <label class="log-filter__field-label" for="log-filter-level">级别</label>
              <Dropdown
                id="log-filter-level"
                :items="levelItems"
                :model-value="store.levelFilter"
                placeholder="全部级别"
                @update:model-value="handleLevelChange"
              />
            </div>
            <div class="log-filter__field">
              <label class="log-filter__field-label" for="log-filter-keyword">关键字</label>
              <div class="ds-input log-filter__keyword">
                <input
                  id="log-filter-keyword"
                  type="text"
                  placeholder="关键字搜索..."
                  :value="store.keyword"
                  @input="handleKeywordInput"
                >
              </div>
            </div>
          </div>
        </div>
        <template v-else>
          <Dropdown
            :items="levelItems"
            :model-value="store.levelFilter"
            placeholder="全部级别"
            @update:model-value="handleLevelChange"
          />
        </template>
        <span class="log-viewer__info">约 {{ store.totalLines }} 行 · 显示 {{ store.lines.length }} 行</span>
        <div v-if="!isMobile" class="ds-input log-viewer__search">
          <input
            type="text"
            placeholder="关键字搜索..."
            aria-label="搜索日志关键字"
            :value="store.keyword"
            @input="handleKeywordInput"
          >
        </div>
      </div>
      <!-- #853：收起后以 chips 一行展示当前生效条件，每个可单独移除 -->
      <div
        v-if="isMobile && activeFilterCount > 0"
        class="log-filter__chips"
        data-test="log-filter-chips"
      >
        <span
          v-for="filter in store.activeFilters"
          :key="filter.key"
          class="log-filter__chip"
          data-test="log-filter-chip"
          :data-filter="filter.key"
        >
          <span class="log-filter__chip-label">{{ filter.label }}</span>
          <button
            class="ds-btn ds-btn--icon ds-btn--sm log-filter__chip-remove"
            type="button"
            data-test="log-filter-chip-remove"
            :aria-label="`移除筛选条件：${filter.label}`"
            @click="removeFilter(filter.key)"
          >
            <span class="icon log-filter__chip-remove-icon" data-icon aria-hidden="true"></span>
          </button>
        </span>
      </div>
      <div class="log-viewer__toolbar-row log-viewer__toolbar-row--actions">
        <div class="log-viewer__actions-spacer"></div>
        <button class="ds-btn ds-btn--secondary ds-btn--sm" type="button" @click="scrollToBottom">跳到底部</button>
        <button
          class="ds-btn ds-btn--secondary ds-btn--sm"
          type="button"
          :disabled="store.contentLoading || !store.selectedFile"
          @click="refreshContent"
        >
          {{ store.contentLoading ? '...' : '刷新' }}
        </button>
        <button
          class="ds-btn ds-btn--secondary ds-btn--sm"
          type="button"
          data-test="log-copy-result"
          :disabled="store.contentLoading || store.lines.length === 0"
          title="复制当前显示的日志行（制表符分隔）"
          @click="copyFilteredResult"
        >复制结果</button>
        <!-- 图形开关：可见名称「实时」写在 label 外的 span 里，读屏拿不到（同 SyncSwitch，
             #233），故显式给 aria-label。nesting 让两条 lint 规则通过，但 lint 不查 label 有无文字 -->
        <label
          class="ds-switch"
          :class="{ 'log-viewer__tail-switch--disabled': !!tailDisabledReason }"
          :title="tailDisabledReason"
        >
          <input
            type="checkbox"
            :checked="store.tailEnabled"
            :disabled="!store.selectedFile || !!tailDisabledReason"
            data-test="log-tail-switch"
            aria-label="实时"
            @change="toggleTail"
          >
          <span class="ds-switch__track"><span class="ds-switch__thumb"></span></span>
        </label>
        <span class="log-viewer__tail-label">实时</span>
        <!-- #207 C2：禁用态必须有可见解释（原因此前只写在代码注释里） -->
        <span
          v-if="tailDisabledReason"
          class="log-viewer__tail-hint"
          data-test="log-tail-hint"
        >{{ tailDisabledReason }}</span>
      </div>
    </div>

    <div class="log-viewer__lines">
      <div v-if="store.contentLoading" class="log-viewer__file-empty">加载中...</div>
      <div v-else-if="store.lines.length === 0" class="log-viewer__file-empty" data-test="log-viewer-empty">
        <template v-if="!store.selectedFile">请选择左侧日志文件</template>
        <template v-else-if="filteredEmpty">
          <div>没有匹配当前筛选条件的日志行</div>
          <div v-if="statsForSelectedFile" class="log-viewer__empty-hint">该文件共 {{ statsForSelectedFile.total }} 行</div>
          <button
            class="ds-btn ds-btn--secondary ds-btn--sm log-viewer__empty-action"
            type="button"
            @click="clearContentFilters"
          >清除筛选条件</button>
        </template>
        <template v-else>该文件暂无日志内容</template>
      </div>
      <RecycleScroller
        v-else
        ref="scroller"
        class="log-viewer__scroller"
        :items="store.lines"
        :item-size="20"
        key-field="n"
        v-slot="{ item }"
      >
        <div
          class="log-row"
          :class="{ 'log-row-error': isErrorLine(item) }"
        >
          <span class="log-row__n">{{ item.n }}</span>
          <span class="log-row__ts">{{ formatTs(item.ts) }}</span>
          <span :class="levelTagClass(lineLevel(item))" :style="{ color: levelColor(lineLevel(item)) }">
            {{ lineLevel(item) || '----' }}
          </span>
          <span class="log-row__logger">{{ item.logger }}</span>
          <!-- 安全说明：highlightMessage 先对 & < > 做 HTML 转义，再对转义文本做 span 高亮；
               highlightKeyword 仅对已转义文本包 <mark>，无注入路径。v-html 仅用于此受控高亮场景
               （eslint 在配置层面豁免本文件的 vue/no-v-html，见 eslint.config.js） -->
          <span
            class="log-row__msg"
            v-html="highlightKeyword(highlightMessage(item.parsed ? item.msg : item.raw))"
          ></span>
        </div>
      </RecycleScroller>
    </div>
  </div>
</template>

<style scoped>
.log-viewer-panel {
  flex: 1;
  min-height: 400px;
  min-width: 0;
  display: flex;
  flex-direction: column;
  overflow: hidden;
}

.log-viewer__toolbar {
  display: grid;
  grid-template-rows: auto auto;
  gap: var(--spacer-4);
  padding: var(--spacer-8) var(--spacer-12);
  border-bottom: 1px solid var(--border-neutral-l1);
}

.log-viewer__toolbar-row {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
}

.log-viewer__toolbar-row--filters {
  flex-wrap: wrap;
}

.log-viewer__toolbar-row--actions {
  flex-wrap: wrap;
}

.log-viewer__actions-spacer {
  flex: 1;
}

.log-viewer__tail-label {
  font-size: var(--body-sm-font-size);
  color: var(--text-secondary);
  white-space: nowrap;
}

/* #207 C2：实时开关禁用态的解释文案（与开关同一行，弱化以免抢焦点） */
.log-viewer__tail-hint {
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  color: var(--text-tertiary);
  white-space: nowrap;
}

/* #207 C2：禁用态视觉（.ds-switch 本身只按 input:disabled 变灰，仍像可点）。
   本页 scoped 类名，避免动全局组件库的 .ds-switch。
   （#346 后 SyncSwitch 的禁用态光标/透明度也已由自身 `.ds-switch--disabled` 类承担。） */
.log-viewer__tail-switch--disabled {
  cursor: not-allowed;
  opacity: 0.5;
}

.log-viewer__toolbar .ds-dropdown {
  width: auto;
  flex-shrink: 0;
  max-width: 160px;
}

.log-viewer__search {
  flex: 1;
  min-width: 120px;
}

.log-viewer__search input {
  height: 32px;
}

.log-viewer__info {
  font-size: var(--font-size-10);
  color: var(--text-tertiary);
  white-space: nowrap;
  flex-shrink: 0;
}

.log-viewer__lines {
  flex: 1;
  overflow: auto;
}

.log-viewer__scroller {
  height: 100%;
  font-family: var(--code-terminal-font-family);
  font-size: var(--code-terminal-font-size);
  line-height: var(--code-terminal-line-height);
}

.log-viewer__lines :deep(.vue-recycle-scroller__item-wrapper) {
  overflow: visible;
}

.log-viewer__lines :deep(.vue-recycle-scroller__item-view) {
  width: auto;
}

.log-viewer__lines :deep(.vue-recycle-scroller.direction-vertical) {
  overflow-x: auto;
}

.log-row {
  display: flex;
  align-items: baseline;
  gap: var(--spacer-8);
  padding: var(--spacer-1) var(--spacer-8);
  white-space: nowrap;
}

.log-row:hover {
  background: var(--bg-overlay-l1);
}

.log-row-error {
  background: color-mix(in srgb, var(--status-error-default) 8%, transparent);
}

.log-row__n {
  color: var(--text-tertiary);
  flex-shrink: 0;
  width: 50px;
  text-align: right;
  font-variant-numeric: tabular-nums;
}

.log-row__ts {
  color: var(--text-tertiary);
  flex-shrink: 0;
  font-variant-numeric: tabular-nums;
}

.log-level-tag {
  flex-shrink: 0;
  font-weight: 600;
  width: 50px;
  text-align: center;
}

.log-row__logger {
  color: var(--text-secondary);
  flex-shrink: 0;
  max-width: 120px;
  overflow: hidden;
  text-overflow: ellipsis;
}

.log-row__msg {
  color: var(--text-default);
  flex: 1;
  min-width: 0;
}

.log-viewer-panel :deep(.log-kv-key) { color: var(--log-kv-key); }
.log-viewer-panel :deep(.log-number) { color: var(--log-number); }
.log-viewer-panel :deep(.log-string) { color: var(--log-string); }
.log-viewer-panel :deep(.log-hex) { color: var(--log-hex); }
.log-viewer-panel :deep(.log-date) { color: var(--log-date); }
.log-viewer-panel :deep(.log-url) { color: var(--log-url); }
.log-viewer-panel :deep(.log-exception) { color: var(--log-exception); font-style: italic; }

.log-viewer-panel :deep(.log-highlight) {
  background: color-mix(in srgb, var(--status-warning-default) 30%, transparent);
  border-radius: var(--radius-2);
}

.log-viewer__file-empty {
  padding: var(--spacer-48);
  text-align: center;
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
}

.log-viewer__empty-hint {
  margin-top: var(--spacer-4);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.log-viewer__empty-action {
  margin-top: var(--spacer-12);
}

/* ===== #853 窄屏筛选（只在 <768 渲染；行为分支见 useBreakpoint.isMobile）=====
   桌面（≥768）走上面的原控件，这里的选择器一个都不会命中，形态零变化。
   触摸目标 44px 由全局 `.ds-btn` / `.ds-btn--icon` 的 `@media (pointer: coarse)` 承担
   （assets/css/components.css 的 P5-T3 段）：按钮 / chip 移除都是 ds-btn 系列，不另写一份。 */
.log-filter {
  display: flex;
  flex-direction: column;
  align-items: flex-start;
  gap: var(--spacer-4);
  min-width: 0;
}

/* 展开时占满一行：字段纵向排列，窄屏不必横向挤压 */
.log-filter.is-open {
  width: 100%;
}

.log-filter__toggle {
  gap: var(--spacer-6);
}

/* 已生效条件计数徽标（形态同 .ds-tab__count：圆角胶囊 + 等宽数字） */
.log-filter__count {
  min-width: 18px;
  height: 18px;
  padding: 0 var(--spacer-6);
  display: inline-grid;
  place-items: center;
  border-radius: var(--radius-full);
  background: var(--bg-brand);
  color: var(--text-onbrand);
  font-family: var(--font-family-metric);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  font-variant-numeric: tabular-nums;
}

/* 视觉隐藏但可被读屏感知：徽标数字需要上下文（「筛选 2」= 2 个条件已生效） */
.log-filter__sr-only {
  position: absolute;
  width: 1px;
  height: 1px;
  padding: 0;
  overflow: hidden;
  clip-path: inset(50%);
  white-space: nowrap;
  border: 0;
}

/* 页内展开面板：卡片形态与浮层一致，但不脱离文档流（祖先 overflow: hidden 会裁掉绝对定位层） */
.log-filter__panel {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
  width: 100%;
  box-sizing: border-box;
  padding: var(--spacer-12);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-12);
  background: var(--bg-base-secondary);
  box-shadow: var(--shadow-overlay);
}

.log-filter__field {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  min-width: 0;
}

.log-filter__field-label {
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  color: var(--text-secondary);
}

.log-filter__keyword input {
  height: 32px;
  width: 100%;
  box-sizing: border-box;
}

/* chips 一行：不换行 + 横向滚动（条件多时也不把查看器推高） */
.log-filter__chips {
  display: flex;
  flex-wrap: nowrap;
  gap: var(--spacer-4);
  overflow-x: auto;
  padding: var(--spacer-4) 0 0;
}

.log-filter__chip {
  display: inline-flex;
  align-items: center;
  gap: var(--spacer-2);
  flex-shrink: 0;
  padding: 0 0 0 var(--spacer-8);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-full);
  background: var(--bg-overlay-l1);
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  white-space: nowrap;
}

.log-filter__chip-label {
  max-width: 160px;
  overflow: hidden;
  text-overflow: ellipsis;
}

.log-filter__chip-remove {
  color: var(--icon-secondary);
}

.log-filter__chip-remove-icon {
  width: var(--icon-size-12);
  height: var(--icon-size-12);

  --icon-url: url('/icons/builtin/Close.svg');
}
</style>
