// 通用 WS 异步结果 hub（#932 审查修复 R1）：归一校验 + 有界早到暂存 + 监听器分发。
// 改密（tdPasswordUpdate.ts）与出入金（tdTransfer.ts）复用同一实现；本套锁 hub 自身的边界。
import { describe, it, expect, vi } from 'vitest'
import { createWsResultHub } from '@/composables/wsResultHub'

interface Item {
  id: number
  name: string
}

function makeHub(limit = 16) {
  return createWsResultHub<Item>(
    raw => {
      if (!raw || typeof raw !== 'object') return null
      const r = raw as Record<string, unknown>
      if (typeof r.id !== 'number' || typeof r.name !== 'string') return null
      return { id: r.id, name: r.name }
    },
    item => item.id,
    limit,
  )
}

describe('createWsResultHub', () => {
  it('归一失败丢弃：不通知监听器、不污染早到暂存', () => {
    const hub = makeHub()
    const listener = vi.fn()
    hub.subscribe(listener)

    hub.notify(null)
    hub.notify({})
    hub.notify({ id: '1', name: 'a' })

    expect(listener).not.toHaveBeenCalled()
    expect(hub.takeEarly(1)).toBeNull()
  })

  it('合法值通知监听器；requestId > 0 记入早到暂存，takeEarly 命中即删且仅正整数可查', () => {
    const hub = makeHub()
    const listener = vi.fn()
    hub.subscribe(listener)

    hub.notify({ id: 7, name: 'a' })

    expect(listener).toHaveBeenCalledTimes(1)
    expect(listener).toHaveBeenCalledWith({ id: 7, name: 'a' })
    expect(hub.takeEarly(7)).toEqual({ id: 7, name: 'a' })
    expect(hub.takeEarly(7)).toBeNull()
    expect(hub.takeEarly(0)).toBeNull()
    expect(hub.takeEarly(-1)).toBeNull()
    expect(hub.takeEarly(7.5)).toBeNull()
    expect(hub.takeEarly(Number.NaN)).toBeNull()
  })

  it('requestId <= 0 不入早到暂存，但仍通知监听器', () => {
    const hub = makeHub()
    const listener = vi.fn()
    hub.subscribe(listener)

    hub.notify({ id: 0, name: 'zero' })
    hub.notify({ id: -3, name: 'neg' })

    expect(listener).toHaveBeenCalledTimes(2)
    expect(hub.takeEarly(0)).toBeNull()
    expect(hub.takeEarly(-3)).toBeNull()
  })

  it('有界 FIFO：超出上限淘汰最旧；同 id 已存在则原地更新、不刷新顺序', () => {
    const hub = makeHub(2)
    hub.notify({ id: 1, name: 'a' })
    hub.notify({ id: 2, name: 'b' })
    hub.notify({ id: 1, name: 'a2' }) // 原地更新，不把 1 挪到队尾
    hub.notify({ id: 3, name: 'c' }) // 淘汰仍是最旧的 1

    expect(hub.takeEarly(1)).toBeNull()
    expect(hub.takeEarly(2)).toEqual({ id: 2, name: 'b' })
    expect(hub.takeEarly(3)).toEqual({ id: 3, name: 'c' })
  })

  it('同一 id 原地更新后可认领到最新值', () => {
    const hub = makeHub(4)
    hub.notify({ id: 1, name: 'old' })
    hub.notify({ id: 1, name: 'new' })

    expect(hub.takeEarly(1)).toEqual({ id: 1, name: 'new' })
  })

  it('退订后不再收到通知；resetForTest 清空监听器与早到暂存，之后重新订阅仍可分发', () => {
    const hub = makeHub()
    const listener = vi.fn()
    const unsubscribe = hub.subscribe(listener)
    unsubscribe()

    hub.notify({ id: 1, name: 'a' })
    expect(listener).not.toHaveBeenCalled()
    expect(hub.takeEarly(1)).toEqual({ id: 1, name: 'a' })

    const listener2 = vi.fn()
    hub.subscribe(listener2)
    hub.notify({ id: 2, name: 'b' })

    hub.resetForTest()
    expect(hub.takeEarly(2)).toBeNull()
    hub.notify({ id: 3, name: 'c' })
    expect(listener2).toHaveBeenCalledTimes(1)

    const listener3 = vi.fn()
    hub.subscribe(listener3)
    hub.notify({ id: 4, name: 'd' })
    expect(listener3).toHaveBeenCalledWith({ id: 4, name: 'd' })
  })
})
