/**
 * 数据管理三块页（DataView / DataProvidersView / DataImportView）spec 的共用夹具。
 *
 * 三份 spec 需要同一批东西：三块页共享的二级导航用 `<RouterLink>`（spec 里替换成带 href
 * 的 `<a>`）、提供商目录 fixture、「多级 await + Vue 渲染」的 flush 与角色登录。各抄一份
 * 就是同一事实多处定义（unit-test-standard §5.2）；组件级行为（凭据卡 / 导入向导）仍由
 * 各自 spec 覆盖，这里只放页面级用例的公共部分。
 */
import { nextTick } from 'vue'
import type { Component } from 'vue'
import { mount } from '@vue/test-utils'
import type { VueWrapper } from '@vue/test-utils'
import { useAuthStore } from '@/stores/auth'
import type { ProviderView, ProvidersResponse } from '@/types/dataProvider'

/** 二级导航的 `<RouterLink>` 替身：保留 href 便于断言入口，不依赖 router 注入 */
export const RouterLinkStub = {
  props: { to: { type: String, required: true } },
  template: '<a :href="to"><slot /></a>',
}

/** 提供商目录 fixture（契约 rest §2.12.1 示例响应的最小可用形状） */
export const GM_PROVIDER: ProviderView = {
  id: 'gm',
  name: '掘金量化',
  status: 'configured',
  config: { token: '****', endpoint: '192.168.0.20:7001' },
  config_error: null,
  sdk_version: null,
  product_classes: ['futures', 'option', 'equity', 'fund', 'bond'],
  disabled_product_classes: [
    { id: 'index', reason: 'not imported in this release' },
    { id: 'concept', reason: 'no matching product class value' },
  ],
  exchanges: ['SHFE', 'DCE', 'CZCE', 'CFFEX', 'INE', 'GFEX', 'SSE', 'SZSE', 'BSE'],
  scopes: ['latest', 'trading_day'],
  modes: ['fill_gaps', 'overwrite'],
}

/** 空目录 fixture（#851）：服务端未注册任何提供商是一档明确事实，不是错误 */
export const EMPTY_PROVIDER_DIR: ProvidersResponse = { providers: [] }

/**
 * 等待「多级 await 的 store / 组件动作 + Vue 渲染」走完。
 * 不用 `flushPromises`：滚动防抖用例会安装 fake timers，而它依赖 setTimeout/setImmediate。
 */
export async function flushAsync(): Promise<void> {
  for (let i = 0; i < 20; i += 1) await Promise.resolve()
  await nextTick()
}

/** 登录为指定角色（三块页只读 `auth.isAdmin` 做门控） */
export function loginAs(role: 'admin' | 'user'): void {
  useAuthStore().user = {
    id: 1,
    username: role,
    display_name: role,
    email: `${role}@example.com`,
    role,
    status: 'online',
    created_at: '2026-01-01',
  }
}

/** 挂载一块数据管理页（stub 掉 RouterLink）并等首屏落地 */
export async function mountDataPage(component: Component): Promise<VueWrapper> {
  const wrapper = mount(component, { global: { stubs: { RouterLink: RouterLinkStub } } })
  await flushAsync()
  return wrapper
}
