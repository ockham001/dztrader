<script lang="ts">
/**
 * 交易日展示格式（`YYYYMMDD` → `YYYY-MM-DD`）。
 *
 * 这里是**唯一实现**：交易日选择器展示的日期（下拉选项）都走它。#793 起委托/成交/持仓/资金
 * 四个列表 tab 的 meta 行已移除，#848 起结算单 tab 的「交易日 …」行也已删除——交易日统一由
 * 页面顶部选择器兼作显示，本文件的导出目前只剩它自己消费。各写一份 `slice` 拼接，某天改格式
 * 只改一处必然漏另一处。非法输入原样返回（不静默补零成别的日期——服务端已保证 `date` 是 8 位
 * 合法日期，这里只是展示兜底）。
 */
export function formatTradingDay(value: string | null | undefined): string {
  if (!value) return ''
  if (!/^\d{8}$/.test(value)) return value
  return `${value.slice(0, 4)}-${value.slice(4, 6)}-${value.slice(6, 8)}`
}
</script>

<script setup lang="ts">
/**
 * 交易日选择器（#737；基于既有 `shared/Dropdown`）。
 *
 * 为什么是下拉而不是日历控件（`DatePicker`）：本页只能查**交易库中有数据的交易日**
 * （来自 `GET /api/td/history/days`），日历控件无法表达「这些天没有数据」，而且它的
 * 值格式是 `YYYY-MM-DD`、需要自己来回转换。下拉的选项集就是服务端给的事实。
 *
 * label 显示 `YYYY-MM-DD`（人读），value 仍是协议口径 `YYYYMMDD`（请求参数原样使用）。
 */
import { computed } from 'vue'
import Dropdown from '@/components/shared/Dropdown.vue'
import type { DropdownItem } from '@/components/shared/Dropdown.vue'

const props = defineProps<{
  /** 可选交易日（降序，来自 /api/td/history/days） */
  days: string[]
  /** 当前选中交易日 YYYYMMDD；null = 尚未选中 */
  modelValue: string | null
}>()

const emit = defineEmits<{
  'update:modelValue': [value: string]
}>()

const items = computed<DropdownItem[]>(() => (
  props.days.map(day => ({ value: day, label: formatTradingDay(day) }))
))

function handleSelect(value: string | number): void {
  emit('update:modelValue', String(value))
}
</script>

<template>
  <Dropdown
    id="td-trading-day-select"
    class="td-day-select"
    data-test="td-trading-day-select"
    :items="items"
    :model-value="modelValue ?? undefined"
    placeholder="选择交易日"
    :disabled="days.length === 0"
    @update:model-value="handleSelect"
  />
</template>

<style scoped>
/* 触发器宽度固定：日期文本长度固定，避免不同交易日之间按钮宽度跳动
   （`.ds-dropdown` 全局是 width:100%，这里按实例收窄到日期所需宽度）。 */
.td-day-select {
  width: 150px;
}
</style>
