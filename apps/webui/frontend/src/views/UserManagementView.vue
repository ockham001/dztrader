<script setup lang="ts">
import { ref, computed, watch, onMounted, onUnmounted } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import Modal from '@/components/shared/Modal.vue'
import Dropdown from '@/components/shared/Dropdown.vue'
import SyncSwitch from '@/components/shared/SyncSwitch.vue'
import SyncSelect from '@/components/shared/SyncSelect.vue'
import ColumnResizeHandle from '@/components/shared/ColumnResizeHandle.vue'
import TableTextCell from '@/components/shared/TableTextCell.vue'
import { sourceTypeText, sourceTypeClass } from '@/composables/useSourceType'
import { useFieldId } from '@/composables/useFieldId'
import { LOGIN_ERROR_TEXT, type LoginErrorCode } from '@/composables/loginErrors'
import {
  COLUMN_WIDTH_OVERRIDE_MAX,
  COLUMN_WIDTH_OVERRIDE_MIN,
  NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
  NATIVE_TABLE_HEADER_FONT,
  columnTextTruncated,
} from '@/composables/columnWidthEngine'
import { useNativeTableColumnWidths } from '@/composables/useNativeTableColumnWidths'
import type { NativeTableColumn } from '@/composables/useNativeTableColumnWidths'
import { useUserManagementStore, getAccessModeDescription } from '@/stores/userManagement'
import { useToastStore } from '@/stores/toast'
import type { DropdownItem } from '@/components/shared/Dropdown.vue'
import type { SelectItem } from '@/components/shared/SyncSelect.vue'
import type { IpEntryView, UserView } from '@/stores/userManagement'
import type { LoginHistoryEntry } from '@/types/api'
import {
  isPasswordAcceptable,
  MIN_PASSWORD_LENGTH,
  PASSWORD_LENGTH_TEXT,
} from '@/composables/passwordPolicy'

const store = useUserManagementStore()

// label↔控件配对（#233）：id 按组件实例前缀生成，避免同页多实例撞 id
const fieldId = useFieldId()

// 登录历史无限滚动：IntersectionObserver 监听哨兵元素进入视口时加载下一页
const loginHistorySentinel = ref<HTMLElement | null>(null)
let loginHistoryObserver: IntersectionObserver | null = null

function setupLoginHistoryObserver(): void {
  if (loginHistoryObserver) loginHistoryObserver.disconnect()
  loginHistoryObserver = new IntersectionObserver(
    (entries) => {
      if (entries[0]?.isIntersecting && store.loginHistoryHasMore && !store.loginHistoryLoadingMore) {
        store.loadMoreLoginHistory()
      }
    },
    { rootMargin: '100px' },
  )
  if (loginHistorySentinel.value) {
    loginHistoryObserver.observe(loginHistorySentinel.value)
  }
}

// Filters
const searchQuery = ref('')
const roleFilter = ref<string>('')
const statusFilter = ref<string>('')

const roleItems: DropdownItem[] = [
  { value: '', label: '全部角色' },
  { value: 'admin', label: '管理员' },
  { value: 'user', label: '普通用户' },
]

const statusItems: DropdownItem[] = [
  { value: '', label: '全部状态' },
  { value: 'online', label: '在线' },
  { value: 'offline', label: '离线' },
  { value: 'disabled', label: '已禁用' },
  { value: 'locked', label: '已锁定' },
]

const filteredUsers = computed<UserView[]>(() => {
  return store.users.filter(u => {
    if (searchQuery.value) {
      const q = searchQuery.value.toLowerCase()
      const match = u.username.toLowerCase().includes(q) ||
        u.display_name.toLowerCase().includes(q) ||
        (u.email ?? '').toLowerCase().includes(q)
      if (!match) return false
    }
    if (roleFilter.value && u.role !== roleFilter.value) return false
    if (statusFilter.value && u.status !== statusFilter.value) return false
    return true
  })
})

// Blacklist/whitelist tab
const bwTab = ref<'black' | 'white'>('black')

const accessModeItems: SelectItem[] = [
  { value: 'auto', label: '自适应防护' },
  { value: 'whitelist', label: '白名单模式' },
  { value: 'blacklist', label: '黑名单模式' },
]

// Parse user_agent into human-readable device info
function parseDevice(userAgent?: string): string {
  if (!userAgent) return '--'
  const ua = userAgent
  let browser = 'Unknown'
  let os = 'Unknown'

  // Browser detection
  if (ua.includes('Edg/')) browser = 'Edge'
  else if (ua.includes('Chrome/')) browser = 'Chrome'
  else if (ua.includes('Firefox/')) browser = 'Firefox'
  else if (ua.includes('Safari/') && !ua.includes('Chrome')) browser = 'Safari'

  // OS detection
  if (ua.includes('Windows NT 10')) os = 'Windows 10/11'
  else if (ua.includes('Windows NT')) os = 'Windows'
  else if (ua.includes('Mac OS X')) os = 'macOS'
  else if (ua.includes('Linux')) os = 'Linux'
  else if (ua.includes('Android')) os = 'Android'
  else if (ua.includes('iPhone') || ua.includes('iPad')) os = 'iOS'

  return `${browser} / ${os}`
}

// 后端已将 UTC 转为服务器本地时间字符串（YYYY-MM-DD HH:MM:SS），前端直接显示
function toLocalTime(s: string): string {
  if (!s) return '--'
  return s
}

const newIpInput = ref('')
const newIpReason = ref('')
const addIpPending = ref(false)

async function handleAddIp(): Promise<void> {
  const ip = newIpInput.value.trim()
  if (!ip) return
  const reason = newIpReason.value.trim()
  addIpPending.value = true
  const ok = await store.addIp(bwTab.value, ip, reason)
  addIpPending.value = false
  if (ok) {
    newIpInput.value = ''
    newIpReason.value = ''
    showToast(bwTab.value === 'black' ? '已添加到黑名单' : '已添加到白名单', 'success')
  } else {
    showToast('添加失败，请检查 IP 格式或重试', 'error')
  }
}

// ===== 删除用户二次确认（#204）=====
// 后端是硬 DELETE 并踢断 WS，不可撤销，必须二次确认。
// 失败保留 Modal 让用户重试，错误经 toast 反馈（与添加/编辑用户一致）。
const removeUserModalOpen = ref(false)
const removeUserTarget = ref<UserView | null>(null)
const removeUserSubmitting = ref(false)

function openRemoveUserModal(u: UserView): void {
  if (u.removePending) return  // 删除进行中不重入
  removeUserTarget.value = u
  removeUserSubmitting.value = false
  removeUserModalOpen.value = true
}

function closeRemoveUserModal(): void {
  if (removeUserSubmitting.value) return  // 请求进行中不允许关闭: 失败时必须保留 Modal
  removeUserModalOpen.value = false
  removeUserTarget.value = null
}

async function confirmRemoveUser(): Promise<void> {
  const target = removeUserTarget.value
  if (!target || removeUserSubmitting.value) return  // 防重入
  removeUserSubmitting.value = true
  // P3 任务6：按真实结果反馈——失败保留用户与 Modal，不产生与服务端不一致的乐观删除
  const ok = await store.removeUser(target.id)
  removeUserSubmitting.value = false
  if (!ok) {
    showToast(store.error ?? '删除用户失败', 'error')
    return
  }
  store.clearError()
  closeRemoveUserModal()
  showToast('用户已删除', 'success')
}

async function handleRemoveIp(list: 'black' | 'white', id: number): Promise<void> {
  const entry = (list === 'black' ? store.blacklist : store.whitelist).find(e => e.id === id)
  if (!entry || entry.removePending) return  // 无操作（陈旧行 / 删除进行中）: 不反馈
  const ok = await store.removeIp(list, id)
  if (ok) {
    showToast('已删除', 'success')
  } else {
    showToast('删除失败，请重试', 'error')
  }
}

// Add user modal
const addUserModalOpen = ref(false)
const newUser = ref({
  username: '',
  display_name: '',
  email: '',
  password: '',
  role: 'user',
})

function openAddUserModal(): void {
  // #202：不再预填固定弱口令（旧实现预填 88888888）；口令由管理员当场输入，
  // 且必须满足最小长度（服务端强制，前端只提示）
  newUser.value = {
    username: '', display_name: '', email: '', password: '',
    role: 'user',
  }
  addUserModalOpen.value = true
}

function closeAddUserModal(): void {
  addUserModalOpen.value = false
}

async function confirmAddUser(): Promise<void> {
  if (!newUser.value.username.trim() || !newUser.value.display_name.trim() || !newUser.value.password) return
  // 契约 rest §1「密码策略」：最小长度（服务端强制，此处只避免无谓往返）
  if (!isPasswordAcceptable(newUser.value.password)) {
    showToast(PASSWORD_LENGTH_TEXT, 'error')
    return
  }
  // P3 任务6：按真实结果反馈——失败不关窗、不改本地假用户
  const ok = await store.createUser({
    username: newUser.value.username.trim(),
    display_name: newUser.value.display_name.trim(),
    email: newUser.value.email.trim(),
    password: newUser.value.password,
    role: newUser.value.role,
  })
  if (!ok) {
    showToast(store.error ?? '添加用户失败', 'error')
    return
  }
  store.clearError()
  closeAddUserModal()
  showToast('用户已添加', 'success')
}

// Edit user modal
const editUserModalOpen = ref(false)
const editUserData = ref({
  id: 0,
  username: '',
  display_name: '',
  email: '',
  role: 'user',
})

function openEditUserModal(u: UserView): void {
  editUserData.value = {
    id: u.id,
    username: u.username,
    display_name: u.display_name,
    email: u.email ?? '',
    role: u.role,
  }
  editUserModalOpen.value = true
}

function closeEditUserModal(): void {
  editUserModalOpen.value = false
}

async function confirmEditUser(): Promise<void> {
  if (!editUserData.value.display_name.trim()) return
  const ok = await store.editUser(editUserData.value.id, {
    display_name: editUserData.value.display_name.trim(),
    email: editUserData.value.email.trim(),
    role: editUserData.value.role,
  })
  closeEditUserModal()
  showToast(ok ? '已保存' : '保存失败', ok ? 'success' : 'error')
}

// Reset password modal
const resetPasswordModalOpen = ref(false)
const resetPasswordData = ref({
  id: 0,
  username: '',
  newPassword: '',
})

function openResetPasswordModal(u: UserView): void {
  resetPasswordData.value = {
    id: u.id,
    username: u.username,
    newPassword: '',
  }
  resetPasswordModalOpen.value = true
}

function closeResetPasswordModal(): void {
  resetPasswordModalOpen.value = false
}

async function confirmResetPassword(): Promise<void> {
  if (!resetPasswordData.value.newPassword) return
  if (!isPasswordAcceptable(resetPasswordData.value.newPassword)) {
    showToast(PASSWORD_LENGTH_TEXT, 'error')
    return
  }
  const ok = await store.resetPassword(resetPasswordData.value.id, resetPasswordData.value.newPassword)
  closeResetPasswordModal()
  showToast(ok ? '密码已重置' : '重置失败', ok ? 'success' : 'error')
}

// Status helpers
function statusDotClass(status: string): string {
  return `status-dot--${status}`
}

function statusText(status: string): string {
  const map: Record<string, string> = {
    online: '在线', offline: '离线', disabled: '已禁用', locked: '已锁定',
  }
  return map[status] ?? status
}

function avatarChar(name: string): string {
  return name.charAt(0)
}

// ===== 瞬时操作反馈 =====
// 走全局 toast store（与右侧 ToastContainer 同一实现）：本页原有一套居中悬浮 toast
// （局部 reactive + `.ds-toast` 全局样式），与全局 toast 形成两套并存（AGENTS 三·1），
// 且旧 `.ds-toast` 的 `position:fixed; top:44px` 会污染全局 toast 卡片的定位。
// 调用点保持不变（只换 showToast 内部实现）。
const globalToast = useToastStore()

function showToast(message: string, type: 'success' | 'error' | 'info' = 'success'): void {
  if (type === 'error') globalToast.error(message)
  else if (type === 'info') globalToast.info(message)
  else globalToast.success(message)
}

// 监听 store pending 变化（true→false 表示操作结束），触发 toast
watch(() => store.securityConfig.lockoutPending, (pending, oldPending) => {
  if (oldPending && !pending) {
    const c = store.securityConfig
    if (c.lockoutError) {
      showToast(`登录失败锁定：${c.lockoutError}`, 'error')
    } else {
      showToast(c.login_lockout_enabled ? '已启用登录失败锁定' : '已关闭登录失败锁定', 'success')
    }
  }
})
watch(() => store.securityConfig.accessModePending, (pending, oldPending) => {
  if (oldPending && !pending) {
    const c = store.securityConfig
    if (c.accessModeError) {
      showToast(`访问模式：${c.accessModeError}`, 'error')
    } else {
      showToast('访问模式已更新', 'success')
    }
  }
})

function accessModeDesc(): string {
  return getAccessModeDescription(store.securityConfig.access_mode)
}

function historyStatusTag(success: boolean): string {
  return success ? 'ds-tag ds-tag--success' : 'ds-tag ds-tag--danger'
}

function historyStatusText(success: boolean): string {
  return success ? '成功' : '失败'
}

// 登录历史失败原因：与登录页共用 LOGIN_ERROR_TEXT（契约 rest §2.1 机器码单一真相源）。
// 未知 reason 保持原样回退（登录历史可能含后端新增/历史遗留 code，保持现状不吞掉）。
// 用 hasOwnProperty 而非直接索引：reason 是 DB 自由文本，直接索引会命中原型链键。
function loginFailReason(reason?: string): string {
  if (!reason) return '未知'
  return Object.prototype.hasOwnProperty.call(LOGIN_ERROR_TEXT, reason)
    ? LOGIN_ERROR_TEXT[reason as LoginErrorCode]
    : reason
}

// ===== 原生表格列宽（#1180 / ADR 0095）=====
/**
 * 头像 + 间距在复合列测宽里的占位前缀（#1175 委托表合约列图标占位先例）：
 * 用户表 `.um-user-cell` = 24px 头像（`ds-avatar--sm`）+ 12px flex gap；登录历史头像是基础
 * `.ds-avatar` 32px（仓库未定义 `ds-avatar--xs`）+ `.um-avatar` 10px margin-right。
 * `TableTextCell` 只约束文本宽；若不把头像盒 + 间距计入测宽，默认列宽下文本会被头像挤裁，
 * 而截断判定只看文本宽 → 判成未截断、漏挂 `title`（18 / 12 字符起即再现）。用非 ASCII 字形 +
 * 空格保守覆盖 36 / 42px 占位（估算 4×13+8=60px，真实字体约 48px+），只用于测宽 / 截断判定，
 * `title` 仍返回真实文本。
 */
const AVATAR_MEASURE_PREFIX = '◉◉◉◉ '
// 用户表：操作列 = 5 个 24px 图标按钮 + 4px 间距 + 20px 内边距（固定 160，不参与自适应/拖拽）
const USER_USERNAME_COLUMN: NativeTableColumn = {
  key: 'username', label: '用户名', kind: 'text', minWidth: 200,
}
const USER_DISPLAY_NAME_COLUMN: NativeTableColumn = {
  key: 'display_name', label: '显示名称', kind: 'text',
}
// 角色列渲染「管理员 / 普通用户」`.ds-tag`（4 个汉字 + 22px 标签装饰 ≈ 70px）→ 80；
// 状态列渲染状态点 8px + gap 6px + 文案（最长「已禁用」45px）≈ 59px → 64。
// 显式 minWidth 是唯一列最小宽来源，列类型不参与宽度。
const USER_ROLE_COLUMN: NativeTableColumn = {
  key: 'role', label: '角色', kind: 'text', minWidth: 80,
}
const USER_STATUS_COLUMN: NativeTableColumn = {
  key: 'status', label: '状态', kind: 'text', minWidth: 64,
}
const USER_LAST_LOGIN_COLUMN: NativeTableColumn = {
  key: 'last_login', label: '最后登录', kind: 'date',
}
const USER_ACTIONS_COLUMN: NativeTableColumn = {
  key: 'actions', label: '操作', kind: 'text', fixedWidth: 160,
}
const USER_COLUMNS: readonly NativeTableColumn[] = [
  USER_USERNAME_COLUMN,
  USER_DISPLAY_NAME_COLUMN,
  USER_ROLE_COLUMN,
  USER_STATUS_COLUMN,
  USER_LAST_LOGIN_COLUMN,
  USER_ACTIONS_COLUMN,
]

/** 角色展示文案：测宽 / td title / 标签同源 */
function roleText(u: UserView): string {
  return u.role === 'admin' ? '管理员' : '普通用户'
}

/** 用户表列展示文本（与模板逐字一致；数组按行取最宽） */
function userCellText(u: UserView, column: NativeTableColumn): string | readonly string[] {
  switch (column.key) {
    case 'username':
      return [`${AVATAR_MEASURE_PREFIX}${u.username}`, `${AVATAR_MEASURE_PREFIX}${u.email}`]
    case 'display_name': return u.display_name
    case 'role': return roleText(u)
    case 'status': return statusText(u.status)
    case 'last_login': return u.last_login_at ?? '--'
    default: return ''
  }
}

const userColumnWidths = useNativeTableColumnWidths<NativeTableColumn, UserView>({
  pageId: 'user-management:users',
  columns: USER_COLUMNS,
  loadedRows: () => store.users,
  cellText: userCellText,
  headerFont: NATIVE_TABLE_HEADER_FONT,
  horizontalPadding: NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
})

/**
 * 用户名列 `title`：截断判定用含头像占位的测量文本（与列宽同源），命中时返回真实全文；
 * 直接用 `cellTitle` 会把占位前缀带进 title 且漏算头像占位。
 */
function userUsernameTitle(u: UserView): string | undefined {
  const truncated = columnTextTruncated(
    userCellText(u, USER_USERNAME_COLUMN),
    userColumnWidths.columnWidthOf(USER_USERNAME_COLUMN),
    { horizontalPadding: NATIVE_TABLE_CELL_HORIZONTAL_PADDING },
  )
  return truncated ? [u.username, u.email].join(' ') : undefined
}

// 黑白名单：两表列定义相同、pageId 不同、loadedRows 各自独立（v-if/v-else 互斥渲染）
/**
 * 黑白名单 IP 列实际渲染为 `<code class="um-ip-code">`（`--code-editor-font-family` = 15px 等宽），
 * 按缺省 15px sans 测宽会低估 IPv4 / IPv6 宽度并漏挂 `title`；两表统一传 15px 等宽字体测宽，
 * 备注 / 添加方式（CJK 等宽 ≈ 同字号）与添加时间（等宽字符更宽）均为保守高估。
 */
const IP_TABLE_CELL_FONT = '400 15px "JetBrains Mono", ui-monospace, "SF Mono", Menlo, Consolas, monospace'
const IP_ADDRESS_COLUMN: NativeTableColumn = { key: 'ip', label: 'IP 地址', kind: 'code' }
// 添加方式列渲染「自动 / 手动」`.ds-tag`（2 个汉字 + 22px 标签装饰 ≈ 46px）→ 64。
const IP_SOURCE_COLUMN: NativeTableColumn = {
  key: 'source', label: '添加方式', kind: 'text', minWidth: 64,
}
const IP_REASON_COLUMN: NativeTableColumn = { key: 'reason', label: '备注', kind: 'text' }
const IP_CREATED_AT_COLUMN: NativeTableColumn = {
  key: 'created_at', label: '添加时间', kind: 'date',
}
const IP_ACTIONS_COLUMN: NativeTableColumn = {
  key: 'actions', label: '操作', kind: 'text', fixedWidth: 80,
}
const IP_COLUMNS: readonly NativeTableColumn[] = [
  IP_ADDRESS_COLUMN,
  IP_SOURCE_COLUMN,
  IP_REASON_COLUMN,
  IP_CREATED_AT_COLUMN,
  IP_ACTIONS_COLUMN,
]

/** 黑名单 / 白名单列展示文本（与模板逐字一致） */
function ipCellText(entry: IpEntryView, column: NativeTableColumn): string {
  switch (column.key) {
    case 'ip': return entry.ip
    case 'source': return sourceTypeText(entry.sourceType)
    case 'reason': return entry.reason ?? '--'
    case 'created_at': return entry.created_at
    default: return ''
  }
}

const blacklistColumnWidths = useNativeTableColumnWidths<NativeTableColumn, IpEntryView>({
  pageId: 'user-management:blacklist',
  columns: IP_COLUMNS,
  loadedRows: () => store.blacklist,
  cellText: ipCellText,
  headerFont: NATIVE_TABLE_HEADER_FONT,
  cellFont: IP_TABLE_CELL_FONT,
  horizontalPadding: NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
})

const whitelistColumnWidths = useNativeTableColumnWidths<NativeTableColumn, IpEntryView>({
  pageId: 'user-management:whitelist',
  columns: IP_COLUMNS,
  loadedRows: () => store.whitelist,
  cellText: ipCellText,
  headerFont: NATIVE_TABLE_HEADER_FONT,
  cellFont: IP_TABLE_CELL_FONT,
  horizontalPadding: NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
})

// 登录历史：6 列全可调（无固定列）
const HISTORY_USER_COLUMN: NativeTableColumn = {
  key: 'user', label: '用户', kind: 'text', minWidth: 140,
}
const HISTORY_TIME_COLUMN: NativeTableColumn = { key: 'time', label: '时间', kind: 'date' }
const HISTORY_IP_COLUMN: NativeTableColumn = { key: 'ip', label: 'IP 地址', kind: 'code' }
const HISTORY_DEVICE_COLUMN: NativeTableColumn = {
  key: 'device', label: '设备 / 浏览器', kind: 'text',
}
// 状态列渲染「成功 / 失败」`.ds-tag`（2 个汉字 + 22px 标签装饰 ≈ 46px）→ 64。
const HISTORY_STATUS_COLUMN: NativeTableColumn = {
  key: 'status', label: '状态', kind: 'text', minWidth: 64,
}
const HISTORY_REASON_COLUMN: NativeTableColumn = { key: 'reason', label: '失败原因', kind: 'text' }
const HISTORY_COLUMNS: readonly NativeTableColumn[] = [
  HISTORY_USER_COLUMN,
  HISTORY_TIME_COLUMN,
  HISTORY_IP_COLUMN,
  HISTORY_DEVICE_COLUMN,
  HISTORY_STATUS_COLUMN,
  HISTORY_REASON_COLUMN,
]

/** 登录历史列展示文本（与模板逐字一致） */
function historyCellText(entry: LoginHistoryEntry, column: NativeTableColumn): string {
  switch (column.key) {
    case 'user': return `${AVATAR_MEASURE_PREFIX}${entry.username}`
    case 'time': return toLocalTime(entry.created_at)
    case 'ip': return entry.ip
    case 'device': return parseDevice(entry.user_agent)
    case 'status': return historyStatusText(entry.success)
    case 'reason': return entry.success ? '' : loginFailReason(entry.reason)
    default: return ''
  }
}

const historyColumnWidths = useNativeTableColumnWidths<NativeTableColumn, LoginHistoryEntry>({
  pageId: 'user-management:login-history',
  columns: HISTORY_COLUMNS,
  loadedRows: () => store.loginHistory,
  cellText: historyCellText,
  headerFont: NATIVE_TABLE_HEADER_FONT,
  horizontalPadding: NATIVE_TABLE_CELL_HORIZONTAL_PADDING,
})

/** 登录历史「用户」列 `title`：截断判定含头像占位（与列宽同源），命中时返回真实用户名 */
function historyUserTitle(entry: LoginHistoryEntry): string | undefined {
  const truncated = columnTextTruncated(
    historyCellText(entry, HISTORY_USER_COLUMN),
    historyColumnWidths.columnWidthOf(HISTORY_USER_COLUMN),
    { horizontalPadding: NATIVE_TABLE_CELL_HORIZONTAL_PADDING },
  )
  return truncated ? entry.username : undefined
}

// 哨兵元素随数据加载/WS刷新动态出现（v-if），watch 确保挂载时重新挂载 observer
watch(loginHistorySentinel, (el) => {
  if (el) setupLoginHistoryObserver()
})

onMounted(() => {
  store.loadAll()
})
onUnmounted(() => {
  if (loginHistoryObserver) loginHistoryObserver.disconnect()
})
</script>

<template>
  <div class="um-page">
    <div class="um-content">

      <!-- ===== 1. Page Header ===== -->
      <div class="page-header">
        <div class="um-header-stack">
          <div class="um-header-row">
            <h1 class="um-page-title">访问控制</h1>
          </div>
        </div>
      </div>

      <!-- ===== 2. Login Lockout Switch ===== -->
      <div class="ds-card">
        <div class="um-card-header">
          <div class="um-card-header__left">
            <div class="ds-card__title um-card-title">用户管理</div>
            <span class="ds-tag um-tabular-nums">共 {{ store.userCount }} 个用户</span>
          </div>
          <button class="ds-btn ds-btn--secondary" type="button" @click="openAddUserModal">
            <Icon name="Plus" :size="16" />
            添加用户
          </button>
        </div>

        <div class="um-switch-row">
          <SyncSwitch
            :model-value="store.securityConfig.login_lockout_enabled"
            :pending="store.securityConfig.lockoutPending"
            label="登录失败锁定"
            @change="(v: boolean) => store.toggleLoginLockout(v)"
          />
          <span class="um-switch-label">登录失败锁定</span>
          <span class="um-switch-state" data-test="um-lockout-state">{{ store.securityConfig.login_lockout_enabled ? '已启用' : '未启用' }}</span>
          <span class="um-switch-hint">连续登录失败 {{ store.securityConfig.max_failed_attempts }} 次后锁定账号 {{ Math.floor(store.securityConfig.lockout_duration_sec / 60) }} 分钟</span>
          <div class="um-flex-fill"></div>
        </div>

      <!-- ===== 3. Filter/Search Bar ===== -->
      <div class="filter-bar">
        <div class="ds-input um-search-input">
          <span class="icon ds-input__icon"><Icon name="Search" :size="16" /></span>
          <input v-model="searchQuery" type="text" placeholder="搜索用户名、显示名称或邮箱..." aria-label="搜索用户">
        </div>
        <Dropdown
          :items="roleItems"
          v-model="roleFilter"
          :placeholder="'全部角色'"
        />
        <Dropdown
          :items="statusItems"
          v-model="statusFilter"
          :placeholder="'全部状态'"
        />
      </div>

      <!-- ===== 4. User Table ===== -->
        <div class="ds-table-card">
          <table class="ds-table um-users-table">
            <thead>
              <tr>
                <th :style="userColumnWidths.columnWidthStyle(USER_USERNAME_COLUMN)">
                  <TableTextCell
                    :width="userColumnWidths.columnWidthOf(USER_USERNAME_COLUMN)"
                    :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                  >{{ USER_USERNAME_COLUMN.label }}</TableTextCell>
                  <ColumnResizeHandle
                    v-if="userColumnWidths.isColumnResizable(USER_USERNAME_COLUMN)"
                    :label="USER_USERNAME_COLUMN.label"
                    :width="userColumnWidths.columnWidthOf(USER_USERNAME_COLUMN)"
                    :min="COLUMN_WIDTH_OVERRIDE_MIN"
                    :max="COLUMN_WIDTH_OVERRIDE_MAX"
                    test-id="um-users-resize-username"
                    @start="userColumnWidths.startResize($event, USER_USERNAME_COLUMN)"
                    @nudge="userColumnWidths.nudgeWidth($event, USER_USERNAME_COLUMN)"
                    @reset="userColumnWidths.resetColumnWidth(USER_USERNAME_COLUMN)"
                  />
                </th>
                <th :style="userColumnWidths.columnWidthStyle(USER_DISPLAY_NAME_COLUMN)">
                  <TableTextCell
                    :width="userColumnWidths.columnWidthOf(USER_DISPLAY_NAME_COLUMN)"
                    :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                  >{{ USER_DISPLAY_NAME_COLUMN.label }}</TableTextCell>
                  <ColumnResizeHandle
                    v-if="userColumnWidths.isColumnResizable(USER_DISPLAY_NAME_COLUMN)"
                    :label="USER_DISPLAY_NAME_COLUMN.label"
                    :width="userColumnWidths.columnWidthOf(USER_DISPLAY_NAME_COLUMN)"
                    :min="COLUMN_WIDTH_OVERRIDE_MIN"
                    :max="COLUMN_WIDTH_OVERRIDE_MAX"
                    test-id="um-users-resize-display_name"
                    @start="userColumnWidths.startResize($event, USER_DISPLAY_NAME_COLUMN)"
                    @nudge="userColumnWidths.nudgeWidth($event, USER_DISPLAY_NAME_COLUMN)"
                    @reset="userColumnWidths.resetColumnWidth(USER_DISPLAY_NAME_COLUMN)"
                  />
                </th>
                <th :style="userColumnWidths.columnWidthStyle(USER_ROLE_COLUMN)">
                  <TableTextCell
                    :width="userColumnWidths.columnWidthOf(USER_ROLE_COLUMN)"
                    :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                  >{{ USER_ROLE_COLUMN.label }}</TableTextCell>
                  <ColumnResizeHandle
                    v-if="userColumnWidths.isColumnResizable(USER_ROLE_COLUMN)"
                    :label="USER_ROLE_COLUMN.label"
                    :width="userColumnWidths.columnWidthOf(USER_ROLE_COLUMN)"
                    :min="COLUMN_WIDTH_OVERRIDE_MIN"
                    :max="COLUMN_WIDTH_OVERRIDE_MAX"
                    test-id="um-users-resize-role"
                    @start="userColumnWidths.startResize($event, USER_ROLE_COLUMN)"
                    @nudge="userColumnWidths.nudgeWidth($event, USER_ROLE_COLUMN)"
                    @reset="userColumnWidths.resetColumnWidth(USER_ROLE_COLUMN)"
                  />
                </th>
                <th :style="userColumnWidths.columnWidthStyle(USER_STATUS_COLUMN)">
                  <TableTextCell
                    :width="userColumnWidths.columnWidthOf(USER_STATUS_COLUMN)"
                    :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                  >{{ USER_STATUS_COLUMN.label }}</TableTextCell>
                  <ColumnResizeHandle
                    v-if="userColumnWidths.isColumnResizable(USER_STATUS_COLUMN)"
                    :label="USER_STATUS_COLUMN.label"
                    :width="userColumnWidths.columnWidthOf(USER_STATUS_COLUMN)"
                    :min="COLUMN_WIDTH_OVERRIDE_MIN"
                    :max="COLUMN_WIDTH_OVERRIDE_MAX"
                    test-id="um-users-resize-status"
                    @start="userColumnWidths.startResize($event, USER_STATUS_COLUMN)"
                    @nudge="userColumnWidths.nudgeWidth($event, USER_STATUS_COLUMN)"
                    @reset="userColumnWidths.resetColumnWidth(USER_STATUS_COLUMN)"
                  />
                </th>
                <th :style="userColumnWidths.columnWidthStyle(USER_LAST_LOGIN_COLUMN)">
                  <TableTextCell
                    :width="userColumnWidths.columnWidthOf(USER_LAST_LOGIN_COLUMN)"
                    :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                  >{{ USER_LAST_LOGIN_COLUMN.label }}</TableTextCell>
                  <ColumnResizeHandle
                    v-if="userColumnWidths.isColumnResizable(USER_LAST_LOGIN_COLUMN)"
                    :label="USER_LAST_LOGIN_COLUMN.label"
                    :width="userColumnWidths.columnWidthOf(USER_LAST_LOGIN_COLUMN)"
                    :min="COLUMN_WIDTH_OVERRIDE_MIN"
                    :max="COLUMN_WIDTH_OVERRIDE_MAX"
                    test-id="um-users-resize-last_login"
                    @start="userColumnWidths.startResize($event, USER_LAST_LOGIN_COLUMN)"
                    @nudge="userColumnWidths.nudgeWidth($event, USER_LAST_LOGIN_COLUMN)"
                    @reset="userColumnWidths.resetColumnWidth(USER_LAST_LOGIN_COLUMN)"
                  />
                </th>
                <th class="um-align-right" :style="userColumnWidths.columnWidthStyle(USER_ACTIONS_COLUMN)">操作</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="u in filteredUsers" :key="u.id" :class="{ 'um-user-row--disabled': u.status === 'disabled' }">
                <td
                  :style="userColumnWidths.columnWidthStyle(USER_USERNAME_COLUMN)"
                  :title="userUsernameTitle(u)"
                >
                  <TableTextCell
                    :width="userColumnWidths.columnWidthOf(USER_USERNAME_COLUMN)"
                    :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                  >
                    <div class="um-user-cell">
                      <span class="ds-avatar ds-avatar--sm">{{ avatarChar(u.display_name) }}</span>
                      <div class="um-user-cell__names">
                        <div class="um-user-cell__name">{{ u.username }}</div>
                        <div class="um-user-cell__email">{{ u.email }}</div>
                      </div>
                    </div>
                  </TableTextCell>
                </td>
                <td
                  :style="userColumnWidths.columnWidthStyle(USER_DISPLAY_NAME_COLUMN)"
                  :title="userColumnWidths.cellTitle(u.display_name, USER_DISPLAY_NAME_COLUMN)"
                >
                  <TableTextCell
                    :width="userColumnWidths.columnWidthOf(USER_DISPLAY_NAME_COLUMN)"
                    :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                  >{{ u.display_name }}</TableTextCell>
                </td>
                <td
                  :style="userColumnWidths.columnWidthStyle(USER_ROLE_COLUMN)"
                  :title="userColumnWidths.cellTitle(roleText(u), USER_ROLE_COLUMN)"
                >
                  <span class="ds-tag" :class="{ 'um-tag--admin': u.role === 'admin' }">
                    {{ roleText(u) }}
                  </span>
                </td>
                <td
                  :style="userColumnWidths.columnWidthStyle(USER_STATUS_COLUMN)"
                  :title="userColumnWidths.cellTitle(statusText(u.status), USER_STATUS_COLUMN)"
                >
                  <div class="um-status-cell">
                    <span class="status-dot" :class="statusDotClass(u.status)"></span>
                    <span>{{ statusText(u.status) }}</span>
                  </div>
                </td>
                <td
                  class="um-tabular-nums"
                  :style="userColumnWidths.columnWidthStyle(USER_LAST_LOGIN_COLUMN)"
                  :title="userColumnWidths.cellTitle(u.last_login_at ?? '--', USER_LAST_LOGIN_COLUMN)"
                >
                  <TableTextCell
                    :width="userColumnWidths.columnWidthOf(USER_LAST_LOGIN_COLUMN)"
                    :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                  >{{ u.last_login_at ?? '--' }}</TableTextCell>
                </td>
                <td
                  class="ds-table__actions"
                  :style="userColumnWidths.columnWidthStyle(USER_ACTIONS_COLUMN)"
                >
                  <div class="um-actions">
                    <button class="ds-btn ds-btn--tertiary ds-btn--icon ds-btn--sm" type="button" title="编辑" aria-label="编辑" @click="openEditUserModal(u)">
                      <Icon name="edit" :size="14" />
                    </button>
                    <button class="ds-btn ds-btn--tertiary ds-btn--icon ds-btn--sm" type="button" title="重置密码" aria-label="重置密码" v-if="u.status !== 'disabled'" @click="openResetPasswordModal(u)">
                      <Icon name="lock-refresh" :size="14" />
                    </button>
                    <button
                      v-if="u.status === 'locked'"
                      class="ds-btn ds-btn--tertiary ds-btn--icon ds-btn--sm um-btn-unlock"
                      type="button"
                      title="解锁"
                      aria-label="解锁"
                      :disabled="u.actionPending"
                      @click="store.updateUserStatus(u.id, 'unlocked')"
                    >
                      <Icon name="unlock" :size="14" />
                    </button>
                    <button
                      v-if="u.status === 'disabled'"
                      class="ds-btn ds-btn--tertiary ds-btn--icon ds-btn--sm"
                      type="button"
                      title="启用"
                      aria-label="启用"
                      :disabled="u.actionPending"
                      @click="store.updateUserStatus(u.id, 'enabled')"
                    >
                      <Icon name="play-filled" :size="14" />
                    </button>
                    <button
                      v-else-if="u.role !== 'admin'"
                      class="ds-btn ds-btn--tertiary ds-btn--icon ds-btn--sm"
                      type="button"
                      title="禁用"
                      aria-label="禁用"
                      :disabled="u.actionPending"
                      @click="store.updateUserStatus(u.id, 'disabled')"
                    >
                      <Icon name="Ban" :size="14" />
                    </button>
                    <button
                      v-if="u.role !== 'admin'"
                      class="ds-btn ds-btn--tertiary ds-btn--icon ds-btn--sm ds-btn--danger-icon"
                      type="button"
                      :title="`删除用户 ${u.display_name}`"
                      :aria-label="`删除用户 ${u.display_name}`"
                      :disabled="u.removePending"
                      @click="openRemoveUserModal(u)"
                    >
                      <span v-if="u.removePending" class="ds-btn__spinner"></span>
                      <Icon v-else name="Delete" :size="14" />
                    </button>
                  </div>
                </td>
              </tr>
            </tbody>
          </table>
        </div>
        <!-- Pagination -->
        <div class="um-pagination-bar">
          <span class="um-pagination-bar__summary">共 {{ filteredUsers.length }} 条记录，第 1 / 1 页</span>
          <div class="ds-pagination">
            <button class="ds-pagination__item" type="button" disabled>&lt;</button>
            <button class="ds-pagination__item is-active" type="button">1</button>
            <button class="ds-pagination__item" type="button" disabled>&gt;</button>
          </div>
        </div>
      </div>

      <!-- ===== 5. Blacklist/Whitelist Section ===== -->
      <div class="section-gap">
        <div class="ds-card">
          <div class="um-card-header">
            <div class="ds-card__title um-card-title">黑白名单管理</div>
          </div>

          <!-- Access mode selector -->
          <div class="um-access-mode">
            <div class="um-access-mode__row">
              <div class="um-field-label">访问模式</div>
              <SyncSelect
                :items="accessModeItems"
                :model-value="store.securityConfig.access_mode"
                :pending="store.securityConfig.accessModePending"
                placeholder="自适应防护"
                @change="(v: string | number) => store.setAccessMode(v as 'auto' | 'whitelist' | 'blacklist')"
              />
              <div class="um-flex-fill"></div>
            </div>
            <div class="ds-notif ds-notif--info">
              <span class="ds-notif__icon"><Icon name="info" :size="16" /></span>
              <span class="ds-notif__body">{{ accessModeDesc() }}</span>
            </div>
          </div>

          <!-- Tabs -->
          <div class="ds-tabs um-tabs">
            <button class="ds-tab" :class="{ 'is-active': bwTab === 'black' }" type="button" @click="bwTab = 'black'">
              黑名单 <span class="ds-tag um-tag-count" :class="{ 'ds-tag--danger': true }">{{ store.blacklistCount }}</span>
            </button>
            <button class="ds-tab" :class="{ 'is-active': bwTab === 'white' }" type="button" @click="bwTab = 'white'">
              白名单 <span class="ds-tag um-tag-count">{{ store.whitelistCount }}</span>
            </button>
          </div>

          <!-- IP input + reason + add button -->
          <div class="filter-bar">
            <div class="ds-input">
              <input v-model="newIpInput" type="text" placeholder="输入 IP 地址" aria-label="IP 地址" :disabled="addIpPending" @keyup.enter="handleAddIp">
            </div>
            <div class="ds-input">
              <input v-model="newIpReason" type="text" placeholder="备注（可选）" aria-label="IP 备注" :disabled="addIpPending" @keyup.enter="handleAddIp">
            </div>
            <button class="ds-btn ds-btn--secondary ds-btn--sm um-btn-static" type="button" :disabled="addIpPending" @click="handleAddIp">
              <span v-if="addIpPending" class="ds-btn__spinner"></span>
              <Icon v-else name="Plus" :size="14" />
              {{ bwTab === 'black' ? '添加到黑名单' : '添加到白名单' }}
            </button>
          </div>

          <!-- Blacklist table -->
          <div v-if="bwTab === 'black'" class="ds-table-card">
            <table class="ds-table um-ip-table">
              <thead>
                <tr>
                  <th :style="blacklistColumnWidths.columnWidthStyle(IP_ADDRESS_COLUMN)">
                    <TableTextCell
                      :width="blacklistColumnWidths.columnWidthOf(IP_ADDRESS_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ IP_ADDRESS_COLUMN.label }}</TableTextCell>
                    <ColumnResizeHandle
                      v-if="blacklistColumnWidths.isColumnResizable(IP_ADDRESS_COLUMN)"
                      :label="IP_ADDRESS_COLUMN.label"
                      :width="blacklistColumnWidths.columnWidthOf(IP_ADDRESS_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="um-blacklist-resize-ip"
                      @start="blacklistColumnWidths.startResize($event, IP_ADDRESS_COLUMN)"
                      @nudge="blacklistColumnWidths.nudgeWidth($event, IP_ADDRESS_COLUMN)"
                      @reset="blacklistColumnWidths.resetColumnWidth(IP_ADDRESS_COLUMN)"
                    />
                  </th>
                  <th :style="blacklistColumnWidths.columnWidthStyle(IP_SOURCE_COLUMN)">
                    <TableTextCell
                      :width="blacklistColumnWidths.columnWidthOf(IP_SOURCE_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ IP_SOURCE_COLUMN.label }}</TableTextCell>
                    <ColumnResizeHandle
                      v-if="blacklistColumnWidths.isColumnResizable(IP_SOURCE_COLUMN)"
                      :label="IP_SOURCE_COLUMN.label"
                      :width="blacklistColumnWidths.columnWidthOf(IP_SOURCE_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="um-blacklist-resize-source"
                      @start="blacklistColumnWidths.startResize($event, IP_SOURCE_COLUMN)"
                      @nudge="blacklistColumnWidths.nudgeWidth($event, IP_SOURCE_COLUMN)"
                      @reset="blacklistColumnWidths.resetColumnWidth(IP_SOURCE_COLUMN)"
                    />
                  </th>
                  <th :style="blacklistColumnWidths.columnWidthStyle(IP_REASON_COLUMN)">
                    <TableTextCell
                      :width="blacklistColumnWidths.columnWidthOf(IP_REASON_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ IP_REASON_COLUMN.label }}</TableTextCell>
                    <ColumnResizeHandle
                      v-if="blacklistColumnWidths.isColumnResizable(IP_REASON_COLUMN)"
                      :label="IP_REASON_COLUMN.label"
                      :width="blacklistColumnWidths.columnWidthOf(IP_REASON_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="um-blacklist-resize-reason"
                      @start="blacklistColumnWidths.startResize($event, IP_REASON_COLUMN)"
                      @nudge="blacklistColumnWidths.nudgeWidth($event, IP_REASON_COLUMN)"
                      @reset="blacklistColumnWidths.resetColumnWidth(IP_REASON_COLUMN)"
                    />
                  </th>
                  <th :style="blacklistColumnWidths.columnWidthStyle(IP_CREATED_AT_COLUMN)">
                    <TableTextCell
                      :width="blacklistColumnWidths.columnWidthOf(IP_CREATED_AT_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ IP_CREATED_AT_COLUMN.label }}</TableTextCell>
                    <ColumnResizeHandle
                      v-if="blacklistColumnWidths.isColumnResizable(IP_CREATED_AT_COLUMN)"
                      :label="IP_CREATED_AT_COLUMN.label"
                      :width="blacklistColumnWidths.columnWidthOf(IP_CREATED_AT_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="um-blacklist-resize-created_at"
                      @start="blacklistColumnWidths.startResize($event, IP_CREATED_AT_COLUMN)"
                      @nudge="blacklistColumnWidths.nudgeWidth($event, IP_CREATED_AT_COLUMN)"
                      @reset="blacklistColumnWidths.resetColumnWidth(IP_CREATED_AT_COLUMN)"
                    />
                  </th>
                  <th class="um-align-right" :style="blacklistColumnWidths.columnWidthStyle(IP_ACTIONS_COLUMN)">操作</th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="entry in store.blacklist" :key="entry.id">
                  <td
                    :style="blacklistColumnWidths.columnWidthStyle(IP_ADDRESS_COLUMN)"
                    :title="blacklistColumnWidths.cellTitle(entry.ip, IP_ADDRESS_COLUMN)"
                  >
                    <TableTextCell
                      :width="blacklistColumnWidths.columnWidthOf(IP_ADDRESS_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    ><code class="um-ip-code">{{ entry.ip }}</code></TableTextCell>
                  </td>
                  <td
                    :style="blacklistColumnWidths.columnWidthStyle(IP_SOURCE_COLUMN)"
                    :title="blacklistColumnWidths.cellTitle(sourceTypeText(entry.sourceType), IP_SOURCE_COLUMN)"
                  >
                    <TableTextCell
                      :width="blacklistColumnWidths.columnWidthOf(IP_SOURCE_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    ><span :class="sourceTypeClass(entry.sourceType)">{{ sourceTypeText(entry.sourceType) }}</span></TableTextCell>
                  </td>
                  <td
                    class="um-text-secondary"
                    :style="blacklistColumnWidths.columnWidthStyle(IP_REASON_COLUMN)"
                    :title="blacklistColumnWidths.cellTitle(entry.reason ?? '--', IP_REASON_COLUMN)"
                  >
                    <TableTextCell
                      :width="blacklistColumnWidths.columnWidthOf(IP_REASON_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ entry.reason ?? '--' }}</TableTextCell>
                  </td>
                  <td
                    class="um-tabular-nums"
                    :style="blacklistColumnWidths.columnWidthStyle(IP_CREATED_AT_COLUMN)"
                    :title="blacklistColumnWidths.cellTitle(entry.created_at, IP_CREATED_AT_COLUMN)"
                  >
                    <TableTextCell
                      :width="blacklistColumnWidths.columnWidthOf(IP_CREATED_AT_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ entry.created_at }}</TableTextCell>
                  </td>
                  <td
                    class="ds-table__actions"
                    :style="blacklistColumnWidths.columnWidthStyle(IP_ACTIONS_COLUMN)"
                  >
                    <button class="ds-btn ds-btn--tertiary ds-btn--icon ds-btn--sm ds-btn--danger-icon" type="button"
                      :title="`删除 ${entry.ip}`" :aria-label="`从黑名单删除 ${entry.ip}`"
                      :disabled="entry.removePending" @click="handleRemoveIp('black', entry.id)">
                      <span v-if="entry.removePending" class="ds-btn__spinner"></span>
                      <Icon v-else name="Delete" :size="14" />
                    </button>
                  </td>
                </tr>
                <tr v-if="store.blacklist.length === 0">
                  <td colspan="5" class="um-empty-cell">暂无黑名单记录</td>
                </tr>
              </tbody>
            </table>
          </div>

          <!-- Whitelist table -->
          <div v-else class="ds-table-card">
            <table class="ds-table um-ip-table">
              <thead>
                <tr>
                  <th :style="whitelistColumnWidths.columnWidthStyle(IP_ADDRESS_COLUMN)">
                    <TableTextCell
                      :width="whitelistColumnWidths.columnWidthOf(IP_ADDRESS_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ IP_ADDRESS_COLUMN.label }}</TableTextCell>
                    <ColumnResizeHandle
                      v-if="whitelistColumnWidths.isColumnResizable(IP_ADDRESS_COLUMN)"
                      :label="IP_ADDRESS_COLUMN.label"
                      :width="whitelistColumnWidths.columnWidthOf(IP_ADDRESS_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="um-whitelist-resize-ip"
                      @start="whitelistColumnWidths.startResize($event, IP_ADDRESS_COLUMN)"
                      @nudge="whitelistColumnWidths.nudgeWidth($event, IP_ADDRESS_COLUMN)"
                      @reset="whitelistColumnWidths.resetColumnWidth(IP_ADDRESS_COLUMN)"
                    />
                  </th>
                  <th :style="whitelistColumnWidths.columnWidthStyle(IP_SOURCE_COLUMN)">
                    <TableTextCell
                      :width="whitelistColumnWidths.columnWidthOf(IP_SOURCE_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ IP_SOURCE_COLUMN.label }}</TableTextCell>
                    <ColumnResizeHandle
                      v-if="whitelistColumnWidths.isColumnResizable(IP_SOURCE_COLUMN)"
                      :label="IP_SOURCE_COLUMN.label"
                      :width="whitelistColumnWidths.columnWidthOf(IP_SOURCE_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="um-whitelist-resize-source"
                      @start="whitelistColumnWidths.startResize($event, IP_SOURCE_COLUMN)"
                      @nudge="whitelistColumnWidths.nudgeWidth($event, IP_SOURCE_COLUMN)"
                      @reset="whitelistColumnWidths.resetColumnWidth(IP_SOURCE_COLUMN)"
                    />
                  </th>
                  <th :style="whitelistColumnWidths.columnWidthStyle(IP_REASON_COLUMN)">
                    <TableTextCell
                      :width="whitelistColumnWidths.columnWidthOf(IP_REASON_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ IP_REASON_COLUMN.label }}</TableTextCell>
                    <ColumnResizeHandle
                      v-if="whitelistColumnWidths.isColumnResizable(IP_REASON_COLUMN)"
                      :label="IP_REASON_COLUMN.label"
                      :width="whitelistColumnWidths.columnWidthOf(IP_REASON_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="um-whitelist-resize-reason"
                      @start="whitelistColumnWidths.startResize($event, IP_REASON_COLUMN)"
                      @nudge="whitelistColumnWidths.nudgeWidth($event, IP_REASON_COLUMN)"
                      @reset="whitelistColumnWidths.resetColumnWidth(IP_REASON_COLUMN)"
                    />
                  </th>
                  <th :style="whitelistColumnWidths.columnWidthStyle(IP_CREATED_AT_COLUMN)">
                    <TableTextCell
                      :width="whitelistColumnWidths.columnWidthOf(IP_CREATED_AT_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ IP_CREATED_AT_COLUMN.label }}</TableTextCell>
                    <ColumnResizeHandle
                      v-if="whitelistColumnWidths.isColumnResizable(IP_CREATED_AT_COLUMN)"
                      :label="IP_CREATED_AT_COLUMN.label"
                      :width="whitelistColumnWidths.columnWidthOf(IP_CREATED_AT_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="um-whitelist-resize-created_at"
                      @start="whitelistColumnWidths.startResize($event, IP_CREATED_AT_COLUMN)"
                      @nudge="whitelistColumnWidths.nudgeWidth($event, IP_CREATED_AT_COLUMN)"
                      @reset="whitelistColumnWidths.resetColumnWidth(IP_CREATED_AT_COLUMN)"
                    />
                  </th>
                  <th class="um-align-right" :style="whitelistColumnWidths.columnWidthStyle(IP_ACTIONS_COLUMN)">操作</th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="entry in store.whitelist" :key="entry.id">
                  <td
                    :style="whitelistColumnWidths.columnWidthStyle(IP_ADDRESS_COLUMN)"
                    :title="whitelistColumnWidths.cellTitle(entry.ip, IP_ADDRESS_COLUMN)"
                  >
                    <TableTextCell
                      :width="whitelistColumnWidths.columnWidthOf(IP_ADDRESS_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    ><code class="um-ip-code">{{ entry.ip }}</code></TableTextCell>
                  </td>
                  <td
                    :style="whitelistColumnWidths.columnWidthStyle(IP_SOURCE_COLUMN)"
                    :title="whitelistColumnWidths.cellTitle(sourceTypeText(entry.sourceType), IP_SOURCE_COLUMN)"
                  >
                    <TableTextCell
                      :width="whitelistColumnWidths.columnWidthOf(IP_SOURCE_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    ><span :class="sourceTypeClass(entry.sourceType)">{{ sourceTypeText(entry.sourceType) }}</span></TableTextCell>
                  </td>
                  <td
                    class="um-text-secondary"
                    :style="whitelistColumnWidths.columnWidthStyle(IP_REASON_COLUMN)"
                    :title="whitelistColumnWidths.cellTitle(entry.reason ?? '--', IP_REASON_COLUMN)"
                  >
                    <TableTextCell
                      :width="whitelistColumnWidths.columnWidthOf(IP_REASON_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ entry.reason ?? '--' }}</TableTextCell>
                  </td>
                  <td
                    class="um-tabular-nums"
                    :style="whitelistColumnWidths.columnWidthStyle(IP_CREATED_AT_COLUMN)"
                    :title="whitelistColumnWidths.cellTitle(entry.created_at, IP_CREATED_AT_COLUMN)"
                  >
                    <TableTextCell
                      :width="whitelistColumnWidths.columnWidthOf(IP_CREATED_AT_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ entry.created_at }}</TableTextCell>
                  </td>
                  <td
                    class="ds-table__actions"
                    :style="whitelistColumnWidths.columnWidthStyle(IP_ACTIONS_COLUMN)"
                  >
                    <button class="ds-btn ds-btn--tertiary ds-btn--icon ds-btn--sm ds-btn--danger-icon" type="button"
                      :title="`删除 ${entry.ip}`" :aria-label="`从白名单删除 ${entry.ip}`"
                      :disabled="entry.removePending" @click="handleRemoveIp('white', entry.id)">
                      <span v-if="entry.removePending" class="ds-btn__spinner"></span>
                      <Icon v-else name="Delete" :size="14" />
                    </button>
                  </td>
                </tr>
                <tr v-if="store.whitelist.length === 0">
                  <td colspan="5" class="um-empty-cell">暂无白名单记录</td>
                </tr>
              </tbody>
            </table>
          </div>
        </div>
      </div>

      <!-- ===== 6. Login History ===== -->
      <div class="section-gap">
        <div class="ds-card">
          <div class="um-card-header">
            <div class="ds-card__title um-card-title">登录历史</div>
          </div>
          <div class="um-history-scroll">
            <table class="ds-table um-history-table">
              <thead>
                <tr>
                  <th :style="historyColumnWidths.columnWidthStyle(HISTORY_USER_COLUMN)">
                    <TableTextCell
                      :width="historyColumnWidths.columnWidthOf(HISTORY_USER_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ HISTORY_USER_COLUMN.label }}</TableTextCell>
                    <ColumnResizeHandle
                      v-if="historyColumnWidths.isColumnResizable(HISTORY_USER_COLUMN)"
                      :label="HISTORY_USER_COLUMN.label"
                      :width="historyColumnWidths.columnWidthOf(HISTORY_USER_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="um-history-resize-user"
                      @start="historyColumnWidths.startResize($event, HISTORY_USER_COLUMN)"
                      @nudge="historyColumnWidths.nudgeWidth($event, HISTORY_USER_COLUMN)"
                      @reset="historyColumnWidths.resetColumnWidth(HISTORY_USER_COLUMN)"
                    />
                  </th>
                  <th :style="historyColumnWidths.columnWidthStyle(HISTORY_TIME_COLUMN)">
                    <TableTextCell
                      :width="historyColumnWidths.columnWidthOf(HISTORY_TIME_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ HISTORY_TIME_COLUMN.label }}</TableTextCell>
                    <ColumnResizeHandle
                      v-if="historyColumnWidths.isColumnResizable(HISTORY_TIME_COLUMN)"
                      :label="HISTORY_TIME_COLUMN.label"
                      :width="historyColumnWidths.columnWidthOf(HISTORY_TIME_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="um-history-resize-time"
                      @start="historyColumnWidths.startResize($event, HISTORY_TIME_COLUMN)"
                      @nudge="historyColumnWidths.nudgeWidth($event, HISTORY_TIME_COLUMN)"
                      @reset="historyColumnWidths.resetColumnWidth(HISTORY_TIME_COLUMN)"
                    />
                  </th>
                  <th :style="historyColumnWidths.columnWidthStyle(HISTORY_IP_COLUMN)">
                    <TableTextCell
                      :width="historyColumnWidths.columnWidthOf(HISTORY_IP_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ HISTORY_IP_COLUMN.label }}</TableTextCell>
                    <ColumnResizeHandle
                      v-if="historyColumnWidths.isColumnResizable(HISTORY_IP_COLUMN)"
                      :label="HISTORY_IP_COLUMN.label"
                      :width="historyColumnWidths.columnWidthOf(HISTORY_IP_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="um-history-resize-ip"
                      @start="historyColumnWidths.startResize($event, HISTORY_IP_COLUMN)"
                      @nudge="historyColumnWidths.nudgeWidth($event, HISTORY_IP_COLUMN)"
                      @reset="historyColumnWidths.resetColumnWidth(HISTORY_IP_COLUMN)"
                    />
                  </th>
                  <th :style="historyColumnWidths.columnWidthStyle(HISTORY_DEVICE_COLUMN)">
                    <TableTextCell
                      :width="historyColumnWidths.columnWidthOf(HISTORY_DEVICE_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ HISTORY_DEVICE_COLUMN.label }}</TableTextCell>
                    <ColumnResizeHandle
                      v-if="historyColumnWidths.isColumnResizable(HISTORY_DEVICE_COLUMN)"
                      :label="HISTORY_DEVICE_COLUMN.label"
                      :width="historyColumnWidths.columnWidthOf(HISTORY_DEVICE_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="um-history-resize-device"
                      @start="historyColumnWidths.startResize($event, HISTORY_DEVICE_COLUMN)"
                      @nudge="historyColumnWidths.nudgeWidth($event, HISTORY_DEVICE_COLUMN)"
                      @reset="historyColumnWidths.resetColumnWidth(HISTORY_DEVICE_COLUMN)"
                    />
                  </th>
                  <th :style="historyColumnWidths.columnWidthStyle(HISTORY_STATUS_COLUMN)">
                    <TableTextCell
                      :width="historyColumnWidths.columnWidthOf(HISTORY_STATUS_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ HISTORY_STATUS_COLUMN.label }}</TableTextCell>
                    <ColumnResizeHandle
                      v-if="historyColumnWidths.isColumnResizable(HISTORY_STATUS_COLUMN)"
                      :label="HISTORY_STATUS_COLUMN.label"
                      :width="historyColumnWidths.columnWidthOf(HISTORY_STATUS_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="um-history-resize-status"
                      @start="historyColumnWidths.startResize($event, HISTORY_STATUS_COLUMN)"
                      @nudge="historyColumnWidths.nudgeWidth($event, HISTORY_STATUS_COLUMN)"
                      @reset="historyColumnWidths.resetColumnWidth(HISTORY_STATUS_COLUMN)"
                    />
                  </th>
                  <th :style="historyColumnWidths.columnWidthStyle(HISTORY_REASON_COLUMN)">
                    <TableTextCell
                      :width="historyColumnWidths.columnWidthOf(HISTORY_REASON_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ HISTORY_REASON_COLUMN.label }}</TableTextCell>
                    <ColumnResizeHandle
                      v-if="historyColumnWidths.isColumnResizable(HISTORY_REASON_COLUMN)"
                      :label="HISTORY_REASON_COLUMN.label"
                      :width="historyColumnWidths.columnWidthOf(HISTORY_REASON_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="um-history-resize-reason"
                      @start="historyColumnWidths.startResize($event, HISTORY_REASON_COLUMN)"
                      @nudge="historyColumnWidths.nudgeWidth($event, HISTORY_REASON_COLUMN)"
                      @reset="historyColumnWidths.resetColumnWidth(HISTORY_REASON_COLUMN)"
                    />
                  </th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="entry in store.loginHistory" :key="entry.id">
                  <td
                    :style="historyColumnWidths.columnWidthStyle(HISTORY_USER_COLUMN)"
                    :title="historyUserTitle(entry)"
                  >
                    <TableTextCell
                      :width="historyColumnWidths.columnWidthOf(HISTORY_USER_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >
                      <span class="ds-avatar ds-avatar--xs um-avatar">{{ avatarChar(entry.username) }}</span>
                      {{ entry.username }}
                    </TableTextCell>
                  </td>
                  <td
                    class="um-history-time"
                    :style="historyColumnWidths.columnWidthStyle(HISTORY_TIME_COLUMN)"
                    :title="historyColumnWidths.cellTitle(toLocalTime(entry.created_at), HISTORY_TIME_COLUMN)"
                  >
                    <TableTextCell
                      :width="historyColumnWidths.columnWidthOf(HISTORY_TIME_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ toLocalTime(entry.created_at) }}</TableTextCell>
                  </td>
                  <td
                    class="um-tabular-nums"
                    :style="historyColumnWidths.columnWidthStyle(HISTORY_IP_COLUMN)"
                    :title="historyColumnWidths.cellTitle(entry.ip, HISTORY_IP_COLUMN)"
                  >
                    <TableTextCell
                      :width="historyColumnWidths.columnWidthOf(HISTORY_IP_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ entry.ip }}</TableTextCell>
                  </td>
                  <td
                    class="um-text-secondary"
                    :style="historyColumnWidths.columnWidthStyle(HISTORY_DEVICE_COLUMN)"
                    :title="historyColumnWidths.cellTitle(parseDevice(entry.user_agent), HISTORY_DEVICE_COLUMN)"
                  >
                    <TableTextCell
                      :width="historyColumnWidths.columnWidthOf(HISTORY_DEVICE_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ parseDevice(entry.user_agent) }}</TableTextCell>
                  </td>
                  <td
                    :style="historyColumnWidths.columnWidthStyle(HISTORY_STATUS_COLUMN)"
                    :title="historyColumnWidths.cellTitle(historyStatusText(entry.success), HISTORY_STATUS_COLUMN)"
                  >
                    <span :class="historyStatusTag(entry.success)">{{ historyStatusText(entry.success) }}</span>
                  </td>
                  <td
                    class="um-text-secondary"
                    :style="historyColumnWidths.columnWidthStyle(HISTORY_REASON_COLUMN)"
                    :title="historyColumnWidths.cellTitle(entry.success ? '' : loginFailReason(entry.reason), HISTORY_REASON_COLUMN)"
                  >
                    <TableTextCell
                      :width="historyColumnWidths.columnWidthOf(HISTORY_REASON_COLUMN)"
                      :horizontal-padding="NATIVE_TABLE_CELL_HORIZONTAL_PADDING"
                    >{{ entry.success ? '' : loginFailReason(entry.reason) }}</TableTextCell>
                  </td>
                </tr>
                <tr v-if="store.loginHistory.length === 0">
                  <td colspan="6" class="um-empty-cell">暂无登录记录</td>
                </tr>
              </tbody>
            </table>
            <!-- 无限滚动哨兵：进入视口时加载下一页；触摸屏滑动天然支持 -->
            <div
              v-if="store.loginHistory.length > 0"
              ref="loginHistorySentinel"
              class="um-history-sentinel"
            ></div>
            <div
              v-if="store.loginHistoryLoadingMore"
              class="um-history-footer"
            >
              <span class="ds-btn__spinner um-loading-spinner"></span>
              加载中...
            </div>
            <div
              v-else-if="!store.loginHistoryHasMore && store.loginHistory.length > 0"
              class="um-history-footer"
            >
              没有更多记录
            </div>
          </div>
        </div>
      </div>

    </div>

    <!-- ===== Add User Modal ===== -->
    <Modal :open="addUserModalOpen" title="添加用户" @close="closeAddUserModal">
      <div class="dialog-form">
        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('add-username')">用户名</label>
          <div class="ds-input">
            <input :id="fieldId('add-username')" v-model="newUser.username" type="text" placeholder="英文用户名">
          </div>
        </div>
        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('add-display-name')">显示名称</label>
          <div class="ds-input">
            <input :id="fieldId('add-display-name')" v-model="newUser.display_name" type="text" placeholder="中文名称">
          </div>
        </div>
        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('add-email')">邮箱</label>
          <div class="ds-input">
            <input :id="fieldId('add-email')" v-model="newUser.email" type="email" placeholder="选填，用于通知">
          </div>
        </div>
        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('add-password')">密码</label>
          <div class="ds-input">
            <input
              :id="fieldId('add-password')"
              v-model="newUser.password"
              type="password"
              autocomplete="new-password"
              :placeholder="`至少 ${MIN_PASSWORD_LENGTH} 位`"
            >
          </div>
          <span class="dialog-field__hint">{{ PASSWORD_LENGTH_TEXT }}</span>
        </div>
      </div>
      <template #footer>
        <button class="ds-btn ds-btn--secondary" type="button" @click="closeAddUserModal">取消</button>
        <button
          class="ds-btn ds-btn--primary"
          type="button"
          :disabled="!newUser.username.trim() || !newUser.display_name.trim() || !newUser.password"
          @click="confirmAddUser"
        >保存</button>
      </template>
    </Modal>

    <!-- ===== Edit User Modal ===== -->
    <Modal :open="editUserModalOpen" title="编辑用户" @close="closeEditUserModal">
      <div class="dialog-form">
        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('edit-username')">用户名</label>
          <div class="ds-input">
            <input :id="fieldId('edit-username')" :value="editUserData.username" type="text" disabled>
          </div>
        </div>
        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('edit-display-name')">显示名称</label>
          <div class="ds-input">
            <input :id="fieldId('edit-display-name')" v-model="editUserData.display_name" type="text" placeholder="中文名称">
          </div>
        </div>
        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('edit-email')">邮箱</label>
          <div class="ds-input">
            <input :id="fieldId('edit-email')" v-model="editUserData.email" type="email" placeholder="选填，用于通知">
          </div>
        </div>
        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('edit-role')">角色</label>
          <Dropdown
            :id="fieldId('edit-role')"
            :items="[{ value: 'user', label: '普通用户' }, { value: 'admin', label: '管理员' }]"
            v-model="editUserData.role"
            :placeholder="'普通用户'"
          />
        </div>
      </div>
      <template #footer>
        <button class="ds-btn ds-btn--secondary" type="button" @click="closeEditUserModal">取消</button>
        <button
          class="ds-btn ds-btn--primary"
          type="button"
          :disabled="!editUserData.display_name.trim()"
          @click="confirmEditUser"
        >保存</button>
      </template>
    </Modal>

    <!-- ===== Reset Password Modal ===== -->
    <Modal :open="resetPasswordModalOpen" :title="`重置密码 — ${resetPasswordData.username}`" @close="closeResetPasswordModal">
      <div class="dialog-form">
        <div class="dialog-field">
          <label class="dialog-field__label" :for="fieldId('reset-new-password')">新密码</label>
          <div class="ds-input">
            <input
              :id="fieldId('reset-new-password')"
              v-model="resetPasswordData.newPassword"
              type="password"
              autocomplete="new-password"
              :placeholder="`至少 ${MIN_PASSWORD_LENGTH} 位`"
              @keyup.enter="confirmResetPassword"
            >
          </div>
          <span class="dialog-field__hint">{{ PASSWORD_LENGTH_TEXT }}；重置后该用户下次登录须先改密</span>
        </div>
      </div>
      <template #footer>
        <button class="ds-btn ds-btn--secondary" type="button" @click="closeResetPasswordModal">取消</button>
        <button
          class="ds-btn ds-btn--primary"
          type="button"
          :disabled="!resetPasswordData.newPassword"
          @click="confirmResetPassword"
        >重置</button>
      </template>
    </Modal>

    <!-- ===== Delete User Confirmation Modal (#204: 二次确认) ===== -->
    <Modal :open="removeUserModalOpen" title="确认删除用户" @close="closeRemoveUserModal">
      <div class="um-confirm-text">
        确认删除用户 <code class="mono um-confirm-code">{{ removeUserTarget?.username }}</code> 吗？
        <div class="um-confirm-note">
          删除后不可恢复，已登录会话会被断开。
        </div>
      </div>
      <template #footer>
        <button class="ds-btn ds-btn--secondary" type="button" :disabled="removeUserSubmitting" @click="closeRemoveUserModal">取消</button>
        <button
          class="ds-btn ds-btn--danger"
          type="button"
          :disabled="removeUserSubmitting"
          @click="confirmRemoveUser"
        >
          <span v-if="removeUserSubmitting" class="ds-btn__spinner"></span>
          {{ removeUserSubmitting ? '删除中…' : '删除' }}
        </button>
      </template>
    </Modal>
  </div>
</template>

<style scoped>
/* Page-specific styles (replicated from user-management.html) */

.page-header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-16);
  margin-bottom: var(--spacer-24);
  flex-wrap: wrap;
}

.filter-bar {
  display: flex;
  align-items: center;
  gap: var(--spacer-12);
  margin-bottom: var(--spacer-16);
  flex-wrap: wrap;
}

.filter-bar .ds-input {
  flex: 1;
  min-width: 120px;
  max-width: 280px;
}

.filter-bar .ds-dropdown {
  width: auto;
  flex-shrink: 0;
  max-width: 160px;
}

.section-gap {
  margin-top: var(--spacer-32);
}

/* Status dot */
.status-dot {
  width: 8px;
  height: 8px;
  border-radius: var(--radius-full);
  display: inline-block;
  flex-shrink: 0;
}

.status-dot--online {
  background: var(--status-success-default);
}

.status-dot--offline {
  background: var(--text-tertiary);
}

.status-dot--disabled {
  background: var(--status-error-default);
}

.status-dot--locked {
  background: var(--status-alert-default);
}

/* Dialog form */
.dialog-form {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-16);
}

/* 注：.dialog-field 的水平布局（label + edit 同行）由全局 components.css 提供 */
.dialog-field__label {
  font-size: var(--body-base-font-size);
  color: var(--text-default);
  font-weight: var(--font-weight-medium);
}

/* ===== #346：模板内联静态样式收编（值与原内联逐字一致） ===== */

/* 页面骨架（原根节点 + 内容区 wrapper 内联） */
.um-page {
  flex: 1;
  display: flex;
  flex-direction: column;
  min-height: 0;
  overflow: hidden;
}

.um-content {
  flex: 1;
  overflow: auto;
  max-width: 1200px;
  width: 100%;
  margin: 0 auto;
  padding: var(--spacer-32) var(--spacer-24);
}

/* 页头标题组（原 page-header 内的两层 flex 容器与 h1 内联） */
.um-header-stack {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
}

.um-header-row {
  display: flex;
  align-items: center;
  gap: var(--spacer-16);
}

.um-page-title {
  margin: 0;
  font-size: var(--heading-xl-font-size);
  line-height: var(--heading-xl-line-height);
  font-weight: var(--heading-xl-font-weight);
  color: var(--text-default);
}

/* 卡片标题行（用户管理 / 黑白名单 / 登录历史三处复用）；
   .um-card-title 覆盖全局 .ds-card__title 的 heading-sm 尺寸与 margin */
.um-card-header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: var(--spacer-12);
  margin-bottom: var(--spacer-16);
}

.um-card-header__left {
  display: flex;
  align-items: center;
  gap: var(--spacer-12);
}

.um-card-title {
  margin-bottom: 0;
  font-size: var(--heading-md-font-size);
  line-height: var(--heading-md-line-height);
  font-weight: var(--heading-md-font-weight);
}

/* 数字等宽（计数标签 / 表格数字列） */
.um-tabular-nums {
  font-variant-numeric: tabular-nums;
}

/* 登录失败锁定行 */
.um-switch-row {
  display: flex;
  align-items: center;
  gap: var(--spacer-12);
  margin-bottom: var(--spacer-16);
}

.um-switch-label {
  font-size: var(--body-sm-font-size);
  font-weight: var(--font-weight-medium);
  color: var(--text-secondary);
}

/* #1377：开关当前状态可见文字（开关为纯图形控件） */
.um-switch-state {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
  white-space: nowrap;
}

.um-switch-hint {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

/* 撑满剩余宽度的占位（两处 flex: 1 空 div） */
.um-flex-fill {
  flex: 1;
}

/* 搜索框：原内联 max-width 在窄屏也压住 .filter-bar .ds-input 的 media 放开规则，
   故用三段选择器（scoped 后 0,4,0 > media 的 0,3,0）逐字保留该优先级 */
.filter-bar .ds-input.um-search-input {
  max-width: 280px;
}

/* 操作列表头右对齐 */
.um-align-right {
  text-align: right;
}

/* 用户单元格（头像 + 用户名/邮箱两行） */
.um-user-cell {
  display: flex;
  align-items: center;
  gap: var(--spacer-10);
  min-width: 0;
}

.um-user-cell__names {
  min-width: 0;
}

.um-user-cell__name {
  font-weight: var(--font-weight-medium);
}

.um-user-cell__email {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

/* #1180：用户名 / 邮箱两行在窄列宽下各自省略（title 由 td 的 cellTitle 在截断时给出全文） */
.um-user-cell__name,
.um-user-cell__email {
  max-width: 100%;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

/* 管理员角色标签（原条件内联对象） */
.um-tag--admin {
  background: var(--bg-brand);
  color: var(--text-onbrand);
}

/* 状态单元格（状态点 + 文案） */
.um-status-cell {
  display: flex;
  align-items: center;
  gap: var(--spacer-6);
}

/* 行内操作按钮组 */
.um-actions {
  display: flex;
  gap: var(--spacer-4);
  justify-content: flex-end;
}

/* 解锁按钮：原内联 color 压住 .ds-btn--tertiary 的 hover/[disabled]（0,2,0），
   双类（scoped 后 0,3,0）逐字保留原优先级 */
.um-btn-unlock.um-btn-unlock {
  color: var(--status-success-default);
}

/* 分页条 */
.um-pagination-bar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  padding: var(--spacer-12) var(--spacer-20);
  border-top: 1px solid var(--border-neutral-l1);
}

.um-pagination-bar__summary {
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

/* 访问模式选择块 */
.um-access-mode {
  margin-bottom: var(--spacer-16);
}

.um-access-mode__row {
  display: flex;
  align-items: center;
  gap: var(--spacer-10);
  margin-bottom: var(--spacer-8);
}

.um-field-label {
  flex-shrink: 0;
  font-size: var(--body-sm-font-size);
  font-weight: var(--font-weight-medium);
  color: var(--text-secondary);
}

/* Tabs 下间距与 tab 内计数标签 */
.um-tabs {
  margin-bottom: var(--spacer-16);
}

.um-tag-count {
  margin-left: var(--spacer-6);
}

/* 不参与伸缩的按钮（黑白名单添加） */
.um-btn-static {
  flex-shrink: 0;
}

/* 黑白名单 IP 代码列 / 次要文本列 */
.um-ip-code {
  font-family: var(--code-editor-font-family);
}

.um-text-secondary {
  color: var(--text-secondary);
}

/* 空态单元格：scoped 单类（0,2,0）会输给全局 .ds-table td:first-child（0,2,1），
   故用双类抬到（0,3,0），逐字保留原内联的 color/padding */
.um-empty-cell.um-empty-cell {
  text-align: center;
  color: var(--text-tertiary);
  padding: var(--spacer-16);
}

/* 登录历史：横向滚动容器 / 表格 / 头像 / 时间列 */
.um-history-scroll {
  overflow-x: auto;
}

/* #1180：原生 .ds-table 默认 width:100%; min-width:720px 会把列拉伸 / 撑破容器，
   这里按列宽内容收缩（压过 .ds-table）并给表头手柄提供绝对定位锚点。 */
.um-users-table,
.um-ip-table,
.um-history-table {
  width: max-content;
  min-width: 0;
}

.um-users-table th,
.um-ip-table th,
.um-history-table th {
  position: relative;
}

.um-avatar {
  margin-right: var(--spacer-8);
  vertical-align: middle;
}

.um-history-time {
  color: var(--text-secondary);
  font-variant-numeric: tabular-nums;
  white-space: nowrap;
}

/* 无限滚动哨兵 / 加载与尾行 / 尾行 spinner */
.um-history-sentinel {
  height: 1px;
}

.um-history-footer {
  text-align: center;
  padding: var(--spacer-12);
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
}

.um-loading-spinner {
  width: var(--icon-size-14);
  height: var(--icon-size-14);
  margin-right: var(--spacer-8);
  vertical-align: middle;
}

/* 删除确认弹窗文案 */
.um-confirm-text {
  color: var(--text-default);
}

.um-confirm-code {
  font-weight: var(--font-weight-medium);
}

.um-confirm-note {
  margin-top: var(--spacer-8);
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
}

/* 禁用用户行（原内联三元 opacity） */
.um-user-row--disabled {
  opacity: 0.55;
}

/* Responsive（P5 收编原 900 → lg 档：窄屏放开 filter 控件宽度限制） */
@media (max-width: 1023.98px) {
  .filter-bar .ds-input {
    max-width: none;
  }

  .filter-bar .ds-dropdown {
    max-width: none;
  }

  .page-header {
    flex-direction: column;
    align-items: flex-start;
  }
}
</style>
