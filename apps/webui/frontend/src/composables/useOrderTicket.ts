/**
 * 下单板的**打开状态与跨组件交接**（#554）。
 *
 * 打开/关闭状态**不在这里**：浮窗的开关本身就是 `useFloatingWindow` 的状态（#552），
 * 下单板只是浮窗的第一个内容物。本模块只加两件浮窗基础设施不该知道的事：
 *
 * 1. **一次性预填交接**：触发点（侧栏入口在 `Sidebar.vue`、持仓行在 `DashboardView.vue`）
 *    与浮窗宿主（`FloatingWindowHost.vue`，挂在壳层之外）是两棵互不相属的组件树。
 *    预填草稿经模块级 ref 传递，面板挂载时**取走即清空**——否则关闭再打开会重复套用
 *    上一次双击留下的旧持仓参数。
 * 2. **回报通知**：面板在等某个 `order_id` 的回报；`td_order_report` 由 `wsHandlers`
 *    单点分发给本模块，再转给当前面板实例。用监听器集合而不是全局 ref：面板关闭
 *    （`v-if` 卸载）即摘除，不留悬挂回调；且面板自己决定「只关心自己等的那个 id」。
 *
 * ## 为什么不把 pending 也放这里
 *
 * pending 的生命周期 = 面板实例的生命周期（等待期间面板必然打开）。放模块级会让
 * 「关闭浮窗再打开」继承上一笔的等待态，而回报可能已经错过了——面板重新挂载时无从判断，
 * 只会显示一个永远不结束的「提交中」。所以 pending 留在面板内，模块只转发回报。
 */
import { ref } from 'vue'
import type { Ref } from 'vue'
import type { TdOrderRow } from '@/types/api'
import type { OrderTicketDraft } from './orderTicket'
import type { Size } from './floatingWindow'
import { useFloatingWindow } from './useFloatingWindow'

/**
 * 下单板的浮窗尺寸（#554 用户 8080 验收反馈「不要很大」）。
 *
 * `width` 是**实际生效**的宽度（`FloatingWindow` 桌面形态写进内联样式）：400 是把「左标签 +
 * 控件 + 右侧行情梯」放得下的最小常用宽度（再窄行情列会把合约输入框挤成一条缝）。
 * `height` 只是**几何夹紧用的标称高度**（浮窗高度仍由内容决定，`FloatingWindow` 不写死
 * height）——这里取终端布局的实测高度 413；夹紧值小于实际高度会让「窗口永远不离屏」
 * 在底边失效。
 * 手机形态（底部面板）不使用该尺寸，由停靠态决定。
 */
export const ORDER_TICKET_WINDOW_SIZE: Size = { width: 400, height: 413 }

/**
 * 预填草稿：非 null = 最近一次"带预填打开"的请求，由面板挂载时消费。
 * 刻意不导出 `readonly` 包装：面板需要 `takePrefill()` 原子地取走并清空。
 */
const prefill = ref<OrderTicketDraft | null>(null)

/** 回报监听器（面板注册；`wsHandlers` 的 `td_order_report` 分发） */
type OrderTicketReportListener = (row: TdOrderRow) => void
const reportListeners = new Set<OrderTicketReportListener>()

/** 取走并清空预填（无预填返回 null）。清空是语义的一部分，见文件头。 */
export function takeOrderTicketPrefill(): OrderTicketDraft | null {
  const draft = prefill.value
  prefill.value = null
  return draft
}

/** 订阅「该 order_id 的回报已到达」。返回退订函数（面板 `onBeforeUnmount` 调用）。 */
export function subscribeOrderTicketReport(listener: OrderTicketReportListener): () => void {
  reportListeners.add(listener)
  return () => {
    reportListeners.delete(listener)
  }
}

/**
 * 分发一条委托回报（`wsHandlers` 的 `td_order_report` 处理器调用）。
 *
 * 不去重、不筛选：每个面板实例自己按 `order_id` 判断是否与自己有关——本模块不知道
 * 当前在等哪一笔（理由见文件头「为什么不把 pending 放这里」）。
 */
export function notifyOrderTicketReport(row: TdOrderRow): void {
  for (const listener of reportListeners) listener(row)
}

/** 测试专用：清空预填与监听器（模块级单例会跨用例泄漏） */
export function resetOrderTicketForTest(): void {
  prefill.value = null
  reportListeners.clear()
}

export function useOrderTicket() {
  const floating = useFloatingWindow()

  /** 侧栏常驻入口的「空白下单一笔」：不继承任何预填 */
  function openBlank(): void {
    prefill.value = null
    floating.open()
  }

  /**
   * 带预填打开（双击持仓行 / 行内「下单」按钮）。
   * 已打开时**原地替换**内容：面板的 prefill watcher 会接管（单实例、换合约原地替换）。
   */
  function openWith(draft: OrderTicketDraft): void {
    prefill.value = { ...draft }
    floating.open()
  }

  /** 侧栏入口是同一按钮的开关：开着就关，否则空白打开 */
  function toggle(): void {
    if (floating.isOpen.value) floating.close()
    else openBlank()
  }

  return {
    isOpen: floating.isOpen,
    prefill: prefill as Readonly<Ref<OrderTicketDraft | null>>,
    openBlank,
    openWith,
    toggle,
    close: floating.close,
  }
}
