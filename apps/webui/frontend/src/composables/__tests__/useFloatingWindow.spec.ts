import { describe, it, expect, beforeEach, afterEach, vi } from 'vitest'
import {
  initialMaximized,
  rememberMaximized,
  resetFloatingWindowForTest,
} from '../useFloatingWindow'
import { maximizedKeyFor } from '../floatingWindow'

// 最大化状态的记忆 helper（#1313）：与位置 / 尺寸记忆同用 scope + 档位规则，独立键
// （`:maximized:`）；默认前缀 dzfloating，空 scope 回退默认；脏值 / localStorage 不可用
// 安全回落 false。

describe('useFloatingWindow 最大化记忆（#1313）', () => {
  beforeEach(() => {
    localStorage.clear()
  })

  afterEach(() => {
    try {
      localStorage.clear()
    } catch {
      /* 被 stub 屏蔽的用例自行还原 localStorage */
    }
  })

  it('默认 scope 用 dzfloating 前缀，值为 "1" / "0"', () => {
    expect(initialMaximized('xl')).toBe(false)
    rememberMaximized('xl', true)
    expect(localStorage.getItem(maximizedKeyFor('xl', 'dzfloating'))).toBe('1')
    expect(initialMaximized('xl')).toBe(true)
    rememberMaximized('xl', false)
    expect(localStorage.getItem(maximizedKeyFor('xl', 'dzfloating'))).toBe('0')
    expect(initialMaximized('xl')).toBe(false)
  })

  it('显式 scope 与档位隔离，不写其它 scope 键', () => {
    rememberMaximized('lg', true, 'dzstrategyfiles:admin')
    expect(localStorage.getItem('dzstrategyfiles:admin:maximized:lg')).toBe('1')
    expect(localStorage.getItem(maximizedKeyFor('lg', 'dzfloating'))).toBeNull()
    expect(localStorage.getItem(maximizedKeyFor('xl', 'dzstrategyfiles:admin'))).toBeNull()
    expect(initialMaximized('lg', 'dzstrategyfiles:admin')).toBe(true)
    expect(initialMaximized('lg')).toBe(false)
    expect(initialMaximized('xl', 'dzstrategyfiles:admin')).toBe(false)
  })

  it('空 / 空白 scope 回退默认前缀', () => {
    rememberMaximized('xl', true, '   ')
    expect(localStorage.getItem(maximizedKeyFor('xl', 'dzfloating'))).toBe('1')
    expect(initialMaximized('xl', '')).toBe(true)
  })

  it('脏值一律回落 false，不抛异常', () => {
    localStorage.setItem(maximizedKeyFor('xl', 'dzfloating'), 'true')
    expect(initialMaximized('xl')).toBe(false)
    localStorage.setItem(maximizedKeyFor('xl', 'dzfloating'), 'yes')
    expect(initialMaximized('xl')).toBe(false)
    localStorage.setItem(maximizedKeyFor('xl', 'dzfloating'), ' 1 ')
    expect(initialMaximized('xl')).toBe(false)
  })

  it('localStorage 抛错 / 未定义时安全回落 false，读写不崩', () => {
    vi.stubGlobal('localStorage', {
      getItem() { throw new Error('blocked') },
      setItem() { throw new Error('blocked') },
      removeItem() { throw new Error('blocked') },
    })
    expect(() => rememberMaximized('xl', true)).not.toThrow()
    expect(initialMaximized('xl')).toBe(false)
    vi.unstubAllGlobals()

    vi.stubGlobal('localStorage', undefined)
    expect(() => rememberMaximized('xl', true)).not.toThrow()
    expect(initialMaximized('xl')).toBe(false)
    vi.unstubAllGlobals()
  })

  it('resetFloatingWindowForTest 清理默认前缀的 maximized 键，不改其它 scope', () => {
    rememberMaximized('base', true)
    rememberMaximized('xl', true)
    rememberMaximized('xl', true, 'dzstrategyfiles')
    resetFloatingWindowForTest()
    expect(localStorage.getItem(maximizedKeyFor('base', 'dzfloating'))).toBeNull()
    expect(localStorage.getItem(maximizedKeyFor('xl', 'dzfloating'))).toBeNull()
    expect(localStorage.getItem(maximizedKeyFor('xl', 'dzstrategyfiles'))).toBe('1')
  })
})
