// 策略配置 CodeMirror 6 编辑器（#1009 / #1314，契约 rest §2.14「配置保存」/ §4）：
// 真实挂载 EditorView：初始内容、v-model 编辑回发、外部 modelValue 替换、
// disabled 只读（Compartment 可重配）、format 语法扩展、unmount 销毁；
// #1314：语言高亮经 strategyFileLanguages 动态懒加载（不静态 import 语言包），
// 未知格式 plaintext，语言包加载失败降级纯文本不崩。
import { describe, it, expect, afterEach, beforeEach, vi } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { EditorView } from '@codemirror/view'
import { highlightingFor } from '@codemirror/language'
import { tags } from '@lezer/highlight'
import StrategyConfigEditor from '../StrategyConfigEditor.vue'
import { loadStrategyFileLanguage } from '@/components/strategy/strategyFileLanguages'

vi.mock('@/components/strategy/strategyFileLanguages', async (importOriginal) => {
  const actual = await importOriginal<typeof import('../strategyFileLanguages')>()
  return {
    ...actual,
    loadStrategyFileLanguage: vi.fn(actual.loadStrategyFileLanguage),
  }
})

function editorView(w: VueWrapper): EditorView {
  const dom = w.find('.cm-editor').element as HTMLElement
  const view = EditorView.findFromDOM(dom)
  expect(view, '未找到 EditorView').toBeTruthy()
  return view!
}

function dataLanguage(w: VueWrapper): string | undefined {
  return w.find('[data-test="strategy-config-editor"]').attributes('data-language')
}

async function settleTheme(): Promise<void> {
  await new Promise((resolve) => setTimeout(resolve, 0))
  await nextTick()
}

function keywordClass(view: EditorView): string {
  const cls = highlightingFor(view.state, [tags.keyword])
  expect(cls, 'keyword 应有高亮样式 class').toBeTruthy()
  return cls ?? ''
}

describe('StrategyConfigEditor（#1009，真实 CodeMirror 6 挂载）', () => {
  const wrappers: VueWrapper[] = []

  function mountEditor(props: Record<string, unknown> = {}): VueWrapper {
    const w = mount(StrategyConfigEditor, {
      props: { modelValue: '{"x":1}\n', ariaLabel: '策略配置编辑器', ...props },
      attachTo: document.body,
    })
    wrappers.push(w)
    return w
  }

  beforeEach(() => {
    vi.mocked(loadStrategyFileLanguage).mockClear()
  })

  afterEach(() => {
    while (wrappers.length) wrappers.pop()!.unmount()
    document.body.innerHTML = ''
    document.documentElement.classList.remove('dark', 'light')
  })

  it('#1373：GitHub Light/Dark 高亮随 html.dark 切换；选区主题注入；unmount 断开主题观察', async () => {
    const disconnectSpy = vi.spyOn(MutationObserver.prototype, 'disconnect')
    try {
      // 本 describe 首个 EditorView 挂载：挂载前 head 里不应已有选区主题样式（否则断言无判别力）
      const headStyles = (): string =>
        Array.from(document.head.querySelectorAll('style'))
          .map((style) => style.textContent ?? '')
          .join('\n')
      expect(headStyles(), '挂载前不应已有选区主题样式').not.toContain('var(--selection-bg)')

      const w = mountEditor()
      await nextTick()
      const view = editorView(w)

      // 浅色：GitHub Light keyword 色；选区主题的 var() 引用已注入
      expect(view.state.facet(EditorView.darkTheme)).toBe(false)
      const lightKeyword = keywordClass(view)
      const styles = headStyles()
      expect(styles).toContain('var(--selection-bg)')
      expect(styles).toContain('var(--selection-fg)')

      // 切到深色：darkTheme flag 与 keyword 高亮样式都切换
      document.documentElement.classList.add('dark')
      await settleTheme()
      expect(view.state.facet(EditorView.darkTheme)).toBe(true)
      const darkKeyword = keywordClass(view)
      expect(darkKeyword).not.toBe(lightKeyword)

      // 移除 dark 回到浅色
      document.documentElement.classList.remove('dark')
      await settleTheme()
      expect(view.state.facet(EditorView.darkTheme)).toBe(false)
      expect(keywordClass(view)).toBe(lightKeyword)

      // unmount 断开 MutationObserver，之后 class 变化不再触发 dispatch
      const dispatchSpy = vi.spyOn(view, 'dispatch')
      w.unmount()
      wrappers.pop()
      expect(disconnectSpy).toHaveBeenCalled()
      document.documentElement.classList.add('dark')
      await settleTheme()
      expect(dispatchSpy).not.toHaveBeenCalled()
    } finally {
      disconnectSpy.mockRestore()
    }
  })

  it('挂载出 .cm-content，渲染初始文档与 aria-label；JSON / YAML / 纯文本格式均可挂载', async () => {
    const w = mountEditor({ format: '/data/stg/config.json' })
    await nextTick()
    const content = w.find('.cm-content')
    expect(content.exists()).toBe(true)
    expect(content.text()).toContain('{"x":1}')
    expect(content.attributes('aria-label')).toBe('策略配置编辑器')
    expect(w.findAll('.cm-line').length).toBeGreaterThan(0)

    await w.setProps({ format: '/data/stg/config.yaml' })
    await nextTick()
    expect(w.find('.cm-content').text()).toContain('{"x":1}')

    await w.setProps({ format: 'toml' })
    await nextTick()
    expect(w.find('.cm-content').text()).toContain('{"x":1}')
  })

  it('编辑派发 update:modelValue；外部 modelValue 变化且不同于当前文档时替换文档', async () => {
    const w = mountEditor()
    await nextTick()
    const view = editorView(w)
    view.dispatch({ changes: { from: 0, to: view.state.doc.length, insert: '{"x":2}\n' } })
    await nextTick()
    const emittedAfterEdit = w.emitted('update:modelValue')!
    expect(emittedAfterEdit[emittedAfterEdit.length - 1]).toEqual(['{"x":2}\n'])
    expect(w.find('.cm-content').text()).toContain('{"x":2}')

    const countBeforeExternal = w.emitted('update:modelValue')!.length
    await w.setProps({ modelValue: '{"y":3}\n' })
    await nextTick()
    expect(w.find('.cm-content').text()).toContain('{"y":3}')
    expect(w.find('.cm-content').text()).not.toContain('{"x":2}')
    expect(view.state.doc.toString()).toBe('{"y":3}\n')
    // 外部替换不触发回发
    expect(w.emitted('update:modelValue')!.length).toBe(countBeforeExternal)

    // 与当前文档相同的 modelValue 不重派发
    await w.setProps({ modelValue: '{"y":3}\n' })
    await nextTick()
    expect(view.state.doc.toString()).toBe('{"y":3}\n')
    expect(w.emitted('update:modelValue')!.length).toBe(countBeforeExternal)
  })

  it('disabled 不可编辑（readOnly + editable=false），动态切换可重配；禁用时外部更新仍替换文档', async () => {
    const w = mountEditor({ disabled: true })
    await nextTick()
    let content = w.find('.cm-content')
    expect(content.attributes('contenteditable')).toBe('false')
    let view = editorView(w)
    expect(view.state.readOnly).toBe(true)
    expect(view.state.facet(EditorView.editable)).toBe(false)

    // 禁用时外部 modelValue 变化仍替换文档（重载 / 切换策略）
    await w.setProps({ modelValue: '{"reloaded":true}\n' })
    await nextTick()
    expect(w.find('.cm-content').text()).toContain('{"reloaded":true}')
    expect(w.emitted('update:modelValue')).toBeUndefined()

    // 重新可编辑
    await w.setProps({ disabled: false })
    await nextTick()
    content = w.find('.cm-content')
    expect(content.attributes('contenteditable')).toBe('true')
    view = editorView(w)
    expect(view.state.readOnly).toBe(false)
    expect(view.state.facet(EditorView.editable)).toBe(true)
    view.dispatch({ changes: { from: 0, to: view.state.doc.length, insert: '{"changed":true}' } })
    await nextTick()
    expect(view.state.doc.toString()).toBe('{"changed":true}')
    const emittedAfterEnable = w.emitted('update:modelValue')!
    expect(emittedAfterEnable[emittedAfterEnable.length - 1]).toEqual(['{"changed":true}'])

    // 再次禁用
    await w.setProps({ disabled: true })
    await nextTick()
    expect(w.find('.cm-content').attributes('contenteditable')).toBe('false')
    const disabledAgain = editorView(w)
    expect(disabledAgain.state.readOnly).toBe(true)
    expect(disabledAgain.state.facet(EditorView.editable)).toBe(false)
    expect(disabledAgain.state.doc.toString()).toBe('{"changed":true}')
  })

  it('unmount 销毁 EditorView 不抛错', async () => {
    const w = mountEditor()
    await nextTick()
    expect(document.querySelector('.cm-content')).toBeTruthy()
    expect(() => w.unmount()).not.toThrow()
    wrappers.pop()
    expect(document.querySelector('.cm-content')).toBeNull()
  })

})

describe('StrategyConfigEditor · 语言按需懒加载（#1314）', () => {
  const wrappers: VueWrapper[] = []

  function mountEditor(props: Record<string, unknown> = {}): VueWrapper {
    const w = mount(StrategyConfigEditor, {
      props: { modelValue: '{"x":1}\n', ariaLabel: '策略配置编辑器', ...props },
      attachTo: document.body,
    })
    wrappers.push(w)
    return w
  }

  beforeEach(() => {
    vi.mocked(loadStrategyFileLanguage).mockClear()
  })

  afterEach(() => {
    while (wrappers.length) wrappers.pop()!.unmount()
    document.body.innerHTML = ''
    document.documentElement.classList.remove('dark', 'light')
  })

  it('format 为文件名 / 路径 / 格式名时经动态 loader 按需加载语言；未知类型回落 plaintext', async () => {
    const w = mountEditor({ modelValue: 'print(1)\n', format: 'notes.xyz' })
    await flushPromises()
    await nextTick()
    expect(loadStrategyFileLanguage).toHaveBeenCalledWith('plaintext')
    expect(dataLanguage(w)).toBe('plaintext')
    expect(w.find('.cm-content').text()).toContain('print(1)')

    vi.mocked(loadStrategyFileLanguage).mockClear()
    await w.setProps({ format: '/stg/config.json', modelValue: '{"a":1}\n' })
    await flushPromises()
    await nextTick()
    expect(loadStrategyFileLanguage).toHaveBeenCalledWith('json')
    expect(dataLanguage(w)).toBe('json')

    vi.mocked(loadStrategyFileLanguage).mockClear()
    await w.setProps({ format: 'toml' })
    await flushPromises()
    await nextTick()
    expect(loadStrategyFileLanguage).toHaveBeenCalledWith('toml')
    expect(dataLanguage(w)).toBe('toml')

    vi.mocked(loadStrategyFileLanguage).mockClear()
    await w.setProps({ format: 'yaml' })
    await flushPromises()
    await nextTick()
    expect(loadStrategyFileLanguage).toHaveBeenCalledWith('yaml')
    expect(dataLanguage(w)).toBe('yaml')
  })

  it('语言包加载失败降级 plaintext 不崩，编辑器仍可编辑并回发', async () => {
    vi.mocked(loadStrategyFileLanguage).mockRejectedValueOnce(new Error('chunk load failed'))
    const w = mountEditor({ modelValue: '{"x":1}\n', format: 'config.json' })
    await flushPromises()
    await nextTick()
    expect(dataLanguage(w)).toBe('plaintext')
    expect(w.find('.cm-content').text()).toContain('{"x":1}')
    const view = editorView(w)
    view.dispatch({ changes: { from: 0, to: view.state.doc.length, insert: '{"x":2}\n' } })
    await nextTick()
    expect(w.find('.cm-content').text()).toContain('{"x":2}')
    const emitted = w.emitted('update:modelValue')!
    expect(emitted[emitted.length - 1]).toEqual(['{"x":2}\n'])
  })
})
