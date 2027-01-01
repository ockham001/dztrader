import { describe, it, expect } from 'vitest'
import { mergeTdRows } from '../tdListStore'
import type { TdListRow } from '../tdListStore'

/**
 * 有界列表合并的**唯一实现**（契约 webui-ws §5 第 8/9 条 + ADR 0043 决策 7 有界窗口）。
 *
 * 委托与成交的 `mergeOrderRows` / `mergeTradeRows` 都是本函数的薄委托，差别只在 `keyOf`。
 * 本套钉住通用口径本身；两份配置的行为一致性由各自既有 spec 继续保证。
 */

/** 最小行形态：合并只读 seq/sort_key 与 keyOf 用到的字段；`id` 是纯数值业务键 */
interface Row extends TdListRow {
  id: number
  tag: string
}

function row(id: number, overrides: Partial<Row> = {}): Row {
  return {
    id,
    account_id: 'acc_a',
    date: '20260808',
    seq: id,
    sort_key: `k-${String(id).padStart(6, '0')}`,
    tag: `t${id}`,
    ...overrides,
  }
}

/** 委托口径：数值业务键 */
const numKey = (r: Row): number => r.id
/** 成交口径：字符串业务键 */
const strKey = (r: Row): string => r.tag

/**
 * 归属字段（`strategy_id`）是**普通行字段**：合并只按「同键 seq 大者胜」，不存在针对外部单或
 * 空串的合并特判（#789 删除了原先的「空串不覆盖基线」守卫——外部单的归属在 td 侧帧构造时就
 * 写作保留值 `/external`，WS 增量与 REST 基线第一次就同值，守卫已失去存在理由）。
 */
describe('mergeTdRows · 归属字段（strategy_id）按 seq 大者胜参与合并', () => {
  interface StrategyRow extends Row {
    strategy_id: string
  }

  function srow(id: number, strategyId: string, overrides: Partial<StrategyRow> = {}): StrategyRow {
    return { ...row(id), strategy_id: strategyId, ...overrides }
  }

  it('增量帧自身已带保留值：不依赖基线已存在', () => {
    // 帧构造归一后，首次增量推送的 `strategy_id` 就是 `/external`——合并时既没有基线可保护、
    // 也不需要保护，可见结果与「基线已存在」时一致（这正是「不用刷新页面」的用户可见判据）。
    const merged = mergeTdRows<StrategyRow>([], [srow(7, '/external', { seq: 20 })], 100, numKey)

    expect(merged).toHaveLength(1)
    expect(merged[0].strategy_id).toBe('/external')
  })

  it('新行 strategy_id 非空时正常覆盖（策略 ID 改写要能生效）', () => {
    const base = srow(1, '/manual', { seq: 10 })
    const incoming = srow(1, 'stg_demo', { seq: 20 })
    const merged = mergeTdRows<StrategyRow>([base], [incoming], 100, numKey)

    expect(merged[0].strategy_id).toBe('stg_demo')
  })

  it('基线本身是空串时，新行的非空值照常写入', () => {
    const base = srow(1, '', { seq: 10 })
    const incoming = srow(1, '/manual', { seq: 20 })
    const merged = mergeTdRows<StrategyRow>([base], [incoming], 100, numKey)

    expect(merged[0].strategy_id).toBe('/manual')
  })

  it('空串新行照常按 seq 大者胜覆盖（合并层不再有任何归属特判）', () => {
    // 反向钉住守卫已删除：合并只比较 seq，不解读 `strategy_id` 的取值——「外部单空串」不再是
    // 前端概念，帧侧保证不会再出现该形态（后端用例 `*NormalizesStrategyIdAtFrameConstruction`）。
    const base = srow(1, '/external', { seq: 10 })
    const incoming = srow(1, '', { seq: 20 })
    const merged = mergeTdRows<StrategyRow>([base], [incoming], 100, numKey)

    expect(merged[0].strategy_id).toBe('')
    expect(merged[0].seq).toBe(20)
  })

  it('行上没有 strategy_id 字段时原样走 seq 大者胜（合并算法不假设行类型）', () => {
    const merged = mergeTdRows([row(1, { seq: 10 })], [row(1, { seq: 20, tag: 'new' })], 100, numKey)
    expect(merged[0].tag).toBe('new')
  })
})

describe('mergeTdRows · 去重与 seq 大者胜（契约 webui-ws §5 第 8 条）', () => {
  it('同业务键只在 seq 更大时覆盖，与到达顺序无关', () => {
    const newer = row(1, { seq: 20, tag: 'newer' })
    const older = row(1, { seq: 10, tag: 'older' })

    expect(mergeTdRows([newer], [older], 100, numKey)[0].tag).toBe('newer')
    expect(mergeTdRows([older], [newer], 100, numKey)[0].tag).toBe('newer')
  })

  it('seq 相等视为重复消息，保留先到者', () => {
    const first = row(1, { seq: 7, tag: 'first' })
    const second = row(1, { seq: 7, tag: 'second' })
    expect(mergeTdRows([first], [second], 100, numKey)[0].tag).toBe('first')
  })

  it('业务键不同则两条都保留（去重只按 keyOf，不看内容）', () => {
    expect(mergeTdRows([row(1)], [row(2)], 100, numKey)).toHaveLength(2)
  })

  it('keyOf 决定去重粒度：不同 id 但 keyOf 相同 → 合并成一条', () => {
    const sameKey = (): string => 'same'
    const merged = mergeTdRows([row(1)], [row(2, { seq: 99 })], 100, sameKey)
    expect(merged).toHaveLength(1)
    expect(merged[0].seq).toBe(99)
  })

  it('空增量直接返回 existing 副本（不共享引用）', () => {
    const existing = [row(1), row(2)]
    const merged = mergeTdRows(existing, [], 100, numKey)
    expect(merged).toEqual(existing)
    expect(merged).not.toBe(existing)
  })

  it('纯函数：不修改入参数组', () => {
    const existing = [row(1)]
    const incoming = [row(2)]
    mergeTdRows(existing, incoming, 100, numKey)
    expect(existing).toHaveLength(1)
    expect(incoming).toHaveLength(1)
  })
})

describe('mergeTdRows · sort_key 字符串降序（契约 rest §2.9.6）', () => {
  it('结果按 sort_key 字符串降序（首项最大），不是简单前插', () => {
    const merged = mergeTdRows(
      [row(10, { sort_key: 'b' }), row(5, { sort_key: 'a' })],
      [row(8, { sort_key: 'a5' })],
      100,
      numKey,
    )
    expect(merged.map(r => r.sort_key)).toEqual(['b', 'a5', 'a'])
  })
})

describe('mergeTdRows · sort_key 相同时按业务键降序（tie-break 类型分派）', () => {
  it('keyOf 返回 number → 数值降序（委托口径：order_id 大者在前）', () => {
    const merged = mergeTdRows(
      [row(1, { sort_key: 'k' }), row(3, { sort_key: 'k' })],
      [row(2, { sort_key: 'k' })],
      100,
      numKey,
    )
    expect(merged.map(r => r.id)).toEqual([3, 2, 1])
  })

  it('keyOf 返回 string → 字典降序（成交口径：复合业务键大者在前）', () => {
    const merged = mergeTdRows(
      [row(1, { sort_key: 'k', tag: 'a' }), row(3, { sort_key: 'k', tag: 'c' })],
      [row(2, { sort_key: 'k', tag: 'b' })],
      100,
      strKey,
    )
    expect(merged.map(r => r.tag)).toEqual(['c', 'b', 'a'])
  })

  it('字符串键按字典序比较而非数值长度（"t9" > "t10"）', () => {
    const merged = mergeTdRows(
      [row(1, { sort_key: 'k', tag: 't10' })],
      [row(2, { sort_key: 'k', tag: 't9' })],
      100,
      strKey,
    )
    expect(merged.map(r => r.tag)).toEqual(['t9', 't10'])
  })

  it('数值键按数值而非字典序（"10" 字典序小于 "9"，数值 10 更大）', () => {
    // 若实现误用 String() 比较，会得到 [10, 9]，本用例即失败
    const merged = mergeTdRows(
      [row(9, { sort_key: 'k' })],
      [row(10, { sort_key: 'k' })],
      100,
      numKey,
    )
    expect(merged.map(r => r.id)).toEqual([10, 9])
  })
})

describe('mergeTdRows · 有界窗口截断（ADR 0043 决策 7）', () => {
  it('超出容量时丢弃 sort_key 最小的行（= 最旧）', () => {
    const existing = Array.from({ length: 5 }, (_, i) => row(i + 1))
    const merged = mergeTdRows(existing, [row(99)], 5, numKey)

    expect(merged).toHaveLength(5)
    expect(merged[0]).toEqual(row(99))
    expect(merged.some(r => r.id === 1)).toBe(false)
  })

  it('正好等于容量时不截断（边界：不是 >= 就删）', () => {
    const existing = Array.from({ length: 4 }, (_, i) => row(i + 1))
    expect(mergeTdRows(existing, [row(99)], 5, numKey)).toHaveLength(5)
  })
})

// ===== #1370：preserveOrder（游标分页表服务端排序保持响应源顺序；缺省 false 行为不变）=====
describe('mergeTdRows · preserveOrder（#1370：服务端排序保持源顺序）', () => {
  it('existing 为空：按 incoming 顺序返回（不按 sort_key 重排）', () => {
    const incoming = [row(3, { sort_key: 'a' }), row(1, { sort_key: 'c' }), row(2, { sort_key: 'b' })]
    const merged = mergeTdRows([], incoming, 100, numKey, true)
    expect(merged.map(r => r.id)).toEqual([3, 1, 2])
  })

  it('追加下一页：existing 保持原顺序，新行按 incoming 顺序追加（即使 sort_key 更大）', () => {
    const existing = [row(5, { sort_key: 'a' }), row(4, { sort_key: 'b' })]
    const incoming = [row(1, { sort_key: 'z' }), row(2, { sort_key: 'y' })]
    const merged = mergeTdRows(existing, incoming, 100, numKey, true)
    expect(merged.map(r => r.id)).toEqual([5, 4, 1, 2])
  })

  it('去重 seq 大者胜且已存在行保位；新键按 incoming 顺序追加', () => {
    const existing = [row(1, { seq: 10, tag: 'old' }), row(2, { seq: 10 })]
    const incoming = [
      row(3, { seq: 5 }), // 新键：按 incoming 顺序追加
      row(1, { seq: 20, tag: 'new' }), // 已有键 seq 更大：覆盖但保位（仍在首位）
      row(2, { seq: 5, tag: 'older' }), // 已有键 seq 更小：保留旧行
    ]
    const merged = mergeTdRows(existing, incoming, 100, numKey, true)
    expect(merged.map(r => r.id)).toEqual([1, 2, 3])
    expect(merged[0].tag).toBe('new')
    expect(merged[0].seq).toBe(20)
    expect(merged[1].seq).toBe(10)
    expect(merged[1].tag).toBe('t2')
  })

  it('容量截断保留前 capacity 行（不按 sort_key 淘汰）：existing 原序头部 + incoming 追加尾部', () => {
    const existing = [row(4, { sort_key: 'a' }), row(3, { sort_key: 'b' }), row(2, { sort_key: 'c' })]
    const incoming = [row(1, { sort_key: 'z' })]
    const merged = mergeTdRows(existing, incoming, 3, numKey, true)
    expect(merged.map(r => r.id)).toEqual([4, 3, 2])
    // 同输入在默认模式按 sort_key 降序：[1, 2, 3]（保留排序头部而非源顺序头部）
    expect(mergeTdRows(existing, incoming, 3, numKey).map(r => r.id)).toEqual([1, 2, 3])
  })

  it('缺省 preserveOrder=false：保持既有按 sort_key 降序语义（默认调用不变）', () => {
    const merged = mergeTdRows(
      [row(1, { sort_key: 'a' }), row(2, { sort_key: 'c' })],
      [row(3, { sort_key: 'b' })],
      100,
      numKey,
    )
    expect(merged.map(r => r.id)).toEqual([2, 3, 1])
  })
})
