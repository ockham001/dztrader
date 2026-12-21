import { describe, it, expect, beforeEach } from 'vitest'
import {
  openStrategyConsole,
  closeStrategyConsole,
  resetStrategyConsoleForTest,
  targetStrategyId,
  useStrategyConsole,
} from '../useStrategyConsole'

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
