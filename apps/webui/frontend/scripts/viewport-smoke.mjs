#!/usr/bin/env node
// 五档视口冒烟（#348 检查 3，母票 #345 T0-c）
//
// 为什么单独成脚本、不进 CI：它需要一台真实浏览器 + 一个跑起来的 dev 栈（8080）。
// 在 CI 里起栈 + 起浏览器的成本远高于它抓到的东西，所以本波只要求「本地可跑」，
// CI 接入留给后续票（#348「不做」段）。vitest 侧的检查 1/2 是纯静态分析，已经覆盖
// token 层；本脚本覆盖的是**布局层**——静态分析看不到的横向溢出与「文字被底色吞掉」。
//
// 零依赖：只用 Node 内置模块（node:fs / node:child_process / 内置 fetch / 内置 WebSocket，
// 需 Node ≥ 22）。仓库没有 playwright / puppeteer 依赖，装不了也不该为脚本新增重依赖，
// 所以直接说 CDP（Chrome DevTools Protocol）。
//
// 用法：
//   node scripts/viewport-smoke.mjs --help
//
// 举例：
//   # 栈已在 8080 跑着；用 dev home 里配好的口令登录（默认口令账户首登强制改密，
//   # 那种情况本脚本直接报错退出，不代做改密流程）
//   DZ_SMOKE_USER=admin DZ_SMOKE_PASS=... node scripts/viewport-smoke.mjs
//   node scripts/viewport-smoke.mjs --token "$JWT" --routes /,/logs
//   node scripts/viewport-smoke.mjs --chrome /path/to/chrome --json result.json
//
// 指针类型：移动视口（宽度 ≤390，含预设 mobile390）默认启用触摸模拟，使
// `@media (pointer: coarse)` 在真实扫描中生效；桌面/平板不启用触摸模拟（`pointer: coarse`
// 为 false）。`--touch auto|on|off` 可覆盖（默认 auto）。
//
// 退出清理：正常结束（finally）、fail()、未捕获异常与 SIGINT/SIGTERM/SIGHUP 信号终止都会
// 关闭 Chrome 并删除临时目录树 os.tmpdir()/dz-viewport-smoke-<pid>（含 profile/jwt_token）；
// `--keep-open` 正常结束有意跳过清理，会保留该目录供调试，用完手工删。
//
// 断言（每个 主题 × 视口 × 路由 组合）：
//   1. 无横向溢出：documentElement.scrollWidth ≤ clientWidth（允许 1px 亚像素误差）
//   2. 无「文字色 == 有效底色」的元素：正文自身色与合成后的背景色对比度 ≥ --min-ratio
//      （默认 1.15，即只抓「基本看不见」，不重复 token 门禁的 4.5:1 判定）
//   3. 主题真的生效：<html> 的 class 与请求的主题一致（抓 useTheme 未挂载的顺序问题）
//
// 已知限制（写在这免得被当成 bug 追）：
//   - 只检查元素自身文本（childNodes 里的文本节点），不检查 ::before/::after 伪元素文本
//   - 不检查 canvas / img 内部的像素（ECharts 图表不在覆盖范围）
//   - 不检查键盘可达性 / 焦点环（#332 的范围）
//   - 需要**已登录**的会话：脚本不处理「默认口令强制改密」，请用改了密的 dev home 起栈

import { spawn } from 'node:child_process'
import { accessSync, constants, existsSync, mkdirSync, readdirSync, readFileSync, rmSync, writeFileSync } from 'node:fs'
import { homedir, tmpdir } from 'node:os'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'

/** 脚本自身所在目录（apps/webui/frontend/scripts），用于定位 ../src/router/routes.ts */
const here = dirname(fileURLToPath(import.meta.url))

// ---------------------------------------------------------------------------
// 参数
// ---------------------------------------------------------------------------

const HELP = `五档视口冒烟（#348 检查 3）——零依赖 CDP 客户端

用法
  node scripts/viewport-smoke.mjs [选项]

连接
  --base <url>         站点根，默认 http://127.0.0.1:8080（dzweb 的 HTTP 端口，不是 5173）
  --token <jwt>        已登录会话 token；也可用环境变量 DZ_SMOKE_TOKEN
  --user <name>        用账号密码登录；也可用环境变量 DZ_SMOKE_USER（默认 admin）
  --pass <word>        配合 --user；也可用环境变量 DZ_SMOKE_PASS
  --cdp <url>          复用已开着的浏览器调试端点（如 http://127.0.0.1:9222），不自己启动 Chrome
  --chrome <path>      Chrome 可执行文件；也可用环境变量 CHROME_PATH
                       都不给时先探 Playwright 缓存 Chromium（Linux
                       $HOME/.cache/ms-playwright/chromium-*/chrome-linux/chrome；
                       Windows %LOCALAPPDATA%/ms-playwright/chromium-*/chrome-win/chrome.exe），
                       再探系统安装位置（常见发行版路径与 Windows 的 Chrome/Edge）；
                       其它自下载位置（如 chrome-for-testing 非上述缓存布局）请显式指定

视口（--viewport 可重复指定 name 或 name=宽x高）
  默认跑五档：desktop1600=1600x900、laptop1366=1366x768、tablet1024=1024x768、
             tablet768=768x1024、mobile390=390x844
  移动视口（宽度 ≤390，含预设 mobile390）默认启用触摸模拟，使 @media (pointer: coarse) 生效；
  桌面/平板不启用触摸模拟（pointer: coarse 为 false；不改变既有指针类型）
  --touch <auto|on|off> 触摸模拟开关，默认 auto（auto=仅移动视口启用，on=全部启用，off=全部关闭）

范围
  --routes <a,b,c>     只跑这些路由（默认全部已登记路由）
  --themes <light,dark> 只跑这些主题（默认浅色 + 深色）
  --settle <ms>        每次导航后等待渲染稳定，默认 1200
  --min-ratio <n>      正文/底色对比度下限，默认 1.15（低于它视为「看不见」）
  --max-findings <n>   每页最多列出多少条 finding，默认 8
  --keep-open          跑完不关浏览器（配合 --cdp 调试用）；会保留
                       os.tmpdir()/dz-viewport-smoke-<pid>（含 profile），用完手工删
  --json [path]        结果另存为 JSON（不写路径则打印到 stdout）
  --verbose            打印每个组合的通过情况（默认只打印失败）
  -h, --help           显示本帮助

退出码
  0 = 全部通过    1 = 有 finding    2 = 环境/参数错误（浏览器或栈不可用）
  130/143/129 = 收到 SIGINT/SIGTERM/SIGHUP（已清理 Chrome 与临时目录后退出）

前置条件
  - Node ≥ 22（需要内置 WebSocket）；无第三方依赖
  - dev 栈已起来且 8080 可访问：DZTRADER_HOME=<项目内目录> ./scripts/run-dev.sh
  - 账号已改过密（系统默认口令的首登强制改密不在本脚本处理范围）
`

/** 极简参数解析：只支持 --key value / --flag，够用且不引依赖 */
function parseArgs(argv) {
  const opts = {
    base: 'http://127.0.0.1:8080',
    token: process.env.DZ_SMOKE_TOKEN,
    user: process.env.DZ_SMOKE_USER || 'admin',
    pass: process.env.DZ_SMOKE_PASS,
    cdp: null,
    chrome: process.env.CHROME_PATH || null,
    viewports: null,
    routes: null,
    themes: ['light', 'dark'],
    touch: 'auto',
    settle: 1200,
    minRatio: 1.15,
    maxFindings: 8,
    keepOpen: false,
    json: null,
    verbose: false,
  }
  for (let i = 0; i < argv.length; i++) {
    const arg = argv[i]
    const next = () => {
      const v = argv[++i]
      if (v === undefined) fail(`缺少参数值: ${arg}`)
      return v
    }
    switch (arg) {
      case '-h':
      case '--help':
        process.stdout.write(HELP)
        process.exit(0)
        break
      case '--base': opts.base = next().replace(/\/+$/, ''); break
      case '--token': opts.token = next(); break
      case '--user': opts.user = next(); break
      case '--pass': opts.pass = next(); break
      case '--cdp': opts.cdp = next().replace(/\/+$/, ''); break
      case '--chrome': opts.chrome = next(); break
      case '--viewport': (opts.viewports ??= []).push(next()); break
      case '--routes': opts.routes = next().split(',').map((s) => s.trim()).filter(Boolean); break
      case '--themes': opts.themes = next().split(',').map((s) => s.trim()).filter(Boolean); break
      case '--touch': {
        const value = next()
        if (!['auto', 'on', 'off'].includes(value)) {
          fail(`未知的 --touch 取值: ${value}（只支持 auto / on / off，--help 看用法）`)
        }
        opts.touch = value
        break
      }
      case '--settle': opts.settle = Number(next()); break
      case '--min-ratio': opts.minRatio = Number(next()); break
      case '--max-findings': opts.maxFindings = Number(next()); break
      case '--keep-open': opts.keepOpen = true; break
      case '--json': {
        const maybePath = argv[i + 1]
        if (maybePath && !maybePath.startsWith('-')) { opts.json = next() } else { opts.json = '-' }
        break
      }
      case '--verbose': opts.verbose = true; break
      default:
        fail(`未知参数: ${arg}（--help 看用法）`)
    }
  }
  return opts
}

/**
 * 已启动的 Chrome 句柄。`fail()` 会直接 process.exit(2)，绕过 main 的 finally ——
 * 而 profile 目录里存着本次写入的 jwt_token（localStorage），临时目录树（profile / HOME /
 * TMPDIR）也必须回收。所以把「回收」做成模块级的一次性动作，由 fail() / finally /
 * 退出路径与信号处理器共同调用。
 */
const chromeState = { proc: null, tempRoot: null, cleaned: false }

/**
 * 关闭 Chrome 并递归删除它的临时目录树（profile + HOME + TMPDIR；幂等）。
 * POSIX 下 Chrome 以独立进程组启动（detached），这里整组 SIGKILL：只杀主进程时，
 * zygote / renderer / crashpad 子进程会在 rmSync 之后继续回写 profile（#1134 handoff
 * 观察到的偶发残留 / #1155 实测 rm 后目录被重建）；整组杀掉后仍做短暂同步重试，
 * 连续多轮确认目录不存在才返回（Atomics.wait 不占 CPU，最多约 1s）。
 */
function killChromeTree() {
  const proc = chromeState.proc
  if (!proc) return
  if (process.platform !== 'win32' && proc.pid && proc.exitCode === null && proc.signalCode === null) {
    try {
      process.kill(-proc.pid, 'SIGKILL')
      return
    } catch {
      /* 进程组已不存在（或未以进程组启动）：回退单进程 kill */
    }
  }
  try {
    proc.kill('SIGKILL')
  } catch {
    /* 已退出 */
  }
}

function cleanupChrome() {
  if (chromeState.cleaned) return
  chromeState.cleaned = true
  killChromeTree()
  if (chromeState.tempRoot) {
    let cleanRounds = 0
    for (let attempt = 0; attempt < 40; attempt++) {
      try {
        rmSync(chromeState.tempRoot, { recursive: true, force: true })
      } catch {
        /* 删不掉也不该让脚本崩：调用方可能正要报错退出 */
      }
      if (existsSync(chromeState.tempRoot)) {
        cleanRounds = 0
      } else if (++cleanRounds >= 4) {
        return
      }
      Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, 25)
    }
  }
}

function fail(message) {
  cleanupChrome()
  process.stderr.write(`viewport-smoke: ${message}\n`)
  process.exit(2)
}

/** 终止信号 → 128+signum 退出码（POSIX shell 惯例；非零，绝不吞掉既有错误） */
const SIGNAL_EXIT_CODES = { SIGINT: 130, SIGTERM: 143, SIGHUP: 129 }

/**
 * 注册终止信号清理（#1155）：Ctrl-C / job_kill / 宿主超时等以信号终止时不会走到
 * finally / main().catch，含 jwt_token 的临时目录树会留在 os.tmpdir()。
 * 处理器同步调用幂等 cleanupChrome() 后以 128+signum 非零退出；平台不支持该信号时跳过注册。
 * `--keep-open` 的正常结束路径仍是 finally 里有意的「不清理」，其残留见 --help 与 A10。
 */
function installSignalCleanup() {
  for (const [signal, exitCode] of Object.entries(SIGNAL_EXIT_CODES)) {
    try {
      process.on(signal, () => {
        cleanupChrome()
        process.stderr.write(`viewport-smoke: 收到 ${signal}，已关闭 Chrome 并清理临时目录（退出码 ${exitCode}）\n`)
        process.exit(exitCode)
      })
    } catch {
      /* 平台不支持该信号（如部分 Windows 环境）：不影响其它信号与既有清理路径 */
    }
  }
}

installSignalCleanup()

// ---------------------------------------------------------------------------
// 常量：视口与路由
// ---------------------------------------------------------------------------

/** 移动视口判据（单一维护处）：宽度 ≤ 此值按移动设备处理（mobile 指标、默认触摸模拟） */
const MOBILE_MAX_WIDTH = 390

/** 视口是否属于移动档（宽度 ≤ MOBILE_MAX_WIDTH，含预设 mobile390） */
function isMobileViewport(viewport) {
  return viewport.width <= MOBILE_MAX_WIDTH
}

/** 默认五档视口（#348 验收标准 5）。高度对 1024/768 两档取竖屏尺寸（平板手持场景）。 */
const DEFAULT_VIEWPORTS = [
  { name: 'desktop1600', width: 1600, height: 900 },
  { name: 'laptop1366', width: 1366, height: 768 },
  { name: 'tablet1024', width: 1024, height: 768 },
  { name: 'tablet768', width: 768, height: 1024 },
  { name: 'mobile390', width: 390, height: 844 },
]

/**
 * 从 `src/router/routes.ts` 的 appRoutes 里抽路由（单一真相源，不在脚本里抄第二份）。
 *
 * 为什么用正则而不是 import：routes.ts 里 `component: () => import(...)` 是动态导入，
 * 在 Node 里直接 import 会去解析 .vue；而 routes.ts 本身是 TS。正则只取 `path: '...'`
 * 与 `meta: { ... wip: true }`，够用且零依赖。
 *
 * 排除项（各有理由，不是漏覆盖）：
 *   - `/login`：public 路由，脚本本身要先落它写 localStorage，不必再作为被测页
 *   - 404 兜底 `/:pathMatch(.*)*`：不是真实页面
 *   - 带 `wip: true` 的占位页：都是同一个 PlaceholderView，扫一遍等价
 */
function loadRoutes() {
  const file = join(here, '..', 'src', 'router', 'routes.ts')
  let source
  try {
    source = readFileSync(file, 'utf8')
  } catch {
    fail(`读不到路由表 ${file}（脚本必须在 apps/webui/frontend/scripts/ 下运行）`)
  }
  const routes = []
  // 每条路由是一个 `{ path: '...', ... }` 对象字面量；按行扫描够用（项目内写法单行）
  for (const line of source.split('\n')) {
    const pathMatch = /\bpath:\s*'([^']+)'/.exec(line)
    if (!pathMatch) continue
    const path = pathMatch[1]
    if (path === '/login' || path.includes('pathMatch')) continue
    if (/\bwip:\s*true\b/.test(line)) continue
    routes.push(path)
  }
  if (routes.length === 0) fail(`${file} 里没抽到任何路由（routes.ts 写法变了吗？）`)
  return routes
}

// 探测 Chrome 的候选位置。与 `scripts/smoke-ui.sh` 的 `CHROME_CANDIDATES` 必须是**同一份、
// 同一顺序**（`scripts/smoke-ui.sh --selftest` 有漂移守卫）——改这里必须同步改 bash 侧。
// 优先级：显式 --chrome / CHROME_PATH（最优先）> 本表顺序。Playwright 缓存排在系统路径之前是
// 有意决定：`--selftest` 在假 HOME 下即使宿主装了系统 Chrome 也能确定性命中 Playwright。
// Windows 路径统一用 / 分隔（Node 与 Git Bash 都接受），%LOCALAPPDATA% 与 $HOME 由
// expandChromeCandidate() 展开。
const CHROME_CANDIDATES = [
  '$HOME/.cache/ms-playwright/chromium-*/chrome-linux/chrome',
  '%LOCALAPPDATA%/ms-playwright/chromium-*/chrome-win/chrome.exe',
  '/usr/bin/google-chrome',
  '/usr/bin/google-chrome-stable',
  '/usr/bin/chromium',
  '/usr/bin/chromium-browser',
  '/snap/bin/chromium',
  'C:/Program Files/Google/Chrome/Application/chrome.exe',
  'C:/Program Files (x86)/Google/Chrome/Application/chrome.exe',
  'C:/Program Files/Microsoft/Edge/Application/msedge.exe',
]

/**
 * 展开单个 Chrome 候选模板（与 `scripts/smoke-ui.sh` 的 `find_chrome` 同语义）：
 *   - `%LOCALAPPDATA%`：仅当 process.env.LOCALAPPDATA 非空时展开，`\` 归一成 `/`；
 *   - `$HOME`：用 homedir()，`\` 归一成 `/`；
 *   - 不含 `*` 返回 `[expanded]`；
 *   - 含 `*` 只支持本表形态（一个目录段的 `chromium-*`）：在 parentDir 下 readdirSync 过滤
 *     前后缀，按数字版本倒序（高版本优先）构造路径；
 *   - 目录不存在 / 读失败 / 占位符缺值返回 `[]`。
 */
function expandChromeCandidate(template) {
  let expanded = template
  if (expanded.includes('%LOCALAPPDATA%')) {
    const localAppData = process.env.LOCALAPPDATA
    if (!localAppData) return []
    expanded = expanded.replaceAll('%LOCALAPPDATA%', localAppData.replaceAll('\\', '/'))
  }
  if (expanded.includes('$HOME')) {
    const home = homedir()
    if (!home) return []
    expanded = expanded.replaceAll('$HOME', home.replaceAll('\\', '/'))
  }
  if (!expanded.includes('*')) return [expanded]

  // 本表只有「一个目录段 chromium-*」这种形态：用 * 前最后一个 / 与 * 后第一个 / 定位。
  const star = expanded.indexOf('*')
  const lastSlashBefore = expanded.lastIndexOf('/', star)
  const nextSlashAfter = expanded.indexOf('/', star)
  if (lastSlashBefore < 0 || nextSlashAfter < 0) return []
  const parentDir = expanded.slice(0, lastSlashBefore)
  const segment = expanded.slice(lastSlashBefore + 1, nextSlashAfter)
  const starInSegment = segment.indexOf('*')
  if (starInSegment < 0 || segment.indexOf('*', starInSegment + 1) >= 0) return []
  const prefix = segment.slice(0, starInSegment)
  const suffix = segment.slice(starInSegment + 1)
  const rest = expanded.slice(nextSlashAfter + 1)
  let entries
  try {
    entries = readdirSync(parentDir)
  } catch {
    return []
  }
  return entries
    .filter((e) => e.startsWith(prefix) && e.endsWith(suffix) && e.length >= prefix.length + suffix.length)
    .sort((a, b) => b.localeCompare(a, 'en', { numeric: true }))
    .map((e) => join(parentDir, e, rest))
}

/**
 * 可执行文件判定：显式 --chrome 与自动候选共用。POSIX 下与 smoke-ui.sh 的 [ -x ] 对齐；
 * Windows 没有 POSIX 可执行位（X_OK 不区分），沿用 existsSync 语义。
 */
function isExecutableFile(p) {
  if (!existsSync(p)) return false
  if (process.platform === 'win32') return true
  try {
    accessSync(p, constants.X_OK)
    return true
  } catch {
    return false
  }
}

/** 探测 Chrome：--chrome / CHROME_PATH 优先，否则按 CHROME_CANDIDATES 顺序（Playwright 缓存 -> 系统安装位置） */
function detectChrome(explicit) {
  if (explicit) {
    if (!existsSync(explicit)) fail(`--chrome/CHROME_PATH 指向的文件不存在: ${explicit}`)
    if (!isExecutableFile(explicit)) fail(`--chrome/CHROME_PATH 指向的文件不可执行: ${explicit}`)
    return explicit
  }
  for (const template of CHROME_CANDIDATES) {
    for (const candidate of expandChromeCandidate(template)) {
      if (isExecutableFile(candidate)) return candidate
    }
  }
  fail(
    '找不到 Chrome/Chromium。已探测 Playwright 缓存（$HOME/.cache/ms-playwright、%LOCALAPPDATA%/ms-playwright）与系统安装位置；\n' +
      '用 --chrome <path> 指定，或设置 CHROME_PATH。\n' +
      '（本仓未引入 playwright/puppeteer 依赖：脚本走原生 CDP）',
  )
}

// ---------------------------------------------------------------------------
// CDP 客户端（内置 WebSocket，无依赖）
// ---------------------------------------------------------------------------

const sleep = (ms) => new Promise((r) => setTimeout(r, ms))

async function getJson(url, init) {
  const res = await fetch(url, init)
  if (!res.ok) throw new Error(`${url} → HTTP ${res.status}`)
  return res.json()
}

/**
 * Chrome stderr 采集（环形缓冲）：保留 Chrome 自身错误首行 + 最近若干行。
 * 子进程 stderr 分块到达，一行可能跨 chunk / 跨 chunk 拼接，所以先攒在 pendingLine 里，
 * 遇换行才成行；超长行截断到 maxLineChars，避免单个巨型 chunk 撑爆内存。
 */
function createStderrTail({ tailLines = 8, maxLineChars = 300 } = {}) {
  let firstLine = null
  let lineCount = 0
  let pendingLine = ''
  let pendingTruncated = false
  const recent = [] // 最近 tailLines 行；超出容量就 shift 掉最旧一行（环形缓冲）

  const recordLine = (raw) => {
    const line = raw.replace(/\r+$/, '')
    if (!line.trim()) return
    lineCount += 1
    if (firstLine === null) firstLine = line
    recent.push({ seq: lineCount, text: line })
    if (recent.length > tailLines) recent.shift()
  }
  const appendPiece = (piece) => {
    if (!piece || pendingTruncated) return
    pendingLine += piece
    if (pendingLine.length > maxLineChars) {
      pendingLine = pendingLine.slice(0, maxLineChars)
      pendingTruncated = true
    }
  }
  const flushPending = () => {
    const line = pendingTruncated ? `${pendingLine}…` : pendingLine
    pendingLine = ''
    pendingTruncated = false
    recordLine(line)
  }
  const feed = (chunk) => {
    const text = typeof chunk === 'string' ? chunk : String(chunk)
    let start = 0
    for (let i = 0; i < text.length; i++) {
      if (text[i] === '\n') {
        appendPiece(text.slice(start, i))
        flushPending()
        start = i + 1
      }
    }
    if (start < text.length) appendPiece(text.slice(start))
  }
  const flush = () => {
    if (pendingLine.length > 0 || pendingTruncated) flushPending()
  }
  /** 格式化成错误消息里的诊断段（缩进两空格）；无 stderr 时给等价说明 */
  const format = () => {
    flush()
    if (firstLine === null) {
      return '  Chrome stderr 无输出（未捕获到任何错误信息，无法从 stderr 判断失败原因）'
    }
    const lines = recent.map((entry) => entry.text)
    const parts = []
    if (!recent.some((entry) => entry.seq === 1)) parts.push(`  Chrome stderr 首行：${firstLine}`)
    parts.push(`  Chrome stderr 最近 ${lines.length} 行（共捕获 ${lineCount} 行）：`)
    for (const line of lines) parts.push(`    ${line}`)
    return parts.join('\n')
  }
  return { feed, format }
}

/** 启动 headless Chrome，返回 { proc, endpoint, userDataDir }（临时目录树必须在退出时删掉） */
async function launchChrome(chromePath, port) {
  // DSH 沙箱（workspace-write）里 $HOME 不可写：Chrome 的 crashpad handler 启动时要求可写
  // 数据库目录，默认 HOME 下会以 `chrome_crashpad_handler: --database is required` 立即退出，
  // CDP 端点永不监听。这里按 pid 在 os.tmpdir() 下建一棵临时目录树，profile / HOME / TMPDIR
  // 都放进去，与 profile 同生命周期，由 cleanupChrome() 一次递归回收（profile 里存着
  // jwt_token，任何早退路径都不能泄漏）。同时显式关掉 crash reporter / breakpad。
  const tempRoot = join(tmpdir(), `dz-viewport-smoke-${process.pid}`)
  const profileDir = join(tempRoot, 'profile')
  const homeDir = join(tempRoot, 'home')
  const tmpDir = join(tempRoot, 'tmp')
  chromeState.tempRoot = tempRoot
  try {
    rmSync(tempRoot, { recursive: true, force: true })
    mkdirSync(profileDir, { recursive: true })
    mkdirSync(homeDir, { recursive: true })
    mkdirSync(tmpDir, { recursive: true })
  } catch (err) {
    fail(`无法创建 Chrome 临时目录 ${tempRoot}：${err.message}`)
  }

  const stderrTail = createStderrTail()
  let proc
  try {
    proc = spawn(
      chromePath,
      [
        '--headless=new',
        `--remote-debugging-port=${port}`,
        '--no-sandbox',
        '--disable-gpu',
        '--disable-dev-shm-usage',
        '--disable-crash-reporter',
        '--disable-breakpad',
        // 连续导航时 Chrome 的 BFCache 会让后续文档偶发卡在资源加载/load 事件；
        // 视口扫描不做后退导航，显式关闭（与 Playwright 默认开关同款）。
        '--disable-back-forward-cache',
        '--hide-scrollbars',
        '--no-first-run',
        '--no-default-browser-check',
        `--user-data-dir=${profileDir}`,
        'about:blank',
      ],
      {
        // 只捕获 stderr（启动失败时 Chrome 自己写的错误首行在其中）；stdout 仍丢弃。
        // HOME / TMPDIR 指向可写临时目录（POSIX；Windows 的 TEMP/TMP 同样指向该目录），
        // 其余环境原样继承（PATH 等）；Windows 侧另由显式 --user-data-dir 与崩溃报告开关兜底。
        stdio: ['ignore', 'ignore', 'pipe'],
        env: { ...process.env, HOME: homeDir, TMPDIR: tmpDir, TEMP: tmpDir, TMP: tmpDir },
        // POSIX：独立进程组，cleanupChrome 用 -pid 整组 SIGKILL（含 zygote/renderer/crashpad）；
        // 否则子进程会在主进程死后继续回写临时 profile（见 cleanupChrome 注释）。
        // Windows 无进程组 kill 语义：保持 detached:false，由 proc.kill 终止主进程。
        detached: process.platform !== 'win32',
      },
    )
  } catch (err) {
    fail(`无法启动 Chrome（${chromePath}）：${err.message}`)
  }
  chromeState.proc = proc
  proc.stderr.setEncoding('utf8')
  proc.stderr.on('data', (chunk) => stderrTail.feed(chunk))
  proc.stderr.on('error', () => {
    /* 读 stderr 失败不影响启动探测；真因仍在退出诊断里 */
  })

  // 早退 / spawn error 立即失败，不等 20s 超时。'close' 在 stderr 流排空后触发（能带出
  // crashpad 首行）；若 'exit' 先到且孙进程还持有 stderr，最多再等 250ms 就报错。
  let earlyExit = null
  const earlyExitPromise = new Promise((resolve) => {
    let settled = false
    const settle = (info) => {
      if (settled) return
      settled = true
      earlyExit = info
      resolve(info)
    }
    proc.on('error', (err) => settle({ error: err }))
    proc.on('close', (code, signal) => settle({ code, signal }))
    proc.on('exit', (code, signal) => {
      const timer = setTimeout(() => settle({ code, signal }), 250)
      timer.unref?.()
    })
  })

  const endpoint = `http://127.0.0.1:${port}`
  const deadline = Date.now() + 20000
  while (Date.now() < deadline) {
    if (earlyExit) break
    try {
      await getJson(`${endpoint}/json/version`)
      return { proc, endpoint, userDataDir: profileDir }
    } catch {
      await Promise.race([sleep(250), earlyExitPromise])
    }
  }
  if (!earlyExit && (proc.exitCode !== null || proc.signalCode !== null)) {
    await Promise.race([earlyExitPromise, sleep(300)])
  }
  if (earlyExit?.error) {
    fail(`Chrome 启动失败（spawn error）：${earlyExit.error.message}\n${stderrTail.format()}`)
  }
  if (earlyExit) {
    const how = earlyExit.signal ? `signal ${earlyExit.signal}` : `退出码 ${earlyExit.code}`
    fail(`Chrome 启动失败（进程提前退出，${how}），端点 ${endpoint} 不可达\n${stderrTail.format()}`)
  }
  fail(`Chrome 启动超时（20s），端点 ${endpoint} 不可达\n${stderrTail.format()}`)
}

/** 打开一个 CDP 会话，返回 { send, on, close } */
function connect(wsUrl) {
  return new Promise((resolve, reject) => {
    const ws = new WebSocket(wsUrl)
    let nextId = 1
    const pending = new Map()
    const handlers = new Map()
    ws.addEventListener('open', () => {
      resolve({
        send(method, params = {}) {
          const id = nextId++
          return new Promise((res, rej) => {
            pending.set(id, { res, rej })
            ws.send(JSON.stringify({ id, method, params }))
          })
        },
        on(event, handler) {
          if (!handlers.has(event)) handlers.set(event, [])
          handlers.get(event).push(handler)
        },
        close() {
          ws.close()
        },
      })
    })
    ws.addEventListener('message', (ev) => {
      const msg = JSON.parse(ev.data)
      if (msg.id && pending.has(msg.id)) {
        const { res, rej } = pending.get(msg.id)
        pending.delete(msg.id)
        if (msg.error) rej(new Error(`${msg.error.message ?? JSON.stringify(msg.error)}`))
        else res(msg.result)
        return
      }
      if (msg.method && handlers.has(msg.method)) {
        for (const h of handlers.get(msg.method)) h(msg.params)
      }
    })
    ws.addEventListener('error', (e) => reject(new Error(`WebSocket 失败: ${e.message ?? e}`)))
  })
}

/** 连到第一个 page target（Chrome 启动时带 about:blank，必然存在） */
async function connectPage(endpoint) {
  const targets = await getJson(`${endpoint}/json/list`)
  const page = targets.find((t) => t.type === 'page')
  if (!page) fail('浏览器里没有 page target（Chrome 版本差异？）')
  const client = await connect(page.webSocketDebuggerUrl)
  await client.send('Page.enable')
  await client.send('Runtime.enable')
  return client
}

async function evaluate(client, expression) {
  const result = await client.send('Runtime.evaluate', {
    expression,
    awaitPromise: true,
    returnByValue: true,
  })
  if (result.exceptionDetails) {
    const desc = result.exceptionDetails.exception?.description ?? JSON.stringify(result.exceptionDetails)
    throw new Error(`页面内脚本抛错: ${desc}`)
  }
  return result.result.value
}

/** 导航并等 load 事件（不依赖固定 sleep 判定加载完成） */
async function navigate(client, url, timeoutMs = 20000) {
  let loadFired = false
  const onLoad = () => {
    loadFired = true
  }
  client.on('Page.loadEventFired', onLoad)
  await client.send('Page.navigate', { url })
  const deadline = Date.now() + timeoutMs
  while (!loadFired && Date.now() < deadline) await sleep(60)
  if (!loadFired) throw new Error(`导航超时（${timeoutMs}ms）: ${url}`)
}

// ---------------------------------------------------------------------------
// 页面内审计（作为字符串注入，只依赖浏览器 API）
// ---------------------------------------------------------------------------

/**
 * 在页面里跑的三项检查。写成独立函数再 toString() 注入，便于本地阅读与改。
 * 返回 { themeClass, viewportWidth, clientWidth, scrollWidth, overflow, overflowEls,
 *        invisible, totalInvisible, pointerCoarse }
 * pointerCoarse（matchMedia('(pointer: coarse)')）仅诊断字段，不参与断言。
 */
function pageAudit({ minRatio, maxFindings }) {
  const parseColor = (text) => {
    const m = /rgba?\(([^)]+)\)/.exec(text || '')
    if (!m) return null
    const parts = m[1].split(/[,\s/]+/).filter(Boolean).map(Number)
    if (parts.length < 3) return null
    return { r: parts[0], g: parts[1], b: parts[2], a: parts.length > 3 ? parts[3] : 1 }
  }
  const composite = (fg, bg) => {
    const a = fg.a
    return {
      r: fg.r * a + bg.r * (1 - a),
      g: fg.g * a + bg.g * (1 - a),
      b: fg.b * a + bg.b * (1 - a),
      a: 1,
    }
  }
  const channel = (c) => {
    const s = c / 255
    return s <= 0.03928 ? s / 12.92 : ((s + 0.055) / 1.055) ** 2.4
  }
  const luminance = (c) => 0.2126 * channel(c.r) + 0.7152 * channel(c.g) + 0.0722 * channel(c.b)
  const ratio = (a, b) => {
    const la = luminance(a)
    const lb = luminance(b)
    return (Math.max(la, lb) + 0.05) / (Math.min(la, lb) + 0.05)
  }

  // 有效底色：从根元素往下逐层合成（canvas 默认白）
  const canvas = { r: 255, g: 255, b: 255, a: 1 }
  const effectiveBackground = (el) => {
    const chain = []
    for (let node = el; node && node.nodeType === 1; node = node.parentElement) chain.push(node)
    chain.reverse()
    let bg = canvas
    for (const node of chain) {
      const own = parseColor(getComputedStyle(node).backgroundColor)
      if (own && own.a > 0) bg = own.a >= 1 ? own : composite(own, bg)
    }
    return bg
  }

  const describe = (el) => {
    const id = el.id ? `#${el.id}` : ''
    const cls = typeof el.className === 'string' && el.className
      ? `.${el.className.trim().split(/\s+/).slice(0, 3).join('.')}`
      : ''
    const text = (el.textContent || '').trim().replace(/\s+/g, ' ').slice(0, 40)
    return `${el.tagName.toLowerCase()}${id}${cls} "${text}"`
  }

  const vw = window.innerWidth
  const docEl = document.documentElement
  const scrollWidth = Math.max(docEl.scrollWidth, document.body ? document.body.scrollWidth : 0)
  const clientWidth = docEl.clientWidth
  const overflow = scrollWidth > clientWidth + 1

  // 溢出元素：右边界超出视口 1px 以上，或左边界为负（排除 fixed 装饰层与 0 尺寸）
  const overflowEls = []
  const invisible = []
  const seen = new Set()
  for (const el of document.querySelectorAll('*')) {
    const rect = el.getBoundingClientRect()
    if (overflow && rect.width > 0 && rect.height > 0) {
      if (rect.right > vw + 1 || rect.left < -1) {
        overflowEls.push({ selector: describe(el), right: Math.round(rect.right), left: Math.round(rect.left) })
      }
    }
    // 自身文本节点非空白 → 参与「文字不可见」检查
    const hasOwnText = [...el.childNodes].some(
      (n) => n.nodeType === 3 && (n.textContent || '').trim().length > 0,
    )
    if (!hasOwnText) continue
    if (el.getClientRects().length === 0) continue
    if (rect.width < 4 || rect.height < 4) continue
    const style = getComputedStyle(el)
    if (style.visibility === 'hidden' || style.display === 'none' || style.opacity === '0') continue
    const fgRaw = parseColor(style.color)
    if (!fgRaw || fgRaw.a === 0) continue
    const bg = effectiveBackground(el)
    const fg = fgRaw.a < 1 ? composite(fgRaw, bg) : fgRaw
    const r = ratio(fg, bg)
    if (r < minRatio) {
      const key = `${describe(el)}|${r.toFixed(2)}`
      if (seen.has(key)) continue
      seen.add(key)
      invisible.push({
        selector: describe(el),
        ratio: Number(r.toFixed(3)),
        color: style.color,
        background: `rgb(${Math.round(bg.r)}, ${Math.round(bg.g)}, ${Math.round(bg.b)})`,
      })
    }
  }
  overflowEls.sort((a, b) => b.right - a.right)
  invisible.sort((a, b) => a.ratio - b.ratio)
  return {
    themeClass: docEl.className,
    viewportWidth: vw,
    clientWidth,
    scrollWidth,
    overflow,
    overflowEls: overflowEls.slice(0, maxFindings),
    invisible: invisible.slice(0, maxFindings),
    totalInvisible: invisible.length,
    pointerCoarse: matchMedia('(pointer: coarse)').matches,
  }
}

// ---------------------------------------------------------------------------
// 主流程
// ---------------------------------------------------------------------------

async function login(base, user, pass) {
  const res = await fetch(`${base}/api/login`, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ username: user, password: pass }),
  })
  const body = await res.json().catch(() => ({}))
  if (!res.ok || !body.token) {
    fail(
      `登录失败（HTTP ${res.status} ${body.code ?? ''}）。\n` +
        '  若是默认口令账户，首登会被强制改密——本脚本不处理该流程，请用改过密的 dev home。',
    )
  }
  if (body.must_change_password) {
    fail('该账户被标记「必须改密」（must_change_password=1），请先改密再跑本脚本。')
  }
  return body
}

function parseViewportArg(text) {
  const m = /^([a-z0-9_-]+)=(\d+)x(\d+)$/i.exec(text)
  if (m) return { name: m[1], width: Number(m[2]), height: Number(m[3]) }
  const preset = DEFAULT_VIEWPORTS.find((v) => v.name === text)
  if (!preset) fail(`未知视口: ${text}（用 name=宽x高，或 --help 看预设名）`)
  return preset
}

function summarize(results) {
  const failed = results.filter((r) => r.findings.length > 0)
  const lines = []
  lines.push('')
  lines.push(
    `视口冒烟结果：${results.length} 个组合，${results.length - failed.length} 通过，${failed.length} 失败`,
  )
  for (const r of failed) {
    lines.push('')
    lines.push(`✗ ${r.theme} ${r.viewport.name} (${r.viewport.width}x${r.viewport.height}) ${r.route}`)
    for (const f of r.findings) lines.push(`    ${f}`)
  }
  return lines.join('\n')
}

async function main() {
  const opts = parseArgs(process.argv.slice(2))
  const routes = opts.routes ?? loadRoutes()
  const viewports = (opts.viewports ?? DEFAULT_VIEWPORTS.map((v) => v.name)).map(parseViewportArg)
  const themes = opts.themes
  for (const theme of themes) {
    if (!['light', 'dark'].includes(theme)) fail(`未知主题: ${theme}（只支持 light / dark）`)
  }

  // 栈可用性（先探一次，避免起了浏览器才发现 8080 没开）。
  // /health 返回纯文本 "ok" 而非 JSON，所以这里直接 fetch 判状态码。
  try {
    const res = await fetch(`${opts.base}/health`)
    if (!res.ok) throw new Error(`HTTP ${res.status}`)
  } catch (err) {
    fail(`无法访问 ${opts.base}/health：${err.message}\n  先起栈：DZTRADER_HOME=<项目内目录> ./scripts/run-dev.sh`)
  }

  const auth = opts.token ? { token: opts.token, user: { username: opts.user, role: 'admin' } } : await login(opts.base, opts.user, opts.pass)
  if (!opts.token) auth.user = (await getJson(`${opts.base}/api/user/me`, { headers: { Authorization: `Bearer ${auth.token}` } }).catch(() => null)) ?? auth.user

  const port = 9333
  let endpoint = opts.cdp
  if (!endpoint) {
    const chromePath = detectChrome(opts.chrome)
    endpoint = (await launchChrome(chromePath, port)).endpoint
  }
  let client
  try {
    client = await connectPage(endpoint)
  } catch (err) {
    cleanupChrome()
    fail(`连接浏览器调试端点失败：${err.message}`)
  }

  const auditSource = `(${pageAudit.toString()})(${JSON.stringify({ minRatio: opts.minRatio, maxFindings: opts.maxFindings })})`
  const results = []

  try {
    for (const theme of themes) {
      for (const viewport of viewports) {
        await client.send('Emulation.setDeviceMetricsOverride', {
          width: viewport.width,
          height: viewport.height,
          deviceScaleFactor: 1,
          mobile: isMobileViewport(viewport),
        })
        // 触摸模拟：每个视口都**显式**发送 setTouchEmulationEnabled（含非触摸视口的
        // enabled:false 复位）。循环是 themes 外层、viewports 内层，默认最后一档
        // mobile390 启用触摸后，下一个主题的 desktop1600 会继承上一次的触摸状态；
        // 不复位就会把桌面视口变成 pointer: coarse。
        const touchEnabled =
          opts.touch === 'on' || (opts.touch === 'auto' && isMobileViewport(viewport))
        await client.send(
          'Emulation.setTouchEmulationEnabled',
          touchEnabled ? { enabled: true, maxTouchPoints: 5 } : { enabled: false },
        )
        for (const route of routes) {
          // 先落到同源的 /login（public）写 localStorage，再进目标路由：
          // token / 主题都必须在应用挂载**之前**就位，否则首帧用默认主题渲染。
          await navigate(client, `${opts.base}/login`)
          await evaluate(
            client,
            `(() => {
              localStorage.setItem('jwt_token', ${JSON.stringify(auth.token)});
              localStorage.setItem('user_info', ${JSON.stringify(JSON.stringify(auth.user ?? {}))});
              localStorage.removeItem('must_change_password');
              localStorage.setItem('theme', ${JSON.stringify(theme)});
              return true;
            })()`,
          )
          await navigate(client, `${opts.base}${route}`)
          await sleep(opts.settle)

          const raw = await evaluate(client, auditSource)
          const findings = []
          const expectedClass = theme
          if (!raw.themeClass.split(/\s+/).includes(expectedClass)) {
            findings.push(
              `主题未生效：<html class="${raw.themeClass}"> 期望包含 "${expectedClass}"（useTheme 未挂载？）`,
            )
          }
          if (raw.overflow) {
            const worst = raw.overflowEls
              .slice(0, 3)
              .map((e) => `${e.selector} right=${e.right}`)
              .join('；')
            findings.push(
              `横向溢出：scrollWidth=${raw.scrollWidth} > clientWidth=${raw.clientWidth}${worst ? `｜${worst}` : ''}`,
            )
          }
          for (const item of raw.invisible) {
            findings.push(`文字与底色不可区分 ${item.ratio}:1｜${item.selector} color=${item.color} bg=${item.background}`)
          }
          results.push({ theme, viewport, route, findings, raw })
          if (opts.verbose) {
            process.stdout.write(
              `${findings.length === 0 ? '✓' : '✗'} ${theme} ${viewport.name} ${route}` +
                `${findings.length === 0 ? '' : ` (${findings.length} findings)`}\n`,
            )
          }
        }
      }
    }
  } finally {
    if (!opts.keepOpen) {
      client.close()
      cleanupChrome()
    }

    process.stdout.write(summarize(results) + '\n')

    const payload = {
      generatedAt: new Date().toISOString(),
      base: opts.base,
      minRatio: opts.minRatio,
      total: results.length,
      failed: results.filter((r) => r.findings.length > 0).length,
      results: results.map((r) => ({
        theme: r.theme,
        viewport: r.viewport,
        route: r.route,
        findings: r.findings,
        scrollWidth: r.raw.scrollWidth,
        clientWidth: r.raw.clientWidth,
        invisibleCount: r.raw.totalInvisible,
        pointerCoarse: r.raw.pointerCoarse,
      })),
    }
    if (opts.json === '-') {
      process.stdout.write(JSON.stringify(payload, null, 2) + '\n')
    } else if (opts.json) {
      writeFileSync(opts.json, JSON.stringify(payload, null, 2) + '\n', 'utf8')
      process.stdout.write(`JSON 结果已写入 ${opts.json}\n`)
    }

    process.exitCode = payload.failed > 0 ? 1 : 0
  }
}

main().catch((err) => {
  // 兜底：main 的 try/finally 覆盖不到「进 try 之前就抛」的路径（如 loadRoutes）。
  // cleanupChrome 幂等，多调一次没有代价，但能保证任何异常退出都不留含 token 的 profile。
  cleanupChrome()
  process.stderr.write(`viewport-smoke: 未捕获异常: ${err.stack ?? err.message}\n`)
  process.exit(2)
})
