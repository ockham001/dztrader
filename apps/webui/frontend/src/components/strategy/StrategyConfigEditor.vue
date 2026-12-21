<script setup lang="ts">
/**
 * 策略配置 CodeMirror 6 编辑器（#1009，契约 rest §2.14「配置保存」）。
 *
 * 由 StrategyContentViewer 以 defineAsyncComponent 懒加载：CodeMirror 各包只在本组件模块
 * 内静态 import，打开配置 tab 且配置加载完成后才拉取，不进入路由主 bundle。
 *
 * - v-model（modelValue / update:modelValue）双向绑定文档文本；
 * - disabled 用 Compartment 重配 EditorView.editable / EditorState.readOnly（策略实时字段
 *   变为不可编辑时编辑器转只读，重新可编辑时恢复）；
 * - format（扩展名或格式名）决定 JSON / YAML 语法高亮，其它格式纯文本；
 * - 外部 modelValue 变化（重载 / 切换策略）且不同于当前文档时替换文档内容；
 * - unmount 时销毁 EditorView。
 */
import { onBeforeUnmount, onMounted, ref, watch } from 'vue'
import { EditorView, basicSetup } from 'codemirror'
import { Compartment, EditorState, type Extension } from '@codemirror/state'
import { json } from '@codemirror/lang-json'
import { yaml } from '@codemirror/lang-yaml'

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

const editableComp = new Compartment()
const readOnlyComp = new Compartment()
const languageComp = new Compartment()
const ariaComp = new Compartment()

let view: EditorView | null = null
// 外部同步文档时抑制 updateListener 回发（避免无意义的 v-model 往返）。
let applyingExternal = false

function editableExtensions(disabled: boolean): Extension[] {
  return [
    editableComp.of(EditorView.editable.of(!disabled)),
    readOnlyComp.of(EditorState.readOnly.of(disabled)),
  ]
}

/** 扩展名或格式名 → 语法高亮扩展；其它格式（toml / ini / txt 等）纯文本 */
function formatOf(value: string): string {
  const raw = value.trim().toLowerCase()
  if (!raw) return ''
  const name = raw.includes('/') ? raw.slice(raw.lastIndexOf('/') + 1) : raw
  const dot = name.lastIndexOf('.')
  return dot >= 0 ? name.slice(dot + 1) : name
}

function languageExtension(format: string): Extension {
  const ext = formatOf(format)
  if (ext === 'json') return json()
  if (ext === 'yaml' || ext === 'yml') return yaml()
  return []
}

function ariaExtension(label: string): Extension {
  return EditorView.contentAttributes.of({ 'aria-label': label })
}

onMounted(() => {
  if (!rootEl.value) return
  view = new EditorView({
    state: EditorState.create({
      doc: props.modelValue ?? '',
      extensions: [
        basicSetup,
        EditorView.lineWrapping,
        ariaComp.of(ariaExtension(props.ariaLabel)),
        languageComp.of(languageExtension(props.format)),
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
  view?.dispatch({
    effects: languageComp.reconfigure(languageExtension(format)),
  })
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
  view?.destroy()
  view = null
})
</script>

<template>
  <div
    ref="rootEl"
    class="strategy-config-editor"
    data-test="strategy-config-editor"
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
