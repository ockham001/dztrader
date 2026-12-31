// 策略文件只读预览（#1313，契约 rest §2.14「策略文件工作区」/ §4；ADR 0099）：
// 文本只读（懒加载语言）/ Markdown SafeMarkdown / 日志尾部 + 手动刷新 + 下载 /
// 二进制仅元数据 + 下载（native exe 不请求文本、无乱码）/ >1MiB 截断提示 + 下载 /
// 快捷入口 file/stat + file 与 logs 端点 / 错误分类 / symlink 与目录提示 / 竞态丢弃。
import { describe, it, expect, vi, beforeEach, afterEach, beforeAll, afterAll } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import StrategyFilePreview from '../StrategyFilePreview.vue'
import type { StrategyFileTab } from '../strategyFileWorkspaceTypes'
import type {
  StrategyLogContentResponse,
  StrategyWorkspaceContentResponse,
  StrategyWorkspaceEntry,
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
  },
}))

// 只读 CodeMirror 用轻量替身（真实挂载由 StrategyCodeViewer.spec.ts 覆盖）；断言语言 / 内容 / aria。
vi.mock('@/components/strategy/StrategyCodeViewer.vue', () => ({
  __esModule: true,
  default: {
    name: 'StrategyCodeViewer',
    props: ['content', 'language', 'ariaLabel'],
    template: '<pre data-test="strategy-code-viewer" '
      + ':data-language="language" :aria-label="ariaLabel">{{ content }}</pre>',
  },
}))

const urlMocks = vi.hoisted(() => ({
  create: vi.fn(() => 'blob:mock-url'),
  revoke: vi.fn(),
}))

const clickedAnchors: HTMLAnchorElement[] = []

function lastAnchor(): HTMLAnchorElement | null {
  return clickedAnchors[clickedAnchors.length - 1] ?? null
}
let clickSpy: ReturnType<typeof vi.spyOn>

beforeAll(() => {
  Object.defineProperty(URL, 'createObjectURL', {
    value: urlMocks.create,
    configurable: true,
    writable: true,
  })
  Object.defineProperty(URL, 'revokeObjectURL', {
    value: urlMocks.revoke,
    configurable: true,
    writable: true,
  })
  clickSpy = vi.spyOn(HTMLAnchorElement.prototype, 'click').mockImplementation(function (this: HTMLAnchorElement) {
    clickedAnchors.push(this)
  })
})

afterAll(() => {
  clickSpy.mockRestore()
  delete (URL as unknown as Record<string, unknown>).createObjectURL
  delete (URL as unknown as Record<string, unknown>).revokeObjectURL
})

function makeEntry(overrides: Partial<StrategyWorkspaceEntry> = {}): StrategyWorkspaceEntry {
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

function makeStat(overrides: Partial<StrategyWorkspaceStatResponse> = {}): StrategyWorkspaceStatResponse {
  return {
    ...makeEntry(),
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

function makeTab(overrides: Partial<StrategyFileTab> = {}): StrategyFileTab {
  return {
    key: 'path:strategy.py',
    label: 'strategy.py',
    source: 'path',
    path: 'strategy.py',
    ...overrides,
  }
}

function baseName(path: string): string {
  const slash = path.lastIndexOf('/')
  return slash >= 0 ? path.slice(slash + 1) : path
}

let wrappers: VueWrapper[] = []

function mountPreview(tab: StrategyFileTab = makeTab(), strategyId = 'stg_alpha'): VueWrapper {
  const w = mount(StrategyFilePreview, {
    props: { strategyId, tab },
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

beforeEach(() => {
  vi.clearAllMocks()
  clickedAnchors.length = 0
  vi.mocked(strategiesApi.filesStat).mockImplementation(async (_id, path) => makeStat({
    name: baseName(path),
    path,
  }))
  vi.mocked(strategiesApi.filesContent).mockResolvedValue(makeContent())
  vi.mocked(strategiesApi.fileStat).mockImplementation(async (_id, kind) => makeStat({
    name: kind === 'readme' ? 'README.md' : kind === 'config' ? 'config.json' : 'strategy.py',
    path: '',
    is_log: false,
  }))
  vi.mocked(strategiesApi.file).mockResolvedValue({ content: 'print("hi")\n', truncated: false })
  vi.mocked(strategiesApi.logs).mockResolvedValue({
    items: [
      { name: 'app.log', size: 2048, mtime: '2026-12-20T10:00:00Z' },
      { name: 'error.log', size: 10, mtime: '2026-12-21T11:00:00Z' },
    ],
  })
  vi.mocked(strategiesApi.logContent).mockResolvedValue({
    content: 'log tail line\n',
    truncated: false,
    offset: 0,
    length: 14,
    size: 14,
  })
  vi.mocked(strategiesApi.filesDownload).mockResolvedValue(new Blob(['file-bytes']))
  vi.mocked(strategiesApi.fileDownload).mockResolvedValue(new Blob(['file-bytes']))
  vi.mocked(strategiesApi.logsDownload).mockResolvedValue(new Blob(['log-bytes']))
})

afterEach(() => {
  while (wrappers.length) wrappers.pop()!.unmount()
  wrappers = []
  document.body.innerHTML = ''
})

describe('StrategyFilePreview · 文本只读 + 元数据（#1313）', () => {
  it('路径文本：stat + content，元数据 / 只读原因 / 语言识别 / 只读 CodeMirror 可见', async () => {
    vi.mocked(strategiesApi.filesStat).mockResolvedValue(makeStat({
      name: 'strategy.py',
      path: 'strategy.py',
      size: 2048,
      mtime: '2026-12-20T10:00:00Z',
      text: true,
      binary: false,
      executable: false,
      read_only_reason: 'state_protected',
      etag: 'etag-1',
      encoding: 'utf-8',
      line_ending: 'crlf',
    }))
    vi.mocked(strategiesApi.filesContent).mockResolvedValue(makeContent({
      content: 'print("hi")\n',
      size: 2048,
      line_ending: 'crlf',
    }))
    const w = mountPreview()
    await settle()

    expect(strategiesApi.filesStat).toHaveBeenCalledWith('stg_alpha', 'strategy.py')
    expect(strategiesApi.filesContent).toHaveBeenCalledWith('stg_alpha', { path: 'strategy.py' })
    expect(strategiesApi.filesContent).toHaveBeenCalledTimes(1)
    expect(strategiesApi.file).not.toHaveBeenCalled()

    expect(w.find('[data-test="strategy-file-meta-name"]').text()).toBe('strategy.py')
    expect(w.find('[data-test="strategy-file-meta-type"]').text()).toBe('文件')
    expect(w.find('[data-test="strategy-file-meta-size"]').text()).toContain('2.0 KiB')
    expect(w.find('[data-test="strategy-file-meta-mtime"]').text()).toContain('2026-12-20T10:00:00Z')
    expect(w.find('[data-test="strategy-file-meta-encoding"]').text()).toContain('utf-8')
    expect(w.find('[data-test="strategy-file-meta-line-ending"]').text()).toContain('CRLF')
    expect(w.find('[data-test="strategy-file-meta-executable"]').text()).toBe('不可执行')
    expect(w.find('[data-test="strategy-file-meta-readonly-reason"]').text()).toBe('策略运行中，只读')
    expect(w.find('[data-test="strategy-file-badge-bin"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-badge-log"]').exists()).toBe(false)

    const viewer = w.find('[data-test="strategy-code-viewer"]')
    expect(viewer.exists()).toBe(true)
    expect(viewer.attributes('data-language')).toBe('python')
    expect(viewer.text()).toContain('print("hi")')
    expect(viewer.attributes('aria-label')).toContain('strategy.py')
    expect(w.find('[data-test="strategy-file-truncated-note"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-binary-notice"]').exists()).toBe(false)
    // 只读边界：无任何输入控件 / 可编辑元素
    expect(w.findAll('textarea')).toHaveLength(0)
    expect(w.findAll('input')).toHaveLength(0)
    expect(w.find('[contenteditable="true"]').exists()).toBe(false)
    const buttonTexts = w.findAll('button').map(b => b.text().trim())
    expect(buttonTexts).not.toContain('保存')
    expect(buttonTexts).not.toContain('上传')
    expect(buttonTexts).not.toContain('删除')
  })

  it('未知扩展名按 shebang / 首行识别：python 与 plaintext 各自传给只读预览', async () => {
    vi.mocked(strategiesApi.filesStat).mockImplementation(async (_id, path) => makeStat({
      name: baseName(path),
      path,
      text: true,
    }))
    vi.mocked(strategiesApi.filesContent).mockImplementation(async (_id, opts) => makeContent({
      content: opts.path === 'tool'
        ? '#!/usr/bin/env python3\nprint(1)\n'
        : 'plain content\n',
    }))

    const py = mountPreview(makeTab({ key: 'path:tool', path: 'tool', label: 'tool' }))
    await settle()
    expect(py.find('[data-test="strategy-code-viewer"]').attributes('data-language')).toBe('python')
    expect(py.find('[data-test="strategy-code-viewer"]').text()).toContain('print(1)')

    const plain = mountPreview(makeTab({ key: 'path:notes.xyz', path: 'notes.xyz', label: 'notes.xyz' }))
    await settle()
    expect(plain.find('[data-test="strategy-code-viewer"]').attributes('data-language')).toBe('plaintext')
    expect(plain.find('[data-test="strategy-code-viewer"]').text()).toContain('plain content')
  })
})

describe('StrategyFilePreview · Markdown 安全渲染（#1313）', () => {
  it('路径 .md 经 SafeMarkdown 渲染：原始 HTML 转义、javascript: 链接不生成 href、截断提示可见；不挂 CodeMirror', async () => {
    const markdown = [
      '# 策略简介',
      '',
      '<script>alert(1)</script>',
      '',
      '[x](javascript:alert(1))',
      '',
      '**粗体** 与 [官网](https://example.com)',
    ].join('\n')
    vi.mocked(strategiesApi.filesStat).mockResolvedValue(makeStat({
      name: 'README.md', path: 'README.md', text: true,
    }))
    vi.mocked(strategiesApi.filesContent).mockResolvedValue(makeContent({
      content: markdown,
      truncated: true,
      size: 2 * 1024 * 1024,
    }))
    const w = mountPreview(makeTab({ key: 'path:README.md', path: 'README.md', label: 'README.md' }))
    await settle()

    const container = w.find('[data-test="strategy-file-markdown"]')
    expect(container.exists()).toBe(true)
    const html = container.element.innerHTML
    expect(html).toContain('<h1>策略简介</h1>')
    expect(html).toContain('<strong>粗体</strong>')
    expect(html).not.toMatch(/<script/i)
    expect(html).toContain('&lt;script&gt;')
    expect(html).not.toMatch(/href\s*=\s*"[^"]*javascript:/i)
    const anchor = container.find('a')
    expect(anchor.exists()).toBe(true)
    expect(anchor.attributes('href')).toBe('https://example.com')
    expect(anchor.attributes('target')).toBe('_blank')
    expect(anchor.attributes('rel')).toBe('noopener noreferrer')
    expect(w.find('[data-test="strategy-file-truncated-note"]').text())
      .toBe('文件超过 1 MiB，仅显示前 1 MiB，完整内容请下载')
    expect(w.find('[data-test="strategy-code-viewer"]').exists()).toBe(false)
  })

  it('简介快捷入口（kind=readme）走 file/stat + file 端点并用 SafeMarkdown 渲染', async () => {
    vi.mocked(strategiesApi.fileStat).mockResolvedValue(makeStat({
      name: 'README.md', path: '', text: true, binary: false, encoding: 'utf-8', line_ending: 'lf',
    }))
    vi.mocked(strategiesApi.file).mockResolvedValue({
      content: '# 简介\n\n**粗体**\n',
      truncated: false,
    })
    const w = mountPreview(makeTab({ key: 'kind:readme', label: '简介', source: 'kind', kind: 'readme', path: undefined }))
    await settle()

    expect(strategiesApi.fileStat).toHaveBeenCalledWith('stg_alpha', 'readme')
    expect(strategiesApi.file).toHaveBeenCalledWith('stg_alpha', 'readme')
    expect(strategiesApi.filesStat).not.toHaveBeenCalled()
    expect(strategiesApi.filesContent).not.toHaveBeenCalled()
    const container = w.find('[data-test="strategy-file-markdown"]')
    expect(container.exists()).toBe(true)
    expect(container.element.innerHTML).toContain('<h1>简介</h1>')
    expect(container.element.innerHTML).toContain('<strong>粗体</strong>')
  })
})

describe('StrategyFilePreview · 大文件截断与配置过大（#1313）', () => {
  it('>1MiB 文本：只读预览前 1 MiB + 截断提示 + 只读原因 too_large + 下载按钮', async () => {
    vi.mocked(strategiesApi.filesStat).mockResolvedValue(makeStat({
      name: 'config.json',
      path: 'config.json',
      text: true,
      size: 2 * 1024 * 1024,
      read_only_reason: 'too_large',
    }))
    vi.mocked(strategiesApi.filesContent).mockResolvedValue(makeContent({
      content: 'first line\n',
      mode: 'full',
      offset: 0,
      length: 11,
      size: 2 * 1024 * 1024,
      truncated: true,
    }))
    const w = mountPreview(makeTab({ key: 'path:config.json', path: 'config.json', label: 'config.json' }))
    await settle()

    expect(w.find('[data-test="strategy-file-truncated-note"]').text())
      .toBe('文件超过 1 MiB，仅显示前 1 MiB，完整内容请下载')
    expect(w.find('[data-test="strategy-file-meta-readonly-reason"]').text()).toBe('超过 1 MiB，只读截断')
    expect(w.find('[data-test="strategy-code-viewer"]').text()).toContain('first line')
    const download = w.find('[data-test="strategy-file-download"]')
    expect(download.exists()).toBe(true)
    await download.trigger('click')
    await settle()
    expect(strategiesApi.filesDownload).toHaveBeenCalledWith('stg_alpha', 'config.json')
    expect(urlMocks.create).toHaveBeenCalledTimes(1)
    expect(lastAnchor()?.download).toBe('config.json')
    expect(w.find('[data-test="strategy-file-truncated-note"]').text()).toContain('仅显示前 1 MiB')
    // 截断预览不暴露任何可编辑入口
    expect(w.findAll('textarea')).toHaveLength(0)
  })

  it('登记配置 >1MiB：413 config_too_large 映射可读错误，仍可下载完整文件', async () => {
    vi.mocked(strategiesApi.fileStat).mockResolvedValue(makeStat({
      name: 'config.json', path: '', text: true, read_only_reason: 'too_large',
    }))
    vi.mocked(strategiesApi.file).mockRejectedValue(
      new ApiError(413, { error: 'config too large', code: 'config_too_large' }),
    )
    const w = mountPreview(makeTab({ key: 'kind:config', label: '配置', source: 'kind', kind: 'config', path: undefined }))
    await settle()

    const error = w.find('[data-test="strategy-file-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toContain('配置文件过大（超过 1 MiB）')
    expect(error.text()).not.toContain('config_too_large')
    expect(w.find('[data-test="strategy-code-viewer"]').exists()).toBe(false)
    const download = w.find('[data-test="strategy-file-download"]')
    expect(download.exists()).toBe(true)
    await download.trigger('click')
    await settle()
    expect(strategiesApi.fileDownload).toHaveBeenCalledWith('stg_alpha', 'config')
    expect(lastAnchor()?.download).toBe('config.json')
  })
})

describe('StrategyFilePreview · 二进制与 native exe（#1313）', () => {
  it('二进制路径：只显示元数据 + 下载，绝不请求 content，BIN 标记与权限可见', async () => {
    vi.mocked(strategiesApi.filesStat).mockResolvedValue(makeStat({
      name: 'native_exe',
      path: 'native_exe',
      binary: true,
      text: false,
      executable: true,
      size: 4096,
      read_only_reason: 'binary',
    }))
    const w = mountPreview(makeTab({ key: 'path:native_exe', path: 'native_exe', label: 'native_exe' }))
    await settle()

    expect(strategiesApi.filesContent).not.toHaveBeenCalled()
    expect(w.find('[data-test="strategy-file-binary-notice"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-badge-bin"]').text()).toBe('BIN')
    expect(w.find('[data-test="strategy-file-meta-executable"]').text()).toBe('可执行')
    expect(w.find('[data-test="strategy-file-meta-readonly-reason"]').text()).toBe('二进制文件')
    expect(w.find('[data-test="strategy-code-viewer"]').exists()).toBe(false)

    await w.find('[data-test="strategy-file-download"]').trigger('click')
    await settle()
    expect(strategiesApi.filesDownload).toHaveBeenCalledWith('stg_alpha', 'native_exe')
    expect(lastAnchor()?.download).toBe('native_exe')
  })

  it('entry_source 为 native exe（fileStat 判 binary）：不请求 /file、无乱码文本、显示元数据与下载', async () => {
    vi.mocked(strategiesApi.fileStat).mockResolvedValue(makeStat({
      name: 'stg_alpha',
      path: '',
      type: 'file',
      binary: true,
      text: false,
      executable: true,
      size: 50000,
      mtime: '2026-12-20T10:00:00Z',
      read_only_reason: 'entry_exe',
    }))
    const w = mountPreview(makeTab({
      key: 'kind:entry_source',
      label: '入口源码',
      source: 'kind',
      kind: 'entry_source',
      path: undefined,
    }))
    await settle()

    expect(strategiesApi.fileStat).toHaveBeenCalledWith('stg_alpha', 'entry_source')
    expect(strategiesApi.file).not.toHaveBeenCalled()
    expect(strategiesApi.filesContent).not.toHaveBeenCalled()
    expect(w.find('[data-test="strategy-file-binary-notice"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-badge-bin"]').text()).toBe('BIN')
    expect(w.find('[data-test="strategy-file-meta-readonly-reason"]').text()).toBe('入口可执行文件')
    expect(w.find('[data-test="strategy-file-meta-executable"]').text()).toBe('可执行')
    expect(w.find('[data-test="strategy-code-viewer"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-file-error"]').exists()).toBe(false)
    expect(w.text()).not.toContain('\u0000')
    expect(w.text()).not.toContain('ELF')

    await w.find('[data-test="strategy-file-download"]').trigger('click')
    await settle()
    expect(strategiesApi.fileDownload).toHaveBeenCalledWith('stg_alpha', 'entry_source')
    expect(lastAnchor()?.download).toBe('stg_alpha')
  })

  it('fileStat 判文本但 /file 返回 400 not_text_file：回落二进制视图，不显示乱码 / 不按错误报错', async () => {
    vi.mocked(strategiesApi.fileStat).mockResolvedValue(makeStat({
      name: 'run.exe', path: '', text: true, binary: false,
    }))
    vi.mocked(strategiesApi.file).mockRejectedValue(
      new ApiError(400, { error: 'not text file', code: 'not_text_file' }),
    )
    const w = mountPreview(makeTab({
      key: 'kind:entry_source',
      label: '入口源码',
      source: 'kind',
      kind: 'entry_source',
      path: undefined,
    }))
    await settle()

    expect(strategiesApi.file).toHaveBeenCalledWith('stg_alpha', 'entry_source')
    expect(w.find('[data-test="strategy-file-binary-notice"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-badge-bin"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-error"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-code-viewer"]').exists()).toBe(false)
    expect(w.text()).not.toContain('not_text_file')
    expect(w.find('[data-test="strategy-file-download"]').exists()).toBe(true)
  })
})

describe('StrategyFilePreview · 日志只读视图（#1313）', () => {
  it('根内日志（is_log）：files/content 尾部 tail=256KiB、已省略更早内容、手动刷新、下载与竞态', async () => {
    const logEntry = makeEntry({
      name: 'app.log', path: 'logs/app.log', is_log: true, text: true, size: 500000,
    })
    vi.mocked(strategiesApi.filesStat).mockResolvedValue(makeStat({
      name: 'app.log',
      path: 'logs/app.log',
      is_log: true,
      text: true,
      size: 500000,
      read_only_reason: 'state_protected',
    }))
    vi.mocked(strategiesApi.filesContent).mockResolvedValue(makeContent({
      content: 'tail line\n',
      mode: 'tail',
      offset: 1000,
      length: 10,
      size: 500000,
      truncated: true,
    }))
    const w = mountPreview(makeTab({
      key: 'path:logs/app.log',
      path: 'logs/app.log',
      label: 'app.log',
      initialEntry: logEntry,
    }))
    await settle()

    expect(strategiesApi.filesStat).toHaveBeenCalledWith('stg_alpha', 'logs/app.log')
    expect(strategiesApi.filesContent).toHaveBeenCalledWith('stg_alpha', {
      path: 'logs/app.log',
      tail: 262144,
    })
    expect(strategiesApi.filesContent).toHaveBeenCalledTimes(1)
    expect(w.find('[data-test="strategy-log-content"]').text()).toContain('tail line')
    expect(w.find('[data-test="strategy-log-truncated-note"]').text()).toBe('已省略更早内容')
    expect(w.find('[data-test="strategy-file-badge-log"]').text()).toBe('LOG')
    expect(w.find('[data-test="strategy-file-meta-readonly-reason"]').text()).toBe('策略运行中，只读')
    expect(w.find('[data-test="strategy-code-viewer"]').exists()).toBe(false)

    const download = w.find('[data-test="strategy-file-download"]')
    await download.trigger('click')
    await settle()
    expect(strategiesApi.filesDownload).toHaveBeenCalledWith('stg_alpha', 'logs/app.log')
    expect(lastAnchor()?.download).toBe('app.log')

    // 手动刷新 + 竞态：两次刷新中旧的晚到响应不得覆盖新内容
    let resolveSlow!: (value: StrategyWorkspaceContentResponse) => void
    vi.mocked(strategiesApi.filesContent)
      .mockReturnValueOnce(new Promise<StrategyWorkspaceContentResponse>((resolve) => {
        resolveSlow = resolve
      }))
      .mockResolvedValueOnce(makeContent({
        content: 'fresh line\n',
        mode: 'tail',
        offset: 2000,
        length: 11,
        size: 500000,
        truncated: false,
      }))
    const refresh = w.find('[data-test="strategy-log-refresh"]')
    expect(refresh.exists()).toBe(true)
    await refresh.trigger('click')
    await refresh.trigger('click')
    await settle()
    expect(strategiesApi.filesContent).toHaveBeenCalledTimes(3)
    expect(w.find('[data-test="strategy-log-content"]').text()).toBe('fresh line')
    expect(w.find('[data-test="strategy-log-truncated-note"]').exists()).toBe(false)

    resolveSlow(makeContent({
      content: 'STALE line\n',
      mode: 'tail',
      offset: 1000,
      length: 11,
      size: 500000,
      truncated: true,
    }))
    await settle()
    expect(w.find('[data-test="strategy-log-content"]').text()).toBe('fresh line')
    expect(w.find('[data-test="strategy-log-truncated-note"]').exists()).toBe(false)
  })

  it('根外日志快捷入口（logs kind）：列表 + 选中内容 + 刷新重拉列表与内容 + 下载 logs/download', async () => {
    vi.mocked(strategiesApi.logContent).mockResolvedValue({
      content: 'line1\nline2\n',
      truncated: true,
      offset: 1024,
      length: 12,
      size: 300000,
    })
    const w = mountPreview(makeTab({ key: 'logs', label: '日志', source: 'logs', path: undefined }))
    await settle()

    expect(strategiesApi.logs).toHaveBeenCalledWith('stg_alpha')
    expect(strategiesApi.logs).toHaveBeenCalledTimes(1)
    expect(w.find('[data-test="strategy-log-placeholder"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-file-download"]').exists()).toBe(false)
    expect(w.findAll('[data-test="strategy-log-name"]').map(e => e.text())).toEqual(['app.log', 'error.log'])
    const metas = w.findAll('[data-test="strategy-log-meta"]').map(e => e.text())
    expect(metas[0]).toContain('2.0 KiB')
    expect(metas[0]).toContain('2026-12-20T10:00:00Z')

    await w.findAll('[data-test="strategy-log-item"]')[0].trigger('click')
    await settle()
    expect(strategiesApi.logContent).toHaveBeenCalledWith('stg_alpha', 'app.log')
    expect(w.find('[data-test="strategy-log-content"]').text()).toContain('line1')
    expect(w.find('[data-test="strategy-log-truncated-note"]').text()).toBe('已省略更早内容')
    expect(w.find('[data-test="strategy-file-meta-name"]').text()).toBe('app.log')
    expect(w.find('[data-test="strategy-file-badge-log"]').exists()).toBe(true)

    const refresh = w.find('[data-test="strategy-log-refresh"]')
    await refresh.trigger('click')
    await settle()
    expect(strategiesApi.logs).toHaveBeenCalledTimes(2)
    expect(strategiesApi.logContent).toHaveBeenCalledTimes(2)
    expect(strategiesApi.logContent).toHaveBeenLastCalledWith('stg_alpha', 'app.log')

    await w.find('[data-test="strategy-file-download"]').trigger('click')
    await settle()
    expect(strategiesApi.logsDownload).toHaveBeenCalledWith('stg_alpha', 'app.log')
    expect(lastAnchor()?.download).toBe('app.log')
  })

  it('日志选择竞态：快速切换不同日志，晚到的旧响应不覆盖最后一次选择', async () => {
    let resolveA!: (value: StrategyLogContentResponse) => void
    vi.mocked(strategiesApi.logContent)
      .mockReturnValueOnce(new Promise<StrategyLogContentResponse>((resolve) => { resolveA = resolve }))
      .mockResolvedValueOnce({ content: 'B_CONTENT\n', truncated: false, offset: 0, length: 10, size: 10 })
    const w = mountPreview(makeTab({ key: 'logs', label: '日志', source: 'logs', path: undefined }))
    await settle()
    const items = w.findAll('[data-test="strategy-log-item"]')
    await items[0].trigger('click')
    await items[1].trigger('click')
    await settle()
    expect(w.find('[data-test="strategy-log-content"]').text()).toBe('B_CONTENT')

    resolveA({ content: 'A_LATE\n', truncated: false, offset: 0, length: 7, size: 7 })
    await settle()
    expect(w.find('[data-test="strategy-log-content"]').text()).toBe('B_CONTENT')
  })

  it('日志快捷入口空态 / 未登记 logs_dir / 列表错误映射可读并可重试', async () => {
    vi.mocked(strategiesApi.logs).mockResolvedValueOnce({ items: [] })
    const empty = mountPreview(makeTab({ key: 'logs', label: '日志', source: 'logs', path: undefined }))
    await settle()
    expect(empty.find('[data-test="strategy-logs-empty"]').text()).toContain('暂无日志文件')
    expect(empty.find('[data-test="strategy-logs-error"]').exists()).toBe(false)

    vi.mocked(strategiesApi.logs).mockRejectedValueOnce(
      new ApiError(404, { error: 'file not registered', code: 'file_not_registered' }),
    )
    const unregistered = mountPreview(makeTab({ key: 'logs', label: '日志', source: 'logs', path: undefined }))
    await settle()
    expect(unregistered.find('[data-test="strategy-logs-unregistered"]').text()).toContain('未登记日志目录')
    expect(unregistered.find('[data-test="strategy-logs-error"]').exists()).toBe(false)

    vi.mocked(strategiesApi.logs)
      .mockRejectedValueOnce(new ApiError(403, { error: 'file forbidden', code: 'file_forbidden' }))
      .mockResolvedValueOnce({ items: [{ name: 'app.log', size: 1, mtime: '2026-12-20T10:00:00Z' }] })
    const failed = mountPreview(makeTab({ key: 'logs', label: '日志', source: 'logs', path: undefined }))
    await settle()
    const error = failed.find('[data-test="strategy-logs-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toContain('无权访问该文件')
    expect(error.text()).not.toContain('file_forbidden')
    await failed.find('[data-test="strategy-logs-retry"]').trigger('click')
    await settle()
    expect(strategiesApi.logs).toHaveBeenCalledTimes(4)
    expect(failed.findAll('[data-test="strategy-log-item"]')).toHaveLength(1)
  })
})

describe('StrategyFilePreview · 错误分类、重试与只读安全提示（#1313）', () => {
  it('stat 403 file_forbidden → 可读错误 + 重试恢复；下载失败按 code 提示', async () => {
    vi.mocked(strategiesApi.filesStat)
      .mockRejectedValueOnce(new ApiError(403, { error: 'file forbidden', code: 'file_forbidden' }))
      .mockResolvedValueOnce(makeStat({ name: 'strategy.py', path: 'strategy.py', text: true }))
    const w = mountPreview()
    await settle()
    const error = w.find('[data-test="strategy-file-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toContain('无权访问该文件')
    expect(error.text()).not.toContain('file_forbidden')
    expect(w.find('[data-test="strategy-code-viewer"]').exists()).toBe(false)

    await w.find('[data-test="strategy-file-retry"]').trigger('click')
    await settle()
    expect(strategiesApi.filesStat).toHaveBeenCalledTimes(2)
    expect(w.find('[data-test="strategy-code-viewer"]').text()).toContain('print("hi")')
    expect(w.find('[data-test="strategy-file-error"]').exists()).toBe(false)

    vi.mocked(strategiesApi.filesDownload).mockRejectedValueOnce(
      new ApiError(416, { error: 'range not satisfiable', code: 'range_not_satisfiable' }),
    )
    await w.find('[data-test="strategy-file-download"]').trigger('click')
    await settle()
    const downloadError = w.find('[data-test="strategy-file-download-error"]')
    expect(downloadError.exists()).toBe(true)
    expect(downloadError.attributes('role')).toBe('alert')
    expect(downloadError.text()).toContain('下载范围无效（文件可能已变化）')
    expect(downloadError.text()).not.toContain('range_not_satisfiable')
  })

  it('symlink 条目不请求内容并给出禁止提示；目录只提示不请求内容；均无下载按钮', async () => {
    const link = makeEntry({
      name: 'link', path: 'link', type: 'symlink', registered: false,
    })
    const symlink = mountPreview(makeTab({
      key: 'path:link', path: 'link', label: 'link', initialEntry: link,
    }))
    await settle()
    expect(strategiesApi.filesStat).not.toHaveBeenCalled()
    expect(strategiesApi.filesContent).not.toHaveBeenCalled()
    expect(symlink.find('[data-test="strategy-file-symlink-notice"]').text())
      .toContain('符号链接不可访问')
    expect(symlink.find('[data-test="strategy-file-download"]').exists()).toBe(false)
    expect(symlink.find('[data-test="strategy-code-viewer"]').exists()).toBe(false)

    vi.mocked(strategiesApi.filesStat).mockResolvedValueOnce(makeStat({
      name: 'docs', path: 'docs', type: 'directory', text: undefined, binary: undefined,
    }))
    const dir = mountPreview(makeTab({ key: 'path:docs', path: 'docs', label: 'docs' }))
    await settle()
    expect(strategiesApi.filesContent).not.toHaveBeenCalled()
    expect(dir.find('[data-test="strategy-file-directory-notice"]').exists()).toBe(true)
    expect(dir.find('[data-test="strategy-file-download"]').exists()).toBe(false)
  })
})
