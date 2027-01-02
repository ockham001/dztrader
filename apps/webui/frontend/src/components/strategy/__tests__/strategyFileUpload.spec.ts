// 策略文件工作区拖入 / 粘贴上传的纯路径与冲突判定（#1381）：
// 落点父目录 / 目录 + 文件名拼接 / 服务端目录条目按完整 path（同目录同名）判冲突。
import { describe, it, expect } from 'vitest'
import type { StrategyWorkspaceEntry } from '@/types/api'
import {
  findUploadConflict,
  joinDirectoryPath,
  parentDirectory,
} from '../strategyFileUpload'

function entry(path: string): StrategyWorkspaceEntry {
  const slash = path.lastIndexOf('/')
  return {
    name: slash >= 0 ? path.slice(slash + 1) : path,
    path,
    type: 'file',
  }
}

describe('strategyFileUpload 路径与冲突判定（#1381）', () => {
  it('parentDirectory：根目录文件返回 ""，嵌套路径返回父目录', () => {
    expect(parentDirectory('README.md')).toBe('')
    expect(parentDirectory('docs/guide.md')).toBe('docs')
    expect(parentDirectory('docs/nested/deep.txt')).toBe('docs/nested')
  })

  it('joinDirectoryPath：根目录不加斜杠，子目录拼接 /', () => {
    expect(joinDirectoryPath('', 'a.txt')).toBe('a.txt')
    expect(joinDirectoryPath('docs', 'a.txt')).toBe('docs/a.txt')
    expect(joinDirectoryPath('docs/nested', 'a.txt')).toBe('docs/nested/a.txt')
  })

  it('findUploadConflict：按完整 path（同目录同名）命中，不同目录同名不命中', () => {
    const entries = [entry('docs/guide.md'), entry('README.md')]
    expect(findUploadConflict(entries, 'docs/guide.md')?.path).toBe('docs/guide.md')
    expect(findUploadConflict(entries, 'README.md')?.path).toBe('README.md')
    expect(findUploadConflict(entries, 'docs/README.md')).toBeUndefined()
    expect(findUploadConflict([], 'a.txt')).toBeUndefined()
  })
})
