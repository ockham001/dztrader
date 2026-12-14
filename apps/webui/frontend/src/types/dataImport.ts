// 第三方数据导入（导入向导）的 wire 类型（契约 rest §2.12.2–§2.12.5）。
//
// 纯 wire 形态，与契约逐字段一致；UI 草稿（勾选状态、日期输入框内容）留在组件层，
// 不进类型。三条契约约束由这里固化，组件与测试都不得另立口径：
// - `scope` 必须**显式二选一**（`latest` 全历史含已退市 / `trading_day` 指定交易日），
//   两个语义不得共用一个默认参数（契约 §2.12.2）；
// - `preview.market_version` 是提交时必须**原样带回**的不透明令牌（§2.12.3/§2.12.4）；
// - 提交的三种失败语义（确定失败 / 结果未确认 / 正在处理中）由错误 `code` 区分，
//   不得把「结果未确认」当成功（§2.12.4）。

/** 批次状态机（契约 rest §2.12.3；与 `marketstore/import_batch_state.h` 同一取值域） */
export type ImportBatchStatus =
  | 'fetching'
  | 'ready'
  | 'committing'
  | 'committed'
  | 'discarded'
  | 'abandoned'
  | 'failed'

/**
 * 范围（契约 rest §2.12.2）：**必须显式二选一**。
 *
 * - `latest` = 最新截面：提供商全部历史合约（**含已退市**）；
 * - `trading_day` = 指定交易日存活的合约集合。
 *
 * 两个语义在界面上用两套不同控件表达（单选卡 + 日期框），不得退化成同一个输入框。
 */
export type ImportScope =
  | { kind: 'latest' }
  | { kind: 'trading_day'; date: string }

/** `POST /api/data-import/batches` 请求体（仅 admin；契约 rest §2.12.2） */
export interface CreateImportBatchRequest {
  /** 提供商 id（v1 只有 `gm`） */
  provider: string
  /** 品类（必须属于 providers[].product_classes） */
  product_classes: string[]
  /** 交易所（必须属于 providers[].exchanges） */
  exchanges: string[]
  /** 范围（显式二选一） */
  scope: ImportScope
  /** 模式 token：`fill_gaps`（补缺）/ `overwrite`（覆盖） */
  mode: string
}

/** `POST /api/data-import/batches` 成功响应（202：批次已创建、取数在跑） */
export interface CreateImportBatchResponse {
  batch_id: number
  status: ImportBatchStatus
  created_at: string
  /** 轮询间隔（契约 §2.12.2：前端按它轮询详情，不乱猜间隔） */
  poll_after_ms: number
}

/** 四个计数（预览与提交 summary 同形；契约 rest §2.12.3/§2.12.4） */
export interface ImportSummaryCounts {
  /** 将新增的行数 */
  insert: number
  /** 可补（补缺模式：有字段可填的已存在行；覆盖模式：值将发生替换的已存在行） */
  fill: number
  /** 无变化的行数 */
  unchanged: number
  /** 被拒绝的行数 */
  reject: number
}

/** `preview.fill_fields`：按列聚合的可补行数（契约 §2.12.3） */
export interface ImportFillField {
  /** 合约表列名（DB 字段名，前端原样展示以便与 DB Browser 对照） */
  column: string
  rows: number
}

/** `preview.reject_reasons`：拒绝原因分类（code 为固定词表，见契约 §2.12.3） */
export interface ImportRejectReason {
  code: string
  /** 可选：指明是哪个字段（如 `contract_size`） */
  field?: string
  rows: number
}

/** `preview.rejects`：拒绝明细（服务端只回前 100 条，超出看分类计数） */
export interface ImportRejectSample {
  instrument_id: string
  reason: string
}

/** 批次详情里的预览（只在 `ready` 时出现；契约 rest §2.12.3） */
export interface ImportPreview extends ImportSummaryCounts {
  fill_fields: ImportFillField[]
  reject_reasons: ImportRejectReason[]
  rejects: ImportRejectSample[]
  /** 库版本令牌（不透明）：提交时原样带回（§2.12.4） */
  market_version: string
  computed_at: string
}

/**
 * 失败分类（`batch.failure`；契约 rest §2.12.3）。
 *
 * `code` 是机器码（fetch 侧 7 类 + commit 侧 2 类，取值域见
 * `marketstore/import_batch_state.h`）；前端按 code 给**可操作**文案，不回显英文原文。
 */
export interface ImportBatchFailure {
  code: string
  /** 服务端附加的诊断文本（英文；仅作后备展示，不参与分支） */
  message?: string
  /**
   * 取数子进程给出的「同一请求稍后可重试」诊断标记（后端按上游错误分类填，例如
   * `rate_limited`、部分 `provider_error`）。**前端不拿它做分支判据**——可操作建议由
   * `composables/importWizard.ts` 按 `code` 单点映射，避免同一事实两处定义。
   */
  retryable?: boolean
}

/**
 * 映射期跳过统计（契约 rest §2.12.3 `batch.skipped`；#857）。
 *
 * 键是**独立固定词表**（`unsupported_exchange` / `virtual_contract` /
 * `unsupported_product_class` / `missing_instrument_id` / `option_type_unresolved`），值与
 * `preview.reject` 不共用词表、不合并成一个数字。**键缺省 = 无跳过**（REST 省略该键，
 * 不写 `{}` / `null`）——本类型用可选字段表达同一口径。
 */
export type ImportSkipCounts = Record<string, number>

/** 批次头（契约 rest §2.12.3 `batch` 对象；`summary` / `failure` 无值为 null） */
export interface ImportBatchHeader {
  batch_id: number
  provider: string
  status: ImportBatchStatus
  mode: string
  /** 创建时的请求参数原样回显（字段缺失 = 该字段没有值） */
  request: {
    product_classes?: string[]
    exchanges?: string[]
    scope?: ImportScope
  }
  created_at: string
  updated_at: string
  /** 只对 committed 给出四个终态计数 */
  summary: ImportSummaryCounts | null
  failure: ImportBatchFailure | null
  /** 映射期跳过统计；**缺少该键 = 没有跳过**（契约 §2.12.3 的省略规则） */
  skipped?: ImportSkipCounts
}

/** `GET /api/data-import/batches/{id}` 响应（已认证；`preview` 只在 ready 出现） */
export interface ImportBatchDetailResponse {
  batch: ImportBatchHeader
  preview?: ImportPreview
}

/** `GET /api/data-import/batches` 列表项（契约 §2.12.3：只含列表需要的六字段） */
export interface ImportBatchListItem {
  batch_id: number
  provider: string
  status: ImportBatchStatus
  mode: string
  created_at: string
  updated_at: string
}

/** `GET /api/data-import/batches` 响应（已认证；按 batch_id 倒序） */
export interface ImportBatchListResponse {
  batches: ImportBatchListItem[]
}

/** `POST /api/data-import/batches/{id}/commit` 请求体（契约 §2.12.4：market_version 必填） */
export interface CommitImportBatchRequest {
  market_version: string
}

/** `POST /api/data-import/batches/{id}/commit` 成功响应（200；契约 §2.12.4） */
export interface CommitImportBatchResponse {
  batch_id: number
  status: 'committed'
  summary: ImportSummaryCounts | null
  committed_at: string | null
}

/** `POST /api/data-import/batches/{id}/cancel` 成功响应（200；契约 §2.12.5） */
export interface CancelImportBatchResponse {
  batch_id: number
  status: 'discarded'
  /** 实际清理的暂存行数 */
  discarded_rows: number
}
