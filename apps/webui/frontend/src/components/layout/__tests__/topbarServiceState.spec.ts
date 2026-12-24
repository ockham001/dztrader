import { describe, it, expect } from 'vitest'
import {
  buildServiceDetail,
  mergeServiceLevels,
  TOPBAR_SERVICE_DEFINITIONS,
  type ServiceDefinitionView,
} from '../topbarServiceState'
import type { ProcessLevel } from '@/composables/useProcessState'
import type {
  SystemAlertsCheck,
  SystemAlertsCheckLevel,
  SystemAlertsIssue,
  SystemAlertsPayload,
} from '@/types/generated'

// #1127：顶栏服务徽章（MD / TD / STG）合并与明细模型的纯函数判据。
// 合并优先级 danger > warn > unknown > normal；首条 system_alerts 到达前保持仅进程聚合；
// 检查 unknown 不得被进程 normal 冒充。

const MD = TOPBAR_SERVICE_DEFINITIONS.find(def => def.id === 'resMd') as ServiceDefinitionView
const TD = TOPBAR_SERVICE_DEFINITIONS.find(def => def.id === 'resTd') as ServiceDefinitionView
const STG = TOPBAR_SERVICE_DEFINITIONS.find(def => def.id === 'resStg') as ServiceDefinitionView

function check(level: SystemAlertsCheckLevel = 'normal', issues: SystemAlertsIssue[] = []): SystemAlertsCheck {
  return { level, issues }
}

function issue(key: string, level: 'warn' | 'unknown', text: string): SystemAlertsIssue {
  return { key, level, text }
}

function payload(checks: { md?: SystemAlertsCheck; td?: SystemAlertsCheck; stg?: SystemAlertsCheck } = {}): SystemAlertsPayload {
  return {
    evaluated_at: 1_767_000_000_000,
    positions_ready: true,
    checks: {
      md: checks.md ?? check(),
      td: checks.td ?? check(),
      stg: checks.stg ?? check(),
    },
    positions: [],
  }
}

describe('mergeServiceLevels（#1127 合并优先级 danger > warn > unknown > normal）', () => {
  it('未收到 system_alerts（check = null）时保持进程聚合结果', () => {
    const cases: Array<[ProcessLevel, ProcessLevel]> = [
      ['normal', 'normal'],
      ['warn', 'warn'],
      ['danger', 'danger'],
      ['unknown', 'unknown'],
    ]
    for (const [processLevel, expected] of cases) {
      expect(mergeServiceLevels(processLevel, null)).toBe(expected)
    }
  })

  it('进程 normal 与后端检查合并：检查 normal 保持正常、unknown 不得冒充正常', () => {
    expect(mergeServiceLevels('normal', 'normal')).toBe('normal')
    expect(mergeServiceLevels('normal', 'unknown')).toBe('unknown')
    expect(mergeServiceLevels('normal', 'warn')).toBe('warn')
  })

  it('进程异常优先：danger 压过任何检查级别，warn 压过 unknown / normal', () => {
    for (const level of ['normal', 'warn', 'unknown'] as const) {
      expect(mergeServiceLevels('danger', level)).toBe('danger')
    }
    expect(mergeServiceLevels('warn', 'normal')).toBe('warn')
    expect(mergeServiceLevels('warn', 'unknown')).toBe('warn')
    expect(mergeServiceLevels('warn', 'warn')).toBe('warn')
  })

  it('进程未知与检查合并：检查 warn 可提升为警告，normal / unknown 保持未知', () => {
    expect(mergeServiceLevels('unknown', 'normal')).toBe('unknown')
    expect(mergeServiceLevels('unknown', 'unknown')).toBe('unknown')
    expect(mergeServiceLevels('unknown', 'warn')).toBe('warn')
  })
})

describe('buildServiceDetail（#1127 徽章四态与明细模型）', () => {
  it('无进程且尚无任何进程状态镜像：未知、等待镜像、后端未到达且不参与合并', () => {
    const detail = buildServiceDetail(MD, [], false, null)
    expect(detail.level).toBe('unknown')
    expect(detail.levelText).toBe('未知')
    expect(detail.summaryText).toContain('未知')
    expect(detail.title).toBe('行情源状态未知（等待进程状态镜像）')
    expect(detail.ariaLabel).toBe('行情源（MD）状态：未知')
    expect(detail.processLevel).toBe('unknown')
    expect(detail.processRows).toEqual([])
    expect(detail.processUnknownReason).toBe('等待进程状态镜像')
    expect(detail.checkArrived).toBe(false)
    expect(detail.checkLevel).toBeNull()
    expect(detail.checkLevelText).toBe('未到达')
    expect(detail.checkIssues).toEqual([])
    expect(detail.checkNormal).toBe(false)
    expect(detail.checkPendingReason).toContain('尚未收到后端检查结果')
    expect(detail.checkUnknownReason).toBeNull()
  })

  it('已有进程状态镜像但无匹配进程：未知原因为无对应进程', () => {
    const detail = buildServiceDetail(MD, [], true, null)
    expect(detail.level).toBe('unknown')
    expect(detail.processUnknownReason).toBe('无对应进程')
    expect(detail.title).toBe('行情源状态未知（无对应进程）')
  })

  it('首条到达前：Running 进程 = normal，title 与既有行为逐字一致（无后端检查后缀）', () => {
    const detail = buildServiceDetail(MD, [{ name: 'dzmd_ctp', state: 'Running' }], true, null)
    expect(detail.level).toBe('normal')
    expect(detail.levelText).toBe('正常')
    // 首条 system_alerts 未到达：不得声称「后端检查无异常」，只说明进程正常
    expect(detail.summaryText).toContain('进程状态正常')
    expect(detail.summaryText).toContain('后端检查尚未到达')
    expect(detail.summaryText).not.toContain('均无异常')
    expect(detail.title).toBe('行情源：dzmd_ctp 运行中')
    expect(detail.ariaLabel).toBe('行情源（MD）状态：正常')
    expect(detail.processRows).toEqual([
      { name: 'dzmd_ctp', stateText: '运行中', level: 'normal', levelText: '正常', reason: null },
    ])
    expect(detail.processUnknownReason).toBeNull()
    expect(detail.checkPendingReason).not.toBeNull()
  })

  it('Running + 后端 normal：正常，title 追加后端检查正常；明细带检查就绪态', () => {
    const detail = buildServiceDetail(
      MD,
      [{ name: 'dzmd_ctp', state: 'Running' }],
      true,
      payload({ md: check('normal') }),
    )
    expect(detail.level).toBe('normal')
    expect(detail.summaryText).toBe('正常：进程状态与后端检查均无异常')
    expect(detail.title).toBe('行情源：dzmd_ctp 运行中；后端检查：正常')
    expect(detail.checkArrived).toBe(true)
    expect(detail.checkLevel).toBe('normal')
    expect(detail.checkLevelText).toBe('正常')
    expect(detail.checkNormal).toBe(true)
    expect(detail.checkIssues).toEqual([])
    expect(detail.checkPendingReason).toBeNull()
    expect(detail.checkUnknownReason).toBeNull()
  })

  it('Running + 后端 unknown（带 issue）：最终未知，不冒充正常；issues 原样保留', () => {
    const issues = [issue('md_window_unknown', 'unknown', '行情源登录窗口检查数据不可用')]
    const detail = buildServiceDetail(
      MD,
      [{ name: 'dzmd_ctp', state: 'Running' }],
      true,
      payload({ md: check('unknown', issues) }),
    )
    expect(detail.level).toBe('unknown')
    expect(detail.levelText).toBe('未知')
    expect(detail.level).not.toBe('normal')
    expect(detail.processLevel).toBe('normal')
    expect(detail.checkLevel).toBe('unknown')
    expect(detail.checkLevelText).toBe('未知')
    expect(detail.checkIssues).toEqual(issues)
    expect(detail.checkNormal).toBe(false)
    expect(detail.checkUnknownReason).toBeNull()
    expect(detail.title).toBe('行情源：dzmd_ctp 运行中；后端检查：未知（行情源登录窗口检查数据不可用）')
  })

  it('后端 unknown 且无 issue：给出兜底未知原因，不显示空白', () => {
    const detail = buildServiceDetail(
      MD,
      [{ name: 'dzmd_ctp', state: 'Running' }],
      true,
      payload({ md: check('unknown') }),
    )
    expect(detail.level).toBe('unknown')
    expect(detail.checkUnknownReason).toBe('后端检查结果为未知（未提供原因说明）')
    expect(detail.title).toBe('行情源：dzmd_ctp 运行中；后端检查：未知')
  })

  it('Running + 后端 warn：最终警告，title 摘要按顺序连接多条 issue 中文文案', () => {
    const issues = [
      issue('md_issue_a', 'warn', '行情源 A 未就绪'),
      issue('md_issue_b', 'unknown', '行情源 B 不可用'),
    ]
    const detail = buildServiceDetail(
      MD,
      [{ name: 'dzmd_ctp', state: 'Running' }],
      true,
      payload({ md: check('warn', issues) }),
    )
    expect(detail.level).toBe('warn')
    expect(detail.checkNormal).toBe(false)
    expect(detail.checkIssues).toEqual(issues)
    expect(detail.title).toBe('行情源：dzmd_ctp 运行中；后端检查：警告（行情源 A 未就绪；行情源 B 不可用）')
  })

  it('多进程取最差等级：Running + Starting → warn；Running + Stopped → danger', () => {
    const warnDetail = buildServiceDetail(
      MD,
      [
        { name: 'dzmd_ctp', state: 'Running' },
        { name: 'dzmd_xtp', state: 'Starting' },
      ],
      true,
      payload({ md: check('normal') }),
    )
    expect(warnDetail.level).toBe('warn')
    expect(warnDetail.processRows.map(row => [row.name, row.level, row.stateText])).toEqual([
      ['dzmd_ctp', 'normal', '运行中'],
      ['dzmd_xtp', 'warn', '启动中'],
    ])
    expect(warnDetail.title)
      .toBe('行情源：dzmd_ctp 运行中；dzmd_xtp 启动中；后端检查：正常')

    const dangerDetail = buildServiceDetail(
      MD,
      [
        { name: 'dzmd_ctp', state: 'Running' },
        { name: 'dzmd_xtp', state: 'Stopped' },
      ],
      true,
      payload({ md: check('warn', [issue('x', 'warn', '仍有告警')]) }),
    )
    expect(dangerDetail.level).toBe('danger')
    expect(dangerDetail.processRows.map(row => row.level)).toEqual(['normal', 'danger'])
  })

  it('进程状态缺失 / 无法映射：按未知展示，不冒充正常', () => {
    const detail = buildServiceDetail(MD, [{ name: 'dzmd_x', state: null }], true, null)
    expect(detail.level).toBe('unknown')
    expect(detail.processRows[0].stateText).toBe('未知')
    expect(detail.processRows[0].level).toBe('unknown')
    expect(detail.title).toBe('行情源：dzmd_x 未知')
  })

  it('进程状态说明 message 带入明细行作为原因（空白/缺失为 null）', () => {
    const detail = buildServiceDetail(MD, [
      { name: 'dzmd_ctp', state: 'Crashed', message: 'exit_code=9 signal=11' },
      { name: 'dzmd_xtp', state: 'Running', message: '   ' },
      { name: 'dzmd_third', state: 'Running' },
    ], true, null)
    expect(detail.level).toBe('danger')
    expect(detail.processRows.map(row => row.reason)).toEqual([
      'exit_code=9 signal=11',
      null,
      null,
    ])
  })

  it('checks 键按服务隔离：TD 读 checks.td、STG 读 checks.stg，互不串用', () => {
    const alerts = payload({
      md: check('warn', [issue('md_x', 'warn', 'MD 告警')]),
      td: check('normal'),
      stg: check('unknown', [issue('stg_x', 'unknown', 'STG 不可用')]),
    })
    const running = [{ name: 'dztd_ctp', state: 'Running' }]
    const tdDetail = buildServiceDetail(TD, running, true, alerts)
    expect(tdDetail.level).toBe('normal')
    expect(tdDetail.checkIssues).toEqual([])
    expect(tdDetail.ariaLabel).toBe('交易接口（TD）状态：正常')

    const stgDetail = buildServiceDetail(STG, [{ name: 'stg_demo', state: 'Running' }], true, alerts)
    expect(stgDetail.level).toBe('unknown')
    expect(stgDetail.checkIssues.map(item => item.key)).toEqual(['stg_x'])
    expect(stgDetail.ariaLabel).toBe('策略（STG）状态：未知')
  })

  it('无匹配进程 + 后端 warn：最终警告（warn 压过未知），未知原因为无对应进程', () => {
    const detail = buildServiceDetail(TD, [], true, payload({
      td: check('warn', [issue('td_window', 'warn', '交易接口窗口未就绪')]),
    }))
    expect(detail.level).toBe('warn')
    expect(detail.processUnknownReason).toBe('无对应进程')
    expect(detail.title).toBe('交易接口状态未知（无对应进程）；后端检查：警告（交易接口窗口未就绪）')
  })
})
