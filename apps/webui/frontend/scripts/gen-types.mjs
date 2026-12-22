// JSON Schema → TypeScript 生成器（自研迷你编译器，零依赖）
// 输入：schema/domain-payloads.schema.json（WS 领域载荷单源）
// 输出：src/types/generated.ts（前端类型，禁止手改）
// 支持：$defs 容器内 object（required/properties/$ref/array-of-$ref/anyOf/null）与 string enum → 字面量联合。
import { readFileSync, writeFileSync } from 'node:fs'
import { dirname, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'

const here = dirname(fileURLToPath(import.meta.url))
const schemaPath = resolve(here, '../schema/domain-payloads.schema.json')
const outPath = resolve(here, '../src/types/generated.ts')

const schema = JSON.parse(readFileSync(schemaPath, 'utf8'))

// 标量/引用类型到 TS 的映射（不含可选标记）
function tsType(propDef) {
  if (propDef.$ref) return propDef.$ref.split('/').pop()
  if (Array.isArray(propDef.anyOf)) return propDef.anyOf.map(tsType).join(' | ')
  if (propDef.type === 'array') {
    // 数组元素：$ref → 命名类型数组；标量/anyOf → 递归映射；缺失 → unknown[]
    return propDef.items ? `${tsType(propDef.items)}[]` : 'unknown[]'
  }
  if (propDef.type === 'string') return 'string'
  if (propDef.type === 'integer' || propDef.type === 'number') return 'number'
  if (propDef.type === 'boolean') return 'boolean'
  if (propDef.type === 'null') return 'null'
  if (propDef.type === 'object' && propDef.additionalProperties) {
    return `Record<string, ${tsType(propDef.additionalProperties)}>`
  }
  return 'unknown'
}

const lines = []
lines.push('// 由 scripts/gen-types.mjs 从 schema/domain-payloads.schema.json 生成 — 请勿手改')
lines.push('// 真源：docs/frame_contracts/*.md 与 libs/platform 头文件；改 schema 后重跑 npm run gen:types')
lines.push('')

for (const [name, def] of Object.entries(schema.$defs ?? {})) {
  if (def.type === 'string' && Array.isArray(def.enum)) {
    if (def.description) lines.push(`// ${def.description}`)
    lines.push(`export type ${name} = ${def.enum.map(v => `'${v}'`).join(' | ')}`)
    lines.push('')
  } else if (Array.isArray(def.anyOf)) {
    // 顶层 union（如 ProcessConfig = StrategyProcessConfig | NonStrategyProcessConfig）
    if (def.description) lines.push(`// ${def.description}`)
    lines.push(`export type ${name} = ${def.anyOf.map(tsType).join(' | ')}`)
    lines.push('')
  } else if (def.type === 'object') {
    if (def.description) lines.push(`// ${def.description}`)
    // 顶层 map（如 ProcessConfigPayload = Record<string, ProcessConfig>）：
    // 无 properties 且有 additionalProperties 时生成 Record<string, ...>，不按空载荷处理。
    if (Object.keys(def.properties ?? {}).length === 0 && def.additionalProperties !== undefined) {
      const valueType = typeof def.additionalProperties === 'boolean'
        ? (def.additionalProperties ? 'unknown' : 'never')
        : tsType(def.additionalProperties)
      lines.push(`export type ${name} = Record<string, ${valueType}>`)
      lines.push('')
      continue
    }
    // 空载荷对象（如 unsubscribe_strategy_output_ack{}）生成 Record<string, never>：
    // 空 interface 会触发 @typescript-eslint/no-empty-object-type，且与 unsubscribe_log_ack 口径一致。
    if (Object.keys(def.properties ?? {}).length === 0) {
      lines.push(`export type ${name} = Record<string, never>`)
      lines.push('')
      continue
    }
    lines.push(`export interface ${name} {`)
    const props = def.properties ?? {}
    const required = new Set(def.required ?? [])
    for (const [k, v] of Object.entries(props)) {
      if (v.description) lines.push(`    /** ${v.description} */`)
      const opt = required.has(k) ? '' : '?'
      lines.push(`    ${k}${opt}: ${tsType(v)}`)
    }
    lines.push('}')
    lines.push('')
  }
}

writeFileSync(outPath, lines.join('\n'))
console.log(`generated: ${outPath}`)
