/**
 * 策略文件下载触发（#1313）：通过带 Authorization 的 fetch（api/strategies → requestBlob）
 * 取到 Blob 后，用 `URL.createObjectURL` + `<a download>` 触发浏览器保存；失败由调用方按
 * `ApiError` 的 `code` 提示。
 */

/** 触发一次浏览器下载；jsdom 等没有 createObjectURL 的环境静默跳过（不抛错）。 */
export function triggerStrategyFileDownload(blob: Blob, filename: string): void {
  if (typeof document === 'undefined') return
  if (typeof URL === 'undefined' || typeof URL.createObjectURL !== 'function') return
  const url = URL.createObjectURL(blob)
  const anchor = document.createElement('a')
  anchor.href = url
  anchor.download = filename
  anchor.rel = 'noopener'
  anchor.style.display = 'none'
  document.body.appendChild(anchor)
  try {
    anchor.click()
  } finally {
    anchor.remove()
    if (typeof URL.revokeObjectURL === 'function') URL.revokeObjectURL(url)
  }
}
