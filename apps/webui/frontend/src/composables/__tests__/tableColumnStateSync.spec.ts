import { afterEach, describe, it, expect, vi } from 'vitest'
import { flushPromises } from '@vue/test-utils'
import {
  TABLE_COLUMN_STATE_PREFERENCE_KEY,
  createSyncedTableColumnStateAdapter,
  tableColumnStateStorageKey,
} from '../tableColumnStateSync'
import {
  TABLE_COLUMN_STATE_STORAGE_KEY,
  TABLE_COLUMN_STATE_VERSION,
  useTableColumnState,
} from '../useTableColumnState'
import type { TableColumnState, TableColumnStateStorage } from '../useTableColumnState'
import type { TdListColumn } from '../tdListTab'
import type { UserPreferenceView } from '@/types/preferences'

// 列偏好同步适配器（#859 / ADR 0084 / 契约 rest §4）：
// ① 本地层仍是既有的生产适配器（组合而非复制），localStorage 键按用户命名空间隔离；
// ② `write` = 本地即时写 + 只上行 order/visible（widths 永不进 PUT body）；
// ③ `watch` 只做一次 GET：有该页面条目 → 组合远端 order/visible + 本地 widths + 远端版本；
// ④ 失败只 log、不回调、不回滚——跨设备是最终一致，不弹冲突提示。

/** 内存版 localStorage（不挂 jsdom 全局，测试之间天然隔离） */
class MemoryStorage implements TableColumnStateStorage {
  private readonly data = new Map<string, string>()

  getItem(key: string): string | null {
    return this.data.get(key) ?? null
  }

  setItem(key: string, value: string): void {
    this.data.set(key, value)
  }

  removeItem(key: string): void {
    this.data.delete(key)
  }

  raw(key: string): string | undefined {
    return this.data.get(key)
  }

  seed(key: string, value: string): void {
    this.data.set(key, value)
  }
}

const PAGE = 'trading-data:orders'
const ORDER = ['date', 'time', 'account', 'price']
const REMOTE_ORDER = ['price', 'date', 'time', 'account']
const REMOTE_VISIBLE = ['price', 'date']

function state(overrides: Partial<TableColumnState> = {}): TableColumnState {
  return {
    version: TABLE_COLUMN_STATE_VERSION,
    order: [...ORDER],
    visible: [...ORDER],
    widths: {},
    ...overrides,
  }
}

function preferenceView(
  value: Record<string, unknown> | null,
  version = TABLE_COLUMN_STATE_VERSION,
): UserPreferenceView {
  return {
    ok: true,
    key: TABLE_COLUMN_STATE_PREFERENCE_KEY,
    value,
    version,
    updated_at: value === null ? null : '2026-12-14T12:34:56Z',
  }
}

/** 假偏好 API：get 返回预置投影，put 记录补丁并回显 */
function fakeApi(initial: UserPreferenceView = preferenceView(null)) {
  const get = vi.fn(async () => initial)
  const put = vi.fn(async (_key: string, patch: Record<string, unknown>) => preferenceView(patch))
  return { get, put }
}

/** 造适配器：默认已识别用户 7、no-op log（失败日志由专门用例注入 spy） */
function setup(options: {
  storage?: MemoryStorage
  userId?: number | string | null
  api?: ReturnType<typeof fakeApi>
  log?: (message: string, error: unknown) => void
} = {}) {
  const storage = options.storage ?? new MemoryStorage()
  const api = options.api ?? fakeApi()
  const adapter = createSyncedTableColumnStateAdapter({
    storage,
    getUserId: () => (options.userId === undefined ? 7 : options.userId),
    api,
    log: options.log ?? (() => {}),
  })
  return { storage, api, adapter }
}

describe('tableColumnStateStorageKey 本地键命名空间', () => {
  it('未识别用户 → 无后缀旧键；已识别用户 → 追加 :<user_id>', () => {
    expect(tableColumnStateStorageKey()).toBe(TABLE_COLUMN_STATE_STORAGE_KEY)
    expect(tableColumnStateStorageKey(null)).toBe(TABLE_COLUMN_STATE_STORAGE_KEY)
    expect(tableColumnStateStorageKey(7)).toBe(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`)
    expect(tableColumnStateStorageKey('alice')).toBe(`${TABLE_COLUMN_STATE_STORAGE_KEY}:alice`)
  })
})

describe('createSyncedTableColumnStateAdapter 本地层', () => {
  it('read 只读本地、同步返回；不触发任何 API 调用', () => {
    const storage = new MemoryStorage()
    storage.seed(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`, JSON.stringify({ [PAGE]: state() }))
    const { adapter, api } = setup({ storage })

    const value = adapter.read(PAGE)

    expect(value).toEqual(state())
    expect(value).not.toBeInstanceOf(Promise)
    expect(api.get).not.toHaveBeenCalled()
    expect(api.put).not.toHaveBeenCalled()
  })

  it('本地按用户命名空间隔离：user 7 写入后 user 8 read 为 null', () => {
    const storage = new MemoryStorage()
    const api = fakeApi()
    const asSeven = createSyncedTableColumnStateAdapter({
      storage, getUserId: () => 7, api, log: () => {},
    })
    const asEight = createSyncedTableColumnStateAdapter({
      storage, getUserId: () => 8, api, log: () => {},
    })

    asSeven.write(PAGE, state({ widths: { date: 240 } }))

    expect(asSeven.read(PAGE)).toEqual(state({ widths: { date: 240 } }))
    expect(asEight.read(PAGE)).toBeNull()
    expect(storage.raw(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`)).toBeDefined()
    expect(storage.raw(`${TABLE_COLUMN_STATE_STORAGE_KEY}:8`)).toBeUndefined()
    // 已识别用户不得读写无后缀旧键（否则会串到上一个用户 / 未登录会话）
    expect(storage.raw(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeUndefined()
  })

  it('未识别用户：读写无后缀旧键，零 API 调用（回退路径）', () => {
    const { storage, adapter, api } = setup({ userId: null })

    adapter.write(PAGE, state())

    expect(adapter.read(PAGE)).toEqual(state())
    expect(storage.raw(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeDefined()
    const cancel = adapter.watch?.(PAGE, vi.fn())
    expect(typeof cancel).toBe('function')
    expect(api.get).not.toHaveBeenCalled()
    expect(api.put).not.toHaveBeenCalled()
  })
})

describe('createSyncedTableColumnStateAdapter 上行', () => {
  it('write 立即写本地完整状态，PUT body 只含 order/visible（不含 widths）', () => {
    const { adapter, api, storage } = setup()

    adapter.write(PAGE, state({ widths: { date: 240 } }))

    // 本地保留完整状态（含 widths）：列宽只留本设备
    const local = JSON.parse(storage.raw(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`) ?? '{}')
    expect(local[PAGE]).toEqual(state({ widths: { date: 240 } }))

    expect(api.put).toHaveBeenCalledTimes(1)
    const [key, patch] = api.put.mock.calls[0] as [string, Record<string, unknown>]
    expect(key).toBe(TABLE_COLUMN_STATE_PREFERENCE_KEY)
    expect(patch).toEqual({ [PAGE]: { order: ORDER, visible: ORDER } })
    // 服务端对 widths 回 400：请求体里连这个字段都不能出现
    expect(JSON.stringify(patch)).not.toContain('widths')
  })

  it('仅列宽变化不发 PUT（order/visible 与旧 raw 完全一致）', () => {
    const { adapter, api } = setup()
    adapter.write(PAGE, state())
    expect(api.put).toHaveBeenCalledTimes(1)

    adapter.write(PAGE, state({ widths: { date: 240 } }))

    expect(api.put).toHaveBeenCalledTimes(1)
    expect((adapter.read(PAGE) as TableColumnState).widths).toEqual({ date: 240 })
  })

  it('write(null) 只删本地，不上行删除', () => {
    const { adapter, api } = setup()
    adapter.write(PAGE, state())
    api.put.mockClear()

    adapter.write(PAGE, null)

    expect(adapter.read(PAGE)).toBeNull()
    expect(api.put).not.toHaveBeenCalled()
  })

  it('PUT 失败只 log：不回滚本地、不抛错', async () => {
    const failure = new Error('preference store failed')
    const api = fakeApi()
    api.put.mockRejectedValue(failure)
    const log = vi.fn()
    const { adapter } = setup({ api, log })

    expect(() => adapter.write(PAGE, state())).not.toThrow()
    await flushPromises()

    expect(log).toHaveBeenCalledTimes(1)
    expect(log.mock.calls[0][0]).toMatch(/sync/)
    expect(log.mock.calls[0][1]).toBe(failure)
    // 本地是首帧兜底：失败不回落（刷新后重试同步）
    expect(adapter.read(PAGE)).toEqual(state())
  })
})

describe('createSyncedTableColumnStateAdapter 远端加载', () => {
  it('watch 成功回调：远端 order/visible + 本地 widths + 远端 version', async () => {
    const storage = new MemoryStorage()
    storage.seed(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`, JSON.stringify({
      [PAGE]: state({ widths: { date: 240 } }),
    }))
    const api = fakeApi(preferenceView({
      [PAGE]: { order: REMOTE_ORDER, visible: REMOTE_VISIBLE },
    }))
    const { adapter } = setup({ storage, api })
    const onRemote = vi.fn()

    adapter.watch?.(PAGE, onRemote)
    await flushPromises()

    expect(api.get).toHaveBeenCalledWith(TABLE_COLUMN_STATE_PREFERENCE_KEY)
    expect(onRemote).toHaveBeenCalledTimes(1)
    expect(onRemote.mock.calls[0][0]).toEqual({
      version: TABLE_COLUMN_STATE_VERSION,
      order: REMOTE_ORDER,
      visible: REMOTE_VISIBLE,
      widths: { date: 240 },
    })
  })

  it('远端没有该 pageId 条目 → 不回调（保留本地）', async () => {
    const api = fakeApi(preferenceView({
      'trading-data:trades': { order: ['x'], visible: ['x'] },
    }))
    const { adapter } = setup({ api })
    const onRemote = vi.fn()

    adapter.watch?.(PAGE, onRemote)
    await flushPromises()

    expect(onRemote).not.toHaveBeenCalled()
  })

  it('远端 value 为 null（从未写入）→ 不回调', async () => {
    const { adapter, api } = setup()
    const onRemote = vi.fn()

    adapter.watch?.(PAGE, onRemote)
    await flushPromises()

    expect(api.get).toHaveBeenCalledTimes(1)
    expect(onRemote).not.toHaveBeenCalled()
  })

  it('失败只 log，不回调、不抛错（跨设备失败不打扰用户）', async () => {
    const failure = new Error('preference store failed')
    const api = fakeApi()
    api.get.mockRejectedValue(failure)
    const log = vi.fn()
    const { adapter } = setup({ api, log })
    const onRemote = vi.fn()

    adapter.watch?.(PAGE, onRemote)
    await flushPromises()

    expect(log).toHaveBeenCalledTimes(1)
    expect(log.mock.calls[0][1]).toBe(failure)
    expect(onRemote).not.toHaveBeenCalled()
  })

  it('取消函数生效：取消后远端到达不再回调', async () => {
    let resolveView!: (value: UserPreferenceView) => void
    const api = fakeApi()
    api.get.mockReturnValue(new Promise(resolve => { resolveView = resolve }))
    const { adapter } = setup({ api })
    const onRemote = vi.fn()

    const cancel = adapter.watch?.(PAGE, onRemote)
    cancel?.()
    resolveView(preferenceView({ [PAGE]: { order: REMOTE_ORDER, visible: REMOTE_VISIBLE } }))
    await flushPromises()

    expect(onRemote).not.toHaveBeenCalled()
  })

  it('远端版本原样透传（版本不符由 useTableColumnState 回落默认，不在此猜测迁移）', async () => {
    const api = fakeApi(preferenceView({
      [PAGE]: { order: REMOTE_ORDER, visible: REMOTE_VISIBLE },
    }, TABLE_COLUMN_STATE_VERSION + 1))
    const { adapter } = setup({ api })
    const onRemote = vi.fn()

    adapter.watch?.(PAGE, onRemote)
    await flushPromises()

    expect(onRemote.mock.calls[0][0]).toMatchObject({
      version: TABLE_COLUMN_STATE_VERSION + 1,
    })
  })
})

describe('createSyncedTableColumnStateAdapter 回声抑制', () => {
  it('远端到达 → hydrate 同步写回同样的 order/visible 时不再 PUT', async () => {
    const api = fakeApi(preferenceView({
      [PAGE]: { order: REMOTE_ORDER, visible: REMOTE_VISIBLE },
    }))
    const { adapter } = setup({ api })

    // 模拟 useTableColumnState：远端回调里 hydrate → commit → write（同步发生）
    adapter.watch?.(PAGE, raw => {
      const remote = raw as { order: string[]; visible: string[] }
      adapter.write(PAGE, state({ order: remote.order, visible: remote.visible }))
    })
    await flushPromises()
    expect(api.put).not.toHaveBeenCalled()

    // 回调之外的写入是真实用户改动：仍上行（只带 order/visible）
    adapter.write(PAGE, state({ order: ORDER, visible: REMOTE_VISIBLE }))
    expect(api.put).toHaveBeenCalledTimes(1)
    expect(api.put.mock.calls[0]![1]).toEqual({
      [PAGE]: { order: ORDER, visible: REMOTE_VISIBLE },
    })
  })

  it('控制器忽略远端（用户已改过）后，用户把顺序改回远端值仍会上行（无陈旧回声）', async () => {
    const api = fakeApi(preferenceView({
      [PAGE]: { order: REMOTE_ORDER, visible: REMOTE_VISIBLE },
    }))
    const { adapter } = setup({ api })

    // 用户已改过顺序 → useTableColumnState 忽略这次远端：回调里不写任何状态
    adapter.watch?.(PAGE, () => {})
    await flushPromises()
    expect(api.put).not.toHaveBeenCalled()

    // 用户随后把顺序改回与远端相同的值：这是真实写入（不是 hydrate 回声），必须上行
    adapter.write(PAGE, state({ order: REMOTE_ORDER, visible: REMOTE_VISIBLE }))
    expect(api.put).toHaveBeenCalledTimes(1)
  })

  it('远端结构版本不符 → 回落默认的同步写回也不上行（不做隐式迁移）', async () => {
    // 服务端存的是旧结构（version 0）：消费方会 normalize 回落默认，值不等于远端。
    // 这一笔仍属「远端注入」，不能当成用户修改上行——否则等于客户端把旧结构隐式迁移成当前版本。
    const api = fakeApi(preferenceView({
      [PAGE]: { order: REMOTE_ORDER, visible: REMOTE_VISIBLE },
    }, 0))
    const { adapter } = setup({ api })

    adapter.watch?.(PAGE, () => {
      adapter.write(PAGE, state())  // normalize 回落默认后的写回（同步发生）
    })
    await flushPromises()
    expect(api.put).not.toHaveBeenCalled()
  })
})

describe('createSyncedTableColumnStateAdapter 默认 storage', () => {
  afterEach(() => {
    vi.unstubAllGlobals()
  })

  it('localStorage 不可用（SSR / 隐私模式）时读 null、写不抛，远端仍可上行', () => {
    vi.stubGlobal('localStorage', undefined)
    const api = fakeApi()
    const adapter = createSyncedTableColumnStateAdapter({
      getUserId: () => 7,
      api,
      log: () => {},
    })

    expect(adapter.read(PAGE)).toBeNull()
    expect(() => adapter.write(PAGE, state())).not.toThrow()
    // 本地不可用不影响跨设备同步（远端是权威，本地只是首帧兜底）
    expect(api.put).toHaveBeenCalledTimes(1)
  })

  it('localStorage 可用时默认使用按用户命名空间的键', () => {
    localStorage.clear()
    const api = fakeApi()
    const adapter = createSyncedTableColumnStateAdapter({
      getUserId: () => 42,
      api,
      log: () => {},
    })

    adapter.write(PAGE, state())
    const saved = JSON.parse(
      localStorage.getItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}:42`) ?? '{}',
    ) as Record<string, unknown>
    expect(saved[PAGE]).toMatchObject({ order: ORDER })
  })
})

// #1177：仪表盘持仓表语义——远端投影只带 order / visible 时，hydrate 仍需按
// defaultVisible=false 规范化新增列（追加末尾且默认隐藏），显式勾出的多空列保持显示。
describe('createSyncedTableColumnStateAdapter #1177 持仓表语义（defaultVisible=false 远端规范化）', () => {
  const POSITION_PAGE = 'dashboard:positions'
  const POSITION_COLUMNS: readonly TdListColumn[] = [
    { key: 'account', label: '账户', className: 'cell-text', kind: 'code' },
    { key: 'longTotal', label: '多总', className: 'cell-num', kind: 'integer', defaultVisible: false },
    { key: 'longToday', label: '多今', className: 'cell-num', kind: 'integer', defaultVisible: false },
    { key: 'shortTotal', label: '空总', className: 'cell-num', kind: 'integer', defaultVisible: false },
  ]

  it('远端只带 order/visible：缺失的 defaultVisible=false 新列追加末尾且保持隐藏；显式勾出的多空列显示；上行仅 order/visible', async () => {
    const storage = new MemoryStorage()
    // 本地已有列宽覆盖：hydrate 合并远端顺序 / 显隐时保留（列宽只留本设备）
    storage.seed(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`, JSON.stringify({
      [POSITION_PAGE]: state({
        order: ['account', 'longTotal'],
        visible: ['account', 'longTotal'],
        widths: { longTotal: 140 },
      }),
    }))
    const api = fakeApi(preferenceView({
      [POSITION_PAGE]: { order: ['longTotal', 'account'], visible: ['account', 'longTotal'] },
    }))
    const { adapter } = setup({ api, storage })
    const controller = useTableColumnState({
      pageId: POSITION_PAGE,
      columns: POSITION_COLUMNS,
      adapter,
      isNarrow: () => false,
    })
    await flushPromises()

    // 远端 order 里缺失的新列（longToday / shortTotal）按默认顺序追加到末尾且保持默认隐藏；
    // 远端 visible 里显式勾出的多空列（多总）显示。
    expect(controller.state.value.order).toEqual(['longTotal', 'account', 'longToday', 'shortTotal'])
    expect(controller.state.value.visible).toEqual(['longTotal', 'account'])
    expect(controller.orderedColumns.value.map(column => column.key))
      .toEqual(['longTotal', 'account', 'longToday', 'shortTotal'])
    expect(controller.visibleColumns.value.map(column => column.key)).toEqual(['longTotal', 'account'])
    expect(controller.state.value.widths).toEqual({ longTotal: 140 })
    // hydrate 回声只写本地，不上行
    expect(api.put).not.toHaveBeenCalled()

    // 用户显式勾出新增的默认隐藏多空列（空总）→ 上行只含 order/visible，不含 widths
    controller.setColumnVisible('shortTotal', true)
    expect(api.put).toHaveBeenCalledTimes(1)
    expect(api.put.mock.calls[0]).toEqual([
      TABLE_COLUMN_STATE_PREFERENCE_KEY,
      {
        [POSITION_PAGE]: {
          order: ['longTotal', 'account', 'longToday', 'shortTotal'],
          visible: ['longTotal', 'account', 'shortTotal'],
        },
      },
    ])
    expect(JSON.stringify(api.put.mock.calls[0]?.[1])).not.toContain('widths')
  })
})
