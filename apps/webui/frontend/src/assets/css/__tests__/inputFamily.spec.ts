import { describe, it, expect } from 'vitest'
import { readFileSync, readdirSync, statSync } from 'node:fs'
import { dirname, join, extname } from 'node:path'
import { fileURLToPath } from 'node:url'
import postcss, { type AtRule, type Container, type Root, type Rule } from 'postcss'

// #1376：控件族收敛——输入框/选择器/文本域 的样式与结构回归护栏。
// 本 spec 锁八件不变量（全部「改回去必红」的形态，末尾附反向自证）：
//   1. 结构：文本类 <input> 必须包在 .ds-input 包裹层里（input 自身不得挂 ds-input）；
//      <select> 用 .ds-select 并包在 .ds-select-wrap 里；<textarea> 直接用 .ds-textarea；
//      .ds-input 无文本类 input 子节点时只允许静态芯片 .order-ticket__exchange；
//   2. 本地输入类只做几何/排版/布局 hook（登记表 + DESIGN.md 登记 + 模板在用，无外观/交互声明）；
//   3. 输入/选择器族的 :hover 规则全部包在 @media (hover: hover) 内（包裹数 ≥ 10 防空转）；
//   4. focus / error / disabled 语义（含 .ds-input:has(input:disabled) 与 .ds-textarea:disabled）；
//   5. 共享几何保持不变（32 / 96 高、8px 圆角、触发器 32 高）；
//   6. pointer: coarse 44px 命中区，且 .ds-input / .ds-select 的 coarse 规则必须晚于基础规则
//      （同特异性源序生效；旧块里残留会被拦下）；
//   7. 选择器触发器/选项均为原生 <button>（键盘可达）；
//   8. 裸 input.ds-input::selection 孤儿选择器已删除、DESIGN 文本选中段不再提裸 input。
//
// 「输入/选择器族」= .ds-input / .ds-select / .ds-textarea / .ds-dropdown* / .ds-sync-select* /
// .ds-datepicker* / .ds-timepicker* / .dashboard-pos-filter__trigger / .data-view__filter-* /
// .shm-num-input / .fe-address-input / .strategy-console__textarea。
// 页签（#1378）、按钮（#1375）、复选/单选/开关/滑块（#1377）不在本票范围。

const SPEC_DIR = dirname(fileURLToPath(import.meta.url))
const CSS_DIR = join(SPEC_DIR, '..')
const SRC_ROOT = join(CSS_DIR, '..', '..')
const REPO_ROOT = join(SRC_ROOT, '..', '..', '..', '..')
const COMPONENTS_CSS = join(CSS_DIR, 'components.css')
const DASHBOARD_CSS = join(CSS_DIR, 'dashboard.css')
const DESIGN_MD = join(REPO_ROOT, 'DESIGN.md')

function collectFiles(dir: string, suffix: string, out: string[] = []): string[] {
  for (const name of readdirSync(dir)) {
    if (name === 'node_modules' || name === 'dist' || name === '__tests__') continue
    const full = join(dir, name)
    if (statSync(full).isDirectory()) collectFiles(full, suffix, out)
    else if (extname(name) === suffix) out.push(full)
  }
  return out
}

const relPath = (file: string): string => file.slice(SRC_ROOT.length + 1).split('\\').join('/')

function styleBlocks(file: string): string[] {
  const text = readFileSync(file, 'utf8')
  return [...text.matchAll(/<style[^>]*>([\s\S]*?)<\/style>/g)].map((m) => m[1])
}

/** 所有 CSS 来源：assets/css/*.css + 各 .vue 的 <style> 块 */
function cssSources(): Array<{ file: string; css: string }> {
  const out: Array<{ file: string; css: string }> = []
  for (const file of collectFiles(CSS_DIR, '.css')) out.push({ file, css: readFileSync(file, 'utf8') })
  for (const file of collectFiles(SRC_ROOT, '.vue')) {
    styleBlocks(file).forEach((css, i) => out.push({ file: `${file}#style${i}`, css }))
  }
  return out
}

const SOURCE_ROOTS = cssSources().map(({ file, css }) => {
  const [base, styleKey] = file.split('#style')
  const rel = styleKey === undefined ? relPath(base) : `${relPath(base)}#style${styleKey}`
  return { file, rel, isVueStyle: styleKey !== undefined, root: postcss.parse(css, { from: file }) }
})

function rulesWithSelector(root: Root, selector: string): Rule[] {
  const out: Rule[] = []
  root.walkRules((rule) => {
    if (rule.selectors.some((s) => s.trim() === selector)) out.push(rule)
  })
  return out
}

function decl(rule: Rule | undefined, prop: string): string | undefined {
  if (!rule) return undefined
  let value: string | undefined
  rule.walkDecls((d) => {
    if (d.prop.trim().toLowerCase() === prop) value = d.value.trim()
  })
  return value
}

function bgDecl(rule: Rule | undefined): string | undefined {
  return decl(rule, 'background-color') ?? decl(rule, 'background')
}

function lastRule(root: Root, selector: string, prop?: string): Rule | undefined {
  const rules = rulesWithSelector(root, selector).filter(
    (r) => prop === undefined || decl(r, prop) !== undefined,
  )
  return rules[rules.length - 1]
}

function isInsideHoverMedia(rule: Rule): boolean {
  let parent = rule.parent as Container | undefined
  while (parent) {
    if (parent.type === 'atrule') {
      const at = parent as AtRule
      if (at.name === 'media' && /(?:any-)?hover\s*:\s*hover/.test(at.params)) return true
    }
    parent = (parent as { parent?: Container }).parent
  }
  return false
}

function isInsideCoarseMedia(rule: Rule): boolean {
  let parent = rule.parent as Container | undefined
  while (parent) {
    if (parent.type === 'atrule') {
      const at = parent as AtRule
      if (at.name === 'media' && /pointer\s*:\s*coarse/.test(at.params)) return true
    }
    parent = (parent as { parent?: Container }).parent
  }
  return false
}

/** 规则被哪些 @supports 包住（params 去多余空白） */
function supportsParams(rule: Rule): string[] {
  const out: string[] = []
  let parent = rule.parent as Container | undefined
  while (parent) {
    if (parent.type === 'atrule' && (parent as AtRule).name === 'supports') {
      out.push((parent as AtRule).params.replace(/\s+/g, ' ').trim())
    }
    parent = (parent as { parent?: Container }).parent
  }
  return out
}

const componentsRoot = postcss.parse(readFileSync(COMPONENTS_CSS, 'utf8'), { from: COMPONENTS_CSS })
const designSource = readFileSync(DESIGN_MD, 'utf8')

function designSection(heading: string): string {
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
const NON_TEXT_INPUT_TYPES = new Set(['checkbox', 'radio', 'file', 'hidden'])

/** 去掉 script/style/HTML 注释，但保留换行以维持行号/偏移。 */
function stripNonTemplate(source: string): string {
  return source
    .replace(/<script\b[\s\S]*?<\/script>/g, (m) => m.replace(/[^\n]/g, ' '))
    .replace(/<style\b[\s\S]*?<\/style>/g, (m) => m.replace(/[^\n]/g, ' '))
    .replace(/<!--[\s\S]*?-->/g, (m) => m.replace(/[^\n]/g, ' '))
}

function escapeRe(s: string): string {
  return s.replace(/[.*+?^${}()|[\]\\]/g, '\\$&')
}

function attrValue(attrs: string, name: string): string | null {
  const re = new RegExp(`(?:^|\\s)${escapeRe(name)}=(?:"([^"]*)"|'([^']*)')`, 's')
  const m = re.exec(attrs)
  return m ? (m[1] ?? m[2] ?? '') : null
}

interface TemplateElement {
  tag: string
  line: number
  tokens: string[]
  dynamicClass: string
  ancestors: string[][]
  hasTextInputDescendant: boolean
}

interface ParsedTemplate {
  rel: string
  elements: TemplateElement[]
  textInputs: TemplateElement[]
  selects: TemplateElement[]
  textareas: TemplateElement[]
  dsInputs: TemplateElement[]
}

function isTextLikeInput(attrs: string): boolean {
  if (attrValue(attrs, ':type') !== null || attrValue(attrs, 'v-bind:type') !== null) return true
  const type = (attrValue(attrs, 'type') ?? 'text').trim().toLowerCase()
  return !NON_TEXT_INPUT_TYPES.has(type)
}

/** 提取模板中的真实标签（属性引号内的 `>` 不截断；栈跟踪祖先 class 词；容忍自闭合/void）。 */
function parseTemplate(rel: string, source: string): ParsedTemplate {
  const text = stripNonTemplate(source)
  const parsed: ParsedTemplate = {
    rel,
    elements: [],
    textInputs: [],
    selects: [],
    textareas: [],
    dsInputs: [],
  }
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
      ancestors: stack.map((frame) => frame.tokens),
      hasTextInputDescendant: false,
    }
    parsed.elements.push(el)
    if (tag === 'input' && isTextLikeInput(attrs)) {
      parsed.textInputs.push(el)
      for (const frame of stack) {
        if (frame.tokens.includes('ds-input')) frame.hasTextInputDescendant = true
      }
    }
    if (tag === 'select') parsed.selects.push(el)
    if (tag === 'textarea') parsed.textareas.push(el)
    if (tag !== 'input' && tokens.includes('ds-input')) parsed.dsInputs.push(el)
    if (!selfClosed && !VOID_TAGS.has(tag)) stack.push(el)
  }
  return parsed
}

/** 静态读数芯片：复用 .ds-input 皮肤但无 input 子节点，唯一允许的 .ds-input 非包装用法 */
const STATIC_CHIP_ALLOWLIST = ['order-ticket__exchange']

const VUE_TEMPLATES = collectFiles(SRC_ROOT, '.vue').map((file) =>
  parseTemplate(relPath(file), readFileSync(file, 'utf8')),
)

interface StructureAudit {
  inputs: string[]
  selects: string[]
  textareas: string[]
  wrappers: string[]
}

function auditTemplateStructure(parsed: ParsedTemplate): StructureAudit {
  const out: StructureAudit = { inputs: [], selects: [], textareas: [], wrappers: [] }
  const { rel } = parsed
  for (const el of parsed.textInputs) {
    const selfHasShared =
      el.tokens.includes('ds-input') || /(?:^|[^\w-])ds-input(?![\w-])/.test(el.dynamicClass)
    if (selfHasShared) out.inputs.push(`${rel}:${el.line}: <input> 自身不得挂 ds-input（应挂包裹层）`)
    if (!el.ancestors.some((toks) => toks.includes('ds-input'))) {
      out.inputs.push(`${rel}:${el.line}: 文本类 <input class="${el.tokens.join(' ')}"> 缺 .ds-input 包裹祖先`)
    }
  }
  for (const el of parsed.selects) {
    if (!el.tokens.includes('ds-select')) {
      out.selects.push(`${rel}:${el.line}: <select class="${el.tokens.join(' ')}"> 缺 .ds-select`)
    }
    if (!el.ancestors.some((toks) => toks.includes('ds-select-wrap'))) {
      out.selects.push(`${rel}:${el.line}: <select> 缺 .ds-select-wrap 包裹祖先`)
    }
  }
  for (const el of parsed.textareas) {
    if (!el.tokens.includes('ds-textarea')) {
      out.textareas.push(`${rel}:${el.line}: <textarea class="${el.tokens.join(' ')}"> 缺 .ds-textarea`)
    }
  }
  for (const el of parsed.dsInputs) {
    if (el.hasTextInputDescendant) continue
    if (STATIC_CHIP_ALLOWLIST.some((cls) => el.tokens.includes(cls))) continue
    out.wrappers.push(
      `${rel}:${el.line}: .ds-input 元素 <${el.tag} class="${el.tokens.join(' ')}"> 不含文本类 input 子节点`,
    )
  }
  return out
}

const STRUCTURE_AUDIT = VUE_TEMPLATES.reduce<StructureAudit>(
  (acc, tpl) => {
    const a = auditTemplateStructure(tpl)
    acc.inputs.push(...a.inputs)
    acc.selects.push(...a.selects)
    acc.textareas.push(...a.textareas)
    acc.wrappers.push(...a.wrappers)
    return acc
  },
  { inputs: [], selects: [], textareas: [], wrappers: [] },
)

describe('#1376 结构：文本类 input / select / textarea 收敛到共享类', () => {
  it('文本类 <input> 都有 .ds-input 包裹祖先，且自身不挂 ds-input', () => {
    expect(STRUCTURE_AUDIT.inputs, '裸 input 或 input 自身挂 ds-input').toEqual([])
  })

  it('<select> 都挂 .ds-select 且有 .ds-select-wrap 祖先', () => {
    expect(STRUCTURE_AUDIT.selects, '<select> 未按 .ds-select-wrap > select.ds-select 收敛').toEqual([])
  })

  it('<textarea> 都直接使用 .ds-textarea', () => {
    expect(STRUCTURE_AUDIT.textareas, '<textarea> 未直接挂 .ds-textarea').toEqual([])
  })

  it('.ds-input 包裹层都含文本类 input 子节点（仅允许静态芯片 Allowlist）', () => {
    expect(STRUCTURE_AUDIT.wrappers, '.ds-input 无 input 子节点且不在静态芯片 Allowlist').toEqual([])
  })

  it('结构扫描确实覆盖到 100+ 文本类 input / 4+ select / 6+ textarea / 40+ .ds-input（防空转）', () => {
    const textInputs = VUE_TEMPLATES.reduce((n, t) => n + t.textInputs.length, 0)
    const selects = VUE_TEMPLATES.reduce((n, t) => n + t.selects.length, 0)
    const textareas = VUE_TEMPLATES.reduce((n, t) => n + t.textareas.length, 0)
    const dsInputs = VUE_TEMPLATES.reduce((n, t) => n + t.dsInputs.length, 0)
    expect(textInputs).toBeGreaterThanOrEqual(100)
    expect(selects).toBeGreaterThanOrEqual(4)
    expect(textareas).toBeGreaterThanOrEqual(6)
    expect(dsInputs).toBeGreaterThanOrEqual(40)
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// 本地输入类登记表（几何/排版 hook + 豁免结构）
// ═══════════════════════════════════════════════════════════════════════════

/** 几何/排版/布局 hook：保留的本地类只允许几何、排版、布局与定位，外观/交互由共享类接管。 */
const LOCAL_HOOKS: Record<string, string> = {
  'data-view__filter-input': '数据浏览器过滤输入框包装层（24px 紧凑过滤字段）',
  'data-view__filter-select': '数据浏览器过滤运算符选择器包装层（24px 紧凑过滤字段）',
  'shm-num-input': '高级段 SHM 内联数值输入包装层（72×18px 紧凑数字字段）',
  'fe-address-input': '前置地址行内可编辑输入包装层（20px 行内编辑，几何与 base 实测一致）',
  'strategy-console__textarea': '策略控制台终端字体文本域（等宽终端排版）',
  'strategy-file-workspace__filter': '策略文件工作区搜索输入包装层宽度 hook',
  'strategy-file-workspace__action-input': '策略文件工作区动作输入宽度 hook（含上传 file input）',
  'td-settlement__select': '结算页账户选择器宽度 hook（min-width: 200px）',
  'import-wizard__date-input': '导入向导日期输入宽度 hook',
  'log-viewer__search': '日志查看器搜索框弹性宽度 hook',
  'um-search-input': '用户管理搜索框最大宽度 hook（.filter-bar 下覆盖媒体查询放开规则）',
  'risk-threshold__input': '风险阈值输入最大宽度 hook',
  'settings-view__num': '设置页内联数值输入宽度 hook',
  'dialog-row__control': '弹窗行控制列 flex hook（输入包装层）',
  'order-ticket__instrument': '下单板合约输入弹性列 hook',
  'td-form__frontend-address': '交易账号表单前置地址列 flex hook',
  'td-form__frontend-label': '交易账号表单前置标签列 flex hook',
}

/** 豁免结构：不是文本字段，不要求使用共享输入类（按结构豁免，不做 hook 皮肤扫描）。 */
const EXEMPT_STRUCTURES: Record<string, string> = {
  'strategy-file-tree__replace-input': '工作区文件树「替换」的视觉隐藏 file input（不是文本字段）',
  'order-ticket__exchange': '下单板交易所静态读数芯片（复用 .ds-input 皮肤，无 input 子节点）',
}

const EXEMPT_OR_HOOK: Record<string, string> = { ...LOCAL_HOOKS, ...EXEMPT_STRUCTURES }

/** hook 规则禁止声明的外观/交互属性（border* / background* / color / cursor / transition /
 *  opacity / outline* / box-shadow / appearance）；border-radius 属几何，放行。
 *  几何/排版/定位（含 position/right/top/transform/pointer-events）全部放行。 */
function isForbiddenHookProp(prop: string): boolean {
  const p = prop.trim().toLowerCase()
  if (p === 'border-radius' || p.endsWith('-radius')) return false
  if (p.startsWith('border')) return true
  if (p.startsWith('background')) return true
  if (p === 'color' || p === 'cursor' || p === 'opacity' || p === 'box-shadow') return true
  if (p === 'appearance' || p === '-webkit-appearance' || p === '-moz-appearance') return true
  if (p.startsWith('transition') || p.startsWith('outline')) return true
  return false
}

const HOOK_FORBIDDEN_PSEUDO = /:(?:hover|focus|disabled)/

function firstClassOf(selector: string): string | null {
  const m = /\.([A-Za-z_][\w-]*)/.exec(selector.trim())
  return m ? m[1] : null
}

/** 纯判定：一段 CSS（.vue scoped style）里首类属于 LOCAL_HOOKS 的规则是否越界声明外观/交互。 */
function hookStyleViolations(root: Root): string[] {
  const out: string[] = []
  root.walkRules((rule) => {
    for (const rawSel of rule.selectors) {
      const sel = rawSel.trim()
      const first = firstClassOf(sel)
      if (!first || !(first in LOCAL_HOOKS)) continue
      const line = rule.source?.start?.line ?? 0
      if (HOOK_FORBIDDEN_PSEUDO.test(sel)) {
        out.push(`line ${line}: 本地 hook 规则不得含 :hover/:focus/:disabled —— ${sel}`)
      }
      rule.walkDecls((d) => {
        if (isForbiddenHookProp(d.prop)) {
          out.push(`line ${line}: 本地 hook 不得声明 ${d.prop}: ${d.value} —— ${sel}`)
        }
      })
    }
  })
  return out
}

const HOOK_STYLE_VIOLATIONS: Array<{ where: string; violation: string }> = []
for (const src of SOURCE_ROOTS) {
  if (!src.isVueStyle) continue
  for (const v of hookStyleViolations(src.root)) {
    HOOK_STYLE_VIOLATIONS.push({ where: src.rel, violation: v })
  }
}

describe('#1376 本地输入类：登记、模板在用与 hook 边界', () => {
  it('EXEMPT_OR_HOOK 每条理由非空，且全部在 DESIGN.md ### Inputs / Fields 段登记（反引号）', () => {
    const section = designSection('### Inputs / Fields')
    const undocumented: string[] = []
    for (const [cls, reason] of Object.entries(EXEMPT_OR_HOOK)) {
      expect(reason.length, `登记理由为空：${cls}`).toBeGreaterThan(0)
      if (!section.includes(`\`${cls}\``)) undocumented.push(cls)
    }
    expect(undocumented, '未写入 DESIGN.md ### Inputs / Fields 段').toEqual([])
  })

  it('登记表键不重复，且每个 hook/豁免类都确实出现在某个 .vue 模板（无过期登记）', () => {
    const keys = Object.keys(EXEMPT_OR_HOOK)
    expect(new Set(keys).size).toBe(keys.length)
    const used = new Set<string>()
    for (const tpl of VUE_TEMPLATES) {
      for (const el of tpl.elements) for (const token of el.tokens) used.add(token)
    }
    const missing = keys.filter((cls) => !used.has(cls))
    expect(missing, '登记了但模板中不存在的类（过期登记）').toEqual([])
  })

  it('.vue scoped style 中首类为本地 hook 的规则只声明几何/排版，不含外观/交互或伪状态', () => {
    const offenders = HOOK_STYLE_VIOLATIONS.map((x) => `${x.where}: ${x.violation}`)
    expect(offenders, '本地 hook 仍声明外观/交互（应交给共享 .ds-input/.ds-select/.ds-textarea）').toEqual([])
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// hover 媒体包裹
// ═══════════════════════════════════════════════════════════════════════════

const INPUT_FAMILY_HOVER_EXACT = new Set([
  'ds-input',
  'ds-select',
  'ds-textarea',
  'dashboard-pos-filter__trigger',
  'shm-num-input',
  'fe-address-input',
  'strategy-console__textarea',
])
const INPUT_FAMILY_HOVER_PREFIXES = [
  'ds-dropdown',
  'ds-sync-select',
  'ds-datepicker',
  'ds-timepicker',
  'data-view__filter',
]

function selectorClasses(selector: string): string[] {
  return [...selector.matchAll(/\.([A-Za-z_][\w-]*)/g)].map((m) => m[1])
}

function touchesInputFamily(selector: string): boolean {
  return selectorClasses(selector).some(
    (cls) =>
      INPUT_FAMILY_HOVER_EXACT.has(cls) ||
      INPUT_FAMILY_HOVER_PREFIXES.some((prefix) => cls.startsWith(prefix)),
  )
}

function hoverAudit(sources: Array<{ rel: string; root: Root }>): { violations: string[]; wrapped: number } {
  const violations: string[] = []
  let wrapped = 0
  for (const src of sources) {
    src.root.walkRules((rule) => {
      const selectors = rule.selectors.map((s) => s.trim())
      if (!selectors.some((s) => s.includes(':hover'))) return
      if (!selectors.some(touchesInputFamily)) return
      if (isInsideHoverMedia(rule)) {
        wrapped += 1
      } else {
        violations.push(`${src.rel}:${rule.source?.start?.line ?? 0}: ${selectors.join(', ')}`)
      }
    })
  }
  return { violations, wrapped }
}

const HOVER_AUDIT = hoverAudit(SOURCE_ROOTS)

describe('#1376 输入/选择器族 :hover 规则包在 @media (hover: hover) 内', () => {
  it('每条触碰输入/选择器族的 :hover 规则都有 hover 祖先媒体（防触摸粘滞）', () => {
    expect(HOVER_AUDIT.violations, '输入/选择器族 :hover 规则未包在 @media (hover: hover) 内').toEqual([])
  })

  it('包裹确实生效（防空转）：至少 10 条输入/选择器族 hover 规则被包住', () => {
    expect(HOVER_AUDIT.wrapped).toBeGreaterThanOrEqual(10)
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// focus / error / disabled 语义
// ═══════════════════════════════════════════════════════════════════════════

describe('#1376 focus / error / disabled 语义', () => {
  it('.ds-input:focus-within 边框加粗到 2px 并步进到 --border-neutral-l3', () => {
    const rule = rulesWithSelector(componentsRoot, '.ds-input:focus-within').find(
      (r) => decl(r, 'border-width') === '2px',
    )
    expect(rule, '缺 .ds-input:focus-within 2px 规则').toBeDefined()
    expect(decl(rule, 'border-color')).toBe('var(--border-neutral-l3)')
  })

  it('.ds-input 的两条焦点环规则都在 @supports 里（:has 分支 + not 降级分支）', () => {
    const hasRule = lastRule(componentsRoot, '.ds-input:has(input:focus-visible)')
    expect(hasRule, '缺 .ds-input:has(input:focus-visible) 焦点环').toBeDefined()
    expect(
      supportsParams(hasRule!)
        .some((p) => /^selector\(:has\(\*\)\)$/.test(p)),
      '.ds-input:has(input:focus-visible) 必须在 @supports selector(:has(*)) 内',
    ).toBe(true)
    expect(decl(hasRule, 'outline'), '焦点环缺 outline').toBeTruthy()

    const fallback = rulesWithSelector(componentsRoot, '.ds-input:focus-within').filter(
      (r) => decl(r, 'outline') !== undefined,
    )
    expect(fallback.length, '缺 @supports not selector(:has(*)) 的 :focus-within 降级环').toBeGreaterThan(0)
    expect(
      supportsParams(fallback[fallback.length - 1]).some((p) => p.includes('not selector(:has(*))')),
      '降级环必须在 @supports not selector(:has(*)) 内',
    ).toBe(true)
  })

  it('.ds-input.is-error / .ds-textarea.is-error 用 status-error-default 边框', () => {
    for (const selector of ['.ds-input.is-error', '.ds-textarea.is-error']) {
      const rule = lastRule(componentsRoot, selector)
      expect(rule, `缺 ${selector} 规则`).toBeDefined()
      expect(decl(rule, 'border-color'), `${selector} 的 border-color`).toBe('var(--status-error-default)')
    }
  })

  it('.ds-input.is-disabled 三属性：禁用底 / 禁用字色 / not-allowed', () => {
    const rule = lastRule(componentsRoot, '.ds-input.is-disabled')
    expect(rule, '缺 .ds-input.is-disabled 规则').toBeDefined()
    expect(bgDecl(rule)).toBe('var(--bg-base-secondary)')
    expect(decl(rule, 'color')).toBe('var(--text-disabled)')
    expect(decl(rule, 'cursor')).toBe('not-allowed')
  })

  it('.ds-input input:disabled 字色与光标，且 :has(input:disabled) 包裹层在 @supports 内呈现禁用外观', () => {
    const inner = lastRule(componentsRoot, '.ds-input input:disabled')
    expect(inner, '缺 .ds-input input:disabled 规则').toBeDefined()
    expect(decl(inner, 'color')).toBe('var(--text-disabled)')
    expect(decl(inner, 'cursor')).toBe('not-allowed')

    const hasDisabled = lastRule(componentsRoot, '.ds-input:has(input:disabled)')
    expect(hasDisabled, '缺 .ds-input:has(input:disabled) 包裹层禁用规则').toBeDefined()
    expect(
      supportsParams(hasDisabled!).some((p) => /^selector\(:has\(\*\)\)$/.test(p)),
      '.ds-input:has(input:disabled) 必须在 @supports selector(:has(*)) 内（旧浏览器降级保持现状）',
    ).toBe(true)
    expect(bgDecl(hasDisabled)).toBe('var(--bg-base-secondary)')
    expect(decl(hasDisabled, 'color')).toBe('var(--text-disabled)')
    expect(decl(hasDisabled, 'cursor')).toBe('not-allowed')
  })

  it('.ds-select:disabled 与 .ds-textarea:disabled 禁用三属性', () => {
    const select = lastRule(componentsRoot, '.ds-select:disabled')
    expect(select, '缺 .ds-select:disabled 规则').toBeDefined()
    expect(bgDecl(select)).toBe('var(--bg-base-secondary)')
    expect(decl(select, 'color')).toBe('var(--text-disabled)')
    expect(decl(select, 'cursor')).toBe('not-allowed')

    const textarea = lastRule(componentsRoot, '.ds-textarea:disabled')
    expect(textarea, '缺 .ds-textarea:disabled 规则').toBeDefined()
    expect(bgDecl(textarea)).toBe('var(--bg-base-secondary)')
    expect(decl(textarea, 'color')).toBe('var(--text-disabled)')
    expect(decl(textarea, 'cursor')).toBe('not-allowed')
  })

  it('.ds-select:focus 与 .ds-textarea:focus 原有 token 规则保留', () => {
    const select = lastRule(componentsRoot, '.ds-select:focus')
    expect(select, '缺 .ds-select:focus 规则').toBeDefined()
    expect(decl(select, 'border-color')).toBe('var(--border-neutral-l2)')
    const textarea = lastRule(componentsRoot, '.ds-textarea:focus')
    expect(textarea, '缺 .ds-textarea:focus 规则').toBeDefined()
    expect(decl(textarea, 'border-color')).toBe('var(--border-contrast)')
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// 几何保持
// ═══════════════════════════════════════════════════════════════════════════

function rulesAcross(selector: string): Array<{ rel: string; rule: Rule }> {
  const out: Array<{ rel: string; rule: Rule }> = []
  for (const src of SOURCE_ROOTS) {
    for (const rule of rulesWithSelector(src.root, selector)) out.push({ rel: src.rel, rule })
  }
  return out
}

describe('#1376 共享输入/选择/文本域几何保持不变', () => {
  it('.ds-input 基础规则：min-height 32px / padding 0 --spacer-12 / radius-8', () => {
    const base = rulesWithSelector(componentsRoot, '.ds-input').find((r) => decl(r, 'display') === 'flex')
    expect(base, '缺 .ds-input 基础规则').toBeDefined()
    expect(decl(base, 'min-height')).toBe('32px')
    expect(decl(base, 'padding')).toBe('0 var(--spacer-12)')
    expect(decl(base, 'border-radius')).toBe('var(--radius-8)')
  })

  it('.ds-select 基础规则：height 32px / radius-8', () => {
    const base = rulesWithSelector(componentsRoot, '.ds-select').find(
      (r) => !isInsideCoarseMedia(r) && decl(r, 'height') !== undefined,
    )
    expect(base, '缺 .ds-select 基础规则').toBeDefined()
    expect(decl(base, 'height')).toBe('32px')
    expect(decl(base, 'border-radius')).toBe('var(--radius-8)')
  })

  it('.ds-textarea 基础规则：min-height 96px / radius-8', () => {
    const base = rulesWithSelector(componentsRoot, '.ds-textarea').find((r) => decl(r, 'min-height') !== undefined)
    expect(base, '缺 .ds-textarea 基础规则').toBeDefined()
    expect(decl(base, 'min-height')).toBe('96px')
    expect(decl(base, 'border-radius')).toBe('var(--radius-8)')
  })

  it('四个选择器触发器基础高度仍为 32px（含 SFC scoped 来源）', () => {
    for (const selector of [
      '.ds-dropdown__trigger',
      '.ds-sync-select__trigger',
      '.ds-datepicker__trigger',
      '.ds-timepicker__trigger',
    ]) {
      const candidates = rulesAcross(selector).filter(
        ({ rule }) => !isInsideCoarseMedia(rule) && decl(rule, 'height') !== undefined,
      )
      expect(candidates.length, `缺 ${selector} 的 height 规则`).toBeGreaterThan(0)
      expect(
        decl(candidates[candidates.length - 1].rule, 'height'),
        `${selector} 的 height`,
      ).toBe('32px')
    }
  })

  it('紧凑本地 hook 的桌面外高保持 base 实测值（shm 18px / fe-address 20px / data-view filter 24px）', () => {
    const expectDesktopHeight = (selector: string, height: string, relPart: string) => {
      const candidates = rulesAcross(selector).filter(
        ({ rel, rule }) =>
          rel.includes(relPart) && !isInsideCoarseMedia(rule) && decl(rule, 'height') !== undefined,
      )
      expect(candidates.length, `缺 ${relPart} ${selector} 的桌面 height 规则`).toBeGreaterThan(0)
      const rule = candidates[candidates.length - 1].rule
      expect(decl(rule, 'height'), `${relPart} ${selector} height`).toBe(height)
      expect(decl(rule, 'min-height'), `${relPart} ${selector} min-height`).toBe(height)
    }
    expectDesktopHeight('.shm-num-input', '18px', 'components/marketSources/CtpCard.vue')
    expectDesktopHeight('.shm-num-input', '18px', 'views/SettingsView.vue')
    expectDesktopHeight('.fe-address-input', '20px', 'components/marketSources/FrontendTable.vue')
    expectDesktopHeight('.data-view__filter-input', '24px', 'views/DataView.vue')
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// coarse 44px 命中区与源序
// ═══════════════════════════════════════════════════════════════════════════

interface CoarseEntry {
  file: string
  rel: string
  line: number
  selectors: string[]
  rule: Rule
}

const COARSE_RULES: CoarseEntry[] = []
for (const src of SOURCE_ROOTS) {
  src.root.walkAtRules('media', (at) => {
    if (!/pointer\s*:\s*coarse/.test(at.params)) return
    at.walkRules((rule) => {
      COARSE_RULES.push({
        file: src.file,
        rel: src.rel,
        line: rule.source?.start?.line ?? 0,
        selectors: rule.selectors.map((s) => s.trim()),
        rule,
      })
    })
  })
}

function coarseFor(selector: string, filePrefix?: string): CoarseEntry[] {
  return COARSE_RULES.filter(
    (entry) =>
      entry.selectors.includes(selector) &&
      (filePrefix === undefined || entry.file.startsWith(filePrefix)),
  )
}

describe('#1376 pointer: coarse 44px 命中区且源序正确', () => {
  it('.ds-input / .ds-select 的 coarse 规则晚于各自基础规则（同特异性源序生效）', () => {
    const inputBase = rulesWithSelector(componentsRoot, '.ds-input').find((r) => decl(r, 'display') === 'flex')
    const selectBase = rulesWithSelector(componentsRoot, '.ds-select').find(
      (r) => !isInsideCoarseMedia(r) && decl(r, 'height') !== undefined,
    )
    for (const [selector, baseRule] of [
      ['.ds-input', inputBase],
      ['.ds-select', selectBase],
    ] as const) {
      const baseLine = baseRule?.source?.start?.line ?? 0
      expect(baseLine, `缺 ${selector} 基础规则`).toBeGreaterThan(0)
      const rules = coarseFor(selector, COMPONENTS_CSS)
      expect(rules.length, `coarse 缺 ${selector} 命中区规则`).toBeGreaterThan(0)
      const last = rules[rules.length - 1]
      expect(decl(last.rule, 'min-height'), `coarse ${selector} min-height`).toBe('44px')
      expect(decl(last.rule, 'height'), `coarse ${selector} height`).toBe('auto')
      for (const r of rules) {
        expect(
          r.line,
          `${selector} 的 coarse 规则行号(${r.line})必须晚于基础规则行号(${baseLine})，否则被后写的基础规则压掉`,
        ).toBeGreaterThan(baseLine)
      }
    }
  })

  it('四个选择器触发器 coarse 命中区 44px（sync/time 基础在 SFC scoped，只写 min-height）', () => {
    // 基础规则在 components.css 本体的两个触发器可以写 height: auto；
    // sync-select / timepicker 的基础 height 在 scoped SFC 里，全局 coarse 只写 min-height
    // （避免与 scoped height 冲突，L1 拍板/#1376 stylelint dz/no-global-ds-shadow 修复）。
    const heightAuto = new Set(['.ds-dropdown__trigger', '.ds-datepicker__trigger'])
    for (const selector of [
      '.ds-dropdown__trigger',
      '.ds-sync-select__trigger',
      '.ds-datepicker__trigger',
      '.ds-timepicker__trigger',
    ]) {
      const rules = coarseFor(selector)
      expect(rules.length, `coarse 缺 ${selector} 命中区`).toBeGreaterThan(0)
      const last = rules[rules.length - 1]
      expect(decl(last.rule, 'min-height'), `coarse ${selector} min-height`).toBe('44px')
      if (heightAuto.has(selector)) {
        expect(decl(last.rule, 'height'), `coarse ${selector} height`).toBe('auto')
      } else {
        expect(decl(last.rule, 'height'), `coarse ${selector} 不得写 height（基础规则在 scoped SFC）`).toBeUndefined()
      }
    }
  })

  it('四个选择器选项/日格 coarse 命中区 44px（sync/time 基础在 SFC scoped，只写 min-height）', () => {
    const heightAuto = new Set(['.ds-dropdown__item', '.ds-datepicker__day'])
    for (const selector of [
      '.ds-dropdown__item',
      '.ds-sync-select__item',
      '.ds-timepicker__item',
      '.ds-datepicker__day',
    ]) {
      const rules = coarseFor(selector)
      expect(rules.length, `coarse 缺 ${selector} 命中区`).toBeGreaterThan(0)
      const last = rules[rules.length - 1]
      expect(decl(last.rule, 'min-height'), `coarse ${selector} min-height`).toBe('44px')
      if (heightAuto.has(selector)) {
        expect(decl(last.rule, 'height'), `coarse ${selector} height`).toBe('auto')
      } else {
        expect(decl(last.rule, 'height'), `coarse ${selector} 不得写 height（基础规则在 scoped SFC）`).toBeUndefined()
      }
    }
  })

  it('.ds-datepicker__nav coarse 44×44，.dashboard-pos-filter__trigger coarse 44px', () => {
    const nav = coarseFor('.ds-datepicker__nav')
    expect(nav.length, 'coarse 缺 .ds-datepicker__nav 命中区').toBeGreaterThan(0)
    expect(decl(nav[nav.length - 1].rule, 'min-width')).toBe('44px')
    expect(decl(nav[nav.length - 1].rule, 'min-height')).toBe('44px')

    const pos = coarseFor('.dashboard-pos-filter__trigger', DASHBOARD_CSS)
    expect(pos.length, 'dashboard.css coarse 缺 .dashboard-pos-filter__trigger 命中区').toBeGreaterThan(0)
    expect(decl(pos[pos.length - 1].rule, 'min-height')).toBe('44px')
    expect(decl(pos[pos.length - 1].rule, 'height')).toBe('auto')
  })

  it('紧凑本地字段在各自 scoped <style> 里有 coarse 44px 覆盖', () => {
    const expectations: Array<[string, string]> = [
      ['components/marketSources/CtpCard.vue', '.shm-num-input'],
      ['views/SettingsView.vue', '.shm-num-input'],
      ['components/marketSources/FrontendTable.vue', '.fe-address-input'],
      ['views/DataView.vue', '.data-view__filter-input'],
      ['views/DataView.vue', '.data-view__filter-select .ds-select'],
    ]
    for (const [rel, selector] of expectations) {
      const prefix = join(SRC_ROOT, rel) + '#style'
      const rules = coarseFor(selector, prefix)
      expect(rules.length, `${rel} 缺 coarse ${selector} 44px 覆盖`).toBeGreaterThan(0)
      const last = rules[rules.length - 1]
      expect(decl(last.rule, 'min-height'), `${rel} coarse ${selector} min-height`).toBe('44px')
      expect(decl(last.rule, 'height'), `${rel} coarse ${selector} height`).toBe('auto')
    }
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// 选择器触发器/选项键盘可操作（原生 <button>）
// ═══════════════════════════════════════════════════════════════════════════

describe('#1376 选择器触发器/选项均为原生 <button>（可聚焦/键盘可达）', () => {
  const targets: Array<[string, string[]]> = [
    ['components/shared/Dropdown.vue', ['ds-dropdown__trigger', 'ds-dropdown__item']],
    ['components/shared/SyncSelect.vue', ['ds-sync-select__trigger', 'ds-sync-select__item']],
    ['components/shared/DatePicker.vue', ['ds-datepicker__trigger', 'ds-datepicker__nav', 'ds-datepicker__day']],
    ['components/shared/TimePicker.vue', ['ds-timepicker__trigger', 'ds-timepicker__item']],
    ['views/DashboardView.vue', ['dashboard-pos-filter__trigger']],
  ]

  for (const [rel, classes] of targets) {
    it(`${rel} 的 ${classes.join(' / ')} 都是 <button>`, () => {
      const tpl = VUE_TEMPLATES.find((t) => t.rel === rel)
      expect(tpl, `未找到 ${rel}`).toBeDefined()
      for (const cls of classes) {
        const els = tpl!.elements.filter((el) => el.tokens.includes(cls))
        expect(els.length, `${rel} 缺 .${cls} 元素`).toBeGreaterThan(0)
        const nonButton = els.filter((el) => el.tag !== 'button')
        expect(nonButton, `${rel}: .${cls} 必须挂在原生 <button> 上`).toEqual([])
      }
    })
  }
})

// ═══════════════════════════════════════════════════════════════════════════
// 反向自证（#309 恒真断言防范：把旧实现/违规形态喂给同一纯判定必须报错）
// ═══════════════════════════════════════════════════════════════════════════

describe('#1376 反向自证：违规形态喂给同一判定必红', () => {
  it('结构判定：裸 input、input 自挂 ds-input、裸 select、裸 textarea 各报一类', () => {
    const bad = parseTemplate(
      'synthetic.vue',
      `<template><div>
        <input type="text" class="ds-input" />
        <input type="text" />
        <select class="ds-select"></select>
        <textarea class="plain"></textarea>
        <span class="ds-input"></span>
      </div></template>`,
    )
    const audit = auditTemplateStructure(bad)
    expect(audit.inputs.length).toBeGreaterThanOrEqual(2)
    expect(audit.selects.length).toBeGreaterThanOrEqual(1)
    expect(audit.textareas.length).toBeGreaterThanOrEqual(1)
    expect(audit.wrappers.length).toBeGreaterThanOrEqual(1)
  })

  it('结构判定：合规包裹结构不报（复选框/radio/file 等非文本 input 不受包裹要求）', () => {
    const good = parseTemplate(
      'synthetic.vue',
      `<template><div>
        <label class="ds-check"><input type="checkbox" /></label>
        <div class="ds-input"><input type="text" /></div>
        <div class="ds-select-wrap"><select class="ds-select"></select></div>
        <textarea class="ds-textarea"></textarea>
        <span class="ds-input order-ticket__exchange"></span>
        <input type="file" class="replace-input" />
      </div></template>`,
    )
    expect(auditTemplateStructure(good)).toEqual({ inputs: [], selects: [], textareas: [], wrappers: [] })
  })

  it('hook 判定：外观/交互属性与 :hover/:focus/:disabled 均被报出，几何属性放行', () => {
    const bad = postcss.parse(
      '.shm-num-input { width: 72px; border: 1px solid red; background: transparent; color: #000; cursor: pointer; transition: border-color .2s; opacity: .6; outline: none; box-shadow: none; }\n' +
        '.fe-address-input:focus { border-color: blue; }\n' +
        '.strategy-console__textarea:focus-visible { outline: 2px solid red; }\n' +
        '.shm-num-input:disabled { opacity: .6; }\n',
    )
    const violations = hookStyleViolations(bad)
    // 7 个禁属性 + 3 条伪状态选择器（:focus / :focus-visible / :disabled）各至少 1 条
    expect(violations.length).toBeGreaterThanOrEqual(10)

    const good = postcss.parse(
      '.data-view__filter-select .ds-select { height: 24px; padding: 0 4px; border-radius: 4px; font-size: 12px; line-height: 16px; }\n' +
        '.data-view__filter-select .ds-select__icon { right: 4px; }\n' +
        '.shm-num-input { display: inline-flex; width: 72px; padding: 0 4px; border-radius: 4px; font-size: 12px; }\n' +
        '@media (pointer: coarse) { .shm-num-input { min-height: 44px; height: auto; } }\n',
    )
    expect(hookStyleViolations(good)).toEqual([])
  })

  it('hover 判定：未包 @media (hover: hover) 被报出，包住则计为 wrapped', () => {
    const bad = hoverAudit([
      {
        rel: 'bad.css',
        root: postcss.parse('.ds-dropdown__trigger:hover { color: red; }'),
      },
    ])
    expect(bad.violations.length).toBe(1)
    expect(bad.wrapped).toBe(0)

    const good = hoverAudit([
      {
        rel: 'good.css',
        root: postcss.parse('@media (hover: hover) { .ds-dropdown__trigger:hover { color: red; } }'),
      },
    ])
    expect(good.violations).toEqual([])
    expect(good.wrapped).toBe(1)
  })

  it('coarse 源序：coarse 写在基础规则之前会被行号判据拦下（旧块残留即此形态）', () => {
    const bad = postcss.parse(
      '@media (pointer: coarse) { .ds-input { min-height: 44px; height: auto; } }\n' +
        '.ds-input { display: flex; min-height: 32px; }',
    )
    const base = rulesWithSelector(bad, '.ds-input').find((r) => !isInsideCoarseMedia(r))
    const coarse = rulesWithSelector(bad, '.ds-input').find((r) => isInsideCoarseMedia(r))
    expect(base).toBeDefined()
    expect(coarse).toBeDefined()
    const baseLine = base!.source!.start!.line
    const coarseLine = coarse!.source!.start!.line
    expect(coarseLine > baseLine, 'coarse 在基础规则之前 → 本条判据应判失败').toBe(false)
  })
})
