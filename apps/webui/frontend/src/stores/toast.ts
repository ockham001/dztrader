import { defineStore } from 'pinia'
import { ref } from 'vue'

export type ToastLevel = 'success' | 'info' | 'warning' | 'error'

/**
 * toast 上的**动作按钮**（#854「恢复默认列设置」的撤销入口）。
 *
 * 与 ADR 0080 决策 4 的分工：决策 4 约束的是「导出 / 复制这类操作回执不用瞬态 toast」（改走
 * 常驻行内文本），它没有覆盖「可逆操作的回执 + 撤销动作」这一类；本动作按钮不代替任何结果
 * 文本，只是撤销入口——恢复默认在面板里直接执行（可逆、不破坏数据；父规范 #842 拍板不弹
 * 二次确认），用户改乱了能一键回去。`run` 抛错时条目仍会关闭（回执不得停在屏幕上），错误
 * 由动作自己负责可见性。
 */
export interface ToastAction {
  /** 按钮文案（如「撤销」） */
  label: string
  /** 点击后执行的动作 */
  run: () => void
}

export interface ToastItem {
  id: number
  level: ToastLevel
  message: string
  /** 自动消失时长（ms）；0 = 常驻（不自动消失，仅手动关闭） */
  duration: number
  timer: ReturnType<typeof setTimeout> | null
  /** 自本条目进入可见区起的剩余时长（ms），hover 暂停时保留 */
  remaining: number
  /** 本条目开始计时的时刻（performance.now()），用于 hover 暂停时算剩余 */
  startedAt: number
  /** 是否正被 hover（暂停倒计时） */
  paused: boolean
  /** 动作按钮（null = 纯提示，不渲染按钮） */
  action: ToastAction | null
}

/** 同时可见的**瞬态**条数上限（ADR 0060 决策 6：超出排队，不丢弃） */
export const TOAST_MAX_VISIBLE = 3

/**
 * 同时可见的**常驻**条数上限（ADR 0063 决策 2）。
 *
 * 常驻条目不占瞬态的 3 条配额（否则 3 条常驻会把所有瞬态永久堵在队列里），但它们自己
 * 必须有上限：常驻只能手动关闭，没有上限时「每类连接失败各一条」能无限堆在屏幕右下角
 * （多账户 + 多网关同时故障即可堆满一屏）。超过上限时**最旧的常驻条目被关闭**——
 * 与瞬态的「排队等待」不同：常驻是「持续态」的提醒，同屏超过 3 条就说明用户已经无法
 * 逐条处理，留最新的 3 条比留最旧的更有用（旧条目的事实仍在消息中心留档）。
 */
export const TOAST_MAX_PERSISTENT = 3

/** 分级自动消失时长（ADR 0060 决策：info 4s / warning 6s / error 10s） */
export const TOAST_DURATION: Record<ToastLevel, number> = {
  success: 3000,
  info: 4000,
  warning: 6000,
  error: 10000,
}

let nextId = 1

export const useToastStore = defineStore('toast', () => {
  /** 正在显示的条目（瞬态最多 TOAST_MAX_VISIBLE 条 + 常驻最多 TOAST_MAX_PERSISTENT 条） */
  const items = ref<ToastItem[]>([])
  /** 等待补位的条目（可见区满时暂存，队首关闭后依次补位） */
  const queue = ref<ToastItem[]>([])

  function scheduleDismiss(item: ToastItem): void {
    if (item.duration <= 0) return // 常驻：不排定时器
    item.startedAt = performance.now()
    item.timer = setTimeout(() => dismiss(item.id), item.remaining)
  }

  /**
   * 从等待队列补位到可见区。
   *
   * 配额只按**瞬态**计算：常驻条目不占瞬态的 3 条配额（ADR 0063 决策 1）。
   */
  function promoteFromQueue(): void {
    while (transientCount() < TOAST_MAX_VISIBLE && queue.value.length > 0) {
      const next = queue.value.shift()!
      items.value.push(next)
      scheduleDismiss(next)
    }
  }

  /** 当前可见的瞬态（会自动消失的）条目数；常驻条目不占该配额（ADR 0063 决策 1） */
  function transientCount(): number {
    return items.value.filter(t => t.duration > 0).length
  }

  /** 当前可见的常驻条目（按入列顺序，最旧在前） */
  function persistentItems(): ToastItem[] {
    return items.value.filter(t => t.duration <= 0)
  }

  /** 常驻超上限时关闭最旧的一条（ADR 0063 决策 2：常驻无上限会堆满一屏） */
  function trimPersistent(): void {
    const persistent = persistentItems()
    for (let i = 0; i < persistent.length - TOAST_MAX_PERSISTENT; i++) {
      const victim = persistent[i]
      if (victim.timer) clearTimeout(victim.timer)
      items.value.splice(items.value.indexOf(victim), 1)
    }
  }

  function show(
    message: string,
    level: ToastLevel = 'success',
    duration?: number,
    action: ToastAction | null = null,
  ): number {
    const id = nextId++
    const effectiveDuration = duration ?? TOAST_DURATION[level]
    const item: ToastItem = {
      id,
      level,
      message,
      duration: effectiveDuration,
      timer: null,
      remaining: effectiveDuration,
      startedAt: 0,
      paused: false,
      action,
    }
    // 常驻条目（duration=0）永不自动消失，因此**不占**瞬态的「同时最多 3 条」配额——
    // 否则 3 条常驻就能把后续所有瞬态提示永久堵在队列里（审查实测）。
    // 它们另有自己的上限 TOAST_MAX_PERSISTENT（ADR 0063 决策 2）：超了关最旧的一条。
    const isPersistent = effectiveDuration <= 0
    if (isPersistent || transientCount() < TOAST_MAX_VISIBLE) {
      items.value.push(item)
      scheduleDismiss(item)
      if (isPersistent) trimPersistent()
    } else {
      // 可见区已满：排队等待补位（不丢弃，ADR 0060「超出排队」）
      queue.value.push(item)
    }
    return id
  }

  function success(message: string, duration?: number): number {
    return show(message, 'success', duration)
  }

  function info(message: string, duration?: number): number {
    return show(message, 'info', duration)
  }

  function warning(message: string, duration?: number): number {
    return show(message, 'warning', duration)
  }

  function error(message: string, duration?: number): number {
    return show(message, 'error', duration)
  }

  /** 常驻提示：不自动消失，仅手动关闭（契约 notify-ui 的 popup=true） */
  function persistent(message: string, level: ToastLevel = 'error'): number {
    return show(message, level, 0)
  }

  /** hover 暂停倒计时：记录剩余时长并清定时器 */
  function pause(id: number): void {
    const item = items.value.find(t => t.id === id)
    if (!item || item.duration <= 0 || item.paused) return
    item.paused = true
    item.remaining = Math.max(0, item.remaining - (performance.now() - item.startedAt))
    if (item.timer) {
      clearTimeout(item.timer)
      item.timer = null
    }
  }

  /** hover 离开恢复倒计时 */
  function resume(id: number): void {
    const item = items.value.find(t => t.id === id)
    if (!item || item.duration <= 0 || !item.paused) return
    item.paused = false
    scheduleDismiss(item)
  }

  function dismiss(id: number): void {
    const idx = items.value.findIndex(t => t.id === id)
    if (idx !== -1) {
      const item = items.value[idx]
      if (item.timer) clearTimeout(item.timer)
      items.value.splice(idx, 1)
      promoteFromQueue()
      return
    }
    // 还在排队区：直接从队列移除
    const qIdx = queue.value.findIndex(t => t.id === id)
    if (qIdx !== -1) queue.value.splice(qIdx, 1)
  }

  /**
   * 执行并消费某条 toast 的动作按钮：先执行动作，再关闭该条。
   *
   * `finally` 保证动作抛错时条目仍被关闭——否则用户会看到一条「已恢复，可撤销」的回执，
   * 点下去却永远停在屏幕上（回执与事实不符）。没有动作的条目是 no-op（不误关普通提示）。
   */
  function runAction(id: number): void {
    const item = items.value.find(t => t.id === id)
    if (!item || item.action === null) return
    const action = item.action
    try {
      action.run()
    } finally {
      dismiss(id)
    }
  }

  function clear(): void {
    items.value.forEach(t => { if (t.timer) clearTimeout(t.timer) })
    items.value = []
    queue.value = []
  }

  return {
    items, queue, show, success, info, warning, error, persistent,
    pause, resume, dismiss, runAction, clear,
  }
})
