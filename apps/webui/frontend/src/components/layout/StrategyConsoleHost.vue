<script setup lang="ts">
/**
 * 策略控制台独立宿主（#1010，契约 rest §2.14 / §4）。
 *
 * 挂在 `App.vue` 顶层（与 `FloatingWindowHost` 同层、`AppShell` 之外），因此跨路由常驻。
 * 复用通用 `FloatingWindow` 容器，但**使用独立状态**（`useStrategyConsole` 的
 * `targetStrategyId` / `isOpen`）与独立位置记忆 scope（`dzstrategyconsole`）：
 * 与下单板的 `useFloatingWindow` / `useOrderTicket` 单例互不影响。
 *
 * 单实例：打开另一策略即覆盖目标，标题与历史面板随之切换；关闭清空目标（面板卸载）。
 * 仅管理员可见：非管理员即使被直接写入 `targetStrategyId` 也不渲染、不发起历史请求。
 */
import { computed } from 'vue'
import FloatingWindow from '@/components/shared/FloatingWindow.vue'
import StrategyConsolePanel from '@/components/strategy/StrategyConsolePanel.vue'
import {
  STRATEGY_CONSOLE_STORAGE_SCOPE,
  STRATEGY_CONSOLE_WINDOW_SIZE,
  useStrategyConsole,
} from '@/composables/useStrategyConsole'
import { useAuthStore } from '@/stores/auth'

const auth = useAuthStore()
const strategyConsole = useStrategyConsole()

const isAdmin = computed(() => auth.isAdmin)
/** 打开态 = 管理员且目标非空；非管理员防御性不展示 */
const isOpen = computed(() => isAdmin.value && strategyConsole.isOpen.value)
/** 当前策略 ID（非管理员视为 null） */
const strategyId = computed(() => (isAdmin.value ? strategyConsole.targetStrategyId.value : null))
/** role="dialog" 的可访问名来源：必须显示策略 ID */
const title = computed(() => (
  strategyId.value ? `策略控制台 · ${strategyId.value}` : '策略控制台'
))

function onUpdateOpen(value: boolean): void {
  if (!value) strategyConsole.closeStrategyConsole()
}
</script>

<template>
  <FloatingWindow
    :open="isOpen"
    :title="title"
    :size="STRATEGY_CONSOLE_WINDOW_SIZE"
    :storage-scope="STRATEGY_CONSOLE_STORAGE_SCOPE"
    @update:open="onUpdateOpen"
  >
    <StrategyConsolePanel v-if="strategyId" :strategy-id="strategyId" />
  </FloatingWindow>
</template>
