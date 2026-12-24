<script setup lang="ts">
/**
 * 顶栏服务状态明细面板（#1127；DESIGN「Topbar service badges (MD / TD / STG)」）。
 *
 * 三枚徽章共用的唯一明细面板（共享 Modal）：按所选服务列出
 * - 进程状态：匹配到的进程名 / 中文状态（非正常态带级别标签）；无匹配进程时说明未知原因；
 * - 后端检查：`checks.{md,td,stg}` 的级别与 `issues` 中文文案；normal 说明「正常」，
 *   unknown 列出后端原因（无 issue 时给出兜底说明），首条载荷未到时说明不参与合并。
 *
 * 关闭（关闭按钮 / 遮罩 / Esc）由 Modal 的焦点陷阱负责把焦点还给触发徽章；
 * Topbar 的 close 处理另做一次显式还原兜底。Teleport 与视口/安全区规则由 Modal 统一承担。
 */
import Modal from '@/components/shared/Modal.vue'
import { LEVEL_TEXT, type ServiceDetailModel } from './topbarServiceState'

const props = defineProps<{
  open: boolean
  detail: ServiceDetailModel | null
}>()

const emit = defineEmits<{ close: [] }>()
</script>

<template>
  <Modal
    :open="props.open"
    :title="props.detail ? `${props.detail.name}（${props.detail.label}）状态明细` : '服务状态明细'"
    @close="emit('close')"
  >
    <div v-if="props.detail" class="topbar-detail" :data-service="props.detail.id">
      <div class="topbar-detail__summary" data-test="detail-status" :data-level="props.detail.level">
        <span class="topbar-detail__state" :class="`topbar-detail__state--${props.detail.level}`">
          {{ props.detail.levelText }}
        </span>
        <span class="topbar-detail__summary-text">{{ props.detail.summaryText }}</span>
      </div>

      <section class="topbar-detail__section" data-test="detail-process">
        <h3 class="topbar-detail__heading">进程状态</h3>
        <p
          v-if="props.detail.processRows.length === 0"
          class="topbar-detail__note"
          data-test="detail-process-reason"
        >
          进程状态未知：{{ props.detail.processUnknownReason }}
        </p>
        <template v-else>
          <p
            v-if="props.detail.processLevel === 'normal'"
            class="topbar-detail__note topbar-detail__note--normal"
            data-test="detail-process-normal"
          >
            正常
          </p>
          <ul class="topbar-detail__list" data-test="detail-process-rows">
            <li
              v-for="row in props.detail.processRows"
              :key="row.name"
              class="topbar-detail__item"
              data-test="detail-process-row"
              :data-process="row.name"
              :data-level="row.level"
            >
              <span class="topbar-detail__name">{{ row.name }}</span>
              <span class="topbar-detail__state-text">{{ row.stateText }}</span>
              <span
                v-if="row.level !== 'normal'"
                class="topbar-detail__tag"
                :class="`topbar-detail__tag--${row.level}`"
              >{{ row.levelText }}</span>
              <span
                v-if="row.reason"
                class="topbar-detail__reason"
                data-test="detail-process-message"
              >原因：{{ row.reason }}</span>
            </li>
          </ul>
        </template>
      </section>

      <section class="topbar-detail__section" data-test="detail-check">
        <h3 class="topbar-detail__heading">后端检查</h3>
        <p
          v-if="!props.detail.checkArrived"
          class="topbar-detail__note"
          data-test="detail-check-pending"
        >
          {{ props.detail.checkPendingReason }}
        </p>
        <template v-else>
          <p
            v-if="props.detail.checkNormal"
            class="topbar-detail__note topbar-detail__note--normal"
            data-test="detail-check-normal"
          >
            正常（无异常检查项）
          </p>
          <template v-else>
            <p class="topbar-detail__note" data-test="detail-check-level">
              后端检查：{{ props.detail.checkLevelText }}
            </p>
            <p
              v-if="props.detail.checkUnknownReason"
              class="topbar-detail__note"
              data-test="detail-check-unknown-reason"
            >
              {{ props.detail.checkUnknownReason }}
            </p>
            <ul
              v-if="props.detail.checkIssues.length > 0"
              class="topbar-detail__list"
              data-test="detail-check-issues"
            >
              <li
                v-for="issue in props.detail.checkIssues"
                :key="issue.key"
                class="topbar-detail__issue"
                data-test="detail-check-issue"
                :data-issue-key="issue.key"
                :data-issue-level="issue.level"
              >
                <span
                  class="topbar-detail__tag"
                  :class="`topbar-detail__tag--${issue.level}`"
                >{{ LEVEL_TEXT[issue.level] }}</span>
                <span class="topbar-detail__issue-text">{{ issue.text }}</span>
              </li>
            </ul>
          </template>
        </template>
      </section>
    </div>
  </Modal>
</template>

<style scoped>
.topbar-detail {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
}

.topbar-detail__summary {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: var(--spacer-8);
}

.topbar-detail__state {
  display: inline-flex;
  align-items: center;
  height: 22px;
  padding: 0 var(--spacer-8);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
  background: var(--bg-overlay-l2);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--body-sm-strong-font-weight);
}

.topbar-detail__state--normal {
  background: var(--status-success-surface-l1);
  color: var(--status-success-on-surface);
}

.topbar-detail__state--warn {
  background: var(--status-warning-surface-l1);
  color: var(--status-warning-on-surface);
}

.topbar-detail__state--danger {
  background: var(--status-error-surface-l1);
  color: var(--status-error-on-surface);
}

.topbar-detail__summary-text {
  color: var(--text-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.topbar-detail__section {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
  padding-top: var(--spacer-12);
  border-top: 1px solid var(--border-neutral-l1);
}

.topbar-detail__heading {
  margin: 0;
  color: var(--text-default);
  font-family: var(--body-sm-strong-font-family);
  font-size: var(--body-sm-strong-font-size);
  line-height: var(--body-sm-strong-line-height);
  font-weight: var(--body-sm-strong-font-weight);
}

.topbar-detail__list {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-6);
  margin: 0;
  padding: 0;
  list-style: none;
}

.topbar-detail__item {
  display: flex;
  align-items: baseline;
  flex-wrap: wrap;
  gap: var(--spacer-6);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.topbar-detail__name {
  color: var(--text-default);
  font-family: var(--font-family-mono);
}

.topbar-detail__issue {
  display: flex;
  align-items: baseline;
  gap: var(--spacer-6);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.topbar-detail__issue-text {
  flex: 1;
  min-width: 0;
  word-break: break-word;
}

.topbar-detail__reason {
  flex-basis: 100%;
  min-width: 0;
  color: var(--text-secondary);
  word-break: break-word;
}

.topbar-detail__note {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.topbar-detail__note--normal {
  color: var(--status-success-on-surface);
}

.topbar-detail__tag {
  display: inline-flex;
  align-items: center;
  flex-shrink: 0;
  height: 18px;
  padding: 0 var(--spacer-6);
  border-radius: var(--radius-4);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  font-weight: var(--font-weight-medium);
}

.topbar-detail__tag--warn {
  background: var(--status-warning-surface-l1);
  color: var(--status-warning-on-surface);
}

.topbar-detail__tag--danger {
  background: var(--status-error-surface-l1);
  color: var(--status-error-on-surface);
}

.topbar-detail__tag--unknown {
  background: var(--bg-overlay-l2);
  color: var(--text-secondary);
}
</style>
