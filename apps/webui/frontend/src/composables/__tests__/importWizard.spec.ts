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
  isValidTradingDay,
  modeDescription,
  modeLabel,
  pollErrorText,
  productClassDescription,
  productClassLabel,
  rejectReasonLabel,
  scopeDescription,
  scopeKindLabel,
  skipReasonEntries,
  skipReasonLabel,
  skipRowTotal,
} from '../importWizard'

// 导入向导的纯逻辑（#823 / 契约 rest §2.12）：标签映射、范围/日期校验、失败语义分类。
// 这一层是「机器码 → 中文可操作文案」的唯一映射点，测试按契约错误表逐行断言。
describe('importWizard 展示标签', () => {
  it('交易所中文名来自注册表 id；未登记 id 原样返回（不渲染空白）', () => {
    expect(exchangeLabel('SHFE')).toBe('上海期货交易所')
    expect(exchangeLabel('CFFEX')).toBe('中国金融期货交易所')
    expect(exchangeLabel('GFEX')).toBe('广州期货交易所')
    expect(exchangeLabel('SSE')).toBe('上海证券交易所')
    expect(exchangeLabel('SZSE')).toBe('深圳证券交易所')
    expect(exchangeLabel('BSE')).toBe('北京证券交易所')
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

  it('跳过原因有独立词表（与拒绝原因不共用），未登记 code 原样返回', () => {
    // 契约 rest §2.12.3：跳过五码独立固定词表，不得与 reject_reasons 混用。
    expect(skipReasonLabel('unsupported_exchange')).toBe('交易所未映射')
    expect(skipReasonLabel('virtual_contract')).toBe('虚拟 / 连续合约')
    expect(skipReasonLabel('unsupported_product_class')).toBe('品类无对应字典值')
    expect(skipReasonLabel('missing_instrument_id')).toBe('缺少原生代码')
    expect(skipReasonLabel('option_type_unresolved')).toBe('期权类型判定不出')
    // 未登记 code 原样返回（服务端扩展词表时不把原因吞成空白）
    expect(skipReasonLabel('new_skip_code')).toBe('new_skip_code')
    // 拒绝词表的码不会被跳过词表误译（两套码不共用）
    expect(skipReasonLabel('field_invalid')).toBe('field_invalid')
  })

  it('跳过统计按固定词表顺序展开，0 / 非法行数不展示、未登记码追加在末尾', () => {
    const entries = skipReasonEntries({
      missing_instrument_id: 2,
      virtual_contract: 659,
      unsupported_exchange: 0,
      unmapped: 5,
    })
    // 顺序 = 契约词表顺序（不是 JSON 键序）；0 行项不展示；未登记码追加在末尾
    expect(entries.map(entry => entry.code))
      .toEqual(['virtual_contract', 'missing_instrument_id', 'unmapped'])
    expect(entries[0]).toEqual({ code: 'virtual_contract', label: '虚拟 / 连续合约', rows: 659 })
    // 边界：1 行跳过也必须可见（0 行才是「没有跳过」）
    const single = skipReasonEntries({ virtual_contract: 1 })
    expect(single).toHaveLength(1)
    expect(single[0].rows).toBe(1)
    expect(skipRowTotal({ virtual_contract: 1 })).toBe(1)
    // 总计只算真正发生的行数
    expect(skipRowTotal({ virtual_contract: 659, missing_instrument_id: 2 })).toBe(661)
    expect(skipRowTotal(null)).toBe(0)
    expect(skipRowTotal(undefined)).toBe(0)
    expect(skipReasonEntries(null)).toEqual([])
  })

  it('禁用品类的文本就是服务端原因（前端不硬编码会变假的说明）', () => {
    // 契约 rest §2.12.1：原因由服务端下发，前端不得硬编码品类清单或与事实不符的说明；
    // 旧文案「没有合约语义字段」已被 #843 真机探针推翻，不得复活。
    expect(disabledProductClassText('not imported in this release'))
      .toBe('not imported in this release')
    expect(disabledProductClassText('no matching product class value'))
      .toBe('no matching product class value')
    expect(disabledProductClassText('')).toBe('')
  })

  it('批次状态中文名与谓词（在途 = fetching / committing）', () => {
    expect(batchStatusLabel('fetching')).toBe('取数中')
    expect(batchStatusLabel('committing')).toBe('提交中')
    expect(batchStatusLabel('weird')).toBe('weird')
    expect(isInFlightStatus('fetching')).toBe(true)
    expect(isInFlightStatus('committing')).toBe(true)
    expect(isInFlightStatus('ready')).toBe(false)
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

  it('formatTimestamp 解析 UTC ISO8601 为本地 24 小时制；无法解析时原样返回', () => {
    expect(formatTimestamp('')).toBe('')
    expect(formatTimestamp('not-a-date')).toBe('not-a-date')
    // 24 小时制判据必须用格式正则而不是「非空 / 不等于原串」：后者在 12 小时制下同样成立
    // （hour12:true 会输出「下午4:00:00」）。正则不依赖机器时区。
    expect(formatTimestamp('2026-12-13T08:00:00Z')).toMatch(/^\d{4}\/\d{1,2}\/\d{1,2} \d{1,2}:\d{2}:\d{2}$/)
  })
})

describe('importWizard 失败分类 → 可操作建议（契约 rest §2.12.3）', () => {
  it('凭据 / 连通性问题可重新取数，并指引到凭据页', () => {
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

  it('建议表逐项锁定：每个失败分类的可重试性与凭据指引都是显式设计', () => {
    const expected: Record<string, { retryable: boolean; reconfigurable: boolean }> = {
      invalid_credentials: { retryable: true, reconfigurable: true },
      provider_unreachable: { retryable: true, reconfigurable: true },
      no_data_permission: { retryable: false, reconfigurable: false },
      scope_exceeded: { retryable: true, reconfigurable: false },
      rate_limited: { retryable: true, reconfigurable: false },
      provider_error: { retryable: true, reconfigurable: false },
      internal_error: { retryable: true, reconfigurable: false },
      commit_rolled_back: { retryable: true, reconfigurable: false },
      commit_unconfirmed: { retryable: false, reconfigurable: false },
    }
    for (const [code, flags] of Object.entries(expected)) {
      const advice = importFailureAdvice(code)
      expect({ retryable: advice.retryable, reconfigurable: advice.reconfigurable }, code)
        .toEqual(flags)
    }
    // 未登记 code 的兜底：可重试但不需要改凭据
    expect(importFailureAdvice('mystery').retryable).toBe(true)
    expect(importFailureAdvice('mystery').reconfigurable).toBe(false)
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

  it('创建失败分支的 flag 组合（组件据此决定「检查在途批次」入口与凭据引导）', () => {
    const cases: Array<[string, unknown, boolean, boolean]> = [
      ['timeout', new ApiTimeoutError(10_000), true, false],
      ['network', new TypeError('failed to fetch'), true, false],
      ['403', new ApiError(403, { error: 'admin', code: 'admin_required' }), false, false],
      ['not_configured', new ApiError(409, { error: 'x', code: 'provider_not_configured' }), false, true],
      ['invalid_request', new ApiError(400, { error: 'x', code: 'invalid_import_request' }), false, false],
      ['spawn_failed', new ApiError(502, { error: 'x', code: 'provider_spawn_failed' }), false, false],
      ['staging', new ApiError(503, { error: 'x', code: 'staging_unavailable' }), false, false],
      ['generic', new ApiError(500, { error: 'boom' }), false, false],
    ]
    for (const [name, error, unknownOutcome, providerNotConfigured] of cases) {
      const info = createBatchErrorInfo(error)
      expect(
        { unknownOutcome: info.unknownOutcome, providerNotConfigured: info.providerNotConfigured },
        name,
      ).toEqual({ unknownOutcome, providerNotConfigured })
    }
  })

  it('确定失败不会误标「结果未知」/「凭据未配置」（组件按这两个 flag 分支）', () => {
    const admin = createBatchErrorInfo(new ApiError(403, { error: 'admin required', code: 'admin_required' }))
    expect(admin.unknownOutcome).toBe(false)
    expect(admin.providerNotConfigured).toBe(false)

    const invalid = createBatchErrorInfo(new ApiError(400, {
      error: 'invalid import request',
      code: 'invalid_import_request',
    }))
    expect(invalid.unknownOutcome).toBe(false)
    expect(invalid.providerNotConfigured).toBe(false)

    const notConfigured = createBatchErrorInfo(new ApiError(409, {
      error: 'provider not configured',
      code: 'provider_not_configured',
    }))
    expect(notConfigured.unknownOutcome).toBe(false)
    expect(notConfigured.providerNotConfigured).toBe(true)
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
    expect(timeout.rePreview).toBe(false)

    // 没有 code 的 5xx 也按未确认处理（保守方向：宁可不声称成功），且文案说明是未知形态
    const unknown500 = commitErrorInfo(new ApiError(500, { error: 'boom' }))
    expect(unknown500.kind).toBe('unconfirmed')
    expect(unknown500.hint).toContain('服务端返回未知失败')
    expect(unknown500.rePreview).toBe(false)

    // 非 ApiError / 非超时的兜底：同样保守归入未确认，且不触发自动重拉预览
    const generic = commitErrorInfo('not-an-error')
    expect(generic.kind).toBe('unconfirmed')
    expect(generic.rePreview).toBe(false)
  })

  it('400 无 code（bad request）是确定失败：不得按「结果未确认」诱导核对', () => {
    const badRequest = commitErrorInfo(new ApiError(400, { error: 'bad request' }))
    expect(badRequest.kind).toBe('failed')
    expect(badRequest.rePreview).toBe(false)

    // 未登记 code 的 4xx 同样按确定失败处理（保守方向只对 5xx 用「未确认」）
    const unknown4xx = commitErrorInfo(new ApiError(422, { error: 'weird', code: 'unknown_code' }))
    expect(unknown4xx.kind).toBe('failed')
  })

  it('rePreview 只对「重新拉预览即可恢复」的语义为 true（组件据此决定是否自动刷新预览）', () => {
    const cases: Array<[ApiError, boolean]> = [
      [new ApiError(409, { error: 'stale', code: 'preview_stale' }), true],
      [new ApiError(500, { error: 'rolled back', code: 'commit_rolled_back' }), true],
      [new ApiError(409, { error: 'busy', code: 'batch_busy' }), false],
      [new ApiError(400, { error: 'bad state', code: 'invalid_batch_state' }), false],
      [new ApiError(404, { error: 'missing', code: 'batch_not_found' }), false],
      [new ApiError(503, { error: 'staging', code: 'staging_unavailable' }), false],
      [new ApiError(403, { error: 'admin', code: 'admin_required' }), false],
      [new ApiError(403, { error: 'not owned', code: 'batch_not_owned' }), false],
      [new ApiError(504, { error: 'unconfirmed', code: 'commit_unconfirmed' }), false],
    ]
    for (const [error, expected] of cases) {
      expect(commitErrorInfo(error).rePreview, `${error.status} ${String(error.body?.code)}`)
        .toBe(expected)
    }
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
    // 两种不可用（暂存 / 行情库）文案要能区分，不能都落成同一句
    const marketDown = commitErrorInfo(new ApiError(503, {
      error: 'market db unavailable',
      code: 'store_unavailable',
    }))
    expect(marketDown.text).toBe('行情库不可用')
    expect(busyStore.text).toBe('暂存库不可用')

    const admin = commitErrorInfo(new ApiError(403, { error: 'admin required', code: 'admin_required' }))
    expect(admin.kind).toBe('admin')
  })

  it('403 batch_not_owned：非属主与「不是 admin」分开，不重试、不说成功', () => {
    // 契约 §2.12.4：属主判定先于状态机与版本校验，本次提交未执行、未写库。
    const notOwned = commitErrorInfo(new ApiError(403, {
      error: 'batch not owned',
      code: 'batch_not_owned',
    }))
    expect(notOwned.kind).toBe('not_owned')
    expect(notOwned.text).toBe('该批次属于其他管理员')
    expect(notOwned.hint).toContain('未写库')
    expect(notOwned.hint).toContain('重新开始')
    expect(notOwned.rePreview).toBe(false)
    // 「不是 admin」仍是独立分支（code 判定不能把 admin_required 误吞）。
    expect(commitErrorInfo(new ApiError(403, {
      error: 'admin required',
      code: 'admin_required',
    })).kind).toBe('admin')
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

  it('403 batch_not_owned：取消别人创建的批次给明确文案，不重试', () => {
    const notOwned = cancelErrorInfo(new ApiError(403, {
      error: 'batch not owned',
      code: 'batch_not_owned',
    }))
    expect(notOwned.kind).toBe('not_owned')
    expect(notOwned.text).toBe('该批次属于其他管理员')
    expect(notOwned.hint).toContain('未执行')
    // 「不是 admin」仍是独立分支。
    expect(cancelErrorInfo(new ApiError(403, {
      error: 'admin required',
      code: 'admin_required',
    })).kind).toBe('admin')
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
