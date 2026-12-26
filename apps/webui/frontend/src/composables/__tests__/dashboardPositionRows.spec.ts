import { describe, it, expect } from 'vitest'
import {
  filterVisiblePositionRows,
  mergeDashboardPositionRows,
  systemAlertsEvalState,
  type DashboardPositionRow,
} from '../dashboardPositionRows'
import {
  TD_POSITION_DETAIL_COLUMNS,
  type TdPositionGroup,
} from '../tdPositionView'
import type { SystemAlertsPayload, SystemAlertsPosition } from '@/types/generated'

// #1128：仪表盘持仓表行集合（实际持仓分组 ∪ system_alerts.positions）纯函数。
// 契约 webui-ws §2.6 / §5 第 25 条：策略净仓 / 持仓差值的唯一数据来源是
// `system_alerts.positions`，前端不重算；不可判定显示 `—`，不以 0 冒充匹配。

const TITLE_PENDING = '策略持仓评估结果尚未到达，无法判定是否匹配'
const TITLE_NOT_READY = '持仓评估数据未就绪，无法判定是否匹配'
const TITLE_MISSING = '评估结果中尚未包含该合约，无法判定是否匹配'
const TITLE_ENTRY_UNKNOWN = '该合约尚未获得账户持仓快照，无法判定是否匹配'
const TITLE_UNKNOWN_DIRECTION = '该合约存在未知方向（Unknown）的持仓，按不匹配警示；无法计算持仓差值'
const TITLE_DIFF_NULL = '账户实际净仓不可判定，无法计算持仓差值'
const TITLE_MATCHED = '策略净仓与账户净仓匹配（持仓差值 0）'
const TITLE_STRATEGY = '策略净仓（所有策略上报净手数之和，多正空负）'
const TITLE_SYNTHETIC_NET_UNKNOWN = '账户实际净仓不可判定，不以 0 冒充'

function group(overrides: Partial<TdPositionGroup> = {}): TdPositionGroup {
  const account_id = overrides.account_id ?? 'acc_a'
  const instrument_id = overrides.instrument_id ?? 'rb2601'
  return {
    key: `${account_id}|${instrument_id}`,
    account_id,
    instrument_id,
    exchange_id: 'SHFE',
    date: '20260808',
    netVolume: 0,
    long: null,
    short: null,
    hasNetDirection: false,
    hasUnknownDirection: false,
    ...overrides,
  }
}

function entry(overrides: Partial<SystemAlertsPosition> = {}): SystemAlertsPosition {
  return {
    account_id: 'acc_a',
    instrument_id: 'rb2601',
    actual_net: 0,
    strategy_net: 0,
    position_diff: 0,
    status: 'matched',
    ...overrides,
  }
}

function payload(overrides: Partial<SystemAlertsPayload> = {}): SystemAlertsPayload {
  return {
    evaluated_at: 1_700_000_000_000,
    positions_ready: true,
    checks: {
      md: { level: 'normal', issues: [] },
      td: { level: 'normal', issues: [] },
      stg: { level: 'normal', issues: [] },
    },
    positions: [],
    ...overrides,
  }
}

function rowsByKey(rows: DashboardPositionRow[]): Record<string, DashboardPositionRow> {
  return Object.fromEntries(rows.map(row => [row.key, row]))
}

describe('mergeDashboardPositionRows（#1128）', () => {
  it('并集：实际分组与 positions 合并、同一键只出一行、缺实际分组的键生成合成行、按 (账户, 合约) 升序', () => {
    const rows = mergeDashboardPositionRows(
      [
        group({ account_id: 'acc_b', instrument_id: 'rb2601', netVolume: 3 }),
        group({ account_id: 'acc_a', instrument_id: 'ag2601', netVolume: 0 }),
      ],
      payload({
        positions: [
          { account_id: 'acc_b', instrument_id: 'rb2601', actual_net: 1, strategy_net: 4, position_diff: 3, status: 'mismatched' },
          { account_id: 'acc_a', instrument_id: 'ag2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' },
          { account_id: 'acc_c', instrument_id: 'rb2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' },
          { account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 0, strategy_net: 2, position_diff: 2, status: 'mismatched' },
        ],
      }),
      null,
    )

    expect(rows.map(row => row.key)).toEqual([
      'acc_a|ag2601',
      'acc_a|rb2601',
      'acc_b|rb2601',
      'acc_c|rb2601',
    ])
    expect(rows.map(row => row.kind)).toEqual(['actual', 'synthetic', 'actual', 'synthetic'])
    expect(rows.map(row => row.account_id)).toEqual(['acc_a', 'acc_a', 'acc_b', 'acc_c'])
    expect(rows.map(row => row.instrument_id)).toEqual(['ag2601', 'rb2601', 'rb2601', 'rb2601'])

    const synthetic = rows[1]
    expect(synthetic.group).toBeNull()
    expect(synthetic.entry).toEqual({
      account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 0, strategy_net: 2,
      position_diff: 2, status: 'mismatched',
    })
    expect(synthetic.strategyNetText).toBe('+2')
    expect(synthetic.strategyNetClass).toBe('')
    expect(synthetic.strategyNetTitle).toBe(TITLE_STRATEGY)
    expect(synthetic.diffText).toBe('+2')
    expect(synthetic.diffClass).toBe('diff-pos')
    expect(synthetic.diffWarning).toBe(true)
    expect(synthetic.diffTitle).toBe('策略净仓 − 账户净仓 = +2（正=需买、负=需卖）')
    expect(synthetic.diffState).toBe('mismatch')
    expect(synthetic.accountNetValue).toBe(0)
    expect(synthetic.accountNetText).toBe('0')
    expect(synthetic.accountNetClass).toBe('')
    expect(synthetic.accountNetTitle).toBe('')
    expect(synthetic.detailTexts).toHaveLength(TD_POSITION_DETAIL_COLUMNS.length)
    expect(synthetic.detailTexts.every(text => text === '—')).toBe(true)

    // 实际行保留分组对象；同一键不重复出行
    const actual = rows[2]
    expect(actual.group?.netVolume).toBe(3)
    expect(actual.entry?.strategy_net).toBe(4)
    expect(actual.strategyNetText).toBe('+4')
    expect(actual.diffText).toBe('+3')
    expect(actual.diffClass).toBe('diff-pos')
    expect(actual.diffWarning).toBe(true)
    expect(actual.accountNetValue).toBe(3)
    expect(actual.accountNetText).toBe('+3')
    expect(actual.accountNetClass).toBe('diff-pos')
  })

  it('合成行不因多策略净 0 被丢弃；0/0 匹配行无涨跌色、无预警、无锁仓标记', () => {
    const rows = mergeDashboardPositionRows(
      [],
      payload({
        positions: [
          // 多策略净 0（Σ L_i = 0）且账户无实际分组：仍作为合成行纳入，判匹配
          { account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' },
        ],
      }),
      null,
    )

    expect(rows).toHaveLength(1)
    const row = rows[0]
    expect(row.kind).toBe('synthetic')
    expect(row.group).toBeNull()
    expect(row.strategyNetText).toBe('0')
    expect(row.strategyNetClass).toBe('')
    expect(row.diffText).toBe('0')
    expect(row.diffClass).toBe('')
    expect(row.diffWarning).toBe(false)
    expect(row.diffState).toBe('matched')
    expect(row.diffTitle).toBe(TITLE_MATCHED)
    expect(row.accountNetValue).toBe(0)
    expect(row.accountNetText).toBe('0')
    expect(row.accountNetClass).toBe('')
    expect(row.detailTexts).toHaveLength(TD_POSITION_DETAIL_COLUMNS.length)
    expect(row.detailTexts.every(text => text === '—')).toBe(true)
    // 隐藏匹配行时合成匹配行应被隐藏
    expect(filterVisiblePositionRows(rows, true)).toEqual([])
  })

  it('payload=null（未到达）：两列显示 —、cell-muted、无预警、标题说明尚未到达、不生成合成行', () => {
    const rows = mergeDashboardPositionRows(
      [group({ netVolume: 2 })],
      null,
      null,
    )

    expect(rows).toHaveLength(1)
    const row = rows[0]
    expect(row.kind).toBe('actual')
    expect(row.entry).toBeNull()
    expect(row.diffState).toBe('unknown')
    expect(row.strategyNetText).toBe('—')
    expect(row.strategyNetClass).toBe('cell-muted')
    expect(row.strategyNetTitle).toBe(TITLE_PENDING)
    expect(row.diffText).toBe('—')
    expect(row.diffClass).toBe('cell-muted')
    expect(row.diffWarning).toBe(false)
    expect(row.diffTitle).toBe(TITLE_PENDING)
    expect(row.accountNetText).toBe('+2')
  })

  it('positions_ready=false：即使防御性带 positions 也全部忽略（不采信、不生成合成行、不宣称匹配）', () => {
    const rows = mergeDashboardPositionRows(
      [group({ netVolume: 2 })],
      payload({
        positions_ready: false,
        positions_reason: 'td_unavailable',
        positions: [
          { account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 2, strategy_net: 2, position_diff: 0, status: 'matched' },
          { account_id: 'acc_b', instrument_id: 'ag2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' },
        ],
      }),
      null,
    )

    expect(rows).toHaveLength(1)
    const row = rows[0]
    expect(row.kind).toBe('actual')
    expect(row.entry).toBeNull()
    expect(row.diffState).toBe('unknown')
    expect(row.strategyNetText).toBe('—')
    expect(row.strategyNetClass).toBe('cell-muted')
    expect(row.strategyNetTitle).toBe(TITLE_NOT_READY)
    expect(row.diffText).toBe('—')
    expect(row.diffClass).toBe('cell-muted')
    expect(row.diffWarning).toBe(false)
    expect(row.diffTitle).toBe(TITLE_NOT_READY)
    expect(row.accountNetText).toBe('+2')
  })

  it('ready 但评估结果中缺失对应项：实际行两列 —、cell-muted、标题说明缺失', () => {
    const rows = mergeDashboardPositionRows(
      [group({ netVolume: 2 })],
      payload({ positions: [] }),
      null,
    )

    expect(rows).toHaveLength(1)
    const row = rows[0]
    expect(row.entry).toBeNull()
    expect(row.diffState).toBe('unknown')
    expect(row.strategyNetText).toBe('—')
    expect(row.strategyNetClass).toBe('cell-muted')
    expect(row.strategyNetTitle).toBe(TITLE_MISSING)
    expect(row.diffText).toBe('—')
    expect(row.diffClass).toBe('cell-muted')
    expect(row.diffWarning).toBe(false)
    expect(row.diffTitle).toBe(TITLE_MISSING)
  })

  it('条目 status=unknown：实际行与合成行两列 —、无预警；合成行账户净仓 —（不以 0 冒充）', () => {
    const rows = mergeDashboardPositionRows(
      [group({ instrument_id: 'rb2601', netVolume: 0 })],
      payload({
        positions: [
          { account_id: 'acc_a', instrument_id: 'rb2601', actual_net: null, strategy_net: 5, position_diff: null, status: 'unknown' },
          { account_id: 'acc_b', instrument_id: 'ag2601', actual_net: 0, strategy_net: 0, position_diff: null, status: 'unknown' },
        ],
      }),
      null,
    )

    expect(rows.map(row => row.key)).toEqual(['acc_a|rb2601', 'acc_b|ag2601'])
    for (const row of rows) {
      expect(row.diffState).toBe('unknown')
      expect(row.strategyNetText).toBe('—')
      expect(row.strategyNetClass).toBe('cell-muted')
      expect(row.strategyNetTitle).toBe(TITLE_ENTRY_UNKNOWN)
      expect(row.diffText).toBe('—')
      expect(row.diffClass).toBe('cell-muted')
      expect(row.diffWarning).toBe(false)
      expect(row.diffTitle).toBe(TITLE_ENTRY_UNKNOWN)
    }
    // 合成行：即使防御性带 actual_net=0，status=unknown 仍不可判定
    const synthetic = rows[1]
    expect(synthetic.kind).toBe('synthetic')
    expect(synthetic.accountNetValue).toBeNull()
    expect(synthetic.accountNetText).toBe('—')
    expect(synthetic.accountNetClass).toBe('cell-muted')
    expect(synthetic.accountNetTitle).toBe(TITLE_SYNTHETIC_NET_UNKNOWN)
    expect(synthetic.detailTexts.every(text => text === '—')).toBe(true)
  })

  it('position_diff=0 匹配：显示 0、无涨跌色、无预警、标题宣称匹配；策略净仓正常显示', () => {
    const rows = mergeDashboardPositionRows(
      [group({ netVolume: 2 })],
      payload({
        positions: [
          { account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 2, strategy_net: 2, position_diff: 0, status: 'matched' },
        ],
      }),
      null,
    )

    const row = rows[0]
    expect(row.diffState).toBe('matched')
    expect(row.diffText).toBe('0')
    expect(row.diffClass).toBe('')
    expect(row.diffWarning).toBe(false)
    expect(row.diffTitle).toBe(TITLE_MATCHED)
    expect(row.strategyNetText).toBe('+2')
    expect(row.strategyNetClass).toBe('')
    expect(row.strategyNetTitle).toBe(TITLE_STRATEGY)
  })

  it('非 0 差值：正差 diff-pos、负差 diff-neg，带符号文本与预警标记，符号 = 策略净仓 − 账户净仓', () => {
    const positive = mergeDashboardPositionRows(
      [group({ netVolume: 4 })],
      payload({
        positions: [
          { account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 4, strategy_net: 10, position_diff: 6, status: 'mismatched' },
        ],
      }),
      null,
    )[0]
    expect(positive.strategyNetText).toBe('+10')
    expect(positive.diffText).toBe('+6')
    expect(positive.diffClass).toBe('diff-pos')
    expect(positive.diffWarning).toBe(true)
    expect(positive.diffState).toBe('mismatch')
    expect(positive.diffTitle).toBe('策略净仓 − 账户净仓 = +6（正=需买、负=需卖）')
    expect(positive.strategyNetTitle).toBe(TITLE_STRATEGY)

    const negative = mergeDashboardPositionRows(
      [group({ netVolume: 2 })],
      payload({
        positions: [
          { account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 2, strategy_net: -3, position_diff: -5, status: 'mismatched' },
        ],
      }),
      null,
    )[0]
    expect(negative.strategyNetText).toBe('-3')
    expect(negative.diffText).toBe('-5')
    expect(negative.diffClass).toBe('diff-neg')
    expect(negative.diffWarning).toBe(true)
    expect(negative.diffState).toBe('mismatch')
    expect(negative.diffTitle).toBe('策略净仓 − 账户净仓 = -5（正=需买、负=需卖）')
  })

  it('status=matched 但差值非 0 的异常数据按数值判不匹配（不宣称匹配）', () => {
    const row = mergeDashboardPositionRows(
      [group({ netVolume: 0 })],
      payload({
        positions: [
          { account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 0, strategy_net: 4, position_diff: 4, status: 'matched' },
        ],
      }),
      null,
    )[0]
    expect(row.diffState).toBe('mismatch')
    expect(row.diffText).toBe('+4')
    expect(row.diffClass).toBe('diff-pos')
    expect(row.diffWarning).toBe(true)
    expect(row.diffTitle).toBe('策略净仓 − 账户净仓 = +4（正=需买、负=需卖）')
  })

  it('unknown_direction=true（或 mismatched 且 position_diff=null）：策略净仓保留数值、差值 — 按警示呈现', () => {
    const rows = mergeDashboardPositionRows(
      [
        group({ instrument_id: 'rb2601', hasUnknownDirection: true, netVolume: 0 }),
        group({ instrument_id: 'ag2601', netVolume: 0 }),
      ],
      payload({
        positions: [
          {
            account_id: 'acc_a', instrument_id: 'rb2601', actual_net: null, strategy_net: 7,
            position_diff: null, status: 'mismatched', unknown_direction: true,
          },
          {
            account_id: 'acc_a', instrument_id: 'ag2601', actual_net: null, strategy_net: 3,
            position_diff: null, status: 'mismatched',
          },
        ],
      }),
      null,
    )

    const byKey = rowsByKey(rows)
    for (const [key, strategyText] of [['acc_a|rb2601', '+7'], ['acc_a|ag2601', '+3']] as const) {
      const row = byKey[key]
      expect(row.diffState).toBe('unknown-direction')
      expect(row.strategyNetText).toBe(strategyText)
      expect(row.strategyNetClass).toBe('')
      expect(row.strategyNetTitle).toBe(TITLE_STRATEGY)
      expect(row.diffText).toBe('—')
      expect(row.diffClass).toBe('position-diff-warning')
      expect(row.diffWarning).toBe(true)
      expect(row.diffTitle).toBe(TITLE_UNKNOWN_DIRECTION)
      expect(row.diffText).not.toBe('0')
    }
  })

  it('unknown_direction=true 即使带非空 position_diff 仍按未知方向警示（不显示可判定差值）', () => {
    const row = mergeDashboardPositionRows(
      [group({ hasUnknownDirection: true, netVolume: 0 })],
      payload({
        positions: [
          {
            account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 0, strategy_net: 2,
            position_diff: 2, status: 'mismatched', unknown_direction: true,
          },
        ],
      }),
      null,
    )[0]
    expect(row.diffState).toBe('unknown-direction')
    expect(row.strategyNetText).toBe('+2')
    expect(row.diffText).toBe('—')
    expect(row.diffClass).toBe('position-diff-warning')
    expect(row.diffWarning).toBe(true)
  })

  it('position_diff=null 且非 unknown-direction：两列 —、cell-muted、无预警、标题说明实际净仓不可判定', () => {
    const row = mergeDashboardPositionRows(
      [group()],
      payload({
        positions: [
          { account_id: 'acc_a', instrument_id: 'rb2601', actual_net: null, strategy_net: 0, position_diff: null, status: 'matched' },
        ],
      }),
      null,
    )[0]
    expect(row.diffState).toBe('unknown')
    expect(row.strategyNetText).toBe('—')
    expect(row.strategyNetClass).toBe('cell-muted')
    expect(row.strategyNetTitle).toBe(TITLE_DIFF_NULL)
    expect(row.diffText).toBe('—')
    expect(row.diffClass).toBe('cell-muted')
    expect(row.diffWarning).toBe(false)
    expect(row.diffTitle).toBe(TITLE_DIFF_NULL)
  })

  it('防御式读取：非法 payload 形状不 throw；非法条目跳过，合法条目照常纳入', () => {
    // positions 不是数组 → 按无条目处理（实际行仍显示 —）
    const nonArray = mergeDashboardPositionRows(
      [group()],
      { ...payload(), positions: 'oops' } as unknown as SystemAlertsPayload,
      null,
    )
    expect(nonArray).toHaveLength(1)
    expect(nonArray[0].entry).toBeNull()
    expect(nonArray[0].diffText).toBe('—')
    expect(nonArray[0].diffTitle).toBe(TITLE_MISSING)

    // positions_ready 非布尔 true → 不采信 positions
    const notReadyShape = mergeDashboardPositionRows(
      [group()],
      {
        ...payload(),
        positions_ready: 'true',
        positions: [entry()],
      } as unknown as SystemAlertsPayload,
      null,
    )
    expect(notReadyShape).toHaveLength(1)
    expect(notReadyShape[0].entry).toBeNull()
    expect(notReadyShape[0].diffTitle).toBe(TITLE_NOT_READY)

    const malformed = [
      null,
      'x',
      { account_id: 'acc_a' },
      { account_id: 'acc_a', instrument_id: 'rb2601' },
      { account_id: 1, instrument_id: 'rb2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' },
      { account_id: '', instrument_id: 'rb2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' },
      { account_id: 'acc_b', instrument_id: 'ag2601', actual_net: 0, strategy_net: Number.NaN, position_diff: 0, status: 'matched' },
      { account_id: 'acc_b', instrument_id: 'ag2601', actual_net: 0, strategy_net: 2, position_diff: '2', status: 'mismatched' },
      { account_id: 'acc_b', instrument_id: 'ag2601', actual_net: 0, strategy_net: 2, position_diff: 2, status: 'bogus' },
      { account_id: 'acc_b', instrument_id: 'ag2601', actual_net: 0, strategy_net: 2, position_diff: 2, status: 'mismatched', unknown_direction: 'yes' },
      entry({ account_id: 'acc_c', instrument_id: 'zn2601', actual_net: 0, strategy_net: 3, position_diff: 3, status: 'mismatched' }),
    ]
    const rows = mergeDashboardPositionRows(
      [],
      payload({ positions: malformed as unknown as SystemAlertsPosition[] }),
      null,
    )
    expect(rows.map(row => row.key)).toEqual(['acc_c|zn2601'])
    expect(rows[0].kind).toBe('synthetic')
    expect(rows[0].strategyNetText).toBe('+3')
    expect(rows[0].diffText).toBe('+3')
    expect(rows[0].diffClass).toBe('diff-pos')
  })

  it('账户筛选：visibleAccounts 为 null 全显；否则只过滤合成行，实际行不过滤', () => {
    const groups = [
      group({ account_id: 'acc_a', instrument_id: 'rb2601', netVolume: 1 }),
      group({ account_id: 'acc_b', instrument_id: 'rb2601', netVolume: 2 }),
    ]
    const entries = [
      entry({ account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 1, strategy_net: 1, position_diff: 0, status: 'matched' }),
      entry({ account_id: 'acc_b', instrument_id: 'rb2601', actual_net: 2, strategy_net: 2, position_diff: 0, status: 'matched' }),
      entry({ account_id: 'acc_c', instrument_id: 'ag2601', actual_net: 0, strategy_net: 2, position_diff: 2, status: 'mismatched' }),
      entry({ account_id: 'acc_d', instrument_id: 'ag2601', actual_net: 0, strategy_net: 1, position_diff: 1, status: 'mismatched' }),
    ]

    const all = mergeDashboardPositionRows(groups, payload({ positions: entries }), null)
    expect(all.map(row => row.key)).toEqual([
      'acc_a|rb2601', 'acc_b|rb2601', 'acc_c|ag2601', 'acc_d|ag2601',
    ])

    const onlyA = mergeDashboardPositionRows(groups, payload({ positions: entries }), new Set(['acc_a']))
    // 实际行 acc_b 不因不在 visibleAccounts 而被过滤；acc_c / acc_d 合成行都不在集合内 → 隐藏
    expect(onlyA.map(row => row.key)).toEqual(['acc_a|rb2601', 'acc_b|rb2601'])
    expect(onlyA.map(row => row.kind)).toEqual(['actual', 'actual'])

    const onlyC = mergeDashboardPositionRows(groups, payload({ positions: entries }), new Set(['acc_c']))
    expect(onlyC.map(row => row.key)).toEqual(['acc_a|rb2601', 'acc_b|rb2601', 'acc_c|ag2601'])

    const none = mergeDashboardPositionRows(groups, payload({ positions: entries }), new Set())
    expect(none.map(row => row.key)).toEqual(['acc_a|rb2601', 'acc_b|rb2601'])
  })

  it('排序严格按 (account_id, instrument_id) 元组升序（与后端 std::pair 比较一致，不按拼接 key）', () => {
    // 'acc' < 'acc_a' 作为帐号字符串、'acc' < 'acc_a' 作为拼接 key 时 '|'(124) > '_'(95) 会颠倒
    const rows = mergeDashboardPositionRows(
      [
        group({ account_id: 'acc_a', instrument_id: 'rb2601', netVolume: 1 }),
        group({ account_id: 'acc', instrument_id: 'rb2601', netVolume: 1 }),
      ],
      payload({
        positions: [
          entry({ account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 1, strategy_net: 1, position_diff: 0, status: 'matched' }),
          entry({ account_id: 'acc', instrument_id: 'rb2601', actual_net: 1, strategy_net: 1, position_diff: 0, status: 'matched' }),
          entry({ account_id: 'acc', instrument_id: 'ag2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' }),
        ],
      }),
      null,
    )
    expect(rows.map(row => `${row.account_id}|${row.instrument_id}`)).toEqual([
      'acc|ag2601',
      'acc|rb2601',
      'acc_a|rb2601',
    ])
  })

  it('实际行账户净仓与详情文本逐字保留既有语义（未知方向显示「未知」+ 既有 tooltip）', () => {
    const richGroup = group({
      netVolume: 3,
      long: {
        volume: 5, today_volume: 2, yd_volume: 3, frozen_volume: 1,
        open_price: 3495.04, price: 3512.35, price_decimals: 1,
      },
      short: {
        volume: 2, today_volume: 1, yd_volume: 1, frozen_volume: 0,
        open_price: 3490, price: 3500, price_decimals: 0,
      },
    })
    const rows = mergeDashboardPositionRows(
      [
        richGroup,
        group({ instrument_id: 'ag2601', netVolume: -2 }),
        group({ instrument_id: 'cu2601', netVolume: 0 }),
        group({ instrument_id: 'zn2601', netVolume: 0, hasUnknownDirection: true }),
      ],
      null,
      null,
    )
    const byKey = rowsByKey(rows)

    const positive = byKey['acc_a|rb2601']
    expect(positive.accountNetValue).toBe(3)
    expect(positive.accountNetText).toBe('+3')
    expect(positive.accountNetClass).toBe('diff-pos')
    expect(positive.accountNetTitle).toBe('')
    expect(positive.detailTexts).toEqual([
      '5', '2', '3', '1', '3495.0', '3512.3',
      '2', '1', '1', '0', '3490', '3500',
    ])

    const negative = byKey['acc_a|ag2601']
    expect(negative.accountNetValue).toBe(-2)
    expect(negative.accountNetText).toBe('-2')
    expect(negative.accountNetClass).toBe('diff-neg')
    expect(negative.accountNetTitle).toBe('')

    const zero = byKey['acc_a|cu2601']
    expect(zero.accountNetValue).toBe(0)
    expect(zero.accountNetText).toBe('0')
    expect(zero.accountNetClass).toBe('')
    expect(zero.accountNetTitle).toBe('')

    const unknownDirection = byKey['acc_a|zn2601']
    expect(unknownDirection.accountNetValue).toBe(0)
    expect(unknownDirection.accountNetText).toBe('未知')
    expect(unknownDirection.accountNetClass).toBe('cell-muted')
    expect(unknownDirection.accountNetTitle)
      .toBe('该合约存在网关没读懂方向的持仓行，净仓无法计入（已标记为「未知」，不是 0）')
  })
})

describe('filterVisiblePositionRows（#1128）', () => {
  function row(overrides: Partial<DashboardPositionRow>): DashboardPositionRow {
    return {
      key: 'acc_a|rb2601',
      kind: 'actual',
      account_id: 'acc_a',
      instrument_id: 'rb2601',
      group: group(),
      entry: null,
      strategyNetText: '—',
      strategyNetClass: 'cell-muted',
      strategyNetTitle: TITLE_PENDING,
      diffText: '—',
      diffClass: 'cell-muted',
      diffWarning: false,
      diffTitle: TITLE_PENDING,
      diffState: 'unknown',
      accountNetValue: 0,
      accountNetText: '0',
      accountNetClass: '',
      accountNetTitle: '',
      detailTexts: Array.from({ length: TD_POSITION_DETAIL_COLUMNS.length }, () => '—'),
      ...overrides,
    }
  }

  it('hideMatched=false 返回全部行且不修改输入', () => {
    const input = [
      row({ key: 'acc_a|ag2601', group: group({ instrument_id: 'ag2601', netVolume: 0 }) }),
      row({ key: 'acc_a|rb2601', group: group({ netVolume: 2 }) }),
      row({ key: 'acc_b|rb2601', kind: 'synthetic', group: null, diffState: 'matched' }),
    ]
    const snapshot = input.map(item => ({ ...item }))
    const result = filterVisiblePositionRows(input, false)
    expect(result).toEqual(input)
    expect(input).toEqual(snapshot)
    expect(input).toHaveLength(3)
  })

  it('hideMatched=true：实际行沿用净仓 0 且非未知方向才隐藏；未知方向行保留', () => {
    const input = [
      row({ key: 'acc_a|ag2601', group: group({ instrument_id: 'ag2601', netVolume: 0 }) }),
      row({ key: 'acc_a|rb2601', group: group({ netVolume: 2 }) }),
      row({ key: 'acc_a|cu2601', group: group({ instrument_id: 'cu2601', netVolume: 0, hasUnknownDirection: true }) }),
      row({ key: 'acc_a|zn2601', group: group({ instrument_id: 'zn2601', netVolume: -1 }) }),
    ]
    const snapshot = input.slice()
    const result = filterVisiblePositionRows(input, true)
    expect(result.map(item => item.key)).toEqual(['acc_a|rb2601', 'acc_a|cu2601', 'acc_a|zn2601'])
    // 不修改输入
    expect(input).toEqual(snapshot)
    expect(input).toHaveLength(4)
  })

  it('hideMatched=true：合成行仅 matched 隐藏，mismatch / unknown / unknown-direction 全部保留', () => {
    const input = [
      row({ key: 'acc_a|a1', kind: 'synthetic', group: null, diffState: 'matched', diffText: '0', diffClass: '' }),
      row({ key: 'acc_a|a2', kind: 'synthetic', group: null, diffState: 'mismatch', diffText: '+2', diffClass: 'diff-pos', diffWarning: true }),
      row({ key: 'acc_a|a3', kind: 'synthetic', group: null, diffState: 'unknown' }),
      row({ key: 'acc_a|a4', kind: 'synthetic', group: null, diffState: 'unknown-direction', diffClass: 'position-diff-warning', diffWarning: true }),
    ]
    const result = filterVisiblePositionRows(input, true)
    expect(result.map(item => item.key)).toEqual(['acc_a|a2', 'acc_a|a3', 'acc_a|a4'])
  })
})

describe('systemAlertsEvalState（#1128）', () => {
  it('null → pending；positions_ready !== true 或非法形状 → not-ready；positions_ready === true → ready', () => {
    expect(systemAlertsEvalState(null)).toBe('pending')
    expect(systemAlertsEvalState(payload({ positions_ready: false }))).toBe('not-ready')
    expect(systemAlertsEvalState(payload({ positions_ready: true }))).toBe('ready')
    expect(systemAlertsEvalState({} as unknown as SystemAlertsPayload)).toBe('not-ready')
    // 非法形状（positions_ready 非布尔）不得被当成就绪
    expect(systemAlertsEvalState({
      positions_ready: 'true',
    } as unknown as SystemAlertsPayload)).toBe('not-ready')
  })
})
