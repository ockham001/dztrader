import { describe, it, expect, vi, afterEach } from 'vitest'
import {
  CSV_BOM,
  CSV_LINE_BREAK,
  downloadTextFile,
  escapeCsvField,
} from '../csvExport'

// #740：CSV 文本与浏览器下载动作的唯一实现（#327 先例行为不变；交易数据页与资源监控历史导出共用）。

/** 读取 Blob 文本（jsdom 的 Blob 无 text()，用 FileReader） */
function readBlob(blob: Blob): Promise<string> {
  return new Promise((resolve, reject) => {
    const reader = new FileReader()
    reader.onload = () => resolve(String(reader.result ?? ''))
    reader.onerror = () => reject(new Error('read blob failed'))
    reader.readAsText(blob)
  })
}

describe('csvExport（#740 收敛后的唯一实现）', () => {
  const originalCreateObjectURL = URL.createObjectURL
  const originalRevokeObjectURL = URL.revokeObjectURL

  afterEach(() => {
    URL.createObjectURL = originalCreateObjectURL
    URL.revokeObjectURL = originalRevokeObjectURL
    vi.restoreAllMocks()
  })

  it('常量口径：#327 先例不变（Excel BOM + CRLF 行尾）', () => {
    expect(CSV_BOM).toBe('\uFEFF')
    expect(CSV_LINE_BREAK).toBe('\r\n')
  })

  it('RFC 4180 转义：逗号 / 双引号 / 换行时包裹，内部双引号翻倍', () => {
    expect(escapeCsvField('plain')).toBe('plain')
    expect(escapeCsvField('a,b')).toBe('"a,b"')
    expect(escapeCsvField('a"b')).toBe('"a""b"')
    expect(escapeCsvField('a\r\nb')).toBe('"a\r\nb"')
  })

  it('downloadTextFile：Blob(type=text/csv) + 临时 <a download>，revoke 延后一拍', async () => {
    const blobs: Blob[] = []
    URL.createObjectURL = vi.fn((blob: Blob) => {
      blobs.push(blob)
      return 'blob:mock-csv'
    }) as typeof URL.createObjectURL
    URL.revokeObjectURL = vi.fn() as typeof URL.revokeObjectURL
    let downloadedName = ''
    vi.spyOn(HTMLAnchorElement.prototype, 'click').mockImplementation(function (this: HTMLAnchorElement) {
      downloadedName = this.download
    })

    downloadTextFile('导出-20261009.csv', `${CSV_BOM}编号,名称\r\n1,rb2601\r\n`)

    expect(blobs).toHaveLength(1)
    expect(blobs[0]!.type).toBe('text/csv;charset=utf-8')
    expect(downloadedName).toBe('导出-20261009.csv')
    // revoke 延后一拍（部分浏览器在 click 返回后才开始读 blob）：同步检查点必须还没调用
    expect(URL.revokeObjectURL).not.toHaveBeenCalled()
    await new Promise(resolve => setTimeout(resolve, 0))
    expect(URL.revokeObjectURL).toHaveBeenCalledWith('blob:mock-csv')
    // FileReader 的 UTF-8 解码会剥掉 BOM（BOM 由 csvText 生成时加，这里只验文本透传）
    expect((await readBlob(blobs[0]!)).replace(/^\uFEFF/, '')).toBe('编号,名称\r\n1,rb2601\r\n')
  })
})
