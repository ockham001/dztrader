<script setup lang="ts">
/**
 * 交易账户改密弹窗（#931；契约 rest §2.9.18 / 契约 td-account-ops / 契约 webui-ws §5 第 21 条）。
 *
 * - 顶部切换「交易登录密码」（U）/「资金密码」（A）；字段：旧密码、新密码、确认新密码
 *   （`type="password"`，`autocomplete=current-password` / `new-password`，label↔input 经
 *   `useFieldId` 配对）；资金密码场景显示币种（默认 CNY 可编辑，随请求传递）。**不套用**
 *   WebUI 用户口令的 12 位最小长度策略，只做基本校验（非空、两次一致、协议字节上限）。
 * - 提交前进入二次确认步骤：摘要展示账户/密码类型/币种（不展示任何密码值）与影响提示；
 *   只有点「确认提交」才发请求。
 * - 提交中禁用防重入；成功清空敏感字段并展示常驻结果（`role="status"`）；错误用
 *   `role="alert"`：REST 预检按 `code`/HTTP 状态映射中文；WS 结果优先非空 `error_msg`，
 *   空时用带错误码的中文兜底；绝不展示英文 `error` 原文或任何密码值。
 * - WS 关联：只认同一 `account_id` + 同 `request_id` 的 `td_password_update_rsp`；
 *   `request_id=0`/未匹配/重复/迟到不改 pending 或终态（超时未确认后迟到的匹配结果仍可
 *   更新终态一次）。`notify_ui` 不接入本组件，永不作 pending 清除信号。
 * - 10 秒未收到结果只显示「结果未确认」，不自动重试、不自动关闭；HTTP 超时同样只说
 *   结果未确认。密码字段永不写入本地存储/日志/URL/通知/WS/错误文本。
 */
import { computed, onBeforeUnmount, onMounted, ref, watch } from 'vue'
import Modal from '@/components/shared/Modal.vue'
import Icon from '@/components/shared/Icon.vue'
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
} from '@/composables/tdAccountErrors'
import {
  TD_PASSWORD_UPDATE_TIMEOUT_MS,
  subscribeTdPasswordUpdate,
  takeEarlyTdPasswordResult,
} from '@/composables/tdPasswordUpdate'
import type { TdChangeAccountPasswordBody, TdPasswordType, TdPasswordUpdateRsp } from '@/types/api'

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

/** 协议字节上限（契约 rest §2.9.18：密码 ≤ 40 字节、币种 ≤ 3 字节；不是强度/长度策略） */
const PASSWORD_MAX_BYTES = 40
const CURRENCY_MAX_BYTES = 3

type Step = 'form' | 'confirm' | 'waiting' | 'unconfirmed' | 'success' | 'failed'

const TYPE_OPTIONS: ReadonlyArray<{ value: TdPasswordType; label: string }> = [
  { value: 'U', label: '交易登录密码' },
  { value: 'A', label: '资金密码' },
]

const TYPE_HINT: Record<TdPasswordType, string> = {
  U: '修改交易登录密码：成功后当前登录会话保持在线，下次登录或断线重连使用新密码。',
  A: '修改资金密码：不修改登录凭据、不影响当前登录会话；需填写币种（默认 CNY）。',
}

const SUCCESS_TEXT: Record<TdPasswordType, string> = {
  U: '交易登录密码修改成功：当前会话保持在线，下次登录或断线重连将使用新密码。',
  A: '资金密码修改成功：不影响当前登录会话，新密码将用于后续出入金验证。',
}

const fieldId = useFieldId()

const step = ref<Step>('form')
const passwordType = ref<TdPasswordType>('U')
const oldPassword = ref('')
const newPassword = ref('')
const confirmPassword = ref('')
const currencyId = ref('CNY')
const errorText = ref('')
const resultMessage = ref('')
const unconfirmedText = ref('')
const submitting = ref(false)
const awaitingResult = ref(false)

/** 当前/最近一次已受理请求的关联字段（超时未确认后仍保留，供迟到匹配结果收口终态一次） */
const requestId = ref<number | null>(null)
const requestAccountId = ref<string | null>(null)
const requestPasswordType = ref<TdPasswordType | null>(null)

let resultTimer: ReturnType<typeof setTimeout> | null = null
let unsubscribeResult: (() => void) | null = null
/** 本次提交的敏感值（仅用于检查服务端 error_msg 不回显密码；关闭/终态即清空，非响应式） */
let submittedSecrets: string[] = []

const pending = computed<boolean>(() => submitting.value || awaitingResult.value)
const accountDisplay = computed<string>(() => (
  props.accountName.trim() !== '' ? props.accountName.trim() : props.accountId
))
const normalizedCurrency = computed<string>(() => currencyId.value.trim())
const currentTypeLabel = computed<string>(() => (
  TYPE_OPTIONS.find(option => option.value === passwordType.value)?.label ?? ''
))
const typeHint = computed<string>(() => TYPE_HINT[passwordType.value])
const confirmImpactText = computed<string>(() => (
  passwordType.value === 'A'
    ? `将修改交易账户「${accountDisplay.value}」的资金密码（币种 ${normalizedCurrency.value}）：不影响当前登录会话与交易登录凭据，新密码用于后续出入金验证。`
    : `将修改交易账户「${accountDisplay.value}」的交易登录密码：成功后当前登录会话保持在线，下次登录或断线重连将使用新密码。`
))

function clearResultTimer(): void {
  if (resultTimer !== null) {
    clearTimeout(resultTimer)
    resultTimer = null
  }
}

function clearSensitiveFields(): void {
  oldPassword.value = ''
  newPassword.value = ''
  confirmPassword.value = ''
}

function clearSubmittedSecrets(): void {
  submittedSecrets = []
}

function resetState(): void {
  clearResultTimer()
  clearSensitiveFields()
  clearSubmittedSecrets()
  step.value = 'form'
  passwordType.value = 'U'
  currencyId.value = 'CNY'
  errorText.value = ''
  resultMessage.value = ''
  unconfirmedText.value = ''
  submitting.value = false
  awaitingResult.value = false
  requestId.value = null
  requestAccountId.value = null
  requestPasswordType.value = null
}

watch(() => props.open, () => {
  resetState()
})

function selectType(type: TdPasswordType): void {
  if (pending.value || type === passwordType.value) return
  passwordType.value = type
  errorText.value = ''
}

/** 基本校验（不校验 12 位最小长度/复杂度；仅非空、两次一致与协议字节上限） */
function validateForm(): string {
  if (oldPassword.value === '') return '请输入旧密码'
  if (newPassword.value === '') return '请输入新密码'
  if (confirmPassword.value === '') return '请再次输入新密码'
  if (newPassword.value !== confirmPassword.value) return '两次输入的新密码不一致'
  if (utf8Bytes(oldPassword.value) > PASSWORD_MAX_BYTES) return `旧密码不能超过 ${PASSWORD_MAX_BYTES} 字节`
  if (utf8Bytes(newPassword.value) > PASSWORD_MAX_BYTES) return `新密码不能超过 ${PASSWORD_MAX_BYTES} 字节`
  if (passwordType.value === 'A') {
    if (normalizedCurrency.value === '') return '请输入资金密码币种'
    if (utf8Bytes(normalizedCurrency.value) > CURRENCY_MAX_BYTES) return `币种不能超过 ${CURRENCY_MAX_BYTES} 字节`
  }
  return ''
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
    if (code === 'admin_required') return '需要管理员权限才能修改交易账户密码'
    return tdAccountErrorText(code)
  }
  const status = tdAccountErrorStatusOf(error)
  if (status === 400) return '修改密码请求不合法，请检查输入'
  if (status === 401) return '登录已失效，请重新登录'
  if (status === 503) return tdAccountServerErrorText(503)
  if (status !== undefined) return tdAccountServerErrorText(status)
  return TD_ACCOUNT_NETWORK_ERROR_TEXT
}

/** WS 失败文案：非空 error_msg 优先（但不得包含本次提交的密码值），空/泄密时用带错误码兜底 */
function rspErrorText(rsp: TdPasswordUpdateRsp): string {
  const msg = rsp.error_msg.trim()
  if (msg !== '') {
    const leaksSecret = submittedSecrets.some(secret => secret !== '' && msg.includes(secret))
    if (!leaksSecret) return msg
  }
  return `修改失败（错误码 ${rsp.error_id}）`
}

function armResultTimeout(id: number): void {
  clearResultTimer()
  resultTimer = setTimeout(() => {
    resultTimer = null
    if (requestId.value !== id || step.value !== 'waiting') return
    awaitingResult.value = false
    clearSensitiveFields()
    unconfirmedText.value = '结果未确认：10 秒内未收到柜台改密响应，请稍后查看消息中心或刷新确认；不会自动重试。'
    step.value = 'unconfirmed'
  }, TD_PASSWORD_UPDATE_TIMEOUT_MS)
}

/** 把一条已确认匹配当前请求的响应落到终态（成功/失败），清敏感字段 */
function applyResult(rsp: TdPasswordUpdateRsp): void {
  const activeType = requestPasswordType.value ?? rsp.password_type
  clearResultTimer()
  awaitingResult.value = false
  if (rsp.error_id === 0) {
    resultMessage.value = SUCCESS_TEXT[activeType]
    errorText.value = ''
    unconfirmedText.value = ''
    step.value = 'success'
  } else {
    errorText.value = rspErrorText(rsp)
    resultMessage.value = ''
    unconfirmedText.value = ''
    step.value = 'failed'
  }
  clearSensitiveFields()
  clearSubmittedSecrets()
}

/** WS 分发入口：只认同一 account_id + 同 request_id，且仅 waiting/unconfirmed 可接收 */
function onResult(rsp: TdPasswordUpdateRsp): void {
  if (rsp.request_id <= 0) return
  if (requestId.value === null || rsp.request_id !== requestId.value) return
  if (requestAccountId.value === null || rsp.account_id !== requestAccountId.value) return
  if (step.value !== 'waiting' && step.value !== 'unconfirmed') return
  applyResult(rsp)
}

async function submit(): Promise<void> {
  if (step.value !== 'confirm' || pending.value) return
  const accountId = props.accountId
  const type = passwordType.value
  if (accountId === '') {
    errorText.value = '缺少交易账户 ID，无法修改密码'
    step.value = 'form'
    return
  }
  errorText.value = ''
  submittedSecrets = [oldPassword.value, newPassword.value, confirmPassword.value]
    .filter(secret => secret !== '')
  requestAccountId.value = accountId
  requestPasswordType.value = type
  submitting.value = true
  const body: TdChangeAccountPasswordBody = {
    password_type: type,
    old_password: oldPassword.value,
    new_password: newPassword.value,
  }
  // 契约 rest §2.9.18：`U` 不发送 currency_id（服务端忽略）；`A` 必填币种
  if (type === 'A') body.currency_id = normalizedCurrency.value
  try {
    const response = await tdApi.changeAccountPassword(accountId, body)
    submitting.value = false
    const id = response.request_id
    if (!Number.isInteger(id) || id <= 0) {
      errorText.value = '修改失败：服务端未返回有效的请求编号'
      step.value = 'failed'
      clearSensitiveFields()
      clearSubmittedSecrets()
      return
    }
    requestId.value = id
    awaitingResult.value = true
    step.value = 'waiting'
    // WS 结果可能先于 HTTP 响应到达：从早到暂存里认领（同样要求 account_id 匹配）
    const early = takeEarlyTdPasswordResult(id)
    if (early !== null && early.account_id === requestAccountId.value) {
      applyResult(early)
      return
    }
    armResultTimeout(id)
  } catch (error) {
    submitting.value = false
    if (error instanceof ApiTimeoutError) {
      clearSensitiveFields()
      unconfirmedText.value = '修改密码请求超时，结果未确认：请求可能已到达服务端，请稍后查看消息中心确认；不会自动重试。'
      step.value = 'unconfirmed'
      return
    }
    // 确定失败（预检拒绝/基础设施失败，保证未写帧）：退回表单并保留输入便于修正
    errorText.value = restErrorText(error)
    step.value = 'form'
  }
}

function requestClose(): void {
  // 提交中禁用关闭（防重入；HTTP 响应返回后才可离开）；等待结果期间允许手动关闭
  if (submitting.value) return
  emit('close')
}

onMounted(() => {
  unsubscribeResult = subscribeTdPasswordUpdate(onResult)
})

onBeforeUnmount(() => {
  unsubscribeResult?.()
  unsubscribeResult = null
  clearResultTimer()
  clearSensitiveFields()
  clearSubmittedSecrets()
})
</script>

<template>
  <Modal :open="open" title="修改交易账户密码" @close="requestClose">
    <div class="td-password dialog-form" data-test="td-password-dialog" :data-step="step">
      <template v-if="step === 'form'">
        <p class="td-password__account" data-test="td-password-account">
          交易账户：<strong>{{ accountDisplay }}</strong>
          <span v-if="accountDisplay !== accountId">（{{ accountId }}）</span>
        </p>
        <div class="td-password__types" role="group" aria-label="密码类型">
          <button
            v-for="option in TYPE_OPTIONS"
            :key="option.value"
            type="button"
            class="ds-btn ds-btn--sm"
            :class="passwordType === option.value ? 'ds-btn--primary' : 'ds-btn--secondary'"
            :aria-pressed="passwordType === option.value"
            :disabled="pending"
            :data-test="`td-password-type-${option.value}`"
            @click="selectType(option.value)"
          >{{ option.label }}</button>
        </div>
        <p class="td-password__hint" data-test="td-password-type-hint">{{ typeHint }}</p>

        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('old-password')">旧密码</label>
          <div class="ds-input">
            <input
              :id="fieldId('old-password')"
              v-model="oldPassword"
              type="password"
              autocomplete="current-password"
              placeholder="当前密码"
              data-test="td-password-old"
              :disabled="pending"
            >
          </div>
        </div>
        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('new-password')">新密码</label>
          <div class="ds-input">
            <input
              :id="fieldId('new-password')"
              v-model="newPassword"
              type="password"
              autocomplete="new-password"
              placeholder="新密码"
              data-test="td-password-new"
              :disabled="pending"
            >
          </div>
        </div>
        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('confirm-password')">确认新密码</label>
          <div class="ds-input">
            <input
              :id="fieldId('confirm-password')"
              v-model="confirmPassword"
              type="password"
              autocomplete="new-password"
              placeholder="再次输入新密码"
              data-test="td-password-confirm"
              :disabled="pending"
            >
          </div>
        </div>
        <div v-if="passwordType === 'A'" class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('currency-id')">币种</label>
          <div class="ds-input">
            <input
              :id="fieldId('currency-id')"
              v-model="currencyId"
              type="text"
              autocomplete="off"
              data-test="td-password-currency"
              :disabled="pending"
            >
          </div>
        </div>
        <p class="td-password__hint">密码字段不会回显或保存；提交前会再次确认修改内容与影响。</p>
        <div
          v-if="errorText"
          class="ds-alert ds-alert--danger"
          role="alert"
          data-test="td-password-error"
        >
          <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
          <span>{{ errorText }}</span>
        </div>
      </template>

      <template v-else-if="step === 'confirm'">
        <div
          class="ds-alert ds-alert--warning"
          role="status"
          data-test="td-password-confirm-impact"
        >
          <span class="ds-alert__icon"><Icon name="Tips" :size="16" /></span>
          <span>{{ confirmImpactText }}</span>
        </div>
        <dl class="td-password__summary" data-test="td-password-confirm-summary">
          <div>
            <dt>交易账户</dt>
            <dd>{{ accountDisplay }}</dd>
          </div>
          <div>
            <dt>密码类型</dt>
            <dd>{{ currentTypeLabel }}</dd>
          </div>
          <div v-if="passwordType === 'A'">
            <dt>币种</dt>
            <dd>{{ normalizedCurrency }}</dd>
          </div>
        </dl>
        <p class="td-password__hint">
          请再次核对上方内容；确认后将立即提交至柜台，结果以推送为准。不会显示任何密码内容。
        </p>
        <div
          v-if="errorText"
          class="ds-alert ds-alert--danger"
          role="alert"
          data-test="td-password-error"
        >
          <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
          <span>{{ errorText }}</span>
        </div>
      </template>

      <template v-else-if="step === 'waiting'">
        <p class="td-password__waiting" role="status" data-test="td-password-waiting">
          <span class="ds-btn__spinner"></span>
          改密请求已发送，等待柜台结果…
        </p>
        <p class="td-password__hint">
          10 秒内未收到结果会提示「结果未确认」，不会自动重试。
        </p>
      </template>

      <template v-else-if="step === 'success'">
        <div class="ds-alert ds-alert--success" role="status" data-test="td-password-result">
          <span class="ds-alert__icon"><Icon name="check" :size="16" /></span>
          <span>{{ resultMessage }}</span>
        </div>
        <p class="td-password__hint">密码字段已清空；本次结果同时记录在消息中心。</p>
      </template>

      <template v-else-if="step === 'failed'">
        <div class="ds-alert ds-alert--danger" role="alert" data-test="td-password-error">
          <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
          <span>{{ errorText }}</span>
        </div>
        <p class="td-password__hint">密码字段已清空；如需再次尝试请关闭后重新打开弹窗。</p>
      </template>

      <template v-else>
        <div class="ds-alert ds-alert--warning" role="status" data-test="td-password-unconfirmed">
          <span class="ds-alert__icon"><Icon name="Tips" :size="16" /></span>
          <span>{{ unconfirmedText }}</span>
        </div>
        <p class="td-password__hint">不会自动重试；可关闭弹窗后到消息中心查看最终结果。</p>
      </template>
    </div>

    <template #footer>
      <template v-if="step === 'form'">
        <button
          type="button"
          class="ds-btn ds-btn--secondary"
          :disabled="submitting"
          data-test="td-password-cancel"
          @click="requestClose"
        >取消</button>
        <button
          type="button"
          class="ds-btn ds-btn--primary"
          :disabled="submitting"
          data-test="td-password-next"
          @click="goConfirm"
        >下一步</button>
      </template>
      <template v-else-if="step === 'confirm'">
        <button
          type="button"
          class="ds-btn ds-btn--secondary"
          :disabled="submitting"
          data-test="td-password-back"
          @click="backToForm"
        >返回修改</button>
        <button
          type="button"
          class="ds-btn ds-btn--primary"
          :disabled="submitting"
          data-test="td-password-submit"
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
        data-test="td-password-close"
        @click="requestClose"
      >关闭</button>
    </template>
  </Modal>
</template>

<style scoped>
.td-password {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
}

.td-password__account {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.td-password__types {
  display: flex;
  flex-wrap: wrap;
  gap: var(--spacer-8);
}

.td-password__hint {
  margin: 0;
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.td-password__summary {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: var(--spacer-8) var(--spacer-16);
  margin: 0;
}

.td-password__summary > div {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-2);
  min-width: 0;
}

.td-password__summary dt {
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.td-password__summary dd {
  margin: 0;
  color: var(--text-default);
  font-size: var(--body-base-font-size);
  line-height: var(--body-base-line-height);
  overflow-wrap: anywhere;
}

.td-password__waiting {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}
</style>
