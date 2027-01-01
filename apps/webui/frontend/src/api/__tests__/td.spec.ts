import { describe, it, expect, vi, afterEach } from 'vitest'
import { tdApi } from '../td'
import { ApiError } from '../client'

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

  // ===== #1370：行排序 query 参数（sort / dir，契约 rest §2.9.2）

  it('sort + dir 编码在 accounts 之后（委托 / 成交 / 转账流水共用；其他参数顺序不变）', async () => {
    const fetchMock = stubFetch()

    await tdApi.getOrders({
      limit: 200,
      date: '20261008',
      accounts: [' acc_b ', 'acc_a'],
      sort: 'price',
      dir: 'desc',
    })

    expect(fetchMock.mock.calls[0][0])
      .toBe('/api/td/orders?limit=200&date=20261008&accounts=acc_b%2Cacc_a&sort=price&dir=desc')
  })

  it('getTrades / getTransfers 同样编码 sort + dir（ext.<key> 原样保留）', async () => {
    const fetchMock = stubFetch()

    await tdApi.getTrades({ limit: 200, cursor: 'c1', date: '20261008', sort: 'trade_id', dir: 'asc' })
    expect(fetchMock.mock.calls[0][0])
      .toBe('/api/td/trades?limit=200&cursor=c1&date=20261008&sort=trade_id&dir=asc')

    await tdApi.getTransfers({
      limit: 200,
      date: '20261008',
      accounts: ['acc_a'],
      sort: 'ext.bank_account',
      dir: 'desc',
    })
    expect(fetchMock.mock.calls[1][0])
      .toBe('/api/td/transfers?limit=200&date=20261008&accounts=acc_a&sort=ext.bank_account&dir=desc')
  })

  it('只给 sort 缺省 dir：只写 sort、不写 dir；只给 dir 无 sort：不写 dir', async () => {
    const fetchMock = stubFetch()

    await tdApi.getOrders({ limit: 200, sort: 'price' })
    expect(fetchMock.mock.calls[0][0]).toBe('/api/td/orders?limit=200&sort=price')
    expect(fetchMock.mock.calls[0][0]).not.toContain('dir=')

    await tdApi.getTrades({ limit: 200, dir: 'desc' })
    expect(fetchMock.mock.calls[1][0]).toBe('/api/td/trades?limit=200')
  })

  it('无 sort（含空串）不出现 sort / dir：默认 URL 与现状完全相同', async () => {
    const fetchMock = stubFetch()

    await tdApi.getOrders({ limit: 200, date: '20261008', accounts: ['acc_a'] })
    expect(fetchMock.mock.calls[0][0])
      .toBe('/api/td/orders?limit=200&date=20261008&accounts=acc_a')
    expect(fetchMock.mock.calls[0][0]).not.toContain('sort=')
    expect(fetchMock.mock.calls[0][0]).not.toContain('dir=')

    await tdApi.getTransfers({ limit: 200, sort: '', dir: 'asc' })
    expect(fetchMock.mock.calls[1][0]).toBe('/api/td/transfers?limit=200')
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

// 结算单端点（#739，契约 rest §2.9.17）：响应**不是 JSON 信封**——命中是 `text/plain` 原文，
// 无记录是 404，交易库不可读是 200 + JSON `{available:false,reason}`。这里按状态码 /
// Content-Type 断言 `getSettlementStatement` 的三态收敛（组件用例已 mock 该函数，不覆盖 HTTP 面）。
describe('tdApi 结算单端点（#739 契约 rest §2.9.17）', () => {
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  /** 按给定 body / 状态码 / Content-Type 安装 fetch 桩，返回 mock（用于断言请求 URL 与 method） */
  function stubResponse(
    body: string,
    init: { status?: number; contentType?: string } = {},
  ): ReturnType<typeof vi.fn> {
    const fetchMock = vi.fn(async () => new Response(body, {
      status: init.status ?? 200,
      headers: { 'Content-Type': init.contentType ?? 'text/plain; charset=utf-8' },
    }))
    vi.stubGlobal('fetch', fetchMock)
    return fetchMock
  }

  it('200 text/plain → 原文逐字返回（available），URL 编码 account_id 与 date、方法 = GET', async () => {
    // 含换行/缩进/全角字符：前端不做任何解析或 trim（契约 §2.9.17「原文逐字返回」）
    const statement = '交易结算单\r\n账户：acc_a\r\n\r\n  期初权益：1,000,000.00\r\n'
    const fetchMock = stubResponse(statement)

    const result = await tdApi.getSettlementStatement({ accountId: 'acc_a', date: '20261009' })

    expect(result).toEqual({ kind: 'available', content: statement })
    const url = fetchMock.mock.calls[0][0] as string
    expect(url).toBe('/api/td/settlement_statements?account_id=acc_a&date=20261009')
    // 两个查询参数都在 query string 里（端点 404 判据是 account_id + date 等值）
    const search = new URLSearchParams(url.split('?')[1])
    expect(search.get('account_id')).toBe('acc_a')
    expect(search.get('date')).toBe('20261009')
    // 不带 method = 默认 GET（读端点不写数据）
    expect((fetchMock.mock.calls[0][1] as RequestInit | undefined)?.method).toBeUndefined()
  })

  it('缺省 date 不拼该键（服务端回落该账户最近有记录日）', async () => {
    const fetchMock = stubResponse('原文')

    await tdApi.getSettlementStatement({ accountId: 'acc_a' })

    expect(fetchMock.mock.calls[0][0])
      .toBe('/api/td/settlement_statements?account_id=acc_a')
    expect(fetchMock.mock.calls[0][0]).not.toContain('date=')
  })

  it('200 application/json + {available:false,reason} → 降级（不当原文、不抛错）', async () => {
    stubResponse(JSON.stringify({ available: false, reason: 'busy' }), {
      contentType: 'application/json',
    })

    const result = await tdApi.getSettlementStatement({ accountId: 'acc_a', date: '20261009' })

    expect(result).toEqual({ kind: 'degraded', reason: 'busy' })
  })

  it('404 → 无记录（正常业务态，不当作错误抛出）', async () => {
    stubResponse(JSON.stringify({ error: 'not found' }), {
      status: 404,
      contentType: 'application/json',
    })

    const result = await tdApi.getSettlementStatement({ accountId: 'acc_a', date: '20261009' })

    expect(result).toEqual({ kind: 'empty' })
  })

  it('其它非 2xx（500）照既有约定抛 ApiError，不吞成三态之一', async () => {
    stubResponse(JSON.stringify({ error: 'boom' }), {
      status: 500,
      contentType: 'application/json',
    })

    const error = await tdApi.getSettlementStatement({ accountId: 'acc_a', date: '20261009' })
      .catch((e: unknown) => e)

    expect(error).toBeInstanceOf(ApiError)
    expect((error as ApiError).status).toBe(500)
  })
})

// 交易账户改密端点（#931，契约 rest §2.9.18）：POST /api/td/accounts/{account_id}/password。
// 响应只表示已写入事件通道；密码值只在 POST body，不进 URL/本地存储。
describe('tdApi 交易账户改密端点（#931 契约 rest §2.9.18）', () => {
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
    sessionStorage.clear()
  })

  function stubJson(body: unknown, status = 200): ReturnType<typeof vi.fn> {
    const fetchMock = vi.fn(async () => new Response(JSON.stringify(body), {
      status,
      headers: { 'Content-Type': 'application/json' },
    }))
    vi.stubGlobal('fetch', fetchMock)
    return fetchMock
  }

  it('changeAccountPassword：POST 路径编码 account_id，密码只在 body，返回 ok+request_id', async () => {
    const fetchMock = stubJson({ ok: true, request_id: 77 })
    const body = {
      password_type: 'U' as const,
      old_password: 'old-secret',
      new_password: 'new-secret',
    }

    const result = await tdApi.changeAccountPassword('acc/001', body)

    expect(result).toEqual({ ok: true, request_id: 77 })
    expect(fetchMock).toHaveBeenCalledTimes(1)
    const url = fetchMock.mock.calls[0][0] as string
    expect(url).toBe('/api/td/accounts/acc%2F001/password')
    // 密码永不出现在 URL / query string
    expect(url).not.toContain('secret')
    const init = fetchMock.mock.calls[0][1] as RequestInit
    expect(init.method).toBe('POST')
    expect(JSON.parse(String(init.body))).toEqual(body)
    expect(localStorage.length).toBe(0)
    expect(sessionStorage.length).toBe(0)
  })

  it('changeAccountPassword（A 类）：currency_id 随 body 发送；HTTP 失败原样抛 ApiError', async () => {
    const fetchMock = stubJson({ ok: true, request_id: 78 })
    await tdApi.changeAccountPassword('account_001', {
      password_type: 'A',
      old_password: 'o',
      new_password: 'n',
      currency_id: 'USD',
    })
    const sent = JSON.parse(String((fetchMock.mock.calls[0][1] as RequestInit).body)) as Record<string, unknown>
    expect(sent).toEqual({
      password_type: 'A',
      old_password: 'o',
      new_password: 'n',
      currency_id: 'USD',
    })

    vi.stubGlobal('fetch', vi.fn(async () => new Response(
      JSON.stringify({ error: 'account offline', code: 'account_offline' }),
      { status: 409, headers: { 'Content-Type': 'application/json' } },
    )))
    const error = await tdApi.changeAccountPassword('account_001', {
      password_type: 'U',
      old_password: 'o',
      new_password: 'n',
    }).catch((e: unknown) => e)

    expect(error).toBeInstanceOf(ApiError)
    expect((error as ApiError).status).toBe(409)
    expect((error as ApiError).body?.code).toBe('account_offline')
  })
})

// 转账流水端点（#933，契约 rest §2.9.20）：GET /api/td/transfers，query 编码与
// getOrders/getTrades 共用 toQueryString（limit/cursor/date/accounts 同形同序）。
describe('tdApi 转账流水端点（#933 契约 rest §2.9.20）', () => {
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

  it('getTransfers 打 /api/td/transfers；date/accounts/limit/cursor 编码与 getTrades 同形', async () => {
    const fetchMock = stubFetch()

    await tdApi.getTransfers({
      limit: 200,
      cursor: 'c1',
      date: '20261217',
      accounts: [' acc_b ', '', 'acc_a'],
    })

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0][0])
      .toBe('/api/td/transfers?limit=200&cursor=c1&date=20261217&accounts=acc_b%2Cacc_a')
  })

  it('缺省参数不拼 query string；只传 accounts 时只编码 accounts（不出现 date 键）', async () => {
    const fetchMock = stubFetch()

    await tdApi.getTransfers()
    await tdApi.getTransfers({ accounts: [' acc_b ', '', 'acc_a'] })

    expect(fetchMock.mock.calls[0][0]).toBe('/api/td/transfers')
    expect(fetchMock.mock.calls[1][0]).toBe('/api/td/transfers?accounts=acc_b%2Cacc_a')
    expect(fetchMock.mock.calls[1][0]).not.toContain('date=')
  })
})

// 银行余额查询端点（#934，契约 rest §2.9.21）：POST /api/td/accounts/{account_id}/bank-balance，
// admin 写端点，200 {ok:true, request_id} 只表示已写帧；密码只在 POST body。
describe('tdApi 银行余额查询端点（#934 契约 rest §2.9.21）', () => {
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
    sessionStorage.clear()
  })

  function stubJson(body: unknown, status = 200): ReturnType<typeof vi.fn> {
    const fetchMock = vi.fn(async () => new Response(JSON.stringify(body), {
      status,
      headers: { 'Content-Type': 'application/json' },
    }))
    vi.stubGlobal('fetch', fetchMock)
    return fetchMock
  }

  it('queryBankBalance：POST 路径编码 account_id，密码只在 body，返回 ok+request_id', async () => {
    const fetchMock = stubJson({ ok: true, request_id: 91 })
    const body = {
      bank_id: '1',
      bank_account: '6222020200112233',
      bank_password: 'bank-secret',
      future_password: 'fund-secret',
      currency_id: 'CNY',
      cust_type: 0 as const,
    }

    const result = await tdApi.queryBankBalance('acc/001', body)

    expect(result).toEqual({ ok: true, request_id: 91 })
    expect(fetchMock).toHaveBeenCalledTimes(1)
    const url = fetchMock.mock.calls[0][0] as string
    expect(url).toBe('/api/td/accounts/acc%2F001/bank-balance')
    // 密码永不出现在 URL / query string
    expect(url).not.toContain('secret')
    const init = fetchMock.mock.calls[0][1] as RequestInit
    expect(init.method).toBe('POST')
    expect(JSON.parse(String(init.body))).toEqual(body)
    expect(localStorage.length).toBe(0)
    expect(sessionStorage.length).toBe(0)
  })

  it('queryBankBalance：可选 currency_id/cust_type 可缺省；HTTP 409 bank_balance_busy 原样抛 ApiError', async () => {
    const fetchMock = stubJson({ ok: true, request_id: 92 })
    await tdApi.queryBankBalance('account_001', {
      bank_id: '1',
      bank_account: '6222020200112233',
      bank_password: 'p1',
      future_password: 'p2',
    })
    const sent = JSON.parse(String((fetchMock.mock.calls[0][1] as RequestInit).body)) as Record<string, unknown>
    expect(sent).toEqual({
      bank_id: '1',
      bank_account: '6222020200112233',
      bank_password: 'p1',
      future_password: 'p2',
    })

    vi.stubGlobal('fetch', vi.fn(async () => new Response(
      JSON.stringify({ error: 'bank balance query in progress', code: 'bank_balance_busy' }),
      { status: 409, headers: { 'Content-Type': 'application/json' } },
    )))
    const error = await tdApi.queryBankBalance('account_001', {
      bank_id: '1',
      bank_account: '6222020200112233',
      bank_password: 'p1',
      future_password: 'p2',
    }).catch((e: unknown) => e)

    expect(error).toBeInstanceOf(ApiError)
    expect((error as ApiError).status).toBe(409)
    expect((error as ApiError).body?.code).toBe('bank_balance_busy')
  })
})
