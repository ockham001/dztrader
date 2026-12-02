#!/usr/bin/env node
// ts_syntax_check.mjs — 用 TypeScript 自己的解析器判断一段代码能否通过语法解析。
//
// 为什么要单独一个脚本（#570）：`mutation_probe.py` 的 DNS 是「变异必须仍是合法 TypeScript」，
// 但用正则近似判断这个性质**做不到**——实测黑名单式写法仍放过 3.16% 的非法变异
// （泛型实参 `>` 被翻成 `>=`、跨行的 return 表达式被短路），而这些会被计成「测试杀死了
// 变异」，属于**假的好消息**，比漏报更危险。
//
// 因此判据交给真正的解析器：仓库里已有 typescript（前端依赖），无需新增依赖。
//
// 用法（由 mutation_probe.py 调用，不面向人）：
//   echo '<源码>' | node ts_syntax_check.mjs        # 退出码 0=语法合法, 1=有语法错误
//   node ts_syntax_check.mjs --file <path>          # 检查文件
//
// 只做**语法**判定（parseDiagnostics），不做类型检查——变异的目的只是「改变行为」，
// 类型错误（比如返回类型不符）正是我们希望变异能造成的效果，不该被过滤掉。

import { readFileSync } from 'node:fs'
import { createRequire } from 'node:module'
import { dirname, join, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'

// typescript 装在前端工程里（apps/webui/frontend/node_modules），不在仓库根——
// 从仓库根 `import 'typescript'` 会 ERR_MODULE_NOT_FOUND。因此显式定位：
// 以本文件的真实位置为锚，去前端工程下解析。这样脚本从任何 cwd 调用都能工作。
const HERE = dirname(fileURLToPath(import.meta.url))
const FE = join(HERE, '..', 'apps', 'webui', 'frontend')
// 找不到 typescript 时**必须以 2 退出**（= 校验器不可用），不能让它抛成 1——
// 调用方按「0=合法 / 1=语法非法 / 2=校验器不可用」三分支判定，若这里崩成 1，
// 缺前端依赖的环境（CI 的 `preflight --c-only` 不装 node_modules）会把**每个变异**
// 都误判成语法非法，探针静默失效。实测就是这么红的。
let ts
try {
  const requireFromFe = createRequire(resolve(FE, 'package.json'))
  ts = requireFromFe('typescript')
} catch (e) {
  process.stderr.write(`ts_syntax_check: typescript unavailable (${e.code || e.message})\n`)
  process.exit(2)
}

function fail(msg) {
  process.stderr.write(msg + '\n')
  process.exit(2)
}

let source
const arg = process.argv[2]
if (arg === '--file') {
  const path = process.argv[3]
  if (!path) fail('usage: ts_syntax_check.mjs --file <path> | <source on stdin>')
  try {
    source = readFileSync(path, 'utf8')
  } catch (e) {
    fail(`cannot read ${path}: ${e.message}`)
  }
} else {
  // 从 stdin 读全部
  const chunks = []
  for await (const chunk of process.stdin) chunks.push(chunk)
  source = Buffer.concat(chunks).toString('utf8')
}

// ScriptKind.TS + 允许顶层 await 等现代语法；parseDiagnostics 是解析器的纯语法诊断。
const sf = ts.createSourceFile(
  'mutant.ts',
  source,
  { languageVersion: ts.ScriptTarget.ES2022, jsDocParsingMode: ts.JSDocParsingMode?.ParseNone },
  /* setParentNodes */ false,
  ts.ScriptKind.TS,
)

const diags = sf.parseDiagnostics ?? []
if (diags.length === 0) {
  process.exit(0)
}
for (const d of diags.slice(0, 3)) {
  const pos = sf.getLineAndCharacterOfPosition(d.start ?? 0)
  process.stderr.write(
    `syntax error at ${pos.line + 1}:${pos.character + 1}: ${ts.flattenDiagnosticMessageText(d.messageText, ' ')}\n`,
  )
}
process.exit(1)
