<script setup lang="ts">
/**
 * 风控页内容卡片外壳（#587）：统一标题 / 副标题 / 边框 / 间距。
 *
 * 为什么要一个外壳组件：留证物要求「配置区与告警区域在视觉上可分别截图」——每类留证物
 * 必须落在**独立、边界清晰**的卡片里，而不是一页连续滚动的内容。把卡片语义收敛到一处，
 * 才能保证五块内容（统计 / 阈值设置 / 越限预警 / 暂停交易 / 批量撤单）在外观上一致。
 */
defineProps<{
  /** 卡片标题（页面大纲 h2） */
  title: string
  /** 标题右侧的说明文字（口径 / 数据来源 / 操作提示） */
  hint?: string
  /** 测试定位（`data-test`） */
  testId?: string
}>()
</script>

<template>
  <section class="risk-card" :data-test="testId">
    <header class="risk-card__header">
      <h2 class="risk-card__title">{{ title }}</h2>
      <span v-if="hint" class="risk-card__hint">{{ hint }}</span>
    </header>
    <div class="risk-card__body">
      <slot />
    </div>
  </section>
</template>

<style scoped>
.risk-card {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
  padding: var(--spacer-16);
  background: var(--bg-base-secondary);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-12);
  min-width: 0;
}

.risk-card__header {
  display: flex;
  align-items: baseline;
  justify-content: space-between;
  gap: var(--spacer-12);
  flex-wrap: wrap;
}

.risk-card__title {
  margin: 0;
  font-size: var(--heading-sm-font-size);
  line-height: var(--heading-sm-line-height);
  font-weight: var(--heading-sm-font-weight);
  color: var(--text-default);
}

.risk-card__hint {
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-tertiary);
}

.risk-card__body {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
  min-width: 0;
}
</style>
