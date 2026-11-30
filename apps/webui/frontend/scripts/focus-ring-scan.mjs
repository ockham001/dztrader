// 「关掉键盘焦点环」的判定逻辑（#332）—— stylelint 插件与单测的**同一份**实现。
//
// 为什么必须共用（AGENTS.md §三.1「同一能力不允许两套实现并存」）：
//   `dz/focus-ring` 规则（stylelint-plugin-tokens.mjs）与 focusRing.spec.ts 都要回答
//   「这条规则是不是把焦点指示关了」。两份拷贝必然漂移——实现漂移过一次：插件侧豁免正则
//   写成 `/dz-focus-ring-ok:\s*(\S[^\r\n]*)/`（理由里含空白就只取到第一个词），spec 侧写成
//   `/dz-focus-ring-ok:\s*(.+)/`（取整行）。两边对同一条注释给出不同结论时，会出现
//   「stylelint 放行但 spec 红」或反过来的假绿/假红。判定只有一处，本文件。
//
// 用法：
//   - 插件：`import { killsFocusRing, focusRingExemption } from './scripts/focus-ring-scan.mjs'`
//   - 单测：经 `src/test-utils/focusRingScan.ts` 转发（.mjs 无类型，TS 侧需要 .d.mts 配对）
//
// postcss 依赖：本文件**不** import postcss，只接收调用方已解析好的 AST 节点（rule）。
// 理由：postcss 在插件里是 stylelint 传递进来的同一份实例，单测里是自有依赖；硬编码一份
// import 会让两处拿到不同实例，某些节点类型判断会失效。

/**
 * 规则是否关掉了焦点指示。
 *
 * 判据按**值**判，不按属性名：`outline: none` 与 `outline: 0` 都是合法 CSS 取值，
 * 而 `outline: 2px solid transparent` 同样是「画了但看不见」——它也拦（否则一个
 * 肉眼不可见的环能静默通过两道防线；本仓确有 forcedColors.spec 之外没人盯这类写法）。
 * 注意 `outline: none` 恰好是浏览器默认值，所以「写了这行」本身就是显式表态。
 *
 * @param {import('postcss').Rule} rule postcss 规则节点
 * @returns {boolean}
 */
/**
 * 这条规则的选择器是否**声称**自己在管焦点态。
 * 只有这类规则里出现透明 outline 才算「把焦点环画成看不见」；装饰性元素的
 * 透明 outline 占位（forced-colors 兜底）不在此列。
 */
function claimsFocus(rule) {
  return (rule.selectors ?? []).some((sel) => /:focus(?:-visible|-within)?\b/.test(sel))
}

export function killsFocusRing(rule) {
  let killed = false
  rule.walkDecls((decl) => {
    const prop = decl.prop.trim().toLowerCase()
    const value = decl.value.trim().toLowerCase()
    if (prop === 'outline') {
      // `none` / `0` / `0 solid transparent` 开头即「不画」；`(?![.\d])` 防 `0.5px` 误判
      if (/^(?:none|0)(?![.\d])/.test(value)) killed = true
      else if (/\b(?:none|hidden)\b/.test(value)) killed = true
      // `transparent`：只在这条规则**本身就声称是焦点样式**时才拦。
      // 理由：本仓有一类正当用法 —— MonitorView 的容量条/仪表用透明 outline 在
      // forced-colors（Windows 高对比度）下占位，否则背景被系统统一成 Canvas 后元素整个
      // 消失。那些元素**根本不可聚焦**，透明 outline 在那里从来不是焦点指示。
      // 而「选择器里写了 :focus / :focus-visible 却把环画成透明」是纯粹的焦点缺陷，
      // 没有正当场景。这样既不放过真正的漏洞，也不误伤装饰性占位。
      else if (/\btransparent\b/.test(value) && claimsFocus(rule)) killed = true
    } else if (prop === 'outline-style') {
      if (/^(?:none|hidden)$/.test(value)) killed = true
    } else if (prop === 'outline-width') {
      if (/^0(?:px)?$/.test(value)) killed = true
    } else if (prop === 'outline-color') {
      // 长写成 transparent 同样是「看不见的环」；`currentColor` 不算（可能可见）。
      // 同样的 forced-colors 兜底豁免。
      if (/^transparent$/i.test(value) && claimsFocus(rule)) killed = true
    }
  })
  return killed
}

/**
 * 豁免注释的正则。**唯一一份**——插件与 spec 共用本文件的判定函数，正则不外露，
 * 免得调用方各自拿正则做二次解析而重新分叉（这正是本文件被抽出来的原因）。
 */
const FOCUS_EXEMPT_PATTERN = /dz-focus-ring-ok:\s*(\S[^\r\n]*)/

/**
 * 取规则的书面豁免理由。
 *
 * 豁免只认**紧邻**的注释：沿 `rule.prev()` 连续走注释节点，遇到任何非注释节点
 * （下一条规则、at-rule、甚至空声明）即停。这样不给「几十行之外的注释」误发豁免——
 * 一个注释解释了 A 规则，不该顺手放过紧接其后的 B 规则。
 *
 * 同时也接受**规则体内**的注释（有些写法把说明写在规则里）。
 *
 * 理由必须非空：标记后面什么都不写不算豁免，否则「豁免」会退化成「随便写个标记」。
 *
 * @param {import('postcss').Rule} rule postcss 规则节点
 * @returns {string | null} 理由（已 trim），无豁免时 null
 */
export function focusRingExemption(rule) {
  const texts = []
  for (let node = rule.prev(); node && node.type === 'comment'; node = node.prev()) {
    texts.push(node.text)
  }
  rule.walkComments((comment) => {
    texts.push(comment.text)
  })
  for (const text of texts) {
    const m = FOCUS_EXEMPT_PATTERN.exec(text)
    if (m) {
      const reason = m[1].trim()
      if (reason) return reason
    }
  }
  return null
}
