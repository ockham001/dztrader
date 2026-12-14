import { defineStore } from 'pinia'
import { computed, ref } from 'vue'
import { skipReasonEntries, skipRowTotal } from '@/composables/importWizard'
import type { ImportSkipCounts, ImportSummaryCounts } from '@/types/dataImport'

/** 一次成功提交后要跨路由展示的快照（只留结果行需要的四样事实） */
export interface CommittedImportSnapshot {
  /** 批次 id（结果行里带出来，便于与消息中心的完成通知对照） */
  batchId: number
  /** 提供商展示名（空串 = 目录里没拿到名字，结果行不渲染这一段） */
  providerName: string
  /** 本次提交的四个终态计数（与预览同序：新增 / 可补 / 无变化 / 拒绝） */
  summary: ImportSummaryCounts
  /** 映射期跳过统计（**缺省 = 没有跳过**，与 REST `batch.skipped` 省略键同口径） */
  skipped?: ImportSkipCounts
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
 *
 * **跳过与拒绝分开呈现**（#857 / 契约 §2.12.3）：跳过 = 映射期未进暂存，拒绝 = 进了暂存但
 * 落库被拒；结果行给出两个数字、各自原因，**0 行批次必须说清是跳过导致还是提供商无数据**。
 */
export const useDataImportStore = defineStore('dataImport', () => {
  /** 最近一次成功提交的批次快照；null = 本次会话还没有成功的导入 */
  const lastCommitted = ref<CommittedImportSnapshot | null>(null)

  /**
   * 结果行的**唯一文案源**（`DataView` 只渲染它，不自己拼文案——否则两处文案会漂移）。
   *
   * 顺序：四类计数（与预览 / 汇总一致）→ 跳过 N 行及原因 → 0 行时的原因判定 → 通知指引。
   * 0 行判定是本票核心验收点：`insert+fill+unchanged+reject == 0` 时，`skipped` 有值说明
   * **跳过导致**，无值才是「提供商在该请求范围内确实没有数据」——不得两者都说成「无数据」。
   */
  const resultText = computed<string>(() => {
    const snapshot = lastCommitted.value
    if (snapshot === null) return ''
    const { batchId, providerName, summary } = snapshot
    const providerPart = providerName === '' ? '' : `，提供商 ${providerName}`
    const skippedEntries = skipReasonEntries(snapshot.skipped)
    const skippedTotal = skipRowTotal(snapshot.skipped)
    const skippedPart = skippedTotal === 0
      ? ''
      : ` / 跳过 ${skippedTotal} 行（${skippedEntries
          .map(entry => `${entry.label} ${entry.rows} 行`)
          .join(' / ')}）`
    const previewedRows = summary.insert + summary.fill + summary.unchanged + summary.reject
    const zeroRowsReason = previewedRows === 0
      ? (skippedTotal > 0
          ? '本次请求范围内 0 行可导入：跳过导致，不是提供商没有数据。'
          : '本次请求范围内 0 行可导入：提供商没有返回数据（没有发生跳过）。')
      : ''
    return `导入已完成（批次 #${batchId}${providerPart}）：`
      + `新增 ${summary.insert} 行 / 可补 ${summary.fill} 行 / `
      + `无变化 ${summary.unchanged} 行 / 拒绝 ${summary.reject} 行${skippedPart}。`
      + zeroRowsReason
      + '明细见消息中心通知。'
  })

  /** 记录一次成功提交（向导在 `commitBatch` 成功 / 核对到已提交时调用） */
  function recordCommitted(snapshot: CommittedImportSnapshot): void {
    const next: CommittedImportSnapshot = {
      batchId: snapshot.batchId,
      providerName: snapshot.providerName,
      summary: { ...snapshot.summary },
    }
    // 空统计不写字段（与 REST 省略 `batch.skipped` 同口径），避免结果行出现「跳过 0 行」。
    if (skipRowTotal(snapshot.skipped) > 0) {
      next.skipped = { ...snapshot.skipped }
    }
    lastCommitted.value = next
  }

  return { lastCommitted, resultText, recordCommitted }
})
