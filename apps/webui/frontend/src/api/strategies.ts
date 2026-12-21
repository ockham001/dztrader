import { api } from './client'
import type {
  StrategyConfigSaveBody, StrategyConfigSaveResponse, StrategyCreateBody, StrategyFileKind,
  StrategyFileResponse, StrategyItem, StrategyConsoleIoResponse, StrategyLogContentResponse,
  StrategyLogsResponse, StrategyPatchBody,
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

// 策略管理 REST 端点（契约 rest §2.14）：
// - GET    /api/strategies         任意已认证：全部已注册策略（含 enabled=false），按 name 升序
// - POST   /api/strategies         admin：202 {request_id}，结果经 WS strategy_register_result
// - PATCH  /api/strategies/{id}    admin：200 {ok:true} 只表示已写事件通道，生效以 WS process_config 全量为准
// - POST   /api/strategies/{id}/start、POST .../stop、DELETE /api/strategies/{id}
//          admin：200 {ok:true} 只表示已写事件通道，生效以 WS process_config / process_status 镜像为准
// - GET    /api/strategies/{id}/file?kind=entry_source|config|readme    admin：只读查看登记文件
// - PUT    /api/strategies/{id}/config                                 admin：内容 + etag 保存（#1009）
// - GET    /api/strategies/{id}/logs                                   admin：列出 logs_dir 下 *.log
// - GET    /api/strategies/{id}/logs/content?name=<file>               admin：读取指定 *.log 内容
export const strategiesApi = {
  list: async (): Promise<StrategyItem[]> => {
    const resp = await api.get<StrategyListResponse>('/api/strategies')
    return Array.isArray(resp?.items) ? resp.items : []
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
}
