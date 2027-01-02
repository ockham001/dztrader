import { describe, it, expect } from 'vitest'
import { readFileSync, readdirSync, statSync } from 'node:fs'
import { dirname, join, extname } from 'node:path'
import { fileURLToPath } from 'node:url'
import postcss, { type AtRule, type Container, type Rule } from 'postcss'

// #1375：按钮与图标按钮族收敛的样式/结构回归护栏。
// 本 spec 锁五件不变量（全部是「改回去必红」的形态）：
//   1. 全站原生 `<button>` 要么使用共享 `.ds-btn` / `.ds-link-btn`，要么在豁免清单里；
//      每个豁免类必须在 DESIGN.md 的 Buttons 段登记（清单/理由写明）；
//   2. 按钮族所有 `:hover` 规则都包在 `@media (hover: hover)` 内（防触摸粘滞 hover）；
//   3. 共享按钮族保留既有几何（24/28/32 高、8px 圆角、10/14/18 内边距）与 coarse 44px 命中区；
//   4. 每个按钮变体都有 `[disabled]` 规则且光标 `not-allowed`（禁用态不得看起来可点）；
//   5. 仅图标 `<button>` 必须有 `aria-label` 可访问名。
//
// 「按钮族」= 共享 `.ds-btn*` / `.ds-link-btn*` 家族 + 下文本票保留的本地类（几何钩子/豁免按钮）。
// 页签（#1378）、选择器/下拉/日期时间选择器（#1376）、菜单项（共享菜单模式）与
// 复选/单选/开关/滑块（#1377）的 hover 不在本票范围。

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

function rulesWithSelector(root: ReturnType<typeof postcss.parse>, selector: string): Rule[] {
  const out: Rule[] = []
  root.walkRules((rule) => {
    if (rule.selectors.some((s) => s.trim() === selector)) out.push(rule)
  })
  return out
}

function decl(rule: Rule, prop: string): string | undefined {
  let value: string | undefined
  rule.walkDecls((d) => {
    if (d.prop.trim().toLowerCase() === prop) value = d.value.trim()
  })
  return value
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

/** 按钮族类（含已转共享但仍保留的几何钩子、豁免结构按钮、CSS-only 共享按钮原子）。
 *  页签（#1378）/ 选择器（#1376）/ 菜单项（共享菜单模式）/ 复选开关（#1377）不在此列。 */
const BUTTON_FAMILY_HOVER_CLASSES = [
  'default-password-banner__action',
  'about-btn',
  'floating-entry-btn',
  'user-section-btn',
  'dashboard-panel__link-btn',
  'dashboard-panel__msg-expand-btn',
  'dashboard-pos-filter__all',
  'ds-dialog__close',
  'ds-floating-window__btn',
  'ds-toast__action',
  'ds-toast__close',
  'notify-drawer__expand-btn',
  'topbar__hamburger',
  'topbar__notify',
  'topbar__theme',
  'topbar__resource--svc',
  'provider-config__row-head',
  'td-orders__bubble',
  'td-trades__bubble',
  'td-account-cell',
  'order-ticket__submit',
  'strategy-file-workspace__shortcut',
  'strategy-file-tree__entry',
  'strategy-file-tree__op',
  'strategy-file-preview__log-item',
  'monitor-view__value-btn',
  'ds-pagination__item',
  'ds-sort-header',
  'ds-notif__close',
  'tag-remove',
  'stepper',
] as const

function escapeRe(s: string): string {
  return s.replace(/[.*+?^${}()|[\]\\]/g, '\\$&')
}

function touchesButtonFamily(selector: string): boolean {
  if (/\.ds-btn\b/.test(selector) || /\.ds-link-btn\b/.test(selector)) return true
  // 允许 BEM 修饰类后缀（如 `.order-ticket__submit--buy:hover`）
  return BUTTON_FAMILY_HOVER_CLASSES.some((cls) => new RegExp(`\\.${escapeRe(cls)}(?![\\w])`).test(selector))
}

describe('#1375 按钮族 :hover 规则包在 @media (hover: hover) 内', () => {
  const hoverRules: Array<{ file: string; line: number; selector: string; rule: Rule }> = []
  for (const { file, css } of cssSources()) {
    const root = postcss.parse(css, { from: file })
    root.walkRules((rule) => {
      const selectors = rule.selectors.map((s) => s.trim())
      if (!selectors.some((s) => s.includes(':hover'))) return
      if (!selectors.some(touchesButtonFamily)) return
      hoverRules.push({
        file,
        line: rule.source?.start?.line ?? 0,
        selector: selectors.join(', '),
        rule,
      })
    })
  }

  it('按钮族每条 :hover 规则都有 hover 祖先媒体（防触摸粘滞）', () => {
    const violations = hoverRules
      .filter((entry) => !isInsideHoverMedia(entry.rule))
      .map((entry) => `${entry.file}:${entry.line}: ${entry.selector}`)
    expect(violations, '按钮族 :hover 规则未包在 @media (hover: hover) 内').toEqual([])
  })

  it('包裹确实生效（防空转）：至少 20 条按钮族 hover 规则被包住', () => {
    const wrapped = hoverRules.filter((entry) => isInsideHoverMedia(entry.rule))
    expect(wrapped.length).toBeGreaterThanOrEqual(20)
  })
})

// 原生 `<button>` 豁免清单：每个类 -> 理由。豁免类必须在 DESIGN.md Buttons 段登记。
const EXEMPT_NATIVE_BUTTON_CLASSES: Record<string, string> = {
  'ds-tab': '页签（#1378 族：共享 .ds-tab 样式，不在 .ds-btn 家族）',
  'strategy-file-workspace__tab': '工作区文件标签页 role=tab（#1378 页签族）',
  'strategy-file-workspace__tab-close': '工作区标签页关闭（页签条内图标按钮，随页签族统一处理）',
  'ds-dropdown__trigger': '下拉选择器触发器（#1376 选择器族）',
  'ds-dropdown__item': '下拉选择器选项 role=menuitem（#1376 选择器族）',
  'ds-sync-select__trigger': '同步选择器触发器（#1376 选择器族）',
  'ds-sync-select__item': '同步选择器选项 role=menuitem（#1376 选择器族）',
  'ds-datepicker__trigger': '日期选择器触发器（#1376 选择器族）',
  'ds-datepicker__nav': '日期选择器月份导航（#1376 选择器族）',
  'ds-datepicker__day': '日期选择器日格（#1376 选择器族）',
  'ds-timepicker__trigger': '时间选择器触发器（#1376 选择器族）',
  'ds-timepicker__item': '时间选择器选项（#1376 选择器族）',
  'ds-menu__item': '菜单项 role=menuitem（共享菜单模式，不是按钮变体）',
  'user-menu__item': '侧栏用户菜单项 role=menuitem（共享菜单模式，不是按钮变体）',
  'theme-dropdown__item': '顶栏主题菜单项 role=menuitem（共享菜单模式，不是按钮变体）',
  'more-menu__item': 'MoreMenu 菜单项 role=menuitem（共享菜单模式，不是按钮变体）',
  'dashboard-pos-filter__trigger': '持仓账户筛选触发器（#1376 选择器族）',
  'ds-pagination__item': '分页按钮（共享 .ds-pagination__item 原子，不在 .ds-btn 家族）',
  'ds-sort-header': '表头行排序按钮（共享 SortableColumnHeader，几何绑定表头）',
  'strategy-file-workspace__shortcut': '工作区快捷入口行（行/列表入口，不是按钮变体）',
  'strategy-file-tree__entry': '工作区文件树行（树/列表行入口，不是按钮变体）',
  'strategy-file-tree__op': '工作区树行内文字操作（#1380/#1381 行内 ⋯ 菜单与冲突弹窗落地后退役）',
  'strategy-file-preview__log-item': '日志文件列表项（行/列表选择入口）',
  'td-account-cell': '表格账户单元格入口（整格可点，几何随单元格）',
  'monitor-view__value-btn': '监控页自绘可点读数/趋势图入口（内联文本，coarse 44px 已有）',
  'monitor-view__metric': '监控页自绘读数排版（与 value-btn 复合）',
  'monitor-view__cpu-usage': '监控页读数状态着色（与 value-btn 复合）',
  'monitor-view__shm-value': '监控页共享内存读数排版（与 value-btn 复合）',
  'monitor-view__chart': '监控页整块趋势图按钮（图表命中区）',
  'sysmon-sparkline': '迷你趋势图整块 SVG 按钮（图表命中区）',
  'provider-config__row-head': '提供商配置行头 disclosure 折叠开关（整行复合标题）',
  'broker-card__disclosure': '经纪商名称 disclosure 折叠开关（整行复合标题）',
  'import-wizard__step-btn': '导入向导步骤条按钮（步骤导航列表项，含状态左条）',
  'brand-toggle': '侧栏品牌行折叠/关闭复合控件（logo + 标题 + 关闭图标）',
  'td-orders__bubble': '委托表「N 条新数据」浮动气泡（绝对定位胶囊；coarse 44px 单独补）',
  'td-trades__bubble': '成交表「N 条新数据」浮动气泡（绝对定位胶囊；coarse 44px 单独补）',
  'topbar__resource': '顶栏服务状态徽章按钮（多行标签/值/状态图标复合徽章）',
  'topbar__resource--svc': '顶栏服务状态徽章按钮修饰类（与 topbar__resource 复合）',
}

/** 去掉 script/style/HTML 注释，但保留换行以维持行号/偏移。 */
function stripNonTemplate(source: string): string {
  return source
    .replace(/<script\b[\s\S]*?<\/script>/g, (m) => m.replace(/[^\n]/g, ' '))
    .replace(/<style\b[\s\S]*?<\/style>/g, (m) => m.replace(/[^\n]/g, ' '))
    .replace(/<!--[\s\S]*?-->/g, (m) => m.replace(/[^\n]/g, ' '))
}

interface ButtonTag {
  start: number
  end: number
  attrs: string
  inner: string
  raw: string
}

/** 提取模板中的真实 `<button ...>` 标签（属性引号内的 `>` 不截断；只取成对闭合的块）。 */
function extractButtons(source: string): ButtonTag[] {
  const out: ButtonTag[] = []
  const tagRe = /<button\b((?:"[^"]*"|'[^']*'|[^>"'])*)>/gs
  let m: RegExpExecArray | null
  while ((m = tagRe.exec(source)) !== null) {
    const start = m.index
    const end = start + m[0].length
    const close = source.indexOf('</button>', end)
    const inner = close === -1 ? '' : source.slice(end, close)
    out.push({ start, end, attrs: m[1], inner, raw: m[0] })
  }
  return out
}

function packageAttr(attrs: string, name: string): string | null {
  const m = new RegExp(`(?:^|\\s)${escapeRe(name)}="([^"]*)"`, 's').exec(attrs)
  return m ? m[1] : null
}

function sharedButtonToken(tokens: string[], dynamicClass: string | null): boolean {
  if (tokens.includes('ds-btn') || tokens.includes('ds-link-btn')) return true
  if (!dynamicClass) return false
  return /(?:^|[^\w-])(?:ds-btn|ds-link-btn)(?![\w-])/.test(dynamicClass)
}

const vueFiles = collectFiles(SRC_ROOT, '.vue').map((file) => ({
  file,
  rel: relPath(file),
  template: stripNonTemplate(readFileSync(file, 'utf8')),
}))

describe('#1375 原生 <button> 要么使用共享按钮类，要么在豁免清单里', () => {
  const offenders: string[] = []

  for (const { rel, template } of vueFiles) {
    for (const btn of extractButtons(template)) {
      const staticClass = packageAttr(btn.attrs, 'class') ?? ''
      const dynamicClass = packageAttr(btn.attrs, ':class')
      const tokens = staticClass.split(/\s+/).filter(Boolean)
      if (sharedButtonToken(tokens, dynamicClass)) continue
      if (tokens.some((t) => t in EXEMPT_NATIVE_BUTTON_CLASSES)) continue
      const line = template.slice(0, btn.start).split('\n').length
      offenders.push(`${rel}:${line}: <button class="${staticClass}">`)
    }
  }

  it('没有既不用共享类也不在豁免清单里的原生按钮', () => {
    expect(offenders, '未登记的原生按钮（改用 .ds-btn/.ds-link-btn，或登记带理由的豁免类）').toEqual([])
  })

  it('豁免清单每条都有非空理由，且豁免类都在 DESIGN.md Buttons 段登记', () => {
    const design = readFileSync(DESIGN_MD, 'utf8')
    const heading = '### Buttons'
    const start = design.indexOf(heading)
    expect(start, 'DESIGN.md 缺少 ### Buttons 段').toBeGreaterThanOrEqual(0)
    const rest = design.slice(start + heading.length)
    const next = rest.indexOf('\n### ')
    const section = next === -1 ? rest : rest.slice(0, next)
    const undocumented: string[] = []
    for (const [cls, reason] of Object.entries(EXEMPT_NATIVE_BUTTON_CLASSES)) {
      expect(reason.length, `豁免理由为空：${cls}`).toBeGreaterThan(0)
      if (!section.includes(`\`${cls}\``)) undocumented.push(cls)
    }
    expect(undocumented, '豁免类未写入 DESIGN.md ### Buttons 段').toEqual([])
  })

  it('豁免清单键不重复，且每个豁免类都确实被原生按钮使用（无过期豁免）', () => {
    const exempt = Object.keys(EXEMPT_NATIVE_BUTTON_CLASSES)
    expect(new Set(exempt).size).toBe(exempt.length)
    const used = new Set<string>()
    for (const { template } of vueFiles) {
      for (const btn of extractButtons(template)) {
        const staticClass = packageAttr(btn.attrs, 'class') ?? ''
        for (const token of staticClass.split(/\s+/)) {
          if (token in EXEMPT_NATIVE_BUTTON_CLASSES) used.add(token)
        }
      }
    }
    expect([...used].sort(), '豁免清单与实际原生 <button> 类不一致').toEqual([...exempt].sort())
  })
})

describe('#1375 图标按钮可访问名与 danger-icon 复合规则', () => {
  const iconOnlyMissingLabel: string[] = []
  const badDangerIcon: string[] = []

  for (const { rel, template } of vueFiles) {
    for (const btn of extractButtons(template)) {
      const staticClass = packageAttr(btn.attrs, 'class') ?? ''
      const dynamicClass = packageAttr(btn.attrs, ':class')
      const tokens = staticClass.split(/\s+/).filter(Boolean)
      const innerNoTags = btn.inner.replace(/<[^>]*>/g, ' ')
      const hasDynamicText = /\{\{/.test(btn.inner)
      const visibleText = innerNoTags.replace(/\s+/g, ' ').trim()
      const hasIcon = /<Icon\b|<svg\b|class="icon/.test(btn.inner)
      if (hasIcon && !hasDynamicText && visibleText === '') {
        const hasLabel = /(?:^|\s)(?::aria-label|v-bind:aria-label|aria-label)=/.test(btn.attrs)
        if (!hasLabel) {
          const line = template.slice(0, btn.start).split('\n').length
          iconOnlyMissingLabel.push(`${rel}:${line}: ${staticClass || '(no class)'}`)
        }
      }
      if (tokens.includes('ds-btn--danger-icon') || (dynamicClass ?? '').includes('ds-btn--danger-icon')) {
        if (!tokens.includes('ds-btn--icon')) badDangerIcon.push(`${rel}: ${staticClass}`)
      }
    }
  }

  it('仅图标按钮都带 aria-label', () => {
    expect(iconOnlyMissingLabel, '仅图标按钮缺少 aria-label 可访问名').toEqual([])
  })

  it('ds-btn--danger-icon 必须与 ds-btn--icon 复合（只负责颜色，尺寸由 icon 类给）', () => {
    expect(badDangerIcon).toEqual([])
  })
})

describe('#1375 共享按钮族几何与触屏命中区保持不变', () => {
  const root = postcss.parse(readFileSync(COMPONENTS_CSS, 'utf8'), { from: COMPONENTS_CSS })

  it('基础几何仍为 28px 高 / 8px 圆角 / 14px 横向内边距', () => {
    const base = rulesWithSelector(root, '.ds-btn').filter(
      (r) => decl(r, 'display') === 'inline-flex' && decl(r, 'height') !== undefined,
    )
    expect(base.length, '缺少 .ds-btn 基础规则').toBeGreaterThan(0)
    const rule = base[base.length - 1]
    expect(decl(rule, 'height')).toBe('28px')
    expect(decl(rule, 'border-radius')).toBe('var(--radius-8)')
    expect(decl(rule, 'padding')).toBe('0 var(--spacer-12)')
    expect(decl(rule, 'gap')).toBe('var(--spacer-6)')
  })

  it('三档高度 24 / 28 / 32 与图标按钮宽度不变', () => {
    const expectDecl = (selector: string, prop: string, value: string) => {
      const rules = rulesWithSelector(root, selector).filter(
        (r) => decl(r, prop) !== undefined && !isInsideCoarseMedia(r),
      )
      expect(rules.length, `缺少 ${selector} 的 ${prop}`).toBeGreaterThan(0)
      expect(decl(rules[rules.length - 1], prop)).toBe(value)
    }
    expectDecl('.ds-btn--sm', 'height', '24px')
    expectDecl('.ds-btn--lg', 'height', '32px')
    expectDecl('.ds-btn--sm', 'padding', '0 var(--spacer-8)')
    expectDecl('.ds-btn--lg', 'padding', '0 var(--spacer-16)')
    expectDecl('.ds-btn--icon', 'width', '28px')
    expectDecl('.ds-btn--icon.ds-btn--sm', 'width', '24px')
    expectDecl('.ds-btn--icon.ds-btn--lg', 'width', '32px')
  })

  it('@media (pointer: coarse) 下共享按钮有 44px 命中区', () => {
    const coarseRules: Rule[] = []
    root.walkAtRules('media', (at) => {
      if (/pointer:\s*coarse/.test(at.params)) at.walkRules((rule) => { coarseRules.push(rule) })
    })
    const find = (selector: string) =>
      coarseRules.find((r) => r.selectors.map((s) => s.trim()).includes(selector))
    const btn = find('.ds-btn')
    expect(btn, 'coarse 缺 .ds-btn 命中区规则').toBeDefined()
    expect(['44px', 'var(--spacer-40)']).toContain(decl(btn!, 'min-height'))
    expect(decl(btn!, 'height')).toBe('auto')
    const icon = find('.ds-btn--icon')
    expect(icon, 'coarse 缺 .ds-btn--icon 命中区规则').toBeDefined()
    expect(['44px', 'var(--spacer-40)']).toContain(decl(icon!, 'min-width'))
  })
})

describe('#1375 按钮变体禁用态语义（不可点外观 + not-allowed）', () => {
  const root = postcss.parse(readFileSync(COMPONENTS_CSS, 'utf8'), { from: COMPONENTS_CSS })
  const variants = [
    '.ds-btn--primary',
    '.ds-btn--secondary',
    '.ds-btn--tertiary',
    '.ds-btn--ghost',
    '.ds-btn--danger',
    '.ds-btn--danger-strong',
    '.ds-btn--danger-subtle',
    '.ds-btn--warning',
    '.ds-btn--brand',
    '.ds-btn--danger-icon',
  ] as const
  const expectedDisabledColor: Record<(typeof variants)[number], string> = {
    '.ds-btn--primary': 'var(--text-oninvert-disabled)',
    '.ds-btn--secondary': 'var(--text-disabled)',
    '.ds-btn--tertiary': 'var(--text-disabled)',
    '.ds-btn--ghost': 'var(--text-disabled)',
    '.ds-btn--danger': 'var(--text-disabled)',
    '.ds-btn--danger-strong': 'var(--text-disabled)',
    '.ds-btn--danger-subtle': 'var(--text-disabled)',
    '.ds-btn--warning': 'var(--text-disabled)',
    '.ds-btn--brand': 'var(--text-onbrand)',
    '.ds-btn--danger-icon': 'var(--text-disabled)',
  }

  for (const variant of variants) {
    it(`${variant} 有 [disabled] 规则且 cursor: not-allowed`, () => {
      expect(rulesWithSelector(root, variant).length, `缺少 ${variant} 基础规则`).toBeGreaterThan(0)
      const disabledSelector = `${variant}[disabled]`
      const rules = rulesWithSelector(root, disabledSelector).filter(
        (r) => decl(r, 'cursor') !== undefined,
      )
      expect(rules.length, `缺少 ${disabledSelector} 禁用态规则`).toBeGreaterThan(0)
      expect(decl(rules[rules.length - 1], 'cursor')).toBe('not-allowed')
      // 禁用态文字色：实心反色/品牌变体用各自专用 token，其余降级为中性 --text-disabled
      expect(decl(rules[rules.length - 1], 'color'), `${disabledSelector} 禁用态文字色`).toBe(
        expectedDisabledColor[variant],
      )
    })
  }
})
