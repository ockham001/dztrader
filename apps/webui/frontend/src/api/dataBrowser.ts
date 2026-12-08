import { api } from './client'
import type {
  DataBrowserRowsResponse,
  DataBrowserTablesResponse,
} from '@/types/dataBrowser'

/**
 * 行查询单页行数（契约 rest §2.11.3：默认 200，允许 1–1000）。
 *
 * 滚动条映射数据库行号后，一次「松手」只取一段（可视窗口 + 前后缓冲）：
 * 契约 rest §2.11.1 对 3 万行档的实测是毫秒级（`LIMIT/OFFSET` 不需要锚点索引），
 * 页大小按契约默认值即可。
 */
export const DATA_BROWSER_PAGE_SIZE = 200

/**
 * 数据浏览器端点（契约 rest §2.11）：两个 GET 端点对**所有已认证用户**可读，
 * 认证/401 处理走 `api/client.ts` 的统一封装（与其它 api/*.ts 同型，不另拼 fetch）。
 */
export const dataBrowserApi = {
  /**
   * 可浏览表注册表（契约 rest §2.11.2）：无请求参数。
   *
   * 本端点只读编译期声明、不打开行情库，因此**不降级**（响应没有 `available` 字段）。
   */
  tables: () => api.get<DataBrowserTablesResponse>('/api/data-browser/tables'),

  /**
   * 行查询（契约 rest §2.11.3）：`offset` 是**结果集行号**（滚动条直接映射 total），
   * `limit` 为单页行数；缺省 offset=0、limit=200。
   *
   * - `table` 进路径 → `encodeURIComponent`（表名来自后端注册表，前端不拼 SQL / 不硬编码）；
   * - 参数经 `URLSearchParams` 编码，`offset` / `limit` 恒带（契约给出默认值，显式更可诊断）。
   * - 降级是 **200 + `available:false`**（不是 5xx），调用方必须判断 `available`。
   */
  rows: (params: { table: string; offset?: number; limit?: number }) => {
    const query = new URLSearchParams()
    query.set('offset', String(params.offset ?? 0))
    query.set('limit', String(params.limit ?? DATA_BROWSER_PAGE_SIZE))
    return api.get<DataBrowserRowsResponse>(
      `/api/data-browser/tables/${encodeURIComponent(params.table)}/rows?${query.toString()}`,
    )
  },
}
