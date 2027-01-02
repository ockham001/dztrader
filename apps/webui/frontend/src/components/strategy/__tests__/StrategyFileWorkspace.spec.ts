// 策略文件工作区只读版本（#1313，契约 rest §2.14「策略文件工作区」/ §4；ADR 0099）：
// 文件树（根目录 / 懒加载展开折叠 / 缓存 / 刷新 / 过滤 / 隐藏切换 / 图标 / BIN/LOG/已登记）、
// pinned 快捷入口（仅已登记、entry_source 恒有、根外页面内打开）、多标签、服务端 state、
// 错误与重试、目录竞态、切换策略重置、只读边界与静态约束。
import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { mount, flushPromises, type DOMWrapper, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { existsSync, readFileSync, readdirSync } from 'node:fs'
import { dirname, join, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import { triggerStrategyFileDownload } from '@/components/strategy/strategyFileDownload'
import StrategyFileWorkspace from '../StrategyFileWorkspace.vue'
import type {
  StrategyWorkspaceAuditItem,
  StrategyWorkspaceContentResponse,
  StrategyWorkspaceEntry,
  StrategyWorkspaceListResponse,
  StrategyWorkspaceShortcut,
  StrategyWorkspaceStatResponse,
  StrategyWorkspaceState,
  StrategyWorkspaceTrashItem,
} from '@/types/api'

vi.mock('@/api/strategies', () => ({
  strategiesApi: {
    file: vi.fn(),
    fileStat: vi.fn(),
    fileDownload: vi.fn(),
    logs: vi.fn(),
    logContent: vi.fn(),
    logsDownload: vi.fn(),
    files: vi.fn(),
    filesStat: vi.fn(),
    filesContent: vi.fn(),
    filesDownload: vi.fn(),
    filesSaveContent: vi.fn(),
    filesUpload: vi.fn(),
    filesCreate: vi.fn(),
    filesRename: vi.fn(),
    filesDelete: vi.fn(),
    filesTrash: vi.fn(),
    filesRestore: vi.fn(),
    filesAudit: vi.fn(),
    saveConfig: vi.fn(),
  },
}))

vi.mock('@/components/strategy/StrategyCodeViewer.vue', () => ({
  __esModule: true,
  default: {
    name: 'StrategyCodeViewer',
    props: ['content', 'language', 'ariaLabel'],
    template: '<pre data-test="strategy-code-viewer" '
      + ':data-language="language" :aria-label="ariaLabel">{{ content }}</pre>',
  },
}))

vi.mock('@/components/strategy/StrategyConfigEditor.vue', () => ({
  __esModule: true,
  default: {
    name: 'StrategyConfigEditor',
    props: ['modelValue', 'disabled', 'format', 'ariaLabel'],
    emits: ['update:modelValue'],
    template: '<div data-test="strategy-config-editor" '
      + ':data-disabled="String(disabled)" :data-format="format" :aria-label="ariaLabel">'
      + '<pre class="strategy-config-editor-stub__content">{{ modelValue }}</pre></div>',
  },
}))

vi.mock('@/components/strategy/strategyFileDownload', () => ({
  triggerStrategyFileDownload: vi.fn(),
}))

function entry(overrides: Partial<StrategyWorkspaceEntry> = {}): StrategyWorkspaceEntry {
  return {
    name: 'strategy.py',
    path: 'strategy.py',
    type: 'file',
    size: 2048,
    mtime: '2026-12-20T10:00:00Z',
    text: true,
    binary: false,
    ...overrides,
  }
}

function dir(name: string, path: string, extra: Partial<StrategyWorkspaceEntry> = {}): StrategyWorkspaceEntry {
  return {
    name,
    path,
    type: 'directory',
    mtime: '2026-12-19T08:00:00Z',
    ...extra,
  }
}

function makeShortcuts(): StrategyWorkspaceShortcut[] {
  return [
    { key: 'entry_source', label: '入口源码', kind: 'file', in_root: false, registered: true },
    { key: 'config', label: '配置', kind: 'file', in_root: true, path: 'config.json', registered: true },
    { key: 'readme', label: '简介', kind: 'file', in_root: false, registered: true },
    { key: 'logs', label: '日志', kind: 'log_dir', in_root: false, registered: true },
  ]
}

function rootEntries(showHidden = false): StrategyWorkspaceEntry[] {
  const entries: StrategyWorkspaceEntry[] = [
    dir('docs', 'docs'),
    entry({ name: 'strategy.py', path: 'strategy.py', size: 2048, registered: true, executable: true }),
    entry({ name: 'config.json', path: 'config.json', size: 120, mtime: '2026-12-20T11:00:00Z', registered: true }),
    entry({ name: 'README.md', path: 'README.md', size: 512, mtime: '2026-12-20T12:00:00Z' }),
    entry({ name: 'app.log', path: 'app.log', size: 4096, mtime: '2026-12-20T13:00:00Z', is_log: true }),
    entry({
      name: 'native_exe',
      path: 'native_exe',
      size: 50000,
      mtime: '2026-12-20T14:00:00Z',
      text: false,
      binary: true,
      executable: true,
      read_only_reason: 'entry_exe',
    }),
    entry({ name: 'link', path: 'link', type: 'symlink', size: undefined, text: undefined, binary: undefined }),
  ]
  if (showHidden) {
    entries.push(entry({ name: '.hidden', path: '.hidden', size: 10, mtime: '2026-12-20T15:00:00Z' }))
  }
  return entries
}

function listResp(
  path: string,
  entries: StrategyWorkspaceEntry[],
  overrides: Partial<StrategyWorkspaceListResponse> = {},
): StrategyWorkspaceListResponse {
  return {
    path,
    state: 'read_only',
    shortcuts: makeShortcuts(),
    entries,
    ...overrides,
  }
}

function makeStat(overrides: Partial<StrategyWorkspaceStatResponse> = {}): StrategyWorkspaceStatResponse {
  return {
    name: 'strategy.py',
    path: 'strategy.py',
    type: 'file',
    size: 2048,
    mtime: '2026-12-20T10:00:00Z',
    text: true,
    binary: false,
    etag: 'etag-1',
    encoding: 'utf-8',
    line_ending: 'lf',
    ...overrides,
  }
}

function makeContent(overrides: Partial<StrategyWorkspaceContentResponse> = {}): StrategyWorkspaceContentResponse {
  return {
    content: 'print("hi")\n',
    mode: 'full',
    offset: 0,
    length: 13,
    size: 13,
    truncated: false,
    etag: 'etag-1',
    encoding: 'utf-8',
    line_ending: 'lf',
    ...overrides,
  }
}

function baseName(path: string): string {
  const slash = path.lastIndexOf('/')
  return slash >= 0 ? path.slice(slash + 1) : path
}

let wrappers: VueWrapper[] = []

function mountWorkspace(strategyId = 'stg_alpha'): VueWrapper {
  const w = mount(StrategyFileWorkspace, {
    props: { strategyId },
    attachTo: document.body,
  })
  wrappers.push(w)
  return w
}

async function settle(): Promise<void> {
  await flushPromises()
  await nextTick()
  await flushPromises()
}

function visibleEntryNames(w: VueWrapper): string[] {
  return w.findAll('[data-test="strategy-file-entry-name"]').map(el => el.text().trim())
}

/** 行内「⋯」菜单触发按钮（#1380：唯一 data-test + data-entry-path 便于测试定位） */
function rowMenuTrigger(w: VueWrapper, path: string) {
  return w.find(`[data-test="strategy-file-row-more-${path}"][data-entry-path="${path}"]`)
}

async function openRowMenu(w: VueWrapper, path: string): Promise<void> {
  const trigger = rowMenuTrigger(w, path)
  expect(trigger.exists(), `行菜单触发按钮 ${path}`).toBe(true)
  await trigger.trigger('click')
  await settle()
  expect(w.find('[role="menu"]').exists(), `行菜单 ${path}`).toBe(true)
}

async function clickRowMenuItem(w: VueWrapper, path: string, key: string): Promise<void> {
  await openRowMenu(w, path)
  const item = w.find(`[role="menu"] [data-test="more-menu-item-${key}"]`)
  expect(item.exists(), `行菜单项 ${path}/${key}`).toBe(true)
  await item.trigger('click')
  await settle()
}

async function closeRowMenu(w: VueWrapper): Promise<void> {
  if (!w.find('[role="menu"]').exists()) return
  document.body.dispatchEvent(new MouseEvent('click', { bubbles: true }))
  await settle()
  expect(w.find('[role="menu"]').exists()).toBe(false)
}

function clickTest(w: VueWrapper, testId: string): Promise<void> {
  return w.find(`[data-test="${testId}"]`).trigger('click')
}

async function chooseUploadFile(w: VueWrapper, file: File): Promise<void> {
  const input = w.find('[data-test="strategy-file-upload-input"]')
  expect(input.exists()).toBe(true)
  Object.defineProperty(input.element, 'files', { value: [file], configurable: true })
  await input.trigger('change')
  await settle()
}

function dragEventWithFiles(
  type: 'dragover' | 'dragleave' | 'drop',
  files: File[],
  target: EventTarget,
  types: string[] = ['Files'],
): Event {
  const event = new Event(type, { bubbles: true, cancelable: true })
  Object.defineProperty(event, 'dataTransfer', {
    value: { files, types, items: [], getData: () => '' },
  })
  target.dispatchEvent(event)
  return event
}

function pasteEventWithFiles(files: File[], target: EventTarget = window): Event {
  const event = new Event('paste', { bubbles: true, cancelable: true })
  Object.defineProperty(event, 'clipboardData', { value: { files, getData: () => '' } })
  target.dispatchEvent(event)
  return event
}

async function openToolbarMenu(w: VueWrapper): Promise<DOMWrapper<Element>> {
  const trigger = w.find('[data-test="strategy-file-action-more"]')
  expect(trigger.exists(), '工具栏更多菜单触发器').toBe(true)
  await trigger.trigger('click')
  await settle()
  const menu = w.find('[role="menu"]')
  expect(menu.exists(), '工具栏更多菜单').toBe(true)
  return menu
}

function installWorkspaceTreeMock(state: StrategyWorkspaceState): void {
  vi.mocked(strategiesApi.files).mockImplementation(async (_id, opts) => {
    const path = opts?.path ?? ''
    const showHidden = opts?.showHidden === true
    if (path === '') return listResp('', rootEntries(showHidden), { state })
    if (path === 'docs') {
      return listResp('docs', [
        entry({ name: 'guide.md', path: 'docs/guide.md', size: 600, mtime: '2026-12-19T09:00:00Z' }),
        dir('nested', 'docs/nested'),
      ], { state })
    }
    if (path === 'docs/nested') {
      return listResp('docs/nested', [
        entry({ name: 'deep.txt', path: 'docs/nested/deep.txt', size: 5, mtime: '2026-12-19T10:00:00Z' }),
      ], { state })
    }
    return listResp(path, [], { state })
  })
}

beforeEach(() => {
  vi.clearAllMocks()
  vi.mocked(strategiesApi.files).mockImplementation(async (_id, opts) => {
    const path = opts?.path ?? ''
    const showHidden = opts?.showHidden === true
    if (path === '') return listResp('', rootEntries(showHidden))
    if (path === 'docs') {
      return listResp('docs', [
        entry({ name: 'guide.md', path: 'docs/guide.md', size: 600, mtime: '2026-12-19T09:00:00Z' }),
        dir('nested', 'docs/nested'),
      ])
    }
    if (path === 'docs/nested') {
      return listResp('docs/nested', [
        entry({ name: 'deep.txt', path: 'docs/nested/deep.txt', size: 5, mtime: '2026-12-19T10:00:00Z' }),
      ])
    }
    return listResp(path, [])
  })
  vi.mocked(strategiesApi.filesStat).mockImplementation(async (_id, path) => {
    const name = baseName(path)
    if (name === 'README.md') {
      return makeStat({ name, path, text: true, encoding: 'utf-8', line_ending: 'lf' })
    }
    if (name === 'app.log') {
      return makeStat({ name, path, is_log: true, text: true, size: 4096 })
    }
    if (name === 'native_exe') {
      return makeStat({
        name, path, text: false, binary: true, executable: true, size: 50000,
        read_only_reason: 'entry_exe',
      })
    }
    return makeStat({ name, path })
  })
  vi.mocked(strategiesApi.filesContent).mockImplementation(async (_id, opts) => {
    if (opts.path === 'README.md') {
      return makeContent({ content: '# 简介\n\n**粗体**\n' })
    }
    if (opts.path === 'app.log') {
      return makeContent({
        content: 'log tail\n', mode: 'tail', offset: 10, length: 9, size: 4096, truncated: true,
      })
    }
    if (opts.path === 'docs/guide.md') {
      return makeContent({ content: '# Guide\n\n**bold**\n' })
    }
    return makeContent()
  })
  vi.mocked(strategiesApi.fileStat).mockImplementation(async (_id, kind) => makeStat({
    name: kind === 'readme' ? 'README.md' : kind === 'config' ? 'config.json' : 'strategy.py',
    path: '',
  }))
  vi.mocked(strategiesApi.file).mockImplementation(async (_id, kind) => {
    if (kind === 'readme') return { content: '# 简介\n\n**粗体**\n', truncated: false }
    if (kind === 'config') return { content: '{"a":1}', truncated: false, etag: 'etag-c' }
    return { content: 'print("hi")\n', truncated: false }
  })
  vi.mocked(strategiesApi.logs).mockResolvedValue({
    items: [
      { name: 'app.log', size: 2048, mtime: '2026-12-20T10:00:00Z' },
      { name: 'error.log', size: 10, mtime: '2026-12-21T11:00:00Z' },
    ],
  })
  vi.mocked(strategiesApi.logContent).mockResolvedValue({
    content: 'log tail line\n', truncated: false, offset: 0, length: 14, size: 14,
  })
  vi.mocked(strategiesApi.filesDownload).mockResolvedValue(new Blob(['bytes']))
  vi.mocked(strategiesApi.fileDownload).mockResolvedValue(new Blob(['bytes']))
  vi.mocked(strategiesApi.logsDownload).mockResolvedValue(new Blob(['bytes']))
  vi.mocked(strategiesApi.filesSaveContent).mockResolvedValue({ ok: true, etag: 'etag-saved' })
  vi.mocked(strategiesApi.saveConfig).mockResolvedValue({ ok: true, etag: 'etag-saved' })
  vi.mocked(strategiesApi.filesUpload).mockResolvedValue({ ok: true, replaced: false })
  vi.mocked(strategiesApi.filesCreate).mockResolvedValue({ ok: true, path: '' })
  vi.mocked(strategiesApi.filesRename).mockResolvedValue({ ok: true, path: '' })
  vi.mocked(strategiesApi.filesDelete).mockResolvedValue({ ok: true })
  vi.mocked(strategiesApi.filesTrash).mockResolvedValue({ items: [] })
  vi.mocked(strategiesApi.filesRestore).mockResolvedValue({ ok: true, path: '' })
  vi.mocked(strategiesApi.filesAudit).mockResolvedValue({ items: [], next_cursor: null })
})

afterEach(() => {
  while (wrappers.length) wrappers.pop()!.unmount()
  wrappers = []
  document.body.innerHTML = ''
})

describe('StrategyFileWorkspace · 根目录 / 快捷入口 / state（#1313）', () => {
  it('根目录请求默认 path="" + show_hidden=0；快捷入口固定分组显示 label；state 来自服务端只读', async () => {
    const w = mountWorkspace()
    await settle()

    expect(strategiesApi.files).toHaveBeenCalledTimes(1)
    expect(strategiesApi.files).toHaveBeenCalledWith('stg_alpha', { path: '', showHidden: false })
    expect(visibleEntryNames(w)).toEqual([
      'docs', 'strategy.py', 'config.json', 'README.md', 'app.log', 'native_exe', 'link',
    ])
    expect(w.findAll('[data-test="strategy-file-shortcut"]').map(b => b.text().trim()))
      .toEqual(['入口源码', '配置', '简介', '日志'])
    expect(w.findAll('[data-test="strategy-file-shortcut"]').map(b => b.attributes('data-shortcut-key')))
      .toEqual(['entry_source', 'config', 'readme', 'logs'])
    expect(w.find('[data-test="strategy-file-shortcuts"]').text()).toContain('已登记快捷入口')

    const state = w.find('[data-test="strategy-file-state"]')
    expect(state.text()).toBe('只读')
    expect(state.attributes('data-state')).toBe('read_only')
    expect(w.find('[data-test="strategy-file-readonly-notice"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-readonly-notice"]').text()).toContain('只读')

    const fileRow = (path: string) => w.find(`[data-test="strategy-file-tree-file"][data-entry-path="${path}"]`)
    expect(fileRow('strategy.py').find('[data-test="strategy-file-entry-size"]').text()).toBe('2.0 KiB')
    expect(fileRow('config.json').find('[data-test="strategy-file-entry-size"]').text()).toBe('120 B')
    expect(fileRow('strategy.py').find('[data-test="strategy-file-entry-mtime"]').text())
      .toBe('2026-12-20T10:00:00Z')
    expect(fileRow('strategy.py').find('[data-test="strategy-file-badge-registered"]').text()).toBe('已登记')
    expect(fileRow('native_exe').find('[data-test="strategy-file-badge-bin"]').text()).toBe('BIN')
    expect(fileRow('app.log').find('[data-test="strategy-file-badge-log"]').text()).toBe('LOG')
    expect(w.find('[data-test="strategy-file-empty"]').text()).toContain('选择左侧文件或快捷入口')
  })

  it('仅已登记快捷入口渲染；writable 状态显示可写且无只读提示（同一批数据仅 state 不同）', async () => {
    vi.mocked(strategiesApi.files).mockResolvedValueOnce(listResp('', rootEntries(), {
      state: 'writable',
      shortcuts: [
        { key: 'entry_source', label: '入口源码', kind: 'file', in_root: false, registered: true },
        { key: 'config', label: '配置', kind: 'file', in_root: false, registered: false },
        { key: 'readme', label: '简介', kind: 'file', in_root: false, registered: false },
      ],
    }))
    const w = mountWorkspace()
    await settle()

    expect(w.findAll('[data-test="strategy-file-shortcut"]').map(b => b.text().trim()))
      .toEqual(['入口源码'])
    expect(w.find('[data-test="strategy-file-state"]').text()).toBe('可写')
    expect(w.find('[data-test="strategy-file-state"]').attributes('data-state')).toBe('writable')
    expect(w.find('[data-test="strategy-file-readonly-notice"]').exists()).toBe(false)
  })

  it('图标映射（python / c / cpp / h / json / yaml / markdown / readme / shell / toml / 文本 / 未知 / 目录两态）与 BIN / LOG 徽标', async () => {
    vi.mocked(strategiesApi.files).mockResolvedValueOnce(listResp('', [
      dir('src', 'src'),
      entry({ name: 'a.py', path: 'a.py' }),
      entry({ name: 'a.c', path: 'a.c' }),
      entry({ name: 'a.cpp', path: 'a.cpp' }),
      entry({ name: 'a.h', path: 'a.h' }),
      entry({ name: 'a.json', path: 'a.json' }),
      entry({ name: 'a.yaml', path: 'a.yaml' }),
      entry({ name: 'README.md', path: 'README.md' }),
      entry({ name: 'run.sh', path: 'run.sh' }),
      entry({ name: 's.toml', path: 's.toml' }),
      entry({ name: 'a.txt', path: 'a.txt' }),
      entry({ name: 'app.log', path: 'app.log', is_log: true }),
      entry({ name: 'unknown.xyz', path: 'unknown.xyz' }),
      entry({ name: 'native', path: 'native', text: false, binary: true }),
    ]))
    const w = mountWorkspace()
    await settle()

    const iconOf = (path: string) => w.find(`[data-entry-path="${path}"] [data-icon-name]`).attributes('data-icon-name')
    expect(iconOf('src')).toBe('explorer-folder-closed')
    expect(iconOf('a.py')).toBe('material-python')
    expect(iconOf('a.c')).toBe('material-c')
    expect(iconOf('a.cpp')).toBe('material-cpp')
    expect(iconOf('a.h')).toBe('material-h')
    expect(iconOf('a.json')).toBe('material-json')
    expect(iconOf('a.yaml')).toBe('material-yaml')
    expect(iconOf('README.md')).toBe('material-readme')
    expect(iconOf('run.sh')).toBe('material-console')
    expect(iconOf('s.toml')).toBe('material-toml')
    expect(iconOf('a.txt')).toBe('material-document')
    expect(iconOf('app.log')).toBe('material-log')
    expect(iconOf('unknown.xyz')).toBe('material-file')
    expect(iconOf('native')).toBe('material-file')
    // 彩色文件类型图标：走 /icons/material/ 且带彩色类；BIN / LOG 文字徽章保持不变
    const pyIcon = w.find('[data-entry-path="a.py"] [data-icon-name]')
    expect(pyIcon.classes()).toContain('strategy-file-icon--material')
    expect(pyIcon.attributes('style')).toContain('/icons/material/python.svg')
    expect(w.find('[data-entry-path="native"] [data-test="strategy-file-badge-bin"]').text()).toBe('BIN')
    expect(w.find('[data-entry-path="app.log"] [data-test="strategy-file-badge-log"]').text()).toBe('LOG')
    // 目录仍为单色内置图标（/icons/builtin/，无彩色类）
    const folderIcon = w.find('[data-entry-path="src"] [data-icon-name]')
    expect(folderIcon.classes()).not.toContain('strategy-file-icon--material')
    expect(folderIcon.attributes('style')).toContain('/icons/builtin/explorer-folder-closed.svg')
  })

  it('已登记快捷入口与编辑器标签页共用同一 Material 彩色映射；目录两态图标保持内置单色', async () => {
    const w = mountWorkspace()
    await settle()

    const shortcutIcon = (key: string) => w
      .find(`[data-test="strategy-file-shortcut"][data-shortcut-key="${key}"] [data-icon-name]`)
      .attributes('data-icon-name')
    expect(shortcutIcon('entry_source')).toBe('material-file')
    expect(shortcutIcon('config')).toBe('material-json')
    expect(shortcutIcon('readme')).toBe('material-readme')
    expect(shortcutIcon('logs')).toBe('material-log')

    await w.find('[data-test="strategy-file-tree-file"][data-entry-path="strategy.py"]').trigger('click')
    await settle()
    const pathTab = w.find('[data-test="strategy-file-tab"][data-tab-key="path:strategy.py"]')
    expect(pathTab.find('[data-icon-name]').attributes('data-icon-name')).toBe('material-python')
    expect(pathTab.find('[data-icon-name]').classes()).toContain('strategy-file-icon--material')

    await w.find('[data-test="strategy-file-shortcut"][data-shortcut-key="readme"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-tab"][data-tab-key="kind:readme"] [data-icon-name]')
      .attributes('data-icon-name')).toBe('material-readme')

    await w.find('[data-test="strategy-file-shortcut"][data-shortcut-key="config"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-tab"][data-tab-key="path:config.json"] [data-icon-name]')
      .attributes('data-icon-name')).toBe('material-json')

    await w.find('[data-test="strategy-file-shortcut"][data-shortcut-key="logs"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-tab"][data-tab-key="logs"] [data-icon-name]')
      .attributes('data-icon-name')).toBe('material-log')

    await w.find('[data-test="strategy-file-shortcut"][data-shortcut-key="entry_source"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-tab"][data-tab-key="kind:entry_source"] [data-icon-name]')
      .attributes('data-icon-name')).toBe('material-file')
  })
})

describe('StrategyFileWorkspace · 文件树展开 / 折叠 / 缓存 / 刷新 / 过滤 / 隐藏（#1313）', () => {
  it('目录展开懒加载子目录、折叠隐藏、再展开走缓存；可展开嵌套目录', async () => {
    const w = mountWorkspace()
    await settle()
    const docs = () => w.find('[data-test="strategy-file-tree-dir"][data-entry-path="docs"]')
    expect(docs().attributes('aria-expanded')).toBe('false')
    expect(docs().find('[data-icon-name]').attributes('data-icon-name')).toBe('explorer-folder-closed')

    await docs().trigger('click')
    await settle()
    expect(strategiesApi.files).toHaveBeenCalledWith('stg_alpha', { path: 'docs', showHidden: false })
    expect(visibleEntryNames(w)).toContain('guide.md')
    expect(visibleEntryNames(w)).toContain('nested')
    expect(docs().attributes('aria-expanded')).toBe('true')
    expect(docs().find('[data-icon-name]').attributes('data-icon-name')).toBe('explorer-folder-open')

    await docs().trigger('click')
    await nextTick()
    expect(visibleEntryNames(w)).not.toContain('guide.md')
    expect(docs().attributes('aria-expanded')).toBe('false')
    expect(docs().find('[data-icon-name]').attributes('data-icon-name')).toBe('explorer-folder-closed')

    const callsBefore = vi.mocked(strategiesApi.files).mock.calls.length
    await docs().trigger('click')
    await settle()
    expect(visibleEntryNames(w)).toContain('guide.md')
    expect(vi.mocked(strategiesApi.files).mock.calls.length).toBe(callsBefore)

    await w.find('[data-test="strategy-file-tree-dir"][data-entry-path="docs/nested"]').trigger('click')
    await settle()
    expect(strategiesApi.files).toHaveBeenCalledWith('stg_alpha', { path: 'docs/nested', showHidden: false })
    expect(visibleEntryNames(w)).toContain('deep.txt')
  })

  it('刷新按钮清缓存并重拉根目录与已展开目录', async () => {
    const w = mountWorkspace()
    await settle()
    await w.find('[data-test="strategy-file-tree-dir"][data-entry-path="docs"]').trigger('click')
    await settle()
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)

    await w.find('[data-test="strategy-file-tree-refresh"]').trigger('click')
    await settle()
    expect(strategiesApi.files).toHaveBeenCalledTimes(4)
    const lastTwo = vi.mocked(strategiesApi.files).mock.calls.slice(-2)
    expect(lastTwo[0]).toEqual(['stg_alpha', { path: '', showHidden: false }])
    expect(lastTwo[1]).toEqual(['stg_alpha', { path: 'docs', showHidden: false }])
    expect(visibleEntryNames(w)).toContain('guide.md')
  })

  it('搜索过滤按名称大小写不敏感过滤已加载树；无匹配给出空态', async () => {
    const w = mountWorkspace()
    await settle()
    const filter = w.find('[data-test="strategy-file-filter"]')
    await filter.setValue('PY')
    await nextTick()
    expect(visibleEntryNames(w)).toEqual(['strategy.py'])

    await filter.setValue('zzz')
    await nextTick()
    expect(visibleEntryNames(w)).toEqual([])
    expect(w.find('[data-test="strategy-file-tree-empty"]').text()).toContain('没有匹配的文件')

    await filter.setValue('')
    await nextTick()
    expect(visibleEntryNames(w)).toContain('docs')
    expect(visibleEntryNames(w)).toContain('strategy.py')
  })

  it('隐藏文件默认隐藏；切换 show_hidden=1/0 重新请求并反映条目', async () => {
    const w = mountWorkspace()
    await settle()
    expect(visibleEntryNames(w)).not.toContain('.hidden')

    const toggle = w.find('[data-test="strategy-file-show-hidden"]')
    await toggle.setValue(true)
    await settle()
    expect(strategiesApi.files).toHaveBeenLastCalledWith('stg_alpha', { path: '', showHidden: true })
    expect(visibleEntryNames(w)).toContain('.hidden')

    await toggle.setValue(false)
    await settle()
    expect(strategiesApi.files).toHaveBeenLastCalledWith('stg_alpha', { path: '', showHidden: false })
    expect(visibleEntryNames(w)).not.toContain('.hidden')
  })

  it('目录加载中与失败（403 file_forbidden 可读错误 + 重试恢复）', async () => {
    let resolveSlow!: (value: StrategyWorkspaceListResponse) => void
    let brokenCalls = 0
    vi.mocked(strategiesApi.files).mockImplementation(async (_id, opts) => {
      const path = opts?.path ?? ''
      if (path === 'slow') {
        return new Promise<StrategyWorkspaceListResponse>((resolve) => { resolveSlow = resolve })
      }
      if (path === 'broken') {
        brokenCalls += 1
        if (brokenCalls === 1) {
          throw new ApiError(403, { error: 'file forbidden', code: 'file_forbidden' })
        }
        return listResp('broken', [
          entry({ name: 'fixed.txt', path: 'broken/fixed.txt', size: 1, mtime: '2026-12-19T11:00:00Z' }),
        ], { shortcuts: [] })
      }
      if (path === '') {
        return listResp('', [dir('slow', 'slow'), dir('broken', 'broken')])
      }
      return listResp(path, [], { shortcuts: [] })
    })
    const w = mountWorkspace()
    await settle()

    await w.find('[data-test="strategy-file-tree-dir"][data-entry-path="slow"]').trigger('click')
    await nextTick()
    expect(w.find('[data-test="strategy-file-dir-loading"][data-dir-path="slow"]').exists()).toBe(true)
    resolveSlow(listResp('slow', [
      entry({ name: 'slow.txt', path: 'slow/slow.txt', size: 2, mtime: '2026-12-19T09:00:00Z' }),
    ], { shortcuts: [] }))
    await settle()
    expect(w.find('[data-test="strategy-file-dir-loading"]').exists()).toBe(false)
    expect(visibleEntryNames(w)).toContain('slow.txt')

    await w.find('[data-test="strategy-file-tree-dir"][data-entry-path="broken"]').trigger('click')
    await settle()
    const errorRow = w.find('[data-test="strategy-file-dir-error"][data-dir-path="broken"]')
    expect(errorRow.exists()).toBe(true)
    expect(errorRow.attributes('role')).toBe('alert')
    expect(errorRow.text()).toContain('无权访问该文件')
    expect(errorRow.text()).not.toContain('file_forbidden')

    await w.find('[data-test="strategy-file-dir-retry"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-dir-error"]').exists()).toBe(false)
    expect(visibleEntryNames(w)).toContain('fixed.txt')
  })
})

describe('StrategyFileWorkspace · 快捷入口与多标签（#1313）', () => {
  it('根外快捷入口在当前工作区内打开（不外部跳转）：entry_source/readme 走 file 端点，logs 走 logs 端点', async () => {
    const openSpy = vi.spyOn(window, 'open').mockImplementation(() => null)
    try {
      const w = mountWorkspace()
      await settle()

      await w.find('[data-test="strategy-file-shortcut"][data-shortcut-key="entry_source"]').trigger('click')
      await settle()
      expect(strategiesApi.fileStat).toHaveBeenCalledWith('stg_alpha', 'entry_source')
      expect(strategiesApi.file).toHaveBeenCalledWith('stg_alpha', 'entry_source')
      expect(w.find('[data-test="strategy-file-tab"][data-tab-key="kind:entry_source"]').text().trim())
        .toBe('入口源码')
      expect(w.find('[data-test="strategy-file-tab-panel"][data-tab-key="kind:entry_source"]').exists()).toBe(true)

      await w.find('[data-test="strategy-file-shortcut"][data-shortcut-key="readme"]').trigger('click')
      await settle()
      expect(strategiesApi.fileStat).toHaveBeenCalledWith('stg_alpha', 'readme')
      expect(strategiesApi.file).toHaveBeenCalledWith('stg_alpha', 'readme')
      const readmePanel = w.find('[data-test="strategy-file-tab-panel"][data-tab-key="kind:readme"]')
      expect(readmePanel.find('[data-test="strategy-file-markdown"]').exists()).toBe(true)
      expect(readmePanel.find('[data-test="strategy-file-markdown"]').element.innerHTML)
        .toContain('<strong>粗体</strong>')

      await w.find('[data-test="strategy-file-shortcut"][data-shortcut-key="logs"]').trigger('click')
      await settle()
      expect(strategiesApi.logs).toHaveBeenCalledWith('stg_alpha')
      const logsPanel = w.find('[data-test="strategy-file-tab-panel"][data-tab-key="logs"]')
      expect(logsPanel.exists()).toBe(true)
      expect(logsPanel.findAll('[data-test="strategy-log-item"]')).toHaveLength(2)

      expect(openSpy).not.toHaveBeenCalled()
      // 所有标签都在当前工作区 DOM 内，没有外链跳转
      expect(w.findAll('a[target="_blank"]')).toHaveLength(0)
    } finally {
      openSpy.mockRestore()
    }
  })

  it('根内登记快捷入口按路径走工作区端点；重复点击快捷入口复用已有标签', async () => {
    const w = mountWorkspace()
    await settle()
    const shortcut = () => w.find('[data-test="strategy-file-shortcut"][data-shortcut-key="config"]')

    await shortcut().trigger('click')
    await settle()
    expect(strategiesApi.filesStat).toHaveBeenCalledWith('stg_alpha', 'config.json')
    expect(strategiesApi.filesContent).toHaveBeenCalledWith('stg_alpha', { path: 'config.json' })
    expect(strategiesApi.fileStat).not.toHaveBeenCalledWith('stg_alpha', 'config')
    expect(strategiesApi.file).not.toHaveBeenCalledWith('stg_alpha', 'config')
    expect(w.find('[data-test="strategy-file-tab"][data-tab-key="path:config.json"]').text().trim())
      .toBe('配置')
    expect(w.findAll('[data-test="strategy-file-tab"]')).toHaveLength(1)

    await shortcut().trigger('click')
    await settle()
    expect(w.findAll('[data-test="strategy-file-tab"]')).toHaveLength(1)
    expect(strategiesApi.filesContent).toHaveBeenCalledTimes(1)
  })

  it('多标签：打开/切换/关闭/重复打开同一文件聚焦已有标签；关闭活动标签回退到相邻标签', async () => {
    const w = mountWorkspace()
    await settle()
    const fileRow = (path: string) => w.find(`[data-test="strategy-file-tree-file"][data-entry-path="${path}"]`)
    const tab = (key: string) => w.find(`[data-test="strategy-file-tab"][data-tab-key="${key}"]`)
    const panel = (key: string) => w.find(`[data-test="strategy-file-tab-panel"][data-tab-key="${key}"]`)

    await fileRow('strategy.py').trigger('click')
    await settle()
    await fileRow('config.json').trigger('click')
    await settle()
    expect(w.findAll('[data-test="strategy-file-tab"]').map(t => t.attributes('data-tab-key')))
      .toEqual(['path:strategy.py', 'path:config.json'])
    expect(tab('path:config.json').attributes('aria-selected')).toBe('true')
    expect(tab('path:strategy.py').attributes('aria-selected')).toBe('false')
    expect((panel('path:config.json').element as HTMLElement).style.display).not.toBe('none')
    expect((panel('path:strategy.py').element as HTMLElement).style.display).toBe('none')

    // 重复打开同一文件：复用并聚焦已有标签，不新增标签
    await fileRow('strategy.py').trigger('click')
    await settle()
    expect(w.findAll('[data-test="strategy-file-tab"]')).toHaveLength(2)
    expect(tab('path:strategy.py').attributes('aria-selected')).toBe('true')
    expect((panel('path:strategy.py').element as HTMLElement).style.display).not.toBe('none')
    expect((panel('path:config.json').element as HTMLElement).style.display).toBe('none')

    // 点击另一标签切换
    await tab('path:config.json').trigger('click')
    await nextTick()
    expect(tab('path:config.json').attributes('aria-selected')).toBe('true')
    expect((panel('path:config.json').element as HTMLElement).style.display).not.toBe('none')

    // 关闭非活动标签：活动标签不变
    const closeStrategy = w.find('[data-test="strategy-file-tab-close"][data-tab-key="path:strategy.py"]')
    expect(closeStrategy.attributes('aria-label')).toBe('关闭 strategy.py')
    await closeStrategy.trigger('click')
    await nextTick()
    expect(w.findAll('[data-test="strategy-file-tab"]').map(t => t.attributes('data-tab-key')))
      .toEqual(['path:config.json'])
    expect(tab('path:config.json').attributes('aria-selected')).toBe('true')

    // 再打开 strategy.py 并关闭活动标签：回退到前一个标签
    await fileRow('strategy.py').trigger('click')
    await settle()
    expect(tab('path:strategy.py').attributes('aria-selected')).toBe('true')
    await w.find('[data-test="strategy-file-tab-close"][data-tab-key="path:strategy.py"]').trigger('click')
    await nextTick()
    expect(w.findAll('[data-test="strategy-file-tab"]').map(t => t.attributes('data-tab-key')))
      .toEqual(['path:config.json'])
    expect(tab('path:config.json').attributes('aria-selected')).toBe('true')

    // 关闭最后一个标签：回到空态占位
    await w.find('[data-test="strategy-file-tab-close"][data-tab-key="path:config.json"]').trigger('click')
    await nextTick()
    expect(w.findAll('[data-test="strategy-file-tab"]')).toHaveLength(0)
    expect(w.find('[data-test="strategy-file-empty"]').exists()).toBe(true)
    expect(w.findAll('[data-test="strategy-file-tab-panel"]')).toHaveLength(0)
  })

  it('标签列表键盘漫游：ArrowLeft/ArrowRight/Home/End 切换活动标签并移动焦点', async () => {
    const w = mountWorkspace()
    await settle()
    const fileRow = (path: string) => w.find(`[data-test="strategy-file-tree-file"][data-entry-path="${path}"]`)
    const tab = (key: string) => w.find(`[data-test="strategy-file-tab"][data-tab-key="${key}"]`)
    await fileRow('strategy.py').trigger('click')
    await settle()
    await fileRow('config.json').trigger('click')
    await settle()
    expect(tab('path:config.json').attributes('aria-selected')).toBe('true')

    await tab('path:config.json').trigger('keydown', { key: 'ArrowLeft' })
    await nextTick()
    expect(tab('path:strategy.py').attributes('aria-selected')).toBe('true')
    expect(document.activeElement).toBe(tab('path:strategy.py').element)

    await tab('path:strategy.py').trigger('keydown', { key: 'ArrowRight' })
    await nextTick()
    expect(tab('path:config.json').attributes('aria-selected')).toBe('true')
    expect(document.activeElement).toBe(tab('path:config.json').element)

    await tab('path:config.json').trigger('keydown', { key: 'Home' })
    await nextTick()
    expect(tab('path:strategy.py').attributes('aria-selected')).toBe('true')

    await tab('path:strategy.py').trigger('keydown', { key: 'End' })
    await nextTick()
    expect(tab('path:config.json').attributes('aria-selected')).toBe('true')
  })
})

describe('StrategyFileWorkspace · 错误态 / 竞态 / 切换策略（#1313）', () => {
  it('根目录加载中与失败：403 映射可读错误并可重试恢复', async () => {
    let resolveRoot!: (value: StrategyWorkspaceListResponse) => void
    vi.mocked(strategiesApi.files)
      .mockReturnValueOnce(new Promise<StrategyWorkspaceListResponse>((resolve) => { resolveRoot = resolve }))
    const w = mountWorkspace()
    await nextTick()
    expect(w.find('[data-test="strategy-file-tree-loading"]').exists()).toBe(true)
    resolveRoot(listResp('', rootEntries()))
    await settle()
    expect(w.find('[data-test="strategy-file-tree-loading"]').exists()).toBe(false)
    expect(visibleEntryNames(w)).toContain('strategy.py')

    vi.mocked(strategiesApi.files)
      .mockRejectedValueOnce(new ApiError(403, { error: 'file forbidden', code: 'file_forbidden' }))
      .mockResolvedValueOnce(listResp('', rootEntries()))
    const failed = mountWorkspace()
    await settle()
    const error = failed.find('[data-test="strategy-file-tree-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toContain('无权访问该文件')
    expect(error.text()).not.toContain('file_forbidden')
    await failed.find('[data-test="strategy-file-tree-retry"]').trigger('click')
    await settle()
    expect(strategiesApi.files).toHaveBeenCalledTimes(3)
    expect(visibleEntryNames(failed)).toContain('strategy.py')
    expect(failed.find('[data-test="strategy-file-tree-error"]').exists()).toBe(false)
  })

  it('切换策略（props.strategyId）：重置标签与树、重新请求；旧策略晚到的根响应被丢弃', async () => {
    let resolveAlpha!: (value: StrategyWorkspaceListResponse) => void
    vi.mocked(strategiesApi.files).mockImplementation((id) => {
      if (id === 'stg_a') {
        return new Promise<StrategyWorkspaceListResponse>((resolve) => { resolveAlpha = resolve })
      }
      return Promise.resolve(listResp('', [
        entry({ name: 'beta.py', path: 'beta.py', size: 10, mtime: '2026-12-20T10:00:00Z' }),
      ], { shortcuts: [] }))
    })
    const w = mountWorkspace('stg_a')
    await nextTick()
    expect(w.find('[data-test="strategy-file-tree-loading"]').exists()).toBe(true)

    await w.setProps({ strategyId: 'stg_b' })
    await settle()
    expect(strategiesApi.files).toHaveBeenCalledWith('stg_b', { path: '', showHidden: false })
    expect(visibleEntryNames(w)).toEqual(['beta.py'])
    expect(w.find('[data-test="strategy-file-workspace"]').attributes('data-strategy-id')).toBe('stg_b')

    resolveAlpha(listResp('', [
      entry({ name: 'alpha.py', path: 'alpha.py', size: 10, mtime: '2026-12-20T10:00:00Z' }),
    ], { shortcuts: [] }))
    await settle()
    expect(visibleEntryNames(w)).toEqual(['beta.py'])
    expect(w.text()).not.toContain('alpha.py')
  })

  it('切换策略重置已打开标签与缓存（旧预览卸载，新策略重新拉根）', async () => {
    const w = mountWorkspace('stg_alpha')
    await settle()
    await w.find('[data-test="strategy-file-tree-file"][data-entry-path="strategy.py"]').trigger('click')
    await settle()
    expect(w.findAll('[data-test="strategy-file-tab"]')).toHaveLength(1)

    vi.mocked(strategiesApi.files).mockResolvedValueOnce(listResp('', [
      entry({ name: 'beta.py', path: 'beta.py', size: 10, mtime: '2026-12-20T10:00:00Z' }),
    ], { shortcuts: [] }))
    await w.setProps({ strategyId: 'stg_beta' })
    await settle()
    expect(w.findAll('[data-test="strategy-file-tab"]')).toHaveLength(0)
    expect(w.find('[data-test="strategy-file-empty"]').exists()).toBe(true)
    expect(visibleEntryNames(w)).toEqual(['beta.py'])
    expect(strategiesApi.files).toHaveBeenLastCalledWith('stg_beta', { path: '', showHidden: false })
  })
})

describe('StrategyFileWorkspace · 状态矩阵、只读边界与静态约束（#1313–#1315）', () => {
  const here = dirname(fileURLToPath(import.meta.url))
  const strategyDir = resolve(here, '..')
  const layoutDir = resolve(strategyDir, '..', 'layout')
  const viewPath = resolve(strategyDir, '..', '..', 'views', 'StrategyView.vue')
  const appPath = resolve(strategyDir, '..', '..', 'App.vue')

  it('只读态 UI：文本无编辑控件、保存禁用；无每行「移动」「替换」「删除」独立按钮，行内「⋯」菜单保留但禁用并写明只读原因；exe 无编辑器（#1314/#1315/#1380）', async () => {
    const w = mountWorkspace()
    await settle()
    await w.find('[data-test="strategy-file-tree-file"][data-entry-path="strategy.py"]').trigger('click')
    await settle()
    await w.find('[data-test="strategy-file-tree-file"][data-entry-path="native_exe"]').trigger('click')
    await settle()

    expect(w.findAll('textarea')).toHaveLength(0)
    expect(w.find('[contenteditable="true"]').exists()).toBe(false)
    const saveBtn = w.find(
      '[data-test="strategy-file-tab-panel"][data-tab-key="path:strategy.py"] [data-test="strategy-file-save"]',
    )
    expect(saveBtn.exists()).toBe(true)
    expect(saveBtn.attributes('disabled')).toBeDefined()
    expect(saveBtn.attributes('aria-disabled')).toBe('true')

    // 只读态允许新建空文件 / 空目录 / 上传新目标（#1381：图标按钮，可访问名走 aria-label / title）
    for (const [action, label] of [
      ['strategy-file-action-new-file', '新建文件'],
      ['strategy-file-action-new-dir', '新建目录'],
      ['strategy-file-action-upload', '上传'],
    ] as const) {
      const button = w.find(`[data-test="${action}"]`)
      expect(button.exists(), action).toBe(true)
      expect(button.attributes('disabled'), action).toBeUndefined()
      expect(button.classes(), action).toContain('ds-btn--icon')
      expect(button.attributes('aria-label'), action).toBe(label)
      expect(button.attributes('title'), action).toBe(label)
    }
    // 不再渲染每行独立的移动 / 替换 / 删除文字按钮与行内替换 file input
    expect(w.findAll('[data-test="strategy-file-row-delete"]')).toHaveLength(0)
    expect(w.findAll('[data-test="strategy-file-row-move"]')).toHaveLength(0)
    expect(w.findAll('[data-test="strategy-file-row-replace"]')).toHaveLength(0)
    expect(w.findAll('[data-test="strategy-file-replace-input"]')).toHaveLength(0)
    const buttonTexts = w.findAll('button').map(b => b.text().trim())
    for (const forbidden of ['删除', '移动', '替换']) {
      expect(buttonTexts, forbidden).not.toContain(forbidden)
    }
    // 行内「⋯」菜单在只读态仍保留（每个文件 / 目录 / 符号链接行都有），但重命名 / 删除禁用并写明原因，下载仍可用
    for (const path of ['docs', 'strategy.py', 'config.json', 'README.md', 'app.log', 'native_exe', 'link']) {
      expect(rowMenuTrigger(w, path).exists(), path).toBe(true)
    }
    const trigger = rowMenuTrigger(w, 'README.md')
    expect(trigger.attributes('aria-haspopup')).toBe('menu')
    expect(trigger.attributes('aria-label')).toContain('更多操作')
    expect(trigger.attributes('aria-label')).toContain('README.md')
    expect(trigger.attributes('aria-controls')).toBeTruthy()
    expect(trigger.attributes('data-entry-path')).toBe('README.md')
    expect(trigger.classes()).toContain('ds-btn')
    expect(w.find('.strategy-file-tree__menu[data-entry-path="README.md"]').exists()).toBe(true)

    await openRowMenu(w, 'README.md')
    expect(w.findAll('[role="menu"] [role="menuitem"]').map(el => el.attributes('data-test')))
      .toEqual(['more-menu-item-rename', 'more-menu-item-download', 'more-menu-item-delete'])
    const readonlyRename = w.find('[data-test="more-menu-item-rename"]')
    expect(readonlyRename.attributes('disabled')).toBeDefined()
    expect(readonlyRename.attributes('aria-disabled')).toBe('true')
    expect(readonlyRename.attributes('title')).toContain('只读')
    expect(readonlyRename.attributes('title')).toContain('不能重命名')
    const readonlyDownload = w.find('[data-test="more-menu-item-download"]')
    expect(readonlyDownload.attributes('disabled')).toBeUndefined()
    expect(readonlyDownload.attributes('aria-disabled')).toBeUndefined()
    const readonlyDelete = w.find('[data-test="more-menu-item-delete"]')
    expect(readonlyDelete.attributes('disabled')).toBeDefined()
    expect(readonlyDelete.attributes('aria-disabled')).toBe('true')
    expect(readonlyDelete.attributes('title')).toContain('只读')
    expect(readonlyDelete.attributes('title')).toContain('不能删除')
    expect(readonlyDelete.classes()).toContain('ds-menu__item--danger')
    // 菜单分隔线（删除项之前）不进入 menuitem 计数
    expect(w.findAll('[role="menu"] [role="separator"]')).toHaveLength(1)

    // 目录行 = 重命名 / 删除，不提供下载项
    await openRowMenu(w, 'docs')
    expect(w.findAll('[role="menu"] [role="menuitem"]').map(el => el.attributes('data-test')))
      .toEqual(['more-menu-item-rename', 'more-menu-item-delete'])
    expect(w.find('[data-test="more-menu-item-download"]').exists()).toBe(false)
    // 符号链接行保留菜单但所有项禁用并写明原因（服务端对 symlink 的访问 / 写操作会 403）
    await openRowMenu(w, 'link')
    expect(w.findAll('[role="menu"] [role="menuitem"]')).toHaveLength(3)
    for (const key of ['rename', 'download', 'delete']) {
      const item = w.find(`[data-test="more-menu-item-${key}"]`)
      expect(item.attributes('disabled'), key).toBeDefined()
      expect(item.attributes('title'), key).toContain('符号链接')
    }
    await closeRowMenu(w)

    // 只读态行聚焦按 F2 不打开重命名
    const readonlyRow = w.find('[data-test="strategy-file-tree-file"][data-entry-path="README.md"]')
    ;(readonlyRow.element as HTMLElement).focus()
    await readonlyRow.trigger('keydown', { key: 'F2' })
    await settle()
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(false)
    // #1316 / #1381：两态都显示「操作记录」「回收站 / 历史」入口，收进工具栏更多菜单（只读态也可查看，恢复由服务端 409 兜底）
    const readonlyMenu = await openToolbarMenu(w)
    const auditBtn = readonlyMenu.find('[data-test="strategy-file-action-audit"]')
    const trashBtn = readonlyMenu.find('[data-test="strategy-file-action-trash"]')
    expect(auditBtn.exists()).toBe(true)
    expect(trashBtn.exists()).toBe(true)
    expect(auditBtn.text()).toContain('操作记录')
    expect(trashBtn.text()).toContain('回收站 / 历史')
    expect(auditBtn.attributes('disabled')).toBeUndefined()
    expect(trashBtn.attributes('disabled')).toBeUndefined()
    await w.find('[data-test="strategy-file-action-more"]').trigger('click')
    await settle()
    expect(w.findAll('input')).toHaveLength(2) // 过滤框 + 隐藏文件切换（对话框未打开时无额外输入）
    // 入口 exe 不进入文本编辑器（即使可写态也只能上传替换）
    const exePanel = w.find('[data-test="strategy-file-tab-panel"][data-tab-key="path:native_exe"]')
    expect(exePanel.find('[data-test="strategy-config-editor"]').exists()).toBe(false)
    expect(exePanel.find('[data-test="strategy-code-viewer"]').exists()).toBe(false)
    expect(exePanel.find('[data-test="strategy-file-binary-notice"]').text()).toContain('二进制')
    expect(w.find(
      '[data-test="strategy-file-tab-panel"][data-tab-key="path:native_exe"] [data-test="strategy-file-meta-readonly-reason"]',
    ).text()).toBe('入口可执行文件')
  })

  it('静态约束：旧 Modal 退役；无 v-html / 轮询定时；#1315 / #1316 写操作 API 与入口均已接线；编辑器 / 只读预览懒加载与 fallback 文本', () => {
    expect(existsSync(join(strategyDir, 'StrategyContentViewer.vue'))).toBe(false)
    expect(existsSync(join(strategyDir, '__tests__', 'StrategyContentViewer.spec.ts'))).toBe(false)

    const vueFiles = readdirSync(strategyDir).filter(name => name.endsWith('.vue')).map(name => join(strategyDir, name))
    expect(vueFiles.length).toBeGreaterThanOrEqual(3)
    for (const file of [...vueFiles, viewPath]) {
      const source = readFileSync(file, 'utf8')
      expect(source, `${file} 不得使用 v-html`).not.toMatch(/\bv-html\s*=/)
    }

    const viewSource = readFileSync(viewPath, 'utf8')
    expect(viewSource).not.toContain('StrategyContentViewer')
    expect(viewSource).toContain('openStrategyFileWorkspace')
    expect(viewSource).toContain('strategy-content-btn')

    const appSource = readFileSync(appPath, 'utf8')
    const shellClose = appSource.indexOf('</AppShell>')
    const consoleHost = appSource.indexOf('<StrategyConsoleHost')
    const fileHost = appSource.indexOf('<StrategyFileHost')
    const toast = appSource.indexOf('<ToastContainer')
    expect(shellClose).toBeGreaterThan(-1)
    expect(consoleHost).toBeGreaterThan(-1)
    expect(fileHost).toBeGreaterThan(consoleHost)
    expect(toast).toBeGreaterThan(fileHost)
    expect(fileHost > shellClose).toBe(true)
    expect(appSource).toContain("import StrategyFileHost from '@/components/layout/StrategyFileHost.vue'")

    // 工作区相关文件按命名前缀动态收集：后续新增 StrategyFile*.vue / strategyFile*.ts 自动纳入约束
    const workspaceSources = readdirSync(strategyDir)
      .filter(name => /^(StrategyFile|strategyFile).*\.(vue|ts)$/.test(name))
      .map(name => join(strategyDir, name))
    expect(workspaceSources.some(file => file.endsWith('StrategyFileWorkspace.vue'))).toBe(true)
    expect(workspaceSources.some(file => file.endsWith('StrategyFilePreview.vue'))).toBe(true)
    expect(workspaceSources.some(file => file.endsWith('strategyFileText.ts'))).toBe(true)
    const noTimerFiles = [
      ...workspaceSources,
      join(strategyDir, 'StrategyCodeViewer.vue'),
      join(layoutDir, 'StrategyFileHost.vue'),
    ]
    for (const file of noTimerFiles) {
      const source = readFileSync(file, 'utf8')
      expect(source, `${file} 不得轮询 / 定时 tail`).not.toMatch(/\bsetInterval\b/)
      expect(source, `${file} 不得轮询 / 定时 tail`).not.toMatch(/\bsetTimeout\b/)
    }

    const previewSource = readFileSync(join(strategyDir, 'StrategyFilePreview.vue'), 'utf8')
    expect(previewSource).toMatch(/defineAsyncComponent\(/)
    expect(previewSource).toContain("import('@/components/strategy/StrategyCodeViewer.vue')")
    expect(previewSource).toContain("import('@/components/strategy/StrategyConfigEditor.vue')")
    expect(previewSource).toContain('SafeMarkdown')
    expect(previewSource).toContain('filesSaveContent')
    expect(previewSource).toContain('saveConfig')
    const fallbackSource = readFileSync(join(strategyDir, 'strategyFileFallbacks.ts'), 'utf8')
    expect(fallbackSource).toContain('正在加载只读预览')
    expect(fallbackSource).toContain('只读预览加载失败')
    expect(fallbackSource).toContain('正在加载编辑器')
    expect(fallbackSource).toContain('编辑器加载失败')
    const codeViewerSource = readFileSync(join(strategyDir, 'StrategyCodeViewer.vue'), 'utf8')
    expect(codeViewerSource).toContain('EditorState.readOnly.of(true)')
    expect(codeViewerSource).toContain('EditorView.editable.of(false)')

    // #1316：审计 / 回收站 / 恢复入口与文案已接线（面板 / 恢复框 / 分页加载更多）
    const workspaceAllSource = workspaceSources.map(file => readFileSync(file, 'utf8')).join('\n')
    for (const writeApi of ['filesRestore', 'filesAudit', 'filesTrash']) {
      expect(workspaceAllSource, `工作区应接入 #1316 API ${writeApi}`).toContain(writeApi)
    }
    for (const label of ['恢复', '操作记录', '回收站', '版本快照', '已恢复', '已清理', '可恢复', '加载更多']) {
      expect(workspaceAllSource, `工作区应包含 #1316 文案「${label}」`).toContain(label)
    }
    for (const selector of [
      'strategy-file-action-audit',
      'strategy-file-action-trash',
      'strategy-file-audit-panel',
      'strategy-file-audit-more',
      'strategy-file-audit-retry',
      'strategy-file-trash-panel',
      'strategy-file-trash-restore',
      'strategy-file-trash-retry',
      'strategy-file-restore-dialog',
      'strategy-file-restore-target',
      'strategy-file-restore-submit',
      'strategy-file-restore-cancel',
    ]) {
      expect(workspaceAllSource, `工作区应包含稳定入口 ${selector}`).toContain(selector)
    }

    // #1315 写操作 API 与稳定入口必须落在工作区 / 预览（文件管理 UI 已接线）
    const workspaceSource = readFileSync(join(strategyDir, 'StrategyFileWorkspace.vue'), 'utf8')
    for (const writeApi of ['filesUpload', 'filesCreate', 'filesRename', 'filesDelete', 'filesDownload']) {
      expect(workspaceSource, `工作区应接入 #1315 API ${writeApi}`).toContain(writeApi)
    }
    expect(workspaceSource, '工作区不得再接入已退役的 filesMove').not.toContain('filesMove')
    for (const retiredMove of [
      '/files/move',
      'strategy-file-move-dialog',
      'strategy-file-move-target',
      'strategy-file-move-submit',
      'strategy-file-move-cancel',
    ]) {
      expect(workspaceSource, `工作区不得再提供跨目录移动入口 ${retiredMove}`).not.toContain(retiredMove)
    }
    for (const label of ['上传', '删除', '新建', '重命名', '下载']) {
      expect(workspaceSource, `工作区应包含文件管理文案「${label}」`).toContain(label)
    }
    for (const selector of [
      'strategy-file-action-new-file',
      'strategy-file-action-new-dir',
      'strategy-file-action-upload',
      'strategy-file-row-more',
      'strategy-file-rename-dialog',
      'strategy-file-rename-input',
      'strategy-file-rename-submit',
      'strategy-file-rename-cancel',
      'strategy-file-rename-location',
      'strategy-file-confirm-dialog',
      'strategy-file-confirm-ok',
      'strategy-file-confirm-cancel',
      'strategy-file-confirm-message',
      'strategy-file-operation-error',
      'MoreMenu',
    ]) {
      expect(workspaceSource, `工作区应包含稳定入口 ${selector}`).toContain(selector)
    }
    for (const retired of ['strategy-file-tree__op', 'strategy-file-row-move', 'strategy-file-row-replace', 'replace-input']) {
      expect(workspaceSource, `工作区应移除退役类 / 入口 ${retired}`).not.toContain(retired)
    }
    // #1381：工具栏图标组 / 更多菜单 / 拖入与粘贴 / 批量冲突对话框入口均已接线；废弃样式类已移除
    for (const selector of [
      'strategy-file-toolbar',
      'strategy-file-action-more',
      'strategy-file-conflict-dialog',
      'strategy-file-conflict-title',
      'strategy-file-conflict-list',
      'strategy-file-conflict-item',
      'strategy-file-conflict-replace',
      'strategy-file-conflict-cancel',
      'strategy-file-drop-hint',
    ]) {
      expect(workspaceSource, `工作区应包含 #1381 稳定入口 ${selector}`).toContain(selector)
    }
    expect(workspaceSource).toContain("window.addEventListener('paste'")
    expect(workspaceSource).toContain("window.removeEventListener('paste'")
    expect(workspaceSource).not.toContain('strategy-file-workspace__title')
    expect(workspaceSource).not.toContain('strategy-file-workspace__actions')
    const previewWriteSource = readFileSync(join(strategyDir, 'StrategyFilePreview.vue'), 'utf8')
    expect(previewWriteSource).toContain('confirmation_required')
    expect(previewWriteSource).toContain('confirm: true')
    expect(previewWriteSource).toContain('strategy-file-save-confirm-dialog')
    expect(previewWriteSource).toContain('strategy-file-save-confirm-ok')
    expect(previewWriteSource).toContain('strategy-file-save-confirm-cancel')
  })
})

describe('StrategyFileWorkspace · 多标签 dirty / 未保存确认 / 独立保存（#1314）', () => {
  function setEditablePaths(paths: string[]): void {
    vi.mocked(strategiesApi.filesStat).mockImplementation(async (_id, path) => ({
      ...makeStat({ name: baseName(path), path }),
      editable: paths.includes(path),
    }))
    vi.mocked(strategiesApi.filesContent).mockImplementation(async (_id, opts) => {
      if (opts.path === 'config.json') {
        return makeContent({ content: '{"a":1}\n', etag: 'etag-config-1' })
      }
      return makeContent({ content: 'print(1)\n', etag: 'etag-strategy-1' })
    })
  }

  const fileRow = (w: VueWrapper, path: string) => (
    w.find(`[data-test="strategy-file-tree-file"][data-entry-path="${path}"]`)
  )
  const panel = (w: VueWrapper, key: string) => (
    w.find(`[data-test="strategy-file-tab-panel"][data-tab-key="${key}"]`)
  )
  const tab = (w: VueWrapper, key: string) => (
    w.find(`[data-test="strategy-file-tab"][data-tab-key="${key}"]`)
  )
  const dirtyDot = (w: VueWrapper, key: string) => (
    w.find(`[data-test="strategy-file-tab-dirty"][data-tab-key="${key}"]`)
  )
  interface EditorStubVm {
    $emit: (event: 'update:modelValue', value: string) => void
  }
  interface EditorStub {
    exists: () => boolean
    props: (name: string) => unknown
    vm: EditorStubVm
  }
  function editorInPanel(w: VueWrapper, key: string): EditorStub {
    const editor = panel(w, key).findComponent({ name: 'StrategyConfigEditor' }) as unknown as EditorStub
    expect(editor.exists(), `面板 ${key} 未找到编辑器`).toBe(true)
    return editor
  }

  it('多标签独立 dirty 与保存：切换 dirty 需确认（取消不切 / 确认保留草稿与 dirty）；保存各自更新并只清自己的 dirty', async () => {
    setEditablePaths(['strategy.py', 'config.json'])
    vi.mocked(strategiesApi.filesSaveContent).mockImplementation(async (_id, body) => ({
      ok: true as const,
      etag: body.path === 'config.json' ? 'etag-config-2' : 'etag-strategy-2',
    }))
    const w = mountWorkspace()
    await settle()
    await fileRow(w, 'strategy.py').trigger('click')
    await settle()
    await fileRow(w, 'config.json').trigger('click')
    await settle()
    expect(w.findAll('[data-test="strategy-file-tab-dirty"]')).toHaveLength(0)

    await tab(w, 'path:strategy.py').trigger('click')
    await settle()
    const strategyEditor = editorInPanel(w, 'path:strategy.py')
    expect(strategyEditor.props('modelValue')).toBe('print(1)\n')
    strategyEditor.vm.$emit('update:modelValue', 'print(2)\n')
    await settle()
    expect(dirtyDot(w, 'path:strategy.py').exists()).toBe(true)
    expect(dirtyDot(w, 'path:config.json').exists()).toBe(false)

    // 从 dirty 活动 tab 切到另一标签：确认；取消不切换
    await tab(w, 'path:config.json').trigger('click')
    await settle()
    let dialog = w.find('[data-test="strategy-file-unsaved-dialog"]')
    expect(dialog.exists()).toBe(true)
    expect(dialog.attributes('role')).toBe('dialog')
    expect(dialog.attributes('aria-modal')).toBe('true')
    expect(dialog.attributes('aria-labelledby')).toBe('strategy-file-unsaved-title')
    expect(dialog.text()).toContain('strategy.py')
    expect(dialog.find('[data-test="strategy-file-unsaved-confirm"]').exists()).toBe(true)
    expect(dialog.find('[data-test="strategy-file-unsaved-cancel"]').exists()).toBe(true)
    // 对话框按钮键盘可聚焦（默认聚焦取消按钮）
    expect(document.activeElement).toBe(dialog.find('[data-test="strategy-file-unsaved-cancel"]').element)
    // 同一时刻最多一个确认：对话框打开时其它切换 / 关闭不叠加
    expect(w.findAll('[data-test="strategy-file-unsaved-dialog"]')).toHaveLength(1)
    await w.find('[data-test="strategy-file-tab-close"][data-tab-key="path:config.json"]').trigger('click')
    await settle()
    expect(w.findAll('[data-test="strategy-file-unsaved-dialog"]')).toHaveLength(1)
    expect(w.findAll('[data-test="strategy-file-tab"]')).toHaveLength(2)
    await dialog.find('[data-test="strategy-file-unsaved-cancel"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-unsaved-dialog"]').exists()).toBe(false)
    expect(tab(w, 'path:strategy.py').attributes('aria-selected')).toBe('true')
    expect(editorInPanel(w, 'path:strategy.py').props('modelValue')).toBe('print(2)\n')

    // 再次切换并确认：切换成功，原 tab 草稿与 dirty 保留
    await tab(w, 'path:config.json').trigger('click')
    await settle()
    dialog = w.find('[data-test="strategy-file-unsaved-dialog"]')
    expect(dialog.exists()).toBe(true)
    await dialog.find('[data-test="strategy-file-unsaved-confirm"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-unsaved-dialog"]').exists()).toBe(false)
    expect(tab(w, 'path:config.json').attributes('aria-selected')).toBe('true')
    expect(dirtyDot(w, 'path:strategy.py').exists()).toBe(true)
    expect(editorInPanel(w, 'path:strategy.py').props('modelValue')).toBe('print(2)\n')

    // 编辑 config tab：两个 tab 同时 dirty，彼此独立
    const configEditor = editorInPanel(w, 'path:config.json')
    configEditor.vm.$emit('update:modelValue', '{"a":2}\n')
    await settle()
    expect(dirtyDot(w, 'path:config.json').exists()).toBe(true)
    expect(w.findAll('[data-test="strategy-file-tab-dirty"]')).toHaveLength(2)

    // 保存 config：仅 clear config dirty，strategy 仍 dirty 且草稿保留
    await panel(w, 'path:config.json').find('[data-test="strategy-file-save"]').trigger('click')
    await settle()
    expect(strategiesApi.filesSaveContent).toHaveBeenLastCalledWith('stg_alpha', {
      path: 'config.json', content: '{"a":2}\n', etag: 'etag-config-1',
    })
    expect(dirtyDot(w, 'path:config.json').exists()).toBe(false)
    expect(dirtyDot(w, 'path:strategy.py').exists()).toBe(true)
    expect(panel(w, 'path:config.json').find('[data-test="strategy-file-save-success"]').exists()).toBe(true)

    // 切回 strategy（活动 config 已干净，无需确认）；保存 strategy 用其独立 etag
    await tab(w, 'path:strategy.py').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-unsaved-dialog"]').exists()).toBe(false)
    expect(tab(w, 'path:strategy.py').attributes('aria-selected')).toBe('true')
    expect(editorInPanel(w, 'path:strategy.py').props('modelValue')).toBe('print(2)\n')
    await panel(w, 'path:strategy.py').find('[data-test="strategy-file-save"]').trigger('click')
    await settle()
    expect(strategiesApi.filesSaveContent).toHaveBeenLastCalledWith('stg_alpha', {
      path: 'strategy.py', content: 'print(2)\n', etag: 'etag-strategy-1',
    })
    expect(w.findAll('[data-test="strategy-file-tab-dirty"]')).toHaveLength(0)
    expect(panel(w, 'path:strategy.py').find('[data-test="strategy-file-save-success"]').exists()).toBe(true)
    expect(strategiesApi.filesSaveContent).toHaveBeenCalledTimes(2)
  })

  it('从 dirty 活动 tab 打开新文件（树 / 快捷入口）：取消不新建；确认新建并保留原草稿与 dirty', async () => {
    setEditablePaths(['strategy.py', 'config.json'])
    const w = mountWorkspace()
    await settle()
    await fileRow(w, 'strategy.py').trigger('click')
    await settle()
    const editor = editorInPanel(w, 'path:strategy.py')
    editor.vm.$emit('update:modelValue', 'print(9)\n')
    await settle()

    await fileRow(w, 'config.json').trigger('click')
    await settle()
    let dialog = w.find('[data-test="strategy-file-unsaved-dialog"]')
    expect(dialog.exists()).toBe(true)
    expect(dialog.text()).toContain('strategy.py')
    expect(w.findAll('[data-test="strategy-file-tab"]')).toHaveLength(1)
    expect(tab(w, 'path:config.json').exists()).toBe(false)
    await dialog.find('[data-test="strategy-file-unsaved-cancel"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-unsaved-dialog"]').exists()).toBe(false)
    expect(w.findAll('[data-test="strategy-file-tab"]')).toHaveLength(1)
    expect(editorInPanel(w, 'path:strategy.py').props('modelValue')).toBe('print(9)\n')
    expect(dirtyDot(w, 'path:strategy.py').exists()).toBe(true)

    await fileRow(w, 'config.json').trigger('click')
    await settle()
    dialog = w.find('[data-test="strategy-file-unsaved-dialog"]')
    expect(dialog.exists()).toBe(true)
    await dialog.find('[data-test="strategy-file-unsaved-confirm"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-unsaved-dialog"]').exists()).toBe(false)
    expect(w.findAll('[data-test="strategy-file-tab"]')).toHaveLength(2)
    expect(tab(w, 'path:config.json').attributes('aria-selected')).toBe('true')
    expect(editorInPanel(w, 'path:strategy.py').props('modelValue')).toBe('print(9)\n')
    expect(dirtyDot(w, 'path:strategy.py').exists()).toBe(true)
    expect(strategiesApi.filesSaveContent).not.toHaveBeenCalled()
  })

  it('关闭 dirty tab：取消保留；确认丢弃草稿关闭；关闭活动 dirty 后自动选中相邻标签（不再二次确认）', async () => {
    setEditablePaths(['strategy.py', 'config.json'])
    const w = mountWorkspace()
    await settle()
    await fileRow(w, 'strategy.py').trigger('click')
    await settle()
    editorInPanel(w, 'path:strategy.py').vm.$emit('update:modelValue', 'print(9)\n')
    await settle()
    await fileRow(w, 'config.json').trigger('click')
    await settle()
    // 打开新 tab 的确认（strategy 仍 dirty）
    let dialog = w.find('[data-test="strategy-file-unsaved-dialog"]')
    expect(dialog.exists()).toBe(true)
    await dialog.find('[data-test="strategy-file-unsaved-confirm"]').trigger('click')
    await settle()
    editorInPanel(w, 'path:config.json').vm.$emit('update:modelValue', '{"a":9}\n')
    await settle()
    expect(w.findAll('[data-test="strategy-file-tab-dirty"]')).toHaveLength(2)

    // 关闭活动 dirty tab：取消保留
    await w.find('[data-test="strategy-file-tab-close"][data-tab-key="path:config.json"]').trigger('click')
    await settle()
    dialog = w.find('[data-test="strategy-file-unsaved-dialog"]')
    expect(dialog.exists()).toBe(true)
    expect(dialog.text()).toContain('config.json')
    await dialog.find('[data-test="strategy-file-unsaved-cancel"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-unsaved-dialog"]').exists()).toBe(false)
    expect(w.findAll('[data-test="strategy-file-tab"]')).toHaveLength(2)
    expect(tab(w, 'path:config.json').attributes('aria-selected')).toBe('true')
    expect(editorInPanel(w, 'path:config.json').props('modelValue')).toBe('{"a":9}\n')
    expect(dirtyDot(w, 'path:config.json').exists()).toBe(true)

    // 再次关闭并确认：丢弃草稿关闭，自动选中相邻 strategy（即使它 dirty 也不再确认）
    await w.find('[data-test="strategy-file-tab-close"][data-tab-key="path:config.json"]').trigger('click')
    await settle()
    dialog = w.find('[data-test="strategy-file-unsaved-dialog"]')
    await dialog.find('[data-test="strategy-file-unsaved-confirm"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-unsaved-dialog"]').exists()).toBe(false)
    expect(w.findAll('[data-test="strategy-file-tab"]')).toHaveLength(1)
    expect(tab(w, 'path:strategy.py').attributes('aria-selected')).toBe('true')
    expect(dirtyDot(w, 'path:strategy.py').exists()).toBe(true)
    expect(editorInPanel(w, 'path:strategy.py').props('modelValue')).toBe('print(9)\n')

    // 重新打开 config：从 dirty 活动 tab 打开需确认；确认后新 tab 加载服务器内容
    await fileRow(w, 'config.json').trigger('click')
    await settle()
    dialog = w.find('[data-test="strategy-file-unsaved-dialog"]')
    expect(dialog.exists()).toBe(true)
    await dialog.find('[data-test="strategy-file-unsaved-confirm"]').trigger('click')
    await settle()
    const configEditor = editorInPanel(w, 'path:config.json')
    expect(configEditor.props('modelValue')).toBe('{"a":1}\n')
    configEditor.vm.$emit('update:modelValue', '{"a":11}\n')
    await settle()
    expect(w.findAll('[data-test="strategy-file-tab-dirty"]')).toHaveLength(2)

    // 关闭非活动 dirty tab（strategy）：同样需要确认，确认后 config 保持活动与 dirty
    await w.find('[data-test="strategy-file-tab-close"][data-tab-key="path:strategy.py"]').trigger('click')
    await settle()
    dialog = w.find('[data-test="strategy-file-unsaved-dialog"]')
    expect(dialog.exists()).toBe(true)
    expect(dialog.text()).toContain('strategy.py')
    await dialog.find('[data-test="strategy-file-unsaved-confirm"]').trigger('click')
    await settle()
    expect(w.findAll('[data-test="strategy-file-tab"]').map(t => t.attributes('data-tab-key')))
      .toEqual(['path:config.json'])
    expect(tab(w, 'path:config.json').attributes('aria-selected')).toBe('true')
    expect(editorInPanel(w, 'path:config.json').props('modelValue')).toBe('{"a":11}\n')
    expect(dirtyDot(w, 'path:config.json').exists()).toBe(true)

    // 关闭最后一个活动 dirty tab：确认后回到空态占位
    await w.find('[data-test="strategy-file-tab-close"][data-tab-key="path:config.json"]').trigger('click')
    await settle()
    dialog = w.find('[data-test="strategy-file-unsaved-dialog"]')
    await dialog.find('[data-test="strategy-file-unsaved-confirm"]').trigger('click')
    await settle()
    expect(w.findAll('[data-test="strategy-file-tab"]')).toHaveLength(0)
    expect(w.find('[data-test="strategy-file-empty"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-unsaved-dialog"]').exists()).toBe(false)
    expect(strategiesApi.filesSaveContent).not.toHaveBeenCalled()
  })

  it('未保存确认对话框：role=dialog + aria-modal + labelledby；Esc 取消并保持当前标签与草稿', async () => {
    setEditablePaths(['strategy.py', 'config.json'])
    const w = mountWorkspace()
    await settle()
    await fileRow(w, 'strategy.py').trigger('click')
    await settle()
    await fileRow(w, 'config.json').trigger('click')
    await settle()
    await tab(w, 'path:strategy.py').trigger('click')
    await settle()
    editorInPanel(w, 'path:strategy.py').vm.$emit('update:modelValue', 'print(3)\n')
    await settle()
    await tab(w, 'path:config.json').trigger('click')
    await settle()
    const dialog = w.find('[data-test="strategy-file-unsaved-dialog"]')
    expect(dialog.exists()).toBe(true)
    expect(dialog.attributes('role')).toBe('dialog')
    expect(dialog.attributes('aria-modal')).toBe('true')
    expect(dialog.attributes('aria-labelledby')).toBe('strategy-file-unsaved-title')
    expect(w.find('#strategy-file-unsaved-title').exists()).toBe(true)
    // Esc 由最上层浮层响应：取消确认，不切换标签、不丢草稿
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))
    await settle()
    expect(w.find('[data-test="strategy-file-unsaved-dialog"]').exists()).toBe(false)
    expect(tab(w, 'path:strategy.py').attributes('aria-selected')).toBe('true')
    expect(editorInPanel(w, 'path:strategy.py').props('modelValue')).toBe('print(3)\n')
  })

  it('非 dirty 直接切换 / 关闭 / 打开新文件不弹确认', async () => {
    setEditablePaths(['strategy.py', 'config.json'])
    const w = mountWorkspace()
    await settle()
    await fileRow(w, 'strategy.py').trigger('click')
    await settle()
    await fileRow(w, 'config.json').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-unsaved-dialog"]').exists()).toBe(false)
    await tab(w, 'path:strategy.py').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-unsaved-dialog"]').exists()).toBe(false)
    await w.find('[data-test="strategy-file-tab-close"][data-tab-key="path:strategy.py"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-unsaved-dialog"]').exists()).toBe(false)
    expect(w.findAll('[data-test="strategy-file-tab"]')).toHaveLength(1)
  })
})

describe('StrategyFileWorkspace · 文件管理（#1315，契约 rest §2.14 / §4）', () => {
  const confirmDialog = (w: VueWrapper) => w.find('[data-test="strategy-file-confirm-dialog"]')
  const conflictDialog = (w: VueWrapper) => w.find('[data-test="strategy-file-conflict-dialog"]')
  const operationError = (w: VueWrapper) => w.find('[data-test="strategy-file-operation-error"]')

  function installTreeState(state: StrategyWorkspaceState): void {
    vi.mocked(strategiesApi.files).mockImplementation(async (_id, opts) => {
      const path = opts?.path ?? ''
      const showHidden = opts?.showHidden === true
      if (path === '') return listResp('', rootEntries(showHidden), { state })
      if (path === 'docs') {
        return listResp('docs', [
          entry({ name: 'guide.md', path: 'docs/guide.md', size: 600, mtime: '2026-12-19T09:00:00Z' }),
          dir('nested', 'docs/nested'),
        ], { state })
      }
      if (path === 'docs/nested') {
        return listResp('docs/nested', [
          entry({ name: 'deep.txt', path: 'docs/nested/deep.txt', size: 5, mtime: '2026-12-19T10:00:00Z' }),
        ], { state })
      }
      return listResp(path, [], { state })
    })
  }

  async function chooseFile(
    w: VueWrapper,
    testId: string,
    file: File,
    entryPath?: string,
  ): Promise<void> {
    const selector = entryPath
      ? `[data-test="${testId}"][data-entry-path="${entryPath}"]`
      : `[data-test="${testId}"]`
    const input = w.find(selector)
    expect(input.exists(), selector).toBe(true)
    Object.defineProperty(input.element, 'files', { value: [file], configurable: true })
    await input.trigger('change')
    await settle()
  }

  function inputValue(w: VueWrapper, testId: string): string {
    return (w.find(`[data-test="${testId}"]`).element as HTMLInputElement).value
  }

  function clickTest(w: VueWrapper, testId: string): Promise<void> {
    return w.find(`[data-test="${testId}"]`).trigger('click')
  }

  async function openCreateDialog(w: VueWrapper, action: 'new-file' | 'new-dir'): Promise<void> {
    await clickTest(w, `strategy-file-action-${action}`)
    await settle()
    expect(w.find('[data-test="strategy-file-create-dialog"]').exists()).toBe(true)
  }

  it('只读态新建文件：对话框 role/aria、placeholder=name，提交 filesCreate 后 reload 并关闭', async () => {
    const w = mountWorkspace()
    await settle()
    await openCreateDialog(w, 'new-file')
    const dialog = w.find('[data-test="strategy-file-create-dialog"]')
    expect(dialog.attributes('role')).toBe('dialog')
    expect(dialog.attributes('aria-modal')).toBe('true')
    expect(dialog.attributes('aria-labelledby')).toBe('strategy-file-create-title')
    expect(w.find('#strategy-file-create-title').exists()).toBe(true)
    const input = w.find('[data-test="strategy-file-create-input"]')
    expect(input.attributes('placeholder')).toBe('name')

    await input.setValue('notes.txt')
    vi.mocked(strategiesApi.filesCreate).mockResolvedValueOnce({ ok: true, path: 'notes.txt' })
    await clickTest(w, 'strategy-file-create-submit')
    await settle()
    expect(strategiesApi.filesCreate).toHaveBeenCalledWith('stg_alpha', {
      path: 'notes.txt',
      kind: 'file',
    })
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(strategiesApi.files).toHaveBeenLastCalledWith('stg_alpha', { path: '', showHidden: false })
    expect(w.find('[data-test="strategy-file-create-dialog"]').exists()).toBe(false)
    expect(operationError(w).exists()).toBe(false)
  })

  it('只读态新建目录：placeholder=dir/name、kind=directory；取消不调用 API', async () => {
    const w = mountWorkspace()
    await settle()
    await openCreateDialog(w, 'new-dir')
    expect(w.find('[data-test="strategy-file-create-input"]').attributes('placeholder')).toBe('dir/name')
    await clickTest(w, 'strategy-file-create-cancel')
    await settle()
    expect(w.find('[data-test="strategy-file-create-dialog"]').exists()).toBe(false)
    expect(strategiesApi.filesCreate).not.toHaveBeenCalled()

    await openCreateDialog(w, 'new-dir')
    await w.find('[data-test="strategy-file-create-input"]').setValue('notes/sub')
    vi.mocked(strategiesApi.filesCreate).mockResolvedValueOnce({ ok: true, path: 'notes/sub' })
    await clickTest(w, 'strategy-file-create-submit')
    await settle()
    expect(strategiesApi.filesCreate).toHaveBeenCalledWith('stg_alpha', {
      path: 'notes/sub',
      kind: 'directory',
    })
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(w.find('[data-test="strategy-file-create-dialog"]').exists()).toBe(false)
  })

  it('新建失败：可读错误（不破坏当前树、不 reload），修正成功后清错误', async () => {
    const w = mountWorkspace()
    await settle()
    const before = visibleEntryNames(w)
    await openCreateDialog(w, 'new-file')
    await w.find('[data-test="strategy-file-create-input"]').setValue('notes.txt')
    vi.mocked(strategiesApi.filesCreate).mockRejectedValueOnce(
      new ApiError(409, { error: 'file exists', code: 'file_exists' }),
    )
    await clickTest(w, 'strategy-file-create-submit')
    await settle()
    const error = operationError(w)
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('目标已存在')
    expect(error.text()).not.toContain('file_exists')
    expect(visibleEntryNames(w)).toEqual(before)
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)
    expect(w.find('[data-test="strategy-file-create-dialog"]').exists()).toBe(true)

    await w.find('[data-test="strategy-file-create-input"]').setValue('notes2.txt')
    vi.mocked(strategiesApi.filesCreate).mockResolvedValueOnce({ ok: true, path: 'notes2.txt' })
    await clickTest(w, 'strategy-file-create-submit')
    await settle()
    expect(strategiesApi.filesCreate).toHaveBeenLastCalledWith('stg_alpha', {
      path: 'notes2.txt',
      kind: 'file',
    })
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(operationError(w).exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-create-dialog"]').exists()).toBe(false)
  })

  it('只读态上传新目标：选文件默认目标为文件名、可编辑；filesUpload 传原始 File 且 confirm=false；成功后 reload', async () => {
    const w = mountWorkspace()
    await settle()
    await clickTest(w, 'strategy-file-action-upload')
    await settle()
    const dialog = w.find('[data-test="strategy-file-upload-dialog"]')
    expect(dialog.exists()).toBe(true)
    expect(dialog.attributes('role')).toBe('dialog')
    expect(dialog.attributes('aria-modal')).toBe('true')
    expect(dialog.attributes('aria-labelledby')).toBe('strategy-file-upload-title')
    expect(w.find('#strategy-file-upload-title').exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-upload-input"]').attributes('type')).toBe('file')

    const file = new File(['hello upload'], 'upload-new.txt', { type: 'text/plain' })
    await chooseFile(w, 'strategy-file-upload-input', file)
    expect(inputValue(w, 'strategy-file-upload-target')).toBe('upload-new.txt')
    vi.mocked(strategiesApi.filesUpload).mockResolvedValueOnce({ ok: true, replaced: false })
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    expect(strategiesApi.filesUpload).toHaveBeenCalledWith('stg_alpha', 'upload-new.txt', file, false)
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(false)
    expect(operationError(w).exists()).toBe(false)

    // 目标路径可编辑：按用户输入的根相对路径上传
    await clickTest(w, 'strategy-file-action-upload')
    await settle()
    const file2 = new File(['nested'], 'hello.txt', { type: 'text/plain' })
    await chooseFile(w, 'strategy-file-upload-input', file2)
    await w.find('[data-test="strategy-file-upload-target"]').setValue('docs/hello.txt')
    vi.mocked(strategiesApi.filesUpload).mockResolvedValueOnce({ ok: true, replaced: false })
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    expect(strategiesApi.filesUpload).toHaveBeenLastCalledWith('stg_alpha', 'docs/hello.txt', file2, false)
    expect(strategiesApi.files).toHaveBeenCalledTimes(3)
  })

  it('只读态上传到已存在目标：提示只读不可覆盖，不提交覆盖、不弹确认，树不变', async () => {
    const w = mountWorkspace()
    await settle()
    const before = visibleEntryNames(w)
    await clickTest(w, 'strategy-file-action-upload')
    await settle()
    await chooseFile(w, 'strategy-file-upload-input', new File(['log override'], 'app.log'))
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    expect(confirmDialog(w).exists()).toBe(false)
    const error = operationError(w)
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('只读')
    expect(error.text()).not.toContain('strategy_read_only')
    expect(visibleEntryNames(w)).toEqual(before)
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)
  })

  it('可写态行菜单矩阵：文件行 = 重命名 / 下载 / 删除，目录行 = 重命名 / 删除（无下载）；无独立移动 / 替换按钮；文本仍进编辑器、入口 exe 不进', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    // 无独立移动 / 替换 / 每行删除文字按钮，也无行内替换 file input
    expect(w.findAll('[data-test="strategy-file-row-move"]')).toHaveLength(0)
    expect(w.findAll('[data-test="strategy-file-row-replace"]')).toHaveLength(0)
    expect(w.findAll('[data-test="strategy-file-replace-input"]')).toHaveLength(0)
    expect(w.findAll('[data-test="strategy-file-row-delete"]')).toHaveLength(0)

    for (const path of ['strategy.py', 'config.json', 'README.md', 'app.log', 'native_exe']) {
      await openRowMenu(w, path)
      expect(w.findAll('[role="menu"] [role="menuitem"]').map(el => el.attributes('data-test')), path)
        .toEqual(['more-menu-item-rename', 'more-menu-item-download', 'more-menu-item-delete'])
      for (const key of ['rename', 'download', 'delete']) {
        expect(w.find(`[data-test="more-menu-item-${key}"]`).attributes('disabled'), `${path}/${key}`)
          .toBeUndefined()
      }
      expect(w.find('[data-test="more-menu-item-delete"]').classes()).toContain('ds-menu__item--danger')
      expect(w.find('[data-test="more-menu-item-delete"]').attributes('title')).toContain(path)
    }
    // 目录行 = 重命名 / 删除，不提供下载项
    await openRowMenu(w, 'docs')
    expect(w.findAll('[role="menu"] [role="menuitem"]').map(el => el.attributes('data-test')))
      .toEqual(['more-menu-item-rename', 'more-menu-item-delete'])
    expect(w.find('[data-test="more-menu-item-download"]').exists()).toBe(false)
    expect(w.find('[data-test="more-menu-item-rename"]').attributes('disabled')).toBeUndefined()
    expect(w.find('[data-test="more-menu-item-delete"]').attributes('disabled')).toBeUndefined()
    await closeRowMenu(w)

    // 文本文件在可写态（服务端 editable=true）仍打开编辑器
    vi.mocked(strategiesApi.filesStat).mockResolvedValueOnce(makeStat({
      name: 'README.md', path: 'README.md', editable: true,
    }))
    await w.find('[data-test="strategy-file-tree-file"][data-entry-path="README.md"]').trigger('click')
    await settle()
    expect(w.find(
      '[data-test="strategy-file-tab-panel"][data-tab-key="path:README.md"] [data-test="strategy-config-editor"]',
    ).exists()).toBe(true)

    // 入口 exe：二进制视图 + 只读原因，不挂编辑器 / 只读编辑器
    await w.find('[data-test="strategy-file-tree-file"][data-entry-path="native_exe"]').trigger('click')
    await settle()
    const exePanel = w.find('[data-test="strategy-file-tab-panel"][data-tab-key="path:native_exe"]')
    expect(exePanel.find('[data-test="strategy-file-binary-notice"]').exists()).toBe(true)
    expect(exePanel.find('[data-test="strategy-config-editor"]').exists()).toBe(false)
    expect(exePanel.find('[data-test="strategy-code-viewer"]').exists()).toBe(false)
    expect(exePanel.find('textarea').exists()).toBe(false)
    expect(exePanel.find('[contenteditable="true"]').exists()).toBe(false)
    expect(exePanel.find('[data-test="strategy-file-meta-readonly-reason"]').text()).toBe('入口可执行文件')
  })

  it('可写态上传覆盖入口 exe：先弹冲突对话框，替换后强确认（入口可执行文件 + 权限位），取消不提交，确认后 filesUpload(..., confirm=true)', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    await clickTest(w, 'strategy-file-action-upload')
    await settle()
    const file = new File(['new exe bytes'], 'native_exe')
    await chooseFile(w, 'strategy-file-upload-input', file)
    expect(inputValue(w, 'strategy-file-upload-target')).toBe('native_exe')
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    const conflict = conflictDialog(w)
    expect(conflict.exists()).toBe(true)
    expect(conflict.attributes('role')).toBe('dialog')
    expect(conflict.attributes('aria-modal')).toBe('true')
    expect(w.find('[data-test="strategy-file-conflict-item"]').attributes('data-conflict-path')).toBe('native_exe')
    expect(w.find('[data-test="strategy-file-conflict-item"]').text()).toContain('受保护')
    expect(confirmDialog(w).exists()).toBe(false)
    // 取消冲突框：回到底层上传对话框，输入与已选文件保留，不提交
    await clickTest(w, 'strategy-file-conflict-cancel')
    await settle()
    expect(conflictDialog(w).exists()).toBe(false)
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(true)
    expect(inputValue(w, 'strategy-file-upload-target')).toBe('native_exe')
    // 再提交 → 冲突框 [替换] → 强确认框（入口可执行文件 + 权限位）
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    expect(conflictDialog(w).exists()).toBe(true)
    await clickTest(w, 'strategy-file-conflict-replace')
    await settle()
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    const dialog = confirmDialog(w)
    expect(dialog.exists()).toBe(true)
    expect(dialog.attributes('role')).toBe('dialog')
    expect(dialog.attributes('aria-modal')).toBe('true')
    expect(dialog.attributes('aria-labelledby')).toBe('strategy-file-confirm-title')
    expect(w.find('#strategy-file-confirm-title').exists()).toBe(true)
    const message = w.find('[data-test="strategy-file-confirm-message"]').text()
    expect(message).toContain('入口可执行文件')
    expect(message).toContain('权限位')
    expect(operationError(w).exists()).toBe(false)

    await clickTest(w, 'strategy-file-confirm-cancel')
    await settle()
    expect(confirmDialog(w).exists()).toBe(false)
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(true)

    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    expect(conflictDialog(w).exists()).toBe(true)
    await clickTest(w, 'strategy-file-conflict-replace')
    await settle()
    expect(confirmDialog(w).exists()).toBe(true)
    vi.mocked(strategiesApi.filesUpload).mockResolvedValueOnce({ ok: true, replaced: true, etag: 'etag-exe-2' })
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(strategiesApi.filesUpload).toHaveBeenCalledWith('stg_alpha', 'native_exe', file, true)
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(confirmDialog(w).exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(false)
    expect(operationError(w).exists()).toBe(false)
  })

  it('可写态上传新目标不先确认；服务端 409 confirmation_required 时弹强确认并带 confirm 重试', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    await clickTest(w, 'strategy-file-action-upload')
    await settle()
    const file = new File(['fresh'], 'fresh.txt')
    await chooseFile(w, 'strategy-file-upload-input', file)
    let rejectUpload!: (reason?: unknown) => void
    vi.mocked(strategiesApi.filesUpload).mockReturnValueOnce(
      new Promise((_resolve, reject) => { rejectUpload = reject }),
    )
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    expect(confirmDialog(w).exists()).toBe(false)
    expect(strategiesApi.filesUpload).toHaveBeenCalledWith('stg_alpha', 'fresh.txt', file, false)
    rejectUpload(new ApiError(409, { error: 'confirmation required', code: 'confirmation_required' }))
    await settle()
    expect(confirmDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-confirm-message"]').text()).toContain('受保护')
    expect(operationError(w).exists()).toBe(false)
    vi.mocked(strategiesApi.filesUpload).mockResolvedValueOnce({ ok: true, replaced: true })
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(strategiesApi.filesUpload).toHaveBeenLastCalledWith('stg_alpha', 'fresh.txt', file, true)
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(confirmDialog(w).exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(false)
  })

  it('可写态上传覆盖日志 / 已登记 / 普通文件：先冲突对话框，受保护项替换后强确认，普通文件替换直接上传（每行「替换」按钮已移除）', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    const uploadWith = async (file: File): Promise<void> => {
      await clickTest(w, 'strategy-file-action-upload')
      await settle()
      await chooseFile(w, 'strategy-file-upload-input', file)
      await clickTest(w, 'strategy-file-upload-submit')
      await settle()
    }
    const logFile = new File(['log'], 'app.log')
    await uploadWith(logFile)
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    expect(conflictDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-conflict-item"]').text()).toContain('受保护')
    await clickTest(w, 'strategy-file-conflict-replace')
    await settle()
    expect(confirmDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-confirm-message"]').text()).toContain('日志')
    vi.mocked(strategiesApi.filesUpload).mockResolvedValueOnce({ ok: true, replaced: true })
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(strategiesApi.filesUpload).toHaveBeenCalledWith('stg_alpha', 'app.log', logFile, true)
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(false)

    const configFile = new File(['{}'], 'config.json')
    await uploadWith(configFile)
    expect(strategiesApi.filesUpload).toHaveBeenCalledTimes(1)
    expect(conflictDialog(w).exists()).toBe(true)
    await clickTest(w, 'strategy-file-conflict-replace')
    await settle()
    expect(confirmDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-confirm-message"]').text()).toContain('已登记')
    await clickTest(w, 'strategy-file-confirm-cancel')
    await settle()
    expect(strategiesApi.filesUpload).toHaveBeenCalledTimes(1)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(true)
    await clickTest(w, 'strategy-file-upload-cancel')
    await settle()

    const plainFile = new File(['readme'], 'README.md')
    await uploadWith(plainFile)
    expect(strategiesApi.filesUpload).toHaveBeenCalledTimes(1)
    expect(conflictDialog(w).exists()).toBe(true)
    vi.mocked(strategiesApi.filesUpload).mockResolvedValueOnce({ ok: true, replaced: true })
    await clickTest(w, 'strategy-file-conflict-replace')
    await settle()
    expect(conflictDialog(w).exists()).toBe(false)
    expect(confirmDialog(w).exists()).toBe(false)
    expect(strategiesApi.filesUpload).toHaveBeenLastCalledWith('stg_alpha', 'README.md', plainFile, true)
    expect(strategiesApi.files).toHaveBeenCalledTimes(3)
  })

  it('行菜单删除先确认并说明进回收站、可恢复；exe / 日志 / 已登记文件 / 目录保留具体后果，取消不删除', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    const expectMessage = async (path: string, parts: string[]): Promise<void> => {
      await clickRowMenuItem(w, path, 'delete')
      const dialog = confirmDialog(w)
      expect(dialog.exists(), path).toBe(true)
      expect(dialog.attributes('role'), path).toBe('dialog')
      expect(dialog.attributes('aria-modal'), path).toBe('true')
      expect(dialog.attributes('aria-labelledby'), path).toBe('strategy-file-confirm-title')
      const message = w.find('[data-test="strategy-file-confirm-message"]').text()
      for (const part of parts) {
        expect(message, `${path} 删除提示应包含「${part}」`).toContain(part)
      }
      await clickTest(w, 'strategy-file-confirm-cancel')
      await settle()
      expect(confirmDialog(w).exists(), path).toBe(false)
      expect(strategiesApi.filesDelete, path).not.toHaveBeenCalled()
    }
    await expectMessage('native_exe', ['入口可执行文件', '回收站', '可恢复'])
    await expectMessage('app.log', ['日志', '回收站', '可恢复'])
    await expectMessage('config.json', ['已登记', '回收站', '可恢复'])
    await expectMessage('docs', ['递归删除', '回收站', '可恢复'])
    await expectMessage('README.md', ['README.md', '回收站', '可恢复'])
  })

  it('删除确认：受保护目标带 confirm=true、普通目标不带；成功后 reload 并关闭精确与目录前缀受影响标签', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    await w.find('[data-test="strategy-file-tree-file"][data-entry-path="native_exe"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-tab"][data-tab-key="path:native_exe"]').exists()).toBe(true)
    await clickRowMenuItem(w, 'native_exe', 'delete')
    expect(confirmDialog(w).exists()).toBe(true)
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(strategiesApi.filesDelete).toHaveBeenCalledWith('stg_alpha', { path: 'native_exe', confirm: true })
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(w.find('[data-test="strategy-file-tab"][data-tab-key="path:native_exe"]').exists()).toBe(false)
    expect(confirmDialog(w).exists()).toBe(false)
    expect(operationError(w).exists()).toBe(false)

    await w.find('[data-test="strategy-file-tree-dir"][data-entry-path="docs"]').trigger('click')
    await settle()
    await w.find('[data-test="strategy-file-tree-file"][data-entry-path="docs/guide.md"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-tab"][data-tab-key="path:docs/guide.md"]').exists()).toBe(true)
    await clickRowMenuItem(w, 'docs', 'delete')
    expect(confirmDialog(w).exists()).toBe(true)
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(strategiesApi.filesDelete).toHaveBeenLastCalledWith('stg_alpha', { path: 'docs' })
    expect(w.find('[data-test="strategy-file-tab"][data-tab-key="path:docs/guide.md"]').exists()).toBe(false)
    expect(w.findAll('[data-test="strategy-file-tab"]')).toHaveLength(0)
  })

  it('删除受保护目录：目录本身是登记目录或目录内含未标 registered 的 .log 子项时首轮即带 confirm=true', async () => {
    vi.mocked(strategiesApi.files).mockImplementation(async (_id, opts) => {
      const path = opts?.path ?? ''
      if (path === '') {
        return listResp('', [
          dir('logs_root', 'logs_root', { registered: true }),
          dir('docs', 'docs'),
        ], { state: 'writable' })
      }
      if (path === 'docs') {
        return listResp('docs', [
          entry({ name: 'old.log', path: 'docs/old.log', size: 10, is_log: true }),
        ], { state: 'writable' })
      }
      return listResp(path, [], { state: 'writable' })
    })
    const w = mountWorkspace()
    await settle()
    // 目录本身是登记目录（registered=true）：删除首轮带 confirm:true
    await clickRowMenuItem(w, 'logs_root', 'delete')
    expect(confirmDialog(w).exists()).toBe(true)
    vi.mocked(strategiesApi.filesDelete).mockResolvedValueOnce({ ok: true })
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(strategiesApi.filesDelete).toHaveBeenCalledWith('stg_alpha', { path: 'logs_root', confirm: true })
    // 目录内含未标 registered 的 .log 子项：同样首轮带 confirm:true
    await w.find('[data-test="strategy-file-tree-dir"][data-entry-path="docs"]').trigger('click')
    await settle()
    await clickRowMenuItem(w, 'docs', 'delete')
    expect(confirmDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-confirm-message"]').text()).toContain('目录内含受保护项')
    vi.mocked(strategiesApi.filesDelete).mockResolvedValueOnce({ ok: true })
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(strategiesApi.filesDelete).toHaveBeenLastCalledWith('stg_alpha', { path: 'docs', confirm: true })
  })

  it('删除失败：保持树不变、不 reload，显示可读错误（不暴露机器码）', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    const before = visibleEntryNames(w)
    await clickRowMenuItem(w, 'README.md', 'delete')
    expect(confirmDialog(w).exists()).toBe(true)
    vi.mocked(strategiesApi.filesDelete).mockRejectedValueOnce(
      new ApiError(409, { error: 'file busy', code: 'file_busy' }),
    )
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(strategiesApi.filesDelete).toHaveBeenCalledWith('stg_alpha', { path: 'README.md' })
    const error = operationError(w)
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('文件正被其他操作占用')
    expect(error.text()).not.toContain('file_busy')
    expect(visibleEntryNames(w)).toEqual(before)
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)
    expect(confirmDialog(w).exists()).toBe(false)
  })

  it('删除未在本地识别的受保护目标：服务端 409 confirmation_required 弹强确认并带 confirm:true 重试', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    await clickRowMenuItem(w, 'README.md', 'delete')
    expect(confirmDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-confirm-message"]').text()).toContain('回收站')
    vi.mocked(strategiesApi.filesDelete).mockRejectedValueOnce(
      new ApiError(409, { error: 'confirmation required', code: 'confirmation_required' }),
    )
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(strategiesApi.filesDelete).toHaveBeenCalledTimes(1)
    expect(strategiesApi.filesDelete).toHaveBeenNthCalledWith(1, 'stg_alpha', { path: 'README.md' })
    expect(confirmDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-confirm-message"]').text()).toContain('受保护')
    vi.mocked(strategiesApi.filesDelete).mockResolvedValueOnce({ ok: true })
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(strategiesApi.filesDelete).toHaveBeenCalledTimes(2)
    expect(strategiesApi.filesDelete).toHaveBeenNthCalledWith(2, 'stg_alpha', {
      path: 'README.md',
      confirm: true,
    })
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(confirmDialog(w).exists()).toBe(false)
    expect(operationError(w).exists()).toBe(false)
  })

  it('可写态重命名普通文件：对话框只含文件名输入（默认当前 basename、显示只读当前路径），本地空/分隔符/./.. 校验；成功后 reload 并关闭旧路径标签', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    await clickRowMenuItem(w, 'README.md', 'rename')
    const dialog = w.find('[data-test="strategy-file-rename-dialog"]')
    expect(dialog.exists()).toBe(true)
    expect(dialog.attributes('role')).toBe('dialog')
    expect(dialog.attributes('aria-modal')).toBe('true')
    expect(dialog.attributes('aria-labelledby')).toBe('strategy-file-rename-title')
    expect(w.find('#strategy-file-rename-title').exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-rename-title"]').text()).toContain('重命名')
    // 只改文件名：对话框内只有一个输入框（无目录输入），当前路径只读展示
    expect(dialog.findAll('input')).toHaveLength(1)
    expect(inputValue(w, 'strategy-file-rename-input')).toBe('README.md')
    expect(w.find('[data-test="strategy-file-rename-location"]').text()).toContain('README.md')
    expect(w.find('[data-test="strategy-file-rename-location"]').text()).toContain('同目录')

    const input = w.find('[data-test="strategy-file-rename-input"]')
    const invalid: Array<[string, string]> = [
      ['', '请输入文件名'],
      ['dir/README.md', '目录分隔符'],
      ['dir\\README.md', '目录分隔符'],
      ['.', '文件名不能为'],
      ['..', '文件名不能为'],
    ]
    for (const [bad, expected] of invalid) {
      await input.setValue(bad)
      await clickTest(w, 'strategy-file-rename-submit')
      await settle()
      expect(operationError(w).exists(), bad).toBe(true)
      expect(operationError(w).text(), bad).toContain(expected)
      expect(strategiesApi.filesRename, bad).not.toHaveBeenCalled()
      expect(w.find('[data-test="strategy-file-rename-dialog"]').exists(), bad).toBe(true)
    }
    await clickTest(w, 'strategy-file-rename-cancel')
    await settle()
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(false)
    expect(strategiesApi.filesRename).not.toHaveBeenCalled()

    await w.find('[data-test="strategy-file-tree-file"][data-entry-path="README.md"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-tab"][data-tab-key="path:README.md"]').exists()).toBe(true)
    await clickRowMenuItem(w, 'README.md', 'rename')
    await w.find('[data-test="strategy-file-rename-input"]').setValue('README_v2.md')
    vi.mocked(strategiesApi.filesRename).mockResolvedValueOnce({ ok: true, path: 'README_v2.md' })
    await clickTest(w, 'strategy-file-rename-submit')
    await settle()
    expect(strategiesApi.filesRename).toHaveBeenCalledTimes(1)
    expect(strategiesApi.filesRename).toHaveBeenCalledWith('stg_alpha', {
      path: 'README.md',
      name: 'README_v2.md',
    })
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-tab"][data-tab-key="path:README.md"]').exists()).toBe(false)
    expect(operationError(w).exists()).toBe(false)
  })

  it('可写态重命名目录：同目录生效、成功后 reload 并关闭旧目录前缀下的标签', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    await w.find('[data-test="strategy-file-tree-dir"][data-entry-path="docs"]').trigger('click')
    await settle()
    await w.find('[data-test="strategy-file-tree-file"][data-entry-path="docs/guide.md"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-tab"][data-tab-key="path:docs/guide.md"]').exists()).toBe(true)
    await clickRowMenuItem(w, 'docs', 'rename')
    expect(inputValue(w, 'strategy-file-rename-input')).toBe('docs')
    await w.find('[data-test="strategy-file-rename-input"]').setValue('docs2')
    vi.mocked(strategiesApi.filesRename).mockResolvedValueOnce({ ok: true, path: 'docs2' })
    await clickTest(w, 'strategy-file-rename-submit')
    await settle()
    expect(strategiesApi.filesRename).toHaveBeenCalledWith('stg_alpha', { path: 'docs', name: 'docs2' })
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-tab"][data-tab-key="path:docs/guide.md"]').exists()).toBe(false)
    const rootCalls = vi.mocked(strategiesApi.files).mock.calls.filter(call => (call[1]?.path ?? '') === '')
    expect(rootCalls.length).toBe(2)
  })

  it('重命名受保护源先强确认；未在本地识别的受保护目标由服务端 409 确认流程处理', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    // 入口 exe 源
    await clickRowMenuItem(w, 'native_exe', 'rename')
    await w.find('[data-test="strategy-file-rename-input"]').setValue('native_exe.bak')
    await clickTest(w, 'strategy-file-rename-submit')
    await settle()
    expect(confirmDialog(w).exists()).toBe(true)
    expect(strategiesApi.filesRename).not.toHaveBeenCalled()
    let message = w.find('[data-test="strategy-file-confirm-message"]').text()
    expect(message).toContain('入口可执行文件')
    expect(message).toContain('权限')
    await clickTest(w, 'strategy-file-confirm-cancel')
    await settle()
    expect(confirmDialog(w).exists()).toBe(false)
    expect(strategiesApi.filesRename).not.toHaveBeenCalled()
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(true)

    await clickTest(w, 'strategy-file-rename-submit')
    await settle()
    vi.mocked(strategiesApi.filesRename).mockResolvedValueOnce({
      ok: true, path: 'native_exe.bak',
    })
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(strategiesApi.filesRename).toHaveBeenCalledWith('stg_alpha', {
      path: 'native_exe',
      name: 'native_exe.bak',
      confirm: true,
    })
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(false)

    // 已登记源
    await clickRowMenuItem(w, 'config.json', 'rename')
    await w.find('[data-test="strategy-file-rename-input"]').setValue('config_new.json')
    await clickTest(w, 'strategy-file-rename-submit')
    await settle()
    expect(confirmDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-confirm-message"]').text()).toContain('已登记')
    await clickTest(w, 'strategy-file-confirm-cancel')
    await settle()
    await clickTest(w, 'strategy-file-rename-cancel')
    await settle()

    // 未本地识别的受保护目标（.log 规则）：首次提交不带 confirm，服务端 409 后强确认并带 confirm 重试
    await clickRowMenuItem(w, 'README.md', 'rename')
    await w.find('[data-test="strategy-file-rename-input"]').setValue('custom.log')
    vi.mocked(strategiesApi.filesRename).mockRejectedValueOnce(
      new ApiError(409, { error: 'confirmation required', code: 'confirmation_required' }),
    )
    await clickTest(w, 'strategy-file-rename-submit')
    await settle()
    expect(strategiesApi.filesRename).toHaveBeenCalledTimes(2)
    expect(strategiesApi.filesRename).toHaveBeenNthCalledWith(2, 'stg_alpha', {
      path: 'README.md',
      name: 'custom.log',
    })
    expect(confirmDialog(w).exists()).toBe(true)
    message = w.find('[data-test="strategy-file-confirm-message"]').text()
    expect(message).toContain('受保护')
    vi.mocked(strategiesApi.filesRename).mockResolvedValueOnce({
      ok: true, path: 'custom.log',
    })
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(strategiesApi.filesRename).toHaveBeenCalledTimes(3)
    expect(strategiesApi.filesRename).toHaveBeenNthCalledWith(3, 'stg_alpha', {
      path: 'README.md',
      name: 'custom.log',
      confirm: true,
    })
    expect(strategiesApi.files).toHaveBeenCalledTimes(3)
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(false)
    expect(confirmDialog(w).exists()).toBe(false)
  })

  it('重命名服务端 409 confirmation_required：弹强确认并带 confirm 重试，取消保留重命名对话框，成功后 reload', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    await clickRowMenuItem(w, 'README.md', 'rename')
    await w.find('[data-test="strategy-file-rename-input"]').setValue('notes.md')
    vi.mocked(strategiesApi.filesRename).mockRejectedValueOnce(
      new ApiError(409, { error: 'confirmation required', code: 'confirmation_required' }),
    )
    await clickTest(w, 'strategy-file-rename-submit')
    await settle()
    expect(strategiesApi.filesRename).toHaveBeenCalledTimes(1)
    expect(strategiesApi.filesRename).toHaveBeenNthCalledWith(1, 'stg_alpha', {
      path: 'README.md',
      name: 'notes.md',
    })
    expect(confirmDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-confirm-message"]').text()).toContain('受保护')
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(false)
    await clickTest(w, 'strategy-file-confirm-cancel')
    await settle()
    expect(confirmDialog(w).exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(true)
    expect(inputValue(w, 'strategy-file-rename-input')).toBe('notes.md')
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)

    vi.mocked(strategiesApi.filesRename).mockRejectedValueOnce(
      new ApiError(409, { error: 'confirmation required', code: 'confirmation_required' }),
    )
    await clickTest(w, 'strategy-file-rename-submit')
    await settle()
    expect(strategiesApi.filesRename).toHaveBeenCalledTimes(2)
    expect(strategiesApi.filesRename).toHaveBeenNthCalledWith(2, 'stg_alpha', {
      path: 'README.md',
      name: 'notes.md',
    })
    expect(confirmDialog(w).exists()).toBe(true)
    vi.mocked(strategiesApi.filesRename).mockResolvedValueOnce({ ok: true, path: 'notes.md' })
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(strategiesApi.filesRename).toHaveBeenCalledTimes(3)
    expect(strategiesApi.filesRename).toHaveBeenNthCalledWith(3, 'stg_alpha', {
      path: 'README.md',
      name: 'notes.md',
      confirm: true,
    })
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(confirmDialog(w).exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(false)
    expect(operationError(w).exists()).toBe(false)
  })

  it('重命名失败：409 file_exists 显示可读错误、树不变、不 reload、对话框保留', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    const before = visibleEntryNames(w)
    await clickRowMenuItem(w, 'README.md', 'rename')
    await w.find('[data-test="strategy-file-rename-input"]').setValue('strategy.py')
    vi.mocked(strategiesApi.filesRename).mockRejectedValueOnce(
      new ApiError(409, { error: 'file exists', code: 'file_exists' }),
    )
    await clickTest(w, 'strategy-file-rename-submit')
    await settle()
    expect(strategiesApi.filesRename).toHaveBeenCalledWith('stg_alpha', {
      path: 'README.md',
      name: 'strategy.py',
    })
    expect(confirmDialog(w).exists()).toBe(false)
    const error = operationError(w)
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('目标已存在')
    expect(error.text()).not.toContain('file_exists')
    expect(visibleEntryNames(w)).toEqual(before)
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(true)
  })

  it('行聚焦按 F2 打开重命名（文件与目录）；非行焦点 / 其他按键不触发也不抢键', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    // 非行焦点（document 全局）按 F2 不打开：F2 不是全局快捷键
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'F2', bubbles: true }))
    await settle()
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(false)

    const fileRow = w.find('[data-test="strategy-file-tree-file"][data-entry-path="README.md"]')
    const enterEvent = new KeyboardEvent('keydown', { key: 'Enter', bubbles: true, cancelable: true })
    fileRow.element.dispatchEvent(enterEvent)
    await settle()
    expect(enterEvent.defaultPrevented).toBe(false)
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(false)

    ;(fileRow.element as HTMLElement).focus()
    await fileRow.trigger('keydown', { key: 'F2' })
    await settle()
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(true)
    expect(inputValue(w, 'strategy-file-rename-input')).toBe('README.md')
    expect(w.findAll('[data-test="strategy-file-rename-dialog"]')).toHaveLength(1)
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))
    await settle()
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(false)
    expect(document.activeElement).toBe(fileRow.element)

    const dirRow = w.find('[data-test="strategy-file-tree-dir"][data-entry-path="docs"]')
    ;(dirRow.element as HTMLElement).focus()
    await dirRow.trigger('keydown', { key: 'F2' })
    await settle()
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(true)
    expect(inputValue(w, 'strategy-file-rename-input')).toBe('docs')
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))
    await settle()
    expect(document.activeElement).toBe(dirRow.element)
  })

  it('行菜单下载：文件直接走 filesDownload + 触发浏览器保存、不打开标签；目录无下载项；失败显示可读错误', async () => {
    const w = mountWorkspace()
    await settle()
    await clickRowMenuItem(w, 'README.md', 'download')
    expect(strategiesApi.filesDownload).toHaveBeenCalledWith('stg_alpha', 'README.md')
    const downloaded = await vi.mocked(strategiesApi.filesDownload).mock.results[0].value
    expect(triggerStrategyFileDownload).toHaveBeenCalledWith(downloaded, 'README.md')
    expect(w.findAll('[data-test="strategy-file-tab"]')).toHaveLength(0)
    expect(operationError(w).exists()).toBe(false)

    await openRowMenu(w, 'docs')
    expect(w.findAll('[role="menu"] [role="menuitem"]').map(el => el.attributes('data-test')))
      .toEqual(['more-menu-item-rename', 'more-menu-item-delete'])
    await closeRowMenu(w)

    vi.mocked(strategiesApi.filesDownload).mockRejectedValueOnce(
      new ApiError(403, { error: 'file forbidden', code: 'file_forbidden' }),
    )
    await clickRowMenuItem(w, 'config.json', 'download')
    const error = operationError(w)
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('无权访问该文件')
    expect(error.text()).not.toContain('file_forbidden')
    expect(strategiesApi.filesDownload).toHaveBeenCalledTimes(2)
  })

  it('行菜单显形与触屏规则（样式规则文本）：hover 细指针 + focus-within 显形、hover:none 常显、coarse 44px', () => {
    const workspacePath = resolve(dirname(fileURLToPath(import.meta.url)), '..', 'StrategyFileWorkspace.vue')
    const source = readFileSync(workspacePath, 'utf8')
    expect(source).toMatch(
      /@media \(hover: hover\)\s*\{\s*\.strategy-file-tree__line:hover\s+\.strategy-file-tree__menu\s*\{[^}]*opacity:\s*1/,
    )
    expect(source).toMatch(
      /\.strategy-file-tree__line:focus-within\s+\.strategy-file-tree__menu\s*\{[^}]*opacity:\s*1/,
    )
    expect(source).toMatch(
      /@media \(hover: none\)\s*\{\s*\.strategy-file-tree__menu\s*\{[^}]*opacity:\s*1/,
    )
    expect(source).toMatch(
      /\.strategy-file-tree__line:hover\s+\.strategy-file-tree__menu\s*\{[^}]*pointer-events:\s*auto/,
    )
  })

  it('强确认对话框：role/aria-modal/aria-labelledby 与焦点管理（行菜单触发打开、初始聚焦取消、Tab 框内循环、Esc 取消并还原焦点到行菜单触发器）', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    const trigger = rowMenuTrigger(w, 'README.md').element as HTMLElement
    trigger.focus()
    expect(document.activeElement).toBe(trigger)
    await clickRowMenuItem(w, 'README.md', 'delete')
    const dialog = confirmDialog(w)
    expect(dialog.exists()).toBe(true)
    expect(dialog.attributes('role')).toBe('dialog')
    expect(dialog.attributes('aria-modal')).toBe('true')
    expect(dialog.attributes('aria-labelledby')).toBe('strategy-file-confirm-title')
    expect(w.find('#strategy-file-confirm-title').exists()).toBe(true)
    const okBtn = dialog.find('[data-test="strategy-file-confirm-ok"]')
    const cancelBtn = dialog.find('[data-test="strategy-file-confirm-cancel"]')
    expect(okBtn.exists()).toBe(true)
    expect(cancelBtn.exists()).toBe(true)
    expect(document.activeElement).toBe(cancelBtn.element)

    cancelBtn.element.dispatchEvent(new KeyboardEvent('keydown', { key: 'Tab', bubbles: true, cancelable: true }))
    await nextTick()
    expect(document.activeElement).toBe(okBtn.element)
    okBtn.element.dispatchEvent(
      new KeyboardEvent('keydown', { key: 'Tab', shiftKey: true, bubbles: true, cancelable: true }),
    )
    await nextTick()
    expect(document.activeElement).toBe(cancelBtn.element)

    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))
    await settle()
    expect(confirmDialog(w).exists()).toBe(false)
    expect(strategiesApi.filesDelete).not.toHaveBeenCalled()
    expect(document.activeElement).toBe(trigger)
  })

  it('上传失败（429 too_many_transfers / 413 file_too_large）：显示可读错误、树不变，随后成功清错误并 reload', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    const before = visibleEntryNames(w)
    await clickTest(w, 'strategy-file-action-upload')
    await settle()
    const file = new File(['big'], 'fresh.bin')
    await chooseFile(w, 'strategy-file-upload-input', file)
    vi.mocked(strategiesApi.filesUpload).mockRejectedValueOnce(
      new ApiError(429, { error: 'too many transfers', code: 'too_many_transfers' }),
    )
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    let error = operationError(w)
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('并发传输过多')
    expect(error.text()).not.toContain('too_many_transfers')
    expect(visibleEntryNames(w)).toEqual(before)
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(true)

    vi.mocked(strategiesApi.filesUpload).mockRejectedValueOnce(
      new ApiError(413, { error: 'file too large', code: 'file_too_large' }),
    )
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    error = operationError(w)
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('文件过大（超过 4 MiB）')
    expect(error.text()).not.toContain('file_too_large')
    expect(visibleEntryNames(w)).toEqual(before)
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)

    vi.mocked(strategiesApi.filesUpload).mockResolvedValueOnce({ ok: true, replaced: false })
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(operationError(w).exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(false)
  })

  it('路径越界 / 权限错误：invalid_path / file_forbidden 显示可读中文且不暴露机器码，树不变', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    const before = visibleEntryNames(w)
    await openCreateDialog(w, 'new-file')
    await w.find('[data-test="strategy-file-create-input"]').setValue('../escape')
    vi.mocked(strategiesApi.filesCreate).mockRejectedValueOnce(
      new ApiError(400, { error: 'invalid path', code: 'invalid_path' }),
    )
    await clickTest(w, 'strategy-file-create-submit')
    await settle()
    let error = operationError(w)
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('路径非法')
    expect(error.text()).not.toContain('invalid_path')
    expect(visibleEntryNames(w)).toEqual(before)
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)
    await clickTest(w, 'strategy-file-create-cancel')
    await settle()

    await clickTest(w, 'strategy-file-action-upload')
    await settle()
    await chooseFile(w, 'strategy-file-upload-input', new File(['x'], 'escape.txt'))
    await w.find('[data-test="strategy-file-upload-target"]').setValue('../escape.txt')
    vi.mocked(strategiesApi.filesUpload).mockRejectedValueOnce(
      new ApiError(403, { error: 'file forbidden', code: 'file_forbidden' }),
    )
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    expect(confirmDialog(w).exists()).toBe(false)
    error = operationError(w)
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('无权访问该文件')
    expect(error.text()).not.toContain('file_forbidden')
    expect(visibleEntryNames(w)).toEqual(before)
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)
  })

  it('模态互斥：新建文件打开后再点上传 / 行菜单重命名只保留一个 role=dialog[aria-modal]；Esc 关闭最顶层并还原焦点', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    const dialogCount = () => w.findAll('[role="dialog"][aria-modal="true"]').length
    const uploadBtn = w.find('[data-test="strategy-file-action-upload"]')
    const newFileBtn = w.find('[data-test="strategy-file-action-new-file"]')
    const uploadEl = uploadBtn.element as HTMLElement
    const newFileEl = newFileBtn.element as HTMLElement

    // 新建文件 → 再点上传：只渲染一个 modal，新建对话框关闭、上传对话框可见
    newFileEl.focus()
    await newFileBtn.trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-create-dialog"]').exists()).toBe(true)
    expect(dialogCount()).toBe(1)
    await w.find('[data-test="strategy-file-create-input"]').setValue('draft.txt')
    uploadEl.focus()
    await uploadBtn.trigger('click')
    await settle()
    expect(dialogCount()).toBe(1)
    expect(w.find('[data-test="strategy-file-create-dialog"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(true)
    // 上传对话框焦点移入目标输入框
    expect(document.activeElement).toBe(w.find('[data-test="strategy-file-upload-target"]').element)

    // Esc 关闭最顶层上传对话框并把焦点还回触发按钮
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))
    await settle()
    expect(dialogCount()).toBe(0)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(false)
    expect(document.activeElement).toBe(uploadBtn.element)

    // 新建文件 → 再点行菜单重命名：同样只保留一个 modal，重命名对话框可见且默认当前文件名
    newFileEl.focus()
    await newFileBtn.trigger('click')
    await settle()
    await w.find('[data-test="strategy-file-create-input"]').setValue('draft2.txt')
    const renameTriggerEl = rowMenuTrigger(w, 'README.md').element as HTMLElement
    renameTriggerEl.focus()
    await clickRowMenuItem(w, 'README.md', 'rename')
    expect(dialogCount()).toBe(1)
    expect(w.find('[data-test="strategy-file-create-dialog"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(true)
    expect(inputValue(w, 'strategy-file-rename-input')).toBe('README.md')
    expect(w.find('[data-test="strategy-file-rename-location"]').text()).toContain('README.md')
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))
    await settle()
    expect(dialogCount()).toBe(0)
    expect(w.find('[data-test="strategy-file-rename-dialog"]').exists()).toBe(false)
    expect(document.activeElement).toBe(renameTriggerEl)
  })

  it('冲突对话框叠在输入对话框上时只渲染冲突框（单一 aria-modal）；取消回到底层上传对话框保留输入与文件；受保护项替换后强确认再上传', async () => {
    installTreeState('writable')
    const w = mountWorkspace()
    await settle()
    const dialogCount = () => w.findAll('[role="dialog"][aria-modal="true"]').length
    await clickTest(w, 'strategy-file-action-upload')
    await settle()
    const file = new File(['log body'], 'app.log')
    await chooseFile(w, 'strategy-file-upload-input', file)
    expect(inputValue(w, 'strategy-file-upload-target')).toBe('app.log')
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    // 冲突框在输入对话框之上：底层输入对话框隐藏，只有冲突框一个 aria-modal
    expect(dialogCount()).toBe(1)
    expect(conflictDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(false)
    expect(confirmDialog(w).exists()).toBe(false)
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()

    // 取消冲突：回到底层上传对话框，输入值与已选文件都保留，焦点落回目标输入框
    await clickTest(w, 'strategy-file-conflict-cancel')
    await settle()
    expect(dialogCount()).toBe(1)
    expect(conflictDialog(w).exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(true)
    expect(inputValue(w, 'strategy-file-upload-target')).toBe('app.log')
    expect(document.activeElement).toBe(w.find('[data-test="strategy-file-upload-target"]').element)

    // 不重新选文件直接再次提交：冲突框 [替换] → 受保护强确认 → 取消仍保留上传对话框
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    expect(conflictDialog(w).exists()).toBe(true)
    await clickTest(w, 'strategy-file-conflict-replace')
    await settle()
    expect(dialogCount()).toBe(1)
    expect(confirmDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-confirm-message"]').text()).toContain('日志')
    await clickTest(w, 'strategy-file-confirm-cancel')
    await settle()
    expect(dialogCount()).toBe(1)
    expect(confirmDialog(w).exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(true)
    expect(inputValue(w, 'strategy-file-upload-target')).toBe('app.log')

    // 再次提交 → 冲突 [替换] → 强确认 [确认]：仍用保留的 File 带 confirm=true 上传
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    expect(conflictDialog(w).exists()).toBe(true)
    await clickTest(w, 'strategy-file-conflict-replace')
    await settle()
    expect(confirmDialog(w).exists()).toBe(true)
    vi.mocked(strategiesApi.filesUpload).mockResolvedValueOnce({ ok: true, replaced: true })
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(strategiesApi.filesUpload).toHaveBeenCalledWith('stg_alpha', 'app.log', file, true)
    expect(dialogCount()).toBe(0)
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
  })
})

describe('StrategyFileWorkspace · 操作记录 / 回收站 / 恢复（#1316，契约 rest §2.14 / §4）', () => {
  function auditItem(overrides: Partial<StrategyWorkspaceAuditItem> = {}): StrategyWorkspaceAuditItem {
    return {
      id: 1,
      ts: 1700000000000,
      actor: 'admin',
      action: 'save',
      path: 'a.py',
      size: 120,
      sha256: 'a'.repeat(64),
      result: 'ok',
      ...overrides,
    }
  }

  function trashItem(overrides: Partial<StrategyWorkspaceTrashItem> = {}): StrategyWorkspaceTrashItem {
    return {
      id: 1,
      kind: 'trash',
      original_path: 'README.md',
      size: 512,
      sha256: 'b'.repeat(64),
      actor: 'admin',
      action: 'delete',
      created_at: 1700000000000,
      expires_at: 1700003600000,
      state: 'active',
      ...overrides,
    }
  }

  function installWritableTree(): void {
    vi.mocked(strategiesApi.files).mockImplementation(async (_id, opts) => {
      const path = opts?.path ?? ''
      if (path === '') {
        return listResp('', rootEntries(opts?.showHidden === true), { state: 'writable' })
      }
      return listResp(path, [], { state: 'writable' })
    })
  }

  const auditPanel = (w: VueWrapper) => w.find('[data-test="strategy-file-audit-panel"]')
  const trashPanel = (w: VueWrapper) => w.find('[data-test="strategy-file-trash-panel"]')
  const restoreDialog = (w: VueWrapper) => w.find('[data-test="strategy-file-restore-dialog"]')
  const operationError = (w: VueWrapper) => w.find('[data-test="strategy-file-operation-error"]')
  const dialogCount = (w: VueWrapper) => w.findAll('[role="dialog"][aria-modal="true"]').length

  function clickTest(w: VueWrapper, testId: string): Promise<void> {
    return w.find(`[data-test="${testId}"]`).trigger('click')
  }

  async function chooseFile(w: VueWrapper, testId: string, file: File): Promise<void> {
    const input = w.find(`[data-test="${testId}"]`)
    expect(input.exists(), testId).toBe(true)
    Object.defineProperty(input.element, 'files', { value: [file], configurable: true })
    await input.trigger('change')
    await settle()
  }

  async function openAudit(w: VueWrapper): Promise<void> {
    const menu = await openToolbarMenu(w)
    await menu.find('[role="menuitem"][data-test="strategy-file-action-audit"]').trigger('click')
    await settle()
  }

  async function openTrash(w: VueWrapper): Promise<void> {
    const menu = await openToolbarMenu(w)
    await menu.find('[role="menuitem"][data-test="strategy-file-action-trash"]').trigger('click')
    await settle()
  }

  it('两态显示入口；打开操作记录调用 filesAudit 并渲染字段 / 失败原因；关闭后已打开标签状态不丢', async () => {
    const w = mountWorkspace()
    await settle()
    await w.find('[data-test="strategy-file-tree-file"][data-entry-path="strategy.py"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-tab"][data-tab-key="path:strategy.py"]').exists()).toBe(true)

    vi.mocked(strategiesApi.filesAudit).mockResolvedValueOnce({
      items: [
        auditItem({ id: 5, action: 'save', path: 'a.py', result: 'ok' }),
        auditItem({
          id: 4, action: 'delete', path: 'b.txt', size: null, sha256: null,
          result: 'failed', reason: 'file_exists',
        }),
      ],
      next_cursor: null,
    })
    await openAudit(w)
    expect(strategiesApi.filesAudit).toHaveBeenCalledWith('stg_alpha')
    expect(auditPanel(w).exists()).toBe(true)
    // #1381：入口收进工具栏更多菜单；面板打开后菜单项标注已打开
    const openedMenu = await openToolbarMenu(w)
    expect(openedMenu.find('[data-test="strategy-file-action-audit"]').text()).toContain('已打开')
    await w.find('[data-test="strategy-file-action-more"]').trigger('click')
    await settle()

    const rows = w.findAll('[data-test="strategy-file-audit-row"]')
    expect(rows).toHaveLength(2)
    expect(rows.map(row => row.attributes('data-audit-id'))).toEqual(['5', '4'])
    const firstRow = rows[0]
    expect(firstRow.find('[data-test="strategy-file-audit-time"]').text())
      .toMatch(/\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}/)
    expect(firstRow.find('[data-test="strategy-file-audit-action"]').text()).toBe('保存')
    expect(firstRow.find('[data-test="strategy-file-audit-action"]').attributes('data-action')).toBe('save')
    expect(firstRow.find('[data-test="strategy-file-audit-path"]').text()).toBe('a.py')
    expect(firstRow.find('[data-test="strategy-file-audit-actor"]').text()).toBe('admin')
    expect(firstRow.find('[data-test="strategy-file-audit-size"]').text()).toBe('120 B')
    const sha = firstRow.find('[data-test="strategy-file-audit-sha"]')
    expect(sha.text()).toContain('aaaa')
    expect(sha.attributes('title')).toBe('a'.repeat(64))
    expect(firstRow.find('[data-test="strategy-file-audit-result"]').text()).toBe('成功')
    expect(firstRow.find('[data-test="strategy-file-audit-result"]').attributes('data-result')).toBe('ok')
    expect(firstRow.find('[data-test="strategy-file-audit-reason"]').exists()).toBe(false)
    const secondRow = rows[1]
    expect(secondRow.find('[data-test="strategy-file-audit-size"]').text()).toBe('—')
    expect(secondRow.find('[data-test="strategy-file-audit-sha"]').text()).toBe('—')
    expect(secondRow.find('[data-test="strategy-file-audit-result"]').text()).toBe('失败')
    const reason = secondRow.find('[data-test="strategy-file-audit-reason"]')
    expect(reason.exists()).toBe(true)
    expect(reason.attributes('data-reason')).toBe('file_exists')
    expect(reason.text()).toBe('目标已存在')

    // 打开面板不破坏已打开标签；关闭面板回到标签预览
    expect(w.find('[data-test="strategy-file-tab"][data-tab-key="path:strategy.py"]').exists()).toBe(true)
    await clickTest(w, 'strategy-file-audit-close')
    await settle()
    expect(auditPanel(w).exists()).toBe(false)
    expect(w.find('.strategy-file-workspace__content').attributes('style') ?? '').not.toContain('display: none')
    expect(w.find('[data-test="strategy-file-tab"][data-tab-key="path:strategy.py"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-tree-file"][data-entry-path="strategy.py"]').exists()).toBe(true)

    // 可写态同样显示两个入口（工具栏更多菜单内）
    installWritableTree()
    const writable = mountWorkspace()
    await settle()
    expect(writable.find('[data-test="strategy-file-state"]').attributes('data-state')).toBe('writable')
    const writableMenu = await openToolbarMenu(writable)
    expect(writableMenu.find('[data-test="strategy-file-action-audit"]').exists()).toBe(true)
    expect(writableMenu.find('[data-test="strategy-file-action-trash"]').exists()).toBe(true)
  })

  it('操作记录分页：加载更多传 before_id，追加去重保持倒序；加载更多失败保留列表并可重试', async () => {
    const w = mountWorkspace()
    await settle()
    vi.mocked(strategiesApi.filesAudit).mockResolvedValueOnce({
      items: [auditItem({ id: 5 }), auditItem({ id: 4 })],
      next_cursor: '4',
    })
    await openAudit(w)
    expect(w.findAll('[data-test="strategy-file-audit-row"]')).toHaveLength(2)
    const more = w.find('[data-test="strategy-file-audit-more"]')
    expect(more.exists()).toBe(true)
    expect(more.text()).toContain('加载更多')

    vi.mocked(strategiesApi.filesAudit).mockRejectedValueOnce(
      new ApiError(403, { error: 'admin required', code: 'admin_required' }),
    )
    await more.trigger('click')
    await settle()
    expect(strategiesApi.filesAudit).toHaveBeenLastCalledWith('stg_alpha', { beforeId: '4' })
    expect(w.findAll('[data-test="strategy-file-audit-row"]')).toHaveLength(2)
    const moreError = w.find('[data-test="strategy-file-audit-more-error"]')
    expect(moreError.exists()).toBe(true)
    expect(moreError.text()).toContain('仅管理员可访问策略文件')
    expect(moreError.text()).not.toContain('admin_required')
    expect(w.find('[data-test="strategy-file-audit-more"]').exists()).toBe(true)

    vi.mocked(strategiesApi.filesAudit).mockResolvedValueOnce({
      items: [auditItem({ id: 4 }), auditItem({ id: 3 })],
      next_cursor: null,
    })
    await clickTest(w, 'strategy-file-audit-more')
    await settle()
    expect(strategiesApi.filesAudit).toHaveBeenLastCalledWith('stg_alpha', { beforeId: '4' })
    expect(w.findAll('[data-test="strategy-file-audit-row"]').map(row => row.attributes('data-audit-id')))
      .toEqual(['5', '4', '3'])
    expect(w.find('[data-test="strategy-file-audit-more"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-audit-more-error"]').exists()).toBe(false)
  })

  it('操作记录空态 / 加载失败可重试 / 刷新恢复', async () => {
    const w = mountWorkspace()
    await settle()
    vi.mocked(strategiesApi.filesAudit).mockResolvedValueOnce({ items: [], next_cursor: null })
    await openAudit(w)
    expect(w.find('[data-test="strategy-file-audit-empty"]').text()).toContain('暂无操作记录')
    expect(w.findAll('[data-test="strategy-file-audit-row"]')).toHaveLength(0)
    expect(w.find('[data-test="strategy-file-audit-more"]').exists()).toBe(false)

    vi.mocked(strategiesApi.filesAudit).mockRejectedValueOnce(
      new ApiError(403, { error: 'admin required', code: 'admin_required' }),
    )
    await clickTest(w, 'strategy-file-audit-refresh')
    await settle()
    const error = w.find('[data-test="strategy-file-audit-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('仅管理员可访问策略文件')
    expect(error.text()).not.toContain('admin_required')
    expect(w.find('[data-test="strategy-file-audit-retry"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-audit-empty"]').exists()).toBe(false)

    vi.mocked(strategiesApi.filesAudit).mockResolvedValueOnce({
      items: [auditItem({ id: 2 })],
      next_cursor: null,
    })
    await clickTest(w, 'strategy-file-audit-retry')
    await settle()
    expect(w.findAll('[data-test="strategy-file-audit-row"]')).toHaveLength(1)
    expect(w.find('[data-test="strategy-file-audit-error"]').exists()).toBe(false)
  })

  it('回收站面板渲染 kind / state / 字段（过期时间有则显示）；恢复成功刷新回收站并 reloadTree', async () => {
    const w = mountWorkspace()
    await settle()
    vi.mocked(strategiesApi.filesTrash).mockResolvedValueOnce({
      items: [
        trashItem({ id: 9, kind: 'trash', original_path: 'README.md', action: 'delete', state: 'active' }),
        trashItem({
          id: 8, kind: 'version', original_path: 'config.json', action: 'save',
          state: 'restored', expires_at: undefined,
        }),
        trashItem({
          id: 7, kind: 'trash', original_path: 'old.txt', action: 'delete',
          state: 'purged', expires_at: undefined,
        }),
      ],
    })
    await openTrash(w)
    expect(strategiesApi.filesTrash).toHaveBeenCalledWith('stg_alpha')
    expect(trashPanel(w).exists()).toBe(true)
    // #1381：入口收进工具栏更多菜单；面板打开后菜单项标注已打开
    const trashMenu = await openToolbarMenu(w)
    expect(trashMenu.find('[data-test="strategy-file-action-trash"]').text()).toContain('已打开')
    await w.find('[data-test="strategy-file-action-more"]').trigger('click')
    await settle()
    const rows = w.findAll('[data-test="strategy-file-trash-row"]')
    expect(rows.map(row => row.attributes('data-backup-id'))).toEqual(['9', '8', '7'])
    expect(rows.map(row => row.find('[data-test="strategy-file-trash-kind"]').text().trim()))
      .toEqual(['回收站', '版本快照', '回收站'])
    expect(rows.map(row => row.find('[data-test="strategy-file-trash-state"]').text().trim()))
      .toEqual(['可恢复', '已恢复', '已清理'])
    expect(rows[0].find('[data-test="strategy-file-trash-path"]').text()).toBe('README.md')
    expect(rows[0].find('[data-test="strategy-file-trash-actor"]').text()).toBe('admin')
    expect(rows[0].find('[data-test="strategy-file-trash-size"]').text()).toBe('512 B')
    expect(rows[0].find('[data-test="strategy-file-trash-action"]').text()).toBe('删除')
    const sha = rows[0].find('[data-test="strategy-file-trash-sha"]')
    expect(sha.text()).toContain('bbbb')
    expect(sha.attributes('title')).toBe('b'.repeat(64))
    expect(rows[0].find('[data-test="strategy-file-trash-created"]').text())
      .toMatch(/\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}/)
    expect(rows[0].find('[data-test="strategy-file-trash-expires"]').exists()).toBe(true)
    expect(rows[1].find('[data-test="strategy-file-trash-expires"]').exists()).toBe(false)
    expect(rows[2].find('[data-test="strategy-file-trash-expires"]').exists()).toBe(false)
    // 仅 active 条目有「恢复」按钮
    const restoreButtons = w.findAll('[data-test="strategy-file-trash-restore"]')
    expect(restoreButtons).toHaveLength(1)
    expect(restoreButtons[0].attributes('data-backup-id')).toBe('9')

    const trigger = restoreButtons[0].element as HTMLElement
    trigger.focus()
    await restoreButtons[0].trigger('click')
    await settle()
    const dialog = restoreDialog(w)
    expect(dialog.exists()).toBe(true)
    expect(dialog.attributes('role')).toBe('dialog')
    expect(dialog.attributes('aria-modal')).toBe('true')
    expect(dialog.attributes('aria-labelledby')).toBe('strategy-file-restore-title')
    expect(dialog.find('[data-test="strategy-file-restore-message"]').text()).toContain('README.md')
    const input = dialog.find('[data-test="strategy-file-restore-target"]')
    expect((input.element as HTMLInputElement).value).toBe('')
    expect(document.activeElement).toBe(input.element)
    expect(dialog.find('[data-test="strategy-file-restore-submit"]').text()).toContain('确认恢复')

    vi.mocked(strategiesApi.filesRestore).mockResolvedValueOnce({ ok: true, path: 'README.md' })
    await clickTest(w, 'strategy-file-restore-submit')
    await settle()
    expect(strategiesApi.filesRestore).toHaveBeenCalledWith('stg_alpha', { backup_id: 9 })
    expect(restoreDialog(w).exists()).toBe(false)
    expect(strategiesApi.filesTrash).toHaveBeenCalledTimes(2)
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(operationError(w).exists()).toBe(false)
  })

  it('恢复目标输入：非空 target 传 {backup_id, target}（trim）；409 file_exists 显示可读错误并保留对话框与输入', async () => {
    const w = mountWorkspace()
    await settle()
    vi.mocked(strategiesApi.filesTrash).mockResolvedValueOnce({ items: [trashItem({ id: 9 })] })
    await openTrash(w)
    await clickTest(w, 'strategy-file-trash-restore')
    await settle()
    const input = w.find('[data-test="strategy-file-restore-target"]')
    await input.setValue('config.json')
    vi.mocked(strategiesApi.filesRestore).mockRejectedValueOnce(
      new ApiError(409, { error: 'file exists', code: 'file_exists' }),
    )
    await clickTest(w, 'strategy-file-restore-submit')
    await settle()
    expect(strategiesApi.filesRestore).toHaveBeenCalledWith('stg_alpha', {
      backup_id: 9,
      target: 'config.json',
    })
    const error = operationError(w)
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('目标已存在')
    expect(error.text()).not.toContain('file_exists')
    expect(restoreDialog(w).exists()).toBe(true)
    expect((w.find('[data-test="strategy-file-restore-target"]').element as HTMLInputElement).value)
      .toBe('config.json')
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)
    expect(strategiesApi.filesTrash).toHaveBeenCalledTimes(1)

    await input.setValue(' backup/config.json ')
    vi.mocked(strategiesApi.filesRestore).mockResolvedValueOnce({
      ok: true,
      path: 'backup/config.json',
    })
    await clickTest(w, 'strategy-file-restore-submit')
    await settle()
    expect(strategiesApi.filesRestore).toHaveBeenLastCalledWith('stg_alpha', {
      backup_id: 9,
      target: 'backup/config.json',
    })
    expect(restoreDialog(w).exists()).toBe(false)
    expect(operationError(w).exists()).toBe(false)
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(strategiesApi.filesTrash).toHaveBeenCalledTimes(2)
  })

  it('恢复框取消 / Esc 关闭并还原焦点；与上传对话框单模态互斥', async () => {
    const w = mountWorkspace()
    await settle()
    vi.mocked(strategiesApi.filesTrash).mockResolvedValueOnce({ items: [trashItem({ id: 9 })] })
    await openTrash(w)
    const restoreBtn = () => w.find('[data-test="strategy-file-trash-restore"]')
    const trigger = restoreBtn().element as HTMLElement
    trigger.focus()
    await restoreBtn().trigger('click')
    await settle()
    await clickTest(w, 'strategy-file-restore-cancel')
    await settle()
    expect(restoreDialog(w).exists()).toBe(false)
    expect(strategiesApi.filesRestore).not.toHaveBeenCalled()
    expect(document.activeElement).toBe(trigger)

    await restoreBtn().trigger('click')
    await settle()
    expect(restoreDialog(w).exists()).toBe(true)
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))
    await settle()
    expect(restoreDialog(w).exists()).toBe(false)
    expect(document.activeElement).toBe(trigger)

    // 恢复框打开后点上传：单模态互斥，只保留上传对话框
    await restoreBtn().trigger('click')
    await settle()
    await clickTest(w, 'strategy-file-action-upload')
    await settle()
    expect(dialogCount(w)).toBe(1)
    expect(restoreDialog(w).exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(true)
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))
    await settle()
    expect(dialogCount(w)).toBe(0)
    expect(trashPanel(w).exists()).toBe(true)
  })

  it('只读态兜底：回收站恢复入口可见，提交遇 409 strategy_read_only 显示可读错误并保留对话框', async () => {
    const w = mountWorkspace()
    await settle()
    expect(w.find('[data-test="strategy-file-state"]').attributes('data-state')).toBe('read_only')
    vi.mocked(strategiesApi.filesTrash).mockResolvedValueOnce({ items: [trashItem({ id: 9 })] })
    await openTrash(w)
    const restoreBtn = w.find('[data-test="strategy-file-trash-restore"]')
    expect(restoreBtn.exists()).toBe(true)
    const restoreTrigger = restoreBtn.element as HTMLElement
    restoreTrigger.focus()
    await restoreBtn.trigger('click')
    await settle()
    vi.mocked(strategiesApi.filesRestore).mockRejectedValueOnce(
      new ApiError(409, { error: 'strategy read only', code: 'strategy_read_only' }),
    )
    await clickTest(w, 'strategy-file-restore-submit')
    await settle()
    expect(strategiesApi.filesRestore).toHaveBeenCalledWith('stg_alpha', { backup_id: 9 })
    const error = operationError(w)
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('只读')
    expect(error.text()).not.toContain('strategy_read_only')
    expect(restoreDialog(w).exists()).toBe(true)
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)
    expect(strategiesApi.filesTrash).toHaveBeenCalledTimes(1)
  })

  it('回收站空态与加载失败重试；刷新调用 filesTrash', async () => {
    const w = mountWorkspace()
    await settle()
    vi.mocked(strategiesApi.filesTrash).mockResolvedValueOnce({ items: [] })
    await openTrash(w)
    expect(w.find('[data-test="strategy-file-trash-empty"]').text()).toContain('暂无回收站或历史版本')
    expect(w.findAll('[data-test="strategy-file-trash-row"]')).toHaveLength(0)

    vi.mocked(strategiesApi.filesTrash).mockRejectedValueOnce(
      new ApiError(404, { error: 'strategy not found', code: 'strategy_not_found' }),
    )
    await clickTest(w, 'strategy-file-trash-refresh')
    await settle()
    const error = w.find('[data-test="strategy-file-trash-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('策略不存在')
    expect(error.text()).not.toContain('strategy_not_found')
    expect(w.find('[data-test="strategy-file-trash-retry"]').exists()).toBe(true)

    vi.mocked(strategiesApi.filesTrash).mockResolvedValueOnce({ items: [trashItem({ id: 9 })] })
    await clickTest(w, 'strategy-file-trash-retry')
    await settle()
    expect(w.findAll('[data-test="strategy-file-trash-row"]')).toHaveLength(1)
    expect(w.find('[data-test="strategy-file-trash-error"]').exists()).toBe(false)
  })

  it('上传成功后若操作记录面板已打开则刷新列表', async () => {
    const w = mountWorkspace()
    await settle()
    await openAudit(w)
    expect(strategiesApi.filesAudit).toHaveBeenCalledTimes(1)
    await clickTest(w, 'strategy-file-action-upload')
    await settle()
    const file = new File(['hello'], 'fresh.txt')
    await chooseFile(w, 'strategy-file-upload-input', file)
    vi.mocked(strategiesApi.filesAudit).mockResolvedValueOnce({
      items: [auditItem({ id: 11, action: 'upload', path: 'fresh.txt' })],
      next_cursor: null,
    })
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    expect(strategiesApi.filesUpload).toHaveBeenCalledWith('stg_alpha', 'fresh.txt', file, false)
    expect(strategiesApi.filesAudit).toHaveBeenCalledTimes(2)
    expect(auditPanel(w).exists()).toBe(true)
    expect(w.findAll('[data-test="strategy-file-audit-row"]')).toHaveLength(1)
  })

  it('保存成功后若操作记录面板已打开则刷新列表', async () => {
    installWritableTree()
    vi.mocked(strategiesApi.filesStat).mockImplementation(async (_id, path) => ({
      ...makeStat({ name: baseName(path), path }),
      editable: true,
    }))
    const w = mountWorkspace()
    await settle()
    await w.find('[data-test="strategy-file-tree-file"][data-entry-path="strategy.py"]').trigger('click')
    await settle()
    const panel = w.find('[data-test="strategy-file-tab-panel"][data-tab-key="path:strategy.py"]')
    interface EditorStubVm {
      $emit: (event: 'update:modelValue', value: string) => void
    }
    interface EditorStub {
      exists: () => boolean
      vm: EditorStubVm
    }
    const editor = panel.findComponent({ name: 'StrategyConfigEditor' }) as unknown as EditorStub
    expect(editor.exists()).toBe(true)
    editor.vm.$emit('update:modelValue', 'print(2)\n')
    await settle()
    await openAudit(w)
    expect(strategiesApi.filesAudit).toHaveBeenCalledTimes(1)
    vi.mocked(strategiesApi.filesAudit).mockResolvedValueOnce({
      items: [auditItem({ id: 12, action: 'save', path: 'strategy.py' })],
      next_cursor: null,
    })
    await w.find(
      '[data-test="strategy-file-tab-panel"][data-tab-key="path:strategy.py"] [data-test="strategy-file-save"]',
    ).trigger('click')
    await settle()
    expect(strategiesApi.filesSaveContent).toHaveBeenCalledWith('stg_alpha', {
      path: 'strategy.py',
      content: 'print(2)\n',
      etag: 'etag-1',
    })
    expect(strategiesApi.filesAudit).toHaveBeenCalledTimes(2)
    expect(auditPanel(w).exists()).toBe(true)
    expect(w.findAll('[data-test="strategy-file-audit-row"]')).toHaveLength(1)
  })

  it('删除成功后若回收站面板已打开则刷新列表', async () => {
    installWritableTree()
    const w = mountWorkspace()
    await settle()
    await openTrash(w)
    expect(strategiesApi.filesTrash).toHaveBeenCalledTimes(1)
    await clickRowMenuItem(w, 'README.md', 'delete')
    expect(w.find('[data-test="strategy-file-confirm-dialog"]').exists()).toBe(true)
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(strategiesApi.filesDelete).toHaveBeenCalledWith('stg_alpha', { path: 'README.md' })
    expect(strategiesApi.filesTrash).toHaveBeenCalledTimes(2)
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(trashPanel(w).exists()).toBe(true)
  })
})

describe('StrategyFileWorkspace · 工具栏移位与更多菜单（#1381）', () => {
  it('header 去重标题：保留 state 徽章与只读提示，右侧图标工具栏（新建文件 / 新建目录 / 上传）可访问名与图标；侧栏操作块移除', async () => {
    const w = mountWorkspace()
    await settle()
    const header = w.find('header.strategy-file-workspace__header')
    expect(header.exists()).toBe(true)
    expect(header.find('.strategy-file-workspace__title').exists()).toBe(false)
    expect(header.text()).not.toContain('策略文件 ·')
    expect(header.text()).not.toContain('stg_alpha')
    expect(header.find('[data-test="strategy-file-state"]').attributes('data-state')).toBe('read_only')
    expect(header.find('[data-test="strategy-file-readonly-notice"]').text()).toContain('只读')
    const toolbar = header.find('[data-test="strategy-file-toolbar"]')
    expect(toolbar.exists()).toBe(true)
    expect(toolbar.attributes('role')).toBe('toolbar')
    expect(toolbar.attributes('aria-label')).toBeTruthy()

    const expected: Array<[string, string, string]> = [
      ['strategy-file-action-new-file', '新建文件', 'AddFile'],
      ['strategy-file-action-new-dir', '新建目录', 'AddFolder'],
      ['strategy-file-action-upload', '上传', 'file-upload'],
    ]
    for (const [testId, label, icon] of expected) {
      const button = toolbar.find(`[data-test="${testId}"]`)
      expect(button.exists(), testId).toBe(true)
      expect(button.element.tagName, testId).toBe('BUTTON')
      expect(button.classes(), testId).toEqual(
        expect.arrayContaining(['ds-btn', 'ds-btn--secondary', 'ds-btn--icon', 'ds-btn--sm']),
      )
      expect(button.attributes('aria-label'), testId).toBe(label)
      expect(button.attributes('title'), testId).toBe(label)
      expect(button.text().trim(), testId).toBe('')
      expect(button.attributes('disabled'), testId).toBeUndefined()
      const iconEl = button.find('.icon')
      expect(iconEl.exists(), `${testId} icon`).toBe(true)
      expect(String(iconEl.attributes('style')), `${testId} icon`)
        .toContain(`/icons/builtin/${icon}.svg`)
    }
    // 侧栏操作块整块移除（不再有 5 个文字按钮）
    expect(w.find('.strategy-file-workspace__actions').exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-actions"]').exists()).toBe(false)
    expect(toolbar.findAll('button')).toHaveLength(4) // 3 图标按钮 + 更多菜单触发器

    // 样式：header 右侧对齐、toolbar 规则存在；废弃 title / actions 规则移除
    const here = dirname(fileURLToPath(import.meta.url))
    const source = readFileSync(resolve(here, '..', 'StrategyFileWorkspace.vue'), 'utf8')
    expect(source).toMatch(/\.strategy-file-workspace__header\s*\{[^}]*justify-content:\s*space-between/)
    expect(source).toMatch(/\.strategy-file-workspace__toolbar\s*\{/)
    expect(source).not.toMatch(/\.strategy-file-workspace__title\s*\{/)
    expect(source).not.toMatch(/\.strategy-file-workspace__actions\s*\{/)
  })

  it('工具栏更多菜单：操作记录 / 回收站 / 历史（图标与 data-test），选择后切换 / 关闭对应面板并标记已打开', async () => {
    const w = mountWorkspace()
    await settle()
    const trigger = w.find('[data-test="strategy-file-action-more"]')
    expect(trigger.exists()).toBe(true)
    expect(trigger.classes()).toContain('ds-btn--icon')
    expect(trigger.attributes('aria-label')).toBe('工作区更多操作')
    expect(trigger.attributes('aria-haspopup')).toBe('menu')

    const menu = await openToolbarMenu(w)
    expect(menu.attributes('aria-label')).toBe('工作区更多操作')
    const items = menu.findAll('[role="menuitem"]')
    expect(items.map(item => item.attributes('data-test'))).toEqual([
      'strategy-file-action-audit',
      'strategy-file-action-trash',
    ])
    expect(items[0].text()).toBe('操作记录')
    expect(items[1].text()).toBe('回收站 / 历史')
    expect(String(items[0].find('.icon').attributes('style'))).toContain('/icons/builtin/history.svg')
    expect(String(items[1].find('.icon').attributes('style'))).toContain('/icons/builtin/Delete.svg')

    // 打开操作记录
    await items[0].trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-audit-panel"]').exists()).toBe(true)
    expect(strategiesApi.filesAudit).toHaveBeenCalledWith('stg_alpha')
    expect(w.find('[role="menu"]').exists()).toBe(false)

    // 菜单项标记已打开；切到回收站
    const openedMenu = await openToolbarMenu(w)
    expect(openedMenu.find('[data-test="strategy-file-action-audit"]').text()).toContain('操作记录')
    expect(openedMenu.find('[data-test="strategy-file-action-audit"]').text()).toContain('已打开')
    expect(openedMenu.find('[data-test="strategy-file-action-trash"]').text()).toBe('回收站 / 历史')
    await openedMenu.find('[data-test="strategy-file-action-trash"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-trash-panel"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-audit-panel"]').exists()).toBe(false)
    expect(strategiesApi.filesTrash).toHaveBeenCalledWith('stg_alpha')

    // 再点回收站项：面板关闭
    const trashMenu = await openToolbarMenu(w)
    expect(trashMenu.find('[data-test="strategy-file-action-trash"]').text()).toContain('已打开')
    await trashMenu.find('[data-test="strategy-file-action-trash"]').trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-trash-panel"]').exists()).toBe(false)
    expect(w.find('[role="menu"]').exists()).toBe(false)
  })
})

describe('StrategyFileWorkspace · 拖入 / 粘贴上传与批量冲突（#1381）', () => {
  const workspaceRoot = (w: VueWrapper) => w.find('[data-test="strategy-file-workspace"]').element as HTMLElement
  const conflictDialog = (w: VueWrapper) => w.find('[data-test="strategy-file-conflict-dialog"]')
  const confirmDialog = (w: VueWrapper) => w.find('[data-test="strategy-file-confirm-dialog"]')
  const operationError = (w: VueWrapper) => w.find('[data-test="strategy-file-operation-error"]')

  it('拖入空白且无选中：多文件整批预检后顺序上传到根目录（confirm=false），reload 并清除拖入态', async () => {
    const w = mountWorkspace()
    await settle()
    const root = workspaceRoot(w)
    const first = new File(['one'], 'one.txt', { type: 'text/plain' })
    const second = new File(['two'], 'two.txt', { type: 'text/plain' })
    const over = dragEventWithFiles('dragover', [first, second], root)
    await settle()
    expect(over.defaultPrevented).toBe(true)
    expect(root.classList.contains('is-dragging')).toBe(true)
    const hint = w.find('[data-test="strategy-file-drop-hint"]')
    expect(hint.exists()).toBe(true)
    expect(hint.attributes('role')).toBe('status')
    expect(hint.text()).toContain('根目录')
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()

    const drop = dragEventWithFiles('drop', [first, second], root)
    await settle()
    expect(drop.defaultPrevented).toBe(true)
    expect(strategiesApi.files).toHaveBeenCalledWith('stg_alpha', { path: '', showHidden: true })
    expect(vi.mocked(strategiesApi.filesUpload).mock.calls.map(c => [c[1], c[3]])).toEqual([
      ['one.txt', false],
      ['two.txt', false],
    ])
    expect(vi.mocked(strategiesApi.filesUpload).mock.calls[0][2]).toBe(first)
    expect(vi.mocked(strategiesApi.filesUpload).mock.calls[1][2]).toBe(second)
    // 初始 + 预检 + reload
    expect(strategiesApi.files).toHaveBeenCalledTimes(3)
    expect(strategiesApi.files).toHaveBeenLastCalledWith('stg_alpha', { path: '', showHidden: false })
    expect(w.find('[data-test="strategy-file-drop-hint"]').exists()).toBe(false)
    expect(root.classList.contains('is-dragging')).toBe(false)
    expect(operationError(w).exists()).toBe(false)
  })

  it('落点规则：选中目录 / 选中文件 / 直接拖到目录行；粘贴同规则（选中的行有 is-selected / aria-current）', async () => {
    const w = mountWorkspace()
    await settle()
    const root = workspaceRoot(w)
    const rowOf = (selector: string) => w.find(selector)
    // 选中目录 docs（点击同时展开）
    await rowOf('[data-test="strategy-file-tree-dir"][data-entry-path="docs"]').trigger('click')
    await settle()
    expect(rowOf('[data-test="strategy-file-tree-dir"][data-entry-path="docs"]').classes()).toContain('is-selected')
    expect(rowOf('[data-test="strategy-file-tree-dir"][data-entry-path="docs"]').attributes('aria-current')).toBe('true')
    expect(rowOf('[data-test="strategy-file-tree-file"][data-entry-path="strategy.py"]').classes())
      .not.toContain('is-selected')

    // 拖到空白 → 选中目录 docs
    const notes = new File(['notes'], 'notes.md')
    dragEventWithFiles('drop', [notes], root)
    await settle()
    expect(strategiesApi.files).toHaveBeenCalledWith('stg_alpha', { path: 'docs', showHidden: true })
    expect(strategiesApi.filesUpload).toHaveBeenCalledWith('stg_alpha', 'docs/notes.md', notes, false)

    // 选中文件 docs/guide.md → 父目录 docs；粘贴同规则
    vi.mocked(strategiesApi.filesUpload).mockClear()
    const guideSelector = '[data-test="strategy-file-tree-file"][data-entry-path="docs/guide.md"]'
    expect(rowOf(guideSelector).exists()).toBe(true)
    await rowOf(guideSelector).trigger('click')
    await settle()
    expect(rowOf(guideSelector).classes()).toContain('is-selected')
    expect(rowOf('[data-test="strategy-file-tree-dir"][data-entry-path="docs"]').classes()).not.toContain('is-selected')
    const pasted = new File(['paste'], 'pasted.md')
    const paste = pasteEventWithFiles([pasted])
    await settle()
    expect(paste.defaultPrevented).toBe(true)
    expect(strategiesApi.files).toHaveBeenCalledWith('stg_alpha', { path: 'docs', showHidden: true })
    expect(strategiesApi.filesUpload).toHaveBeenCalledWith('stg_alpha', 'docs/pasted.md', pasted, false)

    // 直接拖到目录行 docs/nested（即使当前选中别的）：进该目录，且不改变当前选中
    vi.mocked(strategiesApi.filesUpload).mockClear()
    const nestedSelector = '[data-test="strategy-file-tree-dir"][data-entry-path="docs/nested"]'
    expect(rowOf(nestedSelector).exists()).toBe(true)
    const deep = new File(['deep'], 'nested.txt')
    dragEventWithFiles('drop', [deep], rowOf(nestedSelector).element)
    await settle()
    expect(strategiesApi.files).toHaveBeenCalledWith('stg_alpha', { path: 'docs/nested', showHidden: true })
    expect(strategiesApi.filesUpload).toHaveBeenCalledWith('stg_alpha', 'docs/nested/nested.txt', deep, false)
    expect(rowOf(guideSelector).classes()).toContain('is-selected')
  })

  it('拖入预览态：目录行 is-drop-target 与提示落点随目标切换，离开 / 放下后清除；非文件拖入忽略', async () => {
    const w = mountWorkspace()
    await settle()
    const root = workspaceRoot(w)
    const docsRow = () => w.find('[data-test="strategy-file-tree-dir"][data-entry-path="docs"]')
    // 非文件拖入（无 Files 类型 / 无 files）不进入拖入态
    const textDrag = dragEventWithFiles('dragover', [], root, ['text/plain'])
    await settle()
    expect(textDrag.defaultPrevented).toBe(false)
    expect(root.classList.contains('is-dragging')).toBe(false)
    expect(w.find('[data-test="strategy-file-drop-hint"]').exists()).toBe(false)

    // 目录行 dragover（测试环境只给 types 或 files 均可）
    const overDir = dragEventWithFiles('dragover', [], docsRow().element)
    await settle()
    expect(overDir.defaultPrevented).toBe(true)
    expect(root.classList.contains('is-dragging')).toBe(true)
    expect(docsRow().classes()).toContain('is-drop-target')
    expect(w.find('[data-test="strategy-file-drop-hint"]').text()).toContain('docs')

    // 移到空白：落点回到 selectedDirectory（无选中 = 根目录）
    dragEventWithFiles('dragover', [], root)
    await settle()
    expect(docsRow().classes()).not.toContain('is-drop-target')
    expect(w.find('[data-test="strategy-file-drop-hint"]').text()).toContain('根目录')

    // 离开根元素清除
    dragEventWithFiles('dragleave', [], root)
    await settle()
    expect(root.classList.contains('is-dragging')).toBe(false)
    expect(w.find('[data-test="strategy-file-drop-hint"]').exists()).toBe(false)
  })

  it('粘贴过滤：无 files 不处理；可编辑输入框 / contenteditable 内粘贴不触发；模态打开时阻止默认行为但不处理', async () => {
    const w = mountWorkspace()
    await settle()
    const empty = pasteEventWithFiles([])
    await settle()
    expect(empty.defaultPrevented).toBe(false)
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()

    const filter = w.find('[data-test="strategy-file-filter"]').element as HTMLElement
    const inFilter = pasteEventWithFiles([new File(['x'], 'ignored.txt')], filter)
    await settle()
    expect(inFilter.defaultPrevented).toBe(false)
    const editable = document.createElement('div')
    editable.setAttribute('contenteditable', 'true')
    document.body.appendChild(editable)
    const inEditable = pasteEventWithFiles([new File(['y'], 'editable.txt')], editable)
    await settle()
    expect(inEditable.defaultPrevented).toBe(false)
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)

    await clickTest(w, 'strategy-file-action-upload')
    await settle()
    const modal = pasteEventWithFiles([new File(['x'], 'modal.txt')])
    await settle()
    expect(modal.defaultPrevented).toBe(true)
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)
  })

  it('拖入整批预检冲突：列出冲突 path 且此时 0 上传；[取消] 整批放弃、无新文件；[替换] 冲突项 confirm=true、新项 false、顺序上传并 reload', async () => {
    installWorkspaceTreeMock('writable')
    const w = mountWorkspace()
    await settle()
    const root = workspaceRoot(w)
    await w.find('[data-test="strategy-file-tree-dir"][data-entry-path="docs"]').trigger('click')
    await settle()
    const conflictFile = new File(['new guide'], 'guide.md')
    const freshFile = new File(['fresh'], 'fresh.md')

    const before = visibleEntryNames(w)
    dragEventWithFiles('drop', [conflictFile, freshFile], root)
    await settle()
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    const dialog = conflictDialog(w)
    expect(dialog.exists()).toBe(true)
    expect(dialog.attributes('role')).toBe('dialog')
    expect(dialog.attributes('aria-modal')).toBe('true')
    expect(dialog.attributes('aria-labelledby')).toBe('strategy-file-conflict-title')
    expect(w.find('#strategy-file-conflict-title').text()).toBe('同名文件已存在')
    expect(w.find('[data-test="strategy-file-conflict-list"]').exists()).toBe(true)
    const rows = w.findAll('[data-test="strategy-file-conflict-item"]')
    expect(rows).toHaveLength(1)
    expect(rows[0].attributes('data-conflict-path')).toBe('docs/guide.md')
    expect(rows[0].text()).toContain('docs/guide.md')
    expect(rows[0].text()).not.toContain('受保护')
    expect(document.activeElement).toBe(w.find('[data-test="strategy-file-conflict-cancel"]').element)

    await clickTest(w, 'strategy-file-conflict-cancel')
    await settle()
    expect(conflictDialog(w).exists()).toBe(false)
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    expect(visibleEntryNames(w)).toEqual(before)
    expect(w.find('[role="dialog"][aria-modal="true"]').exists()).toBe(false)

    // 再次拖入并替换：非受保护冲突不弹强确认；冲突项 confirm=true、新项 confirm=false
    dragEventWithFiles('drop', [conflictFile, freshFile], root)
    await settle()
    expect(conflictDialog(w).exists()).toBe(true)
    await clickTest(w, 'strategy-file-conflict-replace')
    await settle()
    expect(conflictDialog(w).exists()).toBe(false)
    expect(confirmDialog(w).exists()).toBe(false)
    expect(vi.mocked(strategiesApi.filesUpload).mock.calls.map(c => [c[1], c[3]])).toEqual([
      ['docs/guide.md', true],
      ['docs/fresh.md', false],
    ])
    expect(strategiesApi.filesUpload).toHaveBeenCalledTimes(2)
    expect(w.find('[role="dialog"][aria-modal="true"]').exists()).toBe(false)
    expect(strategiesApi.files).toHaveBeenCalledWith('stg_alpha', { path: '', showHidden: false })
  })

  it('拖入受保护冲突（app.log / native_exe）：冲突项标受保护，[替换] 先强确认（合并列出）；取消不传、确认后两者均 confirm=true；普通冲突不弹强确认', async () => {
    installWorkspaceTreeMock('writable')
    const w = mountWorkspace()
    await settle()
    const root = workspaceRoot(w)
    const logFile = new File(['new log'], 'app.log')
    const exeFile = new File(['new exe'], 'native_exe')
    dragEventWithFiles('drop', [logFile, exeFile], root)
    await settle()
    expect(conflictDialog(w).exists()).toBe(true)
    const rows = w.findAll('[data-test="strategy-file-conflict-item"]')
    expect(rows.map(row => row.attributes('data-conflict-path'))).toEqual(['app.log', 'native_exe'])
    expect(rows[0].text()).toContain('受保护')
    expect(rows[1].text()).toContain('受保护')
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()

    await clickTest(w, 'strategy-file-conflict-replace')
    await settle()
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    const message = w.find('[data-test="strategy-file-confirm-message"]').text()
    expect(message).toContain('入口可执行文件')
    expect(message).toContain('权限位')
    expect(message).toContain('日志')
    expect(message).toContain('app.log')
    expect(message).toContain('native_exe')

    // 强确认取消：整批中止，一个都不传
    await clickTest(w, 'strategy-file-confirm-cancel')
    await settle()
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    expect(confirmDialog(w).exists()).toBe(false)

    // 再次拖入 → [替换] → 强确认 [确认]：两项按序 confirm=true
    dragEventWithFiles('drop', [logFile, exeFile], root)
    await settle()
    expect(conflictDialog(w).exists()).toBe(true)
    await clickTest(w, 'strategy-file-conflict-replace')
    await settle()
    expect(confirmDialog(w).exists()).toBe(true)
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(vi.mocked(strategiesApi.filesUpload).mock.calls.map(c => [c[1], c[3]])).toEqual([
      ['app.log', true],
      ['native_exe', true],
    ])
    expect(strategiesApi.files).toHaveBeenLastCalledWith('stg_alpha', { path: '', showHidden: false })

    // 普通冲突（README.md）：[替换] 直接 confirm=true 上传，不弹强确认
    vi.mocked(strategiesApi.filesUpload).mockClear()
    const readmeFile = new File(['readme'], 'README.md')
    const paste = pasteEventWithFiles([readmeFile])
    await settle()
    expect(paste.defaultPrevented).toBe(true)
    expect(conflictDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-conflict-item"]').text()).not.toContain('受保护')
    await clickTest(w, 'strategy-file-conflict-replace')
    await settle()
    expect(confirmDialog(w).exists()).toBe(false)
    expect(strategiesApi.filesUpload).toHaveBeenCalledWith('stg_alpha', 'README.md', readmeFile, true)
  })

  it('只读态拖入：无冲突全部上传（confirm=false）；有冲突显示只读错误、整批放弃、不弹冲突框', async () => {
    const w = mountWorkspace()
    await settle()
    const root = workspaceRoot(w)
    const fresh = new File(['fresh'], 'fresh.txt')
    dragEventWithFiles('drop', [fresh], root)
    await settle()
    expect(strategiesApi.filesUpload).toHaveBeenCalledWith('stg_alpha', 'fresh.txt', fresh, false)
    expect(operationError(w).exists()).toBe(false)

    vi.mocked(strategiesApi.filesUpload).mockClear()
    const before = visibleEntryNames(w)
    dragEventWithFiles('drop', [new File(['x'], 'README.md'), new File(['y'], 'other.txt')], root)
    await settle()
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    expect(conflictDialog(w).exists()).toBe(false)
    const error = operationError(w)
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('只读')
    expect(error.text()).not.toContain('strategy_read_only')
    expect(visibleEntryNames(w)).toEqual(before)
    expect(w.find('[role="dialog"][aria-modal="true"]').exists()).toBe(false)
  })

  it('拖入批次部分失败：首项 file_too_large 后项成功时错误提示保留，成功项仍触发 reload（#1381）', async () => {
    const w = mountWorkspace()
    await settle()
    const root = workspaceRoot(w)
    const big = new File(['big'], 'big.bin')
    const ok = new File(['ok'], 'ok.txt')
    vi.mocked(strategiesApi.filesUpload)
      .mockRejectedValueOnce(new ApiError(413, { error: 'file too large', code: 'file_too_large' }))
      .mockResolvedValueOnce({ ok: true, replaced: false })
    dragEventWithFiles('drop', [big, ok], root)
    await settle()
    expect(vi.mocked(strategiesApi.filesUpload).mock.calls.map(c => [c[1], c[3]])).toEqual([
      ['big.bin', false],
      ['ok.txt', false],
    ])
    const error = operationError(w)
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('文件过大')
    expect(error.text()).not.toContain('file_too_large')
    // 成功项完成整批 → reload（初始 + 预检 + reload）
    expect(strategiesApi.files).toHaveBeenCalledTimes(3)
    expect(strategiesApi.files).toHaveBeenLastCalledWith('stg_alpha', { path: '', showHidden: false })
    expect(w.find('[role="dialog"][aria-modal="true"]').exists()).toBe(false)
  })

  it('拖入目录等 types 含 Files 但 files 为空：drop 仍 preventDefault 防浏览器导航，不触发预检与上传（#1381）', async () => {
    const w = mountWorkspace()
    await settle()
    const root = workspaceRoot(w)
    const drop = dragEventWithFiles('drop', [], root)
    await settle()
    expect(drop.defaultPrevented).toBe(true)
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)
    expect(conflictDialog(w).exists()).toBe(false)
    expect(w.find('[role="dialog"][aria-modal="true"]').exists()).toBe(false)
    // 无 Files 类型的 drop 不 preventDefault
    const plain = dragEventWithFiles('drop', [], root, ['text/plain'])
    await settle()
    expect(plain.defaultPrevented).toBe(false)
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)
  })

  it('拖入未加载目录且目录列表请求失败：fail-closed 中止整批（0 上传、无冲突框、可读错误），恢复后可继续上传（#1381）', async () => {
    const w = mountWorkspace()
    await settle()
    const docsRow = () => w.find('[data-test="strategy-file-tree-dir"][data-entry-path="docs"]')
    vi.mocked(strategiesApi.files).mockImplementation(async (_id, opts) => {
      const path = opts?.path ?? ''
      if (path === 'docs') throw new ApiError(403, { error: 'file forbidden', code: 'file_forbidden' })
      if (path === '') return listResp('', rootEntries(opts?.showHidden === true))
      return listResp(path, [], { state: 'read_only' })
    })
    const notes = new File(['blocked'], 'notes.md')
    dragEventWithFiles('drop', [notes], docsRow().element)
    await settle()
    expect(strategiesApi.files).toHaveBeenCalledWith('stg_alpha', { path: 'docs', showHidden: true })
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    expect(conflictDialog(w).exists()).toBe(false)
    const error = operationError(w)
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('无权访问该文件')
    expect(error.text()).not.toContain('file_forbidden')

    // uploadSubmitting 已复位：目录列表恢复后同一目录可继续拖入上传
    installWorkspaceTreeMock('read_only')
    dragEventWithFiles('drop', [notes], docsRow().element)
    await settle()
    expect(strategiesApi.filesUpload).toHaveBeenCalledWith('stg_alpha', 'docs/notes.md', notes, false)
    expect(operationError(w).exists()).toBe(false)
  })

  it('已加载目录列表请求失败：回落已加载缓存并检出冲突（仍弹冲突框、0 上传）（#1381）', async () => {
    installWorkspaceTreeMock('writable')
    const w = mountWorkspace()
    await settle()
    const docsRow = () => w.find('[data-test="strategy-file-tree-dir"][data-entry-path="docs"]')
    await docsRow().trigger('click')
    await settle()
    vi.mocked(strategiesApi.files).mockImplementation(async (_id, opts) => {
      const path = opts?.path ?? ''
      if (path === 'docs') throw new ApiError(403, { error: 'file forbidden', code: 'file_forbidden' })
      if (path === '') return listResp('', rootEntries(opts?.showHidden === true), { state: 'writable' })
      return listResp(path, [], { state: 'writable' })
    })
    const conflictFile = new File(['new guide'], 'guide.md')
    dragEventWithFiles('drop', [conflictFile], docsRow().element)
    await settle()
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    expect(conflictDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-conflict-item"]').attributes('data-conflict-path')).toBe('docs/guide.md')
    await clickTest(w, 'strategy-file-conflict-cancel')
    await settle()
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
    expect(conflictDialog(w).exists()).toBe(false)
  })

  it('上传对话框新目标服务端 409 file_exists（竞态，非受保护）：冲突框 [替换] 保持 confirm=false 重试直接覆盖（序列 [false, false]）；取消保留上传对话框与输入', async () => {
    installWorkspaceTreeMock('writable')
    const w = mountWorkspace()
    await settle()
    await clickTest(w, 'strategy-file-action-upload')
    await settle()
    const file = new File(['race'], 'race.txt')
    await chooseUploadFile(w, file)
    vi.mocked(strategiesApi.filesUpload)
      .mockRejectedValueOnce(new ApiError(409, { error: 'file exists', code: 'file_exists' }))
      .mockResolvedValueOnce({ ok: true, replaced: true })
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    expect(strategiesApi.filesUpload).toHaveBeenCalledTimes(1)
    const raceCalls = vi.mocked(strategiesApi.filesUpload).mock.calls
    expect(raceCalls[0][1]).toBe('race.txt')
    expect(raceCalls[0][2]).toBe(file)
    expect(raceCalls[0][3]).toBe(false)
    expect(conflictDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-conflict-item"]').attributes('data-conflict-path')).toBe('race.txt')
    expect(w.find('[data-test="strategy-file-conflict-item"]').text()).not.toContain('受保护')
    expect(confirmDialog(w).exists()).toBe(false)
    await clickTest(w, 'strategy-file-conflict-replace')
    await settle()
    expect(strategiesApi.filesUpload).toHaveBeenCalledTimes(2)
    expect(vi.mocked(strategiesApi.filesUpload).mock.calls.map(c => [c[1], c[3]])).toEqual([
      ['race.txt', false],
      ['race.txt', false],
    ])
    expect(confirmDialog(w).exists()).toBe(false)
    expect(conflictDialog(w).exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(false)
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)

    // 取消路径：保留上传对话框与输入 / 已选文件，不重试
    await clickTest(w, 'strategy-file-action-upload')
    await settle()
    const file2 = new File(['race2'], 'race2.txt')
    await chooseUploadFile(w, file2)
    vi.mocked(strategiesApi.filesUpload).mockRejectedValueOnce(
      new ApiError(409, { error: 'file exists', code: 'file_exists' }),
    )
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    expect(conflictDialog(w).exists()).toBe(true)
    await clickTest(w, 'strategy-file-conflict-cancel')
    await settle()
    expect(conflictDialog(w).exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(true)
    expect((w.find('[data-test="strategy-file-upload-target"]').element as HTMLInputElement).value).toBe('race2.txt')
    expect(strategiesApi.filesUpload).toHaveBeenCalledTimes(3)
    const cancelCalls = vi.mocked(strategiesApi.filesUpload).mock.calls
    expect(cancelCalls[2][1]).toBe('race2.txt')
    expect(cancelCalls[2][2]).toBe(file2)
    expect(cancelCalls[2][3]).toBe(false)
  })

  it('上传对话框新目标服务端 409 file_exists（受保护竞态）：未知条目 [替换] 保持 confirm=false → 服务端 409 confirmation_required → 强确认 → confirm=true 重试（序列 [false, false, true]）', async () => {
    installWorkspaceTreeMock('writable')
    const w = mountWorkspace()
    await settle()
    await clickTest(w, 'strategy-file-action-upload')
    await settle()
    const file = new File(['protected'], 'protected.log')
    await chooseUploadFile(w, file)
    await w.find('[data-test="strategy-file-upload-target"]').setValue('docs/protected.log')
    vi.mocked(strategiesApi.filesUpload)
      .mockRejectedValueOnce(new ApiError(409, { error: 'file exists', code: 'file_exists' }))
      .mockRejectedValueOnce(new ApiError(409, { error: 'confirmation required', code: 'confirmation_required' }))
      .mockResolvedValueOnce({ ok: true, replaced: true })
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    expect(strategiesApi.filesUpload).toHaveBeenCalledTimes(1)
    expect(conflictDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-conflict-item"]').attributes('data-conflict-path')).toBe('docs/protected.log')
    expect(w.find('[data-test="strategy-file-conflict-item"]').text()).not.toContain('受保护')
    expect(confirmDialog(w).exists()).toBe(false)
    await clickTest(w, 'strategy-file-conflict-replace')
    await settle()
    expect(vi.mocked(strategiesApi.filesUpload).mock.calls.map(c => [c[1], c[3]])).toEqual([
      ['docs/protected.log', false],
      ['docs/protected.log', false],
    ])
    expect(conflictDialog(w).exists()).toBe(false)
    expect(confirmDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-confirm-message"]').text()).toContain('受保护')
    expect(strategiesApi.filesUpload).toHaveBeenCalledTimes(2)
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(vi.mocked(strategiesApi.filesUpload).mock.calls.map(c => [c[1], c[3]])).toEqual([
      ['docs/protected.log', false],
      ['docs/protected.log', false],
      ['docs/protected.log', true],
    ])
    expect(confirmDialog(w).exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(false)
    expect(strategiesApi.files).toHaveBeenCalledTimes(2)
    expect(operationError(w).exists()).toBe(false)
  })

  it('批次内服务端 409 confirmation_required：强确认后继续剩余项；批次内 409 file_exists：冲突框只列该 path，未知条目保持 confirm=false 重试并继续', async () => {
    installWorkspaceTreeMock('writable')
    const w = mountWorkspace()
    await settle()
    const root = workspaceRoot(w)

    const first = new File(['1'], 'first.txt')
    const second = new File(['2'], 'second.txt')
    vi.mocked(strategiesApi.filesUpload)
      .mockRejectedValueOnce(new ApiError(409, { error: 'confirmation required', code: 'confirmation_required' }))
      .mockResolvedValueOnce({ ok: true, replaced: false })
      .mockResolvedValueOnce({ ok: true, replaced: false })
    dragEventWithFiles('drop', [first, second], root)
    await settle()
    expect(strategiesApi.filesUpload).toHaveBeenCalledTimes(1)
    const firstCall = vi.mocked(strategiesApi.filesUpload).mock.calls[0]
    expect(firstCall[1]).toBe('first.txt')
    expect(firstCall[2]).toBe(first)
    expect(firstCall[3]).toBe(false)
    expect(confirmDialog(w).exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-confirm-message"]').text()).toContain('受保护')
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(vi.mocked(strategiesApi.filesUpload).mock.calls.map(c => [c[1], c[3]])).toEqual([
      ['first.txt', false],
      ['first.txt', true],
      ['second.txt', false],
    ])
    expect(confirmDialog(w).exists()).toBe(false)
    expect(operationError(w).exists()).toBe(false)
    expect(strategiesApi.files).toHaveBeenLastCalledWith('stg_alpha', { path: '', showHidden: false })

    // 批次内第二项服务端 409 file_exists（竞态）：只列冲突项，替换只重试该项
    vi.mocked(strategiesApi.filesUpload).mockClear()
    const third = new File(['3'], 'third.txt')
    const fourth = new File(['4'], 'fourth.txt')
    vi.mocked(strategiesApi.filesUpload)
      .mockResolvedValueOnce({ ok: true, replaced: false })
      .mockRejectedValueOnce(new ApiError(409, { error: 'file exists', code: 'file_exists' }))
      .mockResolvedValueOnce({ ok: true, replaced: true })
    dragEventWithFiles('drop', [third, fourth], root)
    await settle()
    expect(vi.mocked(strategiesApi.filesUpload).mock.calls.map(c => [c[1], c[3]])).toEqual([
      ['third.txt', false],
      ['fourth.txt', false],
    ])
    expect(conflictDialog(w).exists()).toBe(true)
    expect(w.findAll('[data-test="strategy-file-conflict-item"]').map(row => row.attributes('data-conflict-path')))
      .toEqual(['fourth.txt'])
    await clickTest(w, 'strategy-file-conflict-replace')
    await settle()
    expect(vi.mocked(strategiesApi.filesUpload).mock.calls.map(c => [c[1], c[3]])).toEqual([
      ['third.txt', false],
      ['fourth.txt', false],
      ['fourth.txt', false],
    ])
    expect(conflictDialog(w).exists()).toBe(false)
    expect(strategiesApi.files).toHaveBeenLastCalledWith('stg_alpha', { path: '', showHidden: false })
  })

  it('冲突对话框 a11y：role / aria-modal / labelledby、初始焦点取消、Tab 框内循环、Esc 取消回到底层上传对话框、单模态互斥', async () => {
    installWorkspaceTreeMock('writable')
    const w = mountWorkspace()
    await settle()
    const dialogCount = () => w.findAll('[role="dialog"][aria-modal="true"]').length
    await clickTest(w, 'strategy-file-action-upload')
    await settle()
    const file = new File(['log'], 'app.log')
    await chooseUploadFile(w, file)
    await clickTest(w, 'strategy-file-upload-submit')
    await settle()
    expect(dialogCount()).toBe(1)
    const dialog = conflictDialog(w)
    expect(dialog.exists()).toBe(true)
    expect(dialog.attributes('role')).toBe('dialog')
    expect(dialog.attributes('aria-modal')).toBe('true')
    expect(dialog.attributes('aria-labelledby')).toBe('strategy-file-conflict-title')
    expect(dialog.attributes('tabindex')).toBe('-1')
    expect(w.find('#strategy-file-conflict-title').exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(false)
    const replaceBtn = w.find('[data-test="strategy-file-conflict-replace"]')
    const cancelBtn = w.find('[data-test="strategy-file-conflict-cancel"]')
    expect(replaceBtn.text()).toBe('替换')
    expect(cancelBtn.text()).toBe('取消')
    expect(document.activeElement).toBe(cancelBtn.element)

    cancelBtn.element.dispatchEvent(new KeyboardEvent('keydown', { key: 'Tab', bubbles: true, cancelable: true }))
    await nextTick()
    expect(document.activeElement).toBe(replaceBtn.element)
    replaceBtn.element.dispatchEvent(
      new KeyboardEvent('keydown', { key: 'Tab', shiftKey: true, bubbles: true, cancelable: true }),
    )
    await nextTick()
    expect(document.activeElement).toBe(cancelBtn.element)

    // Esc：取消整批并回到底层上传对话框，输入与已选文件保留，焦点回到上传目标输入
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))
    await settle()
    expect(dialogCount()).toBe(1)
    expect(conflictDialog(w).exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-upload-dialog"]').exists()).toBe(true)
    expect((w.find('[data-test="strategy-file-upload-target"]').element as HTMLInputElement).value).toBe('app.log')
    expect(document.activeElement).toBe(w.find('[data-test="strategy-file-upload-target"]').element)
    expect(strategiesApi.filesUpload).not.toHaveBeenCalled()
  })

  it('选中状态维护：重命名选中项后选中路径同步、删除选中项后清空、切换策略重置', async () => {
    installWorkspaceTreeMock('writable')
    const w = mountWorkspace()
    await settle()
    await w.find('[data-test="strategy-file-tree-dir"][data-entry-path="docs"]').trigger('click')
    await settle()
    const guideSelector = '[data-test="strategy-file-tree-file"][data-entry-path="docs/guide.md"]'
    await w.find(guideSelector).trigger('click')
    await settle()
    expect(w.find(guideSelector).classes()).toContain('is-selected')

    // 重命名 → 选中路径同步到新路径
    vi.mocked(strategiesApi.filesRename).mockResolvedValueOnce({ ok: true, path: 'docs/notes.md' })
    vi.mocked(strategiesApi.files).mockImplementation(async (_id, opts) => {
      const path = opts?.path ?? ''
      const state: StrategyWorkspaceState = 'writable'
      if (path === '') return listResp('', rootEntries(opts?.showHidden === true), { state })
      if (path === 'docs') {
        return listResp('docs', [
          entry({ name: 'notes.md', path: 'docs/notes.md', size: 600 }),
          dir('nested', 'docs/nested'),
        ], { state })
      }
      return listResp(path, [], { state })
    })
    await clickRowMenuItem(w, 'docs/guide.md', 'rename')
    await w.find('[data-test="strategy-file-rename-input"]').setValue('notes.md')
    await clickTest(w, 'strategy-file-rename-submit')
    await settle()
    expect(strategiesApi.filesRename).toHaveBeenCalledWith('stg_alpha', { path: 'docs/guide.md', name: 'notes.md' })
    const renamedSelector = '[data-test="strategy-file-tree-file"][data-entry-path="docs/notes.md"]'
    expect(w.find(renamedSelector).exists()).toBe(true)
    expect(w.find(renamedSelector).classes()).toContain('is-selected')

    // 删除选中项后清空选中
    vi.mocked(strategiesApi.filesDelete).mockResolvedValueOnce({ ok: true })
    await clickRowMenuItem(w, 'docs/notes.md', 'delete')
    await clickTest(w, 'strategy-file-confirm-ok')
    await settle()
    expect(strategiesApi.filesDelete).toHaveBeenCalledWith('stg_alpha', { path: 'docs/notes.md' })
    expect(w.findAll('.is-selected')).toHaveLength(0)

    // 切换策略重置选中
    const readmeRow = w.find('[data-test="strategy-file-tree-file"][data-entry-path="README.md"]')
    await readmeRow.trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-file-tree-file"][data-entry-path="README.md"]').classes())
      .toContain('is-selected')
    await w.setProps({ strategyId: 'stg_beta' })
    await settle()
    expect(w.findAll('.is-selected')).toHaveLength(0)
  })
})
