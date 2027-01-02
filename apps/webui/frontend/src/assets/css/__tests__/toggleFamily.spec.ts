import { describe, it, expect } from 'vitest'
import { readFileSync, readdirSync, statSync } from 'node:fs'
import { dirname, join, extname } from 'node:path'
import { fileURLToPath } from 'node:url'
import postcss, { type AtRule, type Container, type Root, type Rule } from 'postcss'

// #1377：控件族收敛——复选框/单选框/开关/滑块 的样式与结构回归护栏。
// 本 spec 锁七件不变量（全部「改回去必红」的形态，末尾附反向自证）：
//   1. 结构：所有 checkbox/radio/range 都走共享族——checkbox 在 .ds-check 或 .ds-switch
//      label 内、radio 在 .ds-radio label 内、range 自带 .ds-slider；手写 .ds-switch 模板只允许
//      SyncSwitch.vue 内部；服务端驱动控件（FrontendTable / BrokerCard）用共享 SyncCheckbox /
//      SyncRadio；SyncSwitch 每个调用点都传 label。
//   2. 焦点环 DOM 前提：视觉块（__box/__dot/__track）必须是 input 的紧邻下一兄弟。
//   3. 本地 hook 只做几何/排版/布局（登记表 + DESIGN.md 登记 + 模板在用 + 禁外观/交互声明）；
//      import-wizard 卡片与 order-ticket 方向单选是登记过的 composite/语义例外。
//   4. 开关族 :hover 规则全部包在 @media (hover: hover) 内（至少 1 条，防空转）。
//   5. pointer: coarse 44px 命中区与**源序**：check/radio 的 coarse 规则必须在基础规则之后
//      （旧 P5-T3 块里的同特异性规则会被后写基础规则压掉）；dense 复选框/开关有 44×44 命中区；
//      slider 也有 44px 命中区。
//   6. 非乐观等待态的共享 CSS：check/radio/switch 的 pending 旋转指示 + pointer-events:none +
//      保留最后确认的底色/填充（不把 waiting 画成 changed）；disabled 共享降级；slider disabled。
//   7. 基础几何不变（16px 盒/点、36×20 / 28×16 开关、4px 轨道 / 14px 滑块、40px 行高）。
//
// 「开关族」= .ds-check / .ds-radio / .ds-switch / .ds-slider + 共享组件 SyncSwitch / SyncCheckbox /
// SyncRadio + 各调用点本地 hook/composite。按钮（#1375）、输入（#1376）、页签（#1378）不在本票范围。

const SPEC_DIR = dirname(fileURLToPath(import.meta.url))
const CSS_DIR = join(SPEC_DIR, '..')
const SRC_ROOT = join(CSS_DIR, '..', '..')
const REPO_ROOT = join(SRC_ROOT, '..', '..', '..', '..')
const COMPONENTS_CSS = join(CSS_DIR, 'components.css')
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

const componentsRoot = postcss.parse(readFileSync(COMPONENTS_CSS, 'utf8'), { from: COMPONENTS_CSS })
const designSource = readFileSync(DESIGN_MD, 'utf8')

function designSection(heading: string): string {
  const start = designSource.indexOf(heading)
  if (start === -1) throw new Error(`DESIGN.md 缺少 ${heading} 段`)
  const rest = designSource.slice(start + heading.length)
  const next = rest.search(/\n### /)
  return next === -1 ? rest : rest.slice(0, next)
}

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

function lastRule(root: Root, selector: string, prop?: string): Rule | undefined {
  const rules = rulesWithSelector(root, selector).filter(
    (r) => prop === undefined || decl(r, prop) !== undefined,
  )
  return rules[rules.length - 1]
}

function isInsideMedia(rule: Rule, pattern: RegExp): boolean {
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

const isInsideHoverMedia = (rule: Rule): boolean =>
  isInsideMedia(rule, /(?:any-)?hover\s*:\s*hover/)
const isInsideCoarseMedia = (rule: Rule): boolean => isInsideMedia(rule, /pointer\s*:\s*coarse/)
const isInsideReducedMotion = (rule: Rule): boolean =>
  isInsideMedia(rule, /prefers-reduced-motion\s*:\s*reduce/)
const isInsideFineMedia = (rule: Rule): boolean => isInsideMedia(rule, /pointer\s*:\s*fine/)

function ruleLine(rule: Rule): number {
  return rule.source?.start?.line ?? 0
}

// ═══════════════════════════════════════════════════════════════════════════
// 模板解析（剥 script/style/注释保持行号；用栈跟踪祖先 class 词）
// ═══════════════════════════════════════════════════════════════════════════

const VOID_TAGS = new Set([
  'area', 'base', 'br', 'col', 'embed', 'hr', 'img', 'input', 'link', 'meta',
  'param', 'source', 'track', 'wbr',
])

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
  attrs: string
  ancestors: string[][]
}

interface ParsedTemplate {
  rel: string
  source: string
  elements: TemplateElement[]
  controlInputs: TemplateElement[]
  controlLabels: TemplateElement[]
}

function inputType(attrs: string): string | null {
  const type = attrValue(attrs, 'type')
  if (type === null) return null
  return type.trim().toLowerCase()
}

/** 提取模板中的真实标签；记录每个 input 与其后的下一个标签（用于相邻兄弟/结构判定）。 */
function parseTemplate(rel: string, rawSource: string): ParsedTemplate {
  const text = stripNonTemplate(rawSource)
  const parsed: ParsedTemplate = {
    rel,
    source: text,
    elements: [],
    controlInputs: [],
    controlLabels: [],
  }
  const stack: TemplateElement[] = []
  const tagRe = /<(\/?)([A-Za-z][\w-]*)((?:"[^"]*"|'[^']*'|[^>"'])*)(\/?)>/gs
  let m: RegExpExecArray | null
  while ((m = tagRe.exec(text)) !== null) {
    const [, closing, tag, rawAttrs, closeSlash] = m
    if (closing) {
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
    }
    parsed.elements.push(el)
    if (tag === 'input') {
      const type = inputType(attrs)
      if (type === 'checkbox' || type === 'radio' || type === 'range') parsed.controlInputs.push(el)
    }
    if (tag === 'label' && tokens.some((t) => t === 'ds-check' || t === 'ds-radio' || t === 'ds-switch')) {
      parsed.controlLabels.push(el)
    }
    if (!selfClosed && !VOID_TAGS.has(tag)) stack.push(el)
  }
  return parsed
}

const VUE_FILES = collectFiles(SRC_ROOT, '.vue')
const VUE_TEMPLATES = VUE_FILES.map((file) =>
  parseTemplate(relPath(file), readFileSync(file, 'utf8')),
)

const INPUT_TO_VISUAL: Record<string, { labelToken: string; visual: string }> = {
  checkbox: { labelToken: 'ds-check', visual: 'ds-check__box' },
  radio: { labelToken: 'ds-radio', visual: 'ds-radio__dot' },
}
const INPUT_TO_VISUAL_SWITCH = { labelToken: 'ds-switch', visual: 'ds-switch__track' }

interface ToggleStructureAudit {
  rawInputs: string[]
  siblings: string[]
  switches: string[]
  missingLabels: string[]
}

/** 给定解析后的模板集合，审计控件族结构（纯函数，便于反向自证）。 */
function auditToggleStructure(templates: ParsedTemplate[]): ToggleStructureAudit {
  const out: ToggleStructureAudit = { rawInputs: [], siblings: [], switches: [], missingLabels: [] }
  for (const parsed of templates) {
    const { rel, source } = parsed
    // 每个 input 之后的下一个开标签（跨过空白与注释；若先遇到闭合标签则说明无视觉兄弟）
    const tagRe = /<(\/?)([A-Za-z][\w-]*)((?:"[^"]*"|'[^']*'|[^>"'])*)(\/?)>/gs
    const events = [...source.matchAll(tagRe)]
    for (const el of parsed.elements) {
      if (el.tag === 'label' && el.tokens.includes('ds-switch')) {
        if (rel !== 'components/shared/SyncSwitch.vue') {
          out.switches.push(`${rel}:${el.line}: 手写 .ds-switch label（应使用 SyncSwitch 组件）`)
        }
      }
    }
    for (const el of parsed.controlInputs) {
      const type = inputType(el.attrs)
      if (type === 'range') {
        if (!el.tokens.includes('ds-slider')) {
          out.rawInputs.push(`${rel}:${el.line}: <input type="range"> 缺 .ds-slider`)
        }
        continue
      }
      const spec = type === 'checkbox' ? INPUT_TO_VISUAL.checkbox : INPUT_TO_VISUAL.radio
      const switchSpec = INPUT_TO_VISUAL_SWITCH
      const inSharedLabel = el.ancestors.some(
        (toks) => toks.includes(spec.labelToken) || (type === 'checkbox' && toks.includes(switchSpec.labelToken)),
      )
      if (!inSharedLabel) {
        out.rawInputs.push(`${rel}:${el.line}: 裸 <input type="${type}"> 不在共享 ${spec.labelToken} label 内`)
        continue
      }
      // 解析该 input 的事件位置：找到同名 line/attrs 的事件（同一模板内顺序一致）
      const eventIndex = events.findIndex(
        (ev) => {
          const [, closing, tag, rawAttrs] = ev
          if (closing || tag !== 'input') return false
          const line = source.slice(0, ev.index).split('\n').length
          return line === el.line && (rawAttrs ?? '').includes('type')
        },
      )
      if (eventIndex === -1 || eventIndex + 1 >= events.length) {
        out.siblings.push(`${rel}:${el.line}: input 之后找不到视觉兄弟元素`)
        continue
      }
      const next = events[eventIndex + 1]
      if (next[1] === '/') {
        out.siblings.push(`${rel}:${el.line}: input 的紧邻下一节点是闭合标签（缺少 ${spec.visual}）`)
        continue
      }
      const nextAttrs = next[3] ?? ''
      const nextClass = attrValue(nextAttrs, 'class') ?? ''
      const expected = el.ancestors.some((toks) => toks.includes('ds-switch'))
        ? switchSpec.visual
        : spec.visual
      if (!nextClass.split(/\s+/).includes(expected)) {
        out.siblings.push(`${rel}:${el.line}: input 的紧邻下一兄弟不是 .${expected}（实际 class="${nextClass}"）`)
      }
    }
  }
  return out
}

// ═══════════════════════════════════════════════════════════════════════════
// 1. 结构：共享族覆盖全部复选框/单选框/滑块，手写开关归零
// ═══════════════════════════════════════════════════════════════════════════
describe('#1377 结构：checkbox/radio/slider 统一到共享族；手写开关归零', () => {
  const audit = auditToggleStructure(VUE_TEMPLATES)

  it('所有 checkbox/radio 都在共享 label 内，所有 range 都带 .ds-slider', () => {
    expect(audit.rawInputs).toEqual([])
  })

  it('视觉块（__box / __dot / __track）是 input 的紧邻下一兄弟', () => {
    expect(audit.siblings).toEqual([])
  })

  it('手写 .ds-switch 模板只在 SyncSwitch.vue 内部，调用点一律走 SyncSwitch', () => {
    expect(audit.switches).toEqual([])
    const template = VUE_TEMPLATES.find((t) => t.rel === 'components/shared/SyncSwitch.vue')
    expect(template, '缺少 SyncSwitch.vue').toBeDefined()
    expect(template!.controlLabels.some((l) => l.tokens.includes('ds-switch'))).toBe(true)
  })

  it('SyncSwitch 调用点都传了 label（读屏可报出名称）', () => {
    let sites = 0
    for (const tpl of VUE_TEMPLATES) {
      if (tpl.rel === 'components/shared/SyncSwitch.vue') continue
      const raw = tpl.source
      for (const m of raw.matchAll(/<SyncSwitch\b((?:"[^"]*"|'[^']*'|[^>"'])*)>/gs)) {
        sites++
        const attrs = m[1]
        const hasLabel = attrValue(attrs, 'label') !== null || attrValue(attrs, ':label') !== null
        expect(hasLabel, `${tpl.rel} 的 SyncSwitch 缺 label`).toBe(true)
      }
    }
    // 迁移后至少 7 个调用点（LoginPanel / RiskPause / RiskThreshold / TdAutoLogin /
    // MonitorView / UserManagement / LogViewer）；下降先确认调用点删了而非扫描坏。
    expect(sites, '没有扫到任何 SyncSwitch 调用点，扫描逻辑已失效').toBeGreaterThanOrEqual(7)
  })

  it('服务端驱动控件用共享组件：FrontendTable 用 SyncCheckbox、BrokerCard 用 SyncRadio', () => {
    const frontend = VUE_TEMPLATES.find((t) => t.rel === 'components/marketSources/FrontendTable.vue')
    const broker = VUE_TEMPLATES.find((t) => t.rel === 'components/marketSources/BrokerCard.vue')
    const logViewer = VUE_TEMPLATES.find((t) => t.rel === 'components/logs/LogViewerTab.vue')
    expect(frontend, '缺少 FrontendTable.vue').toBeDefined()
    expect(broker, '缺少 BrokerCard.vue').toBeDefined()
    expect(logViewer, '缺少 LogViewerTab.vue').toBeDefined()
    expect(frontend!.source).toContain('<SyncCheckbox')
    expect(frontend!.source).not.toMatch(/type="checkbox"/)
    expect(broker!.source).toContain('<SyncRadio')
    expect(broker!.source).not.toMatch(/type="radio"/)
    expect(logViewer!.source).toContain('<SyncSwitch')
    expect(logViewer!.source).not.toMatch(/class="ds-switch"/)
  })

  it('共享组件文件存在且沿用同一可访问契约（真实 input + label 落 aria-label）', () => {
    const sharedDir = join(SRC_ROOT, 'components', 'shared')
    for (const name of ['SyncSwitch.vue', 'SyncCheckbox.vue', 'SyncRadio.vue']) {
      const text = readFileSync(join(sharedDir, name), 'utf8')
      expect(text, `${name} 缺 aria-label`).toContain(':aria-label="props.label"')
      expect(text, `${name} 缺真实 input`).toContain('type=')
    }
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// 2. 本地 hook / composite 登记表（几何排版 hook 不做外观交互）
// ═══════════════════════════════════════════════════════════════════════════

const SIMPLE_TOGGLE_HOOKS = [
  'front-table__check',
  'dashboard-panel__check',
  'td-form__check',
  'td-form__check--fixed',
  'td-columns__check',
  'td-fund__select',
  'td-order__select',
  'td-position__select',
  'td-trade__select',
  'td-transfer__select',
  'data-view__row-select',
  'strategy-file-workspace__hidden-toggle',
  'broker-card__radio',
] as const

const COMPOSITE_TOGGLE_HOOKS = [
  'import-wizard__option',
  'import-wizard__chip',
  'order-ticket__direction',
] as const

const ALLOWED_HOOK_PROPS = new Set([
  'display',
  'align-items',
  'gap',
  'flex-shrink',
  'flex',
  'width',
  'height',
  'min-height',
  'padding',
  'margin',
  'font-size',
  'line-height',
  'color',
  'white-space',
  'box-sizing',
])

function classTokensInSelector(selector: string): string[] {
  return [...selector.matchAll(/\.([A-Za-z0-9_-]+)/g)].map((m) => m[1])
}

/** 对一个简单 hook 类，检查所有规则是否越权（外观/交互/伪状态）。纯函数。 */
function hookStyleViolations(root: Root, hook: string): string[] {
  const violations: string[] = []
  root.walkRules((rule) => {
    const selectors = (rule.selectors ?? []).map((s) => s.trim())
    if (!selectors.some((s) => classTokensInSelector(s).includes(hook))) return
    for (const sel of selectors) {
      if (/:hover|:focus|:disabled|:checked|:active|::before|::after/.test(sel)) {
        violations.push(`${sel}: hook 不得写交互/伪元素规则`)
      }
    }
    rule.walkDecls((d) => {
      const prop = d.prop.trim().toLowerCase()
      if (!ALLOWED_HOOK_PROPS.has(prop)) {
        violations.push(`${selectors.join(', ')} { ${prop}: ${d.value} }`)
      }
    })
  })
  return violations
}

describe('#1377 本地 hook：只做几何/排版/布局，登记到 DESIGN', () => {
  const usedHooks = new Set<string>()
  const usageTokenSets: string[][] = []
  for (const tpl of VUE_TEMPLATES) {
    for (const label of tpl.controlLabels) {
      usageTokenSets.push(label.tokens)
      for (const token of label.tokens) {
        if (token.startsWith('ds-')) continue
        usedHooks.add(token)
      }
    }
    // 共享组件调用点的 class attr（SyncCheckbox/SyncRadio 根 label 合并父级 class；
    // FrontendTable 的 front-table__check、BrokerCard 的 broker-card__radio 走这里）
    for (const el of tpl.elements) {
      if (!['SyncCheckbox', 'SyncRadio', 'SyncSwitch'].includes(el.tag)) continue
      usageTokenSets.push(el.tokens)
      for (const token of el.tokens) {
        if (token.startsWith('ds-')) continue
        usedHooks.add(token)
      }
    }
  }
  const compositePrefix = (token: string): string | null =>
    COMPOSITE_TOGGLE_HOOKS.find((c) => token === c || token.startsWith(`${c}--`)) ?? null

  it('模板里出现的控制 label 额外类都在登记表内（新增/删除需同步表 + DESIGN）', () => {
    const unknown: string[] = []
    for (const token of usedHooks) {
      if ((SIMPLE_TOGGLE_HOOKS as readonly string[]).includes(token)) continue
      if (compositePrefix(token) !== null) continue
      unknown.push(token)
    }
    expect(unknown, `未登记的本地类：${unknown.join(', ')}`).toEqual([])
  })

  it('登记表每一项都真在模板在用（防表里留死项）', () => {
    const unused: string[] = []
    for (const hook of SIMPLE_TOGGLE_HOOKS) {
      if (!usedHooks.has(hook)) unused.push(hook)
    }
    for (const hook of COMPOSITE_TOGGLE_HOOKS) {
      if (![...usedHooks].some((t) => t === hook || t.startsWith(`${hook}--`))) unused.push(hook)
    }
    expect(unused, `登记表里从未在模板使用的项：${unused.join(', ')}`).toEqual([])
  })

  it('简单 hook 的规则只含布局/排版属性，无外观/交互/伪状态', () => {
    const violations: string[] = []
    for (const { rel, root } of SOURCE_ROOTS) {
      for (const hook of SIMPLE_TOGGLE_HOOKS) {
        for (const v of hookStyleViolations(root, hook)) violations.push(`${rel}: ${v}`)
      }
    }
    expect(violations).toEqual([])
  })

  it('紧凑 hook 的 coarse 44px 命中区：scoped min-height:0 压过全局规则时，必须显式恢复或挂 ds-check--dense', () => {
    // import-wizard__option 是两行内容的卡片（padding 8+8 + 两行文字 > 44px），按内容自然达标；
    // 其余把 min-height 压到 0/auto 的 hook 必须二选一：scoped coarse 44px，或用 ds-check--dense
    // 的 44×44 ::after 伪元素（36px 表格行高不变）。
    const CARD_TALL_EXEMPT = ['import-wizard__option', 'import-wizard__option--disabled']
    const compactTokens = new Set<string>()
    for (const { root } of SOURCE_ROOTS) {
      root.walkRules((rule) => {
        const value = decl(rule, 'min-height')
        if (value !== '0' && value !== 'auto') return
        if (isInsideFineMedia(rule)) return
        if (isInsideCoarseMedia(rule)) return
        for (const sel of rule.selectors ?? []) {
          for (const cls of classTokensInSelector(sel)) {
            if (cls.startsWith('ds-')) continue
            compactTokens.add(cls)
          }
        }
      })
    }
    const coarse44 = new Set<string>()
    for (const { root } of SOURCE_ROOTS) {
      root.walkRules((rule) => {
        if (!isInsideCoarseMedia(rule)) return
        if (decl(rule, 'min-height') !== '44px') return
        for (const sel of rule.selectors ?? []) {
          for (const cls of classTokensInSelector(sel)) coarse44.add(cls)
        }
      })
    }
    const violations: string[] = []
    for (const hook of compactTokens) {
      if (!(SIMPLE_TOGGLE_HOOKS as readonly string[]).includes(hook) &&
          !(COMPOSITE_TOGGLE_HOOKS as readonly string[]).includes(hook)) continue
      if (CARD_TALL_EXEMPT.includes(hook)) continue
      if (coarse44.has(hook)) continue
      // ds-check--dense 伪元素覆盖：要求所有用到该 hook 的 label/组件调用点都带修饰类
      const usages = usageTokenSets.filter((tokens) =>
        tokens.includes(hook) || tokens.some((t) => t.startsWith(`${hook}--`) && hook === 'import-wizard__option'),
      )
      const allDense = usages.length > 0 && usages.every((tokens) => tokens.includes('ds-check--dense'))
      if (!allDense) violations.push(`${hook}: min-height 压到 0/auto 但缺少 coarse 44px 命中区`)
    }
    expect(violations).toEqual([])
    // 防空转：当前至少应有 8 个紧凑类通过两种方式达标（chip 走 scoped coarse）
    expect(compactTokens.size, '没有扫到任何紧凑 hook 的 min-height 规则，扫描逻辑已失效').toBeGreaterThanOrEqual(8)
  })

  it('DESIGN.md 登记了全部 hook / composite 名，并带有控件族共享实现段', () => {
    const section = designSection('### Checkboxes, radios and sliders')
    for (const hook of [...SIMPLE_TOGGLE_HOOKS, ...COMPOSITE_TOGGLE_HOOKS]) {
      expect(section, `DESIGN.md 控件族段缺少 \`${hook}\``).toContain('`' + hook + '`')
    }
    expect(section).toMatch(/shared implementation/i)
    expect(section).toMatch(/hover:\s*hover/)
    expect(section).toMatch(/pointer:\s*coarse|44px/)
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// 3. hover 规则包 @media (hover: hover)
// ═══════════════════════════════════════════════════════════════════════════

const TOGGLE_HOVER_PATTERN =
  /ds-check|ds-radio|ds-switch|ds-slider|import-wizard__option|import-wizard__chip|order-ticket__direction|__select\b|hidden-toggle|front-table__check|dashboard-panel__check|td-form__check|td-columns__check|broker-card__radio/

interface HoverAudit {
  violations: string[]
  wrapped: number
}

/** 统计控件族 :hover 规则的媒体包装情况。纯函数（反向自证复用）。 */
function hoverAudit(
  sources: Array<{ rel: string; root: Root }>,
  pattern: RegExp = TOGGLE_HOVER_PATTERN,
): HoverAudit {
  const out: HoverAudit = { violations: [], wrapped: 0 }
  for (const { rel, root } of sources) {
    root.walkRules((rule) => {
      if (!rule.selectors.some((s) => s.includes(':hover'))) return
      if (!rule.selectors.some((s) => pattern.test(s))) return
      if (isInsideHoverMedia(rule)) out.wrapped++
      else out.violations.push(`${rel}: ${rule.selectors.join(', ')}`)
    })
  }
  return out
}

describe('#1377 hover：控件族 :hover 全部包进 @media (hover: hover)', () => {
  const audit = hoverAudit(SOURCE_ROOTS)

  it('无未包装的控件族 :hover 规则，且确实扫到已包装规则（防空转）', () => {
    expect(audit.violations).toEqual([])
    // import-wizard__option:hover 是当前唯一控件族 hover 规则（#1377 包装）
    expect(audit.wrapped, '没有扫到任何控件族 :hover 规则，扫描逻辑已失效').toBeGreaterThanOrEqual(1)
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// 4. coarse 44px 命中区 + 源序
// ═══════════════════════════════════════════════════════════════════════════

describe('#1377 触屏命中区 44px：源序生效，不变形', () => {
  it('check/radio 的 coarse min-height 44px 恰好一条且位于基础 min-height 40px 规则之后', () => {
    const baseRule = componentsRoot
      .nodes
      .find(
        (n) =>
          n.type === 'rule' &&
          (n as Rule).selectors.some((s) => s.trim() === '.ds-check') &&
          (n as Rule).selectors.some((s) => s.trim() === '.ds-radio'),
      ) as Rule | undefined
    expect(baseRule, '缺少 .ds-check/.ds-radio 基础规则').toBeDefined()
    expect(decl(baseRule, 'min-height')).toBe('40px')

    const coarseRules: Rule[] = []
    componentsRoot.walkAtRules('media', (at) => {
      if (!/pointer\s*:\s*coarse/.test(at.params)) return
      at.walkRules((rule) => {
        if (!rule.selectors.some((s) => s.trim() === '.ds-check')) return
        if (decl(rule, 'min-height') !== undefined) coarseRules.push(rule)
      })
    })
    expect(coarseRules, 'coarse 下 .ds-check 的 min-height 规则应恰好一条（旧 P5-T3 块残留会导致空转）').toHaveLength(1)
    const coarse = coarseRules[0]!
    expect(decl(coarse, 'min-height')).toBe('44px')
    for (const sel of ['.ds-check', '.ds-radio']) {
      const covered = (coarse.selectors ?? []).some((s) => s.trim() === sel)
      expect(covered, `coarse 规则缺少 ${sel}`).toBe(true)
    }
    expect(isInsideCoarseMedia(coarse)).toBe(true)
    expect(ruleLine(coarse), 'coarse 规则必须晚于基础规则（同特异性按源序）').toBeGreaterThan(
      ruleLine(baseRule!),
    )
  })

  it('旧 P5-T3 coarse 块不再写 .ds-check/.ds-radio/.ds-switch 命中区（全部集中到文件末尾块）', () => {
    const offenders: string[] = []
    componentsRoot.walkAtRules('media', (at) => {
      if (!/pointer\s*:\s*coarse/.test(at.params)) return
      at.walkRules((rule) => {
        for (const raw of rule.selectors ?? []) {
          const sel = raw.trim()
          if (!/^\.ds-(?:check|radio|switch)\b/.test(sel)) continue
          // 只允许文件末尾的 #1377 块（行号在 #1376 块之后，即 coarse 全块中最后移动者）
          offenders.push(sel)
        }
      })
    })
    // 并列两个 coarse 块里合法选择器：.ds-check / .ds-radio / .ds-check--dense::after /
    // .ds-switch::after；旧块残留会让这里多出重复 .ds-check/.ds-radio/.ds-switch::after。
    expect(offenders.length, 'coarse 块中控件族选择器数量异常（疑似旧块残留）').toBe(4)
  })

  it('开关与 dense 复选框的 44×44 命中区是透明绝对定位伪元素（不改胶囊/行高几何）', () => {
    const checkPseudo = (selector: string) => {
      let found: Rule | undefined
      componentsRoot.walkAtRules('media', (at) => {
        if (!/pointer\s*:\s*coarse/.test(at.params)) return
        at.walkRules((rule) => {
          if ((rule.selectors ?? []).some((s) => s.trim() === selector)) {
            if (isInsideCoarseMedia(rule)) found = rule
          }
        })
      })
      expect(found, `缺少 coarse ${selector}`).toBeDefined()
      expect(decl(found, 'content')).toBe("''")
      expect(decl(found, 'position')).toBe('absolute')
      expect(decl(found, 'width')).toBe('44px')
      expect(decl(found, 'height')).toBe('44px')
      expect(decl(found, 'top')).toBe('50%')
      expect(decl(found, 'left')).toBe('50%')
      expect(decl(found, 'transform')).toBe('translate(-50%, -50%)')
    }
    checkPseudo('.ds-switch::after')
    checkPseudo('.ds-check--dense::after')
  })

  it('slider 在 coarse 下有 44px 命中区且基础 4px 轨道几何不变', () => {
    const base = lastRule(componentsRoot, '.ds-slider', 'width')
    expect(base, '缺少 .ds-slider 基础规则').toBeDefined()
    expect(decl(base, 'height')).toBe('4px')

    let coarseSlider: Rule | undefined
    componentsRoot.walkAtRules('media', (at) => {
      if (!/pointer\s*:\s*coarse/.test(at.params)) return
      at.walkRules((rule) => {
        if ((rule.selectors ?? []).some((s) => s.trim() === '.ds-slider')) {
          if (isInsideCoarseMedia(rule) && decl(rule, 'height') !== undefined) coarseSlider = rule
        }
      })
    })
    expect(coarseSlider, '缺少 coarse .ds-slider 命中区规则').toBeDefined()
    expect(decl(coarseSlider!, 'height')).toBe('44px')
    expect(ruleLine(coarseSlider!), 'coarse slider 规则必须晚于基础规则').toBeGreaterThan(ruleLine(base!))
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// 5. 非乐观等待态 + disabled 共享语义 + 焦点环
// ═══════════════════════════════════════════════════════════════════════════

describe('#1377 非乐观等待态与 disabled：共享 CSS 语义', () => {
  it('switch pending：转圈替换滑块、禁用指针、勾选态仍显示转圈（不被 :has(:checked) 压掉底色）', () => {
    const pending = lastRule(componentsRoot, '.ds-switch--pending')
    expect(pending, '缺少 .ds-switch--pending').toBeDefined()
    expect(decl(pending, 'pointer-events')).toBe('none')

    for (const selector of [
      '.ds-switch--pending .ds-switch__thumb',
      '.ds-switch--pending:has(input:checked) .ds-switch__thumb',
    ]) {
      const rule = rulesWithSelector(componentsRoot, selector)
        .filter((r) => !isInsideReducedMotion(r) && decl(r, 'animation') !== undefined)
        .pop()
      expect(rule, `缺少 ${selector} 动画`).toBeDefined()
      expect(decl(rule, 'background'), `${selector} 必须透明（不能保留实心滑块）`).toBe('transparent')
      expect(decl(rule, 'animation')).toContain('ds-switch-spin')
    }
  })

  it('switch disabled 是共享规则（不再藏在 SyncSwitch.vue 的 scoped 样式里）', () => {
    const disabled = lastRule(componentsRoot, '.ds-switch--disabled')
    expect(disabled, '缺少共享 .ds-switch--disabled 规则').toBeDefined()
    expect(decl(disabled, 'cursor')).toBe('not-allowed')
    expect(decl(disabled, 'opacity')).toBe('.5')
    const syncSwitchCss = styleBlocks(join(SRC_ROOT, 'components', 'shared', 'SyncSwitch.vue')).join('\n')
    expect(syncSwitchCss, 'SyncSwitch.vue 不应再 scoped 重定义 .ds-switch--disabled').not.toContain(
      '.ds-switch--disabled',
    )
  })

  it('checkbox pending：spinner 覆盖 checked/indeterminate 勾/横线、指针禁用、盒不降透明', () => {
    const pending = lastRule(componentsRoot, '.ds-check--pending')
    expect(pending, '缺少 .ds-check--pending').toBeDefined()
    expect(decl(pending, 'pointer-events')).toBe('none')
    for (const selector of [
      '.ds-check--pending .ds-check__box::after',
      '.ds-check--pending input:checked + .ds-check__box::after',
      '.ds-check--pending input:indeterminate + .ds-check__box::after',
    ]) {
      const rule = rulesWithSelector(componentsRoot, selector)
        .filter((r) => !isInsideReducedMotion(r) && decl(r, 'animation') !== undefined)
        .pop()
      expect(rule, `缺少 ${selector} 动画`).toBeDefined()
      expect(decl(rule, 'animation')).toContain('ds-btn-spin')
    }
    const box = lastRule(componentsRoot, '.ds-check--pending input:disabled + .ds-check__box')
    expect(box, '缺少 pending 时盒 opacity 覆盖（disabled 规则会把等待态压灰）').toBeDefined()
    expect(decl(box, 'opacity')).toBe('1')
  })

  it('radio pending 用统一 BEM 类 .ds-radio--pending（旧 .ds-radio.is-pending 已删除）', () => {
    const pending = lastRule(componentsRoot, '.ds-radio--pending')
    expect(pending, '缺少 .ds-radio--pending').toBeDefined()
    expect(decl(pending, 'pointer-events')).toBe('none')
    const dot = rulesWithSelector(componentsRoot, '.ds-radio--pending .ds-radio__dot::after')
      .filter((r) => !isInsideReducedMotion(r) && decl(r, 'animation') !== undefined)
      .pop()
    expect(dot, '缺少 .ds-radio--pending 动画').toBeDefined()
    expect(decl(dot, 'animation')).toContain('ds-btn-spin')
    const legacy: string[] = []
    for (const { rel, root } of SOURCE_ROOTS) {
      root.walkRules((rule) => {
        if ((rule.selectors ?? []).some((s) => s.includes('.ds-radio.is-pending'))) {
          legacy.push(`${rel}: ${rule.selectors.join(', ')}`)
        }
      })
    }
    expect(legacy, '旧 .ds-radio.is-pending 选择器残留（两套 pending 类）').toEqual([])
  })

  it('disabled 共享降级：check/radio 盒点 0.5 不透明 + not-allowed；slider 亦可禁用', () => {
    for (const selector of [
      '.ds-check input:disabled + .ds-check__box',
      '.ds-radio input:disabled + .ds-radio__dot',
    ]) {
      const rule = lastRule(componentsRoot, selector)
      expect(rule, `缺少 ${selector}`).toBeDefined()
      expect(decl(rule, 'opacity')).toBe('.5')
      expect(decl(rule, 'cursor')).toBe('not-allowed')
    }
    const slider = lastRule(componentsRoot, '.ds-slider:disabled')
    expect(slider, '缺少 .ds-slider:disabled').toBeDefined()
    expect(decl(slider, 'opacity')).toBe('.5')
    expect(decl(slider, 'cursor')).toBe('not-allowed')
  })

  it('reduced-motion：pending 动画降级必须压过同选择器的 spin 规则（同特异性靠后源序）', () => {
    // 只断言「selector 出现在 reduced-motion 块里」抓不到级联失效：若 spin 规则用更高/不同
    // 选择器（如 `:has(input:checked)` / `input:checked + …`），低特异性 none 仍会输。故逐个
    // 断言：同选择器的 none 规则在源序上晚于同选择器的 spin 规则（等特异性 → 后者胜出）。
    const spinSelectors = [
      '.ds-check--pending .ds-check__box::after',
      '.ds-check--pending input:checked + .ds-check__box::after',
      '.ds-check--pending input:indeterminate + .ds-check__box::after',
      '.ds-radio--pending .ds-radio__dot::after',
      '.ds-switch--pending .ds-switch__thumb',
      '.ds-switch--pending:has(input:checked) .ds-switch__thumb',
    ]
    for (const selector of spinSelectors) {
      const spin = rulesWithSelector(componentsRoot, selector)
        .filter((r) => !isInsideReducedMotion(r) && (decl(r, 'animation') ?? '').includes('spin'))
        .pop()
      expect(spin, `${selector} 缺少 spin 动画规则`).toBeDefined()
      const none = rulesWithSelector(componentsRoot, selector)
        .filter((r) => isInsideReducedMotion(r) && decl(r, 'animation') === 'none')
        .pop()
      expect(none, `reduced-motion 缺少同选择器 ${selector} 的 animation: none`).toBeDefined()
      expect(ruleLine(none!), `${selector} 的 reduced-motion 规则必须晚于 spin 规则`).toBeGreaterThan(
        ruleLine(spin!),
      )
    }
  })

  it('焦点环仍画在视觉控件（相邻兄弟）上，用全站 token', () => {
    for (const selector of [
      '.ds-switch input:focus-visible + .ds-switch__track',
      '.ds-check input:focus-visible + .ds-check__box',
      '.ds-radio input:focus-visible + .ds-radio__dot',
    ]) {
      const rules = rulesWithSelector(componentsRoot, selector).filter(
        (r) => decl(r, 'outline') !== undefined,
      )
      expect(rules, `${selector} 焦点环规则不存在`).toHaveLength(1)
      expect(decl(rules[0], 'outline')).toBe(
        'var(--border-width-focus) solid var(--border-focus)',
      )
    }
    // slider 是真实 input，不走 outline: none，由全站 :focus-visible 规则画环
    for (const rule of rulesWithSelector(componentsRoot, '.ds-slider')) {
      expect(decl(rule, 'outline'), '.ds-slider 不得关闭焦点环').not.toBe('none')
    }
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// 6. 基础几何不变（只换皮/统一，不动密度）
// ═══════════════════════════════════════════════════════════════════════════

describe('#1377 基础几何保持：盒/点/开关/滑块尺寸不变', () => {
  it('check 盒 16px、radio 点 16px + 内点 10px、label 基础 min-height 40px', () => {
    const box = lastRule(componentsRoot, '.ds-check__box', 'width')
    expect(decl(box, 'width')).toBe('16px')
    expect(decl(box, 'height')).toBe('16px')
    expect(decl(box, 'border-radius')).toBe('var(--radius-4)')
    const dot = lastRule(componentsRoot, '.ds-radio__dot', 'width')
    expect(decl(dot, 'width')).toBe('16px')
    expect(decl(dot, 'height')).toBe('16px')
    const radioAfter = lastRule(componentsRoot, '.ds-radio__dot::after', 'width')
    expect(decl(radioAfter, 'width')).toBe('10px')
    const base = componentsRoot.nodes.find(
      (n) =>
        n.type === 'rule' &&
        (n as Rule).selectors.some((s) => s.trim() === '.ds-check') &&
        (n as Rule).selectors.some((s) => s.trim() === '.ds-radio'),
    ) as Rule
    expect(decl(base, 'min-height')).toBe('40px')
  })

  it('switch 36×20 / sm 28×16 / 滑块 16px / 滑块行程 17px 与 sm 位移 13px 不变', () => {
    const sw = lastRule(componentsRoot, '.ds-switch', 'width')
    expect(decl(sw, 'width')).toBe('36px')
    expect(decl(sw, 'height')).toBe('20px')
    const sm = lastRule(componentsRoot, '.ds-switch--sm', 'width')
    expect(decl(sm, 'width')).toBe('28px')
    expect(decl(sm, 'height')).toBe('16px')
    const thumb = lastRule(componentsRoot, '.ds-switch__thumb', 'width')
    expect(decl(thumb, 'width')).toBe('16px')
    expect(decl(thumb, 'height')).toBe('16px')
    const checked = lastRule(componentsRoot, '.ds-switch:has(input:checked) .ds-switch__thumb')
    expect(decl(checked, 'left')).toBe('17px')
    const smChecked = lastRule(componentsRoot, '.ds-switch--sm:has(input:checked) .ds-switch__thumb')
    expect(decl(smChecked, 'left')).toBe('13px')
  })

  it('slider 轨道 4px / 滑块 14px（webkit + moz）不变', () => {
    const sliderBase = lastRule(componentsRoot, '.ds-slider', 'width')
    expect(sliderBase, '缺少 .ds-slider 基础规则').toBeDefined()
    expect(decl(sliderBase, 'height')).toBe('4px')
    for (const selector of ['.ds-slider::-webkit-slider-thumb', '.ds-slider::-moz-range-thumb']) {
      const rule = lastRule(componentsRoot, selector)
      expect(decl(rule, 'width')).toBe('14px')
      expect(decl(rule, 'height')).toBe('14px')
    }
  })

  it('组件模板不 scoped 重定义全局 .ds-* 类（pending/disabled 全部在 components.css）', () => {
    for (const name of ['SyncSwitch.vue', 'SyncCheckbox.vue', 'SyncRadio.vue']) {
      const css = styleBlocks(join(SRC_ROOT, 'components', 'shared', name)).join('\n')
      expect(css, `${name} scoped 样式不应定义 .ds-*`).not.toMatch(/\.ds-[a-z]/)
    }
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// 7. 反向自证（#309 恒真断言防范：把违规形态喂给同一判定必报错）
// ═══════════════════════════════════════════════════════════════════════════

describe('#1377 反向自证：违规形态喂给同一判定必红', () => {
  it('结构判定：裸 checkbox、裸 radio、无 ds-slider 的 range、错位视觉兄弟、手写 ds-switch 各报一类', () => {
    const bad = parseTemplate(
      'synthetic.vue',
      `<template><div>
        <input type="checkbox" />
        <label class="ds-radio"><input type="radio" /><span class="ds-radio__dot"></span></label>
        <input type="range" />
        <label class="ds-check"><input type="checkbox" /><span>text</span></label>
        <label class="ds-switch"><input type="checkbox" /><span class="ds-switch__track"></span></label>
      </div></template>`,
    )
    const audit = auditToggleStructure([bad])
    // 第 2 个 label 里 radio 合规；其余 4 类违例都要报
    expect(audit.rawInputs.some((x) => x.includes('type="checkbox"'))).toBe(true)
    expect(audit.rawInputs.some((x) => x.includes('type="range"'))).toBe(true)
    expect(audit.siblings.some((x) => x.includes('ds-check__box'))).toBe(true)
    expect(audit.switches).toHaveLength(1)
  })

  it('hover 判定：未包 @media (hover: hover) 被报出，包住则计为 wrapped', () => {
    const bad = hoverAudit([
      { rel: 'bad.css', root: postcss.parse('.import-wizard__option:hover { border-color: red; }') },
    ])
    expect(bad.violations).toHaveLength(1)
    expect(bad.wrapped).toBe(0)
    const good = hoverAudit([
      {
        rel: 'good.css',
        root: postcss.parse('@media (hover: hover) { .import-wizard__option:hover { border-color: red; } }'),
      },
    ])
    expect(good.violations).toEqual([])
    expect(good.wrapped).toBe(1)
  })

  it('hook 判定：外观/交互属性与 :hover/:focus/:disabled 均被报出，几何属性放行', () => {
    const bad = postcss.parse(
      '.front-table__check { min-height: 0; border: 1px solid red; background: red; transition: all .2s; opacity: .5; cursor: pointer; }\n' +
        '.front-table__check:hover { background: blue; }\n' +
        '.strategy-file-workspace__hidden-toggle:disabled { opacity: .4; }\n',
    )
    const violations = [
      ...hookStyleViolations(bad, 'front-table__check'),
      ...hookStyleViolations(bad, 'strategy-file-workspace__hidden-toggle'),
    ]
    // 4 个禁属性 + 2 条伪状态选择器
    expect(violations.length).toBeGreaterThanOrEqual(6)

    const good = postcss.parse(
      '.front-table__check { min-height: auto; }\n' +
        '.td-fund__select { min-height: 0; }\n' +
        '.strategy-file-workspace__hidden-toggle { gap: 6px; min-height: 0; font-size: 12px; line-height: 16px; }\n' +
        '@media (pointer: coarse) { .front-table__check { min-height: 44px; } }\n',
    )
    expect(hookStyleViolations(good, 'front-table__check')).toEqual([])
    expect(hookStyleViolations(good, 'td-fund__select')).toEqual([])
    expect(hookStyleViolations(good, 'strategy-file-workspace__hidden-toggle')).toEqual([])
  })
})
