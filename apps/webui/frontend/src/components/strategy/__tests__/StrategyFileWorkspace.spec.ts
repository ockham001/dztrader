// 策略文件工作区只读版本（#1313，契约 rest §2.14「策略文件工作区」/ §4；ADR 0099）：
// 文件树（根目录 / 懒加载展开折叠 / 缓存 / 刷新 / 过滤 / 隐藏切换 / 图标 / BIN/LOG/已登记）、
// pinned 快捷入口（仅已登记、entry_source 恒有、根外页面内打开）、多标签、服务端 state、
// 错误与重试、目录竞态、切换策略重置、只读边界与静态约束。
import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { existsSync, readFileSync, readdirSync } from 'node:fs'
import { dirname, join, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import StrategyFileWorkspace from '../StrategyFileWorkspace.vue'
import type {
  StrategyWorkspaceContentResponse,
  StrategyWorkspaceEntry,
  StrategyWorkspaceListResponse,
  StrategyWorkspaceShortcut,
  StrategyWorkspaceStatResponse,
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
      entry({ name: 'unknown.xyz', path: 'unknown.xyz' }),
      entry({ name: 'native', path: 'native', text: false, binary: true }),
    ]))
    const w = mountWorkspace()
    await settle()

    const iconOf = (path: string) => w.find(`[data-entry-path="${path}"] [data-icon-name]`).attributes('data-icon-name')
    expect(iconOf('src')).toBe('explorer-folder-closed')
    expect(iconOf('a.py')).toBe('explorer-lang-python')
    expect(iconOf('a.c')).toBe('explorer-lang-c')
    expect(iconOf('a.cpp')).toBe('explorer-lang-c-plus')
    expect(iconOf('a.h')).toBe('explorer-lang-h')
    expect(iconOf('a.json')).toBe('explorer-lang-json')
    expect(iconOf('a.yaml')).toBe('explorer-lang-yaml')
    expect(iconOf('README.md')).toBe('explorer-file-readme')
    expect(iconOf('run.sh')).toBe('explorer-type-bash')
    expect(iconOf('s.toml')).toBe('explorer-file-settings')
    expect(iconOf('a.txt')).toBe('explorer-type-doc')
    expect(iconOf('unknown.xyz')).toBe('explorer-file')
    expect(iconOf('native')).toBe('explorer-file')
    expect(w.find('[data-entry-path="native"] [data-test="strategy-file-badge-bin"]').text()).toBe('BIN')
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

describe('StrategyFileWorkspace · 只读边界与静态约束（#1313）', () => {
  const here = dirname(fileURLToPath(import.meta.url))
  const strategyDir = resolve(here, '..')
  const layoutDir = resolve(strategyDir, '..', 'layout')
  const viewPath = resolve(strategyDir, '..', '..', 'views', 'StrategyView.vue')
  const appPath = resolve(strategyDir, '..', '..', 'App.vue')

  it('只读 UI：打开文本/二进制后无编辑控件；保存按钮禁用，无上传/删除/移动/新建/恢复入口（#1314）', async () => {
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
    const buttonTexts = w.findAll('button').map(b => b.text().trim())
    for (const forbidden of ['上传', '删除', '移动', '新建', '恢复', '操作记录', '回收站']) {
      expect(buttonTexts, forbidden).not.toContain(forbidden)
    }
    expect(w.findAll('input')).toHaveLength(2) // 过滤框 + 隐藏文件切换（只读导航控件）
    expect(w.find(
      '[data-test="strategy-file-tab-panel"][data-tab-key="path:native_exe"] [data-test="strategy-file-meta-readonly-reason"]',
    ).text()).toBe('入口可执行文件')
  })

  it('静态约束：旧 Modal 退役；components/strategy 无 v-html；无轮询 / 定时 tail；无 #1315/#1316 写操作 API；编辑器 / 只读预览懒加载与 fallback 文本', () => {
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

    const noTimerFiles = [
      join(strategyDir, 'StrategyFileWorkspace.vue'),
      join(strategyDir, 'StrategyFilePreview.vue'),
      join(strategyDir, 'StrategyCodeViewer.vue'),
      join(layoutDir, 'StrategyFileHost.vue'),
      join(strategyDir, 'strategyFileDownload.ts'),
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

    for (const file of [join(strategyDir, 'StrategyFileWorkspace.vue'), join(strategyDir, 'StrategyFilePreview.vue')]) {
      const source = readFileSync(file, 'utf8')
      for (const writeApi of ['filesUpload', 'filesCreate', 'filesMove', 'filesDelete', 'filesRestore', 'filesAudit']) {
        expect(source, `${file} 不得引用 #1315/#1316 写操作 API ${writeApi}`).not.toContain(writeApi)
      }
      for (const writeLabel of ['上传', '删除', '移动', '新建', '恢复', '操作记录', '回收站']) {
        expect(source, `${file} 不得出现 #1315/#1316 写操作 UI 文案「${writeLabel}」`).not.toContain(writeLabel)
      }
    }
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
