<script setup lang="ts">
/**
 * 当日转账流水 tab（#933；契约 rest §2.9.20 / 设计 §4）。
 *
 * 数据来源：纯 REST 直查 `GET /api/td/transfers?accounts=<accountId>`（**不传 date**，
 * 缺省 = 服务端当前交易日）。本组件**不注册任何 WS 订阅**、不轮询、不自动重试：
 * - 状态互斥：加载中 / 失败（含重试按钮）/ 降级（`available:false`，用现有原因码文案）/
 *   空（确实无流水）/ 正常表格——降级与失败都不得当作空态，也不能用 0 冒充无数据；
 * - 请求代次守卫 `requestSeq`：账户切换或重新加载时，迟到响应直接丢弃；
 * - 手动「刷新」按钮（加载中禁用）；失败后只显示「重试」，不自动定时重试；
 * - 展示列：时间（`formatTdTime`，-1 → —）、方向/状态（`tdTransferSerialView` 映射）、
 *   金额（`formatTdMoney`）、银行账号、平台/银行/期货流水号与错误信息（`ext` 安全取值，
 *   缺失统一 —）；行 key 用 `tdTransferSerialRowKey`。
 */
import { computed, onBeforeUnmount, onMounted, ref, watch } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import { tdApi } from '@/api/td'
import { ApiError, ApiTimeoutError } from '@/api/client'
import { formatTdMoney } from '@/composables/tdFundView'
import { TD_UNAVAILABLE_TEXT, formatTdTime } from '@/composables/tdOrderView'
import { formatTdDate } from '@/composables/tdPositionView'
import {
  tdTransferDirectionText,
  tdTransferSerialDegradedText,
  tdTransferSerialExtText,
  tdTransferSerialRowKey,
  tdTransferStatusText,
} from '@/composables/tdTransferSerialView'
import type { TdDegradedReason, TdTransferSerialRow } from '@/types/api'

const props = withDefaults(defineProps<{
  accountId: string
  accountName?: string
}>(), {
  accountName: '',
})

const loading = ref(true)
const error = ref<string | null>(null)
const degradedReason = ref<TdDegradedReason | null>(null)
const rows = ref<TdTransferSerialRow[]>([])
const tradingDay = ref<string | null>(null)

/** 请求代次：账户切换/重新加载时递增，迟到响应不得覆盖新状态 */
let requestSeq = 0
let disposed = false

const accountDisplay = computed<string>(() => (
  props.accountName.trim() !== '' ? props.accountName.trim() : props.accountId
))
const degradedText = computed<string>(() => tdTransferSerialDegradedText(degradedReason.value))
const tradingDayText = computed<string>(() => (
  tradingDay.value !== null ? formatTdDate(tradingDay.value) : TD_UNAVAILABLE_TEXT
))

/** 失败文案：服务端返回的人类可读错误优先，否则给通用中文错误（不回显底层英文堆栈） */
function loadErrorText(e: unknown): string {
  if (e instanceof ApiError) {
    const serverText = typeof e.body?.error === 'string' ? e.body.error.trim() : ''
    if (serverText !== '') return `查询当日流水失败：${serverText}`
    return `查询当日流水失败（HTTP ${e.status}）`
  }
  if (e instanceof ApiTimeoutError) return '查询当日流水超时，请稍后重试'
  return '查询当日流水失败，请稍后重试'
}

/**
 * 拉取当前账户的当日流水（挂载、切账户、手动刷新/重试共用同一入口）。
 * 缺省 date 由服务端解释为当前交易日——这里**不传 date**（契约 rest §2.9.20）。
 */
async function load(): Promise<void> {
  if (disposed) return
  const seq = ++requestSeq
  const accountId = props.accountId
  loading.value = true
  error.value = null
  degradedReason.value = null
  if (accountId === '') {
    rows.value = []
    tradingDay.value = null
    loading.value = false
    return
  }
  try {
    const response = await tdApi.getTransfers({ accounts: [accountId] })
    if (disposed || seq !== requestSeq) return
    if (response.available === false) {
      // 降级不是失败（200 + available:false），但也不是空：清空行并展示降级文案，不自动重试
      degradedReason.value = response.reason
      rows.value = []
      tradingDay.value = null
      return
    }
    rows.value = response.items
    tradingDay.value = response.trading_day
  } catch (e) {
    if (disposed || seq !== requestSeq) return
    rows.value = []
    tradingDay.value = null
    error.value = loadErrorText(e)
  } finally {
    if (!disposed && seq === requestSeq) loading.value = false
  }
}

/** 手动刷新 / 失败重试：加载中忽略，不并发重复请求 */
function refresh(): void {
  if (loading.value) return
  void load()
}

watch(() => props.accountId, () => {
  void load()
})

onMounted(() => {
  void load()
})

onBeforeUnmount(() => {
  disposed = true
  requestSeq += 1
})
</script>

<template>
  <div
    class="td-transfer-serials"
    data-test="td-transfer-serials"
    :aria-busy="loading ? 'true' : undefined"
  >
    <div class="td-transfer-serials__toolbar">
      <div class="td-transfer-serials__meta">
        <span data-test="td-transfer-serials-account">账户：{{ accountDisplay }}</span>
        <span data-test="td-transfer-serials-trading-day">交易日：{{ tradingDayText }}</span>
      </div>
      <button
        type="button"
        class="ds-btn ds-btn--secondary ds-btn--sm"
        data-test="td-transfer-serials-refresh"
        :disabled="loading"
        @click="refresh"
      >刷新</button>
    </div>

    <!-- 互斥状态：加载中 → 降级 → 失败 → 空 → 表格（顺序固定，避免空/错误互相冒充） -->
    <div
      v-if="loading"
      class="td-transfer-serials__loading"
      role="status"
      data-test="td-transfer-serials-loading"
    >加载中...</div>

    <div
      v-else-if="degradedReason !== null"
      class="td-transfer-serials__degraded"
      role="status"
      data-test="td-transfer-serials-degraded"
    >
      <Icon name="Tips" :size="14" />
      <span>{{ degradedText }}</span>
    </div>

    <div
      v-else-if="error !== null"
      class="td-transfer-serials__error"
      role="alert"
      data-test="td-transfer-serials-error"
    >
      <span>{{ error }}</span>
      <button
        type="button"
        class="ds-btn ds-btn--secondary ds-btn--sm"
        data-test="td-transfer-serials-retry"
        @click="refresh"
      >重试</button>
    </div>

    <div
      v-else-if="rows.length === 0"
      class="td-transfer-serials__empty ds-empty"
      role="status"
      data-test="td-transfer-serials-empty"
    >
      <div class="ds-empty__icon"><Icon name="Bar-list" :size="20" /></div>
      <p class="ds-empty__title">当日暂无转账流水</p>
      <p class="ds-empty__desc">当前交易日还没有该账户的出入金流水记录</p>
    </div>

    <div v-else class="td-transfer-serials__table-wrap">
      <table class="td-transfer-serials__table" aria-label="当日转账流水">
        <thead>
          <tr>
            <th scope="col">时间</th>
            <th scope="col">方向</th>
            <th scope="col">金额</th>
            <th scope="col">状态</th>
            <th scope="col">银行账号</th>
            <th scope="col">平台流水号</th>
            <th scope="col">银行流水号</th>
            <th scope="col">期货流水号</th>
            <th scope="col">错误信息</th>
          </tr>
        </thead>
        <tbody>
          <tr
            v-for="row in rows"
            :key="tdTransferSerialRowKey(row)"
            data-test="td-transfer-serial-row"
          >
            <td data-test="td-transfer-serial-time">{{ formatTdTime(row.time) }}</td>
            <td data-test="td-transfer-serial-direction">{{ tdTransferDirectionText(row.direction) }}</td>
            <td class="td-transfer-serials__num" data-test="td-transfer-serial-amount">{{ formatTdMoney(row.amount) }}</td>
            <td data-test="td-transfer-serial-status">{{ tdTransferStatusText(row.status) }}</td>
            <td data-test="td-transfer-serial-bank-account">{{ tdTransferSerialExtText(row, 'bank_account') }}</td>
            <td data-test="td-transfer-serial-plate-serial">{{ tdTransferSerialExtText(row, 'plate_serial') }}</td>
            <td data-test="td-transfer-serial-bank-serial">{{ tdTransferSerialExtText(row, 'bank_serial') }}</td>
            <td data-test="td-transfer-serial-future-serial">{{ tdTransferSerialExtText(row, 'future_serial') }}</td>
            <td data-test="td-transfer-serial-error-msg">{{ tdTransferSerialExtText(row, 'error_msg') }}</td>
          </tr>
        </tbody>
      </table>
    </div>
  </div>
</template>

<style scoped>
.td-transfer-serials {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
  min-width: 0;
}

.td-transfer-serials__toolbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  flex-wrap: wrap;
}

.td-transfer-serials__meta {
  display: flex;
  align-items: center;
  gap: var(--spacer-12);
  flex-wrap: wrap;
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.td-transfer-serials__loading {
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.td-transfer-serials__degraded {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-warning-default);
  border-radius: var(--radius-8);
  background: var(--status-warning-surface-l1);
  color: var(--status-warning-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.td-transfer-serials__error {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  flex-wrap: wrap;
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-error-default);
  border-radius: var(--radius-8);
  background: var(--status-error-surface-l1);
  color: var(--status-error-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.td-transfer-serials__empty {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: var(--spacer-4);
  padding: var(--spacer-24) var(--spacer-12);
  text-align: center;
  color: var(--text-tertiary);
}

.td-transfer-serials__table-wrap {
  min-width: 0;
  overflow-x: auto;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
}

.td-transfer-serials__table {
  width: 100%;
  border-collapse: collapse;
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  font-variant-numeric: tabular-nums;
}

.td-transfer-serials__table th,
.td-transfer-serials__table td {
  padding: var(--spacer-6) var(--spacer-8);
  text-align: left;
  white-space: nowrap;
  border-bottom: 1px solid var(--border-neutral-l1);
}

.td-transfer-serials__table th {
  color: var(--text-tertiary);
  font-weight: var(--font-weight-medium);
  background: var(--bg-base-secondary);
}

.td-transfer-serials__table td {
  color: var(--text-default);
}

.td-transfer-serials__table tbody tr:last-child td {
  border-bottom: none;
}

.td-transfer-serials__table tbody tr:hover {
  background: var(--bg-overlay-l1);
}

.td-transfer-serials__num {
  text-align: right;
}
</style>
