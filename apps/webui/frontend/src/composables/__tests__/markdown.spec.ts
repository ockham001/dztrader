// markdown-it 安全封装（#1008，契约 rest §2.14 / §4）：原始 HTML 转义、链接协议白名单、
// 外链新窗口属性、图片不产生 img 标签、常规 Markdown 正常渲染。
import { describe, it, expect } from 'vitest'
import { renderMarkdown, isSafeMarkdownLink, isExternalMarkdownLink } from '../markdown'

describe('markdown 安全渲染（#1008）', () => {
  it('原始 HTML 被转义为文本，不产生可执行 script / img 标签', () => {
    const html = renderMarkdown('<script>alert(1)</script>\n\n<img src=x onerror="alert(2)">')
    expect(html).not.toMatch(/<script/i)
    expect(html).not.toMatch(/<img/i)
    expect(html).not.toMatch(/<[^>]*onerror/i)
    expect(html).toContain('&lt;script&gt;alert(1)&lt;/script&gt;')
    expect(html).toContain('&lt;img src=x onerror=&quot;alert(2)&quot;&gt;')
    const container = document.createElement('div')
    container.innerHTML = html
    expect(container.querySelector('script')).toBeNull()
    expect(container.querySelector('img')).toBeNull()
    expect(container.querySelector('[onerror]')).toBeNull()
  })

  it('Markdown 链接拒绝 javascript: / vbscript: / data: / file: 协议（含大小写与实体混淆）', () => {
    for (const src of [
      '[x](javascript:alert(1))',
      '[x](JaVaScRiPt:alert(1))',
      '[x](java&#115;cript:alert(1))',
      '[x](vbscript:msgbox(1))',
      '[x](data:text/html,<b>hi</b>)',
      '[x](file:///etc/passwd)',
      '[x](//evil.example/x)',
    ]) {
      const html = renderMarkdown(src)
      expect(html, src).not.toMatch(/<a\b/i)
      expect(html, src).not.toMatch(/href\s*=/i)
    }
  })

  it('https 外链带 target="_blank" 与 rel="noopener noreferrer"；mailto 与相对链接/锚点允许', () => {
    const https = renderMarkdown('[官网](https://example.com/docs)')
    expect(https).toContain('href="https://example.com/docs"')
    expect(https).toContain('target="_blank"')
    expect(https).toContain('rel="noopener noreferrer"')

    const auto = renderMarkdown('https://example.com/auto')
    expect(auto).toContain('href="https://example.com/auto"')
    expect(auto).toContain('target="_blank"')
    expect(auto).toContain('rel="noopener noreferrer"')

    const mail = renderMarkdown('[联系](mailto:a@example.com)')
    expect(mail).toContain('href="mailto:a@example.com"')
    expect(mail).not.toContain('target="_blank"')

    const rel = renderMarkdown('[文档](/docs/a.md)')
    expect(rel).toContain('href="/docs/a.md"')
    expect(rel).not.toContain('target="_blank"')

    const anchor = renderMarkdown('[章节](#section-1)')
    expect(anchor).toContain('href="#section-1"')
    expect(anchor).not.toContain('target="_blank"')
  })

  it('图片不产生 <img>，不可通过图片属性注入事件处理器', () => {
    const html = renderMarkdown('![alt](https://example.com/a.png)')
    expect(html).not.toMatch(/<img/i)
    expect(html).toContain('alt')

    const injected = renderMarkdown('![x](https://example.com/a.png "t\\" onerror=\\"alert(1)")')
    expect(injected).not.toMatch(/<img/i)
    // 引号被转义进 title 属性值；DOM 解析后不存在 img / src / onerror 属性
    const container = document.createElement('div')
    container.innerHTML = injected
    expect(container.querySelector('img')).toBeNull()
    expect(container.querySelector('[onerror]')).toBeNull()
    expect(container.querySelector('[src]')).toBeNull()
  })

  it('常规 Markdown 标题 / 列表 / 代码块 / 行内代码 / 强调 / 表格正常渲染', () => {
    const html = renderMarkdown([
      '# 标题',
      '',
      '- 条目一',
      '- 条目二',
      '',
      '```js',
      'const x = 1',
      '```',
      '',
      '行内 `code` 与 **粗体**',
      '',
      '| a | b |',
      '|---|---|',
      '| 1 | 2 |',
    ].join('\n'))
    expect(html).toContain('<h1>标题</h1>')
    expect(html).toMatch(/<ul>\s*<li>条目一<\/li>\s*<li>条目二<\/li>\s*<\/ul>/)
    expect(html).toContain('<pre><code class="language-js">const x = 1')
    expect(html).toContain('<code>code</code>')
    expect(html).toContain('<strong>粗体</strong>')
    expect(html).toContain('<table>')
  })

  it('isSafeMarkdownLink 协议白名单与 isExternalMarkdownLink 判定', () => {
    expect(isSafeMarkdownLink('https://example.com/a')).toBe(true)
    expect(isSafeMarkdownLink('http://example.com/a')).toBe(true)
    expect(isSafeMarkdownLink('mailto:a@example.com')).toBe(true)
    expect(isSafeMarkdownLink('/relative/path')).toBe(true)
    expect(isSafeMarkdownLink('./a.md')).toBe(true)
    expect(isSafeMarkdownLink('#anchor')).toBe(true)
    expect(isSafeMarkdownLink('')).toBe(false)

    expect(isSafeMarkdownLink('javascript:alert(1)')).toBe(false)
    expect(isSafeMarkdownLink('JaVaScRiPt:alert(1)')).toBe(false)
    expect(isSafeMarkdownLink(' javascript:alert(1)')).toBe(false)
    expect(isSafeMarkdownLink('java\nscript:alert(1)')).toBe(false)
    expect(isSafeMarkdownLink('vbscript:msgbox(1)')).toBe(false)
    expect(isSafeMarkdownLink('data:text/html,hi')).toBe(false)
    expect(isSafeMarkdownLink('file:///etc/passwd')).toBe(false)
    expect(isSafeMarkdownLink('//evil.example/x')).toBe(false)
    expect(isSafeMarkdownLink('ftp://example.com')).toBe(false)

    expect(isExternalMarkdownLink('https://example.com')).toBe(true)
    expect(isExternalMarkdownLink('http://example.com')).toBe(true)
    expect(isExternalMarkdownLink('mailto:a@example.com')).toBe(false)
    expect(isExternalMarkdownLink('/relative')).toBe(false)
  })
})
