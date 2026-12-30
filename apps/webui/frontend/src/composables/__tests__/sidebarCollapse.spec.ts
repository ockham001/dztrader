import { describe, it, expect } from 'vitest'
import {
  SIDEBAR_COLLAPSED_STORAGE_KEY,
  sidebarCollapsedStorageKey,
  readSidebarCollapsed,
  writeSidebarCollapsed,
} from '../sidebarCollapse'

// #1305：侧栏折叠状态的本地持久化（按用户命名空间）。
// 纯读写函数；AppShell 接线（桌面切换写存储、刷新恢复、移动端不写）在 AppShell.spec.ts 覆盖。
//
// 键命名空间沿用 tableColumnStateSync.ts / tdTransfer.ts 先例：
//   已识别用户 → `dztrader:sidebar-collapsed:v1:<user_id>`；未识别用户 → 无后缀键；
//   0 是合法用户 id（只有 null / undefined / 空串算未识别）。

function fakeStorage(initial: Record<string, string> = {}) {
  const map = new Map(Object.entries(initial))
  return {
    map,
    getItem: (key: string) => map.get(key) ?? null,
    setItem: (key: string, value: string) => { map.set(key, value) },
  }
}

describe('sidebarCollapse 持久化纯函数（#1305）', () => {
  it('键按用户命名空间：已识别用户追加 :<user_id>，未识别回退无后缀键', () => {
    expect(SIDEBAR_COLLAPSED_STORAGE_KEY).toBe('dztrader:sidebar-collapsed:v1')
    expect(sidebarCollapsedStorageKey(1)).toBe('dztrader:sidebar-collapsed:v1:1')
    expect(sidebarCollapsedStorageKey(0)).toBe('dztrader:sidebar-collapsed:v1:0')
    expect(sidebarCollapsedStorageKey(null)).toBe(SIDEBAR_COLLAPSED_STORAGE_KEY)
    expect(sidebarCollapsedStorageKey(undefined)).toBe(SIDEBAR_COLLAPSED_STORAGE_KEY)
    expect(sidebarCollapsedStorageKey('')).toBe(SIDEBAR_COLLAPSED_STORAGE_KEY)
  })

  it('读：缺省 / 坏值按展开（false），"1" 为折叠（true），按用户隔离，storage 抛错不抛', () => {
    const storage = fakeStorage({
      'dztrader:sidebar-collapsed:v1:1': '1',
      'dztrader:sidebar-collapsed:v1:2': '0',
      'dztrader:sidebar-collapsed:v1:3': 'garbage',
    })
    expect(readSidebarCollapsed(1, storage)).toBe(true)
    expect(readSidebarCollapsed(2, storage)).toBe(false)
    expect(readSidebarCollapsed(3, storage)).toBe(false)
    expect(readSidebarCollapsed(4, storage)).toBe(false)

    const throwing = {
      getItem: (): string | null => { throw new Error('denied') },
      setItem: (): void => { throw new Error('denied') },
    }
    expect(readSidebarCollapsed(1, throwing)).toBe(false)
    expect(() => writeSidebarCollapsed(true, 1, throwing)).not.toThrow()
    // 显式 storage = null（不持久化）：读恒展开、写 no-op；抛错 storage 也不外泄异常
    expect(readSidebarCollapsed(1, null)).toBe(false)
    expect(() => writeSidebarCollapsed(true, 1, null)).not.toThrow()
  })

  it('缺省 storage 走 window.localStorage；localStorage 访问抛错时读回落展开、写不抛', () => {
    const storage = fakeStorage()
    const original = Object.getOwnPropertyDescriptor(window, 'localStorage')
    Object.defineProperty(window, 'localStorage', { value: storage, configurable: true })
    try {
      // 不传 storage 时使用默认 window.localStorage
      writeSidebarCollapsed(true, 5)
      expect(storage.map.get('dztrader:sidebar-collapsed:v1:5')).toBe('1')
      expect(readSidebarCollapsed(5)).toBe(true)
      // 显式 null 仍不持久化（即使本地存储里有值）
      expect(readSidebarCollapsed(5, null)).toBe(false)
    } finally {
      if (original) Object.defineProperty(window, 'localStorage', original)
    }

    Object.defineProperty(window, 'localStorage', {
      get: () => { throw new Error('denied') },
      configurable: true,
    })
    try {
      expect(readSidebarCollapsed(5)).toBe(false)
      expect(() => writeSidebarCollapsed(true, 5)).not.toThrow()
    } finally {
      if (original) Object.defineProperty(window, 'localStorage', original)
    }
  })

  it('写：写当前用户键、不污染其它用户，写后读回同值', () => {
    const storage = fakeStorage()
    writeSidebarCollapsed(true, 1, storage)
    expect(storage.map.get('dztrader:sidebar-collapsed:v1:1')).toBe('1')
    expect(readSidebarCollapsed(1, storage)).toBe(true)
    expect(readSidebarCollapsed(2, storage)).toBe(false)
    writeSidebarCollapsed(false, 1, storage)
    expect(storage.map.get('dztrader:sidebar-collapsed:v1:1')).toBe('0')
    expect(readSidebarCollapsed(1, storage)).toBe(false)
    expect(storage.map.size).toBe(1)
  })
})
