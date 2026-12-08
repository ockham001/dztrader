// 单一路由数据源（设计 §5.4：Sidebar NAV_ITEMS 与 router 路由表双份维护治理）
// appRoutes → router 路由表；navItems → Sidebar 导航项（由 appRoutes 派生，顺序一致）
// 约定：非 public 且带 meta.title 的路由自动进入 Sidebar；requiresAdmin 同步到 adminOnly；
// `meta.wip` 同步到 NavItem.wip（Sidebar 据此渲染「开发中」标签，#207 C4）
import type { RouteRecordRaw } from 'vue-router'

export interface AppRouteMeta {
  title?: string
  icon?: string
  public?: boolean
  requiresAdmin?: boolean
  /**
   * 功能尚未完成（路由指向占位页）。Sidebar 在导航项上渲染「开发中」标签，仍可点入；
   * PlaceholderView 自身也会显示「功能开发中」——本标记让用户**点进去之前**就能看出。
   */
  wip?: boolean
}

export interface NavItem {
  label: string
  icon: string
  route: string
  adminOnly?: boolean
  /** 未完成功能（来自 meta.wip），Sidebar 渲染「开发中」标签 */
  wip?: boolean
}

// 顺序即 Sidebar 展示顺序（对齐原 NAV_ITEMS 顺序；vue-router 按 path 匹配，字面路径顺序无关）
// 404 兜底必须保持最后
// 占位页路由（strategy / settlement）统一带 `wip: true`：
// 它们是尚未实现的两块功能，导航项必须与 PlaceholderView 的「功能开发中」一致。
// /trading（#251）已交付真实账户配置页，不再是占位页 → 不带 wip。
// /data（#698）已交付数据浏览器页（DataView）→ 不带 wip。
// /risk（#587）已交付合规风控页（统计 / 阈值预警 / 暂停 / 批量撤单）→ 不带 wip。
export const appRoutes: RouteRecordRaw[] = [
  { path: '/', name: 'dashboard', component: () => import('@/views/DashboardView.vue'), meta: { title: '仪表盘', icon: 'dashboard' } },
  { path: '/market-sources', name: 'market-sources', component: () => import('@/views/MarketSourcesView.vue'), meta: { title: '行情源', icon: 'ArrowWallRight' } },
  // 交易账户（#251/#439）：交易接口卡片 + 卡片内账户表（ADR 0053，账户表单不选网关），已交付 → 不带 wip
  { path: '/trading', name: 'trading', component: () => import('@/views/TradingAccountsView.vue'), meta: { title: '交易账户', icon: 'profile' } },
  // 交易数据（#246 委托 / #248 成交）：两个 tab 均已交付，不带 wip
  { path: '/trading-data', name: 'trading-data', component: () => import('@/views/TradingDataView.vue'), meta: { title: '交易数据', icon: 'Bar-list' } },
  { path: '/strategy', name: 'strategy', component: () => import('@/views/PlaceholderView.vue'), meta: { title: '策略管理', icon: 'automation', wip: true } },
  { path: '/logs', name: 'logs', component: () => import('@/views/LogsView.vue'), meta: { title: '日志', icon: 'figma' } },
  // 数据管理（#698）：schema 驱动的只读数据浏览器（Dropdown 选表 + 行号映射虚拟滚动），已交付 → 不带 wip
  { path: '/data', name: 'data', component: () => import('@/views/DataView.vue'), meta: { title: '数据管理', icon: 'storage' } },
  { path: '/monitor', name: 'monitor', component: () => import('@/views/MonitorView.vue'), meta: { title: '资源监控', icon: 'monitor-filled' } },
  { path: '/settlement', name: 'settlement', component: () => import('@/views/PlaceholderView.vue'), meta: { title: '结算', icon: 'time', wip: true } },
  // 风控（#574/#587）：合规留证页——报撤单统计 / 重复报单 / 阈值设置与预警 / 暂停交易 / 批量撤单，已交付 → 不带 wip
  { path: '/risk', name: 'risk', component: () => import('@/views/RiskView.vue'), meta: { title: '风控', icon: 'context' } },
  { path: '/user-management', name: 'user-management', component: () => import('@/views/UserManagementView.vue'), meta: { title: '访问控制', icon: 'shield', requiresAdmin: true } },
  { path: '/settings', name: 'settings', component: () => import('@/views/SettingsView.vue'), meta: { title: '系统设置', icon: 'settings', requiresAdmin: true } },
  { path: '/login', name: 'login', component: () => import('@/views/LoginView.vue'), meta: { public: true } },
  { path: '/:pathMatch(.*)*', redirect: '/' },
]

export const navItems: NavItem[] = appRoutes
  .filter((r): r is typeof r & { meta: AppRouteMeta & { title: string } } => !r.meta?.public && !!r.meta?.title)
  .map(r => ({
    label: r.meta.title,
    icon: r.meta.icon ?? '',
    route: r.path,
    adminOnly: r.meta.requiresAdmin,
    wip: r.meta.wip,
  }))
