/**
 * 撤单对话框的**打开状态与目标行解析**（#556）。
 *
 * ## 为什么两处委托表共用一个 composable
 *
 * 同一张委托表出现在**仪表盘的委托面板**与**交易数据页的委托 tab** 两处。票面硬约束：
 * 「两个页面的委托行行为必须一致——同一张表出现在两处却只有一处能撤会让人困惑」。
 * 行标记结构在两处不同（面板是原生 `<table>` 行、tab 是虚拟滚动的定宽 `div`），因此
 * 标记各写一份、**语义只写一份**：哪一行算「可双击」「打开哪一笔」「关掉哪个」全在这里。
 *
 * ## 为什么存 order_id 而不是行对象
 *
 * 存快照会让对话框停在打开那一刻的状态：撤单结果由 WS 增量推来（契约 webui-ws §5 第 18 条），
 * 若对话框拿的是快照，「状态更新通过既有推送实时反映」这条就失效了。所以这里只记
 * `order_id`，每次渲染从 `useTdOrdersStore` 现查**活行**——两个页面消费的是同一个 store
 * （`stores/tdOrders` 是按业务键合并的唯一窗口），因此两处看到的必然是同一份数据。
 *
 * 活行查不到时（例如有界窗口淘汰了该行）**回落到打开时的快照**而不是直接关闭对话框：
 * 用户正看着这个框，突然消失比显示一个略旧的快照更糟；快照上的状态仍是可撤判定与撤单
 * 请求的合法依据（请求只用到 `order_id` + `account_id`）。
 *
 * ## 为什么不在这里订阅 WS
 *
 * 委托行本来就由页面级 store 合并，`rows` 一变，{@link selectedOrder} 这个 computed 自动跟着
 * 变。再订阅一次只会得到第二份口径（#556 也不该新增订阅）。
 */
import { computed, ref } from 'vue'
import { useTdOrdersStore } from '@/stores/tdOrders'
import { useAuthStore } from '@/stores/auth'
import type { TdOrderRow } from '@/types/api'

export function useOrderCancelDialog() {
  const store = useTdOrdersStore()
  const authStore = useAuthStore()

  /**
   * 是否提供撤单入口（**仅 admin**）：契约 rest §2.9.13 预检 1 回 403 `admin_required` 是权威
   * 边界，这里只是界面层收敛——普通用户没有可执行的动作，而「不可撤原因」讲的是权限之外的
   * 事实。判定复用 store 的 `isAdmin`（唯一判定源），不重写 `role === 'admin'`。
   *
   * **放在本 composable 而不是两个页面各写一份**：票面要求「两个页面的委托行行为必须一致」，
   * 条件本身也是行为的一部分；两份 `computed(() => authStore.isAdmin)` 各写一遍，某天只改
   * 一处就出现「仪表盘能撤、交易数据页不能」的错位。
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
   * 不做可撤过滤——不可撤的单也要能打开，因为**「为什么不可撤」只能在对话框里说**
   * （票面：不给灰按钮让人猜）。过滤掉不可撤行等于让用户点了没反应。
   */
  function open(row: TdOrderRow): void {
    if (!canCancel.value) return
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
