<script setup lang="ts">
/**
 * 导入预览面板（#823 / 契约 rest §2.12.3）：四类计数 + 可补字段 + 拒绝原因分类 + 拒绝明细。
 *
 * 纯展示组件（props → 模板，无请求、无 emit）：用户在这一步做「提交还是取消」的决定，
 * 因此数字要能被快速扫读（大号等宽数字 + 一句口径说明）；拒绝原因要能看到**分类计数 +
 * 具体字段 / 原始 code + 前 100 条明细**，而不是一行「拒绝 N」——具体成因由服务端词表
 * 与明细承载（前端不推断「是提供商的问题还是我们规则的问题」）。
 *
 * 口径以契约为准，不得自己改词：
 * - `fill` 在补缺模式 = 有字段可填的已存在行；覆盖模式 = 值将发生替换的已存在行；
 * - `reject_reasons[].code` 是固定词表，中文名由 `rejectReasonLabel` 映射；
 * - `rejects` 只有前 100 条，超出看分类计数（不得把它当全量明细）。
 */
import { computed } from 'vue'
import { formatTimestamp, rejectReasonLabel } from '@/composables/importWizard'
import type { ImportPreview } from '@/types/dataImport'

const props = defineProps<{
  /** 服务端重算的预览（每次读取详情都会更新） */
  preview: ImportPreview
  /** 导入模式 token：决定 `fill` 的口径文案（`fill_gaps` / `overwrite`） */
  mode: string
}>()

/** 四类计数：顺序与契约 §2.12.3 的叙述顺序一致（新增 / 可补 / 无变化 / 拒绝） */
const counts = computed(() => [
  {
    key: 'insert',
    label: '新增',
    value: props.preview.insert,
    desc: '库里没有、将新增的行',
  },
  {
    key: 'fill',
    label: '可补',
    value: props.preview.fill,
    desc: props.mode === 'overwrite'
      ? '已存在行中、值将被替换的行'
      : '已存在行中、有空字段可补的行',
  },
  {
    key: 'unchanged',
    label: '无变化',
    value: props.preview.unchanged,
    desc: '提供商数据与库里一致的行',
  },
  {
    key: 'reject',
    label: '拒绝',
    value: props.preview.reject,
    desc: '不会写入、按原因分类的行',
  },
])

/** 拒绝行数 > 0 时用警示色，0 时保持中性（0 不是问题，不该用红色制造错觉） */
const hasRejects = computed(() => props.preview.reject > 0)
</script>

<template>
  <div class="import-preview" data-test="import-preview">
    <ul class="import-preview__counts" aria-label="本次导入将产生的变化">
      <li
        v-for="item in counts"
        :key="item.key"
        class="import-preview__count"
        :class="[
          `import-preview__count--${item.key}`,
          { 'import-preview__count--zero': item.value === 0 },
        ]"
        :data-test="`import-preview-${item.key}`"
      >
        <span class="import-preview__count-label">{{ item.label }}</span>
        <span class="import-preview__count-value">{{ item.value }}</span>
        <span class="import-preview__count-unit">行</span>
        <span class="import-preview__count-desc">{{ item.desc }}</span>
      </li>
    </ul>

    <div class="import-preview__breakdown">
      <section class="import-preview__block" data-test="import-preview-fill-fields">
        <h3 class="import-preview__block-title">可补字段</h3>
        <p v-if="preview.fill_fields.length === 0" class="import-preview__empty">
          没有可补的字段（这次导入没有在已存在的行上找到可填的空字段）。
        </p>
        <ul v-else class="import-preview__rows">
          <li
            v-for="field in preview.fill_fields"
            :key="field.column"
            class="import-preview__row"
            :data-test="`import-preview-fill-field-${field.column}`"
          >
            <code class="import-preview__field">{{ field.column }}</code>
            <span class="import-preview__rows-count">{{ field.rows }} 行</span>
          </li>
        </ul>
      </section>

      <section class="import-preview__block" data-test="import-preview-reject-reasons">
        <h3 class="import-preview__block-title">拒绝原因分类</h3>
        <p v-if="preview.reject_reasons.length === 0" class="import-preview__empty">
          没有拒绝行（提供商这批数据都通过了校验）。
        </p>
        <ul v-else class="import-preview__rows">
          <li
            v-for="reason in preview.reject_reasons"
            :key="`${reason.code}-${reason.field ?? ''}`"
            class="import-preview__row"
            :data-test="`import-preview-reject-${reason.code}`"
          >
            <span class="import-preview__reason-label">{{ rejectReasonLabel(reason.code) }}</span>
            <code class="import-preview__field">{{ reason.code }}</code>
            <code v-if="reason.field" class="import-preview__field">{{ reason.field }}</code>
            <span class="import-preview__rows-count">{{ reason.rows }} 行</span>
          </li>
        </ul>
      </section>
    </div>

    <details
      v-if="hasRejects"
      class="import-preview__rejects"
      data-test="import-preview-rejects"
    >
      <summary class="import-preview__rejects-summary">
        拒绝明细（服务端最多回传前 100 条；共 {{ preview.reject }} 行被拒绝）
      </summary>
      <ul class="import-preview__rows import-preview__rejects-list">
        <li
          v-for="(reject, index) in preview.rejects"
          :key="`${reject.instrument_id}-${index}`"
          class="import-preview__row import-preview__row--reject"
          data-test="import-preview-reject-row"
        >
          <code class="import-preview__field">{{ reject.instrument_id }}</code>
          <span class="import-preview__reject-reason">{{ reject.reason }}</span>
        </li>
      </ul>
      <p v-if="preview.rejects.length < preview.reject" class="import-preview__hint">
        还有 {{ preview.reject - preview.rejects.length }} 行未列出，按上面的分类计数判断量级。
      </p>
    </details>

    <p class="import-preview__meta">
      预览基于库版本
      <code class="import-preview__token" :title="preview.market_version">{{ preview.market_version }}</code>
      （{{ formatTimestamp(preview.computed_at) }}）。
      提交时服务端会核对版本：库数据若在预览之后发生变化，会要求重新预览，不会基于过期预览写库。
    </p>
  </div>
</template>

<style scoped>
/* 四类计数：大号等宽数字便于扫读，四张卡等宽排列（窄屏自动折行） */
.import-preview__counts {
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: var(--spacer-12);
  margin: 0;
  padding: 0;
  list-style: none;
}

.import-preview__count {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-2);
  padding: var(--spacer-12) var(--spacer-16);
  background: var(--bg-base-secondary);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
}

/* 计数为 0 时整卡降低存在感：0 不是问题，不该和正数抢注意力 */
.import-preview__count--zero {
  opacity: 0.6;
}

.import-preview__count-label {
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
}

.import-preview__count-value {
  color: var(--text-default);
  font-family: var(--font-family-metric);
  font-size: var(--heading-2xl-font-size);
  line-height: var(--heading-2xl-line-height);
  font-weight: var(--heading-2xl-font-weight);
  font-variant-numeric: tabular-nums;
}

.import-preview__count--insert .import-preview__count-value {
  color: var(--status-success-default);
}

.import-preview__count--fill .import-preview__count-value {
  color: var(--status-primary-default);
}

.import-preview__count--reject .import-preview__count-value {
  color: var(--status-warning-default);
}

.import-preview__count--reject:not(.import-preview__count--zero) .import-preview__count-value {
  color: var(--status-error-default);
}

.import-preview__count-unit {
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.import-preview__count-desc {
  margin-top: var(--spacer-4);
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

/* 明细区：两列并排（可补字段 / 拒绝原因），窄屏由媒体查询折成一列 */
.import-preview__breakdown {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: var(--spacer-16);
  margin-top: var(--spacer-16);
}

.import-preview__block {
  padding: var(--spacer-12) var(--spacer-16);
  background: var(--bg-base-secondary);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
}

.import-preview__block-title {
  margin: 0 0 var(--spacer-8);
  color: var(--text-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
}

.import-preview__rows {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  margin: 0;
  padding: 0;
  list-style: none;
}

.import-preview__row {
  display: flex;
  align-items: baseline;
  flex-wrap: wrap;
  gap: var(--spacer-8);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

/* 列名 / 原因码用等宽：它们要能与 DB Browser、服务端日志逐字对照 */
.import-preview__field {
  color: var(--text-default);
  font-family: var(--code-terminal-font-family);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.import-preview__reason-label {
  color: var(--text-default);
}

.import-preview__rows-count {
  margin-left: auto;
  color: var(--text-secondary);
  font-family: var(--font-family-metric);
  font-variant-numeric: tabular-nums;
}

.import-preview__empty {
  margin: 0;
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.import-preview__rejects {
  margin-top: var(--spacer-16);
  padding: var(--spacer-12) var(--spacer-16);
  background: var(--bg-base-secondary);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
}

.import-preview__rejects-summary {
  color: var(--text-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
  cursor: pointer;
}

/* 明细最多 100 条：限高滚动，避免把「提交 / 取消」按钮推出视口 */
.import-preview__rejects-list {
  max-height: 240px;
  margin-top: var(--spacer-8);
  overflow-y: auto;
}

.import-preview__row--reject {
  align-items: flex-start;
}

.import-preview__reject-reason {
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.import-preview__hint,
.import-preview__meta {
  margin: var(--spacer-8) 0 0;
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.import-preview__meta {
  margin-top: var(--spacer-16);
}

.import-preview__token {
  color: var(--text-secondary);
  font-family: var(--code-terminal-font-family);
  word-break: break-all;
}

@media (max-width: 768px) {
  .import-preview__counts {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }

  .import-preview__breakdown {
    grid-template-columns: minmax(0, 1fr);
  }
}
</style>
