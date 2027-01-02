import { describe, it, expect } from 'vitest'
import { readFileSync, readdirSync, statSync } from 'node:fs'
import { dirname, extname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import postcss, { type Root, type Rule } from 'postcss'
import {
  SYSTEM_SELECTOR,
  parseCssFile,
  tokenDeclarationsOf,
} from '@/test-utils/cssTheme'
import { LEVEL_COLORS } from '@/composables/useLogLevelColors'

// #1373：文本选中方案 B（灰阶）与日志查看器 GitHub 色板。
//
// 为什么需要本 spec（不是重复既有护栏）：
//   - themeTokens.spec 只验证 token 的**结构**（三段对称、别名目标存在），不验证具体取值；
//   - tokenContrast.spec 只验证对比度，不验证选中规则是否真的消费了 --selection-* token；
//   - componentsCss.spec 的 #379/#849/#850/#1372 各自锚定控件，不覆盖 ::selection。
// 本 spec 锁三件事：
//   1. 选中 token：theme.css 三段 --selection-bg 字面值正确、--selection-fg 是
//      var(--text-default) 别名（三段同值，L1 拍板：不改 tokenContrast 的 SCOPES 口径，
//      所以别名在三段各写一次，随 --text-default 在三段各自的字面值翻转）；
//   2. 选中规则：components.css 的全局 ::selection 与两个输入面规则（`.ds-input` 内层
//      input / `.ds-textarea`；#1376 起 `.ds-input` 只挂包裹层，裸 input.ds-input 已删除）
//      都消费同一对 token；
//      **全仓**任何 ::selection 规则都不得残留 --bg-base-tertiary / 硬编码颜色 / 浏览器默认蓝；
//   3. 日志色板：design-tokens.css :root（浅色）与 theme.css .dark/system（深色）八个
//      --log-* token 逐值等于 GitHub Light/Dark Default（primer/github-vscode-theme, MIT），
//      旧 VSCode 色值与 #b000ff 在 CSS / LEVEL_COLORS / LogAnalysisTab 中不再出现。
//
// 反向自证在文件末尾：旧色板快照与旧 ::selection 声明快照喂给同一纯判定必红（#309
// 恒真断言防范）。断言都锚定 postcss AST 的真实规则体，不对原文跑正则拍脑袋。

const SPEC_DIR = dirname(fileURLToPath(import.meta.url))
const CSS_DIR = join(SPEC_DIR, '..')
const SRC_DIR = join(CSS_DIR, '..', '..')

const themePath = join(CSS_DIR, 'theme.css')
const designTokensPath = join(CSS_DIR, 'design-tokens.css')
const componentsPath = join(CSS_DIR, 'components.css')
const useLogLevelColorsPath = join(SRC_DIR, 'composables', 'useLogLevelColors.ts')
const logAnalysisTabPath = join(SRC_DIR, 'components', 'logs', 'LogAnalysisTab.vue')

const themeSource = readFileSync(themePath, 'utf8')
const designTokensSource = readFileSync(designTokensPath, 'utf8')
const useLogLevelColorsSource = readFileSync(useLogLevelColorsPath, 'utf8')
const logAnalysisTabSource = readFileSync(logAnalysisTabPath, 'utf8')

// ---------------------------------------------------------------------------
// 通用 AST 工具
// ---------------------------------------------------------------------------

const normalizeVar = (value: string | undefined): string =>
  (value ?? '').trim().replace(/\s+/g, ' ')

const normalizeHex = (value: string | undefined): string => (value ?? '').trim().toUpperCase()

function rulesWithSelector(root: Root, selector: string): Rule[] {
  const out: Rule[] = []
  root.walkRules((rule) => {
    if ((rule.selectors ?? []).some((s) => s.trim() === selector)) out.push(rule)
  })
  return out
}

/** 规则体内某属性值（同名声明取最后一条，与 CSS 层叠语义一致） */
function declOf(rule: Rule, prop: string): string | undefined {
  let value: string | undefined
  rule.walkDecls((d) => {
    if (d.prop.trim().toLowerCase() === prop) value = d.value.trim()
  })
  return value
}

const themeRoot = parseCssFile(themePath)
const lightTokens = tokenDeclarationsOf(themeRoot, ':root', false)
const darkTokens = tokenDeclarationsOf(themeRoot, '.dark', false)
const systemTokens = tokenDeclarationsOf(themeRoot, SYSTEM_SELECTOR, true)
const designLightTokens = tokenDeclarationsOf(parseCssFile(designTokensPath), ':root', false)
const componentsRoot = parseCssFile(componentsPath)

const selectionSegments = [
  ['light (:root)', lightTokens],
  ['dark (.dark)', darkTokens],
  ['system (@media)', systemTokens],
] as const

// ---------------------------------------------------------------------------
// A1. 选中 token（theme.css 三段）
// ---------------------------------------------------------------------------

describe('#1373 文本选中方案 B：灰阶 token', () => {
  it('theme.css 三段 --selection-bg：浅 #D4D4D4、深（.dark 与 system）#43454A', () => {
    expect(normalizeHex(lightTokens.get('--selection-bg')), '浅色 :root 缺 --selection-bg 或值不对')
      .toBe('#D4D4D4')
    expect(normalizeHex(darkTokens.get('--selection-bg')), '.dark 段缺 --selection-bg 或值不对')
      .toBe('#43454A')
    expect(normalizeHex(systemTokens.get('--selection-bg')), 'system 段缺 --selection-bg 或值不对')
      .toBe('#43454A')
  })

  it('theme.css 三段 --selection-fg 都是 var(--text-default) 别名，且不是硬编码颜色', () => {
    for (const [segment, tokens] of selectionSegments) {
      const value = normalizeVar(tokens.get('--selection-fg'))
      expect(value, `${segment} 段缺 --selection-fg`).toBe('var(--text-default)')
      // 硬编码颜色形态（hex / rgb / hsl）不得作为选区字色：方案 B 不给选中文字另设颜色
      expect(value, `${segment} 段 --selection-fg 不得是硬编码颜色`).not.toMatch(
        /^#|^(?:rgba?|hsla?)\(/,
      )
    }
    // 别名目标 --text-default 在三段都有字面值（否则别名悬空；themeTokens.spec 仍守结构对称）
    for (const [segment, tokens] of selectionSegments) {
      const target = normalizeVar(tokens.get('--text-default'))
      expect(target, `${segment} 段缺 --text-default（--selection-fg 别名目标）`).toBeTruthy()
      expect(target, `${segment} 段 --text-default 必须是字面值，不能套别名`).not.toContain('var(')
    }
  })
})

// ---------------------------------------------------------------------------
// A2. 选中规则（components.css）+ 全仓 ::selection 扫描
// ---------------------------------------------------------------------------

interface SelectionDecl {
  prop: string
  value: string
  where: string
}

/**
 * 纯判定：一条 ::selection 规则里的 color / background(-color) 声明是否合规。
 * 合规 = 不残留 --bg-base-tertiary、不是硬编码颜色（hex/rgb/hsl）、且消费对应的方案 B token。
 * 返回 null 表示合规；返回字符串 = 违规原因。
 */
function selectionDeclProblem(decl: Omit<SelectionDecl, 'where'>): string | null {
  const prop = decl.prop.trim().toLowerCase()
  const value = decl.value.trim()
  if (prop !== 'color' && prop !== 'background' && prop !== 'background-color') return null
  if (value.includes('--bg-base-tertiary')) return `残留 --bg-base-tertiary：${prop}: ${value}`
  if (/#[0-9a-f]{3,8}\b/i.test(value) || /\brgba?\(/i.test(value) || /\bhsla?\(/i.test(value)) {
    return `硬编码颜色：${prop}: ${value}`
  }
  const required = prop === 'color' ? 'var(--selection-fg)' : 'var(--selection-bg)'
  if (!value.includes(required)) return `未消费 ${required}：${prop}: ${value}`
  return null
}

function collectSourceFiles(dir: string, out: string[] = []): string[] {
  for (const name of readdirSync(dir)) {
    if (name === 'node_modules' || name === 'dist' || name === '__tests__') continue
    const full = join(dir, name)
    if (statSync(full).isDirectory()) collectSourceFiles(full, out)
    else if (extname(name) === '.css' || extname(name) === '.vue') out.push(full)
  }
  return out
}

/** 全仓 .css 顶层规则 + .vue 的 <style> 块里的 ::selection 声明 */
function collectSelectionDecls(): SelectionDecl[] {
  const out: SelectionDecl[] = []
  const scanRoot = (root: Root, rel: string): void => {
    root.walkRules((rule) => {
      const matched = (rule.selectors ?? []).some(
        (s) => s.includes('::selection') || s.includes('::-moz-selection'),
      )
      if (!matched) return
      rule.walkDecls((d) => {
        out.push({
          prop: d.prop,
          value: d.value,
          where: `${rel}:${d.source?.start?.line ?? '?'}`,
        })
      })
    })
  }
  for (const file of collectSourceFiles(SRC_DIR)) {
    const text = readFileSync(file, 'utf8')
    const rel = file.slice(SRC_DIR.length + 1).split('\\').join('/')
    if (extname(file) === '.css') {
      scanRoot(postcss.parse(text, { from: file }), rel)
      continue
    }
    const styleRe = /<style[^>]*>([\s\S]*?)<\/style>/g
    let m: RegExpExecArray | null
    while ((m = styleRe.exec(text)) !== null) {
      scanRoot(postcss.parse(m[1], { from: file }), rel)
    }
  }
  return out
}

describe('#1373 文本选中方案 B：::selection 规则', () => {
  it('components.css 存在全局 ::selection 规则，background/color 分别是 --selection-bg/--selection-fg', () => {
    const rules = rulesWithSelector(componentsRoot, '::selection')
    expect(rules.length, 'components.css 缺少全局 ::selection 规则').toBeGreaterThan(0)
    const rule = rules[rules.length - 1]
    expect(declOf(rule, 'background')).toBe('var(--selection-bg)')
    expect(declOf(rule, 'color')).toBe('var(--selection-fg)')
  })

  it.each([
    '.ds-input input::selection',
    '.ds-textarea::selection',
  ])('%s 规则存在且消费同一对选中 token', (selector) => {
    const rules = rulesWithSelector(componentsRoot, selector)
    expect(rules.length, `components.css 缺少 ${selector} 规则`).toBeGreaterThan(0)
    const rule = rules[rules.length - 1]
    expect(declOf(rule, 'background'), `${selector} 的 background`).toBe('var(--selection-bg)')
    expect(declOf(rule, 'color'), `${selector} 的 color`).toBe('var(--selection-fg)')
    // 旧实现用 --bg-base-tertiary 做选区底（浅色下几乎不可见），不得回退
    expect(declOf(rule, 'background')).not.toContain('--bg-base-tertiary')
  })

  it('#1376 起不再有裸 input.ds-input：孤儿选择器 input.ds-input::selection 已删除', () => {
    expect(rulesWithSelector(componentsRoot, 'input.ds-input::selection')).toEqual([])
    expect(readFileSync(componentsPath, 'utf8')).not.toContain('input.ds-input::selection')
  })

  it('全仓 CSS/.vue 任何 ::selection 规则都不得残留 --bg-base-tertiary 或硬编码颜色', () => {
    const decls = collectSelectionDecls()
    // #1376 删除裸 input.ds-input::selection（2 条声明）后全仓剩 6 条 ::selection 声明，
    // 门槛随之下调；低于 6 说明扫描逻辑空转（或规则被删漏守卫）。
    expect(decls.length, '没有扫到任何 ::selection 声明，扫描逻辑已失效').toBeGreaterThanOrEqual(6)
    const offenders = decls
      .map((d) => {
        const problem = selectionDeclProblem(d)
        return problem === null ? null : `${d.where}: ${problem}`
      })
      .filter((x): x is string => x !== null)
    expect(offenders, offenders.join('\n')).toEqual([])
    // 反向检查：旧实现那条 `.ds-input input::selection` 的规则体不得残留旧底色
    const oldInputSelection = rulesWithSelector(componentsRoot, '.ds-input input::selection')
    expect(oldInputSelection.length).toBeGreaterThan(0)
    for (const rule of oldInputSelection) {
      expect(declOf(rule, 'background') ?? '').not.toContain('--bg-base-tertiary')
    }
  })
})

// ---------------------------------------------------------------------------
// B. 日志查看器 GitHub 色板（含 critical）
// ---------------------------------------------------------------------------

const GITHUB_LIGHT: Readonly<Record<string, string>> = {
  '--log-kv-key': '#0550AE',
  '--log-number': '#0550AE',
  '--log-string': '#0A3069',
  '--log-hex': '#0550AE',
  '--log-date': '#6E7781',
  '--log-url': '#0A3069',
  '--log-exception': '#953800',
  '--log-critical': '#82071E',
}

const GITHUB_DARK: Readonly<Record<string, string>> = {
  '--log-kv-key': '#79C0FF',
  '--log-number': '#79C0FF',
  '--log-string': '#A5D6FF',
  '--log-hex': '#79C0FF',
  '--log-date': '#8B949E',
  '--log-url': '#A5D6FF',
  '--log-exception': '#FFA657',
  '--log-critical': '#FFA198',
}

/** 纯判定：期望色板 vs 实测 token map，返回差异清单（空 = 全部逐值一致） */
function paletteMismatches(
  actual: Map<string, string>,
  expected: Readonly<Record<string, string>>,
): string[] {
  const out: string[] = []
  for (const [token, want] of Object.entries(expected)) {
    const got = actual.get(token)
    if (got === undefined) out.push(`${token} 缺失（期望 ${want}）`)
    else if (normalizeHex(got) !== want.toUpperCase()) out.push(`${token}=${got}（期望 ${want}）`)
  }
  return out
}

// 旧 VSCode Light+/Dark+ 色值（#1373 之前的实现）——只出现在本 spec 的反向自证快照里，
// 不得再出现在实际实现文件里。
const OLD_LOG_HEX =
  /#(?:001080|098658|A31515|0000FF|008000|8B008B|267F99|9CDCFE|B5CEA8|CE9178|569CD6|6A9955|C586C0|4EC9B0|B000FF)(?![0-9a-f])/gi

function oldLogPaletteOffenders(text: string): string[] {
  return [...text.matchAll(OLD_LOG_HEX)].map((m) => m[0])
}

describe('#1373 日志查看器 --log-* 统一 GitHub 色板', () => {
  it('浅色板（design-tokens.css :root）八个 token 逐值等于 GitHub Light Default', () => {
    const problems = paletteMismatches(designLightTokens, GITHUB_LIGHT)
    expect(problems, problems.join('\n')).toEqual([])
  })

  it('.dark 段八个 token 逐值等于 GitHub Dark Default', () => {
    const problems = paletteMismatches(darkTokens, GITHUB_DARK)
    expect(problems, problems.join('\n')).toEqual([])
  })

  it('system 深色段八个 token 逐值等于 GitHub Dark Default', () => {
    const problems = paletteMismatches(systemTokens, GITHUB_DARK)
    expect(problems, problems.join('\n')).toEqual([])
  })

  it('.dark 与 system 的八个 token 两两同值（三段各自独立、深色两段不许漂移）', () => {
    const problems: string[] = []
    for (const token of Object.keys(GITHUB_DARK)) {
      const dark = normalizeHex(darkTokens.get(token))
      const system = normalizeHex(systemTokens.get(token))
      if (!dark) problems.push(`${token} 在 .dark 段缺失`)
      if (!system) problems.push(`${token} 在 system 段缺失`)
      if (dark && system && dark !== system) {
        problems.push(`${token} 值不一致：.dark=${dark} system=${system}`)
      }
    }
    expect(problems, problems.join('\n')).toEqual([])
  })

  it('两处注释标注 GitHub 色板来源（primer/github-vscode-theme, MIT）且不再写 VSCode', () => {
    // 浅色注释在 design-tokens.css；深色两段注释在 theme.css
    expect(designTokensSource).toContain('GitHub Light Default')
    expect(designTokensSource).toContain('primer/github-vscode-theme')
    expect(designTokensSource).toContain('MIT')
    expect(designTokensSource).not.toContain('VSCode')
    expect(themeSource).toContain('GitHub Dark Default')
    expect(themeSource).toContain('primer/github-vscode-theme')
    expect(themeSource).toContain('MIT')
    expect(themeSource).not.toContain('VSCode')
    // 每个 token 后的 scope 注释改成 GitHub 语义（propertyName / number / string / constant /
    // comment / url / typeName / invalid）
    for (const scope of ['propertyName', 'number', 'string', 'constant', 'comment', 'url', 'typeName', 'invalid']) {
      expect(designTokensSource, `design-tokens.css 缺少 GitHub scope 注释 ${scope}`).toContain(scope)
      expect(themeSource, `theme.css 缺少 GitHub scope 注释 ${scope}`).toContain(scope)
    }
  })

  it('旧 VSCode 色值与 #b000ff 在 CSS / LEVEL_COLORS / LogAnalysisTab 中不再出现', () => {
    const targets: Array<[string, string]> = [
      ['design-tokens.css', designTokensSource],
      ['theme.css', themeSource],
      ['useLogLevelColors.ts', useLogLevelColorsSource],
      ['LogAnalysisTab.vue', logAnalysisTabSource],
    ]
    const offenders: string[] = []
    for (const [name, text] of targets) {
      for (const hit of oldLogPaletteOffenders(text)) offenders.push(`${name}: 仍含旧色值 ${hit}`)
    }
    expect(offenders, offenders.join('\n')).toEqual([])
  })

  it('LEVEL_COLORS.critical 走 --log-critical，其余级别 token 不变', () => {
    expect(LEVEL_COLORS.critical).toBe('var(--log-critical)')
    expect(LEVEL_COLORS.trace).toBe('var(--text-tertiary)')
    expect(LEVEL_COLORS.debug).toBe('var(--text-secondary)')
    expect(LEVEL_COLORS.info).toBe('var(--status-success-default)')
    expect(LEVEL_COLORS.warning).toBe('var(--status-alert-default)')
    expect(LEVEL_COLORS.error).toBe('var(--status-error-default)')
    expect(useLogLevelColorsSource).not.toMatch(/#b000ff/i)
  })

  it('LogAnalysisTab 的 critical 图表色走 resolveThemeToken("--log-critical")，不再裸 #b000ff', () => {
    expect(logAnalysisTabSource).not.toMatch(/#b000ff/i)
    expect(logAnalysisTabSource).toContain("critical: resolveThemeToken('--log-critical')")
  })
})

// ---------------------------------------------------------------------------
// 反向自证（#309 恒真断言防范）：把旧实现快照喂给同一判定必须报红
// ---------------------------------------------------------------------------

describe('#1373 自证：旧实现快照会被同一判定判违规', () => {
  const oldLight = new Map<string, string>([
    ['--log-kv-key', '#001080'],
    ['--log-number', '#098658'],
    ['--log-string', '#A31515'],
    ['--log-hex', '#0000FF'],
    ['--log-date', '#008000'],
    ['--log-url', '#8B008B'],
    ['--log-exception', '#267F99'],
    // 旧实现没有 --log-critical
  ])
  const oldDark = new Map<string, string>([
    ['--log-kv-key', '#9CDCFE'],
    ['--log-number', '#B5CEA8'],
    ['--log-string', '#CE9178'],
    ['--log-hex', '#569CD6'],
    ['--log-date', '#6A9955'],
    ['--log-url', '#C586C0'],
    ['--log-exception', '#4EC9B0'],
  ])

  it('旧 VSCode 色板快照对 GitHub 期望必报 8 条（7 个旧值不符 + 缺 --log-critical）', () => {
    const lightProblems = paletteMismatches(oldLight, GITHUB_LIGHT)
    expect(lightProblems).toHaveLength(8)
    expect(lightProblems.join('\n')).toContain('--log-kv-key=#001080')
    const darkProblems = paletteMismatches(oldDark, GITHUB_DARK)
    expect(darkProblems).toHaveLength(8)
    expect(darkProblems.join('\n')).toContain('--log-kv-key=#9CDCFE')
    // 同一函数对**新色板**自己的快照不报（防「一律报红」的假门禁）
    expect(paletteMismatches(new Map(Object.entries(GITHUB_LIGHT)), GITHUB_LIGHT)).toEqual([])
  })

  it('旧 ::selection 声明快照被同一判定判违规', () => {
    // 旧实现：`.ds-input input::selection { background: var(--bg-base-tertiary); color: var(--text-default); }`
    expect(selectionDeclProblem({ prop: 'background', value: 'var(--bg-base-tertiary)' }))
      .toContain('--bg-base-tertiary')
    // 浏览器默认蓝（或任何硬编码色）不得再出现在 ::selection 规则里
    expect(selectionDeclProblem({ prop: 'background', value: '#0000FF' })).toContain('硬编码颜色')
    expect(selectionDeclProblem({ prop: 'color', value: 'rgb(0, 0, 255)' })).toContain('硬编码颜色')
    // 只引用 --bg-base-tertiary 但换成别的色也不行：必须消费方案 B token
    expect(selectionDeclProblem({ prop: 'background', value: 'var(--bg-card)' }))
      .toContain('--selection-bg')
    // 合规声明返回 null
    expect(selectionDeclProblem({ prop: 'background', value: 'var(--selection-bg)' })).toBeNull()
    expect(selectionDeclProblem({ prop: 'color', value: 'var(--selection-fg)' })).toBeNull()
  })
})
