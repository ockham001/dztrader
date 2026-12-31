/** 策略文件工作区标签模型（#1313，契约 rest §2.14 / §4） */
import type {
  StrategyFileKind,
  StrategyWorkspaceEntry,
} from '@/types/api'

export type StrategyFileTabSource = 'path' | 'kind' | 'logs'

export interface StrategyFileTab {
  /** 标签稳定键：`path:<path>` / `kind:<kind>` / `logs` */
  key: string
  /** 标签显示名（文件名 / 快捷入口 label / 日志） */
  label: string
  source: StrategyFileTabSource
  /** 根相对路径（source === 'path'） */
  path?: string
  /** 登记文件快捷入口 kind（source === 'kind'） */
  kind?: StrategyFileKind
  /** 来自文件树的初始元数据（如 symlink / is_log / binary 的预判） */
  initialEntry?: StrategyWorkspaceEntry
}
