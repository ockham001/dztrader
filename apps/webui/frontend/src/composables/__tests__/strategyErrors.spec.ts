import { describe, it, expect } from 'vitest'
import { ApiError, ApiTimeoutError } from '@/api/client'
import {
  strategyApiErrorText,
  strategyLoadErrorText,
  strategyRegisterCodeText,
  strategyRegisterResultText,
} from '../strategyErrors'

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
})

describe('strategyLoadErrorText', () => {
  it('403 给出无权限文案；其余给出加载失败可重试文案', () => {
    expect(strategyLoadErrorText(new ApiError(403, { error: 'admin required' }))).toBe('无权限查看策略列表')
    expect(strategyLoadErrorText(new ApiError(500, { error: 'boom' }))).toBe('加载策略列表失败，请重试')
    expect(strategyLoadErrorText(new Error('x'))).toBe('加载策略列表失败，请重试')
  })
})
