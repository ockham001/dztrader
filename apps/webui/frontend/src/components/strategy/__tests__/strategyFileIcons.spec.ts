// 策略文件工作区图标映射（#1374）：文件类型图标改用 vendor 进仓的 Material Icon Theme（MIT）
// 常用子集（按扩展名集中映射），文件树 / 标签页 / 预览共用；目录与单色 UI 图标保持仓库内置 explorer-*。
// 名册测试校验映射目标与 vendor 资产文件一一对应、LICENSE / 来源说明在位、SVG 为着色且无外部引用。
import { describe, it, expect } from 'vitest'
import { mount } from '@vue/test-utils'
import { h } from 'vue'
import { existsSync, readFileSync, readdirSync } from 'node:fs'
import { join } from 'node:path'
import { fileURLToPath } from 'node:url'
import {
  entryIconName,
  EXTENSION_FILE_ICONS,
  StrategyFileIcon,
  strategyFileIconName,
  strategyShortcutIconName,
  strategyTabIconName,
} from '@/components/strategy/strategyFileIcons'

const FRONTEND_ROOT = join(fileURLToPath(import.meta.url), '..', '..', '..', '..', '..')
const MATERIAL_DIR = join(FRONTEND_ROOT, 'public', 'icons', 'material')

const KNOWN_EXTENSIONS = [
  'py', 'pyw',
  'c', 'cpp', 'cc', 'cxx', 'c++', 'h', 'hpp', 'hh', 'hxx',
  'json', 'yaml', 'yml',
  'md', 'markdown',
  'sh', 'bash', 'zsh',
  'toml', 'ini', 'cfg', 'conf', 'properties',
  'log', 'txt',
]

function materialIdOf(name: string): string {
  expect(name.startsWith('material-'), `${name} 应为 Material 文件图标名`).toBe(true)
  return name.slice('material-'.length)
}

describe('strategyFileIcons · Material Icon Theme 映射（#1374）', () => {
  it('按扩展名映射 Material Icon Theme 彩色子集（含别名 / 大小写 / 目录前缀）', () => {
    const cases: Array<[string, string]> = [
      ['main.py', 'python'],
      ['main.pyw', 'python'],
      ['main.c', 'c'],
      ['main.cpp', 'cpp'],
      ['main.cc', 'cpp'],
      ['main.cxx', 'cpp'],
      ['main.c++', 'cpp'],
      ['main.h', 'h'],
      ['main.hpp', 'hpp'],
      ['main.hh', 'hpp'],
      ['main.hxx', 'hpp'],
      ['config.json', 'json'],
      ['config.yaml', 'yaml'],
      ['config.yml', 'yaml'],
      ['notes.md', 'markdown'],
      ['notes.markdown', 'markdown'],
      ['run.sh', 'console'],
      ['run.bash', 'console'],
      ['run.zsh', 'console'],
      ['settings.toml', 'toml'],
      ['settings.ini', 'settings'],
      ['settings.cfg', 'settings'],
      ['settings.conf', 'settings'],
      ['settings.properties', 'settings'],
      ['app.log', 'log'],
      ['notes.txt', 'document'],
      ['NOTES.MD', 'markdown'],
      ['src/strategies/main.py', 'python'],
      ['/README.md', 'readme'],
    ]
    for (const [name, icon] of cases) {
      expect(strategyFileIconName(name), name).toBe(`material-${icon}`)
    }
  })

  it('README / 日志 / 二进制 / 未知扩展名与无扩展名回落', () => {
    expect(strategyFileIconName('README.md')).toBe('material-readme')
    expect(strategyFileIconName('readme')).toBe('material-readme')
    expect(strategyFileIconName('README.txt')).toBe('material-readme')
    expect(strategyFileIconName('app.log')).toBe('material-log')
    expect(strategyFileIconName('anything', { isLog: true })).toBe('material-log')
    expect(strategyFileIconName('stg_native', { binary: true })).toBe('material-file')
    expect(strategyFileIconName('README.md', { binary: true })).toBe('material-file')
    expect(strategyFileIconName('unknown.xyz')).toBe('material-file')
    expect(strategyFileIconName('no_extension')).toBe('material-file')
    // 隐藏文件（点号在首位）不算扩展名：`.json` 回落通用文件图标
    expect(strategyFileIconName('.json')).toBe('material-file')
    expect(strategyFileIconName('')).toBe('material-file')
  })

  it('目录 / 符号链接 / 文件条目（目录保持单色 explorer-* 两态；文件走彩色子集）', () => {
    expect(entryIconName({ name: 'docs', type: 'directory' }, false)).toBe('explorer-folder-closed')
    expect(entryIconName({ name: 'docs', type: 'directory' }, true)).toBe('explorer-folder-open')
    expect(entryIconName({ name: 'link', type: 'symlink' }, false)).toBe('material-file')
    expect(entryIconName({ name: 'main.py', type: 'file' }, false)).toBe('material-python')
    expect(entryIconName({ name: 'README.md', type: 'file' }, false)).toBe('material-readme')
    expect(entryIconName({ name: 'app.log', type: 'file', is_log: true }, false)).toBe('material-log')
    expect(entryIconName({ name: 'notes.txt', type: 'file', is_log: true }, false)).toBe('material-log')
    expect(entryIconName({ name: 'notes.log', type: 'file', is_log: false }, false)).toBe('material-log')
    expect(entryIconName({ name: 'native', type: 'file', binary: true }, false)).toBe('material-file')
  })

  it('标签页图标：路径 / 日志 / 登记快捷入口共用同一映射', () => {
    expect(strategyTabIconName({ source: 'path', path: 'src/main.py', label: 'main.py' }))
      .toBe('material-python')
    expect(strategyTabIconName({
      source: 'path',
      path: 'app.log',
      label: 'app.log',
      initialEntry: { name: 'app.log', path: 'app.log', type: 'file', is_log: true },
    })).toBe('material-log')
    expect(strategyTabIconName({
      source: 'path',
      path: 'native_exe',
      label: 'native_exe',
      initialEntry: { name: 'native_exe', path: 'native_exe', type: 'file', binary: true },
    })).toBe('material-file')
    expect(strategyTabIconName({
      source: 'path',
      path: 'notes.txt',
      label: 'notes.txt',
      initialEntry: { name: 'notes.txt', path: 'notes.txt', type: 'file', is_log: true },
    })).toBe('material-log')
    expect(strategyTabIconName({
      source: 'path',
      path: 'main.py',
      label: 'main.py',
      initialEntry: { name: 'main.py', path: 'main.py', type: 'file', binary: true },
    })).toBe('material-file')
    expect(strategyTabIconName({ source: 'logs', label: '日志' })).toBe('material-log')
    expect(strategyTabIconName({ source: 'kind', kind: 'readme', label: '简介' }))
      .toBe('material-readme')
    expect(strategyTabIconName({ source: 'kind', kind: 'config', label: '配置' }))
      .toBe('material-settings')
    expect(strategyTabIconName({ source: 'kind', kind: 'entry_source', label: '入口源码' }))
      .toBe('material-file')
  })

  it('已登记快捷入口图标：根内带路径按扩展名，根外按登记入口 key（简介 / 配置 / 日志 / 入口源码）', () => {
    expect(strategyShortcutIconName({ key: 'entry_source', in_root: false }))
      .toBe('material-file')
    expect(strategyShortcutIconName({ key: 'config', in_root: false }))
      .toBe('material-settings')
    expect(strategyShortcutIconName({ key: 'readme', in_root: false }))
      .toBe('material-readme')
    expect(strategyShortcutIconName({ key: 'logs', in_root: false }))
      .toBe('material-log')
    expect(strategyShortcutIconName({ key: 'config', in_root: true, path: 'config.json' }))
      .toBe('material-json')
    expect(strategyShortcutIconName({ key: 'readme', in_root: true, path: 'README.md' }))
      .toBe('material-readme')
  })

  it('名册：映射目标与 vendor 资产文件一一对应，LICENSE 与来源说明在位，SVG 着色且无外部引用', () => {
    expect(existsSync(MATERIAL_DIR), `${MATERIAL_DIR} 应存在`).toBe(true)
    const svgFiles = readdirSync(MATERIAL_DIR).filter(name => name.endsWith('.svg')).sort()
    // 映射表恰好覆盖现有文件树支持的全部扩展名（不多不少，集中在 strategyFileIcons.ts 一处）
    expect(Object.keys(EXTENSION_FILE_ICONS).sort()).toEqual([...KNOWN_EXTENSIONS].sort())

    const mappedIds = new Set<string>()
    for (const ext of KNOWN_EXTENSIONS) mappedIds.add(materialIdOf(strategyFileIconName(`x.${ext}`)))
    mappedIds.add(materialIdOf(strategyFileIconName('README.md')))
    mappedIds.add(materialIdOf(strategyFileIconName('unknown.xyz')))
    mappedIds.add(materialIdOf(strategyFileIconName('anything', { isLog: true })))
    mappedIds.add(materialIdOf(strategyFileIconName('native', { binary: true })))
    mappedIds.add(materialIdOf(strategyTabIconName({ source: 'kind', kind: 'readme', label: '简介' })))
    mappedIds.add(materialIdOf(strategyTabIconName({ source: 'kind', kind: 'config', label: '配置' })))
    mappedIds.add(materialIdOf(strategyTabIconName({ source: 'logs', label: '日志' })))

    const expectedFiles = [...mappedIds].map(id => `${id}.svg`).sort()
    expect(svgFiles).toEqual(expectedFiles)

    const license = readFileSync(join(MATERIAL_DIR, 'LICENSE'), 'utf8')
    expect(license).toContain('MIT License')
    expect(license).toContain('Material Extensions')

    const vendored = readFileSync(join(MATERIAL_DIR, 'VENDORED.md'), 'utf8')
    expect(vendored).toContain('material-icon-theme')
    expect(vendored).toContain('5.42.0')
    expect(vendored).toContain('MIT')

    for (const file of svgFiles) {
      const svg = readFileSync(join(MATERIAL_DIR, file), 'utf8')
      expect(svg, `${file} 应为着色图标而非 currentColor 蒙版`).not.toContain('currentColor')
      expect(svg, `${file} 不应引用外部资源`).not.toMatch(/(?:href|src)="(?:https?:)?\/\//)
      expect(svg, `${file} 不应内嵌远程 url()`).not.toMatch(/url\(\s*['"]?(?:https?:)?\/\//)
    }
  })

  it('函数式图标：文件类型渲染 Material 彩色图标，目录仍用内置单色图标', () => {
    const colored = mount({ render: () => h(StrategyFileIcon, { name: 'material-python' }) })
    const el = colored.find('span')
    expect(el.exists()).toBe(true)
    expect(el.classes()).toContain('icon')
    expect(el.classes()).toContain('strategy-file-icon')
    expect(el.classes()).toContain('strategy-file-icon--material')
    expect(el.attributes('data-icon')).toBeDefined()
    expect(el.attributes('data-icon-name')).toBe('material-python')
    expect(el.attributes('aria-hidden')).toBe('true')
    expect(el.attributes('style')).toContain('/icons/material/python.svg')

    const mono = mount({ render: () => h(StrategyFileIcon, { name: 'explorer-folder-closed' }) })
    const monoEl = mono.find('span')
    expect(monoEl.classes()).not.toContain('strategy-file-icon--material')
    expect(monoEl.attributes('style')).toContain('/icons/builtin/explorer-folder-closed.svg')
  })

  it('彩色图标样式：禁用单色蒙版并直接绘制着色 SVG（单色蒙版规则本身不变）', () => {
    const css = readFileSync(join(FRONTEND_ROOT, 'src', 'assets', 'css', 'components.css'), 'utf8')
    const rule = css.match(/\[data-icon\]\.strategy-file-icon--material\s*\{[^}]*\}/)
    expect(rule, 'components.css 应包含彩色文件图标规则').not.toBeNull()
    expect(rule?.[0]).toContain('-webkit-mask-image: none')
    expect(rule?.[0]).toContain('mask-image: none')
    expect(rule?.[0]).toContain('background-image: var(--icon-url)')
    expect(rule?.[0]).not.toContain('currentColor')
  })
})
