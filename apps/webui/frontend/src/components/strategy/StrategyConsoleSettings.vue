<script setup lang="ts">
/**
 * 策略控制台保留设置（#1011，契约 rest §2.14「策略控制台保留配置」/ §4）：
 * - 登录用户可打开并只读查看当前生效四字段（含单位与含义说明）；镜像未就绪时展示
 *   加载 / 不可用态，不伪造数据；
 * - 仅 admin 可编辑四字段并保存：客户端校验正整数（空 / 非整数 / ≤0 给字段级错误、不发请求）；
 *   PUT 成功后进入 pending（HTTP 200 仅表示已写通道），以 WS `strategy_console_config` 为
 *   生效信号清除 pending；主进程拒绝/保留旧值时展示失败并保留原值信息；保存成功回填生效值；
 * - cleanup_interval_sec 低于 60 时提示主进程会钳为 60（请求按输入发，展示回推的生效值）；
 * - 关闭/重开以当前生效值为准（组件随 Modal 卸载重建，onMounted 从镜像回填并刷新）。
 */
import { computed, onMounted, reactive, ref, watch } from 'vue'
import { useFieldId } from '@/composables/useFieldId'
import { useAuthStore } from '@/stores/auth'
import {
  STRATEGY_CONSOLE_CONFIG_MIN_INTERVAL_SEC,
  useStrategiesStore,
} from '@/stores/strategies'
import type { StrategyConsoleConfig } from '@/types/api'

type ConsoleField = keyof StrategyConsoleConfig

interface ConsoleFieldDef {
  key: ConsoleField
  label: string
  unit: string
  hint: string
}

const FIELD_DEFS: readonly ConsoleFieldDef[] = [
  {
    key: 'max_rows_per_strategy',
    label: '单策略最多保留条数',
    unit: '条',
    hint: '每条策略的 I/O 历史超过此条数时删除最旧的记录（正整数）',
  },
  {
    key: 'max_age_days',
    label: '最长保留天数',
    unit: '天',
    hint: '超过此天数的 I/O 历史按记录时间（ts）删除（正整数）',
  },
  {
    key: 'max_total_rows',
    label: '全部策略最多保留条数',
    unit: '条',
    hint: '所有策略的 I/O 历史总数超过此值后按最旧优先删除（正整数）',
  },
  {
    key: 'cleanup_interval_sec',
    label: '清理间隔',
    unit: '秒',
    hint: '后台清理任务运行周期；主进程校验 >0，低于 60 秒会钳为 60 秒后生效（正整数）',
  },
]

const auth = useAuthStore()
const store = useStrategiesStore()
const fieldId = useFieldId()

const isAdmin = computed(() => auth.isAdmin)
/** 当前生效值（WS strategy_console_config / snapshot 镜像；或 GET 基线） */
const effective = computed<StrategyConsoleConfig | null>(() => store.consoleConfig)
const savingLocked = computed(() => store.consoleConfigSubmitting || store.consoleConfigPending)

const form = reactive<Record<ConsoleField, string>>({
  max_rows_per_strategy: '',
  max_age_days: '',
  max_total_rows: '',
  cleanup_interval_sec: '',
})
const errors = reactive<Record<ConsoleField, string>>({
  max_rows_per_strategy: '',
  max_age_days: '',
  max_total_rows: '',
  cleanup_interval_sec: '',
})
/** 用户是否改动过表单：未改动时镜像/刷新到达直接回填；保存结算后归零并回填生效值 */
const touched = ref(false)

function clearErrors(): void {
  for (const def of FIELD_DEFS) errors[def.key] = ''
}

/** 用当前生效值回填表单（关闭/重开、首次到达、保存成功后） */
function syncFormFromConfig(): void {
  const cfg = store.consoleConfig
  if (!cfg) return
  for (const def of FIELD_DEFS) form[def.key] = String(cfg[def.key])
  clearErrors()
}

function onInput(key: ConsoleField): void {
  touched.value = true
  errors[key] = ''
}

const POSITIVE_INT_RE = /^\d+$/

/** 单字段客户端校验（正整数）：返回错误文案，合法返回空串 */
function validateField(key: ConsoleField): string {
  const raw = form[key].trim()
  if (raw === '') return '不能为空，须为正整数'
  if (!POSITIVE_INT_RE.test(raw)) return '须为正整数'
  const n = Number(raw)
  if (!Number.isSafeInteger(n) || n <= 0) return '须为正整数（大于 0）'
  return ''
}

function validateAll(): boolean {
  let valid = true
  for (const def of FIELD_DEFS) {
    const message = validateField(def.key)
    errors[def.key] = message
    if (message) valid = false
  }
  return valid
}

function buildBody(): StrategyConsoleConfig {
  return {
    max_rows_per_strategy: Number(form.max_rows_per_strategy.trim()),
    max_age_days: Number(form.max_age_days.trim()),
    max_total_rows: Number(form.max_total_rows.trim()),
    cleanup_interval_sec: Number(form.cleanup_interval_sec.trim()),
  }
}

/** cleanup_interval_sec 低于 60 的钳制提示（请求仍按输入发） */
const intervalClampHint = computed(() => {
  const raw = form.cleanup_interval_sec.trim()
  if (!POSITIVE_INT_RE.test(raw)) return ''
  const n = Number(raw)
  if (n > 0 && n < STRATEGY_CONSOLE_CONFIG_MIN_INTERVAL_SEC) {
    return `低于 ${STRATEGY_CONSOLE_CONFIG_MIN_INTERVAL_SEC} 秒：主进程会钳为 ${STRATEGY_CONSOLE_CONFIG_MIN_INTERVAL_SEC} 秒后生效`
  }
  return ''
})

async function submit(): Promise<void> {
  if (!isAdmin.value || savingLocked.value) return
  touched.value = true
  if (!validateAll()) return
  await store.saveConsoleConfig(buildBody())
}

// 镜像首次到达/外部更新：用户未改动时回填
watch(
  () => store.consoleConfig,
  (cfg) => {
    if (cfg && !touched.value) syncFormFromConfig()
  },
)

// 保存结算（成功 / 失败 / 超时）：以服务端生效值为准回填表单（失败 = 保留旧值）
watch(
  () => store.consoleConfigFeedback?.phase,
  (phase) => {
    if (phase === 'success' || phase === 'failed') {
      touched.value = false
      syncFormFromConfig()
    }
  },
)

onMounted(() => {
  if (store.consoleConfig) syncFormFromConfig()
  // 读 GET /api/strategy-console/config 作首屏/刷新基线（任意已认证）
  void store.loadConsoleConfig()
})
</script>

<template>
  <div class="strategy-console-settings" data-test="console-config-settings">
    <p
      v-if="!isAdmin"
      class="strategy-console-settings__readonly-note"
      data-test="console-config-readonly-note"
    >
      仅管理员可修改保留设置，当前为只读查看
    </p>

    <!-- 镜像未就绪：加载态 / 不可用态（不伪造数据） -->
    <div
      v-if="effective === null && store.consoleConfigLoading"
      class="strategy-console-settings__state"
      role="status"
      data-test="console-config-loading"
    >
      正在加载保留配置…
    </div>
    <div
      v-else-if="effective === null"
      class="ds-alert ds-alert--warning strategy-console-settings__state"
      role="alert"
      data-test="console-config-unavailable"
    >
      <span>保留配置暂不可用：{{ store.consoleConfigLoadError ?? '等待主进程推送生效配置' }}</span>
      <button
        type="button"
        class="ds-btn ds-btn--secondary ds-btn--sm"
        :disabled="store.consoleConfigLoading"
        data-test="console-config-retry-btn"
        @click="store.loadConsoleConfig()"
      >
        重试
      </button>
    </div>

    <template v-else>
      <!-- 当前生效值（所有登录用户只读可见，含单位与含义） -->
      <section
        class="strategy-console-settings__effective"
        aria-label="当前生效值"
        data-test="console-config-effective"
      >
        <h3 class="strategy-console-settings__heading">当前生效值</h3>
        <p
          v-if="store.consoleConfigLoadError"
          class="strategy-console-settings__hint strategy-console-settings__hint--warn"
          role="alert"
          data-test="console-config-refresh-error"
        >
          刷新生效值失败（展示最近一次镜像值）：{{ store.consoleConfigLoadError }}
        </p>
        <dl class="strategy-console-settings__values">
          <div
            v-for="def in FIELD_DEFS"
            :key="def.key"
            class="strategy-console-settings__value-row"
          >
            <dt class="strategy-console-settings__value-label">
              {{ def.label }}（{{ def.unit }}）
            </dt>
            <dd class="strategy-console-settings__value-wrap">
              <span
                class="strategy-console-settings__value"
                data-test="console-config-effective-value"
                :data-field="def.key"
              >
                {{ effective[def.key] }}
              </span>
              <span class="strategy-console-settings__hint">
                {{ def.hint }}
              </span>
            </dd>
          </div>
        </dl>
      </section>

      <!-- admin：编辑四字段并保存 -->
      <form
        v-if="isAdmin"
        class="strategy-console-settings__form"
        data-test="console-config-form"
        @submit.prevent="submit"
      >
        <h3 class="strategy-console-settings__heading">修改保留设置</h3>
        <div
          v-for="def in FIELD_DEFS"
          :key="def.key"
          class="strategy-console-settings__row"
        >
          <label
            class="strategy-console-settings__label"
            :for="fieldId(`console-config-${def.key}`)"
          >
            {{ def.label }}（{{ def.unit }}）
          </label>
          <div class="strategy-console-settings__control">
            <div class="ds-input">
              <input
                :id="fieldId(`console-config-${def.key}`)"
                v-model="form[def.key]"
                type="text"
                inputmode="numeric"
                autocomplete="off"
                :disabled="savingLocked"
                :aria-invalid="errors[def.key] ? 'true' : undefined"
                :aria-describedby="fieldId(`console-config-${def.key}-hint`)"
                :data-test="`console-config-input-${def.key}`"
                @input="onInput(def.key)"
              />
            </div>
            <p
              :id="fieldId(`console-config-${def.key}-hint`)"
              class="strategy-console-settings__hint"
            >
              {{ def.hint }}
            </p>
            <p
              v-if="def.key === 'cleanup_interval_sec' && intervalClampHint"
              class="strategy-console-settings__hint strategy-console-settings__hint--warn"
              data-test="console-config-clamp-hint"
            >
              {{ intervalClampHint }}
            </p>
            <p
              v-if="errors[def.key]"
              class="strategy-console-settings__error"
              role="alert"
              :data-test="`console-config-error-${def.key}`"
            >
              {{ errors[def.key] }}
            </p>
          </div>
        </div>
        <div class="strategy-console-settings__actions">
          <button
            type="submit"
            class="ds-btn ds-btn--primary"
            :disabled="savingLocked"
            data-test="console-config-save-btn"
          >
            {{ savingLocked ? '保存中…' : '保存' }}
          </button>
        </div>
      </form>

      <!-- 保存结果反馈：pending / 成功 / 失败（失败时保留原生效值） -->
      <p
        v-if="store.consoleConfigFeedback
          && (store.consoleConfigFeedback.phase === 'submitting'
            || store.consoleConfigFeedback.phase === 'pending')"
        class="strategy-console-settings__feedback"
        role="status"
        data-test="console-config-pending"
      >
        {{ store.consoleConfigFeedback.message }}
      </p>
      <p
        v-else-if="store.consoleConfigFeedback?.phase === 'success'"
        class="strategy-console-settings__feedback strategy-console-settings__feedback--success"
        role="status"
        data-test="console-config-success"
      >
        {{ store.consoleConfigFeedback.message }}
      </p>
      <p
        v-else-if="store.consoleConfigFeedback?.phase === 'failed'"
        class="strategy-console-settings__feedback strategy-console-settings__feedback--failed"
        role="alert"
        data-test="console-config-error"
      >
        {{ store.consoleConfigFeedback.message }}
      </p>
    </template>
  </div>
</template>

<style scoped>
.strategy-console-settings {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-16);
}

.strategy-console-settings__readonly-note {
  margin: 0;
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.strategy-console-settings__state {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-12);
  color: var(--text-secondary);
}

.strategy-console-settings__heading {
  margin: 0 0 var(--spacer-8);
  font-size: var(--body-base-font-size);
  line-height: var(--body-base-line-height);
  font-weight: var(--font-weight-medium);
  color: var(--text-default);
}

.strategy-console-settings__values {
  display: grid;
  gap: var(--spacer-8);
  margin: 0;
}

.strategy-console-settings__value-row {
  display: flex;
  align-items: baseline;
  justify-content: space-between;
  gap: var(--spacer-12);
}

.strategy-console-settings__value-wrap {
  display: flex;
  flex-direction: column;
  align-items: flex-end;
  gap: var(--spacer-4);
  margin: 0;
  text-align: right;
}

.strategy-console-settings__value-label {
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.strategy-console-settings__value {
  margin: 0;
  color: var(--text-default);
  font-size: var(--body-base-font-size);
  line-height: var(--body-base-line-height);
  font-variant-numeric: tabular-nums;
}

.strategy-console-settings__form {
  display: grid;
  gap: var(--spacer-12);
}

.strategy-console-settings__row {
  display: grid;
  grid-template-columns: 160px minmax(0, 1fr);
  gap: var(--spacer-12);
  align-items: start;
}

.strategy-console-settings__label {
  padding-top: var(--spacer-4);
  color: var(--text-default);
  font-size: var(--body-base-font-size);
  line-height: var(--body-base-line-height);
  font-weight: var(--font-weight-medium);
}

.strategy-console-settings__control {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  min-width: 0;
}

.strategy-console-settings__hint {
  margin: 0;
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-console-settings__hint--warn {
  color: var(--status-warning-default);
}

.strategy-console-settings__error {
  margin: 0;
  color: var(--status-error-default);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.strategy-console-settings__actions {
  display: flex;
  justify-content: flex-end;
}

.strategy-console-settings__feedback {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.strategy-console-settings__feedback--success {
  color: var(--status-success-default);
}

.strategy-console-settings__feedback--failed {
  color: var(--status-error-default);
}

@media (max-width: 767.98px) {
  .strategy-console-settings__row {
    grid-template-columns: minmax(0, 1fr);
    gap: var(--spacer-4);
  }
}
</style>
