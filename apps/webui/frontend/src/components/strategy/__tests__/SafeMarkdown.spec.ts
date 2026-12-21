// SafeMarkdown（#1008）：唯一写入路径是已消毒的 renderMarkdown 输出（无 v-html 指令）。
import { describe, it, expect } from 'vitest'
import { mount } from '@vue/test-utils'
import { nextTick } from 'vue'
import SafeMarkdown from '../SafeMarkdown.vue'

describe('SafeMarkdown（#1008）', () => {
  it('渲染 Markdown 到容器；原始 HTML 被转义，不产生 script / img 标签', async () => {
    const w = mount(SafeMarkdown, {
      props: { source: '# 标题\n\n<script>alert(1)</script>\n\n**粗体**' },
    })
    await nextTick()
    const root = w.find('.safe-markdown')
    expect(root.exists()).toBe(true)
    const html = root.element.innerHTML
    expect(html).toContain('<h1>标题</h1>')
    expect(html).toContain('<strong>粗体</strong>')
    expect(html).not.toMatch(/<script/i)
    expect(html).toContain('&lt;script&gt;')
    w.unmount()
  })

  it('source 变化时重新渲染；链接按安全策略输出', async () => {
    const w = mount(SafeMarkdown, { props: { source: 'old' } })
    await nextTick()
    expect(w.text()).toContain('old')

    await w.setProps({ source: '## 新标题\n\n[官网](https://example.com)' })
    await nextTick()
    expect(w.find('h2').text()).toBe('新标题')
    const link = w.find('a')
    expect(link.attributes('href')).toBe('https://example.com')
    expect(link.attributes('target')).toBe('_blank')
    expect(link.attributes('rel')).toBe('noopener noreferrer')
    w.unmount()
  })
})
