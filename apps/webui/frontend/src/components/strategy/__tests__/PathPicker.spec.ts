import { describe, it, expect, vi, beforeEach } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import PathPicker from '../PathPicker.vue'
import type { StrategyPathBrowseResponse } from '@/types/api'

// 共享路径选择器（#1379，契约 rest §2.14「路径浏览」/ §4「路径选择器与路径字段浏览」；
// ADR 0102；DESIGN Strategy management form「Path browsing」）：
// 只读服务端文件系统浏览 + 选中只 emit（不调用提交 API）；file / dir 两模式；
// 起始目录取当前输入值所在目录、无效初始值回退默认起点（仅初始回退）；进目录 / 回上级 /
// 面包屑 / roots 切盘；错误与加载态可区分；触屏 44px 命中区由共享 .ds-btn + 本组件 coarse 规则覆盖。
vi.mock('@/api/strategies', () => ({
  strategiesApi: {
    pathBrowse: vi.fn(),
  },
}))

const ModalStub = {
  props: ['open', 'title'],
  emits: ['close'],
  template: '<div v-if="open" class="modal-stub"><slot /><slot name="footer" /></div>',
}

const DEFAULT_RESPONSE: StrategyPathBrowseResponse = {
  path: '/data',
  parent: '/',
  roots: ['/'],
  entries: [
    { name: 'sub', path: '/data/sub', kind: 'dir' },
    { name: 'stg_demo', path: '/data/stg_demo', kind: 'file' },
  ],
}

function makeResponse(overrides: Partial<StrategyPathBrowseResponse> = {}): StrategyPathBrowseResponse {
  return { ...DEFAULT_RESPONSE, ...overrides }
}

function deferred<T>() {
  let resolve!: (value: T) => void
  let reject!: (reason: unknown) => void
  const promise = new Promise<T>((res, rej) => { resolve = res; reject = rej })
  return { promise, resolve, reject }
}

interface PickerProps {
  open?: boolean
  mode?: 'file' | 'dir'
  initialPath?: string
  title?: string
}

function mountPicker(props: PickerProps = {}): VueWrapper {
  return mount(PathPicker, {
    props: {
      open: true,
      mode: 'file',
      initialPath: '',
      ...props,
    },
    global: { stubs: { Modal: ModalStub } },
  })
}

beforeEach(() => {
  vi.clearAllMocks()
})

// ===== 打开与起始目录 =====

describe('PathPicker · 起始目录（契约 rest §2.14「路径浏览」/ DESIGN Path browsing）', () => {
  it('file 模式从 initialPath 的目录部分开始', async () => {
    vi.mocked(strategiesApi.pathBrowse).mockResolvedValueOnce(makeResponse())
    const w = mountPicker({ mode: 'file', initialPath: '/data/strategies/stg_demo.py' })
    await flushPromises()

    expect(strategiesApi.pathBrowse).toHaveBeenCalledTimes(1)
    expect(strategiesApi.pathBrowse).toHaveBeenCalledWith('/data/strategies')
    expect(w.find('[data-test="path-picker-path"]').text()).toBe('/data')
    expect(w.find('[data-test="path-picker-entry-sub"]').exists()).toBe(true)
    expect(w.find('[data-test="path-picker-entry-stg_demo"]').exists()).toBe(true)
    w.unmount()

    // Windows 反斜杠分隔与盘符根：C:\dir\stg.exe → C:\dir；/stg.exe → POSIX 根 /
    vi.mocked(strategiesApi.pathBrowse).mockClear()
    vi.mocked(strategiesApi.pathBrowse)
      .mockResolvedValueOnce(makeResponse({ path: 'C:\\dir', parent: 'C:\\', roots: ['C:\\'], entries: [] }))
      .mockResolvedValueOnce(makeResponse({ path: '/', parent: null, roots: ['/'], entries: [] }))
    const win = mountPicker({ mode: 'file', initialPath: 'C:\\dir\\stg.exe' })
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(1, 'C:\\dir')
    win.unmount()

    const root = mountPicker({ mode: 'file', initialPath: '/stg.exe' })
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(2, '/')
    expect(root.find('[data-test="path-picker-error"]').exists()).toBe(false)
    root.unmount()
  })

  it('file 模式空串 / 无分隔符输入走默认起点（无参调用）', async () => {
    vi.mocked(strategiesApi.pathBrowse)
      .mockResolvedValue(makeResponse({ path: '/', parent: null, entries: [] }))
    const w = mountPicker({ mode: 'file', initialPath: '' })
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenCalledWith()
    expect(w.find('[data-test="path-picker-path"]').text()).toBe('/')
    w.unmount()

    vi.mocked(strategiesApi.pathBrowse).mockClear()
    const w2 = mountPicker({ mode: 'file', initialPath: 'stg_demo' })
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenCalledWith()
    w2.unmount()
  })

  it('dir 模式把去掉末尾分隔符的绝对路径作为起点（POSIX / Windows）', async () => {
    vi.mocked(strategiesApi.pathBrowse)
      .mockResolvedValueOnce(makeResponse({ path: '/data/strategies', parent: '/data' }))
      .mockResolvedValueOnce(makeResponse({
        path: 'C:\\Users',
        parent: 'C:\\',
        roots: ['C:\\', 'D:\\'],
        entries: [],
      }))
    const w = mountPicker({ mode: 'dir', initialPath: '/data/strategies/' })
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(1, '/data/strategies')
    expect(w.find('[data-test="path-picker-path"]').text()).toBe('/data/strategies')
    w.unmount()

    const win = mountPicker({ mode: 'dir', initialPath: 'C:\\Users\\' })
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(2, 'C:\\Users')
    expect(win.find('[data-test="path-picker-path"]').text()).toBe('C:\\Users')
    win.unmount()
  })

  it('dir 模式相对路径等非绝对输入直接走默认起点（无参调用）', async () => {
    vi.mocked(strategiesApi.pathBrowse)
      .mockResolvedValue(makeResponse({ path: '/', parent: null, entries: [] }))
    const w = mountPicker({ mode: 'dir', initialPath: 'relative/dir' })
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenCalledTimes(1)
    expect(strategiesApi.pathBrowse).toHaveBeenCalledWith()
    w.unmount()

    vi.mocked(strategiesApi.pathBrowse).mockClear()
    const w2 = mountPicker({ mode: 'dir', initialPath: 'not-absolute' })
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenCalledWith()
    w2.unmount()
  })

  it('初始起点请求失败（400 invalid_path / 404 file_not_found）回退默认起点', async () => {
    vi.mocked(strategiesApi.pathBrowse)
      .mockRejectedValueOnce(new ApiError(400, { error: 'invalid path', code: 'invalid_path' }))
      .mockResolvedValueOnce(makeResponse({ path: '/', parent: null, entries: [] }))
    const w = mountPicker({ mode: 'file', initialPath: 'relative/stg_demo' })
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenCalledTimes(2)
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(1, 'relative')
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(2)
    expect(w.find('[data-test="path-picker-path"]').text()).toBe('/')
    expect(w.find('[data-test="path-picker-error"]').exists()).toBe(false)
    w.unmount()

    vi.mocked(strategiesApi.pathBrowse).mockClear()
    vi.mocked(strategiesApi.pathBrowse)
      .mockRejectedValueOnce(new ApiError(404, { error: 'file not found', code: 'file_not_found' }))
      .mockResolvedValueOnce(makeResponse({ path: '/', parent: null, entries: [] }))
    const w2 = mountPicker({ mode: 'dir', initialPath: '/no/such/dir' })
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenCalledTimes(2)
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(1, '/no/such/dir')
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(2)
    expect(w2.find('[data-test="path-picker-path"]').text()).toBe('/')
    w2.unmount()
  })

  it('打开时重置上次状态；关闭后按新 initialPath 重开重新加载并清空旧条目 / 错误', async () => {
    vi.mocked(strategiesApi.pathBrowse)
      .mockResolvedValueOnce(makeResponse({ path: '/a', parent: '/', entries: [
        { name: 'only_a', path: '/a/only_a', kind: 'file' },
      ] }))
      .mockResolvedValueOnce(makeResponse({ path: '/b', parent: '/', entries: [
        { name: 'only_b', path: '/b/only_b', kind: 'dir' },
      ] }))
    const w = mountPicker({ open: false, mode: 'file', initialPath: '/a/x' })
    await nextTick()
    expect(strategiesApi.pathBrowse).not.toHaveBeenCalled()

    await w.setProps({ open: true })
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(1, '/a')
    expect(w.find('[data-test="path-picker-path"]').text()).toBe('/a')
    expect(w.find('[data-test="path-picker-entry-only_a"]').exists()).toBe(true)

    await w.setProps({ open: false })
    await nextTick()
    await w.setProps({ open: true, initialPath: '/b/x' })
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(2, '/b')
    expect(w.find('[data-test="path-picker-path"]').text()).toBe('/b')
    expect(w.find('[data-test="path-picker-entry-only_b"]').exists()).toBe(true)
    expect(w.find('[data-test="path-picker-entry-only_a"]').exists()).toBe(false)
    w.unmount()
  })

  it('重新打开时清空上次错误态', async () => {
    vi.mocked(strategiesApi.pathBrowse)
      .mockRejectedValueOnce(new ApiError(403, { error: 'admin required', code: 'admin_required' }))
      .mockResolvedValueOnce(makeResponse())
    const w = mountPicker({ open: false, mode: 'file', initialPath: '' })
    await w.setProps({ open: true })
    await flushPromises()
    expect(w.find('[data-test="path-picker-error"]').exists()).toBe(true)

    await w.setProps({ open: false })
    await nextTick()
    await w.setProps({ open: true })
    await flushPromises()
    expect(w.find('[data-test="path-picker-error"]').exists()).toBe(false)
    expect(w.find('[data-test="path-picker-entry-sub"]').exists()).toBe(true)
    w.unmount()
  })
})

// ===== 导航：进目录 / 选文件 / 上级 =====

describe('PathPicker · 导航与选中（契约 rest §2.14「路径浏览」/ §4）', () => {
  it('点击目录条目进入该目录并刷新列表', async () => {
    vi.mocked(strategiesApi.pathBrowse)
      .mockResolvedValueOnce(makeResponse())
      .mockResolvedValueOnce(makeResponse({
        path: '/data/sub',
        parent: '/data',
        entries: [{ name: 'deep.txt', path: '/data/sub/deep.txt', kind: 'file' }],
      }))
    const w = mountPicker()
    await flushPromises()

    await w.find('[data-test="path-picker-entry-sub"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(2, '/data/sub')
    expect(w.find('[data-test="path-picker-path"]').text()).toBe('/data/sub')
    expect(w.find('[data-test="path-picker-entry-deep.txt"]').exists()).toBe(true)
    w.unmount()
  })

  it('file 模式点击文件条目 emit select + close，且不再请求 / 不调用提交 API', async () => {
    vi.mocked(strategiesApi.pathBrowse).mockResolvedValueOnce(makeResponse())
    const w = mountPicker({ mode: 'file' })
    await flushPromises()

    await w.find('[data-test="path-picker-entry-stg_demo"]').trigger('click')
    await nextTick()
    expect(w.emitted('select')).toEqual([['/data/stg_demo']])
    expect(w.emitted('close')).toHaveLength(1)
    expect(strategiesApi.pathBrowse).toHaveBeenCalledTimes(1)
    w.unmount()
  })

  it('dir 模式点击文件条目不选中（不 emit select / close）', async () => {
    vi.mocked(strategiesApi.pathBrowse).mockResolvedValueOnce(makeResponse())
    const w = mountPicker({ mode: 'dir' })
    await flushPromises()

    await w.find('[data-test="path-picker-entry-stg_demo"]').trigger('click')
    await nextTick()
    expect(w.emitted('select')).toBeUndefined()
    expect(w.emitted('close')).toBeUndefined()
    expect(strategiesApi.pathBrowse).toHaveBeenCalledTimes(1)
    w.unmount()
  })

  it('回上级使用响应 parent；parent 为 null 时按钮禁用', async () => {
    vi.mocked(strategiesApi.pathBrowse)
      .mockResolvedValueOnce(makeResponse({ path: '/data', parent: '/' }))
      .mockResolvedValueOnce(makeResponse({ path: '/', parent: null, entries: [] }))
    const w = mountPicker()
    await flushPromises()

    const up = w.find('[data-test="path-picker-up"]')
    expect(up.attributes('disabled')).toBeUndefined()
    await up.trigger('click')
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(2, '/')
    expect(w.find('[data-test="path-picker-path"]').text()).toBe('/')

    const upAfter = w.find('[data-test="path-picker-up"]')
    expect(upAfter.attributes('disabled')).toBeDefined()
    await upAfter.trigger('click')
    await nextTick()
    expect(strategiesApi.pathBrowse).toHaveBeenCalledTimes(2)
    w.unmount()
  })
})

// ===== 面包屑 / 路径显示 / roots =====

describe('PathPicker · 面包屑与 roots 切盘（契约 rest §2.14「路径浏览」/ DESIGN Path browsing）', () => {
  it('POSIX 面包屑显示各段（含根），点击某段回跳对应绝对路径', async () => {
    vi.mocked(strategiesApi.pathBrowse)
      .mockResolvedValueOnce(makeResponse({
        path: '/data/strategies/alpha',
        parent: '/data/strategies',
        entries: [],
      }))
      .mockResolvedValueOnce(makeResponse({ path: '/data', parent: '/', entries: [] }))
    const w = mountPicker()
    await flushPromises()

    const crumbs = w.findAll('[data-test^="path-picker-breadcrumb-"]')
    expect(crumbs.map(c => c.text())).toEqual(['/', 'data', 'strategies', 'alpha'])
    expect(crumbs[0].attributes('data-test')).toBe('path-picker-breadcrumb-0')
    expect(crumbs[crumbs.length - 1].attributes('aria-current')).toBe('page')

    await w.find('[data-test="path-picker-breadcrumb-1"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(2, '/data')
    expect(w.find('[data-test="path-picker-path"]').text()).toBe('/data')
    w.unmount()
  })

  it('Windows 面包屑生成盘符根与反斜杠前缀，点击盘符根回跳 C:\\', async () => {
    vi.mocked(strategiesApi.pathBrowse)
      .mockResolvedValueOnce(makeResponse({
        path: 'C:\\Users\\admin',
        parent: 'C:\\Users',
        roots: ['C:\\', 'D:\\'],
        entries: [],
      }))
      .mockResolvedValueOnce(makeResponse({
        path: 'C:\\',
        parent: null,
        roots: ['C:\\', 'D:\\'],
        entries: [],
      }))
    const w = mountPicker({ mode: 'dir' })
    await flushPromises()

    const crumbs = w.findAll('[data-test^="path-picker-breadcrumb-"]')
    expect(crumbs.map(c => c.text())).toEqual(['C:\\', 'Users', 'admin'])
    expect(w.find('[data-test="path-picker-path"]').text()).toBe('C:\\Users\\admin')

    // 逐段前缀路径：点击 Users → C:\Users；点击盘符根 → C:\
    await w.find('[data-test="path-picker-breadcrumb-1"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(2, 'C:\\Users')

    await w.find('[data-test="path-picker-breadcrumb-0"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(3, 'C:\\')
    w.unmount()
  })

  it('roots 渲染为可点按钮：POSIX 点击 / 切换；Windows path=null 显示「请选择磁盘」与盘符列表', async () => {
    vi.mocked(strategiesApi.pathBrowse)
      .mockResolvedValueOnce(makeResponse({
        path: null,
        parent: null,
        roots: ['C:\\', 'D:\\'],
        entries: [],
      }))
      .mockResolvedValueOnce(makeResponse({
        path: 'C:\\',
        parent: null,
        roots: ['C:\\', 'D:\\'],
        entries: [{ name: 'Windows', path: 'C:\\Windows', kind: 'dir' }],
      }))
    const w = mountPicker({ mode: 'file', initialPath: '' })
    await flushPromises()

    expect(w.find('[data-test="path-picker-path"]').text()).toBe('请选择磁盘')
    const rootButtons = w.findAll('[data-test^="path-picker-root-"]')
    expect(rootButtons.map(b => b.text())).toEqual(['C:\\', 'D:\\'])
    expect(rootButtons[0].attributes('data-test')).toBe('path-picker-root-C:\\')

    await rootButtons[0].trigger('click')
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(2, 'C:\\')
    expect(w.find('[data-test="path-picker-path"]').text()).toBe('C:\\')
    expect(w.find('[data-test="path-picker-entry-Windows"]').exists()).toBe(true)
    w.unmount()

    vi.mocked(strategiesApi.pathBrowse).mockClear()
    vi.mocked(strategiesApi.pathBrowse).mockResolvedValueOnce(makeResponse({
      path: '/',
      parent: null,
      roots: ['/'],
      entries: [],
    }))
    const posix = mountPicker({ mode: 'dir', initialPath: '' })
    await flushPromises()
    const root = posix.find('[data-test="path-picker-root-/"]')
    expect(root.exists()).toBe(true)
    await root.trigger('click')
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(2, '/')
    posix.unmount()
  })

  it('目录模式 footer 有「选择当前目录」，path 非 null 可用；file 模式不渲染该按钮', async () => {
    vi.mocked(strategiesApi.pathBrowse).mockResolvedValueOnce(makeResponse({ path: '/data', parent: '/' }))
    const dir = mountPicker({ mode: 'dir' })
    await flushPromises()
    const select = dir.find('[data-test="path-picker-select-current"]')
    expect(select.exists()).toBe(true)
    expect(select.text()).toBe('选择当前目录')
    expect(select.attributes('disabled')).toBeUndefined()
    await select.trigger('click')
    await nextTick()
    expect(dir.emitted('select')).toEqual([['/data']])
    expect(dir.emitted('close')).toHaveLength(1)
    dir.unmount()

    vi.mocked(strategiesApi.pathBrowse).mockResolvedValueOnce(makeResponse({
      path: null, parent: null, roots: ['C:\\'], entries: [],
    }))
    const winDefault = mountPicker({ mode: 'dir' })
    await flushPromises()
    const disabledSelect = winDefault.find('[data-test="path-picker-select-current"]')
    expect(disabledSelect.exists()).toBe(true)
    expect(disabledSelect.attributes('disabled')).toBeDefined()
    await disabledSelect.trigger('click')
    await nextTick()
    expect(winDefault.emitted('select')).toBeUndefined()
    winDefault.unmount()

    vi.mocked(strategiesApi.pathBrowse).mockResolvedValueOnce(makeResponse())
    const file = mountPicker({ mode: 'file' })
    await flushPromises()
    expect(file.find('[data-test="path-picker-select-current"]').exists()).toBe(false)
    file.unmount()
  })
})

// ===== 加载 / 错误 / 标题 =====

describe('PathPicker · 加载态、错误态与标题（契约 rest §2.14「路径浏览」）', () => {
  it('加载中显示 role=status 状态文本，完成后消失', async () => {
    const d = deferred<StrategyPathBrowseResponse>()
    vi.mocked(strategiesApi.pathBrowse).mockReturnValueOnce(d.promise)
    const w = mountPicker({ mode: 'file', initialPath: '' })
    await nextTick()
    const loading = w.find('[data-test="path-picker-loading"]')
    expect(loading.exists()).toBe(true)
    expect(loading.attributes('role')).toBe('status')

    d.resolve(makeResponse())
    await flushPromises()
    expect(w.find('[data-test="path-picker-loading"]').exists()).toBe(false)
    expect(w.find('[data-test="path-picker-path"]').text()).toBe('/data')
    w.unmount()
  })

  it('加载失败显示 ds-alert--danger / role=alert 的中文错误（403 admin_required → 需要管理员权限）', async () => {
    vi.mocked(strategiesApi.pathBrowse)
      .mockRejectedValue(new ApiError(403, { error: 'admin required', code: 'admin_required' }))
    const w = mountPicker({ mode: 'file', initialPath: '' })
    await flushPromises()

    const err = w.find('[data-test="path-picker-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.classes()).toContain('ds-alert')
    expect(err.classes()).toContain('ds-alert--danger')
    expect(err.text()).toBe('需要管理员权限')
    expect(w.find('[data-test="path-picker-loading"]').exists()).toBe(false)
    // admin_required 不回退默认起点（避免无意义二次请求）
    expect(strategiesApi.pathBrowse).toHaveBeenCalledTimes(1)
    w.unmount()
  })

  it('导航失败不回退默认起点：保留原列表 / 路径与原可操作入口，显示错误并可重试', async () => {
    vi.mocked(strategiesApi.pathBrowse)
      .mockResolvedValueOnce(makeResponse())
      .mockRejectedValueOnce(new ApiError(403, { error: 'file forbidden', code: 'file_forbidden' }))
      .mockResolvedValueOnce(makeResponse({
        path: '/data/sub',
        parent: '/data',
        entries: [],
      }))
    const w = mountPicker({ mode: 'file' })
    await flushPromises()

    await w.find('[data-test="path-picker-entry-sub"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenCalledTimes(2)
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(2, '/data/sub')
    const err = w.find('[data-test="path-picker-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toBe('无权访问该目录')
    // 原路径保留，列表仍渲染（错误不吞掉可用操作）
    expect(w.find('[data-test="path-picker-path"]').text()).toBe('/data')
    expect(w.find('[data-test="path-picker-entry-sub"]').exists()).toBe(true)
    expect(w.find('[data-test="path-picker-up"]').attributes('disabled')).toBeUndefined()
    expect(w.find('[data-test="path-picker-breadcrumb-0"]').exists()).toBe(true)

    // 重试重新请求失败的那次路径（不请求默认起点）
    await w.find('[data-test="path-picker-retry"]').trigger('click')
    await flushPromises()
    expect(strategiesApi.pathBrowse).toHaveBeenCalledTimes(3)
    expect(strategiesApi.pathBrowse).toHaveBeenNthCalledWith(3, '/data/sub')
    expect(w.find('[data-test="path-picker-path"]').text()).toBe('/data/sub')
    expect(w.find('[data-test="path-picker-error"]').exists()).toBe(false)
    w.unmount()
  })

  it('Modal 标题默认「选择文件」/「选择目录」，可被 title 覆盖；Modal 关闭事件透传为 close', async () => {
    vi.mocked(strategiesApi.pathBrowse).mockResolvedValue(makeResponse())
    const file = mountPicker({ mode: 'file' })
    await flushPromises()
    expect(file.findComponent(ModalStub).props('title')).toBe('选择文件')
    await file.findComponent(ModalStub).vm.$emit('close')
    await nextTick()
    expect(file.emitted('close')).toHaveLength(1)
    file.unmount()

    const dir = mountPicker({ mode: 'dir', title: '选择日志目录' })
    await flushPromises()
    expect(dir.findComponent(ModalStub).props('title')).toBe('选择日志目录')
    dir.unmount()

    const defaultDir = mountPicker({ mode: 'dir' })
    await flushPromises()
    expect(defaultDir.findComponent(ModalStub).props('title')).toBe('选择目录')
    defaultDir.unmount()
  })
})
