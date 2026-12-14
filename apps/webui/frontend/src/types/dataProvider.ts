// 数据提供商类型（契约 rest §2.12.1）：提供商目录 + 当前配置的**脱敏投影**。
//
// 这是纯 wire 形态（与契约逐字段一致），UI 的输入草稿（endpoint / token 输入框内容）留在
// 组件层，不进类型。两条安全约束由契约定死，前端不得另立口径：
// - `token` 在**任何响应**里恒为服务端下发的脱敏占位符，明文只存在于服务端配置文件；
// - `config` 为 `null` 表示该提供商没有可用配置（`status` 见 {@link DataProviderStatus}），
//   不是「配置为空串」。
//
// 状态是**服务端事实**（`configured` / `unconfigured` / `corrupt`），前端不得按字段自行
// 推导；保存后的状态也以 PUT 响应回读的 `status` 为准。
//
// 本票（#851）消费配置区块需要的字段；目录里的品类 / 交易所 / 范围 / 模式元数据是为
// 导入向导准备的，类型仍按契约完整声明，避免向导票再改一次 wire 类型。
//
// 唯一的非 wire 导出是 {@link DATA_PROVIDER_STATUS_META}（#852）：三档状态的展示文案 /
// 色调映射被凭据页与导入向导两处共用，放组件里就会各写一份并漂移（见其注释）。

/**
 * 提供商配置状态（契约 rest §2.12.1）：**服务端下发的事实**，前端不自行推导。
 *
 * - `configured`：配置完整可用（token 与 endpoint 均非空）；
 * - `unconfigured`：文件缺失 / 字段为空，尚无可用配置；
 * - `corrupt`：配置文件读取（含缺失时的自愈落盘）或解析失败，原因见 `config_error`。
 */
export type DataProviderStatus = 'configured' | 'unconfigured' | 'corrupt'

/**
 * 三档状态的服务端文案与色调（#851 在凭据卡内私有定义；#852 收敛到这里共用）。
 *
 * 文案可读，不只靠颜色传达；`tone` 映射到全局 `ds-tag--success / --warning / --danger`。
 * 凭据页与导入向导第 1 步必须**同一份**映射：两处各写一份时新增档位必漏改一处
 * （`corrupt` 就是 #851 扩档时漏掉的那一档），于是向导把「配置损坏」显示成「未配置」。
 */
export const DATA_PROVIDER_STATUS_META: Record<
  DataProviderStatus,
  { text: string; tone: 'success' | 'warning' | 'danger' }
> = {
  configured: { text: '已配置', tone: 'success' },
  unconfigured: { text: '未配置', tone: 'warning' },
  corrupt: { text: '配置损坏', tone: 'danger' },
}

/**
 * 提供商凭据配置的脱敏投影（契约 rest §2.12.1）。
 *
 * `token` 是服务端下发的脱敏占位符（前端不得把它当真实值写出，也不得硬编码具体字面量）。
 */
export interface ProviderConfigView {
  /** 服务端下发的脱敏占位符；提交时原样回传 = 服务端保留旧值 */
  token: string
  /** 数据服务终端地址（`host:port`，例如 `192.168.0.20:7001`） */
  endpoint: string
}

/** 禁用品类及原因（契约 rest §2.12.1）：`reason` 是服务端下发的英文事实，前端原样展示 */
export interface ProviderDisabledProductClass {
  /** 品类标识（品类字典值如 `index`，或提供商侧短名如 `concept`） */
  id: string
  /** 禁用原因（服务端给出的英文说明，前端原样展示，不硬编码） */
  reason: string
}

/** 提供商目录项（契约 rest §2.12.1：编译期提供商注册表声明序，v1 只有 gm） */
export interface ProviderView {
  /** 提供商标识，也是配置键与 gateway 后缀（v1 即 `dzdp_gm`） */
  id: string
  /** 展示名（如「掘金量化」） */
  name: string
  /** 配置状态（服务端事实；前端按此显示三档徽标，不按 config 字段推导） */
  status: DataProviderStatus
  /** 凭据配置的脱敏投影；`unconfigured` / `corrupt` = null */
  config: ProviderConfigView | null
  /** 仅 `status === 'corrupt'` 非 null：保留的损坏原因（配置文件路径 + 解析 / 类型错误说明，不含明文） */
  config_error: string | null
  /** 实际加载的提供商 SDK 版本（SDK 缺失 = null；供排查时对齐版本） */
  sdk_version: string | null
  /** 请求品类（`futures` / `option` / `equity` / `fund` / `bond`；行级细分由服务端映射） */
  product_classes: string[]
  /** 禁用品类及原因（`index` / `concept`；导入向导按此禁用并原样展示原因） */
  disabled_product_classes: ProviderDisabledProductClass[]
  /** 可导入的交易所（平台注册表 9 家；请求时由服务端映射成提供商侧名称） */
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
 * **字段级 merge**：缺失字段保留旧值。`token` 缺失 / 空串 / 服务端下发的脱敏占位符
 * 均表示保留旧值（与契约 td-config 的密码占位符同口径）——前端在令牌输入框未被改动时
 * 原样回传 GET 拿到的占位符（比较基准是服务端下发的值，不是前端硬编码的字面量）。
 */
export interface UpdateProviderBody {
  token?: string
  endpoint?: string
}

/**
 * `PUT /api/data-import/providers/{provider}` 成功响应（200；契约 rest §2.12.1）。
 *
 * `config` 是**回读的脱敏配置**（形状同 `ProviderView.config`），不含明文；
 * `status` 同为服务端回读事实（保存校验通过后恒为 `configured`，前端不自行推导）。
 */
export interface UpdateProviderResponse {
  ok: boolean
  config: ProviderConfigView
  status: DataProviderStatus
}
