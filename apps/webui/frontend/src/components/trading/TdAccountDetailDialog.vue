<script setup lang="ts">
/**
 * 账户详情弹窗（#889）：由账户名称单元格的详情入口打开（#1233 起窄屏也直接渲染账户 ID 列，
 * 详情入口作为表格内查看路径保留）。
 *
 * 只承载两行事实（账户名称 + 本行 account_id），复用共用 `Modal`：焦点陷阱 / 滚动锁 /
 * Esc 关最上层全部现成，不新造对话框。开合状态由五张表各自持有（`TradingDataView` 用
 * v-show 同时挂载各 tab，共享单例会四开），本组件无状态、只发 `close`。
 */
import Modal from '@/components/shared/Modal.vue'

/** 详情入口的目标：账户展示名 + 行内既有 account_id（不二次查询，与账户 ID 列同源）。 */
export interface TdAccountDetailTarget {
  name: string
  accountId: string
}

defineProps<{
  target: TdAccountDetailTarget | null
}>()

const emit = defineEmits<{
  close: []
}>()
</script>

<template>
  <Modal :open="target !== null" title="账户详情" @close="emit('close')">
    <dl class="td-account-detail">
      <div class="td-account-detail__row">
        <dt class="td-account-detail__label">账户名称</dt>
        <dd class="td-account-detail__value" data-test="td-account-detail-name">{{ target?.name }}</dd>
      </div>
      <div class="td-account-detail__row">
        <dt class="td-account-detail__label">账户 ID</dt>
        <dd
          class="td-account-detail__value td-account-detail__value--id"
          data-test="td-account-detail-id"
        >{{ target?.accountId }}</dd>
      </div>
    </dl>
  </Modal>
</template>

<style scoped>
.td-account-detail {
  display: grid;
  gap: var(--spacer-12);
  margin: 0;
}

.td-account-detail__row {
  display: grid;
  grid-template-columns: 88px 1fr;
  align-items: baseline;
  gap: var(--spacer-12);
}

.td-account-detail__label {
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
}

.td-account-detail__value {
  margin: 0;
  color: var(--text-default);
  font-size: var(--body-base-font-size);
  overflow-wrap: anywhere;
}

/* 账户 ID 是柜台真实账户号：等宽字体 + 可断行，长 ID 不被对话框裁掉。 */
.td-account-detail__value--id {
  font-family: var(--font-family-mono);
}
</style>
