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

describe('strategiesApi · 工作区文件管理端点（#1315，契约 rest §2.14「策略文件工作区」）', () => {
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  it('filesUpload：POST /files/upload?path=&confirm=0|1，原始字节 body + application/octet-stream，保留 Authorization 与 JSON 响应解析', async () => {
    localStorage.setItem('jwt_token', 'token-upload')
    const bytes = new Uint8Array([0, 255, 1, 2, 3])
    const fetchMock = vi.fn(async (_url: string, _init?: RequestInit) => jsonResp(201, {
      ok: true, replaced: false, etag: 'etag-new',
    }))
    vi.stubGlobal('fetch', fetchMock)

    const created = await strategiesApi.filesUpload('stg/a b', 'dir/子 文件.bin', bytes, false)
    expect(created).toEqual({ ok: true, replaced: false, etag: 'etag-new' })
    const url = fetchMock.mock.calls[0][0]
    expect(url.startsWith('/api/strategies/stg%2Fa%20b/files/upload?')).toBe(true)
    const query = parseQuery(url)
    expect(query.get('path')).toBe('dir/子 文件.bin')
    expect(query.getAll('path')).toHaveLength(1)
    expect(query.get('confirm')).toBe('0')
    const init = fetchMock.mock.calls[0][1] as RequestInit
    expect(init.method).toBe('POST')
    expect(init.body).toBe(bytes)
    expect(typeof init.body).not.toBe('string')
    const headers = init.headers as Record<string, string>
    expect(headers['Content-Type']).toBe('application/octet-stream')
    expect(headers.Authorization).toBe('Bearer token-upload')

    // 替换已有文件：Blob body 原样发送，confirm=1
    const fileBlob = new Blob([new Uint8Array([1, 2, 3])])
    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(200, {
      ok: true, replaced: true, etag: 'etag-replaced',
    }))
    const replaced = await strategiesApi.filesUpload('stg_demo', 'native_exe', fileBlob, true)
    expect(replaced).toEqual({ ok: true, replaced: true, etag: 'etag-replaced' })
    const replaceUrl = fetchMock.mock.calls[1][0]
    expect(parseQuery(replaceUrl).get('path')).toBe('native_exe')
    expect(parseQuery(replaceUrl).get('confirm')).toBe('1')
    const replaceInit = fetchMock.mock.calls[1][1] as RequestInit
    expect(replaceInit.body).toBe(fileBlob)

    // confirm 缺省按 0 发送；返回体可以是 201 无 etag（二进制）
    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(201, { ok: true, replaced: false }))
    const plain = await strategiesApi.filesUpload('stg_demo', 'new.txt', new Uint8Array([1]))
    expect(plain).toEqual({ ok: true, replaced: false })
    expect(parseQuery(fetchMock.mock.calls[2][0]).get('confirm')).toBe('0')
  })

  it('filesUpload：非 2xx 抛 ApiError 并保留 status / code / body（confirmation_required / too_many_transfers / file_too_large）', async () => {
    const fetchMock = vi.fn(async (_url: string, _init?: RequestInit) => jsonResp(409, {
      error: 'confirmation required',
      code: 'confirmation_required',
    }))
    vi.stubGlobal('fetch', fetchMock)
    const confirmErr = await strategiesApi.filesUpload('stg_demo', 'native_exe', new Uint8Array([1]), false)
      .catch((e: unknown) => e)
    expect(confirmErr).toBeInstanceOf(ApiError)
    expect((confirmErr as ApiError).status).toBe(409)
    expect((confirmErr as ApiError).body?.code).toBe('confirmation_required')

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(429, {
      error: 'too many transfers',
      code: 'too_many_transfers',
    }))
    const busy = await strategiesApi.filesUpload('stg_demo', 'a.bin', new Uint8Array([1]), false)
      .catch((e: unknown) => e)
    expect(busy).toBeInstanceOf(ApiError)
    expect((busy as ApiError).status).toBe(429)
    expect((busy as ApiError).body?.code).toBe('too_many_transfers')

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(413, {
      error: 'file too large',
      code: 'file_too_large',
    }))
    const large = await strategiesApi.filesUpload('stg_demo', 'a.bin', new Uint8Array([1]), false)
      .catch((e: unknown) => e)
    expect(large).toBeInstanceOf(ApiError)
    expect((large as ApiError).status).toBe(413)
    expect((large as ApiError).body?.code).toBe('file_too_large')
  })

  it('filesUpload 401：走共享单飞刷新，重试仍发送同一原始字节 body 与 octet-stream Content-Type、带新令牌', async () => {
    localStorage.setItem('jwt_token', 'token-old')
    localStorage.setItem('refresh_token', 'rt-old')
    const raw = new Uint8Array([9, 8, 7])
    let uploadCalls = 0
    const fetchMock = vi.fn(async (url: string, _init?: RequestInit) => {
      if (url === '/api/auth/refresh') {
        return jsonResp(200, { token: 'token-new', expires_in: 3600, refresh_token: 'rt-new' })
      }
      if (url.startsWith('/api/strategies/stg_demo/files/upload')) {
        uploadCalls += 1
        if (uploadCalls === 1) return jsonResp(401, { error: 'invalid token' })
        return jsonResp(200, { ok: true, replaced: true })
      }
      throw new Error(`unexpected url ${url}`)
    })
    vi.stubGlobal('fetch', fetchMock)

    const resp = await strategiesApi.filesUpload('stg_demo', 'a.bin', raw, true)
    expect(resp).toEqual({ ok: true, replaced: true })
    const uploadRequests = fetchMock.mock.calls.filter(call => String(call[0]).includes('/files/upload'))
    expect(uploadRequests).toHaveLength(2)
    for (const request of uploadRequests) {
      const init = request[1] as RequestInit
      expect(init.body).toBe(raw)
      expect((init.headers as Record<string, string>)['Content-Type']).toBe('application/octet-stream')
    }
    const retryInit = uploadRequests[1][1] as RequestInit
    expect((retryInit.headers as Record<string, string>).Authorization).toBe('Bearer token-new')
    expect(localStorage.getItem('jwt_token')).toBe('token-new')
  })

  it('filesCreate：POST /files/create JSON body {path, kind}，id 编码，返回 {ok, path}，错误保留 code', async () => {
    const fetchMock = vi.fn(async (_url: string, _init?: RequestInit) => jsonResp(201, {
      ok: true, path: 'dir/新 文件.txt',
    }))
    vi.stubGlobal('fetch', fetchMock)
    const created = await strategiesApi.filesCreate('stg/a b', { path: 'dir/新 文件.txt', kind: 'file' })
    expect(created).toEqual({ ok: true, path: 'dir/新 文件.txt' })
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategies/stg%2Fa%20b/files/create')
    const init = fetchMock.mock.calls[0][1] as RequestInit
    expect(init.method).toBe('POST')
    expect(JSON.parse(String(init.body))).toEqual({ path: 'dir/新 文件.txt', kind: 'file' })
    expect((init.headers as Record<string, string>)['Content-Type']).toBe('application/json')

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(201, { ok: true, path: 'notes' }))
    await strategiesApi.filesCreate('stg_demo', { path: 'notes', kind: 'directory' })
    expect(JSON.parse(String((fetchMock.mock.calls[1][1] as RequestInit).body)))
      .toEqual({ path: 'notes', kind: 'directory' })

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(409, {
      error: 'file exists', code: 'file_exists',
    }))
    const exists = await strategiesApi.filesCreate('stg_demo', { path: 'a.txt', kind: 'file' })
      .catch((e: unknown) => e)
    expect(exists).toBeInstanceOf(ApiError)
    expect((exists as ApiError).status).toBe(409)
    expect((exists as ApiError).body?.code).toBe('file_exists')
  })

  it('filesMove / filesDelete：JSON body 形状（普通调用不带 confirm，受保护操作带 confirm:true），返回与错误保留 code', async () => {
    const fetchMock = vi.fn(async (_url: string, _init?: RequestInit) => jsonResp(200, {
      ok: true, from: 'a.txt', to: 'dir/b.txt',
    }))
    vi.stubGlobal('fetch', fetchMock)

    const moved = await strategiesApi.filesMove('stg_demo', { from: 'a.txt', to: 'dir/b.txt' })
    expect(moved).toEqual({ ok: true, from: 'a.txt', to: 'dir/b.txt' })
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategies/stg_demo/files/move')
    const moveInit = fetchMock.mock.calls[0][1] as RequestInit
    expect(moveInit.method).toBe('POST')
    expect(JSON.parse(String(moveInit.body))).toEqual({ from: 'a.txt', to: 'dir/b.txt' })
    expect(String(moveInit.body)).not.toContain('confirm')

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(200, {
      ok: true, from: 'native_exe', to: 'native_exe.bak',
    }))
    await strategiesApi.filesMove('stg_demo', {
      from: 'native_exe', to: 'native_exe.bak', confirm: true,
    })
    expect(JSON.parse(String((fetchMock.mock.calls[1][1] as RequestInit).body)))
      .toEqual({ from: 'native_exe', to: 'native_exe.bak', confirm: true })

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(200, { ok: true }))
    const deleted = await strategiesApi.filesDelete('stg_demo', { path: 'app.log' })
    expect(deleted).toEqual({ ok: true })
    expect(fetchMock.mock.calls[2][0]).toBe('/api/strategies/stg_demo/files/delete')
    const deleteInit = fetchMock.mock.calls[2][1] as RequestInit
    expect(deleteInit.method).toBe('POST')
    expect(JSON.parse(String(deleteInit.body))).toEqual({ path: 'app.log' })

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(200, { ok: true }))
    await strategiesApi.filesDelete('stg_demo', { path: 'native_exe', confirm: true })
    expect(JSON.parse(String((fetchMock.mock.calls[3][1] as RequestInit).body)))
      .toEqual({ path: 'native_exe', confirm: true })

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(409, {
      error: 'confirmation required', code: 'confirmation_required',
    }))
    const moveConfirm = await strategiesApi.filesMove('stg_demo', { from: 'config.json', to: 'config2.json' })
      .catch((e: unknown) => e)
    expect(moveConfirm).toBeInstanceOf(ApiError)
    expect((moveConfirm as ApiError).status).toBe(409)
    expect((moveConfirm as ApiError).body?.code).toBe('confirmation_required')

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(403, {
      error: 'file forbidden', code: 'file_forbidden',
    }))
    const forbidden = await strategiesApi.filesDelete('stg_demo', { path: '', confirm: true })
      .catch((e: unknown) => e)
    expect(forbidden).toBeInstanceOf(ApiError)
    expect((forbidden as ApiError).status).toBe(403)
    expect((forbidden as ApiError).body?.code).toBe('file_forbidden')
  })
})

describe('strategiesApi · 工作区审计 / 回收站 / 恢复端点（#1316，契约 rest §2.14「策略文件工作区」）', () => {
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  it('filesTrash：GET /api/strategies/{id}/files/trash，id 正确编码，返回 items', async () => {
    const body = {
      items: [{
        id: 9,
        kind: 'trash',
        original_path: 'README.md',
        size: 512,
        sha256: 'b'.repeat(64),
        actor: 'admin',
        action: 'delete',
        created_at: 1700000000000,
        expires_at: 1700003600000,
        state: 'active',
      }],
    }
    const fetchMock = vi.fn(async (_url: string, _init?: RequestInit) => jsonResp(200, body))
    vi.stubGlobal('fetch', fetchMock)

    const resp = await strategiesApi.filesTrash('stg/a b')
    expect(fetchMock).toHaveBeenCalledTimes(1)
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategies/stg%2Fa%20b/files/trash')
    expect(resp).toEqual(body)
  })

  it('filesRestore：POST /files/restore JSON body（target 可选），返回 {ok, path}，错误保留 code', async () => {
    const fetchMock = vi.fn(async (_url: string, _init?: RequestInit) => jsonResp(200, {
      ok: true, path: 'README.md',
    }))
    vi.stubGlobal('fetch', fetchMock)

    const resp = await strategiesApi.filesRestore('stg/a b', { backup_id: 9 })
    expect(resp).toEqual({ ok: true, path: 'README.md' })
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategies/stg%2Fa%20b/files/restore')
    const init = fetchMock.mock.calls[0][1] as RequestInit
    expect(init.method).toBe('POST')
    expect(JSON.parse(String(init.body))).toEqual({ backup_id: 9 })
    expect(String(init.body)).not.toContain('target')
    expect((init.headers as Record<string, string>)['Content-Type']).toBe('application/json')

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(200, {
      ok: true, path: 'dir/a b.txt',
    }))
    const withTarget = await strategiesApi.filesRestore('stg_demo', {
      backup_id: 9,
      target: 'dir/a b.txt',
    })
    expect(withTarget).toEqual({ ok: true, path: 'dir/a b.txt' })
    expect(fetchMock.mock.calls[1][0]).toBe('/api/strategies/stg_demo/files/restore')
    expect(JSON.parse(String((fetchMock.mock.calls[1][1] as RequestInit).body)))
      .toEqual({ backup_id: 9, target: 'dir/a b.txt' })

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(409, {
      error: 'file exists', code: 'file_exists',
    }))
    const exists = await strategiesApi.filesRestore('stg_demo', { backup_id: 9 })
      .catch((e: unknown) => e)
    expect(exists).toBeInstanceOf(ApiError)
    expect((exists as ApiError).status).toBe(409)
    expect((exists as ApiError).body?.code).toBe('file_exists')

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(404, {
      error: 'file not found', code: 'file_not_found',
    }))
    const missing = await strategiesApi.filesRestore('stg_demo', { backup_id: 77 })
      .catch((e: unknown) => e)
    expect(missing).toBeInstanceOf(ApiError)
    expect((missing as ApiError).status).toBe(404)
    expect((missing as ApiError).body?.code).toBe('file_not_found')

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(409, {
      error: 'strategy read only', code: 'strategy_read_only',
    }))
    const readonly = await strategiesApi.filesRestore('stg_demo', { backup_id: 9 })
      .catch((e: unknown) => e)
    expect(readonly).toBeInstanceOf(ApiError)
    expect((readonly as ApiError).status).toBe(409)
    expect((readonly as ApiError).body?.code).toBe('strategy_read_only')
  })

  it('filesAudit：默认不带 query；before_id / limit 仅在提供时出现并正确编码；错误保留 code', async () => {
    const first = {
      items: [{
        id: 5,
        ts: 1700000000000,
        actor: 'admin',
        action: 'save',
        path: 'a.py',
        size: 12,
        sha256: null,
        result: 'ok',
      }],
      next_cursor: '5',
    }
    const fetchMock = vi.fn(async (_url: string, _init?: RequestInit) => jsonResp(200, first))
    vi.stubGlobal('fetch', fetchMock)

    const resp = await strategiesApi.filesAudit('stg/a b')
    expect(resp).toEqual(first)
    expect(fetchMock.mock.calls[0][0]).toBe('/api/strategies/stg%2Fa%20b/files/audit')

    await strategiesApi.filesAudit('stg_demo', { beforeId: 42, limit: 50 })
    const second = fetchMock.mock.calls[1][0]
    expect(second.startsWith('/api/strategies/stg_demo/files/audit?')).toBe(true)
    const secondQuery = parseQuery(second)
    expect(secondQuery.get('before_id')).toBe('42')
    expect(secondQuery.get('limit')).toBe('50')
    expect(secondQuery.getAll('before_id')).toHaveLength(1)
    expect(secondQuery.getAll('limit')).toHaveLength(1)

    await strategiesApi.filesAudit('stg_demo', { beforeId: '123' })
    const thirdQuery = parseQuery(fetchMock.mock.calls[2][0])
    expect(thirdQuery.get('before_id')).toBe('123')
    expect(thirdQuery.get('limit')).toBeNull()

    await strategiesApi.filesAudit('stg_demo', { beforeId: '', limit: 10 })
    const fourthQuery = parseQuery(fetchMock.mock.calls[3][0])
    expect(fourthQuery.get('before_id')).toBeNull()
    expect(fourthQuery.get('limit')).toBe('10')

    await strategiesApi.filesAudit('stg_demo', { limit: 500 })
    const fifthQuery = parseQuery(fetchMock.mock.calls[4][0])
    expect(fifthQuery.get('before_id')).toBeNull()
    expect(fifthQuery.get('limit')).toBe('500')

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(400, {
      error: 'bad request', code: 'invalid_body',
    }))
    const invalid = await strategiesApi.filesAudit('stg_demo', { beforeId: 'x' })
      .catch((e: unknown) => e)
    expect(invalid).toBeInstanceOf(ApiError)
    expect((invalid as ApiError).status).toBe(400)
    expect((invalid as ApiError).body?.code).toBe('invalid_body')

    vi.mocked(fetchMock).mockResolvedValueOnce(jsonResp(403, {
      error: 'admin required', code: 'admin_required',
    }))
    const forbidden = await strategiesApi.filesAudit('stg_demo')
      .catch((e: unknown) => e)
    expect(forbidden).toBeInstanceOf(ApiError)
    expect((forbidden as ApiError).status).toBe(403)
    expect((forbidden as ApiError).body?.code).toBe('admin_required')
  })
})
