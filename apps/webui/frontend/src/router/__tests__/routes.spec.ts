import { describe, it, expect } from 'vitest'
import { appRoutes, navItems } from '../routes'

// #207 C4：占位页路由在导航上必须标出「开发中」，且实现完成的页面不得被误标。
// 单测直接锁路由表事实（Sidebar 渲染断言在 SidebarNavWip.spec.ts）。
//
// #251：/trading 已由 PlaceholderView 换成真实账户配置页（TradingAccountsView）；
// #587：/risk 已由 PlaceholderView 换成合规风控页（RiskView）；
// #698：/data 已由 PlaceholderView 换成数据浏览器页（DataView）；
// #1006：/strategy 已由 PlaceholderView 换成策略管理页（StrategyView）——占位页清零；
// #737：/settlement 占位路由删除（历史交易数据改由 /trading-data 的交易日选择器直查，
// ADR 0079 决策 6）。
// 已交付页面依次从占位页清单移出并加入「已实现页面」白名单——事实更新而不是放宽断言：
// 下面的「wip 与 component 指向 PlaceholderView 一致」用**精确集合比对**守住
// 「新增占位页必须登记 wip、替换占位页必须摘掉 wip」。
const PLACEHOLDER_PATHS: string[] = []

describe('路由 navItems 的 wip 标记（#207 C4）', () => {
  it('剩余占位页路由全部带 meta.wip，并在 navItems 上透传', () => {
    for (const path of PLACEHOLDER_PATHS) {
      const route = appRoutes.find(r => r.path === path)
      expect(route, `缺少路由 ${path}`).toBeTruthy()
      expect(route!.meta?.wip, `${path} 缺少 meta.wip`).toBe(true)

      const nav = navItems.find(n => n.route === path)
      expect(nav, `navItems 缺少 ${path}`).toBeTruthy()
      expect(nav!.wip).toBe(true)
    }
  })

  it('已实现页面的导航项不得带 wip（否则「开发中」标注会变成噪音）', () => {
    // /trading（#251）：账户配置页已交付，页面不是占位页 → 不得带 wip
    // /trading-data（#246）：委托 tab 已交付，页面不是占位页 → 不得带 wip
    // /risk（#587）：合规风控页已交付，页面不是占位页 → 不得带 wip
    // /data（#698）：数据浏览器页已交付，页面不是占位页 → 不得带 wip
    // /strategy（#1006）：策略管理页已交付，页面不是占位页 → 不得带 wip
    const implemented = ['/', '/market-sources', '/trading', '/trading-data', '/strategy', '/risk', '/data', '/logs', '/monitor', '/user-management', '/settings']
    for (const path of implemented) {
      const nav = navItems.find(n => n.route === path)
      expect(nav, `navItems 缺少 ${path}`).toBeTruthy()
      expect(nav!.wip, `${path} 不应标 wip`).toBeUndefined()
    }
  })

  it('/trading 指向真实账户配置页（不再复用 PlaceholderView）', () => {
    const route = appRoutes.find(r => r.path === '/trading')
    expect(route).toBeTruthy()
    expect(typeof route!.component).toBe('function')
    expect(String(route!.component)).toContain('TradingAccountsView')
    expect(String(route!.component)).not.toContain('PlaceholderView')
  })

  it('/risk 指向真实合规风控页（#587，不再复用 PlaceholderView）', () => {
    const route = appRoutes.find(r => r.path === '/risk')
    expect(route).toBeTruthy()
    expect(typeof route!.component).toBe('function')
    expect(String(route!.component)).toContain('RiskView')
    expect(String(route!.component)).not.toContain('PlaceholderView')
  })

  it('/data 指向真实数据管理页（#698，不再复用 PlaceholderView）', () => {
    const route = appRoutes.find(r => r.path === '/data')
    expect(route).toBeTruthy()
    expect(typeof route!.component).toBe('function')
    expect(String(route!.component)).toContain('DataView')
    expect(String(route!.component)).not.toContain('PlaceholderView')
  })

  it('/strategy 指向真实策略管理页（#1006，不再复用 PlaceholderView）', () => {
    const route = appRoutes.find(r => r.path === '/strategy')
    expect(route).toBeTruthy()
    expect(typeof route!.component).toBe('function')
    expect(String(route!.component)).toContain('StrategyView')
    expect(String(route!.component)).not.toContain('PlaceholderView')
    expect(route!.meta?.title).toBe('策略管理')
    expect(route!.meta?.icon).toBe('workflow')
    expect(route!.meta?.wip).toBeUndefined()
  })

  it('wip 与「component 指向 PlaceholderView」一致（防止占位页新增/替换后漏标）', () => {
    const placeholderRoutes = appRoutes.filter(r =>
      typeof r.component === 'function'
      && String(r.component).includes('PlaceholderView'))
    const placeholderPaths = placeholderRoutes.map(r => r.path).sort()
    expect(placeholderPaths).toEqual([...PLACEHOLDER_PATHS].sort())

    const wipPaths = navItems.filter(n => n.wip === true).map(n => n.route).sort()
    expect(wipPaths).toEqual(placeholderPaths)
  })

  it('/settlement 占位路由已删除（#737：历史数据由交易数据页直查，不再有结算页）', () => {
    expect(appRoutes.some(r => r.path === '/settlement')).toBe(false)
    expect(navItems.some(n => n.route === '/settlement')).toBe(false)
    // 侧栏不再有「结算」导航项（路由派生，删除路由即消失）
    expect(navItems.some(n => n.label === '结算')).toBe(false)
  })

  // #847 AC5：非管理员要能看到只读的「日志」页签——/settings 不能继续是 admin-only 路由，
  // 否则该页签与只读提示在生产里永远不可达（事件通道 / WebUI / 主进程由页面内按角色隐藏）。
  it('/settings 对已登录用户开放，且导航项不对非管理员隐藏（#847）', () => {
    const route = appRoutes.find(r => r.path === '/settings')
    expect(route).toBeTruthy()
    expect(route!.meta?.requiresAdmin).toBeUndefined()

    const nav = navItems.find(n => n.route === '/settings')
    expect(nav, 'navItems 缺少 /settings').toBeTruthy()
    expect(nav!.adminOnly).toBeUndefined()
  })
})

// ===== #846：数据管理拆成三块整页，子页不进一级导航（ADR 0083）=====
// 一级导航由路由表派生：任何「非 public + 带 title」的路由都会自动变成侧边栏条目。
// 凭据页 / 导入页是 `/data` 的子内容，靠 meta.hideInNav 从派生里剔除。
//
// 断言强度说明（审查 #846）：`navItems` 的定义就是「非 public + title + !hideInNav」，
// 所以「拿 navItems 反查漏标」是恒真写法（永远不会红）。这里改为拿**固定的
// PRIMARY_NAV_PATHS 清单**当基准——新增带标题路由时，它要么被显式加进这份一级导航清单
// （并同步改侧边栏），要么必须标 hideInNav；漏标会让下面的断言真的变红。
const DATA_SUB_ROUTES = ['/data/providers', '/data/import'] as const

/**
 * 一级导航（侧边栏）的完整条目与顺序：新增一级页必须显式改这份清单。
 * #1120 把「日志」移到「系统设置」之前，其余条目相对顺序不变。
 */
const PRIMARY_NAV_PATHS = [
  '/',
  '/market-sources',
  '/trading',
  '/trading-data',
  '/strategy',
  '/data',
  '/monitor',
  '/risk',
  '/user-management',
  '/logs',
  '/settings',
]

describe('路由表与一级导航分离（#846 / ADR 0083）', () => {
  it('凭据页与导入页是可路由的独立整页，且标了「不参与导航派生」', () => {
    for (const path of DATA_SUB_ROUTES) {
      const route = appRoutes.find(r => r.path === path)
      expect(route, `缺少路由 ${path}`).toBeTruthy()
      expect(route!.meta?.title, `${path} 缺少 meta.title（浏览器标题要能显示）`).toBeTruthy()
      expect(route!.meta?.hideInNav, `${path} 缺少 meta.hideInNav`).toBe(true)
      expect(typeof route!.component).toBe('function')
    }
    expect(String(appRoutes.find(r => r.path === '/data/providers')!.component)).toContain('DataProvidersView')
    expect(String(appRoutes.find(r => r.path === '/data/import')!.component)).toContain('DataImportView')
  })

  it('两个子路由不出现在侧边栏；「数据管理」仍指向数据浏览页', () => {
    for (const path of DATA_SUB_ROUTES) {
      expect(navItems.some(n => n.route === path), `${path} 不该进 navItems`).toBe(false)
    }
    const dataNav = navItems.find(n => n.route === '/data')
    expect(dataNav, 'navItems 缺少 /data').toBeTruthy()
    expect(dataNav!.label).toBe('数据管理')
    expect(String(appRoutes.find(r => r.path === '/data')!.component)).toContain('DataView')
  })

  it('一级导航现有条目与顺序（#1120：「日志」紧邻「系统设置」之前）', () => {
    // 全序 equality 已覆盖「其余条目相对顺序不变」；这里再单独核链接文案的相邻关系
    expect(navItems.map(item => item.route)).toEqual(PRIMARY_NAV_PATHS)
    const labels = navItems.map(item => item.label)
    expect(labels.indexOf('日志')).toBe(labels.indexOf('系统设置') - 1)
  })

  it('一级导航清单之外的路由（子页）必须标 hideInNav（防止将来漏标）', () => {
    // 基准是**固定的** PRIMARY_NAV_PATHS 而不是派生的 navItems：新增带标题的子路由若忘标
    // hideInNav，它会自动混进侧边栏，而下面的断言（以及上一条全序断言）都会真的变红。
    const unregisteredSubRoutes = appRoutes
      .filter(r => !r.meta?.public && !!r.meta?.title)
      .filter(r => !PRIMARY_NAV_PATHS.includes(r.path))
      .filter(r => r.meta?.hideInNav !== true)
      .map(r => r.path)
    expect(
      unregisteredSubRoutes,
      `这些路由不在一级导航清单里却没标 hideInNav（会被自动塞进侧边栏）：${unregisteredSubRoutes.join(', ')}`,
    ).toEqual([])
  })
})

// #1305：导航图标语义统一（父 spec #1302 的 A 版映射）。
// 全表锁定一级导航的图标名（含保留项），改任何一项都必须显式改这份期望；
// 图标文件存在性由 iconNames.spec.ts 校验（navItems → public/icons/builtin）。
describe('一级导航图标语义（#1305 A 版）', () => {
  const EXPECTED_NAV_ICONS: Record<string, string> = {
    '/': 'dashboard',
    '/market-sources': 'connector_added',
    '/trading': 'profile',
    '/trading-data': 'Bar-list',
    '/strategy': 'workflow',
    '/data': 'storage',
    '/monitor': 'monitor-filled',
    '/risk': 'warning_line',
    '/user-management': 'shield',
    '/logs': 'document',
    '/settings': 'settings',
  }

  it('仪表盘/交易账户/交易数据/数据管理/资源监控/访问控制/系统设置 保留；行情源/策略管理/风控/日志 替换为 A 版', () => {
    const actual = Object.fromEntries(navItems.map(item => [item.route, item.icon]))
    expect(actual).toEqual(EXPECTED_NAV_ICONS)
    // 旧图标名不得再残留（尤其 figma / automation / context / ArrowWallRight）
    const icons = navItems.map(item => item.icon)
    for (const old of ['ArrowWallRight', 'automation', 'context', 'figma']) {
      expect(icons, `导航仍引用旧图标 ${old}`).not.toContain(old)
    }
  })
})
