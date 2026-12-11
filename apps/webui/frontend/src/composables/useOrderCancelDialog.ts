/**
 * 撤单对话框的**打开状态与目标行解析**（#556）。
 *
 * ## 为什么语义只写一份
 *
 * 撤单入口当前只挂在**仪表盘的委托面板**（交易数据页委托 tab 自 #737 / ADR 0079 决策 4 起是
 * 只读历史视图：不接 WS，收不到撤单确认回报）。对话框的「打开哪一笔 / 怎么关」仍然收在一个
 * composable 里：行标记由视图自己写（原生 `<table>` 行），**语义只写一份**——哪一行算「可
 * 双击」「打开哪一笔」「关掉哪个」全在这里，将来再加第二个入口时不会各写一套判据。
 *
 * ## 为什么存 order_id 而不是行对象
 *
 * 存快照会让对话框停在打开那一刻的状态：撤单结果由 WS 增量推来（契约 webui-ws §5 第 18 条），
 * 若对话框拿的是快照，「状态更新通过既有推送实时反映」这条就失效了。所以这里只记
 * `order_id`，每次渲染从 `useTdOrdersStore` 现查**活行**——视图与对话框消费的是同一个 store
 * （`stores/tdOrders` 是按业务键合并的唯一窗口），因此两处看到的必然是同一份数据。
 *
 * 活行查不到时（例如有界窗口淘汰了该行）**回落到打开时的快照**而不是直接关闭对话框：
 * 用户正看着这个框，突然消失比显示一个略旧的快照更糟；快照上的状态仍是可撤判定与撤单
 * 请求的合法依据（请求只用到 `order_id` + `account_id`）。
 *
 * ## 终态不打开，`Unknown` 打开（#788）
 *
 * 入口是否渲染由调用方按纯函数 {@link isCancelDialogOpenable} 判定（终态行连双击 / Enter /
 * 行内按钮都不出现）；{@link open} 再守一道同样的终态闸，避免「投影行还是旧的、点击时 store
 * 已经转了终态」的窗口期打开一个无事可做的对话框。
 *
 * 但 `Unknown` **仍然打开**：它表示「读不懂柜台状态」而不是「已结束」，正是最需要看到不可撤
 * 原因的形态。打开之后行转终态也不自动关闭——那同样是用户最需要看到原因的时刻，由对话框
 * 原样展示 blocked 原因。
 *
 * ## 为什么不在这里订阅 WS
 *
 * 委托行本来就由页面级 store 合并，`rows` 一变，{@link selectedOrder} 这个 computed 自动跟着
 * 变。再订阅一次只会得到第二份口径（#556 也不该新增订阅）。
 */
import { computed, ref } from 'vue'
import { useTdOrdersStore } from '@/stores/tdOrders'
import { useAuthStore } from '@/stores/auth'
import { isCancelDialogOpenable } from './orderCancel'
import type { TdOrderRow } from '@/types/api'

export function useOrderCancelDialog() {
  const store = useTdOrdersStore()
  const authStore = useAuthStore()

  /**
   * 是否提供撤单入口（**仅 admin**）：契约 rest §2.9.13 预检 1 回 403 `admin_required` 是权威
   * 边界，这里只是界面层收敛——普通用户没有可执行的动作，而「不可撤原因」讲的是权限之外的
   * 事实。判定复用 store 的 `isAdmin`（唯一判定源），不重写 `role === 'admin'`。
   *
   * **放在本 composable 而不是视图里各写一份**：入口条件本身也是行为的一部分；两份
   * `computed(() => authStore.isAdmin)` 各写一遍，某天只改一处就会出现「这个入口能撤、
   * 那个入口不能」的错位。
   */
  const canCancel = computed<boolean>(() => authStore.isAdmin)

  /** 当前对话框指向的委托编号；null = 关闭 */
  const selectedOrderId = ref<number | null>(null)
  /** 打开那一刻的行快照（活行查不到时的回落，理由见文件头） */
  const snapshot = ref<TdOrderRow | null>(null)

  /** 对话框要展示的行：优先活行（WS 增量已合并），否则回落快照 */
  const selectedOrder = computed<TdOrderRow | null>(() => {
    const id = selectedOrderId.value
    if (id === null) return null
    const live = store.rows.find(row => row.order_id === id)
    return live ?? snapshot.value
  })

  /**
   * 双击 / Enter / 行内按钮的**唯一入口**：打开某一笔委托的撤单对话框。
   *
   * 只拦**终态**（{@link isCancelDialogOpenable}）：这四个状态已无可执行动作，窗口没有可说的
   * 内容（#788）。**其余不可撤状态照常打开**——「为什么不能撤」只能在对话框里说（票面：不给
   * 灰按钮让人猜），`Unknown` 尤其如此：它是「读不懂状态」而不是「已结束」。
   */
  function open(row: TdOrderRow): void {
    if (!canCancel.value) return
    if (!isCancelDialogOpenable(row)) return
    selectedOrderId.value = row.order_id
    snapshot.value = { ...row }
  }

  function close(): void {
    selectedOrderId.value = null
    snapshot.value = null
  }

  return {
    selectedOrder,
    canCancel,
    open,
    close,
  }
}
