/**
 * CodeMirror 6 GitHub Light/Dark 语法高亮与选区主题（#1373，spec #1366 问题 3）。
 *
 * 调色板与 Lezer tag 表对齐 DSH 代码查看器的 GitHub Light Default / GitHub Dark Default
 * （`primer/github-vscode-theme`，MIT）；浅/深两套 HighlightStyle 结构对称、互不复用硬编码色。
 * `githubHighlightTheme` 以非 fallback 的 syntaxHighlighting 覆盖 basicSetup 的默认 fallback；
 * 应用主题由 `isAppDarkTheme` / `observeAppDarkTheme` 依据 html.dark / html.light 与
 * prefers-color-scheme 判定并观察变化。选区层主题消费 theme.css 的
 * --selection-bg / --selection-fg（本模块只引用 var()）。
 */
import { EditorView } from '@codemirror/view'
import { HighlightStyle, syntaxHighlighting } from '@codemirror/language'
import type { Extension } from '@codemirror/state'
import { tags } from '@lezer/highlight'

export interface GithubPalette {
  readonly foreground: string
  readonly keyword: string
  readonly entity: string
  readonly constant: string
  readonly string: string
  readonly variable: string
  readonly tag: string
  readonly comment: string
  readonly invalid: string
}

export const GITHUB_LIGHT_PALETTE: Readonly<GithubPalette> = {
  foreground: '#1f2328',
  keyword: '#cf222e',
  entity: '#8250df',
  constant: '#0550ae',
  string: '#0a3069',
  variable: '#953800',
  tag: '#116329',
  comment: '#6e7781',
  invalid: '#82071e',
}

export const GITHUB_DARK_PALETTE: Readonly<GithubPalette> = {
  foreground: '#e6edf3',
  keyword: '#ff7b72',
  entity: '#d2a8ff',
  constant: '#79c0ff',
  string: '#a5d6ff',
  variable: '#ffa657',
  tag: '#7ee787',
  comment: '#8b949e',
  invalid: '#ffa198',
}

/**
 * Paired GitHub Light Default / GitHub Dark Default syntax highlight rules, sharing one Lezer
 * tag table (same as DSH's `defineGithubHighlightStyle`) so light and dark stay structurally
 * symmetric across all bundled grammars.
 */
function defineGithubHighlightStyle(palette: GithubPalette): HighlightStyle {
  return HighlightStyle.define([
    { tag: [tags.keyword, tags.operator, tags.operatorKeyword, tags.modifier], color: palette.keyword },
    {
      tag: [
        tags.function(tags.variableName), tags.function(tags.definition(tags.variableName)),
        tags.function(tags.propertyName), tags.function(tags.definition(tags.propertyName)), tags.labelName,
      ],
      color: palette.entity,
    },
    {
      tag: [
        tags.number, tags.bool, tags.atom, tags.null, tags.self, tags.propertyName,
        tags.definition(tags.propertyName), tags.color, tags.constant(tags.name),
        tags.constant(tags.definition(tags.variableName)), tags.standard(tags.name),
        tags.special(tags.variableName),
      ],
      color: palette.constant,
    },
    { tag: tags.heading, fontWeight: 'bold', color: palette.constant },
    {
      tag: [tags.string, tags.regexp, tags.special(tags.string), tags.processingInstruction, tags.url],
      color: palette.string,
    },
    { tag: tags.link, color: palette.string, textDecoration: 'underline' },
    {
      tag: [
        tags.typeName, tags.className, tags.namespace, tags.macroName, tags.annotation,
        tags.definition(tags.variableName), tags.definition(tags.typeName), tags.changed,
      ],
      color: palette.variable,
    },
    { tag: [tags.tagName, tags.escape, tags.quote, tags.inserted], color: palette.tag },
    { tag: [tags.comment, tags.meta], color: palette.comment },
    { tag: [tags.invalid, tags.deleted], color: palette.invalid },
    { tag: [tags.variableName, tags.name, tags.character, tags.separator], color: palette.foreground },
    { tag: tags.strong, fontWeight: 'bold' },
    { tag: tags.emphasis, fontStyle: 'italic' },
    { tag: tags.strikethrough, textDecoration: 'line-through' },
  ])
}

export const githubLightHighlightStyle = defineGithubHighlightStyle(GITHUB_LIGHT_PALETTE)
export const githubDarkHighlightStyle = defineGithubHighlightStyle(GITHUB_DARK_PALETTE)

/**
 * Theme extension for the active color scheme: sets `EditorView.darkTheme` and installs the
 * matching GitHub HighlightStyle (non-fallback, overrides basicSetup's default fallback style).
 */
export function githubHighlightTheme(dark: boolean): Extension {
  return [
    EditorView.darkTheme.of(dark),
    syntaxHighlighting(dark ? githubDarkHighlightStyle : githubLightHighlightStyle),
  ]
}

/**
 * Selection theme for CodeMirror's `drawSelection` layer and native selection: binds
 * `.cm-selectionBackground` and `::selection` to the app's `--selection-bg` / `--selection-fg`
 * tokens. Selectors outrank @codemirror/view baseTheme's light/dark selection defaults.
 */
export const codeMirrorSelectionTheme: Extension = EditorView.theme({
  '&.cm-editor .cm-selectionBackground, &.cm-editor.cm-focused > .cm-scroller > .cm-selectionLayer .cm-selectionBackground':
    {
      background: 'var(--selection-bg)',
    },
  '&.cm-editor .cm-content::selection, &.cm-editor .cm-content ::selection': {
    background: 'var(--selection-bg)',
    color: 'var(--selection-fg)',
  },
})

/**
 * Resolve the active app theme to dark/light: explicit `html.dark` → dark, explicit `html.light` →
 * light, otherwise follow `prefers-color-scheme: dark` (falls back to light when matchMedia is
 * unavailable, e.g. jsdom). Safe during SSR.
 */
export function isAppDarkTheme(): boolean {
  if (typeof document === 'undefined') return false
  const root = document.documentElement
  if (root.classList.contains('dark')) return true
  if (root.classList.contains('light')) return false
  if (typeof window !== 'undefined' && typeof window.matchMedia === 'function') {
    return window.matchMedia('(prefers-color-scheme: dark)').matches
  }
  return false
}

/**
 * Observe app theme changes: `html` class mutations plus `prefers-color-scheme` media queries.
 * Calls `onChange` with the new dark flag only when it actually changes; returns a disposer that
 * disconnects the MutationObserver and removes the media listener. Safe during SSR.
 */
export function observeAppDarkTheme(onChange: (dark: boolean) => void): () => void {
  if (typeof document === 'undefined') return () => {}
  const root = document.documentElement
  let last = isAppDarkTheme()
  const notify = (): void => {
    const next = isAppDarkTheme()
    if (next === last) return
    last = next
    onChange(next)
  }
  const observer = typeof MutationObserver === 'undefined' ? null : new MutationObserver(notify)
  observer?.observe(root, { attributes: true, attributeFilter: ['class'] })
  const media = typeof window !== 'undefined' && typeof window.matchMedia === 'function'
    ? window.matchMedia('(prefers-color-scheme: dark)')
    : null
  media?.addEventListener('change', notify)
  return () => {
    observer?.disconnect()
    media?.removeEventListener('change', notify)
  }
}
