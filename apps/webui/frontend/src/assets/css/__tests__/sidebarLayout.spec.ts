import { describe, it, expect } from 'vitest'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import postcss, { type Root, type Rule } from 'postcss'

// #1305：侧栏宽度、断点与桌面折叠/移动抽屉形态的 CSS 规则文本断言。
// jsdom 无布局引擎，实际渲染宽度由真实浏览器验收（AC4 ⏳）覆盖；本 spec 锁源码规则：
//   1. 桌面展开 220px / 折叠 rail 56px / <768 移动抽屉 260px（宽度数值 + token 引用关系）；
//   2. 断点保持既有档位（≥768 桌面双列、<768 离屏抽屉），不改断点；
//   3. 桌面折叠（.sidebar-collapsed 隐藏文字/标签）与移动抽屉开合（translateX）规则保留。

const SPEC_DIR = dirname(fileURLToPath(import.meta.url))
const LAYOUT_CSS = join(SPEC_DIR, '..', 'layout.css')
const SOURCE = readFileSync(LAYOUT_CSS, 'utf8')

function declMap(rule: Rule): Map<string, string> {
  const out = new Map<string, string>()
  rule.walkDecls((d) => {
    if (!out.has(d.prop)) out.set(d.prop, d.value.trim())
  })
  return out
}

function rulesWithSelector(root: Root, selector: string): Rule[] {
  const out: Rule[] = []
  root.walkRules((rule) => {
    const selectors = (rule.selectors ?? []).map((s) => s.trim())
    if (selectors.includes(selector)) out.push(rule)
  })
  return out
}

function rulesInMedia(root: Root, paramsExact: string, selector: string): Rule[] {
  const out: Rule[] = []
  root.walkAtRules('media', (at) => {
    if (at.params.replace(/\s+/g, ' ').trim() !== paramsExact) return
    at.walkRules((rule) => {
      if ((rule.selectors ?? []).map((s) => s.trim()).includes(selector)) out.push(rule)
    })
  })
  return out
}

function mediaParams(root: Root): string[] {
  const out: string[] = []
  root.walkAtRules('media', (at) => { out.push(at.params.replace(/\s+/g, ' ').trim()) })
  return out
}

/**
 * 侧栏宽度/断点/形态的审计函数（生产规则 + 反证共用同一谓词，避免反证只验证手写 throw）。
 * 返回违规说明列表，空数组 = 合规。
 */
function auditSidebarLayout(root: Root): string[] {
  const problems: string[] = []

  const rootDecls = new Map<string, string>()
  for (const rule of rulesWithSelector(root, ':root')) {
    for (const [k, v] of declMap(rule)) if (!rootDecls.has(k)) rootDecls.set(k, v)
  }
  if (rootDecls.get('--sidebar-w') !== '220px') {
    problems.push(`--sidebar-w 期望 220px，实际 ${rootDecls.get('--sidebar-w') ?? '缺失'}`)
  }
  if (rootDecls.get('--sidebar-w-collapsed') !== '56px') {
    problems.push(`--sidebar-w-collapsed 期望 56px，实际 ${rootDecls.get('--sidebar-w-collapsed') ?? '缺失'}`)
  }

  const desktopRules = rulesInMedia(root, '(min-width: 768px)', '.app-shell')
  if (desktopRules.length === 0) {
    problems.push('缺少 @media (min-width: 768px) 的 .app-shell 桌面双列规则（断点被改？）')
  } else {
    const grid = declMap(desktopRules[0]).get('grid-template-columns') ?? ''
    if (!/^var\(--sidebar-w\)\s+minmax\(0,\s*1fr\)$/.test(grid)) {
      problems.push(`桌面 .app-shell grid-template-columns 期望引用 --sidebar-w，实际 ${grid || '缺失'}`)
    }
  }
  const collapsedGrid = rulesInMedia(root, '(min-width: 768px)', '.app-shell.sidebar-collapsed')
  if (collapsedGrid.length === 0) {
    problems.push('缺少 @media (min-width: 768px) 的 .app-shell.sidebar-collapsed 折叠 rail 规则')
  } else {
    const grid = declMap(collapsedGrid[0]).get('grid-template-columns') ?? ''
    if (!/^var\(--sidebar-w-collapsed\)\s+minmax\(0,\s*1fr\)$/.test(grid)) {
      problems.push(`折叠 .app-shell.sidebar-collapsed grid-template-columns 期望引用 --sidebar-w-collapsed，实际 ${grid || '缺失'}`)
    }
  }

  const mobileParams = '(max-width: 767.98px)'
  if (!mediaParams(root).includes(mobileParams)) {
    problems.push(`缺少移动端断点 @media ${mobileParams}（断点被改？）`)
  }
  const mobilePanel = rulesInMedia(root, mobileParams, '.sidebar-panel')
  if (mobilePanel.length === 0) {
    problems.push(`缺少 @media ${mobileParams} 的 .sidebar-panel 离屏抽屉规则`)
  } else {
    const decls = declMap(mobilePanel[0])
    if (decls.get('width') !== '260px') {
      problems.push(`移动端抽屉 width 期望 260px，实际 ${decls.get('width') ?? '缺失'}`)
    }
    if (decls.get('position') !== 'fixed') {
      problems.push(`移动端抽屉 position 期望 fixed，实际 ${decls.get('position') ?? '缺失'}`)
    }
    if (decls.get('transform') !== 'translateX(-100%)') {
      problems.push(`移动端抽屉关闭态 transform 期望 translateX(-100%)，实际 ${decls.get('transform') ?? '缺失'}`)
    }
  }
  const mobileOpen = rulesInMedia(root, mobileParams, '.sidebar-panel.sidebar-mobile-open')
  if (mobileOpen.length === 0) {
    problems.push(`缺少 @media ${mobileParams} 的 .sidebar-panel.sidebar-mobile-open 打开态规则`)
  } else {
    const transform = declMap(mobileOpen[0]).get('transform')
    if (transform !== 'translateX(0)') {
      problems.push(`移动端抽屉打开态 transform 期望 translateX(0)，实际 ${transform ?? '缺失'}`)
    }
  }

  return problems
}

const ROOT = postcss.parse(SOURCE, { from: LAYOUT_CSS })

describe('侧栏宽度与断点锁定（#1305）', () => {
  it('展开 220px / 折叠 56px / <768 抽屉 260px，桌面双列与移动离屏抽屉规则完整', () => {
    expect(auditSidebarLayout(ROOT)).toEqual([])
  })

  it('反向自证：改宽度或断点的样例都被判红', () => {
    const wrongWidth = SOURCE.replace('--sidebar-w: 220px', '--sidebar-w: 200px')
    expect(wrongWidth).not.toBe(SOURCE)
    expect(auditSidebarLayout(postcss.parse(wrongWidth))).toContain('--sidebar-w 期望 220px，实际 200px')

    const wrongMobile = SOURCE.replace('width: 260px;', 'width: 300px;')
    expect(wrongMobile).not.toBe(SOURCE)
    expect(auditSidebarLayout(postcss.parse(wrongMobile)).some(p => p.includes('width 期望 260px'))).toBe(true)

    const wrongBreakpoint = SOURCE.replace('(min-width: 768px)', '(min-width: 800px)')
    expect(wrongBreakpoint).not.toBe(SOURCE)
    expect(auditSidebarLayout(postcss.parse(wrongBreakpoint)).some(p => p.includes('断点被改'))).toBe(true)
  })

  it('桌面折叠态规则保留：隐藏导航文字 / 品牌文字 / 开发中标签（rail 只显图标）', () => {
    for (const selector of [
      '.sidebar-collapsed .nav-label',
      '.sidebar-collapsed .sidebar-brand-text',
      '.sidebar-panel.sidebar-collapsed .ds-tag',
    ]) {
      const rules = rulesWithSelector(ROOT, selector)
      expect(rules.length, `缺少折叠隐藏规则 ${selector}`).toBeGreaterThan(0)
      const display = rules.map(r => declMap(r).get('display')).find(v => v !== undefined)
      expect(display, `${selector} 应声明 display: none`).toBe('none')
    }
  })

  it('移动端抽屉安全区（safe-area-inset）规则保留', () => {
    const panel = rulesInMedia(ROOT, '(max-width: 767.98px)', '.sidebar-panel')[0]
    const rules = rulesWithSelector(ROOT, '.sidebar-panel')
    const all = [panel, ...rules].filter(Boolean)
    const decls = all.map(declMap)
    expect(decls.some(d => (d.get('padding-top') ?? '').includes('safe-area-inset-top'))).toBe(true)
    expect(decls.some(d => (d.get('padding-bottom') ?? '').includes('safe-area-inset-bottom'))).toBe(true)
  })
})
