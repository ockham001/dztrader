// 数据浏览器类型（契约 rest §2.11）：表注册表 / 列元数据 / 行查询信封 / 过滤与排序。
//
// 表清单与列元数据**全部来自后端注册表**（`GET /api/data-browser/tables`），前端零硬编码
// 表名与列清单——新增可浏览表 = 后端注册表加一条，本页不改。行查询 `available:false` 是
// 降级（行情库不可用），与 `available:true,total=0`（表为空）是两个不同事实，类型上用
// 判别联合强制区分。
//
// #699 增补过滤与排序（契约 rest §2.11.3）：`sort`/`dir` 是服务端排序，`filters` 是
// **URL 编码的 JSON 数组**（多列 AND，同列最多一个条件）。这里定义的是 **wire 形态**
// （与后端契约逐字段一致），UI 的输入态（草稿/下拉标签）留在视图层，不进 wire 类型。

/** 列声明类型（契约 rest §2.11.2：`text` / `integer` / `real`） */
export type DataBrowserColumnType = 'text' | 'integer' | 'real'

/**
 * 日期列格式声明（契约 rest §2.11.2 / §4）：`date` = 值 `YYYY-MM-DD`；
 * `datetime` = 值 UTC ISO8601 `YYYY-MM-DDTHH:MM:SSZ`；缺省 = 普通列（无日期语义）。
 *
 * 前端**按此字段**决定过滤行是否渲染日期起止控件，不得按列名 / 表名硬编码日期列。
 */
export type DataBrowserDateFormat = 'date' | 'datetime'

/** 列元数据（顺序 = `dbschema::TableSchema` 声明序，前端不得过滤或重排） */
export interface DataBrowserColumn {
  /** 列名（与 DB Browser 可见列一致，含平台内部列） */
  name: string
  /** 列声明类型；用于数值列右对齐等展示细节 */
  type: DataBrowserColumnType
  /** 可选：日期列格式声明（`date` / `datetime`）；缺省 = 普通列 */
  format?: DataBrowserDateFormat
  /** 是否主键列（`business_key_columns()`；删除的行标识由它推导，本票只展示标记） */
  primary_key: boolean
  /** 是否 `NOT NULL`（仅供前端提示，不参与请求构造） */
  not_null: boolean
}

/** 可浏览表注册项（契约 rest §2.11.2） */
export interface DataBrowserTable {
  /** 真实表名（与 DB Browser 对照用） */
  name: string
  /** 中文标签（下拉选项文案） */
  label: string
  /** 该表是否允许删除行（删除端点的权威判据；本票无删除 UI） */
  deletable: boolean
  /** 可选：表为空时展示给用户的说明；缺省时前端显示通用空态 */
  empty_hint?: string
  /** 列元数据，顺序即渲染顺序 */
  columns: DataBrowserColumn[]
}

/** `GET /api/data-browser/tables` 响应（只读编译期声明、不打开行情库，因此不降级） */
export interface DataBrowserTablesResponse {
  tables: DataBrowserTable[]
}

/**
 * 行情库不可用原因码（契约 rest §2.11.3）：`not_found` / `schema_mismatch` /
 * `open_failed` / `busy`。**没有 `query_failed`**——查询执行失败是真错误（500），不是降级。
 */
export type DataBrowserDegradedReason = 'not_found' | 'schema_mismatch' | 'open_failed' | 'busy'

/** 一行数据：键 = 列名；值按列类型映射，NULL → `null`（契约 rest §2.11.3） */
export type DataBrowserRow = Record<string, string | number | null>

/** 行查询可用响应（`available:true`）：`total` 与 `items` 同源同条件 */
export interface DataBrowserRowsAvailable {
  available: true
  /** 当前条件下的总行数（与 offset / limit 无关；前端据此算滚动条比例与总高） */
  total: number
  /** 当前页行；空数组 = 该段无数据（offset 超过 total，不是错误） */
  items: DataBrowserRow[]
}

/** 行查询降级响应（`available:false`）：响应只有这两个键，不含 items / total */
export interface DataBrowserRowsDegraded {
  available: false
  reason: DataBrowserDegradedReason
}

/** 行查询响应：降级与可用共用 `available` 判别位（契约 rest §2.11.3） */
export type DataBrowserRowsResponse = DataBrowserRowsAvailable | DataBrowserRowsDegraded

// ===== 过滤与排序（#699 / 契约 rest §2.11.3）=====

/**
 * 文本列运算符（契约 rest §2.11.3 表）：`value` 为 JSON string，`is_null` 省略 value。
 *
 * 取值是**线上 token**——UI 下拉显示中文标签，但发送给后端的必须是这里的值。
 */
export type DataBrowserTextFilterOp = 'contains' | 'eq' | 'ne' | 'begins' | 'ends' | 'is_null'

/** 数值列运算符（integer / real）：`value` 为 JSON number，`between` 为 `[low, high]` 闭区间 */
export type DataBrowserNumericFilterOp = 'eq' | 'ne' | 'gt' | 'ge' | 'lt' | 'le' | 'between'

/** 运算符全集（按列类型裁剪后才是某列可用的子集） */
export type DataBrowserFilterOp = DataBrowserTextFilterOp | DataBrowserNumericFilterOp

/** 数值列 `between` 的闭区间两端（JSON number 数组，low ≤ high 由后端权威校验） */
export type DataBrowserNumericBetweenValue = [low: number, high: number]

/**
 * 日期列 `between` 的闭区间两端（`YYYY-MM-DD` 字符串数组，low ≤ high 前端兜底 + 后端权威校验）。
 * 闭区间且终点含当天全天（`datetime` 按 UTC 日界展开）。
 */
export type DataBrowserDateBetweenValue = [low: string, high: string]

/** `between` 的闭区间两端：数值 `[number, number]` 或日期 `[string, string]` */
export type DataBrowserBetweenValue =
  | DataBrowserNumericBetweenValue
  | DataBrowserDateBetweenValue

/** 过滤条件的值：文本 string / 数值 number / between 两端；`is_null` 不带 value */
export type DataBrowserFilterValue = string | number | DataBrowserBetweenValue

/**
 * 一条过滤条件（契约 rest §2.11.3 wire 形态）：`{"column": 列名, "op": 运算符, "value": 值}`。
 *
 * 多列条件在服务端叠加为 **AND**；同一列最多一个条件（前端 upsert，后端权威校验）。
 */
export interface DataBrowserFilter {
  /** 列名（必须在该表列元数据内，后端校验） */
  column: string
  /** 运算符 token（按列类型裁剪后的可用集，见 {@link DataBrowserTextFilterOp} 等） */
  op: DataBrowserFilterOp
  /** 比较值；`is_null` 省略该字段 */
  value?: DataBrowserFilterValue
}

/** 排序方向（契约 rest §2.11.3：`asc` / `desc`，`dir` 仅在给出 `sort` 时生效） */
export type DataBrowserSortDirection = 'asc' | 'desc'

/** 服务端排序状态：缺省（`null`）= 后端业务键升序（契约 rest §2.11.3） */
export interface DataBrowserSort {
  /** 排序列名（必须在该表列元数据内，后端校验） */
  column: string
  /** 方向；同方向内服务端恒追加业务键升序作 tie-break */
  dir: DataBrowserSortDirection
}

// ===== 删除行（#700 / 契约 rest §2.11.4）=====

/**
 * 行标识（删除请求 `rows` 元素，契约 rest §2.11.4）：键 = 该表**业务键列名**
 * （列元数据 `primary_key:true` 的那几列），值 = 该列的值。
 *
 * 前端不拼 SQL 条件、不硬编码列清单：业务键列由 `GET /api/data-browser/tables`
 * 的列元数据给出（单列主键 `instruments` 与复合主键小节三表共用这一形态）。
 */
export type DataBrowserRowKey = Record<string, DataBrowserRow[string]>

/**
 * 删除响应（契约 rest §2.11.4）：`deleted` = 实际删除行数。
 *
 * **0 不是错误**（行可能已被并发删除）：前端刷新当前查询即可，不得当成失败。
 */
export interface DataBrowserDeleteResponse {
  deleted: number
}

/** 行查询请求参数（契约 rest §2.11.3）：offset/limit 恒带，sort/dir/filters 可选 */
export interface DataBrowserRowsQuery {
  table: string
  offset?: number
  limit?: number
  /** 排序列名；缺省 = 业务键升序 */
  sort?: string
  /** 排序方向；仅在给出 `sort` 时发送 */
  dir?: DataBrowserSortDirection
  /** 过滤条件数组；缺省或空数组 = 无过滤 */
  filters?: DataBrowserFilter[]
}
