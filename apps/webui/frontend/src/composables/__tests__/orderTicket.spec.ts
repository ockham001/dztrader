import { describe, it, expect } from 'vitest'
import { ApiError } from '@/api/client'
import {
  INSTRUMENT_ID_MAX_BYTES,
  MANUAL_STRATEGY_ID,
  ORDER_TICKET_REPORT_TIMEOUT_TEXT,
  STRATEGY_ID_MAX_BYTES,
  VOLUME_MAX,
  closePrefillFromPosition,
  emptyOrderTicketDraft,
  orderTicketAccountAvailability,
  orderTicketActionSummary,
  orderTicketDirectionText,
  orderTicketExchangeFor,
  orderTicketInstrumentCandidates,
  orderTicketPlaceErrorText,
  orderTicketRejectedText,
  orderTicketStrategyCandidates,
  orderTicketStrategyNotice,
  orderTicketValidationError,
  parseTicketPrice,
  parseTicketVolume,
  toPlaceOrderBody,
} from '../orderTicket'
import {
  STRATEGY_ID_UNMATCHED_NOTICE,
  asciiLower,
  isValidStrategyId,
  registeredStrategyIds,
  resolveManualOrderStrategyId,
  strategyIdUnmatchedNotice,
  validateStrategyIdReason,
} from '../strategyIdRule'
import { ACCOUNT_ID_MAX_BYTES } from '../byteLength'
import type { OrderTicketDraft } from '../orderTicket'
import type { TdOrderRow, TdPositionRow } from '@/types/api'
import { nonStrategyConfig, strategyConfig } from '@/test-utils/processConfig'

// 下单板纯函数层（#554）：预填四条规则、字段校验、账户可用性、动作摘要、候选/交易所推断、
// 提交/回报文案。全部断言**输入 → 输出**，不碰组件与网络。
//
// 注：持仓截面展示、价格小数位、平昨提示三组函数已按用户 8080 验收反馈删除（不是遗漏），
// 因此本文件不再有对应 describe。

function position(overrides: Partial<TdPositionRow> = {}): TdPositionRow {
  return {
    account_id: 'acc_a',
    date: '20261201',
    instrument_id: 'rb2701',
    exchange_id: 'SHFE',
    direction: 'Long',
    volume: 2,
    frozen_volume: 0,
    today_volume: 1,
    yd_volume: 1,
    price: 3512.5,
    open_price: 3510.0,
    price_decimals: 1,
    seq: 10,
    ...overrides,
  }
}

function order(overrides: Partial<TdOrderRow> = {}): TdOrderRow {
  const orderId = overrides.order_id ?? 1
  return {
    account_id: 'acc_a',
    date: '20261201',
    order_id: orderId,
    strategy_id: MANUAL_STRATEGY_ID,
    instrument_id: 'rb2701',
    exchange_id: 'SHFE',
    direction: 'Long',
    position_effect: 'Open',
    price_type: 'Limit',
    status: 'NotTraded',
    price: 3000,
    volume: 1,
    volume_traded: 0,
    remark: '',
    time: 32_400,
    avg_price: null,
    price_decimals: 1,
    avg_price_decimals: 1,
    seq: orderId,
    sort_key: `k-${String(orderId).padStart(6, '0')}`,
    ...overrides,
  }
}

function draft(overrides: Partial<OrderTicketDraft> = {}): OrderTicketDraft {
  return {
    ...emptyOrderTicketDraft(),
    account_id: 'acc_a',
    instrument_id: 'rb2701',
    price: '3512.5',
    volume: '2',
    ...overrides,
  }
}

function ready(accountIds: string[] = ['acc_a']): string[] {
  return accountIds
}

describe('closePrefillFromPosition（平仓预填：净持仓正/负/0/锁仓）', () => {
  it('净持仓为正（多仓）→ 卖出平仓、手数 = 绝对值、价格留空', () => {
    const result = closePrefillFromPosition({
      account_id: 'acc_a',
      instrument_id: 'rb2701',
      net_volume: 3,
    })
    expect(result.account_id).toBe('acc_a')
    expect(result.instrument_id).toBe('rb2701')
    expect(result.direction).toBe('Short')
    expect(result.position_effect).toBe('Close')
    expect(result.volume).toBe('3')
    expect(result.price).toBe('')
    expect(result.strategy_id).toBe(MANUAL_STRATEGY_ID)
  })

  it('净持仓为负（空仓）→ 买入平仓、手数 = 绝对值、价格留空', () => {
    const result = closePrefillFromPosition({
      account_id: 'acc_b',
      instrument_id: 'ag2701',
      net_volume: -2,
    })
    expect(result.direction).toBe('Long')
    expect(result.position_effect).toBe('Close')
    expect(result.volume).toBe('2')
    expect(result.price).toBe('')
  })

  it('净持仓为 0（已平仓）→ 退化为新建单：方向买、手数 1、开平开仓、价格留空', () => {
    const result = closePrefillFromPosition({
      account_id: 'acc_a',
      instrument_id: 'rb2701',
      net_volume: 0,
    })
    expect(result.direction).toBe('Long')
    expect(result.position_effect).toBe('Open')
    expect(result.volume).toBe('1')
    expect(result.price).toBe('')
    // 账户与合约仍沿用被双击的行——退化只改方向/手数/开平，不丢上下文
    expect(result.account_id).toBe('acc_a')
    expect(result.instrument_id).toBe('rb2701')
  })

  it('锁仓（多空各 2 手，轧差为 0）→ 同样退化为新建单，不猜平哪一边', () => {
    // 锁仓行在面板上是**一行**（按 (账户, 合约) 分组），净仓 = 2 - 2 = 0
    const result = closePrefillFromPosition({
      account_id: 'acc_a',
      instrument_id: 'rb2701',
      net_volume: 0,
    })
    expect(result.direction).toBe('Long')
    expect(result.position_effect).toBe('Open')
    expect(result.volume).toBe('1')
    expect(result.price).toBe('')
  })
})

describe('parseTicketPrice / parseTicketVolume（提交前解析）', () => {
  it('价格接受十进制正数（首尾空白可去）', () => {
    expect(parseTicketPrice('3512.5')).toBe(3512.5)
    expect(parseTicketPrice(' 3000 ')).toBe(3000)
    expect(parseTicketPrice('0.5')).toBe(0.5)
  })

  it('价格拒绝空串、指数、负号、前导点、尾随点、非数字', () => {
    for (const raw of ['', '   ', '1e3', '.5', '1.', '-1', '0', 'abc', '1,5', 'NaN', 'Infinity']) {
      expect(parseTicketPrice(raw), `raw=${JSON.stringify(raw)}`).toBeNull()
    }
  })

  it('手数接受正整数（前导零可）', () => {
    expect(parseTicketVolume('1')).toBe(1)
    expect(parseTicketVolume('01')).toBe(1)
    expect(parseTicketVolume(' 3 ')).toBe(3)
  })

  it(`手数拒绝空串、0、负数、小数、指数、非数字、超过 DzVolume 上限（${VOLUME_MAX}）`, () => {
    for (const raw of ['', ' ', '0', '-1', '1.5', '1e3', 'abc', String(VOLUME_MAX + 1)]) {
      expect(parseTicketVolume(raw), `raw=${JSON.stringify(raw)}`).toBeNull()
    }
    expect(parseTicketVolume(String(VOLUME_MAX))).toBe(VOLUME_MAX)
  })
})

describe('orderTicketValidationError（字段校验）', () => {
  it('完整合法的草稿 → 空串（可提交）', () => {
    expect(orderTicketValidationError(draft(), ready())).toBe('')
  })

  it('账户为空 → 提示选择账户', () => {
    expect(orderTicketValidationError(draft({ account_id: '' }), ready()))
      .toBe('请选择交易账户')
    expect(orderTicketValidationError(draft({ account_id: '   ' }), ready()))
      .toBe('请选择交易账户')
  })

  it('账户不在就绪集合（下拉里的禁用项 / 预填后账户离线）→ 不可提交', () => {
    expect(orderTicketValidationError(draft({ account_id: 'acc_offline' }), ready(['acc_a'])))
      .toBe('所选交易账户当前不可下单，请重新选择')
  })

  it('合约为空 → 提示填写合约代码', () => {
    expect(orderTicketValidationError(draft({ instrument_id: '  ' }), ready()))
      .toBe('请填写合约代码')
  })

  it(`合约超过 ${INSTRUMENT_ID_MAX_BYTES} 字节 → 不可提交`, () => {
    const tooLong = 'x'.repeat(INSTRUMENT_ID_MAX_BYTES + 1)
    expect(orderTicketValidationError(draft({ instrument_id: tooLong }), ready()))
      .toContain('合约代码不能超过')
    // 边界值本身合法
    expect(orderTicketValidationError(
      draft({ instrument_id: 'x'.repeat(INSTRUMENT_ID_MAX_BYTES) }), ready())).toBe('')
  })

  it('账户 ID 按字节计（中文 3 字节/字）', () => {
    const tooLong = '中'.repeat(Math.ceil(ACCOUNT_ID_MAX_BYTES / 3))
    expect(orderTicketValidationError(draft({ account_id: tooLong }), [tooLong]))
      .toContain('账户 ID 不能超过')
  })

  it('价格为空 → 不可提交', () => {
    expect(orderTicketValidationError(draft({ price: '  ' }), ready()))
      .toBe('请填写委托价格')
  })

  it('价格非法（非数字 / 0 / 负）→ 不可提交且原因可读', () => {
    for (const raw of ['abc', '0', '-1', '1e3']) {
      expect(orderTicketValidationError(draft({ price: raw }), ready()))
        .toBe('委托价格格式不正确：请输入大于 0 的十进制数字')
    }
  })

  it('手数为空 → 不可提交', () => {
    expect(orderTicketValidationError(draft({ volume: '' }), ready()))
      .toBe('请填写手数')
  })

  it('手数非正整数 → 不可提交', () => {
    expect(orderTicketValidationError(draft({ volume: '1.5' }), ready()))
      .toBe('手数必须是正整数')
    expect(orderTicketValidationError(draft({ volume: '0' }), ready()))
      .toBe('手数必须是正整数')
    expect(orderTicketValidationError(draft({ volume: '-2' }), ready()))
      .toBe('手数必须是正整数')
  })

  it('手数超上限 → 不可提交', () => {
    expect(orderTicketValidationError(draft({ volume: String(VOLUME_MAX + 1) }), ready()))
      .toBe(`手数不能超过 ${VOLUME_MAX}`)
  })

  it(`策略ID 按字节计，超过 ${STRATEGY_ID_MAX_BYTES} 字节 → 不可提交（给出上限与当前字节数）`, () => {
    const tooLong = 'x'.repeat(STRATEGY_ID_MAX_BYTES + 1)
    expect(orderTicketValidationError(draft({ strategy_id: tooLong }), ready()))
      .toBe(`策略ID 不能超过 ${STRATEGY_ID_MAX_BYTES} 字节（当前 ${STRATEGY_ID_MAX_BYTES + 1}）`)
    expect(orderTicketValidationError(
      draft({ strategy_id: 'x'.repeat(STRATEGY_ID_MAX_BYTES) }), ready())).toBe('')
  })

  it('空策略 ID 合法（下单板提交时归一为 /manual）', () => {
    expect(orderTicketValidationError(draft({ strategy_id: '' }), ready())).toBe('')
    expect(orderTicketValidationError(draft({ strategy_id: '   ' }), ready())).toBe('')
  })

  it('保留值：/manual 合法；/external、/sync、/MANUAL、/foo、/manual/x 均非法且原因可读', () => {
    expect(orderTicketValidationError(draft({ strategy_id: '/manual' }), ready())).toBe('')
    for (const raw of ['/external', '/sync', '/MANUAL', '/foo', '/manual/x']) {
      const reason = orderTicketValidationError(draft({ strategy_id: raw }), ready())
      expect(reason, `raw=${JSON.stringify(raw)}`).toContain('策略ID')
      expect(reason, `raw=${JSON.stringify(raw)}`).toContain('/manual')
    }
  })

  it('非法字符（空格 / 路径分隔符 / @ / 中文）→ 不可提交且原因可读', () => {
    for (const raw of ['bad name', 'bad/path', 'bad\\path', '@', '中文']) {
      const reason = orderTicketValidationError(draft({ strategy_id: raw }), ready())
      expect(reason, `raw=${JSON.stringify(raw)}`).toContain('策略ID')
      expect(reason, `raw=${JSON.stringify(raw)}`).toContain('非法字符')
    }
  })

  it('分段规则：. / .. / .foo / foo. / a..b / -foo / foo_ / a._b 均非法', () => {
    for (const raw of ['.', '..', '.foo', 'foo.', 'a..b', '-foo', 'foo_', 'a._b']) {
      const reason = orderTicketValidationError(draft({ strategy_id: raw }), ready())
      expect(reason, `raw=${JSON.stringify(raw)}`).toContain('策略ID')
      expect(reason, `raw=${JSON.stringify(raw)}`).toContain('分段')
    }
  })

  it('首段 Windows 设备名非法（con / CON.x / com1 / lpt9.x），普通名字合法', () => {
    for (const raw of ['con', 'CON.x', 'com1', 'lpt9.x', 'AUX', 'PRN']) {
      const reason = orderTicketValidationError(draft({ strategy_id: raw }), ready())
      expect(reason, `raw=${JSON.stringify(raw)}`).toContain('策略ID')
      expect(reason, `raw=${JSON.stringify(raw)}`).toContain('Windows 设备名')
    }
    for (const raw of ['console', 'com0', 'com10', 'stg.con', 'xxx.con']) {
      expect(orderTicketValidationError(draft({ strategy_id: raw }), ready()),
        `raw=${JSON.stringify(raw)}`).toBe('')
    }
  })

  it('系统保留进程名 / 前缀非法；stg.foo、dzweb2 等普通 ID 合法', () => {
    for (const raw of ['dzweb', 'DZWEB', 'dztraderd', 'dzmd_x', 'dztd_x']) {
      const reason = orderTicketValidationError(draft({ strategy_id: raw }), ready())
      expect(reason, `raw=${JSON.stringify(raw)}`).toContain('策略ID')
      expect(reason, `raw=${JSON.stringify(raw)}`).toContain('保留进程名')
    }
    for (const raw of ['stg.foo', 'stg.demo-2', 'dzweb2', 'ghost_1']) {
      expect(orderTicketValidationError(draft({ strategy_id: raw }), ready()),
        `raw=${JSON.stringify(raw)}`).toBe('')
    }
  })
})

describe('orderTicketActionSummary（提交按钮的动作摘要）', () => {
  it('方向 + 开平 + 手数', () => {
    expect(orderTicketActionSummary(draft({ direction: 'Long', position_effect: 'Open', volume: '3' })))
      .toBe('买入开仓 3 手')
    expect(orderTicketActionSummary(draft({ direction: 'Short', position_effect: 'Close', volume: '2' })))
      .toBe('卖出平仓 2 手')
    expect(orderTicketActionSummary(draft({ position_effect: 'CloseToday', volume: '1' })))
      .toBe('买入平今 1 手')
    expect(orderTicketActionSummary(draft({ position_effect: 'CloseYesterday', volume: '4' })))
      .toBe('买入平昨 4 手')
  })

  it('手数未填/非法时如实说明缺的是手数（不是静默显示 0）', () => {
    expect(orderTicketActionSummary(draft({ volume: '' }))).toBe('买入开仓（手数待填）')
    expect(orderTicketActionSummary(draft({ volume: '1.5' }))).toBe('买入开仓（手数待填）')
    expect(orderTicketActionSummary(draft({ volume: '0' }))).toBe('买入开仓（手数待填）')
  })

  it('方向词是动作短语（买入/卖出），与表格列标签（买/卖）区分', () => {
    expect(orderTicketDirectionText('Long')).toBe('买入')
    expect(orderTicketDirectionText('Short')).toBe('卖出')
  })
})

describe('toPlaceOrderBody（草稿 → 契约请求体）', () => {
  it('去空白并解析 number；策略标识缺省回落 /manual', () => {
    const body = toPlaceOrderBody(draft({
      account_id: ' acc_a ',
      instrument_id: ' rb2701 ',
      price: ' 3512.5 ',
      volume: ' 3 ',
      strategy_id: '   ',
    }))
    expect(body).toEqual({
      account_id: 'acc_a',
      instrument_id: 'rb2701',
      direction: 'Long',
      position_effect: 'Open',
      price: 3512.5,
      volume: 3,
      strategy_id: MANUAL_STRATEGY_ID,
    })
  })

  it('自定义策略标识原样提交（含不存在的策略 ID）', () => {
    const body = toPlaceOrderBody(draft({ strategy_id: 'stg_demo' }))
    expect(body.strategy_id).toBe('stg_demo')
    expect(toPlaceOrderBody(draft({ strategy_id: 'not-exist-strategy' })).strategy_id)
      .toBe('not-exist-strategy')
  })

  it('已注册大小写变体 → 注册表规范 ID；未注册合法值原样；/manual 不变', () => {
    expect(toPlaceOrderBody(draft({ strategy_id: 'Demo_0' }), ['demo_0']).strategy_id)
      .toBe('demo_0')
    expect(toPlaceOrderBody(draft({ strategy_id: 'DEMO_0' }), ['demo_0']).strategy_id)
      .toBe('demo_0')
    expect(toPlaceOrderBody(draft({ strategy_id: '  Demo_0  ' }), ['demo_0']).strategy_id)
      .toBe('demo_0')
    expect(toPlaceOrderBody(draft({ strategy_id: 'Other_Stg' }), ['other_stg', 'demo_0']).strategy_id)
      .toBe('other_stg')
    // 未注册的合法 ID 允许原样归属
    expect(toPlaceOrderBody(draft({ strategy_id: 'Ghost_1' }), ['demo_0']).strategy_id)
      .toBe('Ghost_1')
    // 保留值不做大小写规范化
    expect(toPlaceOrderBody(draft({ strategy_id: '/manual' }), ['demo_0']).strategy_id)
      .toBe('/manual')
  })

  it('省略已注册集合参数时未命中一律原样（向后兼容）', () => {
    expect(toPlaceOrderBody(draft({ strategy_id: 'Demo_0' })).strategy_id).toBe('Demo_0')
    expect(toPlaceOrderBody(draft({ strategy_id: '' })).strategy_id).toBe('/manual')
  })

  it('非法价格 / 手数抛异常，不静默提交 0（那等于凭空造一笔废单）', () => {
    expect(() => toPlaceOrderBody(draft({ price: 'abc' }))).toThrow()
    expect(() => toPlaceOrderBody(draft({ volume: '0' }))).toThrow()
  })
})

describe('strategyIdRule（策略 ID 命名规则前端镜像，ADR 0100）', () => {
  it('asciiLower 只折叠 ASCII A–Z，不折叠非 ASCII', () => {
    expect(asciiLower('A_1')).toBe('a_1')
    expect(asciiLower('A')).toBe('a')
    expect(asciiLower('Demo_0')).toBe('demo_0')
    expect(asciiLower('DZMD_X')).toBe('dzmd_x')
    expect(asciiLower('ÄÖÜ')).toBe('ÄÖÜ')
    expect(asciiLower('İ')).toBe('İ')
    expect(asciiLower('中文')).toBe('中文')
  })

  it('validateStrategyIdReason：空串与 /manual 合法；非法命名 / 保留值 / 超长返回含「策略ID」的原因', () => {
    expect(validateStrategyIdReason('')).toBe('')
    expect(validateStrategyIdReason('   ')).toBe('')
    expect(validateStrategyIdReason('/manual')).toBe('')
    const invalid = [
      '/external', '/sync', '/MANUAL', '/foo', '/manual/x',
      'bad name', 'bad/path', 'bad\\path', '@', '中文',
      '.', '..', '.foo', 'foo.', 'a..b', '-foo', 'foo_', 'a._b',
      'con', 'CON.x', 'com1', 'lpt9.x', 'AUX', 'PRN',
      'dzweb', 'DZWEB', 'dztraderd', 'dzmd_x', 'dztd_x',
    ]
    for (const raw of invalid) {
      const reason = validateStrategyIdReason(raw)
      expect(reason, `raw=${JSON.stringify(raw)}`).not.toBe('')
      expect(reason, `raw=${JSON.stringify(raw)}`).toContain('策略ID')
    }
    const valid = [
      'stg.foo', 'stg.demo-2', 'console', 'com0', 'com10',
      'stg.con', 'xxx.con', 'dzweb2', 'x'.repeat(STRATEGY_ID_MAX_BYTES),
    ]
    for (const raw of valid) {
      expect(validateStrategyIdReason(raw), `raw=${JSON.stringify(raw)}`).toBe('')
    }
    expect(validateStrategyIdReason('x'.repeat(STRATEGY_ID_MAX_BYTES + 1)))
      .toBe(`策略ID 不能超过 ${STRATEGY_ID_MAX_BYTES} 字节（当前 ${STRATEGY_ID_MAX_BYTES + 1}）`)
  })

  it('isValidStrategyId：命名规则自身判空非法；/manual 合法，其余 / 开头非法', () => {
    expect(isValidStrategyId('')).toBe(false)
    expect(isValidStrategyId('   ')).toBe(false)
    expect(isValidStrategyId('/manual')).toBe(true)
    expect(isValidStrategyId('/external')).toBe(false)
    expect(isValidStrategyId('stg.foo')).toBe(true)
    expect(isValidStrategyId('con')).toBe(false)
    expect(isValidStrategyId('x'.repeat(STRATEGY_ID_MAX_BYTES + 1))).toBe(false)
  })

  it('resolveManualOrderStrategyId：空值 → /manual；注册表大小写命中 → 规范 ID；未命中 / 多命中 / 非法 → 原样', () => {
    expect(resolveManualOrderStrategyId('', ['demo_0'])).toBe('/manual')
    expect(resolveManualOrderStrategyId('   ', ['demo_0'])).toBe('/manual')
    expect(resolveManualOrderStrategyId('/manual', ['demo_0'])).toBe('/manual')
    expect(resolveManualOrderStrategyId('Demo_0', ['demo_0'])).toBe('demo_0')
    expect(resolveManualOrderStrategyId('DEMO_0', ['demo_0'])).toBe('demo_0')
    expect(resolveManualOrderStrategyId('  Demo_0  ', ['demo_0'])).toBe('demo_0')
    expect(resolveManualOrderStrategyId('Other_Stg', ['other_stg', 'demo_0'])).toBe('other_stg')
    expect(resolveManualOrderStrategyId('Ghost_1', ['demo_0'])).toBe('Ghost_1')
    // 多命中（正常注册表不会出现）→ 原值
    expect(resolveManualOrderStrategyId('Demo_0', ['demo_0', 'DEMO_0'])).toBe('Demo_0')
    // 非法值不得因大小写命中被放行
    expect(resolveManualOrderStrategyId('Demo 0', ['demo_0'])).toBe('Demo 0')
  })

  it('strategyIdUnmatchedNotice：仅非空、合法、非保留且未命中时返回精确提示', () => {
    expect(strategyIdUnmatchedNotice('Ghost_1', ['demo_0'])).toBe('未匹配到已注册策略，将按原样归属')
    expect(STRATEGY_ID_UNMATCHED_NOTICE).toBe('未匹配到已注册策略，将按原样归属')
    expect(strategyIdUnmatchedNotice('  Ghost_1  ', [])).toBe(STRATEGY_ID_UNMATCHED_NOTICE)
    expect(strategyIdUnmatchedNotice('Demo_0', ['demo_0'])).toBe('')
    expect(strategyIdUnmatchedNotice('/manual', ['demo_0'])).toBe('')
    expect(strategyIdUnmatchedNotice('', ['demo_0'])).toBe('')
    expect(strategyIdUnmatchedNotice('   ', ['demo_0'])).toBe('')
    expect(strategyIdUnmatchedNotice('/external', ['demo_0'])).toBe('')
    expect(strategyIdUnmatchedNotice('bad name', ['demo_0'])).toBe('')
  })
})

describe('registeredStrategyIds（全部已注册策略，不限运行态）', () => {
  it('只取 category == strategy 的全部条目键名（含未运行；判据与后端 is_strategy_process_config 同源，不要求完整形状）', () => {
    const ids = registeredStrategyIds({
      stg_stopped: strategyConfig(),
      demo_0: strategyConfig(),
      stg_running: strategyConfig({ enabled: true }),
      half: { category: 'strategy' },
      dztd_ctp: nonStrategyConfig({ display_name: 'CTP 交易接口' }),
      dztraderd: nonStrategyConfig(),
      malformed: { category: 'other' },
    })
    expect(ids).toEqual(['demo_0', 'half', 'stg_running', 'stg_stopped'])
  })

  it('空镜像 → 空数组', () => {
    expect(registeredStrategyIds({})).toEqual([])
  })
})

describe('orderTicketStrategyNotice（策略 ID 即时提示）', () => {
  it('合法但未匹配已注册策略 → 精确提示文本', () => {
    expect(orderTicketStrategyNotice(draft({ strategy_id: 'Ghost_1' }), ['demo_0']))
      .toBe('未匹配到已注册策略，将按原样归属')
    expect(orderTicketStrategyNotice('  Ghost_1  ', [])).toBe('未匹配到已注册策略，将按原样归属')
  })

  it('已匹配（含大小写变体）、/manual、空串、非法值 → 空串（非法值由校验行提示）', () => {
    expect(orderTicketStrategyNotice(draft({ strategy_id: 'Demo_0' }), ['demo_0'])).toBe('')
    expect(orderTicketStrategyNotice(draft({ strategy_id: '/manual' }), ['demo_0'])).toBe('')
    expect(orderTicketStrategyNotice(draft({ strategy_id: '' }), ['demo_0'])).toBe('')
    expect(orderTicketStrategyNotice(draft({ strategy_id: '   ' }), ['demo_0'])).toBe('')
    expect(orderTicketStrategyNotice(draft({ strategy_id: '/external' }), ['demo_0'])).toBe('')
    expect(orderTicketStrategyNotice(draft({ strategy_id: 'bad name' }), ['demo_0'])).toBe('')
  })
})

describe('orderTicketAccountAvailability（账户下拉：可选 / 禁用 + 原因）', () => {
  const readyProgress = { min: 0, max: 10, current: 10 }

  function row(overrides: Partial<Parameters<typeof orderTicketAccountAvailability>[0]> = {}) {
    return {
      account_id: 'acc_a',
      gatewayRunning: true,
      enabled: true,
      isFailed: false,
      progress: readyProgress,
      status: { state: 'Ready' },
      ...overrides,
    }
  }

  it('会话就绪 → 可下单', () => {
    expect(orderTicketAccountAvailability(row())).toEqual({ usable: true, reason: '' })
  })

  it('网关未运行 → 原因「交易网关未运行」（先于账户停用等下游原因）', () => {
    expect(orderTicketAccountAvailability(row({ gatewayRunning: false, enabled: false })))
      .toEqual({ usable: false, reason: '交易网关未运行' })
  })

  it('账户停用 → 原因「账户已停用」', () => {
    expect(orderTicketAccountAvailability(row({ enabled: false })))
      .toEqual({ usable: false, reason: '账户已停用' })
  })

  it('未登录 → 原因「未登录」', () => {
    expect(orderTicketAccountAvailability(row({ progress: { min: 0, max: 10, current: 0 } })))
      .toEqual({ usable: false, reason: '未登录' })
  })

  it('登录中 → 原因「登录中」', () => {
    expect(orderTicketAccountAvailability(row({ progress: { min: 0, max: 10, current: 5 } })))
      .toEqual({ usable: false, reason: '登录中' })
  })

  it('登录失败 → 原因「登录失败」', () => {
    expect(orderTicketAccountAvailability(row({
      progress: { min: 0, max: 10, current: 5 },
      isFailed: true,
    }))).toEqual({ usable: false, reason: '登录失败' })
  })

  it('进度镜像未到达时用细状态兜底（契约 td-status）', () => {
    expect(orderTicketAccountAvailability(row({ progress: null, status: { state: 'Ready' } })))
      .toEqual({ usable: true, reason: '' })
    expect(orderTicketAccountAvailability(row({ progress: null, status: { state: 'Idle' } })))
      .toEqual({ usable: false, reason: '未登录' })
    expect(orderTicketAccountAvailability(row({ progress: null, status: null })))
      .toEqual({ usable: false, reason: '未登录' })
  })
})

describe('orderTicketInstrumentCandidates / orderTicketExchangeFor（候选与交易所推断）', () => {
  it('合约候选 = 持仓 ∪ 委托，去重排序，跳过空合约', () => {
    const candidates = orderTicketInstrumentCandidates(
      [position({ instrument_id: 'rb2701' }), position({ instrument_id: 'ag2701' })],
      [order({ instrument_id: 'rb2701' }), order({ instrument_id: 'cu2701' }), order({ instrument_id: '' })],
    )
    expect(candidates).toEqual(['ag2701', 'cu2701', 'rb2701'])
  })

  it('交易所：持仓行优先、委托行兜底；未知合约 → null（显示占位，不猜）', () => {
    expect(orderTicketExchangeFor('rb2701', [position({ exchange_id: 'SHFE' })], []))
      .toBe('SHFE')
    expect(orderTicketExchangeFor('cu2701', [], [order({ instrument_id: 'cu2701', exchange_id: 'INE' })]))
      .toBe('INE')
    expect(orderTicketExchangeFor('none', [], [])).toBeNull()
    // 空合约直接 null，不去匹配一个空键
    expect(orderTicketExchangeFor('  ', [position()], [order()])).toBeNull()
  })
})

describe('orderTicketStrategyCandidates（运行中策略候选）', () => {
  it('只取「运行中 + process_config category == strategy」条目，按名字排序', () => {
    const candidates = orderTicketStrategyCandidates(
      {
        stg_demo: { name: 'stg_demo', state: 'Running' },
        stg_alpha: { name: 'stg_alpha', state: 'Running' },
        stg_stopped: { name: 'stg_stopped', state: 'Stopped' },
        alpha: { name: 'alpha', state: 'Running' },
        dztraderd: { name: 'dztraderd', state: 'Running' },
        dztd_ctp: { name: 'dztd_ctp', state: 'Running' },
        dzmd_ctp: { name: 'dzmd_ctp', state: 'Running' },
      },
      {
        stg_demo: strategyConfig(),
        stg_alpha: strategyConfig(),
        stg_stopped: strategyConfig(),
        alpha: strategyConfig(),
        dztraderd: nonStrategyConfig(),
        dztd_ctp: nonStrategyConfig({ display_name: 'CTP 交易接口' }),
        dzmd_ctp: nonStrategyConfig(),
      },
    )
    expect(candidates).toEqual(['alpha', 'stg_alpha', 'stg_demo'])
  })

  it('缺少 config / category 的运行中进程不入选（不按进程名前缀猜策略）', () => {
    const candidates = orderTicketStrategyCandidates(
      {
        stg_demo: { name: 'stg_demo', state: 'Running' },
        stg_noconfig: { name: 'stg_noconfig', state: 'Running' },
        other: { name: 'other', state: 'Running' },
      },
      {
        // 合法非策略配置（不含 category）不入选
        stg_demo: nonStrategyConfig({ display_name: 'demo' }),
        // 刻意构造非契约 category 值，验证防御性过滤
        other: { category: 'other' },
      },
    )
    expect(candidates).toEqual([])
  })

  it('没有运行中策略 → 空数组（下拉不列任何候选）', () => {
    expect(orderTicketStrategyCandidates({}, {})).toEqual([])
  })
})

describe('回报与失败文案（契约 webui-ws §5 第 17 条）', () => {
  it('拒单回报 → 显示柜台/网关给出的 remark 原因（不标注拒单来源）', () => {
    expect(orderTicketRejectedText(order({ status: 'Rejected', remark: '平今仓位不足' })))
      .toBe('委托被拒：平今仓位不足')
    expect(orderTicketRejectedText(order({ status: 'Rejected', remark: '' })))
      .toBe('委托被拒：柜台未给出原因')
  })

  it('非拒单回报 → 空串（不打扰：等待态退出，委托列表是权威）', () => {
    for (const status of ['Submitting', 'NotTraded', 'PartTraded', 'AllTraded', 'Cancelled'] as const) {
      expect(orderTicketRejectedText(order({ status }))).toBe('')
    }
  })

  it('超时文案不得说成失败（请求已写入事件通道，柜台结果可能只是晚到）', () => {
    expect(ORDER_TICKET_REPORT_TIMEOUT_TEXT).toBe('委托回报未到，稍后在委托列表确认')
    expect(ORDER_TICKET_REPORT_TIMEOUT_TEXT).not.toContain('失败')
  })
})

describe('orderTicketPlaceErrorText（提交失败的可读原因）', () => {
  it('按契约登记的 code 分支（不解析 error 文本）', () => {
    expect(orderTicketPlaceErrorText(new ApiError(403, { error: 'admin required', code: 'admin_required' })))
      .toBe('需要管理员权限才能下单')
    expect(orderTicketPlaceErrorText(new ApiError(404, { error: 'account not found', code: 'account_not_found' })))
      .toBe('交易账户不存在（可能已被删除）')
    expect(orderTicketPlaceErrorText(new ApiError(409, { error: 'td gateway not running', code: 'gateway_not_running' })))
      .toBe('交易网关未运行')
    expect(orderTicketPlaceErrorText(new ApiError(409, { error: 'account offline', code: 'account_offline' })))
      .toBe('交易账户未就绪（未登录或离线）')
    // 强制改密门禁也是 403：不按 code 单列会被误说成「需要管理员权限」
    expect(orderTicketPlaceErrorText(new ApiError(403, { error: 'password change required', code: 'password_change_required' })))
      .toBe('需要先完成强制修改密码')
  })

  it('invalid_strategy_id（400 预检拒绝）按 code 单列，不落入通用 400 文案', () => {
    expect(orderTicketPlaceErrorText(
      new ApiError(400, { error: 'invalid strategy id', code: 'invalid_strategy_id' }),
    )).toBe('策略ID 非法，请检查后重新提交')
    // 不带 code 的 400 仍是请求无法解释
    expect(orderTicketPlaceErrorText(new ApiError(400, { error: 'bad request' })))
      .toBe('请求参数不合法（已阻止，请检查表单）')
  })

  it('不带 code 的基础设施失败按 HTTP 状态给出可读原因', () => {
    expect(orderTicketPlaceErrorText(new ApiError(400, { error: 'bad request' })))
      .toBe('请求参数不合法（已阻止，请检查表单）')
    expect(orderTicketPlaceErrorText(new ApiError(503, { error: 'shm writer not available' })))
      .toBe('交易通道不可用（服务未能写入事件通道）')
    expect(orderTicketPlaceErrorText(new ApiError(500, { error: 'boom' })))
      .toBe('提交失败（HTTP 500）')
  })

  it('网络错误（非 ApiError）给出连接类原因', () => {
    expect(orderTicketPlaceErrorText(new TypeError('Failed to fetch')))
      .toBe('提交失败：无法连接服务')
    expect(orderTicketPlaceErrorText(undefined)).toBe('提交失败：无法连接服务')
  })
})
