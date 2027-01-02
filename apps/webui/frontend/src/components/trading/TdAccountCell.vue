<script setup lang="ts">
/**
 * 账户名称单元格（#889）：名称本身是「查看账户 ID」的详情入口。
 *
 * 为什么做成原生按钮而不是只加 title / 小图标：
 * - 账户名称单元格是表格内不导出、不离开表格即可拿到该行 account_id 的详情路径（#848 曾按
 *   窄屏隐藏账户 ID 列，该隐藏规则已由 #1233 取消，但名称入口仍保留）；触摸设备没有 hover，
 *   title 只对鼠标可达，所以入口做成可聚焦、可键盘触发的控件，不把信息压在悬停上。
 * - 原生 button 自带 focus / Enter / Space / 读屏语义，不需要另造 role / tabindex。
 * - 点击只发 `open`，弹窗与开合状态由五张表各自持有（`TdAccountDetailDialog`）：行在
 *   RecycleScroller 里会被回收，模态必须挂在行外，否则滚动即卸载。
 *
 * 样式与列宽来自父级单元格约定：五表把原 `.td-*-col--account` 类与 `cellStyle('account')`
 * 透传到本组件根按钮上，列宽 / 排序 / 对齐与其它列同源，组件不复制四套列定义。
 */
import { computed } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import type { TdAccountDetailTarget } from '@/components/trading/TdAccountDetailDialog.vue'

const props = defineProps<{
  /** 该行账户展示名（调用方按既有口径解析，未起名已回落 account_id） */
  name: string
  /** 行内既有 account_id（与账户 ID 列同源，不二次查询） */
  accountId: string
}>()

const emit = defineEmits<{
  open: [target: TdAccountDetailTarget]
}>()

const label = computed(() => `查看账户 ${props.name} 的账户 ID`)
</script>

<template>
  <button
    type="button"
    class="td-account-cell"
    :title="label"
    :aria-label="label"
    @click="emit('open', { name, accountId })"
  >
    <span class="td-account-cell__name">{{ name }}</span>
    <Icon class="td-account-cell__hint" name="info" :size="12" />
  </button>
</template>

<style scoped>
/* 根按钮即单元格：父级的 .td-*-col 负责 flex / 宽度 / 省略，本组件只重置按钮外观并
   撑满行高（36px 行 → 触摸目标高度 36px）。 */
.td-account-cell {
  display: flex;
  align-items: center;
  align-self: stretch;
  gap: var(--spacer-4);
  width: 100%;
  min-width: 0;
  padding: 0;
  border: 0;
  background: transparent;
  color: inherit;
  font: inherit;
  text-align: left;
  cursor: pointer;
}

.td-account-cell__name {
  flex: 1 1 auto;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.td-account-cell__hint {
  flex: 0 0 auto;
  opacity: 0.55;
}

/* #1375：hover 仅细指针设备生效，防触摸粘滞 */
@media (hover: hover) {
  .td-account-cell:hover .td-account-cell__name {
    text-decoration: underline;
  }

  .td-account-cell:hover .td-account-cell__hint {
    opacity: 1;
  }
}
</style>
