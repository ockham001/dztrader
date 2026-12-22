// 策略 ID 预填（#1063）：添加表单按入口文件名去扩展名推导候选策略 ID。
// 命名约定见 ADR 0090 决策 1（xxx / xxx.exe / xxx.py → xxx）；仅前端 UX 预填，
// 主进程仍要求显式 name 并做权威校验（契约 rest §2.14「注册策略」）；
// 不裁剪超长名称、不伪造成功，非法 / 超长仍由既有校验与后端 400 处理。
export function strategyIdFromExe(exe: string): string {
  const base = exe.trim().split(/[\\/]/).pop() ?? ''
  return base.replace(/\.(exe|py)$/i, '')
}
