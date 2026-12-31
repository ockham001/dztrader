<script setup lang="ts">
/**
 * 策略文件工作区只读预览（#1313，契约 rest §2.14「策略文件工作区」/ §4）。
 *
 * 一个标签一个预览实例（工作区以 `tab.key` 挂载）：按来源分三条只读路径——
 * - `path`：根相对路径 → `files/stat` +（文本时）`files/content`（日志用 `tail` 尾部）+
 *   `files/download`；二进制只显示元数据 + 下载（绝不请求 content），symlink 只给禁止提示；
 * - `kind`：旧快捷入口 `entry_source` / `config` / `readme` → `file/stat` +（非二进制时）
 *   `file` + `file/download`；`file` 仍返回 400 `not_text_file` 时回落二进制视图（native exe
 *   不再显示乱码）；
 * - `logs`：根外 `logs_dir`（无 path）→ `logs` 列表 + `logs/content` 尾部 + `logs/download`。
 *
 * 文本：Markdown（`.md` / 简介）用 SafeMarkdown 安全渲染；其它用懒加载只读 CodeMirror 6。
 * 日志：只读 `<pre>` 尾部（约 256 KiB，按行对齐）+ 手动刷新 + 下载（无轮询 / 无实时 tail）。
 * 只读：本组件不含任何编辑 / 写操作入口；请求竞态以递增序号丢弃过期响应。
 */
import { computed, defineAsyncComponent, onBeforeUnmount, onMounted, ref, watch } from 'vue'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import { formatBytes } from '@/composables/format'
import SafeMarkdown from '@/components/strategy/SafeMarkdown.vue'
import { CodeViewerError, CodeViewerLoading } from '@/components/strategy/strategyFileFallbacks'
import {
  detectStrategyFileLanguage,
  type StrategyFileLanguage,
} from '@/components/strategy/strategyFileLanguages'
import {
  formatStrategyFileMtime,
  STRATEGY_LOG_TAIL_BYTES,
  strategyFileBaseName,
  strategyFileErrorText,
  strategyFileReadOnlyReasonText,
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

const props = defineProps<{
  strategyId: string
  tab: StrategyFileTab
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

function isCurrent(token: number): boolean {
  return alive && token === seq
}

const selectedLogItem = computed<StrategyLogItem | null>(() => (
  logs.value.find(item => item.name === selectedLogName.value) ?? null
))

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
      readOnlyReason: '',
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
    readOnlyReason: strategyFileReadOnlyReasonText(current.read_only_reason),
  }
})

const canDownload = computed<boolean>(() => {
  if (view.value === 'symlink' || view.value === 'directory') return false
  if (isLogsSource.value) return selectedLogName.value !== ''
  return props.tab.source === 'path' || props.tab.source === 'kind'
})

const showLogRefresh = computed<boolean>(() => view.value === 'log' || isLogsSource.value)
const logRefreshDisabled = computed<boolean>(() => isLogsSource.value && logsStatus.value === 'loading')
const viewerAriaLabel = computed<string>(() => `只读预览：${displayMeta.value?.name ?? props.tab.label}`)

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
}

function applyContent(resp: StrategyWorkspaceContentResponse): void {
  content.value = typeof resp?.content === 'string' ? resp.content : ''
  truncated.value = resp?.truncated === true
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
    if (typeof resp?.etag === 'string' && meta.value) {
      meta.value = { ...meta.value, etag: resp.etag }
    }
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
  void load()
})

watch([() => props.strategyId, () => props.tab.key], () => {
  resetState()
  void load()
})

onBeforeUnmount(() => {
  alive = false
  seq += 1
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
          <SafeMarkdown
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
          <StrategyCodeViewer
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

.strategy-file-preview__log-item:hover {
  border-color: var(--border-neutral-l2);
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
</style>
