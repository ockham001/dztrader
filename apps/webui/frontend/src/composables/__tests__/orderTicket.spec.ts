import { describe, it, expect } from 'vitest'
import { ApiError } from '@/api/client'
import {
  CLOSE_EQUALS_CLOSE_YESTERDAY_EXCHANGES,
  INSTRUMENT_ID_MAX_BYTES,
  MANUAL_STRATEGY_ID,
  ORDER_TICKET_REPORT_TIMEOUT_TEXT,
  STRATEGY_ID_MAX_BYTES,
  VOLUME_MAX,
  closePrefillFromPosition,
  emptyOrderTicketDraft,
  orderTicketAccountAvailability,
  orderTicketActionSummary,
  orderTicketInstrumentCandidates,
  orderTicketPlaceErrorText,
  orderTicketPositionView,
  orderTicketPriceDecimals,
  orderTicketReportText,
  orderTicketSnapshotLabel,
  orderTicketStrategyCandidates,
  orderTicketSubmittedText,
  orderTicketValidationError,
  parseTicketPrice,
  parseTicketVolume,
  shouldWarnCloseEqualsCloseYesterday,
  toPlaceOrderBody,
} from '../orderTicket'
import { ACCOUNT_ID_MAX_BYTES } from '../byteLength'
import type { OrderTicketDraft } from '../orderTicket'
import type { TdOrderRow, TdPositionRow } from '@/types/api'

// 下单板纯函数层（#554）：预填四条规则、字段校验、账户可用性、动作摘要、交易所提示、
// 候选来源、提交/回报文案。全部断言**输入 → 输出**，不碰组件与网络。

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

  it('账户不在就绪集合（预填后账户离线/停用）→ 不可提交', () => {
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

  it(`策略标识按字节计，超过 ${STRATEGY_ID_MAX_BYTES} 字节 → 不可提交`, () => {
    const tooLong = 'x'.repeat(STRATEGY_ID_MAX_BYTES + 1)
    expect(orderTicketValidationError(draft({ strategy_id: tooLong }), ready()))
      .toContain('策略标识不能超过')
    expect(orderTicketValidationError(
      draft({ strategy_id: 'x'.repeat(STRATEGY_ID_MAX_BYTES) }), ready())).toBe('')
  })

  it('空策略标识合法（服务端回落 /manual）', () => {
    expect(orderTicketValidationError(draft({ strategy_id: '' }), ready())).toBe('')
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

  it('自定义策略标识原样提交（含不存在的策略名）', () => {
    const body = toPlaceOrderBody(draft({ strategy_id: 'stg_demo' }))
    expect(body.strategy_id).toBe('stg_demo')
    expect(toPlaceOrderBody(draft({ strategy_id: 'not-exist-strategy' })).strategy_id)
      .toBe('not-exist-strategy')
  })

  it('非法价格 / 手数抛异常，不静默提交 0（那等于凭空造一笔废单）', () => {
    expect(() => toPlaceOrderBody(draft({ price: 'abc' }))).toThrow()
    expect(() => toPlaceOrderBody(draft({ volume: '0' }))).toThrow()
  })
})

describe('orderTicketAccountAvailability（账户下拉：Ready 才可用 + 原因）', () => {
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

describe('orderTicketPositionView（(账户, 合约) 持仓截面）', () => {
  it('快照内没有该组合 → null（= 无持仓，不是数据不可用）', () => {
    expect(orderTicketPositionView([], 'acc_a', 'rb2701')).toBeNull()
    expect(orderTicketPositionView([position()], 'acc_b', 'rb2701')).toBeNull()
    expect(orderTicketPositionView([position()], 'acc_a', 'ag2701')).toBeNull()
  })

  it('账户或合约未选（空串/空白）→ null（不把"未选"当成某个空键的持仓）', () => {
    expect(orderTicketPositionView([position()], '', 'rb2701')).toBeNull()
    expect(orderTicketPositionView([position()], 'acc_a', '  ')).toBeNull()
  })

  it('只持多仓 → 多方明细 + 今仓合计 + 交易所', () => {
    const view = orderTicketPositionView([position()], 'acc_a', 'rb2701')
    expect(view).not.toBeNull()
    expect(view!.exchange_id).toBe('SHFE')
    expect(view!.today_volume).toBe(1)
    expect(view!.long).toEqual({
      volume: 2,
      today_volume: 1,
      yd_volume: 1,
      frozen_volume: 0,
      price: 3512.5,
      price_decimals: 1,
    })
    expect(view!.short).toBeNull()
  })

  it('多空双持（锁仓）→ 两条明细各自呈现，今仓为两侧合计', () => {
    const view = orderTicketPositionView([
      position({ direction: 'Long', volume: 2, today_volume: 1, yd_volume: 1, seq: 10 }),
      position({ direction: 'Short', volume: 3, today_volume: 2, yd_volume: 1, seq: 11 }),
    ], 'acc_a', 'rb2701')
    expect(view!.long?.volume).toBe(2)
    expect(view!.short?.volume).toBe(3)
    expect(view!.today_volume).toBe(3)
  })

  it('同方向重复行取 seq 较大者（与持仓合并规则同口径）', () => {
    const view = orderTicketPositionView([
      position({ volume: 2, seq: 5 }),
      position({ volume: 7, seq: 9 }),
    ], 'acc_a', 'rb2701')
    expect(view!.long?.volume).toBe(7)
  })

  it('Net / Unknown 方向行不计入今仓合计（未知值不得映射到多/空）', () => {
    const view = orderTicketPositionView([
      position({ direction: 'Long', today_volume: 1 }),
      position({ direction: 'Net', today_volume: 5, seq: 11 }),
      position({ direction: 'Unknown', today_volume: 3, seq: 12 }),
    ], 'acc_a', 'rb2701')
    expect(view!.today_volume).toBe(1)
    expect(view!.long?.today_volume).toBe(1)
    expect(view!.short).toBeNull()
  })

  it('只按 (账户, 合约) 过滤，别的账户/合约的行不混入', () => {
    const view = orderTicketPositionView([
      position({ account_id: 'acc_b', volume: 9 }),
      position({ instrument_id: 'ag2701', volume: 8 }),
      position({ volume: 2 }),
    ], 'acc_a', 'rb2701')
    expect(view!.long?.volume).toBe(2)
  })
})

describe('shouldWarnCloseEqualsCloseYesterday（上期所/能源中心 + 今仓 > 0）', () => {
  const base = {
    exchange_id: 'SHFE',
    today_volume: 1,
    long: null,
    short: null,
  }

  it('上期所/能源中心 + 今仓 > 0 → 显示说明', () => {
    expect(CLOSE_EQUALS_CLOSE_YESTERDAY_EXCHANGES).toEqual(['SHFE', 'INE'])
    expect(shouldWarnCloseEqualsCloseYesterday(base)).toBe(true)
    expect(shouldWarnCloseEqualsCloseYesterday({ ...base, exchange_id: 'INE' })).toBe(true)
  })

  it('其他交易所不显示（那里的「平仓」在 CTP 语义下即可平今）', () => {
    expect(shouldWarnCloseEqualsCloseYesterday({ ...base, exchange_id: 'CZCE' })).toBe(false)
    expect(shouldWarnCloseEqualsCloseYesterday({ ...base, exchange_id: 'DCE' })).toBe(false)
  })

  it('今仓为 0 或没有持仓快照 → 不显示', () => {
    expect(shouldWarnCloseEqualsCloseYesterday({ ...base, today_volume: 0 })).toBe(false)
    expect(shouldWarnCloseEqualsCloseYesterday(null)).toBe(false)
  })
})

describe('orderTicketPriceDecimals / orderTicketInstrumentCandidates（候选与精度参考）', () => {
  it('小数位：持仓行优先，委托行兜底，都没有 → null（不猜）', () => {
    expect(orderTicketPriceDecimals('rb2701', [position({ price_decimals: 0 })], [])).toBe(0)
    expect(orderTicketPriceDecimals('ag2701', [], [order({ instrument_id: 'ag2701', price_decimals: 3 })]))
      .toBe(3)
    expect(orderTicketPriceDecimals('none', [], [])).toBeNull()
  })

  it('合约候选 = 持仓 ∪ 委托，去重排序，跳过空合约', () => {
    const candidates = orderTicketInstrumentCandidates(
      [position({ instrument_id: 'rb2701' }), position({ instrument_id: 'ag2701' })],
      [order({ instrument_id: 'rb2701' }), order({ instrument_id: 'cu2701' }), order({ instrument_id: '' })],
    )
    expect(candidates).toEqual(['ag2701', 'cu2701', 'rb2701'])
  })
})

describe('orderTicketStrategyCandidates（运行中策略候选）', () => {
  it('只取「运行中 + 策略类进程」，按名字排序', () => {
    const candidates = orderTicketStrategyCandidates({
      stg_demo: { name: 'stg_demo', state: 'Running' },
      stg_alpha: { name: 'stg_alpha', state: 'Running' },
      stg_stopped: { name: 'stg_stopped', state: 'Stopped' },
      dztraderd: { name: 'dztraderd', state: 'Running' },
      dztd_ctp: { name: 'dztd_ctp', state: 'Running' },
      dzmd_ctp: { name: 'dzmd_ctp', state: 'Running' },
    })
    expect(candidates).toEqual(['stg_alpha', 'stg_demo'])
  })

  it('没有运行中策略 → 空数组（下拉不列任何候选）', () => {
    expect(orderTicketStrategyCandidates({})).toEqual([])
  })
})

describe('提交与回报文案（契约 webui-ws §5 第 17 条）', () => {
  it('请求成功先给「已提交」即时反馈（user story 35）', () => {
    expect(orderTicketSubmittedText(42)).toBe('已提交，委托编号 42（等待回报…）')
  })

  it('收到回报：非拒单显示状态与编号', () => {
    expect(orderTicketReportText(order({ status: 'NotTraded', order_id: 42 })))
      .toBe('已收到回报：未成交（委托编号 42）')
    expect(orderTicketReportText(order({ status: 'AllTraded', order_id: 7 })))
      .toBe('已收到回报：全部成交（委托编号 7）')
  })

  it('收到拒单回报：显示柜台/网关给出的 remark 原因', () => {
    expect(orderTicketReportText(order({ status: 'Rejected', remark: '平今仓位不足' })))
      .toBe('委托被拒：平今仓位不足')
    expect(orderTicketReportText(order({ status: 'Rejected', remark: '' })))
      .toBe('委托被拒：柜台未给出原因')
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

describe('orderTicketSnapshotLabel（持仓截面时间戳）', () => {
  it('本地时钟 HH:MM:SS，个位补零', () => {
    expect(orderTicketSnapshotLabel(new Date(2026, 11, 1, 9, 5, 7)))
      .toBe('截至 09:05:07')
    expect(orderTicketSnapshotLabel(new Date(2026, 11, 1, 23, 59, 59)))
      .toBe('截至 23:59:59')
  })
})
