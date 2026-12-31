/**
 * 策略文件语言识别与按需懒加载（#1313，契约 rest §2.14「策略文件工作区」/ §4）。
 *
 * `detectStrategyFileLanguage` 是纯函数：按扩展名 + shebang / 首行识别
 * `python | cpp | c | json | yaml | toml | ini | markdown | shell | plaintext`；
 * 未知扩展名回落 `plaintext`。
 *
 * `loadStrategyFileLanguage` 只在这里 **动态 import** 语言包：语言包按打开的文件独立
 * 拉取（不进入路由主 bundle，也不一次性加载全部语言包）。修改本模块时不得把这些包
 * 改成静态 import —— 静态检查测试会拒绝。
 */
import type { Extension } from '@codemirror/state'

export type StrategyFileLanguage =
  | 'python'
  | 'cpp'
  | 'c'
  | 'json'
  | 'yaml'
  | 'toml'
  | 'ini'
  | 'markdown'
  | 'shell'
  | 'plaintext'

const EXTENSION_LANGUAGES: Record<string, StrategyFileLanguage> = {
  py: 'python',
  pyw: 'python',
  python: 'python',
  c: 'c',
  h: 'c',
  cc: 'cpp',
  cpp: 'cpp',
  cxx: 'cpp',
  'c++': 'cpp',
  hpp: 'cpp',
  hh: 'cpp',
  hxx: 'cpp',
  json: 'json',
  yaml: 'yaml',
  yml: 'yaml',
  toml: 'toml',
  ini: 'ini',
  cfg: 'ini',
  conf: 'ini',
  properties: 'ini',
  md: 'markdown',
  markdown: 'markdown',
  sh: 'shell',
  bash: 'shell',
  zsh: 'shell',
  shell: 'shell',
}

function strategyFileName(name: string): string {
  const normalized = typeof name === 'string' ? name.replace(/\\/g, '/') : ''
  const slash = normalized.lastIndexOf('/')
  return slash >= 0 ? normalized.slice(slash + 1) : normalized
}

function extensionOf(name: string): string {
  const base = strategyFileName(name).toLowerCase()
  const dot = base.lastIndexOf('.')
  if (dot <= 0) return ''
  return base.slice(dot + 1)
}

/** 扩展名 + shebang / 首行 → 语言（未知扩展名 → plaintext） */
export function detectStrategyFileLanguage(
  name: string,
  contentFirstLine = '',
): StrategyFileLanguage {
  const byExtension = EXTENSION_LANGUAGES[extensionOf(name)]
  if (byExtension) return byExtension
  const firstLine = typeof contentFirstLine === 'string' ? contentFirstLine.trim() : ''
  if (firstLine.startsWith('#!')) {
    if (/\bpython[0-9.]*\b/i.test(firstLine)) return 'python'
    if (/\b(?:ba|z|k)?sh\b/i.test(firstLine)) return 'shell'
  }
  return 'plaintext'
}

/**
 * 编辑器 format 归一化：文件名 / 路径按扩展名识别；裸格式名（`json` / `toml` / ...
 * 无点号，编辑器兼容旧 `format` 入参）与扩展名共用同一张映射表，不再另维护第二份；
 * 未知格式回落 plaintext。
 */
export function detectStrategyFileLanguageForFormat(
  format: string,
  contentFirstLine = '',
): StrategyFileLanguage {
  const raw = typeof format === 'string' ? format.trim() : ''
  const detected = detectStrategyFileLanguage(raw, contentFirstLine)
  if (detected !== 'plaintext') return detected
  if (!raw) return 'plaintext'
  const normalized = strategyFileName(raw).toLowerCase()
  return EXTENSION_LANGUAGES[normalized] ?? 'plaintext'
}

/**
 * 按语言懒加载 CodeMirror 6 扩展（每个语言包独立动态 import；plaintext → []）。
 * 语言包缺失或加载失败由调用方（StrategyCodeViewer）降级为纯文本，不崩溃。
 */
export async function loadStrategyFileLanguage(
  language: StrategyFileLanguage,
): Promise<Extension> {
  switch (language) {
    case 'python': {
      const { python } = await import('@codemirror/lang-python')
      return python()
    }
    case 'cpp':
    case 'c': {
      const { cpp } = await import('@codemirror/lang-cpp')
      return cpp()
    }
    case 'json': {
      const { json } = await import('@codemirror/lang-json')
      return json()
    }
    case 'yaml': {
      const { yaml } = await import('@codemirror/lang-yaml')
      return yaml()
    }
    case 'markdown': {
      const { markdown } = await import('@codemirror/lang-markdown')
      return markdown()
    }
    case 'toml': {
      const [{ StreamLanguage }, { toml }] = await Promise.all([
        import('@codemirror/language'),
        import('@codemirror/legacy-modes/mode/toml'),
      ])
      return StreamLanguage.define(toml)
    }
    case 'ini': {
      const [{ StreamLanguage }, { properties }] = await Promise.all([
        import('@codemirror/language'),
        import('@codemirror/legacy-modes/mode/properties'),
      ])
      return StreamLanguage.define(properties)
    }
    case 'shell': {
      const [{ StreamLanguage }, { shell }] = await Promise.all([
        import('@codemirror/language'),
        import('@codemirror/legacy-modes/mode/shell'),
      ])
      return StreamLanguage.define(shell)
    }
    case 'plaintext':
    default:
      return []
  }
}
