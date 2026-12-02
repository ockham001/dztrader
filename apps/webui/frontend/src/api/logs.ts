import { api } from './client'
import type {
  LogFile, LogContent, LogStats, LogAggregate,
  TimelineBucket, SetLevelResult, FlushResult,
} from '@/types/api'

/**
 * 日志**全文件扫描**类端点的超时覆盖（#572）。
 *
 * `/api/logs/stats|aggregate|timeline` 在服务端做无界全文件扫描（`read_content(...)`），
 * 7×24 运行下日志可能很大，10s 默认超时会在客户端先放弃而服务端还在扫——既误报失败，
 * 又让 dzweb 的单一 IO 线程继续背着这次扫描（ADR 0043）。因此这三处显式放宽。
 * 普通的 `/files`、`/content`、`/tail`（有 offset/limit 上界）仍用默认 10s。
 */
export const LOG_SCAN_TIMEOUT_MS = 60_000

export const logsApi = {
  files: (params?: { logger?: string; date?: string; limit?: number; offset?: number }) => {
    const query = new URLSearchParams()
    if (params?.logger) query.set('logger', params.logger)
    if (params?.date) query.set('date', params.date)
    query.set('limit', String(params?.limit ?? 30))
    query.set('offset', String(params?.offset ?? 0))
    return api.get<LogFile[]>(`/api/logs/files?${query.toString()}`)
  },

  content: (params: {
    file: string
    offset?: number
    limit?: number
    level?: string
    keyword?: string
    from?: string
    to?: string
    from_end?: boolean
  }) => {
    const query = new URLSearchParams()
    query.set('file', params.file)
    query.set('offset', String(params.offset ?? 0))
    query.set('limit', String(params.limit ?? 500))
    if (params.level) query.set('level', params.level)
    if (params.keyword) query.set('keyword', params.keyword)
    if (params.from) query.set('from', params.from)
    if (params.to) query.set('to', params.to)
    if (params.from_end) query.set('from_end', 'true')
    return api.get<LogContent>(`/api/logs/content?${query.toString()}`)
  },

  stats: (params: { file: string; from?: string; to?: string; logger?: string }) => {
    const query = new URLSearchParams()
    query.set('file', params.file)
    if (params.from) query.set('from', params.from)
    if (params.to) query.set('to', params.to)
    if (params.logger) query.set('logger', params.logger)
    return api.get<LogStats>(`/api/logs/stats?${query.toString()}`, { timeoutMs: LOG_SCAN_TIMEOUT_MS })
  },

  aggregate: (params: { file: string; level?: string; limit?: number }) => {
    const query = new URLSearchParams()
    query.set('file', params.file)
    query.set('level', params.level ?? 'error')
    query.set('limit', String(params.limit ?? 20))
    return api.get<LogAggregate[]>(`/api/logs/aggregate?${query.toString()}`, { timeoutMs: LOG_SCAN_TIMEOUT_MS })
  },

  timeline: (params: { file: string; bucket?: string }) => {
    const query = new URLSearchParams()
    query.set('file', params.file)
    query.set('bucket', params.bucket ?? 'minute')
    return api.get<TimelineBucket[]>(`/api/logs/timeline?${query.toString()}`, { timeoutMs: LOG_SCAN_TIMEOUT_MS })
  },

  setLevel: (targets: string[], level: string) =>
    api.post<{ results: SetLevelResult[] }>('/api/logs/level', { targets, level }),

  flush: (targets: string[]) =>
    api.post<{ results: FlushResult[] }>('/api/logs/flush', { targets }),
}
