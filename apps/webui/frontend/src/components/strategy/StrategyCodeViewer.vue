<script setup lang="ts">
/**
 * 策略文件只读 CodeMirror 6 预览（#1313，契约 rest §2.14「策略文件工作区」/ §4）。
 *
 * 由 StrategyFilePreview 以 defineAsyncComponent 懒加载（CodeMirror 6 只在打开文本文件时
 * 进入 chunk）。只读是硬约束：`EditorState.readOnly.of(true)` + `EditorView.editable.of(false)`，
 * 本组件不暴露编辑 / 回写能力，也不挂任何输入监听。
 *
 * 语言扩展按需懒加载（`loadStrategyFileLanguage` 内部逐个动态 import）；语言包加载失败
 * 降级为无高亮纯文本，不影响只读展示。内容变化替换文档；unmount 销毁 EditorView。
 *
 * #1373：语法高亮改用 GitHub Light/Dark HighlightStyle（与 DSH 代码查看器同款），随应用主题
 * （html.dark / html.light 或 system prefers-color-scheme）经 Compartment 切换；选区层主题
 * 消费 theme.css 的 --selection-bg / --selection-fg。只读 / 语言 / 内容语义不变。
 */
import { onBeforeUnmount, onMounted, ref, watch } from 'vue'
import { EditorView, basicSetup } from 'codemirror'
import { Compartment, EditorState, type Extension } from '@codemirror/state'
import {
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
  content: string
  language?: StrategyFileLanguage
  ariaLabel?: string
}>(), {
  language: 'plaintext',
  ariaLabel: '策略文件只读预览',
})

const rootEl = ref<HTMLElement | null>(null)
const languageComp = new Compartment()
const ariaComp = new Compartment()
const themeComp = new Compartment()
const effectiveLanguage = ref<StrategyFileLanguage>(props.language)

let view: EditorView | null = null
let languageSeq = 0
let disposed = false
let disposeThemeObserver: (() => void) | null = null

function ariaExtension(label: string): Extension {
  return EditorView.contentAttributes.of({ 'aria-label': label, 'aria-readonly': 'true' })
}

async function applyLanguage(language: StrategyFileLanguage): Promise<void> {
  const token = ++languageSeq
  effectiveLanguage.value = language
  let extension: Extension = []
  try {
    extension = await loadStrategyFileLanguage(language)
  } catch {
    extension = []
  }
  if (disposed || !view || token !== languageSeq) return
  view.dispatch({ effects: languageComp.reconfigure(extension) })
}

onMounted(() => {
  if (!rootEl.value) return
  view = new EditorView({
    state: EditorState.create({
      doc: props.content ?? '',
      extensions: [
        basicSetup,
        EditorView.lineWrapping,
        codeMirrorSelectionTheme,
        themeComp.of(githubHighlightTheme(isAppDarkTheme())),
        EditorState.readOnly.of(true),
        EditorView.editable.of(false),
        ariaComp.of(ariaExtension(props.ariaLabel)),
        languageComp.of([]),
      ],
    }),
    parent: rootEl.value,
  })
  disposeThemeObserver = observeAppDarkTheme((dark) => {
    if (disposed || !view) return
    view.dispatch({ effects: themeComp.reconfigure(githubHighlightTheme(dark)) })
  })
  void applyLanguage(props.language)
})

watch(() => props.content, (value) => {
  if (!view) return
  const next = value ?? ''
  if (next === view.state.doc.toString()) return
  view.dispatch({ changes: { from: 0, to: view.state.doc.length, insert: next } })
})

watch(() => props.language, (language) => {
  void applyLanguage(language)
})

watch(() => props.ariaLabel, (label) => {
  view?.dispatch({ effects: ariaComp.reconfigure(ariaExtension(label)) })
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
    class="strategy-code-viewer"
    data-test="strategy-code-viewer"
    data-readonly="true"
    :data-language="effectiveLanguage"
  ></div>
</template>

<style scoped>
.strategy-code-viewer {
  flex: 1;
  min-height: 0;
  overflow: auto;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-md);
  background: var(--bg-base-secondary);
  color: var(--text-default);
}

.strategy-code-viewer :deep(.cm-editor) {
  height: 100%;
  min-height: 0;
  background: transparent;
  color: var(--text-default);
}

.strategy-code-viewer :deep(.cm-scroller) {
  font-family: var(--code-editor-font-family);
  font-size: var(--code-editor-font-size);
  line-height: var(--code-editor-line-height);
  overflow: auto;
}

.strategy-code-viewer :deep(.cm-gutters) {
  border-right: 1px solid var(--border-neutral-l1);
  background: var(--bg-base-tertiary);
  color: var(--text-tertiary);
}

.strategy-code-viewer :deep(.cm-content) {
  caret-color: var(--text-default);
}
</style>
