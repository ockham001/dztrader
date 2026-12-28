import { defineStore } from 'pinia'
import { ref, computed, watch } from 'vue'
import { logsApi } from '@/api/logs'
import { useSystemStore } from '@/stores/system'
import { useProcessStore } from '@/stores/process'
import { processCategory } from '@/composables/processNaming'
import { usePending } from '@/composables/usePending'
import { registerDataRecoverySource } from '@/composables/dataRecovery'
import type {
  LogFile, LogLine, LogStats, LogAggregate,
  TimelineBucket, LogProcess, LogLevel,
} from '@/types/api'

// 进程控制 pending 迁移 usePending（设计 §5.3，契约 webui-ws §5）：
// - key: logs:{name}:set_level（按进程名，行内控件禁用 + 独立「设置中…」等待态）
// - minPendingMs: 300 防闪烁
// - set_level: RTN 驱动 --SET 后 pending，以对应实例的 log_config 推送
//   （applyLogConfig resolve）清除；HTTP ok=false 无 RTN 会来，立即 fail
// - flush: FLUSH 无反馈，前端不设 pending——flushProcess 直接调用返回布尔
//   （HTTP 异常按失败），不经 usePending，无 flush pending 键（行级 flush 按钮不 spin，属预期）
// - timeout: 10_000 兜底（超时清 + toast）
const MIN_PENDING_MS = 300
const CONTROL_TIMEOUT_MS = 10_000

export const LOG_LEVELS: LogLevel[] = ['trace', 'debug', 'info', 'warning', 'error', 'critical', 'off']
const FILE_PAGE_SIZE = 30

/** 日志页四个筛选条件的键（#853：窄屏收进「筛选」按钮后，徽标与 chips 都按它派生） */
export type LogFilterKey = 'logger' | 'date' | 'level' | 'keyword'

/** 一条已生效的筛选条件（chips 展示 + 单条移除用） */
export interface ActiveLogFilter {
  key: LogFilterKey
  /** 可读文案（含当前取值）；同时用作移除按钮的 aria-label 片段 */
  label: string
}

// 日志领域独立 pending 实例（P3：本领域无跨 store 交互，独立空间）。
// 模块级单例导出供 store 与 spec 共享同一实例（可重置/可断言）。
export const logPending = usePending()

export const useLogsStore = defineStore('logs', () => {
  // 系统信息 store：提供后端自身进程名（system.init 拉取一次），用于 deriveType 判定 WebUI。
  // 注意 system.init() 与 WS 快照存在竞态（contract：/api/system/info 未返回时快照先到），
  // 见下方 watch —— 进程名就绪后重算既有列表的 type。
  const system = useSystemStore()
  // 进程配置镜像（process_config）：策略条目以 `category == "strategy"` 为唯一判据（契约
  // process ProcessConfig，#1005），deriveType 据此推导「策略」；到达/变化时重算既有列表。
  const processStore = useProcessStore()

  /// 是否已初始化（日志页曾加载 / 已有数据请求，首次失败也算）；未初始化不参与重连刷新（#1236）
  const initialized = ref(false)

  // === Tab state ===
  const browserTab = ref<'viewer' | 'analysis'>('viewer')

  // === File list ===
  const files = ref<LogFile[]>([])
  const filesLoading = ref(false)
  const selectedFile = ref<string>('')
  const selectedLogger = ref<string>('')
  const fileLoggerFilter = ref<string>('')
  const fileDateFilter = ref<string>('')
  const fileOffset = ref(0)
  const filesHasMore = ref(true)

  // === Content ===
  const lines = ref<LogLine[]>([])
  const totalLines = ref(0)
  const contentLoading = ref(false)
  const levelFilter = ref<string>('info')
  const keyword = ref('')
  const tailEnabled = ref(false)

  // === Stats ===
  const stats = ref<LogStats | null>(null)
  /** `stats` 属于哪个文件——空态归因拿它比对，避免切文件瞬间用上一文件的行数下结论 */
  const statsFile = ref<string>('')
  const statsLoading = ref(false)

  // === Aggregate ===
  const aggregate = ref<LogAggregate[]>([])
  const aggregateLoading = ref(false)
  const expandedPatterns = ref<Set<string>>(new Set())

  // === Timeline ===
  const timeline = ref<TimelineBucket[]>([])
  const timelineLoading = ref(false)
  const timelineBucket = ref<'minute' | 'hour' | 'day'>('minute')

  // === Process control ===
  const processes = ref<LogProcess[]>([])

  const { pending, run, resolve, fail } = logPending

  // === Computed ===
  const loggerOptions = computed(() => {
    const set = new Set(files.value.map(f => f.logger))
    return Array.from(set)
  })

  /// 「全部 Logger」+ 选项的唯一一份：桌面侧栏与窄屏筛选弹层共用（#853），
  /// 不各写一套占位项（同一事实两处定义会在改文案时漂移）。
  const loggerFilterItems = computed<{ value: string; label: string }[]>(() => [
    { value: '', label: '全部 Logger' },
    ...loggerOptions.value.map(log => ({ value: log, label: log })),
  ])

  /// 已生效的筛选条件（#853）：顺序固定为「文件条件在前、内容条件在后」，
  /// 与窄屏按钮徽标计数、chips 行、空态判定共用同一份口径。
  /// 级别默认 info 也是生效条件——它是真的在筛，界面不该假装没筛。
  const activeFilters = computed<ActiveLogFilter[]>(() => {
    const out: ActiveLogFilter[] = []
    if (fileLoggerFilter.value) out.push({ key: 'logger', label: `Logger：${fileLoggerFilter.value}` })
    if (fileDateFilter.value) out.push({ key: 'date', label: `日期：${fileDateFilter.value}` })
    if (levelFilter.value) out.push({ key: 'level', label: `级别 ≥ ${levelFilter.value}` })
    if (keyword.value) out.push({ key: 'keyword', label: `关键字：${keyword.value}` })
    return out
  })

  /// 文件列表是否被筛选（logger / 日期）：文件列表空态据此区分「筛得太窄」与「本来就没有文件」
  const hasFileFilters = computed(
    () => fileLoggerFilter.value !== '' || fileDateFilter.value !== '',
  )

  /// 内容筛选（级别 / 关键字）是否生效：日志行空态据此区分「筛选过窄」与「文件没内容」。
  /// 与 `activeFilters` 同一组判据，不另写一份（再加条件时只改这里）。
  const hasContentFilters = computed(
    () => levelFilter.value !== '' || keyword.value !== '',
  )

  // === Actions ===
  async function loadFiles(reset = false): Promise<void> {
    initialized.value = true
    if (reset) {
      fileOffset.value = 0
      filesHasMore.value = true
    }
    if (!filesHasMore.value && !reset) return
    filesLoading.value = true
    try {
      const newFiles = await logsApi.files({
        logger: fileLoggerFilter.value || undefined,
        date: fileDateFilter.value || undefined,
        limit: FILE_PAGE_SIZE,
        offset: fileOffset.value,
      })
      if (reset) {
        files.value = newFiles
      } else {
        files.value = [...files.value, ...newFiles]
      }
      filesHasMore.value = newFiles.length >= FILE_PAGE_SIZE
      fileOffset.value += newFiles.length
    } catch {
      if (reset) files.value = []
    } finally {
      filesLoading.value = false
    }
  }

  /// 文件筛选（logger / 日期）的**唯一实现**：桌面侧栏与窄屏弹层都调它（#853）。
  /// 筛选变化从首页重拉（loadFiles(true)），与侧栏既有行为一致。
  async function applyFileLoggerFilter(value: string): Promise<void> {
    fileLoggerFilter.value = value
    await loadFiles(true)
  }

  async function applyFileDateFilter(value: string): Promise<void> {
    fileDateFilter.value = value
    await loadFiles(true)
  }

  /// 两个文件筛选一起清空（列表空态「清除筛选」用）：只发一次列表请求
  async function clearFileFilters(): Promise<void> {
    fileLoggerFilter.value = ''
    fileDateFilter.value = ''
    await loadFiles(true)
  }

  /// 刷新文件列表，保持当前已加载数量和选中状态
  async function refreshFiles(): Promise<void> {
    initialized.value = true
    const savedSelected = selectedFile.value
    const savedOffset = fileOffset.value
    const fetchLimit = Math.max(FILE_PAGE_SIZE, savedOffset)
    filesLoading.value = true
    try {
      const newFiles = await logsApi.files({
        logger: fileLoggerFilter.value || undefined,
        date: fileDateFilter.value || undefined,
        limit: fetchLimit,
        offset: 0,
      })
      files.value = newFiles
      fileOffset.value = newFiles.length
      filesHasMore.value = newFiles.length >= fetchLimit
      // 选中文件不在列表中则清空选中（右侧内容保持不动）
      if (savedSelected && !newFiles.some(f => f.path === savedSelected)) {
        selectedFile.value = ''
        selectedLogger.value = ''
      }
    } catch {
      // 保持原有列表不变
    } finally {
      filesLoading.value = false
    }
  }

  async function selectFile(path: string, logger: string): Promise<void> {
    initialized.value = true
    selectedFile.value = path
    selectedLogger.value = logger
    await loadContent()
  }

  /// 当前选中文件的内容查询参数（loadContent 与重连静默重载共用同一口径）
  function contentQuery() {
    return {
      file: selectedFile.value,
      limit: 500,
      from_end: true,
      level: levelFilter.value || undefined,
      keyword: keyword.value || undefined,
    }
  }

  async function loadContent(): Promise<void> {
    if (!selectedFile.value) return
    initialized.value = true
    contentLoading.value = true
    try {
      const content = await logsApi.content(contentQuery())
      lines.value = content.lines
      totalLines.value = content.total
    } catch {
      lines.value = []
      totalLines.value = 0
    } finally {
      contentLoading.value = false
    }
  }

  /// 重连数据面恢复（#1236 / ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条）：
  /// 先刷新文件列表（refreshFiles：保留已加载数量 / 筛选 / 选中，失败保留旧列表），
  /// 再静默重读当前选中文件的内容：不置 contentLoading、失败保留旧 lines/totalLines
  /// （与 #1235 静默刷新口径一致，不清空已显示数据）。
  async function refreshOnReconnect(): Promise<void> {
    await refreshFiles()
    if (!selectedFile.value) return
    const file = selectedFile.value
    try {
      const content = await logsApi.content(contentQuery())
      // 请求在途期间选中被清空 / 切换：旧结果不覆盖当前查看内容
      if (selectedFile.value !== file) return
      lines.value = content.lines
      totalLines.value = content.total
    } catch {
      // 失败保留旧 lines / totalLines
    }
  }

  async function loadStats(): Promise<void> {
    const file = selectedFile.value
    if (!file) return
    statsLoading.value = true
    try {
      stats.value = await logsApi.stats({ file })
      statsFile.value = file
    } catch {
      stats.value = null
      statsFile.value = ''
    } finally {
      statsLoading.value = false
    }
  }

  async function loadAggregate(): Promise<void> {
    if (!selectedFile.value) return
    aggregateLoading.value = true
    try {
      aggregate.value = await logsApi.aggregate({ file: selectedFile.value })
    } catch {
      aggregate.value = []
    } finally {
      aggregateLoading.value = false
    }
  }

  async function loadTimeline(): Promise<void> {
    if (!selectedFile.value) return
    timelineLoading.value = true
    try {
      timeline.value = await logsApi.timeline({
        file: selectedFile.value,
        bucket: timelineBucket.value,
      })
    } catch {
      timeline.value = []
    } finally {
      timelineLoading.value = false
    }
  }

  async function loadAnalysisData(): Promise<void> {
    await Promise.all([loadStats(), loadAggregate(), loadTimeline()])
  }

  /// 按进程名与 process_config 推导类型（与后端旧 GET /api/logs/processes 的 type 逻辑一致）：
  /// 类别判定唯一实现见 composables/processNaming.ts（顶栏服务徽章聚合 #199 共用同一规则）。
  /// 策略条目以 process_config 的 `category == "strategy"` 为唯一判据（#1005），不按前缀判定。
  /// WebUI 进程名可重命名部署、无法按名字模式判定，故用 system.isSelf 单独识别
  /// （快照与 /api/system/info 的竞态修复见下方 watch）。
  function deriveType(name: string): string {
    if (system.isSelf(name)) return 'WebUI'
    switch (processCategory(name, processStore.configs[name])) {
      case 'master': return '主进程'
      case 'md': return '行情源'
      case 'td': return '交易'
      case 'sysmon': return '系统监控'
      case 'strategy': return '策略'
      default: return '未知'
    }
  }

  /// 从 WS 全量镜像快照重建进程列表（连接/重连时由后端推送）
  /// mirror 结构: { instance_id: { log_config: { level, flush_on } } }
  function applySnapshot(mirror: Record<string, { log_config?: { level?: string } }>): void {
    const list: LogProcess[] = []
    for (const [name, inst] of Object.entries(mirror)) {
      list.push({
        name,
        type: deriveType(name),
        level: inst.log_config?.level ?? '',
      })
    }
    processes.value = list
    // 契约 webui-ws §6"并清 pending"：快照是建连时刻的权威状态——
    // 断连期间挂起的 set_level pending 由快照兜底清除（usePending M2 守卫：无该 key 时 no-op）
    for (const p of list) {
      resolve(`logs:${p.name}:set_level`)
    }
  }

  /// 单实例 log_config 增量更新（RTN_LOG_CONFIG → WS log_config 推送）
  function applyLogConfig(instanceId: string, config: { level?: string }): void {
    const idx = processes.value.findIndex(p => p.name === instanceId)
    const level = config.level ?? ''
    if (idx !== -1) {
      processes.value[idx] = { ...processes.value[idx], level }
    } else {
      // 快照之后新出现的进程：补一行
      processes.value.push({ name: instanceId, type: deriveType(instanceId), level })
    }
    // 契约 log: log_config 推送到达 = 生效信号，清 set_level pending
    resolve(`logs:${instanceId}:set_level`)
  }

  /// 竞态修复：`/api/system/info`（system.init）与 WS 全量快照并行——
  /// 快照先到时 `deriveType` 还拿不到后端自身进程名，WebUI 行会落到「未知」，
  /// 而后续增量只更新 level 不重算 type（要刷新/重连才恢复）。
  /// 进程名就绪（或变化）时对既有列表重跑 deriveType；推导是幂等的，重复执行无副作用。
  watch(() => system.processName, () => {
    if (processes.value.length === 0) return
    processes.value = processes.value.map(p => ({ ...p, type: deriveType(p.name) }))
  })

  /// 竞态修复：process_config 全量镜像与 WS 日志快照并行——快照先到时策略条目的 category
  /// 尚未到达，策略行会落到「未知」，而后续增量只更新 level 不重算 type（要刷新/重连才恢复）。
  /// process_config 到达/变化（applyProcessConfig 整体替换 configs）时对既有列表重跑
  /// deriveType；推导是幂等的，重复执行无副作用。
  watch(() => processStore.configs, () => {
    if (processes.value.length === 0) return
    processes.value = processes.value.map(p => ({ ...p, type: deriveType(p.name) }))
  })

  /// Append a new line from WebSocket log_line push (real-time tail)
  function appendLogLine(line: LogLine): void {
    lines.value.push(line)
    if (lines.value.length > 10000) {
      lines.value.splice(0, lines.value.length - 10000)
    }
    totalLines.value++
  }

  /// 契约 log: SET 后 pending，以对应实例的 log_config 推送（applyLogConfig）清除；
  /// HTTP ok=false（未写入事件通道）时无 RTN 会来，立即 fail；超时 10s 兜底 toast。
  /// 级别显示不乐观更新，由推送驱动（RTN 成功=新值/失败=回滚旧值）。
  async function setProcessLevel(name: string, level: string): Promise<boolean> {
    const key = `logs:${name}:set_level`
    const resp = await run(
      key,
      () => logsApi.setLevel([name], level),
      { minPendingMs: MIN_PENDING_MS, timeout: CONTROL_TIMEOUT_MS, opLabel: `${name} 日志级别设置` },
    )
    if (!resp) return false  // HTTP 失败/超时：usePending 已清 pending
    const result = resp.results.find(r => r.name === name)
    if (!result?.ok) {
      fail(key)  // 未写入事件通道：无 RTN，立即清
      return false
    }
    return true
  }

  /// 契约 log: FLUSH 无反馈——前端不设 pending，直接调用返回布尔（HTTP 异常按失败）。
  async function flushProcess(name: string): Promise<boolean> {
    try {
      const resp = await logsApi.flush([name])
      return resp.results.find(r => r.name === name)?.ok ?? false
    } catch {
      return false
    }
  }

  function togglePatternExpanded(pattern: string): void {
    if (expandedPatterns.value.has(pattern)) {
      expandedPatterns.value.delete(pattern)
    } else {
      expandedPatterns.value.add(pattern)
    }
  }

  function setTailEnabled(enabled: boolean): void {
    tailEnabled.value = enabled
  }

  function isProcessPending(name: string): boolean {
    // flush 不设 pending（契约 log）；仅 set_level 挂起时视为 pending（行内控件禁用 + 等待态）
    return !!pending[`logs:${name}:set_level`]
  }

  // 重连数据面恢复（#1236 / ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条）：
  // 日志页已初始化（曾被打开 / 已发起过数据请求）时刷新列表与当前文件内容；未打开不请求。
  registerDataRecoverySource({
    id: 'logs',
    isInitialized: () => initialized.value,
    refresh: refreshOnReconnect,
  })

  return {
    // State
    initialized, browserTab, files, filesLoading, selectedFile, selectedLogger, fileLoggerFilter,
    fileDateFilter,
    filesHasMore, lines, totalLines, contentLoading, levelFilter,
    keyword, tailEnabled, stats, statsFile, statsLoading, aggregate, aggregateLoading,
    expandedPatterns, timeline, timelineLoading, timelineBucket,
    processes,
    // Computed
    loggerOptions, loggerFilterItems, activeFilters, hasFileFilters, hasContentFilters,
    // Actions
    loadFiles, applyFileLoggerFilter, applyFileDateFilter, clearFileFilters,
    refreshFiles, selectFile, loadContent, loadStats, loadAggregate,
    loadTimeline, loadAnalysisData, applySnapshot, applyLogConfig, appendLogLine,
    setProcessLevel, flushProcess,
    togglePatternExpanded, setTailEnabled, isProcessPending,
  }
})
