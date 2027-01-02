<script setup lang="ts">
/**
 * 数据管理子页「第三方导入合约」（`/data/import`）的向导（#823 / 契约 rest §2.12.2–§2.12.5；
 * #846 从 `/data` 移出成独立整页；#852 整页化：桌面左侧竖向步骤条 + 底部上一步/下一步，
 * 手机顶部「第 N / 6 步」+ 固定主按钮底栏）。
 *
 * 分步流程：提供商 → 品类 → 交易所 → 范围 → 模式 → 预览 → 提交 / 取消。核心承诺是
 * **预览确认后才写库**：提交前数据库一行不动，取消只清理该批次的暂存行。
 *
 * 四条契约纪律（改本组件前先读契约 §2.12）：
 * - **范围必须显式二选一**（§2.12.2）：`latest` = 全历史含已退市、`trading_day` = 指定日
 *   存活集合。界面用**两套不同控件**（单选卡 + 日期框）表达，不共用一个含糊输入框。
 * - **禁用品类可见地说明原因**（§2.12.1）：禁用品类与原因都是服务端下发的事实（当前
 *   `index` / `concept`），前端原样展示、不硬编码会变假的说明，也不是静默隐藏。
 * - **在途必须轮询**（§2.12.2/§2.12.4）：创建返回 202 只表示取数在跑，按 `poll_after_ms`
 *   轮询详情；`batch_busy` 同样按服务端间隔轮询，绝不连续重发写请求。
 * - **三种失败语义不得混**（§2.12.4/§2.12.5）：确定失败 / 结果未确认 / 正在处理中。
 *   「结果未确认」不得展示为成功、不得自动重试；客户端超时同样归入未确认。
 *
 * 组件挂载即读提供商目录并**尝试恢复在途批次**（刷新页面 / 离开路由再回来不会丢掉正在
 * 取数 / 待确认的批次，这是 `GET /batches` 的用途，§2.12.3；离开路由**不取消**在途批次）。
 * 提交成功不再留在成功面板（#852）：记录一次跨路由结果快照（`stores/dataImport`）后
 * `router.push('/data')`，由数据浏览页以常驻行内文本呈现——写操作成功不弹 toast
 * （ADR 0080 决策 4），汇总通知仍由后端经既有通知通道推送，本组件不重复造通知。
 * 取消 / 失败的原因留在本页面板上可回看（#852 AC）。
 *
 * 唯一使用的 Pinia store 是跨路由结果快照（`stores/dataImport`）：向导与数据页是两个
 * 路由、各自卸载 / 挂载，结果不能只活在组件里。
 */
import { computed, onBeforeUnmount, onMounted, ref } from 'vue'
import { useRouter } from 'vue-router'
import Icon from '@/components/shared/Icon.vue'
import Modal from '@/components/shared/Modal.vue'
import StatusIndicator from '@/components/shared/StatusIndicator.vue'
import ImportPreviewPanel from './ImportPreviewPanel.vue'
import { ApiError } from '@/api/client'
import { dataImportApi } from '@/api/dataImport'
import { dataProvidersApi } from '@/api/dataProviders'
import { registerDataRecoverySource } from '@/composables/dataRecovery'
import { useFieldId } from '@/composables/useFieldId'
import {
  batchStatusLabel,
  buildScope,
  cancelErrorInfo,
  commitErrorInfo,
  createBatchErrorInfo,
  describeScope,
  disabledProductClassText,
  exchangeLabel,
  importFailureAdvice,
  isInFlightStatus,
  isValidTradingDay,
  modeDescription,
  modeLabel,
  pollErrorText,
  productClassDescription,
  productClassLabel,
  scopeDescription,
  scopeKindLabel,
} from '@/composables/importWizard'
import { useDataImportStore } from '@/stores/dataImport'
import type {
  CreateImportBatchRequest,
  ImportBatchDetailResponse,
  ImportBatchHeader,
  ImportBatchStatus,
  ImportPreview,
  ImportSkipCounts,
  ImportSummaryCounts,
} from '@/types/dataImport'
import { DATA_PROVIDER_STATUS_META } from '@/types/dataProvider'
import type { ProviderView } from '@/types/dataProvider'

/** 步骤定义：与 issue #823 的分步一一对应（预览是第 6 步，提交/取消在第 6 步决定） */
const WIZARD_STEPS = [
  { index: 1, title: '提供商', hint: '选数据提供商' },
  { index: 2, title: '品类', hint: '期货 / 期权' },
  { index: 3, title: '交易所', hint: '国内期货所' },
  { index: 4, title: '范围', hint: '全历史 / 某交易日' },
  { index: 5, title: '模式', hint: '补缺 / 覆盖' },
  { index: 6, title: '预览', hint: '确认后提交或取消' },
] as const

/** 步骤总数（导航与「第 n / N 步」文案共用） */
const TOTAL_STEPS = WIZARD_STEPS.length

/** 取数轮询间隔兜底：服务端 202/409 会带 `poll_after_ms`，缺失时才用这个值 */
const POLL_DEFAULT_MS = 1000

/** 连续轮询失败上限：超过就停轮询并给「手动重试」，避免网络故障时无限空转 */
const POLL_MAX_CONSECUTIVE_FAILURES = 5

/**
 * 向导阶段（单一状态机，渲染分支据此切换）：
 * - `form` 步骤表单；`creating` 创建请求在途；`polling` 取数中（轮询）；
 * - `preview` 预览已就绪（第 6 步）；`submitting` 提交请求 / 批次 committing；
 * - `cancelled` / `failed` 终态面板；`unconfirmed` 提交结果未确认（核对中）。
 *
 * 提交成功没有终态（#852）：记录跨路由结果后直接回数据浏览页，成功面板已删除。
 */
type Phase =
  | 'form'
  | 'creating'
  | 'polling'
  | 'preview'
  | 'submitting'
  | 'cancelled'
  | 'failed'
  | 'unconfirmed'

/** label↔input 配对走 `useFieldId`（#233）：同页多实例 / 未来多提供商不会撞 id */
const fieldId = useFieldId()

/** 提交成功后回数据浏览页（#852）：结果经 store 跨路由承载，不在本页留成功面板 */
const router = useRouter()
const importStore = useDataImportStore()

// ---- 提供商目录 ----
const providersLoading = ref(true)
const providersError = ref('')
const providers = ref<ProviderView[]>([])
/** 是否已发起过提供商目录加载（#1235 重连恢复判定） */
const initialized = ref(false)
/** 当前选中的提供商 id；目录只有一家（v1 = gm）时自动选中，减少无意义点击 */
const selectedProviderId = ref('')

const selectedProvider = computed<ProviderView | null>(
  () => providers.value.find(item => item.id === selectedProviderId.value) ?? null,
)
// #851：状态是服务端事实（configured / unconfigured / corrupt）；#852 三档在向导内完整呈现，
// 但「下一步」仍只认 configured——corrupt 与 unconfigured 都不可继续（服务端 409 兜底）。
const providerConfigured = computed<boolean>(() => selectedProvider.value?.status === 'configured')
const providerProductClasses = computed<string[]>(
  () => selectedProvider.value?.product_classes ?? [],
)
const providerDisabledProductClasses = computed(
  () => selectedProvider.value?.disabled_product_classes ?? [],
)
const providerExchanges = computed<string[]>(() => selectedProvider.value?.exchanges ?? [])
const providerScopes = computed<string[]>(() => selectedProvider.value?.scopes ?? [])
const providerModes = computed<string[]>(() => selectedProvider.value?.modes ?? [])

// ---- 表单选择（草稿；创建批次时打快照） ----
const step = ref(1)
const productClasses = ref<string[]>([])
const exchanges = ref<string[]>([])
/** 范围形态（`''` = 未选；token 来自目录 scopes，不硬编码） */
const scopeKind = ref<string>('')
/** 指定交易日的日期（`YYYY-MM-DD`；仅 `trading_day` 用） */
const scopeDate = ref('')
const mode = ref<string>('')

// ---- 批次生命周期 ----
const phase = ref<Phase>('form')
/** 当前批次 id（创建响应 / 恢复批次时写入） */
const activeBatchId = ref<number | null>(null)
const batch = ref<ImportBatchHeader | null>(null)
const preview = ref<ImportPreview | null>(null)
/** 服务端给的轮询间隔（202 与 409 batch_busy 都会带；缺失时用兜底值） */
const pollAfterMs = ref(POLL_DEFAULT_MS)

const pollFailures = ref(0)
const pollError = ref('')
/** 提交结果核对中（`unconfirmed` 期间轮询到 committing 时保持未确认面板） */
const reconcilingCommit = ref(false)
/** 提交「结果未确认」时的说明（面板文案） */
const unconfirmedText = ref('')

const requestError = ref<{ text: string; hint: string } | null>(null)
/** 创建批次「结果未知」（超时 / 网络中断）：批次可能已创建，给「检查在途批次」入口 */
const createUnknownOutcome = ref(false)
/** 常驻行内提示（恢复批次 / 核对结果）；不弹 toast（ADR 0080 决策 4） */
const notice = ref('')
/** 恢复批次提示单独放，避免被步骤内的 notice 覆盖 */
const resumeNotice = ref('')

const cancelDialogOpen = ref(false)
const cancelling = ref(false)
const cancelError = ref<{ text: string; hint: string } | null>(null)
/** 取消成功时服务端回的实际清理行数（null = 非本次会话取消，不给数字） */
const discardedRows = ref<number | null>(null)

let pollTimer: ReturnType<typeof setTimeout> | null = null
/** 组件已卸载：在途 await 返回后不得再山排轮询 / 改状态（否则卸载后还会持续请求） */
let disposed = false

function clearPollTimer(): void {
  if (pollTimer !== null) {
    clearTimeout(pollTimer)
    pollTimer = null
  }
}

// ---- 展示派生 ----
const stepsVisible = computed<boolean>(
  () => phase.value === 'form' || phase.value === 'preview',
)

/**
 * 当前状态文案。
 *
 * `submitting` 阶段 batch.value 可能仍是提交前的 `ready`（提交请求在途 / busy 轮询刚开始），
 * 直接读它会短暂显示成「取数中」——这个阶段一律呈现「提交中」。
 */
const displayStatus = computed<string>(() => {
  if (phase.value === 'submitting') {
    return batch.value?.status === 'fetching' ? 'fetching' : 'committing'
  }
  if (batch.value !== null) return batch.value.status
  if (phase.value === 'polling') return 'fetching'
  return ''
})

const activeMode = computed<string>(() => batch.value?.mode ?? mode.value)
const activeScope = computed(() => {
  const fromBatch = batch.value?.request?.scope
  if (fromBatch !== undefined) return fromBatch
  if (scopeKind.value === 'latest') return buildScope('latest', '')
  if (scopeKind.value === 'trading_day' && isValidTradingDay(scopeDate.value)) {
    return buildScope('trading_day', scopeDate.value)
  }
  return undefined
})

/** 顶部常驻提示（恢复批次优先） */
const noticeText = computed<string>(() => resumeNotice.value || notice.value)

/** 连续轮询失败已达上限、自动刷新已停止（面板文案要与实现一致） */
const pollStopped = computed<boolean>(
  () => pollError.value !== '' && pollFailures.value >= POLL_MAX_CONSECUTIVE_FAILURES,
)

/** 「结果未确认」面板的核对说明：自动核对还在跑 / 已停，两种事实分开说 */
const reconcileHint = computed<string>(() => (pollStopped.value
  ? '自动核对已暂停（连续查询批次失败），请点「刷新批次状态」手动核对。'
  : '正在核对批次状态：确认已提交会显示「已提交」，确认未提交会回到预览可重新提交。'))

/** 失败批次是否还值得「调整选择后重试」（无数据权限 / 未确认这类重试无意义） */
const failureRetryable = computed<boolean>(() => failureAdvice.value?.retryable !== false)

/** 失败批次的可操作建议（`batch.failure` 为空时不给假原因） */
const failureAdvice = computed(() => {
  const failure = batch.value?.failure
  return failure === null || failure === undefined ? null : importFailureAdvice(failure.code)
})

/** 批次仍在途时禁止「重新开始」（否则会把在途批次留在后台没人管） */
const canRestart = computed<boolean>(() => !isInFlightStatus(displayStatus.value))

/** 第 4 步「下一步」判据：两个范围形态各自的有效性（trading_day 必须真日历日） */
const isScopeValid = computed<boolean>(() => {
  if (scopeKind.value === 'latest') return true
  return scopeKind.value === 'trading_day' && isValidTradingDay(scopeDate.value)
})

/** 当前步骤的「下一步」是否可用（服务端仍会兜底校验） */
const canNext = computed<boolean>(() => {
  switch (step.value) {
    case 1:
      return selectedProvider.value !== null && providerConfigured.value
    case 2:
      return productClasses.value.length > 0
    case 3:
      return exchanges.value.length > 0
    case 4:
      return isScopeValid.value
    case 5:
      return mode.value !== ''
    default:
      return false
  }
})

/** 只选期权时提示标的风险（契约 §2.12.2 品类级联：标的未入库的期权行会被整行拒绝） */
const optionWithoutFutures = computed<boolean>(
  () => productClasses.value.includes('option') && !productClasses.value.includes('futures'),
)

// ---- 提供商目录读取 ----

/** 提供商目录读失败文案（不回显服务端英文原文） */
function providerLoadErrorText(error: unknown): string {
  if (error instanceof ApiError) {
    if (error.status === 403) return '仅管理员可查看提供商目录'
    if (error.status >= 500) return '提供商目录读取失败，请检查服务器状态'
  }
  return '提供商目录读取失败，请重试'
}

async function loadProviders(): Promise<void> {
  initialized.value = true
  providersLoading.value = true
  providersError.value = ''
  try {
    const { providers: list } = await dataProvidersApi.getProviders()
    providers.value = list
    if (!list.some(item => item.id === selectedProviderId.value)) {
      selectedProviderId.value = list[0]?.id ?? ''
    }
  } catch (error: unknown) {
    providers.value = []
    providersError.value = providerLoadErrorText(error)
  } finally {
    providersLoading.value = false
  }
}

/**
 * 重连静默刷新提供商目录（#1235）：不置 `providersLoading`（否则模板会整块切到加载态，
 * 卸载在途批次 / 表单 / 预览并丢本地状态），失败时保留既有目录与错误提示；成功时更新
 * 目录并清 `providersError`（初次加载失败后可恢复）。
 */
async function refreshProvidersOnReconnect(): Promise<void> {
  try {
    const { providers: list } = await dataProvidersApi.getProviders()
    providers.value = list
    providersError.value = ''
    if (!list.some(item => item.id === selectedProviderId.value)) {
      selectedProviderId.value = list[0]?.id ?? ''
    }
  } catch {
    // 静默刷新失败：保留既有目录 / 错误提示，不改页面状态
  }
}

// ---- 批次状态应用 / 轮询 ----

/**
 * 提交成功后离开向导（#852）：成功面板已删除，改为记录跨路由结果并回数据浏览页。
 *
 * `disposed` 为真（组件已卸载）时不导航；`router.push` 的导航失败由 Vue Router 以
 * navigation failure 返回而不 reject，`void` 调用不会产生未处理的 rejection。
 */
async function navigateAfterCommit(): Promise<void> {
  if (disposed) return
  await router.push('/data')
}

/** 提供商 id → 目录里的展示名（目录没给就留空，不编造名字） */
function providerDisplayName(providerId: string): string {
  return providers.value.find(item => item.id === providerId)?.name ?? ''
}

/**
 * 把服务端已提交批次的汇总写进跨路由结果；summary 缺失时只导航，不编造零计数。
 *
 * 提供商名按**批次自己的 provider** 从目录解析——恢复的批次与当前选中项可能不是同一个，
 * 多提供商接入后不能拿选中项冒充；目录里找不到名字时留空，结果行会省掉「提供商」段。
 */
function recordCommitted(
  batchId: number,
  providerId: string,
  summary: ImportSummaryCounts | null,
  skipped?: ImportSkipCounts,
): void {
  if (summary === null) return
  importStore.recordCommitted({
    batchId,
    providerName: providerDisplayName(providerId),
    summary,
    // 跳过统计是批次头的事实（无跳过 = 缺省）：结果行据此区分「跳过导致 0 行」与
    // 「提供商没有数据」（#857 / 契约 §2.12.3）。
    skipped,
  })
}

/** 把详情响应应用到向导状态：终态面板，其余按状态继续轮询（唯一的状态收敛点） */
function applyBatchDetail(detail: ImportBatchDetailResponse): void {
  clearPollTimer()
  batch.value = detail.batch
  activeBatchId.value = detail.batch.batch_id
  const status = detail.batch.status

  if (status === 'ready') {
    // 预览就绪：进入第 6 步；`preview` 缺失是服务端异常，面板会提示重新拉取
    preview.value = detail.preview ?? null
    if (reconcilingCommit.value) {
      reconcilingCommit.value = false
      unconfirmedText.value = ''
      notice.value = '核对结果：提交没有生效，批次已回到就绪，可以重新预览后再提交。'
    }
    phase.value = 'preview'
    step.value = TOTAL_STEPS
    return
  }
  if (status === 'committed') {
    preview.value = null
    if (reconcilingCommit.value) {
      reconcilingCommit.value = false
      unconfirmedText.value = ''
      notice.value = '核对结果：批次已提交（提交请求当时未确认，现已核对为成功）。'
    }
    // #852：成功不再是本页终态——记录结果后回数据浏览页（常驻行内文本呈现，不弹 toast）。
    // applyBatchDetail 是同步函数（被 pollBatch 调用），导航用 void 调用避免未处理 rejection。
    recordCommitted(
      detail.batch.batch_id,
      detail.batch.provider,
      detail.batch.summary,
      detail.batch.skipped,
    )
    void navigateAfterCommit()
    return
  }
  if (status === 'discarded' || status === 'abandoned') {
    preview.value = null
    phase.value = 'cancelled'
    return
  }
  if (status === 'failed') {
    preview.value = null
    phase.value = 'failed'
    return
  }
  // fetching / committing：按状态继续轮询；提交核对期间保持「未确认」面板
  if (reconcilingCommit.value) {
    phase.value = 'unconfirmed'
    schedulePoll()
    return
  }
  phase.value = status === 'committing' ? 'submitting' : 'polling'
  schedulePoll()
}

function schedulePoll(delay: number = pollAfterMs.value): void {
  if (disposed) return
  clearPollTimer()
  pollTimer = setTimeout(() => {
    pollTimer = null
    void pollBatch()
  }, Math.max(0, delay))
}

/** 轮询详情（读端点；每次读取服务端都会重算预览与 market_version） */
async function pollBatch(): Promise<void> {
  const id = activeBatchId.value
  if (disposed || id === null) return
  try {
    const detail = await dataImportApi.getBatch(id)
    if (disposed) return
    pollFailures.value = 0
    pollError.value = ''
    applyBatchDetail(detail)
  } catch (error: unknown) {
    if (disposed) return
    pollFailures.value += 1
    pollError.value = pollErrorText(error)
    if (pollFailures.value >= POLL_MAX_CONSECUTIVE_FAILURES) {
      clearPollTimer()
      return
    }
    schedulePoll()
  }
}

/**
 * 消费 `409 batch_busy` 错误体里的**真实批次状态与轮询间隔**（契约 §2.12.4）。
 *
 * 不读它会用提交前的旧本地状态判断面板文案、并按固定间隔轮询——契约明确要求按服务端
 * 返回的 `poll_after_ms` 轮询。
 */
function applyBusyHint(error: unknown): void {
  if (!(error instanceof ApiError)) return
  const body = error.body
  const status = body?.status
  if (typeof status === 'string' && isInFlightStatus(status) && batch.value !== null) {
    batch.value = { ...batch.value, status: status as ImportBatchStatus }
  }
  const poll = body?.poll_after_ms
  if (typeof poll === 'number' && poll > 0) pollAfterMs.value = poll
}

/** 立即拉一次批次状态（用户点「刷新状态」；不影响轮询语义） */
function pollNow(): void {
  clearPollTimer()
  pollFailures.value = 0
  pollError.value = ''
  void pollBatch()
}

/**
 * 刷新后恢复在途批次（契约 §2.12.3：列表端点的用途）。
 *
 * 只恢复 fetching / ready / committing —— 终态批次不自动恢复（否则每次进页都看到旧结果）。
 * 手动触发（创建请求超时后「检查在途批次」）时，没有候选批次会给明确提示。
 */
async function resumeInFlightBatch(manual = false): Promise<void> {
  if (phase.value !== 'form') return
  resumeNotice.value = ''
  try {
    const { batches } = await dataImportApi.listBatches(20)
    const candidate = batches.find(
      item => item.status === 'ready' || isInFlightStatus(item.status),
    )
    if (candidate === undefined) {
      if (manual) resumeNotice.value = '没有正在进行的导入批次'
      return
    }
    const detail = await dataImportApi.getBatch(candidate.batch_id)
    applyBatchDetail(detail)
    resumeNotice.value = `已恢复批次 #${candidate.batch_id}（${batchStatusLabel(candidate.status)}）`
  } catch {
    if (manual) resumeNotice.value = '检查在途批次失败，请稍后重试'
  }
}

// ---- 表单导航 ----

function goBack(): void {
  if (phase.value !== 'form' || step.value <= 1) return
  step.value -= 1
  requestError.value = null
}

function goNext(): void {
  if (phase.value !== 'form' || !canNext.value || step.value >= TOTAL_STEPS) return
  step.value += 1
  requestError.value = null
  createUnknownOutcome.value = false
}

/** 点击已完成步骤可回退（只允许回退，不允许跳过未完成校验） */
function goToStep(target: number): void {
  if (phase.value !== 'form') return
  if (target < step.value) {
    step.value = target
    requestError.value = null
  }
}

function selectAllExchanges(): void {
  exchanges.value = [...providerExchanges.value]
}

function clearExchanges(): void {
  exchanges.value = []
}

/** 重置表单选择（保留提供商选择——同一家提供商再导一次的典型场景） */
function resetSelections(): void {
  productClasses.value = []
  exchanges.value = []
  scopeKind.value = ''
  scopeDate.value = ''
  mode.value = ''
}

// ---- 创建批次 / 取数 ----

async function createBatch(): Promise<void> {
  const provider = selectedProvider.value
  if (provider === null || !canNext.value || phase.value !== 'form') return
  requestError.value = null
  createUnknownOutcome.value = false
  notice.value = ''
  resumeNotice.value = ''
  phase.value = 'creating'
  const request: CreateImportBatchRequest = {
    provider: provider.id,
    product_classes: [...productClasses.value],
    exchanges: [...exchanges.value],
    scope: buildScope(scopeKind.value as 'latest' | 'trading_day', scopeDate.value),
    mode: mode.value,
  }
  try {
    const result = await dataImportApi.createBatch(request)
    activeBatchId.value = result.batch_id
    batch.value = null
    pollAfterMs.value = result.poll_after_ms > 0 ? result.poll_after_ms : POLL_DEFAULT_MS
    pollFailures.value = 0
    pollError.value = ''
    phase.value = 'polling'
    schedulePoll(pollAfterMs.value)
  } catch (error: unknown) {
    const info = createBatchErrorInfo(error)
    requestError.value = { text: info.text, hint: info.hint }
    createUnknownOutcome.value = info.unknownOutcome
    phase.value = 'form'
    step.value = 5
    if (info.providerNotConfigured) void loadProviders()
  }
}

// ---- 提交 / 取消 ----

/** 重新拉预览（`preview_stale` 的唯一恢复路径；也用于用户手动「重新计算预览」） */
async function refreshPreview(noticeTextAfter: string, noticeHint: string): Promise<void> {
  const id = activeBatchId.value
  if (id === null) return
  if (noticeTextAfter !== '') requestError.value = { text: noticeTextAfter, hint: noticeHint }
  try {
    const detail = await dataImportApi.getBatch(id)
    applyBatchDetail(detail)
  } catch {
    phase.value = 'preview'
    requestError.value = {
      text: noticeTextAfter === '' ? '刷新预览失败' : noticeTextAfter,
      hint: `${noticeHint}（重新拉取预览也失败了，请点「重新计算预览」重试。）`,
    }
  }
}

async function submit(): Promise<void> {
  const id = activeBatchId.value
  const current = preview.value
  if (id === null || current === null || phase.value !== 'preview') return
  requestError.value = null
  notice.value = ''
  phase.value = 'submitting'
  try {
    const result = await dataImportApi.commitBatch(id, {
      market_version: current.market_version,
    })
    // #852：提交成功不展示成功面板——结果写进跨路由 store，紧接着回数据浏览页由结果行呈现。
    // summary 为 null 是服务端未回读计数的罕见形态：不编造零计数，只导航（明细看消息中心）。
    // 提交响应只有 summary（契约 §2.12.4）；跳过统计取自已加载的批次详情。
    recordCommitted(
      id,
      selectedProvider.value?.id ?? '',
      result.summary,
      batch.value?.skipped,
    )
    preview.value = null
  } catch (error: unknown) {
    const info = commitErrorInfo(error)
    if (info.kind === 'busy') {
      // 正在处理中：按服务端给的间隔轮询，不得连续重发写请求（契约 §2.12.4）
      applyBusyHint(error)
      phase.value = 'submitting'
      notice.value = info.hint
      schedulePoll()
      return
    }
    if (info.kind === 'unconfirmed') {
      // 结果未确认：不得说成功、不得自动重试；保持面板并轮询核对（可能已提交）
      reconcilingCommit.value = true
      unconfirmedText.value = info.text
      phase.value = 'unconfirmed'
      requestError.value = null
      schedulePoll(0)
      return
    }
    if (info.rePreview) {
      phase.value = 'preview'
      await refreshPreview(info.text, info.hint)
      return
    }
    phase.value = 'preview'
    requestError.value = { text: info.text, hint: info.hint }
    // 失败分支停在本页（可改参数重试 / 取消）；只有成功路径才导航离开
    return
  }
  await navigateAfterCommit()
}

function openCancelDialog(): void {
  cancelError.value = null
  cancelDialogOpen.value = true
}

async function confirmCancel(): Promise<void> {
  const id = activeBatchId.value
  if (id === null || cancelling.value) return
  cancelling.value = true
  cancelError.value = null
  try {
    const result = await dataImportApi.cancelBatch(id)
    discardedRows.value = result.discarded_rows
    cancelDialogOpen.value = false
    clearPollTimer()
    preview.value = null
    phase.value = 'cancelled'
  } catch (error: unknown) {
    const info = cancelErrorInfo(error)
    if (info.kind === 'busy') {
      // 在途不提供中止（契约 §2.12.5）：关掉对话框转入轮询，稍后再取消
      cancelDialogOpen.value = false
      applyBusyHint(error)
      notice.value = info.hint
      phase.value = batch.value?.status === 'fetching' ? 'polling' : 'submitting'
      schedulePoll()
      return
    }
    cancelError.value = { text: info.text, hint: info.hint }
  } finally {
    cancelling.value = false
  }
}

// ---- 收尾动作 ----

/**
 * 清掉当前批次回到表单。
 * `keepSelections = true` 用于「调整参数后重试」（失败 / 未确认核对后的路径）。
 */
function backToForm(keepSelections: boolean): void {
  clearPollTimer()
  activeBatchId.value = null
  batch.value = null
  preview.value = null
  pollFailures.value = 0
  pollError.value = ''
  requestError.value = null
  createUnknownOutcome.value = false
  cancelError.value = null
  notice.value = ''
  resumeNotice.value = ''
  unconfirmedText.value = ''
  reconcilingCommit.value = false
  discardedRows.value = null
  phase.value = 'form'
  step.value = 1
  if (!keepSelections) resetSelections()
}

/** 未确认面板的「重新开始」：批次可能仍在 committing，必须先核对到终态才允许 */
function restartAfterReconcile(): void {
  if (!canRestart.value) return
  backToForm(false)
}

/** 重连数据面恢复注销函数（#1235：组件卸载后不再触发刷新） */
let disposeRecovery: (() => void) | null = null

onMounted(() => {
  // 重连数据面恢复（#1235 / ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条）：
  // 静默重拉提供商目录恢复 providersError（不切整页加载态）；仅在轮询报错（pollError 非空）
  // 且批次在途时触发一次 pollNow 恢复 pollError（健康轮询不额外查批次；不重置 phase/batch/表单草稿）。
  disposeRecovery = registerDataRecoverySource({
    id: 'data-import-wizard',
    isInitialized: () => initialized.value,
    refresh: async () => {
      await refreshProvidersOnReconnect()
      if (
        activeBatchId.value !== null
        && pollError.value !== ''
        && (phase.value === 'polling' || phase.value === 'submitting' || phase.value === 'unconfirmed')
      ) {
        pollNow()
      }
    },
  })
  void (async () => {
    await loadProviders()
    if (providers.value.length > 0) await resumeInFlightBatch()
  })()
})

onBeforeUnmount(() => {
  disposeRecovery?.()
  disposeRecovery = null
  disposed = true
  clearPollTimer()
})
</script>

<template>
  <!-- 整页内容容器（#852）：向导已是一整页，组件不再自带卡片外壳与标题（页头有唯一 h1） -->
  <section class="import-wizard" data-test="import-wizard">
    <p class="import-wizard__lead">
      从数据提供商拉取合约元数据，<strong>先预览、确认后才写库</strong>。
      这是应急 / 补历史 / 修库手段，不是采集通道——主力合约来源仍是 CTP。
      <strong>取消只清理暂存数据，不会改动数据库。</strong>
    </p>

    <!-- 常驻提示（恢复批次 / 核对结果）：写操作反馈不弹 toast（ADR 0080 决策 4） -->
    <p
      v-if="noticeText"
      class="ds-alert ds-alert--info import-wizard__notice"
      role="status"
      data-test="import-notice"
    >
      <span class="ds-alert__icon"><Icon name="info" :size="16" /></span>
      <span>{{ noticeText }}</span>
    </p>

    <div
      v-if="providersLoading"
      class="import-wizard__status"
      role="status"
      aria-live="polite"
      data-test="import-wizard-loading"
    >加载提供商目录...</div>

    <div
      v-else-if="providersError"
      class="import-wizard__load-error"
      data-test="import-wizard-load-error"
    >
      <div class="ds-alert ds-alert--danger" role="alert">
        <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
        <span>{{ providersError }}</span>
      </div>
      <button
        class="ds-btn ds-btn--secondary ds-btn--sm import-wizard__retry"
        type="button"
        data-test="import-wizard-retry"
        @click="loadProviders"
      >重试</button>
    </div>

    <template v-else>
      <!-- ---------- 进行中：创建批次（POST 在途） ---------- -->
      <div
        v-if="phase === 'creating'"
        class="import-wizard__panel"
        role="status"
        aria-live="polite"
        data-test="import-creating"
      >
        <StatusIndicator :current="0" :max="0" loading-text="正在创建批次并启动取数" />
        <p class="import-wizard__panel-text">
          批次创建后会由数据提供商工具的子进程执行取数；本页随后的状态会按服务端给出的间隔轮询。
        </p>
      </div>

      <!-- ---------- 进行中：取数 / 提交轮询 ---------- -->
      <div
        v-else-if="phase === 'polling' || phase === 'submitting'"
        class="import-wizard__panel"
        data-test="import-in-progress"
      >
        <div class="import-wizard__panel-head">
          <StatusIndicator
            :current="0"
            :max="0"
            :loading-text="displayStatus === 'committing' ? '正在提交（写入合约表）' : '正在取数'"
          />
          <span class="ds-tag import-wizard__batch-tag" data-test="import-batch-id">
            批次 #{{ activeBatchId }}
          </span>
        </div>
        <p v-if="displayStatus === 'committing'" class="import-wizard__panel-text">
          提交由数据提供商工具在子进程中执行，<strong>单事务</strong>：失败则合约表一行不改。
          请勿重复点击提交或关闭服务；拿到确定结果后本页会自动切换。
        </p>
        <p v-else class="import-wizard__panel-text">
          取数在子进程中执行，通常需要数十秒到数分钟。可以离开本页，稍后回来会自动恢复这个批次；
          取数期间不提供中止，批次会自然进入「就绪」或「失败」。
        </p>
        <dl class="import-wizard__facts">
          <div class="import-wizard__fact">
            <dt>模式</dt>
            <dd>{{ modeLabel(activeMode) }}</dd>
          </div>
          <div class="import-wizard__fact">
            <dt>范围</dt>
            <dd>{{ describeScope(activeScope) }}</dd>
          </div>
        </dl>
        <div v-if="pollError" class="ds-alert ds-alert--warning" role="status">
          <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
          <span>
            {{ pollError }}<template v-if="pollStopped">（已停止自动刷新，可手动刷新状态）</template>
            <template v-else>（正在自动重试…）</template>
          </span>
        </div>
        <div class="import-wizard__panel-actions">
          <button
            class="ds-btn ds-btn--secondary ds-btn--sm"
            type="button"
            data-test="import-poll-now"
            @click="pollNow"
          >刷新状态</button>
        </div>
      </div>

      <!-- ---------- 提交结果未确认（不得说成功、不得自动重试） ---------- -->
      <div
        v-else-if="phase === 'unconfirmed'"
        class="import-wizard__panel"
        data-test="import-unconfirmed"
      >
        <div class="ds-alert ds-alert--warning" role="alert">
          <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
          <div>
            <div class="ds-alert__title">{{ unconfirmedText || '提交结果未确认' }}</div>
            <div class="ds-alert__desc">
              没有拿到确定结论，<strong>不能视为已提交</strong>，也不会自动重试。
              {{ reconcileHint }}
              <template v-if="batch">当前状态：{{ batchStatusLabel(batch.status) }}。</template>
            </div>
          </div>
        </div>
        <dl class="import-wizard__facts">
          <div class="import-wizard__fact">
            <dt>批次</dt>
            <dd>#{{ activeBatchId }}</dd>
          </div>
          <div class="import-wizard__fact">
            <dt>模式</dt>
            <dd>{{ modeLabel(activeMode) }}</dd>
          </div>
        </dl>
        <div class="import-wizard__panel-actions">
          <button
            class="ds-btn ds-btn--secondary ds-btn--sm"
            type="button"
            data-test="import-poll-now"
            @click="pollNow"
          >刷新批次状态</button>
          <button
            v-if="canRestart"
            class="ds-btn ds-btn--tertiary ds-btn--sm"
            type="button"
            data-test="import-restart"
            @click="restartAfterReconcile"
          >重新开始</button>
        </div>
      </div>

      <!-- ---------- 终态：失败（按分类给可操作建议） ---------- -->
      <div
        v-else-if="phase === 'failed'"
        class="import-wizard__panel"
        data-test="import-failed"
      >
        <div class="ds-alert ds-alert--danger" role="alert">
          <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
          <div>
            <div class="ds-alert__title" data-test="import-failed-title">
              {{ failureAdvice?.title ?? '导入失败' }}
            </div>
            <div class="ds-alert__desc" data-test="import-failed-hint">
              {{ failureAdvice?.hint ?? '查看 dzweb 日志排查。' }}
            </div>
            <div
              v-if="failureAdvice?.reconfigurable"
              class="ds-alert__desc"
              data-test="import-failed-reconfigure"
            >先修正「数据提供商凭据」页的配置，再回到这里重新取数。</div>
          </div>
        </div>
        <dl class="import-wizard__facts">
          <div class="import-wizard__fact">
            <dt>批次</dt>
            <dd>#{{ activeBatchId }}</dd>
          </div>
          <div v-if="batch?.failure" class="import-wizard__fact">
            <dt>错误码</dt>
            <dd><code class="import-wizard__code" data-test="import-failed-code">{{ batch.failure.code }}</code></dd>
          </div>
          <div class="import-wizard__fact">
            <dt>合约表</dt>
            <dd>未改动</dd>
          </div>
        </dl>
        <div class="import-wizard__panel-actions">
          <button
            v-if="failureRetryable"
            class="ds-btn ds-btn--secondary ds-btn--sm"
            type="button"
            data-test="import-adjust"
            @click="backToForm(true)"
          >调整选择后重试</button>
          <span
            v-else
            class="import-wizard__hint"
            data-test="import-failed-no-retry"
          >这个错误重试没有意义——先按上面的建议处理（修正凭据 / 开通数据权限 / 收窄范围）。</span>
          <button
            class="ds-btn ds-btn--tertiary ds-btn--sm"
            type="button"
            data-test="import-restart"
            @click="backToForm(false)"
          >重新开始</button>
        </div>
      </div>

      <!-- ---------- 终态：已取消（数据库保持原样） ---------- -->
      <div
        v-else-if="phase === 'cancelled'"
        class="import-wizard__panel"
        data-test="import-cancelled"
      >
        <div class="ds-alert ds-alert--info" role="status">
          <span class="ds-alert__icon"><Icon name="info" :size="16" /></span>
          <div>
            <div class="ds-alert__title">已取消：数据库保持原样</div>
            <div class="ds-alert__desc" data-test="import-cancelled-text">
              这次导入的暂存数据已清理<template v-if="discardedRows !== null">（{{ discardedRows }} 行）</template>，
              合约表一行都没有改动。
            </div>
          </div>
        </div>
        <div class="import-wizard__panel-actions">
          <button
            class="ds-btn ds-btn--primary ds-btn--sm"
            type="button"
            data-test="import-restart"
            @click="backToForm(true)"
          >重新开始</button>
        </div>
      </div>

      <!-- ---------- 表单 / 预览：步骤条 + 步骤体 + 导航（#852 整页形态） ---------- -->
      <template v-else>
        <!-- 手机（<768）：顶部「第 N / 6 步」；桌面/平板由左侧竖向步骤条承载进度 -->
        <header class="import-wizard__mobile-head" data-test="import-mobile-progress">
          第 {{ step }} / {{ TOTAL_STEPS }} 步
        </header>
        <div v-if="stepsVisible" class="import-wizard__layout">
          <nav class="import-wizard__rail" aria-label="导入向导步骤">
            <ol class="import-wizard__steps">
              <li
                v-for="item in WIZARD_STEPS"
                :key="item.index"
                class="import-wizard__step"
                :class="{
                  'import-wizard__step--active': step === item.index,
                  'import-wizard__step--done': step > item.index,
                }"
                :aria-current="step === item.index ? 'step' : undefined"
              >
                <button
                  class="import-wizard__step-btn"
                  type="button"
                  :disabled="phase !== 'form' || item.index >= step"
                  :data-test="`import-step-${item.index}`"
                  @click="goToStep(item.index)"
                >
                  <span class="import-wizard__step-index" aria-hidden="true">
                    <Icon v-if="step > item.index" name="check" :size="12" />
                    <template v-else>{{ item.index }}</template>
                  </span>
                  <span class="import-wizard__step-title">{{ item.title }}</span>
                </button>
              </li>
            </ol>
          </nav>

          <div class="import-wizard__main">
          <p
            v-if="requestError"
            class="ds-alert ds-alert--danger import-wizard__error"
            role="alert"
            data-test="import-error"
          >
            <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
            <span>
              <strong>{{ requestError.text }}</strong>
              <br>{{ requestError.hint }}
            </span>
          </p>
          <!-- 创建请求结果未知（超时 / 网络中断）：批次可能已创建，先核对在途批次再决定 -->
          <button
            v-if="createUnknownOutcome"
            class="ds-btn ds-btn--secondary ds-btn--sm import-wizard__recheck"
            type="button"
            data-test="import-recheck"
            @click="resumeInFlightBatch(true)"
          >检查在途批次</button>

          <!-- 第 1 步：提供商 -->
          <section v-if="step === 1" class="import-wizard__section" data-test="import-panel-provider">
            <p class="import-wizard__section-lead">
              选择数据提供商。凭据由「数据提供商凭据」页维护；未配置时导入会被服务端拒绝。
            </p>
            <ul class="import-wizard__options" role="radiogroup" aria-label="数据提供商">
              <li v-for="item in providers" :key="item.id" class="import-wizard__option-item">
                <label
                  class="ds-radio import-wizard__option"
                  :class="{ 'import-wizard__option--selected': selectedProviderId === item.id }"
                >
                  <input
                    v-model="selectedProviderId"
                    type="radio"
                    name="import-provider"
                    :value="item.id"
                    :data-test="`import-provider-${item.id}`"
                  >
                  <span class="ds-radio__dot"></span>
                  <span class="import-wizard__option-body">
                    <span class="import-wizard__option-head">
                      <span class="import-wizard__option-title">{{ item.name }}</span>
                      <span class="ds-tag">{{ item.id }}</span>
                      <span
                        class="ds-tag"
                        :class="`ds-tag--${DATA_PROVIDER_STATUS_META[item.status].tone}`"
                        :data-test="`import-provider-state-${item.id}`"
                      >{{ DATA_PROVIDER_STATUS_META[item.status].text }}</span>
                      <span v-if="item.sdk_version" class="ds-tag">SDK {{ item.sdk_version }}</span>
                    </span>
                    <span class="import-wizard__option-desc">
                      {{ item.status === 'configured'
                        ? '凭据已就绪，可以继续选择品类。'
                        : item.status === 'corrupt'
                          ? '配置损坏：配置文件无法解析，需先到「数据提供商凭据」页修复（原因见那里）。'
                          : '凭据未配置：需要先填终端地址与访问令牌。' }}
                    </span>
                  </span>
                </label>
              </li>
            </ul>
            <!-- 配置损坏：展示服务端保留的 config_error 原文（#851 已把它投影到目录里），
                 并明确「未修复时服务端必拒」这一确定失败语义，避免用户反复点取数 -->
            <div
              v-if="selectedProvider && selectedProvider.status === 'corrupt'"
              class="ds-alert ds-alert--danger import-wizard__inline-alert"
              data-test="import-provider-corrupt"
            >
              <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
              <div>
                <div class="ds-alert__title">提供商配置损坏</div>
                <div class="ds-alert__desc">
                  配置文件无法解析：<code
                    class="import-wizard__code"
                    data-test="import-provider-corrupt-reason"
                  >{{ selectedProvider.config_error }}</code>
                  去「数据提供商凭据」页展开该行查看原因并修复，然后回到这里刷新。
                  未修复时发起取数会被服务端拒绝（<code class="import-wizard__code">provider_not_configured</code>），
                  不会产生任何数据改动。
                </div>
              </div>
            </div>
            <div
              v-else-if="selectedProvider && !providerConfigured"
              class="ds-alert ds-alert--warning import-wizard__inline-alert"
              data-test="import-provider-unconfigured"
            >
              <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
              <div>
                <div class="ds-alert__title">先配置提供商凭据</div>
                <div class="ds-alert__desc">
                  在「数据提供商凭据」页填写终端地址与访问令牌并保存，然后回到这里继续。
                  未配置时发起取数会被服务端拒绝（<code class="import-wizard__code">provider_not_configured</code>），
                  不会产生任何数据改动。
                </div>
              </div>
            </div>
          </section>

          <!-- 第 2 步：品类（禁用品类可见地说明原因，不是静默隐藏） -->
          <section v-if="step === 2" class="import-wizard__section" data-test="import-panel-product">
            <p class="import-wizard__section-lead">
              选择要导入的合约品类。品类决定写哪些行：补期权时若不同时选期货，标的不在库内的期权行会被整行拒绝。
            </p>
            <ul class="import-wizard__options" aria-label="可导入的合约品类">
              <li v-for="classId in providerProductClasses" :key="classId" class="import-wizard__option-item">
                <label
                  class="ds-check import-wizard__option"
                  :class="{ 'import-wizard__option--selected': productClasses.includes(classId) }"
                >
                  <input
                    v-model="productClasses"
                    type="checkbox"
                    :value="classId"
                    :data-test="`import-product-${classId}`"
                  >
                  <span class="ds-check__box"></span>
                  <span class="import-wizard__option-body">
                    <span class="import-wizard__option-head">
                      <span class="import-wizard__option-title">{{ productClassLabel(classId) }}</span>
                      <span class="ds-tag">{{ classId }}</span>
                    </span>
                    <span class="import-wizard__option-desc">{{ productClassDescription(classId) }}</span>
                  </span>
                </label>
              </li>
              <!-- 禁用品类：可见、可读地说明代价（AC「禁用并可见地说明原因」） -->
              <li
                v-for="disabled in providerDisabledProductClasses"
                :key="disabled.id"
                class="import-wizard__option-item"
              >
                <label
                  class="ds-check import-wizard__option import-wizard__option--disabled"
                  :data-test="`import-product-disabled-${disabled.id}`"
                >
                  <input type="checkbox" disabled>
                  <span class="ds-check__box"></span>
                  <span class="import-wizard__option-body">
                    <span class="import-wizard__option-head">
                      <span class="import-wizard__option-title">{{ productClassLabel(disabled.id) }}</span>
                      <span class="ds-tag ds-tag--warning">不可导入</span>
                      <span class="ds-tag">{{ disabled.id }}</span>
                    </span>
                    <span class="import-wizard__option-desc" data-test="import-product-disabled-reason">
                      {{ disabledProductClassText(disabled.reason) }}
                    </span>
                  </span>
                </label>
              </li>
            </ul>
            <p v-if="optionWithoutFutures" class="import-wizard__hint import-wizard__hint--warn">
              只选了期权：标的合约若既不在本批暂存、也不在目标库，这些期权行会被整行拒绝（被拒绝原因归类为
              <code class="import-wizard__code">underlying_unresolved</code>）。补期权链建议同时选期货。
            </p>
          </section>

          <!-- 第 3 步：交易所 -->
          <section v-if="step === 3" class="import-wizard__section" data-test="import-panel-exchange">
            <div class="import-wizard__section-head">
              <p class="import-wizard__section-lead">选择要导入的交易所（可多选）。</p>
              <div class="import-wizard__section-actions">
                <button
                  class="ds-btn ds-btn--tertiary ds-btn--sm"
                  type="button"
                  data-test="import-exchange-all"
                  @click="selectAllExchanges"
                >全选</button>
                <button
                  class="ds-btn ds-btn--tertiary ds-btn--sm"
                  type="button"
                  data-test="import-exchange-clear"
                  @click="clearExchanges"
                >清空</button>
              </div>
            </div>
            <ul class="import-wizard__chips" aria-label="交易所">
              <li v-for="exchange in providerExchanges" :key="exchange">
                <label
                  class="ds-check import-wizard__chip"
                  :class="{ 'import-wizard__chip--selected': exchanges.includes(exchange) }"
                >
                  <input
                    v-model="exchanges"
                    type="checkbox"
                    :value="exchange"
                    :data-test="`import-exchange-${exchange}`"
                  >
                  <span class="ds-check__box"></span>
                  <span class="import-wizard__chip-name">{{ exchangeLabel(exchange) }}</span>
                  <span class="import-wizard__chip-id">{{ exchange }}</span>
                </label>
              </li>
            </ul>
          </section>

          <!-- 第 4 步：范围（两种形态用不同控件表达，不用同一个输入框含糊表达） -->
          <section v-if="step === 4" class="import-wizard__section" data-test="import-panel-scope">
            <p class="import-wizard__section-lead">
              选择取数范围。这两个选项是<strong>不同语义</strong>，不是「最近 / 全部」的粒度差别。
            </p>
            <ul class="import-wizard__options" role="radiogroup" aria-label="取数范围">
              <li v-for="kind in providerScopes" :key="kind" class="import-wizard__option-item">
                <label
                  class="ds-radio import-wizard__option"
                  :class="{ 'import-wizard__option--selected': scopeKind === kind }"
                >
                  <input
                    v-model="scopeKind"
                    type="radio"
                    name="import-scope"
                    :value="kind"
                    :data-test="`import-scope-${kind}`"
                  >
                  <span class="ds-radio__dot"></span>
                  <span class="import-wizard__option-body">
                    <span class="import-wizard__option-head">
                      <span class="import-wizard__option-title">{{ scopeKindLabel(kind) }}</span>
                      <span class="ds-tag">{{ kind }}</span>
                    </span>
                    <span class="import-wizard__option-desc">{{ scopeDescription(kind) }}</span>
                  </span>
                </label>
              </li>
            </ul>
            <div
              v-if="scopeKind === 'trading_day'"
              class="import-wizard__field"
              data-test="import-scope-day"
            >
              <label class="import-wizard__field-label" :for="fieldId('trading-day')">交易日</label>
              <div class="ds-input import-wizard__date-input">
                <input
                  :id="fieldId('trading-day')"
                  v-model="scopeDate"
                  type="date"
                  data-test="import-scope-date"
                >
              </div>
              <span class="import-wizard__hint">
                只导入该交易日仍然存活的合约；日期超出账号授权范围会失败并提示收窄范围（可重试的参数问题）。
              </span>
            </div>
          </section>

          <!-- 第 5 步：模式 -->
          <section v-if="step === 5" class="import-wizard__section" data-test="import-panel-mode">
            <p class="import-wizard__section-lead">
              选择写入模式。两种模式都<strong>不会删除任何现有行</strong>，库里没有的合约在两种模式下都会新增。
            </p>
            <ul class="import-wizard__options" role="radiogroup" aria-label="写入模式">
              <li v-for="modeId in providerModes" :key="modeId" class="import-wizard__option-item">
                <label
                  class="ds-radio import-wizard__option"
                  :class="{ 'import-wizard__option--selected': mode === modeId }"
                >
                  <input
                    v-model="mode"
                    type="radio"
                    name="import-mode"
                    :value="modeId"
                    :data-test="`import-mode-${modeId}`"
                  >
                  <span class="ds-radio__dot"></span>
                  <span class="import-wizard__option-body">
                    <span class="import-wizard__option-head">
                      <span class="import-wizard__option-title">{{ modeLabel(modeId) }}</span>
                      <span class="ds-tag">{{ modeId }}</span>
                    </span>
                    <span class="import-wizard__option-desc">{{ modeDescription(modeId) }}</span>
                  </span>
                </label>
              </li>
            </ul>
            <p class="import-wizard__hint">
              <code class="import-wizard__code">step_size</code> 是平台常量，两种模式下都不参与替换；
              已到期合约的字段判定按数据库当前状态做。
            </p>
          </section>

          <!-- 第 6 步：预览（四类计数 + 拒绝原因分类），在此决定提交或取消 -->
          <section v-if="step === TOTAL_STEPS" class="import-wizard__section" data-test="import-panel-preview">
            <div class="import-wizard__section-head">
              <p class="import-wizard__section-lead">
                下面是服务端按当前库重算的预览。<strong>提交前数据库没有任何改动</strong>；
                取消只会清理暂存数据。
              </p>
              <button
                class="ds-btn ds-btn--tertiary ds-btn--sm"
                type="button"
                data-test="import-refresh-preview"
                @click="refreshPreview('', '')"
              >重新计算预览</button>
            </div>
            <ImportPreviewPanel
              v-if="preview"
              :preview="preview"
              :mode="activeMode"
              :skipped="batch?.skipped ?? null"
            />
            <div v-else class="import-wizard__status" role="status">
              预览加载中...若长时间没有出现，请点「重新计算预览」。
            </div>
            <div class="ds-alert ds-alert--info import-wizard__inline-alert" role="note">
              <span class="ds-alert__icon"><Icon name="info" :size="16" /></span>
              <div class="ds-alert__desc">
                提交会把暂存<strong>单事务</strong>应用到合约表（失败则一行不改）；
                取消只删除暂存，<strong>不会改动数据库</strong>。
                若预览之后库数据被别的进程改过，提交会被拒绝并要求重新预览——不会基于过期预览写库。
              </div>
            </div>
          </section>
          </div>
        </div>

        <footer class="import-wizard__footer">
          <span class="import-wizard__nav-progress">第 {{ step }} / {{ TOTAL_STEPS }} 步</span>
          <div class="import-wizard__nav-actions">
            <button
              v-if="step > 1 && phase === 'form'"
              class="ds-btn ds-btn--secondary"
              type="button"
              data-test="import-back"
              @click="goBack"
            >上一步</button>
            <button
              v-if="step < TOTAL_STEPS - 1"
              class="ds-btn ds-btn--primary"
              type="button"
              :disabled="!canNext"
              data-test="import-next"
              @click="goNext"
            >下一步</button>
            <button
              v-else-if="step === TOTAL_STEPS - 1"
              class="ds-btn ds-btn--primary"
              type="button"
              :disabled="!canNext"
              data-test="import-fetch"
              @click="createBatch"
            >开始取数</button>
            <template v-else>
              <button
                class="ds-btn ds-btn--secondary"
                type="button"
                data-test="import-cancel-open"
                @click="openCancelDialog"
              >取消导入（不改动数据库）</button>
              <button
                class="ds-btn ds-btn--primary"
                type="button"
                :disabled="preview === null"
                data-test="import-submit"
                @click="submit"
              >提交导入（写入合约表）</button>
            </template>
          </div>
        </footer>
      </template>
    </template>

    <!-- 取消确认：破坏性动作每次确认（同数据浏览器删行口径），并显式写清「不改库」 -->
    <Modal :open="cancelDialogOpen" title="取消这次导入" @close="cancelDialogOpen = false">
      <div data-test="import-cancel-dialog">
        <p class="import-wizard__dialog-text">
          取消只清理这次导入的<strong>暂存数据</strong>，<strong>不会改动数据库</strong>——合约表一行都不会变。
        </p>
        <p v-if="preview" class="import-wizard__dialog-text" data-test="import-cancel-preview">
          当前预览里的改动都不会发生：新增 {{ preview.insert }} 行 / 可补 {{ preview.fill }} 行 /
          无变化 {{ preview.unchanged }} 行 / 拒绝 {{ preview.reject }} 行。
        </p>
        <div v-if="cancelError" class="ds-alert ds-alert--danger import-wizard__inline-alert" role="alert">
          <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
          <span>{{ cancelError.text }}：{{ cancelError.hint }}</span>
        </div>
      </div>
      <template #footer>
        <button
          class="ds-btn ds-btn--secondary"
          type="button"
          :disabled="cancelling"
          data-test="import-cancel-dismiss"
          @click="cancelDialogOpen = false"
        >不取消，继续核对</button>
        <button
          class="ds-btn ds-btn--danger"
          type="button"
          :disabled="cancelling"
          data-test="import-cancel-confirm"
          @click="confirmCancel"
        >
          <span v-if="cancelling" class="ds-btn__spinner"></span>
          {{ cancelling ? '取消中…' : '确认取消导入' }}
        </button>
      </template>
    </Modal>
  </section>
</template>

<style scoped>
/* 整页内容容器（#852）：向导不再自带卡片外壳与标题，页头 / 二级导航由 DataImportView 提供。
   所有颜色 / 间距 / 圆角走 design tokens（stylelint dz/token-literal）。 */
.import-wizard {
  display: flex;
  flex-direction: column;
  min-width: 0;
}

.import-wizard__lead {
  margin: 0 0 var(--spacer-16);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.import-wizard__status {
  padding: var(--spacer-16) 0;
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.import-wizard__notice,
.import-wizard__inline-alert,
.import-wizard__error {
  margin-top: var(--spacer-16);
}

.import-wizard__recheck {
  margin-top: var(--spacer-8);
  align-self: flex-start;
}

.import-wizard__load-error {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
  margin-top: var(--spacer-16);
}

/* 重试按钮不随 flex 列拉伸成整行 */
.import-wizard__retry {
  align-self: flex-start;
}

/* ---------- 整页两栏（#852）：左侧竖向步骤条 + 右侧步骤体 ---------- */

/* 手机顶部的「第 N / 6 步」只在手机档显示（桌面/平板由左侧步骤条承载进度） */
.import-wizard__mobile-head {
  display: none;
}

.import-wizard__layout {
  display: grid;
  grid-template-columns: 200px minmax(0, 1fr);
  align-items: start;
  gap: var(--spacer-24);
}

.import-wizard__steps {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-2);
  margin: 0;
  padding: 0;
  list-style: none;
}

.import-wizard__step {
  min-width: 0;
}

.import-wizard__step-btn {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  width: 100%;
  padding: var(--spacer-8) var(--spacer-12);
  background: transparent;
  border: 0;
  /* 竖向步骤条用左侧描边表达进度（active = 品牌色，done = 成功色 + check 图标） */
  border-left: 2px solid var(--border-neutral-l1);
  color: var(--text-tertiary);
  font: inherit;
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  text-align: left;
  cursor: pointer;
}

.import-wizard__step-btn:disabled {
  cursor: default;
}

.import-wizard__step-index {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  flex: 0 0 18px;
  width: 18px;
  height: 18px;
  border: 1px solid var(--border-neutral-l2);
  border-radius: var(--radius-full);
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  font-variant-numeric: tabular-nums;
}

.import-wizard__step--active .import-wizard__step-btn {
  border-left-color: var(--border-brand);
  color: var(--text-default);
  font-weight: var(--font-weight-medium);
}

.import-wizard__step--active .import-wizard__step-index {
  border-color: var(--border-brand);
  color: var(--text-brand);
}

.import-wizard__step--done .import-wizard__step-btn {
  border-left-color: var(--status-success-default);
  color: var(--text-secondary);
}

.import-wizard__step--done .import-wizard__step-index {
  border-color: var(--status-success-default);
  color: var(--status-success-default);
}

/* ---------- 步骤体 ---------- */
.import-wizard__main {
  min-width: 0;
}

.import-wizard__section-lead {
  margin: 0 0 var(--spacer-12);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.import-wizard__section-head {
  display: flex;
  align-items: flex-start;
  justify-content: space-between;
  gap: var(--spacer-12);
}

.import-wizard__section-actions {
  display: flex;
  gap: var(--spacer-4);
  flex: 0 0 auto;
}

/* ---------- 选项卡（提供商 / 品类 / 范围 / 模式） ---------- */
.import-wizard__options {
  display: grid;
  grid-template-columns: repeat(auto-fill, minmax(320px, 1fr));
  gap: var(--spacer-12);
  margin: 0;
  padding: 0;
  list-style: none;
}

.import-wizard__option {
  /* 覆盖 .ds-check/.ds-radio 的单行 inline-flex：选项卡是两行结构 + 块级描述 */
  display: flex;
  align-items: flex-start;
  width: 100%;
  box-sizing: border-box;
  min-height: 0;
  padding: var(--spacer-12) var(--spacer-16);
  background: var(--bg-base-secondary);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
  transition: border-color .12s, background .12s;
}

@media (hover: hover) {
  .import-wizard__option:hover {
    border-color: var(--border-neutral-l2);
  }
}

.import-wizard__option--selected {
  border-color: var(--border-brand);
  background: var(--bg-overlay-l1);
}

/* 禁用项：整卡降权，但原因文字仍保持可读（不是靠灰到看不见来「隐藏」） */
.import-wizard__option--disabled {
  background: var(--bg-base-tertiary);
  cursor: not-allowed;
}

.import-wizard__option--disabled .import-wizard__option-title {
  color: var(--text-secondary);
}

.import-wizard__option-body {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  min-width: 0;
}

.import-wizard__option-head {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: var(--spacer-8);
}

.import-wizard__option-title {
  color: var(--text-default);
  font-size: var(--body-base-font-size);
  line-height: var(--body-base-line-height);
  font-weight: var(--font-weight-medium);
}

.import-wizard__option-desc {
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

/* ---------- 交易所 chips ---------- */
.import-wizard__chips {
  display: flex;
  flex-wrap: wrap;
  gap: var(--spacer-8);
  margin: 0;
  padding: 0;
  list-style: none;
}

.import-wizard__chip {
  min-height: 0;
  gap: var(--spacer-8);
  padding: var(--spacer-8) var(--spacer-12);
  background: var(--bg-base-secondary);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
}

/* #1377：scoped 的 min-height: 0 会以更高特异性压过全局 coarse `.ds-check` 的 44px，
   故在粗指针下显式恢复 44px 触屏命中区（桌面几何不变）。 */
@media (pointer: coarse) {
  .import-wizard__chip { min-height: 44px; }
}

.import-wizard__chip--selected {
  border-color: var(--border-brand);
  background: var(--bg-overlay-l1);
}

.import-wizard__chip-name {
  color: var(--text-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

/* 交易所代码等宽：与日志 / 配置文件里的 token 对照 */
.import-wizard__chip-id {
  color: var(--text-tertiary);
  font-family: var(--code-terminal-font-family);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

/* ---------- 日期字段 ---------- */
.import-wizard__field {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  max-width: 320px;
  margin-top: var(--spacer-16);
}

.import-wizard__field-label {
  color: var(--text-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
}

.import-wizard__date-input {
  width: 100%;
}

.import-wizard__hint {
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.import-wizard__hint--warn {
  margin-top: var(--spacer-12);
  color: var(--status-warning-default);
}

.import-wizard__code {
  color: var(--text-secondary);
  font-family: var(--code-terminal-font-family);
}

/* ---------- 导航（桌面/平板：正文下方的页脚；手机：固定底栏，见文末 @media） ---------- */
.import-wizard__footer {
  display: flex;
  align-items: center;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: var(--spacer-12);
  margin-top: var(--spacer-20);
  padding-top: var(--spacer-16);
  border-top: 1px solid var(--border-neutral-l1);
}

.import-wizard__nav-progress {
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  font-variant-numeric: tabular-nums;
}

.import-wizard__nav-actions {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
}

/* ---------- 进行中 / 终态面板 ---------- */
.import-wizard__panel {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
  margin-top: var(--spacer-20);
}

.import-wizard__panel-head {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: var(--spacer-12);
}

.import-wizard__batch-tag {
  font-family: var(--code-terminal-font-family);
  font-variant-numeric: tabular-nums;
}

.import-wizard__panel-text {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.import-wizard__facts {
  display: flex;
  flex-wrap: wrap;
  gap: var(--spacer-16);
  margin: 0;
  padding: var(--spacer-12) var(--spacer-16);
  background: var(--bg-base-secondary);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
}

.import-wizard__fact {
  display: flex;
  align-items: baseline;
  gap: var(--spacer-8);
}

.import-wizard__fact dt {
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.import-wizard__fact dd {
  margin: 0;
  color: var(--text-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.import-wizard__panel-actions {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--spacer-8);
}

.import-wizard__dialog-text {
  margin: 0 0 var(--spacer-8);
  color: var(--text-default);
  font-size: var(--body-md-font-size);
  line-height: var(--body-md-line-height);
}

/* 平板（md–lg）：同一套竖向步骤条，只把步骤条收窄、正文 gap 收窄——不隐藏步骤条 */
@media (min-width: 768px) and (max-width: 1023.98px) {
  .import-wizard__layout {
    grid-template-columns: 160px minmax(0, 1fr);
    gap: var(--spacer-16);
  }
}

/* 手机（<md）：顶部「第 N / 6 步」+ 底部固定主按钮；左侧步骤条整体隐藏（不做横向步骤条） */
@media (max-width: 767.98px) {
  .import-wizard__mobile-head {
    display: block;
    margin-bottom: var(--spacer-8);
    color: var(--text-tertiary);
    font-size: var(--body-sm-font-size);
    line-height: var(--body-sm-line-height);
    font-variant-numeric: tabular-nums;
  }

  .import-wizard__rail {
    display: none;
  }

  .import-wizard__layout {
    grid-template-columns: minmax(0, 1fr);
    gap: var(--spacer-12);
  }

  .import-wizard__options {
    grid-template-columns: minmax(0, 1fr);
  }

  /* 固定底栏会盖住页面末尾内容：给根容器留出「底栏高度 + 安全区」的底部内边距 */
  .import-wizard {
    padding-bottom: calc(var(--spacer-64) + var(--spacer-40) + env(safe-area-inset-bottom, 0px));
  }

  .import-wizard__footer {
    position: fixed;
    right: 0;
    bottom: 0;
    left: 0;
    z-index: 20;
    margin-top: 0;
    padding: var(--spacer-12) var(--spacer-16);
    padding-bottom: calc(var(--spacer-12) + env(safe-area-inset-bottom, 0px));
    background: var(--bg-base-default);
    border-top: 1px solid var(--border-neutral-l1);
  }

  /* 顶部已有「第 N / 6 步」，底栏不再重复进度文案 */
  .import-wizard__nav-progress {
    display: none;
  }

  .import-wizard__nav-actions {
    flex: 1;
    flex-wrap: wrap;
  }

  /* 主按钮占满剩余宽度（拇指可达），「上一步 / 取消导入」保持自然宽度 */
  .import-wizard__nav-actions > .ds-btn--primary {
    flex: 1;
  }
}
</style>
