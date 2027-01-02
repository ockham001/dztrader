/**
 * 策略文件类型图标映射（#1374，DESIGN.md「File type icons」/ 契约 rest §4）：
 * 文件类型图标使用 vendor 进仓的 Material Icon Theme（MIT）常用子集，按扩展名集中映射，
 * 文件树 / 编辑器标签页 / 预览共用这一份映射（收敛 #1313 的 explorer-* 单色映射）。
 *
 * - 文件类型图标名统一带 `material-` 前缀（如 `material-python`），资源位于
 *   `/icons/material/<id>.svg`（真实着色 SVG，不走单色蒙版）；目录两态图标与其余单色 UI
 *   图标仍取 `/icons/builtin/`（`explorer-folder-*` 等）。
 * - BIN / LOG / 已登记文字徽章不在本映射范围内，保持原样。
 * - 动态图标名不走 `Icon` 组件的动态 name 绑定（仓库图标名一致性测试要求动态用法显式登记），
 *   因此用函数式组件按前缀选择彩色 / 单色资源，其余 DOM 结构与 `Icon` 一致。
 */
import { h, type FunctionalComponent } from 'vue'
import { getIconUrl } from '@/composables/useIcon'
import type {
  StrategyFileKind,
  StrategyWorkspaceEntry,
  StrategyWorkspaceShortcut,
  StrategyWorkspaceShortcutKey,
} from '@/types/api'
import type { StrategyFileTab } from '@/components/strategy/strategyFileWorkspaceTypes'

/** 彩色文件图标名前缀：资源位于 `public/icons/material/<id>.svg` */
const MATERIAL_FILE_ICON_PREFIX = 'material-'

/** 扩展名 → Material Icon Theme 图标 id（单一映射真相源） */
export const EXTENSION_FILE_ICONS: Readonly<Record<string, string>> = {
  py: 'python',
  pyw: 'python',
  c: 'c',
  cpp: 'cpp',
  cc: 'cpp',
  cxx: 'cpp',
  'c++': 'cpp',
  h: 'h',
  hpp: 'hpp',
  hh: 'hpp',
  hxx: 'hpp',
  json: 'json',
  yaml: 'yaml',
  yml: 'yaml',
  md: 'markdown',
  markdown: 'markdown',
  sh: 'console',
  bash: 'console',
  zsh: 'console',
  toml: 'toml',
  ini: 'settings',
  cfg: 'settings',
  conf: 'settings',
  properties: 'settings',
  log: 'log',
  txt: 'document',
}

/** README* 文件名 → 图标 id */
const README_FILE_ICON = 'readme'
/** 日志文件（扩展名 `.log` 或服务端 `is_log`）→ 图标 id */
const LOG_FILE_ICON = 'log'
/** 未知扩展名 / 二进制 / 符号链接 / 无可识别类型 → 通用文件图标 id */
const FALLBACK_FILE_ICON = 'file'

/** 登记快捷入口 key → 图标 id（根外快捷入口没有可判扩展名的路径；logs 走日志图标） */
const SHORTCUT_KEY_ICONS: Readonly<Record<StrategyWorkspaceShortcutKey, string>> = {
  entry_source: FALLBACK_FILE_ICON,
  config: 'settings',
  readme: README_FILE_ICON,
  logs: LOG_FILE_ICON,
}

/** 登记文件 kind → 图标 id（kind 标签 / 根外快捷入口共用同一组目标） */
const KIND_FILE_ICONS: Readonly<Record<StrategyFileKind, string>> = {
  entry_source: SHORTCUT_KEY_ICONS.entry_source,
  config: SHORTCUT_KEY_ICONS.config,
  readme: SHORTCUT_KEY_ICONS.readme,
}

/** 带 `material-` 前缀的文件类型图标名 */
function materialFileIconName(id: string): string {
  return `${MATERIAL_FILE_ICON_PREFIX}${id}`
}

/** 图标名是否走 Material 彩色子集（否则为 `/icons/builtin/` 的单色图标） */
function isMaterialFileIconName(name: string): boolean {
  return name.startsWith(MATERIAL_FILE_ICON_PREFIX)
}

/** 彩色文件图标 URL（`public/icons/material/<id>.svg`）；入参为带前缀的图标名 */
function getMaterialFileIconUrl(name: string): string {
  return `/icons/material/${name.slice(MATERIAL_FILE_ICON_PREFIX.length)}.svg`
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

/** 文件图标名（按扩展名 / readme / 日志 / 二进制 / 通用） */
export function strategyFileIconName(
  name: string,
  options: { isLog?: boolean; binary?: boolean } = {},
): string {
  const base = baseName(name).toLowerCase()
  if (!options.binary && base.startsWith('readme')) return materialFileIconName(README_FILE_ICON)
  if (options.isLog) return materialFileIconName(LOG_FILE_ICON)
  if (options.binary) return materialFileIconName(FALLBACK_FILE_ICON)
  return materialFileIconName(EXTENSION_FILE_ICONS[extensionOf(name)] ?? FALLBACK_FILE_ICON)
}

/** 目录项图标名（目录展开 / 折叠两态走内置单色图标；文件走彩色子集） */
export function entryIconName(
  entry: Pick<StrategyWorkspaceEntry, 'name' | 'type' | 'is_log' | 'binary'>,
  expanded: boolean,
): string {
  if (entry.type === 'directory') {
    return expanded ? 'explorer-folder-open' : 'explorer-folder-closed'
  }
  if (entry.type === 'symlink') return materialFileIconName(FALLBACK_FILE_ICON)
  return strategyFileIconName(entry.name, { isLog: entry.is_log === true, binary: entry.binary === true })
}

/** 已登记快捷入口图标名：根内带路径按扩展名；根外按登记入口 key（日志入口 / 简介 / 配置 / 入口源码） */
export function strategyShortcutIconName(
  shortcut: Pick<StrategyWorkspaceShortcut, 'key' | 'in_root' | 'path'>,
): string {
  if (shortcut.in_root && shortcut.path) return strategyFileIconName(shortcut.path)
  return materialFileIconName(SHORTCUT_KEY_ICONS[shortcut.key] ?? FALLBACK_FILE_ICON)
}

/** 编辑器标签页图标名：路径 / 日志 / 登记快捷入口共用同一映射 */
export function strategyTabIconName(
  tab: Pick<StrategyFileTab, 'source' | 'label' | 'path' | 'kind' | 'initialEntry'>,
): string {
  if (tab.source === 'logs') return materialFileIconName(LOG_FILE_ICON)
  if (tab.initialEntry?.name) {
    return strategyFileIconName(tab.initialEntry.name, {
      isLog: tab.initialEntry.is_log === true,
      binary: tab.initialEntry.binary === true,
    })
  }
  if (tab.source === 'kind') {
    return materialFileIconName(KIND_FILE_ICONS[tab.kind ?? 'entry_source'])
  }
  return strategyFileIconName(tab.path ?? tab.label, {
    isLog: tab.initialEntry?.is_log === true,
    binary: tab.initialEntry?.binary === true,
  })
}

/** 函数式图标：文件类型走 Material 彩色子集，目录等内置图标沿用单色蒙版 */
export const StrategyFileIcon: FunctionalComponent<{ name: string; size?: number }> = (props, context) => {
  const size = props.size ?? 14
  const material = isMaterialFileIconName(props.name)
  const url = material ? getMaterialFileIconUrl(props.name) : getIconUrl(props.name)
  return h('span', {
    ...context.attrs,
    class: [
      'icon',
      'strategy-file-icon',
      material ? 'strategy-file-icon--material' : null,
      context.attrs.class,
    ],
    'data-icon': '',
    'data-icon-name': props.name,
    'aria-hidden': 'true',
    style: {
      '--icon-url': `url('${url}')`,
      width: `${size}px`,
      height: `${size}px`,
      flexShrink: '0',
    },
  })
}
