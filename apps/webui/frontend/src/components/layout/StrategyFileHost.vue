<script setup lang="ts">
/**
 * 策略文件工作区独立宿主（#1313，契约 rest §2.14 / §4；ADR 0099）。
 *
 * 挂在 `App.vue` 顶层（`StrategyConsoleHost` 之后、`ToastContainer` 之前，`AppShell` 之外），
 * 因此跨路由常驻。复用通用 `FloatingWindow` 容器，但使用独立状态（`useStrategyFileWorkspace`
 * 的 `targetStrategyId` / `isOpen`）与独立位置记忆 scope（`dzstrategyfiles`，按登录用户
 * 加前缀 `dzstrategyfiles:<userId>`）：与下单板 / 策略控制台互不影响，不跨设备同步。
 *
 * 单实例：打开另一策略即覆盖目标，标题与工作区随之切换（内部组件以 `:key="strategyId"`
 * 重挂载，清空缓存 / 标签）；关闭清空目标（工作区卸载）。仅管理员可见：非管理员即使被
 * 直接写入 `targetStrategyId` 也不渲染、不发起请求。
 * 工作区浮窗默认 880×640、最小 480×360，开启可调尺寸与最大化（共享浮窗 opt-in 能力）。
 */
import { computed } from 'vue'
import FloatingWindow from '@/components/shared/FloatingWindow.vue'
import StrategyFileWorkspace from '@/components/strategy/StrategyFileWorkspace.vue'
import {
  STRATEGY_FILE_MIN_SIZE,
  STRATEGY_FILE_WINDOW_SIZE,
  strategyFileStorageScope,
  useStrategyFileWorkspace,
} from '@/composables/useStrategyFileWorkspace'
import { useAuthStore } from '@/stores/auth'

const auth = useAuthStore()
const workspace = useStrategyFileWorkspace()

const isAdmin = computed(() => auth.isAdmin)
/** 打开态 = 管理员且目标非空；非管理员防御性不展示 */
const isOpen = computed(() => isAdmin.value && workspace.isOpen.value)
/** 当前策略 ID（非管理员视为 null） */
const strategyId = computed(() => (isAdmin.value ? workspace.targetStrategyId.value : null))
/** role="dialog" 的可访问名来源：必须显示策略 ID */
const title = computed(() => (
  strategyId.value ? `策略文件工作区 · ${strategyId.value}` : '策略文件工作区'
))
/** 本机按用户记忆位置 / 尺寸 / 最大化：scope = dzstrategyfiles:<userId>（无用户回落 dzstrategyfiles） */
const storageScope = computed(() => strategyFileStorageScope(auth.user?.id ?? null))

function onUpdateOpen(value: boolean): void {
  if (!value) workspace.closeStrategyFileWorkspace()
}
</script>

<template>
  <!-- 非管理员不渲染 FloatingWindow：App 级挂载不依赖 matchMedia 桩即可安全渲染（登录前 / 无权限） -->
  <FloatingWindow
    v-if="isAdmin"
    :open="isOpen"
    :title="title"
    :resizable="true"
    :maximizable="true"
    :size="STRATEGY_FILE_WINDOW_SIZE"
    :min-size="STRATEGY_FILE_MIN_SIZE"
    :storage-scope="storageScope"
    @update:open="onUpdateOpen"
  >
    <StrategyFileWorkspace v-if="strategyId" :key="strategyId" :strategy-id="strategyId" />
  </FloatingWindow>
</template>
