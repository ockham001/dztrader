<script setup lang="ts">
/**
 * 第三方导入合约页（#846 / ADR 0083）：从数据浏览页移出的独立整页。
 *
 * 一次多步导入需要一整页，不跟表格抢同一屏（父 spec #842 用户故事 10）。本页只落
 * **页面骨架**：页头 + 三块页共享的二级导航 + `ImportWizardCard`——向导的六步、批次状态机
 * 与轮询逻辑原样搬运、不重写。整页形态（桌面左侧竖向步骤条 + 底部上一步/下一步；
 * 手机顶部「第 N / 6 步」+ 固定主按钮底栏）由 #852 落在向导组件内，本页只保留一个 `h1`，
 * 不再加第二段描述（描述文案仍由向导自己给出，避免同一屏两套标题 / 两段引导）。
 *
 * 可见性门控与原数据浏览页一致：仅 admin 渲染向导（服务端写端点仍 403 兜底）。
 */
import DataSubNav from '@/components/data/DataSubNav.vue'
import ImportWizardCard from '@/components/data/ImportWizardCard.vue'
import { useAuthStore } from '@/stores/auth'

const auth = useAuthStore()
</script>

<template>
  <div class="data-import-view">
    <div class="page-header data-import-view__header">
      <h1 class="data-import-view__title">第三方导入合约</h1>
    </div>
    <DataSubNav>
      <ImportWizardCard v-if="auth.isAdmin" />
    </DataSubNav>
  </div>
</template>

<style scoped>
/* 页面级纵向滚动由页面自己声明（#846）：外壳只负责裁剪，不兜底页面滚动 */
.data-import-view {
  flex: 1;
  display: flex;
  flex-direction: column;
  min-height: 0;
  max-width: 1600px;
  width: 100%;
  margin: 0 auto;
  padding: var(--spacer-32) var(--spacer-24);
  overflow-y: auto;
}

.page-header {
  margin-bottom: var(--spacer-24);
}

.data-import-view__title {
  margin: 0;
  font-size: var(--heading-xl-font-size);
  line-height: var(--heading-xl-line-height);
  font-weight: var(--heading-xl-font-weight);
  color: var(--text-default);
}
</style>
