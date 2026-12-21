<script setup lang="ts">
/**
 * 策略只读内容查看器（#1008，契约 rest §2.14 / §4）。
 *
 * 按策略条目的已登记字段展示标签页（契约 rest §4：只展示已登记入口，未登记不显示对应入口）：
 * - 源码（entry_source）恒显示；配置 / 简介 / 日志仅当 config_path / readme_path / logs_dir
 *   为非空字符串时显示（缺失 / 空串 / 纯空白视为未登记，不渲染标签也不发请求）；
 * - 源码 / 配置 / 简介：GET /api/strategies/{id}/file?kind=...，各自缓存；
 *   配置只读展示（无编辑控件，编辑在 #1009 独立实现）；简介经 SafeMarkdown 安全渲染。
 * - 日志：GET .../logs 列表 + GET .../logs/content?name=...，仅手动刷新，不做轮询 / 实时 tail；
 *   已登记字段但 API 返回 404 file_not_registered（镜像过期兜底）时显示「未登记日志目录」空态。
 *
 * 打开默认第一个标签「源码」；切换策略 / 重新打开时重置全部状态与缓存；当前 activeTab
 * 不在可见集合（登记字段收缩等）时回落「源码」；sessionToken / logContentSeq 丢弃过期响应，
 * 防快速切换时旧策略内容串台。
 */
import { computed, nextTick, reactive, ref, useId, watch } from 'vue'
import Modal from '@/components/shared/Modal.vue'
import SafeMarkdown from '@/components/strategy/SafeMarkdown.vue'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import { strategyApiErrorText } from '@/composables/strategyErrors'
import { formatBytes } from '@/composables/format'
import type { StrategyFileKind, StrategyItem, StrategyLogItem } from '@/types/api'

type TabKey = StrategyFileKind | 'logs'

const props = defineProps<{
  strategy: StrategyItem | null
  open: boolean
}>()

const emit = defineEmits<{
  close: []
}>()

const allTabs: ReadonlyArray<{ key: TabKey; label: string }> = [
  { key: 'entry_source', label: '源码' },
  { key: 'config', label: '配置' },
  { key: 'readme', label: '简介' },
  { key: 'logs', label: '日志' },
]

/** 登记路径判定：仅非空字符串算已登记（缺失 / 空串 / 纯空白均视为未登记）。 */
function hasRegisteredPath(value: string | undefined): value is string {
  return typeof value === 'string' && value.trim().length > 0
}

function isTabVisible(tab: TabKey, strategy: StrategyItem | null): boolean {
  if (tab === 'entry_source') return true
  if (!strategy) return false
  if (tab === 'config') return hasRegisteredPath(strategy.config_path)
  if (tab === 'readme') return hasRegisteredPath(strategy.readme_path)
  return hasRegisteredPath(strategy.logs_dir)
}

/** 可见标签页：只展示已登记入口对应标签（源码恒显示）。 */
const visibleTabs = computed(() => allTabs.filter(tab => isTabVisible(tab.key, props.strategy)))

const uid = useId()
function tabId(key: TabKey): string { return `${uid}-tab-${key}` }
function panelId(key: TabKey): string { return `${uid}-panel-${key}` }

interface TextTabState {
  status: 'idle' | 'loading' | 'ready' | 'error'
  content: string
  truncated: boolean
  error: string
}

interface LogsListState {
  status: 'idle' | 'loading' | 'ready' | 'error'
  items: StrategyLogItem[]
  unregistered: boolean
  error: string
}

interface LogContentState {
  status: 'idle' | 'loading' | 'ready' | 'error'
  name: string
  content: string
  truncated: boolean
  error: string
}

function emptyTextTab(): TextTabState {
  return { status: 'idle', content: '', truncated: false, error: '' }
}

const activeTab = ref<TabKey>('entry_source')
const fileStates = reactive<Record<StrategyFileKind, TextTabState>>({
  entry_source: emptyTextTab(),
  config: emptyTextTab(),
  readme: emptyTextTab(),
})
const logsState = reactive<LogsListState>({
  status: 'idle', items: [], unregistered: false, error: '',
})
const logContent = reactive<LogContentState>({
  status: 'idle', name: '', content: '', truncated: false, error: '',
})
const selectedLogName = ref('')
const tabListEl = ref<HTMLElement | null>(null)

// 会话序号：每次重置（切换策略/重新打开/关闭）自增，晚到的旧响应一律丢弃。
let sessionToken = 0
// 日志内容请求序号：连续点击不同日志文件时只保留最后一次选择。
let logContentSeq = 0

const modalTitle = computed(() => (
  props.strategy ? `查看内容 · ${props.strategy.name}` : '查看内容'
))

function resetTextTab(state: TextTabState): void {
  state.status = 'idle'
  state.content = ''
  state.truncated = false
  state.error = ''
}

function clearLogSelection(): void {
  logContentSeq += 1
  selectedLogName.value = ''
  logContent.status = 'idle'
  logContent.name = ''
  logContent.content = ''
  logContent.truncated = false
  logContent.error = ''
}

function resetAll(): void {
  sessionToken += 1
  logContentSeq += 1
  activeTab.value = 'entry_source'
  resetTextTab(fileStates.entry_source)
  resetTextTab(fileStates.config)
  resetTextTab(fileStates.readme)
  logsState.status = 'idle'
  logsState.items = []
  logsState.unregistered = false
  logsState.error = ''
  selectedLogName.value = ''
  logContent.status = 'idle'
  logContent.name = ''
  logContent.content = ''
  logContent.truncated = false
  logContent.error = ''
}

async function loadFileTab(kind: StrategyFileKind): Promise<void> {
  const state = fileStates[kind]
  if (state.status === 'loading' || state.status === 'ready') return
  const strategy = props.strategy
  if (!props.open || !strategy) return
  if (!isTabVisible(kind, strategy)) return
  const token = sessionToken
  state.status = 'loading'
  state.content = ''
  state.truncated = false
  state.error = ''
  try {
    const resp = await strategiesApi.file(strategy.name, kind)
    if (token !== sessionToken) return
    state.content = typeof resp?.content === 'string' ? resp.content : ''
    state.truncated = resp?.truncated === true
    state.status = 'ready'
  } catch (e: unknown) {
    if (token !== sessionToken) return
    state.error = strategyApiErrorText(e)
    state.status = 'error'
  }
}

async function loadLogsList(force = false): Promise<void> {
  if (logsState.status === 'loading') return
  if (logsState.status === 'ready' && !force) return
  const strategy = props.strategy
  if (!props.open || !strategy) return
  if (!isTabVisible('logs', strategy)) return
  const token = sessionToken
  logsState.status = 'loading'
  logsState.error = ''
  try {
    const resp = await strategiesApi.logs(strategy.name)
    if (token !== sessionToken) return
    logsState.items = Array.isArray(resp?.items) ? resp.items : []
    logsState.unregistered = false
    logsState.status = 'ready'
  } catch (e: unknown) {
    if (token !== sessionToken) return
    if (e instanceof ApiError && e.body?.code === 'file_not_registered') {
      logsState.items = []
      logsState.unregistered = true
      logsState.error = ''
      logsState.status = 'ready'
      clearLogSelection()
      return
    }
    logsState.error = strategyApiErrorText(e)
    logsState.status = 'error'
  }
}

async function fetchLogContent(name: string): Promise<void> {
  const strategy = props.strategy
  if (!props.open || !strategy) return
  if (!isTabVisible('logs', strategy)) return
  const token = sessionToken
  const seq = ++logContentSeq
  selectedLogName.value = name
  logContent.status = 'loading'
  logContent.name = name
  logContent.content = ''
  logContent.truncated = false
  logContent.error = ''
  try {
    const resp = await strategiesApi.logContent(strategy.name, name)
    if (token !== sessionToken || seq !== logContentSeq) return
    logContent.content = typeof resp?.content === 'string' ? resp.content : ''
    logContent.truncated = resp?.truncated === true
    logContent.status = 'ready'
  } catch (e: unknown) {
    if (token !== sessionToken || seq !== logContentSeq) return
    logContent.error = strategyApiErrorText(e)
    logContent.status = 'error'
  }
}

function selectTab(tab: TabKey): void {
  if (!visibleTabs.value.some(t => t.key === tab)) return
  activeTab.value = tab
  if (!props.open || !props.strategy) return
  if (tab === 'logs') {
    void loadLogsList()
  } else {
    void loadFileTab(tab)
  }
}

function selectLog(name: string): void {
  void fetchLogContent(name)
}

function reloadSelectedLog(): void {
  if (selectedLogName.value) void fetchLogContent(selectedLogName.value)
}

// 手动刷新：重新拉日志列表；若当前选中日志则一并重新拉其内容（无轮询 / 无实时 tail）。
async function refreshLogs(): Promise<void> {
  const token = sessionToken
  await loadLogsList(true)
  if (token !== sessionToken) return
  if (selectedLogName.value && logsState.status === 'ready' && !logsState.unregistered) {
    await fetchLogContent(selectedLogName.value)
  }
}

// 标签页键盘导航（WAI-ARIA tabs：方向键 / Home / End + roving tabindex）。
function onTabListKeydown(e: KeyboardEvent): void {
  const tabs = visibleTabs.value
  if (tabs.length === 0) return
  const currentIndex = tabs.findIndex(t => t.key === activeTab.value)
  if (currentIndex < 0) return
  let nextIndex = currentIndex
  if (e.key === 'ArrowRight') nextIndex = (currentIndex + 1) % tabs.length
  else if (e.key === 'ArrowLeft') nextIndex = (currentIndex - 1 + tabs.length) % tabs.length
  else if (e.key === 'Home') nextIndex = 0
  else if (e.key === 'End') nextIndex = tabs.length - 1
  else return
  e.preventDefault()
  const next = tabs[nextIndex]
  selectTab(next.key)
  void nextTick(() => {
    const el = tabListEl.value?.querySelector<HTMLElement>(`[data-test="strategy-tab-${next.key}"]`)
    el?.focus()
  })
}

watch(
  () => [props.open, props.strategy?.name] as const,
  ([open]) => {
    resetAll()
    if (open && props.strategy) {
      void loadFileTab('entry_source')
    }
  },
  { immediate: true },
)

// 登记字段变化使当前 activeTab 不在可见集合时，回落恒显示的「源码」并按需补载（缓存已就绪则 no-op）。
watch(
  () => visibleTabs.value.map(t => t.key).join(','),
  () => {
    if (visibleTabs.value.some(t => t.key === activeTab.value)) return
    activeTab.value = 'entry_source'
    if (props.open && props.strategy) {
      void loadFileTab('entry_source')
    }
  },
)
</script>

<template>
  <Modal :open="open" :title="modalTitle" @close="emit('close')">
    <div class="strategy-content-viewer" data-test="strategy-content-viewer">
      <div
        ref="tabListEl"
        class="strategy-content-viewer__tabs"
        role="tablist"
        aria-label="策略内容标签页"
        tabindex="-1"
        @keydown="onTabListKeydown"
      >
        <button
          v-for="tab in visibleTabs"
          :id="tabId(tab.key)"
          :key="tab.key"
          type="button"
          role="tab"
          class="strategy-content-viewer__tab"
          :class="{ 'is-active': activeTab === tab.key }"
          :aria-selected="activeTab === tab.key ? 'true' : 'false'"
          :aria-controls="panelId(tab.key)"
          :tabindex="activeTab === tab.key ? 0 : -1"
          :data-test="`strategy-tab-${tab.key}`"
          @click="selectTab(tab.key)"
        >
          {{ tab.label }}
        </button>
      </div>

      <div
        :id="panelId(activeTab)"
        class="strategy-content-viewer__panel"
        role="tabpanel"
        :aria-labelledby="tabId(activeTab)"
        :data-test="`strategy-panel-${activeTab}`"
        tabindex="0"
      >
        <!-- ===== 源码 ===== -->
        <template v-if="activeTab === 'entry_source'">
          <div
            v-if="fileStates.entry_source.status === 'loading'"
            class="strategy-content-viewer__state"
            role="status"
            data-test="strategy-source-loading"
          >
            正在加载源码…
          </div>
          <div
            v-else-if="fileStates.entry_source.status === 'error'"
            class="ds-alert ds-alert--danger strategy-content-viewer__alert"
            role="alert"
            data-test="strategy-source-error"
          >
            <span>{{ fileStates.entry_source.error }}</span>
            <button
              type="button"
              class="ds-btn ds-btn--secondary ds-btn--sm"
              data-test="strategy-source-retry"
              @click="loadFileTab('entry_source')"
            >
              重试
            </button>
          </div>
          <template v-else-if="fileStates.entry_source.status === 'ready'">
            <p
              v-if="fileStates.entry_source.truncated"
              class="strategy-content-viewer__note"
              role="status"
              data-test="strategy-truncated-note"
            >
              内容过大，仅显示前 1 MiB
            </p>
            <pre
              class="strategy-content-viewer__pre"
              data-test="strategy-source-content"
            >{{ fileStates.entry_source.content }}</pre>
          </template>
        </template>

        <!-- ===== 配置（只读） ===== -->
        <template v-else-if="activeTab === 'config'">
          <div
            v-if="fileStates.config.status === 'loading'"
            class="strategy-content-viewer__state"
            role="status"
            data-test="strategy-config-loading"
          >
            正在加载配置…
          </div>
          <div
            v-else-if="fileStates.config.status === 'error'"
            class="ds-alert ds-alert--danger strategy-content-viewer__alert"
            role="alert"
            data-test="strategy-config-error"
          >
            <span>{{ fileStates.config.error }}</span>
            <button
              type="button"
              class="ds-btn ds-btn--secondary ds-btn--sm"
              data-test="strategy-config-retry"
              @click="loadFileTab('config')"
            >
              重试
            </button>
          </div>
          <template v-else-if="fileStates.config.status === 'ready'">
            <p class="strategy-content-viewer__hint" data-test="strategy-config-readonly">
              只读查看（配置修改不在本视图提供）
            </p>
            <p
              v-if="fileStates.config.truncated"
              class="strategy-content-viewer__note"
              role="status"
              data-test="strategy-truncated-note"
            >
              内容过大，仅显示前 1 MiB
            </p>
            <pre
              class="strategy-content-viewer__pre"
              data-test="strategy-config-content"
            >{{ fileStates.config.content }}</pre>
          </template>
        </template>

        <!-- ===== 简介（安全 Markdown 渲染） ===== -->
        <template v-else-if="activeTab === 'readme'">
          <div
            v-if="fileStates.readme.status === 'loading'"
            class="strategy-content-viewer__state"
            role="status"
            data-test="strategy-readme-loading"
          >
            正在加载简介…
          </div>
          <div
            v-else-if="fileStates.readme.status === 'error'"
            class="ds-alert ds-alert--danger strategy-content-viewer__alert"
            role="alert"
            data-test="strategy-readme-error"
          >
            <span>{{ fileStates.readme.error }}</span>
            <button
              type="button"
              class="ds-btn ds-btn--secondary ds-btn--sm"
              data-test="strategy-readme-retry"
              @click="loadFileTab('readme')"
            >
              重试
            </button>
          </div>
          <template v-else-if="fileStates.readme.status === 'ready'">
            <p
              v-if="fileStates.readme.truncated"
              class="strategy-content-viewer__note"
              role="status"
              data-test="strategy-truncated-note"
            >
              内容过大，仅显示前 1 MiB
            </p>
            <SafeMarkdown
              class="strategy-content-viewer__markdown"
              :source="fileStates.readme.content"
              data-test="strategy-readme-content"
            />
          </template>
        </template>

        <!-- ===== 日志（列表 + 内容 + 手动刷新） ===== -->
        <template v-else>
          <div class="strategy-content-viewer__logs" data-test="strategy-logs-panel">
            <div class="strategy-content-viewer__logs-toolbar">
              <span class="strategy-content-viewer__logs-title">日志文件</span>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm"
                data-test="strategy-logs-refresh-btn"
                :disabled="logsState.status === 'loading'"
                @click="refreshLogs"
              >
                刷新
              </button>
            </div>

            <div
              v-if="logsState.status === 'loading' && logsState.items.length === 0"
              class="strategy-content-viewer__state"
              role="status"
              data-test="strategy-logs-loading"
            >
              正在加载日志列表…
            </div>
            <div
              v-else-if="logsState.status === 'error'"
              class="ds-alert ds-alert--danger strategy-content-viewer__alert"
              role="alert"
              data-test="strategy-logs-error"
            >
              <span>{{ logsState.error }}</span>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm"
                data-test="strategy-logs-retry"
                @click="loadLogsList()"
              >
                重试
              </button>
            </div>
            <div
              v-else-if="logsState.unregistered"
              class="strategy-content-viewer__state"
              data-test="strategy-logs-unregistered"
            >
              未登记日志目录
            </div>
            <div
              v-else-if="logsState.status === 'ready' && logsState.items.length === 0"
              class="strategy-content-viewer__state"
              data-test="strategy-logs-empty"
            >
              暂无日志文件
            </div>
            <!-- 手动刷新期间保留已有列表（status=loading 且 items 非空不闪空） -->
            <template v-else-if="logsState.status === 'ready' || logsState.items.length > 0">
              <ul class="strategy-content-viewer__log-list" data-test="strategy-log-list">
                <li v-for="item in logsState.items" :key="item.name">
                  <button
                    type="button"
                    class="strategy-content-viewer__log-item"
                    :class="{ 'is-selected': selectedLogName === item.name }"
                    :aria-pressed="selectedLogName === item.name ? 'true' : 'false'"
                    :data-log-name="item.name"
                    data-test="strategy-log-item"
                    @click="selectLog(item.name)"
                  >
                    <span class="strategy-content-viewer__log-name" data-test="strategy-log-name">
                      {{ item.name }}
                    </span>
                    <span class="strategy-content-viewer__log-meta" data-test="strategy-log-meta">
                      {{ formatBytes(item.size) }} · {{ item.mtime }}
                    </span>
                  </button>
                </li>
              </ul>

              <div class="strategy-content-viewer__log-detail">
                <div
                  v-if="!selectedLogName"
                  class="strategy-content-viewer__state"
                  data-test="strategy-log-placeholder"
                >
                  选择日志文件查看内容
                </div>
                <template v-else>
                  <div
                    v-if="logContent.status === 'loading'"
                    class="strategy-content-viewer__state"
                    role="status"
                    data-test="strategy-log-loading"
                  >
                    正在加载日志内容…
                  </div>
                  <div
                    v-else-if="logContent.status === 'error'"
                    class="ds-alert ds-alert--danger strategy-content-viewer__alert"
                    role="alert"
                    data-test="strategy-log-error"
                  >
                    <span>{{ logContent.error }}</span>
                    <button
                      type="button"
                      class="ds-btn ds-btn--secondary ds-btn--sm"
                      data-test="strategy-log-retry"
                      @click="reloadSelectedLog"
                    >
                      重试
                    </button>
                  </div>
                  <template v-else-if="logContent.status === 'ready'">
                    <p
                      v-if="logContent.truncated"
                      class="strategy-content-viewer__note"
                      role="status"
                      data-test="strategy-log-truncated-note"
                    >
                      内容过大，仅显示前 1 MiB
                    </p>
                    <pre
                      class="strategy-content-viewer__pre"
                      data-test="strategy-log-content"
                    >{{ logContent.content }}</pre>
                  </template>
                </template>
              </div>
            </template>
          </div>
        </template>
      </div>
    </div>
  </Modal>
</template>

<style scoped>
.strategy-content-viewer {
  display: flex;
  flex-direction: column;
  min-width: 0;
}

.strategy-content-viewer__tabs {
  display: flex;
  flex-wrap: wrap;
  gap: var(--spacer-4);
  margin-bottom: var(--spacer-10);
  border-bottom: 1px solid var(--border-neutral-l1);
}

.strategy-content-viewer__tab {
  padding: var(--spacer-8) var(--spacer-10);
  border: none;
  border-bottom: 2px solid transparent;
  border-radius: var(--radius-sm) var(--radius-sm) 0 0;
  background: transparent;
  color: var(--text-secondary);
  font-family: var(--font-family-default);
  font-size: var(--body-md-font-size);
  font-weight: var(--font-weight-medium);
  line-height: var(--body-md-line-height);
  cursor: pointer;
}

.strategy-content-viewer__tab:hover {
  color: var(--text-default);
}

.strategy-content-viewer__tab:focus-visible {
  outline: var(--border-width-focus) solid var(--border-focus);
  outline-offset: 2px;
}

.strategy-content-viewer__tab.is-active {
  border-bottom-color: var(--brand-500);
  color: var(--text-brand);
}

.strategy-content-viewer__panel {
  min-width: 0;
}

.strategy-content-viewer__panel:focus-visible {
  outline: var(--border-width-focus) solid var(--border-focus);
  outline-offset: 2px;
}

.strategy-content-viewer__state {
  padding: var(--spacer-16);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  text-align: center;
}

.strategy-content-viewer__alert {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  margin-bottom: var(--spacer-8);
}

.strategy-content-viewer__hint {
  margin: 0 0 var(--spacer-8);
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-content-viewer__note {
  margin: 0 0 var(--spacer-8);
  padding: var(--spacer-6) var(--spacer-10);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-sm);
  background: var(--bg-base-secondary);
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-content-viewer__pre {
  max-height: 50vh;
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

.strategy-content-viewer__markdown {
  padding: var(--spacer-2) var(--spacer-2) 0;
}

.strategy-content-viewer__logs {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
}

.strategy-content-viewer__logs-toolbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
}

.strategy-content-viewer__logs-title {
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  font-weight: var(--font-weight-medium);
  line-height: var(--body-sm-line-height);
}

.strategy-content-viewer__log-list {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  max-height: 30vh;
  margin: 0;
  padding: 0;
  overflow: auto;
  list-style: none;
}

.strategy-content-viewer__log-item {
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

.strategy-content-viewer__log-item:hover {
  border-color: var(--border-neutral-l2);
}

.strategy-content-viewer__log-item:focus-visible {
  outline: var(--border-width-focus) solid var(--border-focus);
  outline-offset: 2px;
}

.strategy-content-viewer__log-item.is-selected {
  border-color: var(--border-brand);
  background: var(--bg-card);
}

.strategy-content-viewer__log-name {
  font-family: var(--code-terminal-font-family);
  font-weight: var(--font-weight-medium);
  overflow-wrap: anywhere;
}

.strategy-content-viewer__log-meta {
  flex-shrink: 0;
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  white-space: nowrap;
}

.strategy-content-viewer__log-detail {
  min-width: 0;
}
</style>
