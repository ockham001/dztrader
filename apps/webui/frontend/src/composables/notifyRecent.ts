/**
 * 通知折叠最近明细的展示口径唯一实现（#1312；契约 notify-ui / ADR 0098 决策 7）。
 *
 * 为什么收敛成一个纯函数模块：仪表盘消息面板与消息中心抽屉渲染的是**同一批通知**（同一个
 * `useNotifyStore().items`），主展示取 `recent` 最新一条还是顶层 `message`、展开项顺序、
 * 「最近 N 条，共 count 次」摘要的判定若在两边各写一遍模板，改口径必然漏一处。
 *
 * **不依赖任何 store**：时间文案由调用方格式化（抽屉用绝对时间、面板用相对时间）；
 * 这里只决定展示哪条文案、展开项顺序、是否可展开与摘要文本。
 */
import type { NotifyItem, NotifyRecentItem } from '@/stores/notify'

/**
 * 主展示文案：有非空 `recent` 取**末项**（升序数组最新一条）的正文；
 * 无 `recent`（旧数据 / 未折叠）回落顶层 `message`。
 */
export function notifyDisplayMessage(item: Pick<NotifyItem, 'message' | 'recent'>): string {
  if (Array.isArray(item.recent) && item.recent.length > 0) {
    return item.recent[item.recent.length - 1].message
  }
  return item.message
}

/** 展开明细项（最新在前；无 `recent` 返回空数组） */
export function notifyRecentItems(
  item: Pick<NotifyItem, 'recent'>,
): NotifyRecentItem[] {
  if (!Array.isArray(item.recent) || item.recent.length === 0) return []
  return [...item.recent].reverse()
}

/**
 * 折叠摘要：「最近 N 条，共 count 次」。
 *
 * 仅当 `count > recent.length`（更早事件已按上限丢弃）时返回该文案，否则返回空串——
 * count 与已展示明细条数一致时不需要再解释「还有更早的」。
 */
export function notifyRecentSummary(item: Pick<NotifyItem, 'count' | 'recent'>): string {
  const count = item.recent?.length ?? 0
  if (item.count > count && count > 0) {
    return `最近 ${count} 条，共 ${item.count} 次`
  }
  return ''
}

/** 是否可展开查看最近 N 条明细 */
export function notifyCanExpand(item: Pick<NotifyItem, 'recent'>): boolean {
  return Array.isArray(item.recent) && item.recent.length > 0
}

/** 展开 / 收起按钮文案（两个呈现面共用；折叠态含最近 N 条条数） */
export function notifyExpandLabel(item: Pick<NotifyItem, 'recent'>, expanded: boolean): string {
  if (expanded) return '收起'
  return `展开最近 ${item.recent?.length ?? 0} 条`
}
