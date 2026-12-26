<script setup lang="ts">
import { computed } from 'vue'
import { statusIndicatorState, statusIndicatorText } from '@/composables/statusIndicatorText'
import type { StatusIndicatorInput, StatusIndicatorState } from '@/composables/statusIndicatorText'

const props = withDefaults(defineProps<{
  current: number
  max?: number
  min?: number
  desc?: string // eslint-disable-line vue/require-default-prop -- 可选展示文本，不传即无描述，undefined 合法
  idleText?: string
  loadingText?: string
  doneText?: string
  failedText?: string
  /**
   * 失败态由调用方判定（#509）：md 没有失败态（登录失败停在中间值，ADR 0059 决策 1）；
   * td 的五个失败态停在 3/5/7/8/8（#790 起含持仓基准查询失败，与合约加载失败同格），
   * 判定在各自 composable 里。共享组件不懂业务词，
   * 只接收结论——`true` 时压过其余状态，徽章显示 failedText（默认「失败」）。
   */
  failed?: boolean
  mini?: boolean
}>(), {
  max: 1,
  min: 0,
  idleText: '未登录',
  loadingText: '登录中',
  doneText: '已登录',
  failedText: '失败',
  failed: false,
  mini: false,
})

/** 状态判定与文案推导的唯一实现见 `composables/statusIndicatorText`（资金表列宽 / title 共用） */
const input = computed<StatusIndicatorInput>(() => ({
  current: props.current,
  max: props.max,
  min: props.min,
  desc: props.desc,
  idleText: props.idleText,
  loadingText: props.loadingText,
  doneText: props.doneText,
  failedText: props.failedText,
  failed: props.failed,
}))

const state = computed<StatusIndicatorState>(() => statusIndicatorState(input.value))

const text = computed(() => statusIndicatorText(input.value))

const fillPercent = computed(() => {
  if (state.value !== 'loading') return null
  return ((props.current - props.min) / (props.max - props.min)) * 100
})

const isIndeterminate = computed(() => {
  return state.value === 'indeterminate'
})

const stateClass = computed(() => {
  return `ds-status--${state.value}`
})

const fillStyle = computed(() => {
  if (fillPercent.value !== null) {
    return { '--ds-status-fill': `${fillPercent.value}%` }
  }
  return {}
})
</script>

<template>
  <div
    class="ds-status"
    :class="[stateClass, { 'ds-status--mini': mini, 'ds-status--indeterminate': isIndeterminate }]"
    :style="fillStyle"
  >
    <span class="ds-status__text">{{ text }}</span>
    <div class="ds-status__progress">
      <span class="ds-status__progress-text">{{ text }}</span>
      <span class="ds-status__bar"><span class="ds-status__bar-fill"></span></span>
    </div>
  </div>
</template>
