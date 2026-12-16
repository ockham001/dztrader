import { describe, it, expect } from 'vitest'
import { ApiTimeoutError } from '@/api/client'
import { isFrameNotWrittenStatus } from '@/composables/orderReprice'
import {
  TD_ACCOUNT_ERROR_TEXT,
  TD_ACCOUNT_ERROR_FALLBACK,
  TD_ACCOUNT_NETWORK_ERROR_TEXT,
  TD_ACCOUNT_REQUEST_TIMEOUT_TEXT,
  tdAccountErrorCodeOf,
  tdAccountErrorStatusOf,
  tdAccountErrorText,
  tdAccountServerErrorText,
} from '../tdAccountErrors'

/**
 * 交易账户写端点失败码 → 中文文案（#251/#470；契约 rest §2.9.7）。
 *
 * 口径与 loginErrors 一致：`code` 是唯一分支依据，`error`（英文人类可读消息）不回显。
 * 这里固定三件事：全部预检码有映射、码间文案互不重复、未知码/无码回落且绝不回显 snake_case。
 */
describe('tdAccountErrors（契约 rest §2.9.7/§2.9.18 预检 code 全集）', () => {
  it('全部预检码有中文文案，且文案互不相同', () => {
    const codes = [
      'admin_required', 'invalid_gateway', 'gateway_not_running',
      'invalid_account_id', 'invalid_account_name',
      'account_exists', 'account_name_exists', 'account_not_found',
      // 账户在线守卫（契约 rest §2.9.11–§2.9.13/§2.9.18；#931 改密端点复用）
      'account_offline',
    ] as const
    const texts = codes.map(code => TD_ACCOUNT_ERROR_TEXT[code])
    for (const [index, text] of texts.entries()) {
      expect(text, `${codes[index]} 缺文案`).toBeTruthy()
      expect(text).not.toBe(codes[index])  // 不能把机器码原样当文案
    }
    expect(new Set(texts).size).toBe(codes.length)
  })

  it('按码取文案：account_exists 明确说明「已被占用」（用户才知道该换 ID）', () => {
    expect(tdAccountErrorText('account_exists')).toContain('已被占用')
    expect(tdAccountErrorText('account_exists')).toContain('账户 ID')
    expect(tdAccountErrorText('account_not_found')).toContain('不存在')
    expect(tdAccountErrorText('gateway_not_running')).toContain('未运行')
    expect(tdAccountErrorText('invalid_gateway')).toContain('交易接口')
    expect(tdAccountErrorText('admin_required')).toContain('管理员')
    expect(tdAccountErrorText('account_offline')).toContain('未就绪')
  })

  it('account_name 两码文案指向「名称」而不是「ID」（用户才知道该改哪个字段，#470 AC5）', () => {
    expect(tdAccountErrorText('account_name_exists')).toContain('账户名称')
    expect(tdAccountErrorText('account_name_exists')).toContain('已被占用')
    // 与 account_exists 是两类冲突（id 撞 id vs name 撞 id/name），文案必须可区分
    expect(tdAccountErrorText('account_name_exists')).not.toBe(TD_ACCOUNT_ERROR_TEXT.account_exists)
    expect(tdAccountErrorText('invalid_account_name')).toContain('账户名称')
    expect(tdAccountErrorText('invalid_account_name')).toContain('64 字节')
  })

  it('invalid_account_id 文案带上契约 §2.9.7 预检 4 的硬约束（用户可自查）', () => {
    const text = tdAccountErrorText('invalid_account_id')
    expect(text).toContain('账户 ID')
    expect(text).toContain('31 字节')
    // ADR 0057：字符集禁用的不只是空格与 `:`，文案必须把点号 / 路径分隔符也告知用户
    expect(text).toContain('点号')
    expect(text).toContain('路径分隔符')
  })

  it('未知码 / 非字符串 / 缺失 → 兜底文案，绝不回显 code 本身', () => {
    expect(tdAccountErrorText('some_new_code')).toBe(TD_ACCOUNT_ERROR_FALLBACK)
    expect(tdAccountErrorText(undefined)).toBe(TD_ACCOUNT_ERROR_FALLBACK)
    expect(tdAccountErrorText(null)).toBe(TD_ACCOUNT_ERROR_FALLBACK)
    expect(tdAccountErrorText(42)).toBe(TD_ACCOUNT_ERROR_FALLBACK)
    // 兜底文案里不得出现 snake_case 机器码（会泄漏内部协议到 UI）
    expect(TD_ACCOUNT_ERROR_FALLBACK).not.toMatch(/[a-z]+_[a-z]+/)
    expect(tdAccountErrorText('some_new_code')).not.toContain('some_new_code')
  })

  it('不继承原型链上的键（防 __proto__ / toString 之类被当成合法码）', () => {
    expect(tdAccountErrorText('toString')).toBe(TD_ACCOUNT_ERROR_FALLBACK)
    expect(tdAccountErrorText('__proto__')).toBe(TD_ACCOUNT_ERROR_FALLBACK)
    expect(tdAccountErrorText('constructor')).toBe(TD_ACCOUNT_ERROR_FALLBACK)
  })

  it('网络错误文案独立于 API 兜底（HTTP 层失败没有 code，不能冒充业务失败）', () => {
    expect(TD_ACCOUNT_NETWORK_ERROR_TEXT).not.toBe(TD_ACCOUNT_ERROR_FALLBACK)
    expect(TD_ACCOUNT_NETWORK_ERROR_TEXT).toContain('无法连接')
  })
})

describe('tdAccountErrorCodeOf（从 ApiError 形状取机器码）', () => {
  it('取 body.code；非字符串忽略', () => {
    expect(tdAccountErrorCodeOf({ body: { error: 'x', code: 'account_exists' } })).toBe('account_exists')
    expect(tdAccountErrorCodeOf({ body: { code: 123 } })).toBeUndefined()
    expect(tdAccountErrorCodeOf(new Error('network'))).toBeUndefined()
    expect(tdAccountErrorCodeOf(null)).toBeUndefined()
    expect(tdAccountErrorCodeOf(undefined)).toBeUndefined()
  })
})

describe('tdAccountErrorStatusOf（区分「服务端拒绝」与「没连上」）', () => {
  it('取 ApiError.status；非数字/缺失返回 undefined', () => {
    expect(tdAccountErrorStatusOf({ status: 503 })).toBe(503)
    expect(tdAccountErrorStatusOf({ status: undefined })).toBeUndefined()
    expect(tdAccountErrorStatusOf(new Error('Failed to fetch'))).toBeUndefined()
    expect(tdAccountErrorStatusOf(null)).toBeUndefined()
  })
})

describe('tdAccountServerErrorText（有响应但不带 code 的基础设施失败）', () => {
  it('503（事件通道未就绪）→ 基础设施文案，不套任何预检码文案', () => {
    const text = tdAccountServerErrorText(503)
    expect(text).toContain('暂不可用')
    // 关键：不能说成"账户已被占用"/"网关未运行"（用户会去改错地方）
    expect(text).not.toBe(TD_ACCOUNT_ERROR_TEXT.account_exists)
    expect(text).not.toBe(TD_ACCOUNT_ERROR_TEXT.gateway_not_running)
    // 也不能说成"无法连接服务器"（服务端明明回应了）
    expect(text).not.toBe(TD_ACCOUNT_NETWORK_ERROR_TEXT)
  })

  it('403 回落管理员文案；未知状态码回落通用兜底', () => {
    expect(tdAccountServerErrorText(403)).toBe(TD_ACCOUNT_ERROR_TEXT.admin_required)
    expect(tdAccountServerErrorText(418)).toBe(TD_ACCOUNT_ERROR_FALLBACK)
    expect(tdAccountServerErrorText(undefined)).toBe(TD_ACCOUNT_ERROR_FALLBACK)
  })
})

describe('请求超时（#572）：必须落进「结果不明」分支，不得被当成 HTTP 状态', () => {
  it('ApiTimeoutError 的 status 是 undefined —— #557 的对账判据依赖这一点', () => {
    // 契约 webui-ws §5 第 19 条 / orderReprice.isFrameNotWrittenStatus：
    // 「账上原封不动」只能由预检拒绝断言。若超时带一个数字 status（哪怕 408），
    // 就会被误判成「确定未写帧」→ UI 敢断言原委托还挂着 → 操作者重下 → 双敞口。
    const error = new ApiTimeoutError(10_000)
    expect(tdAccountErrorStatusOf(error)).toBeUndefined()
    expect(tdAccountErrorCodeOf(error)).toBeUndefined()
  })

  it('账户写操作的超时文案不得说「无法连接服务器」（它可能已被受理）', () => {
    // status === undefined 原先只意味着「没连上」，重试安全；有了请求超时之后，
    // 它也意味着「连上了、一直没回」——写端点可能已生效。共用网络文案会诱导重做。
    expect(TD_ACCOUNT_REQUEST_TIMEOUT_TEXT).not.toBe(TD_ACCOUNT_NETWORK_ERROR_TEXT)
    expect(TD_ACCOUNT_REQUEST_TIMEOUT_TEXT).toContain('可能已被受理')
  })

  it('isFrameNotWrittenStatus 对超时不放行', () => {
    const error = new ApiTimeoutError(10_000)
    const status = tdAccountErrorStatusOf(error)
    expect(isFrameNotWrittenStatus(status)).toBe(false)
  })
})
