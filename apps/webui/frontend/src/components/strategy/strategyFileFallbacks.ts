/**
 * 只读 CodeMirror 预览异步加载占位（#1313）：加载中 / 加载失败均有可见文本。
 * 用函数式组件（与 StrategyConfigEditorFallbacks.ts 同一理由，避免非 .vue 文件里声明多个组件对象）。
 */
import { h, type FunctionalComponent } from 'vue'

export const CodeViewerLoading: FunctionalComponent = () => h('div', {
  class: 'strategy-file-preview__state',
  role: 'status',
  'data-test': 'strategy-code-viewer-loading',
}, '正在加载只读预览…')

export const CodeViewerError: FunctionalComponent = () => h('div', {
  class: 'ds-alert ds-alert--danger',
  role: 'alert',
  'data-test': 'strategy-code-viewer-error',
}, '只读预览加载失败，请刷新页面后重试')
