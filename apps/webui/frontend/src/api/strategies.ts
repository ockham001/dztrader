import { api } from './client'
import type {
  StrategyConfigSaveBody, StrategyConfigSaveResponse, StrategyConsoleConfig, StrategyCreateBody,
  StrategyFileKind, StrategyFileResponse, StrategyItem, StrategyConsoleInputBody,
  StrategyConsoleIoResponse,
  StrategyLogContentResponse, StrategyLogsResponse, StrategyPatchBody,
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
// - POST   /api/strategies/{id}/console/input                          admin：向 Running 策略发输入（#1013）
// - GET    /api/strategy-console/config          任意已认证：读取保留配置镜像（未就绪 503）
// - PUT    /api/strategy-console/config          admin：全量四字段设置；生效信号 = WS strategy_console_config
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
