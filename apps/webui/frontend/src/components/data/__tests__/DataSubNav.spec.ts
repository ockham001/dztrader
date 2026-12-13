import { describe, it, expect } from 'vitest'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { defineComponent } from 'vue'
import { mount } from '@vue/test-utils'
import { createMemoryHistory, createRouter } from 'vue-router'
import DataSubNav from '../DataSubNav.vue'
// 样式规则文本断言与交易数据四 tab / DataView 共用一份实现（#801/#808 收敛）。
import { createStyleRuleBody } from '../../trading/__tests__/styleRuleBody'

// 三块页共享的页面内二级导航（#846 / ADR 0083）。
// jsdom 无布局引擎、scoped style 也不注入，因此「桌面竖向导航 / 平板收窄 / 手机入口列表」
// 三档形态只能从 SFC 源码取规则体做**文本断言**（本仓既有范式，见 styleRuleBody 注释）；
// 真实渲染与断点切换由 viewport-smoke 本地验收覆盖。

const dataSubNavSource = readFileSync(
  join(dirname(fileURLToPath(import.meta.url)), '..', 'DataSubNav.vue'),
  'utf8',
)

const styleRuleBody = createStyleRuleBody(dataSubNavSource, 'DataSubNav.vue')

const Blank = defineComponent({ template: '<div />' })

/** 挂载到指定路由（真实 RouterLink，才能验「当前页高亮」这类行为） */
async function mountAt(path: string) {
  const router = createRouter({
    history: createMemoryHistory(),
    routes: [
      { path: '/data', component: Blank },
      { path: '/data/providers', component: Blank },
      { path: '/data/import', component: Blank },
    ],
  })
  await router.push(path)
  await router.isReady()
  return mount(DataSubNav, { global: { plugins: [router] } })
}

/** 从 SFC 源码里取出某条 @media 的整段规则体（花括号配对，容忍嵌套规则） */
function mediaBlock(query: string): string {
  const start = dataSubNavSource.indexOf(`@media ${query}`)
  expect(start, `缺少 @media ${query}`).toBeGreaterThanOrEqual(0)
  const open = dataSubNavSource.indexOf('{', start)
  let depth = 0
  for (let i = open; i < dataSubNavSource.length; i++) {
    if (dataSubNavSource[i] === '{') depth += 1
    else if (dataSubNavSource[i] === '}') {
      depth -= 1
      if (depth === 0) return dataSubNavSource.slice(open + 1, i)
    }
  }
  throw new Error(`@media ${query} 花括号不配对`)
}

describe('DataSubNav（#846 页面内二级导航）', () => {
  it('三块入口齐全且顺序固定：数据浏览 / 提供商凭据 / 导入合约', async () => {
    const wrapper = await mountAt('/data')
    const links = wrapper.findAll('[data-test="data-subnav-item"]')

    expect(links.map(link => link.text())).toEqual(['数据浏览', '提供商凭据', '导入合约'])
    expect(links.map(link => link.attributes('href')))
      .toEqual(['/data', '/data/providers', '/data/import'])
    expect(wrapper.find('nav').attributes('aria-label')).toBe('数据管理页面导航')
    wrapper.unmount()
  })

  it('当前块高亮且只高亮一项：/data/providers 不会把 /data 也点亮', async () => {
    const wrapper = await mountAt('/data/providers')
    const active = wrapper.findAll('.data-subnav__item.router-link-active')

    expect(active).toHaveLength(1)
    expect(active[0].text()).toBe('提供商凭据')
    wrapper.unmount()
  })

  it('桌面/平板：左侧竖向导航（箭头隐藏，导航栏不参与正文的剩余空间分配）', () => {
    expect(styleRuleBody('.data-subnav-layout')).toContain('display: flex')
    expect(styleRuleBody('.data-subnav-layout')).toContain('flex: 1')
    expect(styleRuleBody('.data-subnav')).toContain('flex-direction: column')
    expect(styleRuleBody('.data-subnav')).toContain('flex: 0 0 176px')
    expect(styleRuleBody('.data-subnav__arrow')).toContain('display: none')
  })

  it('平板（md–lg）同一套导航收窄：rail 变窄、正文变宽', () => {
    const tablet = mediaBlock('(min-width: 768px) and (max-width: 1023.98px)')
    expect(tablet).toContain('flex-basis: 144px')
  })

  it('手机（<768）退化为入口列表：每块一行、行末箭头、触摸目标 44px', () => {
    const mobile = mediaBlock('(max-width: 767.98px)')
    // 导航从「左栏」变成「正文上方的列表」：布局方向翻转
    expect(mobile).toContain('flex-direction: column')
    // 每块一行 + 行末箭头
    expect(mobile).toContain('width: 100%')
    expect(mobile).toContain('display: inline-block')
    // 触摸目标 ≥44px（父 spec #842「触摸目标」规则）
    expect(mobile).toContain('min-height: 44px')
  })
})
