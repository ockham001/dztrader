/**
 * 交易数据 tab 导出用例共用的**下载桩**（#740）。
 *
 * 五个 tab 的导出用例都要「截获 Blob + `<a download>` 文件名、再读回文本」，复制五份就是
 * 同一事实五处定义（与 `@/test-utils/clipboard` 同一理由）。jsdom 没有
 * `URL.createObjectURL`，必须替换后才能触发真实下载路径。
 */
import { vi } from 'vitest'

export interface DownloadStub {
  /** 按发生顺序收集到的下载 Blob */
  blobs: Blob[]
  /** 最后一次 `<a download>` 的文件名（空串 = 尚未触发下载） */
  filename: () => string
  /** 还原 `URL.createObjectURL` / `revokeObjectURL` 与 click spy */
  restore: () => void
}

/** 安装下载桩（用例内调用；`restore()` 放到 afterEach） */
export function installDownloadStub(): DownloadStub {
  const blobs: Blob[] = []
  let downloadedName = ''
  const originalCreate = URL.createObjectURL
  const originalRevoke = URL.revokeObjectURL
  URL.createObjectURL = vi.fn((blob: Blob) => {
    blobs.push(blob)
    return 'blob:mock-csv'
  }) as typeof URL.createObjectURL
  URL.revokeObjectURL = vi.fn() as typeof URL.revokeObjectURL
  const clickSpy = vi
    .spyOn(HTMLAnchorElement.prototype, 'click')
    .mockImplementation(function (this: HTMLAnchorElement) {
      downloadedName = this.download
    })
  return {
    blobs,
    filename: () => downloadedName,
    restore: () => {
      URL.createObjectURL = originalCreate
      // `csvExport` 用 `setTimeout(() => URL.revokeObjectURL(url), 0)` 延迟释放：还原若发生在
      // 该定时器触发之前，而 jsdom 本来就没有 `revokeObjectURL`，定时器回调会抛
      // `TypeError: URL.revokeObjectURL is not a function`（#858 同时挂载四张表后实测踩到）。
      // jsdom 缺该方法时留一个 no-op 才是它的等价实现——不是在还原里删掉方法。
      URL.revokeObjectURL = originalRevoke ?? (() => {})
      clickSpy.mockRestore()
    },
  }
}

/**
 * 读取下载的 Blob 文本（jsdom 的 `Blob` 无 `text()`，用 FileReader；
 * 调用方需用真实定时器——FileReader 在假定时器下不可靠）。
 */
export function readCsvBlob(blob: Blob): Promise<string> {
  return new Promise((resolve, reject) => {
    const reader = new FileReader()
    reader.onload = () => resolve(String(reader.result ?? ''))
    reader.onerror = () => reject(new Error('read blob failed'))
    reader.readAsText(blob)
  })
}
