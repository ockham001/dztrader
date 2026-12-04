<script setup lang="ts">
/**
 * 风控页 · 批量撤单入口（合规 5.5.2 / #586 / #587 / 契约 rest §2.9.15、契约 td-order「批量撤单」）。
 *
 * 留证物要求（`docs/compliance/tzqx-0004-acceptance.md` §3 S10）：功能截图 + **撤单成功**截图，
 * 且范围**必须覆盖「部分成交」状态**——契约 §2.9.15 的跳过判据只看终态、不看成交量，
 * 因此本入口按「账户 + 可选合约」批量撤即可覆盖部分成交单。
 *
 * 与委托 tab 的入口是**同一份请求实现**（`composables/useBatchCancel`），差异只在范围形态：
 * 委托 tab 的范围 = 当前筛选出的单个账户（无合约控件）；本页提供明确的**合约输入**
 * （缺省 = 该账户全部可撤委托）。
 *
 * 结果区是**常驻**的（不是 toast）：留证物要截「已受理 n 笔 / 已跳过 m 笔」。`accepted` 只表示
 * 撤单请求已发出，**不等于已撤**——终态仍由手势列表的 `td_order_report` 异步体现；
 * 「结果未确认」时不得重试（端点不幂等）。
 */
import { computed, ref, watch } from 'vue'
import Dropdown, { type DropdownItem } from '@/components/shared/Dropdown.vue'
import RiskCard from '@/components/risk/RiskCard.vue'
import { useAuthStore } from '@/stores/auth'
import { useTdAccountsStore, type TdAccountRow } from '@/stores/tdAccounts'
import { batchCancelSummaryText, useBatchCancel } from '@/composables/useBatchCancel'
import { useFieldId } from '@/composables/useFieldId'

const accounts = useTdAccountsStore()
const auth = useAuthStore()
const fieldId = useFieldId()
const batchCancel = useBatchCancel()
const {
  running: batchRunning,
  result: batchResult,
  error: batchError,
  run: runBatchCancel,
  reset: resetBatchCancel,
} = batchCancel

const canCancel = computed<boolean>(() => auth.isAdmin)

const rows = computed<TdAccountRow[]>(() => accounts.rows)

const accountItems = computed<DropdownItem[]>(() => rows.value.map(row => ({
  value: row.account_id,
  label: accounts.displayName(row.account_id),
})))

const selectedId = ref<string>('')
const instrumentId = ref<string>('')

/**
 * 本次提交冻结的范围（账户 + 合约）。
 * 结果区必须显示**提交时**的范围：若跟着表单实时变化，提交 rb2701 后改/清空输入框，
 * 结果区会变成「账户全部合约」或只剩账户名——留证物（S10 截图）就标错了撤单范围。
 */
const submittedScope = ref<{ accountId: string; instrumentId: string } | null>(null)

// 默认选中第一个账户；账户集合变化（新增 / 删除）时收敛到合法值
watch(rows, (next) => {
  if (!next.some(row => row.account_id === selectedId.value)) {
    selectedId.value = next[0]?.account_id ?? ''
  }
}, { immediate: true })

/** 选中的账户（未选 / 已删除 → null） */
const selectedRow = computed<TdAccountRow | null>(
  () => rows.value.find(row => row.account_id === selectedId.value) ?? null,
)

/** 入口可用性：admin + 选中账户 + 不在途（同步等计数，最长 5s，必须锁按钮防重复提交） */
const canSubmit = computed<boolean>(() => canCancel.value
  && selectedRow.value !== null
  && !batchRunning.value)

const submitTitle = computed<string>(() => {
  if (!canCancel.value) return '仅管理员可批量撤单'
  if (selectedRow.value === null) return '先选择要撤单的账户'
  if (batchRunning.value) return '批量撤单进行中（等待交易接口返回计数）'
  const scope = instrumentId.value.trim()
  return scope === ''
    ? `撤掉账户 ${accounts.displayName(selectedRow.value.account_id)} 的全部可撤委托`
    : `撤掉账户 ${accounts.displayName(selectedRow.value.account_id)} 中合约 ${scope} 的可撤委托`
})

async function submit(): Promise<void> {
  const row = selectedRow.value
  if (row === null || !canSubmit.value) return
  submittedScope.value = { accountId: row.account_id, instrumentId: instrumentId.value.trim() }
  await runBatchCancel({
    accountId: submittedScope.value.accountId,
    instrumentId: submittedScope.value.instrumentId,
  })
}

function selectAccount(value: string | number): void {
  selectedId.value = String(value)
  // 账号切换时清掉上一账户的结果，避免「这个数字属于谁」误读
  submittedScope.value = null
  resetBatchCancel()
}
</script>

<template>
  <RiskCard
    title="批量撤单"
    hint="合规 5.5.2 · 按条件撤（账户 + 可选合约），覆盖部分成交"
    test-id="risk-batch-cancel-panel"
  >
    <p class="risk-batch__explain" data-test="risk-batch-explain">
      范围按条件：账户必选，合约可留空（留空 = 该账户全部可撤委托）。
      已结束的委托（已成交 / 已撤 / 部分成交后终止）会被自动跳过并计入「已跳过」——跳过是正常路径，
      不是失败；部分成交的委托仍会被撤销。返回「已受理 n 笔 / 已跳过 m 笔」中，
      <strong>「已受理」只表示撤单请求已发往柜台，不代表已撤</strong>，最终状态以委托列表回报为准。
      计数口径是<strong>父单</strong>（一笔逻辑委托 = 委托列表的一行），与上方合规统计的
      <strong>报文数</strong>口径不同——同一批操作在两处显示不同数字是正常的。
    </p>

    <div v-if="rows.length === 0" class="risk-batch__empty" data-test="risk-batch-no-account">
      无交易账户（先在「交易账户」页添加账户）
    </div>

    <div v-else class="risk-batch__form">
      <div class="risk-batch__field">
        <label class="risk-batch__label" :for="fieldId('account')">账户</label>
        <Dropdown
          :id="fieldId('account')"
          data-test="risk-batch-account"
          :items="accountItems"
          :model-value="selectedId"
          placeholder="请选择账户"
          @update:model-value="selectAccount"
        />
      </div>
      <label class="risk-batch__field" :for="fieldId('instrument')">
        <span class="risk-batch__label">合约（可选）</span>
        <div class="ds-input">
          <input
            :id="fieldId('instrument')"
            v-model="instrumentId"
            type="text"
            placeholder="留空 = 该账户全部合约"
            :disabled="batchRunning"
            data-test="risk-batch-instrument"
          >
        </div>
      </label>
      <button
        class="ds-btn ds-btn--danger-subtle ds-btn--sm risk-batch__submit"
        type="button"
        :disabled="!canSubmit"
        :title="submitTitle"
        data-test="risk-batch-submit"
        @click="submit"
      >
        <span v-if="batchRunning" class="ds-btn__spinner"></span>
        {{ batchRunning ? '撤单中…' : '批量撤单' }}
      </button>
    </div>

    <!-- 结果区常驻（不是 toast）：留证物要截「已受理 n 笔 / 已跳过 m 笔」 -->
    <div
      v-if="batchResult"
      class="risk-batch__result"
      role="status"
      data-test="risk-batch-result"
    >
      <span>
        批量撤单（账户 {{ accounts.displayName(submittedScope?.accountId ?? selectedId)
        }}<template v-if="submittedScope?.instrumentId">
          · 合约 {{ submittedScope.instrumentId }}</template>）：{{ batchCancelSummaryText(batchResult) }}
      </span>
      <button
        class="ds-btn ds-btn--tertiary ds-btn--sm"
        type="button"
        data-test="risk-batch-dismiss"
        @click="resetBatchCancel()"
      >关闭</button>
    </div>
    <div
      v-if="batchError"
      class="risk-batch__error"
      role="alert"
      data-test="risk-batch-error"
    >{{ batchError }}</div>
  </RiskCard>
</template>

<style scoped>
.risk-batch__explain {
  margin: 0;
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-tertiary);
}

.risk-batch__explain strong {
  color: var(--text-secondary);
  font-weight: var(--font-weight-strong);
}

.risk-batch__empty {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

.risk-batch__form {
  display: flex;
  align-items: flex-end;
  gap: var(--spacer-12);
  flex-wrap: wrap;
}

.risk-batch__field {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  min-width: 220px;
}

.risk-batch__label {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

.risk-batch__submit {
  min-height: 32px;
}

.risk-batch__result {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-12);
  padding: var(--spacer-8) var(--spacer-12);
  background: var(--bg-overlay-l1);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
  font-size: var(--body-sm-font-size);
  color: var(--text-secondary);
}

.risk-batch__error {
  font-size: var(--body-sm-font-size);
  color: var(--status-error-default);
}
</style>
