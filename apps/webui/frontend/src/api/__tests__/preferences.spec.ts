import { describe, it, expect, vi, afterEach } from 'vitest'
import { ApiError } from '../client'
import { userPreferencesApi } from '../preferences'

// 用户偏好端点（契约 rest §2.13）：**路径 / 方法 / JSON body / 非 2xx**。
// 这里只断言可观察的请求与解析结果；同步语义（本地优先、只上行 order/visible、失败不回落）
// 由 composables/__tests__/tableColumnStateSync.spec.ts 覆盖。
describe('userPreferencesApi 用户偏好端点（契约 rest §2.13）', () => {
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  /** 打桩 fetch 并返回 spy；默认 200 JSON */
  function stubFetch(body: unknown, status = 200): ReturnType<typeof vi.fn> {
    const fetchMock = vi.fn(async () => new Response(JSON.stringify(body), {
      status,
      headers: { 'Content-Type': 'application/json' },
    }))
    vi.stubGlobal('fetch', fetchMock)
    return fetchMock
  }

  const PREFERENCE_KEY = 'table-column-state'

  const columnsValue = {
    'trading-data:orders': { order: ['price', 'qty'], visible: ['price'] },
  }

  const view = {
    ok: true,
    key: PREFERENCE_KEY,
    value: columnsValue,
    version: 1,
    updated_at: '2026-12-14T12:34:56Z',
  }

  it('get 打 GET /api/user/preferences/{key}（无请求参数）', async () => {
    const fetchMock = stubFetch(view)

    const result = await userPreferencesApi.get(PREFERENCE_KEY)

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0][0])
      .toBe(`/api/user/preferences/${encodeURIComponent(PREFERENCE_KEY)}`)
    // GET 不显式写 method
    expect((fetchMock.mock.calls[0][1] as RequestInit).method).toBeUndefined()
    // 回读投影逐字段透传：value / version / updated_at 都是服务端事实，端点层不推导
    expect(result).toEqual(view)
  })

  it('key 进路径且被编码（前端不拼裸路径）', async () => {
    const fetchMock = stubFetch(view)

    await userPreferencesApi.get('a/b c')

    expect(fetchMock.mock.calls[0][0])
      .toBe(`/api/user/preferences/${encodeURIComponent('a/b c')}`)
  })

  it('put 打 PUT 同路径，body 原样 JSON 序列化（合并补丁）', async () => {
    const patch = { 'trading-data:orders': { order: ['qty', 'price'], visible: ['qty'] } }
    const fetchMock = stubFetch({ ...view, value: patch })

    const result = await userPreferencesApi.put(PREFERENCE_KEY, patch)

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0][0])
      .toBe(`/api/user/preferences/${encodeURIComponent(PREFERENCE_KEY)}`)
    const init = fetchMock.mock.calls[0][1] as RequestInit
    expect(init.method).toBe('PUT')
    expect(init.body).toBe(JSON.stringify(patch))
    // 成功响应是合并后的完整回读投影：客户端以它为准
    expect(result.value).toEqual(patch)
  })

  it('非 2xx 原样抛 ApiError：400 invalid_preference_key 与 500 preference_store_failed 都保留 status / body', async () => {
    stubFetch({ error: 'invalid preference key', code: 'invalid_preference_key' }, 400)
    const invalidKey = await userPreferencesApi.get('unknown-key').catch((error: unknown) => error)
    expect(invalidKey).toBeInstanceOf(ApiError)
    expect((invalidKey as ApiError).status).toBe(400)
    expect((invalidKey as ApiError).body).toMatchObject({ code: 'invalid_preference_key' })

    stubFetch({ error: 'preference store failed', code: 'preference_store_failed' }, 500)
    const storeFailed = await userPreferencesApi
      .put(PREFERENCE_KEY, { 'trading-data:orders': { order: ['price'], visible: ['price'] } })
      .catch((error: unknown) => error)
    expect(storeFailed).toBeInstanceOf(ApiError)
    expect((storeFailed as ApiError).status).toBe(500)
    expect((storeFailed as ApiError).body).toMatchObject({ code: 'preference_store_failed' })
  })
})
