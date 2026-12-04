/**
 * 统计基线轮询骨架（`tdStats` / `tdRiskStats` 共用；#587 收敛两份同构实现）。
 *
 * 为什么要有这个模块：合规统计（契约 rest §2.9.14）与父单统计（契约 rest §2.9.5）是两个
 * **不同端点、不同口径**的资源，store 必须各自持有自己的状态与响应解释逻辑；但「REST 基线 +
 * ≤1Hz 轮询 + 单请求代号 + 卸载即停」这套骨架完全同构（契约 webui-ws §5 第 10 条）。同一套
 * 骨架复制两份迟早漂移（例如一处补了「旧响应晚到不覆盖新基线」另一处忘了），按仓库
 * AGENTS §三.1「同一能力不允许两套实现并存」把骨架收敛到本模块，各 store 只保留
 * 「怎么解释自己的响应」。
 *
 * 职责边界：
 * - 本模块只管**调度**：何时发请求、哪个响应算数、卸载后是否停；
 * - 响应怎么落状态（available / degraded / 值）由调用方的 `apply` 决定；
 * - 错误怎么表示由调用方的 `onError` 决定（两个 store 都是记录 error 并保留旧值）。
 *
 * 并发语义（两个端点都要求）：每发起一次请求自增代号，**只有「最后一次发起且未停止」的
 * 响应允许写状态**——轮询与外部触发的重拉可能重叠，旧响应晚到会覆盖新基线（日切后把上一
 * 交易日写回屏幕）。这条语义与 #585/#247 的既有实现一致，收敛后只此一份。
 */

/** 轮询调度器（可注入：测试用可控回调替代浏览器定时器） */
export interface StatsPollScheduler {
  set(callback: () => void, delayMs: number): unknown
  clear(handle: unknown): void
}

const defaultScheduler: StatsPollScheduler = {
  set: (callback, delayMs) => setTimeout(callback, delayMs),
  clear: handle => clearTimeout(handle as ReturnType<typeof setTimeout>),
}

let scheduler: StatsPollScheduler = defaultScheduler

/** 测试专用：注入轮询调度器（生产路径使用默认 setTimeout） */
export function __setStatsPollSchedulerForTests(next: StatsPollScheduler): void {
  scheduler = next
}

/** 测试专用：恢复默认轮询调度器 */
export function __resetStatsPollSchedulerForTests(): void {
  scheduler = defaultScheduler
}

export interface StatsPollOptions<T> {
  /** 轮询间隔（契约 webui-ws §5 第 10 条：统计无 WS 推送，按需轮询 REST，≤1Hz） */
  intervalMs: number
  /** 拉一次基线（调用方绑定自己的端点） */
  fetch(): Promise<T>
  /** 落状态：**只在响应属于最新请求且未停止时**调用 */
  apply(value: T): void
  /** 记错误：**只在错误属于最新请求且未停止时**调用（由调用方决定保留旧值/降级） */
  onError(error: unknown): void
  /** 每次「最新请求」结束后调用（成功/失败都会调，用于 initialized 标记） */
  onSettled?(): void
}

export interface StatsPoll {
  /** 页面挂载：解除停止态、清旧定时器、立即拉一次 */
  start(): Promise<void>
  /** 立即重拉（`data_changed` 失效或手动刷新）；停止后为 no-op */
  refresh(): Promise<void>
  /** 页面卸载：置停止态并清定时器（在途响应到达后被丢弃） */
  stop(): void
  /** 当前是否处于停止态（未挂载 / 已卸载） */
  readonly stopped: boolean
}

export function createStatsPoll<T>(options: StatsPollOptions<T>): StatsPoll {
  let pollHandle: unknown = null
  let stopped = false
  let requestSeq = 0

  function clearPoll(): void {
    if (pollHandle !== null) {
      scheduler.clear(pollHandle)
      pollHandle = null
    }
  }

  /** 排下一次轮询（先清旧的，避免手动 refresh 后叠加定时器） */
  function schedulePoll(): void {
    if (stopped) return
    clearPoll()
    pollHandle = scheduler.set(() => {
      pollHandle = null
      void refresh()
    }, options.intervalMs)
  }

  async function refresh(): Promise<void> {
    if (stopped) return
    const seq = ++requestSeq
    try {
      const value = await options.fetch()
      // 停止（页面卸载）或已被更新的请求取代 → 丢弃，旧基线不得覆盖新基线
      if (stopped || seq !== requestSeq) return
      options.apply(value)
    } catch (e) {
      if (stopped || seq !== requestSeq) return
      options.onError(e)
    } finally {
      // 已停止或已被更新的请求取代：不排轮询（新的那次 refresh 会自己排），避免叠加定时器
      if (!stopped && seq === requestSeq) {
        options.onSettled?.()
        schedulePoll()
      }
    }
  }

  async function start(): Promise<void> {
    // 重新挂载时解除停止态（stop 只停定时器，不终结 store 生命周期）
    stopped = false
    clearPoll()
    await refresh()
  }

  function stop(): void {
    stopped = true
    clearPoll()
  }

  return {
    start,
    refresh,
    stop,
    get stopped() {
      return stopped
    },
  }
}
