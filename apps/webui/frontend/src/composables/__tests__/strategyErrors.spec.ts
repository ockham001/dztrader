import { describe, it, expect } from 'vitest'
import { ApiError, ApiTimeoutError } from '@/api/client'
import {
  strategyApiErrorText,
  strategyConfigDisabledReason,
  strategyConfigSaveErrorText,
  strategyConsoleConfigLoadErrorText,
  strategyConsoleConfigSaveErrorText,
  strategyConsoleInputDisabledReason,
  strategyConsoleInputErrorText,
  strategyConsoleIoErrorText,
  strategyConsoleIoReasonText,
  strategyOutputUnsubscribedReasonText,
  strategyLoadErrorText,
  strategyRegisterCodeText,
  strategyRegisterResultText,
} from '../strategyErrors'
import type { ProcessState } from '@/types/generated'

describe('strategyRegisterCodeText / strategyRegisterResultText（契约 webui-ws §2.3）', () => {
  it('注册失败码映射为中文可读文案', () => {
    expect(strategyRegisterCodeText('invalid_strategy_id')).toBe('策略 ID 非法')
    expect(strategyRegisterCodeText('strategy_exists')).toBe('已存在同名策略')
    expect(strategyRegisterCodeText('invalid_strategy_entry')).toBe('策略条目字段非法')
    expect(strategyRegisterCodeText('entry_not_executable')).toBe('入口文件不存在或不可执行')
    expect(strategyRegisterCodeText('md_source_not_registered')).toBe('行情源未注册')
    expect(strategyRegisterCodeText('python_not_executable')).toBe('Python 解释器不存在或不可执行')
    expect(strategyRegisterCodeText('config_persist_failed')).toBe('配置持久化失败')
    expect(strategyRegisterCodeText(undefined)).toBe('策略注册失败')
  })

  it('结果优先展示后端 error 文本；缺省时按 code 映射（不只显示机器码）', () => {
    expect(strategyRegisterResultText({ code: 'strategy_exists', error: 'strategy already exists: stg_demo' }))
      .toBe('strategy already exists: stg_demo')
    expect(strategyRegisterResultText({ code: 'strategy_exists', error: '   ' })).toBe('已存在同名策略')
    expect(strategyRegisterResultText({ code: 'entry_not_executable' })).toBe('入口文件不存在或不可执行')
    expect(strategyRegisterResultText({})).toBe('策略注册失败')
  })
})

describe('strategyApiErrorText（契约 rest §2.14 错误表）', () => {
  it('503 → 请求未到达主进程，请重试', () => {
    expect(strategyApiErrorText(new ApiError(503, { error: 'shm writer not available' })))
      .toBe('请求未到达主进程，请重试')
  })

  it('请求超时（ApiTimeoutError）→ 可读超时提示', () => {
    expect(strategyApiErrorText(new ApiTimeoutError(10_000))).toBe('请求超时，请刷新列表确认结果')
  })

  it('已知 code 映射为可读中文（PATCH / POST 错误表）', () => {
    expect(strategyApiErrorText(new ApiError(400, { error: 'immutable field', code: 'immutable_field' })))
      .toContain('不可修改')
    expect(strategyApiErrorText(new ApiError(403, { error: 'admin required', code: 'admin_required' })))
      .toBe('仅管理员可执行该操作')
    expect(strategyApiErrorText(new ApiError(404, { error: 'strategy not found', code: 'strategy_not_found' })))
      .toBe('策略不存在或已被移除')
    expect(strategyApiErrorText(new ApiError(409, { error: 'strategy exists', code: 'strategy_exists' })))
      .toBe('已存在同名策略')
  })

  it('文件 / 日志查看错误码映射为可读中文（#1008，契约 rest §2.14 错误表）', () => {
    expect(strategyApiErrorText(new ApiError(400, { error: 'invalid file kind', code: 'invalid_file_kind' })))
      .toBe('文件查看类型非法')
    expect(strategyApiErrorText(new ApiError(404, { error: 'file not registered', code: 'file_not_registered' })))
      .toBe('未登记对应文件路径')
    expect(strategyApiErrorText(new ApiError(403, { error: 'file forbidden', code: 'file_forbidden' })))
      .toBe('无权读取该文件')
    expect(strategyApiErrorText(new ApiError(404, { error: 'file not found', code: 'file_not_found' })))
      .toBe('文件不存在或不可读')
    expect(strategyApiErrorText(new ApiError(400, { error: 'invalid log name', code: 'invalid_log_name' })))
      .toBe('日志文件名非法')
    expect(strategyApiErrorText(new ApiError(404, { error: 'log not found', code: 'log_not_found' })))
      .toBe('日志文件不存在')
    expect(strategyApiErrorText(new ApiError(413, { error: 'config too large', code: 'config_too_large' })))
      .toBe('配置文件过大（超过 1 MiB）')
  })

  it('未知 code 有后端 error 时展示 error 文本；都没有时回落带 HTTP 状态的中文', () => {
    expect(strategyApiErrorText(new ApiError(400, { error: 'some readable message', code: 'brand_new_code' })))
      .toBe('some readable message')
    expect(strategyApiErrorText(new ApiError(500, { error: '' }))).toBe('请求失败（HTTP 500）')
  })

  it('非 ApiError 回落为 Error 消息或通用提示', () => {
    expect(strategyApiErrorText(new Error('network down'))).toBe('network down')
    expect(strategyApiErrorText(null)).toBe('请求失败，请重试')
  })

  it('配置保存错误码映射为可读中文（#1009，契约 rest §2.14 错误表）', () => {
    expect(strategyApiErrorText(new ApiError(409, { error: 'strategy running', code: 'strategy_running' })))
      .toBe('策略运行中，停止后才能编辑配置')
    expect(strategyApiErrorText(new ApiError(409, { error: 'restart pending', code: 'restart_pending' })))
      .toBe('策略崩溃后挂起重启中，暂不可编辑配置')
    expect(strategyApiErrorText(new ApiError(409, { error: 'etag mismatch', code: 'etag_mismatch' })))
      .toBe('配置已被其他会话修改，请重新加载后再保存')
    expect(strategyApiErrorText(new ApiError(400, {
      error: 'invalid config syntax', code: 'invalid_config_syntax',
    }))).toBe('配置语法错误')
    expect(strategyApiErrorText(new ApiError(400, {
      error: 'unsupported config format', code: 'unsupported_config_format',
    }))).toBe('不支持的配置格式（仅支持 JSON / TOML / INI / YAML / TXT，XML 不支持）')
  })
})

describe('strategyLoadErrorText', () => {
  it('403 给出无权限文案；其余给出加载失败可重试文案', () => {
    expect(strategyLoadErrorText(new ApiError(403, { error: 'admin required' }))).toBe('无权限查看策略列表')
    expect(strategyLoadErrorText(new ApiError(500, { error: 'boom' }))).toBe('加载策略列表失败，请重试')
    expect(strategyLoadErrorText(new Error('x'))).toBe('加载策略列表失败，请重试')
  })
})

describe('strategyConfigSaveErrorText（#1009，契约 rest §2.14「配置保存」/ 错误表）', () => {
  it('语法错误：拼接 1 起始行 / 列与后端可读原因', () => {
    expect(strategyConfigSaveErrorText(new ApiError(400, {
      error: 'unexpected token }', code: 'invalid_config_syntax', line: 3, column: 5,
    }))).toBe('语法错误：第 3 行第 5 列 — unexpected token }')
  })

  it('语法错误缺 line / column 仍展示原因；仅有行号时展示行号；缺原因时回落通用语法错误', () => {
    expect(strategyConfigSaveErrorText(new ApiError(400, {
      error: 'bad yaml', code: 'invalid_config_syntax',
    }))).toBe('语法错误：bad yaml')
    expect(strategyConfigSaveErrorText(new ApiError(400, {
      error: 'bad json', code: 'invalid_config_syntax', line: 2,
    }))).toBe('语法错误：第 2 行 — bad json')
    expect(strategyConfigSaveErrorText(new ApiError(400, {
      error: 'bad ini', code: 'invalid_config_syntax', column: 7,
    }))).toBe('语法错误：第 7 列 — bad ini')
    expect(strategyConfigSaveErrorText(new ApiError(400, {
      error: '', code: 'invalid_config_syntax', line: 4, column: 2,
    }))).toBe('语法错误：第 4 行第 2 列')
    expect(strategyConfigSaveErrorText(new ApiError(400, {
      error: '', code: 'invalid_config_syntax',
    }))).toBe('配置语法错误')
  })

  it('409 三类冲突与格式 / 大小错误分类文案', () => {
    expect(strategyConfigSaveErrorText(new ApiError(409, {
      error: 'etag mismatch', code: 'etag_mismatch',
    }))).toBe('配置已被其他会话修改，请重新加载后再保存')
    expect(strategyConfigSaveErrorText(new ApiError(409, {
      error: 'strategy running', code: 'strategy_running',
    }))).toBe('策略运行中，停止后才能编辑配置')
    expect(strategyConfigSaveErrorText(new ApiError(409, {
      error: 'restart pending', code: 'restart_pending',
    }))).toBe('策略崩溃后挂起重启中，暂不可编辑配置')
    expect(strategyConfigSaveErrorText(new ApiError(400, {
      error: 'unsupported config format', code: 'unsupported_config_format',
    }))).toBe('不支持的配置格式（仅支持 JSON / TOML / INI / YAML / TXT，XML 不支持）')
    expect(strategyConfigSaveErrorText(new ApiError(413, {
      error: 'config too large', code: 'config_too_large',
    }))).toBe('配置文件过大（超过 1 MiB）')
  })

  it('非语法类错误回落 strategyApiErrorText：503 / 未知 code / 超时 / 非 ApiError', () => {
    expect(strategyConfigSaveErrorText(new ApiError(503, { error: 'shm writer not available' })))
      .toBe('请求未到达主进程，请重试')
    expect(strategyConfigSaveErrorText(new ApiError(409, { error: 'other readable', code: 'brand_new' })))
      .toBe('other readable')
    expect(strategyConfigSaveErrorText(new ApiTimeoutError(10_000)))
      .toBe('请求超时，请刷新配置确认是否已保存')
    expect(strategyConfigSaveErrorText(new Error('network down'))).toBe('network down')
    expect(strategyConfigSaveErrorText(null)).toBe('请求失败，请重试')
  })
})

describe('strategyConfigDisabledReason（#1009，契约 rest §4 / §2.14 错误表口径单源）', () => {
  it('Running / 挂起重启复用 API_CODE_TEXT 同文案（与保存被拒文案一致且非空）', () => {
    const running = strategyConfigDisabledReason({
      enabled: false, state: 'Running', restart_pending: false,
    })
    expect(running).toBe(strategyApiErrorText(
      new ApiError(409, { error: 'strategy running', code: 'strategy_running' }),
    ))
    expect(running).toBe('策略运行中，停止后才能编辑配置')
    expect(running.length).toBeGreaterThan(0)

    const pending = strategyConfigDisabledReason({
      enabled: true, state: 'Crashed', restart_pending: true,
    })
    expect(pending).toBe(strategyApiErrorText(
      new ApiError(409, { error: 'restart pending', code: 'restart_pending' }),
    ))
    expect(pending).toBe('策略崩溃后挂起重启中，暂不可编辑配置')
    expect(pending.length).toBeGreaterThan(0)
  })

  it('条件表：Starting / Stopping / enabled=true+Stopped / 可编辑状态 / null 分支正确且非空', () => {
    const table: Array<{
      strategy: { enabled: boolean; state: ProcessState; restart_pending: boolean } | null
      expected: string
    }> = [
      {
        strategy: { enabled: true, state: 'Starting', restart_pending: false },
        expected: '策略启动中，暂不可编辑配置',
      },
      {
        strategy: { enabled: true, state: 'Stopping', restart_pending: false },
        expected: '策略停止中，暂不可编辑配置',
      },
      {
        strategy: { enabled: true, state: 'Stopped', restart_pending: false },
        expected: '策略期望运行但当前已停止，暂不可编辑配置',
      },
      {
        strategy: { enabled: false, state: 'Crashed', restart_pending: true },
        expected: '策略崩溃后挂起重启中，暂不可编辑配置',
      },
      // 可编辑状态（helper 仅用于不可编辑展示，此时落兜底文案）
      {
        strategy: { enabled: false, state: 'Stopped', restart_pending: false },
        expected: '当前状态不可编辑配置',
      },
      {
        strategy: { enabled: true, state: 'Crashed', restart_pending: false },
        expected: '当前状态不可编辑配置',
      },
      { strategy: null, expected: '当前状态不可编辑配置' },
    ]
    for (const { strategy, expected } of table) {
      const reason = strategyConfigDisabledReason(strategy)
      expect(reason).toBe(expected)
      expect(reason.length).toBeGreaterThan(0)
    }
  })
})

describe('strategyConsoleIoReasonText / strategyConsoleIoErrorText（#1010，契约 rest §2.14「控制台历史」）', () => {
  it('降级原因五码映射为可读中文，未知码 / 空值有中文兜底', () => {
    expect(strategyConsoleIoReasonText('not_found')).toBe('策略库不存在或尚未建立')
    expect(strategyConsoleIoReasonText('schema_mismatch')).toBe('策略库版本不匹配')
    expect(strategyConsoleIoReasonText('open_failed')).toBe('策略库打开失败')
    expect(strategyConsoleIoReasonText('busy')).toBe('策略库繁忙，请稍后重试')
    expect(strategyConsoleIoReasonText('query_failed')).toBe('策略历史查询失败')
    expect(strategyConsoleIoReasonText('brand_new')).toBe('控制台历史暂不可用（brand_new）')
    expect(strategyConsoleIoReasonText(null)).toBe('控制台历史暂不可用')
    expect(strategyConsoleIoReasonText(undefined)).toBe('控制台历史暂不可用')
  })

  it('请求错误：超时单列，其余复用 strategyApiErrorText 口径', () => {
    expect(strategyConsoleIoErrorText(new ApiTimeoutError(10_000))).toBe('请求超时，请稍后重试')
    expect(strategyConsoleIoErrorText(new ApiError(404, {
      error: 'strategy not found', code: 'strategy_not_found',
    }))).toBe('策略不存在或已被移除')
    expect(strategyConsoleIoErrorText(new ApiError(403, {
      error: 'admin required', code: 'admin_required',
    }))).toBe('仅管理员可执行该操作')
    expect(strategyConsoleIoErrorText(new ApiError(400, {
      error: 'bad request', code: 'invalid_body',
    }))).toBe('请求参数非法')
    expect(strategyConsoleIoErrorText(new ApiError(503, {
      error: 'shm writer not available',
    }))).toBe('请求未到达主进程，请重试')
    expect(strategyConsoleIoErrorText(new Error('network down'))).toBe('network down')
  })
})

describe('strategyConsoleConfig*ErrorText（#1011，契约 rest §2.14「策略控制台保留配置」）', () => {
  it('读取失败：503 镜像未就绪给固定可重试文案；超时单列；其余复用统一映射', () => {
    expect(strategyConsoleConfigLoadErrorText(new ApiError(503, {
      error: 'strategy console config not available',
    }))).toBe('保留配置尚未就绪，请稍后重试')
    expect(strategyConsoleConfigLoadErrorText(new ApiTimeoutError(10_000)))
      .toBe('读取保留配置超时，请重试')
    expect(strategyConsoleConfigLoadErrorText(new ApiError(401, { error: 'unauthorized' })))
      .toBe('unauthorized')
  })

  it('保存失败：invalid_console_config / admin_required / 503 / 超时均给中文可读文案', () => {
    expect(strategyConsoleConfigSaveErrorText(new ApiError(400, {
      error: 'invalid console config', code: 'invalid_console_config',
    }))).toBe('保留配置非法（四项均须为正整数）')
    expect(strategyConsoleConfigSaveErrorText(new ApiError(403, {
      error: 'admin required', code: 'admin_required',
    }))).toBe('仅管理员可执行该操作')
    expect(strategyConsoleConfigSaveErrorText(new ApiError(503, {
      error: 'shm writer not available',
    }))).toBe('请求未到达主进程，请重试')
    expect(strategyConsoleConfigSaveErrorText(new ApiTimeoutError(10_000)))
      .toBe('保存请求超时，请刷新保留配置确认是否已生效')
    // 不把机器码当唯一文案
    expect(strategyConsoleConfigSaveErrorText(new ApiError(400, {
      error: 'invalid console config', code: 'invalid_console_config',
    }))).not.toContain('invalid_console_config')
  })
})

describe('strategyOutputUnsubscribedReasonText（#1012，契约 webui-ws §2.3 strategy_output_unsubscribed）', () => {
  it('send failures / strategy_removed 映射为中文；空值与未知原因给中文兜底且不含机器码', () => {
    expect(strategyOutputUnsubscribedReasonText('send failures'))
      .toBe('实时输出推送连续发送失败，已停止订阅')
    expect(strategyOutputUnsubscribedReasonText('strategy_removed'))
      .toBe('策略已被移除，实时输出已停止')
    expect(strategyOutputUnsubscribedReasonText('')).toBe('实时输出已停止')
    expect(strategyOutputUnsubscribedReasonText(null)).toBe('实时输出已停止')
    expect(strategyOutputUnsubscribedReasonText(undefined)).toBe('实时输出已停止')
    const unknown = strategyOutputUnsubscribedReasonText('brand_new_reason')
    expect(unknown).toBe('实时输出已停止')
    expect(unknown).not.toContain('brand_new_reason')
  })
})

describe('strategyConsoleInputErrorText（#1013，契约 rest §2.14「控制台输入」/ 错误表）', () => {
  it('API_CODE_TEXT 补 input_too_long / strategy_not_running（中文可读，不展示机器码原文）', () => {
    const tooLong = strategyApiErrorText(new ApiError(400, {
      error: 'input too long', code: 'input_too_long',
    }))
    expect(tooLong).toBe('输入内容超过单页上限（1 MiB），未发送')
    expect(tooLong).not.toContain('input_too_long')
    const notRunning = strategyApiErrorText(new ApiError(409, {
      error: 'strategy not running', code: 'strategy_not_running',
    }))
    expect(notRunning).toBe('策略未在运行，无法发送输入')
    expect(notRunning).not.toContain('strategy_not_running')
  })

  it('超时单列：结果未确认（不说已失败、不承诺自动重试）；其余复用 strategyApiErrorText 口径', () => {
    const timeout = strategyConsoleInputErrorText(new ApiTimeoutError(10_000))
    expect(timeout).toBe('发送超时，输入是否送达未确认，请查看回显或历史确认')
    expect(timeout).not.toContain('已失败')
    expect(timeout).not.toContain('自动重试')
    expect(timeout).not.toContain('timed out')
    expect(strategyConsoleInputErrorText(new ApiError(409, {
      error: 'strategy not running', code: 'strategy_not_running',
    }))).toBe('策略未在运行，无法发送输入')
    expect(strategyConsoleInputErrorText(new ApiError(400, {
      error: 'input too long', code: 'input_too_long',
    }))).toBe('输入内容超过单页上限（1 MiB），未发送')
    expect(strategyConsoleInputErrorText(new ApiError(403, {
      error: 'admin required', code: 'admin_required',
    }))).toBe('仅管理员可执行该操作')
    expect(strategyConsoleInputErrorText(new ApiError(503, {
      error: 'shm writer not available',
    }))).toBe('请求未到达主进程，请重试')
    expect(strategyConsoleInputErrorText(new Error('network down'))).toBe('network down')
    expect(strategyConsoleInputErrorText(null)).toBe('请求失败，请重试')
  })
})

describe('strategyConsoleInputDisabledReason（#1013，契约 rest §4 / §2.14「控制台输入」）', () => {
  it('Running + enabled=true → 可用（空串）；Running + enabled=false 给出明确禁用原因', () => {
    expect(strategyConsoleInputDisabledReason({
      state: 'Running', enabled: true, restart_pending: false,
    })).toBe('')
    const disabled = strategyConsoleInputDisabledReason({
      state: 'Running', enabled: false, restart_pending: false,
    })
    expect(disabled).toBe('策略未启用（enabled=false），暂不可发送输入')
    expect(disabled.length).toBeGreaterThan(0)
  })

  it('状态缺失（null / undefined）→ 明确原因，不静默禁用', () => {
    expect(strategyConsoleInputDisabledReason(null)).toBe('未获取到策略状态，暂不可发送输入')
    expect(strategyConsoleInputDisabledReason(undefined)).toBe('未获取到策略状态，暂不可发送输入')
  })

  it('非 Running 状态复用 strategyStateDisplay 文本拼出可见中文原因（含 restart_pending / unknown）', () => {
    const table: Array<{
      strategy: { state: ProcessState; enabled: boolean; restart_pending: boolean }
      expected: string
    }> = [
      {
        strategy: { state: 'Stopped', enabled: false, restart_pending: false },
        expected: '策略当前已停止，无法发送输入',
      },
      {
        strategy: { state: 'Stopped', enabled: true, restart_pending: false },
        expected: '策略当前已退出，无法发送输入',
      },
      {
        strategy: { state: 'Crashed', enabled: true, restart_pending: false },
        expected: '策略当前已崩溃，无法发送输入',
      },
      {
        strategy: { state: 'Crashed', enabled: true, restart_pending: true },
        expected: '策略当前等待重启（重启中），无法发送输入',
      },
      {
        strategy: { state: 'Starting', enabled: true, restart_pending: false },
        expected: '策略当前启动中（等待行情源），无法发送输入',
      },
      {
        strategy: { state: 'Stopping', enabled: true, restart_pending: false },
        expected: '策略当前停止中，无法发送输入',
      },
      {
        // 刻意构造未知状态值，保留「未知状态兜底文案」语义
        strategy: { state: 'BrandNewState' as unknown as ProcessState, enabled: true, restart_pending: false },
        expected: '策略当前未知（BrandNewState），无法发送输入',
      },
    ]
    for (const { strategy, expected } of table) {
      const reason = strategyConsoleInputDisabledReason(strategy)
      expect(reason).toBe(expected)
      expect(reason.length).toBeGreaterThan(0)
    }
  })
})
