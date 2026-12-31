// 策略文件工作区图标映射（#1313，契约 rest §4）：按扩展名 / readme / 日志 / 二进制 / 目录
// 映射到仓库既有 explorer-* 等内置图标；未知扩展名回落通用文件图标；函数式图标同 Icon 结构。
import { describe, it, expect } from 'vitest'
import { mount } from '@vue/test-utils'
import { h } from 'vue'
import {
  entryIconName,
  StrategyFileIcon,
  strategyFileIconName,
} from '@/components/strategy/strategyFileIcons'

describe('strategyFileIcons · 映射（#1313）', () => {
  it('按扩展名映射文件类型图标', () => {
    expect(strategyFileIconName('main.py')).toBe('explorer-lang-python')
    expect(strategyFileIconName('main.c')).toBe('explorer-lang-c')
    expect(strategyFileIconName('main.cpp')).toBe('explorer-lang-c-plus')
    expect(strategyFileIconName('main.h')).toBe('explorer-lang-h')
    expect(strategyFileIconName('config.json')).toBe('explorer-lang-json')
    expect(strategyFileIconName('config.yaml')).toBe('explorer-lang-yaml')
    expect(strategyFileIconName('notes.md')).toBe('explorer-type-markdown')
    expect(strategyFileIconName('run.sh')).toBe('explorer-type-bash')
    expect(strategyFileIconName('settings.toml')).toBe('explorer-file-settings')
    expect(strategyFileIconName('settings.ini')).toBe('explorer-file-settings')
    expect(strategyFileIconName('app.log')).toBe('explorer-type-doc')
    expect(strategyFileIconName('unknown.xyz')).toBe('explorer-file')
    expect(strategyFileIconName('README.md')).toBe('explorer-file-readme')
    expect(strategyFileIconName('stg_native', { binary: true })).toBe('explorer-file')
    expect(strategyFileIconName('anything', { isLog: true })).toBe('explorer-type-doc')
  })

  it('目录 / 符号链接 / 文件条目图标（目录展开 / 折叠两态）', () => {
    expect(entryIconName({ name: 'docs', type: 'directory' }, false)).toBe('explorer-folder-closed')
    expect(entryIconName({ name: 'docs', type: 'directory' }, true)).toBe('explorer-folder-open')
    expect(entryIconName({ name: 'link', type: 'symlink' }, false)).toBe('explorer-file')
    expect(entryIconName({ name: 'main.py', type: 'file' }, false)).toBe('explorer-lang-python')
    expect(entryIconName({ name: 'app.log', type: 'file', is_log: true }, false)).toBe('explorer-type-doc')
  })

  it('函数式图标渲染与共享 Icon 同结构（icon 类 + data-icon + --icon-url）', () => {
    const w = mount({
      render: () => h(StrategyFileIcon, { name: 'explorer-lang-python' }),
    })
    const el = w.find('span')
    expect(el.exists()).toBe(true)
    expect(el.classes()).toContain('icon')
    expect(el.attributes('data-icon')).toBeDefined()
    expect(el.attributes('data-icon-name')).toBe('explorer-lang-python')
    expect(el.attributes('aria-hidden')).toBe('true')
    expect(el.attributes('style')).toContain('/icons/builtin/explorer-lang-python.svg')
  })
})
