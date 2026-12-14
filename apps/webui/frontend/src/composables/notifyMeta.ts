/**
 * 通知元信息行「时间 · 账户 · 来源」的唯一实现（#845，父 spec #842「通知的账户身份」）。
 *
 * 为什么收敛成一个纯函数：仪表盘消息面板与消息中心抽屉渲染的是**同一批通知**（同一个
 * `useNotifyStore().items`），账户段的取值口径（缺失不渲染 / 空名回落 ID / 展示名与 ID 相同时
 * 只显示一次）若在两边各写一遍模板，改口径必然漏一处。这是父 spec 点名的唯一新增展示层 seam
 * （`notifyMetaSegments(item)`）。
 *
 * **不依赖任何 store**：账户展示名由调用方按 `account_id` 现查后传入（
 * `useTdAccountsStore().displayName(id)`，账户展示名的唯一入口），时间文案也由调用方给——
 * 两侧时间口径本就不同：面板空间有限用相对时间，抽屉用绝对时间（父 spec「通知的账户身份」）。
 *
 * 超宽截断不在这里做：父 spec 明确「纯 CSS 层面的行级截断，不做逐段裁切」，本模块只保证
 * 段顺序——行末省略号天然先牺牲来源名，再账户名，最后时间。
 */

/** 元信息段输入：三段各自已解析成展示文本，函数只负责取舍与顺序 */
export interface NotifyMetaInput {
  /** 时间段文本（面板传 `relativeTime`，抽屉传绝对时间；本函数原样透传，不改写口径） */
  time: string
  /** 契约 notify-ui 的账户标识；缺失（进程级通知）→ 账户段整段不渲染 */
  accountId?: string
  /** 账户展示名（`displayName` 语义的输出）；空串/缺省/全空白按未设置处理 → 回落 `accountId` */
  accountName?: string
  /** 来源进程名（如 `dztd_ctp`）；缺失或空串不产生来源段 */
  source?: string
}

/** 段分隔符：元信息行的排版口径只有这一处（两个呈现面共用） */
const SEPARATOR = ' · '

/**
 * 产出元信息行的段数组，顺序固定为「时间 · 账户 · 来源」。
 *
 * 账户段规则（父 spec #842「通知的账户身份」，逐条对应本票 AC）：
 * - `accountId` 缺失 → **不产出账户段**，也不回落成来源名——两个字段语义不同，混用会让人
 *   误读（父 spec Problem Statement 一）；
 * - 展示名为空 → 回落 `accountId`；
 * - 展示名与 `accountId` 相同 → 只出现**一次**：本函数永不把 ID 拼在名字后面（不产出
 *   `名字（ID）` 形态），因此「相同」与「空名」都只得到一个 token；
 * - 顺序固定：时间与账户是判断依据，来源进程名是补充（放最后，截断时先被牺牲）。
 */
export function notifyMetaSegments(input: NotifyMetaInput): string[] {
  const segments: string[] = [input.time]
  const accountId = input.accountId ?? ''
  if (accountId !== '') {
    const name = (input.accountName ?? '').trim()
    // 单一 token：名字为空回落 ID；名字等于 ID 时天然只出现一次
    segments.push(name === '' ? accountId : name)
  }
  const source = input.source ?? ''
  if (source !== '') segments.push(source)
  return segments
}

/**
 * 元信息行的整行文本（两个呈现面的模板只调用这一个函数，不各自拼分隔符）。
 *
 * 模板里若各自写 `segments.join(' · ')`，分隔符就成了第二个定义点——换个分隔符要改两处；
 * 这里保留「纯函数产出整行」的唯一入口。
 */
export function notifyMetaText(input: NotifyMetaInput): string {
  return notifyMetaSegments(input).join(SEPARATOR)
}
