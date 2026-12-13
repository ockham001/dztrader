import { defineStore } from 'pinia'
import { computed, ref } from 'vue'
import type { ImportSummaryCounts } from '@/types/dataImport'

/** 一次成功提交后要跨路由展示的快照（只留结果行需要的三样事实） */
export interface CommittedImportSnapshot {
  /** 批次 id（结果行里带出来，便于与消息中心的完成通知对照） */
  batchId: number
  /** 提供商展示名（空串 = 目录里没拿到名字，结果行不渲染这一段） */
  providerName: string
  /** 本次提交的四个终态计数（与预览同序：新增 / 可补 / 无变化 / 拒绝） */
  summary: ImportSummaryCounts
}

/**
 * 导入向导的跨路由结果承载（#852 / ADR 0080 决策 4）。
 *
 * 导入成功后向导**不留成功面板**，直接回到数据浏览页 `/data`，本次成果以**常驻行内文本**
 * 呈现——写操作成功不弹 toast（结果已在消息中心的导入完成通知里留档）。向导与数据页是
 * 两个路由、各自卸载 / 挂载，状态只活在组件里就会随导航消失，本 store 是这条跨路由通道。
 *
 * **内存态、不持久化**：刷新页面会丢，这是有意的取舍——同样的四类计数与逐条拒绝原因
 * 已在消息中心通知里，本行只是「刚做完，顺手看一眼」的便利呈现；加 localStorage 反而会让
 * 上一次导入的过期数字长期挂在数据页上。刷新后向导重进仍能从 `GET /batches` 恢复在途批次
 * （契约 rest §2.12.3），那是另一条独立事实通道，不依赖本 store。
 */
export const useDataImportStore = defineStore('dataImport', () => {
  /** 最近一次成功提交的批次快照；null = 本次会话还没有成功的导入 */
  const lastCommitted = ref<CommittedImportSnapshot | null>(null)

  /**
   * 结果行的**唯一文案源**（`DataView` 只渲染它，不自己拼文案——否则两处文案会漂移）。
   *
   * 四类计数顺序与预览 / 汇总一致；「明细见消息中心通知」把用户指向逐条拒绝原因
   * （本行不承载长列表，也不在数据页再造一份通知）。
   */
  const resultText = computed<string>(() => {
    const snapshot = lastCommitted.value
    if (snapshot === null) return ''
    const { batchId, providerName, summary } = snapshot
    const providerPart = providerName === '' ? '' : `，提供商 ${providerName}`
    return `导入已完成（批次 #${batchId}${providerPart}）：`
      + `新增 ${summary.insert} 行 / 可补 ${summary.fill} 行 / `
      + `无变化 ${summary.unchanged} 行 / 拒绝 ${summary.reject} 行。`
      + '明细见消息中心通知。'
  })

  /** 记录一次成功提交（向导在 `commitBatch` 成功 / 核对到已提交时调用） */
  function recordCommitted(snapshot: CommittedImportSnapshot): void {
    lastCommitted.value = {
      batchId: snapshot.batchId,
      providerName: snapshot.providerName,
      summary: { ...snapshot.summary },
    }
  }

  return { lastCommitted, resultText, recordCommitted }
})
