import { describe, it, expect } from 'vitest'
import { readFileSync, readdirSync, statSync } from 'node:fs'
import { dirname, join, extname } from 'node:path'
import { fileURLToPath } from 'node:url'
import postcss, { type Rule } from 'postcss'
import { SORT_HEADER_EXTRA_WIDTH } from '@/composables/useTableRowSort'

// #379：三个自绘表单控件的 <input> 曾用 `display: none` 隐藏，等于把控件连同无障碍树
// 一起摘掉 —— CDP 实测 `input.focus()` 后 activeElement 退回 BODY、`getClientRects()` 为 0、
// 整棵 AXTree 里没有 checkbox 角色节点。键盘与读屏用户完全无法操作开关与勾选框。
//
// 元素计数（按 class 词的 `<label>` 元素数：`v-for` 会在运行时展开成多个，故只作下限）：
//   `.ds-check` / `.ds-radio` 的 label 遍布各页面与共享组件（#1377 把原生复选框、手写开关
//   统一迁入共享族，调用点会比这里的历史计数更多）；
//   `.ds-switch` 模板只剩 `SyncSwitch.vue` 自身——所有开关调用点走组件（#1377 起
//   LogViewerTab 的手写副本已接入 SyncSwitch；toggleFamily.spec.ts 守手写归零）。
//
// 本 spec 锁五件不变量：
//   1. 三处 input 规则里不得再出现 `display: none`（以及 `visibility: hidden` 这类同样
//      摘掉无障碍节点的写法）—— 这是**回归**的唯一机器信号，改回去必须变红；
//   2. 隐藏形态是标准的 visually-hidden：1×1 + 绝对定位 + clip-path: inset(50%)，
//      控件仍在无障碍树里、仍可聚焦，人眼不可见且不占布局；
//   3. `.ds-check` / `.ds-radio` 是绝对定位 input 的包含块（`position: relative`），
//      否则 1×1 盒会挂到最近的 positioned 祖先上，可能撑出滚动条或布局偏移；
//   4. 焦点环画在**视觉控件**上（1×1 且被 clip 的 input 上画环等于没画），且**不依赖
//      `:has()`**——Vite 5 默认 target 到 firefox78，`:has()` 要 121+，本仓无 browserslist；
//   5. 第 4 条所依赖的 DOM 前提（视觉块是 input 的紧邻下一兄弟）在每个 `.vue` 调用点都成立。
//      这一条若失守，焦点环会**静默消失**而其余断言全绿。
//
// 断言全部锚定到「具体选择器的规则体」（同 MonitorViewTrend.spec 的 ruleBody 口径），
// 不写「文件里有没有 position: absolute」这类任何规则都满足的恒真断言。
// 反向自证见本票报告：把 `display: none` 加回去 / 删掉 `color: inherit` / 加一行注释提到
// `display: none`，对应的断言必须变红。

const SPEC_DIR = dirname(fileURLToPath(import.meta.url))
const CSS_DIR = join(SPEC_DIR, '..')
const COMPONENTS_CSS = join(CSS_DIR, 'components.css')
const SRC_ROOT = join(CSS_DIR, '..', '..')
const source = readFileSync(COMPONENTS_CSS, 'utf8')
const root = postcss.parse(source, { from: COMPONENTS_CSS })

/** 选择器列表中**精确包含**该选择器（按逗号拆分后 trim 相等）的全部规则。
 *
 *  必须精确相等而不是 `includes`：`.ds-switch input` 是 `.ds-switch input:checked + …`
 *  的子串，用子串匹配会拿错规则、断言的完全是另一条声明（恒真/假红两种都有）。
 *  同一选择器可能出现在多条规则里（基础规则 + 媒体查询覆盖 + 同选择器的补充声明），故返回全部。 */
function rulesWithSelector(selector: string): Rule[] {
  const out: Rule[] = []
  root.walkRules((rule) => {
    const selectors = (rule.selectors ?? []).map((s) => s.trim())
    if (selectors.includes(selector)) out.push(rule)
  })
  return out
}

/** 取规则体内某属性的值（同名声明取最后一条，与 CSS 层叠语义一致） */
function decl(rule: Rule, prop: string): string | undefined {
  let value: string | undefined
  rule.walkDecls((d) => {
    if (d.prop.trim().toLowerCase() === prop) value = d.value.trim()
  })
  return value
}

/** 某选择器的规则里，**声明了该属性**的那几条（同一选择器可能既有环规则又有 color 补充） */
function rulesDeclaring(selector: string, prop: string): Rule[] {
  return rulesWithSelector(selector).filter((rule) => decl(rule, prop) !== undefined)
}

/** 三处控件：隐藏规则选择器 / 视觉块（焦点环归属）/ 该视觉块 class 词 */
const CONTROLS = [
  { input: '.ds-check input', visual: '.ds-check__box', token: 'ds-check__box' },
  { input: '.ds-radio input', visual: '.ds-radio__dot', token: 'ds-radio__dot' },
  { input: '.ds-switch input', visual: '.ds-switch__track', token: 'ds-switch__track' },
] as const

const CONTAINER = ['position: absolute', 'overflow: hidden', 'clip-path: inset(50%)', 'white-space: nowrap', 'border: 0'] as const

describe('#379 隐藏控件：input 不得被 display: none 摘出无障碍树', () => {
  it('三处 input 的规则体都不含 display: none / visibility: hidden', () => {
    for (const { input } of CONTROLS) {
      const rules = rulesWithSelector(input)
      // 先确认规则存在，否则下面的循环零次迭代、断言恒真
      expect(rules.length, `${input} 规则不存在`).toBeGreaterThan(0)
      for (const rule of rules) {
        expect(decl(rule, 'display'), `${input} 又用了 display: none（会把控件摘出无障碍树）`).not.toBe('none')
        expect(decl(rule, 'visibility'), `${input} 不得用 visibility: hidden`).not.toBe('hidden')
      }
    }
  })

  it('变体选择器同样受管：任何 .ds-{check,radio,switch} 起始且含 input 的规则都不得 display: none', () => {
    // 上一条只覆盖**精确**三写法；`.ds-check input[type="checkbox"]`、`.ds-switch > input`
    // 这类变体会绕过它。按「选择器以 .ds-{check,radio,switch} 起始 + 含 input 词」的宽口径
    // 再扫一遍整份文件。
    //
    // 用 postcss AST 的 walkRules 而不是对原文跑正则：注释是独立的 Comment 节点，天然跳过。
    // 正则版本（审查实测）会被**注释里提到的** `.ds-switch input { display: none }` 假红 ——
    // 代码一个字没改，只加一行说明就红，那会让注释变成禁区。
    const offenders: string[] = []
    const scanned: string[] = []
    root.walkRules((rule) => {
      for (const raw of rule.selectors ?? []) {
        const selector = raw.trim()
        if (!/^\.ds-(?:check|radio|switch)\b/.test(selector)) continue
        if (!/\binput\b/.test(selector)) continue
        scanned.push(selector)
        if (decl(rule, 'display') === 'none' || decl(rule, 'visibility') === 'hidden') offenders.push(selector)
      }
    })
    // 扫描计数必须 >= 3：选择器写坏时会零匹配，`offenders` 恒为 []、本条退化成恒真。
    // 当前实测恰为 3（三处 input 共用一条规则）。
    expect(scanned.length, '没有扫到任何 input 规则，护栏已失效').toBeGreaterThanOrEqual(3)
    expect(offenders).toEqual([])
  })

  it('隐藏形态是标准 visually-hidden：1×1 绝对定位 + clip-path: inset(50%)', () => {
    for (const { input } of CONTROLS) {
      const hiding = rulesWithSelector(input).filter((rule) => decl(rule, 'clip-path') === 'inset(50%)')
      expect(hiding, `${input} 缺少 clip-path: inset(50%) 的 visually-hidden 规则`).toHaveLength(1)
      const rule = hiding[0]
      for (const pair of CONTAINER) {
        const [prop, value] = pair.split(': ') as [string, string]
        expect(decl(rule, prop), `${input} 的隐藏规则缺少 ${pair}`).toBe(value)
      }
      // 尺寸：当前取 --spacer-1（1px 的 hairline token）。这里**不锁写法**——将来把 1px 提成
      // 专用 token 或改写成别的 var() 都是进步，锁死字面量反而会拦住 token 化。
      // 真正的不变量是「是个 1px 量级的定值」：var() 形态无法在此求值，只校验形态合法。
      for (const prop of ['width', 'height'] as const) {
        const value = decl(rule, prop)
        expect(value, `${input} 的 ${prop} 缺失`).toBeDefined()
        expect(value, `${input} 的 ${prop} 必须是 1px 量级：px 字面量或 var() token`)
          .toMatch(/^(?:1px|var\(--[a-z0-9-]+\))$/)
        // 不能是 1×1 之外的值：那会让控件露出可见边缘
        expect(value, `${input} 的 ${prop} 不得是 auto/0/calc()`).not.toMatch(/^(?:auto|0)$|calc\(/)
      }
      // margin 必须为**负**同值，把 1×1 盒拉回元素原点，避免多出 1px 的布局占位
      expect(decl(rule, 'margin'), `${input} 的负 margin 缺失`).toMatch(/^calc\(-1 \* (?:1px|var\(--[a-z0-9-]+\))\)$/)
      expect(decl(rule, 'padding')).toBe('0')
    }
  })

  it('.ds-check / .ds-radio 是绝对定位 input 的包含块：基础规则带 position: relative', () => {
    for (const selector of ['.ds-check', '.ds-radio']) {
      const rules = rulesWithSelector(selector)
      expect(rules.length, `${selector} 规则不存在`).toBeGreaterThan(0)
      // 必须是**基础规则**（display: inline-flex 的那条）带 relative，而不是只在
      // @media (pointer: coarse) 的 min-height 覆盖里带 —— 后者在没有触摸设备时完全不生效
      const base = rules.filter((rule) => decl(rule, 'display') === 'inline-flex')
      expect(base, `${selector} 基础规则不存在`).toHaveLength(1)
      expect(decl(base[0], 'position'), `${selector} 缺少 position: relative（绝对定位 input 会飞到别的祖先上）`)
        .toBe('relative')
    }
  })
})

describe('#379 焦点环：画在视觉控件上，且 :has() 使用受控', () => {
  it('三处焦点环都走相邻兄弟选择器（Firefox 78 可用），并给出可见 outline', () => {
    for (const { input, visual } of CONTROLS) {
      const selector = `${input}:focus-visible + ${visual}`
      const rules = rulesDeclaring(selector, 'outline')
      expect(rules, `${selector} 缺少 outline 规则`).toHaveLength(1)
      // #332：这里只锁**结构**（环由相邻兄弟选择器 + outline 画出，Firefox 78 可用）
      // 与「已从 UA 的 `auto` 转向作者态环」。token 名、宽度、offset 的具体取值由
      // focusRing.spec.ts 的 RING_* 常量单点守 —— 两处都断言同一串值时，改法要改两遍，
      // 漏改一处还会给出互相矛盾的失败信息，所以这里只断言「不是 auto」。
      expect(decl(rules[0], 'outline'), `${selector} 的环必须从 UA auto 转为作者态环（#332）`).not.toBe(
        'auto',
      )
      expect(decl(rules[0], 'outline'), `${selector} 的环必须用 token`).toMatch(/var\(--[a-z0-9-]+\)/)
    }
  })

  it('焦点指示不得**只**依赖 :has()：唯一例外逐条列出，新增会让本条立刻红', () => {
    // 本仓无 browserslist，Vite 5 默认 target 到 firefox78，而 :has() 需要 121+。
    // 用 :has() 做焦点环 = 在老 Firefox 上焦点完全不可见，且**没有任何报错**。
    // （`:has(input:checked)` 用于选中态不在此限：那条降级后只是少个配色，控件仍可操作。）
    //
    // #332 的唯一例外：`.ds-input:has(input:focus-visible)` 的环画在**不可聚焦的包裹层**
    // 上，兄弟选择器够不到这层关系，所以用 :has + @supports 双写降级
    // （`@supports not selector(:has(*))` 里用 :focus-within，老浏览器仍画环）。
    // 该例外逐条列出，新增 :has 焦点规则会让本条立刻红。
    const ALLOWED_HAS_FOCUS = ['.ds-input:has(input:focus-visible)']
    const offenders: string[] = []
    let focusRules = 0
    root.walkRules((rule) => {
      for (const raw of rule.selectors ?? []) {
        const selector = raw.trim()
        if (!selector.includes(':focus-visible')) continue
        focusRules++
        if (selector.includes(':has(') && !ALLOWED_HAS_FOCUS.includes(selector)) {
          offenders.push(selector)
        }
      }
    })
    expect(focusRules, '没有任何 :focus-visible 规则，本段护栏已失效').toBeGreaterThanOrEqual(3)
    expect(offenders).toEqual([])
  })

  it('焦点环不自造第二套颜色：不写 outline-color / box-shadow', () => {
    // 写死颜色会与全站焦点环 token（--border-focus）打架，也会在某个主题下退化成
    // 不可见的近色描边。这条在 #332 落地后从「等 #332 定稿」变成永久不变量。
    for (const { input, visual } of CONTROLS) {
      const selector = `${input}:focus-visible + ${visual}`
      for (const rule of rulesWithSelector(selector)) {
        expect(decl(rule, 'outline-color'), `${selector} 不得写 outline-color`).toBeUndefined()
        expect(decl(rule, 'box-shadow'), `${selector} 不得用 box-shadow 代替 outline`).toBeUndefined()
      }
    }
  })

  it('.ds-check 的焦点态不再需要 color: inherit（环色与 color 解耦）', () => {
    // #379 的原始缺陷：UA 的 `outline: auto` 按 `color` 着色，而 .ds-check__box 为了画白勾
    // 把 color 定成了 --text-onbrand（#FFFFFF）→ 浅色主题下白底白环。
    // #332 把环改成显式 token（--border-focus）后，环色不再取决于 color，补丁可以删掉。
    // 本条锁「补丁不要回来」：回来意味着又出现了依赖 color 的环。
    // 断言**全部**匹配规则都不改 color，而不是只看第一条：只看第一条时，再追加一条
    // `color: inherit` 的规则会让本条依旧绿（层叠里它生效），"锁住补丁不要回来"就失效了。
    const selector = '.ds-check input:focus-visible + .ds-check__box'
    const checkColor = rulesWithSelector(selector).map((rule) => decl(rule, 'color')).filter(Boolean)
    expect(checkColor, `${selector} 不应再改 color（环色已与 color 解耦）`).toEqual([])
    // 单选圆点同理
    const radioColor = rulesWithSelector('.ds-radio input:focus-visible + .ds-radio__dot')
      .map((rule) => decl(rule, 'color'))
      .filter(Boolean)
    expect(radioColor, '.ds-radio__dot 不应改 color').toEqual([])
  })

  it('开关的环画在 __track 上，且该 track 焦点态是胶囊形（否则 36×20 的胶囊开关套一圈直角框）', () => {
    // `.ds-switch` 本身是 border-radius: var(--radius-full) 的胶囊，但兄弟选择器只能选中
    // input 的兄弟（= __track），而 track 自身没有圆角 —— UA 会画直角环。浏览器实测：
    // 不补这一行，环就是一个 34×18 的直角矩形（截图 379v2-switch-sibling-ring.png）。
    const selector = '.ds-switch input:focus-visible + .ds-switch__track'
    const rules = rulesWithSelector(selector)
    expect(rules.length, `${selector} 规则不存在（环 + 胶囊圆角是两条）`).toBeGreaterThanOrEqual(2)
    const radius = rules.map((rule) => decl(rule, 'border-radius')).filter(Boolean)
    expect(radius, `${selector} 缺少胶囊圆角（环会画成直角框）`).toEqual(['var(--radius-full)'])
    // 未聚焦时 track 不带圆角/outline：这两条只在画环时有意义，常驻会改变视觉
    const trackBase = rulesWithSelector('.ds-switch__track')
    expect(trackBase).toHaveLength(1)
    expect(decl(trackBase[0], 'border-radius')).toBeUndefined()
  })

  it('反向：未聚焦的视觉控件不带 clip-path / outline', () => {
    // 防「把 visually-hidden 的 clip-path 或焦点环误贴到可见控件上」——那会让开关/勾选框
    // 直接消失或常驻一圈环。这条同时证明上面的断言确实锚定在 input 的规则上。
    const switchBase = rulesWithSelector('.ds-switch').filter((rule) => decl(rule, 'display') === 'inline-flex')
    expect(switchBase).toHaveLength(1)
    expect(decl(switchBase[0], 'clip-path')).toBeUndefined()
    expect(decl(switchBase[0], 'outline')).toBeUndefined()
    // 开关是定宽定高的 36×20（px 或 token 都可）：不能是 1×1，也不能是 auto。
    // **不锁 `36px` 字面量**：把尺寸提成 token 是 dz/token-literal 鼓励的方向，锁字面量会拦它。
    for (const prop of ['width', 'height'] as const) {
      const value = decl(switchBase[0], prop)
      expect(value, `.ds-switch 的 ${prop} 缺失`).toBeDefined()
      expect(value, `.ds-switch 的 ${prop} 必须是 px 或 var() token`).toMatch(/^(?:\d+(?:\.\d+)?px|var\(--[a-z0-9-]+\))$/)
      expect(value, `.ds-switch 的 ${prop} 不得是 1×1 的隐藏尺寸`).not.toMatch(/^(?:1px|var\(--spacer-1\))$/)
    }
  })
})

// ── DOM 前提：焦点环的兄弟选择器依赖「视觉块是 input 的紧邻下一兄弟」 ──────────────
//
// 这一节守的是**静默失效**：有人把 `<span class="ds-check__box">` 挪到 input 前面、或中间插
// 一个 wrapper，兄弟选择器就一条都不命中，焦点环消失、无障碍树照旧健康、其余断言全绿。
// 扫描全部 `.vue`（不含 __tests__），对每个三处控件的 `<label>` 检查其内部结构。

/** 递归收集 src 下全部 .vue（跳过 node_modules/dist 与测试目录） */
function collectVueFiles(dir: string, out: string[] = []): string[] {
  for (const name of readdirSync(dir)) {
    if (name === 'node_modules' || name === 'dist' || name === '__tests__') continue
    const full = join(dir, name)
    if (statSync(full).isDirectory()) collectVueFiles(full, out)
    else if (extname(name) === '.vue') out.push(full)
  }
  return out
}

/** 从 `<` 位置起找到标签结束的 `>`，跳过引号内的内容。
 *  必须跳过引号：模板属性里有 `@change="(v: boolean) => …"` 这种含 `>` 的值。 */
function tagEnd(text: string, from: number): number {
  let quote: string | null = null
  for (let i = from; i < text.length; i++) {
    const ch = text[i]
    if (quote) {
      if (ch === quote) quote = null
    } else if (ch === '"' || ch === "'") {
      quote = ch
    } else if (ch === '>') {
      return i
    }
  }
  return -1
}

/** 取标签上的静态 class 属性值（`(?<![:\w.-])` 排除 `:class` / `class-foo`） */
function staticClass(tag: string): string | null {
  const match = /(?<![:\w.-])class="([^"]*)"/.exec(tag)
  return match ? match[1] : null
}

const CONTROL_LABEL_TOKENS = [
  { token: 'ds-check', visual: 'ds-check__box' },
  { token: 'ds-radio', visual: 'ds-radio__dot' },
  { token: 'ds-switch', visual: 'ds-switch__track' },
] as const

describe('#379 焦点环的 DOM 前提：视觉块是 input 的紧邻下一兄弟', () => {
  const vueFiles = collectVueFiles(SRC_ROOT)

  it('全部 .vue 的三处控件 label 都满足「input 在前、视觉块紧随其后」', () => {
    const violations: string[] = []
    let labels = 0
    for (const file of vueFiles) {
      const text = readFileSync(file, 'utf8')
      const rel = file.slice(SRC_ROOT.length + 1)
      for (const match of text.matchAll(/<label\b/g)) {
        const openEnd = tagEnd(text, match.index)
        if (openEnd < 0) continue
        const cls = staticClass(text.slice(match.index, openEnd + 1))
        if (!cls) continue
        const words = cls.split(/\s+/)
        const control = CONTROL_LABEL_TOKENS.find((c) => words.includes(c.token))
        if (!control) continue
        labels++
        const line = text.slice(0, match.index).split('\n').length

        // label 的第一个子元素必须是 <input
        const first = /<[a-zA-Z]/.exec(text.slice(openEnd + 1))
        if (!first || !text.slice(openEnd + 1 + first.index).startsWith('<input')) {
          violations.push(`${rel}:${line} 第一个子元素不是 <input>`)
          continue
        }
        const inputEnd = tagEnd(text, openEnd + 1 + first.index)
        if (inputEnd < 0) continue
        // input 之后的下一个元素必须是该控件的视觉块
        const next = /<[a-zA-Z]/.exec(text.slice(inputEnd + 1))
        if (!next) {
          violations.push(`${rel}:${line} input 之后没有视觉块`)
          continue
        }
        const nextStart = inputEnd + 1 + next.index
        const nextEnd = tagEnd(text, nextStart)
        const nextCls = staticClass(text.slice(nextStart, nextEnd + 1)) ?? ''
        if (!nextCls.split(/\s+/).includes(control.visual)) {
          violations.push(`${rel}:${line} input 的紧邻下一兄弟不是 .${control.visual}（实际 class="${nextCls}"）`)
        }
      }
    }
    // 扫描计数下限：`.ds-check` / `.ds-radio` 调用点（#1377 后含表格选择列、工作区隐藏文件
    // 开关等迁移项，数量只增）+ SyncSwitch.vue 自身的 `.ds-switch` label；实际数随调用点
    // 变动，这里只钉「扫描确实扫到了 label」的下限。数字变小时先确认是调用点被删了，
    // 而不是扫描逻辑写坏。
    expect(labels, '没有扫到任何控件 label，扫描逻辑已失效').toBeGreaterThanOrEqual(21)
    expect(violations).toEqual([])
  })
})

// #849：危险次级变体（danger-subtle）此前没有禁用态规则——按钮被 disabled 后仍是 pointer 光标 +
// error 色底，用户看到「一个看起来能点、点了没反应」的按钮。本票补齐禁用态，并用规则体文本钉住：
// 断言锚定到具体选择器的声明（不断言像素值），改回「无禁用规则」或把禁用态画成 error 色都会变红。
describe('#849 危险次级按钮（danger-subtle）的禁用态如实反映不可用', () => {
  const ENABLED = '.ds-btn--danger-subtle'
  const DISABLED = '.ds-btn--danger-subtle[disabled]'
  const DISABLED_HOVER = '.ds-btn--danger-subtle[disabled]:hover'

  it('禁用态规则存在：中性 token 降级 + not-allowed 光标', () => {
    const rules = rulesWithSelector(DISABLED)
    // 规则不存在时下面的 decl() 会读 undefined，先钉规则存在，避免断言恒真
    expect(rules.length, `缺少 ${DISABLED} 规则（禁用态会退回「pointer + error 色」的可点外观）`)
      .toBeGreaterThan(0)
    const rule = rules[rules.length - 1]
    expect(decl(rule, 'cursor')).toBe('not-allowed')
    expect(decl(rule, 'color')).toBe('var(--text-disabled)')
    expect(decl(rule, 'background')).toBe('var(--bg-base-secondary)')
    expect(decl(rule, 'border-color')).toBe('var(--border-neutral-l1)')
    // 禁用态不得再用 error 色系：那是「可执行的危险动作」的语义
    expect(decl(rule, 'color')).not.toContain('status-error')
    expect(decl(rule, 'background')).not.toContain('status-error')
  })

  it('禁用态的悬停与静止态一致（悬停不冒 error 底色，假装可点）', () => {
    const hover = rulesWithSelector(DISABLED_HOVER)
    expect(hover.length, `缺少 ${DISABLED_HOVER} 规则（悬停会回弹 error 底色）`).toBeGreaterThan(0)
    const rule = hover[hover.length - 1]
    expect(decl(rule, 'background')).toBe('var(--bg-base-secondary)')
    expect(decl(rule, 'color')).toBe('var(--text-disabled)')
  })

  it('可点态不受影响：仍是 error 色系，且未声明禁用光标', () => {
    const rules = rulesWithSelector(ENABLED)
    expect(rules.length, `缺少 ${ENABLED} 规则`).toBeGreaterThan(0)
    // 该选择器在 components.css 里有多条规则（按钮族基础块 + 后续补充块），
    // 取声明 background 的最后一条，与 CSS 层叠语义一致
    const declaring = rules.filter((rule) => decl(rule, 'background') !== undefined)
    expect(declaring.length).toBeGreaterThan(0)
    expect(decl(declaring[declaring.length - 1], 'background')).toBe('var(--status-error-surface-l1)')
    for (const rule of rules) expect(decl(rule, 'cursor')).toBeUndefined()
  })
})

// #850：卡片内整组开关需要 sm 变体（标准 36×20 偏大），并把开关补进既有触摸目标清单
// （`@media (pointer: coarse)` 里已有 checkbox/radio，唯独缺开关——这是既有缺口）。
// 断言仍锚定「具体选择器的规则体」：改回无 sm 规则、sm 尺寸不小于标准、或把命中区
// 缩回 36×20 都会变红。不断言具体像素值，只断言相对关系与清单内的 44×44 事实。
describe('#850 开关：sm 变体与触摸目标', () => {
  function baseSwitchRule(): Rule {
    const base = rulesWithSelector('.ds-switch').filter((rule) => decl(rule, 'display') === 'inline-flex')
    expect(base, '缺少 .ds-switch 基础规则').toHaveLength(1)
    return base[0]
  }

  it('sm 变体规则存在，宽高都小于标准尺寸（尺寸由 sm 规则覆盖，不改基础规则）', () => {
    const base = baseSwitchRule()
    const smRules = rulesWithSelector('.ds-switch--sm')
    expect(smRules.length, '缺少 .ds-switch--sm 规则').toBeGreaterThan(0)
    const sm = smRules[smRules.length - 1]
    for (const prop of ['width', 'height'] as const) {
      const smValue = decl(sm, prop)
      const baseValue = decl(base, prop)
      expect(smValue, `.ds-switch--sm 的 ${prop} 缺失`).toBeDefined()
      expect(baseValue, `.ds-switch 的 ${prop} 缺失`).toBeDefined()
      expect(parseFloat(smValue!), `.ds-switch--sm 的 ${prop} 必须小于标准尺寸`)
        .toBeLessThan(parseFloat(baseValue!))
    }
  })

  it('sm 变体的滑块与勾选位移同步收窄（否则滑块会溢出 28px 轨道）', () => {
    const thumbRules = rulesWithSelector('.ds-switch--sm .ds-switch__thumb')
      .filter((rule) => decl(rule, 'width') !== undefined)
    expect(thumbRules.length, '缺少 .ds-switch--sm .ds-switch__thumb 尺寸规则').toBeGreaterThan(0)
    // 标准滑块 16px、勾选位移 17px；sm 必须两个方向都更小，否则勾选态会出界
    expect(parseFloat(decl(thumbRules[thumbRules.length - 1], 'width')!)).toBeLessThan(16)
    expect(parseFloat(decl(thumbRules[thumbRules.length - 1], 'height')!)).toBeLessThan(16)
    const checked = rulesWithSelector('.ds-switch--sm:has(input:checked) .ds-switch__thumb')
    expect(checked.length, '缺少 sm 勾选态位移规则').toBeGreaterThan(0)
    expect(parseFloat(decl(checked[checked.length - 1], 'left')!)).toBeLessThan(17)
  })

  it('触摸目标清单：pointer: coarse 下用 44×44 命中区，且不把胶囊本体拉变形', () => {
    const coarseRules: Rule[] = []
    root.walkAtRules('media', (at) => {
      if (/pointer:\s*coarse/.test(at.params)) {
        at.walkRules((rule) => {
          coarseRules.push(rule)
        })
      }
    })
    expect(coarseRules.length, '@media (pointer: coarse) 块不存在').toBeGreaterThan(0)

    const hit = coarseRules.find((rule) =>
      (rule.selectors ?? []).some((s) => s.trim() === '.ds-switch::after'))
    expect(hit, '触摸目标清单缺少 .ds-switch::after 命中区规则（开关只有 36×20）').toBeDefined()
    expect(decl(hit!, 'content')).toBe("''")
    expect(decl(hit!, 'width')).toBe('44px')
    expect(decl(hit!, 'height')).toBe('44px')
    // 光有 44×44 的声明不够：伪元素必须是绝对定位并居中覆盖在胶囊上，否则它退回行内盒、
    // 实际命中区塌陷（宽度 44 也撑不出可点区域），而 44px 断言仍绿。
    expect(decl(hit!, 'position')).toBe('absolute')
    expect(decl(hit!, 'top')).toBe('50%')
    expect(decl(hit!, 'left')).toBe('50%')
    expect(decl(hit!, 'transform')).toBe('translate(-50%, -50%)')

    // 命中区靠透明伪元素扩张；若直接给 .ds-switch（含 --sm 变体）加宽/高/min-*，
    // 胶囊会被拉成竖椭圆（.ds-switch::after 自身除外——它就是命中区）。
    const distorted = coarseRules.filter((rule) =>
      (rule.selectors ?? []).some((s) => {
        const sel = s.trim()
        return sel.startsWith('.ds-switch') && !sel.includes('::after')
      })
      && ['width', 'height', 'min-width', 'min-height'].some((prop) => decl(rule, prop) !== undefined))
    expect(distorted, 'coarse 下直接改 .ds-switch 宽高会把胶囊拉变形，应扩伪元素命中区').toEqual([])
  })
})

describe('#1369 共享列头排序按钮：指示器预留宽与仪表盘表头测量同源', () => {
  const tokens = readFileSync(join(CSS_DIR, 'design-tokens.css'), 'utf8')

  it('.ds-sort-header 右内边距用 --spacer-10（12px），与 SORT_HEADER_EXTRA_WIDTH 同值', () => {
    // 仪表盘引擎默认宽 = max(表头宽 + extraHeaderWidth, 值) + 24；按钮 min-content =
    // 表头宽 + 按钮右内边距 + th 水平内边距 24。三者不同源时浏览器会撑宽表头
    // （实证 #1369 布局探针：按钮右内边距 18 → 渲染宽比声明宽多 6px，冻结偏移错位）。
    const rules = rulesWithSelector('.ds-sort-header')
    expect(rules.length, '缺少 .ds-sort-header 规则').toBeGreaterThan(0)
    const header = rules[rules.length - 1]
    expect(decl(header, 'padding')).toBe('0 var(--spacer-10) 0 0')
    expect(decl(header, 'width')).toBe('100%')
    // token 真值 = 12px（不是按名字猜的 10px），与 composable 的常量一致
    const spacer = /--spacer-10:\s*([^;]+);/.exec(tokens)
    expect(spacer?.[1].trim(), 'design-tokens.css 缺少 --spacer-10').toBe('12px')
    // 动态 import 常量做交叉校验：CSS 右内边距 == 仪表盘 extraHeaderWidth（单位 px）
    expect(SORT_HEADER_EXTRA_WIDTH).toBe(12)
  })

  it('指示器绝对定位在按钮右缘（不参与文本宽），且不是 18px 的 --spacer-16', () => {
    const indicator = rulesWithSelector('.ds-sort-header__indicator')
    expect(indicator.length, '缺少 .ds-sort-header__indicator 规则').toBeGreaterThan(0)
    const rule = indicator[indicator.length - 1]
    expect(decl(rule, 'position')).toBe('absolute')
    expect(decl(rule, 'right')).toBe('0')
    // 防回归：按钮右内边距不得改回 --spacer-16（18px）
    for (const r of rulesWithSelector('.ds-sort-header')) {
      expect(decl(r, 'padding') ?? '').not.toContain('--spacer-16')
    }
  })
})

// #1372：控件选中态统一中性墨色（ADR 0062 决策 1 + spec #1366）——开关打开态不再用成功绿，
// 勾选/单选/滑块一律消费 --bg-brand（#1372 起为中性墨色）。断言仍锚定具体选择器的规则体：
// 开关底色改回 status-success、或滑块/勾选态退回其他色 token，都会变红。
describe('#1372 控件选中态中性墨色', () => {
  const BRAND = 'var(--bg-brand)'

  it('开关选中态底色与边框都是 --bg-brand，且不再消费 --status-success-default', () => {
    const selector = '.ds-switch:has(input:checked)'
    const rules = rulesDeclaring(selector, 'background')
    expect(rules.length, `缺少 ${selector} 规则`).toBeGreaterThan(0)
    const rule = rules[rules.length - 1]
    expect(decl(rule, 'background')).toBe(BRAND)
    expect(decl(rule, 'border-color')).toBe(BRAND)
    // 全文件口径：任何 .ds-switch 且含 :checked 的规则都不得再引用成功绿（防止另加一条覆盖）
    const offenders: string[] = []
    let checkedSwitchRules = 0
    root.walkRules((r) => {
      for (const raw of r.selectors ?? []) {
        const sel = raw.trim()
        if (!/^\.ds-switch\b/.test(sel) || !sel.includes(':checked')) continue
        checkedSwitchRules++
        r.walkDecls((d) => {
          if (d.value.includes('--status-success-default')) offenders.push(`${sel} { ${d.prop}: ${d.value} }`)
        })
      }
    })
    expect(checkedSwitchRules, '没有扫到任何 .ds-switch 选中态规则，扫描逻辑已失效').toBeGreaterThan(0)
    expect(offenders).toEqual([])
  })

  it('开关滑块：基础态 --special-white，选中态 --bg-base-default', () => {
    const base = rulesWithSelector('.ds-switch__thumb').filter((r) => decl(r, 'background') !== undefined)
    expect(base.length, '缺少 .ds-switch__thumb 基础规则').toBeGreaterThan(0)
    expect(decl(base[base.length - 1], 'background')).toBe('var(--special-white)')
    const checkedSel = '.ds-switch:has(input:checked) .ds-switch__thumb'
    const checked = rulesWithSelector(checkedSel).filter((r) => decl(r, 'background') !== undefined)
    expect(checked.length, `缺少 ${checkedSel} 规则`).toBeGreaterThan(0)
    expect(decl(checked[checked.length - 1], 'background')).toBe('var(--bg-base-default)')
  })

  it('checkbox 选中与半选态底色/边框都是 --bg-brand', () => {
    for (const selector of [
      '.ds-check input:checked + .ds-check__box',
      '.ds-check input:indeterminate + .ds-check__box',
    ]) {
      const rules = rulesDeclaring(selector, 'background')
      expect(rules.length, `${selector} 规则不存在`).toBeGreaterThan(0)
      const rule = rules[rules.length - 1]
      expect(decl(rule, 'background'), `${selector} 的 background`).toBe(BRAND)
      expect(decl(rule, 'border-color'), `${selector} 的 border-color`).toBe(BRAND)
    }
  })

  it('radio 选中态：外圈边框与内点都是 --bg-brand', () => {
    const checkedSel = '.ds-radio input:checked + .ds-radio__dot'
    const checked = rulesWithSelector(checkedSel).filter((r) => decl(r, 'border-color') !== undefined)
    expect(checked.length, `缺少 ${checkedSel} 规则`).toBeGreaterThan(0)
    expect(decl(checked[checked.length - 1], 'border-color')).toBe(BRAND)
    const dot = rulesWithSelector('.ds-radio__dot::after').filter((r) => decl(r, 'background') !== undefined)
    expect(dot.length, '缺少 .ds-radio__dot::after 规则').toBeGreaterThan(0)
    expect(decl(dot[dot.length - 1], 'background')).toBe(BRAND)
  })

  it('slider 进度与滑块（webkit / moz）都消费 --bg-brand', () => {
    for (const selector of [
      '.ds-slider--progress::-moz-range-progress',
      '.ds-slider::-webkit-slider-thumb',
      '.ds-slider::-moz-range-thumb',
    ]) {
      const rules = rulesDeclaring(selector, 'background')
      expect(rules.length, `${selector} 规则不存在`).toBeGreaterThan(0)
      expect(decl(rules[rules.length - 1], 'background'), `${selector} 的 background`).toBe(BRAND)
    }
  })

  it('components/layout/dashboard 三个组件样式文件不再残留旧品牌紫', () => {
    for (const name of ['components.css', 'layout.css', 'dashboard.css']) {
      const css = readFileSync(join(CSS_DIR, name), 'utf8')
      expect(css, `${name} 仍含旧品牌紫（#1372 已去色相化）`).not.toMatch(/#(?:5B4FEE|4238D0|4B3FE3)\b/i)
    }
  })
})
