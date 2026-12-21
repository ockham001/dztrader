<script setup lang="ts">
/**
 * 安全 Markdown 渲染组件（#1008，契约 rest §2.14 / §4）。
 *
 * 模板**不使用 v-html 指令**（eslint vue/no-v-html 保持默认开启，无文件豁免）：
 * 唯一写入路径是 renderMarkdown(source) 的已消毒输出，经 ref + watchEffect 写入
 * 元素 innerHTML（原始 HTML 已转义、链接协议白名单、图片不输出 <img>，见 composables/markdown.ts）。
 */
import { ref, watchEffect } from 'vue'
import { renderMarkdown } from '@/composables/markdown'

const props = defineProps<{
  source: string
}>()

const rootEl = ref<HTMLElement | null>(null)

// flush: 'post' 确保挂载后 DOM ref 就绪，且 source 变化时在 DOM 更新后重新写入。
watchEffect(() => {
  const el = rootEl.value
  if (!el) return
  el.innerHTML = renderMarkdown(props.source)
}, { flush: 'post' })
</script>

<template>
  <div ref="rootEl" class="safe-markdown"></div>
</template>

<style scoped>
.safe-markdown {
  color: var(--text-default);
  font-size: var(--body-md-font-size);
  line-height: var(--body-md-line-height);
  overflow-wrap: anywhere;
}

.safe-markdown :deep(h1),
.safe-markdown :deep(h2),
.safe-markdown :deep(h3),
.safe-markdown :deep(h4),
.safe-markdown :deep(h5),
.safe-markdown :deep(h6) {
  margin: var(--spacer-16) 0 var(--spacer-8);
  font-family: var(--font-family-heading);
  font-weight: var(--font-weight-strong);
  color: var(--text-default);
}

.safe-markdown :deep(h1) {
  font-size: var(--heading-sm-font-size);
  line-height: var(--heading-sm-line-height);
}

.safe-markdown :deep(h2) {
  font-size: var(--heading-xs-font-size);
  line-height: var(--heading-xs-line-height);
}

.safe-markdown :deep(h3) {
  font-size: var(--heading-2xs-font-size);
  line-height: var(--heading-2xs-line-height);
}

.safe-markdown :deep(h4),
.safe-markdown :deep(h5),
.safe-markdown :deep(h6) {
  font-size: var(--heading-3xs-font-size);
  line-height: var(--heading-3xs-line-height);
}

.safe-markdown :deep(p) {
  margin: 0 0 var(--spacer-8);
}

.safe-markdown :deep(ul),
.safe-markdown :deep(ol) {
  margin: 0 0 var(--spacer-8);
  padding-left: var(--spacer-20);
}

.safe-markdown :deep(li) {
  margin: 0 0 var(--spacer-4);
}

.safe-markdown :deep(a) {
  color: var(--text-brand);
  text-decoration: underline;
}

.safe-markdown :deep(a:hover) {
  color: var(--text-brand-hover);
}

.safe-markdown :deep(a:focus-visible) {
  outline: var(--border-width-focus) solid var(--border-focus);
  outline-offset: 2px;
  border-radius: var(--radius-xs);
}

.safe-markdown :deep(strong) {
  font-weight: var(--font-weight-strong);
}

.safe-markdown :deep(code) {
  padding: var(--spacer-2) var(--spacer-4);
  border-radius: var(--radius-sm);
  background: var(--bg-base-secondary);
  font-family: var(--code-editor-font-family);
  font-size: var(--code-editor-font-size);
  line-height: var(--code-editor-line-height);
}

.safe-markdown :deep(pre) {
  margin: 0 0 var(--spacer-10);
  padding: var(--spacer-10);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-md);
  background: var(--bg-base-secondary);
  overflow-x: auto;
}

.safe-markdown :deep(pre code) {
  padding: 0;
  background: transparent;
  white-space: pre;
}

.safe-markdown :deep(blockquote) {
  margin: 0 0 var(--spacer-10);
  padding: var(--spacer-4) var(--spacer-12);
  border-left: 3px solid var(--border-neutral-l3);
  color: var(--text-secondary);
}

.safe-markdown :deep(blockquote p:last-child) {
  margin-bottom: 0;
}

.safe-markdown :deep(hr) {
  margin: var(--spacer-12) 0;
  border: none;
  border-top: 1px solid var(--border-neutral-l1);
}

.safe-markdown :deep(table) {
  margin: 0 0 var(--spacer-10);
  border-collapse: collapse;
}

.safe-markdown :deep(th),
.safe-markdown :deep(td) {
  padding: var(--spacer-6) var(--spacer-10);
  border: 1px solid var(--border-neutral-l1);
  text-align: left;
}

.safe-markdown :deep(th) {
  background: var(--bg-base-secondary);
  font-weight: var(--font-weight-medium);
}

.safe-markdown :deep(tr:nth-child(even) td) {
  background: var(--bg-base-tertiary);
}
</style>
