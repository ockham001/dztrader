// 策略文件语言识别与懒加载（#1313，契约 rest §2.14「策略文件工作区」/ §4）：
// 扩展名 + shebang / 首行识别；未知扩展名回落 plaintext；语言包只经动态 import 按需加载
// （静态 import 全量语言包会被本 spec 拒绝）；每个语言包可独立异步加载成功。
import { describe, it, expect } from 'vitest'
import { readFileSync } from 'node:fs'
import { dirname, join, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'
import {
  detectStrategyFileLanguage,
  detectStrategyFileLanguageForFormat,
  loadStrategyFileLanguage,
  type StrategyFileLanguage,
} from '@/components/strategy/strategyFileLanguages'

const here = dirname(fileURLToPath(import.meta.url))
const strategyDir = resolve(here, '..')

describe('strategyFileLanguages · 语言识别（#1313）', () => {
  it('按扩展名识别全部语言（大小写不敏感、支持目录路径）', () => {
    expect(detectStrategyFileLanguage('strategy.py')).toBe('python')
    expect(detectStrategyFileLanguage('dir/tool.PY')).toBe('python')
    expect(detectStrategyFileLanguage('main.c')).toBe('c')
    expect(detectStrategyFileLanguage('hdr.h')).toBe('c')
    expect(detectStrategyFileLanguage('main.cpp')).toBe('cpp')
    expect(detectStrategyFileLanguage('main.cc')).toBe('cpp')
    expect(detectStrategyFileLanguage('main.cxx')).toBe('cpp')
    expect(detectStrategyFileLanguage('hdr.hpp')).toBe('cpp')
    expect(detectStrategyFileLanguage('config.json')).toBe('json')
    expect(detectStrategyFileLanguage('config.yaml')).toBe('yaml')
    expect(detectStrategyFileLanguage('config.yml')).toBe('yaml')
    expect(detectStrategyFileLanguage('settings.toml')).toBe('toml')
    expect(detectStrategyFileLanguage('settings.ini')).toBe('ini')
    expect(detectStrategyFileLanguage('app.properties')).toBe('ini')
    expect(detectStrategyFileLanguage('README.md')).toBe('markdown')
    expect(detectStrategyFileLanguage('notes.markdown')).toBe('markdown')
    expect(detectStrategyFileLanguage('run.sh')).toBe('shell')
    expect(detectStrategyFileLanguage('dir/run.bash')).toBe('shell')
  })

  it('未知扩展名 / 无扩展名按 shebang 或首行识别，仍未知回落 plaintext', () => {
    expect(detectStrategyFileLanguage('script', '#!/usr/bin/env python3\nprint(1)')).toBe('python')
    expect(detectStrategyFileLanguage('script', '#!/usr/bin/python3.11')).toBe('python')
    expect(detectStrategyFileLanguage('script', '#!/bin/bash\necho hi')).toBe('shell')
    expect(detectStrategyFileLanguage('script', '#!/bin/sh')).toBe('shell')
    expect(detectStrategyFileLanguage('script', '#!/usr/bin/env zsh')).toBe('shell')
    expect(detectStrategyFileLanguage('script', '#!/usr/bin/env node')).toBe('plaintext')
    expect(detectStrategyFileLanguage('unknown.xyz', 'plain text line')).toBe('plaintext')
    expect(detectStrategyFileLanguage('notes.txt', 'hello')).toBe('plaintext')
    expect(detectStrategyFileLanguage('README.md', '#!/usr/bin/env python3')).toBe('markdown')
    expect(detectStrategyFileLanguage('tool.xyz', '#!/usr/bin/env python3')).toBe('python')
    // 隐藏文件 `.py` 没有扩展名（点开头不算扩展名）→ plaintext；绝对路径的 basename 仍可识别。
    expect(detectStrategyFileLanguage('.py')).toBe('plaintext')
    expect(detectStrategyFileLanguage('/dir/run.sh')).toBe('shell')
  })

  it('format 归一化（编辑器入参）：裸格式名与扩展名共用同一映射，未知格式 plaintext', () => {
    expect(detectStrategyFileLanguageForFormat('json')).toBe('json')
    expect(detectStrategyFileLanguageForFormat('yaml')).toBe('yaml')
    expect(detectStrategyFileLanguageForFormat('toml')).toBe('toml')
    expect(detectStrategyFileLanguageForFormat('ini')).toBe('ini')
    expect(detectStrategyFileLanguageForFormat('markdown')).toBe('markdown')
    expect(detectStrategyFileLanguageForFormat('python')).toBe('python')
    expect(detectStrategyFileLanguageForFormat('shell')).toBe('shell')
    expect(detectStrategyFileLanguageForFormat('cpp')).toBe('cpp')
    expect(detectStrategyFileLanguageForFormat('/data/stg/config.json')).toBe('json')
    expect(detectStrategyFileLanguageForFormat('strategy.py')).toBe('python')
    expect(detectStrategyFileLanguageForFormat('script', '#!/usr/bin/env python3')).toBe('python')
    expect(detectStrategyFileLanguageForFormat('unknown.xyz')).toBe('plaintext')
    expect(detectStrategyFileLanguageForFormat('')).toBe('plaintext')
  })
})

describe('strategyFileLanguages · 按需懒加载（#1313）', () => {
  const source = readFileSync(join(strategyDir, 'strategyFileLanguages.ts'), 'utf8')
  const viewerSource = readFileSync(join(strategyDir, 'StrategyCodeViewer.vue'), 'utf8')
  const editorSource = readFileSync(join(strategyDir, 'StrategyConfigEditor.vue'), 'utf8')

  it('语言包不得静态 import：只允许动态 import（每个包可单独异步加载）', () => {
    const staticImportLines = (text: string): string[] => text
      .split('\n')
      .filter(line => /^\s*import\b/.test(line) && !/^\s*import\s*\(/.test(line))
    const forbiddenPackage = /@codemirror\/(?:lang-python|lang-cpp|lang-json|lang-yaml|lang-markdown|legacy-modes|language)/
    expect(staticImportLines(source).filter(line => forbiddenPackage.test(line))).toEqual([])
    expect(staticImportLines(viewerSource).filter(line => forbiddenPackage.test(line))).toEqual([])
    expect(staticImportLines(editorSource).filter(line => forbiddenPackage.test(line))).toEqual([])
  })

  it('ConfigEditor 经 strategyFileLanguages 动态加载语言（基础 codemirror / state 包允许静态引入）', () => {
    expect(editorSource).toContain('loadStrategyFileLanguage')
    expect(editorSource).toContain('detectStrategyFileLanguageForFormat')
    expect(editorSource).not.toContain('FORMAT_NAME_LANGUAGES')
    expect(editorSource).toMatch(/from\s+'@codemirror\/state'/)
  })

  it('每个语言包都存在动态 import 路径（不一次性静态打包）', () => {
    for (const spec of [
      "import('@codemirror/lang-python')",
      "import('@codemirror/lang-cpp')",
      "import('@codemirror/lang-json')",
      "import('@codemirror/lang-yaml')",
      "import('@codemirror/lang-markdown')",
      "import('@codemirror/language')",
      "import('@codemirror/legacy-modes/mode/toml')",
      "import('@codemirror/legacy-modes/mode/properties')",
      "import('@codemirror/legacy-modes/mode/shell')",
    ]) {
      expect(source, spec).toContain(spec)
    }
  })

  it('plaintext 返回空扩展；其它语言逐个真实动态加载出非空 Extension', async () => {
    await expect(loadStrategyFileLanguage('plaintext')).resolves.toEqual([])
    const languages: StrategyFileLanguage[] = [
      'python', 'cpp', 'c', 'json', 'yaml', 'toml', 'ini', 'markdown', 'shell',
    ]
    for (const language of languages) {
      const extension = await loadStrategyFileLanguage(language)
      if (Array.isArray(extension)) {
        expect(extension.length, language).toBeGreaterThan(0)
      } else {
        expect(extension, language).toBeTruthy()
      }
    }
  })
})
