import { defineStore } from 'pinia'
import { computed, ref } from 'vue'
import { useToastStore } from '@/stores/toast'
import type { NotifyUiPayload } from '@/types/mirror'

export type NotifyLevel = 'info' | 'warning' | 'error'

export interface NotifyItem {
  /** 稳定标识：用于折叠更新与已读判定（不上行，本地生成） */
  id: string
  source?: string
  message: string
  level: NotifyLevel
  /** 毫秒时间戳（契约 payload 是 Unix 秒，入 store 后统一换算） */
  timestamp: number
  /** 是否出常驻 toast（契约 notify-ui 的 popup；ADR 0080 决策 2：唯一判据，false 只进消息中心） */
  popup?: boolean
  /** 账户维度（契约 notify-ui 可选字段；参与折叠指纹，缺省表示与账户无关） */
  account_id?: string
  /** 去重折叠次数，dzweb 填（契约 notify-ui）；1 = 未折叠 */
  count: number
}

/** 缓存上限（与后端 NotifyCache 默认一致；后端可配，前端不读配置） */
const MAX_ITEMS = 100

/** 仪表盘面板显示条数 */
export const NOTIFY_PANEL_LIMIT = 50

/**
 * 折叠指纹：source + level + account_id + **原始文本**（与 dzweb 指纹同形，契约 notify-ui）。
 *
 * 它只用于把 dzweb 折叠后的 `count>1` 广播对齐到已有行；归一化指纹与窗口/冷却判定
 * 只在 dzweb 做（ADR 0060 决策 4），前端不重算。`count===1` 一律视为新条目（#530 B2）。
 * `account_id` 参与指纹（ADR 0080 决策 7）：dzweb 不折叠不同账户的同文案消息，前端就地
 * 更新也必须按账户对齐，否则 A 账户的折叠广播会落到 B 账户的行上（张冠李戴）。
 */
function foldKey(item: {
  source?: string
  level: NotifyLevel
  account_id?: string
  message: string
}): string {
  return `${item.source ?? ''}\x1f${item.level}\x1f${item.account_id ?? ''}\x1f${item.message}`
}

/**
 * notify_ui 统一分发（契约 notify-ui / ADR 0080）。
 *
 * 职责分工：
 * - **去重折叠在 dzweb**：后端已按指纹窗口合并并填 `count`。前端只在 `count>1`
 *   时把折叠结果**就地更新**到已有行（不新增、不重复提示）；`count===1` 表示后端
 *   把它当成新条目（冷却/淘汰后重现），必须新增行并重新提示——不得按指纹永久折叠；
 * - **两个呈现面，职责唯一且不重叠**（ADR 0080 决策 1）：消息中心（本 store 的 `items`）
 *   是**必达面**，与 `popup` 无关一律入列；toast 是**可选增强面**，只由 `popup=true`
 *   触发且为常驻形态（不自动消失、不遮挡）。
 *
 * 已读状态纯前端内存（刷新后清零）：已读不是运维刚需，不为它加后端字段。
 */
export const useNotifyStore = defineStore('notify', () => {
  const items = ref<NotifyItem[]>([])
  /**
   * 已读条目的 id 集合（纯前端内存，刷新后清零）。
   *
   * 为什么不用「时间戳水位」：折叠会把**旧条目**的 timestamp 更新成比列表末元素更新，
   * 水位式判定会让这条老消息重新变成未读、徽标卡在 1 且「全部已读」清不掉（审查实测）。
   * 按 id 记已读对折叠天然正确——折叠只改已有条目的 count/timestamp，不改 id。
   */
  const readIds = ref(new Set<string>())

  const unreadCount = computed(
    () => items.value.filter(i => !readIds.value.has(i.id)).length,
  )

  /** 面板显示用：最近 NOTIFY_PANEL_LIMIT 条，新的在前 */
  const recent = computed(() => items.value.slice(-NOTIFY_PANEL_LIMIT).reverse())

  function nextId(): string {
    return `${Date.now()}-${Math.random().toString(36).slice(2, 9)}`
  }

  /**
   * 收一条通知（WS 增量或历史基线）。
   * @param message 正文
   * @param source 来源
   * @param level 级别（缺省 error，与既有 handler 规范化一致）
   * @param popup 是否出常驻 toast（契约 notify-ui）
   * @param timestamp 契约是 Unix 秒；缺省用当前时间
   * @param count 后端折叠计数（缺省 1）
   * @param accountId 账户维度（可选；参与折叠对齐，契约 notify-ui / ADR 0080 决策 7）
   */
  function push(
    message: string,
    source?: string,
    level?: NotifyLevel,
    popup?: boolean,
    timestamp?: number,
    count?: number,
    accountId?: string,
  ): void {
    if (!message) return // 空消息不提示不缓存
    const lv = level ?? 'error'
    const ts = timestamp === undefined ? Date.now() : timestamp * 1000
    const foldedCount = count && count > 0 ? count : 1

    // 契约 notify-ui「前端义务」：只有 `count > 1`（dzweb 已折叠的结果）才就地更新；
    // `count === 1` 是**新条目**（冷却到期 / 缓存淘汰后重新出现），必须新增行并重新提示。
    // 若按指纹无条件折叠，复发事件会被永久静默（审查 blocker B2 / #530）——ADR 0060
    // 明确否决过前端折叠。
    if (foldedCount > 1) {
      const key = foldKey({ source, level: lv, account_id: accountId, message })
      // 从新到旧找：dzweb 折叠时合并的是**最新的**同指纹条目（缓存里可能同时存在冷却前后
      // 两个 epoch 的同文案条目），前端必须更新同一条，否则会把旧 epoch 的计数当成新的。
      for (let i = items.value.length - 1; i >= 0; i--) {
        const existing = items.value[i]
        if (foldKey(existing) !== key) continue
        // 同一 epoch 内 count 单调递增；取 max 防帧乱序（count===1 走不到这里，不会跨 epoch 复用）
        existing.count = Math.max(existing.count, foldedCount)
        existing.timestamp = ts
        existing.popup = popup ?? existing.popup
        // 折叠命中不重复弹 toast：用户已经看过这条（ADR 0060：窗口内不重复提示）
        return
      }
    }

    items.value.push({
      id: nextId(),
      source,
      message,
      level: lv,
      timestamp: ts,
      popup,
      account_id: accountId,
      count: foldedCount,
    })
    if (items.value.length > MAX_ITEMS) {
      items.value.splice(0, items.value.length - MAX_ITEMS)
    }

    // 呈现面（ADR 0080 决策 1/2）：消息中心是必达面（条目上面已入列）；
    // toast 只由 popup=true 触发，且必须是常驻形态——popup=false 不弹任何 toast。
    // 分级瞬时 toast（info 4s / warning 6s / error 10s）保留给其它业务 toast，通知路径不再调用。
    if (popup) {
      useToastStore().persistent(message, lv)
    }
  }

  /**
   * 用 GET /api/notifications 的返回值重建列表（历史基线，刷新后仍有内容）。
   *
   * 入参是契约单源的 `NotifyUiPayload`（与 WS `notify_ui` 同形，契约 rest §2.6），
   * 类型经 `types/generated.ts` 提供——**不再**用裸 `Record<string, unknown>` 承接后再
   * 逐字段 `typeof` 猜测（#539 M7 / checklist A7）。字段仍做最小防御：跨版本升级时后端
   * 可能先于前端部署，缺字段不得让消息中心整块崩掉。
   */
  function applyBaseline(payloads: NotifyUiPayload[]): void {
    items.value = []
    for (const p of payloads) {
      const rawLevel: unknown = p.level
      const level: NotifyLevel =
        rawLevel === 'info' ? 'info' : rawLevel === 'warning' ? 'warning' : 'error'
      const ts = typeof p.timestamp === 'number' ? p.timestamp * 1000 : Date.now()
      items.value.push({
        id: nextId(),
        source: typeof p.source === 'string' ? p.source : undefined,
        message: typeof p.message === 'string' ? p.message : '',
        level,
        timestamp: ts,
        popup: p.popup === true,
        account_id: typeof p.account_id === 'string' ? p.account_id : undefined,
        count: typeof p.count === 'number' && p.count > 0 ? p.count : 1,
      })
    }
    if (items.value.length > MAX_ITEMS) {
      items.value.splice(0, items.value.length - MAX_ITEMS)
    }
    // 基线视为已读：用户刚打开页面，不把历史全算成未读
    readIds.value = new Set(items.value.map(i => i.id))
  }

  /** 全部标为已读 */
  function markAllRead(): void {
    readIds.value = new Set(items.value.map(i => i.id))
  }

  function clear(): void {
    items.value = []
    readIds.value = new Set()
  }

  return { items, recent, unreadCount, push, applyBaseline, markAllRead, clear }
})
