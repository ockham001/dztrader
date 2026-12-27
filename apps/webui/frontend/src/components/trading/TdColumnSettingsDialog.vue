<script setup lang="ts">
/**
 * 列设置对话框（#854）：委托表端到端打通的「列」入口面板；交易数据页其余表（#858 / #935）与
 * 仪表盘委托 / 资金两表（#1122，页面标识 `dashboard:orders` / `dashboard:funds`）复用同一组件，
 * 只换列数组与引导文案，不复制第二套实现。
 *
 * ## 为什么是对话框而不是浮层
 *
 * 面板内容是 15 行列清单 + 每行两个按钮，浮层放不下；而 `Modal` 的焦点陷阱、滚动锁、
 * `Esc` 只关最上层、body 滚动锁都是现成的（父规范 #842 的拍板）：选对话框 = 不重写这四条。
 *
 * ## 为什么有「上移 / 下移」按钮（不是可选项）
 *
 * WCAG 2.2 SC 2.5.7（Dragging Movements）要求拖动类操作必须有**单指针**的非拖动替代，
 * 且「只给键盘等效」明确不算通过。交易数据页五张表的数据行目前是逐列硬编码（拖动排序要先
 * 改成数据驱动，属独立一票），仪表盘三表（#1122 委托 / 资金 + #1177 持仓）虽然已数据驱动但也不提供拖拽排序，
 * 所以顺序调整只有这两个按钮这一种入口——它们是本设计的无障碍要求，不能当装饰删掉。
 *
 * ## 呈现与状态分离
 *
 * 本组件**只呈现与 emit**：可见性 / 顺序 / 宽度 / 恢复默认的裁决都在列状态对象
 * `composables/useTableColumnState`（一次读写、一处版本号）。行顺序 = 传入的**生效顺序**
 * （含被隐藏的列），所以勾掉一列不会让它从面板里消失——否则用户再也勾不回来。
 */
import Modal from '@/components/shared/Modal.vue'
import Icon from '@/components/shared/Icon.vue'
import type { TdListColumn } from '@/composables/tdListTab'

const props = withDefaults(defineProps<{
  /** 是否打开（受控；关闭路径由父组件决定） */
  open: boolean
  /** 生效顺序的全部列（含隐藏列），顺序即面板行顺序 */
  columns: readonly TdListColumn[]
  /** 用户偏好可见的列 key（复选框勾选态；与视口无关） */
  visibleKeys: readonly string[]
  /** 声明了 `hiddenBelow` 的列 key：窄屏下不渲染，行内给一句说明 */
  narrowHiddenKeys?: readonly string[]
  /** 当前是否有列宽覆盖（决定「重置列宽」是否可点） */
  hasWidthOverrides?: boolean
  /**
   * 面板顶部引导文案。缺省 = 交易数据页口径（含「导出始终包含全部列」）。
   * 仪表盘三表没有导出（#1122 / #1177），传入不含导出承诺的文案，避免面板撒谎。
   */
  intro?: string
}>(), {
  narrowHiddenKeys: () => [],
  hasWidthOverrides: false,
  intro: '勾选决定显示哪些列，用上移 / 下移调整顺序；修改立即生效，导出始终包含全部列。',
})

const emit = defineEmits<{
  close: []
  /** 切换某一列的显隐（父组件按当前状态取反） */
  'toggle-visible': [key: string]
  'move-up': [key: string]
  'move-down': [key: string]
  /** 重置列宽：清空宽度覆盖，回到默认自适应宽度 */
  'reset-widths': []
  /** 恢复默认：顺序 / 默认可见性（`defaultVisible`）/ 清空列宽（直接执行，撤销入口在 toast） */
  'restore-defaults': []
}>()

function isVisible(key: string): boolean {
  return props.visibleKeys.includes(key)
}

function isNarrowHidden(key: string): boolean {
  return props.narrowHiddenKeys.includes(key)
}
</script>

<template>
  <Modal :open="open" title="列设置" @close="emit('close')">
    <p class="td-columns__intro">{{ intro }}</p>
    <ul class="td-columns__list" data-test="td-column-settings-list">
      <li
        v-for="(column, index) in columns"
        :key="column.key"
        class="td-columns__row"
        :data-test="`td-column-row-${column.key}`"
      >
        <label class="ds-check td-columns__check">
          <input
            type="checkbox"
            :checked="isVisible(column.key)"
            :aria-label="`显示 ${column.label}`"
            :data-test="`td-column-visible-${column.key}`"
            @change="emit('toggle-visible', column.key)"
          >
          <span class="ds-check__box"></span>
        </label>
        <span class="td-columns__label">
          {{ column.label }}
          <span v-if="isNarrowHidden(column.key)" class="td-columns__narrow-hint">窄屏下不显示</span>
        </span>
        <button
          class="ds-btn ds-btn--tertiary ds-btn--icon ds-btn--sm"
          type="button"
          :disabled="index === 0"
          :aria-label="`上移 ${column.label}`"
          :data-test="`td-column-up-${column.key}`"
          @click="emit('move-up', column.key)"
        >
          <Icon name="arrow_up" :size="14" />
        </button>
        <button
          class="ds-btn ds-btn--tertiary ds-btn--icon ds-btn--sm"
          type="button"
          :disabled="index === columns.length - 1"
          :aria-label="`下移 ${column.label}`"
          :data-test="`td-column-down-${column.key}`"
          @click="emit('move-down', column.key)"
        >
          <Icon name="arrow_down" :size="14" />
        </button>
      </li>
    </ul>
    <template #footer>
      <button
        class="ds-btn ds-btn--tertiary ds-btn--sm"
        type="button"
        :disabled="!hasWidthOverrides"
        title="把所有列宽恢复为默认自适应宽度"
        data-test="td-column-reset-widths"
        @click="emit('reset-widths')"
      >重置列宽</button>
      <button
        class="ds-btn ds-btn--secondary ds-btn--sm"
        type="button"
        data-test="td-column-restore-defaults"
        @click="emit('restore-defaults')"
      >恢复默认</button>
      <button
        class="ds-btn ds-btn--primary ds-btn--sm"
        type="button"
        data-test="td-column-settings-close"
        @click="emit('close')"
      >关闭</button>
    </template>
  </Modal>
</template>

<style scoped>
.td-columns__intro {
  margin: 0 0 var(--spacer-12);
  font-size: var(--body-sm-font-size);
  color: var(--text-secondary);
}

.td-columns__list {
  display: flex;
  flex-direction: column;
  margin: 0;
  padding: 0;
  list-style: none;
}

/* 每行 = 复选框 + 列名 + 上移 / 下移；定高让 15 行读成一列而不是参差的文本块 */
.td-columns__row {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  min-height: var(--spacer-32);
  padding: var(--spacer-2) 0;
  border-bottom: 1px solid var(--border-neutral-l1);
}

.td-columns__row:last-child {
  border-bottom: none;
}

.td-columns__check {
  flex-shrink: 0;
}

.td-columns__label {
  flex: 1;
  min-width: 0;
  font-size: var(--body-sm-font-size);
  color: var(--text-default);
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

/* 窄屏默认隐藏的列：说明「勾选是用户偏好，窄屏仍不渲染」——面板不撒谎 */
.td-columns__narrow-hint {
  margin-left: var(--spacer-6);
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}
</style>
