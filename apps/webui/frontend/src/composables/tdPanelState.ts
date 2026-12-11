/**
 * 仪表盘交易面板（持仓 / 资金 / 委托）的空态状态机（#358，委托于 #530 接入；
 * #736 按 ADR 0079 决策 1/2 增加「无在线账户」态；#792 / ADR 0079 Amend 收窄该态适用范围）。
 *
 * 为什么单独成模块：各面板的空态判定必须**同源**——「无法确认数据」和「确实没有数据」
 * 在下游不可区分时会渲染成同一句「暂无」，而两者对盯盘读者的含义完全相反
 * （一个要排查网关，一个是正常的空仓）。把判定抽成纯函数后，各面板只负责渲染，
 * 判定逻辑只有一份、可被 spec 逐态固定（契约 webui-ws §5 第 13 条）。
 *
 * #736 起仪表盘是**实时视图**，只展示在线（Ready）账户（ADR 0079 决策 1）；#792 /
 * ADR 0079 Amend 把账户口径扩成「账户注册表 ∪ 配置镜像 ∩ 已注册交易网关进程」后，持仓 /
 * 资金面板改为展示该范围账户的最后快照（含未登录 / 网关未运行账户），**不再产生
 * `no-online-accounts` 态**——有登记账户就至少是「已知账户、暂无数据」，不是「现在没有可看
 * 的账户」。委托面板维持在线口径（未登录即清空），`no-online-accounts` 现在**只服务委托
 * 面板**（持仓 / 资金调用方传 `hasOnlineAccounts: undefined`，即不提供该事实、不触发该态）。
 */

/** 面板种类：仅影响空态/提示条文案，不影响状态判定 */
export type TdPanelKind = 'position' | 'fund' | 'order'

/**
 * 面板空态状态（互斥）。
 *
 * - `degraded`：`!available`，交易库不可读（空态槽位给统一降级文案，降级横幅另渲染）；
 * - `loading`：请求在途或尚未初始化（不得显示「暂无…」，也不得留空白 tbody）；
 * - `error`：请求失败（不得显示「暂无…」）；
 * - `no-online-accounts`：账户注册表已知有账户，但**当前没有在线（Ready）账户**——
 *   该面板的数据源确实没有可展示的账户（#736 / ADR 0079 决策 1/2）。#792 起**只有委托
 *   面板**可能进入该态（委托维持在线口径，未登录即清空）；持仓 / 资金展示离线快照，
 *   调用方传 `hasOnlineAccounts: undefined` 即不触发；
 * - `no-accounts`：成功读到基线，但**账户全集为空**——无法判断持仓/资金，属未知态；
 * - `empty`：已知账户集合下的正常空数据（确实没有持仓行 / 资金行）。
 */
export type TdPanelState =
  | 'degraded'
  | 'loading'
  | 'error'
  | 'no-online-accounts'
  | 'no-accounts'
  | 'empty'

/** {@link tdPanelState} 的输入：全部来自持仓/资金 store 的公开字段 */
export interface TdPanelStateInput {
  /** store.available：交易库是否可读 */
  available: boolean
  /** store.loading：请求是否在途 */
  loading: boolean
  /** store.initialized：是否成功完成过一次基线 */
  initialized: boolean
  /** store.error：最近一次请求失败信息 */
  error: string | null
  /** 账户全集是否非空（持仓 = accounts；资金 = rows；委托 = rows ∪ 在线账户；
   *  三者都含 envelope 的 `online_accounts` 兜底） */
  hasAccounts: boolean
  /**
   * 账户注册表是否已知且非空（`tdAccountsStore.available && registry.length > 0`）。
   * 缺省（undefined）= 调用方未提供该事实，不产生 `no-online-accounts` 态（既有 spec 全部
   * 不传该字段仍走原判定）。
   */
  hasRegisteredAccounts?: boolean
  /**
   * 该 store 信封的 `online_accounts` 是否非空（缺省 = 未提供，同 `hasRegisteredAccounts`）。
   * #792 起只有委托面板提供该事实（委托维持在线口径）；持仓 / 资金传 `undefined`，
   * 因为它们的行集已含离线快照、不应因「当下没有在线账户」而隐藏行。
   */
  hasOnlineAccounts?: boolean
}

/**
 * 判定面板空态状态（互斥，优先级固定）。
 *
 * 优先级：**degraded（!available）→ loading（loading || !initialized）→ error →
 * no-online-accounts（已登记账户非空且在线账户为空）→ no-accounts（无账户全集）→ empty**。
 *
 * 排序理由：
 * - 「交易库不可读」比「加载中 / 失败 / 无账户」更根本——它是降级而非普通失败；
 * - 请求在途 / 未初始化时还没有任何可判断的事实，必须先说「加载中」；
 * - 请求失败后账户全集是**不可信**的（可能只是没拉到），必须说「加载失败」而不是「未知」；
 * - 「有已登记账户但都不在线」是**确定**的实时视图空态（#736 / ADR 0079 决策 1，仅委托
 *   面板可能进入），必须先于「无账户全集」（未知态）说清楚——全离线时若落进
 *   `no-accounts`，读者会被引导去排查网关进程，而事实上只是没登录；
 * - 「无账户全集」= 没有可判断的对象，是未知态；只有账户集合已知且确实无行才是正常空态。
 *
 * 本函数只判定「没有行可渲染时该说什么」；**有行时视图不渲染空态槽位**（旧快照照常展示，
 * 降级提示条独立渲染），因此调用方需自行保证只在无行时消费返回值。
 */
export function tdPanelState(input: TdPanelStateInput): TdPanelState {
  if (!input.available) return 'degraded'
  if (input.loading || !input.initialized) return 'loading'
  if (input.error !== null) return 'error'
  if (input.hasRegisteredAccounts === true && input.hasOnlineAccounts === false) {
    return 'no-online-accounts'
  }
  if (!input.hasAccounts) return 'no-accounts'
  return 'empty'
}

/**
 * 空态槽位文案。
 *
 * `no-accounts` 必须说「未知」——账户全集为空意味着**无法确认**有没有持仓/资金，
 * 与成功读到基线的「暂无」是两条相反的事实（#358 AC2/AC5）。
 * `no-online-accounts` 说「无在线账户」——实时视图确实没有在线账户可展示（#736）。
 */
export function tdPanelEmptyText(state: TdPanelState, kind: TdPanelKind): string {
  switch (state) {
    case 'degraded':
      return '交易数据暂不可用'
    case 'loading':
      return '加载中...'
    case 'error':
      return '加载失败'
    case 'no-online-accounts':
      return '无在线账户'
    case 'no-accounts':
      return kind === 'position' ? '持仓未知' : kind === 'fund' ? '资金未知' : '委托未知'
    case 'empty':
      return kind === 'position' ? '暂无持仓' : kind === 'fund' ? '暂无资金数据' : '暂无委托'
  }
}

/**
 * 面板级未知态提示条文案（#358 AC2）：同时给出**原因**与**排查方向**。
 *
 * 单独一条提示条而不是只改空态文案：空态槽位在表格内、会被横向滚动带出视野；面板级
 * 提示条常驻在表头下方，读者扫一眼就知道「不是空仓，是没连上」。用中性色渲染（不用
 * status 色族）：尚未配置账户也可能是初始态，染成告警色会让常绿告警失去意义
 * （#358 拍板记录）。
 */
export function tdPanelUnknownBannerText(kind: TdPanelKind): string {
  const subject = kind === 'position' ? '持仓' : kind === 'fund' ? '资金' : '委托'
  return `${subject}未知：交易账户未就绪（交易网关进程未运行或无已登记账户），无法确认当前${subject}；`
    + '请检查交易网关进程与账户配置'
}

/**
 * 面板级「无在线账户」提示条文案（#736 / ADR 0079 决策 1/2）。
 *
 * #792 起**只服务委托面板**（委托维持在线口径，未登录即清空列表）；持仓 / 资金面板展示
 * 离线账户快照，不再渲染该提示条。因此本函数**固定返回委托口径文案、不收 `kind`**——
 * 参数保留三个面板种类只会让「持仓 / 资金也可能进入该态」这个已被推翻的假设留在 API 上
 * （#792 审查 finding：不可达组合不得留在生产调用面上）。
 *
 * 与未知态提示条同位置、同中性色，但说的是**确定**事实：账户注册表有账户，只是当前都
 * 不在线（未登录 / 登出 / 断线 / 会话失效）。因此不引导排查网关进程，也不承诺任何页面
 * 入口（历史视图入口是后续票，不在本票实现范围内），只说明历史数据仍在交易库中。
 */
export function tdPanelNoOnlineBannerText(): string {
  return '全部交易账户均未在线，无法显示实时委托；历史数据仍保留在交易库中'
}
