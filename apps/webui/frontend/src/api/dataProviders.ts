import { api } from './client'
import type {
  ProvidersResponse,
  UpdateProviderBody,
  UpdateProviderResponse,
} from '@/types/dataProvider'

/**
 * 数据提供商（第三方导入）端点（契约 rest §2.12.1）：两个端点都**仅 admin**。
 *
 * 认证 / 401 处理走 `api/client.ts` 的统一封装（与其它 api/*.ts 同型，不另拼 fetch）。
 * 读端点同样仅 admin——它返回凭据的脱敏投影（token 恒为服务端下发的脱敏占位符），
 * 不是公开目录。服务端投影里**任何响应都不含明文 token**，前端也不得在日志 / 页面展示明文。
 *
 * 形状（`ProviderView` / `UpdateProviderResponse`）见 `@/types/dataProvider`；`status` /
 * `config_error` 都是服务端事实，本模块只透传、不推导。
 */
export const dataProvidersApi = {
  /** 提供商目录 + 当前配置（脱敏投影）；非 admin 由服务端兜底 403 `admin_required` */
  getProviders: () => api.get<ProvidersResponse>('/api/data-import/providers'),

  /**
   * 写提供商凭据配置（契约 rest §2.12.1）：**字段级 merge**，缺失字段保留旧值。
   *
   * - `token` 缺失 / 空串 / 服务端下发的脱敏占位符 = 保留旧值；前端在令牌框未被改动时
   *   原样回传 GET 拿到的占位符（比较基准是服务端值，前端不硬编码字面量）；
   * - `provider` 进路径 → `encodeURIComponent`（v1 只有 `gm`，前端仍不拼路径）。
   *
   * 失败一律是**真错误**（403 / 400 / 500 + `code`），不是降级体；调用方必须按状态 /
   * `code` 展示文案、不得静默吞掉、不得自动重试。配置在下一次取数时生效（无需重启 dzweb）。
   */
  updateProvider: (provider: string, body: UpdateProviderBody) =>
    api.put<UpdateProviderResponse>(
      `/api/data-import/providers/${encodeURIComponent(provider)}`,
      body,
    ),
}
