import { describe, it, expect, beforeEach, afterEach } from 'vitest'
import {
  isOpen,
  openStrategyConsole,
  closeStrategyConsole,
  resetStrategyConsoleForTest,
  targetStrategyId,
  useStrategyConsole,
} from '../useStrategyConsole'
import { resetOrderTicketForTest, useOrderTicket } from '../useOrderTicket'
import { resetFloatingWindowForTest, useFloatingWindow } from '../useFloatingWindow'

// 策略控制台入口接缝（#1007）：模块级单例状态；浮窗宿主 / 历史由 #1010 接管，订阅由 #1012 落地。
describe('useStrategyConsole（#1007 入口状态）', () => {
  beforeEach(() => {
    resetStrategyConsoleForTest()
  })

  it('初始未打开：targetStrategyId 为 null', () => {
    expect(targetStrategyId.value).toBeNull()
    expect(useStrategyConsole().targetStrategyId.value).toBeNull()
  })

  it('openStrategyConsole(id) 设置目标；单实例切换（打开另一策略覆盖）；close 清空', () => {
    const c = useStrategyConsole()
    c.openStrategyConsole('stg_alpha')
    expect(targetStrategyId.value).toBe('stg_alpha')
    expect(c.targetStrategyId.value).toBe('stg_alpha')

    c.openStrategyConsole('stg_beta')
    expect(c.targetStrategyId.value).toBe('stg_beta')

    c.closeStrategyConsole()
    expect(targetStrategyId.value).toBeNull()
    expect(c.targetStrategyId.value).toBeNull()
  })

  it('直接导出的入口函数与 composable 共享同一模块单例状态', () => {
    openStrategyConsole('stg_shared')
    expect(useStrategyConsole().targetStrategyId.value).toBe('stg_shared')
    closeStrategyConsole()
    expect(targetStrategyId.value).toBeNull()
  })

  it('空 id 忽略（不写入无效目标）；测试重置函数清空状态', () => {
    openStrategyConsole('stg_alpha')
    openStrategyConsole('')
    expect(targetStrategyId.value).toBe('stg_alpha')

    resetStrategyConsoleForTest()
    expect(targetStrategyId.value).toBeNull()
  })
})

describe('useStrategyConsole 独立状态（#1010）', () => {
  beforeEach(() => {
    resetStrategyConsoleForTest()
    resetOrderTicketForTest()
    resetFloatingWindowForTest()
  })

  afterEach(() => {
    resetStrategyConsoleForTest()
    resetOrderTicketForTest()
    resetFloatingWindowForTest()
  })

  it('isOpen 由 targetStrategyId 派生：打开 true、关闭 false、空 id 不打开', () => {
    const c = useStrategyConsole()
    expect(c.isOpen.value).toBe(false)
    expect(isOpen.value).toBe(false)

    // 关闭态传入空 id：保持关闭且不写入无效目标
    openStrategyConsole('')
    expect(targetStrategyId.value).toBeNull()
    expect(c.isOpen.value).toBe(false)

    openStrategyConsole('stg_alpha')
    expect(c.isOpen.value).toBe(true)
    expect(isOpen.value).toBe(true)

    openStrategyConsole('')
    expect(c.isOpen.value).toBe(true)

    closeStrategyConsole()
    expect(c.isOpen.value).toBe(false)
    expect(isOpen.value).toBe(false)
  })

  it('与下单板（useFloatingWindow / useOrderTicket）单例互不影响', () => {
    const floating = useFloatingWindow()
    const ticket = useOrderTicket()
    const consoleApi = useStrategyConsole()

    // 打开控制台不改变下单板打开状态
    consoleApi.openStrategyConsole('stg_alpha')
    expect(consoleApi.targetStrategyId.value).toBe('stg_alpha')
    expect(floating.isOpen.value).toBe(false)
    expect(ticket.isOpen.value).toBe(false)

    // 打开下单板不改变控制台目标
    ticket.openBlank()
    expect(ticket.isOpen.value).toBe(true)
    expect(consoleApi.targetStrategyId.value).toBe('stg_alpha')

    // 关闭控制台不关闭下单板；关闭下单板不关闭控制台
    consoleApi.closeStrategyConsole()
    expect(consoleApi.isOpen.value).toBe(false)
    expect(ticket.isOpen.value).toBe(true)
    expect(floating.isOpen.value).toBe(true)

    floating.close()
    consoleApi.openStrategyConsole('stg_beta')
    expect(floating.isOpen.value).toBe(false)
    expect(consoleApi.targetStrategyId.value).toBe('stg_beta')
  })
})
