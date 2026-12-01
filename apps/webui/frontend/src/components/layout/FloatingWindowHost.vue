<script setup lang="ts">
/**
 * 浮窗宿主（#552）：把浮窗挂到**应用壳层之外**，使它跨路由常驻。
 *
 * ## 为什么是独立宿主组件，而不是让入口直接用 `FloatingWindow`
 *
 * 入口（侧栏底部按钮）在 `Sidebar.vue` 里，属于壳层内部——路由切换时壳层不重建，但它
 * 仍在 `#app` 内、受 `overflow` / 层叠上下文影响。浮窗必须脱离这些：宿主挂在 `App.vue`
 * 顶层（与 `ToastContainer` 同层），内部再 `Teleport to="body"`。
 *
 * ## 内容 = 下单板（#554）
 *
 * `FloatingWindow` 保持通用容器（#552 的边界：它不知道里面是什么），业务内容由本宿主装配。
 * 下单板的打开状态与一次性预填在 `composables/useOrderTicket`：侧栏入口与持仓行双击都写
 * 那一个模块，宿主只负责把它渲染出来。
 *
 * 浮窗内部 `v-if="open"`：关闭时面板整体卸载，因此「关闭再打开」是一次新的会话（草稿重置、
 * 重新拉一次合约/委托候选），而「切换路由」不会卸载宿主，面板内容照常保留（#554 AC）。
 */
import FloatingWindow from '@/components/shared/FloatingWindow.vue'
import OrderTicketPanel from '@/components/trading/OrderTicketPanel.vue'
import { ORDER_TICKET_WINDOW_SIZE, useOrderTicket } from '@/composables/useOrderTicket'

const ticket = useOrderTicket()

/** 浮窗标题（role="dialog" 的可访问名来源） */
const TITLE = '下单'
</script>

<template>
  <FloatingWindow
    :open="ticket.isOpen.value"
    :title="TITLE"
    :size="ORDER_TICKET_WINDOW_SIZE"
    @update:open="ticket.close()"
  >
    <OrderTicketPanel />
  </FloatingWindow>
</template>
