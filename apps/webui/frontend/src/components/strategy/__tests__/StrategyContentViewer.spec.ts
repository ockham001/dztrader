// 策略内容查看器（#1008 只读查看 + #1009 配置在线编辑，契约 rest §2.14 / §4）：
// 按策略条目的已登记字段显示对应标签页（源码恒显示；配置 / 简介 / 日志仅已登记时显示）、
// 按需加载与缓存、只读配置与可编辑配置（禁用原因 / 保存 / 冲突重载 / 语法错误）、
// 安全 Markdown、日志列表与内容、手动刷新、截断提示、错误映射、空态、切换策略重置与竞态防护。
import { describe, it, expect, vi, beforeEach } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { readFileSync, readdirSync } from 'node:fs'
import { fileURLToPath } from 'node:url'
import { dirname, join, resolve } from 'node:path'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import StrategyContentViewer from '../StrategyContentViewer.vue'
import type {
  StrategyConfigSaveResponse,
  StrategyFileKind,
  StrategyFileResponse,
  StrategyItem,
  StrategyLogContentResponse,
  StrategyLogsResponse,
} from '@/types/api'

vi.mock('@/api/strategies', () => ({
  strategiesApi: {
    file: vi.fn(),
    saveConfig: vi.fn(),
    logs: vi.fn(),
    logContent: vi.fn(),
  },
}))

// 查看器流程测试用 textarea 替身（CodeMirror 真实挂载由 StrategyConfigEditor.spec.ts 覆盖）。
vi.mock('@/components/strategy/StrategyConfigEditor.vue', () => ({
  __esModule: true,
  default: {
    name: 'StrategyConfigEditor',
    props: ['modelValue', 'disabled', 'format', 'ariaLabel'],
    emits: ['update:modelValue'],
    template: '<textarea '
      + 'data-test="strategy-config-editor" '
      + ':value="modelValue" '
      + ':disabled="disabled" '
      + ':data-format="format" '
      + ':aria-label="ariaLabel" '
      + '@input="$emit(\'update:modelValue\', $event.target.value)" />',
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
  const resp: StrategyFileResponse = { content, truncated: false }
  if (kind === 'config') resp.etag = 'etag-1'
  return Promise.resolve(resp)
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
    // 默认策略 enabled=false + Stopped → 可编辑：配置 tab 挂载编辑器
    expect((w.find('[data-test="strategy-config-editor"]').element as HTMLTextAreaElement).value)
      .toBe('{"x":1}\n')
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

  it('配置加载失败映射可读并可重试（config_too_large / 403）', async () => {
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
    // 默认策略 enabled=false + Stopped → 可编辑：重试成功后挂载编辑器与保存按钮
    const editor = panel.find('[data-test="strategy-config-editor"]')
    expect(editor.exists()).toBe(true)
    expect((editor.element as HTMLTextAreaElement).value).toBe('{"readonly":true}')
    expect(panel.find('[data-test="strategy-config-content"]').exists()).toBe(false)
    expect(panel.find('[data-test="strategy-config-save-btn"]').exists()).toBe(true)
    expect(panel.find('[data-test="strategy-config-disabled-reason"]').exists()).toBe(false)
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
    // Modal Teleport 到 body（#1119）：对话框与其 slot 内容都不在 wrapper 内，须查 document.body
    const dialog = document.body.querySelector<HTMLElement>('[role="dialog"]')
    expect(dialog).not.toBeNull()
    expect(dialog!.textContent).toContain('stg_real')
    expect(document.body.querySelector('[data-test="strategy-content-viewer"]')).not.toBeNull()
    real.unmount()
    expect(document.body.querySelector('[role="dialog"]')).toBeNull()
    document.body.style.overflow = ''
  })
})

describe('StrategyContentViewer · 配置在线编辑（#1009，契约 rest §2.14 / §4）', () => {
  beforeEach(() => {
    vi.clearAllMocks()
    vi.mocked(strategiesApi.file).mockImplementation(defaultFileMock)
  })

  async function openConfig(w: ReturnType<typeof mountViewer>): Promise<void> {
    await flushPromises()
    await w.find('[data-test="strategy-tab-config"]').trigger('click')
    await flushPromises()
  }

  it('可编辑条件：enabled=false+Stopped 与 Crashed+restart_pending=false 挂载编辑器；其余状态只读并显示禁用原因', async () => {
    for (const overrides of [
      { enabled: false, state: 'Stopped' },
      { enabled: true, state: 'Crashed', restart_pending: false },
    ] as Partial<StrategyItem>[]) {
      const w = mountViewer(true, makeStrategy('stg_ed', overrides))
      await openConfig(w)
      const panel = w.find('[role="tabpanel"]')
      const editor = panel.find('[data-test="strategy-config-editor"]')
      expect(editor.exists()).toBe(true)
      expect(editor.attributes('data-format')).toBe('/data/stg_ed/config.json')
      expect((editor.element as HTMLTextAreaElement).value).toBe('{"x":1}\n')
      expect(panel.find('[data-test="strategy-config-save-btn"]').exists()).toBe(true)
      expect(panel.find('[data-test="strategy-config-disabled-reason"]').exists()).toBe(false)
      expect(panel.find('[data-test="strategy-config-content"]').exists()).toBe(false)
      w.unmount()
    }

    const nonEditable: Array<{ overrides: Partial<StrategyItem>; reason: string }> = [
      { overrides: { enabled: true, state: 'Running' }, reason: '策略运行中，停止后才能编辑配置' },
      { overrides: { enabled: true, state: 'Starting' }, reason: '策略启动中，暂不可编辑配置' },
      { overrides: { enabled: true, state: 'Stopping' }, reason: '策略停止中，暂不可编辑配置' },
      { overrides: { enabled: true, state: 'Stopped' }, reason: '策略期望运行但当前已停止，暂不可编辑配置' },
      {
        overrides: { enabled: true, state: 'Crashed', restart_pending: true },
        reason: '策略崩溃后挂起重启中，暂不可编辑配置',
      },
    ]
    for (const { overrides, reason } of nonEditable) {
      const w = mountViewer(true, makeStrategy('stg_ro', overrides))
      await openConfig(w)
      const panel = w.find('[role="tabpanel"]')
      const pre = panel.find('[data-test="strategy-config-content"]')
      expect(pre.element.tagName).toBe('PRE')
      expect(pre.text()).toBe('{"x":1}')
      expect(panel.find('[data-test="strategy-config-readonly"]').text()).toContain('只读')
      expect(panel.find('[data-test="strategy-config-disabled-reason"]').text()).toBe(reason)
      expect(panel.find('[data-test="strategy-config-editor"]').exists()).toBe(false)
      expect(panel.find('[data-test="strategy-config-save-btn"]').exists()).toBe(false)
      w.unmount()
    }
  })

  it('保存成功：PUT 携带 content/etag，连点防重入；更新 etag 与常驻成功提示，第二次保存带新 etag', async () => {
    let resolveSave!: (value: StrategyConfigSaveResponse) => void
    vi.mocked(strategiesApi.saveConfig)
      .mockReturnValueOnce(new Promise<StrategyConfigSaveResponse>((resolve) => { resolveSave = resolve }))
      .mockResolvedValueOnce({ ok: true, etag: 'etag-3' })
    const w = mountViewer()
    await openConfig(w)
    const editor = w.find('[data-test="strategy-config-editor"]')
    await editor.setValue('{"x":2}\n')
    const saveBtn = w.find('[data-test="strategy-config-save-btn"]')
    expect(saveBtn.attributes('type')).toBe('button')
    await saveBtn.trigger('click')
    expect(saveBtn.attributes('disabled')).toBeDefined()
    expect(saveBtn.text()).toBe('保存中…')
    expect(strategiesApi.saveConfig).toHaveBeenCalledTimes(1)
    expect(strategiesApi.saveConfig).toHaveBeenLastCalledWith('stg_demo', {
      content: '{"x":2}\n', etag: 'etag-1',
    })
    await saveBtn.trigger('click')
    expect(strategiesApi.saveConfig).toHaveBeenCalledTimes(1)

    resolveSave({ ok: true, etag: 'etag-2' })
    await flushPromises()
    expect(saveBtn.attributes('disabled')).toBeUndefined()
    expect(saveBtn.text()).toBe('保存')
    const success = w.find('[data-test="strategy-config-save-success"]')
    expect(success.exists()).toBe(true)
    expect(success.attributes('role')).toBe('status')
    expect(success.text()).toBe('配置已保存')
    expect(w.find('[data-test="strategy-config-save-error"]').exists()).toBe(false)
    expect((w.find('[data-test="strategy-config-editor"]').element as HTMLTextAreaElement).value)
      .toBe('{"x":2}\n')

    await editor.setValue('{"x":3}\n')
    await saveBtn.trigger('click')
    await flushPromises()
    expect(strategiesApi.saveConfig).toHaveBeenCalledTimes(2)
    expect(strategiesApi.saveConfig).toHaveBeenLastCalledWith('stg_demo', {
      content: '{"x":3}\n', etag: 'etag-2',
    })
    expect(w.find('[data-test="strategy-config-save-success"]').text()).toBe('配置已保存')
    w.unmount()
  })

  it('保存失败分类：409 运行中 / 挂起重启、语法错误行列与原因、格式不支持、文件过大均展示可读文案并保留草稿', async () => {
    const cases: Array<{ label: string; error: ApiError; expected: string }> = [
      {
        label: 'strategy_running',
        error: new ApiError(409, { error: 'strategy running', code: 'strategy_running' }),
        expected: '策略运行中，停止后才能编辑配置',
      },
      {
        label: 'restart_pending',
        error: new ApiError(409, { error: 'restart pending', code: 'restart_pending' }),
        expected: '策略崩溃后挂起重启中，暂不可编辑配置',
      },
      {
        label: 'invalid_config_syntax',
        error: new ApiError(400, {
          error: 'unexpected token }', code: 'invalid_config_syntax', line: 3, column: 5,
        }),
        expected: '语法错误：第 3 行第 5 列 — unexpected token }',
      },
      {
        label: 'unsupported_config_format',
        error: new ApiError(400, { error: 'unsupported config format', code: 'unsupported_config_format' }),
        expected: '不支持的配置格式（仅支持 JSON / TOML / INI / YAML / TXT，XML 不支持）',
      },
      {
        label: 'config_too_large',
        error: new ApiError(413, { error: 'config too large', code: 'config_too_large' }),
        expected: '配置文件过大（超过 1 MiB）',
      },
    ]
    for (const c of cases) {
      vi.mocked(strategiesApi.saveConfig).mockRejectedValueOnce(c.error)
      const w = mountViewer()
      await openConfig(w)
      await w.find('[data-test="strategy-config-editor"]').setValue('{"draft":1}\n')
      await w.find('[data-test="strategy-config-save-btn"]').trigger('click')
      await flushPromises()
      const err = w.find('[data-test="strategy-config-save-error"]')
      expect(err.exists(), c.label).toBe(true)
      expect(err.attributes('role')).toBe('alert')
      expect(err.text()).toBe(c.expected)
      expect(err.text()).not.toContain(c.label)
      expect(w.find('[data-test="strategy-config-reload-btn"]').exists()).toBe(false)
      expect(w.find('[data-test="strategy-config-save-success"]').exists()).toBe(false)
      expect((w.find('[data-test="strategy-config-editor"]').element as HTMLTextAreaElement).value)
        .toBe('{"draft":1}\n')
      w.unmount()
    }
  })

  it('409 etag_mismatch：展示冲突提示与重新加载按钮；重新加载覆盖内容 / etag 并清错误，再保存带新 etag', async () => {
    const w = mountViewer()
    await openConfig(w)
    const editor = w.find('[data-test="strategy-config-editor"]')
    await editor.setValue('{"stale":true}\n')
    vi.mocked(strategiesApi.saveConfig).mockRejectedValueOnce(
      new ApiError(409, { error: 'etag mismatch', code: 'etag_mismatch' }),
    )
    await w.find('[data-test="strategy-config-save-btn"]').trigger('click')
    await flushPromises()
    const err = w.find('[data-test="strategy-config-save-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toContain('配置已被其他会话修改，请重新加载后再保存')
    expect(err.text()).not.toContain('etag_mismatch')
    expect(w.find('[data-test="strategy-config-save-success"]').exists()).toBe(false)
    expect((w.find('[data-test="strategy-config-editor"]').element as HTMLTextAreaElement).value)
      .toBe('{"stale":true}\n')
    const reloadBtn = w.find('[data-test="strategy-config-reload-btn"]')
    expect(reloadBtn.exists()).toBe(true)
    expect(reloadBtn.text()).toBe('重新加载')

    vi.mocked(strategiesApi.file).mockResolvedValueOnce({
      content: '{"fresh":true}\n', truncated: false, etag: 'etag-fresh',
    })
    await reloadBtn.trigger('click')
    await flushPromises()
    expect(strategiesApi.file).toHaveBeenLastCalledWith('stg_demo', 'config')
    expect(strategiesApi.file).toHaveBeenCalledTimes(3)
    expect((w.find('[data-test="strategy-config-editor"]').element as HTMLTextAreaElement).value)
      .toBe('{"fresh":true}\n')
    expect(w.find('[data-test="strategy-config-save-error"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-config-reload-btn"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-config-save-success"]').exists()).toBe(false)

    vi.mocked(strategiesApi.saveConfig).mockResolvedValueOnce({ ok: true, etag: 'etag-after' })
    await w.find('[data-test="strategy-config-save-btn"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.saveConfig).toHaveBeenLastCalledWith('stg_demo', {
      content: '{"fresh":true}\n', etag: 'etag-fresh',
    })
    w.unmount()
  })

  it('切换策略 / 关闭重开：重置草稿、etag、保存错误与成功态，并用新策略的 etag 保存', async () => {
    vi.mocked(strategiesApi.file).mockImplementation(async (id, kind) => {
      if (kind === 'config') {
        const content = id === 'stg_a' ? '{"a":1}\n' : '{"b":1}\n'
        return { content, truncated: false, etag: id === 'stg_a' ? 'etag-a1' : 'etag-b1' }
      }
      return { content: `source-${id}`, truncated: false }
    })
    vi.mocked(strategiesApi.saveConfig).mockResolvedValueOnce({ ok: true, etag: 'etag-a2' })
    const w = mountViewer(true, makeStrategy('stg_a'))
    await openConfig(w)
    await w.find('[data-test="strategy-config-editor"]').setValue('{"a":"dirty"}\n')
    await w.find('[data-test="strategy-config-save-btn"]').trigger('click')
    await flushPromises()
    expect(w.find('[data-test="strategy-config-save-success"]').exists()).toBe(true)

    await w.setProps({ strategy: makeStrategy('stg_b') })
    await flushPromises()
    expect(w.find('[data-test="strategy-config-save-success"]').exists()).toBe(false)
    await openConfig(w)
    const editorB = w.find('[data-test="strategy-config-editor"]')
    expect((editorB.element as HTMLTextAreaElement).value).toBe('{"b":1}\n')
    expect(w.find('[data-test="strategy-config-save-error"]').exists()).toBe(false)
    vi.mocked(strategiesApi.saveConfig).mockResolvedValueOnce({ ok: true, etag: 'etag-b2' })
    await w.find('[data-test="strategy-config-save-btn"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.saveConfig).toHaveBeenLastCalledWith('stg_b', {
      content: '{"b":1}\n', etag: 'etag-b1',
    })
    expect(w.find('[data-test="strategy-config-save-success"]').exists()).toBe(true)

    // 未保存草稿 + 成功态在关闭重开后重置，并重新拉取配置
    await editorB.setValue('{"b":"unsaved"}\n')
    await w.setProps({ open: false })
    await flushPromises()
    expect(w.find('[data-test="strategy-config-save-success"]').exists()).toBe(false)
    vi.mocked(strategiesApi.file).mockImplementation(async (id, kind) => {
      if (kind === 'config') return { content: '{"b":2}\n', truncated: false, etag: 'etag-b3' }
      return { content: `source-${id}`, truncated: false }
    })
    await w.setProps({ open: true })
    await flushPromises()
    await openConfig(w)
    const reopened = w.find('[data-test="strategy-config-editor"]')
    expect((reopened.element as HTMLTextAreaElement).value).toBe('{"b":2}\n')
    expect(w.find('[data-test="strategy-config-save-success"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-config-save-error"]').exists()).toBe(false)
    vi.mocked(strategiesApi.saveConfig).mockResolvedValueOnce({ ok: true, etag: 'etag-b4' })
    await w.find('[data-test="strategy-config-save-btn"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.saveConfig).toHaveBeenLastCalledWith('stg_b', {
      content: '{"b":2}\n', etag: 'etag-b3',
    })
    w.unmount()
  })

  it('策略实时变为不可编辑：编辑器转只读、显示禁用原因、隐藏保存按钮并保留草稿 / etag；重新可编辑保留草稿', async () => {
    const w = mountViewer(true, makeStrategy('stg_live'))
    await openConfig(w)
    await w.find('[data-test="strategy-config-editor"]').setValue('{"draft":1}\n')

    await w.setProps({ strategy: makeStrategy('stg_live', { enabled: true, state: 'Running' }) })
    await flushPromises()
    const disabledEditor = w.find('[data-test="strategy-config-editor"]')
    expect(disabledEditor.exists()).toBe(true)
    expect(disabledEditor.attributes('disabled')).toBeDefined()
    expect((disabledEditor.element as HTMLTextAreaElement).value).toBe('{"draft":1}\n')
    expect(w.find('[data-test="strategy-config-disabled-reason"]').text())
      .toBe('策略运行中，停止后才能编辑配置')
    expect(w.find('[data-test="strategy-config-readonly"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-config-save-btn"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-config-content"]').exists()).toBe(false)

    await w.setProps({ strategy: makeStrategy('stg_live', { enabled: false, state: 'Stopped' }) })
    await flushPromises()
    const enabledEditor = w.find('[data-test="strategy-config-editor"]')
    expect(enabledEditor.attributes('disabled')).toBeUndefined()
    expect((enabledEditor.element as HTMLTextAreaElement).value).toBe('{"draft":1}\n')
    expect(w.find('[data-test="strategy-config-disabled-reason"]').exists()).toBe(false)
    vi.mocked(strategiesApi.saveConfig).mockResolvedValueOnce({ ok: true, etag: 'etag-2' })
    await w.find('[data-test="strategy-config-save-btn"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.saveConfig).toHaveBeenLastCalledWith('stg_live', {
      content: '{"draft":1}\n', etag: 'etag-1',
    })
    w.unmount()
  })

  it('初始不可编辑仅只读；策略变为可编辑后挂载编辑器并保留载入内容', async () => {
    const w = mountViewer(true, makeStrategy('stg_init_ro', { enabled: true, state: 'Running' }))
    await openConfig(w)
    expect(w.find('[data-test="strategy-config-editor"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-config-content"]').text()).toBe('{"x":1}')
    expect(w.find('[data-test="strategy-config-disabled-reason"]').text())
      .toBe('策略运行中，停止后才能编辑配置')

    await w.setProps({ strategy: makeStrategy('stg_init_ro', { enabled: false, state: 'Stopped' }) })
    await flushPromises()
    const editor = w.find('[data-test="strategy-config-editor"]')
    expect(editor.exists()).toBe(true)
    expect((editor.element as HTMLTextAreaElement).value).toBe('{"x":1}\n')
    expect(w.find('[data-test="strategy-config-content"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-config-disabled-reason"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-config-save-btn"]').exists()).toBe(true)
    w.unmount()
  })

  it('重新加载的过期响应在切换策略后不覆盖新策略配置', async () => {
    let resolveReload!: (value: StrategyFileResponse) => void
    const w = mountViewer(true, makeStrategy('stg_a'))
    await openConfig(w)
    vi.mocked(strategiesApi.saveConfig).mockRejectedValueOnce(
      new ApiError(409, { error: 'etag mismatch', code: 'etag_mismatch' }),
    )
    await w.find('[data-test="strategy-config-save-btn"]').trigger('click')
    await flushPromises()
    vi.mocked(strategiesApi.file).mockReturnValueOnce(
      new Promise<StrategyFileResponse>((resolve) => { resolveReload = resolve }),
    )
    await w.find('[data-test="strategy-config-reload-btn"]').trigger('click')
    expect(w.find('[data-test="strategy-config-reload-btn"]').attributes('disabled')).toBeDefined()

    await w.setProps({ strategy: makeStrategy('stg_b') })
    await flushPromises()
    await openConfig(w)
    expect((w.find('[data-test="strategy-config-editor"]').element as HTMLTextAreaElement).value)
      .toBe('{"x":1}\n')

    resolveReload({ content: '{"stale":true}\n', truncated: false, etag: 'etag-stale' })
    await flushPromises()
    expect((w.find('[data-test="strategy-config-editor"]').element as HTMLTextAreaElement).value)
      .toBe('{"x":1}\n')
    expect(w.find('[data-test="strategy-config-save-error"]').exists()).toBe(false)
    w.unmount()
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

  it('配置编辑器懒加载（#1009）：defineAsyncComponent 动态 import，加载中 / 加载失败有可见文本', () => {
    const source = readFileSync(join(strategyDir, 'StrategyContentViewer.vue'), 'utf8')
    expect(source).toMatch(/defineAsyncComponent\(/)
    expect(source).toMatch(/import\(['"]@\/components\/strategy\/StrategyConfigEditor\.vue['"]\)/)
    const fallbackSource = readFileSync(join(strategyDir, 'StrategyConfigEditorFallbacks.ts'), 'utf8')
    expect(source).toContain('StrategyConfigEditorFallbacks')
    expect(fallbackSource).toContain('正在加载配置编辑器')
    expect(fallbackSource).toContain('配置编辑器加载失败')
    const editorSource = readFileSync(join(strategyDir, 'StrategyConfigEditor.vue'), 'utf8')
    expect(editorSource).not.toMatch(/\bv-html\s*=/)
    expect(editorSource).toContain("from 'codemirror'")
  })
})
