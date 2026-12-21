import { api } from './client'
import type {
  StrategyCreateBody, StrategyItem, StrategyPatchBody,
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
}
