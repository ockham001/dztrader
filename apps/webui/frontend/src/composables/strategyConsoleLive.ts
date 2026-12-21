/**
 * 策略控制台实时输出模块级事件 hub（#1012，契约 webui-ws §2.3 / §5 第 24 条 / 契约 rest §2.14）。
 *
 * wsHandlers（`strategy_output` / `strategy_output_unsubscribed`）→ StrategyConsolePanel
 * 的唯一桥：本模块不依赖 wsClient，面板挂载时注册监听、卸载时退订；非法载荷归一后丢弃。
 * 「边界重复」纯函数（历史行与实时行按方向 + 内容配对、时间窗限定订阅边界）也在此集中，
 * 复用历史行 `id`（实时行无 `id`），便于单测与变异探针。
 */
import type { StrategyConsoleIoItem } from '@/types/api'
import type {
  StrategyOutputPayload,
  StrategyOutputUnsubscribedPayload,
} from '@/types/generated'

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === 'object' && value !== null && !Array.isArray(value)
}

/** 校验并归一 `strategy_output`（契约 webui-ws §2.3）；非法返回 null（调用方丢弃） */
export function normalizeStrategyOutputPayload(raw: unknown): StrategyOutputPayload | null {
  if (!isRecord(raw)) return null
  const { strategy_id, direction, ts, content } = raw
  if (typeof strategy_id !== 'string' || strategy_id.length === 0) return null
  if (direction !== 'in' && direction !== 'out') return null
  if (typeof ts !== 'number' || !Number.isInteger(ts)) return null
  if (typeof content !== 'string') return null
  return { strategy_id, direction, ts, content }
}

/**
 * 校验并归一 `strategy_output_unsubscribed`（契约 webui-ws §2.3）；非法返回 null。
 * `reason` 只要求非空字符串：未知 reason 原样透传给文案映射兜底（不得丢弃退订信号）。
 */
export function normalizeStrategyOutputUnsubscribedPayload(
  raw: unknown,
): StrategyOutputUnsubscribedPayload | null {
  if (!isRecord(raw)) return null
  const { strategy_id, reason } = raw
  if (typeof strategy_id !== 'string' || strategy_id.length === 0) return null
  if (typeof reason !== 'string' || reason.length === 0) return null
  return {
    strategy_id,
    reason: reason as StrategyOutputUnsubscribedPayload['reason'],
  }
}

type StrategyOutputListener = (payload: StrategyOutputPayload) => void
type StrategyOutputUnsubscribedListener = (payload: StrategyOutputUnsubscribedPayload) => void

const outputListeners = new Set<StrategyOutputListener>()
const unsubscribedListeners = new Set<StrategyOutputUnsubscribedListener>()

/** 注册实时输出监听；返回退订函数 */
export function onStrategyOutput(listener: StrategyOutputListener): () => void {
  outputListeners.add(listener)
  return () => {
    outputListeners.delete(listener)
  }
}

/** 注册服务端退订通知监听；返回退订函数 */
export function onStrategyOutputUnsubscribed(
  listener: StrategyOutputUnsubscribedListener,
): () => void {
  unsubscribedListeners.add(listener)
  return () => {
    unsubscribedListeners.delete(listener)
  }
}

/** wsHandlers 入口：归一后分发给当前监听器；非法载荷直接丢弃 */
export function notifyStrategyOutput(raw: unknown): void {
  const payload = normalizeStrategyOutputPayload(raw)
  if (!payload) return
  for (const listener of [...outputListeners]) listener(payload)
}

/** wsHandlers 入口：归一后分发给当前监听器；非法载荷直接丢弃 */
export function notifyStrategyOutputUnsubscribed(raw: unknown): void {
  const payload = normalizeStrategyOutputUnsubscribedPayload(raw)
  if (!payload) return
  for (const listener of [...unsubscribedListeners]) listener(payload)
}

/** 测试专用：清空所有监听器（防止跨用例泄漏） */
export function resetStrategyConsoleLiveForTest(): void {
  outputListeners.clear()
  unsubscribedListeners.clear()
}

/** 测试专用：当前监听器数量（验证组件挂载/卸载成对增删，防止漏退订） */
export function strategyConsoleLiveListenerCountForTest(): { output: number; unsubscribed: number } {
  return { output: outputListeners.size, unsubscribed: unsubscribedListeners.size }
}

/** 订阅边界重叠窗口（毫秒）：容忍历史落库 ts（主进程收帧）与实时转发 ts（dzweb）的毫秒级差异 */
export const STRATEGY_CONSOLE_OVERLAP_WINDOW_MS = 5000

/** 历史行最小形状（`StrategyConsoleIoItem` 兼容；`id` 为 number） */
export type StrategyConsoleHistoryRow = Pick<
  StrategyConsoleIoItem,
  'id' | 'direction' | 'content' | 'ts'
>
/** 实时行最小形状（`strategy_output` 无 `id`） */
export type StrategyConsoleLiveRow = Pick<StrategyOutputPayload, 'direction' | 'content' | 'ts'>

/**
 * 在 `history` 中找未在 `claimedHistoryIds` 的历史行，满足与实时行同方向、同内容，
 * 且 `|history.ts - live.ts| <= windowMs`；取时间差最小者返回其 `id`，无匹配返回 null。
 * 多个实时行匹配同一历史行时由调用方把已认领的 `id` 放入 `claimedHistoryIds`（一行只消一条）。
 */
export function findBoundaryDuplicateHistoryId(
  history: readonly StrategyConsoleHistoryRow[],
  live: StrategyConsoleLiveRow,
  claimedHistoryIds: ReadonlySet<number>,
  windowMs: number = STRATEGY_CONSOLE_OVERLAP_WINDOW_MS,
): number | null {
  let bestId: number | null = null
  let bestDiff = Number.POSITIVE_INFINITY
  for (const row of history) {
    if (claimedHistoryIds.has(row.id)) continue
    if (row.direction !== live.direction || row.content !== live.content) continue
    const diff = Math.abs(row.ts - live.ts)
    if (diff > windowMs) continue
    if (diff < bestDiff) {
      bestDiff = diff
      bestId = row.id
    }
  }
  return bestId
}
