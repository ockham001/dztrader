<script setup lang="ts">
/**
 * 交易接口卡片（#439；ADR 0053；契约 rest §2.10/§4；契约 process、td-config、td-status、
 * 契约 td-connection）。
 *
 * 一张卡片 = 一个交易接口进程（`dztd_*`）+ 其内部账户表：
 * - 头部：显示名 + 进程名 + 进程状态（色语义沿用 processNaming/useProcessState）+
 *   「启动进程」（仅非 Running 且 admin 可见，调 `start` 恢复；ADR 0053 禁止删除重加）；
 * - 体：账户表（账户名称 / 启用 / 状态 / 交易日 / 登录时间 / 操作；#509 状态列 = 共享
 *   StatusIndicator，会话与配置动作同处「操作」列）+ 卡片内「添加账户」；接口可零账户运行（空态提示）；
 * - 底部：「删除交易接口」整行 danger 按钮，二次确认（停止进程 + 移除启动配置 + 不可撤销）；
 *   卡片内仍有账户时按钮**仍可点**，点击打开说明弹窗（账户名称 + ID + 解决路径，可跳转到
 *   卡片内对应账户行）——禁用按钮不解释原因，且进不了 Tab 序、收不到悬停/焦点/点击事件。
 *   服务端 409 `gateway_has_accounts`（镜像过期）复用同一说明弹窗；权威 guard 仍在服务端。
 *
 * 数据/写入全部经 tdAccounts store（单一写入点）：本组件不直接调 API，也不复制 store 的
 * 账户写/会话/pending 逻辑（那些语义已在 store 中由 #251/#409 固定）。
 */
import type { ComponentPublicInstance } from 'vue'
import { computed, ref, onMounted, onBeforeUnmount, nextTick } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import ColumnResizeHandle from '@/components/shared/ColumnResizeHandle.vue'
import Modal from '@/components/shared/Modal.vue'
import MoreMenu from '@/components/shared/MoreMenu.vue'
import type { MoreMenuItem } from '@/components/shared/MoreMenu.vue'
import StatusIndicator from '@/components/shared/StatusIndicator.vue'
import TableTextCell from '@/components/shared/TableTextCell.vue'
import TdAccountFormModal from '@/components/trading/TdAccountFormModal.vue'
import TdAccountPasswordDialog from '@/components/trading/TdAccountPasswordDialog.vue'
import TdAccountTransferDialog from '@/components/trading/TdAccountTransferDialog.vue'
import TdAutoLoginPanel from '@/components/trading/TdAutoLoginPanel.vue'
import type { TdAccountFormValue } from '@/components/trading/TdAccountFormModal.vue'
import {
  useTdAccountsStore,
  tdStateText,
  tdLastErrorText,
  type TdAccountRow,
  type TdLastErrorView,
  type TdInterfaceView,
} from '@/stores/tdAccounts'
import {
  canLoginTd,
  canLogoutTd,
  isTdAccountReady,
  tdAccountStatusView,
} from '@/composables/tdAccountSession'
import { statusIndicatorText } from '@/composables/statusIndicatorText'
import { useAuthStore } from '@/stores/auth'
import { useToastStore } from '@/stores/toast'
import {
  COLUMN_WIDTH_OVERRIDE_MAX,
  COLUMN_WIDTH_OVERRIDE_MIN,
  NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
  NATIVE_TABLE_HEADER_FONT,
} from '@/composables/columnWidthEngine'
import { useNativeTableColumnWidths } from '@/composables/useNativeTableColumnWidths'
import type { NativeTableColumn } from '@/composables/useNativeTableColumnWidths'
import {
  toastTdLogoutResult,
  toastTradingPausedResult,
} from '@/composables/tdAccountActions'
import { formatTdDate } from '@/composables/tdPositionView'
import { TD_UNAVAILABLE_TEXT } from '@/composables/tdOrderView'
import { processStateColor, processStateText } from '@/composables/useProcessState'
import type { TdUpdateAccountBody } from '@/types/api'

const props = defineProps<{
  /** 卡片数据（页面从 store.interfaces 派生后传入；卡片不自己推导接口列表） */
  tdInterface: TdInterfaceView
}>()

const store = useTdAccountsStore()
const auth = useAuthStore()
const toast = useToastStore()

/** 写操作权限：契约 rest §2.9.7 预检 1 / §2.10 预检 1——admin；非 admin 只读 */
const canWrite = computed(() => auth.isAdmin)
const READ_ONLY_HINT = '仅管理员可添加/修改/删除交易账户'
const GATEWAY_NOT_RUNNING_HINT = '交易接口未运行，请先点击「启动进程」恢复'
const REMOVING_HINT = '交易接口移除请求已下发，正在等待进程配置回报'

const running = computed(() => props.tdInterface.running)
const startPending = computed(() => store.gatewayStartPending(props.tdInterface.name))
const removePending = computed(() => store.gatewayRemovePending(props.tdInterface.name))
/** 本接口「添加账户」在途态（按网关隔离，见 store.addPendingFor） */
const addingAccount = computed(() => store.addPendingFor(props.tdInterface.name))
// 自动登录/登出排程：挂载即拉一次基线（网关未运行时后端回 source=unavailable，
// 面板据此展示「当前值未知」而不是假装空排程）。后续更新由 WS auto_login 推送。
onMounted(() => {
  void store.loadAutoLogin(props.tdInterface.name)
})
const stateText = computed(() => processStateText(props.tdInterface.state))
const stateColor = computed(() => processStateColor(props.tdInterface.state))

/**
 * 账户写操作被禁止的原因（空串 = 可写）。
 *
 * 非 Running 时禁用是契约义务（契约 rest §4）：后端 §2.9.7 预检 3 会 409
 * `gateway_not_running`，前端提前禁用并说明原因，避免用户发出必然失败的请求。
 */
const accountWriteBlockedText = computed<string>(() => {
  if (!canWrite.value) return READ_ONLY_HINT
  // 移除在途时接口即将消失：同页再下发 Start / 账户写会与 Remove 竞态（契约 rest §2.10 无此序）
  if (removePending.value) return REMOVING_HINT
  if (!running.value) return GATEWAY_NOT_RUNNING_HINT
  return ''
})

const canAddAccount = computed(
  () => accountWriteBlockedText.value === '' && !addingAccount.value)

/** 账户行内写按钮的 title：被禁用时给原因，可用时给动作说明 */
function accountActionTitle(actionText: string): string {
  return accountWriteBlockedText.value !== '' ? accountWriteBlockedText.value : actionText
}

// ===== 启动进程（崩溃/重启耗尽恢复；ADR 0053：不得以删除重加代替恢复） =====
const startProcessTitle = computed(() => {
  if (removePending.value) return REMOVING_HINT
  if (startPending.value) return '启动请求已下发，等待进程状态回报'
  return '启动该交易接口进程（崩溃重启耗尽或 spawn 失败后的恢复入口）'
})

async function startProcess(): Promise<void> {
  if (startPending.value || removePending.value) return
  const result = await store.startGateway(props.tdInterface.name)
  // 成功不弹本地 toast（ADR 0080 决策 4：操作反馈不属 UI 通知面）。
  // 失败必须就地呈现：submitGateway 不写 store.error，页面 watcher 收不到，只能由本卡片提示。
  if (!result.ok && result.kind === 'failed') {
    toast.error(result.message)
  }
  // timeout：usePending 已 toast，调用方不重复提示
}

// ===== 表单（添加 / 编辑共用；gateway 由本卡片固定传入）=====
const formOpen = ref(false)
const editingRow = ref<TdAccountRow | null>(null)
const formSubmitting = ref(false)
const formError = ref('')

/**
 * 编辑行的展示名**原值**（交给表单回填，不回落 `id`）：
 * 「未设置」与「名字恰好等于 id」是两件事（ADR 0056 决策 3「配置文件不存派生态」），
 * 回填回落后的值会让一次无意保存把前者变成后者。
 */
const editingAccountName = computed(() => (
  editingRow.value === null ? '' : store.accountName(editingRow.value.account_id)
))

function openAdd(): void {
  if (!canAddAccount.value) return
  editingRow.value = null
  formError.value = ''
  formOpen.value = true
}

function openEdit(row: TdAccountRow): void {
  if (accountWriteBlockedText.value !== '' || store.accountPending(row.account_id)) return
  editingRow.value = row
  formError.value = ''
  formOpen.value = true
}

function closeForm(): void {
  if (formSubmitting.value) return
  formOpen.value = false
  editingRow.value = null
  formError.value = ''
}

/**
 * 表单提交 → store 写操作（添加/编辑）。
 *
 * 网关由卡片固定：添加用 `props.tdInterface.name`，不信任表单里的 gateway 字段
 *（该字段只用于接口类型派生与展示）。
 */
async function submitForm(value: TdAccountFormValue): Promise<void> {
  formSubmitting.value = true
  formError.value = ''
  try {
    if (editingRow.value === null) {
      const result = await store.addAccount(props.tdInterface.name, {
        account_id: value.account_id,
        account_name: value.account_name,
        enabled: value.enabled,
        risk_control_enabled: value.risk_control_enabled,
        // 合约字典持久化（#624 / ADR 0071 决策 5）：默认 false，多账户时通常只开一个
        sync_instruments: value.sync_instruments,
        ext: {
          broker_id: value.broker_id,
          password: value.password,
          product_info: value.product_info,
          frontends: value.frontends,
          auth_code: value.auth_code,
          app_id: value.app_id,
          // flow_dir 不提交：缺失 = 网关自动构造（契约 td-config §2.3），用户不管理网关本地文件布局
        },
      })
      if (!result.ok) {
        if (result.kind === 'conflict' || result.kind === 'failed') formError.value = result.message
        if (result.kind === 'timeout') formError.value = '提交超时：交易接口未在预期时间内回报配置，请稍后刷新确认'
        return
      }
      // 成功不弹本地 toast（ADR 0080 决策 4）；失败已走 formError 行内
      formOpen.value = false
      return
    }

    const patch = buildUpdatePatch(value, editingRow.value)
    const result = await store.updateAccount(editingRow.value.account_id, patch)
    if (!result.ok) {
      if (result.kind === 'conflict' || result.kind === 'failed') formError.value = result.message
      if (result.kind === 'timeout') formError.value = '提交超时：交易接口未在预期时间内回报配置，请稍后刷新确认'
      return
    }
    formOpen.value = false
  } finally {
    formSubmitting.value = false
  }
}

/** 前置列表的可比签名（地址 trim、label 归一为空串、enabled 归一为布尔；顺序敏感——提供即整体替换） */
function frontendsSignature(
  frontends: { address: string; label?: string; enabled?: boolean }[],
): string {
  return JSON.stringify(frontends.map(fe => ({
    address: fe.address.trim(),
    label: (fe.label ?? '').trim(),
    enabled: fe.enabled !== false,
  })))
}

/**
 * 构造 `UpdateAccount` 的 params 子集（契约 td-config §2.1）：
 * 只包含**确实要改**的字段——空字符串表示「置空该字段」（如清空产品信息/认证码/账户名称），
 * 但密码例外（空 = 不修改，契约 §2.3）。`frontends` 提供即整体替换。
 *
 * **`ext` 只在连接参数确实变化时才下发**（关键）：网关的 `requires_idle()` 对
 * 「params 含非空 `ext`」的 UpdateAccount 要求账户 `Idle`（契约 td-config §2.1 状态保护、
 * `apps/ctp/td/td_config.h`），而 `account_name` 是纯展示字段、任何会话状态都可改
 * （ADR 0056 决策 3 / #470 AC4）。恒下发 `ext` 会让「在线改名」被网关以 `session_active`
 * 拒绝——这正是本票修复的缺陷；因此这里与 `editingRow.config.ext` 逐字段 diff，只提交
 * 真正变化的连接参数（再叠加字段级 merge：未提交的字段由网关保留旧值）。
 * 配置镜像缺失（降级态骨架行）时宁可不下发 ext：猜一组空值下发会覆盖真实连接参数。
 *
 * `account_name` 总随表单提交（改名走同一端点，不要求账户 `Idle`）。
 * `flow_dir` 不下发：网关自动构造（契约 td-config §2.3），避免误清网关的本地文件布局。
 */
function buildUpdatePatch(value: TdAccountFormValue, row: TdAccountRow): TdUpdateAccountBody {
  const original = row.config?.ext
  const extPatch: NonNullable<TdUpdateAccountBody['ext']> = {}
  if (value.broker_id !== (original?.broker_id ?? '')) extPatch.broker_id = value.broker_id
  if (value.product_info !== (original?.product_info ?? '')) {
    extPatch.product_info = value.product_info
  }
  if (value.auth_code !== (original?.auth_code ?? '')) extPatch.auth_code = value.auth_code
  if (value.app_id !== (original?.app_id ?? '')) extPatch.app_id = value.app_id
  if (frontendsSignature(value.frontends) !== frontendsSignature(original?.frontends ?? [])) {
    extPatch.frontends = value.frontends
  }
  // 密码留空或残留掩码 = 保留旧值，绝不提交（契约 td-config §2.3；避免把 **** 写成新密码）
  if (value.password !== '' && value.password !== '****') {
    extPatch.password = value.password
  }

  const patch: TdUpdateAccountBody = {
    // 账户名称是纯展示字段：显式空串 = 清空并回落 account_id（契约 td-config §2.1/§2.2）
    account_name: value.account_name,
    enabled: value.enabled,
    risk_control_enabled: value.risk_control_enabled,
    // 合约字典持久化（#624 / ADR 0071 决策 5）：不触及 ext，因此不要求 Idle；
    // 改后下一次登录生效（网关只在下发会话时读取它）。
    sync_instruments: value.sync_instruments,
    // 币种不在 patch 里：平台不持有账户币种（ADR 0065），协议已无该字段。
  }
  // 只有连接参数真的变化才带 ext：纯改名/改启用的 patch 因此不触发网关的 Idle 状态保护
  if (Object.keys(extPatch).length > 0) patch.ext = extPatch
  return patch
}

// ===== 启停（契约 rest §2.9.7：走 UpdateAccount，body {enabled}）=====
async function toggleEnabled(row: TdAccountRow): Promise<void> {
  if (accountWriteBlockedText.value !== '' || store.accountPending(row.account_id)) return
  const result = await store.setAccountEnabled(row.account_id, !row.enabled)
  // 成功不弹本地 toast（ADR 0080 决策 4）；conflict/failed 的失败文案由 store.error →
  // 页面统一 error toast 承载（单一失败出口，避免同一条失败弹两遍）。
  // 超时 usePending 已弹「超时」，这里的 warning 只补充「已下发」这一事实。
  if (!result.ok && result.kind === 'timeout') {
    toast.warning('启停请求已下发，但交易接口未在预期时间内回报配置')
  }
}

// ===== 暂停 / 恢复交易（合规 5.5.1 / #586 / 契约 td-config §2.2，走 UpdateAccount）=====
// 与启停的区别必须在按钮文案上讲清（ADR 0070 决策 7）：启停拦「连接」，暂停拦「报单」。
// 暂停期间账户仍在线，**撤单照常**——把它说成「停用」会让用户在需要撤单降敞口时不敢按。
async function togglePaused(row: TdAccountRow): Promise<void> {
  if (accountWriteBlockedText.value !== '' || store.accountPending(row.account_id)) return
  const wasPaused = row.tradingPaused
  const result = await store.setTradingPaused(row.account_id, !wasPaused)
  toastTradingPausedResult(toast, result)
}

// ===== 删除账户二次确认（含影响范围，ADR 0045：不删交易数据）=====
// 与登录状态无关：任何会话状态都先确认（契约 rest §4）；网关侧 RemoveAccount 不受状态保护，
// 有活跃会话时由网关销毁会话并推 Offline（契约 td-config §2.1）。
const removingRow = ref<TdAccountRow | null>(null)
const removeSubmitting = ref(false)

function openRemove(row: TdAccountRow): void {
  if (accountWriteBlockedText.value !== '' || store.accountPending(row.account_id)) return
  removingRow.value = row
}

function closeRemove(): void {
  if (removeSubmitting.value) return
  removingRow.value = null
}

async function confirmRemove(): Promise<void> {
  const row = removingRow.value
  if (!row) return
  removeSubmitting.value = true
  try {
    const result = await store.removeAccount(row.account_id)
    if (result.ok) {
      // 成功不弹本地 toast（ADR 0080 决策 4）
      removingRow.value = null
      return
    }
    if (result.kind === 'conflict' || result.kind === 'failed') {
      // 失败文案由 store.error → 页面统一 error toast 承载（单一失败出口，不在此重复弹）
      removingRow.value = null
    } else if (result.kind === 'timeout') {
      toast.warning('删除请求已下发，但交易接口未在预期时间内回报配置')
      removingRow.value = null
    }
  } finally {
    removeSubmitting.value = false
  }
}

// ===== 删除交易接口（底部整行 danger；二次确认）=====
const removeInterfaceOpen = ref(false)
const removeInterfaceSubmitting = ref(false)
const removeInterfaceError = ref('')

/**
 * 说明弹窗（第三种形态，不是确认框）：前端已知有账户、或服务端 409 `gateway_has_accounts`
 * 时打开——写清「为什么不能删」+「先删除哪些账户」，底部只有关闭动作。
 * 绝不放「确认删除」类按钮：用户此刻要做的不是确认删除，而是先去删账户。
 */
const removeBlockedOpen = ref(false)

/**
 * 删除接口被账户挡住的说明（空串 = 无阻断）。
 *
 * 这里只复述**已加载镜像**里的账户数，不复制后端规则：镜像过期时后端仍以 409
 * `gateway_has_accounts` 拒绝，两条路径复用同一个说明弹窗，判定以后端为准。
 */
const removeInterfaceBlockedText = computed<string>(() => {
  const count = props.tdInterface.accountCount
  return count > 0 ? `该交易接口下还有 ${count} 个账户，需先删除这些账户才能移除接口` : ''
})

/** 说明弹窗标题：给 N（镜像里的账户数）；镜像过期（409）时只知道「还有账户」 */
const removeBlockedTitle = computed(() => {
  const count = props.tdInterface.accountCount
  return count > 0 ? `该交易接口下还有 ${count} 个账户` : '该交易接口下还有账户'
})

/** 说明弹窗列出的账户（名称 + ID）：名称与账户表同源（store.displayName，空名回落 ID） */
const removeBlockedAccounts = computed(() => props.tdInterface.accounts.map(row => ({
  accountId: row.account_id,
  displayName: store.displayName(row.account_id),
})))

const removeInterfaceTitle = computed(() => {
  if (removePending.value) return '移除请求已下发，等待进程配置回报'
  // 有账户不是「不可写」：按钮保持可点，title 说明点击会发生什么
  if (removeInterfaceBlockedText.value !== '') return `${removeInterfaceBlockedText.value}（点击查看）`
  return '停止该交易接口进程并从 master 启动配置中移除（不可撤销）'
})

// ===== 说明弹窗里的账户跳转 =====
// 账户就在同一张卡片的表格里（同页）：滚到目标行 + 短暂高亮，不跳到别的页面丢上下文。
/** 账户行 DOM（key = account_id） */
const accountRowEls = new Map<string, HTMLElement>()
/** 正在高亮的账户（FLASH_MS 后清除，纯视觉提示） */
const flashingAccountId = ref('')
const FLASH_MS = 1600
let flashTimer: ReturnType<typeof setTimeout> | null = null

function setAccountRowEl(accountId: string, el: Element | ComponentPublicInstance | null): void {
  if (el instanceof HTMLElement) accountRowEls.set(accountId, el)
  else accountRowEls.delete(accountId)
}

function jumpToAccount(accountId: string): void {
  // 先关弹窗（Modal 的滚动锁随之释放），下一帧再滚到目标行
  removeBlockedOpen.value = false
  void nextTick(() => {
    const el = accountRowEls.get(accountId)
    if (el === undefined) return
    // 无 DOM 实现的环境（jsdom）没有 scrollIntoView：可选调用，缺失时只保留高亮
    el.scrollIntoView?.({ block: 'center', behavior: 'smooth' })
    flashingAccountId.value = accountId
    if (flashTimer !== null) clearTimeout(flashTimer)
    flashTimer = setTimeout(() => {
      flashingAccountId.value = ''
      flashTimer = null
    }, FLASH_MS)
  })
}

onBeforeUnmount(() => {
  if (flashTimer !== null) clearTimeout(flashTimer)
})

function openRemoveInterface(): void {
  if (removePending.value) return
  removeInterfaceError.value = ''
  // 有账户时不禁用按钮：点击给出说明与解决路径（禁用态不解释原因、不接受焦点）
  if (removeInterfaceBlockedText.value !== '') {
    removeBlockedOpen.value = true
    return
  }
  removeInterfaceOpen.value = true
}

function closeRemoveInterface(): void {
  if (removeInterfaceSubmitting.value) return
  removeInterfaceOpen.value = false
}

function closeRemoveBlocked(): void {
  removeBlockedOpen.value = false
}

async function confirmRemoveInterface(): Promise<void> {
  if (removeInterfaceSubmitting.value) return
  removeInterfaceSubmitting.value = true
  removeInterfaceError.value = ''
  try {
    const result = await store.removeGateway(props.tdInterface.name)
    if (result.ok) {
      // 成功不弹本地 toast（ADR 0080 决策 4）；失败/超时/忙一律留在确认框内用行内文案说明
      removeInterfaceOpen.value = false
      return
    }
    if (result.kind === 'failed') {
      // 按服务端机器码分流（store 透出 `code`），不比对展示文案（契约 rest §2.10 预检 5）
      if (result.code === 'gateway_has_accounts') {
        // 竞态：镜像里没有账户、服务端判定仍有账户——弃用确认框，改走同一个说明弹窗
        removeInterfaceOpen.value = false
        removeBlockedOpen.value = true
        return
      }
      // 其它服务端失败（接口不存在等）：留在确认框内说明原因
      removeInterfaceError.value = result.message
      return
    }
    if (result.kind === 'busy') {
      removeInterfaceError.value = '该操作正在进行中，请稍候'
      return
    }
    if (result.kind === 'timeout') {
      removeInterfaceError.value = '移除请求已下发，但未在预期时间内收到进程配置回报，请稍后刷新确认'
    }
  } finally {
    removeInterfaceSubmitting.value = false
  }
}

// ===== 展示辅助（状态/交易日/登录时间；口径同 #251 页面）=====

/**
 * 状态列 tooltip：只解释「为什么是未启动」；失败由徽章 + 「上次失败」行自解释。
 *
 * 网关未运行的判定必须排在最前：此时状态列一律「未启动」，即便上次会话留下了失败态/
 * 残留进度——进程没跑，会话结论和进度都没有意义。
 */
function statusTitle(row: TdAccountRow): string | undefined {
  if (!row.gatewayRunning) return '交易接口进程未运行，无法登录'
  if (row.isFailed) return undefined
  if (row.progress) return undefined
  // 状态帧到了但进度镜像没到：说清缺的是哪一份，不要把它说成「没有状态上报」
  return row.status ? '尚未收到该账户的进度上报' : '尚未收到该账户的状态上报'
}

/**
 * 状态列次级行（#509 2a）：失败态保留**阶段文案**——徽章只说「失败」，停在哪一段由这一行
 * 回答（`progress.desc` 优先，回落细状态中文文案）。
 *
 * 两个不显示的情形：
 * - 网关未运行：徽章是「未启动」，再挂一段「认证失败」会自相矛盾（失败原因仍由
 *   「上次失败」行承载）；
 * - `connect_timeout`：它留下 `last_error` 但账户回 `Idle`（ADR 0059 决策 7），没有
 *   「停在哪一段」可展示——原因同样由「上次失败」行承载。
 * 建立中的 desc 由 StatusIndicator 自己的进度文案承载，不再重复一行。
 */
function statusMetaText(row: TdAccountRow): string {
  if (!row.gatewayRunning || !row.isFailed) return ''
  return row.progress?.desc || tdStateText(row.status?.state)
}

// 契约 td-status §2.5 前端义务③：卡片持久展示「上次失败：message + 时间」。
// timestamp 为 Unix 秒，转本地时间；message 空时 tdLastErrorText 按 code 映射中文。
// timestamp<=0（非法/缺失）不展示时间，避免渲染 1970 时间。
const LAST_ERROR_TIME_FORMAT = { hour12: false } as const

function lastErrorTime(e: TdLastErrorView): string {
  if (!(e.timestamp > 0)) return ''
  // 秒 → 毫秒；只取时分秒，与卡片内其它时间字段同粒度
  return new Date(e.timestamp * 1000).toLocaleTimeString('zh-CN', LAST_ERROR_TIME_FORMAT)
}

/** 完整一句「上次失败：<原因>（时间）」；时间非法时只给原因（契约 td-status §2.5） */
function lastErrorText(e: TdLastErrorView): string {
  const time = lastErrorTime(e)
  const text = `上次失败：${tdLastErrorText(e)}`
  return time ? `${text}（${time}）` : text
}

/**
 * 可选 tooltip：CTP ErrorID 仅 `*_rejected` 且**为正**时给 title。
 *
 * 判据必须是 `> 0` 而不是真值判断：`-1` 是契约约定的哨兵（无 `rsp_info` = 「无 CTP 错误码」，
 * 契约 td-status §2.5），而 JS 里 `-1` 为真值 —— 用真值判断会把哨兵渲染成
 * 「CTP 错误码：-1」，正是本函数要避免的误导。
 */
function lastErrorTitle(e: TdLastErrorView): string | undefined {
  return e.errorId > 0 ? `CTP 错误码：${e.errorId}` : undefined
}

// ===== 会话控制（ADR 0051 / 契约 td-connection / 契约 rest §2.9.10）=====
// 双按钮固定位置：登录仅完全未登录可用（`current <= min`），登出在任意非未登录态可用
// （连接中/登录中/重连中/失败态/就绪 = 强制中断）。判定在 composables/tdAccountSession。

/** 登录按钮可点：admin + 网关 Running + 账户启用 + 会话未登录 */
function canLoginRow(row: TdAccountRow): boolean {
  return auth.isAdmin && row.gatewayRunning && row.enabled && canLoginTd(row)
}

/** 登出按钮可点：admin + 网关 Running + 会话非未登录（账户禁用不影响登出） */
function canLogoutRow(row: TdAccountRow): boolean {
  return auth.isAdmin && row.gatewayRunning && canLogoutTd(row)
}

function loginDisabledTitle(row: TdAccountRow): string {
  if (!auth.isAdmin) return '仅管理员可登录/登出交易账户'
  if (!row.gatewayRunning) return GATEWAY_NOT_RUNNING_HINT
  if (!row.enabled) return '账户已禁用，不能登录'
  if (!canLoginTd(row)) return '当前不是未登录状态；如需重新登录请先登出（失败恢复 = 先登出再登录）'
  return '登录该交易账户（建立会话并重走完整登录链）'
}

function logoutDisabledTitle(row: TdAccountRow): string {
  if (!auth.isAdmin) return '仅管理员可登录/登出交易账户'
  if (!row.gatewayRunning) return GATEWAY_NOT_RUNNING_HINT
  if (!canLogoutTd(row)) return '当前未登录'
  return '登出该交易账户（连接中/登录中/重连中时点此可强制中断）'
}

/** 登录请求：HTTP 200 只表示已写通道，成败以 progress / td_status 为准（页面不假定结果） */
async function loginSession(row: TdAccountRow): Promise<void> {
  const result = await store.login(row.account_id)
  // 成功不弹本地 toast（ADR 0080 决策 4：登录结果由消息中心的系统通知承载）；
  // conflict/failed 的失败文案由 store.error → 页面统一 error toast 承载（单一失败出口）。
  if (!result.ok && result.kind === 'timeout') {
    toast.warning('登录请求已下发，但未在预期时间内收到进度回报，请检查网关与柜台连接')
  }
}

/** 登出请求：任意非未登录状态可发（含强制中断在途登录） */
async function logoutSession(row: TdAccountRow): Promise<void> {
  const result = await store.logout(row.account_id)
  toastTdLogoutResult(toast, result)
}

/** 交易日：细状态的 date 是会话交易日（YYYYMMDD），空串 = 未登录（契约 td-status §2.1） */
function tradingDayText(row: TdAccountRow): string {
  const date = row.status?.date ?? ''
  return date === '' ? TD_UNAVAILABLE_TEXT : formatTdDate(date)
}

/** 登录时间：空串 = 未登录（契约 td-status §2.1） */
function loginTimeText(row: TdAccountRow): string {
  const text = row.status?.login_time ?? ''
  return text === '' ? TD_UNAVAILABLE_TEXT : text
}

// ===== 原生表格列宽（#1179 / ADR 0095）=====
const ACCOUNT_COLUMN: NativeTableColumn = {
  key: 'account', label: '账户名称', kind: 'text', minWidth: 200,
}
// 启用列渲染「已启用 / 已禁用」`.ds-tag` 标签（3 个汉字 + 22px 标签装饰 ≈ 58px）：显式最小宽
// 保证去掉类型基线（#1273）后标签不被裁剪；64 ≤ text 基线 150，本票宽度不变。
const ENABLED_COLUMN: NativeTableColumn = { key: 'enabled', label: '启用', kind: 'text', minWidth: 64 }
const STATUS_COLUMN: NativeTableColumn = {
  key: 'status', label: '状态', kind: 'text', minWidth: 160,
}
const DAY_COLUMN: NativeTableColumn = { key: 'day', label: '交易日', kind: 'date', minWidth: 88 }
const TIME_COLUMN: NativeTableColumn = { key: 'time', label: '登录时间', kind: 'time', minWidth: 72 }
const ACTIONS_COLUMN: NativeTableColumn = {
  key: 'actions', label: '操作', kind: 'text', fixedWidth: 360,
}
const ACCOUNT_COLUMNS: readonly NativeTableColumn[] = [
  ACCOUNT_COLUMN, ENABLED_COLUMN, STATUS_COLUMN, DAY_COLUMN, TIME_COLUMN, ACTIONS_COLUMN,
]

/** 账户名称列展示文本：展示名、不同时账户 ID 副行、风控 / 暂停交易徽标（各行取最宽） */
function accountCellText(row: TdAccountRow): readonly string[] {
  const displayName = store.displayName(row.account_id)
  const lines = [displayName]
  if (displayName !== row.account_id) lines.push(row.account_id)
  if (row.riskControlEnabled) lines.push('风控')
  if (row.tradingPaused) lines.push('暂停交易')
  return lines
}

function enabledCellText(row: TdAccountRow): string {
  return row.enabled ? '已启用' : '已禁用'
}

/**
 * 状态徽章文案：与模板 `StatusIndicator` 的 props 逐项一致（`v-bind="tdAccountStatusView(row)"`
 * + 显式 `loading-text="登录中"` / `done-text="已登录"` / 默认 `failed-text="失败"`），经
 * `statusIndicatorText` 同一份判定推导；测宽 / title 与实际徽章文案同源（#1175 单一口径）。
 */
function statusBadgeText(row: TdAccountRow): string {
  return statusIndicatorText({
    ...tdAccountStatusView(row),
    loadingText: '登录中',
    doneText: '已登录',
    failedText: '失败',
  })
}

/** 状态列展示文本：徽章文案、失败阶段、上次失败、结算单未确认（非空项各行取最宽） */
function statusCellText(row: TdAccountRow): readonly string[] {
  return [
    statusBadgeText(row),
    statusMetaText(row),
    row.lastError ? lastErrorText(row.lastError) : '',
    row.settlementUnconfirmed ? '结算单未确认' : '',
  ].filter(line => line !== '')
}

const columnWidths = useNativeTableColumnWidths<NativeTableColumn, TdAccountRow>({
  pageId: 'trading-accounts:interface-accounts',
  columns: ACCOUNT_COLUMNS,
  loadedRows: () => props.tdInterface.accounts,
  cellText: (row, column) => {
    switch (column.key) {
      case 'account': return accountCellText(row)
      case 'enabled': return enabledCellText(row)
      case 'status': return statusCellText(row)
      case 'day': return tradingDayText(row)
      case 'time': return loginTimeText(row)
      default: return ''
    }
  },
  headerFont: NATIVE_TABLE_HEADER_FONT,
  horizontalPadding: NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
})

// ===== 修改密码（#931；契约 rest §2.9.18）与出入金（#932；契约 rest §2.9.19）=====

/**
 * 账户级操作（改密 / 出入金）不可用原因（空串 = 可用；`actionText` 拼进「账户未就绪」句尾）：
 * 仅 admin、目标网关 Running、账户 Ready 可用。
 * 账户在线判据复用唯一实现 `isTdAccountReady`（#792 / ADR 0079 Amend）：状态镜像优先，
 * 镜像缺失时回落 REST 信封 `online_accounts`——交易账户页不加载委托/资金 REST 信封，
 * 无信封可回落（传空集合），状态帧未到达时保守判为未就绪（不用进度端点猜测在线）。
 * 暂停交易（`tradingPaused`）**不阻止**改密与出入金（契约 rest §2.9.18/§2.9.19）——暂停只拦报单，
 * 不改变账户在线判定；不可用项仍展示，`title` 承载可读原因。
 */
function accountOpsBlockedText(row: TdAccountRow, actionText: string): string {
  if (!auth.isAdmin) return READ_ONLY_HINT
  if (removePending.value) return REMOVING_HINT
  if (!row.gatewayRunning) return GATEWAY_NOT_RUNNING_HINT
  if (!isTdAccountReady(row.account_id, store.statuses, [])) {
    return `账户未就绪（未登录或离线），无法${actionText}`
  }
  return ''
}

function passwordBlockedText(row: TdAccountRow): string {
  return accountOpsBlockedText(row, '修改密码')
}

function transferBlockedText(row: TdAccountRow): string {
  return accountOpsBlockedText(row, '出入金')
}

/** 行级「更多」菜单项（界面顺序为产品选择：出入金在前、修改密码在后；契约只列菜单项，不规定顺序） */
function rowMenuItems(row: TdAccountRow): MoreMenuItem[] {
  const transferBlocked = transferBlockedText(row)
  const passwordBlocked = passwordBlockedText(row)
  return [
    {
      key: 'transfer',
      label: '出入金',
      disabled: transferBlocked !== '',
      title: transferBlocked !== ''
        ? transferBlocked
        : '办理银行账户与期货账户之间的入金/出金',
    },
    {
      key: 'change_password',
      label: '修改密码',
      disabled: passwordBlocked !== '',
      title: passwordBlocked !== ''
        ? passwordBlocked
        : '修改该账户的交易登录密码或资金密码',
    },
  ]
}

const passwordRow = ref<TdAccountRow | null>(null)
const passwordAccountName = computed<string>(() => (
  passwordRow.value === null ? '' : store.displayName(passwordRow.value.account_id)
))
const transferRow = ref<TdAccountRow | null>(null)
const transferAccountName = computed<string>(() => (
  transferRow.value === null ? '' : store.displayName(transferRow.value.account_id)
))

function onRowMenuSelect(row: TdAccountRow, key: string): void {
  if (key === 'change_password') {
    if (passwordBlockedText(row) !== '') return
    passwordRow.value = row
    return
  }
  if (key === 'transfer') {
    if (transferBlockedText(row) !== '') return
    transferRow.value = row
  }
}

function closePasswordDialog(): void {
  passwordRow.value = null
}

function closeTransferDialog(): void {
  transferRow.value = null
}
</script>

<template>
  <article class="td-card ds-card" :data-test="`td-interface-card-${tdInterface.name}`">
    <!-- 头部：显示名 + 进程名 + 进程状态 +（非 Running 时）启动进程 -->
    <div class="td-card__head">
      <div class="td-card__identity">
        <span class="td-card__name" data-test="td-interface-name">{{ tdInterface.displayName }}</span>
        <span class="td-card__process" data-test="td-interface-process">{{ tdInterface.name }}</span>
      </div>
      <div class="td-card__meta">
        <span class="td-card__state" :style="{ color: stateColor }" data-test="td-interface-state">
          进程：{{ stateText }}
        </span>
        <span class="ds-tag td-card__count" data-test="td-interface-account-count">
          账户 {{ tdInterface.accountCount }} · 启用 {{ tdInterface.enabledCount }} · 就绪 {{ tdInterface.readyCount }}
        </span>
        <button
          v-if="canWrite && !running"
          class="ds-btn ds-btn--sm ds-btn--primary"
          type="button"
          data-test="td-interface-start"
          :disabled="startPending || removePending"
          :title="startProcessTitle"
          @click="startProcess"
        >
          <span v-if="startPending" class="ds-btn__spinner"></span>
          <Icon v-else name="play-filled" :size="14" />
          {{ startPending ? '启动中' : '启动进程' }}
        </button>
      </div>
    </div>

    <!-- 自动登录/登出排程（契约 auto-login / rest §2.10）：进程级配置，
         与行情侧「自动登录」同形态，放在卡片级（不是账户行级——登出断开该网关全部会话）。 -->
    <div class="td-card__auto-login">
      <TdAutoLoginPanel :gateway="tdInterface.name" :can-write="canWrite" />
    </div>

    <!-- 体：账户表 + 卡片内添加账户 -->
    <div class="td-card__body">
      <div class="td-card__body-head">
        <span class="td-card__body-title">账户</span>
        <button
          class="ds-btn ds-btn--secondary ds-btn--sm"
          type="button"
          data-test="td-card-add-account"
          :disabled="!canAddAccount"
          :title="accountActionTitle('添加账户到该交易接口')"
          @click="openAdd"
        >
          <span v-if="addingAccount" class="ds-btn__spinner"></span>
          <Icon v-else name="Plus" :size="14" />
          添加账户
        </button>
      </div>

      <div v-if="tdInterface.accountCount === 0" class="td-card__empty" data-test="td-interface-empty">
        该交易接口下还没有账户
        <span class="td-card__empty-hint">
          点击「添加账户」创建第一个账户；账户 ID 是柜台真实账户号，全平台唯一
        </span>
      </div>

      <div v-else class="ds-table-card td-card__table-card">
        <table class="ds-table td-card__table">
          <thead>
            <tr>
              <th :style="columnWidths.columnWidthStyle(ACCOUNT_COLUMN)">
                <TableTextCell
                  :width="columnWidths.columnWidthOf(ACCOUNT_COLUMN)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ ACCOUNT_COLUMN.label }}</TableTextCell>
                <ColumnResizeHandle
                  v-if="columnWidths.isColumnResizable(ACCOUNT_COLUMN)"
                  :label="ACCOUNT_COLUMN.label"
                  :width="columnWidths.columnWidthOf(ACCOUNT_COLUMN)"
                  :min="COLUMN_WIDTH_OVERRIDE_MIN"
                  :max="COLUMN_WIDTH_OVERRIDE_MAX"
                  test-id="td-account-resize-account"
                  @start="columnWidths.startResize($event, ACCOUNT_COLUMN)"
                  @nudge="columnWidths.nudgeWidth($event, ACCOUNT_COLUMN)"
                  @reset="columnWidths.resetColumnWidth(ACCOUNT_COLUMN)"
                />
              </th>
              <th :style="columnWidths.columnWidthStyle(ENABLED_COLUMN)">
                <TableTextCell
                  :width="columnWidths.columnWidthOf(ENABLED_COLUMN)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ ENABLED_COLUMN.label }}</TableTextCell>
                <ColumnResizeHandle
                  v-if="columnWidths.isColumnResizable(ENABLED_COLUMN)"
                  :label="ENABLED_COLUMN.label"
                  :width="columnWidths.columnWidthOf(ENABLED_COLUMN)"
                  :min="COLUMN_WIDTH_OVERRIDE_MIN"
                  :max="COLUMN_WIDTH_OVERRIDE_MAX"
                  test-id="td-account-resize-enabled"
                  @start="columnWidths.startResize($event, ENABLED_COLUMN)"
                  @nudge="columnWidths.nudgeWidth($event, ENABLED_COLUMN)"
                  @reset="columnWidths.resetColumnWidth(ENABLED_COLUMN)"
                />
              </th>
              <th class="td-card__col-status" :style="columnWidths.columnWidthStyle(STATUS_COLUMN)">
                <TableTextCell
                  :width="columnWidths.columnWidthOf(STATUS_COLUMN)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ STATUS_COLUMN.label }}</TableTextCell>
                <ColumnResizeHandle
                  v-if="columnWidths.isColumnResizable(STATUS_COLUMN)"
                  :label="STATUS_COLUMN.label"
                  :width="columnWidths.columnWidthOf(STATUS_COLUMN)"
                  :min="COLUMN_WIDTH_OVERRIDE_MIN"
                  :max="COLUMN_WIDTH_OVERRIDE_MAX"
                  test-id="td-account-resize-status"
                  @start="columnWidths.startResize($event, STATUS_COLUMN)"
                  @nudge="columnWidths.nudgeWidth($event, STATUS_COLUMN)"
                  @reset="columnWidths.resetColumnWidth(STATUS_COLUMN)"
                />
              </th>
              <th
                class="td-card__num td-card__col-day"
                :style="columnWidths.columnWidthStyle(DAY_COLUMN)"
              >
                <TableTextCell
                  :width="columnWidths.columnWidthOf(DAY_COLUMN)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ DAY_COLUMN.label }}</TableTextCell>
                <ColumnResizeHandle
                  v-if="columnWidths.isColumnResizable(DAY_COLUMN)"
                  :label="DAY_COLUMN.label"
                  :width="columnWidths.columnWidthOf(DAY_COLUMN)"
                  :min="COLUMN_WIDTH_OVERRIDE_MIN"
                  :max="COLUMN_WIDTH_OVERRIDE_MAX"
                  test-id="td-account-resize-day"
                  @start="columnWidths.startResize($event, DAY_COLUMN)"
                  @nudge="columnWidths.nudgeWidth($event, DAY_COLUMN)"
                  @reset="columnWidths.resetColumnWidth(DAY_COLUMN)"
                />
              </th>
              <th
                class="td-card__num td-card__col-time"
                :style="columnWidths.columnWidthStyle(TIME_COLUMN)"
              >
                <TableTextCell
                  :width="columnWidths.columnWidthOf(TIME_COLUMN)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ TIME_COLUMN.label }}</TableTextCell>
                <ColumnResizeHandle
                  v-if="columnWidths.isColumnResizable(TIME_COLUMN)"
                  :label="TIME_COLUMN.label"
                  :width="columnWidths.columnWidthOf(TIME_COLUMN)"
                  :min="COLUMN_WIDTH_OVERRIDE_MIN"
                  :max="COLUMN_WIDTH_OVERRIDE_MAX"
                  test-id="td-account-resize-time"
                  @start="columnWidths.startResize($event, TIME_COLUMN)"
                  @nudge="columnWidths.nudgeWidth($event, TIME_COLUMN)"
                  @reset="columnWidths.resetColumnWidth(TIME_COLUMN)"
                />
              </th>
              <th
                class="td-card__col-actions"
                :style="columnWidths.columnWidthStyle(ACTIONS_COLUMN)"
              >操作</th>
            </tr>
          </thead>
          <tbody>
            <tr
              v-for="row in tdInterface.accounts"
              :key="row.account_id"
              :ref="(el) => setAccountRowEl(row.account_id, el)"
              :class="{
                'td-card__row--disabled': !row.enabled,
                'td-card__row--flash': flashingAccountId === row.account_id,
              }"
              :data-test="`td-account-row-${row.account_id}`"
            >
              <td
                :style="columnWidths.columnWidthStyle(ACCOUNT_COLUMN)"
                :title="columnWidths.cellTitle(accountCellText(row), ACCOUNT_COLUMN)"
              >
                <TableTextCell
                  :width="columnWidths.columnWidthOf(ACCOUNT_COLUMN)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >
                  <div class="td-card__account-cell">
                    <div class="td-card__account-names">
                      <!-- 主显展示名（空名回落 id，ADR 0056 决策 3/9）；名字与 id 不同时 id 作副行小字保留可查 -->
                      <span class="td-card__account-name" data-test="td-account-name">{{ store.displayName(row.account_id) }}</span>
                      <span
                        v-if="store.displayName(row.account_id) !== row.account_id"
                        class="td-card__account-id"
                        data-test="td-account-id"
                      >{{ row.account_id }}</span>
                    </div>
                    <span v-if="row.riskControlEnabled" class="ds-tag td-card__badge">风控</span>
                    <!-- 暂停交易（#586 / 合规 5.5.1）：必须在账户行上可见——「这个账户为什么下不
                         进单」的唯一答案在这里。文案用「暂停交易」而不是「已停用」：会话仍在线、
                         撤单仍可用，说成停用会让用户以为要重新登录。 -->
                    <span
                      v-if="row.tradingPaused"
                      class="ds-tag td-card__badge td-card__badge--muted"
                      data-test="td-account-paused"
                      title="暂停交易：新报单被本地拒绝；撤单不受影响"
                    >暂停交易</span>
                  </div>
                </TableTextCell>
              </td>
              <td
                :style="columnWidths.columnWidthStyle(ENABLED_COLUMN)"
                :title="columnWidths.cellTitle(enabledCellText(row), ENABLED_COLUMN)"
              >
                <span class="ds-tag" :class="row.enabled ? '' : 'td-card__badge--muted'" data-test="td-account-enabled">
                  {{ row.enabled ? '已启用' : '已禁用' }}
                </span>
              </td>
              <td
                class="td-card__col-status"
                :style="columnWidths.columnWidthStyle(STATUS_COLUMN)"
                :title="columnWidths.cellTitle(statusCellText(row), STATUS_COLUMN)"
              >
                <TableTextCell
                  :width="columnWidths.columnWidthOf(STATUS_COLUMN)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >
                  <div class="td-card__status" :title="statusTitle(row)" data-test="td-account-status">
                    <StatusIndicator
                      v-bind="tdAccountStatusView(row)"
                      :mini="true"
                      loading-text="登录中"
                      done-text="已登录"
                      data-test="td-account-state"
                    />
                  </div>
                  <!-- 失败态：保留阶段文案作为次级信息（#509 2a）——徽章只说「失败」，
                       具体停在哪一段（认证失败/结算单确认失败…）由这一行回答 -->
                  <div
                    v-if="statusMetaText(row)"
                    class="td-card__account-meta"
                    data-test="td-account-status-desc"
                  >{{ statusMetaText(row) }}</div>
                  <!-- 契约 td-status §2.5 前端义务③：持久展示上次登录链失败的原因 + 时间。
                       失败停在失败态后 state/progress 都不会再变，这一行是用户事后回看的唯一入口；
                       原因空时按 code 映射中文，绝不展示 snake_case 机器码。 -->
                  <div
                    v-if="row.lastError"
                    class="td-card__account-meta td-card__account-meta--warn"
                    :title="lastErrorTitle(row.lastError)"
                    :data-test="`td-last-error-${row.account_id}`"
                  >{{ lastErrorText(row.lastError) }}</div>
                  <!-- #790：本会话「结算单未确认」降级标记（契约 td-status §2.1/§2.4）——两次
                       结算确认尝试均无响应后继续登录链。与「上次失败」独立成行：前者是当前会话
                       的降级（会话仍在运行、下单可能被拒），后者是历史失败原因，两者可同时存在。 -->
                  <div
                    v-if="row.settlementUnconfirmed"
                    class="td-card__account-meta td-card__account-meta--warn"
                    title="本次登录未收到柜台结算单确认响应，下单可能被拒；下一次登录会重新确认"
                    :data-test="`td-settlement-unconfirmed-${row.account_id}`"
                  >结算单未确认</div>
                </TableTextCell>
              </td>
              <td
                class="td-card__mono td-card__num td-card__col-day"
                :style="columnWidths.columnWidthStyle(DAY_COLUMN)"
                :title="columnWidths.cellTitle(tradingDayText(row), DAY_COLUMN)"
              >
                <TableTextCell
                  :width="columnWidths.columnWidthOf(DAY_COLUMN)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ tradingDayText(row) }}</TableTextCell>
              </td>
              <td
                class="td-card__mono td-card__num td-card__col-time"
                :style="columnWidths.columnWidthStyle(TIME_COLUMN)"
                :title="columnWidths.cellTitle(loginTimeText(row), TIME_COLUMN)"
              >
                <TableTextCell
                  :width="columnWidths.columnWidthOf(TIME_COLUMN)"
                  :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                >{{ loginTimeText(row) }}</TableTextCell>
              </td>
              <td
                class="td-card__col-actions"
                :style="columnWidths.columnWidthStyle(ACTIONS_COLUMN)"
              >
                <div class="td-card__row-actions">
                  <!-- 会话控制（ADR 0051 决策 2：双按钮固定位置、始终渲染只切 disabled）：
                       登录仅在完全未登录可用，登出在任意非未登录态可用（含强制中断）。
                       #509：从状态列收进「操作」列——操作紧挨它影响的账户行，与配置三键同行右对齐 -->
                  <button
                    class="ds-btn ds-btn--sm ds-btn--primary"
                    type="button"
                    :disabled="store.sessionPending(row.account_id, 'login') || !canLoginRow(row)"
                    :title="loginDisabledTitle(row)"
                    :aria-label="`登录账户 ${store.displayName(row.account_id)}`"
                    :data-test="`td-login-${row.account_id}`"
                    @click="loginSession(row)"
                  >
                    <span v-if="store.sessionPending(row.account_id, 'login')" class="ds-btn__spinner"></span>
                    {{ store.sessionPending(row.account_id, 'login') ? '登录中' : '登录' }}
                  </button>
                  <button
                    class="ds-btn ds-btn--sm ds-btn--danger-subtle"
                    type="button"
                    :disabled="store.sessionPending(row.account_id, 'logout') || !canLogoutRow(row)"
                    :title="logoutDisabledTitle(row)"
                    :aria-label="`登出账户 ${store.displayName(row.account_id)}`"
                    :data-test="`td-logout-${row.account_id}`"
                    @click="logoutSession(row)"
                  >
                    <span v-if="store.sessionPending(row.account_id, 'logout')" class="ds-btn__spinner"></span>
                    {{ store.sessionPending(row.account_id, 'logout') ? '登出中' : '登出' }}
                  </button>
                  <!-- 会话动作与配置动作两组之间：1px 竖分隔（不超过 16px，与行内按钮等高内缩） -->
                  <span class="td-card__actions-divider" aria-hidden="true"></span>
                  <button
                    class="ds-btn ds-btn--tertiary ds-btn--icon ds-btn--sm"
                    type="button"
                    :disabled="accountWriteBlockedText !== '' || store.accountPending(row.account_id)"
                    :title="accountActionTitle(`编辑账户 ${store.displayName(row.account_id)}`)"
                    :aria-label="`编辑账户 ${store.displayName(row.account_id)}`"
                    :data-test="`td-edit-${row.account_id}`"
                    @click="openEdit(row)"
                  >
                    <Icon name="edit" :size="14" />
                  </button>
                  <button
                    class="ds-btn ds-btn--tertiary ds-btn--icon ds-btn--sm"
                    type="button"
                    :disabled="accountWriteBlockedText !== '' || store.accountPending(row.account_id)"
                    :title="accountActionTitle(row.enabled
                      ? `禁用账户 ${store.displayName(row.account_id)}（已有会话不会被强制断开）`
                      : `启用账户 ${store.displayName(row.account_id)}`)"
                    :aria-label="`${row.enabled ? '禁用' : '启用'}账户 ${store.displayName(row.account_id)}`"
                    :data-test="`td-toggle-${row.account_id}`"
                    @click="toggleEnabled(row)"
                  >
                    <span v-if="store.isOpPending(row.gateway, row.account_id, 'toggle_enabled')" class="ds-btn__spinner"></span>
                    <!-- 静态 name 而非 :name 三元：图标名测试只静态扫描字面量，
                         动态 name 必须登记登记表（本卡不值得为两个固定图标引入登记项） -->
                    <Icon v-else-if="row.enabled" name="pause" :size="14" />
                    <Icon v-else name="play-filled" :size="14" />
                  </button>
                  <!-- 暂停 / 恢复交易（合规 5.5.1 / #586）：与上面的启停**是两个不同开关**——
                       启停拦连接、暂停拦报单。用文字按钮而非图标：这是应急处置入口，
                       验收方要能一眼认出并截图（ADR 0070 决策 1 的「可截图举证」）。 -->
                  <button
                    class="ds-btn ds-btn--sm"
                    :class="row.tradingPaused ? 'ds-btn--danger-subtle' : 'ds-btn--tertiary'"
                    type="button"
                    :disabled="accountWriteBlockedText !== '' || store.accountPending(row.account_id)"
                    :title="row.tradingPaused
                      ? `恢复交易 ${store.displayName(row.account_id)}（当前新报单被本地拒绝）`
                      : `暂停交易 ${store.displayName(row.account_id)}（只拦新报单，撤单不受影响）`"
                    :data-test="`td-toggle-paused-${row.account_id}`"
                    @click="togglePaused(row)"
                  >
                    <span v-if="store.isOpPending(row.gateway, row.account_id, 'toggle_paused')" class="ds-btn__spinner"></span>
                    {{ row.tradingPaused ? '恢复交易' : '暂停交易' }}
                  </button>
                  <button
                    class="ds-btn ds-btn--tertiary ds-btn--icon ds-btn--sm ds-btn--danger-icon"
                    type="button"
                    :disabled="accountWriteBlockedText !== '' || store.accountPending(row.account_id)"
                    :title="accountActionTitle(`删除账户 ${store.displayName(row.account_id)}`)"
                    :aria-label="`删除账户 ${store.displayName(row.account_id)}`"
                    :data-test="`td-remove-${row.account_id}`"
                    @click="openRemove(row)"
                  >
                    <Icon name="Delete" :size="14" />
                  </button>
                  <!-- 共享「更多」菜单（#931/#932）：仅 admin + 目标网关 Running + 账户 Ready 可用；
                       暂停交易不阻止改密与出入金。不可用项仍展示并给出原因（title）。 -->
                  <MoreMenu
                    :items="rowMenuItems(row)"
                    :aria-label="`更多操作：${store.displayName(row.account_id)}`"
                    :menu-aria-label="`账户 ${store.displayName(row.account_id)} 的更多操作`"
                    :trigger-test-id="`td-more-${row.account_id}`"
                    @select="(key) => onRowMenuSelect(row, key)"
                  />
                </div>
              </td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>

    <!-- 底部：删除交易接口（整行 danger）。有账户时**不禁用**——按钮保持可点，点击开说明弹窗；
         非管理员整块不渲染（契约 rest §4 前端义务：删除接口仅 admin），故只剩「提交中」是真禁用。 -->
    <div v-if="canWrite" class="td-card__foot">
      <button
        class="ds-btn ds-btn--danger-subtle td-card__remove-interface"
        type="button"
        data-test="td-interface-remove"
        :disabled="removePending"
        :title="removeInterfaceTitle"
        @click="openRemoveInterface"
      >
        <span v-if="removePending" class="ds-btn__spinner"></span>
        <Icon v-else name="Delete" :size="14" />
        {{ removePending ? '移除中…' : '删除交易接口' }}
      </button>
    </div>

    <!-- 添加 / 编辑账户（gateway 由本卡片固定传入；无网关下拉，ADR 0053） -->
    <TdAccountFormModal
      :open="formOpen"
      :editing="editingRow"
      :editing-account-name="editingAccountName"
      :gateway="tdInterface.name"
      :submitting="formSubmitting"
      :error-text="formError"
      @close="closeForm"
      @submit="submitForm"
    />

    <!-- 删除账户二次确认：写清影响范围（不删交易数据 + 有会话会被销毁并推 Offline） -->
    <Modal :open="removingRow !== null" title="删除交易账户" @close="closeRemove">
      <div v-if="removingRow" class="td-card__confirm">
        <p class="td-card__confirm-line" data-test="td-remove-confirm-text">
          确认删除账户 <strong>{{ store.displayName(removingRow.account_id) }}</strong>（账户 ID {{ removingRow.account_id }} · 交易接口 {{ tdInterface.name }}）？
        </p>
        <ul class="td-card__confirm-list">
          <li>配置将从该交易接口的配置文件中移除，账户随即停止参与交易与查询。</li>
          <li>若该账户当前有活跃会话，会话会被销毁并推送离线状态。</li>
          <li><strong>已存在的交易数据不会被删除</strong>（委托/成交/持仓/资金仍可按锚点日查询）。</li>
        </ul>
      </div>
      <template #footer>
        <button class="ds-btn ds-btn--secondary" type="button" :disabled="removeSubmitting" @click="closeRemove">取消</button>
        <button
          class="ds-btn ds-btn--danger"
          type="button"
          data-test="td-remove-confirm"
          :disabled="removeSubmitting"
          @click="confirmRemove"
        >
          <span v-if="removeSubmitting" class="ds-btn__spinner"></span>
          {{ removeSubmitting ? '删除中…' : '确认删除' }}
        </button>
      </template>
    </Modal>

    <!-- 删除交易接口二次确认：停止进程 + 从启动配置移除 + 不可撤销（ADR 0053） -->
    <Modal :open="removeInterfaceOpen" title="删除交易接口" @close="closeRemoveInterface">
      <div class="td-card__confirm">
        <p class="td-card__confirm-line" data-test="td-interface-remove-confirm-text">
          确认删除交易接口 <strong>{{ tdInterface.displayName }}</strong>（进程 {{ tdInterface.name }}）？
        </p>
        <ul class="td-card__confirm-list">
          <li>该交易接口进程会被<strong>停止</strong>。</li>
          <li>该条目会从 master 的<strong>启动配置中移除</strong>，重启后不再拉起。</li>
          <li><strong>不可撤销</strong>；如需恢复只能重新添加交易接口。</li>
          <li>该接口下必须已无账户（仍有账户时删除会被服务端拒绝）。</li>
        </ul>
        <div v-if="removeInterfaceError" class="ds-alert ds-alert--danger" role="alert" data-test="td-interface-remove-error">
          <span class="ds-alert__icon"><Icon name="Error" :size="16" /></span>
          <span>{{ removeInterfaceError }}</span>
        </div>
      </div>
      <template #footer>
        <button class="ds-btn ds-btn--secondary" type="button" :disabled="removeInterfaceSubmitting" @click="closeRemoveInterface">取消</button>
        <button
          class="ds-btn ds-btn--danger"
          type="button"
          data-test="td-interface-remove-confirm"
          :disabled="removeInterfaceSubmitting"
          @click="confirmRemoveInterface"
        >
          <span v-if="removeInterfaceSubmitting" class="ds-btn__spinner"></span>
          {{ removeInterfaceSubmitting ? '删除中…' : '确认删除' }}
        </button>
      </template>
    </Modal>

    <!-- 说明弹窗（#849）：接口下仍有账户时写清原因与解决路径——是**说明**不是确认框，
         底部只有关闭动作，绝不出现「确认删除」这类会误导的按钮。
         手机（<768）以底部面板呈现：见 style 的 :global(.td-card__blocked-modal) 规则
         （Modal 已 Teleport 到 body，父组件 scoped 选择器命中不到遮罩/对话框，#1119）。 -->
    <Modal
      :open="removeBlockedOpen"
      class="td-card__blocked-modal"
      :title="removeBlockedTitle"
      @close="closeRemoveBlocked"
    >
      <div class="td-card__confirm" data-test="td-interface-remove-blocked">
        <p class="td-card__confirm-line">
          <template v-if="removeBlockedAccounts.length > 0">
            交易接口 <strong>{{ tdInterface.displayName }}</strong> 下仍有账户，需先删除这些账户才能移除接口。
          </template>
          <template v-else>
            服务端判定交易接口 <strong>{{ tdInterface.displayName }}</strong> 下仍有账户，需先删除这些账户才能移除接口；
            当前页面尚未同步到这些账户，请先刷新账户列表（或等待状态推送）后再移除接口。
          </template>
        </p>
        <ul v-if="removeBlockedAccounts.length > 0" class="td-card__blocked-list">
          <li
            v-for="account in removeBlockedAccounts"
            :key="account.accountId"
            class="td-card__blocked-item"
          >
            <span class="td-card__blocked-name">{{ account.displayName }}</span>
            <span class="td-card__blocked-id">{{ account.accountId }}</span>
            <button
              class="ds-btn ds-btn--tertiary ds-btn--sm"
              type="button"
              :data-test="`td-remove-blocked-goto-${account.accountId}`"
              :aria-label="`定位到账户 ${account.displayName}（${account.accountId}）`"
              @click="jumpToAccount(account.accountId)"
            >
              定位
            </button>
          </li>
        </ul>
        <p class="td-card__confirm-hint">
          删除账户后回到本卡片底部，再点「删除交易接口」。
        </p>
      </div>
      <template #footer>
        <button
          class="ds-btn ds-btn--secondary"
          type="button"
          data-test="td-interface-remove-blocked-close"
          @click="closeRemoveBlocked"
        >
          关闭
        </button>
      </template>
    </Modal>

    <!-- 修改交易账户密码弹窗（#931）：入口 = 行操作列「更多」→「修改密码」 -->
    <TdAccountPasswordDialog
      :open="passwordRow !== null"
      :account-id="passwordRow?.account_id ?? ''"
      :account-name="passwordAccountName"
      @close="closePasswordDialog"
    />

    <!-- 交易账户出入金弹窗（#932）：入口 = 行操作列「更多」→「出入金」 -->
    <TdAccountTransferDialog
      :open="transferRow !== null"
      :account-id="transferRow?.account_id ?? ''"
      :account-name="transferAccountName"
      @close="closeTransferDialog"
    />
  </article>
</template>

<style scoped>
.td-card {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
  margin-bottom: var(--spacer-12);
  min-width: 0;
}

.td-card__head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-12);
  flex-wrap: wrap;
}

/* 自动登录/登出排程区块：卡片级配置，紧贴头部之下、账户表之上。
   用上分隔线把它与账户表分开——两者层级不同（进程级配置 vs 账户列表）。 */
.td-card__auto-login {
  padding: var(--spacer-8) 0;
  margin-bottom: var(--spacer-8);
  border-bottom: 1px solid var(--border-neutral-l1);
}

.td-card__identity {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-2);
  min-width: 0;
}

.td-card__name {
  font-size: var(--heading-sm-font-size);
  line-height: var(--heading-sm-line-height);
  font-weight: var(--heading-sm-font-weight);
  color: var(--text-default);
}

.td-card__process {
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
  font-variant-numeric: tabular-nums;
}

.td-card__meta {
  display: flex;
  align-items: center;
  gap: var(--spacer-12);
  flex-wrap: wrap;
}

/* 状态列（#509）：StatusIndicator 单独一行，次级文案（阶段 / 上次失败）排在它下面 */
.td-card__status {
  display: inline-flex;
  align-items: center;
}

/* 卡片头的进程状态文案（色由状态推导内联注入；状态列不再用它，见 #509） */
.td-card__state {
  font-size: var(--body-sm-font-size);
  color: var(--text-secondary);
}

.td-card__count {
  font-variant-numeric: tabular-nums;
}

.td-card__body {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
  min-width: 0;
}

.td-card__body-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
}

.td-card__body-title {
  font-size: var(--body-sm-font-size);
  font-weight: var(--font-weight-medium);
  color: var(--text-secondary);
}

.td-card__table-card {
  min-width: 0;
}

/* #1179：原生 .ds-table 默认 width:100%; min-width:720px 会拉伸列宽 / 撑破卡片，
   按列宽内容收缩（压过 .ds-table）并给表头手柄提供绝对定位锚点。 */
.td-card__table {
  width: max-content;
  min-width: 0;
}

.td-card__table th {
  position: relative;
}

.td-card__col-actions {
  text-align: right;
}

/* 状态 / 数值列的最小宽（#509 2c）：进度条 + 文案、YYYY-MM-DD 与 HH:MM:SS 都不逐字换行。
   #1179 起由列元数据 `minWidth` 承担（同一事实不留两处），模板 class 保留为样式钩子。 */

/* 数值型列右对齐（DESIGN.md「表格」：数字列右对齐 + 等宽数字，与表头一致） */
.td-card__num {
  text-align: right;
}

.td-card__row--disabled {
  opacity: 0.62;
}

/* 说明弹窗跳转的目标行：短暂高亮（1.6s 后由脚本清除），让用户在长表里一眼定位 */
.td-card__row--flash > td {
  background: var(--status-warning-surface-l1);
  transition: background 0.2s ease;
}

.td-card__account-cell {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  min-width: 0;
}

/* 展示名主行 + 账户 ID 副行（ADR 0056 决策 9：主显 name，id 保留可查） */
.td-card__account-names {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-2);
  min-width: 0;
}

.td-card__account-name {
  font-weight: var(--font-weight-medium);
  color: var(--text-default);
}

.td-card__account-id {
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
  font-variant-numeric: tabular-nums;
}

/* #1179：账户名称 / ID 在窄列宽下省略（title 由 td 的 cellTitle 在截断时给出全文） */
.td-card__account-name,
.td-card__account-id {
  max-width: 100%;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.td-card__badge {
  font-size: var(--body-xs-font-size);
}

.td-card__badge--muted {
  color: var(--text-tertiary);
}

.td-card__account-meta {
  max-width: 100%;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

/* 上次失败（契约 td-status §2.5）：持久告警色，与「阶段文案」这类中性元信息区分开 */
.td-card__account-meta--warn {
  color: var(--status-warning-default);
}

.td-card__mono {
  font-variant-numeric: tabular-nums;
  white-space: nowrap;
}

.td-card__row-actions {
  display: flex;
  align-items: center;
  gap: var(--spacer-4);
  justify-content: flex-end;
}

/* 会话动作（文字按钮）与配置动作（图标按钮）之间的 1px 分隔（#509 2b）：
   高度不超过 16px，沿按钮行垂直居中，两侧留 2px */
.td-card__actions-divider {
  flex: none;
  align-self: center;
  width: 1px;
  height: 16px;
  margin: 0 var(--spacer-2);
  background: var(--border-neutral-l1);
}

.td-card__empty {
  display: flex;
  flex-direction: column;
  align-items: center;
  gap: var(--spacer-4);
  padding: var(--spacer-20) var(--spacer-16);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
}

.td-card__empty-hint {
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

.td-card__foot {
  display: flex;
  justify-content: stretch;
}

.td-card__remove-interface {
  width: 100%;
  justify-content: center;
}

.td-card__confirm {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
}

.td-card__confirm-line {
  margin: 0;
  font-size: var(--body-base-font-size);
  line-height: var(--body-base-line-height);
  color: var(--text-default);
}

.td-card__confirm-list {
  margin: 0;
  padding-left: var(--spacer-20);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-secondary);
}

/* 说明弹窗里的账户清单：名称 + ID + 每行的「定位」动作（账户就在同页，跳过去不丢上下文） */
.td-card__blocked-list {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  margin: 0;
  padding: 0;
  list-style: none;
}

.td-card__blocked-item {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: var(--spacer-6) var(--spacer-8);
  background: var(--bg-base-default);
  border-radius: var(--radius-8);
}

.td-card__blocked-name {
  color: var(--text-default);
  font-weight: var(--font-weight-medium);
}

/* ID 可能很长：截断而不换行，完整值仍在「定位」按钮的 aria-label 与账户表里 */
.td-card__blocked-id {
  flex: 1;
  min-width: 0;
  overflow: hidden;
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  font-variant-numeric: tabular-nums;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.td-card__confirm-hint {
  margin: 0;
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-tertiary);
}

@media (max-width: 767.98px) {
  .td-card__head {
    align-items: flex-start;
    flex-direction: column;
  }

  .td-card__empty {
    padding: var(--spacer-16) var(--spacer-12);
  }

  /* #849：说明弹窗在手机上以底部面板呈现（信息不依赖悬停）。
     #1119：Modal 统一 Teleport 到 body 后 overlay 不在本组件 DOM 子树、拿不到父组件
     scoped id，`:deep(.ds-dialog)` 这类规则会静默失效——改用唯一 class
     `.td-card__blocked-modal` 的 :global(...) 命中（class 由 Modal 的 $attrs 透传到 overlay）。 */
  :global(.td-card__blocked-modal) {
    align-items: flex-end;
    padding: 0;
  }

  :global(.td-card__blocked-modal .ds-dialog) {
    max-width: 100%;
    max-height: 88vh;
    border-bottom-right-radius: var(--radius-0);
    border-bottom-left-radius: var(--radius-0);
  }

  /* 面板贴到屏幕下缘：底部动作条留出 iOS 安全区（与 #852 向导底栏同口径） */
  :global(.td-card__blocked-modal .ds-dialog__foot) {
    padding-bottom: calc(var(--spacer-12) + env(safe-area-inset-bottom, 0px));
  }
}
</style>
