<script setup lang="ts">
/**
 * 策略配置 CodeMirror 6 编辑器（#1009；#1314 起工作区可用文本标签也复用）。
 *
 * 供工作区配置 / 文本编辑以 defineAsyncComponent 懒加载：CodeMirror 各包只在本组件
 * 模块内静态 import，打开可编辑文本 tab 且加载完成后才拉取，不进入路由主 bundle。
 *
 * - v-model（modelValue / update:modelValue）双向绑定文档文本；
 * - disabled 用 Compartment 重配 EditorView.editable / EditorState.readOnly（策略实时字段
 *   变为不可编辑时编辑器转只读，重新可编辑时恢复）；
 * - format（文件名 / 路径或格式名）经 strategyFileLanguages 的 detect + 动态 loader
 *   按需加载语法高亮扩展（语言包不静态 import）；未知格式回落 plaintext；加载失败降级
 *   纯文本，不崩溃；
 * - 外部 modelValue 变化（重载 / 切换策略）且不同于当前文档时替换文档内容；
 * - unmount 时销毁 EditorView。
 *
 * #1373：语法高亮改用 GitHub Light/Dark HighlightStyle（与 DSH 代码查看器同款），随应用主题
 * （html.dark / html.light 或 system prefers-color-scheme）经 Compartment 切换；选区层主题
 * 消费 theme.css 的 --selection-bg / --selection-fg。编辑 / 保存 / 只读 / 语言语义不变。
 */
import { onBeforeUnmount, onMounted, ref, watch } from 'vue'
import { EditorView, basicSetup } from 'codemirror'
import { Compartment, EditorState, type Extension } from '@codemirror/state'
import {
  detectStrategyFileLanguageForFormat,
  loadStrategyFileLanguage,
  type StrategyFileLanguage,
} from '@/components/strategy/strategyFileLanguages'
import {
  codeMirrorSelectionTheme,
  githubHighlightTheme,
  isAppDarkTheme,
  observeAppDarkTheme,
} from '@/composables/codeMirrorGithubTheme'

const props = withDefaults(defineProps<{
  modelValue: string
  disabled?: boolean
  format?: string
  ariaLabel?: string
}>(), {
  disabled: false,
  format: '',
  ariaLabel: '策略配置编辑器',
})

const emit = defineEmits<{
  'update:modelValue': [value: string]
}>()

const rootEl = ref<HTMLElement | null>(null)
const effectiveLanguage = ref<StrategyFileLanguage>('plaintext')

const editableComp = new Compartment()
const readOnlyComp = new Compartment()
const languageComp = new Compartment()
const ariaComp = new Compartment()
const themeComp = new Compartment()

let view: EditorView | null = null
// 外部同步文档时抑制 updateListener 回发（避免无意义的 v-model 往返）。
let applyingExternal = false
let languageSeq = 0
let disposed = false
let disposeThemeObserver: (() => void) | null = null

function editableExtensions(disabled: boolean): Extension[] {
  return [
    editableComp.of(EditorView.editable.of(!disabled)),
    readOnlyComp.of(EditorState.readOnly.of(disabled)),
  ]
}

function ariaExtension(label: string): Extension {
  return EditorView.contentAttributes.of({ 'aria-label': label })
}

async function applyLanguage(format: string, content: string): Promise<void> {
  const token = ++languageSeq
  const firstLine = typeof content === 'string' ? (content.split('\n', 1)[0] ?? '') : ''
  const language = detectStrategyFileLanguageForFormat(format, firstLine)
  let extension: Extension = []
  let effective: StrategyFileLanguage = 'plaintext'
  try {
    extension = await loadStrategyFileLanguage(language)
    effective = language
  } catch {
    // 语言包加载失败降级纯文本，编辑器仍可用
    extension = []
    effective = 'plaintext'
  }
  if (disposed || token !== languageSeq) return
  effectiveLanguage.value = effective
  view?.dispatch({ effects: languageComp.reconfigure(extension) })
}

onMounted(() => {
  if (!rootEl.value) return
  view = new EditorView({
    state: EditorState.create({
      doc: props.modelValue ?? '',
      extensions: [
        basicSetup,
        EditorView.lineWrapping,
        codeMirrorSelectionTheme,
        themeComp.of(githubHighlightTheme(isAppDarkTheme())),
        ariaComp.of(ariaExtension(props.ariaLabel)),
        languageComp.of([]),
        ...editableExtensions(props.disabled),
        EditorView.updateListener.of((update) => {
          if (update.docChanged && !applyingExternal) {
            emit('update:modelValue', update.state.doc.toString())
          }
        }),
      ],
    }),
    parent: rootEl.value,
  })
  disposeThemeObserver = observeAppDarkTheme((dark) => {
    if (disposed || !view) return
    view.dispatch({ effects: themeComp.reconfigure(githubHighlightTheme(dark)) })
  })
  void applyLanguage(props.format, props.modelValue ?? '')
})

watch(() => props.disabled, (disabled) => {
  view?.dispatch({
    effects: [
      editableComp.reconfigure(EditorView.editable.of(!disabled)),
      readOnlyComp.reconfigure(EditorState.readOnly.of(disabled)),
    ],
  })
})

watch(() => props.format, (format) => {
  void applyLanguage(format, view?.state.doc.toString() ?? props.modelValue ?? '')
})

watch(() => props.ariaLabel, (label) => {
  view?.dispatch({
    effects: ariaComp.reconfigure(ariaExtension(label)),
  })
})

// 外部 modelValue 变化（重载 / 切换策略）且不同于当前文档 → 替换文档；
// 用户输入引发的 update:modelValue 回流时两者已相同，不会重复派发。
watch(() => props.modelValue, (value) => {
  if (!view) return
  const next = value ?? ''
  if (next === view.state.doc.toString()) return
  applyingExternal = true
  try {
    view.dispatch({ changes: { from: 0, to: view.state.doc.length, insert: next } })
  } finally {
    applyingExternal = false
  }
})

onBeforeUnmount(() => {
  disposed = true
  languageSeq += 1
  disposeThemeObserver?.()
  disposeThemeObserver = null
  view?.destroy()
  view = null
})
</script>

<template>
  <div
    ref="rootEl"
    class="strategy-config-editor"
    data-test="strategy-config-editor"
    :data-language="effectiveLanguage"
  ></div>
</template>

<style scoped>
.strategy-config-editor {
  min-height: 240px;
  max-height: 50vh;
  overflow: auto;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-md);
  background: var(--bg-base-secondary);
  color: var(--text-default);
}

.strategy-config-editor :deep(.cm-editor) {
  min-height: 240px;
  background: transparent;
  color: var(--text-default);
}

.strategy-config-editor :deep(.cm-scroller) {
  font-family: var(--code-editor-font-family);
  font-size: var(--code-editor-font-size);
  line-height: var(--code-editor-line-height);
}

.strategy-config-editor :deep(.cm-gutters) {
  border-right: 1px solid var(--border-neutral-l1);
  background: var(--bg-base-tertiary);
  color: var(--text-tertiary);
}

.strategy-config-editor :deep(.cm-content) {
  caret-color: var(--text-default);
}
</style>
