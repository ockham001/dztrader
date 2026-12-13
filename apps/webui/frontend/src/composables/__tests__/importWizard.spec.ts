import { describe, it, expect } from 'vitest'
import { ApiError, ApiTimeoutError } from '@/api/client'
import {
  batchStatusLabel,
  buildScope,
  cancelErrorInfo,
  commitErrorInfo,
  createBatchErrorInfo,
  describeScope,
  disabledProductClassText,
  exchangeLabel,
  formatTimestamp,
  importFailureAdvice,
  isInFlightStatus,
  isTerminalStatus,
  isValidTradingDay,
  modeDescription,
  modeLabel,
  pollErrorText,
  productClassDescription,
  productClassLabel,
  rejectReasonLabel,
  scopeDescription,
  scopeKindLabel,
} from '../importWizard'

// 导入向导的纯逻辑（#823 / 契约 rest §2.12）：标签映射、范围/日期校验、失败语义分类。
// 这一层是「机器码 → 中文可操作文案」的唯一映射点，测试按契约错误表逐行断言。
describe('importWizard 展示标签', () => {
  it('交易所中文名来自注册表 id；未登记 id 原样返回（不渲染空白）', () => {
    expect(exchangeLabel('SHFE')).toBe('上海期货交易所')
    expect(exchangeLabel('CFFEX')).toBe('中国金融期货交易所')
    expect(exchangeLabel('GFEX')).toBe('广州期货交易所')
    expect(exchangeLabel('UNKNOWN')).toBe('UNKNOWN')
  })

  it('品类 / 模式 / 范围 / 拒绝原因都有中文名与说明，未登记 token 原样返回', () => {
    expect(productClassLabel('futures')).toBe('期货')
    expect(productClassLabel('equity')).toBe('股票')
    expect(productClassLabel('weird')).toBe('weird')
    expect(productClassDescription('option')).toContain('期权链')
    expect(productClassDescription('weird')).toBe('')
    expect(modeLabel('fill_gaps')).toBe('补缺')
    expect(modeLabel('overwrite')).toBe('覆盖')
    expect(modeDescription('fill_gaps')).toContain('gateway')
    expect(modeDescription('overwrite')).toContain('替换')
    expect(scopeKindLabel('latest')).toBe('全部历史合约（含已退市）')
    expect(scopeKindLabel('trading_day')).toBe('指定交易日的合约集合')
    expect(scopeDescription('latest')).toContain('退市')
    expect(scopeDescription('trading_day')).toContain('存活')
    expect(rejectReasonLabel('field_invalid')).toBe('字段非法或缺失')
    expect(rejectReasonLabel('underlying_unresolved')).toBe('期权标的无法判定')
    expect(rejectReasonLabel('new_code')).toBe('new_code')
  })

  it('禁用品类的说明把代价写出来，并附服务端原因（不是静默隐藏）', () => {
    const text = disabledProductClassText('no contract semantics fields')
    expect(text).toContain('合约语义字段')
    expect(text).toContain('污染字典')
    expect(text).toContain('no contract semantics fields')
    // 服务端没给原因时仍要给出完整说明
    expect(disabledProductClassText('')).toContain('合约语义字段')
    expect(disabledProductClassText('')).not.toContain('服务端原因')
  })

  it('批次状态中文名与谓词（在途 = fetching / committing）', () => {
    expect(batchStatusLabel('fetching')).toBe('取数中')
    expect(batchStatusLabel('committing')).toBe('提交中')
    expect(batchStatusLabel('weird')).toBe('weird')
    expect(isInFlightStatus('fetching')).toBe(true)
    expect(isInFlightStatus('committing')).toBe(true)
    expect(isInFlightStatus('ready')).toBe(false)
    expect(isTerminalStatus('committed')).toBe(true)
    expect(isTerminalStatus('discarded')).toBe(true)
    expect(isTerminalStatus('ready')).toBe(false)
  })
})

describe('importWizard 范围与日期', () => {
  it('两个范围形态是不同对象（不得共用默认参数）', () => {
    expect(buildScope('latest', '')).toEqual({ kind: 'latest' })
    expect(buildScope('trading_day', '2026-12-11')).toEqual({
      kind: 'trading_day',
      date: '2026-12-11',
    })
  })

  it('describeScope 把两个形态讲成不同句子；无值时给破折号而不是猜默认值', () => {
    expect(describeScope({ kind: 'latest' })).toBe('全部历史合约（含已退市）')
    expect(describeScope({ kind: 'trading_day', date: '2026-12-11' }))
      .toBe('指定交易日的合约集合（2026-12-11）')
    expect(describeScope(null)).toBe('—')
    expect(describeScope(undefined)).toBe('—')
  })

  it('isValidTradingDay 只接受真实的 YYYY-MM-DD（含闰年规则）', () => {
    expect(isValidTradingDay('2026-12-11')).toBe(true)
    expect(isValidTradingDay('2024-02-29')).toBe(true) // 闰日
    expect(isValidTradingDay('2026-02-29')).toBe(false) // 非闰年
    expect(isValidTradingDay('2026-13-01')).toBe(false)
    expect(isValidTradingDay('2026-1-1')).toBe(false) // 必须是两位月/日
    expect(isValidTradingDay('')).toBe(false)
    expect(isValidTradingDay('2026/12/11')).toBe(false)
  })

  it('formatTimestamp 解析 UTC ISO8601；无法解析时原样返回', () => {
    expect(formatTimestamp('')).toBe('')
    expect(formatTimestamp('not-a-date')).toBe('not-a-date')
    const formatted = formatTimestamp('2026-12-13T08:00:00Z')
    expect(formatted).not.toBe('')
    expect(formatted).not.toBe('2026-12-13T08:00:00Z')
  })
})

describe('importWizard 失败分类 → 可操作建议（契约 rest §2.12.3）', () => {
  it('凭据 / 连通性问题可重新取数，并指引到凭据区块', () => {
    const credentials = importFailureAdvice('invalid_credentials')
    expect(credentials.reconfigurable).toBe(true)
    expect(credentials.retryable).toBe(true)
    expect(credentials.hint).toContain('数据提供商凭据')

    const unreachable = importFailureAdvice('provider_unreachable')
    expect(unreachable.reconfigurable).toBe(true)
    expect(unreachable.hint).toContain('终端地址')
  })

  it('无数据权限不重试；范围超限提示收窄范围（参数问题 ≠ 权限故障，两类分开报）', () => {
    expect(importFailureAdvice('no_data_permission').retryable).toBe(false)
    expect(importFailureAdvice('no_data_permission').hint).toContain('权限')
    expect(importFailureAdvice('scope_exceeded').retryable).toBe(true)
    expect(importFailureAdvice('scope_exceeded').hint).toContain('收窄')
    expect(importFailureAdvice('scope_exceeded').title).not.toBe(
      importFailureAdvice('no_data_permission').title,
    )
  })

  it('commit 侧两类：回滚可重试（未写库）；未确认不得视为成功', () => {
    expect(importFailureAdvice('commit_rolled_back').retryable).toBe(true)
    expect(importFailureAdvice('commit_rolled_back').hint).toContain('一行都没改')
    expect(importFailureAdvice('commit_unconfirmed').retryable).toBe(false)
    expect(importFailureAdvice('commit_unconfirmed').hint).toContain('不得视为成功')
  })

  it('未登记 code 给保守文案（不假装知道原因）', () => {
    const advice = importFailureAdvice('mystery')
    expect(advice.title).toContain('mystery')
    expect(advice.hint).toContain('日志')
  })
})

describe('importWizard 创建批次失败语义（契约 rest §2.12.2）', () => {
  it('超时 / 网络中断 = 结果未知：提示先核对在途批次、不要重复创建', () => {
    const timeout = createBatchErrorInfo(new ApiTimeoutError(10_000))
    expect(timeout.unknownOutcome).toBe(true)
    expect(timeout.text).toContain('无法确认')
    expect(timeout.hint).toContain('检查在途批次')

    const network = createBatchErrorInfo(new TypeError('failed to fetch'))
    expect(network.unknownOutcome).toBe(true)
  })

  it('403 / 凭据未配置 / 参数非法 / 子进程启动失败 / 暂存不可用分别有可操作文案', () => {
    const admin = createBatchErrorInfo(new ApiError(403, { error: 'admin required', code: 'admin_required' }))
    expect(admin.text).toContain('管理员')

    const notConfigured = createBatchErrorInfo(new ApiError(409, {
      error: 'provider not configured',
      code: 'provider_not_configured',
    }))
    expect(notConfigured.providerNotConfigured).toBe(true)
    expect(notConfigured.hint).toContain('数据提供商凭据')

    const invalid = createBatchErrorInfo(new ApiError(400, {
      error: 'invalid import request',
      code: 'invalid_import_request',
    }))
    expect(invalid.text).toContain('参数')

    const spawn = createBatchErrorInfo(new ApiError(502, {
      error: 'provider process failed to start',
      code: 'provider_spawn_failed',
    }))
    expect(spawn.hint).toContain('dzdp_gm')

    const staging = createBatchErrorInfo(new ApiError(503, {
      error: 'staging unavailable',
      code: 'staging_unavailable',
    }))
    expect(staging.text).toContain('暂存')
    expect(staging.unknownOutcome).toBe(false)
  })

  it('未知错误给通用文案且不声称结果未知（保守方向：不误报已创建）', () => {
    const generic = createBatchErrorInfo(new ApiError(500, { error: 'import failed' }))
    expect(generic.unknownOutcome).toBe(false)
    expect(generic.text).toContain('发起导入失败')
  })
})

describe('importWizard 提交失败三种语义（契约 rest §2.12.4）', () => {
  it('409 preview_stale：要求重新预览，不自动重试提交', () => {
    const info = commitErrorInfo(new ApiError(409, {
      error: 'preview is stale, re-preview required',
      code: 'preview_stale',
    }))
    expect(info.kind).toBe('preview_stale')
    expect(info.rePreview).toBe(true)
    expect(info.hint).toContain('不会自动重试')
  })

  it('409 batch_busy：正在处理中，按间隔轮询而不是重发写请求', () => {
    const info = commitErrorInfo(new ApiError(409, {
      error: 'batch is being processed',
      code: 'batch_busy',
      status: 'committing',
      poll_after_ms: 1000,
    }))
    expect(info.kind).toBe('busy')
    expect(info.hint).toContain('轮询')
  })

  it('504/500 commit_unconfirmed 与客户端超时都归「结果未确认」：不得说成功、不重试', () => {
    const unconfirmed = commitErrorInfo(new ApiError(504, {
      error: 'commit result unconfirmed',
      code: 'commit_unconfirmed',
    }))
    expect(unconfirmed.kind).toBe('unconfirmed')
    expect(unconfirmed.text).toBe('提交结果未确认')
    expect(unconfirmed.hint).toContain('不得视为成功')

    const timeout = commitErrorInfo(new ApiTimeoutError(10_000))
    expect(timeout.kind).toBe('unconfirmed')
    expect(timeout.text).toBe('提交结果未确认')

    // 没有 code 的 5xx 也按未确认处理（保守方向：宁可不声称成功）
    const unknown500 = commitErrorInfo(new ApiError(500, { error: 'boom' }))
    expect(unknown500.kind).toBe('unconfirmed')
  })

  it('确定失败：回滚 / 状态非法 / 不存在 / 存储不可用 的可操作文案', () => {
    const rolledBack = commitErrorInfo(new ApiError(500, {
      error: 'commit rolled back',
      code: 'commit_rolled_back',
    }))
    expect(rolledBack.kind).toBe('failed')
    expect(rolledBack.rePreview).toBe(true)
    expect(rolledBack.text).toContain('一行未改')

    const invalid = commitErrorInfo(new ApiError(400, {
      error: 'invalid batch state',
      code: 'invalid_batch_state',
    }))
    expect(invalid.kind).toBe('invalid_state')

    const notFound = commitErrorInfo(new ApiError(404, {
      error: 'batch not found',
      code: 'batch_not_found',
    }))
    expect(notFound.kind).toBe('not_found')

    const busyStore = commitErrorInfo(new ApiError(503, {
      error: 'staging unavailable',
      code: 'staging_unavailable',
    }))
    expect(busyStore.kind).toBe('unavailable')
    expect(busyStore.hint).toContain('未写库')

    const admin = commitErrorInfo(new ApiError(403, { error: 'admin required', code: 'admin_required' }))
    expect(admin.kind).toBe('admin')
  })
})

describe('importWizard 取消失败语义（契约 rest §2.12.5）', () => {
  it('取消超时 / discard_failed = 结果未确认，但合约表在任何情况下都没动', () => {
    const timeout = cancelErrorInfo(new ApiTimeoutError(10_000))
    expect(timeout.kind).toBe('unconfirmed')
    expect(timeout.hint).toContain('合约表在任何情况下都未被改动')

    const discardFailed = cancelErrorInfo(new ApiError(500, {
      error: 'discard result unconfirmed',
      code: 'discard_failed',
    }))
    expect(discardFailed.kind).toBe('unconfirmed')
  })

  it('已提交不能取消；在途不能取消；不存在给不存在文案', () => {
    expect(cancelErrorInfo(new ApiError(400, {
      error: 'invalid batch state',
      code: 'invalid_batch_state',
    })).text).toContain('不能取消')
    expect(cancelErrorInfo(new ApiError(409, {
      error: 'batch is being processed',
      code: 'batch_busy',
    })).kind).toBe('busy')
    expect(cancelErrorInfo(new ApiError(404, {
      error: 'batch not found',
      code: 'batch_not_found',
    })).kind).toBe('not_found')
  })
})

describe('importWizard 轮询失败文案', () => {
  it('404 说批次不存在；超时 / 其它读失败分开说', () => {
    expect(pollErrorText(new ApiError(404, { error: 'batch not found', code: 'batch_not_found' })))
      .toContain('不存在')
    expect(pollErrorText(new ApiTimeoutError(10_000))).toContain('超时')
    expect(pollErrorText(new ApiError(503, { error: 'staging unavailable' })))
      .toContain('查询批次状态失败')
  })
})
