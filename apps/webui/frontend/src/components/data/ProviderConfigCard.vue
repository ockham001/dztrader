<script setup lang="ts">
/**
 * 数据提供商凭据配置卡（#822 / 契约 rest §2.12.1 + §4）。
 *
 * 数据管理子页「数据提供商凭据」（`/data/providers`）的配置区块（#846 从 `/data` 移出）：
 * 只维护掘金量化（`gm`）的访问凭据；
 * 导入流程本身在 `ImportWizardCard`（#823），本卡不发起任何导入请求。
 *
 * 契约与安全义务（契约 rest §2.12.1 / §4）：
 * - 区块**仅 admin 可见**（父组件用 `v-if` 门控；服务端仍兜底 403 `admin_required`）；
 * - `token` 只展示服务端回读的脱敏值 `"****"`，**任何响应不含明文**；令牌框未被改动时
 *   **原样回传占位符**（契约 §2.12.1「缺失 / 空串 / `"****"` = 保留旧值」）——不得把
 *   占位符当真实值写出，也不得在页面 / 日志展示明文；输入新值则发送新值（覆盖旧令牌）；
 * - 写端点失败是**真错误**，按状态 / `code` 映射中文文案（见 {@link providerSaveErrorText}），
 *   不静默吞掉、不自动重试；配置在**下一次取数**时生效，无需重启 dzweb。
 *
 * 组件自包含（不碰 Pinia store）：挂载即 GET 提供商目录、保存即 PUT。成功用响应 `config`
 * 回填本地状态（token 统一显示 `"****"`），走常驻行内「已保存」而非 toast
 * （ADR 0080 决策 4：写操作成功不弹 toast）；失败行内展示错误、保留用户输入。
 *
 * 读失败可重试：展示行内错误 + 「重试」按钮（GET 是幂等读，重试成功后渲染表单）。
 */
import { onMounted, ref } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import { ApiError, ApiTimeoutError } from '@/api/client'
import { dataProvidersApi } from '@/api/dataProviders'
import { useFieldId } from '@/composables/useFieldId'
import type { ProviderView } from '@/types/dataProvider'

/** v1 唯一提供商：掘金量化（契约 rest §2.12.1「编译期声明序，v1 只有 gm」）。本票只做这一条 */
const PROVIDER_ID = 'gm'

/** label↔input 配对走 `useFieldId`（#233）：同页多实例 / 未来多提供商卡片不会撞 id */
const fieldId = useFieldId()

/** 读端点三态：loading / loadError（含重试）/ 有 provider */
const loading = ref(true)
const loadError = ref('')
const provider = ref<ProviderView | null>(null)

/**
 * 是否已配置：初值来自 GET 的 `configured`；保存成功后按「原状态 || 本次输入的新令牌 +
 * endpoint 非空」推导（PUT 响应只有 `config`，没有 `configured`，见 save）。
 */
const configured = ref(false)

/** 表单草稿：初值 = 服务端回读值；token 保持脱敏占位符 = 保留旧值 */
const endpointInput = ref('')
const tokenInput = ref('')
/**
 * 服务端回读的脱敏占位符（契约 rest §2.12.1）：编辑前的基准值。
 *
 * 不在前端另写 `"****"` 字面量——占位符的真相源是服务端投影（`kDataProviderTokenMask`），
 * 前端若硬编码一份，占位符变更时会把它当新令牌提交、覆盖真实凭据。未配置时为空串。
 */
const maskedToken = ref('')

/** 提交态：saving 期间按钮禁用防重复提交；成功 / 失败都走行内文案（不弹 toast） */
const saving = ref(false)
const saveError = ref('')
const saveOk = ref('')

/**
 * 读端点失败文案（契约 rest §2.12.1 错误表）：只按状态分支，不回显服务端英文原文。
 * 403 理论上到不了这里（父组件已按 admin 门控），但角色被降级时会命中——如实说明原因。
 */
function providerLoadErrorText(error: unknown): string {
  if (error instanceof ApiTimeoutError) return '请求失败，请重试'
  if (error instanceof ApiError) {
    if (error.status === 403) return '仅管理员可查看提供商配置'
    if (error.status === 500) return '提供商配置读取失败，请检查服务器配置文件'
  }
  return '请求失败，请重试'
}

/**
 * 写端点失败文案（契约 rest §2.12.1 错误表）：403 / 400 / 500 三类语义分开；
 * 超时、网络错误、其它状态统一「请求失败，请重试」。**不**自动重试，也不展示明文 token。
 */
function providerSaveErrorText(error: unknown): string {
  if (error instanceof ApiTimeoutError) return '请求失败，请重试'
  if (error instanceof ApiError) {
    if (error.status === 403) return '仅管理员可修改提供商配置'
    if (error.status === 400) return '配置无效：请检查终端地址（host:port）与访问令牌'
    if (error.status === 500) return '提供商配置读写失败，请检查服务器配置文件'
  }
  return '请求失败，请重试'
}

/** 拉取提供商目录并回填表单（挂载与「重试」共用；GET 幂等，可反复调用） */
async function load(): Promise<void> {
  loading.value = true
  loadError.value = ''
  saveError.value = ''
  saveOk.value = ''
  try {
    const { providers } = await dataProvidersApi.getProviders()
    const found = providers.find(item => item.id === PROVIDER_ID) ?? null
    if (found === null) {
      // 目录里没有 gm：契约声明 v1 必然存在，缺失说明服务端注册表异常——不静默渲染空表单
      provider.value = null
      loadError.value = `未找到提供商 ${PROVIDER_ID} 的配置`
      return
    }
    provider.value = found
    configured.value = found.configured
    endpointInput.value = found.config?.endpoint ?? ''
    // token 只展示服务端回读的脱敏值；config 为 null（未配置）时令牌框为空
    tokenInput.value = found.config?.token ?? ''
    maskedToken.value = tokenInput.value
  } catch (error: unknown) {
    provider.value = null
    loadError.value = providerLoadErrorText(error)
  } finally {
    loading.value = false
  }
}

/**
 * 保存配置：PUT 字段级 merge，成功用响应 `config` 回填。
 *
 * token 语义（契约 rest §2.12.1）：输入框内容**未被改动**时原样回传占位符 `"****"`，
 * 服务端据此保留旧值；用户输入新值才发送新值。空串同样是「保留旧值」形态。
 */
async function save(): Promise<void> {
  if (saving.value || provider.value === null) return
  saving.value = true
  saveError.value = ''
  saveOk.value = ''
  // 未被改动（等于 GET 回读的占位符）= 原样回传占位符 → 服务端保留旧值；输入新值才发送新值。
  const submittedToken =
    tokenInput.value === maskedToken.value ? maskedToken.value : tokenInput.value
  try {
    const result = await dataProvidersApi.updateProvider(PROVIDER_ID, {
      token: submittedToken,
      endpoint: endpointInput.value.trim(),
    })
    // 用响应回填：endpoint / 脱敏 token 都以服务端回读为准（响应不含明文）
    endpointInput.value = result.config.endpoint
    tokenInput.value = result.config.token
    maskedToken.value = result.config.token
    // PUT 响应没有 configured：按 GET 的同一口径自行推导（token 与 endpoint 均非空才
    // 「配置完整可用」）——保存成功即证明服务端已有非空 token（校验拦住了 token_empty），
    // 因此这里直接用回读值复算，不引入「本次是否输入新令牌」这类与 GET 不同的第二套判据。
    configured.value =
      result.config.token !== '' && result.config.endpoint.trim() !== ''
    saveOk.value = '已保存'
  } catch (error: unknown) {
    saveError.value = providerSaveErrorText(error)
  } finally {
    saving.value = false
  }
}

/** 用户开始改表单即清掉上一次保存的结果提示，避免「已保存」与正在编辑的新值并存造成误读 */
function clearSaveFeedback(): void {
  saveError.value = ''
  saveOk.value = ''
}

/**
 * 令牌框获得焦点时全选内容：框里只有脱敏占位符，全选后输入新令牌即整体替换，
 * 避免新值被追加在 `****` 之后（否则会把「保留旧值」变成写出一串脏令牌）。
 */
function selectTokenText(event: FocusEvent): void {
  const input = event.target as HTMLInputElement | null
  input?.select()
}

onMounted(() => { void load() })
</script>

<template>
  <section class="ds-card provider-config" data-test="provider-config-card">
    <h2 class="ds-card__title">数据提供商凭据</h2>
    <p class="ds-card__desc">
      配置数据提供商（掘金量化）的访问凭据。凭据仅管理员可见，服务端只回读脱敏值；
      保存后在下一次取数时生效，无需重启服务。
    </p>

    <div
      v-if="loading"
      class="provider-config__status"
      role="status"
      aria-live="polite"
      data-test="provider-config-loading"
    >加载中...</div>

    <!-- 读失败：行内错误 + 重试（GET 幂等，可安全重试）。错误文案不回显服务端英文原文 -->
    <div v-else-if="loadError" class="provider-config__load-error" data-test="provider-config-load-error">
      <div class="ds-alert ds-alert--danger" role="alert">
        <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
        <span>{{ loadError }}</span>
      </div>
      <button
        class="ds-btn ds-btn--secondary ds-btn--sm provider-config__retry"
        type="button"
        data-test="provider-config-retry"
        @click="load"
      >重试</button>
    </div>

    <template v-else-if="provider">
      <div class="provider-config__head" data-test="provider-config-head">
        <span class="provider-config__name">{{ provider.name }}</span>
        <span class="provider-config__id" data-test="provider-config-id">{{ provider.id }}</span>
        <span
          class="provider-config__badge"
          :class="configured ? 'provider-config__badge--configured' : 'provider-config__badge--unconfigured'"
          data-test="provider-config-state"
        >{{ configured ? '已配置' : '未配置' }}</span>
      </div>

      <div class="provider-config__form">
        <div class="provider-config__field">
          <label class="provider-config__label" :for="fieldId('endpoint')">终端地址</label>
          <div class="ds-input">
            <input
              :id="fieldId('endpoint')"
              v-model="endpointInput"
              type="text"
              placeholder="host:port，例如 192.168.0.20:7001"
              autocomplete="off"
              data-test="provider-endpoint-input"
              @input="clearSaveFeedback"
            >
          </div>
          <span class="provider-config__hint">形如 host:port，例如 192.168.0.20:7001</span>
        </div>

        <div class="provider-config__field">
          <label class="provider-config__label" :for="fieldId('token')">访问令牌</label>
          <div class="ds-input">
            <input
              :id="fieldId('token')"
              v-model="tokenInput"
              type="password"
              placeholder="尚未配置访问令牌"
              autocomplete="off"
              data-test="provider-token-input"
              @focus="selectTokenText"
              @input="clearSaveFeedback"
            >
          </div>
          <span class="provider-config__hint">
            <template v-if="configured">
              服务端只回读脱敏值 ****；保持 **** 不变提交表示保留现有令牌，输入新值将覆盖现有令牌
            </template>
            <template v-else>
              尚未配置访问令牌；保存后不再回显明文，页面只展示脱敏值 ****
            </template>
          </span>
        </div>
      </div>

      <div class="provider-config__actions">
        <button
          class="ds-btn ds-btn--primary"
          type="button"
          :disabled="saving"
          data-test="provider-save"
          @click="save"
        >
          <span v-if="saving" class="ds-btn__spinner"></span>
          {{ saving ? '保存中…' : '保存配置' }}
        </button>
        <!-- 成功提示走常驻行内文本（ADR 0080 决策 4：写操作成功不弹 toast） -->
        <span
          v-if="saveOk"
          class="provider-config__saved"
          role="status"
          aria-live="polite"
          data-test="provider-save-status"
        >{{ saveOk }}</span>
      </div>

      <!-- 失败提示：按状态 / code 映射的中文文案；保留用户输入供修正后重试。
           role="alert"（既有同类做法：错误即时播报；成功 / 加载态才用 polite） -->
      <div
        v-if="saveError"
        class="ds-alert ds-alert--danger provider-config__alert"
        role="alert"
        data-test="provider-save-error"
      >
        <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
        <span>{{ saveError }}</span>
      </div>
    </template>
  </section>
</template>

<style scoped>
/* 区块悬挂在数据管理子页正文中，间距由页面侧负责；这里只描述卡片内部布局 */
.provider-config__status {
  padding: var(--spacer-16) 0;
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.provider-config__load-error {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
  margin-top: var(--spacer-16);
}

/* 重试按钮不随 flex 列拉伸成整行 */
.provider-config__retry {
  align-self: flex-start;
}

.provider-config__head {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: var(--spacer-8);
  margin-top: var(--spacer-16);
}

.provider-config__name {
  color: var(--text-default);
  font-size: var(--body-base-font-size);
  line-height: var(--body-base-line-height);
  font-weight: var(--font-weight-medium);
}

/* 提供商标识：等宽便于与配置文件 / 日志里的 `dzdp_<id>` 对照 */
.provider-config__id {
  color: var(--text-tertiary);
  font-family: var(--code-terminal-font-family);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

/* 配置状态徽标：文案来自 `configured`（配置是否完整可用），不只靠颜色传达 */
.provider-config__badge {
  padding: 0 var(--spacer-8);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-4);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.provider-config__badge--configured {
  border-color: var(--status-success-default);
  color: var(--status-success-default);
}

.provider-config__badge--unconfigured {
  border-color: var(--status-warning-default);
  color: var(--status-warning-default);
}

/* 表单列宽收窄：凭据字段是「短值」，不需要占满整张卡片 1600px 的宽度 */
.provider-config__form {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
  max-width: 480px;
  margin-top: var(--spacer-16);
}

.provider-config__field {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
}

.provider-config__label {
  color: var(--text-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
}

.provider-config__hint {
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.provider-config__actions {
  display: flex;
  align-items: center;
  gap: var(--spacer-12);
  margin-top: var(--spacer-16);
}

.provider-config__saved {
  color: var(--status-success-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.provider-config__alert {
  margin-top: var(--spacer-12);
}
</style>
