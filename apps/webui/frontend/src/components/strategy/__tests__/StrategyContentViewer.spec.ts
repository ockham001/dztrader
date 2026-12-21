// 策略只读内容查看器（#1008，契约 rest §2.14 / §4）：
// 按策略条目的已登记字段显示对应标签页（源码恒显示；配置 / 简介 / 日志仅已登记时显示）、
// 按需加载与缓存、只读配置、安全 Markdown、日志列表与内容、手动刷新、截断提示、错误映射、
// 空态、切换策略重置与竞态防护。
import { describe, it, expect, vi, beforeEach } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { readFileSync, readdirSync } from 'node:fs'
import { fileURLToPath } from 'node:url'
import { dirname, join, resolve } from 'node:path'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import StrategyContentViewer from '../StrategyContentViewer.vue'
import type {
  StrategyFileKind,
  StrategyFileResponse,
  StrategyItem,
  StrategyLogContentResponse,
  StrategyLogsResponse,
} from '@/types/api'

vi.mock('@/api/strategies', () => ({
  strategiesApi: {
    file: vi.fn(),
    logs: vi.fn(),
    logContent: vi.fn(),
  },
}))

const ModalStub = {
  props: ['open', 'title'],
  emits: ['close'],
  template: '<div v-if="open" class="modal-stub">'
    + '<div class="modal-title" data-test="modal-title">{{ title }}</div>'
    + '<button type="button" data-test="modal-close" @click="$emit(\'close\')">关闭</button>'
    + '<slot /><slot name="footer" /></div>',
}

function makeStrategy(name: string, overrides: Partial<StrategyItem> = {}): StrategyItem {
  return {
    name,
    category: 'strategy',
    exe: `/data/${name}`,
    kind: 'native',
    md_source: 'dzmd_ctp',
    work_dir: '/data',
    args: [],
    env: {},
    restart: { enabled: false, max_attempts: 0, backoff_sec: 0 },
    enabled: false,
    state: 'Stopped',
    pid: 0,
    restart_pending: false,
    message: '',
    config_path: `/data/${name}/config.json`,
    readme_path: `/data/${name}/README.md`,
    logs_dir: `/data/${name}/logs`,
    ...overrides,
  }
}

function defaultFileMock(id: string, kind: StrategyFileKind): Promise<StrategyFileResponse> {
  void id
  const content = kind === 'entry_source'
    ? 'fn main() {}\n'
    : kind === 'config'
      ? '{"x":1}\n'
      : '# 简介\n\n**粗体**\n'
  return Promise.resolve({ content, truncated: false })
}

function mountViewer(open = true, strategy: StrategyItem | null = makeStrategy('stg_demo')) {
  return mount(StrategyContentViewer, {
    props: { open, strategy },
    global: { stubs: { Modal: ModalStub } },
  })
}

describe('StrategyContentViewer（#1008）', () => {
  beforeEach(() => {
    vi.clearAllMocks()
    vi.mocked(strategiesApi.file).mockImplementation(defaultFileMock)
  })

  it('打开默认「源码」标签：四个 tab 语义正确，加载/成功态与截断提示可见', async () => {
    expect(strategiesApi.file).not.toHaveBeenCalled()
    const w = mountViewer(false, null)
    await flushPromises()
    expect(strategiesApi.file).not.toHaveBeenCalled()
    await w.setProps({ open: true, strategy: makeStrategy('stg_demo') })
    await flushPromises()

    const tabs = w.findAll('[role="tab"]')
    expect(tabs).toHaveLength(4)
    expect(tabs.map(t => t.text().trim())).toEqual(['源码', '配置', '简介', '日志'])
    for (const key of ['entry_source', 'config', 'readme', 'logs']) {
      const tab = w.find(`[data-test="strategy-tab-${key}"]`)
      expect(tab.exists(), `缺少标签 ${key}`).toBe(true)
      expect(tab.attributes('type')).toBe('button')
      expect(tab.attributes('role')).toBe('tab')
      expect(tab.attributes('aria-controls')).toBeTruthy()
    }
    expect(w.find('[data-test="strategy-tab-entry_source"]').attributes('aria-selected')).toBe('true')
    expect(w.find('[data-test="strategy-tab-config"]').attributes('aria-selected')).toBe('false')
    const panel = w.find('[role="tabpanel"]')
    expect(panel.exists()).toBe(true)
    expect(panel.attributes('data-test')).toBe('strategy-panel-entry_source')
    expect(panel.attributes('aria-labelledby')).toBe(
      w.find('[data-test="strategy-tab-entry_source"]').attributes('id'),
    )

    expect(strategiesApi.file).toHaveBeenCalledWith('stg_demo', 'entry_source')
    const pre = w.find('[data-test="strategy-source-content"]')
    expect(pre.element.tagName).toBe('PRE')
    expect(pre.text()).toContain('fn main() {}')
    expect(w.find('[data-test="strategy-truncated-note"]').exists()).toBe(false)
    w.unmount()
  })

  it('仅 exe（config_path / readme_path / logs_dir 均未登记）：只显示源码 1 个 tab，不发对应请求', async () => {
    const w = mountViewer(true, makeStrategy('stg_min', {
      config_path: undefined,
      readme_path: undefined,
      logs_dir: undefined,
    }))
    await flushPromises()
    const tabs = w.findAll('[role="tab"]')
    expect(tabs).toHaveLength(1)
    expect(tabs.map(t => t.text().trim())).toEqual(['源码'])
    expect(w.find('[data-test="strategy-tab-entry_source"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-tab-config"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-tab-readme"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-tab-logs"]').exists()).toBe(false)
    expect(strategiesApi.file).toHaveBeenCalledTimes(1)
    expect(strategiesApi.file).toHaveBeenCalledWith('stg_min', 'entry_source')
    expect(strategiesApi.file).not.toHaveBeenCalledWith('stg_min', 'config')
    expect(strategiesApi.file).not.toHaveBeenCalledWith('stg_min', 'readme')
    expect(strategiesApi.logs).not.toHaveBeenCalled()
    expect(strategiesApi.logContent).not.toHaveBeenCalled()
    expect(w.find('[data-test="strategy-source-content"]').text()).toBe('fn main() {}')
    w.unmount()
  })

  it('空白字符串视为未登记：只有源码 tab，配置/简介/日志不渲染', async () => {
    const w = mountViewer(true, makeStrategy('stg_blank', {
      config_path: '   ',
      readme_path: '',
      logs_dir: undefined,
    }))
    await flushPromises()
    expect(w.findAll('[role="tab"]').map(t => t.text().trim())).toEqual(['源码'])
    expect(w.find('[data-test="strategy-tab-config"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-tab-readme"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-tab-logs"]').exists()).toBe(false)
    expect(strategiesApi.file).toHaveBeenCalledTimes(1)
    expect(strategiesApi.file).toHaveBeenCalledWith('stg_blank', 'entry_source')
    expect(strategiesApi.logs).not.toHaveBeenCalled()
    w.unmount()
  })

  it('只登记 logs_dir：显示源码 + 日志 2 个 tab，配置/简介不渲染且不发对应请求', async () => {
    vi.mocked(strategiesApi.logs).mockResolvedValue({
      items: [{ name: 'a.log', size: 12, mtime: '2026-12-21T00:00:00Z' }],
    })
    const w = mountViewer(true, makeStrategy('stg_logs', {
      config_path: undefined,
      readme_path: undefined,
      logs_dir: '/data/logs',
    }))
    await flushPromises()
    expect(w.findAll('[role="tab"]').map(t => t.text().trim())).toEqual(['源码', '日志'])
    expect(w.find('[data-test="strategy-tab-config"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-tab-readme"]').exists()).toBe(false)
    expect(strategiesApi.file).toHaveBeenCalledTimes(1)
    expect(strategiesApi.file).toHaveBeenCalledWith('stg_logs', 'entry_source')
    expect(strategiesApi.file).not.toHaveBeenCalledWith('stg_logs', 'config')
    expect(strategiesApi.file).not.toHaveBeenCalledWith('stg_logs', 'readme')
    expect(strategiesApi.logs).not.toHaveBeenCalled()

    await w.find('[data-test="strategy-tab-logs"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.logs).toHaveBeenCalledWith('stg_logs')
    expect(w.findAll('[data-test="strategy-log-item"]')).toHaveLength(1)
    w.unmount()
  })

  it('键盘导航（Arrow / Home / End）只遍历可见标签', async () => {
    vi.mocked(strategiesApi.logs).mockResolvedValue({ items: [] })
    const w = mountViewer(true, makeStrategy('stg_logs', {
      config_path: undefined,
      readme_path: undefined,
      logs_dir: '/data/logs',
    }))
    await flushPromises()
    expect(w.findAll('[role="tab"]').map(t => t.text().trim())).toEqual(['源码', '日志'])
    const tablist = w.find('[role="tablist"]')

    await tablist.trigger('keydown', { key: 'ArrowRight' })
    await flushPromises()
    expect(w.find('[data-test="strategy-tab-logs"]').attributes('aria-selected')).toBe('true')
    expect(strategiesApi.logs).toHaveBeenCalledWith('stg_logs')
    expect(strategiesApi.file).not.toHaveBeenCalledWith('stg_logs', 'config')

    await tablist.trigger('keydown', { key: 'End' })
    await flushPromises()
    expect(w.find('[data-test="strategy-tab-logs"]').attributes('aria-selected')).toBe('true')

    await tablist.trigger('keydown', { key: 'ArrowRight' })
    await flushPromises()
    expect(w.find('[data-test="strategy-tab-entry_source"]').attributes('aria-selected')).toBe('true')
    expect(w.find('[data-test="strategy-tab-config"]').exists()).toBe(false)
    w.unmount()
  })

  it('源码加载中态与截断提示（内容过大，仅显示前 1 MiB）', async () => {
    let resolveFile!: (value: StrategyFileResponse) => void
    vi.mocked(strategiesApi.file).mockReturnValueOnce(
      new Promise<StrategyFileResponse>((resolve) => { resolveFile = resolve }),
    )
    const w = mountViewer()
    expect(w.find('[data-test="strategy-source-loading"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-source-loading"]').attributes('role')).toBe('status')
    resolveFile({ content: 'truncated source', truncated: true })
    await flushPromises()
    expect(w.find('[data-test="strategy-source-loading"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-truncated-note"]').text()).toBe('内容过大，仅显示前 1 MiB')
    expect(w.find('[data-test="strategy-source-content"]').text()).toBe('truncated source')
    w.unmount()
  })

  it('切换标签按需加载并缓存：重复切换不重复请求', async () => {
    const w = mountViewer()
    await flushPromises()
    expect(strategiesApi.file).toHaveBeenCalledTimes(1)

    await w.find('[data-test="strategy-tab-config"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.file).toHaveBeenCalledWith('stg_demo', 'config')
    expect(w.find('[data-test="strategy-config-content"]').text()).toBe('{"x":1}')
    expect(w.find('[role="tabpanel"]').attributes('data-test')).toBe('strategy-panel-config')

    await w.find('[data-test="strategy-tab-readme"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.file).toHaveBeenCalledWith('stg_demo', 'readme')
    expect(w.find('[data-test="strategy-readme-content"]').exists()).toBe(true)

    await w.find('[data-test="strategy-tab-config"]').trigger('click')
    await flushPromises()
    await w.find('[data-test="strategy-tab-entry_source"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.file).toHaveBeenCalledTimes(3)
    expect(w.find('[data-test="strategy-source-content"]').text()).toContain('fn main() {}')

    await w.find('[data-test="strategy-tab-logs"]').trigger('click')
    await flushPromises()
    await w.find('[data-test="strategy-tab-config"]').trigger('click')
    await flushPromises()
    await w.find('[data-test="strategy-tab-logs"]').trigger('click')
    await flushPromises()
    w.unmount()
  })

  it('配置页只读：仅 <pre>，无可编辑控件；config_too_large / 403 映射可读并可重试', async () => {
    vi.mocked(strategiesApi.file).mockImplementation(async (id, kind) => {
      if (kind === 'config') {
        throw new ApiError(413, { error: 'config too large', code: 'config_too_large' })
      }
      return defaultFileMock(id, kind)
    })
    const w = mountViewer()
    await flushPromises()
    await w.find('[data-test="strategy-tab-config"]').trigger('click')
    await flushPromises()

    const err = w.find('[data-test="strategy-config-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toContain('配置文件过大')
    expect(err.text()).not.toContain('config_too_large')
    expect(w.find('[data-test="strategy-config-content"]').exists()).toBe(false)

    vi.mocked(strategiesApi.file).mockResolvedValueOnce({ content: '{"readonly":true}', truncated: false })
    await w.find('[data-test="strategy-config-retry"]').trigger('click')
    await flushPromises()
    const panel = w.find('[role="tabpanel"]')
    expect(panel.attributes('data-test')).toBe('strategy-panel-config')
    const pre = panel.find('[data-test="strategy-config-content"]')
    expect(pre.element.tagName).toBe('PRE')
    expect(pre.text()).toBe('{"readonly":true}')
    expect(panel.findAll('input, textarea, select, [contenteditable]')).toHaveLength(0)
    expect(panel.findAll('button')).toHaveLength(0)
    expect(panel.text()).toContain('只读')
    w.unmount()
  })

  it('403 / 404 错误映射为可读中文（源码 file_forbidden，重试可恢复）', async () => {
    vi.mocked(strategiesApi.file)
      .mockRejectedValueOnce(new ApiError(403, { error: 'file forbidden', code: 'file_forbidden' }))
      .mockResolvedValueOnce({ content: 'recovered source', truncated: false })
    const w = mountViewer()
    await flushPromises()
    const err = w.find('[data-test="strategy-source-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toContain('无权读取该文件')
    expect(err.text()).not.toContain('file_forbidden')
    expect(w.find('[data-test="strategy-source-content"]').exists()).toBe(false)

    await w.find('[data-test="strategy-source-retry"]').trigger('click')
    await flushPromises()
    expect(w.find('[data-test="strategy-source-content"]').text()).toBe('recovered source')
    w.unmount()
  })

  it('简介用 SafeMarkdown 渲染：原始 HTML 转义、javascript: 链接不生成 href、截断提示可见', async () => {
    vi.mocked(strategiesApi.file).mockImplementation(async (id, kind) => {
      if (kind === 'readme') {
        return {
          content: [
            '# 策略简介',
            '',
            '<script>alert(1)</script>',
            '',
            '[x](javascript:alert(1))',
            '',
            '**粗体** 与 [官网](https://example.com)',
          ].join('\n'),
          truncated: true,
        }
      }
      return defaultFileMock(id, kind)
    })
    const w = mountViewer()
    await flushPromises()
    await w.find('[data-test="strategy-tab-readme"]').trigger('click')
    await flushPromises()
    const container = w.find('[data-test="strategy-readme-content"]')
    expect(container.exists()).toBe(true)
    const html = container.element.innerHTML
    expect(html).toContain('<h1>策略简介</h1>')
    expect(html).toContain('<strong>粗体</strong>')
    expect(html).not.toMatch(/<script/i)
    expect(html).toContain('&lt;script&gt;')
    expect(html).not.toMatch(/href\s*=\s*"[^"]*javascript:/i)
    const external = container.find('a')
    expect(external.exists()).toBe(true)
    expect(external.attributes('href')).toBe('https://example.com')
    expect(external.attributes('target')).toBe('_blank')
    expect(external.attributes('rel')).toBe('noopener noreferrer')
    expect(w.find('[data-test="strategy-truncated-note"]').text()).toBe('内容过大，仅显示前 1 MiB')
    w.unmount()
  })

  it('简介已登记但 API 返回 404 file_not_registered（镜像过期兜底）显示可读错误', async () => {
    vi.mocked(strategiesApi.file).mockImplementation(async (id, kind) => {
      if (kind === 'readme') {
        throw new ApiError(404, { error: 'file not registered', code: 'file_not_registered' })
      }
      return defaultFileMock(id, kind)
    })
    const w = mountViewer()
    await flushPromises()
    await w.find('[data-test="strategy-tab-readme"]').trigger('click')
    await flushPromises()
    const err = w.find('[data-test="strategy-readme-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toContain('未登记对应文件路径')
    expect(w.find('[data-test="strategy-readme-content"]').exists()).toBe(false)
    w.unmount()
  })

  it('日志：列表按后端顺序展示 name/size/mtime；点击加载内容与截断提示；手动刷新同时重拉列表与已选内容', async () => {
    vi.mocked(strategiesApi.logs)
      .mockResolvedValueOnce({
        items: [
          { name: 'z.log', size: 2048, mtime: '2026-12-20T10:00:00Z' },
          { name: 'a.log', size: 10, mtime: '2026-12-21T11:00:00Z' },
        ],
      })
      .mockResolvedValueOnce({
        items: [
          { name: 'z.log', size: 4096, mtime: '2026-12-21T12:00:00Z' },
          { name: 'b.log', size: 5, mtime: '2026-12-21T12:30:00Z' },
        ],
      })
    vi.mocked(strategiesApi.logContent)
      .mockResolvedValueOnce({ content: 'first line\nsecond line\n', truncated: true })
      .mockResolvedValueOnce({ content: 'refreshed content\n', truncated: false })
    const w = mountViewer()
    await flushPromises()
    await w.find('[data-test="strategy-tab-logs"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.logs).toHaveBeenCalledWith('stg_demo')
    expect(strategiesApi.logContent).not.toHaveBeenCalled()
    expect(w.find('[data-test="strategy-log-placeholder"]').exists()).toBe(true)

    expect(w.findAll('[data-test="strategy-log-name"]').map(e => e.text()))
      .toEqual(['z.log', 'a.log'])
    const metas = w.findAll('[data-test="strategy-log-meta"]').map(e => e.text())
    expect(metas[0]).toContain('2.0 KiB')
    expect(metas[0]).toContain('2026-12-20T10:00:00Z')
    expect(metas[1]).toContain('10 B')
    expect(metas[1]).toContain('2026-12-21T11:00:00Z')

    await w.findAll('[data-test="strategy-log-item"]')[0].trigger('click')
    await flushPromises()
    expect(strategiesApi.logContent).toHaveBeenCalledWith('stg_demo', 'z.log')
    const pre = w.find('[data-test="strategy-log-content"]')
    expect(pre.element.tagName).toBe('PRE')
    expect(pre.text()).toContain('first line')
    expect(w.find('[data-test="strategy-log-truncated-note"]').text()).toBe('内容过大，仅显示前 1 MiB')

    const refreshBtn = w.find('[data-test="strategy-logs-refresh-btn"]')
    expect(refreshBtn.attributes('type')).toBe('button')
    await refreshBtn.trigger('click')
    await flushPromises()
    expect(strategiesApi.logs).toHaveBeenCalledTimes(2)
    expect(strategiesApi.logContent).toHaveBeenCalledTimes(2)
    expect(strategiesApi.logContent).toHaveBeenLastCalledWith('stg_demo', 'z.log')
    expect(w.findAll('[data-test="strategy-log-name"]').map(e => e.text())).toEqual(['z.log', 'b.log'])
    expect(w.find('[data-test="strategy-log-content"]').text()).toBe('refreshed content')
    expect(w.find('[data-test="strategy-log-truncated-note"]').exists()).toBe(false)
    w.unmount()
  })

  it('日志空态与 logs_dir 已登记但 API 返回 404 file_not_registered（镜像过期兜底）空态不崩', async () => {
    vi.mocked(strategiesApi.logs).mockResolvedValueOnce({ items: [] })
    const w = mountViewer()
    await flushPromises()
    await w.find('[data-test="strategy-tab-logs"]').trigger('click')
    await flushPromises()
    const empty = w.find('[data-test="strategy-logs-empty"]')
    expect(empty.exists()).toBe(true)
    expect(empty.text()).toContain('暂无日志文件')
    expect(w.find('[data-test="strategy-logs-error"]').exists()).toBe(false)
    w.unmount()

    vi.mocked(strategiesApi.logs).mockRejectedValueOnce(
      new ApiError(404, { error: 'file not registered', code: 'file_not_registered' }),
    )
    const w2 = mountViewer()
    await flushPromises()
    await w2.find('[data-test="strategy-tab-logs"]').trigger('click')
    await flushPromises()
    const unregistered = w2.find('[data-test="strategy-logs-unregistered"]')
    expect(unregistered.exists()).toBe(true)
    expect(unregistered.text()).toContain('未登记日志目录')
    expect(w2.find('[data-test="strategy-logs-error"]').exists()).toBe(false)
    expect(w2.find('[data-test="strategy-content-viewer"]').exists()).toBe(true)
    expect(w2.findAll('[role="tab"]')).toHaveLength(4)
    w2.unmount()
  })

  it('手动刷新期间保留已有日志列表并禁用刷新按钮', async () => {
    let resolveRefresh!: (value: StrategyLogsResponse) => void
    vi.mocked(strategiesApi.logs)
      .mockResolvedValueOnce({ items: [{ name: 'z.log', size: 1, mtime: '2026-12-20T10:00:00Z' }] })
      .mockReturnValueOnce(new Promise<StrategyLogsResponse>((resolve) => { resolveRefresh = resolve }))
    const w = mountViewer()
    await flushPromises()
    await w.find('[data-test="strategy-tab-logs"]').trigger('click')
    await flushPromises()
    expect(w.findAll('[data-test="strategy-log-item"]')).toHaveLength(1)

    await w.find('[data-test="strategy-logs-refresh-btn"]').trigger('click')
    expect(w.find('[data-test="strategy-logs-refresh-btn"]').attributes('disabled')).toBeDefined()
    expect(w.findAll('[data-test="strategy-log-item"]')).toHaveLength(1)
    expect(w.find('[data-test="strategy-logs-loading"]').exists()).toBe(false)

    resolveRefresh({
      items: [
        { name: 'z.log', size: 1, mtime: '2026-12-20T10:00:00Z' },
        { name: 'a.log', size: 2, mtime: '2026-12-21T10:00:00Z' },
      ],
    })
    await flushPromises()
    expect(w.findAll('[data-test="strategy-log-item"]')).toHaveLength(2)
    expect(w.find('[data-test="strategy-logs-refresh-btn"]').attributes('disabled')).toBeUndefined()
    w.unmount()
  })

  it('日志列表与内容错误映射可读（403 file_forbidden / 404 log_not_found），支持重试', async () => {
    vi.mocked(strategiesApi.logs)
      .mockRejectedValueOnce(new ApiError(403, { error: 'file forbidden', code: 'file_forbidden' }))
      .mockResolvedValueOnce({ items: [{ name: 'app.log', size: 12, mtime: '2026-12-21T00:00:00Z' }] })
    vi.mocked(strategiesApi.logContent)
      .mockRejectedValueOnce(new ApiError(404, { error: 'log not found', code: 'log_not_found' }))
      .mockResolvedValueOnce({ content: 'recovered log\n', truncated: false })
    const w = mountViewer()
    await flushPromises()
    await w.find('[data-test="strategy-tab-logs"]').trigger('click')
    await flushPromises()
    let err = w.find('[data-test="strategy-logs-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toContain('无权读取该文件')
    expect(err.text()).not.toContain('file_forbidden')

    await w.find('[data-test="strategy-logs-retry"]').trigger('click')
    await flushPromises()
    expect(w.findAll('[data-test="strategy-log-item"]')).toHaveLength(1)

    await w.find('[data-test="strategy-log-item"]').trigger('click')
    await flushPromises()
    err = w.find('[data-test="strategy-log-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toContain('日志文件不存在')
    expect(err.text()).not.toContain('log_not_found')

    await w.find('[data-test="strategy-log-retry"]').trigger('click')
    await flushPromises()
    expect(w.find('[data-test="strategy-log-content"]').text()).toBe('recovered log')
    w.unmount()
  })

  it('快速点击不同日志文件：晚到的旧响应不覆盖最后一次选择', async () => {
    vi.mocked(strategiesApi.logs).mockResolvedValue({
      items: [
        { name: 'z.log', size: 1, mtime: '2026-12-20T10:00:00Z' },
        { name: 'a.log', size: 2, mtime: '2026-12-21T10:00:00Z' },
      ],
    })
    let resolveZ!: (value: StrategyLogContentResponse) => void
    vi.mocked(strategiesApi.logContent)
      .mockReturnValueOnce(new Promise<StrategyLogContentResponse>((resolve) => { resolveZ = resolve }))
      .mockResolvedValueOnce({ content: 'A_CONTENT\n', truncated: false })
    const w = mountViewer()
    await flushPromises()
    await w.find('[data-test="strategy-tab-logs"]').trigger('click')
    await flushPromises()

    const items = w.findAll('[data-test="strategy-log-item"]')
    await items[0].trigger('click')
    await items[1].trigger('click')
    await flushPromises()
    expect(w.find('[data-test="strategy-log-content"]').text()).toBe('A_CONTENT')

    resolveZ({ content: 'Z_LATE\n', truncated: false })
    await flushPromises()
    expect(w.find('[data-test="strategy-log-content"]').text()).toBe('A_CONTENT')
    w.unmount()
  })

  it('切换策略 / 重新打开：重置标签与缓存，旧策略晚到响应不覆盖新策略内容', async () => {
    let resolveSourceA!: (value: StrategyFileResponse) => void
    vi.mocked(strategiesApi.file)
      .mockReturnValueOnce(new Promise<StrategyFileResponse>((resolve) => { resolveSourceA = resolve }))
      .mockResolvedValue({ content: 'SOURCE_B', truncated: false })

    const w = mountViewer(true, makeStrategy('stg_a'))
    expect(strategiesApi.file).toHaveBeenNthCalledWith(1, 'stg_a', 'entry_source')
    await w.setProps({ strategy: makeStrategy('stg_b') })
    await flushPromises()
    expect(strategiesApi.file).toHaveBeenNthCalledWith(2, 'stg_b', 'entry_source')
    expect(w.find('[data-test="strategy-source-content"]').text()).toBe('SOURCE_B')

    resolveSourceA({ content: 'STALE_A', truncated: false })
    await flushPromises()
    expect(w.find('[data-test="strategy-source-content"]').text()).toBe('SOURCE_B')

    await w.find('[data-test="strategy-tab-config"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.file).toHaveBeenNthCalledWith(3, 'stg_b', 'config')

    await w.setProps({ open: false })
    await flushPromises()
    vi.mocked(strategiesApi.file).mockResolvedValue({ content: 'SOURCE_B_REOPEN', truncated: false })
    await w.setProps({ open: true })
    await flushPromises()
    expect(strategiesApi.file).toHaveBeenNthCalledWith(4, 'stg_b', 'entry_source')
    expect(w.find('[data-test="strategy-tab-entry_source"]').attributes('aria-selected')).toBe('true')
    expect(w.find('[data-test="strategy-panel-entry_source"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-source-content"]').text()).toBe('SOURCE_B_REOPEN')
    w.unmount()
  })

  it('切换策略（全部登记 → 仅 exe）：可见 tabs 收缩、activeTab 回落源码且不发未登记入口请求', async () => {
    const w = mountViewer(true, makeStrategy('stg_full'))
    await flushPromises()
    expect(w.findAll('[role="tab"]')).toHaveLength(4)
    await w.find('[data-test="strategy-tab-config"]').trigger('click')
    await flushPromises()
    expect(w.find('[data-test="strategy-tab-config"]').attributes('aria-selected')).toBe('true')
    expect(strategiesApi.file).toHaveBeenCalledWith('stg_full', 'config')

    await w.setProps({
      strategy: makeStrategy('stg_min', {
        config_path: undefined,
        readme_path: undefined,
        logs_dir: undefined,
      }),
    })
    await flushPromises()
    expect(w.findAll('[role="tab"]').map(t => t.text().trim())).toEqual(['源码'])
    expect(w.find('[data-test="strategy-tab-entry_source"]').attributes('aria-selected')).toBe('true')
    expect(w.find('[data-test="strategy-panel-entry_source"]').exists()).toBe(true)
    expect(strategiesApi.file).toHaveBeenCalledWith('stg_min', 'entry_source')
    expect(strategiesApi.file).not.toHaveBeenCalledWith('stg_min', 'config')
    expect(strategiesApi.file).not.toHaveBeenCalledWith('stg_min', 'readme')
    expect(strategiesApi.logs).not.toHaveBeenCalled()
    w.unmount()
  })

  it('同一策略登记字段收缩时 activeTab 不在可见集合：回落源码，不崩也不发未登记请求', async () => {
    const w = mountViewer(true, makeStrategy('stg_same'))
    await flushPromises()
    await w.find('[data-test="strategy-tab-readme"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.file).toHaveBeenCalledWith('stg_same', 'readme')
    expect(w.find('[data-test="strategy-tab-readme"]').attributes('aria-selected')).toBe('true')

    await w.setProps({
      strategy: makeStrategy('stg_same', {
        config_path: undefined,
        readme_path: undefined,
        logs_dir: undefined,
      }),
    })
    await flushPromises()
    expect(w.findAll('[role="tab"]').map(t => t.text().trim())).toEqual(['源码'])
    expect(w.find('[data-test="strategy-tab-entry_source"]').attributes('aria-selected')).toBe('true')
    expect(w.find('[data-test="strategy-panel-entry_source"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-source-content"]').text()).toBe('fn main() {}')
    expect(strategiesApi.file).not.toHaveBeenCalledWith('stg_same', 'config')
    expect(strategiesApi.logs).not.toHaveBeenCalled()
    w.unmount()
  })

  it('关闭按钮与 Modal 标题：关闭 emit close；真实 Modal 渲染对话框语义', async () => {
    const w = mountViewer(true, makeStrategy('stg_demo'))
    await flushPromises()
    expect(w.find('[data-test="modal-title"]').text()).toContain('stg_demo')
    await w.find('[data-test="modal-close"]').trigger('click')
    expect(w.emitted('close')).toHaveLength(1)
    w.unmount()

    const real = mount(StrategyContentViewer, {
      props: { open: true, strategy: makeStrategy('stg_real') },
      global: { stubs: { Icon: { props: ['name', 'size'], template: '<span class="icon" />' } } },
      attachTo: document.body,
    })
    await flushPromises()
    const dialog = real.find('[role="dialog"]')
    expect(dialog.exists()).toBe(true)
    expect(dialog.text()).toContain('stg_real')
    expect(real.find('[data-test="strategy-content-viewer"]').exists()).toBe(true)
    real.unmount()
    document.body.style.overflow = ''
  })
})

describe('StrategyContentViewer · 静态约束（#1008）', () => {
  const here = dirname(fileURLToPath(import.meta.url))
  const strategyDir = resolve(here, '..')
  const viewPath = resolve(here, '../../../views/StrategyView.vue')

  it('StrategyView 与 components/strategy 下的 .vue 不使用 v-html 指令', () => {
    const files = [
      viewPath,
      ...readdirSync(strategyDir)
        .filter(name => name.endsWith('.vue'))
        .map(name => join(strategyDir, name)),
    ]
    expect(files.length).toBeGreaterThanOrEqual(3)
    for (const file of files) {
      const source = readFileSync(file, 'utf8')
      expect(source, `${file} 不得使用 v-html`).not.toMatch(/\bv-html\s*=/)
    }
  })

  it('查看器不做轮询 / 实时 tail（无 setInterval / setTimeout 定时拉取）', () => {
    const source = readFileSync(join(strategyDir, 'StrategyContentViewer.vue'), 'utf8')
    expect(source).not.toMatch(/\bsetInterval\b/)
    expect(source).not.toMatch(/\bsetTimeout\b/)
  })
})
