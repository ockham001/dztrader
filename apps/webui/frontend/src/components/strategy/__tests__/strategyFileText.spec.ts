// 策略文件工作区纯展示 / 错误映射（#1313 / #1314，契约 rest §2.14「策略文件工作区」/ §4）：
// 只读原因枚举 → 中文（可带兜底）、类型 / 行尾 / mtime / 路径 basename、
// 读错误码分类与保存错误码分类（不把机器码当唯一文案；语法错误带行列）。
import { describe, it, expect } from 'vitest'
import { ApiError, ApiTimeoutError } from '@/api/client'
import {
  formatStrategyFileMtime,
  strategyFileAuditActionText,
  strategyFileAuditReasonText,
  strategyFileAuditResultText,
  strategyFileBaseName,
  strategyFileBackupKindText,
  strategyFileBackupStateText,
  strategyFileErrorText,
  strategyFileOperationErrorText,
  strategyFileReadOnlyReasonText,
  strategyFileSaveErrorText,
  strategyFileShortSha,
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

  it('只读原因缺失时使用调用方兜底（editable!==true 无 reason / 登记入口只读）', () => {
    expect(strategyFileReadOnlyReasonText(undefined, '当前状态不可编辑')).toBe('当前状态不可编辑')
    expect(strategyFileReadOnlyReasonText(null, '该登记入口只读')).toBe('该登记入口只读')
    expect(strategyFileReadOnlyReasonText('state_protected', '当前状态不可编辑'))
      .toBe('策略运行中，只读')
    expect(strategyFileReadOnlyReasonText('', '日志文件只读预览')).toBe('日志文件只读预览')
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

describe('strategyFileText · 保存错误映射（#1314，契约 rest §2.14 错误表）', () => {
  const cases: Array<[string, number, { error: string; [key: string]: unknown }, string]> = [
    ['strategy_running', 409, { error: 'strategy running', code: 'strategy_running' }, '策略运行中，暂不可保存'],
    ['restart_pending', 409, { error: 'restart pending', code: 'restart_pending' }, '策略崩溃后挂起重启中，暂不可保存'],
    ['strategy_read_only', 409, { error: 'strategy read only', code: 'strategy_read_only' }, '策略运行或受保护状态，只读'],
    ['etag_mismatch', 409, { error: 'etag mismatch', code: 'etag_mismatch' }, '文件已被其他会话修改，请选择比较、重新加载或放弃'],
    ['invalid_text_content', 400, { error: 'invalid text content', code: 'invalid_text_content' }, '文本内容非法（不能包含 NUL 字符）'],
    ['file_too_large', 413, { error: 'file too large', code: 'file_too_large' }, '文件过大（超过 1 MiB）'],
    ['config_too_large', 413, { error: 'config too large', code: 'config_too_large' }, '配置文件过大（超过 1 MiB）'],
    ['file_write_failed', 500, { error: 'file write failed', code: 'file_write_failed' }, '文件写入失败，请重试'],
    ['unsupported_config_format', 400, { error: 'unsupported config format', code: 'unsupported_config_format' }, '不支持的配置格式（仅支持 JSON / TOML / INI / YAML / TXT，XML 不支持）'],
    ['file_forbidden', 403, { error: 'file forbidden', code: 'file_forbidden' }, '无权访问该文件'],
    ['file_not_found', 404, { error: 'file not found', code: 'file_not_found' }, '文件不存在或不可读'],
  ]

  it('保存相关 code 映射到可读中文且不把机器码作为文案', () => {
    for (const [name, status, body, expected] of cases) {
      const text = strategyFileSaveErrorText(new ApiError(status, body))
      expect(text, name).toBe(expected)
      expect(text, name).not.toContain(String(body.code))
    }
  })

  it('invalid_config_syntax：拼接 1 起始行 / 列与后端可读原因', () => {
    expect(strategyFileSaveErrorText(new ApiError(400, {
      error: 'unexpected token }', code: 'invalid_config_syntax', line: 3, column: 5,
    }))).toBe('语法错误：第 3 行第 5 列 — unexpected token }')
    expect(strategyFileSaveErrorText(new ApiError(400, {
      error: 'bad yaml', code: 'invalid_config_syntax',
    }))).toBe('语法错误：bad yaml')
    expect(strategyFileSaveErrorText(new ApiError(400, {
      error: 'bad json', code: 'invalid_config_syntax', line: 2,
    }))).toBe('语法错误：第 2 行 — bad json')
    expect(strategyFileSaveErrorText(new ApiError(400, {
      error: 'bad ini', code: 'invalid_config_syntax', column: 7,
    }))).toBe('语法错误：第 7 列 — bad ini')
    expect(strategyFileSaveErrorText(new ApiError(400, {
      error: '', code: 'invalid_config_syntax', line: 4, column: 2,
    }))).toBe('语法错误：第 4 行第 2 列')
    expect(strategyFileSaveErrorText(new ApiError(400, {
      error: '', code: 'invalid_config_syntax',
    }))).toBe('配置语法错误')
  })

  it('500 无 code 的 config write failed、超时与非 ApiError 兜底', () => {
    expect(strategyFileSaveErrorText(new ApiError(500, { error: 'config write failed' })))
      .toBe('配置写入失败，请重试')
    expect(strategyFileSaveErrorText(new ApiTimeoutError(1000)))
      .toBe('保存请求超时，请刷新文件确认是否已保存')
    expect(strategyFileSaveErrorText(new Error('network down'))).toBe('保存失败，请重试')
  })
})

describe('strategyFileText · 文件管理操作错误映射（#1315，契约 rest §2.14 错误表）', () => {
  it('新增错误码映射为可读中文且不把机器码作为文案', () => {
    const cases: Array<[string, number, string]> = [
      ['confirmation_required', 409, '【需确认】该操作涉及受保护文件，需要确认后才能继续'],
      ['file_exists', 409, '目标已存在，请更换路径或名称'],
      ['file_busy', 409, '文件正被其他操作占用，请稍后重试'],
      ['too_many_transfers', 429, '并发传输过多，请稍后重试'],
      ['strategy_read_only', 409, '策略运行或受保护状态，只读'],
      ['file_forbidden', 403, '无权访问该文件'],
      ['not_text_file', 400, '非文本文件，无法预览'],
      ['invalid_body', 400, '请求参数非法'],
    ]
    for (const [code, status, expected] of cases) {
      const text = strategyFileOperationErrorText(new ApiError(status, { error: 'backend english', code }))
      expect(text, code).toBe(expected)
      expect(text, code).not.toContain(code)
    }
  })

  it('invalid_path / 超时 / 无 code 500 config write failed / 未知 code 回落只读映射 / 非 ApiError 兜底', () => {
    expect(strategyFileOperationErrorText(new ApiError(400, { error: 'invalid path', code: 'invalid_path' })))
      .toBe('路径非法（不能使用绝对路径、.. 或系统保留名）')
    expect(strategyFileOperationErrorText(new ApiTimeoutError(1000))).toBe('请求超时，请稍后重试')
    expect(strategyFileOperationErrorText(new ApiError(500, { error: 'config write failed' })))
      .toBe('配置写入失败，请重试')
    expect(strategyFileOperationErrorText(new ApiError(403, { error: 'admin required', code: 'admin_required' })))
      .toBe('仅管理员可访问策略文件')
    expect(strategyFileOperationErrorText(new Error('network down'))).toBe('操作失败，请重试')
  })

  it('file_too_large 按上下文区分上传 4 MiB 与保存 1 MiB', () => {
    const error = new ApiError(413, { error: 'file too large', code: 'file_too_large' })
    expect(strategyFileOperationErrorText(error, 'upload')).toBe('文件过大（超过 4 MiB）')
    expect(strategyFileOperationErrorText(error, 'save')).toBe('文件过大（超过 1 MiB）')
    expect(strategyFileOperationErrorText(error)).toContain('4 MiB')
    expect(strategyFileOperationErrorText(error)).toContain('1 MiB')
  })

  it('新增错误码也可经只读错误入口映射（文件树 / 下载失败）', () => {
    expect(strategyFileErrorText(new ApiError(409, { error: 'file exists', code: 'file_exists' })))
      .toBe('目标已存在，请更换路径或名称')
    expect(strategyFileErrorText(new ApiError(409, { error: 'file busy', code: 'file_busy' })))
      .toBe('文件正被其他操作占用，请稍后重试')
    expect(strategyFileErrorText(new ApiError(429, { error: 'too many transfers', code: 'too_many_transfers' })))
      .toBe('并发传输过多，请稍后重试')
    expect(strategyFileErrorText(new ApiError(409, { error: 'confirmation required', code: 'confirmation_required' })))
      .toBe('【需确认】该操作涉及受保护文件，需要确认后才能继续')
  })
})

describe('strategyFileText · 映射表一致性（#1315）', () => {
  it('共享基础 code 跨只读 / 保存 / 操作入口文案一致；仅 file_too_large 与 invalid_path 按入口上下文覆盖', () => {
    const shared = [
      'admin_required',
      'file_forbidden',
      'file_exists',
      'confirmation_required',
      'strategy_read_only',
      'not_text_file',
      'invalid_body',
      'file_not_found',
    ]
    for (const code of shared) {
      const error = new ApiError(409, { error: 'backend english', code })
      const operation = strategyFileOperationErrorText(error)
      expect(strategyFileErrorText(error), code).toBe(operation)
      expect(strategyFileSaveErrorText(error), code).toBe(operation)
    }
    const invalidPath = new ApiError(400, { error: 'invalid path', code: 'invalid_path' })
    expect(strategyFileErrorText(invalidPath)).toBe('路径非法')
    expect(strategyFileSaveErrorText(invalidPath)).toBe('路径非法')
    expect(strategyFileOperationErrorText(invalidPath)).toBe('路径非法（不能使用绝对路径、.. 或系统保留名）')

    const tooLarge = new ApiError(413, { error: 'file too large', code: 'file_too_large' })
    expect(strategyFileSaveErrorText(tooLarge)).toBe('文件过大（超过 1 MiB）')
    expect(strategyFileOperationErrorText(tooLarge, 'save')).toBe('文件过大（超过 1 MiB）')
    expect(strategyFileOperationErrorText(tooLarge, 'upload')).toBe('文件过大（超过 4 MiB）')
    expect(strategyFileOperationErrorText(tooLarge)).toContain('4 MiB')
    expect(strategyFileOperationErrorText(tooLarge)).toContain('1 MiB')
  })
})

describe('strategyFileText · 操作记录 / 回收站展示与通用 500（#1316，契约 rest §2.14）', () => {
  it('备份类别 / 状态 / 审计动作 / 结果 / 原因映射为可读中文，未知值原样展示', () => {
    expect(strategyFileBackupKindText('version')).toBe('版本快照')
    expect(strategyFileBackupKindText('trash')).toBe('回收站')
    expect(strategyFileBackupKindText('other')).toBe('other')
    expect(strategyFileBackupKindText('')).toBe('')
    expect(strategyFileBackupStateText('active')).toBe('可恢复')
    expect(strategyFileBackupStateText('restored')).toBe('已恢复')
    expect(strategyFileBackupStateText('purged')).toBe('已清理')
    expect(strategyFileBackupStateText('unknown')).toBe('unknown')
    expect(strategyFileAuditActionText('save')).toBe('保存')
    expect(strategyFileAuditActionText('restore')).toBe('恢复')
    expect(strategyFileAuditActionText('rename')).toBe('重命名')
    expect(strategyFileAuditActionText('custom')).toBe('custom')
    expect(strategyFileAuditResultText('ok')).toBe('成功')
    expect(strategyFileAuditResultText('failed')).toBe('失败')
    expect(strategyFileAuditResultText('')).toBe('')
    expect(strategyFileAuditReasonText('file_exists')).toBe('目标已存在')
    expect(strategyFileAuditReasonText('strategy_read_only')).toBe('只读状态')
    expect(strategyFileAuditReasonText('invalid_file_kind')).toBe('文件类型非法')
    expect(strategyFileAuditReasonText('unknown_reason')).toBe('unknown_reason')
    expect(strategyFileAuditReasonText('')).toBe('')
  })

  it('sha256 缩写：空值占位、短值原样、长值缩略保留前 12 位', () => {
    expect(strategyFileShortSha(null)).toBe('—')
    expect(strategyFileShortSha('')).toBe('—')
    expect(strategyFileShortSha('abcdef')).toBe('abcdef')
    // 16 字符整边界不截断；17 字符起才缩略（>16 而非 >=16）。
    expect(strategyFileShortSha('0123456789abcdef')).toBe('0123456789abcdef')
    expect(strategyFileShortSha('0123456789abcdefg')).toBe('0123456789ab…')
    const longSha = '0123456789abcdef'.repeat(4)
    expect(strategyFileShortSha(longSha)).toBe('0123456789ab…')
    expect(strategyFileShortSha(longSha)).toHaveLength(13)
  })

  it('操作错误通用 500 兜底为可读中文（不暴露机器码 / HTTP 状态）；无 code config write failed 仍单列', () => {
    const unknown = strategyFileOperationErrorText(
      new ApiError(500, { error: 'internal boom', code: 'unknown_code' }),
    )
    expect(unknown).toBe('服务端错误，操作未完成，请稍后重试')
    expect(unknown).not.toContain('unknown_code')
    expect(unknown).not.toContain('500')
    expect(strategyFileOperationErrorText(new ApiError(500, { error: 'boom' })))
      .toBe('服务端错误，操作未完成，请稍后重试')
    expect(strategyFileOperationErrorText(new ApiError(500, { error: 'config write failed' })))
      .toBe('配置写入失败，请重试')
  })
})
