// 策略文件工作区纯展示 / 错误映射（#1313，契约 rest §2.14「策略文件工作区」/ §4）：
// 只读原因枚举 → 中文、类型 / 行尾 / mtime / 路径 basename、错误码分类（不把机器码当唯一文案）。
import { describe, it, expect } from 'vitest'
import { ApiError, ApiTimeoutError } from '@/api/client'
import {
  formatStrategyFileMtime,
  strategyFileBaseName,
  strategyFileErrorText,
  strategyFileReadOnlyReasonText,
  strategyFileTypeText,
  strategyLineEndingText,
} from '@/components/strategy/strategyFileText'

describe('strategyFileText · 展示映射（#1313）', () => {
  it('只读原因五种枚举全部映射为可读中文；未知 / 空值有安全兜底', () => {
    expect(strategyFileReadOnlyReasonText('state_protected')).toBe('策略运行中，只读')
    expect(strategyFileReadOnlyReasonText('binary')).toBe('二进制文件')
    expect(strategyFileReadOnlyReasonText('too_large')).toBe('超过 1 MiB，只读截断')
    expect(strategyFileReadOnlyReasonText('entry_exe')).toBe('入口可执行文件')
    expect(strategyFileReadOnlyReasonText('not_text')).toBe('非文本文件')
    expect(strategyFileReadOnlyReasonText('unknown_reason')).toBe('当前文件只读')
    expect(strategyFileReadOnlyReasonText('')).toBe('')
    expect(strategyFileReadOnlyReasonText(null)).toBe('')
  })

  it('类型 / 行尾 / mtime / basename 映射', () => {
    expect(strategyFileTypeText({ type: 'file' })).toBe('文件')
    expect(strategyFileTypeText({ type: 'directory' })).toBe('目录')
    expect(strategyFileTypeText({ type: 'symlink' })).toBe('符号链接')
    expect(strategyFileTypeText(null)).toBe('')

    expect(strategyLineEndingText('lf')).toBe('LF')
    expect(strategyLineEndingText('crlf')).toBe('CRLF')
    expect(strategyLineEndingText('mixed')).toBe('混合')
    expect(strategyLineEndingText('')).toBe('')

    expect(formatStrategyFileMtime('2026-12-20T10:00:00Z')).toBe('2026-12-20T10:00:00Z')
    expect(formatStrategyFileMtime('')).toBe('—')
    expect(formatStrategyFileMtime(undefined)).toBe('—')
    expect(formatStrategyFileMtime(null)).toBe('—')

    expect(strategyFileBaseName('dir/sub/name file.txt')).toBe('name file.txt')
    expect(strategyFileBaseName('dir\\sub\\win.txt')).toBe('win.txt')
    expect(strategyFileBaseName('root.txt')).toBe('root.txt')
    expect(strategyFileBaseName('/root.txt')).toBe('root.txt')
    expect(strategyFileBaseName('')).toBe('')
  })
})

describe('strategyFileText · 错误码分类（#1313）', () => {
  const cases: Array<[string, number, string]> = [
    ['admin_required', 403, '仅管理员可访问策略文件'],
    ['strategy_not_found', 404, '策略不存在或已被移除'],
    ['invalid_path', 400, '路径非法'],
    ['file_forbidden', 403, '无权访问该文件'],
    ['not_text_file', 400, '非文本文件，无法预览'],
    ['invalid_file_kind', 400, '文件查看类型非法'],
    ['file_not_registered', 404, '未登记对应文件路径'],
    ['file_not_found', 404, '文件不存在或不可读'],
    ['invalid_log_name', 400, '日志文件名非法'],
    ['log_not_found', 404, '日志文件不存在'],
    ['config_too_large', 413, '配置文件过大（超过 1 MiB）'],
    ['range_not_satisfiable', 416, '下载范围无效（文件可能已变化）'],
  ]

  it('各 code 映射到可读中文且不把机器码作为文案', () => {
    for (const [code, status, expected] of cases) {
      const text = strategyFileErrorText(new ApiError(status, { error: 'backend english', code }))
      expect(text, code).toBe(expected)
      expect(text, code).not.toContain(code)
    }
  })

  it('超时 / 无 code 的状态码 / 未知异常各有可读兜底', () => {
    expect(strategyFileErrorText(new ApiTimeoutError(1000))).toBe('请求超时，请稍后重试')
    expect(strategyFileErrorText(new ApiError(403, { error: 'forbidden' }))).toBe('无权访问该文件')
    expect(strategyFileErrorText(new ApiError(404, { error: 'not found' }))).toBe('文件不存在或不可读')
    expect(strategyFileErrorText(new ApiError(503, { error: 'unavailable' }))).toBe('服务暂不可用，请稍后重试')
    expect(strategyFileErrorText(new ApiError(500, { error: 'boom', code: 'unknown_code' }))).toBe('请求失败（HTTP 500）')
    expect(strategyFileErrorText(new Error('network down'))).toBe('请求失败，请重试')
  })
})
