// `scripts/focus-ring-scan.mjs` 的类型声明（#332）。
//
// 为什么声明与实现分离：见 inline-style-scan.d.mts 的同类说明——实现必须是纯 JS
// （stylelint 插件以 Node ESM 直接 import），测试侧是 TS 需要类型。
// 文件名用 `.d.mts` 与 `.mjs` 配对，TS 的 moduleResolution: bundler 会自动取用。

import type { Rule } from 'postcss'

/** 规则是否关掉了焦点指示（`outline: none/0`、`outline-style: none`、`outline-width: 0`）。 */
export function killsFocusRing(rule: Rule): boolean

/** 豁免注释的正则（插件与 spec 共用这一份，不各写一遍）。 */
export const FOCUS_EXEMPT_PATTERN: RegExp

/**
 * 取规则的书面豁免理由，形如 `dz-focus-ring-ok: <环画在哪>`。
 * 只认紧邻的前置注释链与规则体内注释；理由为空返回 null。
 */
export function focusRingExemption(rule: Rule): string | null
