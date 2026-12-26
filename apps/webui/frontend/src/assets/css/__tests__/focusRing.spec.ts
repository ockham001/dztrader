import { describe, it, expect } from 'vitest'
import { readFileSync, readdirSync, statSync } from 'node:fs'
import { dirname, join, extname } from 'node:path'
import { fileURLToPath } from 'node:url'
import postcss, { type Rule } from 'postcss'
import stylelint from 'stylelint'
import {
  SYSTEM_SELECTOR,
  parseCssFile,
  tokenDeclarationsOf,
} from '@/test-utils/cssTheme'
// 判定逻辑与 stylelint 插件 `dz/focus-ring` 共用同一份实现（#332 / AGENTS.md §三.1）。
// 曾经两边各写一份，连豁免注释的正则都不一致（插件取一个词、spec 取整行）。
import { focusRingExemption, killsFocusRing } from '@/test-utils/focusRingScan'

// #332：全站焦点环收敛。
//
// 复核 #324 的 22 条评审时推翻了「焦点环在浅色主题下不可见」这一前提 —— 全仓没有任何
// `outline-color` / `:focus-visible` 规则，UA 默认环在浅色（rgb(16,16,16)）与深色
// （rgb(238,238,238)）下都清晰可见。真正的缺口是另一件事：**10 处 `outline: none` 把
// UA 环关掉，只留 1px 近色描边**（`--border-neutral-l1` 12% 灰、`--border-neutral-l2` 18%
// 灰），键盘用户与低视力用户在这些控件上几乎看不到焦点位置。
//
// 本 spec 锁四件不变量：
//   1. token 化：焦点环颜色进 `theme.css` 三段（浅/深/system），宽度进 `design-tokens.css`。
//      宽度 ≥2px —— 1px 是 UA 环的尺寸，低于它就退回「近色描边」缺陷形态；
//   2. 唯一一套全站环：`:focus-visible` 的全局规则用同一对 token，不自造第二套颜色
//      （颜色对比度由 `tokenContrast.spec.ts` 的 CONTRAST_PAIRS 门禁，本文件不重复算）；
//   3. 三处自绘控件（勾选/单选/开关）的兄弟选择器环也用同一对 token —— 它们原先写
//      `outline: auto`（UA 环色随 `color` 走，`.ds-check__box` 是白色只是为了画勾，
//      才有了「焦点态 color: inherit」的补丁）；
//   4. 回归护栏：全仓不得再出现「没有替代环」的 `outline: none` / `outline: 0`。
//      唯一豁免必须带 `/* dz-focus-ring-ok: <理由> */` 注释，且本 spec 逐条 pin 住豁免集合
//      与豁免理由的成立条件（`.ds-input` 包裹层真的画环），否则豁免会变成永久的洞。
//
// 为什么 lint 护栏落在 stylelint 插件（而不是本文件里的文本扫描）：
// 本文件只能守「当前这批文件」，新增文件/新增 `outline: none` 要靠 `lint:css` 在 CI 里
// 全量拦。两者成对：本文件守口径与豁免清单，插件守覆盖率 —— 与本仓 token-literal 的
// 做法一致（插件 + `tokenLiteralScope.spec.ts` 自证）。

const SPEC_DIR = dirname(fileURLToPath(import.meta.url))
const CSS_DIR = join(SPEC_DIR, '..')
const SRC_ROOT = join(CSS_DIR, '..', '..')
const FRONTEND_ROOT = join(SRC_ROOT, '..')

const RING_COLOR = '--border-focus'
const RING_WIDTH = '--border-width-focus'
const RING_SHORTHAND = `var(${RING_WIDTH}) solid var(${RING_COLOR})`
/** 环在**外侧**（正 offset = --spacer-2 = 2px）。符号是硬约束，两个方向都真机验证过：
 *
 *  - 负 offset（内环）**不可接受**：环落在控件自己的填充色上。实测浅色 `.ds-btn--primary`
 *    （--bg-invert #262626）上 ink 环 1.18:1、深色同款 1.00:1（完全消失）、`.ds-btn--brand`
 *    2.66:1、浅色勾选态 .ds-check__box 2.66:1、深色勾选态开关 2.42:1。比本票要修的原始缺陷
 *    （1.16–1.57:1）还差。内环的唯一好处是躲开祖先裁切，不值得用这个代价换。
 *  - 正 offset（外环）的观测底是页面/卡片，实测 14.23–17.93:1（浅）/ 8.23–14.23:1（深）。
 *    唯一失败面是 `overflow` 祖先裁切，实测全站只有 99 个焦点位、96 个集中在
 *    `.sidebar-nav-scroll` 一个容器 —— 修那个容器的 padding（见 Sidebar.vue），
 *    而不是把全站环改成内环。
 *
 * 本 spec 曾按 +2px 写并通过全部单测，单测看不见布局裁切；也曾按 -2px 写并通过，
 * 单测看不见「环压在深色填充上」的对比度问题（那要算色值）。所以这里把符号钉死，
 * 并把「环的观测底」交给 tokenContrast 的 focus-ring-* 三条。 */
const RING_OFFSET = 'var(--spacer-2)'

/** 取规则体内某属性值（同名取最后一条，与 CSS 层叠一致） */
function decl(rule: Rule, prop: string): string | undefined {
  let value: string | undefined
  rule.walkDecls((d) => {
    if (d.prop.trim().toLowerCase() === prop) value = d.value.trim()
  })
  return value
}

/** 精确选择器匹配（逗号拆分后 trim 相等）的全部规则 */
function rulesWithSelector(root: ReturnType<typeof postcss.parse>, selector: string): Rule[] {
  const out: Rule[] = []
  root.walkRules((rule) => {
    if ((rule.selectors ?? []).map((s) => s.trim()).includes(selector)) out.push(rule)
  })
  return out
}

/** 递归收集 src 下指定后缀的文件（跳过 node_modules/dist/测试目录） */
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

const stylelintConfig = join(FRONTEND_ROOT, 'stylelint.config.mjs')

/** 用真实 stylelint 配置 lint 一段代码，返回 dz/focus-ring 的告警 */
async function focusWarnings(code: string, codeFilename: string) {
  const result = await stylelint.lint({
    code,
    codeFilename: join(FRONTEND_ROOT, codeFilename),
    configFile: stylelintConfig,
    configBasedir: FRONTEND_ROOT,
  })
  return (result.results[0]?.warnings ?? []).filter((w) => w.rule === 'dz/focus-ring')
}

// ── 1. token 三段 + 宽度 ─────────────────────────────────────────────────────
describe('#332 焦点环 token', () => {
  const themeRoot = parseCssFile(join(CSS_DIR, 'theme.css'))
  const light = tokenDeclarationsOf(themeRoot, ':root', false)
  const dark = tokenDeclarationsOf(themeRoot, '.dark', false)
  const system = tokenDeclarationsOf(themeRoot, SYSTEM_SELECTOR, true)

  it('颜色 token 在 :root / .dark / system 三段都有值，且深色两段一致', () => {
    // 值允许是 hex 字面量，也允许是 `var(--other-token)` 别名 —— 别名本身不会让主题失效，
    // 只要被引用的 token 自己也是三段定义的（下面单独校验）。曾把这里写成「必须是 hex」，
    // 理由是错的：别名指向的 token 若三段都定义，解析结果照样随主题翻转。
    const aliasOf = (v: string): string | null => {
      const m = /^var\((--[a-z0-9-]+)\)$/.exec(v.trim())
      return m ? m[1] : null
    }
    for (const [name, segment] of [
      ['浅色 :root', light],
      ['深色 .dark', dark],
      ['跟随系统 system', system],
    ] as const) {
      const value = segment.get(RING_COLOR)
      expect(value, `${RING_COLOR} 在 ${name} 段缺失`).toBeDefined()
      const raw = (value as string).trim()
      const alias = aliasOf(raw)
      if (alias === null) {
        expect(raw, `${RING_COLOR} 在 ${name} 段必须是 hex 或 var() 别名`).toMatch(/^#[0-9a-f]{6}$/i)
      } else {
        // 别名必须也是三段定义的，否则该主题下解析不出值（等同缺失）
        for (const [segName, seg] of [
          ['浅色 :root', light],
          ['深色 .dark', dark],
          ['跟随系统 system', system],
        ] as const) {
          expect(seg.get(alias), `${RING_COLOR} 别名指向的 ${alias} 在 ${segName} 段缺失`).toBeDefined()
        }
      }
    }
    // .dark 与 system 必须同值（themeTokens.spec 的三段对称在 token 层，这里 pin 语义：
    // 「显式深色」与「跟随系统深色」是同一个主题，不得画两种环）
    expect(system.get(RING_COLOR)).toBe(dark.get(RING_COLOR))
  })

  it('宽度 token 是 ≥2px 的定值（1px 等于 UA 环尺寸，达不到「明显可见」）', () => {
    const designRoot = parseCssFile(join(CSS_DIR, 'design-tokens.css'))
    const tokens = tokenDeclarationsOf(designRoot, ':root', false)
    const raw = tokens.get(RING_WIDTH)
    expect(raw, `${RING_WIDTH} 未在 design-tokens.css 的 :root 定义`).toBeDefined()
    const m = /^(\d+(?:\.\d+)?)px$/.exec(raw as string)
    expect(m, `${RING_WIDTH} 必须是 px 定值（当前 ${String(raw)}）`).not.toBeNull()
    expect(Number((m as RegExpExecArray)[1])).toBeGreaterThanOrEqual(2)
  })
})

// ── 2. 唯一一套全站环 ───────────────────────────────────────────────────────
describe('#332 全站 :focus-visible 环', () => {
  const cssFiles = collectFiles(SRC_ROOT, '.css')

  /** outline-offset 是否为「内缩」（负值），对 calc 的各种等价写法都成立。 */
  function isNegativeOffset(value: string): boolean {
    const v = value.replace(/\s+/g, '')
    if (/^-\d/.test(v)) return true // -2px
    // calc(-1 * X) / calc(X * -1) / calc(-X) / calc(0px - X)
    if (/^calc\(/.test(v)) {
      if (/\*-\(?-?\d/.test(v) || /-\(?var\(/.test(v) || /^calc\(-/.test(v)) {
        // 排除 calc(-1 * X) 之外还可能是 calc(2px - 1px) 这种正结果，但本仓 offset
        // 只会写成「负倍数」或「负字面量」，取保守判据：出现 `-1*` 或 `*-1` 或前导负号
        return /-1\*|\*-1|^calc\(-/.test(v)
      }
      return false
    }
    return false
  }

  it('内缩检测对等价写法不敏感（负倍数换一种写法也逃不掉）', () => {
    // 直接自测检测函数：这几种写法语义完全相同，任何一种漏检都会让上面的 pin 失效。
    const negatives = [
      'calc(-1 * var(--spacer-2))',
      'calc(var(--spacer-2) * -1)',
      '-2px',
      'calc(-2px)',
    ]
    for (const v of negatives) {
      expect(isNegativeOffset(v), `${v} 应判为内缩`).toBe(true)
    }
    const positives = ['var(--spacer-2)', '2px', '0px', 'calc(1 * var(--spacer-2))']
    for (const v of positives) {
      expect(isNegativeOffset(v), `${v} 不应判为内缩`).toBe(false)
    }
  })

  it('刻意内缩的环逐条列出（顶栏按钮 + 表格内容行），新增内缩会让本条红', () => {
    // 全站环在外侧；内缩是**例外**，必须逐条列出并可解释。两类共五处：
    // (1) 顶栏三处按钮（两枚图标按钮 + #1127 的 `.topbar__resource--svc` 服务徽章，共用选择器）：
    //     贴视口顶 / 在 `.topbar__resources` 的 overflow:hidden 里，外环被裁成开口框，真机上是
    //     开口的「[」形。内缩在这里无对比度代价（背景 transparent，环压在顶栏底色上；
    //     服务徽章另有 2px padding，环不压标签与图标）。
    // (2) 两张表的内容行（#556 委托行）：行在 table / 虚拟滚动容器的 overflow: hidden 里，
    //     外环同样被裁成开口框。行的底色是表格底色，环压在页面底上（14.23–17.93:1 浅 /
    //     8.23–14.23:1 深），因此内缩同样无对比度代价——与「深色填充控件」那条红线的区别正在于此。
    // 若有人给深色填充的控件也加内缩，本条会红 —— 那正是 1.18:1 那类问题的入口。
    const inset: string[] = []
    for (const file of [...cssFiles, ...collectFiles(SRC_ROOT, '.vue')]) {
      const blocks =
        extname(file) === '.vue'
          ? [...readFileSync(file, 'utf8').matchAll(/<style[^>]*>([\s\S]*?)<\/style>/g)].map((m) => m[1])
          : [readFileSync(file, 'utf8')]
      for (const css of blocks) {
        postcss.parse(css, { from: file }).walkRules((rule) => {
          if (!(rule.selectors ?? []).some((sel) => sel.includes(':focus-visible'))) return
          const off = decl(rule, 'outline-offset')
          // 检测「负 offset」，且对等价写法不敏感：`calc(-1 * X)` / `calc(X * -1)` /
          // `-2px` / `calc(0px - 2px)` 都算内缩。只看 `-1 *` 前缀会让语义相同的写法
          // 静默逃过 pin（复审实测该形态可绕过）。
          if (off && isNegativeOffset(off)) {
            inset.push(`${relPath(file)}: ${(rule.selectors ?? []).join(', ')}`)
          }
        })
      }
    }
    // 逐条精确 pin（含文件）：内缩是**例外**，必须逐条列出并可解释。
    // 用精确字符串而非 stringContaining，是为了让「新增一处内缩」和「挪动已有内缩」
    // 都必然失败——漏掉后者时，内缩可能被复制到深色填充的控件上而没人发现（那正是
    // 1.18:1 那类问题的入口）。
    //
    // 分三类，理由不同：
    // (a) **顶栏按钮**（两枚图标按钮 + #1127 三枚服务徽章按钮）：贴视口顶 / 在
    //     `.topbar__resources` 的 overflow:hidden 里，外环被裁成开口框；背景 transparent，
    //     内缩无对比度代价（服务徽章带 2px padding，环不压标签与图标）。
    // (b) **表格内容行**（#556 的两处委托行）：行本身是内容而非控件，外环会被表格/虚拟滚动
    //     容器的 `overflow: hidden` 裁成开口框。与 (a) 的关键差别是：行的背景是表格底色
    //     （--bg-card / --bg-base-default），环压在**页面底**上（实测 14.23–17.93:1 浅 /
    //     8.23–14.23:1 深），而不是压在深色填充控件上——所以内缩在这里同样没有对比度代价。
    //     若将来给深色填充的行内块加内缩，本条依然会红，那正是要拦的情形。
    // (c) **可调浮窗的缩放手柄**（#1174）：手柄贴在 `.ds-floating-window`（`overflow: hidden`）
    //     的右 / 下 / 右下边缘，外环会被浮窗圆角与溢出裁成开口框；手柄本身是透明辅助控件、
    //     背景是浮窗底色（--bg-elevated），内缩环压在底色上不遮文字，与 (a) 同理。
    //
    // 注：`.app-shell__main` 也内缩，但它不是「焦点环」规则——它只改 UA 环的 offset
    // （正文整块聚焦时免得把整页框起来），环的颜色/宽度仍走全站规则。它由
    // AppShellLandmarks.spec.ts 单独守着，不属本清单。
    expect(inset.sort()).toEqual([
      'assets/css/dashboard.css: .dashboard-panel .ds-table tbody tr[tabindex]:focus-visible',
      'assets/css/layout.css: .topbar__resource--svc:focus-visible',
      'assets/css/layout.css: .topbar__theme:focus-visible',
      'components/layout/Topbar.vue: .topbar__notify:focus-visible',
      'components/shared/FloatingWindow.vue: .ds-floating-window__resize-handle:focus-visible',
      'components/trading/OrdersTab.vue: .td-order:focus-visible',
    ])
  })

  it('全仓恰好一条全局 `:focus-visible` 环规则，且只消费焦点环 token', () => {
    const globalRules: Array<{ file: string; rule: Rule }> = []
    // 必须连 SFC 的 <style> 一起扫：`.vue` 里一条**非 scoped** 的裸 `:focus-visible`
    // 同样是第二套全站环，但只扫 `.css` 时它完全隐形（下面「内缩例外」那条已经扫 .vue，
    // 这里漏掉就是同一件事两套覆盖口径）。
    const scanned: Array<{ file: string; root: ReturnType<typeof postcss.parse> }> = [
      ...cssFiles.map((file) => ({ file, root: parseCssFile(file) })),
      ...collectFiles(SRC_ROOT, '.vue').flatMap((file) => {
        const blocks = [...readFileSync(file, 'utf8').matchAll(/<style[^>]*>([\s\S]*?)<\/style>/g)]
        return blocks.map((m) => ({ file, root: postcss.parse(m[1], { from: file }) }))
      }),
    ]
    for (const { file, root } of scanned) {
      root.walkRules((rule) => {
        // 精确等于 `:focus-visible`：带前缀选择器（.ds-select:focus-visible 等）是
        // **局部**环，不是全站基线；基线必须是一条能覆盖所有可聚焦元素的裸伪类。
        if ((rule.selectors ?? []).map((s) => s.trim()).includes(':focus-visible')) {
          globalRules.push({ file: relPath(file), rule })
        }
      })
    }
    expect(globalRules, '全站基线环必须恰好一条（多套环 = 两套实现并存）').toHaveLength(1)
    const { file, rule } = globalRules[0]
    expect(decl(rule, 'outline'), `${file} 的全站环必须用 ${RING_SHORTHAND}`).toBe(RING_SHORTHAND)
    expect(decl(rule, 'outline-offset'), `${file} 的全站环缺少 token 化的 offset`).toBe(RING_OFFSET)
  })

  it('offset 的像素值与环宽相等：环外侧恰好外扩 2×环宽，容器 padding 才有确定口径', () => {
    // offset 用 --spacer-2、宽度用 --border-width-focus，两者是**各自独立**的 token，
    // 没有任何机制保证它们同值。而「焦点环需要多少净空」= |offset| + 环宽，是容器 padding
    // 必须盖住的量（见 `.sidebar-nav-scroll` 的断言）。若有人把环宽从 2px 调大到 3px 而不动
    // offset，环外扩量从 4px 变 5px，侧栏容器的 padding 就悄悄不够了 —— 这一条把两者绑住，
    // 调任一个都会红，逼人同步复查 offset 与所有给环留净空的容器。
    const designRoot = parseCssFile(join(CSS_DIR, 'design-tokens.css'))
    const tokens = tokenDeclarationsOf(designRoot, ':root', false)
    const pxOf = (token: string): number | null => {
      const raw = tokens.get(token)
      if (!raw) return null
      const m = /^(\d+(?:\.\d+)?)px$/.exec(raw.trim())
      return m ? Number(m[1]) : null
    }
    const widthPx = pxOf(RING_WIDTH)
    expect(widthPx, `${RING_WIDTH} 解析不出 px`).not.toBeNull()
    const layoutRoot = parseCssFile(join(CSS_DIR, 'layout.css'))
    const globalRing = rulesWithSelector(layoutRoot, ':focus-visible')[0]
    const offToken = /var\((--[a-z0-9-]+)\)/.exec(decl(globalRing, 'outline-offset') as string)
    expect(offToken, '全局环的 offset 必须是 token').not.toBeNull()
    const offPx = pxOf((offToken as RegExpExecArray)[1])
    expect(offPx, `offset token ${(offToken as RegExpExecArray)[1]} 解析不出 px`).not.toBeNull()
    expect(offPx, 'offset 的 px 必须等于环宽（外扩量 = 2×环宽才可预期）').toBe(widthPx)
  })

  it('三处自绘控件的兄弟环也走同一对 token（不再是 UA 的 outline: auto）', () => {
    const root = parseCssFile(join(CSS_DIR, 'components.css'))
    const selectors = [
      '.ds-switch input:focus-visible + .ds-switch__track',
      '.ds-check input:focus-visible + .ds-check__box',
      '.ds-radio input:focus-visible + .ds-radio__dot',
    ]
    for (const selector of selectors) {
      const rules = rulesWithSelector(root, selector).filter((r) => decl(r, 'outline') !== undefined)
      expect(rules, `${selector} 缺少 outline 规则`).toHaveLength(1)
      expect(decl(rules[0], 'outline'), `${selector} 的环必须 token 化`).toBe(RING_SHORTHAND)
      expect(decl(rules[0], 'outline-offset'), `${selector} 的 offset 必须与全站一致`).toBe(RING_OFFSET)
      // 长写 outline-color 会让简写与长写的层叠关系难以推理，且容易与 token 漂移
      expect(decl(rules[0], 'outline-color'), `${selector} 不得改写成 outline-color`).toBeUndefined()
    }
  })
})

// ── 3. 「关掉焦点环」的回归护栏 ─────────────────────────────────────────────
interface KilledRing {
  file: string
  selector: string
  exempt: boolean
}

/** 收集 .vue 的 <style> 块（scoped 也可能藏 outline:none；不含 <style> 的 SFC 无样式可扫） */
function vueStyleBlocks(file: string): string[] {
  const text = readFileSync(file, 'utf8')
  return [...text.matchAll(/<style[^>]*>([\s\S]*?)<\/style>/g)].map((m) => m[1])
}

const scannedRoots: Array<{ file: string; root: ReturnType<typeof postcss.parse> }> = [
  ...collectFiles(SRC_ROOT, '.css').map((file) => ({ file, root: parseCssFile(file) })),
  ...collectFiles(SRC_ROOT, '.vue').flatMap((file) =>
    vueStyleBlocks(file).map((css) => ({
      file,
      root: postcss.parse(css, { from: file }),
    })),
  ),
]

const killedRings: KilledRing[] = []
for (const { file, root } of scannedRoots) {
  root.walkRules((rule) => {
    if (!killsFocusRing(rule)) return
    killedRings.push({
      file: relPath(file),
      selector: (rule.selectors ?? []).join(', '),
      exempt: focusRingExemption(rule) !== null,
    })
  })
}

describe('#332 不得再有关掉焦点环却没有替代的规则', () => {
  it('全仓每一处 outline:none/0 都带 `dz-focus-ring-ok` 书面理由', () => {
    const offenders = killedRings.filter((k) => !k.exempt)
    expect(
      offenders,
      `以下规则关掉了焦点指示却没有替代环，也没有书面理由：\n${offenders
        .map((k) => `  ${k.file}: ${k.selector}`)
        .join('\n')}\n` +
        '修法：删掉 outline:none 让全站 :focus-visible 环生效；若环由外层绘制，' +
        '在前一行写 /* dz-focus-ring-ok: <理由> */',
    ).toEqual([])
    // 采集健全性：当前 HEAD 至少命中已知的 .ds-input input 一处；一条都扫不到说明
    // 扫描逻辑写坏了（正则/遍历），下面的 pin 会变绿而实际零覆盖
    expect(killedRings.length, '没有扫到任何 outline:none，扫描逻辑已失效').toBeGreaterThan(0)
  })

  it('豁免集合被 pin 住：只剩 `.ds-input input` 一处（环画在包裹层）', () => {
    const exempt = killedRings.filter((k) => k.exempt).map((k) => `${k.file}: ${k.selector}`)
    expect(exempt).toEqual(['assets/css/components.css: .ds-input input'])
  })

  it('豁免不是洞：`.ds-input` 的包裹层真的画环（内层 input 被抑制才有意义）', () => {
    const root = parseCssFile(join(CSS_DIR, 'components.css'))
    const wrapper = rulesWithSelector(root, '.ds-input:focus-within')
    expect(wrapper, '.ds-input 缺少 :focus-within 规则').not.toHaveLength(0)
    const ringed = wrapper.filter((r) => decl(r, 'outline') !== undefined)
    expect(ringed, '.ds-input:focus-within 没有画环 → 内层 input 的 outline:none 变成无焦点指示').toHaveLength(1)
    expect(decl(ringed[0], 'outline')).toBe(RING_SHORTHAND)
    expect(decl(ringed[0], 'outline-offset')).toBe(RING_OFFSET)
  })

  it('外环的裁切源被堵住：`.sidebar-nav-scroll` 的 padding ≥ 环外扩量（offset + width）', () => {
    // 外环唯一的失败面是 overflow 祖先裁切。全站实测 99 个被裁焦点位里 96 个都在这个
    // 零 padding 的滚动容器里（侧栏导航 = 键盘主路径）。这里的断言把「padding 必须盖住
    // 环的外扩量」这层关系钉死：任何人把 offset / width 调大、或删掉这里补的 padding，
    // 侧栏导航的环就会重新被切掉，而其余单测全绿。
    const sidebarSrc = readFileSync(join(SRC_ROOT, 'components', 'layout', 'Sidebar.vue'), 'utf8')
    const styleBlocks = [...sidebarSrc.matchAll(/<style[^>]*>([\s\S]*?)<\/style>/g)].map((m) => m[1])
    expect(styleBlocks.length, 'Sidebar.vue 没有 <style> 块').toBeGreaterThan(0)
    const root = postcss.parse(styleBlocks.join('\n'), { from: 'Sidebar.vue' })
    const rules = rulesWithSelector(root, '.sidebar-nav-scroll')
    expect(rules.length, '.sidebar-nav-scroll 规则不存在').toBeGreaterThan(0)
    const padding = rules.map((r) => decl(r, 'padding')).filter(Boolean).pop()
    expect(padding, '.sidebar-nav-scroll 必须补 padding 给外环留空间').toBeDefined()
    // 解析 padding 的 token → px：本仓 spacer token 是固定 px，从 design-tokens.css 现读
    const designRoot = parseCssFile(join(CSS_DIR, 'design-tokens.css'))
    const tokens = tokenDeclarationsOf(designRoot, ':root', false)
    const tokenPx = (token: string): number | null => {
      const raw = tokens.get(token)
      if (!raw) return null
      const m = /^(\d+(?:\.\d+)?)px$/.exec(raw.trim())
      return m ? Number(m[1]) : null
    }
    const padMatch = /var\((--[a-z0-9-]+)\)/.exec(padding as string)
    expect(padMatch, 'padding 必须是 spacer token（禁止裸 px）').not.toBeNull()
    const padPx = tokenPx((padMatch as RegExpExecArray)[1])
    expect(padPx, `padding token ${(padMatch as RegExpExecArray)[1]} 解析不出 px`).not.toBeNull()
    // 环外扩量 = |offset| + width，两个都从 CSS 现读，不硬编码 4
    const layoutRoot = parseCssFile(join(CSS_DIR, 'layout.css'))
    const globalRing = rulesWithSelector(layoutRoot, ':focus-visible')[0]
    expect(globalRing, '全局 :focus-visible 规则不存在').toBeDefined()
    const widthToken = /var\((--[a-z0-9-]+)\)/.exec(decl(globalRing, 'outline') as string)
    const offToken = /var\((--[a-z0-9-]+)\)/.exec(decl(globalRing, 'outline-offset') as string)
    expect(widthToken).not.toBeNull()
    expect(offToken).not.toBeNull()
    const widthPx = tokenPx((widthToken as RegExpExecArray)[1])
    const offPx = tokenPx((offToken as RegExpExecArray)[1])
    expect(widthPx, '环宽度 token 解析不出 px').not.toBeNull()
    expect(offPx, 'offset token 解析不出 px').not.toBeNull()
    const overhang = Math.abs(offPx as number) + (widthPx as number)
    expect(
      padPx as number,
      `.sidebar-nav-scroll 的 padding (${String(padPx)}px) 必须 ≥ 环外扩量 (${overhang}px)，` +
        '否则侧栏导航的焦点环会被 overflow-y: auto 切掉',
    ).toBeGreaterThanOrEqual(overhang)
  })

  it('`.ds-input` 的两条环规则都在 @supports 里，且 `not` 降级分支不得缺失', () => {
    // 为什么单独锁降级分支：`:has()` 在 Firefox <121 / Safari <15.4 / Chrome <105 上不解析，
    // 那条规则会被浏览器**静默丢弃**（不报错、不降级）。`@supports not selector(:has(*))`
    // 分支是这些浏览器上唯一的环来源，删掉它等于在目标浏览器群里退回 #332 修之前的状态，
    // 而上面「包裹层真的画环」那条断言仍会绿（它只看规则在不在于文件里）。
    const root = parseCssFile(join(CSS_DIR, 'components.css'))
    const conditions: Array<{ params: string; selects: boolean }> = []
    root.walkAtRules('supports', (at) => {
      let selects = false
      at.walkRules((rule) => {
        if ((rule.selectors ?? []).some((s) => s.includes('.ds-input'))) selects = true
      })
      if (selects) conditions.push({ params: at.params, selects })
    })
    expect(conditions.length, '.ds-input 的环规则没有包在 @supports 里').toBeGreaterThanOrEqual(2)
    const params = conditions.map((c) => c.params.replace(/\s+/g, ' ').trim())
    expect(params, '缺少 :has() 支持的浏览器分支（not selector(:has(*))）').toContainEqual(
      expect.stringContaining('not selector(:has(*))'),
    )
    expect(params, '缺少 :has() 能力探测分支').toContainEqual(
      expect.stringMatching(/^selector\(:has\(\*\)\)$/),
    )
  })
})

// ── 4. lint 护栏自证（拦截 + 放行，成对；防恒真） ────────────────────────────
describe('dz/focus-ring 护栏本身（stylelint 插件）', () => {
  it('拦截：`.css` 里裸写 outline: none → 报出', async () => {
    const warnings = await focusWarnings(
      '.probe:focus { outline: none; }\n',
      'src/assets/css/__focus_probe.css',
    )
    expect(warnings).toHaveLength(1)
    expect(warnings[0].text).toContain('dz-focus-ring-ok')
  })

  it('拦截：`outline: 0` / `outline-style: none` 同样算关掉（不只是 none 字样）', async () => {
    const zero = await focusWarnings('.a { outline: 0; }\n', 'src/assets/css/__focus_probe2.css')
    expect(zero).toHaveLength(1)
    const style = await focusWarnings(
      '.b { outline-style: none; }\n',
      'src/assets/css/__focus_probe3.css',
    )
    expect(style).toHaveLength(1)
  })

  it('拦截：注释提到 outline:none 不算（注释是文档，不是声明）', async () => {
    const warnings = await focusWarnings(
      '/* 说明：以前这里写 outline: none 是错的 */\n.a { color: var(--text-default); }\n',
      'src/assets/css/__focus_probe4.css',
    )
    expect(warnings).toHaveLength(0)
  })

  it('放行：带 `dz-focus-ring-ok: 理由` 的显式豁免不报', async () => {
    const warnings = await focusWarnings(
      '/* dz-focus-ring-ok: 环画在 .wrapper:focus-within 上 */\n.inner { outline: none; }\n',
      'src/assets/css/__focus_probe5.css',
    )
    expect(warnings).toHaveLength(0)
  })

  it('拦截：空理由的豁免不放行（否则 `/* dz-focus-ring-ok: */` 变成万能通行证）', async () => {
    const warnings = await focusWarnings(
      '/* dz-focus-ring-ok: */\n.inner { outline: none; }\n',
      'src/assets/css/__focus_probe6.css',
    )
    expect(warnings).toHaveLength(1)
  })

  it('拦截：焦点选择器里把环画成透明（`outline: 2px solid transparent`）', async () => {
    // 肉眼看不见的环 = 没有环，但在属性名/取值上都「不是 none」，容易漏网。
    const sh = await focusWarnings(
      '.x:focus-visible { outline: 2px solid transparent; }\n',
      'src/assets/css/__focus_probe7.css',
    )
    expect(sh).toHaveLength(1)
    const color = await focusWarnings(
      '.y:focus { outline-color: transparent; }\n',
      'src/assets/css/__focus_probe8.css',
    )
    expect(color).toHaveLength(1)
  })

  it('放行：非焦点选择器的透明 outline 占位（forced-colors 兜底，不是焦点指示）', async () => {
    // MonitorView 的容量条/仪表：透明 outline 让元素在 forced-colors 下不消失，
    // 这些元素不可聚焦，透明 outline 与焦点指示无关，不得误报。
    const warnings = await focusWarnings(
      '/* 容量条：forced-colors 下背景被统一成 Canvas，靠透明 outline 占位 */\n' +
        '.meter { background: var(--status-success-default); outline: var(--border-width-default) solid transparent; }\n',
      'src/assets/css/__focus_probe9.css',
    )
    expect(warnings).toHaveLength(0)
  })

  it('覆盖 .vue：SFC 的 scoped 样式同样受管', async () => {
    const warnings = await focusWarnings(
      '<template><input class="x" /></template>\n<style scoped>\n.x:focus { outline: none; }\n</style>\n',
      'src/components/__focus_probe.vue',
    )
    expect(warnings).toHaveLength(1)
  })
})

// 反向自证（#309 恒真断言防范）：上面的「拦截」用例已经证明插件会红；这里证明
// **放行**用例不是恒绿 —— 把豁免注释去掉，同一段代码必须立刻变红。
describe('dz/focus-ring 自证：放行来自注释而不是规则失效', () => {
  it('同一段代码去掉豁免注释后变红', async () => {
    const code = '.inner { outline: none; }\n'
    expect(await focusWarnings(code, 'src/assets/css/__focus_probe7.css')).toHaveLength(1)
    const exempted = `/* dz-focus-ring-ok: 环由外层画 */\n${code}`
    expect(await focusWarnings(exempted, 'src/assets/css/__focus_probe7.css')).toHaveLength(0)
  })
})
