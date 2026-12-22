import { describe, it, expect } from 'vitest'
import { isStrategyConfig, processCategory } from '../processNaming'
import { strategyConfig } from '@/test-utils/processConfig'

describe('processCategory', () => {
  it('按进程名前缀/精确名归类（契约总则 §5 命名规则）', () => {
    expect(processCategory('dztraderd')).toBe('master')
    expect(processCategory('dzmd_ctp')).toBe('md')
    expect(processCategory('dzmd_xtp')).toBe('md')
    expect(processCategory('dztd_ctp')).toBe('td')
    expect(processCategory('dzsysmon')).toBe('sysmon')
  })

  it('策略条目以 process_config 的 category == "strategy" 为唯一判据（不按 stg_ 前缀）', () => {
    // stg_demo 只是策略 ID 示例：没有 config/category 时不是策略
    expect(processCategory('stg_demo')).toBe('unknown')
    expect(processCategory('stg_demo', { display_name: 'demo' })).toBe('unknown')
    expect(processCategory('stg_demo', strategyConfig())).toBe('strategy')
    // 任意非 stg_ 名的策略 ID 也按 category 判为策略
    expect(processCategory('alpha', strategyConfig({ exe: '/data/alpha' }))).toBe('strategy')
  })

  it('非策略 config 不改变既有命名归类：网关/内部进程不被误判为策略', () => {
    expect(processCategory('dzmd_ctp', { display_name: 'CTP 行情' })).toBe('md')
    expect(processCategory('dztd_ctp', {})).toBe('td')
    expect(processCategory('dzsysmon', { display_name: '系统监控' })).toBe('sysmon')
    expect(processCategory('dztraderd', undefined)).toBe('master')
  })

  it('isStrategyConfig 只认 category === "strategy" 且策略必填字段形状完整', () => {
    expect(isStrategyConfig(strategyConfig())).toBe(true)
    // 仅带 category 的残缺条目不是契约策略条目（不把畸形帧收窄成 StrategyProcessConfig）
    expect(isStrategyConfig({ category: 'strategy' })).toBe(false)
    expect(isStrategyConfig({ category: 'other' })).toBe(false)
    expect(isStrategyConfig({})).toBe(false)
    expect(isStrategyConfig(null)).toBe(false)
    expect(isStrategyConfig(undefined)).toBe(false)
    expect(isStrategyConfig('strategy')).toBe(false)
    expect(isStrategyConfig([])).toBe(false)
  })

  it('只按名字开头判定，前缀出现在中间不算（避免 includes 式误判）', () => {
    expect(processCategory('my_dzmd_ctp')).toBe('unknown')
    expect(processCategory('x-stg_demo')).toBe('unknown')
  })

  it('网关前缀必须带下划线（契约 `dzmd_*` / `dztd_*`；`dzmdfoo` 不归类）', () => {
    expect(processCategory('dzmd_ctp_2')).toBe('md')
    expect(processCategory('dzmdfoo')).toBe('unknown')
    expect(processCategory('dztdfoo')).toBe('unknown')
  })

  it('dzweb（可重命名）与无法识别的进程名返回 unknown，由调用方按 self 身份判定 WebUI', () => {
    expect(processCategory('dzweb')).toBe('unknown')
    expect(processCategory('some_tool')).toBe('unknown')
    expect(processCategory('')).toBe('unknown')
  })
})
