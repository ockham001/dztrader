import { describe, it, expect, vi, afterEach } from 'vitest'
import { ApiError } from '../client'
import { dataProvidersApi } from '../dataProviders'

// 数据提供商端点（契约 rest §2.12.1）：**路径 / 方法 / JSON body / 非 2xx**。
// 这里只断言可观察的请求与解析结果；组件行为（三态 / 错误文案映射 / 占位符回传）由
// components/data/__tests__/ProviderConfigCard.spec.ts 覆盖。
describe('dataProvidersApi 数据提供商端点（契约 rest §2.12.1）', () => {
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

  const gmProvider = {
    id: 'gm',
    name: '掘金量化',
    status: 'configured',
    config: { token: '****', endpoint: '192.168.0.20:7001' },
    config_error: null,
    sdk_version: null,
    product_classes: ['futures', 'option', 'equity', 'fund', 'bond'],
    disabled_product_classes: [
      { id: 'index', reason: 'not imported in this release' },
      { id: 'concept', reason: 'no matching product class value' },
    ],
    exchanges: ['SHFE', 'DCE', 'CZCE', 'CFFEX', 'INE', 'GFEX', 'SSE', 'SZSE', 'BSE'],
    scopes: ['latest', 'trading_day'],
    modes: ['fill_gaps', 'overwrite'],
  }

  /** 配置损坏的目录项：status / config_error 都是服务端事实，端点层只透传 */
  const corruptProvider = {
    ...gmProvider,
    id: 'broken',
    name: '损坏的提供商',
    status: 'corrupt',
    config: null,
    config_error: 'config file /etc/dztrader/providers/broken.json parse failed: invalid json',
  }

  it('getProviders 打 GET /api/data-import/providers（无请求参数）', async () => {
    const fetchMock = stubFetch({ providers: [gmProvider, corruptProvider] })

    const result = await dataProvidersApi.getProviders()

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0][0]).toBe('/api/data-import/providers')
    expect((fetchMock.mock.calls[0][1] as RequestInit).method).toBeUndefined()  // GET 不显式写 method
    // 响应原样解析：目录字段一个不少，token 是服务端脱敏投影，前端不做任何解密
    expect(result.providers).toHaveLength(2)
    expect(result.providers[0].name).toBe('掘金量化')
    // status 是服务端事实，端点层不推导（三档原样透传）
    expect(result.providers[0].status).toBe('configured')
    expect(result.providers[0].config_error).toBeNull()
    expect(result.providers[0].config?.token).toBe('****')
    expect(result.providers[0].config?.endpoint).toBe('192.168.0.20:7001')
    expect(result.providers[0].exchanges).toEqual([
      'SHFE', 'DCE', 'CZCE', 'CFFEX', 'INE', 'GFEX', 'SSE', 'SZSE', 'BSE',
    ])
    expect(result.providers[1].status).toBe('corrupt')
    expect(result.providers[1].config).toBeNull()
    expect(result.providers[1].config_error).toBe(corruptProvider.config_error)
  })

  it('updateProvider 打 PUT /api/data-import/providers/{provider}，body 原样 JSON 序列化', async () => {
    const fetchMock = stubFetch({
      ok: true,
      config: { token: '****', endpoint: '192.168.0.20:7001' },
      status: 'configured',
    })

    const result = await dataProvidersApi.updateProvider('gm', {
      token: '****',
      endpoint: '192.168.0.20:7001',
    })

    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0][0]).toBe('/api/data-import/providers/gm')
    const init = fetchMock.mock.calls[0][1] as RequestInit
    expect(init.method).toBe('PUT')
    expect(init.body).toBe(JSON.stringify({ token: '****', endpoint: '192.168.0.20:7001' }))
    // 成功响应里的 config 仍是脱敏投影（token 恒为服务端占位符）
    expect(result.ok).toBe(true)
    expect(result.config.token).toBe('****')
    // 保存后的状态也用服务端回读值
    expect(result.status).toBe('configured')
  })

  it('provider 进路径且被编码（前端不拼裸路径）', async () => {
    const fetchMock = stubFetch({ ok: true, config: { token: '****', endpoint: '' }, status: 'configured' })

    await dataProvidersApi.updateProvider('a/b', { token: 'x' })

    expect(fetchMock.mock.calls[0][0])
      .toBe(`/api/data-import/providers/${encodeURIComponent('a/b')}`)
  })

  it('非 2xx 原样抛 ApiError：403 admin_required 与 400 无 code 都保留 status 与 body', async () => {
    stubFetch({ error: 'admin required', code: 'admin_required' }, 403)
    const forbidden = await dataProvidersApi.getProviders().catch((error: unknown) => error)
    expect(forbidden).toBeInstanceOf(ApiError)
    expect((forbidden as ApiError).status).toBe(403)
    expect((forbidden as ApiError).body).toMatchObject({ code: 'admin_required' })

    stubFetch({ error: 'bad request' }, 400)
    const badRequest = await dataProvidersApi
      .updateProvider('gm', { endpoint: 'not-a-host-port' })
      .catch((error: unknown) => error)
    expect(badRequest).toBeInstanceOf(ApiError)
    expect((badRequest as ApiError).status).toBe(400)
    // 400 没有 code（契约 rest §2.12.1）：body 里只有 error 字段
    expect((badRequest as ApiError).body).toEqual({ error: 'bad request' })
  })
})
