import type { TdAccountSubmitResult } from '@/stores/tdAccounts'
import type { useToastStore } from '@/stores/toast'

/**
 * 账户级操作的**失败 / 超时**提示（交易账户页与风控页共用；#587 收敛逐字重复的文案）。
 *
 * 成功的「已下发」类反馈是操作受理回执、不属 UI 通知面，按 ADR 0080 决策 4 一律删除；
 * 这里只保留失败可见性——预检/传输失败给 error，超时给 warning（`usePending` 已 toast
 * 「超时」，这里的 warning 只补充「已下发、等待回报」这一事实，不得静默）。
 * 动作本身仍在 `stores/tdAccounts`（`setTradingPaused` / `logout`），不在组件里各写一套。
 * 暂停「只拦报单、撤单不受影响」的差异文案在交易账户页与风控页的按钮 title / 说明里，
 * 不依赖成功 toast 承载（#586）。
 */
type ToastStore = ReturnType<typeof useToastStore>

/** 写操作失败：预检/传输失败给 error（超时由 `usePending` 与调用方的 warning 表达） */
function toastSubmitFailure(toast: ToastStore, result: TdAccountSubmitResult): void {
  if (!result.ok && (result.kind === 'conflict' || result.kind === 'failed')) {
    toast.error(result.message)
  }
}

/** 暂停 / 恢复交易的失败 / 超时提示（成功不弹本地 toast） */
export function toastTradingPausedResult(
  toast: ToastStore,
  result: TdAccountSubmitResult,
): void {
  toastSubmitFailure(toast, result)
  if (!result.ok && result.kind === 'timeout') {
    toast.warning('暂停请求已下发，但交易接口未在预期时间内回报配置')
  }
}

/** 强制登出（任意非未登录状态可发 = 强制中断）的失败 / 超时提示（成功不弹本地 toast） */
export function toastTdLogoutResult(
  toast: ToastStore,
  result: TdAccountSubmitResult,
): void {
  toastSubmitFailure(toast, result)
  if (!result.ok && result.kind === 'timeout') {
    toast.warning('登出请求已下发，但未在预期时间内收到进度回报，请检查网关')
  }
}
