/**
 * 重连后的数据面恢复统一入口（ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条 / §6）。
 *
 * 为什么要有这一层：断线重连后需要重拉的 REST 基线不止一处（策略列表、交易账户注册表、
 * 数据浏览器、系统设置……），各组件各写一份 `visibilitychange` / `connectionState` 监听
 * 会重复请求、漏判初始化、且难以收敛。这里只做三件事：
 * - 注册：各 store / 组件声明数据源身份、已初始化判定与刷新回调（ADR 0096 决策 1）；
 * - 触发：WS `onopen` 调用 `runDataRecovery()` 触发一次（重连成功 = 连接恢复 + 数据面恢复）；
 * - 单飞：同一数据源上一轮刷新仍在途时复用同一 Promise（并发触发不叠加请求），
 *   避免请求风暴；各数据源互相独立，一个数据源挂起不阻塞其它数据源。
 *
 * 只执行「已初始化」数据源：未打开过的页面不产生请求（契约 webui-ws §5 第 26 条）。
 * 单个数据源失败只记录告警，不阻断其它数据源，也不改变各 store 既有错误态 / 退避重试。
 */
export interface DataRecoverySource {
  /** 数据源稳定标识（同一恢复周期内按 id 去重；重复注册以后注册者为准） */
  id: string
  /** 已初始化判定：页面曾加载 / 已有数据请求（或镜像已到达）才返回 true */
  isInitialized: () => boolean
  /** 重连刷新回调：重拉 REST 基线并清除旧错误（返回值可为 Promise） */
  refresh: () => void | Promise<void>
}

const sources = new Map<string, DataRecoverySource>()
/** 每个数据源在途的刷新（单飞：上一轮未结算前不叠加新请求） */
const inFlight = new Map<string, Promise<void>>()

export function registerDataRecoverySource(source: DataRecoverySource): () => void {
  sources.set(source.id, source)
  return () => {
    if (sources.get(source.id) === source) sources.delete(source.id)
  }
}

function refreshSource(source: DataRecoverySource): Promise<void> {
  const running = inFlight.get(source.id)
  if (running) return running
  let refresh: Promise<void>
  try {
    refresh = Promise.resolve(source.refresh())
  } catch (err) {
    refresh = Promise.reject(err)
  }
  const settled = refresh
    .catch((err: unknown) => {
      console.warn('reconnect data recovery failed', source.id, err)
    })
    .finally(() => {
      if (inFlight.get(source.id) === settled) inFlight.delete(source.id)
    })
  inFlight.set(source.id, settled)
  return settled
}

function isReady(source: DataRecoverySource): boolean {
  try {
    return source.isInitialized()
  } catch {
    return false
  }
}

export function runDataRecovery(): Promise<void> {
  const pending: Promise<void>[] = []
  for (const source of [...sources.values()]) {
    if (!isReady(source)) continue
    pending.push(refreshSource(source))
  }
  return Promise.all(pending).then(() => undefined)
}
