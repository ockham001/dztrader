<script setup lang="ts">
/**
 * 共享路径选择器（#1379，契约 rest §2.14「路径浏览」/ §4「路径选择器与路径字段浏览」；
 * ADR 0102；DESIGN Strategy management form「Path browsing」）。
 *
 * 只读浏览服务端文件系统（admin 端点，403 由服务端兜底）并回填表单路径字段：
 * - file 模式：点击文件条目 emit `select`；dir 模式：点击目录进入，footer「选择当前目录」选中当前目录；
 * - 起始目录取当前输入值所在目录（file 取目录部分、dir 取绝对路径），无效初始值回退默认起点
 *   （仅初始回退；后续导航失败不回退默认起点，只显示错误并保留原状态与可用操作）；
 * - 进目录 / 回上级（响应 parent）/ 面包屑回跳 / roots 切盘（Windows 盘符）；path 为 null 时
 *   显示「请选择磁盘」与盘符列表；
 * - 只 emit `select` / `close`，不调用任何提交 API（选中只回填，输入框仍可手改）；
 * - 触屏 44px 命中区：列表行 / 面包屑 / 盘符 chips 在 `@media (pointer: coarse)` 下 ≥44px，
 *   其余按钮走共享 `.ds-btn` 的 coarse 规则。
 */
import { computed, ref, watch } from 'vue'
import Modal from '@/components/shared/Modal.vue'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import type {
  StrategyPathBrowseEntry,
  StrategyPathBrowseResponse,
} from '@/types/api'

const props = withDefaults(defineProps<{
  open: boolean
  mode: 'file' | 'dir'
  initialPath?: string
  title?: string
}>(), {
  initialPath: '',
  title: '',
})

const emit = defineEmits<{
  select: [path: string]
  close: []
}>()

const pickerTitle = computed(() => (
  props.title || (props.mode === 'dir' ? '选择目录' : '选择文件')
))

const currentPath = ref<string | null>(null)
const parentPath = ref<string | null>(null)
const roots = ref<string[]>([])
const entries = ref<StrategyPathBrowseEntry[]>([])
const loading = ref(false)
const error = ref<string | null>(null)

/** 请求代次：过期响应（快速导航 / 关闭重开 / 回退）一律丢弃 */
let requestSeq = 0
/** 最近一次请求的 path（重试用；undefined = 默认起点无参调用） */
let failedRequest: string | undefined

interface Crumb {
  label: string
  path: string
}

/** 去掉末尾分隔符，但保留 POSIX `/` 与 Windows 盘符根 `C:\` */
function stripTrailingSeparators(value: string): string {
  let result = value
  while (result.length > 1 && (result.endsWith('/') || result.endsWith('\\'))) {
    if (/^[A-Za-z]:[\\/]$/.test(result)) break
    result = result.slice(0, -1)
  }
  return result
}

/**
 * 由当前输入值推导起始目录（打开时）：
 * - file 模式：取目录部分（去掉末尾分隔符后最后一个 `/` 或 `\` 之前）；无分隔符 / 空串 → 默认起点；
 * - dir 模式：去掉末尾分隔符后须为绝对路径样式（POSIX `/…`、Windows `C:\…`、UNC `\\…`），
 *   否则 → 默认起点。返回 undefined 表示调用无参 `pathBrowse()`（服务端默认起点）。
 */
function startPathFor(mode: 'file' | 'dir', raw: string | undefined): string | undefined {
  const value = (raw ?? '').trim()
  if (!value) return undefined
  const stripped = stripTrailingSeparators(value)
  if (mode === 'dir') {
    if (stripped.startsWith('/')) return stripped
    if (/^[A-Za-z]:[\\/]/.test(stripped)) return stripped
    if (stripped.startsWith('\\\\')) return stripped
    return undefined
  }
  const sepIndex = Math.max(stripped.lastIndexOf('/'), stripped.lastIndexOf('\\'))
  if (sepIndex < 0) return undefined
  if (sepIndex === 0) return stripped[0] === '\\' ? '\\' : '/'
  const dir = stripped.slice(0, sepIndex)
  if (/^[A-Za-z]:$/.test(dir)) return `${dir}\\`
  return dir
}

/** 初始起点失败才回退默认起点；admin_required / 401 无回退意义（重试仍是同一拒绝） */
function shouldFallbackOnInitialError(err: unknown): boolean {
  if (err instanceof ApiError) {
    if (err.body?.code === 'admin_required') return false
    if (err.status === 401) return false
  }
  return true
}

/** 可读中文错误；admin_required 明确提示需要管理员权限 */
function pathBrowseErrorText(err: unknown): string {
  if (err instanceof ApiError) {
    const code = err.body?.code
    if (code === 'admin_required') return '需要管理员权限'
    if (code === 'invalid_path') return '路径无效'
    if (code === 'file_not_found') return '目录不存在'
    if (code === 'file_forbidden') return '无权访问该目录'
    if (err.status === 403) return '无权访问该目录'
  }
  return '加载目录失败'
}

function applyResponse(resp: StrategyPathBrowseResponse): void {
  currentPath.value = typeof resp.path === 'string' ? resp.path : null
  parentPath.value = typeof resp.parent === 'string' ? resp.parent : null
  roots.value = Array.isArray(resp.roots)
    ? resp.roots.filter((root): root is string => typeof root === 'string')
    : []
  entries.value = Array.isArray(resp.entries) ? resp.entries : []
}

async function load(path: string | undefined, allowFallback = false): Promise<void> {
  const seq = ++requestSeq
  failedRequest = path
  loading.value = true
  error.value = null
  try {
    const resp = path === undefined
      ? await strategiesApi.pathBrowse()
      : await strategiesApi.pathBrowse(path)
    if (seq !== requestSeq) return
    applyResponse(resp)
  } catch (err: unknown) {
    if (seq !== requestSeq) return
    if (allowFallback && shouldFallbackOnInitialError(err)) {
      await load(undefined)
      return
    }
    error.value = pathBrowseErrorText(err)
  } finally {
    if (seq === requestSeq) loading.value = false
  }
}

function resetState(): void {
  currentPath.value = null
  parentPath.value = null
  roots.value = []
  entries.value = []
  error.value = null
  loading.value = false
}

async function init(): Promise<void> {
  resetState()
  const start = startPathFor(props.mode, props.initialPath)
  if (start !== undefined) {
    await load(start, true)
  } else {
    await load(undefined)
  }
}

watch(
  () => [props.open, props.initialPath, props.mode] as const,
  ([open]) => {
    if (open) {
      void init()
      return
    }
    // 关闭时让在途响应失效；下次打开由 init() 重置状态
    requestSeq++
    loading.value = false
  },
  { immediate: true },
)

const breadcrumbs = computed<Crumb[]>(() => {
  const path = currentPath.value
  if (path === null || path === '') return []
  if (path.startsWith('/')) {
    const parts = path.split('/').filter(Boolean)
    const crumbs: Crumb[] = [{ label: '/', path: '/' }]
    let prefix = ''
    for (const part of parts) {
      prefix += `/${part}`
      crumbs.push({ label: part, path: prefix })
    }
    return crumbs
  }
  const driveMatch = /^([A-Za-z]:)[\\/]/.exec(path)
  if (driveMatch) {
    const root = `${driveMatch[1] ?? ''}\\`
    const rest = path.slice(root.length)
    const parts = rest.split(/[\\/]+/).filter(Boolean)
    const crumbs: Crumb[] = [{ label: root, path: root }]
    let prefix = root
    for (const part of parts) {
      prefix = prefix.endsWith('\\') ? `${prefix}${part}` : `${prefix}\\${part}`
      crumbs.push({ label: part, path: prefix })
    }
    return crumbs
  }
  const uncMatch = /^\\\\([^\\/]+)[\\/]([^\\/]+)/.exec(path)
  if (uncMatch) {
    const root = `\\\\${uncMatch[1] ?? ''}\\${uncMatch[2] ?? ''}`
    const crumbs: Crumb[] = [{ label: root, path: root }]
    const parts = path.slice(root.length).split(/[\\/]+/).filter(Boolean)
    let prefix = root
    for (const part of parts) {
      prefix = `${prefix}\\${part}`
      crumbs.push({ label: part, path: prefix })
    }
    return crumbs
  }
  return [{ label: path, path }]
})

function openEntry(entry: StrategyPathBrowseEntry): void {
  if (entry.kind === 'dir') {
    void load(entry.path)
    return
  }
  if (props.mode === 'file') {
    emit('select', entry.path)
    emit('close')
  }
}

function isEntryDisabled(entry: StrategyPathBrowseEntry): boolean {
  return entry.kind === 'file' && props.mode === 'dir'
}

function goTo(path: string): void {
  void load(path)
}

function goUp(): void {
  const parent = parentPath.value
  if (parent === null) return
  void load(parent)
}

function retry(): void {
  void load(failedRequest)
}

function selectCurrent(): void {
  const path = currentPath.value
  if (path === null) return
  emit('select', path)
  emit('close')
}

function handleClose(): void {
  emit('close')
}
</script>

<template>
  <Modal :open="open" :title="pickerTitle" @close="handleClose">
    <div class="path-picker">
      <div class="path-picker__bar">
        <button
          type="button"
          class="ds-btn ds-btn--secondary ds-btn--sm path-picker__up"
          :disabled="parentPath === null"
          data-test="path-picker-up"
          aria-label="返回上级目录"
          @click="goUp"
        >
          上级
        </button>
        <nav v-if="breadcrumbs.length > 0" class="path-picker__breadcrumbs" aria-label="路径面包屑">
          <button
            v-for="(crumb, index) in breadcrumbs"
            :key="crumb.path"
            type="button"
            class="ds-btn ds-btn--ghost ds-btn--sm path-picker__crumb"
            :data-test="`path-picker-breadcrumb-${index}`"
            :aria-current="index === breadcrumbs.length - 1 ? 'page' : undefined"
            @click="goTo(crumb.path)"
          >
            {{ crumb.label }}
          </button>
        </nav>
      </div>
      <p class="path-picker__path" data-test="path-picker-path">{{ currentPath ?? '请选择磁盘' }}</p>
      <div v-if="error !== null" class="path-picker__error-row">
        <div
          class="ds-alert ds-alert--danger path-picker__error"
          role="alert"
          data-test="path-picker-error"
        >
          {{ error }}
        </div>
        <button
          type="button"
          class="ds-btn ds-btn--secondary ds-btn--sm path-picker__retry"
          data-test="path-picker-retry"
          @click="retry"
        >
          重试
        </button>
      </div>
      <div v-if="roots.length > 0" class="path-picker__roots" data-test="path-picker-roots">
        <span class="path-picker__roots-label">磁盘 / 根</span>
        <button
          v-for="root in roots"
          :key="root"
          type="button"
          class="ds-btn ds-btn--secondary ds-btn--sm path-picker__root"
          :class="{ 'path-picker__root--current': root === currentPath }"
          :data-test="`path-picker-root-${root}`"
          :aria-current="root === currentPath ? 'page' : undefined"
          @click="goTo(root)"
        >
          {{ root }}
        </button>
      </div>
      <p v-if="loading" class="path-picker__status" role="status" data-test="path-picker-loading">
        正在加载目录…
      </p>
      <ul v-else class="path-picker__entries" data-test="path-picker-entries">
        <li v-for="entry in entries" :key="entry.path">
          <button
            type="button"
            class="ds-btn ds-btn--ghost ds-btn--sm path-picker__entry"
            :class="{ 'path-picker__entry--dir': entry.kind === 'dir' }"
            :data-test="`path-picker-entry-${entry.name}`"
            :disabled="isEntryDisabled(entry)"
            @click="openEntry(entry)"
          >
            <span class="path-picker__entry-type">{{ entry.kind === 'dir' ? '目录' : '文件' }}</span>
            <span class="path-picker__entry-name">{{ entry.name }}</span>
          </button>
        </li>
        <li v-if="entries.length === 0" class="path-picker__empty" data-test="path-picker-empty">
          {{ currentPath === null ? '请选择磁盘' : '此目录为空' }}
        </li>
      </ul>
    </div>
    <template #footer>
      <button
        type="button"
        class="ds-btn ds-btn--secondary"
        data-test="path-picker-cancel"
        @click="handleClose"
      >
        取消
      </button>
      <button
        v-if="mode === 'dir'"
        type="button"
        class="ds-btn ds-btn--primary"
        :disabled="currentPath === null"
        data-test="path-picker-select-current"
        @click="selectCurrent"
      >
        选择当前目录
      </button>
    </template>
  </Modal>
</template>

<style scoped>
.path-picker {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
  min-width: 0;
}

.path-picker__bar {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: var(--spacer-8);
  min-width: 0;
}

.path-picker__breadcrumbs {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: var(--spacer-4);
  min-width: 0;
}

.path-picker__crumb {
  flex: 0 0 auto;
  padding: 0 var(--spacer-6);
}

.path-picker__crumb[aria-current='page'] {
  font-weight: var(--font-weight-medium);
}

.path-picker__path {
  margin: 0;
  color: var(--text-secondary);
  font-family: var(--font-family-mono);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  overflow-wrap: anywhere;
}

.path-picker__error-row {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: var(--spacer-8);
}

.path-picker__error {
  margin: 0;
  flex: 1 1 200px;
  min-width: 0;
}

.path-picker__retry {
  flex: 0 0 auto;
}

.path-picker__roots {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: var(--spacer-8);
}

.path-picker__roots-label {
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.path-picker__root {
  flex: 0 0 auto;
}

.path-picker__root--current {
  font-weight: var(--font-weight-medium);
}

.path-picker__status {
  margin: 0;
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.path-picker__entries {
  list-style: none;
  margin: 0;
  padding: var(--spacer-4);
  border: var(--border-width-default) solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  max-height: 360px;
  overflow-y: auto;
}

.path-picker__entries > li {
  min-width: 0;
}

.path-picker__entry {
  width: 100%;
  justify-content: flex-start;
  gap: var(--spacer-8);
  text-align: left;
  min-width: 0;
}

.path-picker__entry-type {
  flex: 0 0 auto;
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.path-picker__entry-name {
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.path-picker__empty {
  padding: var(--spacer-8);
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

@media (pointer: coarse) {
  .path-picker__entry,
  .path-picker__crumb,
  .path-picker__root {
    min-height: 44px;
  }
}
</style>
