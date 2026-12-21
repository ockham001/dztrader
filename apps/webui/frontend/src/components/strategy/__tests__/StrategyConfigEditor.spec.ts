// 策略配置 CodeMirror 6 编辑器（#1009，契约 rest §2.14「配置保存」）：
// 真实挂载 EditorView：初始内容、v-model 编辑回发、外部 modelValue 替换、
// disabled 只读（Compartment 可重配）、format 语法扩展、unmount 销毁。
import { describe, it, expect, afterEach } from 'vitest'
import { mount, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { EditorView } from '@codemirror/view'
import StrategyConfigEditor from '../StrategyConfigEditor.vue'

function editorView(w: VueWrapper): EditorView {
  const dom = w.find('.cm-editor').element as HTMLElement
  const view = EditorView.findFromDOM(dom)
  expect(view, '未找到 EditorView').toBeTruthy()
  return view!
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

  afterEach(() => {
    while (wrappers.length) wrappers.pop()!.unmount()
    document.body.innerHTML = ''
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
