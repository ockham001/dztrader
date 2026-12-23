import { defineStore } from 'pinia'
import { computed, ref } from 'vue'
import { tdApi } from '@/api/td'
import { isTdAccountReady } from '@/composables/tdAccountSession'
import { createTdRetryTimer, tdDegradedText } from '@/composables/tdListStore'
// `tdAccounts ↔ tdTradingAccounts` 是一对**静态 ESM 环**：`tdAccounts` 顶部静态 import 本
// store（`clearAccountRows` 内取 `useTdTradingAccountsStore`），本文件反向 import 它只为读状态
// 镜像。两侧都只在**函数体内**取用对方导出，ESM live binding 下安全（Pinia 跨 store 常规做法）
// ——不得把 `useTdAccountsStore()` 提到模块求值期。
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { useToastStore } from '@/stores/toast'
import type { TdDegradedReason, TdRecentPayload, TdTradingAccountRow } from '@/types/api'

/**
 * 交易数据 · 资金 store（契约 rest §2.9.1/§2.9.2/§2.9.4/§2.9.8，契约 webui-ws §2.5/§5）。
 *
 * 为什么**不用** `createTdListStore`（不是风格取舍，是语义冲突）：
 * - 列表工厂按 `sort_key` 字符串降序插入、跟随 `cursor` 分页；资金行**没有 `sort_key`**
 *   （契约 rest §2.9.4 字段表），端点**不分页**（`next_cursor` 恒 null、`limit`/`cursor` 被
 *   忽略，契约 rest §2.9.2）。
 * - 列表工厂是有界窗口（超过 capacity 丢最旧行）；资金是**绝对态**——一行 = 一个**仪表盘
 *   账户范围**的账户（#792 / ADR 0079 Amend：含未登录 / 网关进程未运行的账户；有最后快照
 *   或 `has_data:false` 占位行），丢一行就是向用户宣告一个并不存在的账户（契约 webui-ws
 *   §5 第 13 条：不用假数据冒充）。
 * - 资金行集合已经就是仪表盘账户范围的账户集合，信封 `online_accounts` 是独立的 Ready
 *   集合（仅作离线判据的**兜底**——状态镜像未到达时回落；判据函数在 `composables/
 *   tdAccountSession`，刷新守卫与视图 `isAccountReady` / `fundRefreshableAccounts`
 *   同源，#792/#801），不存在列表工厂
 *   那种「在线集合 vs 已返回账户全集」的筛选推导。
 *
 * 因此本文件是资金**更小的一份** store：REST 基线（单请求）+ WS 单行绝对态覆盖（同键
 * `seq` 大者胜）+ 降级退避 + `data_changed` 重置。展示/格式化纯函数在
 * `composables/tdFundView`，离线判据在 `composables/tdAccountSession`，本文件不重复实现。
 *
 * 与持仓的两处关键差异，均在契约里有依据：
 * - **业务键 = account_id**（契约 rest §2.9.6），一个账户只有一行资金卡；
 * - **`has_data:false` 的行也是有效数据**（无资金记录的账户仍返回，契约 rest §2.9.4），
 *   因此绝不能按「资金字段全 null」筛掉它——那会让「无记录」从面板上消失。
 *
 * #792 / ADR 0079 Amend：**登出 / 断线不清行**——账户转为离线行只是样式弱化，行仍保留；
 * 只有删除账户（或账户从配置消失）才移除。`clearAccount` 只在删除账户时调用。
 */
export const useTdTradingAccountsStore = defineStore('tdTradingAccounts', () => {
  // === 数据 ===
  /** 资金行（仪表盘账户范围每账户一行；按服务端 `account_id` 升序） */
  const rows = ref<TdTradingAccountRow[]>([])
  /** 信封在线（Ready）账户集合（`online_accounts`；仅作离线判据兜底——状态镜像未到达时回落，#792/#801） */
  const onlineAccounts = ref<string[]>([])
  /** 当前交易日（信封 trading_day；资金行 date 是各账户锚点日，两者不同） */
  const tradingDay = ref<string | null>(null)

  // === 加载/降级 ===
  const loading = ref(false)
  const initialized = ref(false)
  const error = ref<string | null>(null)
  const available = ref(true)
  const degradedReason = ref<TdDegradedReason | null>(null)

  // === 手动刷新（契约 rest §2.9.11 / webui-ws §5 第 15 条）===
  /** 各账户刷新 pending（键 = account_id；清除信号 = 同账户新 seq / 3s 超时 / 请求失败） */
  const refreshPending = ref<Record<string, boolean>>({})
  /** pending 超时定时器（7×24 长跑：所有清除路径都必须 delete，防泄漏） */
  const refreshTimers = new Map<string, ReturnType<typeof setTimeout>>()
  const REFRESH_TIMEOUT_MS = 3000

  // === 内部状态（非响应式）===
  /** 每个账户已见过的最大 seq（同账户 seq 严格回退 = 数据重置，契约 webui-ws §5 第 8 条） */
  let maxSeqByAccount = new Map<string, number>()
  /** 请求代号：只有最后一次发起的请求允许写状态（重置/重拉并发时旧响应不得覆盖新基线） */
  let requestSeq = 0
  /** 降级重试定时器（与委托/成交/持仓共用 `createTdRetryTimer`，退避口径唯一；dispose 后由 init 重新武装） */
  const retryTimer = createTdRetryTimer()
  let retryAttempt = 0
  let disposed = false

  // === 派生状态 ===
  /**
   * 是否「无数据」空态：**成功**读到基线且没有任何资金行。
   * 降级与请求失败都不是「无数据」——不能让用户把「库读不了」看成「没有账户」
   * （契约 webui-ws §5 第 13 条）。
   */
  const isEmpty = computed<boolean>(
    () => available.value && error.value === null && rows.value.length === 0)

  /** 降级提示文案（可用时为空串；与委托/成交/持仓共用 `tdDegradedText`，同一故障同一句话） */
  const degradedText = computed<string>(() => (available.value ? '' : tdDegradedText(degradedReason.value)))

  /** 资金行数 = 仪表盘账户范围账户数（每账户一行，含 `has_data:false` 的占位行；#792） */
  const totalAccounts = computed<number>(() => rows.value.length)

  /** 服务端顺序（契约 rest §2.9.2）：items 按 `account_id` 升序；字符串按原值比较（账户 ID 为 ASCII） */
  function compareTradingAccountRows(a: TdTradingAccountRow, b: TdTradingAccountRow): number {
    if (a.account_id === b.account_id) return 0
    return a.account_id < b.account_id ? -1 : 1
  }

  function clearRetry(): void {
    retryTimer.clear()
  }

  function scheduleRetry(): void {
    if (disposed) return
    retryTimer.schedule(retryAttempt, () => {
      void loadBaseline()
    })
    retryAttempt += 1
  }

  /** 清空**行数据**（重置触发共用；不发起请求） */
  function clearData(): void {
    rows.value = []
    onlineAccounts.value = []
    tradingDay.value = null
    maxSeqByAccount = new Map()
    clearAllRefreshPending()
  }

  /** 从当前行重建每账户 seq 水位（水位只来自有记录的行；has_data:false 行 seq 为 null） */
  function rebuildMaxSeq(): void {
    const map = new Map<string, number>()
    for (const row of rows.value) {
      if (row.seq === null) continue
      const current = map.get(row.account_id)
      if (current === undefined || row.seq > current) map.set(row.account_id, row.seq)
    }
    maxSeqByAccount = map
  }

  /** 记录该账户已见的最大 seq（合并判据的唯一写入点） */
  function absorbSeq(row: TdTradingAccountRow): void {
    if (row.seq === null) return
    const current = maxSeqByAccount.get(row.account_id)
    if (current === undefined || row.seq > current) maxSeqByAccount.set(row.account_id, row.seq)
  }

  /** 把账户并入在线集合（资金事件只来自在线账户；集合顺序不承诺，排序只为稳定） */
  function absorbOnline(account: string): void {
    if (onlineAccounts.value.includes(account)) return
    onlineAccounts.value = [...onlineAccounts.value, account].sort()
  }

  /** 事件行是否可消费（协议载荷可能被中间层污染；坏行丢弃而不是让 store 抛错） */
  function isValidEventRow(row: TdTradingAccountRow | undefined): row is TdTradingAccountRow {
    return !!row && typeof row === 'object'
      && typeof row.account_id === 'string' && row.account_id !== ''
      && typeof row.seq === 'number'
  }

  function clearRefreshPending(accountId: string): void {
    const timer = refreshTimers.get(accountId)
    if (timer) {
      clearTimeout(timer)
      refreshTimers.delete(accountId)
    }
    if (refreshPending.value[accountId]) {
      refreshPending.value = { ...refreshPending.value, [accountId]: false }
    }
  }

  function clearAllRefreshPending(): void {
    for (const accountId of refreshTimers.keys()) clearRefreshPending(accountId)
    refreshPending.value = {}
  }

  /**
   * 手动刷新单账户资金（契约 rest §2.9.11 / webui-ws §5 第 15 条）。
   *
   * - 离线（非 Ready）账户不得发起（REST 会 409）；返回值 false 表示未发起或失败。
   *   可刷新判据与视图 `fundRefreshableAccounts` **同源**：唯一判据函数 `isTdAccountReady`
   *   （状态镜像优先、信封 `online_accounts` 只兜底，#792/#801），本处不另写一份。
   *   #1121：仪表盘标题行「刷新全部在线账户」对在线账户逐个调用本函数（不调 `refresh_all`）。
   * - 成功只代表已写入事件通道：保持 pending，等**同账户新 seq** 清除（失败清 pending + 错误提示）。
   * - 3s 超时兜底提示「刷新超时，稍后自动更新」（与契约文案一致）。
   */
  async function refreshAccount(accountId: string): Promise<boolean> {
    if (disposed || accountId === '') return false
    // 状态镜像优先、信封只兜底：只看信封会与视图漂移——状态帧已 Ready 而信封尚未刷新时，
    // 视图按钮可点而这里会静默返回 false（#792/#801 同一判据的收敛）。
    if (!isTdAccountReady(accountId, useTdAccountsStore().statuses, onlineAccounts.value)) return false
    if (refreshPending.value[accountId]) return false
    refreshPending.value = { ...refreshPending.value, [accountId]: true }
    const timer = setTimeout(() => {
      refreshTimers.delete(accountId)
      if (!refreshPending.value[accountId]) return
      refreshPending.value = { ...refreshPending.value, [accountId]: false }
      useToastStore().warning('刷新超时，稍后自动更新')
    }, REFRESH_TIMEOUT_MS)
    refreshTimers.set(accountId, timer)
    try {
      await tdApi.refreshTradingAccount(accountId)
      return true
    } catch (e) {
      clearRefreshPending(accountId)
      useToastStore().error(e instanceof Error ? e.message : '刷新请求失败')
      return false
    }
  }

  /**
   * 拉资金基线（契约 rest §2.9.1–§2.9.4）。
   *
   * **单请求、不翻页**：端点不分页（`next_cursor` 恒 null，`limit`/`cursor` 被忽略，契约
   * rest §2.9.2）。实现上刻意不读 `next_cursor`——即使服务端异常返回非 null，也不得跟随，
   * 否则一次刷新可能被拖成无限翻页。
   *
   * #792 / ADR 0079 Amend：服务端实时返回的是**仪表盘账户范围**的账户行——含未登录 /
   * 网关进程未运行的账户（有最后资金快照，或 `has_data:false` 占位行）；信封
   * `online_accounts` 仍是 Ready 集合，只用于离线判据兜底。
   *
   * 响应判别：
   * - `available:true` → 整体替换行集合（账户范围与各账户锚点日的权威快照）；
   * - `available:false` → 进降级态并退避重试，**保留已有行**（旧快照比假空态安全，但绝不显示 0）；
   * - HTTP 失败 → 记录 error，保留已有行（不把面板清成「没有账户」）。
   */
  async function loadBaseline(): Promise<void> {
    if (disposed) return
    const seq = ++requestSeq
    loading.value = true
    try {
      const response = await tdApi.getTradingAccounts()
      // 请求在途时被卸载 / 被更新的请求取代：丢弃响应，别让旧基线覆盖新基线
      if (disposed || seq !== requestSeq) return
      if (response.available === false) {
        available.value = false
        degradedReason.value = response.reason
        scheduleRetry()
        return
      }
      available.value = true
      degradedReason.value = null
      error.value = null
      retryAttempt = 0
      clearRetry()
      tradingDay.value = response.trading_day
      onlineAccounts.value = [...response.online_accounts]
      // 基线 = 权威快照（仪表盘账户范围 + 各账户锚点日）：**整体替换**而不是合并——REST 没
      // 返回的账户 = 已不在仪表盘账户范围内（契约 rest §2.9.1/§2.9.4；#792 / ADR 0079 Amend
      // 起范围含未登录 / 网关未运行账户），保留旧行会留下幽灵资金卡。
      rows.value = [...response.items].sort(compareTradingAccountRows)
      rebuildMaxSeq()
    } catch (e) {
      if (disposed || seq !== requestSeq) return
      error.value = e instanceof Error ? e.message : String(e)
      // HTTP 失败（dzweb 重启/网络抖动）同样按退避重试；保留已有行，不伪造空态
      scheduleRetry()
    } finally {
      if (seq === requestSeq) {
        loading.value = false
        initialized.value = true
      }
    }
  }

  /**
   * 重置并重拉（`data_changed{scope:"td"}` / 页面挂载的统一入口）。
   * 先清空再拉：绝对态下旧行属于旧账户集合或旧锚点日，留着会与「清空重拉」的契约义务冲突
   * （契约 webui-ws §5 第 10 条）。
   */
  async function resetAndReload(): Promise<void> {
    clearData()
    await loadBaseline()
  }

  /**
   * 页面挂载：拉基线。每次挂载都重拉：store 是单例，离开期间 WS 增量仍在到达且可能跨日切，
   * 旧窗口不可信。
   *
   * 同时**重新武装退避定时器并把退避档位复位到首档**：`dispose()` 会停用定时器，若不在挂载时
   * `reset()`，卸载再挂载后一旦基线降级就不会再退避重试（只剩 `data_changed` 兜底）；而沿用
   * 卸载前的 attempt 会让首轮失败直接跳到更大的退避间隔。两者都违背契约 webui-ws §5 第 13 条。
   */
  async function init(): Promise<void> {
    // dispose 只停流量、不终结 store 生命周期；这里解除停用、重新武装定时器并从首档退避
    disposed = false
    retryTimer.reset()
    retryAttempt = 0
    await resetAndReload()
  }

  /**
   * 把一条资金行并入绝对态集合（`judgeReset = true` 时判「同账户 seq 回退 = 数据重置」）。
   *
   * 合并规则（契约 webui-ws §2.5/§5 第 8 条 + 契约 rest §2.9.6）：
   * - 业务键 = `account_id`：同键 **`seq` 大者胜**；相等视为重复消息（幂等，重复无害）；
   * - 同账户 **`seq` 严格回退** = 数据重置（进程重启/库重置）→ 清空并重拉基线，本事件不再 apply；
   * - 新账户：按 `account_id` 升序插入（与服务端顺序一致），并入在线集合。
   *
   * 为什么严格回退直接判重置而不是当乱序丢弃：资金是**单账户单行**的绝对态，没有第二条记录
   * 能区分「更旧的乱序事件」与「重置后的新序列」；契约 webui-ws §5 第 8 条要求后者必须重拉，
   * 而前者按此处理的代价只是一次基线重拉（结果仍收敛到权威快照），不会写错数据。
   *
   * `has_data` 不做判定：WS 行恒为 `true`（契约 rest §2.9.4），无记录行只来自 REST 基线。
   */
  function mergeEventRow(row: TdTradingAccountRow, judgeReset: boolean): void {
    if (judgeReset) {
      const watermark = maxSeqByAccount.get(row.account_id)
      if (watermark !== undefined && row.seq !== null && row.seq < watermark) {
        void resetAndReload()
        return
      }
    }
    const index = rows.value.findIndex(item => item.account_id === row.account_id)
    if (index >= 0) {
      const currentSeq = rows.value[index].seq
      // 同键 seq 大者胜；相等 = 重复消息。当前行无 seq（has_data:false）时视为必被覆盖。
      if (row.seq !== null && currentSeq !== null && row.seq <= currentSeq) return
      const next = rows.value.slice()
      next[index] = row
      rows.value = next
    } else {
      rows.value = [...rows.value, row].sort(compareTradingAccountRows)
    }
    absorbSeq(row)
    absorbOnline(row.account_id)
    // 契约 webui-ws §5 第 15 条：同账户资金事件（新 seq）到达 = 本次刷新生效信号。
    clearRefreshPending(row.account_id)
  }

  /**
   * 收到一条 `td_trading_account`（契约 webui-ws §2.5）：绝对态按业务键覆盖。
   * 事件只来自在线账户、`has_data` 恒 true，因此一次事件 = 该账户的最新资金快照。
   */
  function applyTradingAccountEvent(row: TdTradingAccountRow): void {
    if (disposed) return
    if (!isValidEventRow(row)) return
    mergeEventRow(row, true)
  }

  /**
   * 收到建连补发 `td_recent`（契约 webui-ws §2.5）：认领 `td_trading_account` 事件并入，
   * 随后重拉 REST 基线（补发有界，不能替代基线；契约 webui-ws §5 第 7 条 / §6）。
   *
   * 补发环从旧到新，其 seq 可能低于本地水位——因此**不判 seq 回退**（一次正常重连不该被
   * 误判成数据重置），同键仍按 seq 大者胜并入；基线到达后按权威快照整体替换收敛。
   * 这里用 `loadBaseline` 而不是「清空重拉」：补发先并入可避免重拉窗口内的空屏，重拉失败时
   * 也保留已并入的补发与旧行（不把一次网络抖动变成「没有账户」）。
   * 页面未初始化时不发请求（store 是单例，无视图时不产生流量）。
   */
  function applyRecent(payload: TdRecentPayload | undefined): void {
    if (disposed || !initialized.value) return
    if (!Array.isArray(payload?.events)) return
    for (const event of payload.events) {
      if (event?.type !== 'td_trading_account') continue
      const row = event.data as TdTradingAccountRow | undefined
      if (!isValidEventRow(row)) continue
      mergeEventRow(row, false)
    }
    void loadBaseline()
  }

  /** `data_changed` 分发（契约 webui-ws §2.3）：scope=td 才清空重拉 */
  async function handleDataChanged(scope?: string): Promise<void> {
    if (scope !== 'td') return
    if (disposed || !initialized.value) return
    await resetAndReload()
  }

  /**
   * 按账户立即清除该账户的资金行——**只在删除账户时调用**（#792 / ADR 0079 Amend）。
   *
   * #792 起仪表盘资金行展示的是仪表盘账户范围（含未登录 / 网关进程未运行的账户的最后
   * 快照或 `has_data:false` 占位行），**登出 / 断线不再清行**：账户转为离线行只是样式
   * 弱化，行仍保留。只有删除账户（或账户从配置消失）才移除。清理由交易账户 store
   * （`stores/tdAccounts`）在删除受理后调用，本函数不发起任何请求。
   *
   * 同步维护的不变量：
   * - 从 `rows` 删除该账户行并**重建 `maxSeq` 水位**（水位随行消失，避免重新登录后首帧
   *   低 seq 被误判成「数据重置」）；
   * - 从 `onlineAccounts` 移除；清该账户的刷新 pending / 超时定时器（7×24 长跑不得泄漏）；
   * - `initialized` / `tradingDay` / 错误态保持不变（清行不是基线重置）。
   *
   * 刻意**不** gate 在 `initialized` 上：未初始化时 store 里也可能已有 WS 增量行（单例
   * store 在页面卸载期间仍收帧），清理路径必须总是安全且幂等。
   */
  function clearAccount(accountId: string): void {
    if (accountId === '') return
    rows.value = rows.value.filter(row => row.account_id !== accountId)
    rebuildMaxSeq()
    if (onlineAccounts.value.includes(accountId)) {
      onlineAccounts.value = onlineAccounts.value.filter(account => account !== accountId)
    }
    clearRefreshPending(accountId)
  }

  /** 页面卸载：停退避重试与在途响应写入（卸载只停流量；重新挂载由 `init()` 重新武装定时器） */
  function dispose(): void {
    disposed = true
    clearRetry()
    clearAllRefreshPending()
    retryTimer.dispose()
  }

  return {
    rows,
    onlineAccounts,
    tradingDay,
    loading,
    initialized,
    error,
    available,
    degradedReason,
    degradedText,
    isEmpty,
    refreshPending,
    totalAccounts,
    init,
    loadBaseline,
    refreshAccount,
    applyTradingAccountEvent,
    applyRecent,
    handleDataChanged,
    clearAccount,
    dispose,
  }
})
