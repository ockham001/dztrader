// 策略文件只读 CodeMirror 6 预览（#1313，契约 rest §2.14「策略文件工作区」/ §4）：
// 真实挂载 EditorView：只读（EditorState.readOnly / EditorView.editable=false）、内容显示、
// 内容替换、语言扩展按需切换（调用懒加载模块）、语言加载失败降级、unmount 销毁。
import { describe, it, expect, afterEach, beforeEach, vi } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { EditorView } from 'codemirror'
import { EditorState } from '@codemirror/state'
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
