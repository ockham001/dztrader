import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'

/**
 * 重连数据面恢复统一入口（ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条 / §6）。
 *
 * 固定四件事：
 * - 只执行「已初始化」数据源注册的 `refresh`，未初始化数据源不产生请求；
 * - 同一次恢复被重复触发（或同一数据源刷新仍在途）时按数据源合并 / 单飞一次；
 * - 单个数据源同步抛错 / 异步拒绝不拖垮其它数据源，入口本身始终 resolve；
 * - 注销后不再触发；同一 `id` 重复注册以后注册者为准（store 单例在各 Pinia 实例间重建）。
 */
describe('dataRecovery 统一重连数据面恢复入口', () => {
  beforeEach(() => {
    vi.resetModules()
  })

  afterEach(() => {
    vi.restoreAllMocks()
  })

  async function load() {
    return import('@/composables/dataRecovery')
  }

  it('只执行已初始化数据源的 refresh；未初始化数据源不请求', async () => {
    const { registerDataRecoverySource, runDataRecovery } = await load()
    const ready = vi.fn()
    const cold = vi.fn()
    registerDataRecoverySource({ id: 'ready', isInitialized: () => true, refresh: ready })
    registerDataRecoverySource({ id: 'cold', isInitialized: () => false, refresh: cold })

    await runDataRecovery()

    expect(ready).toHaveBeenCalledTimes(1)
    expect(cold).not.toHaveBeenCalled()
  })

  it('同一次恢复重复触发合并为一次；完成后下一次恢复再触发一次', async () => {
    const { registerDataRecoverySource, runDataRecovery } = await load()
    let resolveRefresh!: () => void
    const refresh = vi.fn(
      () => new Promise<void>((resolve) => { resolveRefresh = resolve }),
    )
    registerDataRecoverySource({ id: 'store', isInitialized: () => true, refresh })

    const first = runDataRecovery()
    const second = runDataRecovery()
    expect(refresh).toHaveBeenCalledTimes(1)
    resolveRefresh()
    await Promise.all([first, second])

    // 新一轮恢复（例如下一次断线重连）：允许再次刷新
    const third = runDataRecovery()
    expect(refresh).toHaveBeenCalledTimes(2)
    resolveRefresh()
    await third
  })

  it('单个数据源同步抛错 / 异步拒绝不阻断其它数据源，入口不 reject', async () => {
    const warn = vi.spyOn(console, 'warn').mockImplementation(() => {})
    const { registerDataRecoverySource, runDataRecovery } = await load()
    const syncThrow = vi.fn(() => { throw new Error('sync boom') })
    const asyncReject = vi.fn(() => Promise.reject(new Error('async boom')))
    const healthy = vi.fn()
    registerDataRecoverySource({ id: 'sync-throw', isInitialized: () => true, refresh: syncThrow })
    registerDataRecoverySource({ id: 'async-reject', isInitialized: () => true, refresh: asyncReject })
    registerDataRecoverySource({ id: 'healthy', isInitialized: () => true, refresh: healthy })

    await expect(runDataRecovery()).resolves.toBeUndefined()

    expect(syncThrow).toHaveBeenCalledTimes(1)
    expect(asyncReject).toHaveBeenCalledTimes(1)
    expect(healthy).toHaveBeenCalledTimes(1)
    expect(warn).toHaveBeenCalledTimes(2)
  })

  it('注销后不再触发；同一 id 重复注册以后注册者为准', async () => {
    const { registerDataRecoverySource, runDataRecovery } = await load()
    const first = vi.fn()
    const second = vi.fn()
    const offFirst = registerDataRecoverySource({ id: 'same', isInitialized: () => true, refresh: first })
    const offSecond = registerDataRecoverySource({ id: 'same', isInitialized: () => true, refresh: second })
    // 旧注册的注销函数不得删掉后注册的数据源
    offFirst()

    await runDataRecovery()
    expect(first).not.toHaveBeenCalled()
    expect(second).toHaveBeenCalledTimes(1)

    offSecond()
    await runDataRecovery()
    expect(second).toHaveBeenCalledTimes(1)
  })

  it('isInitialized 抛错视为未初始化：不调用 refresh，入口不 reject', async () => {
    const { registerDataRecoverySource, runDataRecovery } = await load()
    const refresh = vi.fn()
    registerDataRecoverySource({
      id: 'broken-init',
      isInitialized: () => { throw new Error('init boom') },
      refresh,
    })

    await expect(runDataRecovery()).resolves.toBeUndefined()

    expect(refresh).not.toHaveBeenCalled()
  })
})
