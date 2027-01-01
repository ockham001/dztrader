/**
 * 列状态的**跨设备同步适配器**（#859 / ADR 0084 / 契约 rest §4「列定制」）。
 *
 * 设计口径（ADR 0084 决策 2 / 3 / 4）：
 *
 * - **本地优先**：`read` 仍是同步的本地读（首帧不闪烁）；服务端状态异步到达后由
 *   `useTableColumnState` 经 `hydrate(raw)` 注入，仍过同一套 `normalizeTableColumnState`。
 * - **只同步顺序与显隐**：`write` 本地立即写**完整状态**（含 widths，列宽只留本设备），
 *   上行只带 `order` / `visible`——服务端对页面对象里的 `widths` 直接 400。
 * - **本地键按用户命名空间**：`dztrader:table-column-state:v1:<user_id>`；未识别用户回退
 *   无后缀旧键（#858 单用户路径）。不在登出时清理：token 过期 / 401 / 直接关页都不走
 *   `logout()`，命名空间在读取那一刻就隔离。
 * - **最后写入者赢，不弹冲突提示**：上行失败只 log、不回滚本地、不弹提示（本地是首帧
 *   兜底，刷新后重试同步）。
 *
 * 本地层**组合**既有的 `createTableColumnStateAdapter`（读写语义、写前重读、坏数据容错
 * 都只有那一份实现），本模块只在它外面加「按用户命名空间」与「远端上行 / 加载」。
 * 只消费本地列宽的表（如数据浏览器 #1178）用同一份命名空间包装的
 * {@link createUserScopedTableColumnStateAdapter}：不触碰服务端偏好、不提供 `watch`。
 */
import { userPreferencesApi } from '@/api/preferences'
import { useAuthStore } from '@/stores/auth'
import {
  TABLE_COLUMN_STATE_STORAGE_KEY,
  createTableColumnStateAdapter,
  defaultTableColumnStateStorage,
} from './useTableColumnState'
import type {
  TableColumnState,
  TableColumnStateAdapter,
  TableColumnStateStorage,
} from './useTableColumnState'

/** 列状态在服务端偏好存储里的已登记键（契约 rest §2.13） */
export const TABLE_COLUMN_STATE_PREFERENCE_KEY = 'table-column-state'

/** 可用作用户命名空间的 id（0 是合法 id；只有 null / undefined / 空串算「未识别」） */
function isRecognizedUserId(userId: number | string | null | undefined): userId is number | string {
  return userId !== null && userId !== undefined && userId !== ''
}

/** 对任意 localStorage 键追加用户后缀（本地适配器只用一个键，映射保持通用） */
function namespacedStorageKey(key: string, userId: number | string | null | undefined): string {
  return isRecognizedUserId(userId) ? `${key}:${userId}` : key
}

/**
 * 列状态 localStorage 键：已识别用户 → `dztrader:table-column-state:v1:<user_id>`；
 * 未识别用户 → 无后缀旧键。
 *
 * 同一浏览器换用户登录时，上一个用户的顺序 / 显隐 / 列宽都不会被读到。
 */
export function tableColumnStateStorageKey(userId?: number | string | null): string {
  return namespacedStorageKey(TABLE_COLUMN_STATE_STORAGE_KEY, userId)
}

/** 缺省用户 id 来源：auth store 的 `user.id`（未登录 / 未恢复时为空） */
export function defaultGetUserId(): () => number | string | null | undefined {
  return () => useAuthStore().user?.id ?? null
}

/**
 * 按用户命名空间的 storage 包装（同步适配器与纯本地适配器共用的唯一实现；
 * #1369 起行排序的本地适配器也复用这一份命名空间逻辑）：
 * 对适配器读写的那个键追加 `:<user_id>`，未识别用户不追加；`null` 原样返回（不持久化）。
 */
export function createUserScopedStorage(
  storage: TableColumnStateStorage | null,
  getUserId: () => number | string | null | undefined,
): TableColumnStateStorage | null {
  if (storage === null) return null
  return {
    getItem: key => storage.getItem(namespacedStorageKey(key, getUserId())),
    setItem: (key, value) => {
      storage.setItem(namespacedStorageKey(key, getUserId()), value)
    },
    removeItem: key => {
      storage.removeItem(namespacedStorageKey(key, getUserId()))
    },
  }
}

/** 纯本地（按用户命名空间）列状态适配器的可选依赖（全部可注入，便于单测） */
export interface UserScopedTableColumnStateAdapterOptions {
  /** 本地存储；缺省 = window.localStorage，null = 不持久化（读恒 null、写 no-op） */
  storage?: TableColumnStateStorage | null
  /** 当前用户 id 来源；缺省 = auth store 的 `user.id`（未登录 / 未恢复时为空） */
  getUserId?: () => number | string | null | undefined
}

/**
 * 纯本地列状态适配器（#1178）：只做「按用户命名空间」的本地持久化
 * （`dztrader:table-column-state:v1:<user_id>`；未识别用户回退无后缀键），
 * 不触碰服务端偏好、不提供 `watch`。
 *
 * 数据浏览器这类「只消费列宽」的表格用它作缺省适配器；列宽只留本设备，
 * 本地读写语义（写前重读、只替换当前页面、坏数据容错）复用
 * {@link createTableColumnStateAdapter}，命名空间包装复用同步适配器同一份实现。
 */
export function createUserScopedTableColumnStateAdapter(
  options: UserScopedTableColumnStateAdapterOptions = {},
): TableColumnStateAdapter {
  const storage = options.storage === undefined
    ? defaultTableColumnStateStorage()
    : options.storage
  const getUserId = options.getUserId ?? defaultGetUserId()
  return createTableColumnStateAdapter({ storage: createUserScopedStorage(storage, getUserId) })
}

/** 同步适配器的可选依赖（全部可注入，便于单测；生产只用默认值） */
export interface SyncedTableColumnStateAdapterOptions {
  /** 本地存储；缺省 = window.localStorage，null = 不持久化（读恒 null、写 no-op） */
  storage?: TableColumnStateStorage | null
  /** 当前用户 id 来源；缺省 = auth store 的 `user.id`（未登录 / 未恢复时为空） */
  getUserId?: () => number | string | null | undefined
  /** 偏好端点；缺省 = 生产 `userPreferencesApi`（测试注入假实现） */
  api?: Pick<typeof userPreferencesApi, 'get' | 'put'>
  /** 失败日志；缺省 = console.warn。同步失败不影响本地（不弹提示） */
  log?: (message: string, error: unknown) => void
}

/** 从原始持久化值里取顺序 / 显隐（用于判断是否需要上行） */
function columnsOf(raw: unknown): { order: unknown; visible: unknown } {
  const record = typeof raw === 'object' && raw !== null && !Array.isArray(raw)
    ? raw as Record<string, unknown>
    : {}
  return { order: record.order, visible: record.visible }
}

/** 从原始持久化值里取本地列宽（远端注入时保留它们；缺失按无覆盖处理） */
function widthsOf(raw: unknown): unknown {
  const record = typeof raw === 'object' && raw !== null && !Array.isArray(raw)
    ? raw as Record<string, unknown>
    : {}
  return record.widths
}

/** 两个字符串数组是否逐项一致（顺序敏感） */
function sameStringList(left: unknown, right: unknown): boolean {
  if (!Array.isArray(left) || !Array.isArray(right) || left.length !== right.length) return false
  return left.every((item, index) => item === right[index])
}

/** 原始值的 order/visible 是否与给定状态完全一致（宽度拖动等不算变化） */
function sameColumns(raw: unknown, state: TableColumnState): boolean {
  const columns = columnsOf(raw)
  return sameStringList(columns.order, state.order) && sameStringList(columns.visible, state.visible)
}

/**
 * 生产适配器：**本地 + 远端**（#859）。无用户身份时行为退化为纯本地（零 API 调用）。
 *
 * `watch` 每个实例对每个页面只发**一次** GET：服务端有该页面条目才回调 `onRemote`
 * （服务端优先）；没有条目（新用户 / 从未改过）或失败时保留本地。跨设备最终一致，
 * 不引入实时推送。
 */
export function createSyncedTableColumnStateAdapter(
  options: SyncedTableColumnStateAdapterOptions = {},
): TableColumnStateAdapter {
  const storage = options.storage === undefined
    ? defaultTableColumnStateStorage()
    : options.storage
  const getUserId = options.getUserId ?? defaultGetUserId()
  const preferencesApi = options.api ?? userPreferencesApi
  const log = options.log ?? ((message: string, error: unknown): void => {
    console.warn(message, error)
  })

  // 命名空间包装：对适配器读写的那个键追加 `:<user_id>`，未识别用户不追加
  const scopedStorage = createUserScopedStorage(storage, getUserId)

  // 本地层复用生产适配器（组合，不复制它的读写语义）
  const local = createTableColumnStateAdapter({ storage: scopedStorage })

  /**
   * 是否正处在 `watch` 回调的**同步窗口**内（远端状态注入）。
   *
   * `hydrate` 会经 `commit` → `write` 立刻写回本地；那一笔是**回声**，不能又上行一次
   * （否则每次打开页面都写一遍服务端）。这里按「同步窗口」而不是按「值是否等于远端」
   * 判断：远端结构版本与本地不符时 `normalize` 会回落默认，值本来就不等于远端——
   * 按值比较会把这次默认值当成用户修改上行，等于客户端做了隐式迁移（契约 §4 明确
   * 「不猜测迁移」）。窗口随回调结束清空，不影响用户后续的真实修改上行。
   */
  let applyingRemote = false

  return {
    read(pageId) {
      return local.read(pageId)
    },

    write(pageId, state) {
      const previous = local.read(pageId)
      // 本地立即写完整状态：写前重读 + 只替换当前页面（多 tab 同时挂载时互不覆盖）
      local.write(pageId, state)
      if (state === null) return
      if (!isRecognizedUserId(getUserId())) return
      // 顺序 / 显隐没变（例如只拖动列宽）→ 没有跨设备信息可送
      if (sameColumns(previous, state)) return
      // 远端注入触发的本地写回是回声（含「远端结构版本不符 → 回落默认」那一笔）：
      // 只写本地，不上行（不把旧结构隐式迁移成当前版本）。
      if (applyingRemote) return
      // 只上行 order / visible；失败只 log——不回滚本地、不弹提示（最后写入者赢）
      void preferencesApi.put(TABLE_COLUMN_STATE_PREFERENCE_KEY, {
        [pageId]: { order: state.order, visible: state.visible },
      }).catch(error => {
        log('table column state sync failed', error)
      })
    },

    watch(pageId, onRemote) {
      // 未识别用户（未登录 / 用户信息尚未恢复）：不请求，保留纯本地行为
      if (!isRecognizedUserId(getUserId())) return () => {}
      let cancelled = false
      void preferencesApi.get(TABLE_COLUMN_STATE_PREFERENCE_KEY).then(view => {
        if (cancelled) return
        const value = view?.value ?? null
        if (value === null || typeof value !== 'object' || Array.isArray(value)) return
        const entry = (value as Record<string, unknown>)[pageId]
        if (typeof entry !== 'object' || entry === null || Array.isArray(entry)) return
        const remote = entry as Record<string, unknown>
        // 远端只提供顺序 / 显隐；列宽必须保留本地（列宽是像素物理量，不跨设备）
        applyingRemote = true
        try {
          onRemote({
            version: view.version,
            order: remote.order,
            visible: remote.visible,
            widths: widthsOf(local.read(pageId)),
          })
        } finally {
          applyingRemote = false
        }
      }).catch(error => {
        log('table column state load failed', error)
      })
      return () => {
        cancelled = true
      }
    },
  }
}
