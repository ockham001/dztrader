// 策略文件只读 CodeMirror 6 预览（#1313，契约 rest §2.14「策略文件工作区」/ §4）：
// 真实挂载 EditorView：只读（EditorState.readOnly / EditorView.editable=false）、内容显示、
// 内容替换、语言扩展按需切换（调用懒加载模块）、语言加载失败降级、unmount 销毁。
import { describe, it, expect, afterEach, beforeEach, vi } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { EditorView } from 'codemirror'
import { EditorState } from '@codemirror/state'
import { highlightingFor } from '@codemirror/language'
import { tags } from '@lezer/highlight'
import StrategyCodeViewer from '../StrategyCodeViewer.vue'

const languageMocks = vi.hoisted(() => ({
  load: vi.fn(),
}))

vi.mock('@/components/strategy/strategyFileLanguages', () => ({
  loadStrategyFileLanguage: languageMocks.load,
}))

function editorView(w: VueWrapper): EditorView {
  const dom = w.find('.cm-editor').element as HTMLElement
  const view = EditorView.findFromDOM(dom)
  expect(view, '未找到 EditorView').toBeTruthy()
  return view!
}

async function settle(): Promise<void> {
  await flushPromises()
  await nextTick()
  await flushPromises()
}

async function settleTheme(): Promise<void> {
  await new Promise((resolve) => setTimeout(resolve, 0))
  await settle()
}

function keywordClass(view: EditorView): string {
  const cls = highlightingFor(view.state, [tags.keyword])
  expect(cls, 'keyword 应有高亮样式 class').toBeTruthy()
  return cls ?? ''
}

describe('StrategyCodeViewer（#1313，真实 CodeMirror 6 只读挂载）', () => {
  const wrappers: VueWrapper[] = []

  function mountViewer(props: Record<string, unknown> = {}): VueWrapper {
    const w = mount(StrategyCodeViewer, {
      props: {
        content: 'def main():\n    return 1\n',
        language: 'python',
        ariaLabel: '只读预览：strategy.py',
        ...props,
      },
      attachTo: document.body,
    })
    wrappers.push(w)
    return w
  }

  beforeEach(() => {
    languageMocks.load.mockReset()
    languageMocks.load.mockResolvedValue([])
  })

  afterEach(() => {
    while (wrappers.length) wrappers.pop()!.unmount()
    document.body.innerHTML = ''
    document.documentElement.classList.remove('dark', 'light')
  })

  it('#1373：GitHub Light/Dark 高亮随 html.dark 切换；选区主题注入；unmount 断开主题观察', async () => {
    const disconnectSpy = vi.spyOn(MutationObserver.prototype, 'disconnect')
    try {
      // 本文件首个 EditorView 挂载：挂载前 head 里不应已有选区主题样式（否则断言无判别力）
      const headStyles = (): string =>
        Array.from(document.head.querySelectorAll('style'))
          .map((style) => style.textContent ?? '')
          .join('\n')
      expect(headStyles(), '挂载前不应已有选区主题样式').not.toContain('var(--selection-bg)')

      const w = mountViewer()
      await settle()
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

  it('只读：EditorState.readOnly=true 且 EditorView.editable=false；渲染内容 / aria-label / 语言按需加载', async () => {
    const w = mountViewer()
    await settle()

    expect(w.find('.cm-editor').exists()).toBe(true)
    expect(w.find('.cm-content').text()).toContain('def main():')
    const view = editorView(w)
    expect(view.state.doc.toString()).toBe('def main():\n    return 1\n')
    expect(view.state.facet(EditorState.readOnly)).toBe(true)
    expect(view.state.facet(EditorView.editable)).toBe(false)
    expect(w.find('.cm-content').attributes('aria-label')).toBe('只读预览：strategy.py')
    expect(w.find('.cm-content').attributes('aria-readonly')).toBe('true')
    expect(w.find('[data-test="strategy-code-viewer"]').attributes('data-readonly')).toBe('true')
    expect(w.find('[data-test="strategy-code-viewer"]').attributes('data-language')).toBe('python')
    expect(languageMocks.load).toHaveBeenCalledWith('python')
  })

  it('内容变化替换文档；语言切换重新懒加载；unmount 销毁 EditorView', async () => {
    const w = mountViewer()
    await settle()
    const view = editorView(w)

    await w.setProps({ content: 'print("next")\n' })
    await nextTick()
    expect(view.state.doc.toString()).toBe('print("next")\n')
    expect(w.find('.cm-content').text()).toContain('print("next")')

    await w.setProps({ language: 'json' })
    await settle()
    expect(languageMocks.load).toHaveBeenLastCalledWith('json')
    expect(w.find('[data-test="strategy-code-viewer"]').attributes('data-language')).toBe('json')
    expect(view.state.doc.toString()).toBe('print("next")\n')

    const destroySpy = vi.spyOn(EditorView.prototype, 'destroy')
    try {
      while (wrappers.length) wrappers.pop()!.unmount()
      expect(destroySpy).toHaveBeenCalled()
    } finally {
      destroySpy.mockRestore()
    }
  })

  it('语言包加载失败降级为纯文本（仍有只读编辑器与内容，不崩溃）', async () => {
    languageMocks.load.mockRejectedValueOnce(new Error('chunk load failed'))
    const w = mountViewer({ content: 'plain text\n', language: 'yaml' })
    await settle()
    expect(w.find('.cm-editor').exists()).toBe(true)
    expect(w.find('.cm-content').text()).toContain('plain text')
    const view = editorView(w)
    expect(view.state.facet(EditorState.readOnly)).toBe(true)
    expect(view.state.facet(EditorView.editable)).toBe(false)
  })

})
