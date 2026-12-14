// 通知元信息行「时间 · 账户 · 来源」的唯一实现（#845，父 spec #842「通知的账户身份」）。
//
// 账户段四种输入各一例（父 spec Testing Decisions 点名的四种）：`account_id` 缺失 /
// 展示名为空 / 展示名等于 ID / 两者不同。期望值全部是**手写字面量**——不拿实现自己的
// 输出当 oracle（否则断言恒真，review-checklist §2.2）。
import { describe, it, expect } from 'vitest'
import { notifyMetaSegments, notifyMetaText } from '../notifyMeta'

const TIME = '3 分钟前'
const SOURCE = 'dztd_ctp'
const ACCOUNT_ID = '00001'
const ACCOUNT_NAME = '我的主账户'

describe('#845 notifyMetaSegments 元信息段', () => {
  it('account_id 缺失（进程级通知）→ 账户段整段不渲染，也不回落成来源名', () => {
    const item = { time: TIME, source: SOURCE }
    expect(notifyMetaSegments(item)).toEqual([TIME, SOURCE])
    // 回落成来源名会渲染成两段相同文本（`dztd_ctp · dztd_ctp`）——两个字段语义不同，不得混用
    expect(notifyMetaText(item)).toBe('3 分钟前 · dztd_ctp')
  })

  it('展示名为空 → 回落显示账户 ID', () => {
    expect(notifyMetaSegments({ time: TIME, accountId: ACCOUNT_ID, accountName: '', source: SOURCE }))
      .toEqual([TIME, ACCOUNT_ID, SOURCE])
    // 全空白与缺省同义（与 `tdAccounts.displayName` 的 trim 口径一致）
    expect(notifyMetaSegments({ time: TIME, accountId: ACCOUNT_ID, source: SOURCE }))
      .toEqual([TIME, ACCOUNT_ID, SOURCE])
  })

  it('展示名与账户 ID 相同 → 只显示一次', () => {
    const text = notifyMetaText({
      time: TIME, accountId: ACCOUNT_ID, accountName: ACCOUNT_ID, source: SOURCE,
    })
    expect(text).toBe('3 分钟前 · 00001 · dztd_ctp')
    // 「只显示一次」的可观测断言：ID 在整行里恰好出现一次（拼接成「00001（00001）」会变 2 次）
    expect(text.split(ACCOUNT_ID)).toHaveLength(2)
  })

  it('展示名与账户 ID 不同 → 显示展示名，且不把 ID 再拼一遍', () => {
    const item = {
      time: TIME, accountId: ACCOUNT_ID, accountName: ACCOUNT_NAME, source: SOURCE,
    }
    expect(notifyMetaSegments(item)).toEqual([TIME, ACCOUNT_NAME, SOURCE])
    const text = notifyMetaText(item)
    expect(text).toBe('3 分钟前 · 我的主账户 · dztd_ctp')
    expect(text).not.toContain(ACCOUNT_ID)
  })

  it('展示名去首尾空白（与账户展示名单一入口同口径）', () => {
    expect(notifyMetaText({
      time: TIME, accountId: ACCOUNT_ID, accountName: `  ${ACCOUNT_NAME}  `, source: SOURCE,
    })).toBe('3 分钟前 · 我的主账户 · dztd_ctp')
  })

  it('来源缺失时只有时间与账户两段', () => {
    expect(notifyMetaSegments({
      time: TIME, accountId: ACCOUNT_ID, accountName: ACCOUNT_NAME,
    })).toEqual([TIME, ACCOUNT_NAME])
  })

  it('来源为空串按缺失处理（不留行末空段）', () => {
    expect(notifyMetaText({
      time: TIME, accountId: ACCOUNT_ID, accountName: ACCOUNT_NAME, source: '',
    })).toBe('3 分钟前 · 我的主账户')
  })

  it('段落顺序固定为「时间 · 账户 · 来源」', () => {
    const segments = notifyMetaSegments({
      time: TIME, accountId: ACCOUNT_ID, accountName: ACCOUNT_NAME, source: SOURCE,
    })
    expect(segments[0]).toBe(TIME)
    expect(segments[1]).toBe(ACCOUNT_NAME)
    expect(segments[segments.length - 1]).toBe(SOURCE)
  })

  it('时间段原样透传：绝对时间 / 相对时间由调用方决定，本函数不改写', () => {
    expect(notifyMetaSegments({ time: '12-14 18:20:00', accountId: ACCOUNT_ID, source: SOURCE }))
      .toEqual(['12-14 18:20:00', ACCOUNT_ID, SOURCE])
  })
})
