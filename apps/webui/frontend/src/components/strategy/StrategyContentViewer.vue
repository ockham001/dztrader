<script setup lang="ts">
/**
 * 策略内容查看器（#1008 只读查看 + #1009 配置在线编辑，契约 rest §2.14 / §4）。
 *
 * 按策略条目的已登记字段展示标签页（契约 rest §4：只展示已登记入口，未登记不显示对应入口）：
 * - 源码（entry_source）恒显示；配置 / 简介 / 日志仅当 config_path / readme_path / logs_dir
 *   为非空字符串时显示（缺失 / 空串 / 纯空白视为未登记，不渲染标签也不发请求）；
 * - 源码 / 配置 / 简介：GET /api/strategies/{id}/file?kind=...，各自缓存；
 *   配置：仅按后端可编辑条件（enabled=false && state=Stopped 或 state=Crashed &&
 *   !restart_pending）开放 CodeMirror 编辑器与保存（PUT .../config，内容 + etag），
 *   其余状态只读展示并说明禁用原因；409 / 语法错误按 code 分类展示；简介经 SafeMarkdown 安全渲染。
 * - 日志：GET .../logs 列表 + GET .../logs/content?name=...，仅手动刷新，不做轮询 / 实时 tail；
 *   已登记字段但 API 返回 404 file_not_registered（镜像过期兜底）时显示「未登记日志目录」空态。
 *
 * 打开默认第一个标签「源码」；切换策略 / 重新打开时重置全部状态与缓存；当前 activeTab
 * 不在可见集合（登记字段收缩等）时回落「源码」；sessionToken / logContentSeq 丢弃过期响应，
 * 防快速切换时旧策略内容串台。
 */
import { computed, defineAsyncComponent, nextTick, reactive, ref, useId, watch } from 'vue'
import Modal from '@/components/shared/Modal.vue'
import SafeMarkdown from '@/components/strategy/SafeMarkdown.vue'
import { ConfigEditorError, ConfigEditorLoading } from '@/components/strategy/StrategyConfigEditorFallbacks'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import { strategyApiErrorText, strategyConfigSaveErrorText } from '@/composables/strategyErrors'
import { formatBytes } from '@/composables/format'
import type { StrategyFileKind, StrategyItem, StrategyLogItem } from '@/types/api'

// 配置编辑器懒加载（#1009）：CodeMirror 6 只在本组件被拉取时才进入 chunk，不进路由主 bundle。
const StrategyConfigEditor = defineAsyncComponent({
  loader: () => import('@/components/strategy/StrategyConfigEditor.vue'),
  loadingComponent: ConfigEditorLoading,
  errorComponent: ConfigEditorError,
  delay: 0,
})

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
  etag: string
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
  return { status: 'idle', content: '', truncated: false, etag: '', error: '' }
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

// ===== 配置在线编辑（#1009，契约 rest §2.14「配置保存」/ §4）=====
const configDraft = ref('')
const configEtag = ref('')
const configBaseline = ref('')
const configSaveError = ref('')
const configSaveErrorCode = ref('')
const configSaveSuccess = ref('')
const configSaving = ref(false)
const configReloading = ref(false)
// 进入配置 tab 时可编辑 → 挂载编辑器；此后策略变不可编辑只转只读（保留草稿 / etag）。
const configEditorMounted = ref(false)

/** 配置可编辑条件（契约 rest §4 / §2.14）：仅 Stopped 且 enabled=false，或 Crashed 且未挂起重启 */
function isConfigEditable(strategy: StrategyItem | null): boolean {
  if (!strategy) return false
  return (strategy.enabled === false && strategy.state === 'Stopped')
    || (strategy.state === 'Crashed' && strategy.restart_pending === false)
}

/** 不可编辑时的可见原因（契约 rest §4 / §2.14 错误表口径） */
function strategyConfigDisabledReason(strategy: StrategyItem | null): string {
  if (!strategy) return '当前状态不可编辑配置'
  if (strategy.restart_pending === true) return '策略崩溃后挂起重启中，暂不可编辑配置'
  if (strategy.state === 'Running') return '策略运行中，停止后才能编辑配置'
  if (strategy.state === 'Starting') return '策略启动中，暂不可编辑配置'
  if (strategy.state === 'Stopping') return '策略停止中，暂不可编辑配置'
  if (strategy.enabled === true && strategy.state === 'Stopped') {
    return '策略期望运行但当前已停止，暂不可编辑配置'
  }
  return '当前状态不可编辑配置'
}

const configEditable = computed(() => isConfigEditable(props.strategy))
const configDisabledReason = computed(() => strategyConfigDisabledReason(props.strategy))
const configFormat = computed(() => (
  typeof props.strategy?.config_path === 'string' ? props.strategy.config_path : ''
))

function apiErrorCode(error: unknown): string {
  return error instanceof ApiError && typeof error.body?.code === 'string' ? error.body.code : ''
}

function resetConfigEditing(): void {
  configDraft.value = ''
  configEtag.value = ''
  configBaseline.value = ''
  configSaveError.value = ''
  configSaveErrorCode.value = ''
  configSaveSuccess.value = ''
  configSaving.value = false
  configReloading.value = false
  configEditorMounted.value = false
}

function resetTextTab(state: TextTabState): void {
  state.status = 'idle'
  state.content = ''
  state.truncated = false
  state.etag = ''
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
  resetConfigEditing()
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
  state.etag = ''
  state.error = ''
  if (kind === 'config') {
    configDraft.value = ''
    configBaseline.value = ''
    configEtag.value = ''
    configSaveError.value = ''
    configSaveErrorCode.value = ''
    configSaveSuccess.value = ''
    configReloading.value = false
  }
  try {
    const resp = await strategiesApi.file(strategy.name, kind)
    if (token !== sessionToken) return
    state.content = typeof resp?.content === 'string' ? resp.content : ''
    state.truncated = resp?.truncated === true
    state.etag = typeof resp?.etag === 'string' ? resp.etag : ''
    state.status = 'ready'
    if (kind === 'config') {
      configDraft.value = state.content
      configBaseline.value = state.content
      configEtag.value = state.etag
      configSaveError.value = ''
      configSaveErrorCode.value = ''
      configSaveSuccess.value = ''
    }
  } catch (e: unknown) {
    if (token !== sessionToken) return
    state.error = strategyApiErrorText(e)
    state.status = 'error'
  }
}

/** 保存配置：PUT /api/strategies/{id}/config（内容 + 当前 etag）；200 后更新 etag / baseline。 */
async function saveConfig(): Promise<void> {
  const strategy = props.strategy
  if (!props.open || !strategy || !configEditable.value || configSaving.value) return
  if (fileStates.config.status !== 'ready') return
  const token = sessionToken
  configSaving.value = true
  configSaveError.value = ''
  configSaveErrorCode.value = ''
  configSaveSuccess.value = ''
  try {
    const resp = await strategiesApi.saveConfig(strategy.name, {
      content: configDraft.value,
      etag: configEtag.value,
    })
    if (token !== sessionToken) return
    const nextEtag = typeof resp?.etag === 'string' ? resp.etag : ''
    configEtag.value = nextEtag
    fileStates.config.etag = nextEtag
    configBaseline.value = configDraft.value
    fileStates.config.content = configDraft.value
    configSaveSuccess.value = '配置已保存'
  } catch (e: unknown) {
    if (token !== sessionToken) return
    configSaveSuccess.value = ''
    configSaveError.value = strategyConfigSaveErrorText(e)
    configSaveErrorCode.value = apiErrorCode(e)
  } finally {
    if (token === sessionToken) configSaving.value = false
  }
}

/** etag 冲突后重新加载：重新 GET config，覆盖编辑器内容与 etag，清错误 / 成功态。 */
async function reloadConfig(): Promise<void> {
  const strategy = props.strategy
  if (!props.open || !strategy || !isTabVisible('config', strategy)) return
  if (configReloading.value) return
  const token = sessionToken
  configReloading.value = true
  configSaveSuccess.value = ''
  try {
    const resp = await strategiesApi.file(strategy.name, 'config')
    if (token !== sessionToken) return
    const content = typeof resp?.content === 'string' ? resp.content : ''
    const etag = typeof resp?.etag === 'string' ? resp.etag : ''
    fileStates.config.content = content
    fileStates.config.truncated = resp?.truncated === true
    fileStates.config.etag = etag
    fileStates.config.error = ''
    fileStates.config.status = 'ready'
    configDraft.value = content
    configBaseline.value = content
    configEtag.value = etag
    configSaveError.value = ''
    configSaveErrorCode.value = ''
    configSaveSuccess.value = ''
  } catch (e: unknown) {
    if (token !== sessionToken) return
    configSaveSuccess.value = ''
    configSaveError.value = strategyConfigSaveErrorText(e)
    configSaveErrorCode.value = apiErrorCode(e)
  } finally {
    if (token === sessionToken) configReloading.value = false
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

// 配置已加载且可编辑 → 挂载编辑器；此后策略实时变为不可编辑只转只读（保留草稿 / etag）。
watch(
  [() => fileStates.config.status, configEditable],
  ([status, editable]) => {
    if (status === 'ready' && editable) configEditorMounted.value = true
  },
  { immediate: true },
)

watch(
  [() => props.open, () => props.strategy?.name],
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

        <!-- ===== 配置（可编辑条件满足时可在线编辑；否则只读 + 禁用原因） ===== -->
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
            <!-- 已挂载编辑器（初始可编辑或由可编辑转为不可编辑）：保留草稿，只切换只读 -->
            <template v-if="configEditorMounted || configEditable">
              <div class="strategy-content-viewer__config-toolbar">
                <button
                  v-if="configEditable"
                  type="button"
                  class="ds-btn ds-btn--primary ds-btn--sm"
                  data-test="strategy-config-save-btn"
                  :disabled="configSaving"
                  @click="saveConfig"
                >
                  {{ configSaving ? '保存中…' : '保存' }}
                </button>
                <p
                  v-if="!configEditable"
                  class="strategy-content-viewer__hint"
                  data-test="strategy-config-readonly"
                >
                  只读查看（当前状态不可编辑配置）
                </p>
              </div>
              <p
                v-if="!configEditable"
                class="strategy-content-viewer__config-reason"
                data-test="strategy-config-disabled-reason"
              >
                {{ configDisabledReason }}
              </p>
              <div
                v-if="configSaveError"
                class="ds-alert ds-alert--danger strategy-content-viewer__alert"
                role="alert"
                data-test="strategy-config-save-error"
              >
                <span>{{ configSaveError }}</span>
                <button
                  v-if="configSaveErrorCode === 'etag_mismatch'"
                  type="button"
                  class="ds-btn ds-btn--secondary ds-btn--sm"
                  data-test="strategy-config-reload-btn"
                  :disabled="configReloading"
                  @click="reloadConfig"
                >
                  {{ configReloading ? '重新加载中…' : '重新加载' }}
                </button>
              </div>
              <div
                v-if="configSaveSuccess"
                class="ds-alert ds-alert--success"
                role="status"
                data-test="strategy-config-save-success"
              >
                {{ configSaveSuccess }}
              </div>
              <StrategyConfigEditor
                v-model="configDraft"
                :disabled="!configEditable"
                :format="configFormat"
                aria-label="策略配置编辑器"
              />
            </template>
            <!-- 初始即不可编辑：不挂载编辑器，只读展示原内容 + 禁用原因 -->
            <template v-else>
              <p class="strategy-content-viewer__hint" data-test="strategy-config-readonly">
                只读查看（配置修改不可用）
              </p>
              <p
                class="strategy-content-viewer__config-reason"
                data-test="strategy-config-disabled-reason"
              >
                {{ configDisabledReason }}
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

.strategy-content-viewer__config-toolbar {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  margin-bottom: var(--spacer-8);
}

.strategy-content-viewer__config-reason {
  margin: 0 0 var(--spacer-8);
  color: var(--text-secondary);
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
