import { describe, it, expect } from 'vitest'
import { ApiError, ApiTimeoutError } from '@/api/client'
import {
  DATA_BROWSER_DELETE_ADMIN_TEXT,
  DATA_BROWSER_DELETE_FALLBACK_TEXT,
  DATA_BROWSER_DELETE_REQUEST_INVALID_TEXT,
  DATA_BROWSER_DELETE_TOO_MANY_TEXT,
  DATA_BROWSER_DELETE_UNAUTHORIZED_TEXT,
  DATA_BROWSER_DELETE_UNCONFIRMED_TEXT,
  DATA_BROWSER_EPHEMERAL_DELETE_HINT,
  dataBrowserDeleteErrorText,
  dataBrowserDeleteHint,
  dataBrowserDeleteStoreUnavailableText,
  isDataBrowserDeleteOutcomeUnknown,
} from '../dataBrowserErrors'

/**
 * 数据浏览器删除失败码 → 中文文案（#700；契约 rest §2.11.4 + §4）。
 *
 * `code` / HTTP 状态是唯一分支依据：英文 `error` 与 snake_case code 一律不回显。
 * 重点固定三件事：500/超时/网络 = 「结果未确认」（不得说成已删除）；
 * 503 是**预检拒绝**（删除未执行，结论确定）；`instruments` 的删除提示不得说成永久删除。
 */
describe('dataBrowserErrors（契约 rest §2.11.4 删除错误码）', () => {
  it('403 / admin_required → 仅管理员可删除行', () => {
    expect(dataBrowserDeleteErrorText(
      new ApiError(403, { error: 'admin required', code: 'admin_required' }),
    )).toBe(DATA_BROWSER_DELETE_ADMIN_TEXT)
    expect(dataBrowserDeleteErrorText(new ApiError(403, { error: 'forbidden' })))
      .toBe(DATA_BROWSER_DELETE_ADMIN_TEXT)
  })

  it('400 too_many_rows → 提示分批（1000 行上限）', () => {
    expect(dataBrowserDeleteErrorText(
      new ApiError(400, { error: 'too many rows, split into batches', code: 'too_many_rows' }),
    )).toBe(DATA_BROWSER_DELETE_TOO_MANY_TEXT)
    expect(DATA_BROWSER_DELETE_TOO_MANY_TEXT).toContain('1000')
    expect(DATA_BROWSER_DELETE_TOO_MANY_TEXT).toContain('分批')
  })

  it('400 invalid_table / invalid_rows → 请求无效，提示刷新页面', () => {
    for (const code of ['invalid_table', 'invalid_rows']) {
      expect(dataBrowserDeleteErrorText(new ApiError(400, { error: 'bad request', code })))
        .toBe(DATA_BROWSER_DELETE_REQUEST_INVALID_TEXT)
    }
    expect(DATA_BROWSER_DELETE_REQUEST_INVALID_TEXT).toContain('刷新')
  })

  it('503 store_unavailable → 行情库不可用 + 「删除未执行」（写锁 busy 说明 15s 等待超时）', () => {
    expect(dataBrowserDeleteErrorText(
      new ApiError(503, { error: 'market db unavailable', code: 'store_unavailable', reason: 'busy' }),
    )).toContain('写锁等待超时')
    const text = dataBrowserDeleteErrorText(
      new ApiError(503, { error: 'market db unavailable', code: 'store_unavailable', reason: 'busy' }),
    )
    expect(text).toContain('删除未执行')
    // 每个 reason 都有可读中文；未知 reason 不显示 undefined
    expect(dataBrowserDeleteStoreUnavailableText('not_found')).toContain('尚未建立')
    expect(dataBrowserDeleteStoreUnavailableText('schema_mismatch')).toContain('版本')
    expect(dataBrowserDeleteStoreUnavailableText('open_failed')).toContain('打开失败')
    expect(dataBrowserDeleteStoreUnavailableText('mystery')).toContain('原因未知')
    expect(dataBrowserDeleteStoreUnavailableText(undefined)).toContain('原因未知')
  })

  it('500 delete_failed / 其它 5xx → 「结果未确认」，绝不说成已删除', () => {
    const direct = dataBrowserDeleteErrorText(
      new ApiError(500, { error: 'delete failed', code: 'delete_failed' }),
    )
    expect(direct).toBe(DATA_BROWSER_DELETE_UNCONFIRMED_TEXT)
    expect(direct).toContain('未确认')
    expect(direct).not.toContain('已删除')
    // 无 code 的 5xx（网关 / 代理）同样是结果未知
    expect(dataBrowserDeleteErrorText(new ApiError(502, { error: 'bad gateway' })))
      .toBe(DATA_BROWSER_DELETE_UNCONFIRMED_TEXT)
  })

  it('超时 / 网络失败 → 「结果未确认」（请求可能已到达服务端）', () => {
    expect(dataBrowserDeleteErrorText(new ApiTimeoutError(20_000)))
      .toBe(DATA_BROWSER_DELETE_UNCONFIRMED_TEXT)
    expect(dataBrowserDeleteErrorText(new TypeError('fetch failed')))
      .toBe(DATA_BROWSER_DELETE_UNCONFIRMED_TEXT)
  })

  it('401 / 未知 code 有兜底文案，且绝不回显英文 error 或 snake_case code', () => {
    expect(dataBrowserDeleteErrorText(new ApiError(401, { error: 'unauthorized' })))
      .toBe(DATA_BROWSER_DELETE_UNAUTHORIZED_TEXT)
    const unknown = dataBrowserDeleteErrorText(
      new ApiError(400, { error: 'weird', code: 'some_new_code' }),
    )
    expect(unknown).toBe(DATA_BROWSER_DELETE_FALLBACK_TEXT)
    expect(unknown).not.toContain('some_new_code')
    expect(unknown).not.toContain('weird')
  })
})

describe('删除结果是否「未确认」（决定是否自动刷新列表，且永不重试删除）', () => {
  it('500 delete_failed / 超时 / 网络 = 未确认', () => {
    expect(isDataBrowserDeleteOutcomeUnknown(
      new ApiError(500, { error: 'delete failed', code: 'delete_failed' }),
    )).toBe(true)
    expect(isDataBrowserDeleteOutcomeUnknown(new ApiTimeoutError(20_000))).toBe(true)
    expect(isDataBrowserDeleteOutcomeUnknown(new TypeError('fetch failed'))).toBe(true)
  })

  it('503 store_unavailable 是预检拒绝（删除未执行）：不需要刷新', () => {
    expect(isDataBrowserDeleteOutcomeUnknown(
      new ApiError(503, { error: 'market db unavailable', code: 'store_unavailable', reason: 'busy' }),
    )).toBe(false)
  })

  it('4xx 预检/参数错误：结论确定，不触发刷新', () => {
    expect(isDataBrowserDeleteOutcomeUnknown(
      new ApiError(403, { error: 'admin required', code: 'admin_required' }),
    )).toBe(false)
    expect(isDataBrowserDeleteOutcomeUnknown(
      new ApiError(400, { error: 'too many rows', code: 'too_many_rows' }),
    )).toBe(false)
  })
})

describe('删除语义提示（契约 rest §2.11.5 语义不对称）', () => {
  it('instruments 提示「td 下次同步会写回」——不得说成永久删除', () => {
    expect(dataBrowserDeleteHint('instruments')).toBe(DATA_BROWSER_EPHEMERAL_DELETE_HINT)
    expect(DATA_BROWSER_EPHEMERAL_DELETE_HINT).toContain('td 下次全量同步')
    expect(DATA_BROWSER_EPHEMERAL_DELETE_HINT).toContain('写回')
    expect(DATA_BROWSER_EPHEMERAL_DELETE_HINT).not.toContain('永久')
  })

  it('三张小节表与未知表不显示该提示（其删除是持久的，提示会误导）', () => {
    for (const table of [
      'trading_sessions',
      'trading_session_segments',
      'auction_windows',
      'future_table',
      '',
    ]) {
      expect(dataBrowserDeleteHint(table)).toBe('')
    }
  })
})
