// 数据浏览器类型（契约 rest §2.11）：表注册表 / 列元数据 / 行查询信封。
//
// 本票（#698）只打通读路径：表清单与列元数据**全部来自后端注册表**
// （`GET /api/data-browser/tables`），前端零硬编码表名与列清单——新增可浏览表 =
// 后端注册表加一条，本页不改。行查询 `available:false` 是降级（行情库不可用），
// 与 `available:true,total=0`（表为空）是两个不同事实，类型上用判别联合强制区分。

/** 列声明类型（契约 rest §2.11.2：`text` / `integer` / `real`） */
export type DataBrowserColumnType = 'text' | 'integer' | 'real'

/** 列元数据（顺序 = `dbschema::TableSchema` 声明序，前端不得过滤或重排） */
export interface DataBrowserColumn {
  /** 列名（与 DB Browser 可见列一致，含平台内部列） */
  name: string
  /** 列声明类型；用于数值列右对齐等展示细节 */
  type: DataBrowserColumnType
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
