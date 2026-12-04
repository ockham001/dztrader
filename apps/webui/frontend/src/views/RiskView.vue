<script setup lang="ts">
/**
 * 风控页（#587 / #574 的留证物承载页；替代原 `/risk` 占位页）。
 *
 * 页面承载 `docs/compliance/tzqx-0004-acceptance.md` §3 要求的四类留证物，按卡片分块，
 * 每块可以**单独截图**（留证物是逐项拍摄的，不是一页整屏）：
 * 1. 报撤单统计（S4）+ 重复报单三类（S5）——「报单 / 撤单两个独立数字」「三类重复分开」；
 * 2. 阈值设置（S6 测试点 1/3/5）与越限预警（S6 测试点 2/4/6）——**两张独立卡片**，
 *    「设置」与「警示」可以分别截图、互不遮挡；
 * 3. 暂停交易 / 强制登出（S9）——功能入口 + 暂停后的拒单行为说明；
 * 4. 批量撤单（S10）——按账户 / 可选合约，结果区常驻展示「已受理 n 笔 / 已跳过 m 笔」。
 *
 * **为什么在视图层统一 init/dispose 三个 store**：本页多张卡片共享 `tdRiskStats` /
 * `tdStats` / `tdAccounts` 三个 store。仓库惯例是「组件自行 init/dispose」，但同一 store
 * 被多张卡片各自挂载会互相打断（后挂载的 dispose 会停掉先挂载的轮询）。因此生命周期收敛
 * 到本视图：卡片是纯展示/交互层，不碰 store 的初始化。
 *
 * 轮询语义（契约 webui-ws §5 第 10 条 / 契约 rest §2.9.5、§2.9.14）：两个统计 store 都在
 * `init()` 里拉一次 REST 基线并 ≤1Hz 轮询；离开页面即停，不产生无视图的流量。
 */
import { onMounted, onUnmounted } from 'vue'
import RiskStatsPanel from '@/components/risk/RiskStatsPanel.vue'
import RiskThresholdPanel from '@/components/risk/RiskThresholdPanel.vue'
import RiskPausePanel from '@/components/risk/RiskPausePanel.vue'
import RiskBatchCancelPanel from '@/components/risk/RiskBatchCancelPanel.vue'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { useTdRiskStatsStore } from '@/stores/tdRiskStats'
import { useTdStatsStore } from '@/stores/tdStats'

const tdAccounts = useTdAccountsStore()
const riskStats = useTdRiskStatsStore()
const tdStats = useTdStatsStore()

onMounted(() => {
  // 账户注册表（展示名 / 账户选择 / 暂停与批量撤单的账户列表）与两个统计基线一起拉
  void tdAccounts.init()
  void riskStats.init()
  void tdStats.init()
})

onUnmounted(() => {
  // 离开页面即停轮询与注册表自愈重试（无视图不应产生请求）
  riskStats.dispose()
  tdStats.dispose()
  tdAccounts.dispose()
})
</script>

<template>
  <div class="risk-view">
    <div class="page-header risk-view__header">
      <h1 class="risk-view__title">风控</h1>
      <p class="risk-view__subtitle">
        合规留证：报撤单统计（S4）· 重复报单（S5）· 阈值设置与预警（S6）· 暂停交易（S9）· 批量撤单（S10）
      </p>
    </div>

    <div class="risk-view__grid">
      <RiskStatsPanel class="risk-view__full" />
      <RiskThresholdPanel class="risk-view__full" />
      <RiskPausePanel />
      <RiskBatchCancelPanel />
    </div>
  </div>
</template>

<style scoped>
.risk-view {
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

.risk-view__header {
  margin-bottom: var(--spacer-24);
}

.risk-view__title {
  margin: 0;
  font-size: var(--heading-xl-font-size);
  line-height: var(--heading-xl-line-height);
  font-weight: var(--heading-xl-font-weight);
  color: var(--text-default);
}

.risk-view__subtitle {
  margin: var(--spacer-8) 0 0;
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-tertiary);
}

.risk-view__grid {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: var(--spacer-16);
  align-items: start;
}

/* 统计与阈值区横跨两列：表格与说明文字需要整行宽度，窄列会把口径说明挤成一列字 */
.risk-view__full {
  grid-column: 1 / -1;
}

@media (max-width: 1024px) {
  .risk-view__grid {
    grid-template-columns: minmax(0, 1fr);
  }
}
</style>
