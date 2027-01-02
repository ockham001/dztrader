import { describe, it, expect } from 'vitest'
import { existsSync, readFileSync } from 'node:fs'
import { join } from 'node:path'
import postcss, { type Root, type Rule } from 'postcss'
import {
  SRC_ROOT,
  SOURCE_ROOTS,
  VUE_FILES,
  componentsRoot,
  decl,
  designSection,
  isInsideCoarseMedia,
  isInsideHoverMedia,
  lastRule,
  parseTemplate,
  relPath,
  rulesWithSelector,
  type ParsedTemplateSource,
} from '@/test-utils/familySpec'

// #1378：控件族收敛——分段控件（模式切换）与页签的样式与结构回归护栏。
// 本 spec 锁七件不变量（全部「改回去必红」的形态，末尾附反向自证）：
//   1. 结构收敛：`.ds-tab` / `.ds-tabs` / `.ds-tab__count` 只出现在共享 `Tabs.vue` 内；
//      `.ds-segmented` / `.ds-segmented__item` 只出现在共享 `SegmentedControl.vue` 内；
//      共享组件文件存在，调用点覆盖（MonitorView + 两个 Td 弹窗用 `<SegmentedControl>`，
//      Settings/Logs/TradingData/UM 用 `<Tabs>`）；工作区页签条保留真实 tablist/tab/tabpanel。
//   2. 语义：分段控件与页签都是按钮组（role="group" + type="button" + aria-pressed +
//      is-active + :disabled），不伪造 ARIA tabs（无 tablist/tab/tabindex，沿用 #323 决定）；
//      工作区页签条保留 tablist/tab/aria-selected/键盘处理器（onTablistKeydown）/tabpanel。
//   3. hover：页签族（`.ds-tab`、`.ds-segmented__item`、工作区 `__tab` / `__tab-close`）每条
//      `:hover` 规则都包在 `@media (hover: hover)` 内，且确实有被包住的规则（防空转）。
//   4. coarse 44px 与源序：`.ds-tab` / `.ds-segmented__item` 的 coarse 规则存在且晚于各自
//      基础规则（旧 P5-T3 块里的 `.ds-tab` 已删，不能残留成空转）；工作区页签 scoped coarse
//      达标；`layout.css` 的 touch-action 表包含 `.ds-tab` 与 `.ds-segmented__item`。
//   5. 几何/禁用：页签栏 gap var(--spacer-24) / 底部细线，页签 padding var(--spacer-12) 0 / 2px 指示条，分段控件 gap 4 /
//      24px 高 / 8px 圆角 / 0 10 内边距 / sm 排版，选中态中性反色 `--bg-invert`；页签与分段
//      控件禁用态 cursor:not-allowed，选中禁用用 `--bg-invert-disabled` / `--text-oninvert-disabled`。
//   6. 本地 hook 登记：根/栏布局 hook（monitor-view__view-switch、td-password__types、
//      td-transfer__types、settings-view__tabs、log-browser__tabs、trading-data-view__tabs、
//      um-tabs）与工作区页签复合变体类在登记表内、模板在用、DESIGN 新段反引号登记；布局
//      hook 的 scoped 规则不得声明外观/交互属性。
//   7. 反向自证：合成违规（未包 hover、手写 `.ds-segmented__item`、coarse 过小/源序错位、
//      hook 写外观）喂给同一判定必报。
//
// 「页签/分段族」= .ds-tabs / .ds-tab / .ds-tab__count + .ds-segmented / .ds-segmented__item
// + 共享组件 SegmentedControl / Tabs + 各调用点布局 hook + 工作区页签条复合变体。
// 按钮（#1375）、输入/选择器（#1376）、复选/单选/开关/滑块（#1377）不在本票范围。

const SHARED_TABS = 'components/shared/Tabs.vue'
const SHARED_SEGMENTED = 'components/shared/SegmentedControl.vue'
const WORKSPACE_REL = 'components/strategy/StrategyFileWorkspace.vue'
const LAYOUT_CSS_REL = 'assets/css/layout.css'
const DESIGN_SECTION = '### Tabs and segmented controls'

const SEGMENTED_CALLERS = [
  'views/MonitorView.vue',
  'components/trading/TdAccountPasswordDialog.vue',
  'components/trading/TdAccountTransferDialog.vue',
] as const

const TABS_CALLERS = [
  'views/SettingsView.vue',
  'views/LogsView.vue',
  'views/TradingDataView.vue',
  'views/UserManagementView.vue',
] as const

const SEGMENTED_LAYOUT_HOOKS = [
  'monitor-view__view-switch',
  'td-password__types',
  'td-transfer__types',
] as const

const TAB_BAR_LAYOUT_HOOKS = [
  'settings-view__tabs',
  'log-browser__tabs',
  'trading-data-view__tabs',
  'um-tabs',
] as const

const LAYOUT_HOOKS = [...SEGMENTED_LAYOUT_HOOKS, ...TAB_BAR_LAYOUT_HOOKS] as const

const WORKSPACE_COMPOSITE_HOOKS = [
  'strategy-file-workspace__tabs',
  'strategy-file-workspace__tab-item',
  'strategy-file-workspace__tab',
  'strategy-file-workspace__tab-label',
  'strategy-file-workspace__tab-dirty',
  'strategy-file-workspace__tab-close',
] as const

const ALL_REGISTERED_HOOKS = [...LAYOUT_HOOKS, ...WORKSPACE_COMPOSITE_HOOKS] as const

function ruleLine(rule: Rule): number {
  return rule.source?.start?.line ?? 0
}

/** 非 coarse、非 hover 媒体内、指定选择器的最后一条规则（基础规则）。 */
function baseRule(root: Root, selector: string, prop?: string): Rule | undefined {
  return rulesWithSelector(root, selector)
    .filter((r) => !isInsideCoarseMedia(r) && (prop === undefined || decl(r, prop) !== undefined))
    .pop()
}

const VUE_TEMPLATES = VUE_FILES.map((file) =>
  parseTemplate(relPath(file), readFileSync(file, 'utf8')),
)

// ═══════════════════════════════════════════════════════════════════════════
// 1. 结构收敛 + 调用点覆盖 + 工作区页签语义
// ═══════════════════════════════════════════════════════════════════════════

const TABS_ATOM_TOKENS = new Set(['ds-tabs', 'ds-tab', 'ds-tab__count'])
const SEGMENTED_ATOM_TOKENS = new Set(['ds-segmented', 'ds-segmented__item'])

interface FamilyStructureAudit {
  missingSharedFiles: string[]
  strayTabs: string[]
  straySegmented: string[]
  missingCallSites: string[]
  unknownCallSiteClasses: string[]
  workspaceSemantics: string[]
  callSites: number
}

/** 给定解析后的模板集合审计页签/分段族结构（纯函数，便于反向自证）。 */
function auditFamilyStructure(
  templates: ParsedTemplateSource[],
  sharedFiles: { tabs: boolean; segmented: boolean },
): FamilyStructureAudit {
  const out: FamilyStructureAudit = {
    missingSharedFiles: [],
    strayTabs: [],
    straySegmented: [],
    missingCallSites: [],
    unknownCallSiteClasses: [],
    workspaceSemantics: [],
    callSites: 0,
  }
  if (!sharedFiles.tabs) out.missingSharedFiles.push(SHARED_TABS)
  if (!sharedFiles.segmented) out.missingSharedFiles.push(SHARED_SEGMENTED)

  for (const tpl of templates) {
    for (const el of tpl.elements) {
      for (const token of el.tokens) {
        if (TABS_ATOM_TOKENS.has(token) && tpl.rel !== SHARED_TABS) {
          out.strayTabs.push(`${tpl.rel}:${el.line}: <${el.tag}> 手写 .${token}（应使用 shared/Tabs.vue）`)
        }
        if (SEGMENTED_ATOM_TOKENS.has(token) && tpl.rel !== SHARED_SEGMENTED) {
          out.straySegmented.push(
            `${tpl.rel}:${el.line}: <${el.tag}> 手写 .${token}（应使用 shared/SegmentedControl.vue）`,
          )
        }
      }
      if (el.tag !== 'SegmentedControl' && el.tag !== 'Tabs') continue
      if (tpl.rel === SHARED_TABS || tpl.rel === SHARED_SEGMENTED) continue
      out.callSites++
      for (const token of el.tokens) {
        if (token.startsWith('ds-')) continue
        if (!(LAYOUT_HOOKS as readonly string[]).includes(token)) {
          out.unknownCallSiteClasses.push(
            `${tpl.rel}:${el.line}: <${el.tag}> 上的本地类 .${token} 未登记（应登记到 DESIGN 新段）`,
          )
        }
      }
    }
  }

  for (const rel of SEGMENTED_CALLERS) {
    const tpl = templates.find((t) => t.rel === rel)
    const has = tpl?.elements.some((el) => el.tag === 'SegmentedControl') ?? false
    if (!has) out.missingCallSites.push(`${rel}: 未使用 <SegmentedControl>（分段控件应走共享组件）`)
  }
  for (const rel of TABS_CALLERS) {
    const tpl = templates.find((t) => t.rel === rel)
    const has = tpl?.elements.some((el) => el.tag === 'Tabs') ?? false
    if (!has) out.missingCallSites.push(`${rel}: 未使用 <Tabs>（页签条应走共享组件）`)
  }

  const ws = templates.find((t) => t.rel === WORKSPACE_REL)
  if (!ws) {
    out.workspaceSemantics.push(`缺少 ${WORKSPACE_REL}`)
  } else {
    const src = ws.source
    if (!src.includes('role="tablist"')) out.workspaceSemantics.push('工作区页签条缺 role="tablist"')
    if (!/role="tab"(?!list)/.test(src)) out.workspaceSemantics.push('工作区页签缺 role="tab"')
    if (!src.includes('aria-selected')) out.workspaceSemantics.push('工作区页签缺 aria-selected')
    if (!src.includes('onTablistKeydown')) out.workspaceSemantics.push('工作区页签条缺 onTablistKeydown 键盘处理器')
    if (!src.includes('role="tabpanel"')) out.workspaceSemantics.push('工作区页签缺 role="tabpanel"')
  }
  return out
}

const SHARED_FILES = {
  tabs: existsSync(join(SRC_ROOT, SHARED_TABS)),
  segmented: existsSync(join(SRC_ROOT, SHARED_SEGMENTED)),
}

describe('#1378 结构：分段控件与页签统一到共享组件，工作区保留真实 tablist', () => {
  const audit = auditFamilyStructure(VUE_TEMPLATES, SHARED_FILES)

  it('共享组件文件存在（SegmentedControl.vue + Tabs.vue）', () => {
    expect(audit.missingSharedFiles).toEqual([])
  })

  it('手写 .ds-tab / .ds-tabs / .ds-tab__count 只允许在 shared/Tabs.vue', () => {
    expect(audit.strayTabs).toEqual([])
  })

  it('手写 .ds-segmented / .ds-segmented__item 只允许在 shared/SegmentedControl.vue', () => {
    expect(audit.straySegmented).toEqual([])
  })

  it('调用点覆盖：MonitorView + 两个 Td 弹窗用 <SegmentedControl>，四个视图用 <Tabs>', () => {
    expect(audit.missingCallSites).toEqual([])
    // 防空转：至少 3 个分段 + 4 个页签调用点（Tabs 不会被其它组件冒名）
    expect(audit.callSites, '没有扫到任何分段/页签共享组件调用点，扫描逻辑已失效').toBeGreaterThanOrEqual(7)
  })

  it('共享组件调用点上的本地类都在布局 hook 登记表内', () => {
    expect(audit.unknownCallSiteClasses).toEqual([])
  })

  it('工作区页签条保留 tablist/tab/aria-selected/onTablistKeydown/tabpanel', () => {
    expect(audit.workspaceSemantics).toEqual([])
  })

  it('工作区页签保留 roving tabindex 与 Arrow/Home/End 键盘漫游实现', () => {
    const raw = readFileSync(join(SRC_ROOT, WORKSPACE_REL), 'utf8')
    expect(raw).toContain(':tabindex="activeTabKey === tab.key ? 0 : -1"')
    expect(raw).toContain('function onTablistKeydown')
    for (const key of ['ArrowRight', 'ArrowLeft', 'Home', 'End']) {
      expect(raw, `工作区页签键盘处理器缺少 ${key}`).toContain(key)
    }
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// 2. 共享组件语义（按钮组 + aria-pressed，不伪造 tabs）
// ═══════════════════════════════════════════════════════════════════════════

describe('#1378 语义：共享组件是按钮组（role="group" + aria-pressed），不伪造 ARIA tabs', () => {
  const segmented = VUE_TEMPLATES.find((t) => t.rel === SHARED_SEGMENTED)
  const tabs = VUE_TEMPLATES.find((t) => t.rel === SHARED_TABS)

  it('SegmentedControl 根是 role="group" + .ds-segmented，按钮 type="button" + aria-pressed + is-active + :disabled', () => {
    expect(segmented, `缺少 ${SHARED_SEGMENTED}`).toBeDefined()
    const src = segmented!.source
    expect(src).toContain('class="ds-segmented"')
    expect(src).toContain('role="group"')
    expect(src).toContain(':aria-label="label"')
    expect(src).toContain(':aria-labelledby="labelledby"')
    const buttons = segmented!.elements.filter((el) => el.tag === 'button')
    expect(buttons.length, 'SegmentedControl 应恰好一个按钮模板').toBe(1)
    const btn = buttons[0]
    expect(btn.tokens).toContain('ds-segmented__item')
    expect(btn.attrs).toContain('type="button"')
    expect(btn.attrs).toContain(':aria-pressed=')
    expect(btn.attrs).toContain(':disabled=')
    expect(btn.dynamicClass).toContain('is-active')
    expect(btn.attrs).toContain('@click=')
    expect(btn.attrs).toContain(':data-test=')
  })

  it('SegmentedControl 无 role="tablist"/"tab"、无 tabindex', () => {
    expect(segmented).toBeDefined()
    const src = segmented!.source
    expect(src).not.toMatch(/role="tablist"/)
    expect(src).not.toMatch(/role="tab"/)
    expect(src).not.toMatch(/\btabindex=/)
    expect(src).not.toMatch(/aria-selected/)
  })

  it('Tabs 根是 class="ds-tabs" + role="group"，按钮 class="ds-tab" + type="button" + aria-pressed + is-active + :disabled', () => {
    expect(tabs, `缺少 ${SHARED_TABS}`).toBeDefined()
    const src = tabs!.source
    const root = tabs!.elements.find((el) => el.tokens.includes('ds-tabs'))
    expect(root, 'Tabs 根缺 .ds-tabs').toBeDefined()
    expect(root!.attrs).toContain('role="group"')
    expect(root!.attrs).toContain(':aria-label="label"')
    const buttons = tabs!.elements.filter((el) => el.tag === 'button')
    expect(buttons.length, 'Tabs 应恰好一个按钮模板').toBe(1)
    const btn = buttons[0]
    expect(btn.tokens).toContain('ds-tab')
    expect(btn.attrs).toContain('type="button"')
    expect(btn.attrs).toContain(':aria-pressed=')
    expect(btn.attrs).toContain(':disabled=')
    expect(btn.dynamicClass).toContain('is-active')
    expect(btn.attrs).toContain('@click=')
    const count = tabs!.elements.find((el) => el.tokens.includes('ds-tab__count'))
    expect(count, 'Tabs 缺共享 .ds-tab__count 计数徽标').toBeDefined()
    expect(count!.tag).toBe('span')
    expect(count!.attrs).toContain('v-if=')
    expect(src).not.toMatch(/class="ds-tag/)
  })

  it('Tabs 无 role="tablist"/"tab"、无 tabindex、无 aria-selected', () => {
    expect(tabs).toBeDefined()
    const src = tabs!.source
    expect(src).not.toMatch(/role="tablist"/)
    expect(src).not.toMatch(/role="tab"/)
    expect(src).not.toMatch(/\btabindex=/)
    expect(src).not.toMatch(/aria-selected/)
  })

  it('共享组件样式不 scoped 重定义全局 .ds-* 原子（原子只在 components.css）', () => {
    for (const name of [SHARED_SEGMENTED, SHARED_TABS]) {
      const text = readFileSync(join(SRC_ROOT, name), 'utf8')
      const style = text.match(/<style[^>]*>([\s\S]*?)<\/style>/)?.[1] ?? ''
      expect(style, `${name} 不应 scoped 重定义 .ds-* 原子`).not.toMatch(/\.ds-(?:tab|segmented)/)
    }
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// 3. hover 规则包 @media (hover: hover)
// ═══════════════════════════════════════════════════════════════════════════

const TAB_HOVER_PATTERN =
  /\.(?:ds-tab|ds-segmented__item|strategy-file-workspace__tab|strategy-file-workspace__tab-close)(?![\w-])/

interface HoverAudit {
  violations: string[]
  wrapped: number
}

/** 统计页签/分段族 :hover 规则的媒体包装情况。纯函数（反向自证复用）。 */
function hoverAudit(
  sources: Array<{ rel: string; root: Root }>,
  pattern: RegExp = TAB_HOVER_PATTERN,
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

describe('#1378 hover：页签/分段族 :hover 全部包进 @media (hover: hover)', () => {
  const audit = hoverAudit(SOURCE_ROOTS)

  it('无未包装的页签/分段族 :hover 规则，且确实扫到已包装规则（防空转）', () => {
    expect(audit.violations).toEqual([])
    // .ds-tab:hover 1 条 + 分段 2 条 + 禁用 hover 抑制 2 条 + 工作区 2 条
    expect(audit.wrapped, '没有扫到任何页签/分段族 :hover 规则，扫描逻辑已失效').toBeGreaterThanOrEqual(4)
  })

  it('components.css 的页签/分段 hover 规则都在 hover 媒体内', () => {
    const auditComponents = hoverAudit(
      SOURCE_ROOTS.filter((s) => s.rel === 'assets/css/components.css'),
    )
    expect(auditComponents.violations).toEqual([])
    expect(auditComponents.wrapped).toBeGreaterThanOrEqual(3)
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// 4. coarse 44px 命中区 + 源序
// ═══════════════════════════════════════════════════════════════════════════

interface CoarseExpect {
  minHeight?: number
  minWidth?: number
  height?: string
}

/** 检查某选择器的 coarse 命中区规则（数值门槛 + 源序晚于基础规则 + 不重复）。纯函数。 */
function coarseHitViolations(root: Root, selector: string, expect: CoarseExpect): string[] {
  const violations: string[] = []
  const coarseRules: Rule[] = []
  root.walkAtRules('media', (at) => {
    if (!/pointer\s*:\s*coarse/.test(at.params)) return
    at.walkRules((rule) => {
      if ((rule.selectors ?? []).some((s) => s.trim() === selector)) coarseRules.push(rule)
    })
  })
  const hitRules = coarseRules.filter(
    (r) =>
      (expect.minHeight !== undefined && decl(r, 'min-height') !== undefined) ||
      (expect.minWidth !== undefined && decl(r, 'min-width') !== undefined),
  )
  if (hitRules.length === 0) {
    violations.push(`${selector}: 缺少 coarse 44px 命中区规则`)
    return violations
  }
  if (hitRules.length > 1) {
    violations.push(
      `${selector}: coarse 命中区规则重复 ${hitRules.length} 条（旧 P5-T3 块残留或重复声明）`,
    )
  }
  const hit = hitRules[0]
  if (expect.minHeight !== undefined) {
    const value = Number.parseFloat(decl(hit, 'min-height') ?? '0')
    if (!(value >= expect.minHeight)) {
      violations.push(`${selector}: coarse min-height=${decl(hit, 'min-height')} < ${expect.minHeight}px`)
    }
  }
  if (expect.minWidth !== undefined) {
    const value = Number.parseFloat(decl(hit, 'min-width') ?? '0')
    if (!(value >= expect.minWidth)) {
      violations.push(`${selector}: coarse min-width=${decl(hit, 'min-width')} < ${expect.minWidth}px`)
    }
  }
  if (expect.height !== undefined && decl(hit, 'height') !== expect.height) {
    violations.push(`${selector}: coarse height=${decl(hit, 'height')}（应为 ${expect.height}）`)
  }
  const baseRules = rulesWithSelector(root, selector).filter((r) => !isInsideCoarseMedia(r))
  if (baseRules.length === 0) {
    violations.push(`${selector}: 缺少基础规则（无法校验 coarse 源序）`)
    return violations
  }
  const lastBaseLine = Math.max(...baseRules.map(ruleLine))
  for (const rule of hitRules) {
    if (ruleLine(rule) <= lastBaseLine) {
      violations.push(`${selector}: coarse 规则早于基础规则（同特异性会被源序压掉）`)
    }
  }
  return violations
}

describe('#1378 触屏命中区 44px：源序生效，不变形', () => {
  it('.ds-tab 的 coarse min-height 44px 恰好一条且位于基础规则之后', () => {
    expect(coarseHitViolations(componentsRoot, '.ds-tab', { minHeight: 44 })).toEqual([])
  })

  it('旧 P5-T3 coarse 块不再声明 .ds-tab（全部集中到文件末尾 #1378 块）', () => {
    const p5Start = componentsRoot.nodes.findIndex(
      (n) =>
        n.type === 'atrule' &&
        (n as { name?: string; params?: string }).name === 'media' &&
        /pointer\s*:\s*coarse/.test((n as { params?: string }).params ?? ''),
    )
    expect(p5Start, '缺少 coarse 媒体块').toBeGreaterThan(-1)
    const allCoarse: Rule[] = []
    componentsRoot.walkAtRules('media', (at) => {
      if (!/pointer\s*:\s*coarse/.test(at.params)) return
      at.walkRules((rule) => {
        if ((rule.selectors ?? []).some((s) => s.trim() === '.ds-tab')) allCoarse.push(rule)
      })
    })
    expect(allCoarse, 'coarse 下 .ds-tab 规则应恰好一条（旧 P5-T3 块残留会重复）').toHaveLength(1)
    expect(isInsideCoarseMedia(allCoarse[0])).toBe(true)
  })

  it('.ds-segmented__item 的 coarse 规则：min-height 44px + height auto，且晚于基础规则', () => {
    expect(
      coarseHitViolations(componentsRoot, '.ds-segmented__item', { minHeight: 44, height: 'auto' }),
    ).toEqual([])
  })

  it('工作区页签 scoped coarse：__tab min-height 44px；__tab-close min-width/min-height ≥ 44px', () => {
    const workspaceRoot = SOURCE_ROOTS.find(
      (s) => s.rel === `${WORKSPACE_REL}#style0`,
    )
    expect(workspaceRoot, '缺少 StrategyFileWorkspace.vue 的 <style> 块').toBeDefined()
    expect(coarseHitViolations(workspaceRoot!.root, '.strategy-file-workspace__tab', { minHeight: 44 })).toEqual([])
    expect(
      coarseHitViolations(workspaceRoot!.root, '.strategy-file-workspace__tab-close', {
        minHeight: 44,
        minWidth: 44,
      }),
    ).toEqual([])
  })

  it('layout.css touch-action 表包含 .ds-tab 与 .ds-segmented__item，且同为 manipulation', () => {
    const layoutRoot = SOURCE_ROOTS.find((s) => s.rel === LAYOUT_CSS_REL)
    expect(layoutRoot, '缺少 layout.css 来源').toBeDefined()
    const selectors = new Set<string>()
    layoutRoot!.root.walkRules((rule) => {
      rule.walkDecls('touch-action', (d) => {
        if (d.value.trim() !== 'manipulation') return
        for (const sel of rule.selectors ?? []) selectors.add(sel.trim())
      })
    })
    expect(selectors.has('.ds-tab'), 'layout.css touch-action 缺 .ds-tab').toBe(true)
    expect(selectors.has('.ds-segmented__item'), 'layout.css touch-action 缺 .ds-segmented__item').toBe(true)
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// 5. 几何/禁用不变（只统一，不动密度）
// ═══════════════════════════════════════════════════════════════════════════

describe('#1378 几何与禁用态保持：页签栏/页签/分段控件', () => {
  it('页签栏与页签基础几何不变（gap --spacer-24 / 底部细线 / padding --spacer-12 0 / 2px 指示条）', () => {
    const tabs = baseRule(componentsRoot, '.ds-tabs', 'gap')
    expect(tabs, '缺少 .ds-tabs 基础规则').toBeDefined()
    expect(decl(tabs, 'display')).toBe('flex')
    expect(decl(tabs, 'gap')).toBe('var(--spacer-24)')
    expect(decl(tabs, 'border-bottom')).toBe('1px solid var(--border-neutral-l1)')

    const tab = baseRule(componentsRoot, '.ds-tab', 'padding')
    expect(tab, '缺少 .ds-tab 基础规则').toBeDefined()
    expect(decl(tab, 'display')).toBe('inline-flex')
    expect(decl(tab, 'align-items')).toBe('center')
    expect(decl(tab, 'padding')).toBe('var(--spacer-12) 0')
    expect(decl(tab, 'background')).toBe('transparent')
    expect(decl(tab, 'border')).toBe('none')
    expect(decl(tab, 'color')).toBe('var(--text-tertiary)')
    expect(decl(tab, 'cursor')).toBe('pointer')
    expect(decl(tab, 'font-size')).toBe('var(--body-base-font-size)')
    expect(decl(tab, 'line-height')).toBe('var(--body-base-line-height)')
    expect(decl(tab, 'font-weight')).toBe('var(--font-weight-medium)')

    const active = baseRule(componentsRoot, '.ds-tab.is-active')
    expect(decl(active, 'color')).toBe('var(--text-default)')
    const indicator = baseRule(componentsRoot, '.ds-tab.is-active::after')
    expect(decl(indicator, 'height')).toBe('2px')
    expect(decl(indicator, 'background')).toBe('var(--icon-default)')
    expect(decl(indicator, 'bottom')).toBe('-1px')
  })

  it('页签 hover / 禁用态：hover 文本加深（包 hover 媒体）；禁用 not-allowed + 中性指示条', () => {
    const hover = lastRule(componentsRoot, '.ds-tab:hover')
    expect(hover, '缺少 .ds-tab:hover').toBeDefined()
    expect(isInsideHoverMedia(hover!)).toBe(true)
    expect(decl(hover, 'color')).toBe('var(--text-default)')

    const disabled = baseRule(componentsRoot, '.ds-tab:disabled')
    expect(disabled, '缺少 .ds-tab:disabled').toBeDefined()
    expect(decl(disabled, 'color')).toBe('var(--text-disabled)')
    expect(decl(disabled, 'cursor')).toBe('not-allowed')

    const activeDisabled = baseRule(componentsRoot, '.ds-tab.is-active:disabled::after')
    expect(activeDisabled, '缺少 .ds-tab.is-active:disabled::after').toBeDefined()
    expect(decl(activeDisabled, 'background')).toBe('var(--border-neutral-l2)')
  })

  it('计数徽标 .ds-tab__count 保持原值（18px 高、overlay-l2 底、tertiary 文本、tabular-nums）', () => {
    const count = baseRule(componentsRoot, '.ds-tab__count', 'height')
    expect(count, '缺少 .ds-tab__count').toBeDefined()
    expect(decl(count, 'height')).toBe('18px')
    expect(decl(count, 'min-width')).toBe('18px')
    expect(decl(count, 'border-radius')).toBe('var(--radius-full)')
    expect(decl(count, 'background')).toBe('var(--bg-overlay-l2)')
    expect(decl(count, 'color')).toBe('var(--text-tertiary)')
    expect(decl(count, 'font-variant-numeric')).toBe('tabular-nums')
  })

  it('分段控件原子几何：gap 4 / 24px 高 / 8px 圆角 / 0 10 内边距 / sm 排版与 120ms 过渡', () => {
    const wrap = baseRule(componentsRoot, '.ds-segmented', 'gap')
    expect(wrap, '缺少 .ds-segmented 基础规则').toBeDefined()
    expect(decl(wrap, 'display')).toBe('inline-flex')
    expect(decl(wrap, 'align-items')).toBe('center')
    expect(decl(wrap, 'gap')).toBe('var(--spacer-4)')

    const item = baseRule(componentsRoot, '.ds-segmented__item', 'height')
    expect(item, '缺少 .ds-segmented__item 基础规则').toBeDefined()
    expect(decl(item, 'display')).toBe('inline-flex')
    expect(decl(item, 'align-items')).toBe('center')
    expect(decl(item, 'justify-content')).toBe('center')
    expect(decl(item, 'gap')).toBe('var(--spacer-6)')
    expect(decl(item, 'height')).toBe('24px')
    expect(decl(item, 'padding')).toBe('0 var(--spacer-8)')
    expect(decl(item, 'border-radius')).toBe('var(--radius-8)')
    expect(decl(item, 'border')).toBe('1px solid transparent')
    expect(decl(item, 'cursor')).toBe('pointer')
    expect(decl(item, 'user-select')).toBe('none')
    expect(decl(item, 'white-space')).toBe('nowrap')
    expect(decl(item, 'font-family')).toBe('var(--body-base-strong-font-family)')
    expect(decl(item, 'font-size')).toBe('var(--body-sm-font-size)')
    expect(decl(item, 'line-height')).toBe('var(--body-base-strong-line-height)')
    expect(decl(item, 'font-weight')).toBe('var(--body-base-strong-font-weight)')
    expect(decl(item, 'letter-spacing')).toBe('var(--body-base-strong-letter-spacing)')
    expect(decl(item, 'transition')).toBe(
      'background .12s ease, color .12s ease, border-color .12s ease, opacity .12s ease',
    )
    // 未选中 = secondary：overlay-l1 底 + neutral-l1 边 + default 文本
    expect(decl(item, 'background')).toBe('var(--bg-overlay-l1)')
    expect(decl(item, 'color')).toBe('var(--text-default)')
    expect(decl(item, 'border-color')).toBe('var(--border-neutral-l1)')
  })

  it('分段选中态是中性反色（--bg-invert），hover/active 走反色档，active 在 hover 之后', () => {
    const active = baseRule(componentsRoot, '.ds-segmented__item.is-active')
    expect(active, '缺少 .ds-segmented__item.is-active').toBeDefined()
    expect(decl(active, 'background')).toBe('var(--bg-invert)')
    expect(decl(active, 'color')).toBe('var(--bg-base-default)')
    expect(decl(active, 'border-color')).toBe('var(--bg-invert)')

    const hover = lastRule(componentsRoot, '.ds-segmented__item:hover')
    expect(hover, '缺少 .ds-segmented__item:hover').toBeDefined()
    expect(isInsideHoverMedia(hover!)).toBe(true)
    expect(decl(hover, 'background')).toBe('var(--bg-overlay-l2)')
    expect(decl(hover, 'border-color')).toBe('var(--border-neutral-l2)')

    const activeHover = lastRule(componentsRoot, '.ds-segmented__item.is-active:hover')
    expect(activeHover, '缺少 .ds-segmented__item.is-active:hover').toBeDefined()
    expect(isInsideHoverMedia(activeHover!)).toBe(true)
    expect(decl(activeHover, 'background')).toBe('var(--bg-invert-hover)')
    expect(decl(activeHover, 'border-color')).toBe('var(--bg-invert-hover)')

    const press = lastRule(componentsRoot, '.ds-segmented__item:active')
    expect(press, '缺少 .ds-segmented__item:active').toBeDefined()
    expect(decl(press, 'background')).toBe('var(--bg-overlay-l3)')
    expect(decl(press, 'border-color')).toBe('var(--border-neutral-l3)')
    expect(ruleLine(press!), ':active 应位于 :hover 之后').toBeGreaterThan(ruleLine(hover!))

    const activePress = lastRule(componentsRoot, '.ds-segmented__item.is-active:active')
    expect(activePress, '缺少 .ds-segmented__item.is-active:active').toBeDefined()
    expect(decl(activePress, 'background')).toBe('var(--bg-invert-active)')
    expect(decl(activePress, 'border-color')).toBe('var(--bg-invert-active)')
    expect(ruleLine(activePress!), '选中态 :active 应位于选中态 :hover 之后').toBeGreaterThan(
      ruleLine(activeHover!),
    )
  })

  it('分段禁用态：not-allowed + opacity .7；选中禁用用 --bg-invert-disabled / --text-oninvert-disabled；hover 不回弹', () => {
    const disabled = baseRule(componentsRoot, '.ds-segmented__item:disabled')
    expect(disabled, '缺少 .ds-segmented__item:disabled').toBeDefined()
    expect(decl(disabled, 'color')).toBe('var(--text-disabled)')
    expect(decl(disabled, 'cursor')).toBe('not-allowed')
    expect(decl(disabled, 'opacity')).toBe('.7')

    const activeDisabled = baseRule(componentsRoot, '.ds-segmented__item.is-active:disabled')
    expect(activeDisabled, '缺少 .ds-segmented__item.is-active:disabled').toBeDefined()
    expect(decl(activeDisabled, 'background')).toBe('var(--bg-invert-disabled)')
    expect(decl(activeDisabled, 'color')).toBe('var(--text-oninvert-disabled)')
    expect(decl(activeDisabled, 'border-color')).toBe('transparent')
    expect(decl(activeDisabled, 'cursor')).toBe('not-allowed')
    expect(decl(activeDisabled, 'opacity')).toBe('1')

    const disabledHover = lastRule(componentsRoot, '.ds-segmented__item:disabled:hover')
    expect(disabledHover, '缺少 hover 抑制规则 .ds-segmented__item:disabled:hover').toBeDefined()
    expect(isInsideHoverMedia(disabledHover!)).toBe(true)
    expect(decl(disabledHover, 'background')).toBe('var(--bg-overlay-l1)')
    expect(decl(disabledHover, 'border-color')).toBe('var(--border-neutral-l1)')
    expect(decl(disabledHover, 'color')).toBe('var(--text-disabled)')

    const activeDisabledHover = lastRule(componentsRoot, '.ds-segmented__item.is-active:disabled:hover')
    expect(activeDisabledHover, '缺少 hover 抑制规则 .ds-segmented__item.is-active:disabled:hover').toBeDefined()
    expect(isInsideHoverMedia(activeDisabledHover!)).toBe(true)
    expect(decl(activeDisabledHover, 'background')).toBe('var(--bg-invert-disabled)')
    expect(decl(activeDisabledHover, 'border-color')).toBe('transparent')
    expect(decl(activeDisabledHover, 'color')).toBe('var(--text-oninvert-disabled)')
  })

  it('components.css 不加新断点，且 #1376/#1377 coarse 块保持只字不动', () => {
    const source = readFileSync(join(SRC_ROOT, 'assets/css/components.css'), 'utf8')
    expect(source).toContain('#1376 控件族（输入/选择/文本域/下拉/日期时间）coarse 44px 命中区')
    expect(source).toContain('#1377 控件族（复选/单选/开关/滑块）coarse 44px 命中区')
    // 新块在文件末尾（最后一条 coarse 媒体块），不得夹在基础规则之前
    const lastCoarse = [...source.matchAll(/@media \(pointer: coarse\)/g)].pop()
    const segBase = source.indexOf('.ds-segmented__item {')
    expect(lastCoarse, '缺少 coarse 媒体块').toBeDefined()
    expect(segBase, '缺少 .ds-segmented__item 基础规则').toBeGreaterThan(-1)
    expect(lastCoarse!.index, 'coarse 块必须在分段基础规则之后').toBeGreaterThan(segBase)
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// 6. 本地 hook 登记表（根/栏布局 hook 只做布局；工作区复合变体保留外观）
// ═══════════════════════════════════════════════════════════════════════════

const ALLOWED_LAYOUT_HOOK_PROPS = new Set([
  'display',
  'gap',
  'row-gap',
  'column-gap',
  'align-items',
  'justify-content',
  'flex-shrink',
  'flex-grow',
  'width',
  'min-width',
  'max-width',
  'position',
  'top',
  'right',
  'bottom',
  'left',
  'z-index',
  'background',
  'background-color',
])

function layoutHookPropAllowed(prop: string): boolean {
  return (
    ALLOWED_LAYOUT_HOOK_PROPS.has(prop) ||
    prop.startsWith('flex') ||
    prop.startsWith('margin') ||
    prop.startsWith('padding')
  )
}

function classTokensInSelector(selector: string): string[] {
  return [...selector.matchAll(/\.([A-Za-z0-9_-]+)/g)].map((m) => m[1])
}

/** 对一个根/栏布局 hook，检查规则是否越权（外观/交互/伪状态/伪元素）。纯函数。 */
function layoutHookViolations(root: Root, hook: string): string[] {
  const violations: string[] = []
  root.walkRules((rule) => {
    const selectors = (rule.selectors ?? []).map((s) => s.trim())
    if (!selectors.some((s) => classTokensInSelector(s).includes(hook))) return
    for (const sel of selectors) {
      if (/:hover|:focus|:disabled|:active|::before|::after/.test(sel)) {
        violations.push(`${sel}: 布局 hook 不得写交互/伪元素规则`)
      }
    }
    rule.walkDecls((d) => {
      const prop = d.prop.trim().toLowerCase()
      if (!layoutHookPropAllowed(prop)) {
        violations.push(`${selectors.join(', ')} { ${prop}: ${d.value} }`)
      }
    })
  })
  return violations
}

describe('#1378 本地 hook：布局 hook 只做布局/间距，工作区复合变体登记，DESIGN 登记', () => {
  const usedTokens = new Set<string>()
  for (const tpl of VUE_TEMPLATES) {
    for (const el of tpl.elements) {
      for (const token of el.tokens) {
        if (token.startsWith('ds-')) continue
        usedTokens.add(token)
      }
    }
  }

  it('登记表里每个 hook 都在模板中使用（防表里留死项）', () => {
    const unused = ALL_REGISTERED_HOOKS.filter((hook) => !usedTokens.has(hook))
    expect(unused, `登记表里从未在模板使用的项：${unused.join(', ')}`).toEqual([])
  })

  it('DESIGN.md 新段以反引号登记全部 hook，并写入共享实现/语义/hover/coarse 规格', () => {
    const section = designSection(DESIGN_SECTION)
    for (const hook of ALL_REGISTERED_HOOKS) {
      expect(section, `DESIGN.md ${DESIGN_SECTION} 段缺少 \`${hook}\``).toContain('`' + hook + '`')
    }
    for (const atom of [
      'Tabs.vue',
      'SegmentedControl.vue',
      'ds-tabs',
      'ds-tab',
      'ds-tab__count',
      'ds-segmented',
      'ds-segmented__item',
    ]) {
      expect(section, `DESIGN.md 新段缺少 \`${atom}\``).toContain('`' + atom + '`')
    }
    expect(section).toMatch(/shared implementation/i)
    expect(section).toMatch(/hover:\s*hover/)
    expect(section).toMatch(/pointer:\s*coarse|44px/)
    expect(section).toMatch(/aria-pressed/)
  })

  it('根/栏布局 hook 的 scoped 规则只含布局/间距属性，无外观/交互/伪状态', () => {
    const violations: string[] = []
    for (const { rel, root } of SOURCE_ROOTS) {
      for (const hook of LAYOUT_HOOKS) {
        for (const v of layoutHookViolations(root, hook)) violations.push(`${rel}: ${v}`)
      }
    }
    expect(violations).toEqual([])
  })

  it('工作区页签复合变体类都在模板使用，且工作区页签条不走共享 Tabs（保留真实 tablist/tab）', () => {
    const ws = VUE_TEMPLATES.find((t) => t.rel === WORKSPACE_REL)
    expect(ws).toBeDefined()
    for (const hook of WORKSPACE_COMPOSITE_HOOKS) {
      expect(usedTokens.has(hook), `${hook} 未在工作区模板使用`).toBe(true)
    }
    // 工作区页签条不是共享 Tabs 组件（保留真实 tablist/tab 复合变体，不迁 .ds-tab）
    expect(ws!.elements.some((el) => el.tag === 'Tabs')).toBe(false)
  })
})

// ═══════════════════════════════════════════════════════════════════════════
// 7. 反向自证（#309 恒真断言防范：把违规形态喂给同一判定必报错）
// ═══════════════════════════════════════════════════════════════════════════

describe('#1378 反向自证：违规形态喂给同一判定必红', () => {
  it('结构判定：手写 .ds-tab / .ds-segmented__item、缺调用点、缺工作区语义均被报出', () => {
    const bad = parseTemplate(
      'views/FakeView.vue',
      `<template><div>
        <div class="ds-tabs"><button class="ds-tab" type="button">手写</button></div>
        <div class="ds-segmented"><button class="ds-segmented__item" type="button">手写</button></div>
      </div></template>`,
    )
    const audit = auditFamilyStructure([bad], { tabs: true, segmented: true })
    expect(audit.strayTabs.some((x) => x.includes('ds-tab'))).toBe(true)
    expect(audit.strayTabs.some((x) => x.includes('ds-tabs'))).toBe(true)
    expect(audit.straySegmented.some((x) => x.includes('ds-segmented__item'))).toBe(true)
    expect(audit.straySegmented.some((x) => x.includes('ds-segmented'))).toBe(true)
    expect(audit.missingCallSites).toHaveLength(7)
    expect(audit.workspaceSemantics.length).toBeGreaterThan(0)

    // 合规的共享模板不应报手写类
    const goodTabs = parseTemplate(
      SHARED_TABS,
      `<template><div class="ds-tabs" role="group"><button class="ds-tab" type="button">x<span class="ds-tab__count">1</span></button></div></template>`,
    )
    const goodSeg = parseTemplate(
      SHARED_SEGMENTED,
      `<template><div class="ds-segmented" role="group"><button class="ds-segmented__item" type="button">x</button></div></template>`,
    )
    const clean = auditFamilyStructure([goodTabs, goodSeg], { tabs: true, segmented: true })
    expect(clean.strayTabs).toEqual([])
    expect(clean.straySegmented).toEqual([])
  })

  it('hover 判定：未包 @media (hover: hover) 被报出，包住则计为 wrapped', () => {
    const bad = hoverAudit([
      { rel: 'bad.css', root: postcss.parse('.ds-tab:hover { color: red; }') },
    ])
    expect(bad.violations).toHaveLength(1)
    expect(bad.wrapped).toBe(0)

    const good = hoverAudit([
      {
        rel: 'good.css',
        root: postcss.parse('@media (hover: hover) { .ds-segmented__item:hover { background: red; } }'),
      },
    ])
    expect(good.violations).toEqual([])
    expect(good.wrapped).toBe(1)
  })

  it('coarse 判定：过小/源序错位/重复/缺 height auto 均被报出，合规规则通过', () => {
    const tooSmall = postcss.parse(
      '.ds-tab { padding: 0; }\n@media (pointer: coarse) { .ds-tab { min-height: 40px; } }',
    )
    expect(
      coarseHitViolations(tooSmall, '.ds-tab', { minHeight: 44 }).some((x) => x.includes('min-height=40px')),
    ).toBe(true)

    const wrongOrder = postcss.parse(
      '@media (pointer: coarse) { .ds-tab { min-height: 44px; } }\n.ds-tab { padding: 0; }',
    )
    expect(
      coarseHitViolations(wrongOrder, '.ds-tab', { minHeight: 44 }).some((x) => x.includes('早于基础规则')),
    ).toBe(true)

    const duplicated = postcss.parse(
      '.ds-tab { padding: 0; }\n@media (pointer: coarse) { .ds-tab { min-height: 44px; } }\n@media (pointer: coarse) { .ds-tab { min-height: 44px; } }',
    )
    expect(
      coarseHitViolations(duplicated, '.ds-tab', { minHeight: 44 }).some((x) => x.includes('重复')),
    ).toBe(true)

    const noAuto = postcss.parse(
      '.ds-segmented__item { height: 24px; }\n@media (pointer: coarse) { .ds-segmented__item { min-height: 44px; } }',
    )
    expect(
      coarseHitViolations(noAuto, '.ds-segmented__item', { minHeight: 44, height: 'auto' }).some((x) =>
        x.includes('height='),
      ),
    ).toBe(true)

    const good = postcss.parse(
      '.ds-segmented__item { height: 24px; }\n@media (pointer: coarse) { .ds-segmented__item { min-height: 44px; height: auto; } }',
    )
    expect(
      coarseHitViolations(good, '.ds-segmented__item', { minHeight: 44, height: 'auto' }),
    ).toEqual([])
  })

  it('hook 判定：外观/交互属性与 :hover/:focus/::after 均被报出，布局属性放行', () => {
    const bad = postcss.parse(
      '.monitor-view__view-switch { display: flex; gap: var(--spacer-4); border: 1px solid red; color: red; cursor: pointer; transition: all .2s; outline: none; box-shadow: 0 0 0 1px red; }',
    )
    const violations = layoutHookViolations(bad, 'monitor-view__view-switch')
    for (const prop of ['border', 'color', 'cursor', 'transition', 'outline', 'box-shadow']) {
      expect(violations.some((v) => v.includes(`${prop}:`)), `应报出 ${prop}`).toBe(true)
    }
    const pseudo = postcss.parse(
      '.settings-view__tabs:hover { margin-bottom: 0; }\n.settings-view__tabs::after { content: ""; }',
    )
    expect(layoutHookViolations(pseudo, 'settings-view__tabs').length).toBeGreaterThanOrEqual(2)

    const good = postcss.parse(
      '.monitor-view__view-switch { display: inline-flex; gap: var(--spacer-4); margin-left: auto; }\n' +
        '@media (max-width: 767.98px) { .monitor-view__view-switch { position: sticky; top: 32px; z-index: 2; width: 100%; margin: 0; padding: var(--spacer-8) 0; background: var(--bg-base-default); } }\n' +
        '.settings-view__tabs { margin-bottom: var(--spacer-16); }\n' +
        '.td-password__types { display: flex; flex-wrap: wrap; gap: var(--spacer-8); }',
    )
    expect(layoutHookViolations(good, 'monitor-view__view-switch')).toEqual([])
    expect(layoutHookViolations(good, 'settings-view__tabs')).toEqual([])
    expect(layoutHookViolations(good, 'td-password__types')).toEqual([])
  })
})
