import { describe, it, expect } from 'vitest'
import { strategyStateDisplay } from '../strategyState'

// 策略展示态唯一映射（契约 rest §4）：后端权威字段 state + enabled + restart_pending 推导。
describe('strategyStateDisplay（契约 rest §4 状态文本映射）', () => {
  it('Running → 运行中', () => {
    expect(strategyStateDisplay('Running', false, false)).toEqual({ key: 'running', text: '运行中', tone: 'success' })
  })

  it('Starting → 启动中（等待行情源）', () => {
    expect(strategyStateDisplay('Starting', true, false)).toEqual({
      key: 'starting', text: '启动中（等待行情源）', tone: 'warning',
    })
  })

  it('Stopping → 停止中', () => {
    expect(strategyStateDisplay('Stopping', true, false)).toEqual({ key: 'stopping', text: '停止中', tone: 'warning' })
  })

  it('Crashed && restart_pending → 等待重启（重启中）', () => {
    expect(strategyStateDisplay('Crashed', true, true)).toEqual({
      key: 'restarting', text: '等待重启（重启中）', tone: 'warning',
    })
  })

  it('Crashed && !restart_pending → 已崩溃', () => {
    expect(strategyStateDisplay('Crashed', true, false)).toEqual({ key: 'crashed', text: '已崩溃', tone: 'danger' })
  })

  it('Stopped && enabled=true → 已退出', () => {
    expect(strategyStateDisplay('Stopped', true, false)).toEqual({ key: 'exited', text: '已退出', tone: 'warning' })
  })

  it('Stopped && enabled=false → 已停止', () => {
    expect(strategyStateDisplay('Stopped', false, false)).toEqual({ key: 'stopped', text: '已停止', tone: 'neutral' })
  })

  it('未映射状态 / 空值 → 未知（不得默认绿）', () => {
    expect(strategyStateDisplay('Weird', true, false)).toEqual({ key: 'unknown', text: '未知（Weird）', tone: 'neutral' })
    expect(strategyStateDisplay('', true, false)).toEqual({ key: 'unknown', text: '未知', tone: 'neutral' })
    expect(strategyStateDisplay(null, false, false)).toEqual({ key: 'unknown', text: '未知', tone: 'neutral' })
  })
})
