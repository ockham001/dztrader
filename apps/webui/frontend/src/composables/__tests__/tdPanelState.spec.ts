import { describe, it, expect } from 'vitest'
import {
  tdPanelEmptyText,
  tdPanelNoOnlineBannerText,
  tdPanelState,
  tdPanelUnknownBannerText,
} from '../tdPanelState'
import type { TdPanelStateInput } from '../tdPanelState'

/**
 * 仪表盘交易面板空态状态机（#358）。
 *
 * 这里固定的是「无法确认数据 ≠ 暂无数据」的判定口径：
 * - 五态互斥，优先级固定 degraded → loading → error → no-accounts → empty；
 * - 账户全集为空 = 无法确认（未知态），不得落到「暂无」；
 * - 只有「账户集合已知且确实无行」才是正常空态。
 */
function input(overrides: Partial<TdPanelStateInput> = {}): TdPanelStateInput {
  return {
    available: true,
    loading: false,
    initialized: true,
    error: null,
    hasAccounts: true,
    ...overrides,
  }
}

describe('tdPanelState（五态互斥，优先级固定）', () => {
  it('degraded：!available 压过其余一切状态（降级横幅优先）', () => {
    expect(tdPanelState(input({ available: false }))).toBe('degraded')
    expect(tdPanelState(input({
      available: false,
      loading: true,
      initialized: false,
      error: 'HTTP 500',
      hasAccounts: false,
    }))).toBe('degraded')
  })

  it('loading：请求在途或尚未初始化 → loading（优先于 error 与 no-accounts）', () => {
    expect(tdPanelState(input({ loading: true }))).toBe('loading')
    expect(tdPanelState(input({ initialized: false }))).toBe('loading')
    expect(tdPanelState(input({ loading: true, error: 'HTTP 500', hasAccounts: false }))).toBe('loading')
    expect(tdPanelState(input({ initialized: false, error: 'HTTP 500', hasAccounts: false }))).toBe('loading')
  })

  it('error：请求失败 → error（优先于 no-accounts：此时账户全集不可信）', () => {
    expect(tdPanelState(input({ error: 'HTTP 500' }))).toBe('error')
    expect(tdPanelState(input({ error: 'HTTP 500', hasAccounts: false }))).toBe('error')
  })

  it('no-accounts：成功读到基线但账户全集为空 → 未知态（不得落到 empty）', () => {
    expect(tdPanelState(input({ hasAccounts: false }))).toBe('no-accounts')
  })

  it('empty：已知账户集合下确实没有数据行（正常空态）', () => {
    expect(tdPanelState(input({ hasAccounts: true }))).toBe('empty')
  })
})

describe('tdPanelEmptyText（空态槽位文案，按面板种类区分「未知」与「暂无」）', () => {
  it('降级 / 加载 / 失败三态三个面板同文案（与降级横幅、错误行不冲突）', () => {
    for (const kind of ['position', 'fund', 'order'] as const) {
      expect(tdPanelEmptyText('degraded', kind)).toBe('交易数据暂不可用')
      expect(tdPanelEmptyText('loading', kind)).toBe('加载中...')
      expect(tdPanelEmptyText('error', kind)).toBe('加载失败')
    }
  })

  it('no-accounts 明确说「未知」，绝不说「暂无」', () => {
    expect(tdPanelEmptyText('no-accounts', 'position')).toBe('持仓未知')
    expect(tdPanelEmptyText('no-accounts', 'fund')).toBe('资金未知')
    expect(tdPanelEmptyText('no-accounts', 'order')).toBe('委托未知')
  })

  it('empty 才是正常的「暂无」（已知账户集合下的空数据）', () => {
    expect(tdPanelEmptyText('empty', 'position')).toBe('暂无持仓')
    expect(tdPanelEmptyText('empty', 'fund')).toBe('暂无资金数据')
    expect(tdPanelEmptyText('empty', 'order')).toBe('暂无委托')
  })
})

describe('tdPanelUnknownBannerText（面板级未知态提示条文案）', () => {
  it('持仓未知提示条：说明原因与排查方向（交易网关进程 / 账户配置）', () => {
    const text = tdPanelUnknownBannerText('position')
    expect(text).toContain('持仓未知')
    expect(text).toContain('交易网关')
    expect(text).toContain('账户')
    expect(text).not.toContain('暂无')
  })

  it('资金未知提示条：同样的原因与排查方向', () => {
    const text = tdPanelUnknownBannerText('fund')
    expect(text).toContain('资金未知')
    expect(text).toContain('交易网关')
    expect(text).toContain('账户')
    expect(text).not.toContain('暂无')
  })

  it('委托未知提示条：同样的原因与排查方向', () => {
    const text = tdPanelUnknownBannerText('order')
    expect(text).toContain('委托未知')
    expect(text).toContain('交易网关')
    expect(text).toContain('账户')
    expect(text).not.toContain('暂无')
  })
})

// ============================================================================
// #736 / ADR 0079 决策 1/2：仪表盘=实时视图，只展示在线（Ready）账户。
// 「有已登记账户但都不在线」是**确定**事实（no-online-accounts），既不是「账户未知」
// （no-accounts，要排查网关进程）也不是「暂无」（empty，正常空仓），必须单列一态。
// ============================================================================

describe('tdPanelState · no-online-accounts（#736 / ADR 0079 决策 1/2）', () => {
  /** 只描述「已登记账户非空 + 在线账户为空」这一事实的输入 */
  const offlineInput: Partial<TdPanelStateInput> = {
    hasRegisteredAccounts: true,
    hasOnlineAccounts: false,
    hasAccounts: false,
  }

  it('degraded / loading / error 压过 no-online-accounts（优先级不变）', () => {
    expect(tdPanelState(input({ ...offlineInput, available: false }))).toBe('degraded')
    expect(tdPanelState(input({ ...offlineInput, loading: true }))).toBe('loading')
    expect(tdPanelState(input({ ...offlineInput, initialized: false }))).toBe('loading')
    expect(tdPanelState(input({ ...offlineInput, error: 'HTTP 500' }))).toBe('error')
  })

  it('已登记账户非空 + 在线账户为空 → no-online-accounts（不得落到 no-accounts/empty）', () => {
    expect(tdPanelState(input(offlineInput))).toBe('no-online-accounts')
    // 账户全集非空但都离线也是同一事实（行集可能来自旧快照，不能据此说「暂无」）
    expect(tdPanelState(input({ ...offlineInput, hasAccounts: true }))).toBe('no-online-accounts')
  })

  it('缺省新字段时退回既有判定（hasOnlineAccounts 未提供 → 不产生新状态）', () => {
    // 既有调用方（未提供两字段）行为必须与 #358 时完全一致：无账户全集 = no-accounts
    expect(tdPanelState(input({ hasAccounts: false }))).toBe('no-accounts')
    // 只有 hasAccounts 的既有路径不受影响
    expect(tdPanelState(input({ hasAccounts: true }))).toBe('empty')
  })

  it('账户注册表未知（!registered）时全离线仍算「账户未知」，不能冒充 no-online-accounts', () => {
    expect(tdPanelState(input({ hasRegisteredAccounts: false, hasOnlineAccounts: false, hasAccounts: false })))
      .toBe('no-accounts')
    expect(tdPanelState(input({ hasOnlineAccounts: false, hasAccounts: false })))
      .toBe('no-accounts')
  })

  it('有在线账户（信封 online_accounts 非空）且无行 → empty（账户无数据），不是 no-online-accounts', () => {
    // 视图调用方把 onlineAccounts 并入 hasAccounts，因此「在线集合非空 + 行集为空」= empty
    expect(tdPanelState(input({ hasRegisteredAccounts: true, hasOnlineAccounts: true, hasAccounts: true })))
      .toBe('empty')
  })
})

describe('tdPanelEmptyText · no-online-accounts 文案（#736）', () => {
  it('三个面板都说「无在线账户」，绝不说「暂无」', () => {
    for (const kind of ['position', 'fund', 'order'] as const) {
      expect(tdPanelEmptyText('no-online-accounts', kind)).toBe('无在线账户')
      expect(tdPanelEmptyText('no-online-accounts', kind)).not.toContain('暂无')
    }
  })

  it('与「未知」「暂无」是三条不同的事实（文案互不相同）', () => {
    for (const kind of ['position', 'fund', 'order'] as const) {
      const noOnline = tdPanelEmptyText('no-online-accounts', kind)
      expect(noOnline).not.toBe(tdPanelEmptyText('no-accounts', kind))
      expect(noOnline).not.toBe(tdPanelEmptyText('empty', kind))
    }
  })
})

describe('tdPanelNoOnlineBannerText（面板级「无在线账户」提示条文案，#736）', () => {
  it('说明「全部交易账户均未在线」与「历史数据仍保留」，按面板种类给出实时对象', () => {
    expect(tdPanelNoOnlineBannerText('position')).toContain('全部交易账户均未在线')
    expect(tdPanelNoOnlineBannerText('position')).toContain('实时持仓')
    expect(tdPanelNoOnlineBannerText('fund')).toContain('实时资金')
    expect(tdPanelNoOnlineBannerText('order')).toContain('实时委托')
    for (const kind of ['position', 'fund', 'order'] as const) {
      const text = tdPanelNoOnlineBannerText(kind)
      expect(text).toContain('历史数据仍保留在交易库中')
      // 中性文案：不得把「账户未登录」说成空仓/暂无，也不承诺尚未实现的页面入口
      expect(text).not.toContain('暂无')
      expect(text).not.toContain('交易数据页')
      expect(text).not.toContain('可查')
    }
  })

  it('与未知态提示条区分：不引导排查网关进程（此时账户只是未登录，不是进程故障）', () => {
    for (const kind of ['position', 'fund', 'order'] as const) {
      expect(tdPanelNoOnlineBannerText(kind)).not.toContain('交易网关进程')
      expect(tdPanelNoOnlineBannerText(kind)).not.toBe(tdPanelUnknownBannerText(kind))
    }
  })
})
