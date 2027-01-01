import { describe, it, expect } from 'vitest'
import { readFileSync, readdirSync, statSync } from 'node:fs'
import { join, extname } from 'node:path'
import { fileURLToPath } from 'node:url'
import postcss, { type Root, type Rule } from 'postcss'
import { SYSTEM_SELECTOR, isInsideBareDarkMedia } from '@/test-utils/cssTheme'

// 主题 token 完整性回归（#198）：
// theme.css 头注释里的 `bg-*/` 会让块注释在 `*/` 处提前闭合，注释后的说明文字变成非法
// 选择器，浏览器按 CSS 规范丢弃其后的整条规则（含浅色 :root 声明块）—— 浅色/默认主题
// token 全空、页面破相。当时 stylelint 对 .css 文件完全空转（全局 customSyntax 设为
// postcss-html，.css 解析出 0 个节点、0 警告，见 stylelint.config.mjs），于是潜伏两个月。
//
// 本 spec 不依赖浏览器运行时：纯文本 + postcss AST 断言，CI 成本可忽略（11 例 ~40ms）。
// 不变量（任一失守都会让某个主题下缺色，且浏览器不报错）：
//   1. src 下每个 .css 都能被标准 CSS 解析器解析；
//   2. 任何文件的规则选择器都不残留提前闭合痕迹（`*/` / 非 ASCII）——
//      注意这类缺陷**不一定**让 postcss 抛错：残缺文字会被并进下一条规则的选择器。
//      已知边界：纯 ASCII 散文形态（如 `tokens for light and dark` 被并进选择器）本条
//      漏过，由 lint:css 的 selector-type-no-unknown 兜住（实测 exit 2）；
//   3. system 段的 `html:not(.light):not(.dark)` 必须位于 @media (prefers-color-scheme:
//      dark) 内，且该条件是**裸的**正条件（`not` / `@supports` / 媒体列表都会让它失效或反转）；
//   4. 三段对称：.dark 与 system 的 token 集合必须相等（`.dark⇒system` 同值 + system
//      不得有独有 token）；`:root` 字面量 ⊆ `.dark`/system；深色段 ⊆ `:root` 浅色基线
//      （反方向，否则删掉 `:root` 某个 token 会静默让浅色主题缺色）；`:root` 每个
//      var() 别名的**目标 token** 在三段都被覆盖（别名靠 var() 在计算值阶段替换，
//      只查"名字出现过"会把悬空目标放过去）。
//      「浅色基线」取 `src` 下全部 .css 的 `:root` 并集 —— token 可以按文件分工定义
//      （如 `--log-*` 的浅色值在 design-tokens.css、深色值在 theme.css），只看
//      theme.css 的 :root 会误判。

const CSS_ROOT = join(fileURLToPath(import.meta.url), '..', '..')
// 扫描起点是 src（而不是 assets/css）：本次事故的形态在任何 .css 里都可能复发，
// 未来新增样式目录无需回来改本 spec。
const SRC_ROOT = join(CSS_ROOT, '..', '..')

/** 递归收集 src 下全部 .css（跳过 node_modules/dist/测试目录） */
function collectCssFiles(dir: string, out: string[] = []): string[] {
  for (const name of readdirSync(dir)) {
    if (name === 'node_modules' || name === 'dist' || name === '__tests__') continue
    const full = join(dir, name)
    if (statSync(full).isDirectory()) collectCssFiles(full, out)
    else if (extname(name) === '.css') out.push(full)
  }
  return out
}

const cssFiles = collectCssFiles(SRC_ROOT)

/** 解析单个文件，失败返回错误文本（不抛，便于聚合成一条断言消息） */
function parseFile(file: string): { root: Root } | { error: string } {
  try {
    return { root: postcss.parse(readFileSync(file, 'utf8'), { from: file }) }
  } catch (err) {
    return { error: (err as Error).message }
  }
}

/** 收集一组规则里的自定义属性声明（--prop → 原始值） */
function declarationsOf(root: Root, predicate: (rule: Rule) => boolean): Map<string, string> {
  const out = new Map<string, string>()
  root.walkRules((rule) => {
    if (!predicate(rule)) return
    rule.walkDecls((decl) => {
      if (decl.prop.startsWith('--')) out.set(decl.prop, decl.value.trim())
    })
  })
  return out
}

const themePath = join(CSS_ROOT, 'theme.css')
const parsedTheme = parseFile(themePath)
const themeRoot = 'root' in parsedTheme ? parsedTheme.root : null
const themeParseError = 'error' in parsedTheme ? parsedTheme.error : null

/** 需要 themeRoot 的断言统一入口：解析失败时给出明确失败信息 */
function requireThemeRoot(): Root {
  expect(themeParseError, `theme.css 无法被标准 CSS 解析器解析：${themeParseError}`).toBeNull()
  return themeRoot as Root
}

/**
 * 「浅色基线」= src 下全部 .css 的顶层 `:root` 声明并集。
 * token 允许按文件分工（`--log-*` 的浅色值在 design-tokens.css、深色值在 theme.css），
 * 所以基线不能只看 theme.css —— 否则每个跨文件定义的 token 都要开豁免口子。
 */
function collectLightBaseline(): Map<string, string> {
  const baseline = new Map<string, string>()
  for (const file of cssFiles) {
    const outcome = parseFile(file)
    if ('error' in outcome) continue // 解析失败另有专门用例报告
    const entries = declarationsOf(outcome.root, (rule) => {
      if (rule.selector.trim() !== ':root') return false
      // 只认顶层 :root：媒体查询里的 :root 是条件作用域，不是全局浅色基线
      for (let node = rule.parent; node; node = (node as { parent?: typeof node }).parent) {
        if ((node as { type: string }).type === 'atrule') return false
      }
      return true
    })
    for (const [token, value] of entries) baseline.set(token, value)
  }
  return baseline
}

/**
 * system 段是否受「深色」媒体条件保护。
 *
 * 判定实现在 `src/test-utils/cssTheme.ts`（#348 收编）：`tokenContrast.spec.ts` 需要同一条
 * 判定，两处各写一份会漂移（审查实测新版一度放宽成「含 dark 字样即算」，会把
 * `(prefers-color-scheme: dark), (min-width: 0px)` 这类恒真媒体列表误认成 system 段）。
 */
const systemRuleIsGuarded = isInsideBareDarkMedia

const lightOf = () => declarationsOf(requireThemeRoot(), (r) => r.selector.trim() === ':root')
const darkOf = () => declarationsOf(requireThemeRoot(), (r) => r.selector.trim() === '.dark')
const systemOf = () =>
  declarationsOf(requireThemeRoot(), (r) => r.selector.trim() === SYSTEM_SELECTOR && systemRuleIsGuarded(r))

const isAlias = (value: string | undefined): boolean => value?.startsWith('var(') === true

/** 取 var(--x, fallback) / var(--x) 的目标 token 名 */
function aliasTarget(value: string): string | null {
  const m = value.match(/var\(\s*(--[a-z0-9-]+)/)
  return m ? m[1] : null
}

describe('#198 主题 token 回归', () => {
  it('src 下全部 .css 可被标准 CSS 解析器解析（注释提前闭合会在此变红）', () => {
    // 采集健全性护栏：显式钉住必含文件，防止扫描根被意外收窄后静默空转
    expect(cssFiles).toContain(themePath)
    expect(cssFiles.length).toBeGreaterThanOrEqual(5)

    const failures: string[] = []
    for (const file of cssFiles) {
      const outcome = parseFile(file)
      if ('error' in outcome) failures.push(`${file}: ${outcome.error}`)
    }
    expect(failures, failures.join('\n')).toEqual([])
  })

  it('任何 .css 的规则选择器不含提前闭合残留（`*/` 或非 ASCII 文本）', () => {
    // 覆盖全部文件而不只是 theme.css：残缺文字常被 postcss 并进选择器而不抛错。
    // 边界：纯 ASCII 散文形态（如 "tokens for light and dark" 被并进选择器）在本条漏过
    // —— 它没有 `*/` 残留也不是中文。该形态由 lint:css 的 selector-type-no-unknown 兜住
    // （实测 exit 2）。不用"选择器含换行"来判：合法选择器列表本就常跨行书写。
    const offenders: string[] = []
    for (const file of cssFiles) {
      const outcome = parseFile(file)
      if ('error' in outcome) continue // 解析失败由上一个用例报告
      outcome.root.walkRules((rule) => {
        // 非 ASCII 判定不用正则转义区间（会触发 no-control-regex）：逐字符码点比较
        const hasNonAscii = [...rule.selector].some((ch) => ch.codePointAt(0)! > 0x7f)
        if (rule.selector.includes('*/') || hasNonAscii) {
          offenders.push(
            `${file}:${rule.source?.start?.line ?? '?'}: ${rule.selector.replace(/\s+/g, ' ').slice(0, 80)}`,
          )
        }
      })
    }
    expect(offenders, offenders.join('\n')).toEqual([])
  })

  it('system 段规则位于 @media (prefers-color-scheme: dark) 内', () => {
    const root = requireThemeRoot()
    const unguarded: string[] = []
    let found = 0
    root.walkRules((rule) => {
      if (rule.selector.trim() !== SYSTEM_SELECTOR) return
      found += 1
      if (!systemRuleIsGuarded(rule)) {
        const at = rule.parent?.type === 'atrule' ? (rule.parent as { params: string }).params : '(非 @media)'
        unguarded.push(`line ${rule.source?.start?.line ?? '?'}: 位于 ${at}`)
      }
    })
    expect(found, '未找到 html:not(.light):not(.dark) 规则（system 主题段丢失）').toBeGreaterThan(0)
    expect(unguarded, unguarded.join('\n')).toEqual([])
  })

  it(':root 的每个字面量 token 在 .dark 与 system 段都被覆盖', () => {
    const light = lightOf()
    const dark = darkOf()
    const system = systemOf()
    const problems: string[] = []
    for (const [token, value] of light) {
      if (isAlias(value)) continue // 别名只看目标 token，见下一条
      if (!dark.has(token)) problems.push(`${token} 在 .dark 段缺失（:root=${value}）→ 深色下回退浅色值`)
      if (!system.has(token)) problems.push(`${token} 在 system 段缺失（:root=${value}）→ 系统深色下回退浅色值`)
    }
    expect(problems, problems.join('\n')).toEqual([])
  })

  it('.dark / system 的 token 都在 :root 有浅色基线（无单边深色 token）', () => {
    // 反方向补齐：只有"深色段 ⊆ 浅色段"仍会让「删掉 :root 某个字面量 token」静默通过
    // （浅色主题缺色，深色却仍有值——恰恰是 #198 的不对称形态）。
    // 基线取全部 .css 的顶层 :root 并集，无豁免口子：`--log-*` 的浅色值定义在
    // design-tokens.css，其深色值在 theme.css，天然通过。
    const baseline = collectLightBaseline()
    const dark = darkOf()
    const system = systemOf()
    const problems: string[] = []
    for (const token of dark.keys()) {
      if (!baseline.has(token)) {
        problems.push(`${token} 只在 .dark 段定义、无 :root 浅色基线 → 浅色主题下该 token 无值`)
      }
    }
    for (const token of system.keys()) {
      if (!baseline.has(token)) {
        problems.push(`${token} 只在 system 段定义、无 :root 浅色基线 → 浅色主题下该 token 无值`)
      }
    }
    expect(problems, problems.join('\n')).toEqual([])
  })

  it(':root 的每个 var() 别名，其目标 token 在 .dark 与 system 段都被覆盖', () => {
    const light = lightOf()
    const dark = darkOf()
    const system = systemOf()
    const problems: string[] = []
    for (const [token, value] of light) {
      if (!isAlias(value)) continue
      const target = aliasTarget(value)
      if (!target) {
        problems.push(`${token} 的 var() 目标无法解析：${value}`)
        continue
      }
      // 目标必须在 :root 有字面量定义，否则别名在任何主题下都悬空
      const rootTarget = light.get(target)
      if (rootTarget === undefined) problems.push(`${token} → ${target}：目标未在 :root 定义（别名悬空）`)
      else if (isAlias(rootTarget)) problems.push(`${token} → ${target}：目标本身是别名，链路过深`)
      if (!dark.has(target)) problems.push(`${token} → ${target}：目标在 .dark 段未覆盖（深色下别名值不随主题变化）`)
      if (!system.has(target)) problems.push(`${token} → ${target}：目标在 system 段未覆盖（系统深色下别名值不随主题变化）`)
    }
    expect(problems, problems.join('\n')).toEqual([])
  })

  it('.dark 与 system 的 token 集合对称（无单边 token）', () => {
    const dark = darkOf()
    const system = systemOf()
    const problems: string[] = []
    // 反向：只在 system 定义的 token 在深色主题（.dark）下无值 → 两套深色不一致
    for (const token of system.keys()) {
      if (!dark.has(token)) problems.push(`${token} 只在 system 段定义、.dark 段缺失（切到深色主题时无值）`)
    }
    for (const token of dark.keys()) {
      if (!system.has(token)) problems.push(`${token} 只在 .dark 段定义、system 段缺失（系统深色下无值）`)
    }
    expect(problems, problems.join('\n')).toEqual([])
  })

  it('.dark 的字面量 token 在 system 段以同值重复（三段各自独立）', () => {
    const dark = darkOf()
    const system = systemOf()
    const problems: string[] = []
    for (const [token, value] of dark) {
      if (isAlias(value)) continue // 别名在 :root 定义一次即可随主题解析
      const systemValue = system.get(token)
      if (systemValue === undefined) problems.push(`${token} 在 system 段缺失：.dark=${value}`)
      else if (systemValue !== value) problems.push(`${token} 值不一致：.dark=${value} system=${systemValue}`)
    }
    expect(problems, problems.join('\n')).toEqual([])
  })

  // issue 验收明确点名的三个 token（是 body/侧栏/顶栏/卡片背景与文字的最终来源）
  const REQUIRED = ['--bg-base-default', '--color-background', '--color-foreground']

  it.each(REQUIRED)(':root 定义 %s', (token) => {
    expect(lightOf().get(token), `${token} 在 :root 段缺失`).toBeTruthy()
  })
})

// #1372：ADR 0062 新配色基线——品牌身份去色相化、涨跌色随主题、状态五族三段齐全。
// 三段对称等既有不变量由上面的用例守着；这里钉住新基线的具体取值，防止色值回退。
describe('#1372 新配色基线（ADR 0062）', () => {
  it('品牌身份去色相化：--bg-brand 浅 #0F1115 / 深 #F9FAFB，前景随底翻转', () => {
    const light = lightOf()
    const dark = darkOf()
    const system = systemOf()
    expect(light.get('--bg-brand')).toBe('#0F1115')
    expect(dark.get('--bg-brand')).toBe('#F9FAFB')
    expect(system.get('--bg-brand')).toBe('#F9FAFB')
    expect(light.get('--text-onbrand')).toBe('#FFFFFF')
    expect(dark.get('--text-onbrand')).toBe('#151517')
    expect(system.get('--text-onbrand')).toBe('#151517')
  })

  it('涨跌色随主题：浅升 #C3432E / 浅跌 #048145，深升 #ED6A53 / 深跌 #4AB071', () => {
    const light = lightOf()
    const dark = darkOf()
    const system = systemOf()
    expect(light.get('--color-rise')).toBe('#C3432E')
    expect(light.get('--color-fall')).toBe('#048145')
    expect(dark.get('--color-rise')).toBe('#ED6A53')
    expect(dark.get('--color-fall')).toBe('#4AB071')
    expect(system.get('--color-rise')).toBe('#ED6A53')
    expect(system.get('--color-fall')).toBe('#4AB071')
  })

  it('状态五族在三段主题里齐全（五个 -default 都存在）', () => {
    const segments: Array<[string, Map<string, string>]> = [
      ['light', lightOf()],
      ['dark', darkOf()],
      ['system', systemOf()],
    ]
    for (const [theme, tokens] of segments) {
      for (const family of ['success', 'alert', 'warning', 'error', 'primary']) {
        expect(
          tokens.get(`--status-${family}-default`),
          `${theme} 段缺 --status-${family}-default`,
        ).toBeTruthy()
      }
    }
  })
})
