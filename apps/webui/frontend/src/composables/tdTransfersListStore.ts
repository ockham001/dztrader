/**
 * 转账流水历史列表的 **REST-only 游标 store**（#935；契约 rest §2.9.20）。
 *
 * ## 为什么不用 `createTdListStore`
 *
 * `createTdListStore` 的行类型要求 `TdListRow`（`seq` / `sort_key`），合并逻辑按 `sort_key`
 * 字符串降序插入、按业务键 + `seq` 大者胜，并且带有 WS 增量批量合并与有界窗口。转账流水行
 * **没有 `seq` / `sort_key`**（契约 rest §2.9.20 明确「不返回内部排序键与 seq」），顺序由服务端
 * 全序（交易日内秒锚点 → account_id → 稳定业务键降序）保证，数据来源是**纯 REST 直查**（无 WS、
 * 无日切/重连增量）。这与 `PositionsTab.vue` / `stores/tdPositions.ts` 同一先例：不复用列表
 * 工厂，而是组件局部的历史查询状态 + 游标翻页 + 请求代次守卫 + 降级退避。
 *
 * ## 复用的既有实现（不另写一套）
 *
 * - 账户筛选判定（「未改过筛选 = 全选」与「生效账户 = 与选项全集求交」）→ `tdListTab` 的
 *   `tdListEffectiveAccounts` / `tdListAllAccountsSelected`；
 * - 降级退避节奏 → `tdListStore` 的 `createTdRetryTimer` / `tdRetryDelay`（2s / 4s / 8s …）；
 * - 降级文案 → `tdListStore` 的 `tdDegradedText`（与委托/成交/持仓同一句话，本 tab 会自动重试）。
 *
 * ## 游标分页
 *
 * - 首页不传 `cursor`；下一页传上一页 `next_cursor`；`next_cursor === null` 停止；
 * - 同一时刻只允许一个翻页请求（`loadingMore` 守卫）；
 * - 作用域（交易日 / 账户选项 / 账户筛选）变化必须**丢弃旧游标、清空旧行、从首页重拉**；
 *   请求代次 `scopeEpoch` 保证旧作用域的迟到响应不覆盖新作用域。
 */
import { computed, ref } from 'vue'
import type { ComputedRef, Ref } from 'vue'
import {
  TD_LIST_PAGE_SIZE,
  createTdRetryTimer,
  tdDegradedText,
} from './tdListStore'
import type { TdListQuery, TdListResponse, TdListScope } from './tdListStore'
import { tdListAllAccountsSelected, tdListEffectiveAccounts } from './tdListTab'
import type { TdDegradedReason, TdTransferSerialRow } from '@/types/api'

/** 距列表底部多少行开始预取下一页（与列表工厂同一阈值口径） */
const TD_TRANSFERS_PREFETCH_THRESHOLD = 30

/** 转账流水历史列表 store 的配置（端点与查询作用域由组件注入） */
export interface TdTransfersListStoreConfig {
  /** 拉取一页（组件注入 `tdApi.getTransfers`） */
  fetch: (query: TdListQuery) => Promise<TdListResponse<TdTransferSerialRow>>
  /**
   * 查询作用域（交易日 + 账户选项全集）。历史口径：`accounts` 为数组（含空数组）时
   * 选项全集即注入集合（含已删除账户），不与在线集合求交。
   */
  scope: Ref<TdListScope>
}

/** REST-only 游标列表 store 的公开面（refs + 函数；组件用 `reactive()` 包成视图形态） */
export interface TdTransfersListStoreApi {
  rows: Ref<TdTransferSerialRow[]>
  tradingDay: Ref<string | null>
  loading: Ref<boolean>
  loadingMore: Ref<boolean>
  initialized: Ref<boolean>
  error: Ref<string | null>
  available: Ref<boolean>
  degradedReason: Ref<TdDegradedReason | null>
  degradedText: ComputedRef<string>
  nextCursor: Ref<string | null>
  accountFilter: Ref<Set<string>>
  allAccountsSelected: ComputedRef<boolean>
  effectiveAccounts: ComputedRef<string[]>
  accountOptions: ComputedRef<string[]>
  isEmpty: ComputedRef<boolean>
  setScope: (next: TdListScope, opts?: { reload?: boolean }) => Promise<void>
  setAccountFilter: (accounts: string[]) => Promise<void>
  selectAllAccounts: () => Promise<void>
  init: () => Promise<void>
  resetAndReload: () => Promise<void>
  loadMore: () => Promise<void>
  prefetchIfNeeded: (visibleEndIndex: number) => void
  prefetchNearTop: (firstVisibleIndex: number) => void
  setAtTop: (value: boolean) => void
  clearNewCount: () => void
  dispose: () => void
}

/** store 在组件模板里看到的形态（`reactive()` 把 ref 解包成普通值） */
export type TdTransfersListStoreView = {
  [K in keyof TdTransfersListStoreApi]:
    TdTransfersListStoreApi[K] extends Ref<infer V> ? V : TdTransfersListStoreApi[K]
}

/**
 * 创建一份转账流水历史列表 store（组件局部实例，不注册 Pinia 单例、不消费 WS）。
 */
export function createTdTransfersListStore(
  config: TdTransfersListStoreConfig,
): TdTransfersListStoreApi {
  const { fetch, scope } = config

  // === 列表数据 ===
  const rows = ref<TdTransferSerialRow[]>([])
  const tradingDay = ref<string | null>(null)
  /** 已勾选账户（未改过筛选时视为全选） */
  const accountFilter = ref<Set<string>>(new Set())

  // === 分页 / 加载 ===
  const nextCursor = ref<string | null>(null)
  const loading = ref(false)
  const loadingMore = ref(false)
  const initialized = ref(false)
  const error = ref<string | null>(null)

  // === 降级 ===
  const available = ref(true)
  const degradedReason = ref<TdDegradedReason | null>(null)

  // === 内部状态（非响应式）===
  /** 是否由用户改过筛选（未改过时账户选项变化自动跟随全选） */
  let filterTouched = false
  /** 降级/失败重试定时器（与委托/成交/持仓共用唯一实现，退避口径一致） */
  const retryTimer = createTdRetryTimer()
  let retryAttempt = 0
  let disposed = false
  /** 请求代次：每次清空/重置/重试递增；迟到响应据此丢弃（旧作用域不得覆盖新作用域） */
  let scopeEpoch = 0

  // === 派生状态 ===
  /** 账户筛选的选项全集（历史口径：注入的账户数组，含已删除账户） */
  const accountOptions = computed<string[]>(() => {
    const injected = scope.value.accounts
    return Array.isArray(injected) ? injected : []
  })

  /** 生效账户（与选项全集求交；空数组 = 全选）——判定复用 `tdListTab` 的同一实现 */
  const effectiveAccounts = computed<string[]>(
    () => tdListEffectiveAccounts(accountOptions.value, accountFilter.value, filterTouched))

  /** 是否全选（决定请求是否省略 accounts 参数） */
  const allAccountsSelected = computed<boolean>(
    () => tdListAllAccountsSelected(accountOptions.value, effectiveAccounts.value))

  /**
   * 空态：**成功**读到数据、不在加载中、无错误且没有行。
   * 加载中、降级（`available:false`）与请求失败都不是「无数据」，不得互相冒充。
   */
  const isEmpty = computed<boolean>(() => (
    available.value && error.value === null && !loading.value && rows.value.length === 0))

  /** 降级提示文案（可用时为空串；统一降级提示条的唯一文案来源，本 tab 会自动退避重试） */
  const degradedText = computed<string>(() => {
    if (available.value) return ''
    return tdDegradedText(degradedReason.value)
  })

  /** 请求用的 accounts 参数：全选时 undefined（契约 rest §2.9.2 缺省 = 该日全部账户） */
  function accountsParam(): string[] | undefined {
    if (allAccountsSelected.value) return undefined
    return effectiveAccounts.value
  }

  /** 列表查询的公共部分（首页与翻页共用；date 为空时省略该键） */
  function baseQuery(): TdListQuery {
    const date = scope.value.date ?? null
    return {
      limit: TD_LIST_PAGE_SIZE,
      ...(date !== null && date !== '' ? { date } : {}),
      accounts: accountsParam(),
    }
  }

  /** 清空列表与游标（新作用域从零开始，避免旧作用域的行/游标残留） */
  function clearList(): void {
    scopeEpoch += 1
    rows.value = []
    nextCursor.value = null
    error.value = null
  }

  function scheduleRetry(): void {
    if (disposed) return
    retryTimer.schedule(retryAttempt, () => {
      void loadFirstPage(false)
    })
    retryAttempt += 1
  }

  /**
   * 拉首页（`reset=true` 时先清空旧行与旧游标：切作用域 / 切筛选 / 手动刷新共用）。
   *
   * - `available:false` 是**降级**（契约 rest §2.9.20/§2.9.8），不是错误也不是空态：
   *   进降级态 + 退避重试，绝不用空表冒充；
   * - HTTP/网络失败记 `error` 并同样退避重试（不显示空态）。
   */
  async function loadFirstPage(reset: boolean): Promise<void> {
    if (disposed) return
    if (reset) clearList()
    const epoch = ++scopeEpoch
    loading.value = true
    try {
      const response = await fetch(baseQuery())
      if (disposed || epoch !== scopeEpoch) return
      if (response.available === false) {
        available.value = false
        degradedReason.value = response.reason
        error.value = null
        nextCursor.value = null
        scheduleRetry()
        return
      }
      available.value = true
      degradedReason.value = null
      error.value = null
      retryAttempt = 0
      retryTimer.clear()
      tradingDay.value = response.trading_day
      nextCursor.value = response.next_cursor
      rows.value = response.items
    } catch (e) {
      if (disposed || epoch !== scopeEpoch) return
      available.value = true
      degradedReason.value = null
      error.value = e instanceof Error ? e.message : String(e)
      scheduleRetry()
    } finally {
      if (!disposed && epoch === scopeEpoch) {
        loading.value = false
        initialized.value = true
      }
    }
  }

  /** 拉下一页（游标分页；同一时刻只允许一个翻页请求） */
  async function loadMore(): Promise<void> {
    if (
      disposed
      || loading.value
      || loadingMore.value
      || error.value !== null
      || nextCursor.value === null
    ) return
    const epoch = scopeEpoch
    const cursor = nextCursor.value
    loadingMore.value = true
    try {
      const response = await fetch({ ...baseQuery(), cursor })
      if (disposed || epoch !== scopeEpoch) return
      if (response.available === false) {
        available.value = false
        degradedReason.value = response.reason
        error.value = null
        nextCursor.value = null
        scheduleRetry()
        return
      }
      available.value = true
      degradedReason.value = null
      error.value = null
      retryAttempt = 0
      retryTimer.clear()
      tradingDay.value = response.trading_day
      nextCursor.value = response.next_cursor
      rows.value = [...rows.value, ...response.items]
    } catch (e) {
      if (disposed || epoch !== scopeEpoch) return
      error.value = e instanceof Error ? e.message : String(e)
      scheduleRetry()
    } finally {
      // 无条件复位：切作用域/卸载抢占在途翻页后，旧响应被上面的代次守卫丢弃，
      // 但若这里也跳过复位，loadingMore 会永久停在 true、分页永久失效。
      loadingMore.value = false
    }
  }

  /** 页面挂载：重新武装退避定时器并从首页重拉（与 `dispose` 成对） */
  async function init(): Promise<void> {
    disposed = false
    retryTimer.reset()
    retryAttempt = 0
    await resetAndReload()
  }

  /** 重置并重拉：清空旧行、丢弃游标，从首页重新拉当前作用域 */
  async function resetAndReload(): Promise<void> {
    await loadFirstPage(true)
  }

  /**
   * 设置查询作用域并（默认）丢弃游标从首页重拉（切交易日 / 账户选项变化）。
   * `reload:false` 只改作用域、不发请求。
   */
  async function setScope(next: TdListScope, opts: { reload?: boolean } = {}): Promise<void> {
    scope.value = { ...next }
    if (opts.reload === false) return
    await resetAndReload()
  }

  /** 账户筛选变化：重置游标从首页重拉（契约 rest §2.9.2 作用域变化必须从首页开始） */
  async function setAccountFilter(accounts: string[]): Promise<void> {
    filterTouched = true
    accountFilter.value = new Set(accounts)
    await resetAndReload()
  }

  /** 恢复默认全选（筛选面板「全选」） */
  async function selectAllAccounts(): Promise<void> {
    filterTouched = false
    accountFilter.value = new Set(accountOptions.value)
    await resetAndReload()
  }

  /** 滚动接近底部时预取下一页（虚拟滚动可视区变化调用） */
  function prefetchIfNeeded(visibleEndIndex: number): void {
    if (!nextCursor.value || loading.value || loadingMore.value || error.value !== null) return
    if (visibleEndIndex < rows.value.length - TD_TRANSFERS_PREFETCH_THRESHOLD) return
    void loadMore()
  }

  /** 向上滚动预取：REST 游标列表无有界窗口淘汰，无需重拉首页（no-op，保持接口一致） */
  function prefetchNearTop(_firstVisibleIndex: number): void {
    // no-op
  }

  /** 视口是否在顶部：本列表无 WS 新行气泡，no-op（保持 `tdListTab` 接口一致） */
  function setAtTop(_value: boolean): void {
    // no-op
  }

  /** 清零新行气泡计数：本列表无 WS 新行气泡，no-op（保持 `tdListTab` 接口一致） */
  function clearNewCount(): void {
    // no-op
  }

  /** 页面卸载：停掉退避重试并作废在途响应（重新挂载由 `init()` 重新武装） */
  function dispose(): void {
    disposed = true
    scopeEpoch += 1
    retryTimer.dispose()
  }

  return {
    rows,
    tradingDay,
    loading,
    loadingMore,
    initialized,
    error,
    available,
    degradedReason,
    degradedText,
    nextCursor,
    accountFilter,
    allAccountsSelected,
    effectiveAccounts,
    accountOptions,
    isEmpty,
    setScope,
    setAccountFilter,
    selectAllAccounts,
    init,
    resetAndReload,
    loadMore,
    prefetchIfNeeded,
    prefetchNearTop,
    setAtTop,
    clearNewCount,
    dispose,
  }
}
