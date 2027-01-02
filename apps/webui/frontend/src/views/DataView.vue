<script setup lang="ts">
/**
 * 数据管理页（#698 只读浏览 / #699 表头排序 + 过滤行；契约 rest §2.11 + §4）。
 *
 * - 表清单 / 中文标签 / 列清单 / 主键标记 / 空态说明**全部来自**
 *   `GET /api/data-browser/tables`；前端零硬编码表名与列清单（新增可浏览表 = 后端注册表
 *   加一条，本页不改）。
 * - 标题右侧用既有 `shared/Dropdown` 选表（下拉表达「整页作用域」而非页内视图切换，
 *   因此不用横排 tab）；标题旁小字标**真实表名**，方便与 DB Browser 对照。
 * - 滚动条映射**数据库行号**：`items` 长度恒 = `total`（未加载项渲染骨架），总高 =
 *   total × 行高；松手后 `offset = floor(scrollTop / 行高)`，请求该段并填充对应行——
 *   不是按「已加载数组下标」滚动。
 * - 拖拽滚动条**松手才发**请求（滚动停顿 150 ms）：dzweb 只有单 IO 线程，连续触发会挤占
 *   交易数据列表的请求（契约 rest §4「为保护 dzweb 单 IO 线程」）。请求带序号，以最后一次
 *   查询为准（过期响应丢弃在 store）。
 * - `available:false`（行情库不可用）与 `available:true,total=0`（表为空）是**两个不同
 *   事实**，分别渲染、不得互相冒充；empty_hint 优先于通用空态（契约 rest §2.11/§4）。
 *
 * #699 增补（契约 rest §2.11.3 + §4）：
 * - **表头可点**：三态循环 none→asc→desc→none（第三次回默认业务键升序），▲/▼ 由 store
 *   的排序状态派生；表头高度仍是 32px（不因交互改样式）。
 * - **过滤行**：普通列一个运算符下拉 + 值输入框；日期列按列元数据 `format` 改为「起始 /
 *   结束」两输入（#1074，见文末增补）。运算符按列类型裁剪（text 6 种 / 数值 7 种，
 *   token 与契约一致、下拉文案中文）；`is_null` 无输入框，`between` 两个输入框。
 *   过滤行与表头/数据行**共用 `.data-view__cell` flex 布局类**保证列对齐，数据行高仍 36px。
 * - **触发时机**（契约 rest §4）：输入**回车立即**发请求，否则**防抖 300 ms**；连续输入
 *   中间不产生逐字符请求（保护 dzweb 单 IO 线程）。数值框非数字 / between 只填一端时
 *   前端兜底不发请求（权威校验在后端 400）。
 * - 过滤/排序变化后结果集行号已变：offset 归零由 store 负责，视图同时把视口滚回首行
 *   （否则深位置过滤后只会看到骨架）。
 * - 超时（504）文案「排序太慢，请先加过滤」由 store 给出，视图只渲染 `rowsError`。
 *
 * #700 增补（删除行；契约 rest §2.11.4 / §2.11.5 + §4）：
 * - **仅 admin**：删除入口非 admin 时禁用，并在工具条**可见文案**说明原因（不只靠 title）；
 * - **统一确认对话框**（复用 `shared/Modal`）：单行显示「列 = 值」主键值；批量显示
 *   「已选 n 行」+ 前 5 个主键 + 「等 n 项」；**不提供「不再提示」**——破坏性操作每次都确认；
 * - 确认后按钮进入 pending（禁用防重复提交），完成后关闭；失败按 `code` 展示真错误
 *   （500 delete_failed / 超时 / 网络 = 「结果未确认」，不得说成已删除、不得静默降级）；
 * - 删除确认框只展示**中性通用提示**（不承载逐表语义，也不声称「不可撤销」——对
 *   `instruments` 不成立，td 下次全量同步会写回）；逐表语义仍是契约 rest §2.11.5 的事实，
 *   但自 #734 起**不再有 UI 载体**（注册表 `delete_hint` 字段已删）；
 * - 删除成功后由 store 刷新当前查询（保留过滤与排序）并算好 `scrollToRow`，视图负责把
 *   视口定位到该行（删除前锚点行号由 scrollTop 换算，越界 clamp 在 store）。
 *
 * #734 增补（表格可横滚 + 列宽自适应 / 拖拽 / 持久化 / 重置）：
 * - **表头 / 过滤行 / 数据行装进同一个横向滚动容器**（此前是三个兄弟节点，横向滚动时
 *   表头不跟滚、列会错位）：三者同属 `.data-view__scroll`，列宽由
 *   `composables/dataBrowserColumnWidths` 的 `useDataBrowserColumnWidths` 统一给出，
 *   逐列显式宽度保证三行对齐；
 * - **首列（行选择列）横向冻结**：表头/过滤行原生 sticky `left: 0`，数据行（在
 *   RecycleScroller 子树里，sticky 会被祖先 overflow 截断）用 `--data-view-scroll-x`
 *   反向平移；三行都带同一固定宽度的选择列；
 * - **列宽自适应（#1178 起走共享引擎）**：默认宽度按「表头 + 已加载行该列最宽值」实测并夹
 *   64–640px（主键列的表头额外计入「主键」徽标 +28px）；拖动表头右边界 / 键盘
 *   ArrowLeft·ArrowRight（±16px，覆盖 64–1200px）改宽，双击列边界只清该列覆盖；
 * - **重置列宽**：工具条入口清掉当前表的全部覆盖、回到默认自适应；
 * - **持久化（#1178）**：覆盖值按用户隔离写入本地键 `dztrader:table-column-state:v1:<user_id>`
 *   的 `data-browser:<表名>` 页条（标准列状态对象的 `widths`；未知列忽略、新列回落默认）；
 *   旧全局键 `dztrader:data-browser:column-widths:v1` 已退役（不读、不写、不迁移）；
 * - 竖向滚动仍由 `RecycleScroller` 承担（item-size 36 不变、handleScroll 逻辑不碰）。
 *
 * 为什么用 `scroll` + 150ms 防抖，而不用 RecycleScroller 的 `scroll-start`/`scroll-end`：
 * vue-virtual-scroller 3.x 的这两个事件在「可见区到达列表首/尾」时触发（不是指针松手时），
 * 用它发请求会在「拖到中间松手」时一次都不触发，无法满足本票 AC。
 *
 * #846 变更（拆路由 + 页面级滚动；ADR 0083）：
 * - 「数据提供商凭据」与「第三方导入合约」两块**移出本页**，各自成为独立整页
 *   （`/data/providers` / `/data/import`）：本页只留「表名 + 行数 + 选表 + 表格」；
 * - 三块页共用 `DataSubNav` 页面内二级导航（桌面左侧竖向 / 平板收窄 / 手机入口列表）；
 *   子页不进侧边栏由路由的 `meta.hideInNav` 保证（routes.spec.ts 有断言钉住）；
 * - 根节点**自己声明纵向滚动**（`overflow-y: auto`）——外壳只负责裁剪，不兜底页面滚动。
 *   表格区保留最小高度：视口过矮时页面出滚动条，而不是把内容压成 0 后裁掉。表格的横向
 *   滚动与虚拟滚动层级不变（仍是 `.data-view__scroll` + RecycleScroller）。
 *
 * #852 增补（导入向导整页化）：向导完成后回本页，本次批次结果以**常驻行内文本**呈现
 * （`stores/dataImport` 跨路由承载，文案唯一真相源是 store 的 `resultText`；不弹 toast，
 * ADR 0080 决策 4——结果已在消息中心通知里留档）。
 *
 * #1074 增补（日期列起止范围筛选；契约 rest §2.11.2 / §2.11.3 / §4）：
 * - 日期列**只由列元数据 `format`**（`date` / `datetime`）识别，不按列名 / 表名硬编码；
 * - 过滤行不渲染运算符下拉，改为「起始 / 结束」上下两行 `YYYY-MM-DD` 输入框；两端空 =
 *   无日期条件、单起始 = `ge`、单结束 = `le`、两端 = `between`（闭区间）；
 * - 起始 > 结束 / 非法日历日 / 坏格式前端阻止提交（不发请求、保留上一次已提交过滤；
 *   后端 400 兜底）；`datetime` 列的 UTC 日界语义由占位符 `YYYY-MM-DD（UTC）` 与输入
 *   的 `title` / `aria-label` 承担（#1230 去掉独立占行的可见 hint），发送值原样
 *   `YYYY-MM-DD`（不做本地时区换算）。
 *
 * #1075 增补（窄屏顺序加载；契约 rest §2.11 / §2.11.1 / §4）：
 * - 窄屏 / 矮屏条件与布局同条件 `(max-width: 1024px), (max-height: 600px)`（dashboard.css）；
 *   命中走顺序分页（首屏 `offset=0`，下一页 `offset=已加载行数`、`limit` 仍 200 追加渲染），
 *   解除后恢复桌面按结果集行号的随机定位虚拟滚动；
 * - 复用同一个 RecycleScroller：顺序模式 `page-mode` + 显式 `scroll-parent=window`
 *   （`.data-view__scroll` 的 `overflow-x: auto` 会被自动滚动父级探测误判），渲染
 *   `store.rows.slice(0, sequentialLoaded)`（只有已加载行、无骨架）；桌面形态不变；
 * - 页面级滚动：顺序模式内容随已加载行撑开页面（不出现内层竖向滚动条、不被裁切），
 *   距底约一屏的哨兵自动触发下一页，底部保留显式「加载更多」按钮（加载中禁用、失败可重试、
 *   全部加载完「已全部加载」）并显示「已加载 X / 共 N 行」；无 IntersectionObserver 时按钮兜底；
 * - 过滤 / 排序 / 删除后重置回第一页并清空选择（窄屏删除锚点传 0）；加载更多保留已选行；
 *   连续滚动 / 点击由 store 守卫去重，过期响应仍按请求序号丢弃。
 *
 * #1178 增补（数据浏览器列宽迁入共享列宽引擎 / ADR 0095）：
 * - 列宽测量 / 拖拽 / 键盘 / 重置 / 截断 title 全部复用共享列宽引擎（`columnWidthEngine` +
 *   `useColumnWidths`）与列状态本地存储 / 规范化（`useTableColumnState` +
 *   `tableColumnStateSync.createUserScopedTableColumnStateAdapter`）；
 * - 本页只消费列宽：列仍按 `store.columns` 声明顺序渲染，**不引入**列显隐 / 排序 UI 与列设置
 *   对话框，也不使用 `useTableColumnState` 的 `orderedColumns` / `visibleColumns` 重排渲染；
 * - 默认宽度按表头 11px/500 + 已加载行最宽值（单元格 12px/400 = `TRADING_COLUMN_CELL_FONT`）
 *   实测并夹 64–640px；超 640 或过窄覆盖时数据单元格省略号 + `title` 全文（未截断不给 title）；
 * - 表头列宽手柄改用共享 `ColumnResizeHandle`（`.ds-col-resizer`），DataView 不再自带 resizer
 *   样式；数据行仍是 flex 行（单元格显式 px 宽 + 省略号，不引入 `TableTextCell`）。
 */
import { computed, nextTick, onBeforeUnmount, onMounted, ref, watch } from 'vue'
import { RecycleScroller } from 'vue-virtual-scroller'
import 'vue-virtual-scroller/dist/vue-virtual-scroller.css'
import DataSubNav from '@/components/data/DataSubNav.vue'
import ColumnResizeHandle from '@/components/shared/ColumnResizeHandle.vue'
import Dropdown from '@/components/shared/Dropdown.vue'
import type { DropdownItem } from '@/components/shared/Dropdown.vue'
import Icon from '@/components/shared/Icon.vue'
import Modal from '@/components/shared/Modal.vue'
import { TRADING_COLUMN_CELL_FONT } from '@/composables/columnWidthEngine'
import { useDataBrowserColumnWidths } from '@/composables/dataBrowserColumnWidths'
import { isValidTradingDay } from '@/composables/importWizard'
import { useAuthStore } from '@/stores/auth'
import { useDataBrowserStore } from '@/stores/dataBrowser'
import { useDataImportStore } from '@/stores/dataImport'
import type {
  DataBrowserColumn,
  DataBrowserDateBetweenValue,
  DataBrowserFilter,
  DataBrowserFilterOp,
  DataBrowserFilterValue,
  DataBrowserNumericBetweenValue,
  DataBrowserRow,
  DataBrowserRowKey,
} from '@/types/dataBrowser'

/** 行高固定 36px：RecycleScroller 用它算可视窗口，滚动条总高 = total × 行高 */
const ROW_HEIGHT = 36
/**
 * 顺序加载条件：与 assets/css/dashboard.css 的布局重排条件逐字一致（契约 rest §2.11 / §4）。
 * CSS 与行为分支各写一次是跨语言不可避免的重复；同条件对齐由 DataView.spec 读两边源码断言守护。
 */
const SEQUENTIAL_MEDIA_QUERY = '(max-width: 1024px), (max-height: 600px)'
/** 滚动停顿多久算「松手」：期间不发请求（契约 rest §4） */
const SCROLL_IDLE_MS = 150
/** 过滤输入防抖：契约 rest §4「过滤输入回车或防抖 300 ms 后才发请求」 */
const FILTER_DEBOUNCE_MS = 300
/** 批量删除确认对话框里预览的业务键个数（#700：前 5 个 + 「等 n 项」） */
const DELETE_PREVIEW_LIMIT = 5

/** 运算符下拉选项：`value` = 契约 token（发送值），`label` = 中文文案（显示值） */
interface FilterOperatorOption {
  value: DataBrowserFilterOp
  label: string
}

/** 文本列运算符（契约 rest §2.11.3）：value 为字符串；is_null 无输入框 */
const TEXT_FILTER_OPERATORS: readonly FilterOperatorOption[] = [
  { value: 'contains', label: '包含' },
  { value: 'eq', label: '等于' },
  { value: 'ne', label: '不等于' },
  { value: 'begins', label: '开头是' },
  { value: 'ends', label: '结尾是' },
  { value: 'is_null', label: '为空' },
]

/** 数值列运算符（integer / real）：value 为 number，between 为两端闭区间 */
const NUMERIC_FILTER_OPERATORS: readonly FilterOperatorOption[] = [
  { value: 'eq', label: '=' },
  { value: 'ne', label: '≠' },
  { value: 'gt', label: '>' },
  { value: 'ge', label: '≥' },
  { value: 'lt', label: '<' },
  { value: 'le', label: '≤' },
  { value: 'between', label: '区间' },
]

/** 单列过滤输入态（视图本地草稿，不直接进请求；commit 后由 store 落成 wire 条件） */
interface ColumnFilterInput {
  op: DataBrowserFilterOp
  /** 单值过滤的输入文本（text / 单值数值） */
  value: string
  /** between 下限输入文本 */
  low: string
  /** between 上限输入文本 */
  high: string
}

/** 过滤输入框可绑定的字段名（三种输入框共用一套 handler） */
type FilterField = 'value' | 'low' | 'high'

/** 提交给 store 的过滤动作：设置某列条件 / 移除某列条件（null = 不合法，不发请求） */
type FilterAction =
  | { kind: 'set'; op: DataBrowserFilterOp; value?: DataBrowserFilterValue }
  | { kind: 'remove' }

/** 真实 RecycleScroller 暴露的滚动定位方法（测试 stub 也提供同型 API） */
interface ScrollableScroller {
  scrollToItem?: (index: number, options?: unknown) => void
}

const store = useDataBrowserStore()
const auth = useAuthStore()
/**
 * 导入向导的跨路由结果（#852）：向导成功后回本页，本次批次的四类计数以常驻行内文本呈现
 * （写操作成功不弹 toast，ADR 0080 决策 4；文案的唯一真相源在 store 的 `resultText`）。
 */
const importStore = useDataImportStore()

/**
 * #1075 窄屏 / 矮屏顺序加载判定（契约 rest §2.11 / §4）：响应 `matchMedia` 的 `matches`，
 * 监听 `change`——命中切顺序模式，解除恢复桌面随机定位。jsdom 没有 `window.matchMedia`：
 * 能力守卫下视为桌面，保证既有桌面用例不改也能跑。
 */
const sequentialMediaQuery = typeof window !== 'undefined' && typeof window.matchMedia === 'function'
  ? window.matchMedia(SEQUENTIAL_MEDIA_QUERY)
  : null
const isSequential = ref<boolean>(sequentialMediaQuery?.matches ?? false)

function handleSequentialMediaChange(event: MediaQueryListEvent): void {
  isSequential.value = event.matches
}

sequentialMediaQuery?.addEventListener('change', handleSequentialMediaChange)

/**
 * 列宽（#1178）：共享列宽引擎本地模式——默认自适应（clamp(ceil(max(表头宽 + extraHeaderWidth,
 * 已加载行最宽值, 显式 minWidth) + 水平内边距), 64–640px)；主键徽标 +28px 计入表头；列类型
 * `kind` 只作元数据、不参与宽度）+ 拖拽 / 键盘覆盖（64–1200px）+ 双击 /「重置列宽」回自适应。
 * 覆盖值按用户隔离写入 `dztrader:table-column-state:v1:<user_id>` 的
 * `data-browser:<表名>` 页条（标准列状态对象的 `widths`）；旧全局键已退役、不读不写不迁移。
 * 页面标识 = 当前表名（表名 / 列清单都来自 store，换表后宽度自动按新表的列元数据重算）；
 * 本页只消费列宽，不引入列显隐 / 排序 UI。
 */
const {
  columnWidthOf: columnWidth,
  columnWidthStyle,
  cellTitle,
  hasOverrides: hasColumnWidthOverrides,
  isResizing: isColumnResizing,
  startResize: startColumnResize,
  nudgeWidth: nudgeColumnWidth,
  resetColumnWidth,
  resetColumnWidths,
  dispose: disposeColumnWidths,
} = useDataBrowserColumnWidths<DataBrowserColumn, DataBrowserRow>({
  tableName: () => store.selectedTableName,
  columns: () => store.columns,
  loadedRows: computed<readonly DataBrowserRow[]>(
    () => store.rows.flatMap(slot => (slot.row === null ? [] : [slot.row])),
  ),
  cellText: (row, column) => formatCell(row[column.name]),
  cellFont: TRADING_COLUMN_CELL_FONT,
})

/**
 * 横向滚动容器引用：换表时把 scrollLeft 与 `--data-view-scroll-x` 一起清零——
 * 否则从宽表横滚到中间后切窄表，浏览器不保证补发 scroll 事件，数据行冻结列会残留旧偏移。
 */
const gridScrollRef = ref<HTMLElement | null>(null)

/** 切表后横向滚动位置归零（含冻结列反向平移变量），与 store 的 offset 归零语义一致 */
function resetGridScroll(): void {
  const element = gridScrollRef.value
  if (element === null) return
  element.scrollLeft = 0
  element.style.setProperty('--data-view-scroll-x', '0px')
}

/** 删除入口仅 admin 可用（契约 rest §4；服务端 403 是权威兜底） */
const canDelete = computed<boolean>(() => auth.isAdmin)

/** 删除确认对话框开关；**不提供「不再提示」**——破坏性操作每次都确认（#700 拍板） */
const deleteDialogOpen = ref(false)
/** 打开对话框时捕获的锚点行号（删除后据此重算 offset，见 store.refreshAfterDelete） */
const deleteAnchorIndex = ref(0)
/** 最近一次滚动到的数据库行号：作为删除前锚点（scrollTop ÷ 行高，clamp 同 offsetAtScrollTop） */
const lastOffset = ref(0)
/**
 * 打开对话框时的选择快照：500/超时后的自动刷新会清空 store 选择，
 * 但对话框在 pending 期间必须继续显示**用户确认过的目标**（否则会变空/变为 0 行）。
 */
const deleteDialogRows = ref<Array<{ key: DataBrowserRowKey; label: string }>>([])

/** 单行删除时对话框展示的「列 = 值」主键（多于一行走批量文案） */
const singleDeleteTarget = computed(() =>
  deleteDialogRows.value.length === 1 ? deleteDialogRows.value[0] : null,
)
/** 批量删除预览：前 5 个主键展示串（契约 #700 AC） */
const deletePreviewLabels = computed<string[]>(
  () => deleteDialogRows.value.slice(0, DELETE_PREVIEW_LIMIT).map(item => item.label),
)
/** 批量超过预览上限时显示「等 n 项」（n = 已选行数） */
const hasMoreDeleteTargets = computed<boolean>(
  () => deleteDialogRows.value.length > DELETE_PREVIEW_LIMIT,
)
/** 对话框里的已选行数（用快照，不随刷新清空而变化） */
const deleteDialogCount = computed<number>(() => deleteDialogRows.value.length)
const deleteDialogTitle = computed<string>(
  () => (deleteDialogRows.value.length === 1 ? '删除行' : '批量删除行'),
)

/** 下拉选项全部来自注册表：值 = 真实表名，文案 = 中文标签 */
const tableOptions = computed<DropdownItem[]>(() => store.tables.map(table => ({
  value: table.name,
  label: table.label,
})))

/** 空态说明：注册表的 empty_hint 优先，缺省时回落到通用文案（契约 rest §2.11.2 / §4） */
const emptyHintText = computed<string>(() => store.emptyHintText || '当前表没有数据')

/**
 * 有过滤且命中 0 行：与「表为空」是不同事实（契约 rest §2.11.3）。
 * 此时保留表头/过滤行让用户在结果上继续调整，数据区只提示「无匹配行」；
 * 只有**无过滤**的 total=0 才走 #698 的空态分支（empty_hint/通用空态文案）。
 *
 * 与契约 §4 的偏差记录（#699 拍板）：§4 原文只写「`available:true` 且 `total=0` 时展示空态」；
 * 本页把「无匹配行」与「表为空」再分一层——两者都仍是空态（**不冒充**降级），只是文案不同，
 * 目的是避免过滤后过滤行消失、用户只能全部清空才能继续调整。决策记录见 issue #699 收尾评论。
 */
const hasNoMatchingRows = computed<boolean>(
  () => store.filters.length > 0 && store.total === 0,
)

/** 滚动停顿计时器：每次 scroll 重置；卸载/切表时取消，避免卸载后仍发请求 */
let scrollIdleTimer: ReturnType<typeof setTimeout> | null = null

/** 每列一个防抖计时器：连续输入只在停顿 300ms 后提交一次 */
const filterTimers = new Map<string, ReturnType<typeof setTimeout>>()

/** 过滤输入草稿（按列名索引；列清单变化时整体重建，见 watch） */
const filterInputs = ref<Record<string, ColumnFilterInput>>({})

/**
 * 虚拟滚动容器引用：过滤/排序变化后把视口滚回首行。
 * 类型用 `unknown` 再在调用点窄化——真实组件与测试 stub 都只有可选 `scrollToItem`。
 */
const scrollerRef = ref<unknown>(null)

function defaultFilterInput(column: DataBrowserColumn): ColumnFilterInput {
  return {
    // 默认运算符：文本「包含」、数值「等于」、日期「起始（ge）」（日期控件不渲染运算符下拉）
    op: isDateColumn(column) ? 'ge' : column.type === 'text' ? 'contains' : 'eq',
    value: '',
    low: '',
    high: '',
  }
}

/** 组件重挂载（路由离开再回来）后 store 仍可能保留过滤条件：把它还原成输入态 */
function inputFromFilter(column: DataBrowserColumn, filter: DataBrowserFilter): ColumnFilterInput {
  const input = defaultFilterInput(column)
  input.op = filter.op
  if (filter.op === 'is_null' || filter.value === undefined) return input
  if (isDateColumn(column)) {
    // 日期控件用 low / high 作「起始 / 结束」：按 op 回填，否则 ge / le 会丢值或落错框
    if (Array.isArray(filter.value)) {
      input.low = String(filter.value[0])
      input.high = String(filter.value[1])
      return input
    }
    if (filter.op === 'ge') input.low = String(filter.value)
    else if (filter.op === 'le') input.high = String(filter.value)
    return input
  }
  if (Array.isArray(filter.value)) {
    input.low = String(filter.value[0])
    input.high = String(filter.value[1])
    return input
  }
  input.value = String(filter.value)
  return input
}

/** 取某列过滤草稿（渲染期只读：缺省时返回默认值，不写响应式状态） */
function filterInputFor(column: DataBrowserColumn): ColumnFilterInput {
  return filterInputs.value[column.name] ?? defaultFilterInput(column)
}

/** 取某列过滤草稿并确保落进响应式表（只在事件处理里调用，避免渲染期改状态） */
function ensureFilterInput(column: DataBrowserColumn): ColumnFilterInput {
  const existing = filterInputs.value[column.name]
  if (existing) return existing
  const created = defaultFilterInput(column)
  filterInputs.value[column.name] = created
  return created
}

/**
 * 列清单/表变化：过滤草稿整体重建并取消待提交防抖。
 *
 * 草稿不是唯一真相——store 是单例，`filters` 会跨路由重挂载保留；因此这里按
 * `store.filters` 回填，否则离开 `/data` 再回来会出现「查询仍带过滤、输入框却空白」的错位。
 * 换表时 store 已先清空条件（`selectTable`），所以换表自然回落到默认草稿。
 */
function resetFilterInputs(): void {
  cancelAllFilterTimers()
  const next: Record<string, ColumnFilterInput> = {}
  for (const column of store.columns) {
    const filter = store.filters.find(candidate => candidate.column === column.name)
    next[column.name] = filter ? inputFromFilter(column, filter) : defaultFilterInput(column)
  }
  filterInputs.value = next
}

watch(() => store.columns, resetFilterInputs, { immediate: true })

function cancelScrollIdle(): void {
  if (scrollIdleTimer !== null) {
    clearTimeout(scrollIdleTimer)
    scrollIdleTimer = null
  }
}

function cancelFilterTimer(columnName: string): void {
  const timer = filterTimers.get(columnName)
  if (timer !== undefined) {
    clearTimeout(timer)
    filterTimers.delete(columnName)
  }
}

function cancelAllFilterTimers(): void {
  for (const timer of filterTimers.values()) clearTimeout(timer)
  filterTimers.clear()
}

/** 滚动位置 → 数据库行号：floor(scrollTop / 行高)，clamp 到 [0, max(0, total-1)] */
function offsetAtScrollTop(scrollTop: number): number {
  const total = store.total ?? 0
  if (total <= 0) return 0
  return Math.max(0, Math.min(total - 1, Math.floor(scrollTop / ROW_HEIGHT)))
}

/**
 * 横向滚动（#734）：把 scrollLeft 写进 CSS 变量，供数据行的冻结首列做反向平移。
 *
 * 为什么数据行首列不能用原生 sticky：数据行在 RecycleScroller 的 item-view 里，
 * 而 `.vue-recycle-scroller`（overflow-y: auto）与 item-wrapper（overflow: hidden）都是
 * 「滚动容器」，sticky 会相对它们定位（它们不横向滚动）→ 冻结列会跟着内容一起跑。
 * 因此数据行改为 `transform: translateX(var(--data-view-scroll-x))` 反向抵消内容位移；
 * 表头 / 过滤行不在虚拟滚动子树内，仍用原生 sticky（无 JS 逐帧开销）。
 * 直接写 DOM 样式属性而不是每帧触发响应式重渲染——滚动热路径上不产生 Vue 更新。
 */
function handleGridScroll(event: Event): void {
  const element = event.target as HTMLElement | null
  if (element) element.style.setProperty('--data-view-scroll-x', `${element.scrollLeft}px`)
}

/** 滚动事件（拖拽/滚轮都会来）：只重置 150ms 计时器，**停顿后**才发一次请求 */
function handleScroll(event: Event): void {
  // #1075：顺序模式走页面级滚动 + 触底自动 /「加载更多」按钮，组件 scroll 事件不得触发
  // 行号随机定位请求（否则 stub / 组件滚动会多发一次无关查询）。
  if (isSequential.value) return
  const element = (event.target ?? event.currentTarget) as HTMLElement | null
  if (!element) return
  const offset = offsetAtScrollTop(element.scrollTop)
  // 删除前的锚点行号来自滚动状态（不等 150ms 防抖——用户可能停下就点了删除）
  lastOffset.value = offset
  cancelScrollIdle()
  scrollIdleTimer = setTimeout(() => {
    scrollIdleTimer = null
    void store.loadRows(offset)
  }, SCROLL_IDLE_MS)
}

/** 视口首行对应的数据库行号（删除后 offset 重算的锚点；优先读真实滚动位置） */
function currentAnchorIndex(): number {
  const scroller = scrollerRef.value as { $el?: HTMLElement } | null
  const element = scroller?.$el
  if (element) return offsetAtScrollTop(element.scrollTop)
  return lastOffset.value
}

// ===== 窄屏顺序加载（#1075 / 契约 rest §2.11 / §2.11.1 / §4）=====

/** 顺序模式渲染的行：只含已加载连续前缀（无全量行槽 / 无骨架；追加渲染由 slice 扩展） */
const sequentialRowSlots = computed(() => store.rows.slice(0, store.sequentialLoaded))

/**
 * 顺序模式（`page-mode`）的页面级滚动根：显式绑定 `window`。
 *
 * 不传会让 vue-virtual-scroller 自动向上探测「可滚动祖先」——`.data-view__scroll` 的
 * `overflow-x: auto` 会让它误判为内层滚动容器，页面滚动就触发不了下一页。
 */
const pageScrollParent = typeof window !== 'undefined' ? window : undefined

/** 顺序模式是否已加载完全部行（按钮「已全部加载」+ 禁用） */
const allRowsLoaded = computed<boolean>(
  () => store.total !== null && store.sequentialLoaded >= store.total,
)
/** 「加载更多」按钮禁用：请求进行中或已全部加载（失败后 rowsLoading 复位自动恢复可重试） */
const loadMoreDisabled = computed<boolean>(() => store.rowsLoading || allRowsLoaded.value)
/** 「加载更多」按钮文案：全部加载完 / 加载中 / 可加载 */
const loadMoreLabel = computed<string>(() => {
  if (allRowsLoaded.value) return '已全部加载'
  if (store.rowsLoading) return '加载中…'
  return '加载更多'
})

/** 触底哨兵（footer 内）：进入视口时自动加载下一页；无 IntersectionObserver 时按钮兜底 */
const loadMoreSentinel = ref<HTMLElement | null>(null)
let loadMoreObserver: IntersectionObserver | null = null

/** 顺序模式请求下一页（触底自动 / 按钮共用入口；非顺序模式不生效） */
function requestNextPage(): void {
  if (!isSequential.value) return
  void store.loadNextPage()
}

function disconnectLoadMoreObserver(): void {
  if (loadMoreObserver !== null) {
    loadMoreObserver.disconnect()
    loadMoreObserver = null
  }
}

/**
 * 触底提前量 ≈ 一屏（契约 rest §4「距底部约一屏」）：按视口高度取 px。
 * 不用百分比 `rootMargin`——IntersectionObserver 规范的百分比相对 root 宽度解析，
 * 竖屏约半屏、矮宽屏约两屏，不等于一屏。
 */
function oneScreenRootMargin(): string {
  const height = typeof window !== 'undefined' && Number.isFinite(window.innerHeight)
    ? Math.round(window.innerHeight)
    : 0
  return `0px 0px ${height}px 0px`
}

/** 仅顺序模式创建触底观察者（距底部约一屏触发）；哨兵缺失 / 无 IO 时跳过 */
function setupLoadMoreObserver(): void {
  disconnectLoadMoreObserver()
  if (!isSequential.value) return
  if (typeof IntersectionObserver === 'undefined') return
  if (loadMoreSentinel.value === null) return
  loadMoreObserver = new IntersectionObserver(
    (entries) => {
      if (entries.some(entry => entry.isIntersecting)) requestNextPage()
    },
    { root: null, rootMargin: oneScreenRootMargin() },
  )
  loadMoreObserver.observe(loadMoreSentinel.value)
}

/** 窄屏切换：进入顺序模式时清待发滚动请求并重建观察者；解除时断开观察者回桌面定位 */
watch(isSequential, (sequential) => {
  cancelScrollIdle()
  if (!sequential) {
    disconnectLoadMoreObserver()
    return
  }
  // 进入顺序模式却还没有已加载前缀（如桌面深位置 / 删除后缩窄视口）：补拉第一页
  if (store.sequentialLoaded === 0 && store.total !== null && store.total > 0) {
    requestNextPage()
  }
  void nextTick(() => setupLoadMoreObserver())
})

/** 哨兵出现 / 消失（加载态、空态、无匹配行、切模式）时同步观察者 */
watch(loadMoreSentinel, (element) => {
  if (!isSequential.value) return
  if (element === null) {
    disconnectLoadMoreObserver()
    return
  }
  setupLoadMoreObserver()
})

// ===== 行选择与删除（#700 / 契约 rest §2.11.4 + §4）=====

/** NULL 与空串可区分（与表格 formatCell 同一口径） */
function formatKeyValue(value: DataBrowserRow[string] | undefined): string {
  return value === null || value === undefined ? 'NULL' : String(value)
}

/** 单行业务键 →「列 = 值 / 列 = 值」展示（列名也显示，复合主键可区分） */
function formatRowKey(key: DataBrowserRowKey): string {
  return Object.entries(key)
    .map(([column, value]) => `${column} = ${formatKeyValue(value)}`)
    .join(' / ')
}

/** 勾选/取消勾选一行（行身份 = 业务键值，由 store 去重） */
function handleRowSelect(row: DataBrowserRow | null): void {
  if (row === null) return
  store.toggleRowSelection(row)
}

/** 打开删除确认对话框：有选择且是 admin 才可达；捕获锚点行号与目标快照 */
function openDeleteDialog(): void {
  if (!canDelete.value || store.selectedCount === 0 || store.deletePending) return
  store.clearDeleteError()
  deleteAnchorIndex.value = currentAnchorIndex()
  deleteDialogRows.value = store.selectedRowKeys.map(item => ({
    key: { ...item.key },
    label: item.label,
  }))
  deleteDialogOpen.value = true
}

/** 关闭确认对话框：请求进行中不允许关闭（避免 pending 期间状态打架） */
function closeDeleteDialog(): void {
  if (store.deletePending) return
  deleteDialogOpen.value = false
}

/**
 * 确认删除：单行与多选走 store 的同一条路径（单行是 rows=1 的特例）。
 * 完成后关闭对话框（失败文案由 store.deleteError 渲染在表格上方，不弹二次确认）。
 */
async function confirmDelete(): Promise<void> {
  if (store.deletePending) return
  // #1075：顺序模式下删除后重置回第一页（anchor=0）；桌面保留既有删除前锚点行号
  await store.deleteSelectedRows(isSequential.value ? 0 : deleteAnchorIndex.value)
  deleteDialogOpen.value = false
}

/** 选表：清掉待发的滚动/过滤请求，offset 归零与重拉第一页由 store 负责 */
function handleTableChange(value: string | number): void {
  cancelScrollIdle()
  cancelAllFilterTimers()
  resetGridScroll()
  void store.selectTable(String(value))
}

/** 列单元格类：文本左对齐、数值右对齐（类型来自列元数据，不猜列名） */
function isNumericColumn(column: DataBrowserColumn): boolean {
  return column.type !== 'text'
}

// ===== 表头排序（#699：三态 none→asc→desc→none）=====

/** 当前列的排序方向；null = 未按该列排序（默认业务键序） */
function sortDirOf(column: DataBrowserColumn): 'asc' | 'desc' | null {
  const sort = store.sort
  if (sort === null || sort.column !== column.name) return null
  return sort.dir
}

/** 表头排序指示：▲ 升序 / ▼ 降序 / 空串（未排序） */
function sortIndicator(column: DataBrowserColumn): string {
  const dir = sortDirOf(column)
  if (dir === null) return ''
  return dir === 'asc' ? '▲' : '▼'
}

/** 点击表头：排序状态由 store 统一循环，视图只触发 */
function handleSort(column: DataBrowserColumn): void {
  prepareQueryChange()
  void store.setSort(column.name)
}

// ===== 过滤行（#699：按列类型裁剪运算符 + 300ms 防抖/回车立即）=====

/** 日期列判定：只看列元数据 `format`（契约 rest §2.11.2 / §4；不按列名 / 表名硬编码） */
function isDateColumn(column: DataBrowserColumn): boolean {
  return column.format === 'date' || column.format === 'datetime'
}

/** 日期输入框占位：`datetime` 列注明 UTC（按 UTC 日界解释，结束含当天全天） */
function dateFilterPlaceholder(column: DataBrowserColumn): string {
  return column.format === 'datetime' ? 'YYYY-MM-DD（UTC）' : 'YYYY-MM-DD'
}

/** 日期输入框可访问名称：含列名与「起始 / 结束」；`datetime` 列注明 UTC 日界（结束含当天全天） */
function dateFilterLabel(column: DataBrowserColumn, bound: '起始' | '结束'): string {
  const suffix = column.format === 'datetime' ? '（UTC 日界，结束含当天全天）' : ''
  return `${column.name} ${bound}日期${suffix}`
}

/** 日期输入框悬停说明：`datetime` 列注明 UTC 日界与结束含当天全天语义 */
function dateFilterTitle(column: DataBrowserColumn): string {
  return column.format === 'datetime'
    ? '按 UTC 日界（结束含当天全天），格式 YYYY-MM-DD'
    : '格式 YYYY-MM-DD'
}

/** 某列可用的运算符集合：text 6 种 / integer+real 7 种（契约 rest §2.11.3） */
function operatorOptions(column: DataBrowserColumn): readonly FilterOperatorOption[] {
  return column.type === 'text' ? TEXT_FILTER_OPERATORS : NUMERIC_FILTER_OPERATORS
}

/**
 * 条件变化前的视图侧收尾：
 * 1. 取消待发的滚动请求（否则 150ms 后会用旧 offset 发一次过期查询）；
 * 2. 视口滚回首行——offset 归零的视觉对应，否则深位置过滤后视口停在旧行号只看得到骨架。
 */
function prepareQueryChange(): void {
  cancelScrollIdle()
  lastOffset.value = 0
  resetScrollToTop()
}

function resetScrollToTop(): void {
  const scroller = scrollerRef.value as ScrollableScroller | null
  if (scroller && typeof scroller.scrollToItem === 'function') scroller.scrollToItem(0)
}

/**
 * 删除成功后定位到 store 算好的行号（`min(anchor, total-1)`，`total=0` 时 0）。
 * 滚动是视图职责：store 只给目标行号，视图消费后把 `scrollToRow` 置回 `null`。
 */
watch(() => store.scrollToRow, target => {
  if (target === null) return
  const scroller = scrollerRef.value as ScrollableScroller | null
  if (scroller && typeof scroller.scrollToItem === 'function') scroller.scrollToItem(target)
  lastOffset.value = target
  store.scrollToRow = null
})

/** 数值文本 → number；空串 / 非有限数 → null（由调用点区分「无过滤」与「非法输入」） */
function parseNumeric(raw: string): number | null {
  const text = raw.trim()
  if (text === '') return null
  const value = Number(text)
  return Number.isFinite(value) ? value : null
}

/**
 * 日期列草稿 → 过滤动作（契约 rest §2.11.3 / §4；null = 不合法，前端阻止提交）：
 * - 两端空 = 无日期条件（remove）；
 * - 只填起始 = `ge`，只填结束 = `le`，两端都填 = `between` 闭区间（`[start, end]`）；
 * - 非空值必须是合法日历日 `YYYY-MM-DD`（复用导入向导的单一校验实现）；起始 > 结束
 *   （合法日期按字典序 = 时间序）或非法 / 不完整格式 → null。后端 400 仍是权威兜底。
 *   `datetime` 的 value 仍是 `YYYY-MM-DD`：UTC 日界展开由后端负责，前端不做时区换算。
 */
function resolveDateFilterAction(input: ColumnFilterInput): FilterAction | null {
  const start = input.low.trim()
  const end = input.high.trim()
  if (start === '' && end === '') return { kind: 'remove' }
  if (start !== '' && !isValidTradingDay(start)) return null
  if (end !== '' && !isValidTradingDay(end)) return null
  if (start !== '' && end !== '') {
    if (start > end) return null
    const range: DataBrowserDateBetweenValue = [start, end]
    return { kind: 'set', op: 'between', value: range }
  }
  if (start !== '') return { kind: 'set', op: 'ge', value: start }
  return { kind: 'set', op: 'le', value: end }
}

/**
 * 把单列草稿判成一个过滤动作（null = 输入不合法/不完整，前端兜底不发请求）：
 * - text：空串 = 该列无过滤（remove），否则按当前运算符；
 * - 日期列：见 {@link resolveDateFilterAction}；
 * - 数值单值：空串 = 无过滤，非数字 = 不发请求；
 * - between：两端都空 = 无过滤，只填一端/非数字 = 不发请求，两端都是数字才生效。
 */
function resolveFilterAction(column: DataBrowserColumn, input: ColumnFilterInput): FilterAction | null {
  if (isDateColumn(column)) return resolveDateFilterAction(input)
  if (input.op === 'is_null') return { kind: 'set', op: 'is_null' }
  if (column.type === 'text') {
    return input.value === ''
      ? { kind: 'remove' }
      : { kind: 'set', op: input.op, value: input.value }
  }
  if (input.op === 'between') {
    if (input.low.trim() === '' && input.high.trim() === '') return { kind: 'remove' }
    const low = parseNumeric(input.low)
    const high = parseNumeric(input.high)
    if (low === null || high === null) return null
    // 闭区间要求 low ≤ high（契约 rest §2.11.3）：前端兜底不发注定 400 的请求
    if (low > high) return null
    const range: DataBrowserNumericBetweenValue = [low, high]
    return { kind: 'set', op: 'between', value: range }
  }
  if (input.value.trim() === '') return { kind: 'remove' }
  const value = parseNumeric(input.value)
  if (value === null) return null
  return { kind: 'set', op: input.op, value }
}

/** 提交某列当前草稿（防抖到期 / 回车 / 切换运算符时调用） */
async function commitFilter(column: DataBrowserColumn): Promise<void> {
  const action = resolveFilterAction(column, filterInputFor(column))
  if (action === null) return
  prepareQueryChange()
  if (action.kind === 'remove') {
    await store.removeFilter(column.name)
    return
  }
  await store.setFilter(column.name, action.op, action.value)
}

function scheduleFilterCommit(column: DataBrowserColumn): void {
  cancelFilterTimer(column.name)
  filterTimers.set(column.name, setTimeout(() => {
    filterTimers.delete(column.name)
    void commitFilter(column)
  }, FILTER_DEBOUNCE_MS))
}

/** 运算符切换：立即提交（下拉本身不是逐字符输入，无需防抖） */
function handleOperatorChange(column: DataBrowserColumn, event: Event): void {
  const target = event.target as HTMLSelectElement
  ensureFilterInput(column).op = target.value as DataBrowserFilterOp
  cancelFilterTimer(column.name)
  void commitFilter(column)
}

/** 输入框 typing：更新草稿 + 重置该列 300ms 防抖 */
function handleFilterFieldInput(column: DataBrowserColumn, field: FilterField, event: Event): void {
  ensureFilterInput(column)[field] = (event.target as HTMLInputElement).value
  // 输入期间不走滚动查询：避免 150ms 后拿旧 offset 发一次与本次过滤无关的请求
  cancelScrollIdle()
  scheduleFilterCommit(column)
}

/** 回车：立即提交并清掉防抖（契约 rest §4） */
function handleFilterCommitNow(column: DataBrowserColumn): void {
  cancelFilterTimer(column.name)
  void commitFilter(column)
}

/** 过滤草稿全部回到默认（一键清空过滤时用；不读 store.filters——它此刻还没被清空） */
function clearFilterInputs(): void {
  cancelAllFilterTimers()
  const next: Record<string, ColumnFilterInput> = {}
  for (const column of store.columns) next[column.name] = defaultFilterInput(column)
  filterInputs.value = next
}

/** 一键清空过滤：清空全部条件 + 输入框复位 + offset 归零重拉（契约 rest §4） */
function handleClearFilters(): void {
  clearFilterInputs()
  prepareQueryChange()
  void store.clearFilters()
}

/**
 * 单元格文本：NULL 一律显示 `NULL`（空串与 NULL 可区分）。
 * 契约允许「空 / NULL」二选一，但同一页必须一致——这里是唯一格式化点。
 */
function formatCell(value: DataBrowserRow[string] | undefined): string {
  return value === null || value === undefined ? 'NULL' : String(value)
}

onMounted(() => {
  void store.init()
  // 窄屏首帧即可能已有哨兵（初始表格分支），挂载后同步一次观察者
  void nextTick(() => setupLoadMoreObserver())
})
onBeforeUnmount(() => {
  cancelScrollIdle()
  cancelAllFilterTimers()
  disconnectLoadMoreObserver()
  sequentialMediaQuery?.removeEventListener('change', handleSequentialMediaChange)
  disposeColumnWidths()
})
</script>

<template>
  <div
    class="data-view"
    :class="{
      'data-view--resizing': isColumnResizing,
      'data-view--sequential': isSequential,
    }"
  >
    <div class="page-header data-view__header">
      <div class="data-view__heading">
        <h1 class="data-view__title">数据管理</h1>
        <!-- 真实表名小字：与 DB Browser 对照用，值来自注册表 name 字段 -->
        <span
          v-if="store.selectedTableName"
          class="data-view__table-name"
          data-test="data-table-name"
        >{{ store.selectedTableName }}</span>
        <!-- 总行数只在「行情库可读」时出现：降级时没有任何行数事实，不得显示 0 行 -->
        <span
          v-if="!store.isDegraded && store.total !== null"
          class="data-view__total"
          data-test="data-total"
        >共 {{ store.total }} 行</span>
        <!-- 一键清空过滤（#699）：无过滤时禁用；过滤多到没有结果时也能从这里退出 -->
        <button
          class="ds-btn ds-btn--secondary ds-btn--sm"
          type="button"
          data-test="data-clear-filters"
          :disabled="store.filters.length === 0"
          title="清空所有过滤条件并从第一页重新加载"
          @click="handleClearFilters"
        >清空过滤</button>
      </div>
      <Dropdown
        id="data-view-table-select"
        :items="tableOptions"
        :model-value="store.selectedTableName"
        placeholder="选择数据表"
        :disabled="store.tablesLoading || tableOptions.length === 0"
        data-test="data-table-select"
        @update:model-value="handleTableChange"
      />
    </div>

    <!-- 数据浏览区域：与三块页共用的二级导航同属一个布局（#846）——桌面左侧竖向导航，
         手机退化为页面上方的入口列表。页面级纵向滚动由根节点声明，表格区自己保留最小高度。 -->
    <DataSubNav>
      <!-- 导入向导完成后的本次批次结果（#852）：常驻行内文本，不弹 toast、不自动消失；
           同一路由离开再回来仍在（内存态，刷新丢失可接受——明细在消息中心通知里）。 -->
      <div
        v-if="importStore.resultText"
        class="data-view__status"
        role="status"
        data-test="data-import-result"
      >{{ importStore.resultText }}</div>

      <!-- 删除失败的真错误（#700 / 契约 rest §4）：放在表格分支之外，删除后表变空也仍可见。
           500 delete_failed / 超时 / 网络 = 「结果未确认」，不得说成已删除 -->
      <div
        v-if="store.deleteError"
        class="data-view__alert"
        role="alert"
        data-test="data-delete-error"
      >{{ store.deleteError }}</div>

      <!-- 删除结果（ADR 0080 决策 4）：删除条数是用户要留存/核对的信息，走常驻行内文本，
           不再用瞬态 toast。deleted=0 的「没有行被删除」也在此呈现（0 不是错误）。 -->
      <div
        v-else-if="store.deleteResultText"
        class="data-view__status"
        role="status"
        data-test="data-delete-result"
      >{{ store.deleteResultText }}</div>

      <div
        v-if="store.tablesError"
        class="data-view__alert"
        role="alert"
        data-test="data-tables-error"
      >{{ store.tablesError }}</div>

      <div
        v-else-if="store.tablesLoading && store.tables.length === 0"
        class="data-view__status"
        data-test="data-loading"
      >加载中...</div>

      <!-- 降级（行情库不可用）：独立于空表；不渲染表格、不显示行数 -->
      <div
        v-else-if="store.isDegraded"
        class="data-view__degraded"
        role="status"
        data-test="data-degraded"
      >
        <Icon name="Tips" :size="14" />
        <span>{{ store.degradedText }}</span>
      </div>

      <!-- 空表（行情库可读且 total=0）：优先展示注册表的 empty_hint。
           只在**无过滤**时进入；有过滤的 0 行是「无匹配行」，不能冒充「表为空」 -->
      <div
        v-else-if="store.isEmpty && store.filters.length === 0"
        class="data-view__empty ds-empty"
        data-test="data-empty"
      >
        <div class="ds-empty__icon"><Icon name="Bar-list" :size="20" /></div>
        <p class="ds-empty__title">{{ store.selectedTable?.label ?? '当前表' }}为空</p>
        <p class="ds-empty__desc" data-test="data-empty-hint">{{ emptyHintText }}</p>
      </div>

      <div v-else class="data-view__table">
        <!-- 删除工具条（#700）：仅 admin 可用；非 admin 入口禁用并**可见说明原因**。
             计数与「清除选择」按行身份（业务键值）统计，切表/过滤/排序/删除成功后由 store 清空 -->
        <div class="data-view__toolbar" data-test="data-toolbar">
          <span class="data-view__selection" data-test="data-selected-count">已选 {{ store.selectedCount }} 行</span>
          <button
            class="ds-btn ds-btn--secondary ds-btn--sm"
            type="button"
            data-test="data-clear-selection"
            :disabled="store.selectedCount === 0 || store.deletePending"
            @click="store.clearSelection()"
          >清除选择</button>
          <button
            class="ds-btn ds-btn--danger ds-btn--sm"
            type="button"
            data-test="data-delete-selected"
            :disabled="!canDelete || store.selectedCount === 0 || store.deletePending"
            title="删除已选行（需二次确认）"
            @click="openDeleteDialog"
          >
            <span v-if="store.deletePending" class="ds-btn__spinner"></span>
            <Icon v-else name="Delete" :size="14" />
            {{ store.deletePending ? '删除中…' : '删除所选' }}
          </button>
          <!-- 重置列宽（#734 / #1178）：清掉当前表的全部覆盖、回到共享引擎默认自适应；无覆盖时禁用 -->
          <button
            class="ds-btn ds-btn--secondary ds-btn--sm"
            type="button"
            data-test="data-reset-column-widths"
            :disabled="!hasColumnWidthOverrides"
            title="清空当前表的列宽调整，恢复按表头与已加载行自适应"
            @click="resetColumnWidths"
          >重置列宽</button>
          <!-- 非 admin 的原因文案必须是**可见文本**，不能只靠 title 属性（契约 rest §4） -->
          <span
            v-if="!canDelete"
            class="data-view__admin-hint"
            data-test="data-delete-admin-hint"
          >仅管理员可删除行</span>
        </div>

        <div
          v-if="store.rowsError"
          class="data-view__alert"
          role="alert"
          data-test="data-rows-error"
        >{{ store.rowsError }}</div>

        <!-- #734 / #1178：表头 / 过滤行 / 数据行装进**同一个横向滚动容器**（此前是三个兄弟节点，
             横向滚动时表头不跟滚）。列宽由 columnWidthStyle(column) 显式给出（共享列宽引擎：
             表头 + 已加载行实测，夹 64–640px；覆盖 64–1200px），三行逐列对齐；
             首列（选择列）sticky left:0，横向滚动时冻结。 -->
        <div
          ref="gridScrollRef"
          class="data-view__scroll"
          :class="{ 'data-view__scroll--compact': hasNoMatchingRows }"
          data-test="data-grid-scroll"
          @scroll="handleGridScroll"
        >
          <div class="data-view__grid">
            <!-- 列由 API 列元数据顺序渲染：不过滤、不重排（契约 rest §2.11.2）。
                 首列是选择列占位（固定宽），保证表头/过滤行/数据行三行对齐 -->
            <div class="data-view__columns" data-test="data-columns">
              <div class="data-view__select-cell" aria-hidden="true"></div>
              <!-- 表头单元格（#734 重构）：排序按钮与列宽手柄是**同级**，不再把
                   role="button" 套在 role="separator" 外层（嵌套交互控件会破坏读屏语义）。
                   #1178：列宽手柄改用共享 ColumnResizeHandle（拖拽 / 键盘 / 双击重置同一份实现） -->
              <span
                v-for="column in store.columns"
                :key="column.name"
                class="data-view__cell data-view__cell--head"
                :class="{ 'data-view__cell--num': isNumericColumn(column) }"
                :style="columnWidthStyle(column)"
              >
                <span
                  class="data-view__head-button"
                  role="button"
                  tabindex="0"
                  :data-test="`data-sort-${column.name}`"
                  title="点击排序：升序 → 降序 → 默认"
                  @click="handleSort(column)"
                  @keydown.enter.prevent="handleSort(column)"
                  @keydown.space.prevent="handleSort(column)"
                >{{ column.name }}
                  <span
                    class="data-view__sort"
                    data-test="data-sort-indicator"
                    aria-hidden="true"
                  >{{ sortIndicator(column) }}</span><span
                    v-if="column.primary_key"
                    class="data-view__pk"
                    data-test="data-column-pk"
                    title="主键"
                    aria-label="主键"
                  >主键</span></span>
                <ColumnResizeHandle
                  :label="column.name"
                  :width="columnWidth(column)"
                  :test-id="`data-column-resize-${column.name}`"
                  @start="startColumnResize($event, column)"
                  @nudge="nudgeColumnWidth($event, column)"
                  @reset="resetColumnWidth(column)"
                />
              </span>
            </div>

            <!-- 过滤行（#699 / #1074）：普通列一个运算符下拉 + 值输入框，日期列按列元数据
                 `format` 渲染起始 / 结束两输入（无下拉）；与表头/数据行共用
                 `.data-view__cell` 保证列对齐（不另写一套列宽），行高不动 36px / 表头 32px -->
            <div class="data-view__filters" data-test="data-filter-row">
              <div class="data-view__select-cell" aria-hidden="true"></div>
              <div
                v-for="column in store.columns"
                :key="column.name"
                class="data-view__cell data-view__cell--filter"
                :class="{ 'data-view__cell--num': isNumericColumn(column) }"
                :style="columnWidthStyle(column)"
              >
                <!-- 日期列（#1074 / 契约 rest §4）：不渲染运算符下拉，起始 / 结束上下两行；
                     格式 YYYY-MM-DD；datetime 列 UTC 日界语义由占位符与 title / aria-label
                     承担（#1230 起不再渲染独立占行的 hint；不做本地时区换算） -->
                <template v-if="isDateColumn(column)">
                  <span class="data-view__filter-dates">
                    <span class="ds-input data-view__filter-input">
                      <input
                        type="text"
                        :placeholder="dateFilterPlaceholder(column)"
                        :title="dateFilterTitle(column)"
                        :data-test="`data-filter-date-start-${column.name}`"
                        :aria-label="dateFilterLabel(column, '起始')"
                        :value="filterInputFor(column).low"
                        @input="handleFilterFieldInput(column, 'low', $event)"
                        @keydown.enter.prevent="handleFilterCommitNow(column)"
                      >
                    </span>
                    <span class="ds-input data-view__filter-input">
                      <input
                        type="text"
                        :placeholder="dateFilterPlaceholder(column)"
                        :title="dateFilterTitle(column)"
                        :data-test="`data-filter-date-end-${column.name}`"
                        :aria-label="dateFilterLabel(column, '结束')"
                        :value="filterInputFor(column).high"
                        @input="handleFilterFieldInput(column, 'high', $event)"
                        @keydown.enter.prevent="handleFilterCommitNow(column)"
                      >
                    </span>
                  </span>
                </template>

                <template v-else>
                  <div class="ds-select-wrap data-view__filter-select">
                    <select
                      class="ds-select"
                      :data-test="`data-filter-op-${column.name}`"
                      :value="filterInputFor(column).op"
                      :aria-label="`${column.name} 过滤运算符`"
                      @change="handleOperatorChange(column, $event)"
                    >
                      <option
                        v-for="operator in operatorOptions(column)"
                        :key="operator.value"
                        :value="operator.value"
                      >{{ operator.label }}</option>
                    </select>
                    <Icon name="chevron_down_large" :size="12" class="ds-select__icon" />
                  </div>

                  <!-- between：两个输入框；is_null 不渲染输入框（契约 rest §2.11.3） -->
                  <span v-if="filterInputFor(column).op === 'between'" class="data-view__filter-range">
                    <span class="ds-input data-view__filter-input">
                      <input
                        type="text"
                        inputmode="decimal"
                        placeholder="下限"
                        :data-test="`data-filter-low-${column.name}`"
                        :aria-label="`${column.name} 过滤下限`"
                        :value="filterInputFor(column).low"
                        @input="handleFilterFieldInput(column, 'low', $event)"
                        @keydown.enter.prevent="handleFilterCommitNow(column)"
                      >
                    </span>
                    <span class="ds-input data-view__filter-input">
                      <input
                        type="text"
                        inputmode="decimal"
                        placeholder="上限"
                        :data-test="`data-filter-high-${column.name}`"
                        :aria-label="`${column.name} 过滤上限`"
                        :value="filterInputFor(column).high"
                        @input="handleFilterFieldInput(column, 'high', $event)"
                        @keydown.enter.prevent="handleFilterCommitNow(column)"
                      >
                    </span>
                  </span>
                  <span
                    v-else-if="filterInputFor(column).op !== 'is_null'"
                    class="ds-input data-view__filter-input"
                  >
                    <input
                      type="text"
                      :inputmode="isNumericColumn(column) ? 'decimal' : undefined"
                      placeholder="过滤"
                      :data-test="`data-filter-input-${column.name}`"
                      :aria-label="`${column.name} 过滤值`"
                      :value="filterInputFor(column).value"
                      @input="handleFilterFieldInput(column, 'value', $event)"
                      @keydown.enter.prevent="handleFilterCommitNow(column)"
                    >
                  </span>
                </template>
              </div>
            </div>

            <!-- 数据区：竖向滚动仍由 RecycleScroller 承担（#734 不碰虚拟滚动与 item-size） -->
            <div v-if="!hasNoMatchingRows" class="data-view__body">
              <!-- 桌面：items 长度 = total，总高映射数据库行号；未加载项由默认插槽渲染骨架。
                   #1075 顺序模式：同一 RecycleScroller 复用 page-mode，items 只含已加载前缀（无骨架），
                   显式 scroll-parent=window 走页面级滚动（避免 .data-view__scroll 的横滚容器
                   被自动滚动父级探测误判） -->
              <RecycleScroller
                ref="scrollerRef"
                class="data-view__scroller"
                :items="isSequential ? sequentialRowSlots : store.rows"
                :item-size="ROW_HEIGHT"
                key-field="index"
                :page-mode="isSequential"
                :scroll-parent="isSequential ? pageScrollParent : undefined"
                @scroll="handleScroll"
              >
                <template #default="{ item }">
                  <div class="data-view__row" data-test="data-row" :data-row-index="item.index">
                    <!-- 行选择（#700）：未加载的行（骨架）没有身份，不给复选框 -->
                    <span class="data-view__select-cell">
                      <label
                        v-if="item.row !== null"
                        class="ds-check ds-check--dense data-view__row-select"
                      >
                        <input
                          type="checkbox"
                          data-test="data-row-select"
                          :checked="store.isRowSelected(item.row)"
                          :aria-label="`选择第 ${item.index + 1} 行`"
                          @change="handleRowSelect(item.row)"
                        >
                        <span class="ds-check__box"></span>
                      </label>
                    </span>
                    <span
                      v-for="column in store.columns"
                      :key="column.name"
                      class="data-view__cell"
                      :class="{ 'data-view__cell--num': isNumericColumn(column) }"
                      :style="columnWidthStyle(column)"
                      :title="item.row !== null ? cellTitle(formatCell(item.row[column.name]), column) : undefined"
                    >
                      <template v-if="item.row !== null">{{ formatCell(item.row[column.name]) }}</template>
                      <span v-else class="data-view__skeleton" data-test="data-skeleton" aria-hidden="true"></span>
                    </span>
                  </div>
                </template>
              </RecycleScroller>
            </div>
          </div>
        </div>

        <!-- #1075 窄屏顺序加载 footer：计数 + 显式「加载更多」（加载中禁用 / 失败可重试 /
             全部加载完「已全部加载」）+ 触底哨兵（距底约一屏自动加载下一页）。
             降级 / 空表不走表格分支；有过滤且 0 行（无匹配行）不渲染本 footer -->
        <div
          v-if="isSequential && !hasNoMatchingRows"
          class="data-view__load-more"
          data-test="data-load-more-foot"
        >
          <span
            v-if="store.total !== null"
            class="data-view__loaded-count"
            data-test="data-loaded-count"
          >已加载 {{ store.sequentialLoaded }} / 共 {{ store.total }} 行</span>
          <button
            class="ds-btn ds-btn--secondary ds-btn--sm"
            type="button"
            data-test="data-load-more"
            :disabled="loadMoreDisabled"
            @click="requestNextPage"
          >{{ loadMoreLabel }}</button>
          <!-- 触底哨兵：aria-hidden，仅作 IntersectionObserver 观察目标（无 IO 时按钮兜底） -->
          <div
            ref="loadMoreSentinel"
            class="data-view__load-more-sentinel"
            aria-hidden="true"
          ></div>
        </div>

        <!-- 有过滤且 0 行：不是「表为空」——保留表头/过滤行，提示调整条件而不是整页空态。
             放在横向滚动容器之外：状态文案按视口居中，不被超宽列带出视野 -->
        <div
          v-if="hasNoMatchingRows"
          class="data-view__status"
          data-test="data-no-matches"
        >无匹配行，调整过滤条件或点『清空过滤』</div>
      </div>
    </DataSubNav>

    <!-- 删除确认对话框（#700 / 契约 rest §2.11.4 + §4）：单行与多选共用同一入口；
         **不提供「不再提示」**——破坏性操作每次都确认。确认按钮 pending 期间禁用防重复提交 -->
    <Modal
      :open="deleteDialogOpen"
      :title="deleteDialogTitle"
      @close="closeDeleteDialog"
    >
      <div class="data-view__confirm" data-test="data-delete-dialog">
        <!-- 单行：显示业务键值（如 instrument_id = rb2601；复合主键为 key / seq 两列） -->
        <template v-if="singleDeleteTarget">
          <p class="data-view__confirm-line">确认删除以下行？</p>
          <code class="data-view__confirm-key" data-test="data-delete-single-key">{{ formatRowKey(singleDeleteTarget.key) }}</code>
        </template>
        <!-- 批量：「已选 n 行」+ 前 5 个主键 + 「等 n 项」 -->
        <template v-else>
          <p class="data-view__confirm-line">
            已选 <strong data-test="data-delete-batch-count">{{ deleteDialogCount }}</strong> 行
          </p>
          <ul class="data-view__confirm-list">
            <li
              v-for="label in deletePreviewLabels"
              :key="label"
              data-test="data-delete-preview-key"
            >{{ label }}</li>
          </ul>
          <p v-if="hasMoreDeleteTargets" class="data-view__confirm-more" data-test="data-delete-more">
            等 {{ deleteDialogCount }} 项
          </p>
        </template>

        <!-- 中性通用提示（#734）：只提醒「直接改库、核对目标」，**不**声称不可撤销
             （对 instruments 不成立，td 下次全量同步会写回），也**不**承载任何逐表语义
             （逐表语义是契约 rest §2.11.5 的事实，但已无 UI 载体） -->
        <p class="data-view__confirm-note" data-test="data-delete-note">
          此操作直接修改行情库，请确认删除目标无误。
        </p>
      </div>
      <template #footer>
        <button
          class="ds-btn ds-btn--secondary"
          type="button"
          data-test="data-delete-cancel"
          :disabled="store.deletePending"
          @click="closeDeleteDialog"
        >取消</button>
        <button
          class="ds-btn ds-btn--danger"
          type="button"
          data-test="data-delete-confirm"
          :disabled="store.deletePending || store.selectedCount === 0"
          @click="confirmDelete"
        >
          <span v-if="store.deletePending" class="ds-btn__spinner"></span>
          {{ store.deletePending ? '删除中…' : '确认删除' }}
        </button>
      </template>
    </Modal>
  </div>
</template>

<style scoped>
.data-view {
  flex: 1;
  display: flex;
  flex-direction: column;
  min-height: 0;
  max-width: 1600px;
  width: 100%;
  margin: 0 auto;
  padding: var(--spacer-32) var(--spacer-24);
  /* #846：页面级纵向滚动由页面自己声明（外壳 `.workspace` 是 overflow: hidden，
     不兜底页面滚动）。低频块移走后本页只剩页头 + 二级导航 + 表格，正常视口不需要滚动；
     视口过矮时由表格的最小高度触发这里的滚动条，而不是把表格压扁到 0 后裁掉。 */
  overflow-y: auto;
}

.page-header {
  margin-bottom: var(--spacer-24);
}

/* 页头：左「标题 + 真实表名 + 总行数 + 清空过滤」，右「选表下拉」 */
.data-view__header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: var(--spacer-8);
}

.data-view__heading {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: var(--spacer-8);
}

.data-view__title {
  margin: 0;
  font-size: var(--heading-xl-font-size);
  line-height: var(--heading-xl-line-height);
  font-weight: var(--heading-xl-font-weight);
  color: var(--text-default);
}

/* 真实表名小字（等宽便于与 DB Browser 表名逐字对照） */
.data-view__table-name {
  font-family: var(--code-terminal-font-family);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-tertiary);
}

.data-view__total {
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-secondary);
  font-variant-numeric: tabular-nums;
}

/* 选表下拉定宽：表标签长度差异不推挤页头 */
.data-view__header :deep(.ds-dropdown) {
  width: 200px;
  flex-shrink: 0;
}

.data-view__status {
  padding: var(--spacer-48);
  text-align: center;
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
}

.data-view__alert {
  margin-bottom: var(--spacer-8);
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-error-default);
  border-radius: var(--radius-8);
  background: var(--status-error-surface-l1);
  color: var(--status-error-default);
  font-size: var(--body-sm-font-size);
}

/* 降级提示（行情库不可用）：与空表是**不同事实**，视觉与 data-test 都分开 */
.data-view__degraded {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-warning-default);
  border-radius: var(--radius-8);
  background: var(--status-warning-surface-l1);
  color: var(--status-warning-default);
  font-size: var(--body-sm-font-size);
}

/* 删除工具条（#700）：已选计数 + 清除选择 + 删除入口（非 admin 禁用并在旁**可见**说明原因） */
.data-view__toolbar {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  flex-shrink: 0;
  gap: var(--spacer-8);
  padding: var(--spacer-8) var(--spacer-12);
  border-bottom: 1px solid var(--border-neutral-l1);
  background: var(--bg-base-secondary);
}

.data-view__selection {
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-secondary);
  font-variant-numeric: tabular-nums;
}

.data-view__admin-hint {
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  color: var(--text-tertiary);
}

/* 删除确认对话框内容（#700）：单行显示主键值；批量显示前 5 个 + 「等 n 项」 */
.data-view__confirm {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
}

.data-view__confirm-line {
  margin: 0;
  color: var(--text-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.data-view__confirm-key {
  display: block;
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-4);
  background: var(--bg-overlay-l1);
  color: var(--text-default);
  font-family: var(--code-terminal-font-family);
  font-size: var(--body-sm-font-size);
  word-break: break-all;
}

.data-view__confirm-list {
  margin: 0;
  padding-left: var(--spacer-20);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.data-view__confirm-more,
.data-view__confirm-note {
  margin: 0;
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

/* 空表：纵向居中显示注册表下发的 empty_hint */
.data-view__empty {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  flex: 1;
  min-height: 0;
  gap: var(--spacer-4);
  text-align: center;
}

.data-view__table {
  flex: 1;
  /* #846：不再允许被压扁到 0（原先是 min-height: 0 + 外壳 overflow: hidden，内容超高直接
     消失）。保留一个可用最小高度，超出的部分交给页面级滚动——表格内部的横向滚动与
     RecycleScroller 虚拟滚动层级都不变。 */
  min-height: 280px;
  display: flex;
  flex-direction: column;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
  overflow: hidden;
}

/* #734 横向滚动容器：表头 / 过滤行 / 数据行**同属这一个滚动上下文**，横滚时列始终对齐。
   x 轴滚动由本容器承担；y 轴滚动仍由内部 RecycleScroller 负责（这里 overflow-y: hidden，
   不再出现第二条竖向滚动条）。内容宽度由 `.data-view__grid` 的 max-content 决定：列宽是
   显式 px，`instruments` 15 列自然超出视口产生横滚；窄表（如 2 列）用 min-width: 100%
   撑满容器，不出现无意义的横滚条。 */
.data-view__scroll {
  flex: 1;
  min-height: 0;
  overflow-x: auto;
  overflow-y: hidden;
  /* 数据行冻结首列的反向平移量（#734）：CSS 给默认值 0，横向滚动时 handleGridScroll
     把 scrollLeft 写进同一自定义属性（元素行内样式优先级更高）。默认值写在 CSS 里而不是
     只靠 JS 注入，token 引用完整性门禁才能看到定义（否则是「悬空 token」）。 */
  --data-view-scroll-x: 0;
}

/* 有过滤但 0 行：表头/过滤行照常渲染，但不占满整块高度（状态文案在容器外按视口居中） */
.data-view__scroll--compact {
  flex: 0 0 auto;
}

.data-view__grid {
  display: flex;
  flex-direction: column;
  width: max-content;
  min-width: 100%;
  height: 100%;
}

/* 列宽拖拽进行中：禁掉文本选择（拖拽手柄可能已被甩出表头），光标保持 col-resize */
.data-view--resizing {
  cursor: col-resize;
  user-select: none;
}

/* 表头/过滤行/数据行共用同一组布局规则与单元格类：列宽对齐只靠这一份定义。
   左右内缩由首列选择列自己承担（见 .data-view__select-cell），否则横滚时冻结列
   会相对视口漂移 12px。 */
.data-view__columns,
.data-view__filters,
.data-view__row {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  white-space: nowrap;
}

.data-view__columns {
  height: 32px;
  flex-shrink: 0;
  border-bottom: 1px solid var(--border-neutral-l1);
  background: var(--bg-base-secondary);
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
  font-weight: var(--font-weight-medium);
}

/* 选择列（#700 / #734）：表头/过滤行/数据行三行都用同一固定宽度（24px + 左侧 12px 内缩
   = 36px），保证其余列仍然对齐。横向滚动时冻结在视口左侧——表头 / 过滤行用原生
   `position: sticky`；数据行在 RecycleScroller 子树里（祖先 overflow 会截断 sticky），
   改用 `--data-view-scroll-x` 反向平移，见 handleGridScroll。
   背景必须是**不透明**的：列内容会从冻结列下方滚过，透明会让文字透出来。 */
.data-view__select-cell {
  display: flex;
  align-items: center;
  justify-content: center;
  position: sticky;
  left: 0;
  z-index: 2;
  flex: 0 0 36px;
  padding-left: var(--spacer-12);
  background: var(--bg-base-default);
}

/* 数据行的冻结首列：RecycleScroller 的 item-wrapper / 自身 overflow 会让 sticky 失效，
   改为把整列反向平移回视口左侧（横向滚动时由 handleGridScroll 更新变量）。 */
.data-view__row .data-view__select-cell {
  position: relative;
  transform: translateX(var(--data-view-scroll-x));
}

/* 表头 / 过滤行的行底色是 bg-base-secondary，冻结列跟随（否则横滚时那两行露出一条白底） */
.data-view__columns .data-view__select-cell,
.data-view__filters .data-view__select-cell {
  background: var(--bg-base-secondary);
}

.data-view__row-select {
  min-height: 0;
  margin: 0;
}

/* 表头可点排序（#699）：高度仍由 .data-view__columns 的 32px 决定，不在此改。
   #734：相对定位给列宽拖拽手柄做锚点；role="button" 下移到内层排序按钮，
   与列宽手柄成为同级（#1178 起为共享 ColumnResizeHandle，避免嵌套交互控件）。 */
.data-view__cell--head {
  position: relative;
  user-select: none;
}

/* 排序按钮：撑满单元格（整格可点的既有行为不变），右侧留出拖拽手柄的 6px 命中区 */
.data-view__head-button {
  display: block;
  overflow: hidden;
  padding-right: var(--spacer-6);
  text-overflow: ellipsis;
  white-space: nowrap;
  cursor: pointer;
}

.data-view__head-button:hover,
.data-view__head-button:focus-visible {
  color: var(--text-secondary);
}

.data-view__sort {
  margin-left: var(--spacer-4);
  color: var(--text-secondary);
}

/* #1178：列宽手柄样式已收敛到共享 `.ds-col-resizer`（assets/css/components.css），
   本页不再自带手柄规则；表头仍是手柄的定位锚点（见上）。 */

/* 过滤行：与表头/数据行共用 flex 布局与 .data-view__cell 列宽，列对齐只靠这一份。
   单元格内「运算符 + 值」纵向排列：列宽 96–168px 时横排要同时塞下运算符与输入框，
   between 还要两个输入框；纵向排列后输入框能用满整列宽度，between 的两端落在同一行。 */
.data-view__filters {
  flex-shrink: 0;
  align-items: stretch;
  padding-top: var(--spacer-4);
  padding-bottom: var(--spacer-4);
  border-bottom: 1px solid var(--border-neutral-l1);
  background: var(--bg-base-secondary);
}

.data-view__cell--filter {
  display: flex;
  flex-direction: column;
  align-items: stretch;
  gap: var(--spacer-4);
}

.data-view__filter-range {
  display: flex;
  gap: var(--spacer-4);
}

/* 日期列（#1074）：起始 / 结束上下两行；外观/交互由共享 .ds-input 接管，
   本地类只做几何 hook。基类包装层 `flex: 0 0 auto`（#1230），列向 flex 下
   不被拉伸也不塌缩，保持 24px 高。 */
.data-view__filter-dates {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
}

/* 过滤运算符选择器包装层（#1376）：宽度 hook；24px 紧凑几何落在内层 .ds-select 上，
   下拉箭头靠右收紧到 4px。 */
.data-view__filter-select {
  width: 100%;
  min-width: 0;
}

.data-view__filter-select .ds-select {
  height: 24px;
  padding: 0 var(--spacer-20) 0 var(--spacer-4);
  border-radius: var(--radius-4);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

/* 下拉箭头在紧凑过滤列里贴近右边缘（共享 .ds-select__icon 默认 12px）。 */
.data-view__filter-select .ds-select__icon {
  right: var(--spacer-4);
}

/* 普通单值输入 / 日期输入的包装层固定在 24px 档，不在列向容器里 grow（#1230）；
   只有 `between` 横向范围容器内的两输入由下方规则均分宽度。 */
.data-view__filter-input {
  flex: 0 0 auto;
  width: 100%;
  height: 24px;
  min-height: 24px;
  min-width: 0;
  padding: 0 var(--spacer-8);
  border-radius: var(--radius-4);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.data-view__filter-range .data-view__filter-input {
  flex: 1 1 0;
}

.data-view__body {
  flex: 1;
  min-height: 0;
  overflow: hidden;
}

.data-view__scroller {
  height: 100%;
}

.data-view__row {
  height: 36px;
  font-size: var(--body-sm-font-size);
  color: var(--text-default);
  font-variant-numeric: tabular-nums;
}

.data-view__row:hover {
  background: var(--bg-overlay-l1);
}

/* 列宽由 columnWidthStyle(column) 的行内 width 统一给出（表头/过滤行/数据行同源）：
   不再参与 flex 分配——`flex: 1 1 120px` 会把 15 列压扁成每列 94px（#734 AC1 的根因）。 */
.data-view__cell {
  flex: 0 0 auto;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
}

.data-view__cell--num {
  text-align: right;
}

/* 主键标记：文案来自列元数据 primary_key（契约 rest §2.11.2），不是前端按列名猜 */
.data-view__pk {
  margin-left: var(--spacer-4);
  padding: 0 var(--spacer-4);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-4);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  color: var(--text-tertiary);
}

/* 未加载行的骨架：行高固定，骨架必须比行矮才不撑出滚动抖动 */
.data-view__skeleton {
  display: block;
  width: 60%;
  height: var(--spacer-10);
  border-radius: var(--radius-4);
  background: var(--bg-overlay-l2);
}

/* #1075 窄屏顺序加载（page-mode）：内容随已加载行撑开页面（页面级滚动），不出现内层
   竖向滚动条、不被 flex:1 / overflow:hidden 裁切；横向滚动容器与冻结首列的既有规则不变。 */
.data-view--sequential {
  overflow-y: visible;
}

.data-view--sequential .data-view__table {
  flex: none;
  overflow: visible;
}

.data-view--sequential .data-view__scroll {
  flex: none;
  overflow-y: visible;
}

.data-view--sequential .data-view__grid {
  height: auto;
}

.data-view--sequential .data-view__body {
  flex: none;
  overflow: visible;
}

.data-view--sequential .data-view__scroller {
  height: auto;
}

/* 顺序加载 footer（#1075）：已加载计数 + 「加载更多」按钮 + 触底哨兵 */
.data-view__load-more {
  display: flex;
  align-items: center;
  justify-content: center;
  flex-wrap: wrap;
  flex-shrink: 0;
  gap: var(--spacer-8);
  padding: var(--spacer-8) var(--spacer-12);
  border-top: 1px solid var(--border-neutral-l1);
  background: var(--bg-base-secondary);
}

.data-view__loaded-count {
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-secondary);
  font-variant-numeric: tabular-nums;
}

.data-view__load-more-sentinel {
  width: 100%;
  height: 1px;
}

/* #1376：触屏（pointer: coarse）下紧凑过滤字段恢复 44px 命中区。 */
@media (pointer: coarse) {
  .data-view__filter-input,
  .data-view__filter-select .ds-select { min-height: 44px; height: auto; }
}
</style>
