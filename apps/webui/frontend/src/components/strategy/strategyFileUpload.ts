/**
 * 策略文件工作区拖入 / 粘贴上传的纯路径与冲突判定（#1381）：
 * 落点父目录、目录 + 文件名拼接、按服务端目录条目判同目录同名冲突。
 * 单文件上传对话框与拖入 / 粘贴批次共用同一实现（不产生第二套上传逻辑）。
 */
import type { StrategyWorkspaceEntry } from '@/types/api'

/** 批量上传条目（上传对话框的单文件也是只有 1 项的同一批次） */
export interface UploadBatchItem {
  file: File
  /** 根相对目标路径（目录 + 文件名） */
  path: string
  /** 已确认覆盖（冲突替换 / 强确认 / 409 confirmation_required 重试） */
  confirm: boolean
}

/** 冲突行：目标 path + 本地可识别的条目（用于受保护标记与强确认消息） */
export interface UploadConflictRow {
  path: string
  entry?: StrategyWorkspaceEntry
}

/** 批次来源：上传对话框 / 拖入 / 粘贴（决定结束时的对话框保留语义） */
export type UploadBatchOrigin = 'dialog' | 'drop' | 'paste'

/** 父目录（根目录为 ''） */
export function parentDirectory(path: string): string {
  const slash = path.lastIndexOf('/')
  return slash >= 0 ? path.slice(0, slash) : ''
}

/** 目录 + 文件名 → 根相对路径（根目录不加斜杠） */
export function joinDirectoryPath(directory: string, name: string): string {
  return directory ? `${directory}/${name}` : name
}

/** 在目录条目中按完整 path 命中目标（路径相等 = 同目录同名冲突） */
export function findUploadConflict(
  entries: readonly StrategyWorkspaceEntry[],
  targetPath: string,
): StrategyWorkspaceEntry | undefined {
  return entries.find(entry => entry.path === targetPath)
}
