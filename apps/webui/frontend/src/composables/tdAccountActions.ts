import type { TdAccountSubmitResult } from '@/stores/tdAccounts'
import type { useToastStore } from '@/stores/toast'

/**
 * 账户级操作的结果提示（交易账户页与风控页共用；#587 收敛逐字重复的三段 toast 文案）。
 *
 * 为什么值得抽：同一行为的用户可见文案属于行为的一部分——「暂停只拦报单、撤单不受影响」
 * 这句话如果两处各写一遍，改一处漏一处就会出现「交易账户页说清楚了、风控页没说」的验收
 * 事故（S9 留证物恰恰要展示这条差异）。抽出来的只是**文案与分级**，动作本身仍在
 * `stores/tdAccounts`（`setTradingPaused` / `logout`），不在组件里各写一套。
 */
type ToastStore = ReturnType<typeof useToastStore>

/** 写操作结果分级：预检/传输失败给 error、超时给 warning（usePending 已 toast，不能重复） */
function toastSubmitFailure(toast: ToastStore, result: TdAccountSubmitResult): void {
  if (!result.ok && (result.kind === 'conflict' || result.kind === 'failed')) {
    toast.error(result.message)
  }
}

/**
 * 暂停 / 恢复交易的结果提示。
 * @param wasPaused 操作前的状态（决定恢复/暂停文案）
 */
export function toastTradingPausedResult(
  toast: ToastStore,
  result: TdAccountSubmitResult,
  wasPaused: boolean,
): void {
  toastSubmitFailure(toast, result)
  if (result.ok) {
    toast.success(
      wasPaused
        ? '已提交恢复交易请求，等待交易接口回报配置'
        : '已提交暂停交易请求；该账户新报单将被本地拒绝，撤单不受影响',
    )
  } else if (result.kind === 'timeout') {
    toast.warning('暂停请求已下发，但交易接口未在预期时间内回报配置')
  }
}

/**
 * 强制登出（任意非未登录状态可发 = 强制中断）的结果提示。
 * @param displayName 账户展示名（不复用 account_id 以免两处文案不一致）
 */
export function toastTdLogoutResult(
  toast: ToastStore,
  result: TdAccountSubmitResult,
  displayName: string,
): void {
  toastSubmitFailure(toast, result)
  if (result.ok) {
    toast.success(`已下发登出请求：${displayName}`)
  } else if (result.kind === 'timeout') {
    toast.warning('登出请求已下发，但未在预期时间内收到进度回报，请检查网关')
  }
}
