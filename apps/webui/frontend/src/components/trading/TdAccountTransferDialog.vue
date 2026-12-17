<script setup lang="ts">
/**
 * 交易账户出入金弹窗（#932；契约 rest §2.9.19 / 契约 td-account-ops / 契约 webui-ws §5 第 22 条）。
 *
 * - 顶部切换「入金」（银行→期货）/「出金」（期货→银行）/「当日流水」（#933 只读面板），
 *   默认入金；选中态用中性 `ds-btn--primary`（**不使用红涨绿跌色**）。字段：金额
 *   （`inputmode=decimal`，> 0 且最多两位小数）、银行代码、银行账号、银行密码、资金密码、
 *   币种（默认 CNY 可编辑）、客户类型（个人默认 / 机构）；label↔input 经 `useFieldId` 配对，
 *   两个密码字段 `type="password"`。
 * - 「当日流水」挂载 `TdTransferSerialTab`（纯 REST 直查、不注册新 WS），不显示入金/出金
 *   表单与提交/取消按钮（footer 仅「关闭」）；切回入金/出金保留表单状态，重新打开/切账户
 *   回到默认入金。
 * - 提交前进入二次确认步骤：摘要展示方向/金额/银行代码/银行账号/客户类型/币种，
 *   **不展示任何密码值**；只有点「确认提交」才发请求。
 * - 状态机：form → confirm →（submitting）→ waiting → 终态 success / failed / unconfirmed。
 *   HTTP 200 只表示已写帧（**不当作到账**），进入「已提交，等待柜台/银行结果」并起 30 秒
 *   定时器；`td_transfer_rsp`（`error_id != 0`）立即失败；`td_transfer_rtn` 更新终态
 *   （`error_id != 0` 或 `transfer_status == "1"` 为失败/被冲正，否则成功）；30 秒未收到 RTN
 *   进入「结果未确认，请到转账流水/资金面板核对」，不自动重试、不自动关闭；之后迟到的匹配
 *   结果仍可更新终态一次。
 * - 幂等：只认同一 `account_id` + 同 `request_id` 的结果；`request_id=0`/未匹配/重复/已在
 *   终态后的结果不改状态；`notify_ui` 不接入本组件，永不作 pending 清除信号。
 * - 非敏感记忆：`dztrader:td-transfer-bank:v1:<user_id>` 按账户保存
 *   `{ bank_id, bank_account, currency_id, cust_type }` 四项，打开/切换账户时回填；
 *   **银行密码/资金密码永不写入 localStorage/sessionStorage/URL/日志/通知/WS/错误文本**，
 *   成功或关闭时清空内存中的密码字段。
 * - 失败文案：REST 预检按 `code`/HTTP 状态映射中文（不回显英文 error 或机器码）；WS 结果
 *   优先非空 `error_msg`（过滤本次密码值），空时用带错误码的中文兜底；HTTP 超时/网络错误
 *   只说「结果未确认」，不判失败、不自动重试。
 * - 银行余额查询（#934，契约 td-account-ops BankBalanceReq/Rsp / 契约 webui-ws §5）：只在
 *   入金/出金表单内提供「查询银行余额」按钮（当日流水 tab 不出现），复用当前表单银行字段；
 *   点击先做与转账同口径的银行字段校验，失败在查询状态区以 `role=alert` 展示、不发请求。
 *   HTTP 200 拿到 `request_id` 后起 10 秒定时器等待 WS `td_bank_balance_rsp`；只认
 *   `account_id + request_id` 匹配的结果（`request_id=0`/未知/不匹配/重复不改状态，
 *   未确认后匹配的迟到结果可更新终态一次）；10 秒未收到只显示「银行余额查询结果未确认」，
 *   不自动重试、按钮恢复可点。六个银行字段任一变化清空旧结果并作废在途查询；查询结果
 *   不持久化，两密码永不落盘/回显/进 aria 文本。
 */
import { computed, onBeforeUnmount, onMounted, ref, watch } from 'vue'
import Modal from '@/components/shared/Modal.vue'
import Icon from '@/components/shared/Icon.vue'
import TdTransferSerialTab from '@/components/trading/TdTransferSerialTab.vue'
import { useFieldId } from '@/composables/useFieldId'
import { tdApi } from '@/api/td'
import { ApiTimeoutError } from '@/api/client'
import { utf8Bytes } from '@/composables/byteLength'
import {
  TD_ACCOUNT_NETWORK_ERROR_TEXT,
  tdAccountErrorCodeOf,
  tdAccountErrorStatusOf,
  tdAccountErrorText,
  tdAccountServerErrorText,
  tdBankBalanceErrorText,
  tdTransferErrorText,
  tdTransferReversalText,
} from '@/composables/tdAccountErrors'
import {
  TD_TRANSFER_RTN_TIMEOUT_MS,
  readTdTransferBankMemory,
  subscribeTdTransfer,
  takeEarlyTdTransferResult,
  writeTdTransferBankMemory,
} from '@/composables/tdTransfer'
import type { TdTransferResult } from '@/composables/tdTransfer'
import {
  TD_BANK_BALANCE_TIMEOUT_MS,
  formatTdBankBalanceTime,
  subscribeTdBankBalance,
  takeEarlyTdBankBalanceResult,
} from '@/composables/tdBankBalance'
import { formatTdMoney } from '@/composables/tdFundView'
import type {
  TdBankBalanceBody,
  TdBankBalanceRsp,
  TdTransferBody,
  TdTransferDirection,
  TdTransferRsp,
} from '@/types/api'

const props = withDefaults(defineProps<{
  open: boolean
  accountId: string
  accountName?: string
}>(), {
  accountName: '',
})

const emit = defineEmits<{
  close: []
}>()

/** 协议字节上限（契约 rest §2.9.19 / 契约 td-account-ops TransferReq：不静默截断） */
const BANK_ID_MAX_BYTES = 3
const BANK_ACCOUNT_MAX_BYTES = 40
const PASSWORD_MAX_BYTES = 40
const CURRENCY_MAX_BYTES = 3
/** 金额：整数或最多两位小数（正负/非数字/三位小数在本地拦下） */
const AMOUNT_PATTERN = /^\d+(\.\d{1,2})?$/
/** 等待柜台/银行结果的上限（秒，由 TD_TRANSFER_RTN_TIMEOUT_MS 派生，避免文案与超时常量漂移） */
const TIMEOUT_SECONDS = Math.round(TD_TRANSFER_RTN_TIMEOUT_MS / 1000)

type Step = 'form' | 'confirm' | 'waiting' | 'unconfirmed' | 'success' | 'failed'

/** 顶部操作切换：入金 / 出金沿用既有方向语义；当日流水是独立只读面板（不参与提交流程） */
type TransferTab = 'in' | 'out' | 'serials'

const DIRECTION_OPTIONS: ReadonlyArray<{ value: TdTransferDirection; label: string }> = [
  { value: 'in', label: '入金' },
  { value: 'out', label: '出金' },
]

const DIRECTION_HINT: Record<TdTransferDirection, string> = {
  in: '入金：资金从银行账户转入期货账户（交易代码 202001）。',
  out: '出金：资金从期货账户转出至银行账户（交易代码 202002）。',
}

const CUST_TYPE_OPTIONS: ReadonlyArray<{ value: 0 | 1; label: string }> = [
  { value: 0, label: '个人' },
  { value: 1, label: '机构' },
]

const fieldId = useFieldId()

const step = ref<Step>('form')
const direction = ref<TdTransferDirection>('in')
const activeTab = ref<TransferTab>('in')
const amount = ref('')
const bankId = ref('')
const bankAccount = ref('')
const bankPassword = ref('')
const futurePassword = ref('')
const currencyId = ref('CNY')
const custType = ref<0 | 1>(0)
const errorText = ref('')
const resultMessage = ref('')
const unconfirmedText = ref('')
const submitting = ref(false)
const awaitingResult = ref(false)

/** 当前/最近一次已受理请求的关联字段（超时未确认后仍保留，供迟到匹配结果收口终态一次） */
const requestId = ref<number | null>(null)
const requestAccountId = ref<string | null>(null)

/** 银行余额查询状态机（#934）：idle=未查询/已清空；success/failed/unconfirmed 为终态（迟到结果可更新一次） */
type BankBalanceStatus = 'idle' | 'querying' | 'success' | 'failed' | 'unconfirmed'

interface BankBalanceResult {
  useText: string
  fetchText: string
  timeText: string
}

const bankBalanceStatus = ref<BankBalanceStatus>('idle')
const bankBalanceError = ref('')
const bankBalanceResult = ref<BankBalanceResult | null>(null)
/** 未确认态文案：默认 10 秒未收到结果；HTTP 超时/网络未知时替换为「查询请求超时」说明 */
const bankBalanceUnconfirmedText = ref('银行余额查询结果未确认')
/** 当前查询的关联字段（超时未确认后仍保留，供迟到匹配结果收口终态一次） */
const bankBalanceRequestId = ref<number | null>(null)
const bankBalanceAccountId = ref<string | null>(null)

/** 本次提交的摘要快照（成功文案用提交时的值，避免未确认/迟到结果时文案漂移） */
const submittedDirection = ref<TdTransferDirection>('in')
const submittedAmount = ref('')
const submittedCurrency = ref('CNY')

let resultTimer: ReturnType<typeof setTimeout> | null = null
let unsubscribeResult: (() => void) | null = null
let bankBalanceTimer: ReturnType<typeof setTimeout> | null = null
let unsubscribeBankBalance: (() => void) | null = null
/** 银行余额查询的敏感值（仅用于过滤回显密码的 error_msg；终态/清空即丢，非响应式） */
let bankBalanceSecrets: string[] = []
/** 查询代次：字段变化/关闭/重新查询递增，用于作废在途 HTTP 响应 */
let bankBalanceEpoch = 0
/** 本次提交的敏感值（仅用于检查服务端 error_msg 不回显密码；终态/关闭即清空，非响应式） */
let submittedSecrets: string[] = []

const pending = computed<boolean>(() => submitting.value || awaitingResult.value)
const bankBalanceQuerying = computed<boolean>(() => bankBalanceStatus.value === 'querying')
const bankBalanceDisabled = computed<boolean>(() => bankBalanceQuerying.value || pending.value)
const displayStep = computed<string>(() => (submitting.value ? 'submitting' : step.value))
const accountDisplay = computed<string>(() => (
  props.accountName.trim() !== '' ? props.accountName.trim() : props.accountId
))
const normalizedAmount = computed<string>(() => amount.value.trim())
const normalizedBankId = computed<string>(() => bankId.value.trim())
const normalizedBankAccount = computed<string>(() => bankAccount.value.trim())
const normalizedCurrency = computed<string>(() => currencyId.value.trim())
const currentDirectionLabel = computed<string>(() => (
  DIRECTION_OPTIONS.find(option => option.value === direction.value)?.label ?? ''
))
const currentCustTypeLabel = computed<string>(() => (
  CUST_TYPE_OPTIONS.find(option => option.value === custType.value)?.label ?? ''
))
const directionHint = computed<string>(() => DIRECTION_HINT[direction.value])
const submittedDirectionLabel = computed<string>(() => (
  DIRECTION_OPTIONS.find(option => option.value === submittedDirection.value)?.label ?? ''
))
const successText = computed<string>(() => (
  `转账成功：${submittedDirectionLabel.value} ${submittedAmount.value} ${submittedCurrency.value} 已处理完成。`
))

function clearResultTimer(): void {
  if (resultTimer !== null) {
    clearTimeout(resultTimer)
    resultTimer = null
  }
}

function clearBankBalanceTimer(): void {
  if (bankBalanceTimer !== null) {
    clearTimeout(bankBalanceTimer)
    bankBalanceTimer = null
  }
}

function clearBankBalanceSecrets(): void {
  bankBalanceSecrets = []
}

/** 清空旧结果并作废当前/在途查询（字段变化、关闭弹窗、重置时调用） */
function invalidateBankBalance(): void {
  bankBalanceEpoch += 1
  clearBankBalanceTimer()
  clearBankBalanceSecrets()
  bankBalanceStatus.value = 'idle'
  bankBalanceError.value = ''
  bankBalanceResult.value = null
  bankBalanceUnconfirmedText.value = '银行余额查询结果未确认'
  bankBalanceRequestId.value = null
  bankBalanceAccountId.value = null
}

function clearSensitiveFields(): void {
  bankPassword.value = ''
  futurePassword.value = ''
}

function clearSubmittedSecrets(): void {
  submittedSecrets = []
}

function resetState(): void {
  clearResultTimer()
  invalidateBankBalance()
  clearSensitiveFields()
  clearSubmittedSecrets()
  step.value = 'form'
  direction.value = 'in'
  activeTab.value = 'in'
  amount.value = ''
  bankId.value = ''
  bankAccount.value = ''
  currencyId.value = 'CNY'
  custType.value = 0
  errorText.value = ''
  resultMessage.value = ''
  unconfirmedText.value = ''
  submitting.value = false
  awaitingResult.value = false
  requestId.value = null
  requestAccountId.value = null
  submittedDirection.value = 'in'
  submittedAmount.value = ''
  submittedCurrency.value = 'CNY'
}

/** 读取当前账户的非敏感记忆（只四项）回填表单；无记录时保持默认（币种 CNY、个人） */
function applyMemoryForAccount(accountId: string): void {
  if (accountId === '') return
  const memory = readTdTransferBankMemory(accountId)
  if (memory === null) return
  bankId.value = memory.bank_id
  bankAccount.value = memory.bank_account
  currencyId.value = memory.currency_id
  custType.value = memory.cust_type
}

function startResultSubscription(): void {
  if (unsubscribeResult !== null) return
  unsubscribeResult = subscribeTdTransfer(onTransferResult)
  unsubscribeBankBalance = subscribeTdBankBalance(onBankBalanceResult)
}

function stopResultSubscription(): void {
  if (unsubscribeResult === null) return
  unsubscribeResult()
  unsubscribeResult = null
  if (unsubscribeBankBalance !== null) {
    unsubscribeBankBalance()
    unsubscribeBankBalance = null
  }
}

watch(() => props.open, (open) => {
  if (open) {
    resetState()
    startResultSubscription()
    applyMemoryForAccount(props.accountId)
  } else {
    stopResultSubscription()
    resetState()
  }
})

// 切换账户：读取新账户条目并重置表单（切换账户不串数据；也放弃当前等待展示）
watch(() => props.accountId, () => {
  if (!props.open) return
  resetState()
  startResultSubscription()
  applyMemoryForAccount(props.accountId)
})

// 银行字段任一变化：旧查询结果过期清空，在途查询作废（服务端若仍在途，新查询可能 409 busy）
watch(
  [bankId, bankAccount, bankPassword, futurePassword, currencyId, custType],
  () => {
    invalidateBankBalance()
  },
)

function selectDirection(next: TdTransferDirection): void {
  if (pending.value || activeTab.value === next) return
  direction.value = next
  activeTab.value = next
  errorText.value = ''
}

/** 切到「当日流水」只读面板：不改方向/表单值，切回入金/出金时表单状态保留 */
function selectSerialsTab(): void {
  if (pending.value || activeTab.value === 'serials') return
  activeTab.value = 'serials'
}

function selectCustType(next: 0 | 1): void {
  if (pending.value || next === custType.value) return
  custType.value = next
  errorText.value = ''
}

/** 银行字段校验（转账表单与银行余额查询共用同一口径：非空 + 协议字节上限） */
function validateBankFields(): string {
  if (normalizedBankId.value === '') return '请输入银行代码'
  if (utf8Bytes(normalizedBankId.value) > BANK_ID_MAX_BYTES) {
    return `银行代码不能超过 ${BANK_ID_MAX_BYTES} 字节`
  }
  if (normalizedBankAccount.value === '') return '请输入银行账号'
  if (utf8Bytes(normalizedBankAccount.value) > BANK_ACCOUNT_MAX_BYTES) {
    return `银行账号不能超过 ${BANK_ACCOUNT_MAX_BYTES} 字节`
  }
  if (bankPassword.value === '') return '请输入银行密码'
  if (utf8Bytes(bankPassword.value) > PASSWORD_MAX_BYTES) {
    return `银行密码不能超过 ${PASSWORD_MAX_BYTES} 字节`
  }
  if (futurePassword.value === '') return '请输入资金密码'
  if (utf8Bytes(futurePassword.value) > PASSWORD_MAX_BYTES) {
    return `资金密码不能超过 ${PASSWORD_MAX_BYTES} 字节`
  }
  if (normalizedCurrency.value === '') return '请输入币种'
  if (utf8Bytes(normalizedCurrency.value) > CURRENCY_MAX_BYTES) {
    return `币种不能超过 ${CURRENCY_MAX_BYTES} 字节`
  }
  return ''
}

/** 基本校验（仅必填、金额格式、协议字节上限；不校验可取上限/柜台规则） */
function validateForm(): string {
  const amountText = normalizedAmount.value
  if (amountText === '') return '请输入转账金额'
  if (!AMOUNT_PATTERN.test(amountText)) return '金额格式不正确：请输入大于 0 且最多两位小数的数字'
  const numericAmount = Number(amountText)
  if (!Number.isFinite(numericAmount)) return '金额必须是有限数字'
  if (numericAmount <= 0) return '金额必须大于 0'
  return validateBankFields()
}

function goConfirm(): void {
  if (pending.value) return
  errorText.value = validateForm()
  if (errorText.value !== '') return
  step.value = 'confirm'
}

function backToForm(): void {
  if (pending.value) return
  errorText.value = ''
  step.value = 'form'
}

/** REST 预检/传输失败 → 中文原因（code 优先；不展示英文 error 或机器码原文） */
function restErrorText(error: unknown): string {
  const code = tdAccountErrorCodeOf(error)
  if (code !== undefined) {
    if (code === 'admin_required') return '需要管理员权限才能进行出入金操作'
    return tdAccountErrorText(code)
  }
  const status = tdAccountErrorStatusOf(error)
  if (status === 400) return '转账请求不合法，请检查输入'
  if (status === 401) return '登录已失效，请重新登录'
  if (status === 403) return '需要管理员权限才能进行出入金操作'
  if (status === 503) return tdAccountServerErrorText(503)
  if (status !== undefined) return tdAccountServerErrorText(status)
  return TD_ACCOUNT_NETWORK_ERROR_TEXT
}

/** 银行余额查询 REST 预检/传输失败 → 中文原因（code 优先；不展示英文 error 或机器码原文） */
function bankBalanceRestErrorText(error: unknown): string {
  const code = tdAccountErrorCodeOf(error)
  if (code !== undefined) {
    if (code === 'bank_balance_busy') return '已有银行余额查询在途，请稍后重试'
    if (code === 'admin_required') return '需要管理员权限才能查询银行余额'
    return tdAccountErrorText(code)
  }
  const status = tdAccountErrorStatusOf(error)
  if (status === 400) return '银行余额查询请求不合法，请检查输入'
  if (status === 401) return '登录已失效，请重新登录'
  if (status === 403) return '需要管理员权限才能查询银行余额'
  if (status === 503) return tdAccountServerErrorText(503)
  if (status !== undefined) return tdAccountServerErrorText(status)
  return TD_ACCOUNT_NETWORK_ERROR_TEXT
}

/** 过滤会回显本次密码值的 error_msg（命中则回落错误码兜底，绝不展示密码） */
function sanitizeErrorMsg(message: string): string {
  const msg = message.trim()
  if (msg === '') return ''
  return submittedSecrets.some(secret => secret !== '' && msg.includes(secret)) ? '' : msg
}

/** RSP（即时失败通道）文案：error_msg 优先，空时带错误码兜底 */
function rspFailureText(rsp: TdTransferRsp): string {
  return tdTransferErrorText(sanitizeErrorMsg(rsp.error_msg), rsp.error_id)
}

/** RTN 失败/被冲正文案：transfer_status="1" 明确标注「被冲正」 */
function rtnFailureText(rsp: TdTransferRsp): string {
  const msg = sanitizeErrorMsg(rsp.error_msg)
  if (rsp.transfer_status === '1') return tdTransferReversalText(msg, rsp.error_id)
  return tdTransferErrorText(msg, rsp.error_id)
}

function armResultTimeout(id: number): void {
  clearResultTimer()
  resultTimer = setTimeout(() => {
    resultTimer = null
    if (requestId.value !== id || step.value !== 'waiting') return
    awaitingResult.value = false
    clearSensitiveFields()
    unconfirmedText.value = `结果未确认：${TIMEOUT_SECONDS} 秒内未收到柜台/银行转账结果，请到转账流水/资金面板核对；不会自动重试。`
    step.value = 'unconfirmed'
  }, TD_TRANSFER_RTN_TIMEOUT_MS)
}

/** 落地终态（成功/失败）：清定时器、清敏感字段；不自动关闭弹窗 */
function applyTerminal(kind: 'success' | 'failed', message: string): void {
  clearResultTimer()
  awaitingResult.value = false
  clearSensitiveFields()
  clearSubmittedSecrets()
  if (kind === 'success') {
    resultMessage.value = message
    errorText.value = ''
    unconfirmedText.value = ''
    step.value = 'success'
  } else {
    errorText.value = message
    resultMessage.value = ''
    unconfirmedText.value = ''
    step.value = 'failed'
  }
}

function applyRspFailure(rsp: TdTransferRsp): void {
  applyTerminal('failed', rspFailureText(rsp))
}

function applyRtn(rsp: TdTransferRsp): void {
  if (rsp.error_id !== 0 || rsp.transfer_status === '1') {
    applyTerminal('failed', rtnFailureText(rsp))
    return
  }
  applyTerminal('success', successText.value)
}

/** 过滤会回显本次查询密码值的 error_msg（命中则回落错误码兜底，绝不展示密码） */
function sanitizeBankBalanceErrorMsg(message: string): string {
  const msg = message.trim()
  if (msg === '') return ''
  return bankBalanceSecrets.some(secret => secret !== '' && msg.includes(secret)) ? '' : msg
}

function applyBankBalanceFailure(message: string): void {
  clearBankBalanceTimer()
  clearBankBalanceSecrets()
  bankBalanceResult.value = null
  bankBalanceError.value = message
  bankBalanceStatus.value = 'failed'
}

function applyBankBalanceSuccess(rsp: TdBankBalanceRsp): void {
  clearBankBalanceTimer()
  clearBankBalanceSecrets()
  bankBalanceError.value = ''
  bankBalanceResult.value = {
    useText: formatTdMoney(rsp.bank_use_amount),
    fetchText: formatTdMoney(rsp.bank_fetch_amount),
    timeText: formatTdBankBalanceTime(rsp.time),
  }
  bankBalanceStatus.value = 'success'
}

function armBankBalanceTimeout(id: number): void {
  clearBankBalanceTimer()
  bankBalanceTimer = setTimeout(() => {
    bankBalanceTimer = null
    if (bankBalanceRequestId.value !== id || bankBalanceStatus.value !== 'querying') return
    // 未确认：不自动重试，按钮恢复可点；保留关联字段供迟到的匹配结果收口一次
    bankBalanceUnconfirmedText.value = '银行余额查询结果未确认'
    bankBalanceStatus.value = 'unconfirmed'
  }, TD_BANK_BALANCE_TIMEOUT_MS)
}

/** WS 分发入口：只认同一 account_id + 同 request_id；querying/unconfirmed 可接收，终态幂等 */
function onBankBalanceResult(rsp: TdBankBalanceRsp): void {
  if (rsp.request_id <= 0) return
  if (bankBalanceRequestId.value === null || rsp.request_id !== bankBalanceRequestId.value) return
  if (bankBalanceAccountId.value === null || rsp.account_id !== bankBalanceAccountId.value) return
  if (bankBalanceStatus.value !== 'querying' && bankBalanceStatus.value !== 'unconfirmed') return
  if (rsp.error_id !== 0) {
    applyBankBalanceFailure(tdBankBalanceErrorText(sanitizeBankBalanceErrorMsg(rsp.error_msg), rsp.error_id))
    return
  }
  applyBankBalanceSuccess(rsp)
}

/** 认领早到结果（WS 先于 HTTP 响应到达）：account 匹配则落终态并返回 true */
function applyEarlyBankBalanceResult(id: number, accountId: string): boolean {
  const early = takeEarlyTdBankBalanceResult(id)
  if (early === null || early.account_id !== accountId) return false
  if (early.error_id !== 0) {
    applyBankBalanceFailure(tdBankBalanceErrorText(sanitizeBankBalanceErrorMsg(early.error_msg), early.error_id))
    return true
  }
  applyBankBalanceSuccess(early)
  return true
}

/**
 * 查询银行余额（#934）：使用当前表单银行字段发起；校验失败在查询状态区以 alert 展示、不发请求。
 * HTTP 200 后拿到 request_id，先认领早到结果，否则起 10 秒未确认定时器（不自动重试）。
 */
async function queryBankBalance(): Promise<void> {
  if (bankBalanceDisabled.value) return
  const validation = validateBankFields()
  if (validation !== '') {
    bankBalanceRequestId.value = null
    bankBalanceAccountId.value = null
    applyBankBalanceFailure(validation)
    return
  }
  const accountId = props.accountId
  if (accountId === '') {
    bankBalanceRequestId.value = null
    bankBalanceAccountId.value = null
    applyBankBalanceFailure('缺少交易账户 ID，无法查询银行余额')
    return
  }
  const epoch = ++bankBalanceEpoch
  clearBankBalanceTimer()
  bankBalanceRequestId.value = null
  bankBalanceAccountId.value = accountId
  bankBalanceResult.value = null
  bankBalanceError.value = ''
  bankBalanceUnconfirmedText.value = '银行余额查询结果未确认'
  bankBalanceSecrets = [bankPassword.value, futurePassword.value].filter(secret => secret !== '')
  bankBalanceStatus.value = 'querying'
  const body: TdBankBalanceBody = {
    bank_id: normalizedBankId.value,
    bank_account: normalizedBankAccount.value,
    bank_password: bankPassword.value,
    future_password: futurePassword.value,
    currency_id: normalizedCurrency.value,
    cust_type: custType.value,
  }
  try {
    const response = await tdApi.queryBankBalance(accountId, body)
    // 字段变化/关闭/重新查询后旧响应作废（不登记 request_id、不起定时器）
    if (epoch !== bankBalanceEpoch) return
    const id = response?.request_id
    if (!Number.isInteger(id) || id <= 0) {
      applyBankBalanceFailure('银行余额查询失败：服务端未返回有效的请求编号')
      return
    }
    bankBalanceRequestId.value = id
    if (applyEarlyBankBalanceResult(id, accountId)) return
    armBankBalanceTimeout(id)
  } catch (error) {
    if (epoch !== bankBalanceEpoch) return
    const status = tdAccountErrorStatusOf(error)
    const code = tdAccountErrorCodeOf(error)
    // HTTP 超时/无状态码无 code 的网络错误：请求可能已到达服务端 → 只报未确认，不判失败、不自动重试
    if (error instanceof ApiTimeoutError || (status === undefined && code === undefined)) {
      clearBankBalanceTimer()
      clearBankBalanceSecrets()
      bankBalanceRequestId.value = null
      bankBalanceAccountId.value = null
      bankBalanceResult.value = null
      bankBalanceError.value = ''
      bankBalanceUnconfirmedText.value = '查询请求超时，结果未确认：请求可能已到达服务端，请稍后重新查询；不会自动重试'
      bankBalanceStatus.value = 'unconfirmed'
      return
    }
    applyBankBalanceFailure(bankBalanceRestErrorText(error))
  }
}

/** WS 分发入口：只认同一 account_id + 同 request_id，且仅 waiting/unconfirmed 可接收 */
function onTransferResult(result: TdTransferResult): void {
  const rsp = result.rsp
  if (rsp.request_id <= 0) return
  if (requestId.value === null || rsp.request_id !== requestId.value) return
  if (requestAccountId.value === null || rsp.account_id !== requestAccountId.value) return
  if (step.value !== 'waiting' && step.value !== 'unconfirmed') return
  if (result.kind === 'rsp') {
    // 契约：RSP 仅失败通道（error_id != 0）；error_id == 0 不当作成功、忽略
    if (rsp.error_id === 0) return
    applyRspFailure(rsp)
    return
  }
  applyRtn(rsp)
}

/**
 * 认领早到结果（WS 先于 HTTP 响应到达）：优先 RTN（最终结果），其次 RSP 失败；
 * RSP error_id==0 忽略。返回 true 表示已落终态，无需再起 30 秒定时器。
 */
function applyEarlyResults(id: number): boolean {
  if (requestId.value !== id || requestAccountId.value === null) return false
  const early = takeEarlyTdTransferResult(id)
  if (early === null) return false
  const accountId = requestAccountId.value
  if (early.rtn !== undefined && early.rtn.account_id === accountId) {
    applyRtn(early.rtn)
    return true
  }
  if (early.rsp !== undefined && early.rsp.account_id === accountId && early.rsp.error_id !== 0) {
    applyRspFailure(early.rsp)
    return true
  }
  return false
}

async function submit(): Promise<void> {
  if (step.value !== 'confirm' || pending.value) return
  const accountId = props.accountId
  if (accountId === '') {
    errorText.value = '缺少交易账户 ID，无法办理出入金'
    step.value = 'form'
    return
  }
  errorText.value = ''
  submittedSecrets = [bankPassword.value, futurePassword.value]
    .filter(secret => secret !== '')
  requestAccountId.value = accountId
  submitting.value = true
  const body: TdTransferBody = {
    direction: direction.value,
    amount: Number(normalizedAmount.value),
    bank_id: normalizedBankId.value,
    bank_account: normalizedBankAccount.value,
    bank_password: bankPassword.value,
    future_password: futurePassword.value,
    currency_id: normalizedCurrency.value,
    cust_type: custType.value,
  }
  try {
    const response = await tdApi.submitTransfer(accountId, body)
    submitting.value = false
    const id = response.request_id
    if (!Number.isInteger(id) || id <= 0) {
      errorText.value = '转账失败：服务端未返回有效的请求编号'
      step.value = 'failed'
      clearSensitiveFields()
      clearSubmittedSecrets()
      return
    }
    // 非敏感记忆：只在 HTTP 200 且拿到有效 request_id 时写四项；密码永不落盘
    writeTdTransferBankMemory(accountId, {
      bank_id: body.bank_id,
      bank_account: body.bank_account,
      currency_id: body.currency_id ?? '',
      cust_type: custType.value,
    })
    submittedDirection.value = direction.value
    submittedAmount.value = normalizedAmount.value
    submittedCurrency.value = normalizedCurrency.value
    requestId.value = id
    awaitingResult.value = true
    step.value = 'waiting'
    if (applyEarlyResults(id)) return
    armResultTimeout(id)
  } catch (error) {
    submitting.value = false
    const status = tdAccountErrorStatusOf(error)
    const code = tdAccountErrorCodeOf(error)
    // HTTP 超时/网络错误：请求可能已到达服务端 → 只报「结果未确认」，不判失败、不自动重试
    if (error instanceof ApiTimeoutError || (status === undefined && code === undefined)) {
      awaitingResult.value = false
      clearSensitiveFields()
      clearSubmittedSecrets()
      unconfirmedText.value = error instanceof ApiTimeoutError
        ? '转账请求超时，结果未确认：请求可能已到达服务端，请到转账流水/资金面板核对；不会自动重试。'
        : '网络异常，结果未确认：请求可能已到达服务端，请到转账流水/资金面板核对；不会自动重试。'
      step.value = 'unconfirmed'
      return
    }
    // 确定失败（预检拒绝/基础设施失败，保证未写帧）：退回表单并保留输入便于修正
    errorText.value = restErrorText(error)
    step.value = 'form'
  }
}

function requestClose(): void {
  // 提交中禁用关闭（防重入；HTTP 响应返回后才可离开）；等待/终态期间允许关闭
  if (submitting.value) return
  clearResultTimer()
  invalidateBankBalance()
  stopResultSubscription()
  clearSensitiveFields()
  clearSubmittedSecrets()
  emit('close')
}

onMounted(() => {
  if (props.open) {
    resetState()
    startResultSubscription()
    applyMemoryForAccount(props.accountId)
  }
})

onBeforeUnmount(() => {
  stopResultSubscription()
  clearResultTimer()
  clearBankBalanceTimer()
  clearBankBalanceSecrets()
  clearSensitiveFields()
  clearSubmittedSecrets()
})
</script>

<template>
  <Modal :open="open" title="交易账户出入金" @close="requestClose">
    <div
      class="td-transfer dialog-form"
      data-test="td-transfer-dialog"
      :data-step="displayStep"
      :aria-busy="pending ? 'true' : undefined"
    >
      <template v-if="step === 'form'">
        <p class="td-transfer__account" data-test="td-transfer-account">
          交易账户：<strong>{{ accountDisplay }}</strong>
          <span v-if="accountDisplay !== accountId">（{{ accountId }}）</span>
        </p>
        <div class="dialog-field">
          <span :id="fieldId('action-label')" class="dialog-field__label">操作类型</span>
          <div
            class="td-transfer__types"
            role="group"
            :aria-labelledby="fieldId('action-label')"
          >
            <button
              v-for="option in DIRECTION_OPTIONS"
              :key="option.value"
              type="button"
              class="ds-btn ds-btn--sm"
              :class="activeTab === option.value ? 'ds-btn--primary' : 'ds-btn--secondary'"
              :aria-pressed="activeTab === option.value"
              :disabled="pending"
              :data-test="`td-transfer-direction-${option.value}`"
              @click="selectDirection(option.value)"
            >{{ option.label }}</button>
            <button
              type="button"
              class="ds-btn ds-btn--sm"
              :class="activeTab === 'serials' ? 'ds-btn--primary' : 'ds-btn--secondary'"
              :aria-pressed="activeTab === 'serials'"
              :disabled="pending"
              data-test="td-transfer-tab-serials"
              @click="selectSerialsTab"
            >当日流水</button>
          </div>
        </div>
        <TdTransferSerialTab
          v-if="activeTab === 'serials'"
          :account-id="accountId"
          :account-name="accountName"
        />
        <template v-else>
        <p class="td-transfer__hint" data-test="td-transfer-direction-hint">{{ directionHint }}</p>

        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('amount')">金额</label>
          <div class="ds-input">
            <input
              :id="fieldId('amount')"
              v-model="amount"
              type="text"
              inputmode="decimal"
              autocomplete="off"
              placeholder="请输入金额（最多两位小数）"
              data-test="td-transfer-amount"
              :disabled="pending"
            >
          </div>
        </div>
        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('bank-id')">银行代码</label>
          <div class="ds-input">
            <input
              :id="fieldId('bank-id')"
              v-model="bankId"
              type="text"
              autocomplete="off"
              placeholder="银行代码（最多 3 字节）"
              data-test="td-transfer-bank-id"
              :disabled="pending"
            >
          </div>
        </div>
        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('bank-account')">银行账号</label>
          <div class="ds-input">
            <input
              :id="fieldId('bank-account')"
              v-model="bankAccount"
              type="text"
              autocomplete="off"
              placeholder="银行账号（最多 40 字节）"
              data-test="td-transfer-bank-account"
              :disabled="pending"
            >
          </div>
        </div>
        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('bank-password')">银行密码</label>
          <div class="ds-input">
            <input
              :id="fieldId('bank-password')"
              v-model="bankPassword"
              type="password"
              autocomplete="off"
              placeholder="银行密码"
              data-test="td-transfer-bank-password"
              :disabled="pending"
            >
          </div>
        </div>
        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('future-password')">资金密码</label>
          <div class="ds-input">
            <input
              :id="fieldId('future-password')"
              v-model="futurePassword"
              type="password"
              autocomplete="off"
              placeholder="期货资金密码"
              data-test="td-transfer-future-password"
              :disabled="pending"
            >
          </div>
        </div>
        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('currency-id')">币种</label>
          <div class="ds-input">
            <input
              :id="fieldId('currency-id')"
              v-model="currencyId"
              type="text"
              autocomplete="off"
              data-test="td-transfer-currency"
              :disabled="pending"
            >
          </div>
        </div>
        <div class="dialog-field">
          <span :id="fieldId('cust-type-label')" class="dialog-field__label">客户类型</span>
          <div
            class="td-transfer__types"
            role="group"
            :aria-labelledby="fieldId('cust-type-label')"
          >
            <button
              v-for="option in CUST_TYPE_OPTIONS"
              :key="option.value"
              type="button"
              class="ds-btn ds-btn--sm"
              :class="custType === option.value ? 'ds-btn--primary' : 'ds-btn--secondary'"
              :aria-pressed="custType === option.value"
              :disabled="pending"
              :data-test="`td-transfer-cust-type-${option.value}`"
              @click="selectCustType(option.value)"
            >{{ option.label }}</button>
          </div>
        </div>
        <div class="td-transfer__bank-balance" data-test="td-bank-balance">
          <button
            type="button"
            class="ds-btn ds-btn--secondary ds-btn--sm"
            data-test="td-bank-balance-query"
            :disabled="bankBalanceDisabled"
            :aria-busy="bankBalanceQuerying ? 'true' : undefined"
            @click="queryBankBalance"
          >查询银行余额</button>
          <p
            v-if="bankBalanceStatus === 'querying'"
            class="td-transfer__waiting"
            role="status"
            data-test="td-bank-balance-status"
          >
            <span class="ds-btn__spinner"></span>
            正在查询银行余额…
          </p>
          <div
            v-else-if="bankBalanceStatus === 'success' && bankBalanceResult"
            class="ds-alert ds-alert--success"
            role="status"
            data-test="td-bank-balance-status"
          >
            <span class="ds-alert__icon"><Icon name="check" :size="16" /></span>
            <span>
              银行可用金额：<strong data-test="td-bank-balance-use">{{ bankBalanceResult.useText }}</strong>，
              银行可取金额：<strong data-test="td-bank-balance-fetch">{{ bankBalanceResult.fetchText }}</strong>，
              查询时间：<strong data-test="td-bank-balance-time">{{ bankBalanceResult.timeText }}</strong>
            </span>
          </div>
          <div
            v-else-if="bankBalanceStatus === 'failed'"
            class="ds-alert ds-alert--danger"
            role="alert"
            data-test="td-bank-balance-error"
          >
            <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
            <span>{{ bankBalanceError }}</span>
          </div>
          <div
            v-else-if="bankBalanceStatus === 'unconfirmed'"
            class="ds-alert ds-alert--warning"
            role="status"
            data-test="td-bank-balance-status"
          >
            <span class="ds-alert__icon"><Icon name="Tips" :size="16" /></span>
            <span>{{ bankBalanceUnconfirmedText }}</span>
          </div>
          <p
            v-if="bankBalanceStatus === 'unconfirmed'"
            class="td-transfer__hint"
            data-test="td-bank-balance-unconfirmed-hint"
          >不会自动重试；可重新点击「查询银行余额」再次查询。</p>
        </div>
        <p class="td-transfer__hint">
          密码字段不会回显或保存；提交前会再次确认转账内容。HTTP 200 只表示请求已提交，到账结果以推送为准。
        </p>
        <div
          v-if="errorText"
          class="ds-alert ds-alert--danger"
          role="alert"
          data-test="td-transfer-error"
        >
          <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
          <span>{{ errorText }}</span>
        </div>
        </template>
      </template>

      <template v-else-if="step === 'confirm'">
        <div
          class="ds-alert ds-alert--warning"
          role="status"
          data-test="td-transfer-confirm-impact"
        >
          <span class="ds-alert__icon"><Icon name="Tips" :size="16" /></span>
          <span>请再次核对转账信息：确认后将提交至柜台/银行，结果以推送为准；不会显示或保存任何密码内容。</span>
        </div>
        <dl class="td-transfer__summary" data-test="td-transfer-confirm-summary">
          <div>
            <dt>交易账户</dt>
            <dd>{{ accountDisplay }}</dd>
          </div>
          <div>
            <dt>方向</dt>
            <dd>{{ currentDirectionLabel }}</dd>
          </div>
          <div>
            <dt>金额</dt>
            <dd>{{ normalizedAmount }}</dd>
          </div>
          <div>
            <dt>币种</dt>
            <dd>{{ normalizedCurrency }}</dd>
          </div>
          <div>
            <dt>银行代码</dt>
            <dd>{{ normalizedBankId }}</dd>
          </div>
          <div>
            <dt>银行账号</dt>
            <dd>{{ normalizedBankAccount }}</dd>
          </div>
          <div>
            <dt>客户类型</dt>
            <dd>{{ currentCustTypeLabel }}</dd>
          </div>
        </dl>
        <p class="td-transfer__hint">
          确认后将立即提交至柜台/银行，结果以推送为准。不会显示任何密码内容。
        </p>
        <div
          v-if="errorText"
          class="ds-alert ds-alert--danger"
          role="alert"
          data-test="td-transfer-error"
        >
          <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
          <span>{{ errorText }}</span>
        </div>
      </template>

      <template v-else-if="step === 'waiting'">
        <p class="td-transfer__waiting" role="status" data-test="td-transfer-waiting">
          <span class="ds-btn__spinner"></span>
          转账请求已提交，等待柜台/银行结果…
        </p>
        <p class="td-transfer__hint">
          {{ TIMEOUT_SECONDS }} 秒内未收到结果会提示「结果未确认」，不会自动重试；HTTP 200 仅表示请求已提交，不代表已到账。
        </p>
      </template>

      <template v-else-if="step === 'success'">
        <div class="ds-alert ds-alert--success" role="status" data-test="td-transfer-result">
          <span class="ds-alert__icon"><Icon name="check" :size="16" /></span>
          <span>{{ resultMessage }}</span>
        </div>
        <p class="td-transfer__hint">密码字段已清空；本次结果同时记录在消息中心。</p>
      </template>

      <template v-else-if="step === 'failed'">
        <div class="ds-alert ds-alert--danger" role="alert" data-test="td-transfer-error">
          <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
          <span>{{ errorText }}</span>
        </div>
        <p class="td-transfer__hint">密码字段已清空；如需再次尝试请关闭后重新打开弹窗。</p>
      </template>

      <template v-else>
        <div class="ds-alert ds-alert--warning" role="status" data-test="td-transfer-unconfirmed">
          <span class="ds-alert__icon"><Icon name="Tips" :size="16" /></span>
          <span>{{ unconfirmedText }}</span>
        </div>
        <p class="td-transfer__hint">不会自动重试；请关闭弹窗后到转账流水/资金面板核对。</p>
      </template>
    </div>

    <template #footer>
      <template v-if="step === 'form' && activeTab !== 'serials'">
        <button
          type="button"
          class="ds-btn ds-btn--secondary"
          :disabled="submitting"
          data-test="td-transfer-cancel"
          @click="requestClose"
        >取消</button>
        <button
          type="button"
          class="ds-btn ds-btn--primary"
          :disabled="submitting"
          data-test="td-transfer-next"
          @click="goConfirm"
        >下一步</button>
      </template>
      <template v-else-if="step === 'confirm'">
        <button
          type="button"
          class="ds-btn ds-btn--secondary"
          :disabled="submitting"
          data-test="td-transfer-back"
          @click="backToForm"
        >返回修改</button>
        <button
          type="button"
          class="ds-btn ds-btn--primary"
          :disabled="submitting"
          data-test="td-transfer-submit"
          @click="submit"
        >
          <span v-if="submitting" class="ds-btn__spinner"></span>
          {{ submitting ? '提交中…' : '确认提交' }}
        </button>
      </template>
      <button
        v-else
        type="button"
        class="ds-btn ds-btn--secondary"
        data-test="td-transfer-close"
        @click="requestClose"
      >关闭</button>
    </template>
  </Modal>
</template>

<style scoped>
.td-transfer {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
}

.td-transfer__account {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.td-transfer__types {
  display: flex;
  flex-wrap: wrap;
  gap: var(--spacer-8);
}

.td-transfer__bank-balance {
  display: flex;
  flex-direction: column;
  align-items: flex-start;
  gap: var(--spacer-8);
}

.td-transfer__hint {
  margin: 0;
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.td-transfer__summary {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: var(--spacer-8) var(--spacer-16);
  margin: 0;
}

.td-transfer__summary > div {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-2);
  min-width: 0;
}

.td-transfer__summary dt {
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.td-transfer__summary dd {
  margin: 0;
  color: var(--text-default);
  font-size: var(--body-base-font-size);
  line-height: var(--body-base-line-height);
  overflow-wrap: anywhere;
}

.td-transfer__waiting {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}
</style>
