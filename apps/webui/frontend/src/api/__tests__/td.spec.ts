import { describe, it, expect, vi, afterEach } from 'vitest'
import { tdApi } from '../td'

// 交易数据读端点的**路径与 query string**（契约 rest §2.9.2）：
// 委托与成交共用同一份参数编码，端点路径不同。这里断言可观察的请求 URL，
// 不 mock `@/api/client` 之外的东西（其余行为由 store 用例覆盖）。
describe('tdApi 交易数据端点（契约 rest §2.9）', () => {
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  function stubFetch(): ReturnType<typeof vi.fn> {
    const fetchMock = vi.fn(async () => new Response('{}', {
      status: 200,
      headers: { 'Content-Type': 'application/json' },
    }))
    vi.stubGlobal('fetch', fetchMock)
    return fetchMock
  }

  it('getTrades 打 /api/td/trades（不是委托端点）', async () => {
    const fetchMock = stubFetch()

    await tdApi.getTrades()

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0][0]).toBe('/api/td/trades')
  })

  it('getTrades 的 query 编码与 getOrders 同源（limit/cursor/accounts）', async () => {
    const fetchMock = stubFetch()

    await tdApi.getTrades({ limit: 200, cursor: 'c1', accounts: [' acc_b ', '', 'acc_a'] })

    expect(fetchMock.mock.calls[0][0])
      .toBe('/api/td/trades?limit=200&cursor=c1&accounts=acc_b%2Cacc_a')
  })

  it('缺省参数不拼 query string（后端按「未给」处理）', async () => {
    const fetchMock = stubFetch()

    await tdApi.getTrades({ accounts: [] })

    expect(fetchMock.mock.calls[0][0]).toBe('/api/td/trades')
  })

  it('getOrders 仍打委托端点（成交接入没有改坏委托路径）', async () => {
    const fetchMock = stubFetch()

    await tdApi.getOrders({ limit: 200 })

    expect(fetchMock.mock.calls[0][0]).toBe('/api/td/orders?limit=200')
  })

  it('date 编码在 limit/cursor 之后、accounts 之前（#737 交易日查询）', async () => {
    const fetchMock = stubFetch()

    await tdApi.getTrades({ limit: 200, cursor: 'c1', date: '20261008', accounts: [' acc_b ', '', 'acc_a'] })

    expect(fetchMock.mock.calls[0][0])
      .toBe('/api/td/trades?limit=200&cursor=c1&date=20261008&accounts=acc_b%2Cacc_a')
  })

  it('缺省 date 不拼该键（实时路径请求形状与 #737 前一致）', async () => {
    const fetchMock = stubFetch()

    await tdApi.getOrders({ limit: 200 })

    expect(fetchMock.mock.calls[0][0]).not.toContain('date=')
  })

  it('getPositions 打 /api/td/positions（不是委托/成交端点）', async () => {
    const fetchMock = stubFetch()

    await tdApi.getPositions()

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0][0]).toBe('/api/td/positions')
  })

  it('getPositions 的 query 编码与 getOrders/getTrades 同源（limit/cursor/accounts）', async () => {
    const fetchMock = stubFetch()

    await tdApi.getPositions({ limit: 200, cursor: 'c1', accounts: [' acc_b ', '', 'acc_a'] })

    expect(fetchMock.mock.calls[0][0])
      .toBe('/api/td/positions?limit=200&cursor=c1&accounts=acc_b%2Cacc_a')
  })

  it('getTradingAccounts 打 /api/td/trading_accounts（资金端点，不分页）', async () => {
    const fetchMock = stubFetch()

    await tdApi.getTradingAccounts()

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0][0]).toBe('/api/td/trading_accounts')
  })

  it('getTradingAccounts 只编码 accounts，不发送 limit/cursor（端点忽略分页参数）', async () => {
    const fetchMock = stubFetch()

    await tdApi.getTradingAccounts({ accounts: [' acc_b ', '', 'acc_a'] })

    expect(fetchMock.mock.calls[0][0])
      .toBe('/api/td/trading_accounts?accounts=acc_b%2Cacc_a')
  })
})

// 历史交易日端点（#737，契约 rest §2.9.16）：日期选择器与历史账户筛选项的数据源。
describe('tdApi 历史交易日端点（#737 契约 rest §2.9.16）', () => {
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  function stubFetch(): ReturnType<typeof vi.fn> {
    const fetchMock = vi.fn(async () => new Response('{}', {
      status: 200,
      headers: { 'Content-Type': 'application/json' },
    }))
    vi.stubGlobal('fetch', fetchMock)
    return fetchMock
  }

  it('getHistoryDays 打 /api/td/history/days（无 query 参数）', async () => {
    const fetchMock = stubFetch()

    await tdApi.getHistoryDays()

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0][0]).toBe('/api/td/history/days')
  })

  it('getHistoryAccounts 打 /api/td/history/accounts（无 query 参数）', async () => {
    const fetchMock = stubFetch()

    await tdApi.getHistoryAccounts()

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0][0]).toBe('/api/td/history/accounts')
  })
})

// 撤单端点（#556；契约 rest §2.9.13）：路径含**既有** order_id（不分配新编号），
// 请求体只带路由用的 account_id，成功响应只有 `{ok:true}`（不等柜台结果）。
describe('tdApi 手工撤单端点（契约 rest §2.9.13）', () => {
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  function stubFetch(): ReturnType<typeof vi.fn> {
    const fetchMock = vi.fn(async () => new Response('{}', {
      status: 200,
      headers: { 'Content-Type': 'application/json' },
    }))
    vi.stubGlobal('fetch', fetchMock)
    return fetchMock
  }

  it('cancelOrder 打 /api/td/orders/{order_id}/cancel（POST，不是下单端点）', async () => {
    const fetchMock = stubFetch()

    await tdApi.cancelOrder(42, { account_id: 'acc_a' })

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0][0]).toBe('/api/td/orders/42/cancel')
    expect((fetchMock.mock.calls[0][1] as RequestInit).method).toBe('POST')
  })

  it('请求体只带 account_id（不重复发送 order_id，也不带状态等会话信息）', async () => {
    const fetchMock = stubFetch()

    await tdApi.cancelOrder(42, { account_id: 'acc_a' })

    expect((fetchMock.mock.calls[0][1] as RequestInit).body).toBe('{"account_id":"acc_a"}')
  })

  it('order_id 走路径而非 query，且原样拼接（大编号不被截断/格式化）', async () => {
    const fetchMock = stubFetch()

    await tdApi.cancelOrder(9007199254, { account_id: 'acc_a' })

    expect(fetchMock.mock.calls[0][0]).toBe('/api/td/orders/9007199254/cancel')
  })

  it('非法 order_id 原样发出，交服务端 400 裁决——前端不静默规制（否则可能撤错单）', async () => {
    const fetchMock = stubFetch()

    await tdApi.cancelOrder(42.7, { account_id: 'acc_a' })

    // 不 trunc 成 42：撤回一笔别的单比让请求失败危险得多
    expect(fetchMock.mock.calls[0][0]).toBe('/api/td/orders/42.7/cancel')
  })
})
