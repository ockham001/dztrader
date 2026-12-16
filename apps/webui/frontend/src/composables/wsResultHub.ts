/**
 * 通用 WS 异步结果 hub（#932 审查修复 R1）：归一校验 + 有界早到暂存 + 监听器分发。
 *
 * 改密（`tdPasswordUpdate.ts`）与出入金（`tdTransfer.ts`）共用同一套「WS 帧先于 HTTP 响应到达」
 * 竞态处理：`wsHandlers.ts` 收到帧后调用 `notify(raw)`，弹窗订阅 `subscribe(listener)`，
 * HTTP 响应返回后用 `takeEarly(requestId)` 认领早到结果。两处曾各写一份同形实现（2.4），
 * 这里收敛为唯一实现。
 *
 * 语义：
 * - `normalize(raw)` 返回 `null` = 非法形状，静默丢弃（不影响在途状态、不通知监听器）；
 * - 合法值仍通知监听器；`requestIdOf(value) > 0` 时记入有界 FIFO 早到暂存
 *   （同 id 已存在则原地更新值、不刷新 FIFO 顺序），`requestId <= 0` 不入早到暂存；
 * - `takeEarly(requestId)` 仅接受正整数、命中即删；未命中/非法参数返回 `null`；
 * - `resetForTest()` 清空监听器与早到暂存（模块级单例会跨用例泄漏）。
 */

export type WsResultNormalizer<T> = (raw: unknown) => T | null
export type WsResultRequestIdOf<T> = (value: T) => number
export type WsResultListener<T> = (value: T) => void

export interface WsResultHub<T> {
  /** 归一并分发一条 WS 载荷；非法形状丢弃，`requestId > 0` 的合法值记入有界早到暂存 */
  notify(raw: unknown): void
  /** 订阅归一后的结果；返回退订函数 */
  subscribe(listener: WsResultListener<T>): () => void
  /** 认领并删除 `requestId` 对应的早到结果；仅正整数可查，未命中返回 `null` */
  takeEarly(requestId: number): T | null
  /** 测试专用：清空监听器与早到暂存 */
  resetForTest(): void
}

/** 早到暂存默认上限（仅防异常流量下无界增长；正常同时最多一条在途请求） */
export const DEFAULT_EARLY_RESULTS_LIMIT = 16

export function createWsResultHub<T>(
  normalize: WsResultNormalizer<T>,
  requestIdOf: WsResultRequestIdOf<T>,
  limit = DEFAULT_EARLY_RESULTS_LIMIT,
): WsResultHub<T> {
  const listeners = new Set<WsResultListener<T>>()
  const earlyResults = new Map<number, T>()
  const maxEntries = Number.isFinite(limit) && limit >= 1 ? Math.floor(limit) : DEFAULT_EARLY_RESULTS_LIMIT

  function notify(raw: unknown): void {
    const value = normalize(raw)
    if (value === null) return
    const requestId = requestIdOf(value)
    if (requestId > 0) {
      // 已存在 = 原地更新（Map.set 对既有键不改插入顺序 → FIFO 顺序不刷新）；新增才做容量淘汰
      if (!earlyResults.has(requestId)) {
        while (earlyResults.size >= maxEntries) {
          const oldest = earlyResults.keys().next().value
          if (oldest === undefined) break
          earlyResults.delete(oldest)
        }
      }
      earlyResults.set(requestId, value)
    }
    for (const listener of listeners) listener(value)
  }

  function subscribe(listener: WsResultListener<T>): () => void {
    listeners.add(listener)
    return () => {
      listeners.delete(listener)
    }
  }

  function takeEarly(requestId: number): T | null {
    if (!Number.isInteger(requestId) || requestId <= 0) return null
    const value = earlyResults.get(requestId)
    if (value === undefined) return null
    earlyResults.delete(requestId)
    return value
  }

  function resetForTest(): void {
    listeners.clear()
    earlyResults.clear()
  }

  return { notify, subscribe, takeEarly, resetForTest }
}
