import { readFileSync, readdirSync, statSync } from 'node:fs'
import { dirname, extname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import postcss, { type AtRule, type Container, type Root, type Rule } from 'postcss'

// 控件族结构测试的共享 harness（#1420）。
//
// 为什么单独成文件：`buttonFamily.spec.ts`（#1375）、`inputFamily.spec.ts`（#1376）与
// `toggleFamily.spec.ts`（#1377）各自实现了同一套「文件枚举 → CSS/.vue 来源 →
// postcss 规则与媒体查询判定 → 模板标签扫描」的 harness。三份复制会漂移：某一份修的坑
// （Vue HTML 注释、coarse 源序、reduced-motion 级联、关闭标签栈容错）另一份不跟。
// 这里只收敛**中性**部分：路径常量、来源枚举、postcss 查询/媒体判定、模板解析与
// DESIGN.md 段落读取。族专属的审计函数、允许清单与断言语义仍留在各自 spec。
//
// 路径以本文件自身位置推导（`src/test-utils/` → `src`），与旧 spec 的绝对路径一致。

const TEST_UTILS_DIR = dirname(fileURLToPath(import.meta.url))
export const SRC_ROOT = join(TEST_UTILS_DIR, '..')
export const CSS_DIR = join(SRC_ROOT, 'assets', 'css')
export const REPO_ROOT = join(SRC_ROOT, '..', '..', '..', '..')
export const COMPONENTS_CSS = join(CSS_DIR, 'components.css')
export const DASHBOARD_CSS = join(CSS_DIR, 'dashboard.css')
export const DESIGN_MD = join(REPO_ROOT, 'DESIGN.md')

export function collectFiles(dir: string, suffix: string, out: string[] = []): string[] {
  for (const name of readdirSync(dir)) {
    if (name === 'node_modules' || name === 'dist' || name === '__tests__') continue
    const full = join(dir, name)
    if (statSync(full).isDirectory()) collectFiles(full, suffix, out)
    else if (extname(name) === suffix) out.push(full)
  }
  return out
}

export const relPath = (file: string): string => file.slice(SRC_ROOT.length + 1).split('\\').join('/')

export function styleBlocks(file: string): string[] {
  const text = readFileSync(file, 'utf8')
  return [...text.matchAll(/<style[^>]*>([\s\S]*?)<\/style>/g)].map((m) => m[1])
}

/** 所有 CSS 来源：assets/css/*.css + 各 .vue 的 <style> 块 */
export function cssSources(): Array<{ file: string; css: string }> {
  const out: Array<{ file: string; css: string }> = []
  for (const file of collectFiles(CSS_DIR, '.css')) out.push({ file, css: readFileSync(file, 'utf8') })
  for (const file of collectFiles(SRC_ROOT, '.vue')) {
    styleBlocks(file).forEach((css, i) => out.push({ file: `${file}#style${i}`, css }))
  }
  return out
}

export const VUE_FILES = collectFiles(SRC_ROOT, '.vue')

/** 每个 CSS 来源的 postcss AST（eager 解析；`rel` 相对 src，.vue 来源含 `#styleN`） */
export const SOURCE_ROOTS = cssSources().map(({ file, css }) => {
  const [base, styleKey] = file.split('#style')
  const rel = styleKey === undefined ? relPath(base) : `${relPath(base)}#style${styleKey}`
  return { file, rel, isVueStyle: styleKey !== undefined, root: postcss.parse(css, { from: file }) }
})

export function rulesWithSelector(root: Root, selector: string): Rule[] {
  const out: Rule[] = []
  root.walkRules((rule) => {
    if (rule.selectors.some((s) => s.trim() === selector)) out.push(rule)
  })
  return out
}

export function decl(rule: Rule | undefined, prop: string): string | undefined {
  if (!rule) return undefined
  let value: string | undefined
  rule.walkDecls((d) => {
    if (d.prop.trim().toLowerCase() === prop) value = d.value.trim()
  })
  return value
}

/** 最后一个匹配选择器（可选地要求含指定声明）的规则 */
export function lastRule(root: Root, selector: string, prop?: string): Rule | undefined {
  const rules = rulesWithSelector(root, selector).filter(
    (r) => prop === undefined || decl(r, prop) !== undefined,
  )
  return rules[rules.length - 1]
}

export function isInsideMedia(rule: Rule, pattern: RegExp): boolean {
  let parent = rule.parent as Container | undefined
  while (parent) {
    if (parent.type === 'atrule') {
      const at = parent as AtRule
      if (at.name === 'media' && pattern.test(at.params)) return true
    }
    parent = (parent as { parent?: Container }).parent
  }
  return false
}

export const isInsideHoverMedia = (rule: Rule): boolean =>
  isInsideMedia(rule, /(?:any-)?hover\s*:\s*hover/)
export const isInsideCoarseMedia = (rule: Rule): boolean => isInsideMedia(rule, /pointer\s*:\s*coarse/)
export const isInsideReducedMotion = (rule: Rule): boolean =>
  isInsideMedia(rule, /prefers-reduced-motion\s*:\s*reduce/)
export const isInsideFineMedia = (rule: Rule): boolean => isInsideMedia(rule, /pointer\s*:\s*fine/)

export const componentsRoot = postcss.parse(readFileSync(COMPONENTS_CSS, 'utf8'), {
  from: COMPONENTS_CSS,
})

const designSource = readFileSync(DESIGN_MD, 'utf8')

export function designSection(heading: string): string {
  const start = designSource.indexOf(heading)
  if (start === -1) throw new Error(`DESIGN.md 缺少 ${heading} 段`)
  const rest = designSource.slice(start + heading.length)
  const next = rest.search(/\n### /)
  return next === -1 ? rest : rest.slice(0, next)
}

// ═══════════════════════════════════════════════════════════════════════════
// 模板解析（剥 script/style/注释保持行号；用栈跟踪祖先 class 词）
// ═══════════════════════════════════════════════════════════════════════════

const VOID_TAGS = new Set([
  'area', 'base', 'br', 'col', 'embed', 'hr', 'img', 'input', 'link', 'meta',
  'param', 'source', 'track', 'wbr',
])

/** 去掉 script/style/HTML 注释，但保留换行以维持行号/偏移。 */
export function stripNonTemplate(source: string): string {
  return source
    .replace(/<script\b[\s\S]*?<\/script>/g, (m) => m.replace(/[^\n]/g, ' '))
    .replace(/<style\b[\s\S]*?<\/style>/g, (m) => m.replace(/[^\n]/g, ' '))
    .replace(/<!--[\s\S]*?-->/g, (m) => m.replace(/[^\n]/g, ' '))
}

export function escapeRe(s: string): string {
  return s.replace(/[.*+?^${}()|[\]\\]/g, '\\$&')
}

export function attrValue(attrs: string, name: string): string | null {
  const re = new RegExp(`(?:^|\\s)${escapeRe(name)}=(?:"([^"]*)"|'([^']*)')`, 's')
  const m = re.exec(attrs)
  return m ? (m[1] ?? m[2] ?? '') : null
}

export interface TemplateElement {
  tag: string
  line: number
  tokens: string[]
  dynamicClass: string
  attrs: string
  ancestors: string[][]
  /** 扫描到该元素时栈里的祖先元素对象（由外到内），供「某元素是否为另一元素祖先」判定 */
  ancestorElements: TemplateElement[]
}

export interface ParsedTemplateSource {
  rel: string
  source: string
  elements: TemplateElement[]
}

/** 提取模板中的真实标签（属性引号内的 `>` 不截断；栈跟踪祖先 class 词；容忍自闭合/void）。 */
export function parseTemplate(rel: string, rawSource: string): ParsedTemplateSource {
  const text = stripNonTemplate(rawSource)
  const parsed: ParsedTemplateSource = { rel, source: text, elements: [] }
  const stack: TemplateElement[] = []
  const tagRe = /<(\/?)([A-Za-z][\w-]*)((?:"[^"]*"|'[^']*'|[^>"'])*)(\/?)>/gs
  let m: RegExpExecArray | null
  while ((m = tagRe.exec(text)) !== null) {
    const [, closing, tag, rawAttrs, closeSlash] = m
    if (closing) {
      // 容错弹出：从栈顶向下找同名开标签（HTML 允许省略闭合的标签不会让栈错位）
      for (let i = stack.length - 1; i >= 0; i--) {
        if (stack[i].tag === tag) {
          stack.length = i
          break
        }
      }
      continue
    }
    const line = text.slice(0, m.index).split('\n').length
    let attrs = rawAttrs
    let selfClosed = closeSlash === '/'
    if (!selfClosed && /\/\s*$/.test(attrs)) {
      selfClosed = true
      attrs = attrs.replace(/\/\s*$/, ' ')
    }
    const staticClass = attrValue(attrs, 'class') ?? ''
    const dynamicClass = attrValue(attrs, ':class') ?? attrValue(attrs, 'v-bind:class') ?? ''
    const tokens = staticClass.split(/\s+/).filter(Boolean)
    const el: TemplateElement = {
      tag,
      line,
      tokens,
      dynamicClass,
      attrs,
      ancestors: stack.map((frame) => frame.tokens),
      ancestorElements: [...stack],
    }
    parsed.elements.push(el)
    if (!selfClosed && !VOID_TAGS.has(tag)) stack.push(el)
  }
  return parsed
}
