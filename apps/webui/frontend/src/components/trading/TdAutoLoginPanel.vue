<script setup lang="ts">
/**
 * 交易接口的自动登录/登出排程编辑（契约 rest §2.10 / 契约 auto-login，ADR 0060 无关）。
 *
 * 与行情侧 `marketSources/ScheduleManager.vue` 的形态一致（同一套视觉与交互），
 * 但**数据源不同**：本组件吃 `useTdAccountsStore()` 的 `autoLogins` 镜像，只提交
 * `dztd_*` 网关的排程。刻意不复用行情侧组件——那个组件绑死 `useMarketSourcesStore()`
 * 与 `MarketSourceView` 类型，泛化会触及行情侧 3 个既有测试文件（#524「需实现时判断」）。
 * 两套控制在「逻辑复用」范围内（都是列表增删 + 时间选择），不构成能力重复：
 * 分别是两个接口类型的配置面，就像 md-config 与 td-config 是两份契约。
 *
 * 语义要点：
 * - **进程级**排程（一个网关一份），不是账户级——登出会断开该网关全部 session；
 * - 非乐观：提交后 pending 保持到 `RTN_AUTO_LOGIN` 到达（WS `auto_login` 推送）；
 * - `source=unavailable`（网关未运行/镜像未到）时不展示可编辑列表，只给提示。
 */
import { computed, ref } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import Modal from '@/components/shared/Modal.vue'
import TimePicker from '@/components/shared/TimePicker.vue'
import SyncSwitch from '@/components/shared/SyncSwitch.vue'
import { useFieldId } from '@/composables/useFieldId'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import type { TdAutoLoginSchedule } from '@/api/tdGateways'

const props = defineProps<{
  /** 网关进程名（`dztd_*`） */
  gateway: string
  /** 写权限（admin）；非 admin 只读 */
  canWrite: boolean
}>()

const store = useTdAccountsStore()
const fieldId = useFieldId()

const view = computed(() => store.autoLogins[props.gateway])
const pending = computed(() => store.autoLoginPending.has(props.gateway))
const unavailable = computed(() => !view.value || view.value.source === 'unavailable')
const schedules = computed<TdAutoLoginSchedule[]>(() => view.value?.schedules ?? [])
const enabled = computed<boolean>(() => view.value?.enabled ?? false)

/**
 * #850：删空自定义时段后的**常驻行内提示**（对齐行情侧 ScheduleManager 的同型形态）。
 * 空串 = 不显示；由提交侧返值驱动（仅「本次提交成功且提交后为空」才提示），不做 RTN 侧
 * 判断——否则网关每次上报都会提示。下一次删除 / 添加成功时清空。
 */
const restoreNoticeText = ref('')

/** 跨午夜：login_time > logout_time（契约 auto-login：会话区间跨自然日午夜） */
function isOvernight(sch: TdAutoLoginSchedule): boolean {
  return sch.login_time > sch.logout_time
}

// ===== 添加时段 =====
const modalOpen = ref(false)
const loginTime = ref('08:45')
const logoutTime = ref('15:45')
const modalError = ref<string | null>(null)

function openModal(): void {
  loginTime.value = '08:45'
  logoutTime.value = '15:45'
  modalError.value = null
  modalOpen.value = true
}

function validate(): string | null {
  // 与契约 AutoLoginConfig::validate_schedule 同口径（前端先挡，后端仍会权威校验）
  if (loginTime.value === logoutTime.value) {
    return '登录时间不能等于登出时间（会话区间必须非空）'
  }
  return null
}

async function submit(
  schedulesNext: TdAutoLoginSchedule[],
  enabledNext: boolean,
): Promise<boolean> {
  const ok = await store.setAutoLogin(props.gateway, {
    enabled: enabledNext,
    schedules: schedulesNext,
  })
  // 超时由 usePending 统一 toast；成功不弹本地 toast（ADR 0080 决策 4），
  // HTTP 失败写 store.error，由页面统一 error toast 承载（单一失败出口，不在此重复弹）
  return ok
}

async function addSchedule(): Promise<void> {
  const err = validate()
  if (err) {
    modalError.value = err
    return
  }
  const next = [
    ...schedules.value,
    { login_time: loginTime.value, logout_time: logoutTime.value },
  ]
  modalOpen.value = false
  const ok = await submit(next, enabled.value)
  // 新增成功后「已恢复默认排程」的旧提示不再成立，随首次成功提交清掉
  if (ok) restoreNoticeText.value = ''
}

async function removeSchedule(sch: TdAutoLoginSchedule): Promise<void> {
  restoreNoticeText.value = ''
  const next = schedules.value.filter(
    (s) => !(s.login_time === sch.login_time && s.logout_time === sch.logout_time),
  )
  const ok = await submit(next, enabled.value)
  // 契约 auto-login：`schedules: []` 的语义是**回落到网关内置默认排程**，不是清空。
  // 删掉最后一条后列表会「自己长回来」——必须给出**常驻行内提示**说明，否则用户会当成
  // 删除失败（#850，对齐行情侧 ScheduleManager；不用瞬态 toast，ADR 0080 决策 4）。
  if (ok && next.length === 0) restoreNoticeText.value = '已恢复网关内置默认排程'
}

/** #850：开关取 emitted 的新值（复选框语义），状态仍只由服务端回报后的 v-model 改变。 */
async function toggleEnabled(next: boolean): Promise<void> {
  await submit(schedules.value, next)
}
</script>

<template>
  <div class="td-auto-login">
    <div class="td-auto-login__hd">
      <span class="td-auto-login__title">自动登录 / 登出</span>
      <!-- 整组开关（组级操作）：与逐行删除分层——本区带分隔线，时段行归下方「自定义时段」分节。
           非 admin 只读：开关禁用并说明原因（与账户写按钮同口径）；提交期间由 SyncSwitch
           显示等待态且禁止重复触发（非乐观：只有 RTN 到达后 props 才变、checked 才跟随）。
           镜像未到（unavailable）时**不渲染开关**：一个未勾选的禁用开关也会被读成「当前关闭」，
           和下方「当前值未知」自相矛盾——不知道就不摆出状态。 -->
      <div v-if="!unavailable" class="td-auto-login__control">
        <span class="td-auto-login__state" data-test="td-auto-login-state">{{ enabled ? '已启用' : '未启用' }}</span>
        <SyncSwitch
          size="sm"
          :model-value="enabled"
          :pending="pending"
          :disabled="!canWrite"
          label="自动登录 / 登出"
          :title="!canWrite ? '仅管理员可修改排程' : ''"
          data-test="td-auto-login-toggle"
          @change="toggleEnabled"
        />
      </div>
    </div>

    <!-- 网关未运行 / 镜像未到：如实说「不知道」，不假装空排程 -->
    <div v-if="unavailable" class="td-auto-login__hint" data-test="td-auto-login-unavailable">
      网关未运行或尚未上报排程，当前值未知。启动网关后可查看与修改。
    </div>
    <template v-else>
      <div class="td-auto-login__body">
        <div class="td-auto-login__section-title">自定义时段</div>
        <div v-if="schedules.length > 0" class="td-auto-login__list">
          <div
            v-for="sch in schedules"
            :key="`${sch.login_time}-${sch.logout_time}`"
            class="td-auto-login__item"
          >
            <span class="td-auto-login__time">{{ sch.login_time }}</span>
            <span class="td-auto-login__arrow">→</span>
            <span class="td-auto-login__time">{{ sch.logout_time }}</span>
            <span
              v-if="isOvernight(sch)"
              class="td-auto-login__overnight"
              title="跨午夜时段：[登录,24:00) ∪ [00:00,登出)"
            >跨午夜</span>
            <button
              type="button"
              class="ds-btn ds-btn--tertiary ds-btn--sm ds-btn--icon ds-btn--danger-icon td-auto-login__remove"
              :disabled="!canWrite || pending"
              :title="`删除时段 ${sch.login_time}→${sch.logout_time}`"
              :aria-label="`删除时段 ${sch.login_time}→${sch.logout_time}`"
              @click="removeSchedule(sch)"
            >
              <Icon name="Delete" :size="14" />
            </button>
          </div>
        </div>
        <!-- #850：删空自定义时段后的**常驻行内提示**（替换同义的通用空态，避免两行说同一件事）。
             契约 auto-login：空数组表示**回落到网关内置默认排程**，不是「没有排程」——列表会
             由网关回报自己长回来，不说清会被当成删除失败（#530 M4 / ADR 0080 决策 4：不用 toast）。 -->
        <div
          v-if="restoreNoticeText"
          class="td-auto-login__notice"
          role="status"
          data-test="td-auto-login-restore-notice"
        >{{ restoreNoticeText }}</div>
        <div v-else-if="schedules.length === 0" class="td-auto-login__hint" data-test="td-auto-login-empty">
          无自定义时段（使用网关内置默认排程）
        </div>

        <button
          type="button"
          class="ds-btn ds-btn--tertiary ds-btn--sm td-auto-login__add"
          :disabled="!canWrite || pending"
          :title="!canWrite ? '仅管理员可修改排程' : ''"
          data-test="td-auto-login-add"
          @click="openModal"
        >添加时段</button>

        <!-- 交易日窗口说明：排程只在窗口内生效，用户需要知道这条边界 -->
        <div class="td-auto-login__note">
          仅交易日窗口内生效（周一 06:00 至周六 06:00）；窗口外不触发任何登录/登出。
        </div>
      </div>
    </template>

    <Modal :open="modalOpen" title="添加自动登录登出时段" @close="modalOpen = false">
      <div class="td-auto-login__form">
        <!-- 每个 TimePicker 各配一个程序化关联的 <label for> + 独立 fieldId
             （docs/development-checklist.md A9；形态与 marketSources/ScheduleManager.vue 一致）。
             TimePicker 的根不是原生控件（内部是 button），所以组件显式接收 `id` 并绑到那个
             button 上——`for` 才能解析到可标注元素（#233）。两个控件**必须**用不同 slug，
             否则同一弹窗里两个 label 指向同一个 button（第二个控件没有名字）。 -->
        <div class="td-auto-login__field">
          <label class="td-auto-login__label" :for="fieldId('td-auto-login-login-time')">登录时间</label>
          <TimePicker :id="fieldId('td-auto-login-login-time')" v-model="loginTime" />
        </div>
        <div class="td-auto-login__field">
          <label class="td-auto-login__label" :for="fieldId('td-auto-login-logout-time')">登出时间</label>
          <TimePicker :id="fieldId('td-auto-login-logout-time')" v-model="logoutTime" />
        </div>
        <div v-if="modalError" class="td-auto-login__error" role="alert">{{ modalError }}</div>
        <div class="td-auto-login__form-actions">
          <button type="button" class="ds-btn ds-btn--sm" @click="modalOpen = false">取消</button>
          <button
            type="button"
            class="ds-btn ds-btn--sm ds-btn--primary"
            data-test="td-auto-login-submit"
            @click="addSchedule"
          >添加</button>
        </div>
      </div>
    </Modal>
  </div>
</template>

<style scoped>
/* #1120：左聚布局（DESIGN.md「Auto-login and schedule editors」）——宽屏下区块有最大宽度，
   控件紧邻标题/时段行，不再被拉向两端 */
.td-auto-login {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-6);
  max-width: var(--auto-login-block-max-width);
}

.td-auto-login__hd {
  display: flex;
  align-items: center;
  justify-content: flex-start;
  gap: var(--spacer-8);
  /* #850：组级控件区与时段行分层——用分隔线交代「开关管整组、删除只管一行」，
     而不是靠两个各自贴边的控件暗示层级。 */
  padding-bottom: var(--spacer-6);
  border-bottom: 1px solid var(--border-neutral-l1);
}

.td-auto-login__control {
  display: inline-flex;
  align-items: center;
  gap: var(--spacer-6);
}

.td-auto-login__state {
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  color: var(--text-tertiary);
}

.td-auto-login__title {
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-secondary);
}

.td-auto-login__body {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-6);
}

/* 分节标题：把「整组开关」与「逐行删除」的层级写出来（不是只靠对齐方式） */
.td-auto-login__section-title {
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  color: var(--text-tertiary);
}

.td-auto-login__hint {
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  color: var(--text-tertiary);
}

.td-auto-login__notice {
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  color: var(--text-secondary);
}

.td-auto-login__list {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
}

/* #850：统一最小行高 + 悬停底色，对齐行情侧 ScheduleManager 的同型区块——
   鼠标停在哪一行、删除键对应哪一行一目了然。
   用 min-height 而不是 height：`pointer: coarse` 下删除按钮（.ds-btn--sm）会被抬到
   44px，固定 height 会让按钮上下溢出、相邻两行的命中区重叠（易误删邻行）；min-height
   在细指针下仍是 30px 的固定行高，触摸设备下行随按钮长高。 */
.td-auto-login__item {
  display: flex;
  align-items: center;
  gap: var(--spacer-6);
  min-height: 30px;
  padding: 0 var(--spacer-4);
  border-radius: var(--radius-6);
  font-size: var(--body-sm-font-size);
  font-variant-numeric: tabular-nums;
  transition: background 0.1s ease;
}

/* P5-T3 hover 规范：新 hover 包在 @media (hover: hover) 内，防触摸设备粘滞 hover */
@media (hover: hover) {
  .td-auto-login__item:hover {
    background: var(--bg-overlay-l1);
  }
}

.td-auto-login__time {
  color: var(--text-default);
}

.td-auto-login__arrow {
  color: var(--text-tertiary);
}

.td-auto-login__overnight {
  font-size: var(--font-size-10);
  color: var(--status-alert-default);
}

.td-auto-login__add {
  align-self: flex-start;
}

.td-auto-login__note {
  font-size: var(--font-size-10);
  line-height: var(--body-xs-line-height);
  color: var(--text-tertiary);
}

.td-auto-login__form {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
}

.td-auto-login__field {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  font-size: var(--body-sm-font-size);
  color: var(--text-secondary);
}

/* label 是块级文本标签，不带任何视觉差异（形态与 ScheduleManager 的 .dialog-row__label 一致） */
.td-auto-login__label {
  font-size: var(--body-sm-font-size);
  color: var(--text-secondary);
}

.td-auto-login__error {
  color: var(--status-error-default);
  font-size: var(--body-sm-font-size);
}

.td-auto-login__form-actions {
  display: flex;
  justify-content: flex-end;
  gap: var(--spacer-8);
}
</style>
