// 策略文件工作区入口状态与常量（#1313，契约 rest §2.14 / §4；ADR 0099）：
// 独立 scope 常量、按用户 storageScope 纯函数、单实例目标状态、测试复位清理本 scope 全部
// 用户前缀键且不触碰其它浮窗 / 无关键。
import { describe, it, expect, beforeEach, afterEach } from 'vitest'
import {
  STRATEGY_FILE_MIN_SIZE,
  STRATEGY_FILE_STORAGE_SCOPE,
  STRATEGY_FILE_WINDOW_SIZE,
  closeStrategyFileWorkspace,
  openStrategyFileWorkspace,
  resetStrategyFileWorkspaceForTest,
  strategyFileStorageScope,
  useStrategyFileWorkspace,
} from '@/composables/useStrategyFileWorkspace'
import {
  maximizedKeyFor,
  positionKeyFor,
  sizeKeyFor,
} from '@/composables/floatingWindow'

function localStorageKeys(): string[] {
  const keys: string[] = []
  for (let i = 0; i < localStorage.length; i += 1) {
    const key = localStorage.key(i)
    if (key) keys.push(key)
  }
  return keys
}

describe('useStrategyFileWorkspace · 常量与 storageScope（#1313）', () => {
  it('独立 scope / 默认尺寸 880×640 / 最小尺寸 480×360', () => {
    expect(STRATEGY_FILE_STORAGE_SCOPE).toBe('dzstrategyfiles')
    expect(STRATEGY_FILE_WINDOW_SIZE).toEqual({ width: 880, height: 640 })
    expect(STRATEGY_FILE_MIN_SIZE).toEqual({ width: 480, height: 360 })
    expect(STRATEGY_FILE_STORAGE_SCOPE).not.toBe('dzstrategyconsole')
    expect(STRATEGY_FILE_STORAGE_SCOPE).not.toBe('dzfloating')
  })

  it('strategyFileStorageScope：有用户按用户隔离，无用户回落独立 scope', () => {
    expect(strategyFileStorageScope(1)).toBe('dzstrategyfiles:1')
    expect(strategyFileStorageScope(42)).toBe('dzstrategyfiles:42')
    expect(strategyFileStorageScope('admin')).toBe('dzstrategyfiles:admin')
    expect(strategyFileStorageScope(null)).toBe('dzstrategyfiles')
    expect(strategyFileStorageScope(undefined)).toBe('dzstrategyfiles')
    expect(strategyFileStorageScope('')).toBe('dzstrategyfiles')
    expect(strategyFileStorageScope('   ')).toBe('dzstrategyfiles')
  })
})

describe('useStrategyFileWorkspace · 单实例目标状态（#1313）', () => {
  beforeEach(() => {
    resetStrategyFileWorkspaceForTest()
    localStorage.clear()
  })
  afterEach(() => {
    resetStrategyFileWorkspaceForTest()
    localStorage.clear()
  })

  it('打开 / 覆盖 / 关闭：isOpen 由独立目标派生；空串忽略', () => {
    const workspace = useStrategyFileWorkspace()
    expect(workspace.targetStrategyId.value).toBeNull()
    expect(workspace.isOpen.value).toBe(false)

    workspace.openStrategyFileWorkspace('stg_alpha')
    expect(workspace.targetStrategyId.value).toBe('stg_alpha')
    expect(workspace.isOpen.value).toBe(true)

    workspace.openStrategyFileWorkspace('stg_beta')
    expect(workspace.targetStrategyId.value).toBe('stg_beta')

    workspace.openStrategyFileWorkspace('')
    expect(workspace.targetStrategyId.value).toBe('stg_beta')

    workspace.closeStrategyFileWorkspace()
    expect(workspace.targetStrategyId.value).toBeNull()
    expect(workspace.isOpen.value).toBe(false)

    openStrategyFileWorkspace('stg_gamma')
    expect(workspace.targetStrategyId.value).toBe('stg_gamma')
    closeStrategyFileWorkspace()
    expect(workspace.targetStrategyId.value).toBeNull()
  })

  it('reset 清理本 scope 的全部用户前缀位置 / 尺寸 / 最大化键，不触碰其它浮窗 / 无关键', () => {
    localStorage.setItem(positionKeyFor('xl', 'dzstrategyfiles'), '{"x":1,"y":2}')
    localStorage.setItem(sizeKeyFor('xl', 'dzstrategyfiles'), '{"width":880,"height":640}')
    localStorage.setItem(maximizedKeyFor('xl', 'dzstrategyfiles'), '1')
    localStorage.setItem(positionKeyFor('lg', 'dzstrategyfiles:1'), '{"x":3,"y":4}')
    localStorage.setItem(sizeKeyFor('lg', 'dzstrategyfiles:1'), '{"width":900,"height":640}')
    localStorage.setItem(maximizedKeyFor('lg', 'dzstrategyfiles:1'), '1')
    localStorage.setItem(positionKeyFor('md', 'dzstrategyfiles:admin'), '{"x":5,"y":6}')
    localStorage.setItem(sizeKeyFor('md', 'dzstrategyfiles:admin'), '{"width":700,"height":500}')
    localStorage.setItem(maximizedKeyFor('md', 'dzstrategyfiles:admin'), '0')
    localStorage.setItem(positionKeyFor('xl', 'dzstrategyconsole'), '{"x":10,"y":20}')
    localStorage.setItem(positionKeyFor('xl', 'dzfloating'), '{"x":30,"y":40}')
    localStorage.setItem('unrelated-key', 'keep')
    openStrategyFileWorkspace('stg_alpha')

    resetStrategyFileWorkspaceForTest()

    expect(useStrategyFileWorkspace().targetStrategyId.value).toBeNull()
    const keys = localStorageKeys()
    expect(keys.filter(key => key === 'dzstrategyfiles' || key.startsWith('dzstrategyfiles:'))).toEqual([])
    expect(keys).toContain(positionKeyFor('xl', 'dzstrategyconsole'))
    expect(keys).toContain(positionKeyFor('xl', 'dzfloating'))
    expect(keys).toContain('unrelated-key')
  })
})
