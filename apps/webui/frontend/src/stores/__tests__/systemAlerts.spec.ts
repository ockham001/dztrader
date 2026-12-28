// system_alerts store（#1127；契约 webui-ws §2.6）：dzweb 后台评估结果的全量载荷镜像。
// 快照域 dztraderd.system_alerts 与增量消息 system_alerts 同形状；严格形状校验后全量替换写入
// （幂等、不合并、不重算），非法载荷忽略并保留旧值；首条到达前 payload 为 null，
// 消费方（Topbar）据此保持既有仅进程状态聚合。
import { describe, it, expect, beforeEach } from 'vitest'
import { createPinia, setActivePinia } from 'pinia'
import { useSystemAlertsStore } from '../systemAlerts'
import type {
  SystemAlertsCheck,
  SystemAlertsCheckLevel,
  SystemAlertsChecks,
  SystemAlertsIssue,
  SystemAlertsPayload,
} from '@/types/generated'

const EVALUATED_AT = 1_700_000_000_000

function makeCheck(overrides: Partial<SystemAlertsCheck> = {}): SystemAlertsCheck {
  return { level: 'normal', issues: [], ...overrides }
}

function makeChecks(overrides: Partial<SystemAlertsChecks> = {}): SystemAlertsChecks {
  return { md: makeCheck(), td: makeCheck(), stg: makeCheck(), ...overrides }
}

function makePayload(overrides: Partial<SystemAlertsPayload> = {}): SystemAlertsPayload {
  return {
    evaluated_at: EVALUATED_AT,
    positions_ready: true,
    checks: makeChecks(),
    positions: [],
    ...overrides,
  }
}

// 构造「某个检查项替换为任意（可能非法）值」的原始载荷
function withCheck(service: 'md' | 'td' | 'stg', check: unknown): unknown {
  const base = makePayload()
  return { ...base, checks: { ...base.checks, [service]: check } }
}

describe('useSystemAlertsStore（#1127，契约 webui-ws §2.6）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
  })

  it('初值为 null（尚未收到任何 payload）', () => {
    const store = useSystemAlertsStore()
    expect(store.payload).toBeNull()
  })

  it('合法载荷写入并可读全部字段（返回 true）', () => {
    const store = useSystemAlertsStore()
    const payload = makePayload({
      evaluated_at: EVALUATED_AT + 1,
      positions_ready: true,
      checks: makeChecks({
        md: makeCheck({ level: 'normal' }),
        td: makeCheck({
          level: 'warn',
          issues: [{ key: 'td_not_ready', level: 'warn', text: '交易账户登录未就绪' }],
        }),
        stg: makeCheck({
          level: 'unknown',
          issues: [{ key: 'stg_not_ready', level: 'unknown', text: '持仓匹配未评估' }],
        }),
      }),
      positions: [
        {
          account_id: 'acct_001',
          instrument_id: 'rb2601',
          actual_net: 2,
          strategy_net: 1,
          position_diff: -1,
          status: 'mismatched',
        },
        {
          account_id: 'acct_002',
          instrument_id: 'au2606',
          actual_net: null,
          strategy_net: 3,
          position_diff: null,
          status: 'unknown',
          unknown_direction: true,
        },
      ],
    })

    expect(store.applyPayload(payload)).toBe(true)
    expect(store.payload).toEqual(payload)
    expect(store.payload?.evaluated_at).toBe(EVALUATED_AT + 1)
    expect(store.payload?.positions_ready).toBe(true)
    expect(store.payload?.positions_reason).toBeUndefined()
    expect(store.payload?.checks.md).toEqual({ level: 'normal', issues: [] })
    expect(store.payload?.checks.td.level).toBe('warn')
    expect(store.payload?.checks.td.issues).toEqual([
      { key: 'td_not_ready', level: 'warn', text: '交易账户登录未就绪' },
    ])
    expect(store.payload?.checks.stg.level).toBe('unknown')
    expect(store.payload?.checks.stg.issues).toEqual([
      { key: 'stg_not_ready', level: 'unknown', text: '持仓匹配未评估' },
    ])
    expect(store.payload?.positions).toHaveLength(2)
    expect(store.payload?.positions[0]).toEqual({
      account_id: 'acct_001',
      instrument_id: 'rb2601',
      actual_net: 2,
      strategy_net: 1,
      position_diff: -1,
      status: 'mismatched',
    })
    expect(store.payload?.positions[1]).toEqual({
      account_id: 'acct_002',
      instrument_id: 'au2606',
      actual_net: null,
      strategy_net: 3,
      position_diff: null,
      status: 'unknown',
      unknown_direction: true,
    })
  })

  it('positions_ready=false 且带 positions_reason 的降级载荷合法', () => {
    const store = useSystemAlertsStore()
    const payload = makePayload({
      positions_ready: false,
      positions_reason: 'logical_position_not_ready',
      checks: makeChecks({
        stg: makeCheck({
          level: 'unknown',
          issues: [{ key: 'stg_not_ready', level: 'unknown', text: '逻辑持仓未完成启动同步' }],
        }),
      }),
    })

    expect(store.applyPayload(payload)).toBe(true)
    expect(store.payload).toEqual(payload)
    expect(store.payload?.positions_ready).toBe(false)
    expect(store.payload?.positions_reason).toBe('logical_position_not_ready')
    expect(store.payload?.positions).toEqual([])
  })

  it('第二条不同载荷全量替换（旧 issues / positions / positions_reason 不残留）', () => {
    const store = useSystemAlertsStore()
    const first = makePayload({
      evaluated_at: EVALUATED_AT,
      positions_ready: false,
      positions_reason: 'td_db_unreadable',
      checks: makeChecks({
        md: makeCheck({
          level: 'warn',
          issues: [{ key: 'md_not_ready', level: 'warn', text: '行情源登录未就绪' }],
        }),
        td: makeCheck({
          level: 'unknown',
          issues: [{ key: 'td_unknown', level: 'unknown', text: '缺少状态信息' }],
        }),
        stg: makeCheck({
          level: 'unknown',
          issues: [{ key: 'stg_db_unreadable', level: 'unknown', text: '交易库不可读' }],
        }),
      }),
      positions: [{
        account_id: 'acct_001',
        instrument_id: 'rb2601',
        actual_net: null,
        strategy_net: 1,
        position_diff: null,
        status: 'unknown',
      }],
    })
    const second = makePayload({
      evaluated_at: EVALUATED_AT + 5_000,
      positions_ready: true,
      checks: makeChecks(),
      positions: [],
    })

    expect(store.applyPayload(first)).toBe(true)
    expect(store.payload).toEqual(first)

    expect(store.applyPayload(second)).toBe(true)
    expect(store.payload).toEqual(second)
    expect(store.payload).not.toBe(first)
    expect(store.payload?.evaluated_at).toBe(EVALUATED_AT + 5_000)
    expect(store.payload?.checks.md.issues).toEqual([])
    expect(store.payload?.checks.td.issues).toEqual([])
    expect(store.payload?.checks.stg.issues).toEqual([])
    expect(store.payload?.checks.stg.level).toBe('normal')
    expect(store.payload?.positions).toEqual([])
    expect(store.payload).not.toHaveProperty('positions_reason')
  })

  it('重复应用同一载荷幂等：值不变、返回 true、不合并；不同对象实例整份替换', () => {
    const store = useSystemAlertsStore()
    const payload = makePayload({
      checks: makeChecks({
        stg: makeCheck({
          level: 'warn',
          issues: [{
            key: 'stg_mismatch',
            level: 'warn',
            text: '账户 acc_a 合约 rb2601 持仓不匹配：实际净仓 2，策略净仓 5，差值 3（需买）',
          }],
        }),
      }),
    })

    expect(store.applyPayload(payload)).toBe(true)
    const firstWritten = store.payload
    expect(store.applyPayload(payload)).toBe(true)
    expect(store.payload).toBe(firstWritten)
    expect(store.payload).toEqual(payload)

    // 同值不同对象：仍按全量替换写入（不合并、不保留旧引用）
    const copy: SystemAlertsPayload = JSON.parse(JSON.stringify(payload))
    expect(store.applyPayload(copy)).toBe(true)
    expect(store.payload).not.toBe(firstWritten)
    expect(store.payload).toEqual(payload)
  })

  it('md/td/stg 的 normal/warn/unknown 及 warn/unknown issue 均可接受', () => {
    const store = useSystemAlertsStore()
    const services = ['md', 'td', 'stg'] as const
    const levelCases: Array<{ level: SystemAlertsCheckLevel; issues: SystemAlertsIssue[] }> = [
      { level: 'normal', issues: [] },
      { level: 'warn', issues: [{ key: 'warn_item', level: 'warn', text: '告警项' }] },
      { level: 'unknown', issues: [{ key: 'unknown_item', level: 'unknown', text: '未知项' }] },
    ]

    for (const service of services) {
      for (const levelCase of levelCases) {
        const checks = makeChecks()
        checks[service] = makeCheck(levelCase)
        const payload = makePayload({ checks })

        expect(store.applyPayload(payload)).toBe(true)
        expect(store.payload?.checks[service].level).toBe(levelCase.level)
        expect(store.payload?.checks[service].issues).toEqual(levelCase.issues)
      }
    }

    // 三项同时出现三种 level，且同一 issues 列表中 warn/unknown 两种 level 并存
    const mixed = makePayload({
      checks: makeChecks({
        md: makeCheck({ level: 'normal' }),
        td: makeCheck({
          level: 'warn',
          issues: [
            { key: 'td_not_ready', level: 'warn', text: '交易账户登录未就绪' },
            { key: 'td_unknown', level: 'unknown', text: '缺少状态信息' },
          ],
        }),
        stg: makeCheck({
          level: 'unknown',
          issues: [{ key: 'stg_not_ready', level: 'unknown', text: '持仓匹配未评估' }],
        }),
      }),
    })
    expect(store.applyPayload(mixed)).toBe(true)
    expect(store.payload).toEqual(mixed)
  })

  it('非法输入逐类忽略且保留旧值（初值 null 时返回 false、不抛、不写入）', () => {
    const store = useSystemAlertsStore()
    const base = makePayload()
    const invalidPayloads: unknown[] = [
      // 非对象 / 数组
      null,
      undefined,
      'oops',
      42,
      [],
      ['checks'],
      // evaluated_at 非有限数字
      { ...base, evaluated_at: '1700000000000' },
      { ...base, evaluated_at: Number.NaN },
      { ...base, evaluated_at: Number.POSITIVE_INFINITY },
      { ...base, evaluated_at: Number.NEGATIVE_INFINITY },
      { ...base, evaluated_at: null },
      { ...base, evaluated_at: undefined },
      // positions_ready 非布尔
      { ...base, positions_ready: 'true' },
      { ...base, positions_ready: 1 },
      { ...base, positions_ready: null },
      { ...base, positions_ready: undefined },
      // positions_reason 存在但非字符串
      { ...base, positions_reason: 1 },
      { ...base, positions_reason: null },
      { ...base, positions_reason: {} },
      { ...base, positions_reason: false },
      // positions_ready=true 时不得携带 positions_reason（契约 §2.6：ready=true 时省略）
      { ...base, positions_ready: true, positions_reason: 'stale_reason' },
      // positions 非数组
      { ...base, positions: {} },
      { ...base, positions: 'x' },
      { ...base, positions: null },
      { ...base, positions: undefined },
      // positions 行字段非法（契约 §2.6 行 schema）
      { ...base, positions: [null] },
      { ...base, positions: ['row'] },
      { ...base, positions: [{ instrument_id: 'rb2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' }] },
      { ...base, positions: [{ account_id: 'a', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' }] },
      { ...base, positions: [{ account_id: 'a', instrument_id: 'rb2601', actual_net: '0', strategy_net: 0, position_diff: 0, status: 'matched' }] },
      { ...base, positions: [{ account_id: 'a', instrument_id: 'rb2601', actual_net: Number.NaN, strategy_net: 0, position_diff: 0, status: 'matched' }] },
      { ...base, positions: [{ account_id: 'a', instrument_id: 'rb2601', actual_net: 0, strategy_net: Number.POSITIVE_INFINITY, position_diff: 0, status: 'matched' }] },
      { ...base, positions: [{ account_id: 'a', instrument_id: 'rb2601', actual_net: 0, strategy_net: 0, position_diff: '0', status: 'matched' }] },
      { ...base, positions: [{ account_id: 'a', instrument_id: 'rb2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'normal' }] },
      { ...base, positions: [{ account_id: 'a', instrument_id: 'rb2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched', unknown_direction: 'true' }] },
      // checks 缺失 / 非对象 / 缺项
      { ...base, checks: undefined },
      { ...base, checks: null },
      { ...base, checks: [] },
      { ...base, checks: 'checks' },
      { ...base, checks: { md: base.checks.md, td: base.checks.td } },
      { ...base, checks: { md: base.checks.md, stg: base.checks.stg } },
      { ...base, checks: { td: base.checks.td, stg: base.checks.stg } },
      // check level 非法 / 缺失
      withCheck('md', { level: 'danger', issues: [] }),
      withCheck('td', { level: 'Normal', issues: [] }),
      withCheck('stg', { level: 1, issues: [] }),
      withCheck('md', { issues: [] }),
      // issues 非数组
      withCheck('md', { level: 'normal', issues: 'none' }),
      withCheck('td', { level: 'warn', issues: null }),
      withCheck('stg', { level: 'warn', issues: {} }),
      withCheck('md', { level: 'warn' }),
      // check 本身不是对象
      withCheck('md', null),
      withCheck('td', 'warn'),
      withCheck('stg', []),
      // issue 非对象
      withCheck('md', { level: 'warn', issues: [null] }),
      withCheck('td', { level: 'warn', issues: ['not-object'] }),
      // issue 缺 key / level / text
      withCheck('md', { level: 'warn', issues: [{ level: 'warn', text: '缺 key' }] }),
      withCheck('td', { level: 'warn', issues: [{ key: 'k', text: '缺 level' }] }),
      withCheck('stg', { level: 'warn', issues: [{ key: 'k', level: 'warn' }] }),
      // issue 字段类型 / 枚举非法
      withCheck('md', { level: 'warn', issues: [{ key: 1, level: 'warn', text: 'key 非字符串' }] }),
      withCheck('td', { level: 'warn', issues: [{ key: 'k', level: 'normal', text: 'issue level 不得为 normal' }] }),
      withCheck('stg', { level: 'warn', issues: [{ key: 'k', level: 'warn', text: 1 }] }),
    ]

    for (const invalid of invalidPayloads) {
      expect(store.applyPayload(invalid)).toBe(false)
      expect(store.payload).toBeNull()
    }
  })

  it('已有旧值后非法载荷仍被忽略并保留旧值（返回 false、不抛）', () => {
    const store = useSystemAlertsStore()
    const valid = makePayload({
      evaluated_at: EVALUATED_AT + 9,
      checks: makeChecks({
        md: makeCheck({
          level: 'warn',
          issues: [{ key: 'md_not_ready', level: 'warn', text: '旧告警' }],
        }),
      }),
    })
    expect(store.applyPayload(valid)).toBe(true)
    const kept = store.payload

    const invalidPayloads: unknown[] = [
      null,
      undefined,
      'oops',
      42,
      [],
      { ...valid, positions_ready: 'yes' },
      { ...valid, evaluated_at: Number.NaN },
      { ...valid, positions_reason: 7 },
      { ...valid, positions: 'bad' },
      { ...valid, positions_ready: true, positions_reason: 'stale_reason' },
      { ...valid, positions: [null] },
      { ...valid, positions: [{ account_id: 'a', instrument_id: 'rb2601', actual_net: null, strategy_net: 1, position_diff: null, status: 'bogus' }] },
      { ...valid, checks: { md: valid.checks.md, td: valid.checks.td } },
      { ...valid, checks: { ...valid.checks, stg: { level: 'danger', issues: [] } } },
      { ...valid, checks: { ...valid.checks, md: { level: 'warn', issues: [{ key: 'k', text: '缺 level' }] } } },
      { ...valid, checks: { ...valid.checks, td: { level: 'warn', issues: [null] } } },
    ]

    for (const invalid of invalidPayloads) {
      expect(store.applyPayload(invalid)).toBe(false)
      expect(store.payload).toBe(kept)
      expect(store.payload).toEqual(valid)
    }
  })
})
