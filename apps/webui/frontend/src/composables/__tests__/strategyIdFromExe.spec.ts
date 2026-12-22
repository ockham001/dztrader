import { describe, it, expect } from 'vitest'
import { strategyIdFromExe } from '../strategyIdFromExe'

describe('strategyIdFromExe（#1063：入口文件名去扩展名 → 策略 ID 预填）', () => {
  it('Unix / Windows 路径均取入口文件名并去掉 .exe / .py（大小写不敏感）', () => {
    expect(strategyIdFromExe('/x/foo.py')).toBe('foo')
    expect(strategyIdFromExe('/x/foo.exe')).toBe('foo')
    expect(strategyIdFromExe('/x/foo')).toBe('foo')
    expect(strategyIdFromExe('/x/FOO.PY')).toBe('FOO')
    expect(strategyIdFromExe('/x/FOO.EXE')).toBe('FOO')
    expect(strategyIdFromExe('C:\\data\\bar.exe')).toBe('bar')
    expect(strategyIdFromExe('D:/data/bar.py')).toBe('bar')
    expect(strategyIdFromExe('foo.py')).toBe('foo')
    expect(strategyIdFromExe('bar')).toBe('bar')
  })

  it('只去掉最后一个 .exe / .py 扩展名，其它扩展名原样保留', () => {
    expect(strategyIdFromExe('/x/foo.bar')).toBe('foo.bar')
    expect(strategyIdFromExe('/x/my.strategy.py')).toBe('my.strategy')
    expect(strategyIdFromExe('/x/foo.py.exe')).toBe('foo.py')
  })

  it('空串 / 仅空白 / 目录路径（尾分隔符）/ 只有扩展名 返回空串（不伪造 ID）', () => {
    expect(strategyIdFromExe('')).toBe('')
    expect(strategyIdFromExe('   ')).toBe('')
    expect(strategyIdFromExe('/x/')).toBe('')
    expect(strategyIdFromExe('C:\\x\\')).toBe('')
    expect(strategyIdFromExe('/x/.exe')).toBe('')
    expect(strategyIdFromExe('/x/.py')).toBe('')
  })

  it('首尾空白裁掉后按入口文件名推导', () => {
    expect(strategyIdFromExe('  /x/foo.py  ')).toBe('foo')
    expect(strategyIdFromExe(' /x/foo ')).toBe('foo')
  })

  it('不截断超长文件名（长度校验与拒绝交给后端 400）', () => {
    const longName = 'a'.repeat(100)
    expect(strategyIdFromExe(`/x/${longName}.py`)).toBe(longName)
  })
})
