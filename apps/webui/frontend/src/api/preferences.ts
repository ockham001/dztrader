import { api } from './client'
import type { UserPreferenceView } from '@/types/preferences'

/**
 * 用户偏好端点（契约 rest §2.13）：读写**当前认证用户**的某个已登记偏好键。
 *
 * 路径里没有用户标识：服务端一律以 JWT 主体为键，因此不存在「读别人偏好」的路径；
 * 未认证由全局 JWT advice 拦成 401。`{key}` 由服务端登记（当前只有 `table-column-state`），
 * 前端不推导可用键清单，也不拼裸路径（进路径前 `encodeURIComponent`）。
 *
 * - GET：不存在也是 200（`value=null`），不是 404；
 * - PUT：body 是该偏好值的**合并补丁**（RFC 7386 语义：对象递归合并、数组整体替换、
 *   `null` 删除），响应是合并后的完整回读投影；`version` 由服务端决定，请求不得携带。
 *
 * 认证 / 401 处理走 `api/client.ts` 的统一封装（与其它 api/*.ts 同型，不另拼 fetch）。
 * 失败是**真错误**（400 `invalid_preference_key` / 500 `preference_store_failed`），
 * 调用方按 `code` 分类处理；本端点不做降级体。
 */
export const userPreferencesApi = {
  /** 读取当前用户某个已登记偏好键（不存在时 `value=null`） */
  get: (key: string) => api.get<UserPreferenceView>(
    `/api/user/preferences/${encodeURIComponent(key)}`,
  ),

  /** 以合并补丁写入当前用户某个已登记偏好键，返回合并后的完整回读投影 */
  put: (key: string, patch: Record<string, unknown>) => api.put<UserPreferenceView>(
    `/api/user/preferences/${encodeURIComponent(key)}`,
    patch,
  ),
}
