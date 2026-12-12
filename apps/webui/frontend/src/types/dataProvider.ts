// 数据提供商类型（契约 rest §2.12.1）：提供商目录 + 当前配置的**脱敏投影**。
//
// 这是纯 wire 形态（与契约逐字段一致），UI 的输入草稿（endpoint / token 输入框内容）留在
// 组件层，不进类型。两条安全约束由契约定死，前端不得另立口径：
// - `token` 在**任何响应**里恒为脱敏占位符 `"****"`，明文只存在于服务端配置文件；
// - `config` 为 `null` 表示该提供商尚未配置（`configured=false`），不是「配置为空串」。
//
// 本票（#822）只消费配置区块需要的字段；目录里的品类 / 交易所 / 范围 / 模式元数据是为
// 导入向导（#823）准备的，类型仍按契约完整声明，避免向导票再改一次 wire 类型。

/** 提供商凭据配置的脱敏投影（契约 rest §2.12.1）：token 恒为 `"****"`，任何响应不含明文 */
export interface ProviderConfigView {
  /** 脱敏占位符；`"****"` 表示服务端存在令牌，前端不得把它当真实值写出 */
  token: string
  /** 数据服务终端地址（`host:port`，例如 `192.168.0.20:7001`） */
  endpoint: string
}

/** 禁用品类及原因（契约 rest §2.12.1）：股票 / 基金 / 债券在合约字典里没有合约语义字段 */
export interface ProviderDisabledProductClass {
  /** 品类标识（`equity` / `fund` / `bond`） */
  id: string
  /** 禁用原因（服务端给出的英文说明，前端原样展示） */
  reason: string
}

/** 提供商目录项（契约 rest §2.12.1：编译期提供商注册表声明序，v1 只有 gm） */
export interface ProviderView {
  /** 提供商标识，也是配置键与 gateway 后缀（v1 即 `dzdp_gm`） */
  id: string
  /** 展示名（如「掘金量化」） */
  name: string
  /** 配置是否完整可用（token 与 endpoint 均非空）；本票据此显示「已配置 / 未配置」 */
  configured: boolean
  /** 凭据配置的脱敏投影；未配置 = null */
  config: ProviderConfigView | null
  /** 实际加载的提供商 SDK 版本（SDK 缺失 = null；供排查时对齐版本） */
  sdk_version: string | null
  /** v1 开出的品类（`futures` / `option`：合约语义字段完整） */
  product_classes: string[]
  /** 禁用品类及原因（导入向导按此禁用，本票不消费） */
  disabled_product_classes: ProviderDisabledProductClass[]
  /** 可导入的交易所（国内六所） */
  exchanges: string[]
  /** 支持的范围种类（契约 rest §2.12.2） */
  scopes: string[]
  /** 支持的模式（`fill_gaps` / `overwrite`，字段语义见契约 instrument §4.2） */
  modes: string[]
}

/** `GET /api/data-import/providers` 响应（仅 admin；契约 rest §2.12.1） */
export interface ProvidersResponse {
  providers: ProviderView[]
}

/**
 * `PUT /api/data-import/providers/{provider}` 请求体（契约 rest §2.12.1）。
 *
 * **字段级 merge**：缺失字段保留旧值。`token` 缺失 / 空串 / `"****"` 均表示保留旧值
 * （与契约 td-config 的密码占位符同口径）——前端在令牌输入框未被改动时原样回传占位符。
 */
export interface UpdateProviderBody {
  token?: string
  endpoint?: string
}

/**
 * `PUT /api/data-import/providers/{provider}` 成功响应（200；契约 rest §2.12.1）。
 *
 * `config` 是**回读的脱敏配置**（形状同 `ProviderView.config`），不含明文；
 * 响应没有 `configured` 字段——保存后的配置状态由前端按已输入内容推导（见组件注释）。
 */
export interface UpdateProviderResponse {
  ok: boolean
  config: ProviderConfigView
}
