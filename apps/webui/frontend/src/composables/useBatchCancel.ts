import { ref, type Ref } from 'vue'
import { ApiTimeoutError } from '@/api/client'
import { tdApi } from '@/api/td'
import { useToastStore } from '@/stores/toast'
import type { TdBatchCancelBody, TdBatchCancelResponse } from '@/types/api'

/**
 * 批量撤单（契约 rest §2.9.15 / 合规 5.5.2 / #586）的请求与结果状态。
 *
 * 为什么抽成 composable 而不是每个页面各写一遍：批量撤单是**唯一同步等计数的交易写端点**，
 * 它的三条不变量在哪个入口都必须一致，复制粘贴迟早漂移：
 * 1. **结果区常驻**（不用 toast 承载计数）：留证物要求「已受理 n 笔 / 已跳过 m 笔」可截图；
 * 2. **504 / 客户端超时 / 网络中断 = 结果未确认**，不得说成失败——本端点不幂等，说成失败会
 *    诱导用户重试，对同一批委托重复发撤单请求（契约 §2.9.15 降级与超时）；
 * 3. `accepted` 不等于已撤：终态仍由 `td_order_report` 异步体现，调用方不得据此改写列表。
 *
 * 两个入口共用本实现：
 * - 委托 tab（`components/trading/OrdersTab.vue`）：范围 = 当前筛选出的单个账户，无合约过滤；
 * - 风控页（`components/risk/RiskBatchCancelPanel.vue`，#587）：范围 + 可选合约输入。
 */

/** 本次批量撤单的范围（契约 rest §2.9.15：按条件，不是勾选集合） */
export interface BatchCancelScope {
  /** 目标账户（必填；路由与归属键） */
  accountId: string
  /** 合约过滤；缺省 / 空串 / 纯空白 = 该账户全部可撤委托 */
  instrumentId?: string
}

/** 结果区文案（两个入口逐字一致；`skipped` 必须标注为「已结束，无需撤」而不是失败） */
export function batchCancelSummaryText(result: TdBatchCancelResponse): string {
  const parts = [
    `已受理 ${result.accepted} 笔 / 已跳过 ${result.skipped} 笔（已结束，无需撤）`,
  ]
  if (result.failed > 0) parts.push(`发送失败 ${result.failed} 笔`)
  if (result.leg_failed > 0) parts.push(`失败 leg ${result.leg_failed} 条`)
  return parts.join(' · ')
}

export interface UseBatchCancel {
  /** 请求在途（同步等计数的端点，最长 5s；按钮必须锁住防重复提交） */
  running: Ref<boolean>
  /** 上一次成功响应（null = 还没成功过 / 已清空） */
  result: Ref<TdBatchCancelResponse | null>
  /** 上一次失败文案（null = 无错误）；「未确认」与「失败」用不同文案 */
  error: Ref<string | null>
  /** 发起一次批量撤单；参数非法（空账户）时 no-op */
  run(scope: BatchCancelScope): Promise<void>
  /** 清空结果区（关闭按钮） */
  reset(): void
}

export function useBatchCancel(): UseBatchCancel {
  const running = ref(false)
  const result = ref<TdBatchCancelResponse | null>(null)
  const error = ref<string | null>(null)
  const toast = useToastStore()

  async function run(scope: BatchCancelScope): Promise<void> {
    const accountId = scope.accountId.trim()
    if (accountId === '' || running.value) return
    const instrumentId = scope.instrumentId?.trim() ?? ''
    const body: TdBatchCancelBody = { account_id: accountId }
    // 契约 §2.9.15：缺省 / 空串 / null = 该账户全部可撤委托。空串是合法的「不过滤」值，
    // 因此省掉字段而不是传空串（两种形态服务端都接受，这里只保留一种，避免两端各写一遍）。
    if (instrumentId !== '') body.instrument_id = instrumentId

    running.value = true
    error.value = null
    result.value = null
    try {
      const response = await tdApi.batchCancel(body)
      // 计数**不**用 toast 承载：本文件头注释第 1 条不变量就是「结果区常驻」——留证物要求
      // 「已受理 n 笔 / 已跳过 m 笔」可截图，瞬态 toast 会自己消失（ADR 0080 决策 4）。
      // 结果区由入口的 result 分支渲染（`batchCancelSummaryText`）。
      result.value = response
    } catch (err) {
      // **「结果不明」与「失败」必须分开**（契约 rest §1 写端点超时规则 / §2.9.15）：
      // 1. 504：服务端等 td 的计数响应超时（请求可能已经发出去了）；
      // 2. `ApiTimeoutError`：**客户端** 10s 超时，且它刻意不带 status（见 api/client.ts：
      //    给它编个状态码会让 UI 敢断言「没受理」）；
      // 3. 无 status 的其它错误：网络中断 / 服务端不可达——请求可能已到达服务端。
      // 三者都属于「结果不明」，**不得**说成「失败」，否则用户会手动重试，而本端点不幂等。
      const status = (err as { status?: number } | null)?.status
      const unconfirmed = status === 504 || status === undefined || err instanceof ApiTimeoutError
      error.value = unconfirmed
        ? '批量撤单结果未确认，请查看委托列表确认'
        : '批量撤单失败，请稍后重试'
      toast.error(error.value)
    } finally {
      running.value = false
    }
  }

  function reset(): void {
    result.value = null
    error.value = null
  }

  return { running, result, error, run, reset }
}
