<script setup lang="ts">
/**
 * 数据提供商凭据页（#846 / ADR 0083）：从数据浏览页移出的独立整页。
 *
 * 低频配置不该和「查数据」抢同一屏（父 spec #842 用户故事 9）。本页只落**页面骨架**：
 * 页头 + 三块页共享的二级导航 + `ProviderConfigCard`；卡片内部（按服务端目录逐行渲染、
 * 三档状态、展开表单、空态 / 错误态）由 #851 落地，页面不再持有列表逻辑。
 *
 * 可见性门控与原数据浏览页一致：仅 admin 渲染卡片（服务端写端点仍 403 兜底）。
 */
import DataSubNav from '@/components/data/DataSubNav.vue'
import ProviderConfigCard from '@/components/data/ProviderConfigCard.vue'
import { useAuthStore } from '@/stores/auth'

const auth = useAuthStore()
</script>

<template>
  <div class="data-providers-view">
    <div class="page-header data-providers-view__header">
      <h1 class="data-providers-view__title">数据提供商凭据</h1>
    </div>
    <DataSubNav>
      <ProviderConfigCard v-if="auth.isAdmin" />
    </DataSubNav>
  </div>
</template>

<style scoped>
/* 页面级纵向滚动由页面自己声明（#846）：外壳只负责裁剪，不兜底页面滚动 */
.data-providers-view {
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

.data-providers-view__title {
  margin: 0;
  font-size: var(--heading-xl-font-size);
  line-height: var(--heading-xl-line-height);
  font-weight: var(--heading-xl-font-weight);
  color: var(--text-default);
}
</style>
