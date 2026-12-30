/**
 * 侧栏折叠偏好的本地持久化（#1305）。
 *
 * 纯读写函数（storage 可注入，便于单测）：桌面切换写当前用户键，刷新 / 重进时从本地恢复；
 * 移动端不使用也不持久化（AppShell 的行为分支）。
 *
 * 键命名空间沿用 `tableColumnStateSync.ts` / `tdTransfer.ts` 先例：
 *   已识别用户 → `dztrader:sidebar-collapsed:v1:<user_id>`；未识别用户 → 无后缀键；
 *   0 是合法用户 id（只有 null / undefined / 空串算未识别）。
 *
 * 存储不可用 / 访问抛错（隐私模式、配额满）一律容错：读按展开（false）、写静默忽略，绝不抛。
 */

/** 侧栏折叠偏好的 localStorage 键前缀 */
export const SIDEBAR_COLLAPSED_STORAGE_KEY = 'dztrader:sidebar-collapsed:v1'

/** 只依赖读写的 storage 最小接口（`localStorage` 与单测假实现都满足） */
export type SidebarCollapsedStorage = Pick<Storage, 'getItem' | 'setItem'>

/** 可用作用户命名空间的 id（0 是合法 id；只有 null / undefined / 空串算「未识别」） */
function isRecognizedUserId(userId: number | string | null | undefined): userId is number | string {
  return userId !== null && userId !== undefined && userId !== ''
}

/**
 * 侧栏折叠偏好的 localStorage 键：已识别用户 → `dztrader:sidebar-collapsed:v1:<user_id>`；
 * 未识别用户 → 无后缀键。同一浏览器换用户登录时，上一个用户的折叠态不会被读到。
 */
export function sidebarCollapsedStorageKey(userId?: number | string | null): string {
  return isRecognizedUserId(userId)
    ? `${SIDEBAR_COLLAPSED_STORAGE_KEY}:${userId}`
    : SIDEBAR_COLLAPSED_STORAGE_KEY
}

/** 缺省 storage：安全取 window.localStorage（访问 getter 也可能抛错 → 视为不可用） */
function defaultStorage(): SidebarCollapsedStorage | null {
  try {
    return typeof window === 'undefined' ? null : window.localStorage
  } catch {
    return null
  }
}

/** storage 解析：`undefined` 取缺省本地存储；显式 `null` = 不持久化 */
function resolveStorage(
  storage: SidebarCollapsedStorage | null | undefined,
): SidebarCollapsedStorage | null {
  return storage === undefined ? defaultStorage() : storage
}

/**
 * 读取当前用户的折叠偏好：仅存 `'1'` 为折叠（true）；缺省 / 坏值 / 不可读一律按展开（false）。
 * `storage` 缺省 = 本地存储，显式 `null` = 不持久化（恒 false）；读异常不抛。
 */
export function readSidebarCollapsed(
  userId?: number | string | null,
  storage?: SidebarCollapsedStorage | null,
): boolean {
  const target = resolveStorage(storage)
  if (target === null) return false
  try {
    return target.getItem(sidebarCollapsedStorageKey(userId)) === '1'
  } catch {
    return false
  }
}

/**
 * 写入当前用户的折叠偏好（`'1'` 表示折叠，`'0'` 表示展开）。
 * `storage` 缺省 = 本地存储，显式 `null` = 不持久化（no-op）；写异常静默忽略，不抛。
 */
export function writeSidebarCollapsed(
  collapsed: boolean,
  userId?: number | string | null,
  storage?: SidebarCollapsedStorage | null,
): void {
  const target = resolveStorage(storage)
  if (target === null) return
  try {
    target.setItem(sidebarCollapsedStorageKey(userId), collapsed ? '1' : '0')
  } catch {
    // 存储不可用 / 配额满：折叠偏好只是便利记忆，静默忽略
  }
}
