import { api, requestBlob } from './client'
import type {
  StrategyConfigSaveBody, StrategyConfigSaveResponse, StrategyConsoleConfig, StrategyCreateBody,
  StrategyFileKind, StrategyFileResponse, StrategyFileStatResponse, StrategyItem,
  StrategyConsoleInputBody, StrategyConsoleIoResponse,
  StrategyLogContentResponse, StrategyLogsResponse, StrategyPatchBody,
  StrategyPathBrowseResponse,
  StrategyWorkspaceContentResponse, StrategyWorkspaceListResponse,
  StrategyWorkspaceAuditResponse,
  StrategyWorkspaceCreateBody, StrategyWorkspaceCreateResponse,
  StrategyWorkspaceDeleteBody, StrategyWorkspaceDeleteResponse,
  StrategyWorkspaceRenameBody, StrategyWorkspaceRenameResponse,
  StrategyWorkspaceRestoreBody, StrategyWorkspaceRestoreResponse,
  StrategyWorkspaceSaveBody, StrategyWorkspaceSaveResponse,
  StrategyWorkspaceStatResponse, StrategyWorkspaceUploadResponse,
  StrategyWorkspaceTrashResponse,
} from '@/types/api'

export interface StrategyListResponse {
  items: StrategyItem[]
}

export interface StrategyCreateResponse {
  request_id: number
}

export interface StrategyPatchResponse {
  ok: true
}

export interface StrategyControlResponse {
  ok: true
}

export interface StrategyFilesQuery {
  /** 根相对 POSIX 路径；缺省 / 空串 = 根目录 */
  path?: string
  showHidden?: boolean
}

export interface StrategyFilesContentQuery {
  path: string
  offset?: number
  limit?: number
  /** 日志尾部字节数（1..1048576，按行对齐）；仅日志文件使用 */
  tail?: number
}

function strategyFilesQuery(
  params: Record<string, string | number | boolean | undefined>,
): string {
  const search = new URLSearchParams()
  for (const [key, value] of Object.entries(params)) {
    if (value === undefined) continue
    search.set(key, String(value))
  }
  const query = search.toString()
  return query ? `?${query}` : ''
}

// 策略管理 REST 端点（契约 rest §2.14）：
// - GET    /api/strategies         任意已认证：全部已注册策略（含 enabled=false），按 name 升序
// - POST   /api/strategies         admin：202 {request_id}，结果经 WS strategy_register_result
// - PATCH  /api/strategies/{id}    admin：200 {ok:true} 只表示已写事件通道，生效以 WS process_config 全量为准
// - POST   /api/strategies/{id}/start、POST .../stop、DELETE /api/strategies/{id}
//          admin：200 {ok:true} 只表示已写事件通道，生效以 WS process_config / process_status 镜像为准
// - GET    /api/strategies/path-browse?path=<绝对路径>                 admin：只读路径浏览（#1379）
// - GET    /api/strategies/{id}/file?kind=entry_source|config|readme    admin：只读查看登记文件
// - GET    /api/strategies/{id}/file/stat?kind=、/file/download?kind=      admin：旧快捷入口映射（#1313）
// - GET    /api/strategies/{id}/files?path=&show_hidden=、/files/stat?path=、
//          /files/content?path=、/files/download?path=                     admin：策略文件工作区（#1313）
// - PUT    /api/strategies/{id}/files/content                           admin：保存已有文本（#1314）
// - POST   /api/strategies/{id}/files/upload?path=&confirm=0|1            admin：原始字节上传（#1315）
// - POST   /api/strategies/{id}/files/create、/files/rename、/files/delete admin：新建 / 同目录重命名 / 删除（#1315/#1380）
// - GET    /api/strategies/{id}/files/trash                                admin：回收站 / 版本快照列表（#1316）
// - POST   /api/strategies/{id}/files/restore                              admin：从备份恢复（#1316）
// - GET    /api/strategies/{id}/files/audit?before_id=&limit=              admin：操作记录游标分页（#1316）
// - GET    /api/strategies/{id}/logs/download?name=                        admin：日志完整文件下载（#1313）
// - PUT    /api/strategies/{id}/config                                 admin：内容 + etag 保存（#1009）
// - GET    /api/strategies/{id}/logs                                   admin：列出 logs_dir 下 *.log
// - GET    /api/strategies/{id}/logs/content?name=<file>               admin：读取指定 *.log 内容
// - POST   /api/strategies/{id}/console/input                          admin：向 Running 策略发输入（#1013）
// - GET    /api/strategy-console/config          任意已认证：读取保留配置镜像（未就绪 503）
// - PUT    /api/strategy-console/config          admin：全量四字段设置；生效信号 = WS strategy_console_config
export const strategiesApi = {
  list: async (): Promise<StrategyItem[]> => {
    const resp = await api.get<StrategyListResponse>('/api/strategies')
    return Array.isArray(resp?.items) ? resp.items : []
  },
  /**
   * 只读路径浏览（#1379，契约 rest §2.14「路径浏览」/ ADR 0102；仅 admin）：
   * GET /api/strategies/path-browse?path=<绝对路径>；path 缺省 / 空串不带 query
   * （服务端视为默认起点：POSIX `/`，Windows 返回盘符列表）；path 原样编码（含 /、\、空格）。
   */
  pathBrowse: (path?: string) => {
    const query = path === undefined || path === ''
      ? ''
      : `?${new URLSearchParams({ path }).toString()}`
    return api.get<StrategyPathBrowseResponse>(`/api/strategies/path-browse${query}`)
  },
  create: (body: StrategyCreateBody) =>
    api.post<StrategyCreateResponse>('/api/strategies', body),
  patch: (id: string, patch: StrategyPatchBody) =>
    api.patch<StrategyPatchResponse>(`/api/strategies/${encodeURIComponent(id)}`, patch),
  start: (id: string) =>
    api.post<StrategyControlResponse>(`/api/strategies/${encodeURIComponent(id)}/start`),
  stop: (id: string) =>
    api.post<StrategyControlResponse>(`/api/strategies/${encodeURIComponent(id)}/stop`),
  remove: (id: string) =>
    api.del<StrategyControlResponse>(`/api/strategies/${encodeURIComponent(id)}`),
  file: (id: string, kind: StrategyFileKind) =>
    api.get<StrategyFileResponse>(
      `/api/strategies/${encodeURIComponent(id)}/file?kind=${encodeURIComponent(kind)}`,
    ),
  /** 旧快捷入口：登记文件元数据（形状同工作区 stat；文本带 etag / encoding / line_ending） */
  fileStat: (id: string, kind: StrategyFileKind) =>
    api.get<StrategyFileStatResponse>(
      `/api/strategies/${encodeURIComponent(id)}/file/stat?kind=${encodeURIComponent(kind)}`,
    ),
  /** 旧快捷入口：登记文件原始字节下载（admin；失败按 ApiError，如 file_forbidden） */
  fileDownload: (id: string, kind: StrategyFileKind) =>
    requestBlob(
      `/api/strategies/${encodeURIComponent(id)}/file/download?kind=${encodeURIComponent(kind)}`,
    ),
  /** 策略文件工作区：列目录（缺省根；隐藏文件默认不列） */
  files: (
    id: string,
    opts?: StrategyFilesQuery,
  ) => {
    const query = strategyFilesQuery({
      path: opts?.path ?? '',
      show_hidden: opts?.showHidden ? '1' : '0',
    })
    return api.get<StrategyWorkspaceListResponse>(
      `/api/strategies/${encodeURIComponent(id)}/files${query}`,
    )
  },
  /** 策略文件工作区：单个文件 / 目录元数据（文本带 etag / encoding / line_ending） */
  filesStat: (id: string, path: string) =>
    api.get<StrategyWorkspaceStatResponse>(
      `/api/strategies/${encodeURIComponent(id)}/files/stat${strategyFilesQuery({ path })}`,
    ),
  /** 策略文件工作区：读取文本内容（日志尾部 / 分段 / 其它文本 ≤1 MiB） */
  filesContent: (id: string, opts: StrategyFilesContentQuery) =>
    api.get<StrategyWorkspaceContentResponse>(
      `/api/strategies/${encodeURIComponent(id)}/files/content${strategyFilesQuery({
        path: opts.path,
        offset: opts.offset,
        limit: opts.limit,
        tail: opts.tail,
      })}`,
    ),
  /** 策略文件工作区：原始字节流式下载（admin；失败按 ApiError，如 range_not_satisfiable） */
  filesDownload: (id: string, path: string) =>
    requestBlob(
      `/api/strategies/${encodeURIComponent(id)}/files/download${strategyFilesQuery({ path })}`,
    ),
  /**
   * 策略文件工作区：保存已有文本文件（#1314，契约 rest §2.14「策略文件工作区」）：
   * body `{path, content, etag}`（可选 `confirm`）→ 200 `{ok:true, etag}`；
   * 配置目标复用配置保存规则与错误码（409 etag_mismatch 等）。
   */
  filesSaveContent: (id: string, body: StrategyWorkspaceSaveBody) =>
    api.put<StrategyWorkspaceSaveResponse>(
      `/api/strategies/${encodeURIComponent(id)}/files/content`, body,
    ),
  /**
   * 策略文件工作区：原始字节上传（#1315，契约 rest §2.14「策略文件工作区」）：
   * POST `/files/upload?path=&confirm=0|1`，body 为原始字节（Blob / ArrayBuffer / Uint8Array，
   * 不经 JSON / base64），Content-Type `application/octet-stream`；响应仍按 JSON 解析。
   * 新目标 201 `{ok,replaced:false,etag?}`；替换 200 `{ok,replaced:true,etag?}`。
   */
  filesUpload: (
    id: string,
    path: string,
    body: Blob | ArrayBuffer | Uint8Array,
    confirm?: boolean,
  ) => api.postRaw<StrategyWorkspaceUploadResponse>(
    `/api/strategies/${encodeURIComponent(id)}/files/upload${strategyFilesQuery({
      path,
      confirm: confirm === true ? '1' : '0',
    })}`,
    body,
  ),
  /** 策略文件工作区：新建空文件 / 目录（#1315；两态皆可；目标已存在 409 file_exists） */
  filesCreate: (id: string, body: StrategyWorkspaceCreateBody) =>
    api.post<StrategyWorkspaceCreateResponse>(
      `/api/strategies/${encodeURIComponent(id)}/files/create`, body,
    ),
  /** 策略文件工作区：同目录重命名（#1380；只改文件名 `name`，受保护路径需 confirm:true） */
  filesRename: (id: string, body: StrategyWorkspaceRenameBody) =>
    api.post<StrategyWorkspaceRenameResponse>(
      `/api/strategies/${encodeURIComponent(id)}/files/rename`, body,
    ),
  /** 策略文件工作区：删除（#1315；受保护 / 破坏性操作需 confirm:true） */
  filesDelete: (id: string, body: StrategyWorkspaceDeleteBody) =>
    api.post<StrategyWorkspaceDeleteResponse>(
      `/api/strategies/${encodeURIComponent(id)}/files/delete`, body,
    ),
  /** 策略文件工作区：回收站 / 版本快照条目（#1316，按 id 倒序） */
  filesTrash: (id: string) =>
    api.get<StrategyWorkspaceTrashResponse>(
      `/api/strategies/${encodeURIComponent(id)}/files/trash`,
    ),
  /**
   * 策略文件工作区：从版本快照 / 回收站恢复（#1316，admin；仅可写态）：
   * body `{backup_id, target?}`，`target` 省略 / 空 = 恢复原路径；目标已存在 409 `file_exists`。
   * 200 `{ok:true, path}`。
   */
  filesRestore: (id: string, body: StrategyWorkspaceRestoreBody) =>
    api.post<StrategyWorkspaceRestoreResponse>(
      `/api/strategies/${encodeURIComponent(id)}/files/restore`, body,
    ),
  /**
   * 策略文件工作区：操作记录（#1316，契约 rest §2.14「策略文件工作区」）：
   * 游标分页（`before_id` 为上一页 `next_cursor`），`limit` 缺省由服务端定（200，1–500）；
   * 只在提供时发送 `before_id` / `limit`，空串 `beforeId` 视为未提供。
   */
  filesAudit: (
    id: string,
    opts?: { beforeId?: number | string; limit?: number },
  ) => {
    const beforeId = opts?.beforeId === undefined || opts.beforeId === ''
      ? undefined
      : opts.beforeId
    return api.get<StrategyWorkspaceAuditResponse>(
      `/api/strategies/${encodeURIComponent(id)}/files/audit${strategyFilesQuery({
        before_id: beforeId,
        limit: opts?.limit,
      })}`,
    )
  },
  saveConfig: (id: string, body: StrategyConfigSaveBody) =>
    api.put<StrategyConfigSaveResponse>(
      `/api/strategies/${encodeURIComponent(id)}/config`, body,
    ),
  logs: (id: string) =>
    api.get<StrategyLogsResponse>(`/api/strategies/${encodeURIComponent(id)}/logs`),
  logContent: (id: string, name: string) =>
    api.get<StrategyLogContentResponse>(
      `/api/strategies/${encodeURIComponent(id)}/logs/content?name=${encodeURIComponent(name)}`,
    ),
  /** 日志完整文件下载（admin；失败按 ApiError，如 log_not_found / file_forbidden） */
  logsDownload: (id: string, name: string) =>
    requestBlob(
      `/api/strategies/${encodeURIComponent(id)}/logs/download?name=${encodeURIComponent(name)}`,
    ),
  /**
   * 策略控制台保留配置（#1011，契约 rest §2.14「策略控制台保留配置」）：
   * - GET /api/strategy-console/config：任意已认证，读取镜像全量四字段对象；
   *   镜像未就绪时后端回 503 `{"error":"strategy console config not available"}`（无 code）；
   * - PUT /api/strategy-console/config：admin，全量四字段对象；200 `{"ok":true}` 仅表示已写
   *   事件通道，生效信号 = WS `strategy_console_config`（契约 webui-ws §2.2）。
   */
  consoleConfig: () =>
    api.get<StrategyConsoleConfig>('/api/strategy-console/config'),
  updateConsoleConfig: (body: StrategyConsoleConfig) =>
    api.put<StrategyControlResponse>('/api/strategy-console/config', body),
  /**
   * 策略控制台历史（#1010，契约 rest §2.14「控制台历史」）：
   * 游标分页（`before_id` 为上一页 `next_cursor`），`limit` 默认 200（允许 1–1000）。
   */
  consoleIo: (
    id: string,
    opts?: { beforeId?: string | number; limit?: number },
  ): Promise<StrategyConsoleIoResponse> => {
    const params = new URLSearchParams()
    if (opts?.beforeId !== undefined && opts.beforeId !== '') {
      params.set('before_id', String(opts.beforeId))
    }
    if (opts?.limit !== undefined) {
      params.set('limit', String(opts.limit))
    }
    const query = params.toString()
    const suffix = query ? `?${query}` : ''
    return api.get<StrategyConsoleIoResponse>(
      `/api/strategies/${encodeURIComponent(id)}/console/io${suffix}`,
    )
  },
  /**
   * 策略控制台输入（#1013，契约 rest §2.14「控制台输入」）：
   * admin，body `{content}` 原样发送；200 `{"ok":true}` 仅表示已写事件通道并触发回显，
   * 回显走 WS `strategy_output`（`direction:"in"`，仅订阅连接）；仅 `state=Running` 受理，
   * 否则 409 `strategy_not_running`；超单页上限 400 `input_too_long`（不截断）。
   */
  consoleInput: (id: string, content: string) => {
    const body: StrategyConsoleInputBody = { content }
    return api.post<StrategyControlResponse>(
      `/api/strategies/${encodeURIComponent(id)}/console/input`, body,
    )
  },
}
