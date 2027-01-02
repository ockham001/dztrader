// CodeMirror GitHub Light/Dark HighlightStyle + 选区主题 + 应用主题观察（#1373，spec #1366 问题 3）：
// 与 DSH 代码查看器同款 Lezer tag 表；浅/深调色板互不复用；主题随 html.dark/.light 与
// prefers-color-scheme 切换；选区层消费 --selection-bg / --selection-fg。
import { describe, it, expect, afterEach, vi } from 'vitest'
import { EditorState } from '@codemirror/state'
import { EditorView } from '@codemirror/view'
import { highlightingFor } from '@codemirror/language'
import { tags } from '@lezer/highlight'
import {
  GITHUB_DARK_PALETTE,
  GITHUB_LIGHT_PALETTE,
  codeMirrorSelectionTheme,
  githubDarkHighlightStyle,
  githubHighlightTheme,
  githubLightHighlightStyle,
  isAppDarkTheme,
  observeAppDarkTheme,
} from '../codeMirrorGithubTheme'

const LIGHT_COLORS = [
  GITHUB_LIGHT_PALETTE.foreground,
  GITHUB_LIGHT_PALETTE.keyword,
  GITHUB_LIGHT_PALETTE.entity,
  GITHUB_LIGHT_PALETTE.constant,
  GITHUB_LIGHT_PALETTE.string,
  GITHUB_LIGHT_PALETTE.variable,
  GITHUB_LIGHT_PALETTE.tag,
  GITHUB_LIGHT_PALETTE.comment,
  GITHUB_LIGHT_PALETTE.invalid,
]

const DARK_COLORS = [
  GITHUB_DARK_PALETTE.foreground,
  GITHUB_DARK_PALETTE.keyword,
  GITHUB_DARK_PALETTE.entity,
  GITHUB_DARK_PALETTE.constant,
  GITHUB_DARK_PALETTE.string,
  GITHUB_DARK_PALETTE.variable,
  GITHUB_DARK_PALETTE.tag,
  GITHUB_DARK_PALETTE.comment,
  GITHUB_DARK_PALETTE.invalid,
]

function keywordClass(state: EditorState): string {
  const cls = highlightingFor(state, [tags.keyword])
  expect(cls, 'keyword 应有高亮样式 class').toBeTruthy()
  return cls ?? ''
}

function ruleFor(rules: string, cls: string): string {
  return rules.split('\n').find((line) => line.startsWith(`.${cls} `)) ?? ''
}

function flushMutations(): Promise<void> {
  return new Promise((resolve) => setTimeout(resolve, 0))
}

interface MatchMediaStub {
  mql: { matches: boolean }
  fire(next: boolean): void
  listenerCount(): number
}

function stubMatchMedia(initial: boolean): MatchMediaStub {
  const listeners = new Set<() => void>()
  const mql = {
    matches: initial,
    media: '(prefers-color-scheme: dark)',
    onchange: null,
    addEventListener: (_type: string, listener: () => void) => {
      listeners.add(listener)
    },
    removeEventListener: (_type: string, listener: () => void) => {
      listeners.delete(listener)
    },
    addListener: () => {},
    removeListener: () => {},
    dispatchEvent: () => true,
  }
  vi.stubGlobal('matchMedia', vi.fn(() => mql))
  return {
    mql,
    fire(next: boolean) {
      mql.matches = next
      for (const listener of [...listeners]) listener()
    },
    listenerCount: () => listeners.size,
  }
}

afterEach(() => {
  document.documentElement.classList.remove('dark', 'light')
  document.body.innerHTML = ''
  vi.unstubAllGlobals()
})

describe('GitHub Light/Dark 调色板与 HighlightStyle（#1373）', () => {
  it('浅/深调色板与 GitHub Light/Dark Default 一致且互不复用', () => {
    expect(GITHUB_LIGHT_PALETTE).toEqual({
      foreground: '#1f2328',
      keyword: '#cf222e',
      entity: '#8250df',
      constant: '#0550ae',
      string: '#0a3069',
      variable: '#953800',
      tag: '#116329',
      comment: '#6e7781',
      invalid: '#82071e',
    })
    expect(GITHUB_DARK_PALETTE).toEqual({
      foreground: '#e6edf3',
      keyword: '#ff7b72',
      entity: '#d2a8ff',
      constant: '#79c0ff',
      string: '#a5d6ff',
      variable: '#ffa657',
      tag: '#7ee787',
      comment: '#8b949e',
      invalid: '#ffa198',
    })
    for (const color of LIGHT_COLORS) expect(DARK_COLORS).not.toContain(color)
  })

  it('两套 HighlightStyle 规则含各自调色板 hex，深色不复用浅色硬编码', () => {
    expect(githubLightHighlightStyle.module).not.toBeNull()
    expect(githubDarkHighlightStyle.module).not.toBeNull()
    const lightRules = githubLightHighlightStyle.module!.getRules()
    const darkRules = githubDarkHighlightStyle.module!.getRules()

    for (const color of LIGHT_COLORS) expect(lightRules).toContain(color)
    for (const color of DARK_COLORS) expect(darkRules).toContain(color)
    // 防止深色复用浅色硬编码：浅色独有的 hex 一个都不能出现在深色规则里
    for (const color of LIGHT_COLORS) expect(darkRules).not.toContain(color)
    for (const color of DARK_COLORS) expect(lightRules).not.toContain(color)
  })

  it('highlightingFor 在浅/深状态下非空且不同，解析到各自 GitHub Light/Dark keyword 色', () => {
    const lightState = EditorState.create({
      doc: 'const x = 1\n',
      extensions: [githubHighlightTheme(false)],
    })
    const darkState = EditorState.create({
      doc: 'const x = 1\n',
      extensions: [githubHighlightTheme(true)],
    })
    const lightClass = keywordClass(lightState)
    const darkClass = keywordClass(darkState)
    expect(lightClass).not.toBe(darkClass)
    expect(ruleFor(githubLightHighlightStyle.module!.getRules(), lightClass)).toContain('#cf222e')
    expect(ruleFor(githubDarkHighlightStyle.module!.getRules(), darkClass)).toContain('#ff7b72')
  })

  it('githubHighlightTheme 设置 EditorView.darkTheme，active highlighter 随其切换', () => {
    const lightState = EditorState.create({ doc: 'const x = 1\n', extensions: [githubHighlightTheme(false)] })
    const darkState = EditorState.create({ doc: 'const x = 1\n', extensions: [githubHighlightTheme(true)] })
    expect(lightState.facet(EditorView.darkTheme)).toBe(false)
    expect(darkState.facet(EditorView.darkTheme)).toBe(true)
    expect(keywordClass(lightState)).not.toBe(keywordClass(darkState))
  })
})

describe('codeMirrorSelectionTheme 选区层主题（#1373）', () => {
  it('挂到真实 EditorView 后注入的样式含 .cm-selectionBackground 与 var(--selection-bg)/var(--selection-fg)', () => {
    const parent = document.body.appendChild(document.createElement('div'))
    const view = new EditorView({
      state: EditorState.create({ doc: 'select me\n', extensions: [codeMirrorSelectionTheme] }),
      parent,
    })
    try {
      const styles = Array.from(document.head.querySelectorAll('style'))
        .map((style) => style.textContent ?? '')
        .join('\n')
      expect(styles).toContain('.cm-selectionBackground')
      expect(styles).toContain('var(--selection-bg)')
      expect(styles).toContain('var(--selection-fg)')
      expect(styles).toContain('.cm-content::selection')
      // 焦点态选区层必须保留直接子组合符：`>` 若变成非法组合符，整条规则被 CSS 解析器丢弃，
      // 焦点选区会落回 CodeMirror 默认色（#1373 变异探针实测该变异曾存活）。
      expect(styles).toContain('> .cm-scroller > .cm-selectionLayer .cm-selectionBackground')
    } finally {
      view.destroy()
      parent.remove()
    }
  })
})

describe('isAppDarkTheme / observeAppDarkTheme（#1373）', () => {
  it('无 html 类且无 matchMedia → 非深色（jsdom 无 matchMedia 不抛错）', () => {
    vi.stubGlobal('matchMedia', undefined)
    expect(isAppDarkTheme()).toBe(false)
  })

  it('html.dark → true；html.light 显式类优先于 matchMedia matches=true → false', () => {
    document.documentElement.classList.add('dark')
    expect(isAppDarkTheme()).toBe(true)

    document.documentElement.classList.remove('dark')
    document.documentElement.classList.add('light')
    stubMatchMedia(true)
    expect(isAppDarkTheme()).toBe(false)
  })

  it('无 html 类且 matchMedia matches=true → true', () => {
    stubMatchMedia(true)
    expect(isAppDarkTheme()).toBe(true)
  })

  it('MutationObserver 监听 html class 变更并回调新值；dispose 后断开', async () => {
    vi.stubGlobal('matchMedia', undefined)
    const onChange = vi.fn()
    const dispose = observeAppDarkTheme(onChange)
    expect(onChange).not.toHaveBeenCalled()

    document.documentElement.classList.add('dark')
    await flushMutations()
    expect(onChange).toHaveBeenCalledTimes(1)
    expect(onChange).toHaveBeenLastCalledWith(true)

    // 主题判定未变化（class 变了但仍为 dark）时不重复回调
    document.documentElement.classList.add('unchanged-theme')
    await flushMutations()
    expect(onChange).toHaveBeenCalledTimes(1)

    document.documentElement.classList.remove('dark')
    await flushMutations()
    expect(onChange).toHaveBeenCalledTimes(2)
    expect(onChange).toHaveBeenLastCalledWith(false)

    dispose()
    document.documentElement.classList.add('dark')
    await flushMutations()
    expect(onChange).toHaveBeenCalledTimes(2)
    expect(isAppDarkTheme()).toBe(true)
  })

  it('matchMedia change 触发回调；dispose 移除监听', () => {
    const media = stubMatchMedia(false)
    const onChange = vi.fn()
    const dispose = observeAppDarkTheme(onChange)
    expect(media.listenerCount()).toBe(1)

    media.fire(true)
    expect(onChange).toHaveBeenCalledTimes(1)
    expect(onChange).toHaveBeenLastCalledWith(true)

    // matchMedia 重复事件未改变主题时不重复回调
    media.fire(true)
    expect(onChange).toHaveBeenCalledTimes(1)

    media.fire(false)
    expect(onChange).toHaveBeenCalledTimes(2)
    expect(onChange).toHaveBeenLastCalledWith(false)

    dispose()
    expect(media.listenerCount()).toBe(0)
    media.fire(true)
    expect(onChange).toHaveBeenCalledTimes(2)
  })
})
