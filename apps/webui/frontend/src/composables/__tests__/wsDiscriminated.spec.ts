import { describe, it, expectTypeOf } from 'vitest'
import type { WsDataByType, WsServerMessage, WsServerMessageType } from '@/types/ws'
import type {
  ProcessStatusPayload, ProgressStatus, ShmConfigView, MdRtnConfigPayload, MdRtnStatusPayload,
  NotifyUiPayload, NotifyRecentEntry, AutoLoginPayload, LogConfigPayload, LogLine,
  SysmonSnapshotPayload, SysmonConfigPayload,
  TdOrderRow, TdTradeRow, TdPositionRow, TdTradingAccountRow, TdRecentPayload,
  TdConfigPayload, TdStatusPayload, TdPasswordType, TdPasswordUpdateRsp, TdTransferRsp,
  TdBankBalanceRsp, StrategyRegisterResult, StrategyConsoleConfig,
  SystemAlertsPayload, SystemAlertsCheckLevel, SystemAlertsIssueLevel, SystemAlertsPositionStatus,
  SystemAlertsIssue, SystemAlertsCheck, SystemAlertsChecks, SystemAlertsPosition,
  StrategyOutputPayload, StrategyOutputUnsubscribedPayload,
  SubscribeStrategyOutputAck, UnsubscribeStrategyOutputAck,
  ProcessConfigPayload, ProcessConfig, StrategyProcessConfig, NonStrategyProcessConfig,
  ProcessRestartPolicy, StrategyCategory, StrategyKind,
} from '@/types/generated'

// 判别联合编译期保障：WsDataByType 的 type→payload 映射必须与契约单源（generated）一致。
// 若 schema/契约增改字段后未同步，或某键与 generated 类型漂移，本套断言在 type-check 阶段即失败。
describe('WsDataByType 判别联合（契约单源一致性）', () => {
  it('type 全集 = 契约 webui-ws §2 S2C 清单（领域消息 + 控制消息 + 9 个 ack）', () => {
    // 清单真源：docs/frame_contracts/webui-ws.md §2.2 / §2.3 / §2.4
    type ContractS2CTypes =
      | 'snapshot'
      | 'process_status'
      | 'process_config'
      | 'md_rtn_config'
      | 'md_rtn_status'
      | 'md_rtn_subscriptions'
      | 'notify_ui'
      | 'log_config'
      | 'event_shm_config'
      | 'md_shm_config'
      | 'auto_login'
      | 'progress'
      | 'sysmon_snapshot'
      | 'sysmon_config'
      | 'td_order_report'
      | 'td_trade_report'
      | 'td_position_info'
      | 'td_trading_account'
      | 'td_recent'
      | 'td_rtn_config'
      | 'td_rtn_status'
      | 'td_password_update_rsp'
      | 'td_transfer_rsp'
      | 'td_transfer_rtn'
      | 'td_bank_balance_rsp'
      | 'strategy_register_result'
      | 'strategy_console_config'
      | 'system_alerts'
      | 'strategy_output'
      | 'strategy_output_unsubscribed'
      | 'log_line'
      | 'log_tail_unsubscribed'
      | 'data_changed'
      | 'default_password_warning'
      | 'error'
      | 'pong'
      | 'md_connect_ack'
      | 'md_disconnect_ack'
      | 'td_connect_ack'
      | 'td_disconnect_ack'
      | 'subscribe_log_ack'
      | 'unsubscribe_log_ack'
      | 'subscribe_strategy_output_ack'
      | 'unsubscribe_strategy_output_ack'
      | 'query_md_subscriptions_ack'
    expectTypeOf<WsServerMessageType>().toEqualTypeOf<ContractS2CTypes>()
  })

  it('process_status → ProcessStatusPayload（含契约 event 字段）', () => {
    expectTypeOf<WsDataByType['process_status']>().toEqualTypeOf<ProcessStatusPayload>()
  })

  it('process_config → ProcessConfigPayload（策略/非策略条目契约形状）', () => {
    expectTypeOf<WsDataByType['process_config']>().toEqualTypeOf<ProcessConfigPayload>()
    expectTypeOf<ProcessConfigPayload>().toEqualTypeOf<Record<string, ProcessConfig>>()
    expectTypeOf<ProcessConfig>().toEqualTypeOf<StrategyProcessConfig | NonStrategyProcessConfig>()

    // 策略条目：category / kind 判别值与 required 字段（契约 process ProcessConfig）
    expectTypeOf<StrategyCategory>().toEqualTypeOf<'strategy'>()
    expectTypeOf<StrategyKind>().toEqualTypeOf<'native' | 'python'>()
    expectTypeOf<StrategyProcessConfig['category']>().toEqualTypeOf<StrategyCategory>()
    expectTypeOf<StrategyProcessConfig['kind']>().toEqualTypeOf<StrategyKind>()
    expectTypeOf<StrategyProcessConfig['exe']>().toEqualTypeOf<string>()
    expectTypeOf<StrategyProcessConfig['work_dir']>().toEqualTypeOf<string>()
    expectTypeOf<StrategyProcessConfig['md_source']>().toEqualTypeOf<string>()
    expectTypeOf<StrategyProcessConfig['enabled']>().toEqualTypeOf<boolean>()
    expectTypeOf<StrategyProcessConfig['args']>().toEqualTypeOf<string[]>()
    expectTypeOf<StrategyProcessConfig['env']>().toEqualTypeOf<Record<string, string>>()
    expectTypeOf<StrategyProcessConfig['restart']>().toEqualTypeOf<ProcessRestartPolicy>()
    expectTypeOf<ProcessRestartPolicy>().toEqualTypeOf<{
      enabled: boolean
      max_attempts: number
      backoff_sec: number
    }>()
    // 可选字段：缺省即未登记
    expectTypeOf<StrategyProcessConfig['python']>().toEqualTypeOf<string | undefined>()
    expectTypeOf<StrategyProcessConfig['config_path']>().toEqualTypeOf<string | undefined>()
    expectTypeOf<StrategyProcessConfig['readme_path']>().toEqualTypeOf<string | undefined>()
    expectTypeOf<StrategyProcessConfig['logs_dir']>().toEqualTypeOf<string | undefined>()
    // 策略条目不得出现 display_name
    expectTypeOf<'display_name' extends keyof StrategyProcessConfig ? true : false>()
      .toEqualTypeOf<false>()

    // 非策略条目：required args / env / restart，可选 display_name
    expectTypeOf<NonStrategyProcessConfig['args']>().toEqualTypeOf<string[]>()
    expectTypeOf<NonStrategyProcessConfig['env']>().toEqualTypeOf<Record<string, string>>()
    expectTypeOf<NonStrategyProcessConfig['restart']>().toEqualTypeOf<ProcessRestartPolicy>()
    expectTypeOf<NonStrategyProcessConfig['display_name']>().toEqualTypeOf<string | undefined>()
    // 非策略条目不得出现任何策略专用字段
    expectTypeOf<'category' extends keyof NonStrategyProcessConfig ? true : false>()
      .toEqualTypeOf<false>()
    expectTypeOf<'exe' extends keyof NonStrategyProcessConfig ? true : false>()
      .toEqualTypeOf<false>()
    expectTypeOf<'kind' extends keyof NonStrategyProcessConfig ? true : false>()
      .toEqualTypeOf<false>()
    expectTypeOf<'work_dir' extends keyof NonStrategyProcessConfig ? true : false>()
      .toEqualTypeOf<false>()
    expectTypeOf<'md_source' extends keyof NonStrategyProcessConfig ? true : false>()
      .toEqualTypeOf<false>()
    expectTypeOf<'enabled' extends keyof NonStrategyProcessConfig ? true : false>()
      .toEqualTypeOf<false>()
    expectTypeOf<'python' extends keyof NonStrategyProcessConfig ? true : false>()
      .toEqualTypeOf<false>()
    expectTypeOf<'config_path' extends keyof NonStrategyProcessConfig ? true : false>()
      .toEqualTypeOf<false>()
    expectTypeOf<'readme_path' extends keyof NonStrategyProcessConfig ? true : false>()
      .toEqualTypeOf<false>()
    expectTypeOf<'logs_dir' extends keyof NonStrategyProcessConfig ? true : false>()
      .toEqualTypeOf<false>()

    expectTypeOf<WsServerMessage<'process_config'>['data']>()
      .toEqualTypeOf<ProcessConfigPayload | undefined>()
  })

  it('progress → ProgressStatus（min/max/current 必填）', () => {
    expectTypeOf<WsDataByType['progress']>().toEqualTypeOf<ProgressStatus>()
  })

  it('log_config → LogConfigPayload 同源（level/flush_on）', () => {
    expectTypeOf<WsDataByType['log_config']>().toEqualTypeOf<LogConfigPayload>()
  })

  it('notify_ui → NotifyUiPayload（含 level 枚举与可选 recent 折叠明细，#1312）', () => {
    expectTypeOf<WsDataByType['notify_ui']>().toEqualTypeOf<NotifyUiPayload>()
    // 契约 notify-ui：recent 为可选的 { timestamp, message } 数组（$defs.NotifyRecentEntry）
    expectTypeOf<NotifyRecentEntry>().toEqualTypeOf<{ timestamp: number; message: string }>()
    expectTypeOf<NotifyUiPayload['recent']>().toEqualTypeOf<NotifyRecentEntry[] | undefined>()
    expectTypeOf<'recent' extends keyof NotifyUiPayload ? true : false>().toEqualTypeOf<true>()
  })

  it('md_shm_config / event_shm_config → ShmConfigView（含 preload_points map）', () => {
    expectTypeOf<WsDataByType['md_shm_config']>().toEqualTypeOf<ShmConfigView>()
    expectTypeOf<WsDataByType['event_shm_config']>().toEqualTypeOf<ShmConfigView>()
  })

  it('md_rtn_config → MdRtnConfigPayload（source + config）', () => {
    expectTypeOf<WsDataByType['md_rtn_config']>().toEqualTypeOf<MdRtnConfigPayload>()
  })

  it('sysmon_snapshot / sysmon_config 与 generated 同源（契约 sysmon）', () => {
    expectTypeOf<WsDataByType['sysmon_snapshot']>().toEqualTypeOf<SysmonSnapshotPayload>()
    expectTypeOf<WsDataByType['sysmon_config']>().toEqualTypeOf<SysmonConfigPayload>()
  })

  it('td_order_report / td_trade_report / td_position_info / td_trading_account / td_recent 与 generated 同源（契约 webui-ws §2.5）', () => {
    expectTypeOf<WsDataByType['td_order_report']>().toEqualTypeOf<TdOrderRow>()
    expectTypeOf<WsDataByType['td_trade_report']>().toEqualTypeOf<TdTradeRow>()
    expectTypeOf<WsDataByType['td_position_info']>().toEqualTypeOf<TdPositionRow>()
    expectTypeOf<WsDataByType['td_trading_account']>().toEqualTypeOf<TdTradingAccountRow>()
    expectTypeOf<WsDataByType['td_recent']>().toEqualTypeOf<TdRecentPayload>()
  })

  it('td_rtn_config / td_rtn_status 与 generated 同源（契约 webui-ws §2.2 镜像域）', () => {
    expectTypeOf<WsDataByType['td_rtn_config']>().toEqualTypeOf<TdConfigPayload>()
    expectTypeOf<WsDataByType['td_rtn_status']>().toEqualTypeOf<TdStatusPayload>()
  })

  it('td_password_update_rsp → TdPasswordUpdateRsp（契约 td-account-ops / webui-ws §2.2）', () => {
    expectTypeOf<WsDataByType['td_password_update_rsp']>().toEqualTypeOf<TdPasswordUpdateRsp>()
    expectTypeOf<TdPasswordUpdateRsp['password_type']>().toEqualTypeOf<TdPasswordType>()
  })

  it('td_transfer_rsp / td_transfer_rtn → TdTransferRsp（契约 td-account-ops / webui-ws §2.2/§5 第 22 条）', () => {
    expectTypeOf<WsDataByType['td_transfer_rsp']>().toEqualTypeOf<TdTransferRsp>()
    expectTypeOf<WsDataByType['td_transfer_rtn']>().toEqualTypeOf<TdTransferRsp>()
  })

  it('td_bank_balance_rsp → TdBankBalanceRsp（契约 td-account-ops / webui-ws §2.2/§5）', () => {
    expectTypeOf<WsDataByType['td_bank_balance_rsp']>().toEqualTypeOf<TdBankBalanceRsp>()
  })

  it('strategy_register_result → StrategyRegisterResult（契约 webui-ws §2.3 / rest §2.14）', () => {
    expectTypeOf<WsDataByType['strategy_register_result']>().toEqualTypeOf<StrategyRegisterResult>()
  })

  it('strategy_console_config → StrategyConsoleConfig（契约 webui-ws §2.1/§2.2 / rest §2.14）', () => {
    expectTypeOf<WsDataByType['strategy_console_config']>().toEqualTypeOf<StrategyConsoleConfig>()
    expectTypeOf<StrategyConsoleConfig>().toMatchTypeOf<{
      max_rows_per_strategy: number
      max_age_days: number
      max_total_rows: number
      cleanup_interval_sec: number
    }>()
  })

  it('system_alerts → SystemAlertsPayload（契约 webui-ws §2.6）', () => {
    expectTypeOf<WsDataByType['system_alerts']>().toEqualTypeOf<SystemAlertsPayload>()

    // 顶层字段（evaluated_at 毫秒 / positions_ready / 可选 positions_reason / checks / positions）
    expectTypeOf<SystemAlertsPayload['evaluated_at']>().toEqualTypeOf<number>()
    expectTypeOf<SystemAlertsPayload['positions_ready']>().toEqualTypeOf<boolean>()
    expectTypeOf<SystemAlertsPayload['positions_reason']>().toEqualTypeOf<string | undefined>()
    expectTypeOf<SystemAlertsPayload['checks']>().toEqualTypeOf<SystemAlertsChecks>()
    expectTypeOf<SystemAlertsPayload['positions']>().toEqualTypeOf<SystemAlertsPosition[]>()

    // checks.md/td/stg 始终三项全量出现
    expectTypeOf<SystemAlertsChecks['md']>().toEqualTypeOf<SystemAlertsCheck>()
    expectTypeOf<SystemAlertsChecks['td']>().toEqualTypeOf<SystemAlertsCheck>()
    expectTypeOf<SystemAlertsChecks['stg']>().toEqualTypeOf<SystemAlertsCheck>()
    expectTypeOf<SystemAlertsCheck['level']>().toEqualTypeOf<SystemAlertsCheckLevel>()
    expectTypeOf<SystemAlertsCheck['issues']>().toEqualTypeOf<SystemAlertsIssue[]>()
    expectTypeOf<SystemAlertsCheckLevel>().toEqualTypeOf<'normal' | 'warn' | 'unknown'>()

    // issues 项 key/level/text；issue 级别只能 warn/unknown，不带 normal
    expectTypeOf<SystemAlertsIssue['key']>().toEqualTypeOf<string>()
    expectTypeOf<SystemAlertsIssue['level']>().toEqualTypeOf<SystemAlertsIssueLevel>()
    expectTypeOf<SystemAlertsIssueLevel>().toEqualTypeOf<'warn' | 'unknown'>()
    expectTypeOf<SystemAlertsIssue['text']>().toEqualTypeOf<string>()

    // positions 行：可空实际净仓/差值 + 匹配状态 + 可选 unknown_direction
    expectTypeOf<SystemAlertsPosition['account_id']>().toEqualTypeOf<string>()
    expectTypeOf<SystemAlertsPosition['instrument_id']>().toEqualTypeOf<string>()
    expectTypeOf<SystemAlertsPosition['actual_net']>().toEqualTypeOf<number | null>()
    expectTypeOf<SystemAlertsPosition['strategy_net']>().toEqualTypeOf<number>()
    expectTypeOf<SystemAlertsPosition['position_diff']>().toEqualTypeOf<number | null>()
    expectTypeOf<SystemAlertsPosition['status']>().toEqualTypeOf<SystemAlertsPositionStatus>()
    expectTypeOf<SystemAlertsPositionStatus>().toEqualTypeOf<'matched' | 'mismatched' | 'unknown'>()
    expectTypeOf<SystemAlertsPosition['unknown_direction']>().toEqualTypeOf<boolean | undefined>()
  })

  it('strategy_output / strategy_output_unsubscribed 与 generated 同源（契约 webui-ws §2.3 / rest §2.14）', () => {
    expectTypeOf<WsDataByType['strategy_output']>().toEqualTypeOf<StrategyOutputPayload>()
    expectTypeOf<WsDataByType['strategy_output_unsubscribed']>()
      .toEqualTypeOf<StrategyOutputUnsubscribedPayload>()
  })

  it('md_rtn_status / auto_login 与 generated 同源', () => {
    expectTypeOf<WsDataByType['md_rtn_status']>().toEqualTypeOf<MdRtnStatusPayload>()
    expectTypeOf<WsDataByType['auto_login']>().toEqualTypeOf<AutoLoginPayload>()
  })

  it('其余契约键逐个锚定（未迁移域显式声明为 unknown）', () => {
    expectTypeOf<WsDataByType['snapshot']>().toBeUnknown()
    expectTypeOf<WsDataByType['md_rtn_subscriptions']>().toBeUnknown()
    expectTypeOf<WsDataByType['log_line']>().toEqualTypeOf<{ file?: string; line?: LogLine }>()
    expectTypeOf<WsDataByType['log_tail_unsubscribed']>().toBeUnknown()
    expectTypeOf<WsDataByType['data_changed']>().toBeUnknown()
    // 契约 webui-ws §2.3：payload 是后端下发的完整中文文案 { message }
    expectTypeOf<WsDataByType['default_password_warning']>()
      .toEqualTypeOf<{ message: string }>()
    expectTypeOf<WsDataByType['error']>().toEqualTypeOf<{ message: string }>()
    expectTypeOf<WsDataByType['pong']>().toEqualTypeOf<void>()
  })

  it('ack 载荷与契约 webui-ws §2.4 一致（控制消息，payload 键）', () => {
    expectTypeOf<WsDataByType['md_connect_ack']>()
      .toEqualTypeOf<{ source: string; ok: boolean }>()
    expectTypeOf<WsDataByType['md_disconnect_ack']>()
      .toEqualTypeOf<{ source: string; ok: boolean }>()
    // 契约 td-connection：交易账户会话控制 ack 携带 account_id（账户级寻址）
    expectTypeOf<WsDataByType['td_connect_ack']>()
      .toEqualTypeOf<{ account_id: string; ok: boolean }>()
    expectTypeOf<WsDataByType['td_disconnect_ack']>()
      .toEqualTypeOf<{ account_id: string; ok: boolean }>()
    expectTypeOf<WsDataByType['subscribe_log_ack']>().toEqualTypeOf<{ file: string }>()
    expectTypeOf<WsDataByType['unsubscribe_log_ack']>().toEqualTypeOf<Record<string, never>>()
    // 契约 webui-ws §2.4 / §3：策略输出订阅 ack（sub/unsub）
    expectTypeOf<WsDataByType['subscribe_strategy_output_ack']>()
      .toEqualTypeOf<SubscribeStrategyOutputAck>()
    expectTypeOf<WsDataByType['unsubscribe_strategy_output_ack']>()
      .toEqualTypeOf<UnsubscribeStrategyOutputAck>()
    expectTypeOf<UnsubscribeStrategyOutputAck>().toEqualTypeOf<Record<string, never>>()
    expectTypeOf<WsDataByType['query_md_subscriptions_ack']>()
      .toEqualTypeOf<{ source: string; ok: boolean }>()
  })

  it('WsServerMessage 按 type 判别 data 类型（显式实例化）', () => {
    expectTypeOf<WsServerMessage<'process_status'>['data']>()
      .toEqualTypeOf<ProcessStatusPayload | undefined>()
  })

  it('值层面按 type 收窄：unknown 键不吸收其他分支的 data 类型', () => {
    const msg = {
      type: 'process_status',
      data: { name: 'dzmd_ctp', state: 'Running', pid: 1, message: '' },
    } as unknown as WsServerMessage
    if (msg.type === 'process_status') {
      // 若 WsServerMessage 退化为非分布式 interface，这里会变成 unknown
      expectTypeOf(msg.data).toEqualTypeOf<ProcessStatusPayload | undefined>()
    }

    const ack = { type: 'md_connect_ack', payload: { source: 'dzmd_ctp', ok: true } } as unknown as WsServerMessage
    if (ack.type === 'md_connect_ack') {
      expectTypeOf(ack.data).toEqualTypeOf<{ source: string; ok: boolean } | undefined>()
    }
  })
})
