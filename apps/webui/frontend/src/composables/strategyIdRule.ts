/**
 * 手工下单策略 ID 规则的前端镜像（#1309；契约 rest §2.9.12「`strategy_id` 规则」、§4；
 * 契约 webui-ws §5 第 27 条；ADR 0100）。
 *
 * 无 Vue / store 依赖的纯函数模块；前后端同规则、**后端权威**：
 * - 后端命名规则唯一真相源：`libs/platform/include/dztrader/platform/strategy_register.h`
 *   的 `validate_strategy_id`；
 * - 后端保留进程名/前缀唯一登记表：`libs/process/include/dztrader/process/reserved_process_names.h`。
 *
 * 本模块只负责**即时校验、大小写规范化与未匹配提示**；后端仍会按同一规则预检并返回
 * 400 `invalid_strategy_id`。
 *
 * 口径：
 * - 输入先 `trim()`（保持下单板草稿去空白语义）；
 * - 空串在**校验层**合法（下单板提交时归一为 `/manual`），命名规则函数自身判空非法；
 * - 手输只允许精确字面 `/manual` 作为保留值；`/external`、`/sync` 及其他任何 `/` 开头值拒绝；
 * - 非保留值：1–63 字节、仅 ASCII 字母/数字/`_`/`-`/`.`；`.` 分段，每段非空且首尾必须为
 *   字母或数字、中间可含 `[A-Za-z0-9_-]`；第一段不得是 Windows 设备名；不得等于系统保留
 *   进程名或命中保留前缀（ASCII 大小写不敏感）；`stg.` 开头按普通合法策略 ID 处理；
 * - 大小写折叠仅 A–Z → a–z（自己实现，不用会折叠非 ASCII 的 `toLowerCase()`）。
 */
import { utf8Bytes } from './byteLength'

/** 手工单默认且唯一合法的保留策略 ID（`platform::STRATEGY_ID_MANUAL` 的前端对照） */
export const MANUAL_STRATEGY_ID = '/manual'

/** 策略 ID 上限 = `sizeof(StrategyId) - 1`（63 字节） */
export const STRATEGY_ID_MAX_BYTES = 63

/** 合法但未匹配已注册策略时的即时提示（契约 rest §4 / webui-ws §5 第 27 条，精确文本） */
export const STRATEGY_ID_UNMATCHED_NOTICE = '未匹配到已注册策略，将按原样归属'

/** 保留值拒绝原因（契约 rest §2.9.12：只允许精确字面 `/manual`） */
const RESERVED_VALUE_REASON = '策略ID 只允许 /manual 作为保留值，不能使用 /external、/sync 或其他 / 开头值'

/** Windows 设备名（第一段，ASCII 大小写不敏感；镜像后端 `validate_strategy_id`） */
const WINDOWS_DEVICE_NAMES: readonly string[] = [
  'con', 'prn', 'aux', 'nul',
  'com1', 'com2', 'com3', 'com4', 'com5', 'com6', 'com7', 'com8', 'com9',
  'lpt1', 'lpt2', 'lpt3', 'lpt4', 'lpt5', 'lpt6', 'lpt7', 'lpt8', 'lpt9',
]

/** 系统保留进程名（精确等值，ASCII 大小写不敏感；镜像后端保留登记表） */
const RESERVED_PROCESS_NAMES: readonly string[] = ['dztraderd', 'dzweb', 'dzsysmon']

/** 系统保留进程名前缀（ASCII 大小写不敏感；镜像后端保留登记表） */
const RESERVED_PROCESS_PREFIXES: readonly string[] = ['dzmd_', 'dztd_']

/** 允许字符：仅 ASCII 字母 / 数字 / `_` / `-` / `.` */
const ALLOWED_CHARACTERS = /^[A-Za-z0-9_.-]+$/

/** 单个点分段：首尾必须为 ASCII 字母或数字，中间可含 `[A-Za-z0-9_-]`（禁止 `_`/`-` 作段首尾） */
const VALID_SEGMENT = /^[A-Za-z0-9](?:[A-Za-z0-9_-]*[A-Za-z0-9])?$/

/** 仅把 ASCII A–Z 折叠成 a–z，其他字符原样保留（镜像后端 `ascii_lower`） */
export function asciiLower(text: string): string {
  let result = ''
  for (const ch of text) {
    const code = ch.charCodeAt(0)
    result += code >= 65 && code <= 90 ? String.fromCharCode(code + 32) : ch
  }
  return result
}

/** 非保留值的命名规则校验；返回可读中文原因（空串 = 合法） */
function namingRuleReason(value: string): string {
  if (value === '') return '策略ID 不能为空'
  const bytes = utf8Bytes(value)
  if (bytes > STRATEGY_ID_MAX_BYTES) {
    return `策略ID 不能超过 ${STRATEGY_ID_MAX_BYTES} 字节（当前 ${bytes}）`
  }
  if (!ALLOWED_CHARACTERS.test(value)) {
    return '策略ID 含非法字符，仅允许 ASCII 字母、数字、下划线、连字符与点号'
  }
  const segments = value.split('.')
  if (!segments.every(segment => VALID_SEGMENT.test(segment))) {
    return '策略ID 的每个分段必须以字母或数字开头和结尾，不能以点号开头/结尾或出现连续点号，下划线与连字符也不能作分段首尾'
  }
  const firstSegment = segments[0] ?? ''
  if (WINDOWS_DEVICE_NAMES.includes(asciiLower(firstSegment))) {
    return '策略ID 的首段不能是 Windows 设备名（con/prn/aux/nul/com1–com9/lpt1–lpt9）'
  }
  const lower = asciiLower(value)
  if (RESERVED_PROCESS_NAMES.includes(lower)
    || RESERVED_PROCESS_PREFIXES.some(prefix => lower.startsWith(prefix))) {
    return '策略ID 不能等于系统保留进程名或命中保留前缀（dztraderd/dzweb/dzsysmon/dzmd_/dztd_）'
  }
  return ''
}

/**
 * 命名规则函数：空串判非法（命名规则本身要求 1–63 字节）；`/manual` 视为合法输入值。
 * 需要「空串合法」的校验层请用 {@link validateStrategyIdReason}。
 */
export function isValidStrategyId(raw: string): boolean {
  const value = raw.trim()
  if (value === '') return false
  if (value === MANUAL_STRATEGY_ID) return true
  if (value.startsWith('/')) return false
  return namingRuleReason(value) === ''
}

/**
 * 校验层：返回可读中文原因，**空串 = 合法**（空值提交由下单板归一为 `/manual`）；
 * 合法保留值 `/manual` 返回空串。原因文本已含「策略ID」字样。
 */
export function validateStrategyIdReason(raw: string): string {
  const value = raw.trim()
  if (value === '') return ''
  if (value === MANUAL_STRATEGY_ID) return ''
  if (value.startsWith('/')) return RESERVED_VALUE_REASON
  return namingRuleReason(value)
}

/**
 * 手工单策略 ID 规范化（契约 rest §2.9.12「大小写匹配与规范化」）：
 * - 空串 / 纯空白 / `/manual` → `/manual`；
 * - 非保留合法值按 ASCII 小写唯一命中 `registeredIds` → 注册表规范 ID；
 * - 未命中、多命中或非法值 → `trim()` 后原样返回（非法值不因大小写命中被放行）。
 */
export function resolveManualOrderStrategyId(
  raw: string,
  registeredIds: readonly string[],
): string {
  const value = raw.trim()
  if (value === '' || value === MANUAL_STRATEGY_ID) return MANUAL_STRATEGY_ID
  if (namingRuleReason(value) !== '') return value
  const key = asciiLower(value)
  const matches = registeredIds.filter(id => asciiLower(id) === key)
  if (matches.length === 1) return matches[0] ?? value
  return value
}

/**
 * 未匹配已注册策略的即时提示（精确文本 {@link STRATEGY_ID_UNMATCHED_NOTICE}）：
 * 仅在**非空、合法、非保留且按 ASCII 小写未命中**时返回提示；否则返回空串
 * （非法值由既有校验行报错，不重复提示）。
 */
export function strategyIdUnmatchedNotice(
  raw: string,
  registeredIds: readonly string[],
): string {
  const value = raw.trim()
  if (value === '' || value === MANUAL_STRATEGY_ID) return ''
  if (namingRuleReason(value) !== '') return ''
  const key = asciiLower(value)
  const matched = registeredIds.some(id => asciiLower(id) === key)
  return matched ? '' : STRATEGY_ID_UNMATCHED_NOTICE
}

/**
 * 全部**已注册**策略 ID（`process_config` 条目 `category == "strategy"` 的键名，不限运行态）。
 *
 * 用于大小写规范化：已注册但未运行的策略同样应把 `Demo_0` 规范成 `demo_0`。
 * 运行中候选（只列 Running）仍由 `orderTicketStrategyCandidates` 提供，两者用途不同。
 */
export function registeredStrategyIds(
  configs: Readonly<Record<string, unknown>>,
): string[] {
  const ids: string[] = []
  for (const [name, config] of Object.entries(configs)) {
    // 判据与后端 `platform::is_strategy_process_config` 同源：对象且 category == "strategy"
    // （不校验完整策略配置形状——后端规范化也只看 category，避免畸形镜像条目前后端分叉）。
    if (typeof config === 'object' && config !== null && !Array.isArray(config)
      && (config as { category?: unknown }).category === 'strategy') ids.push(name)
  }
  return ids.sort()
}
