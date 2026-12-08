import { api } from './client'
import type {
  DataBrowserDeleteResponse,
  DataBrowserRowKey,
  DataBrowserRowsQuery,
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
 * 删除请求的超时（#700 / 契约 rest §2.11.4 + §2.11.5）：默认 10 s **不够**。
 *
 * 删除是 `market.db` 的唯一写路径，服务端写连接使用 15 s 写档 `sqlite3_busy_timeout`
 * （ADR 0073 决策 2 的写者档）——等锁上限就有 15 s，客户端必须给到它之上，
 * 否则会在服务端还没结论时先判超时，把「可能已提交」误报成网络故障。
 *
 * 20 s = 15 s 写锁上限 + 事务与响应余量。
 */
export const DATA_BROWSER_DELETE_TIMEOUT_MS = 20_000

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
   * 行查询（契约 rest §2.11.3）：`offset` 是**结果集行号**（过滤与排序之后），
   * `limit` 为单页行数；缺省 offset=0、limit=200。
   *
   * #699 服务端过滤/排序的 wire 形态：
   * - `sort` = 列名；给出 `sort` 时恒带 `dir`（缺省按契约默认 `asc` 显式发送，
   *   便于抓包诊断，不依赖后端缺省推断）；缺省 `sort` = 后端业务键升序；
   * - `filters` = `JSON.stringify([{column, op, value}, ...])`，由 `URLSearchParams`
   *   自动 URL 编码；缺省或空数组 = 无过滤（**不发**该参数）。
   *
   * - `table` 进路径 → `encodeURIComponent`（表名来自后端注册表，前端不拼 SQL / 不硬编码）；
   * - 参数经 `URLSearchParams` 编码，`offset` / `limit` 恒带（契约给出默认值，显式更可诊断）。
   * - 降级是 **200 + `available:false`**（不是 5xx），调用方必须判断 `available`。
   */
  rows: (params: DataBrowserRowsQuery) => {
    const query = new URLSearchParams()
    query.set('offset', String(params.offset ?? 0))
    query.set('limit', String(params.limit ?? DATA_BROWSER_PAGE_SIZE))
    if (params.sort) {
      query.set('sort', params.sort)
      // dir 仅在给出 sort 时生效（契约 rest §2.11.3）：无 sort 时不发，避免误导抓包
      query.set('dir', params.dir ?? 'asc')
    }
    if (params.filters && params.filters.length > 0) {
      query.set('filters', JSON.stringify(params.filters))
    }
    return api.get<DataBrowserRowsResponse>(
      `/api/data-browser/tables/${encodeURIComponent(params.table)}/rows?${query.toString()}`,
    )
  },

  /**
   * 批量删除行（契约 rest §2.11.4 / #700）：**仅 admin**。
   *
   * - 用 POST 动作端点（不是 `DELETE` + body）：行标识集合放 JSON body，避免 DELETE
   *   请求体在代理 / 客户端被丢弃；批量一次请求，不逐行发（逐行会变成 N 次写锁）。
   * - `rows` 每个元素**必须且只能**含该表业务键列（`columns[].primary_key`），
   *   由 store 从行元数据组装——前端不拼 SQL 条件。
   * - 单次上限 1000 行（超限 → 400 `too_many_rows`，前端按 code 提示分批、不重试）。
   * - 失败一律是**真错误**（4xx/5xx + `code`），不是 `{available:false}` 降级体：
   *   调用方必须按 `code` 展示文案、不得静默吞掉、不得自动重试。
   * - 超时按「结果未确认」处理（{@link DATA_BROWSER_DELETE_TIMEOUT_MS}）。
   */
  rowsDelete: (table: string, rows: DataBrowserRowKey[]) => api.post<DataBrowserDeleteResponse>(
    `/api/data-browser/tables/${encodeURIComponent(table)}/rows/delete`,
    { rows },
    { timeoutMs: DATA_BROWSER_DELETE_TIMEOUT_MS },
  ),
}
