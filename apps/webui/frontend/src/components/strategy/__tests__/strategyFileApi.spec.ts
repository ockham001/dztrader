// 策略文件工作区 API 包装（#1313，契约 rest §2.14「策略文件工作区」）：
// 端点路径 / 查询参数正确编码（空格、中文、& 不破坏 query）；下载走 blob helper
// （带 Authorization、401 刷新重试、非 2xx 抛 ApiError 保留 code）。
import { describe, it, expect, vi, afterEach } from 'vitest'
import { Blob as NodeBlob } from 'node:buffer'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'

function jsonResp(status: number, body: unknown): Response {
  return new Response(JSON.stringify(body), {
    status,
    headers: { 'Content-Type': 'application/json' },
  })
}

function parseQuery(url: string): URLSearchParams {
  return new URL(url, 'http://localhost').searchParams
}

describe('strategiesApi · 工作区只读端点（#1313）', () => {
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  it('files：默认根目录 + show_hidden=0；路径（空格 / 中文 / &）正确编码', async () => {
    const fetchMock = vi.fn(async (_url: string, _init?: RequestInit) => jsonResp(200, {
      path: '', state: 'read_only', shortcuts: [], entries: [],
    }))
    vi.stubGlobal('fetch', fetchMock)

    await strategiesApi.files('stg/a b')
    const defaultUrl = fetchMock.mock.calls[0][0]
    expect(defaultUrl.startsWith('/api/strategies/stg%2Fa%20b/files?')).toBe(true)
    expect(parseQuery(defaultUrl).get('path')).toBe('')
    expect(parseQuery(defaultUrl).get('show_hidden')).toBe('0')

    await strategiesApi.files('stg_demo', { path: 'dir/子目录/a b&c.txt', showHidden: true })
    const url = fetchMock.mock.calls[1][0]
    expect(parseQuery(url).get('path')).toBe('dir/子目录/a b&c.txt')
    expect(parseQuery(url).get('show_hidden')).toBe('1')
    expect(parseQuery(url).getAll('path')).toHaveLength(1)
    expect(url).not.toContain(' a b&c')
  })

  it('filesStat / filesContent：路径与 offset / limit / tail 查询编码', async () => {
    const fetchMock = vi.fn(async (_url: string, _init?: RequestInit) => jsonResp(200, {}))
    vi.stubGlobal('fetch', fetchMock)

    await strategiesApi.filesStat('stg_demo', 'dir/a b&c.txt')
    const statUrl = fetchMock.mock.calls[0][0]
    expect(statUrl.startsWith('/api/strategies/stg_demo/files/stat?')).toBe(true)
    expect(parseQuery(statUrl).get('path')).toBe('dir/a b&c.txt')

    await strategiesApi.filesContent('stg_demo', {
      path: 'logs/app.log',
      offset: 10,
      limit: 100,
      tail: 262144,
    })
    const contentUrl = fetchMock.mock.calls[1][0]
    expect(contentUrl.startsWith('/api/strategies/stg_demo/files/content?')).toBe(true)
    const query = parseQuery(contentUrl)
    expect(query.get('path')).toBe('logs/app.log')
    expect(query.get('offset')).toBe('10')
    expect(query.get('limit')).toBe('100')
    expect(query.get('tail')).toBe('262144')

    await strategiesApi.filesContent('stg_demo', { path: 'a.py' })
    const plainQuery = parseQuery(fetchMock.mock.calls[2][0])
    expect(plainQuery.get('path')).toBe('a.py')
    expect(plainQuery.get('offset')).toBeNull()
    expect(plainQuery.get('limit')).toBeNull()
    expect(plainQuery.get('tail')).toBeNull()
  })

  it('旧快捷入口 fileStat / fileDownload / logs / logContent / logsDownload 路径与编码', async () => {
    // jsdom 的 Blob 没有 text()（Node 24 Response.blob() 在 jsdom 全局下会返回它），
    // 这里换回 Node 的 Blob 以读取下载响应体；afterEach 的 unstubAllGlobals 会还原。
    vi.stubGlobal('Blob', NodeBlob)
    const fetchMock = vi.fn(async (url: string, _init?: RequestInit) => {
      if (url.includes('/download')) {
        return new Response('raw-bytes', { status: 200 })
      }
      if (url.includes('/logs/content')) {
        return jsonResp(200, { content: 'tail', truncated: false, offset: 0, length: 4, size: 4 })
      }
      if (url.includes('/logs')) return jsonResp(200, { items: [] })
      return jsonResp(200, { name: 'stg', path: '', type: 'file', text: true })
    })
    vi.stubGlobal('fetch', fetchMock)

    await strategiesApi.fileStat('stg_demo', 'entry_source')
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategies/stg_demo/file/stat?kind=entry_source')

    await strategiesApi.logs('stg_demo')
    expect(fetchMock.mock.calls[1][0]).toBe('/api/strategies/stg_demo/logs')

    await strategiesApi.logContent('stg_demo', 'a b&c.log')
    const logQuery = parseQuery(fetchMock.mock.calls[2][0])
    expect(logQuery.get('name')).toBe('a b&c.log')

    const fileBlob = await strategiesApi.fileDownload('stg_demo', 'config')
    expect(fetchMock.mock.calls[3][0]).toBe('/api/strategies/stg_demo/file/download?kind=config')
    await expect(fileBlob.text()).resolves.toBe('raw-bytes')

    await strategiesApi.logsDownload('stg_demo', 'a b&c.log')
    const logsDownloadQuery = parseQuery(fetchMock.mock.calls[4][0])
    expect(fetchMock.mock.calls[4][0].startsWith('/api/strategies/stg_demo/logs/download?')).toBe(true)
    expect(logsDownloadQuery.get('name')).toBe('a b&c.log')

    await strategiesApi.filesDownload('stg_demo', 'dir/a b&c.bin')
    expect(fetchMock.mock.calls[5][0].startsWith('/api/strategies/stg_demo/files/download?')).toBe(true)
    expect(parseQuery(fetchMock.mock.calls[5][0]).get('path')).toBe('dir/a b&c.bin')
  })

  it('下载请求带 Authorization；非 2xx 抛 ApiError 并保留 code（416 / 403）', async () => {
    localStorage.setItem('jwt_token', 'token-a')
    const fetchMock = vi.fn(async (_url: string, _init?: RequestInit) => jsonResp(416, {
      error: 'range not satisfiable',
      code: 'range_not_satisfiable',
    }))
    vi.stubGlobal('fetch', fetchMock)

    const error = await strategiesApi.filesDownload('stg_demo', 'a.bin').catch((e: unknown) => e)
    expect(error).toBeInstanceOf(ApiError)
    expect((error as ApiError).status).toBe(416)
    expect((error as ApiError).body?.code).toBe('range_not_satisfiable')
    const headers = fetchMock.mock.calls[0][1] as RequestInit
    expect((headers.headers as Record<string, string>).Authorization).toBe('Bearer token-a')

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(403, {
      error: 'file forbidden',
      code: 'file_forbidden',
    }))
    const forbidden = await strategiesApi.fileDownload('stg_demo', 'entry_source').catch((e: unknown) => e)
    expect(forbidden).toBeInstanceOf(ApiError)
    expect((forbidden as ApiError).status).toBe(403)
    expect((forbidden as ApiError).body?.code).toBe('file_forbidden')
  })

  it('下载 401 走共享单飞刷新并用新令牌重试一次', async () => {
    vi.stubGlobal('Blob', NodeBlob)
    localStorage.setItem('jwt_token', 'token-old')
    localStorage.setItem('refresh_token', 'rt-old')
    let downloadCalls = 0
    const fetchMock = vi.fn(async (url: string, _init?: RequestInit) => {
      if (url === '/api/auth/refresh') {
        return jsonResp(200, { token: 'token-new', expires_in: 3600, refresh_token: 'rt-new' })
      }
      if (url.startsWith('/api/strategies/stg_demo/files/download')) {
        downloadCalls += 1
        if (downloadCalls === 1) return jsonResp(401, { error: 'invalid token' })
        return new Response('blob-data', { status: 200 })
      }
      throw new Error(`unexpected url ${url}`)
    })
    vi.stubGlobal('fetch', fetchMock)

    const blob = await strategiesApi.filesDownload('stg_demo', 'a.bin')
    await expect(blob.text()).resolves.toBe('blob-data')
    const urls = fetchMock.mock.calls.map(call => call[0])
    expect(urls).toHaveLength(3)
    expect(urls[0].startsWith('/api/strategies/stg_demo/files/download?')).toBe(true)
    expect(urls[1]).toBe('/api/auth/refresh')
    expect(urls[2].startsWith('/api/strategies/stg_demo/files/download?')).toBe(true)
    const retryInit = fetchMock.mock.calls[2][1] as RequestInit
    expect((retryInit.headers as Record<string, string>).Authorization).toBe('Bearer token-new')
    expect(localStorage.getItem('jwt_token')).toBe('token-new')
  })
})

describe('strategiesApi · 工作区保存端点（#1314，契约 rest §2.14「策略文件工作区」）', () => {
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  it('filesSaveContent：PUT /api/strategies/{id}/files/content，body {path, content, etag}（含 confirm），返回 {ok, etag}', async () => {
    const fetchMock = vi.fn(async (_url: string, _init?: RequestInit) => jsonResp(200, {
      ok: true, etag: 'etag-2',
    }))
    vi.stubGlobal('fetch', fetchMock)

    const resp = await strategiesApi.filesSaveContent('stg/a b', {
      path: 'dir/子 文件.py',
      content: 'print(2)\n',
      etag: 'etag-1',
    })
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategies/stg%2Fa%20b/files/content')
    const init = fetchMock.mock.calls[0][1] as RequestInit
    expect(init.method).toBe('PUT')
    expect(JSON.parse(String(init.body))).toEqual({
      path: 'dir/子 文件.py',
      content: 'print(2)\n',
      etag: 'etag-1',
    })
    expect(resp).toEqual({ ok: true, etag: 'etag-2' })

    await strategiesApi.filesSaveContent('stg_demo', {
      path: 'app.log',
      content: 'next\n',
      etag: 'etag-9',
      confirm: true,
    })
    const confirmInit = fetchMock.mock.calls[1][1] as RequestInit
    expect(JSON.parse(String(confirmInit.body))).toEqual({
      path: 'app.log',
      content: 'next\n',
      etag: 'etag-9',
      confirm: true,
    })
  })

  it('filesSaveContent：409 etag_mismatch / 500 file_write_failed 抛 ApiError 并保留 code 与 body', async () => {
    const fetchMock = vi.fn(async (_url: string, _init?: RequestInit) => jsonResp(409, {
      error: 'etag mismatch',
      code: 'etag_mismatch',
    }))
    vi.stubGlobal('fetch', fetchMock)

    const mismatch = await strategiesApi.filesSaveContent('stg_demo', {
      path: 'a.py', content: 'x', etag: 'old',
    }).catch((e: unknown) => e)
    expect(mismatch).toBeInstanceOf(ApiError)
    expect((mismatch as ApiError).status).toBe(409)
    expect((mismatch as ApiError).body?.code).toBe('etag_mismatch')

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(500, {
      error: 'file write failed',
      code: 'file_write_failed',
    }))
    const failed = await strategiesApi.filesSaveContent('stg_demo', {
      path: 'a.py', content: 'x', etag: 'old',
    }).catch((e: unknown) => e)
    expect(failed).toBeInstanceOf(ApiError)
    expect((failed as ApiError).status).toBe(500)
    expect((failed as ApiError).body?.code).toBe('file_write_failed')
  })
})
