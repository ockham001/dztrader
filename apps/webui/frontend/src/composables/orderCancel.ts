/**
 * 撤单的**纯函数层**（#556；契约 rest §2.9.13、契约 webui-ws §5 第 18 条、契约 td-order）。
 *
 * 全部是无状态纯函数：可撤判定、撤单窗口可否打开、成交量显示、撤单失败文案。组件只负责渲染与
 * 发请求，所有判定都在这里——这样「八个状态里哪三个可撤」「哪些状态连入口都不该有」这类只在
 * 特定数据下复现的分支都能在 jsdom 里逐条断言。
 *
 * ## 来源（`strategy_id`）不是撤单能力的判据（#788）
 *
 * 外部委托（`/external`）与平台本地委托在撤单/改价上**一视同仁**：能不能撤只由委托状态与 td
 * 侧的撤单定位上下文决定（契约 td-order「撤单定位语义」，ADR 0066），前端不再按 `strategy_id`
 * 拦截。定位信息未登记时 td 侧只记日志（静默、不进 UI），柜台拒绝才进消息中心——UI 不重复猜
 * 一份，两套判据迟早分叉，而分叉的后果是「界面不给入口、服务端其实能撤」或反过来。
 *
 * ## 终态不给入口，`Unknown` 打开窗口说明原因（#788）
 *
 * 四个终态 `AllTraded` / `Cancelled` / `Rejected` / `PartTradedCancelled` 已无任何可执行动作，
 * 连撤单入口都不给（双击 / Enter / 行内按钮全部不出现）——打开一个必然无事可做的窗口只是噪声。
 * `Unknown` 不同：它表示「读不懂柜台返回的状态码」而不是「已结束」（契约 rest §2.9.3），
 * 因此**仍打开**窗口并说明不可撤原因。这条分界就是 {@link isCancelDialogOpenable}。
 *
 * ## 为什么不可撤必须给原因而不是灰按钮
 *
 * 票面原话：「不是给一个灰按钮让人猜」。一个禁用的撤单按钮对操作者零信息量——他既不知道是
 * 权限、状态还是这笔单根本不该撤，也无从判断要不要换个入口。因此 {@link orderCancelAvailability}
 * 的返回值同时携带**能否撤**与**为什么不能撤**，对话框原样展示后者。
 *
 * ## 未知状态为什么也必须拒绝
 *
 * `Unknown` 表示 td 侧读不懂柜台给的码。对一个读不懂状态的委托发撤单请求，等于在不知道它是否
 * 还在挂着的情况下让柜台去撤——可能撤掉一笔已经成交的单（柜台会拒，但依赖柜台兜底不是设计），
 * 也可能撤掉一笔本不该动的单。这里的拒绝是**刻意的保守**，不是遗漏：窗口照开、请求不发。
 */
import { ApiTimeoutError } from '@/api/client'
import { tdAccountErrorCodeOf, tdAccountErrorStatusOf } from './tdAccountErrors'
import type { TdOrderRow } from '@/types/api'

/**
 * 可撤状态（契约 webui-ws §5 第 18 条，且只有这三个）：`Submitting` / `NotTraded` / `PartTraded`。
 *
 * 其余五个状态一律不可撤：`AllTraded`（无可撤数量）、`Cancelled`（已撤）、`Rejected`（废单）、
 * `PartTradedCancelled`（部分成交后撤销，终态，同样无未成交余量）、`Unknown`（读不懂状态，见文件头）。
 */
export const CANCELLABLE_ORDER_STATUSES: readonly TdOrderRow['status'][] = [
  'Submitting',
  'NotTraded',
  'PartTraded',
]

/**
 * 终态（契约 rest §2.9.3）：`AllTraded` / `Cancelled` / `Rejected` /
 * `PartTradedCancelled`。这四个状态**没有任何可执行动作**，因此连撤单入口都不给（#788）。
 *
 * **`Unknown` 不在终态里**：它表示「网关读不懂柜台返回的状态码」，不是「这笔单已经结束」——
 * 它可能还挂在柜台上。把它并入终态会让用户失去「在窗口里看到原因」的唯一途径。
 */
export const TERMINAL_ORDER_STATUSES: readonly TdOrderRow['status'][] = [
  'AllTraded',
  'Cancelled',
  'Rejected',
  'PartTradedCancelled',
]

/**
 * 撤单窗口是否**应当打开**（#788）：终态不打开，其余状态都打开。
 *
 * 与「能否撤单」（{@link orderCancelAvailability}）是**两个问题**：
 * - 这里问的是「给不给入口 / 开不开窗口」——终态连入口都没有，因为窗口里没有任何可做的动作；
 * - 能不能撤是窗口内要展示的事实——`Unknown` / `Submitting` 等照样开窗，由对话框说明原因
 *   （票面：不给灰按钮让人猜）。
 *
 * 仪表盘委托面板的入口判据从 `isCancelDialogOpenable` 取，不在模板里另写一份状态比较
 * （交易数据页委托 tab 自 #737 / ADR 0079 决策 4 起是只读历史视图，本来就没有撤单入口）。
 */
export function isCancelDialogOpenable(row: Pick<TdOrderRow, 'status'>): boolean {
  return !TERMINAL_ORDER_STATUSES.includes(row.status)
}

/**
 * 等待「状态转已撤」的兜底超时（契约 webui-ws §5 第 1 条建议值 5s）。
 *
 * 超时只退出**等待态**并提示未确认：撤单没有独立确认帧，且柜台拒撤时**不推** `td_order_report`
 * （只进消息中心，契约 td-data-sync §7）——那条路径的 pending 只能由超时清除。因此超时文案
 * 不得说成「撤单失败」（契约 webui-ws §5 第 18 条）。
 */
export const ORDER_CANCEL_REPORT_TIMEOUT_MS = 5_000

/** 撤单未确认的提示（走瞬态 toast，与下单板的回报超时文案同型但语义不同：这里只提示未确认） */
export const ORDER_CANCEL_REPORT_TIMEOUT_TEXT = '撤单未确认，稍后在委托列表确认'

/**
 * 可撤判定结果。
 *
 * **可判别联合而不是 `{ cancellable: boolean; reason: string }`**：后者的「可撤但 reason 非空」
 * 和「不可撤但 reason 为空」都是可表示的非法态，只能靠约定 + 测试去守（用空串当「无原因」
 * 的哨兵值）。改成联合之后这两种态在类型层面就不存在：可撤的分支**没有** `reason` 字段，
 * 不可撤的分支**必有** `reason`，组件里的 `v-if="!availability.cancellable"` 一旦成立，
 * TypeScript 就能保证 `reason` 可读。
 */
export type OrderCancelAvailability =
  | { cancellable: true }
  | { cancellable: false; reason: string }

/**
 * 一笔委托能否撤单 + 不能撤的原因（契约 webui-ws §5 第 18 条）。
 *
 * **来源（`strategy_id`）不参与判定**（#788）：外部委托与平台本地委托一视同仁，能不能撤只由
 * 状态决定，撤单定位上下文是否具备由 td 侧在请求时判定。
 */
export function orderCancelAvailability(
  row: Pick<TdOrderRow, 'status'>,
): OrderCancelAvailability {
  switch (row.status) {
    case 'Submitting':
    case 'NotTraded':
    case 'PartTraded':
      return { cancellable: true }
    case 'AllTraded':
      return { cancellable: false, reason: '该委托已全部成交，无可撤数量' }
    case 'Cancelled':
      return { cancellable: false, reason: '该委托已撤单' }
    case 'Rejected':
      return { cancellable: false, reason: '该委托已被柜台拒绝（废单），不可撤单' }
    case 'PartTradedCancelled':
      // 终态：父单已无未成交余量（部分成交后全部撤销）。它不由柜台状态映射产生，
      // 但同样是合法对外取值，因此必须给显式原因而不是落进 default 的「无法识别」。
      return { cancellable: false, reason: '该委托部分成交后已撤销，无可撤数量' }
    case 'Unknown':
      return {
        cancellable: false,
        reason: '委托状态未知（网关无法识别柜台返回的状态码），不可撤单',
      }
    default:
      return { cancellable: false, reason: '委托状态无法识别，不可撤单' }
  }
}

/** 「已成交/总量」显示：`已成交 / 总量`（票面要求对话框显示这两个数） */
export function orderCancelFilledText(
  row: Pick<TdOrderRow, 'volume' | 'volume_traded'>,
): string {
  return `${row.volume_traded} / ${row.volume}`
}

/**
 * 撤单失败的**可读原因**（票面 AC：权限 / 账户离线 / 网关未运行 / 通道不可用时给可读原因）。
 *
 * 分支只认契约 rest §1 登记的 `code`（禁止解析 `error` 文本）与 HTTP 状态码，映射口径与
 * 手工下单端点（契约 rest §2.9.12）完全一致——两个端点共用同一套预检与错误码
 * （契约 rest §2.9.13 预检 4 明确要求），因此失败文案也应当说同一件事，差别只在动词。
 */
export function orderCancelErrorText(error: unknown): string {
  // 提取器复用 `tdAccountErrors` 的既有实现（运行时不可信的任意 Error → code / status），
  // 不在本模块重写一份 `error.body?.code` 的形状假设。
  const code = tdAccountErrorCodeOf(error)
  const status = tdAccountErrorStatusOf(error)
  if (code === 'admin_required') return '需要管理员权限才能撤单'
  // 强制改密门禁（契约 rest §1）：被重置口令的账户在改密前所有接口 403，与权限无关
  if (code === 'password_change_required') return '需要先完成强制修改密码'
  if (code === 'account_not_found') return '交易账户不存在（可能已被删除）'
  if (code === 'gateway_not_running') return '交易网关未运行'
  if (code === 'account_offline') return '交易账户未就绪（未登录或离线）'
  // **超时单独一档**（#572）：请求已发出但没等到响应，服务端**可能已经受理**这笔撤单。
  // 说成「失败」会让操作者以为单还挂着而去下第二笔——那是双敞口。契约 webui-ws §5
  // 第 18/19 条：写端点的超时语义只能是「结果不明」，不得判定失败。
  if (error instanceof ApiTimeoutError) {
    return '撤单请求未返回结果，账上状态不确定，请到委托列表确认后再决定'
  }
  if (status === undefined) return '撤单失败：无法连接服务'
  switch (status) {
    case 400: return '撤单请求参数不合法（已阻止）'
    case 401: return '登录状态已失效，请重新登录'
    case 403: return '需要管理员权限才能撤单'
    case 404: return '交易账户不存在（可能已被删除）'
    case 409: return '交易账户当前不可撤单'
    case 503: return '交易通道不可用（服务未能写入事件通道）'
    default: return `撤单失败（HTTP ${status}）`
  }
}
