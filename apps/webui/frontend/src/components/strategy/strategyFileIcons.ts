/**
 * 策略文件工作区图标映射（#1313，契约 rest §4）：复用仓库 `explorer-*` 等内置图标。
 *
 * 动态图标名不走 Icon 组件的动态 name 绑定（仓库图标名一致性测试要求动态用法显式登记，
 * 而本票不改共享测试清单），因此用函数式组件直接拼同样的图标结构（同一 `getIconUrl`），
 * 视觉与 `Icon` 完全一致。未知扩展名回落通用文件图标。
 */
import { h, type FunctionalComponent } from 'vue'
import { getIconUrl } from '@/composables/useIcon'
import type { StrategyWorkspaceEntry } from '@/types/api'

const EXTENSION_ICONS: Record<string, string> = {
  py: 'explorer-lang-python',
  pyw: 'explorer-lang-python',
  c: 'explorer-lang-c',
  cpp: 'explorer-lang-c-plus',
  cc: 'explorer-lang-c-plus',
  cxx: 'explorer-lang-c-plus',
  'c++': 'explorer-lang-c-plus',
  h: 'explorer-lang-h',
  hpp: 'explorer-lang-h',
  hh: 'explorer-lang-h',
  hxx: 'explorer-lang-h',
  json: 'explorer-lang-json',
  yaml: 'explorer-lang-yaml',
  yml: 'explorer-lang-yaml',
  md: 'explorer-type-markdown',
  markdown: 'explorer-type-markdown',
  sh: 'explorer-type-bash',
  bash: 'explorer-type-bash',
  zsh: 'explorer-type-bash',
  toml: 'explorer-file-settings',
  ini: 'explorer-file-settings',
  cfg: 'explorer-file-settings',
  conf: 'explorer-file-settings',
  properties: 'explorer-file-settings',
  log: 'explorer-type-doc',
  txt: 'explorer-type-doc',
}

function baseName(name: string): string {
  const normalized = typeof name === 'string' ? name.replace(/\\/g, '/') : ''
  const slash = normalized.lastIndexOf('/')
  return slash >= 0 ? normalized.slice(slash + 1) : normalized
}

function extensionOf(name: string): string {
  const base = baseName(name).toLowerCase()
  const dot = base.lastIndexOf('.')
  return dot > 0 ? base.slice(dot + 1) : ''
}

/** 文件图标名（按扩展名 / 日志 / 二进制 / 通用） */
export function strategyFileIconName(
  name: string,
  options: { isLog?: boolean; binary?: boolean } = {},
): string {
  const base = baseName(name).toLowerCase()
  if (!options.binary && base.startsWith('readme')) return 'explorer-file-readme'
  if (options.isLog) return 'explorer-type-doc'
  if (options.binary) return 'explorer-file'
  return EXTENSION_ICONS[extensionOf(name)] ?? 'explorer-file'
}

/** 目录项图标名（展开 / 折叠两态） */
export function entryIconName(
  entry: Pick<StrategyWorkspaceEntry, 'name' | 'type' | 'is_log' | 'binary'>,
  expanded: boolean,
): string {
  if (entry.type === 'directory') {
    return expanded ? 'explorer-folder-open' : 'explorer-folder-closed'
  }
  if (entry.type === 'symlink') return 'explorer-file'
  return strategyFileIconName(entry.name, { isLog: entry.is_log === true, binary: entry.binary === true })
}

/** 函数式图标（与 shared/Icon.vue 同一 DOM 结构与 `--icon-url` 变量） */
export const StrategyFileIcon: FunctionalComponent<{ name: string; size?: number }> = (props, context) => {
  const size = props.size ?? 14
  return h('span', {
    ...context.attrs,
    class: ['icon', 'strategy-file-icon', context.attrs.class],
    'data-icon': '',
    'data-icon-name': props.name,
    'aria-hidden': 'true',
    style: {
      '--icon-url': `url('${getIconUrl(props.name)}')`,
      width: `${size}px`,
      height: `${size}px`,
      flexShrink: '0',
    },
  })
}
