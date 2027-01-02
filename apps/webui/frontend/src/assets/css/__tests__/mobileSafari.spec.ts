import { describe, it, expect } from 'vitest'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import postcss, { type Root, type Rule } from 'postcss'

// #1119 移动 Safari 适配的**规则文本断言**（jsdom 没有媒体查询 / 布局引擎，规则形态只能钉
// CSS 源码；真机滚动与聚焦行为由人工验收覆盖）。
//
// 本 spec 锁：
//   1. index.html 的 viewport meta：含 viewport-fit=cover，禁止 maximum-scale / user-scalable=no；
//   2. `@media (pointer: coarse)` 下 input/select/textarea（含 .ds-input 包裹层、.ds-select、
//      .ds-textarea、.dialog-form 覆盖）字号 ≥16px（iOS 聚焦不自动放大）——字号必须解析为
//      token 后的真实 px 值（`--font-size-16` = 16px），不是「写了 font-size 就算」；
//   3. 交互元素 touch-action: manipulation，且**不覆盖** FloatingWindow 把手/拖动条的
//      touch-action: none；
//   4. 浮层/弹窗/抽屉 dvh 回退顺序（100vh 在前、100dvh 在后）与安全区上下 padding；
//   5. Modal 最大宽（520 / form 560 / drawer 360，均在视口内收敛）与最大高（dvh + vh 回退）。
//
// 断言全部锚定到具体规则的声明（复用 componentsCss.spec.ts 的 postcss 精确选择器口径），
// 并附反向自证：坏样例必须被判红，否则断言会退化成恒真。

const SPEC_DIR = dirname(fileURLToPath(import.meta.url))
const CSS_DIR = join(SPEC_DIR, '..')
const FRONTEND_ROOT = join(SPEC_DIR, '..', '..', '..', '..')
const COMPONENTS_CSS = join(CSS_DIR, 'components.css')
const LAYOUT_CSS = join(CSS_DIR, 'layout.css')
const TOKENS_CSS = join(CSS_DIR, 'design-tokens.css')
const INDEX_HTML = join(FRONTEND_ROOT, 'index.html')

const componentsSource = readFileSync(COMPONENTS_CSS, 'utf8')
const layoutSource = readFileSync(LAYOUT_CSS, 'utf8')
const componentsRoot = postcss.parse(componentsSource, { from: COMPONENTS_CSS })
const layoutRoot = postcss.parse(layoutSource, { from: LAYOUT_CSS })
const tokensRoot = postcss.parse(readFileSync(TOKENS_CSS, 'utf8'), { from: TOKENS_CSS })

/** 精确包含该选择器（逗号拆分后 trim 相等）的全部规则 */
function rulesWithSelector(root: Root, selector: string): Rule[] {
  const out: Rule[] = []
  root.walkRules((rule) => {
    const selectors = (rule.selectors ?? []).map((s) => s.trim())
    if (selectors.includes(selector)) out.push(rule)
  })
  return out
}

/** 在匹配 params 的 @media 块内，精确包含该选择器的全部规则 */
function rulesInMedia(root: Root, params: RegExp, selector: string): Rule[] {
  const out: Rule[] = []
  root.walkAtRules('media', (at) => {
    if (!params.test(at.params)) return
    at.walkRules((rule) => {
      if ((rule.selectors ?? []).map((s) => s.trim()).includes(selector)) out.push(rule)
    })
  })
  return out
}

/** 规则体内某属性的全部声明值（按源顺序；用于回退先后判定） */
function declValues(rule: Rule, prop: string): string[] {
  const out: string[] = []
  rule.walkDecls(prop, (d) => { out.push(d.value.trim()) })
  return out
}

/** 规则体内某属性的最后一条声明值（与 CSS 层叠语义一致） */
function lastDecl(rule: Rule, prop: string): string | undefined {
  const values = declValues(rule, prop)
  return values.length > 0 ? values[values.length - 1] : undefined
}

// ── 1. viewport meta ─────────────────────────────────────────────────────────

/** 取所有 `<meta name="viewport">` 的 content 属性值 */
function viewportContents(html: string): string[] {
  const out: string[] = []
  for (const tag of html.match(/<meta\b[^>]*>/gi) ?? []) {
    if (!/name\s*=\s*["']viewport["']/i.test(tag)) continue
    const content = /content\s*=\s*["']([^"']*)["']/i.exec(tag)
    if (content) out.push(content[1])
  }
  return out
}

/** 返回 viewport meta 的问题列表（空数组 = 合规） */
function viewportProblems(html: string): string[] {
  const contents = viewportContents(html)
  if (contents.length === 0) return ['缺少 viewport meta']
  const problems: string[] = []
  if (contents.length > 1) problems.push('viewport meta 重复')
  const content = contents[0]
  if (!/viewport-fit\s*=\s*cover/i.test(content)) problems.push('缺少 viewport-fit=cover')
  if (/maximum-scale/i.test(content)) problems.push('禁止 maximum-scale')
  if (/user-scalable\s*=\s*(?:no|0)\b/i.test(content)) problems.push('禁止 user-scalable=no（保留双指缩放）')
  return problems
}

describe('#1119 viewport meta：viewport-fit=cover 且保留双指缩放', () => {
  it('index.html 的 viewport 含 viewport-fit=cover，无 maximum-scale / user-scalable=no', () => {
    const html = readFileSync(INDEX_HTML, 'utf8')
    expect(viewportContents(html), 'index.html 缺少 viewport meta').toHaveLength(1)
    expect(viewportProblems(html)).toEqual([])
    const content = viewportContents(html)[0]
    expect(content).toContain('width=device-width')
    expect(content).toContain('viewport-fit=cover')
  })

  it('反向自证：缺 cover / 带 maximum-scale / 带 user-scalable=no 的样例均被判红', () => {
    const meta = (content: string) => `<meta name="viewport" content="${content}" />`
    expect(viewportProblems(meta('width=device-width, initial-scale=1.0'))).toEqual(['缺少 viewport-fit=cover'])
    expect(viewportProblems(meta('width=device-width, initial-scale=1.0, maximum-scale=1'))).toContain('禁止 maximum-scale')
    expect(viewportProblems(meta('width=device-width, initial-scale=1.0, user-scalable=no, viewport-fit=cover'))).toContain('禁止 user-scalable=no（保留双指缩放）')
    expect(viewportProblems(meta('width=device-width, initial-scale=1.0, viewport-fit=cover'))).toEqual([])
  })
})

// ── 2. coarse 指针表单字号 ≥16px ─────────────────────────────────────────────

function tokenMap(root: Root): Map<string, string> {
  const map = new Map<string, string>()
  root.walkDecls((d) => {
    if (d.prop.startsWith('--')) map.set(d.prop.trim(), d.value.trim())
  })
  return map
}

const TOKENS = tokenMap(tokensRoot)

/** 把 px 字面量或 var(--token) 解析为数值 px；无法解析返回 null */
function resolvePx(value: string, tokens: Map<string, string>): number | null {
  const trimmed = value.trim()
  const px = /^(-?\d+(?:\.\d+)?)px$/.exec(trimmed)
  if (px) return Number(px[1])
  const varMatch = /^var\((--[a-z0-9-]+)(?:\s*,\s*(.+))?\)$/.exec(trimmed)
  if (!varMatch) return null
  const tokenValue = tokens.get(varMatch[1])
  if (tokenValue !== undefined) return resolvePx(tokenValue, tokens)
  if (varMatch[2]) return resolvePx(varMatch[2], tokens)
  return null
}

interface CoarseFontAudit {
  covered: Set<string>
  offenders: string[]
  /** 未带 !important 的 coarse font-size 声明（会被组件 scoped 的更高特异性规则压回去） */
  notImportant: string[]
}

/** 审计 `@media (pointer: coarse)` 内所有 font-size：≥16px 的进 covered，低于/无法解析的进 offenders */
function coarseFontAudit(root: Root, tokens: Map<string, string>): CoarseFontAudit {
  const covered = new Set<string>()
  const offenders: string[] = []
  const notImportant: string[] = []
  root.walkAtRules('media', (at) => {
    if (!/pointer\s*:\s*coarse/.test(at.params)) return
    at.walkRules((rule) => {
      rule.walkDecls('font-size', (decl) => {
        const px = resolvePx(decl.value, tokens)
        if (!decl.important) notImportant.push(`${rule.selector} → font-size: ${decl.value}`)
        if (px === null || px < 16) {
          offenders.push(`${rule.selector} → font-size: ${decl.value}`)
          return
        }
        for (const selector of rule.selectors ?? []) covered.add(selector.trim())
      })
    })
  })
  return { covered, offenders, notImportant }
}

const REQUIRED_COARSE_FONT_SELECTORS = [
  'input',
  'select',
  'textarea',
  '.ds-input',
  '.ds-input input',
  '.ds-select',
  '.ds-textarea',
  '.dialog-form .ds-input',
  '.dialog-form .ds-select',
  '.dialog-form .ds-textarea',
] as const

describe('#1119 coarse 指针：表单控件字号 ≥16px（iOS 不自动放大）', () => {
  it('components.css 的 coarse font-size 全部 ≥16px（token 解析后真实值）', () => {
    const audit = coarseFontAudit(componentsRoot, TOKENS)
    expect(audit.offenders, `coarse 下存在 <16px 的 font-size：\n${audit.offenders.join('\n')}`).toEqual([])
  })

  it('覆盖原生控件、.ds-input 包裹层 / .ds-select / .ds-textarea 与 .dialog-form 覆盖', () => {
    const { covered } = coarseFontAudit(componentsRoot, TOKENS)
    // 先确认 --font-size-16 真的解析为 16px，否则 covered 为空会退化成恒真
    expect(TOKENS.get('--font-size-16')).toBe('16px')
    for (const selector of REQUIRED_COARSE_FONT_SELECTORS) {
      expect(covered.has(selector), `coarse 缺 ${selector} 的 ≥16px 字号规则`).toBe(true)
    }
  })

  it('反向自证：15px 字面量、15px token（--body-base-font-size）都被判红，16px token 判绿', () => {
    expect(resolvePx('var(--font-size-16)', TOKENS)).toBe(16)
    expect(resolvePx('var(--body-base-font-size)', TOKENS)).toBe(15)

    const badLiteral = postcss.parse('@media (pointer: coarse) { .ds-input { font-size: 15px; } }')
    expect(coarseFontAudit(badLiteral, TOKENS).offenders).toEqual(['.ds-input → font-size: 15px'])

    const badToken = postcss.parse('@media (pointer: coarse) { .dialog-form .ds-input { font-size: var(--body-base-font-size); } }')
    expect(coarseFontAudit(badToken, TOKENS).offenders).toEqual([
      '.dialog-form .ds-input → font-size: var(--body-base-font-size)',
    ])

    const good = postcss.parse('@media (pointer: coarse) { input { font-size: var(--font-size-16); } }')
    expect(coarseFontAudit(good, TOKENS).offenders).toEqual([])
    expect(coarseFontAudit(good, TOKENS).covered.has('input')).toBe(true)
  })

  // 实测（390px coarse 真浏览器）发现的漏网：组件 scoped 规则的特异性高于元素选择器，
  // 页面级 `.data-view__filter-select` / `.data-view__filter-input`（11px）、
  // `.login-field .ds-input`（15px）、`.shm-num-input` / `.fe-address-input`（12px）会把
  // 非 `!important` 的地板压回去。因此 coarse 字号地板必须是 `!important`（只在粗指针生效）。
  it('coarse 字号地板带 !important：否则被组件 scoped 的 11/12/15px 规则压回（实测漏网）', () => {
    const audit = coarseFontAudit(componentsRoot, TOKENS)
    expect(
      audit.notImportant,
      `coarse 字号缺 !important，会被组件 scoped 规则压回 <16px：\n${audit.notImportant.join('\n')}`,
    ).toEqual([])

    const bad = postcss.parse('@media (pointer: coarse) { input { font-size: var(--font-size-16); } }')
    expect(coarseFontAudit(bad, TOKENS).notImportant).toEqual(['input → font-size: var(--font-size-16)'])

    const good = postcss.parse('@media (pointer: coarse) { input { font-size: var(--font-size-16) !important; } }')
    expect(coarseFontAudit(good, TOKENS).notImportant).toEqual([])
  })
})

// ── 3. touch-action: manipulation ────────────────────────────────────────────

const REQUIRED_TOUCH_SELECTORS = [
  'a',
  'button',
  'input',
  'select',
  'textarea',
  '[role="button"]',
  '[role="menuitem"]',
  '[role="tab"]',
  '[tabindex="0"]',
  '.ds-btn',
  '.ds-tab',
  '.ds-segmented__item',
  '.ds-menu__item',
  '.ds-dropdown__trigger',
  '.ds-dropdown__item',
  '.ds-pagination__item',
  '.nav-link',
  '.theme-dropdown__item',
  '.dashboard-panel__row',
  '.td-order',
  '.td-position',
] as const

/** 取所有声明 touch-action: manipulation 的选择器 */
function manipulationSelectors(root: Root): string[] {
  const out: string[] = []
  root.walkRules((rule) => {
    rule.walkDecls('touch-action', (decl) => {
      if (decl.value.trim() !== 'manipulation') return
      for (const selector of rule.selectors ?? []) out.push(selector.trim())
    })
  })
  return out
}

/** 任何命中 FloatingWindow 拖动把手/拖动条、且值不是 none 的 touch-action 规则（会覆盖其 none） */
function touchActionHandleOverrides(root: Root): string[] {
  const offenders: string[] = []
  root.walkRules((rule) => {
    rule.walkDecls('touch-action', (decl) => {
      if (decl.value.trim() === 'none') return
      for (const selector of rule.selectors ?? []) {
        if (/\.ds-floating-window__(?:handle|sheet-grip)/.test(selector)) {
          offenders.push(`${selector.trim()} → touch-action: ${decl.value.trim()}`)
        }
      }
    })
  })
  return offenders
}

describe('#1119 touch-action：交互元素用 manipulation，不覆盖浮窗拖动把手 none', () => {
  it('layout.css 的 manipulation 规则覆盖按钮/链接/表单/页签/菜单项/可点击行', () => {
    const selectors = manipulationSelectors(layoutRoot)
    expect(selectors.length, 'layout.css 没有任何 touch-action: manipulation 规则').toBeGreaterThan(0)
    for (const selector of REQUIRED_TOUCH_SELECTORS) {
      expect(selectors, `touch-action: manipulation 缺 ${selector}`).toContain(selector)
    }
    // 不能是通配规则：`*` / `:root` 这类会波及拖动把手与不可交互文本
    expect(selectors).not.toContain('*')
    expect(selectors).not.toContain('body')
  })

  it('不得覆盖 FloatingWindow 拖动把手 / 底部面板拖动条的 touch-action: none', () => {
    expect(touchActionHandleOverrides(layoutRoot)).toEqual([])
    expect(touchActionHandleOverrides(componentsRoot)).toEqual([])
    // 原始 none 仍留在组件里（把手的 none 是拖动跟手的依据，删掉会回归）
    const floatingSource = readFileSync(
      join(FRONTEND_ROOT, 'src', 'components', 'shared', 'FloatingWindow.vue'),
      'utf8',
    )
    // 精确到两条规则体（不是只数出现次数）：把手 `.is-draggable` 与底部面板拖动条 `.sheet-grip`
    expect(floatingSource, 'FloatingWindow 把手缺 touch-action: none')
      .toMatch(/\.ds-floating-window__handle\.is-draggable\s*\{[^}]*touch-action:\s*none/)
    expect(floatingSource, 'FloatingWindow 底部面板拖动条缺 touch-action: none')
      .toMatch(/\.ds-floating-window__sheet-grip\s*\{[^}]*touch-action:\s*none/)
  })

  it('可聚焦行/卡片（[tabindex="0"]）纳入 manipulation', () => {
    // 持仓/委托/策略等可双击行、数据浏览器与日志行都是可聚焦元素（tabindex=0），
    // DESIGN「double-tapping a row or button does not trigger browser zoom」要求它们也命中。
    expect(manipulationSelectors(layoutRoot)).toContain('[tabindex="0"]')
    // 注：浮窗把手 `.ds-floating-window__handle.is-draggable`（0,2,0）高于 [tabindex="0"]
    // （0,1,0）的特异性，即使把手带 tabindex=0 仍由 scoped 的 touch-action:none 接管；
    // 两条 none 规则体的精确匹配见上一用例。
  })

  it('反向自证：缺关键选择器被点名，命中把手规则被点名', () => {
    const bare = postcss.parse('button { touch-action: manipulation; }')
    const selectors = manipulationSelectors(bare)
    expect(REQUIRED_TOUCH_SELECTORS.filter((s) => !selectors.includes(s))).toContain('input')
    expect(REQUIRED_TOUCH_SELECTORS.filter((s) => !selectors.includes(s))).toContain('.ds-menu__item')

    const overlapping = postcss.parse(`button, .ds-floating-window__handle.is-draggable { touch-action: manipulation; }`)
    expect(touchActionHandleOverrides(overlapping)).toEqual(['.ds-floating-window__handle.is-draggable → touch-action: manipulation'])

    const safe = postcss.parse('.ds-floating-window__handle { touch-action: none; }')
    expect(touchActionHandleOverrides(safe)).toEqual([])
  })
})

// ── 4. dvh 回退与安全区 ─────────────────────────────────────────────────────

/** 每个 100dvh 声明都必须能在同一规则、同一属性的更早声明里找到对应 100vh 回退 */
function missingDvhFallbacks(root: Root): string[] {
  const offenders: string[] = []
  root.walkRules((rule) => {
    const seen = new Map<string, string[]>()
    rule.walkDecls((decl) => {
      const prop = decl.prop.toLowerCase()
      const value = decl.value.trim()
      const values = seen.get(prop) ?? []
      if (/(\d+(?:\.\d+)?)dvh\b/.test(value)) {
        const vhEquivalent = value.replace(/(\d+(?:\.\d+)?)dvh\b/g, '$1vh')
        if (!values.includes(vhEquivalent)) {
          offenders.push(`${rule.selector} { ${prop}: ${value} }`)
        }
      }
      values.push(value)
      seen.set(prop, values)
    })
  })
  return offenders
}

/** 规则的安全区 padding 是否同时覆盖 top 与 bottom */
function hasSafeAreaPadding(rule: Rule): boolean {
  const top = declValues(rule, 'padding-top').some((v) => /env\(\s*safe-area-inset-top\b/.test(v))
  const bottom = declValues(rule, 'padding-bottom').some((v) => /env\(\s*safe-area-inset-bottom\b/.test(v))
  const shorthand = declValues(rule, 'padding').some((v) =>
    /env\(\s*safe-area-inset-top\b/.test(v) && /env\(\s*safe-area-inset-bottom\b/.test(v))
  return (top && bottom) || shorthand
}

const SAFE_AREA_TARGETS = [
  { root: componentsRoot, selector: '.ds-dialog' },
  { root: componentsRoot, selector: '.ds-drawer' },
] as const

describe('#1119 dvh 回退与安全区', () => {
  it('components.css / layout.css 里每个 100dvh 声明都有前置 100vh 回退', () => {
    for (const [name, root] of [['components.css', componentsRoot], ['layout.css', layoutRoot]] as const) {
      const offenders = missingDvhFallbacks(root)
      expect(offenders, `${name} 存在缺少 100vh 回退的 100dvh：\n${offenders.join('\n')}`).toEqual([])
    }
  })

  it('浮层/弹窗/抽屉/侧栏/底部面板都声明了 100dvh（且非零散直写）', () => {
    // 全屏遮罩也是「全屏浮层」：视口铺满的 height 同样 100vh 回退 + 100dvh 覆盖
    const overlay = rulesWithSelector(componentsRoot, '.modal-overlay')
    expect(overlay.length, '缺少 .modal-overlay 规则').toBeGreaterThan(0)
    expect(declValues(overlay[overlay.length - 1], 'height')).toEqual(['100vh', '100dvh'])

    const dialog = rulesWithSelector(componentsRoot, '.ds-dialog')
    expect(dialog.length).toBeGreaterThan(0)
    expect(lastDecl(dialog[dialog.length - 1], 'max-height')).toBe('calc(100dvh - 48px)')
    expect(declValues(dialog[dialog.length - 1], 'max-height')).toEqual([
      'calc(100vh - 48px)',
      'calc(100dvh - 48px)',
    ])

    const drawer = rulesWithSelector(componentsRoot, '.ds-drawer')
    expect(drawer.length).toBeGreaterThan(0)
    expect(lastDecl(drawer[drawer.length - 1], 'max-height')).toBe('calc(100dvh - 48px)')

    const mobileSidebar = rulesInMedia(layoutRoot, /max-width\s*:\s*767\.98px/, '.sidebar-panel')
    expect(mobileSidebar.length, '缺少移动侧栏 .sidebar-panel 规则').toBeGreaterThan(0)
    const sidebarGroup = mobileSidebar[mobileSidebar.length - 1]
    expect(declValues(sidebarGroup, 'height')).toEqual(['100vh', '100dvh'])

    const sheet = rulesInMedia(layoutRoot, /max-width\s*:\s*767\.98px/, '.ds-floating-window--bottom-sheet')
    expect(sheet.length, '缺少底部面板 .ds-floating-window--bottom-sheet 规则').toBeGreaterThan(0)
    const sheetRule = sheet[sheet.length - 1]
    const sheetMaxHeight = declValues(sheetRule, 'max-height')
    expect(sheetMaxHeight.length).toBe(2)
    expect(sheetMaxHeight[0]).toContain('100vh')
    expect(sheetMaxHeight[1]).toContain('100dvh')
  })

  it('对话框/抽屉/移动侧栏/底部面板补齐上下安全区 padding；遮罩不重复加 env（避免双计）', () => {
    // 安全区留白只由一层承担：遮罩保持 spacer-16 边距，env(safe-area-inset-*) 由面板/抽屉加
    // （DESIGN：the panel keeps env(safe-area-inset-*) padding inside the viewport bound）。
    const overlayRules = rulesWithSelector(componentsRoot, '.modal-overlay')
    expect(overlayRules.length, '缺少 .modal-overlay 规则').toBeGreaterThan(0)
    const overlayRule = overlayRules[overlayRules.length - 1]
    expect(lastDecl(overlayRule, 'padding'), '.modal-overlay 应保持 var(--spacer-16)').toBe('var(--spacer-16)')
    expect(hasSafeAreaPadding(overlayRule), '.modal-overlay 不得再叠加 env 安全区（会与 .ds-dialog 双计）').toBe(false)

    for (const { root, selector } of SAFE_AREA_TARGETS) {
      const rules = rulesWithSelector(root, selector)
      expect(rules.length, `${selector} 规则不存在`).toBeGreaterThan(0)
      expect(hasSafeAreaPadding(rules[rules.length - 1]), `${selector} 缺少上下安全区 padding`).toBe(true)
    }
    const mobileSidebar = rulesInMedia(layoutRoot, /max-width\s*:\s*767\.98px/, '.sidebar-panel')
    expect(hasSafeAreaPadding(mobileSidebar[mobileSidebar.length - 1]), '移动侧栏缺少上下安全区 padding').toBe(true)
    const sheet = rulesInMedia(layoutRoot, /max-width\s*:\s*767\.98px/, '.ds-floating-window--bottom-sheet')
    expect(hasSafeAreaPadding(sheet[sheet.length - 1]), '底部面板缺少上下安全区 padding').toBe(true)
  })

  it('反向自证：缺 vh 回退 / 顺序颠倒被点名，按 vh→dvh 成对声明判绿', () => {
    const missing = postcss.parse('.x { max-height: calc(100dvh - 48px); }')
    expect(missingDvhFallbacks(missing)).toEqual(['.x { max-height: calc(100dvh - 48px) }'])

    const reversed = postcss.parse('.x { max-height: calc(100dvh - 48px); max-height: calc(100vh - 48px); }')
    expect(missingDvhFallbacks(reversed)).toHaveLength(1)

    const good = postcss.parse('.x { max-height: calc(100vh - 48px); max-height: calc(100dvh - 48px); }')
    expect(missingDvhFallbacks(good)).toEqual([])
  })
})

// ── 5. Modal 几何与安全区 ────────────────────────────────────────────────────

describe('#1119 Modal / Drawer 最大宽高与视口收敛', () => {
  it('.modal-overlay 视口 fixed 铺满（100vh→100dvh），padding 只留 spacer-16、安全区交给面板', () => {
    const rules = rulesWithSelector(componentsRoot, '.modal-overlay')
    expect(rules.length).toBeGreaterThan(0)
    const rule = rules[rules.length - 1]
    expect(lastDecl(rule, 'position')).toBe('fixed')
    expect(lastDecl(rule, 'inset')).toBe('0')
    expect(declValues(rule, 'height')).toEqual(['100vh', '100dvh'])
    expect(lastDecl(rule, 'padding')).toBe('var(--spacer-16)')
    expect(hasSafeAreaPadding(rule), '遮罩不应重复加 env 安全区').toBe(false)
  })

  it('.ds-dialog 最大宽 min(520px, calc(100vw - 32px))，最大高 calc(100dvh - 48px) 带 100vh 回退', () => {
    const rules = rulesWithSelector(componentsRoot, '.ds-dialog')
    expect(rules.length).toBeGreaterThan(0)
    const rule = rules[rules.length - 1]
    expect(lastDecl(rule, 'max-width')).toBe('min(520px, calc(100vw - 32px))')
    expect(lastDecl(rule, 'max-height')).toBe('calc(100dvh - 48px)')
    expect(declValues(rule, 'max-height')[0]).toBe('calc(100vh - 48px)')
  })

  it('.ds-dialog--form 最大宽 min(560px, calc(100vw - 32px))', () => {
    const rules = rulesWithSelector(componentsRoot, '.ds-dialog--form')
    expect(rules.length).toBeGreaterThan(0)
    const rule = rules[rules.length - 1]
    expect(lastDecl(rule, 'max-width')).toBe('min(560px, calc(100vw - 32px))')
  })

  it('.ds-drawer 最大宽在视口内收敛（min(360px, calc(100vw - 32px))）且最大高带回退', () => {
    const rules = rulesWithSelector(componentsRoot, '.ds-drawer')
    expect(rules.length).toBeGreaterThan(0)
    const rule = rules[rules.length - 1]
    expect(lastDecl(rule, 'max-width')).toBe('min(360px, calc(100vw - 32px))')
    expect(declValues(rule, 'max-height')).toEqual([
      'calc(100vh - 48px)',
      'calc(100dvh - 48px)',
    ])
  })
})
