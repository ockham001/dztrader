<script setup lang="ts">
/**
 * 数据管理页（#698 / 契约 rest §2.11 + §4）：schema 驱动、只读的「数据浏览器」tracer bullet。
 *
 * - 表清单 / 中文标签 / 列清单 / 主键标记 / 空态说明**全部来自**
 *   `GET /api/data-browser/tables`；前端零硬编码表名与列清单（新增可浏览表 = 后端注册表
 *   加一条，本页不改）。
 * - 标题右侧用既有 `shared/Dropdown` 选表（下拉表达「整页作用域」而非页内视图切换，
 *   因此不用横排 tab）；标题旁小字标**真实表名**，方便与 DB Browser 对照。
 * - 滚动条映射**数据库行号**：`items` 长度恒 = `total`（未加载项渲染骨架），总高 =
 *   total × 行高；松手后 `offset = floor(scrollTop / 行高)`，请求该段并填充对应行——
 *   不是按「已加载数组下标」滚动。
 * - 拖拽滚动条**松手才发**请求（滚动停顿 150 ms）：dzweb 只有单 IO 线程，连续触发会挤占
 *   交易数据列表的请求（契约 rest §4「为保护 dzweb 单 IO 线程」）。请求带序号，以最后一次
 *   查询为准（过期响应丢弃在 store）。
 * - `available:false`（行情库不可用）与 `available:true,total=0`（表为空）是**两个不同
 *   事实**，分别渲染、不得互相冒充；empty_hint 优先于通用空态（契约 rest §2.11/§4）。
 *
 * 为什么用 `scroll` + 150ms 防抖，而不用 RecycleScroller 的 `scroll-start`/`scroll-end`：
 * vue-virtual-scroller 3.x 的这两个事件在「可见区到达列表首/尾」时触发（不是指针松手时），
 * 用它发请求会在「拖到中间松手」时一次都不触发，无法满足本票 AC。
 */
import { computed, onBeforeUnmount, onMounted } from 'vue'
import { RecycleScroller } from 'vue-virtual-scroller'
import 'vue-virtual-scroller/dist/vue-virtual-scroller.css'
import Dropdown from '@/components/shared/Dropdown.vue'
import type { DropdownItem } from '@/components/shared/Dropdown.vue'
import Icon from '@/components/shared/Icon.vue'
import { useDataBrowserStore } from '@/stores/dataBrowser'
import type { DataBrowserColumn, DataBrowserRow } from '@/types/dataBrowser'

/** 行高固定 36px：RecycleScroller 用它算可视窗口，滚动条总高 = total × 行高 */
const ROW_HEIGHT = 36
/** 滚动停顿多久算「松手」：期间不发请求（契约 rest §4） */
const SCROLL_IDLE_MS = 150

const store = useDataBrowserStore()

/** 下拉选项全部来自注册表：值 = 真实表名，文案 = 中文标签 */
const tableOptions = computed<DropdownItem[]>(() => store.tables.map(table => ({
  value: table.name,
  label: table.label,
})))

/** 空态说明：注册表的 empty_hint 优先，缺省时回落到通用文案（契约 rest §2.11.2 / §4） */
const emptyHintText = computed<string>(() => store.emptyHintText || '当前表没有数据')

/** 滚动停顿计时器：每次 scroll 重置；卸载/切表时取消，避免卸载后仍发请求 */
let scrollIdleTimer: ReturnType<typeof setTimeout> | null = null

function cancelScrollIdle(): void {
  if (scrollIdleTimer !== null) {
    clearTimeout(scrollIdleTimer)
    scrollIdleTimer = null
  }
}

/** 滚动位置 → 数据库行号：floor(scrollTop / 行高)，clamp 到 [0, max(0, total-1)] */
function offsetAtScrollTop(scrollTop: number): number {
  const total = store.total ?? 0
  if (total <= 0) return 0
  return Math.max(0, Math.min(total - 1, Math.floor(scrollTop / ROW_HEIGHT)))
}

/** 滚动事件（拖拽/滚轮都会来）：只重置 150ms 计时器，**停顿后**才发一次请求 */
function handleScroll(event: Event): void {
  const element = (event.target ?? event.currentTarget) as HTMLElement | null
  if (!element) return
  const offset = offsetAtScrollTop(element.scrollTop)
  cancelScrollIdle()
  scrollIdleTimer = setTimeout(() => {
    scrollIdleTimer = null
    void store.loadRows(offset)
  }, SCROLL_IDLE_MS)
}

/** 选表：清掉待发的滚动请求，offset 归零与重拉第一页由 store 负责 */
function handleTableChange(value: string | number): void {
  cancelScrollIdle()
  void store.selectTable(String(value))
}

/** 列单元格类：文本左对齐、数值右对齐（类型来自列元数据，不猜列名） */
function isNumericColumn(column: DataBrowserColumn): boolean {
  return column.type !== 'text'
}

/**
 * 单元格文本：NULL 一律显示 `NULL`（空串与 NULL 可区分）。
 * 契约允许「空 / NULL」二选一，但同一页必须一致——这里是唯一格式化点。
 */
function formatCell(value: DataBrowserRow[string] | undefined): string {
  return value === null || value === undefined ? 'NULL' : String(value)
}

onMounted(() => { void store.init() })
onBeforeUnmount(() => { cancelScrollIdle() })
</script>

<template>
  <div class="data-view">
    <div class="page-header data-view__header">
      <div class="data-view__heading">
        <h1 class="data-view__title">数据管理</h1>
        <!-- 真实表名小字：与 DB Browser 对照用，值来自注册表 name 字段 -->
        <span
          v-if="store.selectedTableName"
          class="data-view__table-name"
          data-test="data-table-name"
        >{{ store.selectedTableName }}</span>
        <!-- 总行数只在「行情库可读」时出现：降级时没有任何行数事实，不得显示 0 行 -->
        <span
          v-if="!store.isDegraded && store.total !== null"
          class="data-view__total"
          data-test="data-total"
        >共 {{ store.total }} 行</span>
      </div>
      <Dropdown
        id="data-view-table-select"
        :items="tableOptions"
        :model-value="store.selectedTableName"
        placeholder="选择数据表"
        :disabled="store.tablesLoading || tableOptions.length === 0"
        data-test="data-table-select"
        @update:model-value="handleTableChange"
      />
    </div>

    <div
      v-if="store.tablesError"
      class="data-view__alert"
      role="alert"
      data-test="data-tables-error"
    >{{ store.tablesError }}</div>

    <div
      v-else-if="store.tablesLoading && store.tables.length === 0"
      class="data-view__status"
      data-test="data-loading"
    >加载中...</div>

    <!-- 降级（行情库不可用）：独立于空表；不渲染表格、不显示行数 -->
    <div
      v-else-if="store.isDegraded"
      class="data-view__degraded"
      role="status"
      data-test="data-degraded"
    >
      <Icon name="Tips" :size="14" />
      <span>{{ store.degradedText }}</span>
    </div>

    <!-- 空表（行情库可读且 total=0）：优先展示注册表的 empty_hint -->
    <div
      v-else-if="store.isEmpty"
      class="data-view__empty ds-empty"
      data-test="data-empty"
    >
      <div class="ds-empty__icon"><Icon name="Bar-list" :size="20" /></div>
      <p class="ds-empty__title">{{ store.selectedTable?.label ?? '当前表' }}为空</p>
      <p class="ds-empty__desc" data-test="data-empty-hint">{{ emptyHintText }}</p>
    </div>

    <div v-else class="data-view__table">
      <div
        v-if="store.rowsError"
        class="data-view__alert"
        role="alert"
        data-test="data-rows-error"
      >{{ store.rowsError }}</div>

      <!-- 列由 API 列元数据顺序渲染：不过滤、不重排（契约 rest §2.11.2） -->
      <div class="data-view__columns" data-test="data-columns">
        <span
          v-for="column in store.columns"
          :key="column.name"
          class="data-view__cell data-view__cell--head"
          :class="{ 'data-view__cell--num': isNumericColumn(column) }"
        >
          {{ column.name }}
          <span
            v-if="column.primary_key"
            class="data-view__pk"
            data-test="data-column-pk"
            title="主键"
            aria-label="主键"
          >主键</span>
        </span>
      </div>

      <div class="data-view__body">
        <!-- items 长度 = total：总高映射数据库行号；未加载项由默认插槽渲染骨架 -->
        <RecycleScroller
          class="data-view__scroller"
          :items="store.rows"
          :item-size="ROW_HEIGHT"
          key-field="index"
          @scroll="handleScroll"
        >
          <template #default="{ item }">
            <div class="data-view__row" data-test="data-row" :data-row-index="item.index">
              <span
                v-for="column in store.columns"
                :key="column.name"
                class="data-view__cell"
                :class="{ 'data-view__cell--num': isNumericColumn(column) }"
                :title="item.row !== null ? formatCell(item.row[column.name]) : undefined"
              >
                <template v-if="item.row !== null">{{ formatCell(item.row[column.name]) }}</template>
                <span v-else class="data-view__skeleton" data-test="data-skeleton" aria-hidden="true"></span>
              </span>
            </div>
          </template>
        </RecycleScroller>
      </div>
    </div>
  </div>
</template>

<style scoped>
.data-view {
  flex: 1;
  display: flex;
  flex-direction: column;
  min-height: 0;
  max-width: 1600px;
  width: 100%;
  margin: 0 auto;
  padding: var(--spacer-32) var(--spacer-24);
}

.page-header {
  margin-bottom: var(--spacer-24);
}

/* 页头：左「标题 + 真实表名 + 总行数」，右「选表下拉」 */
.data-view__header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: var(--spacer-8);
}

.data-view__heading {
  display: flex;
  align-items: baseline;
  flex-wrap: wrap;
  gap: var(--spacer-8);
}

.data-view__title {
  margin: 0;
  font-size: var(--heading-xl-font-size);
  line-height: var(--heading-xl-line-height);
  font-weight: var(--heading-xl-font-weight);
  color: var(--text-default);
}

/* 真实表名小字（等宽便于与 DB Browser 表名逐字对照） */
.data-view__table-name {
  font-family: var(--code-terminal-font-family);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-tertiary);
}

.data-view__total {
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-secondary);
  font-variant-numeric: tabular-nums;
}

/* 选表下拉定宽：表标签长度差异不推挤页头 */
.data-view__header :deep(.ds-dropdown) {
  width: 200px;
  flex-shrink: 0;
}

.data-view__status {
  padding: var(--spacer-48);
  text-align: center;
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
}

.data-view__alert {
  margin-bottom: var(--spacer-8);
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-error-default);
  border-radius: var(--radius-8);
  background: var(--status-error-surface-l1);
  color: var(--status-error-default);
  font-size: var(--body-sm-font-size);
}

/* 降级提示（行情库不可用）：与空表是**不同事实**，视觉与 data-test 都分开 */
.data-view__degraded {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-warning-default);
  border-radius: var(--radius-8);
  background: var(--status-warning-surface-l1);
  color: var(--status-warning-default);
  font-size: var(--body-sm-font-size);
}

/* 空表：纵向居中显示注册表下发的 empty_hint */
.data-view__empty {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  flex: 1;
  min-height: 0;
  gap: var(--spacer-4);
  text-align: center;
}

.data-view__table {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
  overflow: hidden;
}

/* 表头与行共用同一组单元格类：列宽对齐只靠这一份定义，不在行里另写 */
.data-view__columns,
.data-view__row {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: 0 var(--spacer-12);
  white-space: nowrap;
}

.data-view__columns {
  height: 32px;
  flex-shrink: 0;
  border-bottom: 1px solid var(--border-neutral-l1);
  background: var(--bg-base-secondary);
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
  font-weight: var(--font-weight-medium);
}

.data-view__body {
  flex: 1;
  min-height: 0;
  overflow: hidden;
}

.data-view__scroller {
  height: 100%;
}

.data-view__row {
  height: 36px;
  font-size: var(--body-sm-font-size);
  color: var(--text-default);
  font-variant-numeric: tabular-nums;
}

.data-view__row:hover {
  background: var(--bg-overlay-l1);
}

.data-view__cell {
  flex: 1 1 120px;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
}

.data-view__cell--num {
  text-align: right;
}

/* 主键标记：文案来自列元数据 primary_key（契约 rest §2.11.2），不是前端按列名猜 */
.data-view__pk {
  margin-left: var(--spacer-4);
  padding: 0 var(--spacer-4);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-4);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  color: var(--text-tertiary);
}

/* 未加载行的骨架：行高固定，骨架必须比行矮才不撑出滚动抖动 */
.data-view__skeleton {
  display: block;
  width: 60%;
  height: var(--spacer-10);
  border-radius: var(--radius-4);
  background: var(--bg-overlay-l2);
}
</style>
