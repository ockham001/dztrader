<script setup lang="ts">
/**
 * 结算单 tab（#739；历史直查）。
 *
 * 每个交易日、每个账户一份结算单：按页面下发的选中交易日 + tab 内**单账户**下拉直查
 * `GET /api/td/settlement_statements?account_id=&date=`（契约 rest §2.9.17 / 接口文档 §1.8）。
 * 端点命中返回 `text/plain` **原文**（服务端不做任何解析/结构化），前端原样展示 + 复制。
 * 三种业务态互斥，不能互相冒充：
 * - 命中（200 纯文本）：等宽纯文本块，保留换行与空白，长行横向滚动；
 * - 无记录（404）：空态「该账户在该交易日没有结算单」，不重试；
 * - 交易库不可读（200 JSON `available:false`）：降级提示 + 指数退避重试（与资金 tab 同一实现）。
 *
 * ## 为什么这里只需要单账户下拉、不用 `createTdListStore`
 *
 * 与 FundsTab 同一条理由：端点不分页、不是列表、没有 WS 增量；且返回物是「一份文本」而不是
 * 「多行记录」，组件局部状态就够。请求代次守卫（`requestSeq`）与降级退避
 * （`createTdRetryTimer`）照 FundsTab，不另写一套节奏。
 *
 * `today` prop 与其它 tab 保持同一形状（页面统一下发），本 tab 不使用。
 */
import { computed, onMounted, onUnmounted, ref, watch } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import { formatTradingDay } from '@/components/trading/TradingDaySelect.vue'
import TdExportToolbar from '@/components/trading/TdExportToolbar.vue'
import { tdApi } from '@/api/td'
import type { TdHistoryAccountEntry } from '@/api/td'
import { copyTextToClipboard } from '@/composables/clipboard'
import { createTdRetryTimer, tdDegradedText } from '@/composables/tdListStore'
import { degradedReasonText, throwIfExportCancelled, useTableExport } from '@/composables/tableExport'
import type { ExportColumn, ExportRunContext } from '@/composables/tableExport'
import { useToastStore } from '@/stores/toast'
import type { TdDegradedReason } from '@/types/api'

/** 页面下发的查询作用域与展示元信息（与委托/成交/持仓/资金 tab 同形，#737；#739 结算单） */
const props = defineProps<{
  date: string
  accountOptions: string[]
  accountMeta: TdHistoryAccountEntry[]
  /** 当前交易日：本 tab 不使用（与其它 tab 保持同一 props 形状，页面统一下发） */
  today: string | null
}>()

const toast = useToastStore()

// ===== 数据状态（三态互斥 + 加载/错误）=====

/** 当前选中账户（默认第一个；空串 = 无账户可查，不发请求） */
const selectedAccount = ref<string>(props.accountOptions[0] ?? '')
/** 结算单原文（null = 尚无正文：加载中/无记录/降级/错误都不得拿空串冒充正文） */
const content = ref<string | null>(null)
/** 加载中 */
const loading = ref(false)
/** HTTP/网络错误文案（非 null = 请求失败态；与降级、无记录区分） */
const error = ref<string | null>(null)
/** 交易库是否可读（false = 降级：200 + available:false，不是 HTTP 错误） */
const available = ref(true)
/** 降级原因（rest §2.9.8 五码；文案由 `tdDegradedText` 统一给出） */
const degradedReason = ref<string | null>(null)
/** 404 = 该账户在该交易日没有结算单（正常业务态，不重试） */
const notFound = ref(false)

// ===== 账户展示名 =====

/** 历史账户元信息索引（展示名回落） */
const accountMetaById = computed<Map<string, TdHistoryAccountEntry>>(
  () => new Map(props.accountMeta.map(entry => [entry.account_id, entry])),
)

/** 账户展示名：`account_name`（空则由 `account_id` 回落） */
function accountLabel(account: string): string {
  return accountMetaById.value.get(account)?.account_name || account
}

/** 页面是否下发了可查询的账户集合（空集合 = 空态「暂无账户」，不发请求） */
const hasAccounts = computed<boolean>(() => props.accountOptions.length > 0)

// ===== 加载（单请求基线 + 请求代次守卫 + 降级退避）=====

/** 请求代次：切账户/切日期并发时，旧响应不得覆盖新作用域 */
let requestSeq = 0
/** 卸载后不再写状态/不再重试 */
let disposed = false
/** 降级/失败重试定时器（与委托/成交/持仓/资金共用唯一实现，退避口径一致） */
const retryTimer = createTdRetryTimer()
let retryAttempt = 0

function scheduleRetry(): void {
  if (disposed) return
  retryTimer.schedule(retryAttempt, () => {
    void loadStatement(false)
  })
  retryAttempt += 1
}

/** 清理上一作用域的正文与各态（切账户/切日期时先清，避免旧结算单留在新作用域上） */
function clearResult(): void {
  content.value = null
  notFound.value = false
  error.value = null
}

/**
 * 拉当前作用域的结算单（挂载、切账户/日期、降级/错误重试共用同一入口）。
 *
 * `reset` = 作用域已变（先清旧正文）；重试传 false（与资金 tab 同口径）。
 * 降级/失败不伪造空态：空态只由 404（服务端明确说「没有」）产生。
 */
async function loadStatement(reset: boolean): Promise<void> {
  if (disposed) return
  const seq = ++requestSeq
  if (reset) clearResult()
  const accountId = selectedAccount.value
  if (accountId === '' || props.date === '') {
    // 无账户 / 无交易日 = 没有可查询的作用域，不发请求也不重试
    content.value = null
    notFound.value = false
    error.value = null
    available.value = true
    degradedReason.value = null
    loading.value = false
    retryTimer.clear()
    return
  }
  loading.value = true
  try {
    const response = await tdApi.getSettlementStatement({
      accountId,
      date: props.date,
    })
    // 在途时卸载 / 作用域已变：丢弃响应（旧账户/旧日期的结算单不得覆盖新作用域）
    if (disposed || seq !== requestSeq) return
    if (response.kind === 'degraded') {
      available.value = false
      degradedReason.value = response.reason
      content.value = null
      notFound.value = false
      error.value = null
      scheduleRetry()
      return
    }
    available.value = true
    degradedReason.value = null
    error.value = null
    retryAttempt = 0
    retryTimer.clear()
    if (response.kind === 'empty') {
      content.value = null
      notFound.value = true
    } else {
      content.value = response.content
      notFound.value = false
    }
  } catch (e) {
    if (disposed || seq !== requestSeq) return
    error.value = e instanceof Error ? e.message : String(e)
    content.value = null
    notFound.value = false
    scheduleRetry()
  } finally {
    if (!disposed && seq === requestSeq) loading.value = false
  }
}

/** 重拉当前作用域（切账户/切日期/错误重试共用的同一入口） */
function reload(): Promise<void> {
  return loadStatement(true)
}

/** 降级提示文案（与委托/成交/持仓/资金共用唯一实现；reason 为 rest §2.9.8 五码） */
const degradedText = computed<string>(
  () => tdDegradedText(degradedReason.value as TdDegradedReason | null),
)

// ===== 复制 =====

/** 有正文才可复制（加载中/无记录/降级/错误都不可用） */
const canCopy = computed<boolean>(() => content.value !== null && content.value !== '')

/** 复制结算单原文：失败必须可见（toast），不静默、不弹原生 alert（照 SysmonHistoryTab 先例）。
 *  成功不弹 toast（ADR 0080 决策 4：「已复制」是纯操作回执，不构成系统状态）。 */
async function handleCopy(): Promise<void> {
  if (content.value === null || content.value === '') return
  if (!await copyTextToClipboard(content.value)) {
    toast.error('复制失败：浏览器不允许访问剪贴板')
  }
}

// ===== 导出 CSV（#740：复制原文按钮独立保留；CSV = 该交易日全部账户的结算单原文，一行一份）=====

/** 导出行：一行 = 一个账户在该交易日的一份结算单原文 */
interface SettlementExportRow {
  account_id: string
  account_name: string
  content: string
}

/**
 * CSV 列 = 账户 / 账户名称 / 交易日 / 结算单原文。
 * 原文里的换行/逗号由 CSV 纯函数按 RFC 4180 引号包裹，**不在这里 trim/替换**。
 */
const EXPORT_COLUMNS: readonly ExportColumn<SettlementExportRow>[] = [
  { label: '账户', value: row => row.account_id },
  { label: '账户名称', value: row => row.account_name },
  { label: '交易日', value: () => props.date },
  { label: '结算单原文', value: row => row.content },
]

/**
 * 导出数据源：遍历页面下发的该交易日**全部历史账户**，逐个直查结算单原文。
 *
 * - `empty`（404）= 该账户该日无结算单，跳过（不是失败）；
 * - `degraded` = 交易库不可读，抛可读原因由 composable 统一提示「导出失败：…」；
 * - 每账户前后查一次取消、每收集一行回报进度（长循环可取消，不生成半份文件）。
 */
async function collectSettlementsForExport(
  ctx: ExportRunContext,
): Promise<readonly SettlementExportRow[]> {
  const rows: SettlementExportRow[] = []
  for (const accountId of props.accountOptions) {
    throwIfExportCancelled(ctx)
    const response = await tdApi.getSettlementStatement({ accountId, date: props.date })
    if (response.kind === 'degraded') {
      throw new Error(degradedReasonText(response.reason))
    }
    if (response.kind === 'available') {
      rows.push({
        account_id: accountId,
        account_name: accountLabel(accountId),
        content: response.content,
      })
      ctx.reportRows(rows.length)
    }
    throwIfExportCancelled(ctx)
  }
  return rows
}

const {
  exporting, collectedRows, errorText, resultText, canExport,
  startExport, cancelExport,
} = useTableExport<SettlementExportRow>({
  tabLabel: '结算单',
  tradingDay: () => props.date,
  columns: () => EXPORT_COLUMNS,
  collect: collectSettlementsForExport,
})

// ===== 账户下拉 =====

/** 账户切换：新作用域重拉（请求代次守卫丢弃旧响应） */
function handleAccountChange(event: Event): void {
  selectedAccount.value = (event.target as HTMLSelectElement).value
  void reload()
}

onMounted(() => {
  // 页面在 ready 后才挂载本组件，props 已就位；重新武装降级重试定时器（卸载只停流量）
  retryTimer.reset()
  void loadStatement(true)
})

onUnmounted(() => {
  disposed = true
  retryTimer.dispose()
})

/**
 * 交易日 / 历史账户集变化 = 新查询作用域：选中账户已不在新选项里（或从未选中）时回落第一个，
 * 然后按新作用域重拉。账户仍在集合里则保持用户选择（重试/重载不打断选择）。
 */
watch(
  () => [props.date, props.accountOptions] as const,
  () => {
    if (!props.accountOptions.includes(selectedAccount.value)) {
      selectedAccount.value = props.accountOptions[0] ?? ''
    }
    void reload()
  },
)
</script>

<template>
  <div class="td-settlement">
    <div class="td-settlement__toolbar">
      <div class="td-settlement__toolbar-left">
        <span class="td-settlement__meta">
          <template v-if="date">交易日 {{ formatTradingDay(date) }}</template>
          <template v-else>未选择交易日</template>
        </span>
        <div v-if="hasAccounts" class="td-settlement__account">
          <label class="td-settlement__account-label" for="td-settlement-account">账户</label>
          <select
            id="td-settlement-account"
            class="ds-select td-settlement__select"
            data-test="td-settlement-account"
            :value="selectedAccount"
            @change="handleAccountChange"
          >
            <option
              v-for="account in accountOptions"
              :key="account"
              :value="account"
            >{{ accountLabel(account) }}</option>
          </select>
        </div>
      </div>
      <div class="td-settlement__toolbar-right">
        <TdExportToolbar
          :exporting="exporting"
          :exported-rows="collectedRows"
          :error-text="errorText"
          :result-text="resultText"
          :selected-count="0"
          :export-disabled="!canExport"
          :show-copy-selected="false"
          @export="startExport"
          @cancel="cancelExport"
        />
        <button
          class="ds-btn ds-btn--secondary ds-btn--sm"
          type="button"
          data-test="td-settlement-copy"
          :disabled="!canCopy"
          @click="handleCopy"
        >复制</button>
      </div>
    </div>

    <!-- 降级提示条（契约 webui-ws §5 第 13 条：统一提示 + 自动退避重试，不伪造空态） -->
    <div
      v-if="!available"
      class="td-settlement__degraded"
      role="status"
      data-test="td-settlement-degraded"
    >
      <Icon name="Tips" :size="14" />
      <span>{{ degradedText }}</span>
    </div>

    <!-- HTTP/网络错误：与降级区分（错误是请求没拿到结论，降级是库不可读） -->
    <div
      v-if="error !== null"
      class="td-settlement__error"
      role="alert"
      data-test="td-settlement-error"
    >
      <span>{{ error }}</span>
      <button
        class="ds-btn ds-btn--secondary ds-btn--sm"
        type="button"
        data-test="td-settlement-retry"
        @click="reload"
      >重试</button>
    </div>

    <div class="td-settlement__body">
      <!-- 无历史账户：没有可查询的作用域 -->
      <div
        v-if="!hasAccounts"
        class="td-settlement__empty ds-empty"
        data-test="td-settlement-no-accounts"
      >
        <div class="ds-empty__icon"><Icon name="Bar-list" :size="20" /></div>
        <p class="ds-empty__title">暂无账户</p>
        <p class="ds-empty__desc">交易库中没有该交易日的账户记录</p>
      </div>
      <div
        v-else-if="loading && content === null"
        class="td-settlement__loading"
        role="status"
        data-test="td-settlement-loading"
      >加载中...</div>
      <!-- 404：服务端明确说该账户该日没有结算单（正常业务态，不重试） -->
      <div
        v-else-if="notFound"
        class="td-settlement__empty ds-empty"
        data-test="td-settlement-empty"
      >
        <div class="ds-empty__icon"><Icon name="Bar-list" :size="20" /></div>
        <p class="ds-empty__title">该账户在该交易日没有结算单</p>
        <p class="ds-empty__desc">结算单在交易账户登录并查询结算后归档</p>
      </div>
      <!-- 结算单原文：等宽、保留换行与空白（.ds-code 自带 white-space: pre + overflow: auto） -->
      <pre
        v-else-if="content !== null"
        class="ds-code td-settlement__content"
        data-test="td-settlement-content"
      >{{ content }}</pre>
    </div>
  </div>
</template>

<style scoped>
.td-settlement {
  position: relative;
  display: flex;
  flex-direction: column;
  min-height: 0;
  height: 100%;
  gap: var(--spacer-8);
}

.td-settlement__toolbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  flex-wrap: wrap;
}

.td-settlement__toolbar-left,
.td-settlement__toolbar-right {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
}

.td-settlement__meta {
  font-size: var(--body-sm-font-size);
  color: var(--text-secondary);
  font-variant-numeric: tabular-nums;
}

.td-settlement__account {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
}

/* 「账户」标签：横向弹性容器里唯一的纯文本元素——必须自己拒绝换行与收缩，
   否则空间不足时会被压到单字宽、「账」「户」上下叠字（#793 根因修复）。 */
.td-settlement__account-label {
  flex-shrink: 0;
  white-space: nowrap;
  font-size: var(--body-sm-font-size);
  color: var(--text-secondary);
}

.td-settlement__select {
  min-width: 200px;
}

.td-settlement__degraded {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-warning-default);
  border-radius: var(--radius-8);
  background: var(--status-warning-surface-l1);
  color: var(--status-warning-default);
  font-size: var(--body-sm-font-size);
}

.td-settlement__error {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-error-default);
  border-radius: var(--radius-8);
  background: var(--status-error-surface-l1);
  color: var(--status-error-default);
  font-size: var(--body-sm-font-size);
}

.td-settlement__body {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
}

/* 结算单正文：撑满剩余空间、保留换行与空白；长行由 .ds-code 的 overflow: auto 横向滚动 */
.td-settlement__content {
  flex: 1;
  min-height: 0;
  margin: 0;
}

.td-settlement__loading {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

.td-settlement__empty {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  height: 100%;
  gap: var(--spacer-4);
  text-align: center;
  color: var(--text-tertiary);
}
</style>
