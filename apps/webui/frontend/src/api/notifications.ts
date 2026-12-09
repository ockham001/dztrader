import { api } from './client'
import type { NotifyUiPayload } from '@/types/mirror'

/**
 * UI 通知历史（契约 rest §2.6，契约 notify-ui）。
 *
 * 后端返回 `{notifications: [...]}`，条目形状与 WS `notify_ui` 增量**同形**
 * （`source`/`level`/`message`/`timestamp`/`popup`/`count`，可选 `account_id`），且已按契约去重规则折叠
 * （ADR 0060 决策 4）——前端直接并入消息中心，不重复折叠。
 *
 * 类型用 `NotifyUiPayload`（`types/generated.ts`，schema 单源）而不是
 * `Record<string, unknown>`：契约明写 REST 与 WS 增量**同形**，用裸 Record 会让字段名/可选性
 * 在两处各说一套，且把防御式解析的责任推给 store（#539 M7 / checklist A7）。
 */
export const notificationsApi = {
  /** 拉最近通知（dzweb 环形缓存，条数由 webui.json 的 notify.cache_size 决定） */
  list: async (): Promise<NotifyUiPayload[]> => {
    const res = await api.get<{ notifications?: NotifyUiPayload[] }>('/api/notifications')
    return res.notifications ?? []
  },
}
