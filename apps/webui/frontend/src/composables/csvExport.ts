/**
 * CSV 文本与浏览器下载动作的**唯一实现**（#740 收敛，审查 BLOCKING 1 + Lead 授权扩权）。
 *
 * ## 为什么单独成模块
 *
 * #740 给交易数据页加导出时，`tableExport.ts` 与 #327 的 `sysmonHistoryCsv.ts` /
 * `SysmonHistoryTab.vue` 各写了一份 CSV 字段转义与「Blob + 临时 `<a download>`」下载动作
 * ——违反 AGENTS §三.1「同一能力不允许两套实现并存超过一个提交周期」。本模块是收敛出口：
 * - 交易数据（五个 tab）与资源监控历史导出都从这里取 {@link escapeCsvField}；
 * - 两个页面的导出按钮都调 {@link downloadTextFile}；
 * - 行为按 #327 先例原样保留（RFC 4180 转义、CRLF 行尾、Excel BOM、临时 `<a>` 需挂 DOM
 *   再点击、revoke 延后一拍），sysmon 侧输出字节与 UI 行为不变。
 */

/** Excel 需要的 UTF-8 BOM 前缀（CSV 文本的一部分，纯函数即可断言） */
export const CSV_BOM = '\uFEFF'

/** CSV/TSV 行尾：CRLF（Excel 可直接打开；先例 #327 同一口径） */
export const CSV_LINE_BREAK = '\r\n'

/** 单个字段的 CSV 转义：含逗号 / 双引号 / 换行时用双引号包裹，内部双引号翻倍（RFC 4180）。 */
export function escapeCsvField(value: string): string {
  if (!/[",\r\n]/.test(value)) {
    return value
  }
  return `"${value.replace(/"/g, '""')}"`
}

/**
 * 触发浏览器下载（纯前端，不新增 REST 端点）——全仓唯一实现，交易数据页导出与资源监控
 * 历史导出共用。
 *
 * 临时 `<a>` 需挂到 DOM 再点击（Firefox/Safari 对游离节点可能不触发下载）；
 * revoke 延后一拍——部分浏览器在 click 返回后才真正开始读取 blob。
 */
export function downloadTextFile(
  filename: string,
  text: string,
  mimeType = 'text/csv;charset=utf-8',
): void {
  const blob = new Blob([text], { type: mimeType })
  const url = URL.createObjectURL(blob)
  const link = document.createElement('a')
  link.href = url
  link.download = filename
  document.body.appendChild(link)
  link.click()
  link.remove()
  setTimeout(() => URL.revokeObjectURL(url), 0)
}
