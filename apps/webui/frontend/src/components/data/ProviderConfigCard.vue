<script setup lang="ts">
/**
 * 数据提供商凭据配置卡（#851 / 契约 rest §2.12.1 + §4）。
 *
 * 数据管理子页「数据提供商凭据」（`/data/providers`）的配置区块：按**服务端目录**逐行渲染
 * 提供商，每行可展开编辑该提供商的访问凭据；本卡不发起任何导入请求（导入流程在
 * `ImportWizardCard`，#852 起为独立整页）。
 *
 * 契约与安全义务（契约 rest §2.12.1 / §4）：
 * - 区块**仅 admin 可见**（父组件用 `v-if` 门控；服务端仍兜底 403 `admin_required`）；
 * - `status` 是**服务端事实**（configured / unconfigured / corrupt），前端不按 config
 *   字段自行推导；保存后的状态也以 PUT 响应回读的 `status` 为准；
 * - `corrupt` 行原样展示 `config_error` 保留的原因（配置文件路径 + 解析 / 类型错误说明）；
 * - `token` 只展示服务端下发的脱敏占位符，**任何响应不含明文**；令牌框未被改动时
 *   **原样回传该占位符**（契约 §2.12.1「缺失 / 空串 / 占位符 = 保留旧值」）——比较基准
 *   必须是服务端下发的值，前端不硬编码脱敏占位符字面量（服务端换占位符时前端若写死，
 *   就会把它当新令牌提交、覆盖真实凭据）；输入新值则发送新值（覆盖旧令牌）；
 * - 写端点失败是**真错误**，按状态映射中文行内文案（见 {@link providerSaveErrorText}），
 *   不静默吞掉、不自动重试；配置在**下一次取数**时生效，无需重启 dzweb。
 *
 * 组件自包含（不碰 Pinia store）：挂载即 GET 提供商目录、保存即 PUT。成功用响应 `config`
 * 回填该行输入框、用响应 `status` 更新徽标，走常驻行内「已保存」而非 toast
 * （ADR 0080 决策 4：写操作成功不弹 toast）；失败行内展示错误、保留用户输入。
 *
 * 每行独立状态（展开态 / 输入草稿 / 占位符基准 / saving / 保存结果都在行对象上）：
 * 展开、编辑、保存某一行不影响其它行。
 *
 * 读失败可重试：展示行内错误 + 「重试」按钮（GET 是幂等读，重试成功后渲染目录）。
 */
import { onBeforeUnmount, onMounted, ref } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import { ApiError, ApiTimeoutError } from '@/api/client'
import { dataProvidersApi } from '@/api/dataProviders'
import { registerDataRecoverySource } from '@/composables/dataRecovery'
import { useFieldId } from '@/composables/useFieldId'
import { DATA_PROVIDER_STATUS_META } from '@/types/dataProvider'
import type { DataProviderStatus, ProviderView } from '@/types/dataProvider'

/**
 * 每一行提供商在组件内的编辑态（#851）：展开 / 草稿 / 占位符基准 / 保存结果全部挂在
 * 行对象上，因而各行天然隔离（展开或保存一家不会重置另一家的输入）。
 */
interface ProviderRow {
  provider: ProviderView
  expanded: boolean
  /** 终端地址草稿：初值 = 服务端回读值（config 为 null 时为空串） */
  endpointInput: string
  /** 访问令牌草稿：初值 = 服务端下发的脱敏占位符（config 为 null 时为空串） */
  tokenInput: string
  /** 服务端下发的脱敏占位符：提交时「未改动」的比较基准（不硬编码字面量） */
  maskedToken: string
  saving: boolean
  saveError: string
  saveOk: string
}

/** label↔input 配对走 `useFieldId`（#233）：行内字段按 provider.id 区分，同页多实例不撞 id */
const fieldId = useFieldId()

/** 读端点三态：loading / loadError（含重试）/ 有目录（含空目录空态） */
const loading = ref(true)
const loadError = ref('')
const rows = ref<ProviderRow[]>([])
/** 是否已发起过提供商目录加载（#1235 重连恢复判定） */
const initialized = ref(false)

function statusMeta(status: DataProviderStatus): { text: string; tone: 'success' | 'warning' | 'danger' } {
  return DATA_PROVIDER_STATUS_META[status]
}

/**
 * 徽标 class：复用全局 `ds-tag--*` 色调 + 本组件 `provider-config__badge--*` 描边。
 * 三档文案/色调本身在 `types/dataProvider.ts`（#852 与导入向导共用一份，本卡不重复定义）。
 */
function badgeClass(status: DataProviderStatus): string[] {
  const { tone } = DATA_PROVIDER_STATUS_META[status]
  return [`ds-tag--${tone}`, `provider-config__badge--${tone}`]
}

/** 行内面板的稳定 id（供行头 `aria-controls` 关联） */
function panelId(row: ProviderRow): string {
  return fieldId(`panel-${row.provider.id}`)
}

/** 目录项 → 行编辑态：草稿与占位符基准都取自服务端投影，前端不推导 */
function createRow(provider: ProviderView): ProviderRow {
  const config = provider.config
  return {
    provider,
    expanded: false,
    endpointInput: config?.endpoint ?? '',
    tokenInput: config?.token ?? '',
    maskedToken: config?.token ?? '',
    saving: false,
    saveError: '',
    saveOk: '',
  }
}

/**
 * 读端点失败文案（契约 rest §2.12.1 错误表）：只按状态分支，不回显服务端英文原文。
 * 403 理论上到不了这里（父组件已按 admin 门控），但角色被降级时会命中——如实说明原因。
 */
function providerLoadErrorText(error: unknown): string {
  if (error instanceof ApiTimeoutError) return '请求失败，请重试'
  if (error instanceof ApiError) {
    if (error.status === 403) return '仅管理员可查看提供商配置'
    // 配置损坏已改为 200 + 条目 status=corrupt（契约 §2.12.1），GET 的 500 只剩服务端装配 /
    // 未预期错误——文案不再指向「服务器配置文件」，改为指向服务端日志
    if (error.status === 500) return '提供商配置读取失败，请查看服务端日志'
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

/** 拉取提供商目录并重建行状态（挂载与「重试」共用；GET 幂等，可反复调用） */
async function load(): Promise<void> {
  initialized.value = true
  loading.value = true
  loadError.value = ''
  try {
    const { providers } = await dataProvidersApi.getProviders()
    rows.value = providers.map(createRow)
  } catch (error: unknown) {
    rows.value = []
    loadError.value = providerLoadErrorText(error)
  } finally {
    loading.value = false
  }
}

/**
 * 重连静默刷新（#1235）：不置 `loading`、不清空既有行。成功时按服务端目录更新行——
 * 已有行保留展开态 / 草稿 / 保存反馈（正在保存的行整体不动），仅未改动的字段跟随服务端
 * 最新值，并清掉旧错误（初次加载失败后可恢复）；失败时保留既有界面（已加载的行或旧错误
 * 提示），不把已挂载页面切到加载中 / 整页错误。
 */
async function refreshOnReconnect(): Promise<void> {
  try {
    const { providers } = await dataProvidersApi.getProviders()
    const existing = new Map(rows.value.map(row => [row.provider.id, row]))
    rows.value = providers.map(provider => {
      const row = existing.get(provider.id)
      if (row === undefined) return createRow(provider)
      if (row.saving) return row
      const prevEndpoint = row.provider.config?.endpoint ?? ''
      const nextEndpoint = provider.config?.endpoint ?? ''
      const nextToken = provider.config?.token ?? ''
      const endpointUnchanged = row.endpointInput === prevEndpoint
      const tokenUnchanged = row.tokenInput === row.maskedToken
      row.provider = provider
      if (endpointUnchanged) row.endpointInput = nextEndpoint
      if (tokenUnchanged) row.tokenInput = nextToken
      row.maskedToken = nextToken
      return row
    })
    loadError.value = ''
  } catch {
    // 静默刷新失败：保留现有行 / 错误提示，不改页面状态
  }
}

/** 展开 / 收起某一行（默认收起；各行的展开态互不影响） */
function toggle(row: ProviderRow): void {
  row.expanded = !row.expanded
}

/**
 * 保存某一行的配置：PUT 字段级 merge，成功用响应 `config` / `status` 回填该行。
 *
 * token 语义（契约 rest §2.12.1）：输入框内容**未被改动**（等于服务端下发的占位符）时
 * 原样回传该占位符，服务端据此保留旧值；用户输入新值才发送新值。空串同样是「保留旧值」形态。
 */
async function save(row: ProviderRow): Promise<void> {
  if (row.saving) return
  row.saving = true
  row.saveError = ''
  row.saveOk = ''
  // 比较基准是 GET 拿到的服务端占位符；输入新值才发送新值（清空则发送空串，服务端保留旧值）
  const submittedToken = row.tokenInput === row.maskedToken ? row.maskedToken : row.tokenInput
  try {
    const result = await dataProvidersApi.updateProvider(row.provider.id, {
      token: submittedToken,
      endpoint: row.endpointInput.trim(),
    })
    // 用响应回填该行：endpoint / 脱敏 token 都以服务端回读为准（响应不含明文）
    row.endpointInput = result.config.endpoint
    row.tokenInput = result.config.token
    row.maskedToken = result.config.token
    // 保存后的状态也用服务端回读值（前端不按输入推导）；非 corrupt 时清掉旧原因
    row.provider = {
      ...row.provider,
      config: result.config,
      status: result.status,
      config_error: result.status === 'corrupt' ? row.provider.config_error : null,
    }
    row.saveOk = '已保存'
  } catch (error: unknown) {
    row.saveError = providerSaveErrorText(error)
  } finally {
    row.saving = false
  }
}

/** 用户开始改该行表单即清掉上一次保存的结果提示，避免「已保存」与正在编辑的新值并存造成误读 */
function clearSaveFeedback(row: ProviderRow): void {
  row.saveError = ''
  row.saveOk = ''
}

/**
 * 令牌框获得焦点时全选内容：框里只有脱敏占位符，全选后输入新令牌即整体替换，
 * 避免新值被追加在占位符之后（否则会把「保留旧值」变成写出一串脏令牌）。
 */
function selectTokenText(event: FocusEvent): void {
  const input = event.target as HTMLInputElement | null
  input?.select()
}

/** 重连数据面恢复注销函数（#1235：组件卸载后不再触发刷新） */
let disposeRecovery: (() => void) | null = null

onMounted(() => {
  // 重连数据面恢复（#1235 / ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条）：
  // 已初始化时静默重拉提供商目录并清旧错误（不重置行编辑态 / 不切整页加载或错误态）。
  disposeRecovery = registerDataRecoverySource({
    id: 'data-provider-config',
    isInitialized: () => initialized.value,
    refresh: () => refreshOnReconnect(),
  })
  void load()
})

onBeforeUnmount(() => {
  disposeRecovery?.()
  disposeRecovery = null
})
</script>

<template>
  <section class="ds-card provider-config" data-test="provider-config-card">
    <h2 class="ds-card__title">数据提供商凭据</h2>
    <p class="ds-card__desc">
      配置数据提供商的访问凭据。凭据仅管理员可见，服务端只回读脱敏值；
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

    <!-- 空目录是明确事实（服务端未注册任何提供商），不得渲染成「加载中」或错误 -->
    <div
      v-else-if="rows.length === 0"
      class="provider-config__empty"
      data-test="provider-config-empty"
    >服务端未注册任何数据提供商</div>

    <ul v-else class="provider-config__list">
      <li
        v-for="row in rows"
        :key="row.provider.id"
        class="provider-config__row"
        data-test="provider-config-row"
      >
        <!-- 行头用原生 <button>：Tab 可达 + Enter/Space 由浏览器原生派发 click；
             aria-expanded 随展开态变化，aria-controls 指向该行面板 -->
        <button
          type="button"
          class="provider-config__row-head"
          :aria-expanded="row.expanded"
          :aria-controls="row.expanded ? panelId(row) : undefined"
          data-test="provider-config-row-head"
          @click="toggle(row)"
        >
          <span class="provider-config__name">{{ row.provider.name }}</span>
          <!-- 提供商标识：等宽便于与配置文件 / 日志里的 `dzdp_<id>` 对照 -->
          <span class="provider-config__id" data-test="provider-config-id">{{ row.provider.id }}</span>
          <!-- 状态徽标：文案来自服务端 `status` 三档（不只靠颜色传达） -->
          <span
            class="ds-tag"
            :class="badgeClass(row.provider.status)"
            data-test="provider-config-state"
          >{{ statusMeta(row.provider.status).text }}</span>
          <span
            class="provider-config__chevron"
            :class="{ 'is-expanded': row.expanded }"
            aria-hidden="true"
          >
            <Icon name="chevron_down_large" :size="16" />
          </span>
        </button>

        <div
          v-if="row.expanded"
          :id="panelId(row)"
          class="provider-config__panel"
          data-test="provider-config-panel"
        >
          <!-- 配置损坏：原样展示服务端保留的原因（配置文件路径 + 稳定原因码，不含明文） -->
          <p
            v-if="row.provider.status === 'corrupt'"
            class="provider-config__corrupt"
            data-test="provider-corrupt-reason"
          >配置损坏：{{ row.provider.config_error }}</p>

          <div class="provider-config__form">
            <div class="provider-config__field">
              <label class="provider-config__label" :for="fieldId(`endpoint-${row.provider.id}`)">终端地址</label>
              <div class="ds-input">
                <input
                  :id="fieldId(`endpoint-${row.provider.id}`)"
                  v-model="row.endpointInput"
                  type="text"
                  placeholder="host:port，例如 192.168.0.20:7001"
                  autocomplete="off"
                  data-test="provider-endpoint-input"
                  @input="clearSaveFeedback(row)"
                >
              </div>
              <span class="provider-config__hint">形如 host:port，例如 192.168.0.20:7001</span>
            </div>

            <div class="provider-config__field">
              <label class="provider-config__label" :for="fieldId(`token-${row.provider.id}`)">访问令牌</label>
              <div class="ds-input">
                <input
                  :id="fieldId(`token-${row.provider.id}`)"
                  v-model="row.tokenInput"
                  type="password"
                  placeholder="尚未配置访问令牌"
                  autocomplete="off"
                  data-test="provider-token-input"
                  @focus="selectTokenText"
                  @input="clearSaveFeedback(row)"
                >
              </div>
              <span class="provider-config__hint">
                <template v-if="row.provider.status === 'configured'">
                  服务端只回读脱敏值；保持脱敏值不变提交表示保留现有令牌，输入新值将覆盖现有令牌
                </template>
                <!-- 损坏态没有可回读的旧值：如实说明，不把它说成「尚未配置」 -->
                <template v-else-if="row.provider.status === 'corrupt'">
                  配置损坏时无法回读已存令牌；修复配置文件后刷新页面
                </template>
                <template v-else>
                  尚未配置访问令牌；保存后不再回显明文，页面只展示服务端下发的脱敏值
                </template>
              </span>
            </div>
          </div>

          <div class="provider-config__actions">
            <button
              class="ds-btn ds-btn--primary"
              type="button"
              :disabled="row.saving"
              data-test="provider-save"
              @click="save(row)"
            >
              <span v-if="row.saving" class="ds-btn__spinner"></span>
              {{ row.saving ? '保存中…' : '保存配置' }}
            </button>
            <!-- 成功提示走常驻行内文本（ADR 0080 决策 4：写操作成功不弹 toast） -->
            <span
              v-if="row.saveOk"
              class="provider-config__saved"
              role="status"
              aria-live="polite"
              data-test="provider-save-status"
            >{{ row.saveOk }}</span>
          </div>

          <!-- 失败提示：按状态映射的中文文案；保留用户输入供修正后重试。
               role="alert"（既有同类做法：错误即时播报；成功 / 加载态才用 polite） -->
          <div
            v-if="row.saveError"
            class="ds-alert ds-alert--danger provider-config__alert"
            role="alert"
            data-test="provider-save-error"
          >
            <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
            <span>{{ row.saveError }}</span>
          </div>
        </div>
      </li>
    </ul>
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

.provider-config__empty {
  padding: var(--spacer-24) 0;
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

/* 目录列表：逐提供商一行，行间用分隔线而不是各自成卡（低频配置，避免视觉碎片） */
.provider-config__list {
  margin: var(--spacer-16) 0 0;
  padding: 0;
  list-style: none;
  border-top: 1px solid var(--border-neutral-l1);
}

.provider-config__row {
  border-bottom: 1px solid var(--border-neutral-l1);
}

/* 行头是原生 button：重置按钮外观但保留键盘焦点环（全站 :focus-visible 规则负责画环） */
.provider-config__row-head {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: var(--spacer-8);
  width: 100%;
  padding: var(--spacer-12) 0;
  background: transparent;
  border: none;
  color: inherit;
  font: inherit;
  text-align: left;
  cursor: pointer;
}

/* #1375：hover 仅细指针设备生效，防触摸粘滞 */
@media (hover: hover) {
  .provider-config__row-head:hover {
    background: var(--bg-overlay-l1);
  }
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

/* 状态徽标：文案三档（已配置 / 未配置 / 配置损坏），色调复用全局 ds-tag 变体 */
.provider-config__badge--success {
  border-color: var(--status-success-default);
}

.provider-config__badge--warning {
  border-color: var(--status-warning-default);
}

.provider-config__badge--danger {
  border-color: var(--status-error-default);
}

/* 展开箭头：收起指向下，展开旋转 180° 指向上（与 SyncSelect 同一范式） */
.provider-config__chevron {
  display: inline-flex;
  align-items: center;
  margin-left: auto;
  color: var(--icon-tertiary);
  transition: transform 120ms ease;
}

.provider-config__chevron.is-expanded {
  transform: rotate(180deg);
}

.provider-config__panel {
  padding-bottom: var(--spacer-16);
}

/* 损坏原因：与服务端事实同样重要，用 danger 语义色而不是灰字 */
.provider-config__corrupt {
  margin: 0 0 var(--spacer-12);
  color: var(--status-error-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  overflow-wrap: anywhere;
}

/* 表单列宽收窄：凭据字段是「短值」，不需要占满整张卡片 1600px 的宽度 */
.provider-config__form {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
  max-width: 480px;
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
