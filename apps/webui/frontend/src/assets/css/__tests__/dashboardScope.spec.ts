import { describe, it, expect } from 'vitest'
import { readFileSync } from 'node:fs'
import { join } from 'node:path'
import { fileURLToPath } from 'node:url'
import postcss, { type Root, type Rule } from 'postcss'
import { createMediaBlock, createStyleRuleBody } from '../../../components/trading/__tests__/styleRuleBody'
import { COLUMN_CELL_HORIZONTAL_PADDING } from '../../../composables/columnWidthEngine'

// dashboard.css 作用域护栏（#347）：
// 本文件经 main.ts **全局**导入，且加载顺序在 components.css 之后（同特异性后者胜）。
// 于是任何**无前缀**的组件库类改写（`.ds-table` / `.ds-tag` / `.ds-alert` …）都会静默
// 改写全站，而不是只改仪表盘 —— #347 之前 `.ds-table` 就是这样把全站表头与字号改掉的。
//
// 不变量（回归即红）：
//   1. 引用组件库类（`.ds-*`）的每条选择器都必须带仪表盘作用域（`.dashboard-*` 前缀）；
//   2. 被测文件仍含表格规则（采集健全性护栏，防扫描收窄后静默空转）；
//   3. 被测文件 **0 处 `!important`**（#349 AC5：原先这里用 !important 压模板内联样式，
//      #346 把内联归位成类后不再需要；机器护栏比人肉 grep 可靠）；
//   4. 分隔线/描边**不得**用背景 token（`border-*: … var(--bg-*)`）—— #349 缺陷 2 的
//      根因形态，改回背景 token 会立刻红（浅色段与卡片同值 = 线消失）。
// 反向自证在最后一个 describe：谓词必须能对违规样例返回违规、对合规样例返回空，
// 否则本 spec 会退化成恒绿断言（#309 的恒真断言防范）。

const DASHBOARD_CSS = join(fileURLToPath(import.meta.url), '..', '..', 'dashboard.css')
const SOURCE = readFileSync(DASHBOARD_CSS, 'utf8')
/** 共享列宽手柄 / 单元格省略号容器自 #1175 起定义在组件库样式（`.ds-*` 只允许在此定义） */
const COMPONENTS_CSS = join(fileURLToPath(import.meta.url), '..', '..', 'components.css')
const COMPONENTS_SOURCE = readFileSync(COMPONENTS_CSS, 'utf8')
const DESIGN_TOKENS_CSS = join(fileURLToPath(import.meta.url), '..', '..', 'design-tokens.css')

/** 仪表盘作用域前缀：本文件里 `dashboard-panel` / `dashboard-panel__msg-meta` 等 */
const DASHBOARD_SCOPE = /\.dashboard-[a-z0-9-]+/
/** 组件库类前缀：components.css 定义的 `.ds-*` 命名空间 */
const COMPONENT_CLASS = /\.ds-[a-z0-9-]+/
/** 非消息面板修饰类：禁选规则限定到这些面板时视为已排除「消息」面板 */
const NON_MESSAGE_PANEL_MODIFIER = /\.dashboard-panel--(position|fund|orders|market|strategy)\b/
/** 消息面板修饰类 */
const MESSAGE_PANEL_MODIFIER = /\.dashboard-panel--messages\b/
/** 面板根排除消息面板的写法（#1076 禁选作用域） */
const MESSAGE_PANEL_EXCLUSION = /:not\(\.dashboard-panel--messages\)/
/** 行操作列钩子（#1076 指针矩阵） */
const OP_COL = '.dashboard-panel__op-col'
const POSITION_OP_COL = `.dashboard-panel--position ${OP_COL}`
const ORDERS_OP_COL = `.dashboard-panel--orders ${OP_COL}`
/** 表单控件恢复选择器（#1076：dashboard.css 里唯一允许对非消息面板声明 user-select: text 的选择器） */
const FORM_CONTROL_TEXT_SELECTOR = '.dashboard-panel:not(.dashboard-panel--messages) :is(input, textarea, select, [contenteditable])'

/** 返回引用了组件库类却没有仪表盘作用域前缀的选择器（去重、保持出现顺序） */
function unscopedComponentSelectors(root: Root): string[] {
  const offenders: string[] = []
  root.walkRules((rule) => {
    for (const selector of rule.selectors) {
      const trimmed = selector.trim()
      if (!COMPONENT_CLASS.test(trimmed)) continue
      if (DASHBOARD_SCOPE.test(trimmed)) continue
      const line = rule.source?.start?.line ?? '?'
      offenders.push(`line ${line}: ${trimmed.replace(/\s+/g, ' ')}`)
    }
  })
  return offenders
}

/** 返回声明里用背景 token 画边框/描边的位置（`border*` / `outline*` 的简写或长写都算） */
function backgroundTokenBorders(root: Root): string[] {
  const offenders: string[] = []
  root.walkDecls((decl) => {
    if (!/^(border|outline)(-[a-z]+)*$/.test(decl.prop)) return
    if (!/var\(\s*--bg-/.test(decl.value)) return
    const line = decl.source?.start?.line ?? '?'
    offenders.push(`line ${line}: ${decl.prop}: ${decl.value}`)
  })
  return offenders
}

/** 返回 CSS 源码里 `!important` 的声明数（注释已在解析阶段被剥离，不会误计） */
function importantDeclarations(root: Root): string[] {
  const offenders: string[] = []
  root.walkDecls((decl) => {
    if (!decl.important) return
    const line = decl.source?.start?.line ?? '?'
    offenders.push(`line ${line}: ${decl.prop}: ${decl.value} !important`)
  })
  return offenders
}

/** 返回声明 `user-select: none`（含 -webkit- 前缀）却没有排除「消息」面板的选择器 */
function unexcludedSelectionNoneSelectors(root: Root): string[] {
  const offenders: string[] = []
  root.walkRules((rule) => {
    let disablesSelection = false
    rule.walkDecls(/^(-webkit-)?user-select$/, (decl) => {
      if (decl.value.trim() === 'none') disablesSelection = true
    })
    if (!disablesSelection) return
    for (const selector of rule.selectors) {
      const trimmed = selector.trim()
      if (MESSAGE_PANEL_EXCLUSION.test(trimmed)) continue
      if (NON_MESSAGE_PANEL_MODIFIER.test(trimmed) && !MESSAGE_PANEL_MODIFIER.test(trimmed)) continue
      const line = rule.source?.start?.line ?? '?'
      offenders.push(`line ${line}: ${trimmed.replace(/\s+/g, ' ')}`)
    }
  })
  return offenders
}

/**
 * 返回放开文本选择（`user-select: text`）却不是表单控件恢复规则的选择器。
 *
 * 白名单：表单控件恢复选择器 + 消息面板自身内的选择器（消息面板保持可选择 / 可复制）。
 * 其余任何 `text`（尤其是 `.ds-table` / `.dashboard-panel__table` 的单元格）一律违规——
 * 只看 `.ds-table td` 会漏掉更高特异性的表格选择器（Standards 审查 finding 1）。
 */
function unexpectedTextSelectionSelectors(root: Root): string[] {
  const offenders: string[] = []
  root.walkRules((rule) => {
    let allowsText = false
    rule.walkDecls(/^(-webkit-)?user-select$/, (decl) => {
      if (decl.value.trim() === 'text') allowsText = true
    })
    if (!allowsText) return
    for (const selector of rule.selectors) {
      const trimmed = selector.trim()
      if (trimmed === FORM_CONTROL_TEXT_SELECTOR) continue
      if (MESSAGE_PANEL_MODIFIER.test(trimmed) && !MESSAGE_PANEL_EXCLUSION.test(trimmed)) continue
      const line = rule.source?.start?.line ?? '?'
      offenders.push(`line ${line}: ${trimmed.replace(/\s+/g, ' ')}`)
    }
  })
  return offenders
}

/** 返回写了 `user-select` 声明却未带 `.dashboard-*` 作用域的选择器（禁选不得外溢） */
function unscopedUserSelectSelectors(root: Root): string[] {
  const offenders: string[] = []
  root.walkRules((rule) => {
    let hasUserSelect = false
    rule.walkDecls(/^(-webkit-)?user-select$/, () => {
      hasUserSelect = true
    })
    if (!hasUserSelect) return
    for (const selector of rule.selectors) {
      const trimmed = selector.trim()
      if (DASHBOARD_SCOPE.test(trimmed)) continue
      const line = rule.source?.start?.line ?? '?'
      offenders.push(`line ${line}: ${trimmed.replace(/\s+/g, ' ')}`)
    }
  })
  return offenders
}

/** 返回顶层（不在任何 @media 内）声明 `display: value` 的选择器 */
function topLevelDisplaySelectors(root: Root, value: string): string[] {
  const found: string[] = []
  root.each((node) => {
    if (node.type !== 'rule') return
    const rule = node as Rule
    let matched = false
    rule.walkDecls('display', (decl) => {
      if (decl.value.trim() === value) matched = true
    })
    if (matched) found.push(...rule.selectors.map(selector => selector.trim()))
  })
  return found
}

/** 返回 `(pointer: coarse)` 之外任何 `@media` 块里包含操作列钩子、或对资金面板设 display:none 的选择器 */
function opColInNonCoarseMediaSelectors(root: Root): string[] {
  const offenders: string[] = []
  root.walkAtRules('media', (at) => {
    if (/pointer:\s*coarse/.test(at.params)) return
    at.walkRules((rule) => {
      let hidesFund = false
      rule.walkDecls('display', (decl) => {
        if (decl.value.trim() !== 'none') return
        if (rule.selectors.some(selector => selector.includes('.dashboard-panel--fund'))) hidesFund = true
      })
      for (const selector of rule.selectors) {
        const trimmed = selector.trim()
        if (!trimmed.includes(OP_COL) && !(hidesFund && trimmed.includes('.dashboard-panel--fund'))) continue
        offenders.push(`@media ${at.params}: ${trimmed.replace(/\s+/g, ' ')}`)
      }
    })
  })
  return offenders
}

describe('#347 dashboard.css 作用域护栏', () => {
  it('可被标准 CSS 解析器解析', () => {
    expect(() => postcss.parse(SOURCE, { from: DASHBOARD_CSS })).not.toThrow()
  })

  it('引用组件库类（.ds-*）的选择器一律带 .dashboard-* 作用域', () => {
    const offenders = unscopedComponentSelectors(postcss.parse(SOURCE, { from: DASHBOARD_CSS }))
    // 失败信息里带行号与选择器，修复方式唯一：收进作用域，或删掉（若无消费点）
    expect(offenders, `dashboard.css 存在无前缀的组件库改写：\n${offenders.join('\n')}`).toEqual([])
  })

  it('0 处 !important（#349 AC5）', () => {
    const offenders = importantDeclarations(postcss.parse(SOURCE, { from: DASHBOARD_CSS }))
    expect(offenders, `dashboard.css 出现 !important（本文件应靠特异性/加载顺序取胜）：\n${offenders.join('\n')}`).toEqual([])
  })

  it('分隔线不得用背景 token 当边框（#349 缺陷 2 根因）', () => {
    const offenders = backgroundTokenBorders(postcss.parse(SOURCE, { from: DASHBOARD_CSS }))
    expect(offenders, `dashboard.css 用背景 token 画边框（应改用 --border-*）：\n${offenders.join('\n')}`).toEqual([])
  })

  it('仍包含面板内表格规则（采集健全性护栏）', () => {
    // 若上述断言因「规则被整段删除 / 扫描根收窄」而恒真，本用例会先红
    const root = postcss.parse(SOURCE, { from: DASHBOARD_CSS })
    const tableRules: string[] = []
    root.walkRules((rule) => {
      if (/\.dashboard-[a-z0-9-]+ .*\.ds-table/.test(rule.selector)) tableRules.push(rule.selector.trim())
    })
    expect(tableRules.length).toBeGreaterThan(0)
  })
})

// #845：消息面板元信息行「相对时间 · 账户 · 来源」必须**单行不换行 + 行末省略号**
// （父 spec #842「通知的账户身份」：纯 CSS 行级截断，先牺牲来源名、再账户名、最后时间）。
// jsdom 没有布局引擎，换行 / 截断只能对规则体做文本断言；断言声明（不是像素值）。
// 取规则体复用 `styleRuleBody.ts`（父 spec Testing Decisions 点名；该 helper 的模块注释即
// 「同一断言实现只留一份」）。选择器缺失时 helper 自己报错，故无需额外的「规则存在」用例。
const styleRuleBody = createStyleRuleBody(SOURCE, 'dashboard.css')

/**
 * 按选择器找规则（处理逗号分隔的多选择器规则，如冻结首列）并合并声明（#1128：
 * #1121 / #1122 / #1128 三处同实现收敛为模块级一份，避免同形函数副本）。
 */
function declarationsBySelector(
  selector: string,
  source = SOURCE,
  cssPath = DASHBOARD_CSS,
): Map<string, string> {
  const root = postcss.parse(source, { from: cssPath })
  const decls = new Map<string, string>()
  let matched = 0
  root.walkRules((rule) => {
    if (!rule.selectors.some(item => item.trim() === selector)) return
    matched += 1
    rule.walkDecls((decl) => { decls.set(decl.prop, decl.value.trim()) })
  })
  expect(matched, `${cssPath} 缺少选择器 ${selector} 的规则`).toBeGreaterThan(0)
  return decls
}

describe('#845 消息面板元信息行（单行不换行 + 行末省略号）', () => {
  it('不换行 + 行末省略号（截断点固定在末尾）', () => {
    const rule = styleRuleBody('.dashboard-panel__msg-meta')
    expect(rule).toContain('white-space: nowrap')
    expect(rule).toContain('overflow: hidden')
    expect(rule).toContain('text-overflow: ellipsis')
  })
})

// #1076：仪表盘禁选与行操作矩阵（父 spec #1070 Implementation Decisions A）
// 禁选只收 `.dashboard-*` 作用域、由面板根继承覆盖全部面板（含非表格行），「消息」面板例外，
// 表单控件恢复可选；持仓 / 委托操作列精细指针默认隐藏、`@media (pointer: coarse)` 显示。
// jsdom 没有媒体查询 / 布局引擎，规则形态只能做 CSS 规则文本断言；行为侧在 DashboardView.spec.ts。
const mediaBlock = createMediaBlock(SOURCE, 'dashboard.css')

describe('#1076 仪表盘禁选与行操作矩阵（CSS 规则文本）', () => {
  it('面板根禁选：:not(.dashboard-panel--messages) 声明 none（含 -webkit-），作用于面板根而非仅 .ds-table', () => {
    const rule = styleRuleBody('.dashboard-panel:not(.dashboard-panel--messages)')
    expect(rule).toContain('user-select: none')
    expect(rule).toContain('-webkit-user-select: none')
    // 作用于面板根：行情 / 策略等非表格行继承同一禁选，不依赖 .ds-table 选择器
    expect(rule).not.toContain('.ds-table')
  })

  it('消息面板不被禁选：dashboard.css 不存在未排除消息面板的 user-select: none 规则', () => {
    const offenders = unexcludedSelectionNoneSelectors(postcss.parse(SOURCE, { from: DASHBOARD_CSS }))
    expect(offenders, `dashboard.css 存在未排除消息面板的禁选规则：\n${offenders.join('\n')}`).toEqual([])
  })

  it('表单控件恢复：输入框 / 文本域 / 下拉 / 可编辑区声明 user-select: text（含 -webkit-）', () => {
    const rule = styleRuleBody(FORM_CONTROL_TEXT_SELECTOR)
    expect(rule).toContain('user-select: text')
    expect(rule).toContain('-webkit-user-select: text')
  })

  it('user-select: text 只允许出现在表单控件恢复（与消息面板）规则上，旧 #347 表格放开已撤', () => {
    const offenders = unexpectedTextSelectionSelectors(postcss.parse(SOURCE, { from: DASHBOARD_CSS }))
    expect(offenders, `dashboard.css 在表单控件 / 消息面板之外放开文本选择：\n${offenders.join('\n')}`).toEqual([])
  })

  it('禁选不外溢：所有 user-select 声明所在规则的每个选择器都带 .dashboard-* 作用域', () => {
    const offenders = unscopedUserSelectSelectors(postcss.parse(SOURCE, { from: DASHBOARD_CSS }))
    expect(offenders, `dashboard.css 的 user-select 规则未收进仪表盘作用域：\n${offenders.join('\n')}`).toEqual([])
  })

  it('操作列基础规则：顶层隐藏持仓 / 委托操作列，且资金面板不被顶层 display:none 隐藏', () => {
    const root = postcss.parse(SOURCE, { from: DASHBOARD_CSS })
    const topLevelNone = topLevelDisplaySelectors(root, 'none')
    const hiddenOpCol = topLevelNone.filter(selector => selector.includes(OP_COL))
    expect(hiddenOpCol.slice().sort()).toEqual([ORDERS_OP_COL, POSITION_OP_COL])
    // 不能只按 op-col 过滤：任何对资金面板的顶层 display:none 都会隐藏其「操作」列（所有设备保留）
    const fundHidden = topLevelNone.filter(selector => selector.includes('.dashboard-panel--fund'))
    expect(fundHidden, `资金面板被顶层 display:none 隐藏：\n${fundHidden.join('\n')}`).toEqual([])
  })

  it('@media (pointer: coarse) 显示两个操作列（display: table-cell），且其它媒体块不碰操作列', () => {
    const block = mediaBlock('(pointer: coarse)')
    expect(block).toContain(POSITION_OP_COL)
    expect(block).toContain(ORDERS_OP_COL)
    expect(block).toContain('display: table-cell')
    expect(block).not.toContain('.dashboard-panel--fund')

    const coarseRoot = postcss.parse(`@media (pointer: coarse) {${block}}`)
    const cellSelectors: string[] = []
    coarseRoot.walkRules((rule) => {
      let isCell = false
      rule.walkDecls('display', (decl) => {
        if (decl.value.trim() === 'table-cell') isCell = true
      })
      if (isCell) cellSelectors.push(...rule.selectors.map(selector => selector.trim()))
    })
    expect(cellSelectors).toContain(POSITION_OP_COL)
    expect(cellSelectors).toContain(ORDERS_OP_COL)

    // 证明没有用屏宽或其它媒体条件控制显隐（指针能力只用 pointer: coarse）
    const offenders = opColInNonCoarseMediaSelectors(postcss.parse(SOURCE, { from: DASHBOARD_CSS }))
    expect(offenders, `操作列显隐出现在非 pointer: coarse 媒体块：\n${offenders.join('\n')}`).toEqual([])
  })
})

// #1121：持仓表按内容定宽 + 资金标题行批量刷新（父 spec #1117；DESIGN.md「Dashboard positions
// table width」「Dashboard funds header refresh」）。jsdom 无布局引擎，规则形态只能对
// dashboard.css 做规则体 / 声明断言；模板 class 与交互行为在 DashboardView.spec.ts。
describe('#1121 持仓表按内容定宽与资金标题行批量刷新（CSS 规则文本）', () => {
  it('持仓表修饰类以更高特异性取消撑满（min-width: 0 + width: max-content）；资金 / 委托表尺寸规则保持不变', () => {
    // 必须压过 `.dashboard-panel .ds-table { width: 100% }`（0,2,0）与 `.ds-table` 的
    // min-width: 720px —— 通配的 (0,2,0) 规则会压过单类 `--table`，只写 min-width:0 时
    // 表仍被 width:100% 撑满（#1121 第 1 轮 Standards finding 1）。故断言生效选择器同时
    // 重声明 width: max-content 与 min-width: 0，并确认它压过的级联源仍在。
    const content = styleRuleBody('.dashboard-panel .ds-table.dashboard-panel__table--content')
    expect(content).toContain('min-width: 0')
    expect(content).toContain('width: max-content')
    expect(content).not.toContain('min-width: 100%')
    expect(styleRuleBody('.dashboard-panel .ds-table')).toContain('width: 100%')

    // 资金表基础规则仍为 min-width: 100%（不改动）
    const base = styleRuleBody('.dashboard-panel__table')
    expect(base).toContain('min-width: 100%')
    expect(base).toContain('width: max-content')
    // 委托表仍为 width: 100% 均分，且不带 --content
    const stretch = styleRuleBody('.dashboard-panel__table--stretch')
    expect(stretch).toContain('width: 100%')
    expect(stretch).not.toContain('min-width: 0')
  })

  it('首列冻结仍在：th / td.frozen position: sticky + left 动态偏移，表头 z-index 规则仍在', () => {
    const th = declarationsBySelector('.dashboard-panel .ds-table th.frozen')
    expect(th.get('position')).toBe('sticky')
    expect(th.get('left')).toBe('var(--frozen-column-offset, 0)')
    const td = declarationsBySelector('.dashboard-panel .ds-table td.frozen')
    expect(td.get('position')).toBe('sticky')
    expect(td.get('left')).toBe('var(--frozen-column-offset, 0)')
    const theadFrozen = declarationsBySelector('.dashboard-panel .ds-table thead th.frozen')
    expect(theadFrozen.get('z-index')).toBe('4')
  })

  it('横滚容器保持：.auto-scroll overflow: auto，持仓面板 auto-scroll 规则仍在', () => {
    expect(styleRuleBody('.auto-scroll')).toContain('overflow: auto')
    expect(styleRuleBody('.dashboard-panel--position .auto-scroll'))
      .toContain('padding: var(--spacer-0)')
  })

  it('dashboard.css 不定义列宽手柄选择器（共享手柄在 components.css，持仓表 #1177 起也用共享手柄）', () => {
    const root = postcss.parse(SOURCE, { from: DASHBOARD_CSS })
    // #1175：列宽手柄迁到共享组件 `ColumnResizeHandle.vue` + components.css 的 `.ds-col-resizer`；
    // dashboard.css 不再有 `dashboard-panel__resizer` 或任何表列宽拖拽选择器；#1177 起持仓表
    // 也接入共享列定制（表头锚点 `dashboard-panel__th` + components.css 的 `.ds-col-resizer`），
    // 因此持仓面板与 `--content` 表同样不得出现 resize 句柄选择器 / 声明，表格规则也不得出现
    // resize 声明。
    // 预置的 `.v-splitter-main, .h-splitter` 仅用于面板分隔条拖拽，不属表列宽拖拽。
    const resizeSelectors: string[] = []
    const positionResizeSelectors: string[] = []
    const tableResizeDecls: string[] = []
    root.walkRules((rule) => {
      const selectors = rule.selectors.map(selector => selector.trim())
      for (const selector of selectors) {
        if (!/resize/i.test(selector)) continue
        resizeSelectors.push(selector)
        if (/dashboard-panel--position|dashboard-panel__table--content/.test(selector)) {
          positionResizeSelectors.push(selector)
        }
      }
      const touchesTable = selectors.some(selector => (
        /\.ds-table|dashboard-panel__table|(^|[\s>])thead([\s>]|$)|(^|[\s>])th([\s.:]|$)/.test(selector)
      ))
      if (!touchesTable) return
      rule.walkDecls((decl) => {
        if (decl.prop === 'resize' || /col-resize|row-resize|resize/i.test(decl.value)) {
          tableResizeDecls.push(`${rule.selector} { ${decl.prop}: ${decl.value} }`)
        }
      })
    })
    expect(resizeSelectors, `dashboard.css 出现列宽手柄选择器（共享手柄应在 components.css）：\n${resizeSelectors.join('\n')}`)
      .toEqual([])
    expect(positionResizeSelectors, `持仓表出现列宽拖拽句柄：\n${positionResizeSelectors.join('\n')}`)
      .toEqual([])
    expect(tableResizeDecls, `表格规则出现列宽拖拽声明：\n${tableResizeDecls.join('\n')}`).toEqual([])
    // 反向自证：拖拽能力仍在共享样式里（不是把列宽手柄整段删掉）
    expect(declarationsBySelector('.ds-col-resizer', COMPONENTS_SOURCE, COMPONENTS_CSS).get('cursor'))
      .toBe('col-resize')
  })

  it('资金标题行批量刷新：pending 旋转挂在标题按钮，旧行内刷新 .dashboard-fund-refresh[ 规则已移除', () => {
    const rule = styleRuleBody(".dashboard-fund-refresh-all[data-pending='true'] .icon")
    expect(rule).toContain('animation: ds-btn-spin')
    expect(SOURCE).not.toContain('.dashboard-fund-refresh[')
  })
})

// #1128：持仓表策略净仓 / 持仓差值真数据与策略单边合成行（父 spec #1117；契约 webui-ws
// §2.6 / §5 第 25 条）。jsdom 无布局引擎，规则形态只能对 dashboard.css 做选择器 / 声明断言；
// 模板 class 与交互行为在 DashboardView.spec.ts 覆盖。
describe('#1128 持仓差值涨跌色与预警样式（CSS 规则文本）', () => {
  it('既有涨跌色规则保留：diff-pos → --color-rise，diff-neg → --color-fall', () => {
    expect(declarationsBySelector('.dashboard-panel .ds-table td.diff-pos').get('color'))
      .toBe('var(--color-rise)')
    expect(declarationsBySelector('.dashboard-panel .ds-table td.diff-neg').get('color'))
      .toBe('var(--color-fall)')
  })

  it('差值警示色：td.position-diff-warning 用 --status-warning-default，与涨跌色同特异性', () => {
    const decls = declarationsBySelector('.dashboard-panel .ds-table td.position-diff-warning')
    expect(decls.get('color')).toBe('var(--status-warning-default)')
  })

  it('预警图标：inline-flex + 警示色 token；不新增锁仓标记样式', () => {
    const decls = declarationsBySelector('.position-diff-warning-icon')
    expect(decls.get('display')).toBe('inline-flex')
    expect(decls.get('align-items')).toBe('center')
    expect(decls.get('color')).toBe('var(--status-warning-default)')
    expect(decls.get('margin-right')).toBe('var(--spacer-2)')
    expect(SOURCE).not.toMatch(/(position|dashboard)[-_]lock|lock[-_](marker|icon)/i)
  })
})

// #1231：持仓表两列冻结 + 表头层叠 + 动态偏移 + 差值图标（父 spec #1228 / issue #1231）。
// #1305：差值不匹配图标由 Close 改为 warning-fill（12px 在组件侧，CSS 只保留警示色 / 左间距）。
// jsdom 无布局引擎，规则形态只能对 dashboard.css 做选择器 / 声明断言；模板类与偏移变量行为在
// DashboardView.spec.ts 覆盖。
describe('#1231 持仓表双列冻结与表头层叠（CSS 规则文本）', () => {
  it('冻结列：sticky + left 走 --frozen-column-offset 变量（无硬编码像素）+ z-index 2 + border-box', () => {
    for (const selector of [
      '.dashboard-panel .ds-table th.frozen',
      '.dashboard-panel .ds-table td.frozen',
    ]) {
      const decls = declarationsBySelector(selector)
      expect(decls.get('position')).toBe('sticky')
      expect(decls.get('left')).toBe('var(--frozen-column-offset, 0)')
      // 不写死像素：left 只能是变量引用（0 只是变量缺省回退）
      expect(decls.get('left')).not.toMatch(/^\d+(\.\d+)?px$/)
      expect(decls.get('z-index')).toBe('2')
      expect(decls.get('box-sizing')).toBe('border-box')
    }
  })

  it('表头层叠：thead 行 z-index 3 压过冻结 td z-index 2；冻结表头格 z-index 4 为表头上下文内最高', () => {
    const thead = declarationsBySelector('.dashboard-panel__thead')
    expect(thead.get('position')).toBe('sticky')
    expect(thead.get('top')).toBe('0')
    expect(thead.get('z-index')).toBe('3')
    const frozenTdZ = Number(declarationsBySelector('.dashboard-panel .ds-table td.frozen').get('z-index'))
    const theadZ = Number(thead.get('z-index'))
    const frozenThZ = Number(declarationsBySelector('.dashboard-panel .ds-table thead th.frozen').get('z-index'))
    expect(frozenTdZ).toBe(2)
    expect(theadZ).toBeGreaterThan(frozenTdZ)
    expect(frozenThZ).toBe(4)
    expect(frozenThZ).toBeGreaterThan(theadZ)
    // 非冻结表头锚点不设 z-index（不会压过冻结表头格）
    const anchor = declarationsBySelector('.dashboard-panel .ds-table thead th.dashboard-panel__th')
    expect(anchor.get('z-index')).toBeUndefined()
    expect(frozenThZ).toBeGreaterThan(Number(anchor.get('z-index') ?? 0))
  })

  it('冻结列背景不透明：th.frozen / td.frozen 仍为 var(--bg-card)', () => {
    for (const selector of [
      '.dashboard-panel .ds-table th.frozen',
      '.dashboard-panel .ds-table td.frozen',
    ]) {
      const decls = declarationsBySelector(selector)
      expect(decls.get('background')).toBe('var(--bg-card)')
      expect(decls.get('background')).not.toContain('transparent')
    }
  })

  it('差值预警图标样式保留：警示色 token + inline-flex + margin-right；涨跌 / 警示色规则保留', () => {
    const icon = declarationsBySelector('.position-diff-warning-icon')
    expect(icon.get('display')).toBe('inline-flex')
    expect(icon.get('align-items')).toBe('center')
    expect(icon.get('margin-right')).toBe('var(--spacer-2)')
    expect(icon.get('color')).toBe('var(--status-warning-default)')
    expect(declarationsBySelector('.dashboard-panel .ds-table td.diff-pos').get('color'))
      .toBe('var(--color-rise)')
    expect(declarationsBySelector('.dashboard-panel .ds-table td.diff-neg').get('color'))
      .toBe('var(--color-fall)')
    expect(declarationsBySelector('.dashboard-panel .ds-table td.position-diff-warning').get('color'))
      .toBe('var(--status-warning-default)')
  })

  it('#1305：差值图标改 warning-fill 后样式仍为警示色 / 左间距，CSS 不再引用旧 Close 图标', () => {
    const icon = declarationsBySelector('.position-diff-warning-icon')
    expect(icon.get('display')).toBe('inline-flex')
    expect(icon.get('align-items')).toBe('center')
    expect(icon.get('margin-right')).toBe('var(--spacer-2)')
    expect(icon.get('color')).toBe('var(--status-warning-default)')
    // 12px 尺寸由 DashboardView 的 `<Icon :size="12">` 内联给出（DashboardView.spec 断言）
    expect(SOURCE).not.toMatch(/\bClose\b/)
    expect(SOURCE).not.toContain('Close.svg')
  })

  it('首列强调字重规则仍在：.dashboard-panel__cell-strong 用 --font-weight-medium', () => {
    expect(declarationsBySelector('.dashboard-panel__cell-strong').get('font-weight'))
      .toBe('var(--font-weight-medium)')
  })

  it('三表水平内边距与共享引擎口径对齐：共享基础规则 --spacer-10 ×2 = 24px（无面板特例覆盖）', () => {
    // #1232：24px 口径收进三表共享基础规则（表头 / dense / normal 数据格），不再靠
    // `.dashboard-panel--position` 特例叠加；持仓表渲染值不变，委托 / 资金表同源对齐。
    expect(declarationsBySelector('.dashboard-panel .ds-table thead th').get('padding'))
      .toBe('0 var(--spacer-10)')
    expect(declarationsBySelector('.dashboard-panel .ds-table--dense tbody td').get('padding'))
      .toBe('var(--spacer-6) var(--spacer-10)')
    expect(declarationsBySelector('.dashboard-panel .ds-table--normal tbody td').get('padding'))
      .toBe('var(--spacer-6) var(--spacer-10)')
    // 特例覆盖已删除：任何带 `.dashboard-panel--position` 的表格规则都不得再声明 padding
    const root = postcss.parse(SOURCE, { from: DASHBOARD_CSS })
    const positionPaddingRules: string[] = []
    root.walkRules((rule) => {
      for (const selector of rule.selectors.map(item => item.trim())) {
        if (!/dashboard-panel--position/.test(selector) || !/\.ds-table/.test(selector)) continue
        rule.walkDecls(/^padding(-left|-right|-inline(-start|-end))?$/, (decl) => {
          positionPaddingRules.push(`${selector} { ${decl.prop}: ${decl.value} }`)
        })
      }
    })
    expect(positionPaddingRules, `持仓面板仍有表格内边距特例覆盖：\n${positionPaddingRules.join('\n')}`).toEqual([])
    // 与 TableTextCell 的 maxWidth = width − 24 同源：--spacer-10 必须确实是 12px
    const tokens = readFileSync(DESIGN_TOKENS_CSS, 'utf8')
    const match = /--spacer-10:\s*(\d+(?:\.\d+)?)px/.exec(tokens)
    expect(match, 'design-tokens.css 缺 --spacer-10 定义').not.toBeNull()
    expect(Number(match![1]) * 2).toBe(COLUMN_CELL_HORIZONTAL_PADDING)
  })
})

// #1122：仪表盘委托 / 资金表列定制（父 spec #1117）。仪表盘两表改为数据驱动 + 可选列宽
// 微调后，表头单元格需要定位锚点（position: relative）；列宽手柄自 #1175 起改由共享组件
// `ColumnResizeHandle.vue` 承担，样式在 components.css 的 `.ds-col-resizer`（dashboard.css
// 不再定义仪表盘专用 resizer）。jsdom 无布局引擎，只能对规则体 / 声明做断言。
describe('#1122 仪表盘列宽手柄与表头锚点（CSS 规则文本）', () => {
  it('表头单元格是列宽手柄的定位锚点：th.dashboard-panel__th position: relative；冻结列仍 sticky + left 动态偏移', () => {
    // 契约选择器：表头锚点 position: relative（冻结首列需保持 sticky 定位包含块）
    expect(declarationsBySelector('.dashboard-panel .ds-table thead th.dashboard-panel__th').get('position'))
      .toBe('relative')
    const frozen = declarationsBySelector('.dashboard-panel .ds-table th.frozen')
    expect(frozen.get('position')).toBe('sticky')
    expect(frozen.get('left')).toBe('var(--frozen-column-offset, 0)')
    // 冻结表头带 dashboard-panel__th 时不得被锚点 relative 覆盖（否则首列不再吸左）
    const frozenAnchor = declarationsBySelector('.dashboard-panel .ds-table thead th.dashboard-panel__th.frozen')
    expect(frozenAnchor.get('position')).toBe('sticky')
  })

  it('共享列宽手柄（components.css .ds-col-resizer）绝对定位贴右边界：6px 热区 + col-resize 光标 + 透明右描边；仪表盘旧 resizer 已移除', () => {
    const decls = declarationsBySelector('.ds-col-resizer', COMPONENTS_SOURCE, COMPONENTS_CSS)
    expect(decls.get('position')).toBe('absolute')
    expect(decls.get('top')).toBe('0')
    expect(decls.get('right')).toBe('0')
    expect(decls.get('bottom')).toBe('0')
    expect(decls.get('width')).toBe('6px')
    expect(decls.get('cursor')).toBe('col-resize')
    expect(decls.get('border-right')).toBe('1px solid transparent')
    // 单元格省略号容器约定也在共享样式里（#1175）：overflow hidden + ellipsis + nowrap
    const cellText = declarationsBySelector('.ds-table__cell-text', COMPONENTS_SOURCE, COMPONENTS_CSS)
    expect(cellText.get('display')).toBe('block')
    expect(cellText.get('min-width')).toBe('0')
    expect(cellText.get('overflow')).toBe('hidden')
    expect(cellText.get('text-overflow')).toBe('ellipsis')
    expect(cellText.get('white-space')).toBe('nowrap')
    // dashboard.css 不再保留已移除的仪表盘专用 resizer 选择器
    const dashboardRoot = postcss.parse(SOURCE, { from: DASHBOARD_CSS })
    const legacySelectors: string[] = []
    dashboardRoot.walkRules((rule) => {
      for (const selector of rule.selectors.map(item => item.trim())) {
        if (/dashboard-panel__resizer/.test(selector)) legacySelectors.push(selector)
      }
    })
    expect(legacySelectors, `dashboard.css 仍保留旧 resizer 选择器：\n${legacySelectors.join('\n')}`).toEqual([])
  })

  it('共享手柄 hover / focus-visible 给出可见反馈（变色，components.css）', () => {
    const root = postcss.parse(COMPONENTS_SOURCE, { from: COMPONENTS_CSS })
    const selectors = [
      '.ds-col-resizer:hover',
      '.ds-col-resizer:focus-visible',
    ]
    const declarations = new Map(selectors.map(selector => [selector, [] as string[]]))
    root.walkRules((rule) => {
      for (const selector of rule.selectors.map(item => item.trim())) {
        if (!declarations.has(selector)) continue
        rule.walkDecls((decl) => {
          declarations.get(selector)!.push(`${decl.prop}: ${decl.value.trim()}`)
        })
      }
    })
    const colorChange = /^(background|background-color|border-right-color|color|box-shadow|opacity)$/
    for (const selector of selectors) {
      const decls = declarations.get(selector)!
      expect(decls.length, `components.css 缺少 ${selector} 的样式声明`).toBeGreaterThan(0)
      expect(
        decls.some(decl => colorChange.test(decl.split(':')[0]!.trim())),
        `${selector} 必须给出可见反馈（变色 / 描边 / 透明度），实际：${decls.join('; ')}`,
      ).toBe(true)
    }
  })

  it('表头锚点规则收进 dashboard 作用域、共享手柄在 components.css 且 0 处 !important，既有作用域谓词仍全绿', () => {
    const root = postcss.parse(SOURCE, { from: DASHBOARD_CSS })
    const selectors: string[] = []
    const unscoped: string[] = []
    let important = 0
    root.walkRules((rule) => {
      if (!/dashboard-panel__th/.test(rule.selector)) return
      for (const selector of rule.selectors) {
        const trimmed = selector.trim()
        selectors.push(trimmed)
        if (!DASHBOARD_SCOPE.test(trimmed)) unscoped.push(trimmed)
      }
      rule.walkDecls((decl) => {
        if (decl.important) important += 1
      })
    })
    expect(selectors.length).toBeGreaterThan(0)
    expect(unscoped, `列宽手柄 / 表头规则未带 dashboard 作用域：\n${unscoped.join('\n')}`).toEqual([])
    expect(important, '列宽手柄 / 表头规则出现 !important').toBe(0)
    expect(unscopedComponentSelectors(root)).toEqual([])
    expect(importantDeclarations(root)).toEqual([])

    // 共享手柄：components.css 中 `.ds-col-resizer` 基础 + hover + focus-visible 三条规则齐全且 0 处 !important
    const componentsRoot = postcss.parse(COMPONENTS_SOURCE, { from: COMPONENTS_CSS })
    const resizerSelectors: string[] = []
    let resizerImportant = 0
    componentsRoot.walkRules((rule) => {
      const matched = rule.selectors
        .map(item => item.trim())
        .filter(item => /^\.ds-col-resizer(?::hover|:focus-visible)?$/.test(item))
      if (matched.length === 0) return
      resizerSelectors.push(...matched)
      rule.walkDecls((decl) => {
        if (decl.important) resizerImportant += 1
      })
    })
    expect(resizerSelectors).toEqual(expect.arrayContaining([
      '.ds-col-resizer',
      '.ds-col-resizer:hover',
      '.ds-col-resizer:focus-visible',
    ]))
    expect(resizerImportant, '共享列宽手柄规则出现 !important').toBe(0)
  })

  it('#1232：触摸主指针块不再解除备选冻结列吸附（动态首列冻结 / 操作列排首位双冻结已移除）', () => {
    const block = mediaBlock('(pointer: coarse)')
    const coarseRoot = postcss.parse(`@media (pointer: coarse) {${block}}`)
    const unstickSelectors: string[] = []
    coarseRoot.walkRules((rule) => {
      let positionStatic = false
      rule.walkDecls('position', (decl) => {
        if (decl.value.trim() === 'static') positionStatic = true
      })
      if (!positionStatic) return
      unstickSelectors.push(...rule.selectors.map(selector => selector.trim()))
    })
    expect(unstickSelectors, `pointer: coarse 仍保留冻结解除规则：\n${unstickSelectors.join('\n')}`).toEqual([])
    // 操作列在粗指针下的显隐规则仍在（display: table-cell 只属于操作列）
    expect(block).toContain(ORDERS_OP_COL)
    expect(block).toContain('display: table-cell')
    // 旧解除选择器已从整份 CSS 删除（不仅是不在媒体块内）
    expect(SOURCE).not.toContain('.dashboard-panel__op-col:first-child ~ th.frozen')
    expect(SOURCE).not.toContain('.dashboard-panel__op-col:first-child ~ td.frozen')
    // 其它媒体块仍不碰操作列（既有守卫仍绿）
    expect(opColInNonCoarseMediaSelectors(postcss.parse(SOURCE, { from: DASHBOARD_CSS }))).toEqual([])
  })
})

// #1232：委托 / 资金表固定核心首列与显示统一（父 spec #1228）。jsdom 无布局引擎，CSS 侧
// 只断言规则形态：单列冻结回退 0 偏移、无第二列冻结 / 解除规则、均价深色例外移除、三表统一 24px。
describe('#1232 委托 / 资金表固定首列与显示统一（CSS 规则文本）', () => {
  it('冻结规则回退 0 偏移（单列冻结不需内联变量）：th / td.frozen 仍 sticky + left var(--frozen-column-offset, 0)', () => {
    for (const selector of [
      '.dashboard-panel .ds-table th.frozen',
      '.dashboard-panel .ds-table td.frozen',
    ]) {
      const decls = declarationsBySelector(selector)
      expect(decls.get('position')).toBe('sticky')
      // 单列冻结（委托合约 / 资金账户）不绑 --frozen-column-offset，回退 0 即吸左
      expect(decls.get('left')).toBe('var(--frozen-column-offset, 0)')
      expect(decls.get('left')).not.toMatch(/^\d+(\.\d+)?px$/)
    }
  })

  it('不再有动态首列冻结 / 多列 sticky 特例：无解除冻结列的 position:static 规则', () => {
    const root = postcss.parse(SOURCE, { from: DASHBOARD_CSS })
    const unstickSelectors: string[] = []
    root.walkRules((rule) => {
      let positionStatic = false
      rule.walkDecls('position', (decl) => {
        if (decl.value.trim() === 'static') positionStatic = true
      })
      if (!positionStatic) return
      for (const selector of rule.selectors.map(item => item.trim())) {
        if (/frozen|op-col/.test(selector)) unstickSelectors.push(selector)
      }
    })
    expect(unstickSelectors, `dashboard.css 仍解除冻结列吸附：\n${unstickSelectors.join('\n')}`).toEqual([])
  })

  it('均价列 cell-inherit 深色例外移除；普通缩字 / 弱化 / 首列强调字重规则保留', () => {
    expect(SOURCE).not.toContain('cell-inherit')
    // 其余数据格统一走普通文字色 / 弱化 / 次要色；首列强调字重（500）保留
    expect(declarationsBySelector('.dashboard-panel .ds-table td.cell-muted').get('color'))
      .toBe('var(--text-tertiary)')
    expect(declarationsBySelector('.dashboard-panel .ds-table td.cell-text--secondary').get('color'))
      .toBe('var(--text-secondary)')
    expect(declarationsBySelector('.dashboard-panel__cell-strong').get('font-weight'))
      .toBe('var(--font-weight-medium)')
  })

  it('三表共享 24px 水平内边距基础规则（thead / dense / normal），委托 / 资金不再依赖面板特例', () => {
    expect(declarationsBySelector('.dashboard-panel .ds-table thead th').get('padding'))
      .toBe('0 var(--spacer-10)')
    expect(declarationsBySelector('.dashboard-panel .ds-table--dense tbody td').get('padding'))
      .toBe('var(--spacer-6) var(--spacer-10)')
    expect(declarationsBySelector('.dashboard-panel .ds-table--normal tbody td').get('padding'))
      .toBe('var(--spacer-6) var(--spacer-10)')
    // 基础规则里不得再出现旧的 --spacer-12 水平内边距
    expect(SOURCE).not.toMatch(/\.dashboard-panel \.ds-table(?: thead th|--dense tbody td|--normal tbody td)[^}]*--spacer-12/s)
  })
})

// #1304：仪表盘表格边框模型（父 spec #1302）。仅仪表盘面板作用域切 separate + border-spacing: 0，
// 全局 `.ds-table` 保持 collapse；1px 底线留在单元格盒模型里，表头 / 行高 / 列宽 / 表宽规则不新增
// 改动（底线着色自 #1368 起改由单元格自绘 inset box-shadow 承担，见下方 #1368 段）。
// jsdom 无布局引擎，像素级验收按 AC 在真实浏览器进行（`⏳`）。
describe('#1304 仪表盘表格边框模型（CSS 规则文本）', () => {
  it('仪表盘面板作用域表格：border-collapse: separate + border-spacing: 0', () => {
    const decls = declarationsBySelector('.dashboard-panel .ds-table')
    expect(decls.get('border-collapse')).toBe('separate')
    expect(decls.get('border-spacing')).toBe('0')
  })

  it('全局 .ds-table 保持 collapse（不迁移全站表格）；dashboard.css 内 border-collapse 只在面板作用域出现', () => {
    const globalDecls = declarationsBySelector('.ds-table', COMPONENTS_SOURCE, COMPONENTS_CSS)
    expect(globalDecls.get('border-collapse')).toBe('collapse')
    expect(globalDecls.get('border-spacing')).toBeUndefined()

    const root = postcss.parse(SOURCE, { from: DASHBOARD_CSS })
    const collapses: string[] = []
    root.walkDecls('border-collapse', (decl) => {
      const rule = decl.parent as Rule
      for (const selector of rule.selectors) collapses.push(`${selector.trim()}: ${decl.value.trim()}`)
    })
    expect(collapses).toEqual(['.dashboard-panel .ds-table: separate'])
    const spacings: string[] = []
    root.walkDecls('border-spacing', (decl) => {
      const rule = decl.parent as Rule
      for (const selector of rule.selectors) spacings.push(`${selector.trim()}: ${decl.value.trim()}`)
    })
    expect(spacings).toEqual(['.dashboard-panel .ds-table: 0'])
  })

  it('表头 / 单元格 / 冻结列的 1px 底线仍留在盒模型（separate 下随 sticky 表头与冻结列移动），着色由 #1368 自绘承担', () => {
    expect(declarationsBySelector('.dashboard-panel .ds-table thead th').get('border-bottom'))
      .toBe('1px solid transparent')
    expect(declarationsBySelector('.dashboard-panel .ds-table tbody td').get('border-bottom'))
      .toBe('1px solid transparent')
    // 冻结列不再重声明 border-bottom：从共享规则继承同一条 1px 底线（#1368）
    expect(declarationsBySelector('.dashboard-panel .ds-table th.frozen').get('border-bottom'))
      .toBeUndefined()
    // 几何不变量保持：表头高 28px、首列 / 三表 24px 内边距不改
    expect(declarationsBySelector('.dashboard-panel .ds-table thead th').get('height')).toBe('28px')
    expect(declarationsBySelector('.dashboard-panel .ds-table thead th').get('padding'))
      .toBe('0 var(--spacer-10)')
    // 表头 sticky 仍在（底线可见依赖 separate 下单元格 paint 随 sticky 表头 / 冻结列移动）
    expect(declarationsBySelector('.dashboard-panel__thead').get('position')).toBe('sticky')
    expect(declarationsBySelector('.dashboard-panel__thead').get('top')).toBe('0')
  })
})

// #1368：仪表盘三表冻结列网格线（父 spec #1366 问题 1）。持仓表冻结前两列、委托 / 资金固定首列
// 共用 sticky 规则；旧规则里的 `will-change: transform` 会让每个冻结单元格各自成为合成层——假定成因
// （待 ⏳ 真机 100% / 125% / 150% 缩放验收确认）：分数像素下 1px 底线被层取整吃掉（隔行消失）。
// 修复走主流 CSS：去掉合成层触发属性 + separate 模型下由单元格用 inset box-shadow 自绘底线
// （阴影画在盒内、随单元格 paint 与 sticky 移动），三表共享同一条面板作用域规则；不引第三方表格库、
// 不做 JS 贴线、网格线颜色 token 不变。jsdom 无布局引擎，缩放 / 滚动像素验收按 AC 在真实浏览器
// 进行（`⏳`）。
describe('#1368 仪表盘三表冻结列网格线连续（CSS 规则文本）', () => {
  const GRIDLINE_SHADOW = 'inset 0 -1px 0 var(--border-neutral-l1)'
  /** 触发独立合成层 / 分数像素取整的属性（冻结列不得声明） */
  const COMPOSITING_PROPS = new Set([
    'will-change',
    'transform',
    'translate',
    'scale',
    'rotate',
    'filter',
    'backdrop-filter',
    'perspective',
    'contain',
    'content-visibility',
    'backface-visibility',
    'opacity',
  ])

  it('冻结列不再形成独立合成层：表格单元格 / 冻结列规则无 will-change / transform / filter / contain 等属性，dashboard.css 无 will-change 声明', () => {
    const root = postcss.parse(SOURCE, { from: DASHBOARD_CSS })
    const offenders: string[] = []
    const willChanges: string[] = []
    root.walkRules((rule) => {
      const touchesTableCells = rule.selectors.some((item) => {
        const selector = item.trim()
        return /\.frozen\b/.test(selector)
          || (/\.ds-table\b/.test(selector) && /(^|[\s>+~])(th|td)\b/.test(selector))
      })
      rule.walkDecls((decl) => {
        // 属性名大小写不敏感（CSS 规范）：统一小写后再判定，避免 WILL-CHANGE 漏判
        const prop = decl.prop.trim().toLowerCase()
        if (prop === 'will-change') willChanges.push(`${rule.selector.trim()} { ${prop}: ${decl.value.trim()} }`)
        if (!touchesTableCells || !COMPOSITING_PROPS.has(prop)) return
        offenders.push(`${rule.selector.trim()} { ${prop}: ${decl.value.trim()} }`)
      })
    })
    expect(offenders, `表格单元格 / 冻结列仍声明合成层触发属性（分数像素下会吃掉 1px 底线）：\n${offenders.join('\n')}`)
      .toEqual([])
    expect(willChanges, `dashboard.css 出现 will-change 声明：\n${willChanges.join('\n')}`).toEqual([])
  })

  it('单元格自绘连续底线：表头 / 单元格共用一条 inset box-shadow，冻结列不另写底线；1px 仍留在盒模型', () => {
    for (const selector of [
      '.dashboard-panel .ds-table thead th',
      '.dashboard-panel .ds-table tbody td',
    ]) {
      const decls = declarationsBySelector(selector)
      expect(decls.get('box-shadow')).toBe(GRIDLINE_SHADOW)
      // 1px 仍由透明 border 占位（表头高 28px、数据行 35px 不变），可见线只由盒内阴影画
      expect(decls.get('border-bottom')).toBe('1px solid transparent')
    }
    // 冻结列规则不重声明 border-bottom / box-shadow：同一底线从共享规则继承
    for (const selector of [
      '.dashboard-panel .ds-table th.frozen',
      '.dashboard-panel .ds-table td.frozen',
    ]) {
      const decls = declarationsBySelector(selector)
      expect(decls.get('border-bottom')).toBeUndefined()
      expect(decls.get('box-shadow')).toBeUndefined()
    }
  })

  it('三表共用同一条面板作用域规则：表格 box-shadow 只在共享选择器出现，无面板特例 / 行状态特例，颜色 token 不变', () => {
    const root = postcss.parse(SOURCE, { from: DASHBOARD_CSS })
    const gridlines: { selector: string; value: string }[] = []
    root.walkDecls('box-shadow', (decl) => {
      const rule = decl.parent as Rule
      for (const selector of rule.selectors.map((item) => item.trim())) {
        if (!/\.ds-table/.test(selector)) continue
        gridlines.push({ selector, value: decl.value.trim() })
      }
    })
    expect(gridlines.map((entry) => entry.selector).sort()).toEqual([
      '.dashboard-panel .ds-table tbody td',
      '.dashboard-panel .ds-table thead th',
    ])
    // 线色 token 不变：--border-neutral-l1（不硬编码色值，不换背景 token / 其它边框 token）
    expect(gridlines.every((entry) => entry.value === GRIDLINE_SHADOW)).toBe(true)
    // 三个面板（position / fund / orders）共用 .dashboard-panel 作用域，不出现任一单表面板特例
    expect(gridlines.some((entry) => /dashboard-panel--/.test(entry.selector))).toBe(false)
    // 空表 / 单行 / 多行同一规则：底线不挂在 :last-child / :first-child / tr+tr 等行状态上
    expect(gridlines.every((entry) => !/:(last|first|only|nth)-child|\+\s*tr/.test(entry.selector))).toBe(true)
  })
})

describe('作用域谓词的反向自证（防止恒绿）', () => {
  it('违规样例被判红', () => {
    const root = postcss.parse(`
      .ds-table { font-size: var(--body-xs-font-size); }
      .ds-table thead th { text-transform: none; }
      .ds-tag--alert { color: var(--status-alert-default); }
      .dashboard-panel .ds-table { width: 100%; }
    `)
    const offenders = unscopedComponentSelectors(root)
    // 4 条选择器里只有 1 条合规；另 3 条必须全部被点名
    expect(offenders).toHaveLength(3)
    expect(offenders.some((entry) => entry.endsWith(': .ds-table'))).toBe(true)
    expect(offenders.some((entry) => entry.endsWith(': .ds-table thead th'))).toBe(true)
    expect(offenders.some((entry) => entry.endsWith(': .ds-tag--alert'))).toBe(true)
  })

  it('合规样例被判绿', () => {
    const root = postcss.parse(`
      .dashboard-panel .ds-table { width: 100%; }
      .dashboard-panel .ds-table thead th { text-transform: none; }
      .dashboard-panel__hd .ds-alert__icon { margin-top: 0; }
      .order-status-icon { color: var(--status-success-default); }
    `)
    expect(unscopedComponentSelectors(root)).toEqual([])
  })

  it('#349 谓词①：!important 违规样例被判红、合规样例被判绿', () => {
    const bad = postcss.parse(`
      .dashboard-panel { flex: none !important; }
      .dashboard-panel .ds-table td { color: var(--text-tertiary) !important; }
      .dashboard-panel .ds-table th { border-bottom: 1px solid var(--border-neutral-l1); }
    `)
    const offenders = importantDeclarations(bad)
    // 2 条违规必须全部点名（第 3 条无 !important 不得误报）
    expect(offenders).toHaveLength(2)
    expect(offenders[0]).toContain('flex: none !important')
    expect(offenders[1]).toContain('color: var(--text-tertiary) !important')

    const good = postcss.parse(`.dashboard-panel { flex: none; }`)
    expect(importantDeclarations(good)).toEqual([])
  })

  it('#349 谓词②：背景 token 当边框的违规样例被判红、合规样例被判绿', () => {
    const bad = postcss.parse(`
      .dashboard-panel .ds-table th { border-bottom: 1px solid var(--bg-base-secondary); }
      .dashboard-panel .ds-table td { border: 1px solid var(--bg-overlay-l2); }
      .dashboard-panel__hd { border-bottom-color: var(--bg-card); }
      .dashboard-panel .ds-table td { outline: 1px solid var(--bg-base-tertiary); }
      .dashboard-panel .ds-table { border-color: var(--bg-brand); }
    `)
    const offenders = backgroundTokenBorders(bad)
    // 4 条用背景 token 的（含简写 border / 长写 border-color / outline）必须点名；
    // 第 5 条 border-color: var(--bg-brand) 是「边框与底色同色」的既有设计，谓词不区分
    // 语义，故也在此列出 —— 真正的守卫范围是 dashboard.css 本身（该文件无此类设计）。
    expect(offenders).toHaveLength(5)
    expect(offenders.some((entry) => entry.includes('border-bottom: 1px solid var(--bg-base-secondary)'))).toBe(true)
    expect(offenders.some((entry) => entry.includes('border: 1px solid var(--bg-overlay-l2)'))).toBe(true)
    expect(offenders.some((entry) => entry.includes('border-bottom-color: var(--bg-card)'))).toBe(true)
    expect(offenders.some((entry) => entry.includes('outline: 1px solid var(--bg-base-tertiary)'))).toBe(true)

    const good = postcss.parse(`
      .dashboard-panel .ds-table th { border-bottom: 1px solid var(--border-neutral-l1); }
      .dashboard-panel .ds-table td { border-color: var(--border-neutral-l2); }
    `)
    expect(backgroundTokenBorders(good)).toEqual([])
  })

  it('#1076 谓词①：未排除消息面板的禁选违规样例被判红、合规样例被判绿', () => {
    const bad = postcss.parse(`
      .dashboard-panel .ds-table,
      .dashboard-panel .ds-table thead { user-select: none; -webkit-user-select: none; }
      .dashboard-panel .ds-table td { -webkit-user-select: none; }
      .dashboard-panel .ds-table td { user-select: text; }
    `)
    const offenders = unexcludedSelectionNoneSelectors(bad)
    // 前两条规则 3 个选择器必须全部点名；第三条是 text 不是 none，不得误报
    expect(offenders).toHaveLength(3)
    expect(offenders.some(entry => entry.endsWith(': .dashboard-panel .ds-table'))).toBe(true)
    expect(offenders.some(entry => entry.endsWith(': .dashboard-panel .ds-table thead'))).toBe(true)
    expect(offenders.some(entry => entry.endsWith(': .dashboard-panel .ds-table td'))).toBe(true)

    const good = postcss.parse(`
      .dashboard-panel:not(.dashboard-panel--messages) { user-select: none; -webkit-user-select: none; }
      .dashboard-panel--position .dashboard-panel__op-col { user-select: none; }
      .dashboard-panel--messages { user-select: text; }
    `)
    expect(unexcludedSelectionNoneSelectors(good)).toEqual([])
  })

  it('#1076 谓词②：表单控件 / 消息面板之外放开文本选择的违规样例被判红、合规样例被判绿', () => {
    const bad = postcss.parse(`
      .dashboard-panel .ds-table td { user-select: text; -webkit-user-select: text; }
      .dashboard-panel .dashboard-panel__table td { user-select: text; }
      .dashboard-panel .ds-table th { user-select: none; }
    `)
    const offenders = unexpectedTextSelectionSelectors(bad)
    expect(offenders).toHaveLength(2)
    expect(offenders[0]).toContain('.dashboard-panel .ds-table td')
    expect(offenders[1]).toContain('.dashboard-panel .dashboard-panel__table td')

    const good = postcss.parse(`
      .dashboard-panel:not(.dashboard-panel--messages) :is(input, textarea, select, [contenteditable]) { user-select: text; }
      .dashboard-panel--messages .dashboard-panel__msg-text { user-select: text; }
      .dashboard-panel .ds-table td { user-select: none; }
    `)
    expect(unexpectedTextSelectionSelectors(good)).toEqual([])
  })

  it('#1076 谓词③：user-select 未带仪表盘作用域的违规样例被判红、合规样例被判绿', () => {
    const bad = postcss.parse(`
      .td-orders td { user-select: none; }
      td { -webkit-user-select: text; }
      .dashboard-panel .ds-table { user-select: none; }
    `)
    const offenders = unscopedUserSelectSelectors(bad)
    expect(offenders).toHaveLength(2)
    expect(offenders.some(entry => entry.endsWith(': .td-orders td'))).toBe(true)
    expect(offenders.some(entry => entry.endsWith(': td'))).toBe(true)

    const good = postcss.parse(`
      .dashboard-panel:not(.dashboard-panel--messages) { user-select: none; }
      .dashboard-panel:not(.dashboard-panel--messages) :is(input, textarea) { user-select: text; }
      .dashboard-panel--orders .dashboard-panel__op-col { user-select: none; }
    `)
    expect(unscopedUserSelectSelectors(good)).toEqual([])
  })

  it('#1076 谓词④：顶层/非粗指针媒体归因能区分违规与合规样例', () => {
    const badMedia = postcss.parse(`
      @media (max-width: 767.98px) {
        .dashboard-panel--orders .dashboard-panel__op-col { display: table-cell; }
      }
      @media (max-height: 600px) {
        .dashboard-panel--position .dashboard-panel__op-col { display: none; }
      }
      @media (max-width: 767.98px) {
        .dashboard-panel--fund th:last-child { display: none; }
      }
      @media (pointer: coarse) {
        .dashboard-panel--orders .dashboard-panel__op-col { display: table-cell; }
      }
    `)
    const offenders = opColInNonCoarseMediaSelectors(badMedia)
    expect(offenders).toHaveLength(3)
    expect(offenders[0]).toContain('@media (max-width: 767.98px)')
    expect(offenders[1]).toContain('@media (max-height: 600px)')
    expect(offenders[2]).toContain('.dashboard-panel--fund th:last-child')

    const goodMedia = postcss.parse(`
      @media (pointer: coarse) {
        .dashboard-panel--position .dashboard-panel__op-col { display: table-cell; }
      }
    `)
    expect(opColInNonCoarseMediaSelectors(goodMedia)).toEqual([])

    // 顶层判定：媒体块内的 display:none 不得被当成顶层基础规则
    const hiddenInMedia = postcss.parse(`
      @media (max-width: 767.98px) {
        .dashboard-panel--orders .dashboard-panel__op-col { display: none; }
      }
    `)
    expect(topLevelDisplaySelectors(hiddenInMedia, 'none')).toEqual([])
    const hiddenAtTop = postcss.parse('.dashboard-panel--orders .dashboard-panel__op-col { display: none; }')
    expect(topLevelDisplaySelectors(hiddenAtTop, 'none')).toEqual([ORDERS_OP_COL])
  })
})
