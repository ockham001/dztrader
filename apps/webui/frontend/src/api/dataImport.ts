import { api } from './client'
import type {
  CancelImportBatchResponse,
  CommitImportBatchRequest,
  CommitImportBatchResponse,
  CreateImportBatchRequest,
  CreateImportBatchResponse,
  ImportBatchDetailResponse,
  ImportBatchListResponse,
} from '@/types/dataImport'

/**
 * 第三方数据导入端点（契约 rest §2.12.2–§2.12.5）。
 *
 * 认证 / 401 处理 / 超时走 `api/client.ts` 的统一封装（与其它 `api/*.ts` 同型）。
 * 权限分层由服务端兜底：创建 / 提交 / 取消**仅 admin**（403 `admin_required`），其中提交 /
 * 取消还要求是批次属主；批次列表只返回本人批次、详情仅属主可读——本页仍按 admin 门控的
 * 同一口径只对 admin 渲染，属主过滤由服务端完成。
 *
 * **属主语义由服务端落地**（契约 §2.12「批次属主与可见性」，#838）：列表只返回当前用户
 * 创建的批次，详情 / 提交 / 取消对非属主（含 CLI / 遗留无属主批次）一律 403
 * `batch_not_owned`。前端**不做属主过滤**（拿不到 `created_by`，服务端也不下发），只需
 * 按 code 展示「不是自己的批次」并停止重试。
 *
 * **失败语义比状态码重要**（契约 §2.12.4）：调用点必须按错误体 `code` 区分
 * 「确定失败 / 结果未确认 / 正在处理中」，不得把未确认当成功、不得自动重试写请求。
 * 本模块只负责发请求与解包，文案与重试策略留在向导组件（`composables/importWizard.ts`）。
 */
export const dataImportApi = {
  /** 创建批次并触发取数（202：只表示批次已创建、取数在跑，不是导入完成） */
  createBatch: (body: CreateImportBatchRequest) =>
    api.post<CreateImportBatchResponse>('/api/data-import/batches', body),

  /**
   * 最近批次列表（按 batch_id 倒序；`limit` 默认 20、上限 100）。
   *
   * 用途是**刷新后恢复在途批次**（契约 §2.12.3）：页面重新打开时据此判断是否已有
   * fetching / ready / committing 的批次，而不是让用户重开一个。响应已按属主过滤
   * （#838）——只含当前用户自己的批次，前端直接使用、不再自行筛选。
   */
  listBatches: (limit = 20) =>
    api.get<ImportBatchListResponse>(`/api/data-import/batches?limit=${limit}`),

  /**
   * 批次详情 + 预览（`ready` 才带 `preview`；每次读取都会重算预览与 market_version）。
   * 仅属主可读：非属主 403 `batch_not_owned`（契约 §2.12.3），不得重试。
   */
  getBatch: (batchId: number) =>
    api.get<ImportBatchDetailResponse>(`/api/data-import/batches/${batchId}`),

  /**
   * 提交（仅 admin）：`market_version` 必须取自已看过的预览。
   *
   * `409 preview_stale` 的恢复路径是**重新拉详情**（拿到新令牌）→ 用户确认 → 再提交；
   * 不得自动重试提交（契约 §2.12.4）。
   */
  commitBatch: (batchId: number, body: CommitImportBatchRequest) =>
    api.post<CommitImportBatchResponse>(`/api/data-import/batches/${batchId}/commit`, body),

  /** 取消（仅 admin）：只删该批次的暂存行，**合约表一行不动**（契约 §2.12.5） */
  cancelBatch: (batchId: number) =>
    api.post<CancelImportBatchResponse>(`/api/data-import/batches/${batchId}/cancel`),
}
