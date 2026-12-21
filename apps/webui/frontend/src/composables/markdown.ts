// Markdown 安全渲染封装（#1008，契约 rest §2.14 / §4）。
//
// 简介（readme_path）是策略作者可控的 Markdown，只能经本模块消毒后渲染：
// - html: false —— 原始 HTML 一律转义为文本（不解析 <script>/<img> 等标签）；
// - validateLink 白名单 —— 仅允许 http:/https:/mailto: 与无协议的相对链接/锚点，
//   拒绝 javascript:/vbscript:/file:/data: 以及协议相对 URL（//host）；
// - 外链（http/https）统一附加 target="_blank" rel="noopener noreferrer"；
// - 图片不渲染为 <img>（关闭 image 规则，退化为安全文本/受限链接），消除属性注入面。
import MarkdownIt from 'markdown-it'

const ALLOWED_SCHEMES = new Set(['http', 'https', 'mailto'])
const SCHEME_RE = /^([a-z][a-z0-9+.-]*):/i

// 浏览器解析 URL 协议时会忽略控制字符（含换行/制表），判定前先剥离防混淆。
function stripControlChars(input: string): string {
  let out = ''
  for (const ch of input) {
    const code = ch.charCodeAt(0)
    if (code <= 0x1f || code === 0x7f) continue
    out += ch
  }
  return out
}

/** 链接协议白名单：仅 http/https/mailto 与无协议相对链接/锚点（纯函数，供单测锁定）。 */
export function isSafeMarkdownLink(url: string): boolean {
  if (typeof url !== 'string') return false
  const cleaned = stripControlChars(url).trim()
  if (!cleaned) return false
  const schemeMatch = SCHEME_RE.exec(cleaned)
  if (!schemeMatch) {
    // 无协议：相对路径或锚点；拒绝协议相对 URL（//host）与反斜杠混淆。
    return !cleaned.startsWith('//') && !cleaned.includes('\\')
  }
  return ALLOWED_SCHEMES.has(schemeMatch[1].toLowerCase())
}

/** 是否外链（http/https）：外链渲染需加 target/rel（纯函数，供单测锁定）。 */
export function isExternalMarkdownLink(url: string): boolean {
  if (typeof url !== 'string') return false
  const cleaned = stripControlChars(url).trim().toLowerCase()
  return cleaned.startsWith('http://') || cleaned.startsWith('https://')
}

const md = new MarkdownIt({
  html: false,
  linkify: true,
  breaks: false,
})

md.validateLink = (url: string): boolean => isSafeMarkdownLink(url)
// 图片不输出 <img>：原文退化为普通文本（URL 仍按链接白名单受限链接化）。
md.disable('image', true)

// 默认渲染器无 link_open 规则（走 renderToken）；补充外链属性后再交回默认渲染。
md.renderer.rules.link_open = (tokens, idx, options, _env, self) => {
  const token = tokens[idx]
  const rawHref = token.attrGet('href')
  const href = typeof rawHref === 'string' ? rawHref : ''
  if (isExternalMarkdownLink(href)) {
    token.attrSet('target', '_blank')
    token.attrSet('rel', 'noopener noreferrer')
  }
  return self.renderToken(tokens, idx, options)
}

/** Markdown → 已消毒 HTML（SafeMarkdown 的唯一写入来源）。 */
export function renderMarkdown(source: string): string {
  if (typeof source !== 'string' || source.length === 0) return ''
  return md.render(source)
}
