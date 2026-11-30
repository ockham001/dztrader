// `scripts/focus-ring-scan.mjs` 的 TS 转发层（#332）。
//
// 为什么需要这一层：判定逻辑必须与 stylelint 插件 `dz/focus-ring` 共用同一份实现
// （插件是 .mjs，只能 import JS），而 vitest spec 是 TS，直接用相对路径 import .mjs
// 会因 moduleResolution + 无类型声明报 TS2307。这里做一次带类型的转发。
//
// 共用而不是各写一份的理由见 AGENTS.md §三.1，以及 focus-ring-scan.mjs 的头注释
// （两份拷贝曾对豁免注释给出不同正则）。
export {
  FOCUS_EXEMPT_PATTERN,
  focusRingExemption,
  killsFocusRing,
} from '../../scripts/focus-ring-scan.mjs'
