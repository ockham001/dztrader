/**
 * 配置编辑器异步加载的占位组件（#1009，契约 rest §2.14）：加载中 / 加载失败均有可见文本。
 * 用函数式组件，避免在非 .vue 文件中声明多个组件对象（vue/one-component-per-file）。
 */
import { h, type FunctionalComponent } from 'vue'

export const ConfigEditorLoading: FunctionalComponent = () => h('div', {
  class: 'strategy-content-viewer__state',
  role: 'status',
  'data-test': 'strategy-config-editor-loading',
}, '正在加载配置编辑器…')

export const ConfigEditorError: FunctionalComponent = () => h('div', {
  class: 'ds-alert ds-alert--danger strategy-content-viewer__alert',
  role: 'alert',
  'data-test': 'strategy-config-editor-error',
}, '配置编辑器加载失败，请刷新页面后重试')
