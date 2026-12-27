import { defineStore } from 'pinia'
import { ref, computed, onScopeDispose } from 'vue'
import { authApi } from '@/api/auth'
import { usersApi } from '@/api/users'
import { ApiError } from '@/api/client'
import {
  MUST_CHANGE_PASSWORD_KEY,
  USER_INFO_KEY,
  clearAuthStorage,
  initAuthRefresh,
  readAccessToken,
  readRefreshToken,
  storeTokenPair,
  subscribeAuthSession,
} from '@/api/authRefresh'
import { loginErrorText } from '@/composables/loginErrors'
import type { User, LoginRequest } from '@/types/api'

export const useAuthStore = defineStore('auth', () => {
  const token = ref<string | null>(readAccessToken())
  const user = ref<User | null>(null)
  const loading = ref(false)
  const error = ref<string | null>(null)
  // 默认口令告警文案（null = 无告警）。契约 rest §2.1：文案由后端下发，
  // 前端只负责展示——store 里不出现任何硬编码的口令或告警文本（#202）。
  const defaultPasswordWarning = ref<string | null>(null)
  // 契约 rest §1「强制改密」：管理员重置过口令的账户登录后必须先改密。
  // 与 token 一起持久化：刷新页面后若不恢复，App.vue 会照常连 WS，而 WS 对强制改密账户
  // 一律 auth failed（wsClient 先共享刷新再重连，刷新端点对强制改密豁免；刷新成功但
  // 重试仍被拒即 expireSession 登出），用户会被反复退回登录页。
  const mustChangePassword = ref(localStorage.getItem(MUST_CHANGE_PASSWORD_KEY) === '1')

  const isAuthenticated = computed(() => !!token.value)
  const isAdmin = computed(() => user.value?.role === 'admin')

  async function login(credentials: LoginRequest) {
    loading.value = true
    error.value = null
    try {
      const resp = await authApi.login(credentials)
      token.value = resp.token
      user.value = resp.user
      defaultPasswordWarning.value = resp.default_password_warning?.message ?? null
      mustChangePassword.value = !!resp.must_change_password
      localStorage.setItem(USER_INFO_KEY, JSON.stringify(resp.user))
      setMustChangeStorage(mustChangePassword.value)
      // 双令牌落盘 + 重排主动刷新 + 通知订阅者（#1182）；先写用户信息确保同步读到一致状态
      storeTokenPair({
        token: resp.token,
        expires_in: resp.expires_in,
        refresh_token: resp.refresh_token,
        refresh_expires_in: resp.refresh_expires_in,
      })
      return resp
    } catch (e: unknown) {
      if (e instanceof ApiError) {
        // 契约 rest §1/§2.1：错误体 code 是机器码、error 是人类可读英文消息。
        // 本分支按 code 映射中文（与登录页共用 loginErrorText 单一真相源，
        // 缺 code 的 400 等通用失败回落「登录失败」），不回显英文 error。
        error.value = loginErrorText(e.body?.code)
      } else if (e instanceof Error) {
        error.value = e.message
      } else {
        error.value = 'unknown error'
      }
      throw e
    } finally {
      loading.value = false
    }
  }

  /**
   * 登出（#1182，契约 rest §2.1 / §4）：先尽力通知后端吊销刷新令牌（不等待网络、
   * 失败忽略），随后同步清空本地 reactive 态与 4 个会话键（含 refresh_token）。
   */
  function logout(): void {
    const refreshToken = readRefreshToken()
    if (refreshToken) {
      void authApi.logout(refreshToken).catch(() => {})
    }
    token.value = null
    user.value = null
    defaultPasswordWarning.value = null
    mustChangePassword.value = false
    clearAuthStorage()
  }

  function restoreUser() {
    const stored = localStorage.getItem(USER_INFO_KEY)
    if (stored) {
      try {
        user.value = JSON.parse(stored) as User
      } catch {
        user.value = null
      }
    }
    // restoreUser 不恢复 defaultPasswordWarning（纯提示，刷新后由登录/WS 重新给出）；
    // mustChangePassword 例外——它决定「要不要连 WS / 显示不可关闭的弹窗」，从
    // localStorage 恢复（见上方 ref 初始化）
  }

  // 从后端刷新当前登录用户（WS 重连成功后调用）：同步角色降级等服务端变更，
  // 使 isAdmin 实时联动（与后端踢降级用户 WS 连接配套）。失败保持现状（尽力而为）。
  async function refreshCurrentUser(): Promise<void> {
    if (!token.value) return
    try {
      const fresh = await usersApi.me()
      user.value = fresh
      localStorage.setItem(USER_INFO_KEY, JSON.stringify(fresh))
    } catch {
      // 刷新失败保持本地缓存；401 已由 client.ts 刷新重试 / 会话失效统一处理
    }
  }

  /** 清除默认口令告警（用户点「我知道了」并 ack 成功后调用） */
  function clearDefaultPasswordWarning(): void {
    defaultPasswordWarning.value = null
  }

  /** 强制改密标记的持久化（与 token 同生命周期） */
  function setMustChangeStorage(on: boolean): void {
    try {
      if (on) {
        localStorage.setItem(MUST_CHANGE_PASSWORD_KEY, '1')
      } else {
        localStorage.removeItem(MUST_CHANGE_PASSWORD_KEY)
      }
    } catch { /* localStorage 不可用时只丢持久化，不影响本次会话 */ }
  }

  /** 自助改密成功后清除强制改密标记（后端已清除，前端同步本地态以便跳转登录） */
  function clearMustChangePassword(): void {
    mustChangePassword.value = false
    setMustChangeStorage(false)
  }

  /**
   * 从 localStorage 同步会话 reactive 态（#1182）：登录 / 静默刷新写回 / 登出 /
   * 其它标签页 storage 事件都会触发；无访问令牌时清空用户态与强制改密标记。
   */
  function syncFromStorage(): void {
    const storedToken = readAccessToken()
    token.value = storedToken
    if (!storedToken) {
      user.value = null
      defaultPasswordWarning.value = null
      mustChangePassword.value = false
      return
    }
    const storedUser = localStorage.getItem(USER_INFO_KEY)
    if (storedUser) {
      try {
        user.value = JSON.parse(storedUser) as User
      } catch {
        user.value = null
      }
    } else {
      user.value = null
    }
    mustChangePassword.value = localStorage.getItem(MUST_CHANGE_PASSWORD_KEY) === '1'
  }

  // 启动主动刷新计时器（幂等）并订阅会话变化，保证静默刷新换串后 reactive token 同步
  initAuthRefresh()
  const unsubscribeAuthSession = subscribeAuthSession(syncFromStorage)
  onScopeDispose(unsubscribeAuthSession)

  return {
    token,
    user,
    loading,
    error,
    defaultPasswordWarning,
    mustChangePassword,
    isAuthenticated,
    isAdmin,
    login,
    logout,
    restoreUser,
    refreshCurrentUser,
    clearDefaultPasswordWarning,
    clearMustChangePassword,
  }
})
