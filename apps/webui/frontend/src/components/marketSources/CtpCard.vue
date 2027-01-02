<script setup lang="ts">
import { ref, computed } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import Modal from '@/components/shared/Modal.vue'
import TimePicker from '@/components/shared/TimePicker.vue'
import StatusIndicator from '@/components/shared/StatusIndicator.vue'
import { processStateText, processStateColor } from '@/composables/useProcessState'
import { mdLastErrorText, type MdLastErrorView } from '@/composables/marketSourceView'
import { useFieldId } from '@/composables/useFieldId'
import { useMarketSourcesStore } from '@/stores/marketSources'
import type { MarketSourceView } from '@/stores/marketSources'
import type { SubscribeParamsBody, ShmConfigPatch } from '@/api/marketSources'
import LoginPanel from './LoginPanel.vue'
import ScheduleManager from './ScheduleManager.vue'
import BrokerCard from './BrokerCard.vue'

// CtpCard 接收 MarketSource (契约 md-config ui_card 机制)
// CTP 大类专用卡片壳: 头部 + 登录/时段/经纪商各子组件 + 删除 + 添加经纪商 Modal
// 卡片体拆分为 4 子组件 (LoginPanel/ScheduleManager/BrokerCard/FrontendTable)
// 全局 error toast 由 MarketSourcesView 统一 watch store.error 处理, 卡片内不重复
const props = defineProps<{ source: MarketSourceView }>()
const store = useMarketSourcesStore()
const src = computed(() => props.source)

// label↔控件配对（#233）：id 按组件实例前缀生成，多个行情源卡片同页并存不会撞。
// TimePicker 根节点是 div、可标注元素是内部 button，故其 id 走 prop 传入
const fieldId = useFieldId()

// ===== Add broker modal (F-C10: name 创建后不可改 + broker_id/account_id/password/product_info) =====
const brokerModalOpen = ref(false)
const brokerModalSourceId = ref<number | null>(null)
const newBrokerName = ref('')
const newBrokerBrokerId = ref('')
const newBrokerAccountId = ref('')
const newBrokerPassword = ref('')
const newBrokerProductInfo = ref('')
const brokerSubmitting = ref(false)

function openBrokerModal(sourceId: number): void {
  brokerModalSourceId.value = sourceId
  newBrokerName.value = ''
  newBrokerBrokerId.value = ''
  newBrokerAccountId.value = ''
  newBrokerPassword.value = ''
  newBrokerProductInfo.value = ''
  brokerModalOpen.value = true
}

function closeBrokerModal(): void {
  brokerModalOpen.value = false
  brokerModalSourceId.value = null
  newBrokerName.value = ''
  newBrokerBrokerId.value = ''
  newBrokerAccountId.value = ''
  newBrokerPassword.value = ''
  newBrokerProductInfo.value = ''
  brokerSubmitting.value = false
}

// ===== 经纪商手风琴: 同一时刻只展开一个; 全部默认折叠, 仅由点击头部手动展开 =====
const expandedBroker = ref<string | null>(null)

function toggleBroker(name: string): void {
  expandedBroker.value = expandedBroker.value === name ? null : name
}

/// F-C10: 失败时保持 Modal 打开, 成功时关闭 (不乐观添加, 等 WS 推送)
async function confirmAddBroker(): Promise<void> {
  if (!brokerModalSourceId.value || !newBrokerName.value.trim()) return
  brokerSubmitting.value = true
  try {
    await store.addBroker(brokerModalSourceId.value, {
      name: newBrokerName.value.trim(),
      broker_id: newBrokerBrokerId.value.trim(),
      account_id: newBrokerAccountId.value.trim(),
      password: newBrokerPassword.value,
      product_info: newBrokerProductInfo.value.trim(),
    })
    closeBrokerModal()
  } catch {
    // 错误已由 store 设置 error 字段, 由 View 触发 toast; 保持 Modal 打开让用户修改后重试
    brokerSubmitting.value = false
  }
}

// ===== Header 辅助函数 =====
// 订阅统计配色: expected=0（无订阅需求）为中性; 有需求且未满足为告警
const subscribeClass = (s: MarketSourceView): string => {
  if (s.subscribeTotal === 0) return 'source-card__info-sub--ok'
  return s.subscribeCount === s.subscribeTotal
    ? 'source-card__info-sub--ok'
    : 'source-card__info-sub--warn'
}
// header 展示自动登录状态; 控件内状态见 LoginPanel
const autoLoginStatusText = (s: MarketSourceView): string =>
  s.autoLoginPending ? '切换中' : (s.auto_login ? '已启用' : '未启用')

// 契约 md-status 前端义务②：卡片持久展示「上次失败：message + 时间」。
// timestamp 为 Unix 秒，转本地时间；message 空时 mdLastErrorText 按 code 映射中文。
// timestamp<=0（非法/缺失）不展示时间，避免渲染 1970 时间。
const lastErrorTime = (e: MdLastErrorView): string =>
  e.timestamp > 0
    ? new Date(e.timestamp * 1000).toLocaleTimeString('zh-CN', { hour12: false })
    : ''
const lastErrorText = computed(() => {
  const e = src.value.lastLoginError
  if (!e) return ''
  const time = lastErrorTime(e)
  const text = `上次失败：${mdLastErrorText(e)}`
  return time ? `${text}（${time}）` : text
})
// 可选 tooltip：CTP ErrorID 仅 login_rejected 非 0，其余不给 title（避免误导）
const lastErrorTitle = (e: MdLastErrorView): string | undefined =>
  e.errorId ? `CTP 错误码：${e.errorId}` : undefined

// ===== 高级段（不常用且需专业知识的参数, 默认折叠）=====
// 含两组子配置: 订阅参数（契约 md-config SetSubscribeParams, 无状态保护, 缺失=保留旧值）+
// 行情通道（契约 shm SHM 通道配置, dzmd_* 通用层）。
// 行情通道: page_size_mb 启动后不可变（仅配置文件、启动前修改）→ 只读;
//           check_* 三字段失焦单字段提交; preload_points 行编辑（null 删除语义）。
// 前端不做范围校验: 修改多少就下发多少, 范围/类型由后端 validate() 校验,
// 非法值被拒后经 RTN 回推旧值同步 (契约 shm: interval ∈ [0,1440], pages ∈ [0,8], bytes ∈ [0, 2^40])
const advancedOpen = ref(false)
const shmCfg = computed(() => store.shmConfigs[src.value.source_name])
const preloadEntries = computed(() =>
  Object.entries(shmCfg.value?.preload_points ?? {})
    .sort(([a], [b]) => a.localeCompare(b)))

// check_* 三字段失焦单字段提交: 仅值改变/可序列化时才下发。
// 前端不做范围校验: 范围/类型由后端 validate() 校验, 非法值被拒后经 RTN 回推旧值同步
function onShmNumBlur(field: 'check_interval_min' | 'check_pages' | 'check_bytes', event: Event): void {
  const raw = (event.target as HTMLInputElement).value.trim()
  if (raw === '') return
  const parsed = Number(raw)
  if (!Number.isFinite(parsed)) return  // 非数字无法序列化, 忽略
  const old = shmCfg.value?.[field]
  if (old !== undefined && parsed === old) return
  // rethrow 型薄代理: blur 路径吞 rejection（错误已由 store.error → View toast 承载）
  store.setShmConfig(src.value.id, { [field]: parsed } as ShmConfigPatch).catch(() => {})
}

// 预加载点行内 pages/bytes 失焦: 从镜像读当前值拼完整 value 下发（递归合并按 key 覆盖）。
// 范围/类型由后端 validate() 校验, 非法值被拒后经 RTN 回推旧值同步
function onPreloadBlur(time: string, field: 'pages' | 'bytes', event: Event): void {
  const raw = (event.target as HTMLInputElement).value.trim()
  if (raw === '') return
  const parsed = Number(raw)
  if (!Number.isFinite(parsed)) return  // 非数字无法序列化, 忽略
  const cur = shmCfg.value?.preload_points[time]
  if (cur && parsed === cur[field]) return
  const next = { pages: cur?.pages ?? 0, bytes: cur?.bytes ?? 0, [field]: parsed }
  store.setShmConfig(src.value.id, { preload_points: { [time]: next } }).catch(() => {})
}

// 删除预加载点: 契约 shm 唯一合法 null 位置（preload_points 内 key 的 value=null）
function removePreloadPoint(time: string): void {
  store.setShmConfig(src.value.id, { preload_points: { [time]: null } }).catch(() => {})
}

// 添加预加载点 Modal（TimePicker 选 HH:MM + pages/bytes 输入）
const preloadModalOpen = ref(false)
const preloadTime = ref('08:45')
const preloadPages = ref('1')
const preloadBytes = ref('0')
const preloadError = ref<string | null>(null)

function openPreloadModal(): void {
  preloadTime.value = '08:45'
  preloadPages.value = '1'
  preloadBytes.value = '0'
  preloadError.value = null
  preloadModalOpen.value = true
}

async function confirmAddPreload(): Promise<void> {
  const time = preloadTime.value
  const pages = Number(preloadPages.value)
  const bytes = Number(preloadBytes.value)
  if (preloadEntries.value.some(([t]) => t === time)) {
    preloadError.value = '该时间点已存在'
    return
  }
  if (!Number.isFinite(pages) || !Number.isFinite(bytes) || preloadPages.value.trim() === '' || preloadBytes.value.trim() === '') {
    preloadError.value = '页数、字节需为有效数字'
    return
  }
  // 范围/类型由后端 validate() 校验, 非法值被拒后经 RTN 回推旧值同步
  try {
    await store.setShmConfig(src.value.id, { preload_points: { [time]: { pages, bytes } } })
    preloadModalOpen.value = false
  } catch {
    // 错误由 store error 字段承载（View 层 toast）；保持 Modal 打开
  }
}

// ===== 删除行情源二次确认（#204）=====
// remove 语义含 Stop 且会从启动配置持久移除网关段、不可撤销, 必须二次确认。
// 确认失败（HTTP 层）保持 Modal 打开, 错误经 store.error → MarketSourcesView toast。
const sourceDeleteModalOpen = ref(false)
const sourceDeleteSubmitting = ref(false)

function openSourceDeleteModal(): void {
  if (src.value.stopPending) return  // pending 期间不重入
  sourceDeleteSubmitting.value = false
  sourceDeleteModalOpen.value = true
}

function closeSourceDeleteModal(): void {
  if (sourceDeleteSubmitting.value) return  // 请求进行中不允许关闭: 失败时必须保留 Modal
  sourceDeleteModalOpen.value = false
}

async function confirmDeleteSource(): Promise<void> {
  if (sourceDeleteSubmitting.value) return  // 防重入
  sourceDeleteSubmitting.value = true
  try {
    await store.removeSource(src.value.id)
    // HTTP 成功: 卡片由 Remove RTN ack 移除, 这里先关 Modal（pending 态由卡片按钮承载）
    sourceDeleteSubmitting.value = false
    closeSourceDeleteModal()
  } catch {
    // 错误已由 store.error → MarketSourcesView toast; 保持 Modal 打开让用户重试
    sourceDeleteSubmitting.value = false
  }
}

// 订阅参数失焦提交: 值改变且满足契约范围才下发单字段 patch（契约 md-config 缺失=保留旧值）。
// 范围对照契约 md-config: batch_size > 0, delay_ms >= 0, interval_ms > 0, retry >= 0
// （与输入框 min 属性一致; 手输越界值前端拦截, 后端校验为最终防线）
type SubParamKey = 'subscribe_batch_size' | 'subscribe_batch_delay_ms'
  | 'sub_check_interval_ms' | 'sub_max_retry'
const SUB_PARAM_MIN: Record<SubParamKey, number> = {
  subscribe_batch_size: 1,
  subscribe_batch_delay_ms: 0,
  sub_check_interval_ms: 1,
  sub_max_retry: 0,
}
const subParamCurrent = (s: MarketSourceView, key: SubParamKey): number | null =>
  key === 'subscribe_batch_size' ? s.subscribeBatchSize
    : key === 'subscribe_batch_delay_ms' ? s.subscribeBatchDelayMs
    : key === 'sub_check_interval_ms' ? s.subCheckIntervalMs
    : s.subMaxRetry

function onSubParamBlur(s: MarketSourceView, key: SubParamKey, event: Event): void {
  const raw = (event.target as HTMLInputElement).value.trim()
  const old = subParamCurrent(s, key)
  if (raw === '') return                    // 清空不下发（无"删除参数"语义）
  const parsed = Number(raw)
  if (!Number.isInteger(parsed) || parsed < SUB_PARAM_MIN[key]) return  // 越界不下发
  if (old !== null && parsed === old) return // 值未改变不下发
  void store.setSubscribeParams(s.id, { [key]: parsed } as SubscribeParamsBody)
}
</script>

<template>
  <div class="source-card ds-card">
    <!-- Card Header: 展开/收起用 role=button + Enter/Space，键盘可达（#206）。
         不改原生 <button>：头部内含 block 级 div（__info / __meta-row / StatusIndicator），
         button 的内容模型只允许 phrasing content。 -->
    <div
      class="source-card__header"
      role="button"
      tabindex="0"
      :aria-expanded="src.expanded"
      @click="store.toggleExpand(src.id)"
      @keydown.enter.prevent="store.toggleExpand(src.id)"
      @keydown.space.prevent="store.toggleExpand(src.id)"
    >
      <span class="icon source-card__chevron" :class="{ 'is-expanded': src.expanded }" aria-hidden="true">
        <Icon name="arrow-right" :size="16" />
      </span>
      <div class="source-card__info">
        <span class="source-card__info-name">{{ src.display_name || src.source_name }}</span>
        <span class="source-card__info-meta">{{ src.source_name }}</span>
      </div>
      <div class="source-card__meta-row">
        <span class="source-card__info-meta">交易日：<span>{{ src.date }}</span></span>
        <span class="source-card__info-sub" :class="subscribeClass(src)">订阅：<span>{{ src.subscribeCount }}/{{ src.subscribeTotal }}</span></span>
        <span class="source-card__info-meta" :class="src.auto_login ? 'source-card__info-meta--auto-on' : 'source-card__info-meta--auto-off'">自动登录：<span>{{ autoLoginStatusText(src) }}</span></span>
        <span class="source-card__info-meta" :style="{ color: processStateColor(src.process_state) }">进程：<span>{{ processStateText(src.process_state) }}</span></span>
        <!-- 契约 md-status 前端义务②：持久展示上次登录/连接失败原因 + 时间；
             message 为空时按 code 映射中文，绝不展示 snake_case 机器码 -->
        <span
          v-if="src.lastLoginError"
          class="source-card__info-sub source-card__info-sub--warn"
          :title="lastErrorTitle(src.lastLoginError)"
        >{{ lastErrorText }}</span>
      </div>
      <StatusIndicator
        :current="src.progressView.current"
        :max="src.progressView.max"
        :min="src.progressView.min"
        :desc="src.progressView.desc"
        :idle-text="'未登录'"
        :loading-text="'登录中'"
        :done-text="'已登录'"
        :mini="true"
      />
    </div>

    <!-- Card Body -->
    <div v-if="src.expanded" class="source-card__body is-open">
      <LoginPanel :source="src" />
      <ScheduleManager :source="src" />

      <!-- ── 网关信息（契约 md-status CTP 类型只读状态，登录后由 RTN_MD_STATUS 填充；
               属 interface_type=ctp 范畴，xtp 等其他接口类型卡片自行设计展示）── -->
      <div class="card-section">
        <div class="card-section__row">
          <span class="card-section__title">网关信息</span>
        </div>
        <div class="gateway-info">
          <span class="gateway-info__item">API 版本：<span>{{ src.apiVersion || '—' }}</span></span>
          <span class="gateway-info__item">系统版本：<span>{{ src.sysVersion || '—' }}</span></span>
          <span class="gateway-info__item">登录时间：<span>{{ src.loginTime || '—' }}</span></span>
        </div>
      </div>

      <!-- ── 经纪商 ── -->
      <div class="card-section">
        <div class="card-section__row">
          <div class="card-section__title-group">
            <span class="card-section__title">经纪商</span>
          </div>
          <!-- F-C4: 添加经纪商不受状态保护 (只扩展候选列表, 不改变当前连接) -->
          <button class="ds-btn ds-btn--tertiary ds-btn--sm" type="button" @click="openBrokerModal(src.id)">
            添加经纪商
          </button>
        </div>
        <div class="card-section__body">
          <BrokerCard
            v-for="broker in src.brokers"
            :key="broker.name"
            :source="src"
            :broker="broker"
            :expanded="expandedBroker === broker.name"
            @toggle="toggleBroker(broker.name)"
          />
          <div v-if="src.brokers.length === 0" class="card-hint">
            暂无经纪商，点击"添加经纪商"创建
          </div>
        </div>
      </div>

      <!-- ── 高级（不常用且需专业知识的参数, 默认折叠）── -->
      <div class="card-section">
        <div class="card-section__row">
          <span class="card-section__title">高级</span>
          <button class="ds-btn ds-btn--tertiary ds-btn--sm" type="button" @click="advancedOpen = !advancedOpen">
            {{ advancedOpen ? '收起' : '展开' }}
          </button>
        </div>
        <template v-if="advancedOpen">
          <!-- ── 订阅参数（契约 md-config SetSubscribeParams，无状态保护，缺失字段保留旧值）── -->
          <div class="card-section__row">
            <span class="card-section__title">订阅参数</span>
            <span v-if="src.subscribeParamsPending" class="card-section__title">保存中…</span>
          </div>
          <div class="sub-params">
            <div class="sub-params__field">
              <label :for="fieldId('sub-batch-size')">每批订阅数</label>
              <div class="ds-input">
                <input :id="fieldId('sub-batch-size')" type="number" min="1" :value="src.subscribeBatchSize ?? ''"
                  :disabled="src.subscribeParamsPending"
                  @blur="onSubParamBlur(src, 'subscribe_batch_size', $event)">
              </div>
            </div>
            <div class="sub-params__field">
              <label :for="fieldId('sub-batch-delay-ms')">批间延迟(ms)</label>
              <div class="ds-input">
                <input :id="fieldId('sub-batch-delay-ms')" type="number" min="0" :value="src.subscribeBatchDelayMs ?? ''"
                  :disabled="src.subscribeParamsPending"
                  @blur="onSubParamBlur(src, 'subscribe_batch_delay_ms', $event)">
              </div>
            </div>
            <div class="sub-params__field">
              <label :for="fieldId('sub-check-interval-ms')">补订检查间隔(ms)</label>
              <div class="ds-input">
                <input :id="fieldId('sub-check-interval-ms')" type="number" min="1" :value="src.subCheckIntervalMs ?? ''"
                  :disabled="src.subscribeParamsPending"
                  @blur="onSubParamBlur(src, 'sub_check_interval_ms', $event)">
              </div>
            </div>
            <div class="sub-params__field">
              <label :for="fieldId('sub-max-retry')">补订最大重试</label>
              <div class="ds-input">
                <input :id="fieldId('sub-max-retry')" type="number" min="0" :value="src.subMaxRetry ?? ''"
                  :disabled="src.subscribeParamsPending"
                  @blur="onSubParamBlur(src, 'sub_max_retry', $event)">
              </div>
            </div>
          </div>

          <!-- ── 行情通道（契约 shm SHM 行情通道配置, dzmd_* 通用层）── -->
          <div class="card-section__row card-section__row--top-12">
            <span class="card-section__title">行情通道</span>
          </div>
          <div class="gateway-info">
            <span class="gateway-info__item" title="仅可通过配置文件修改，进程启动前生效（契约 shm）">
              页大小：<span>{{ shmCfg ? `${shmCfg.page_size_mb} MB` : '—' }}</span>
            </span>
            <label class="gateway-info__item" :for="fieldId('shm-check-interval')">周期检查间隔(分)：
              <span class="ds-input shm-num-input">
                <input :id="fieldId('shm-check-interval')" type="number" :value="shmCfg?.check_interval_min ?? ''"
                  :disabled="src.shmConfigPending" @blur="onShmNumBlur('check_interval_min', $event)">
              </span>
            </label>
            <label class="gateway-info__item" :for="fieldId('shm-check-pages')">检查预载页数：
              <span class="ds-input shm-num-input">
                <input :id="fieldId('shm-check-pages')" type="number" :value="shmCfg?.check_pages ?? ''"
                  :disabled="src.shmConfigPending" @blur="onShmNumBlur('check_pages', $event)">
              </span>
            </label>
            <label class="gateway-info__item" :for="fieldId('shm-check-bytes')">检查预载字节：
              <span class="ds-input shm-num-input">
                <input :id="fieldId('shm-check-bytes')" type="number" :value="shmCfg?.check_bytes ?? ''"
                  :disabled="src.shmConfigPending" @blur="onShmNumBlur('check_bytes', $event)">
              </span>
            </label>
          </div>
          <div class="preload-list">
            <div class="card-section__row card-section__row--top-8">
              <span class="card-section__title">预加载点</span>
              <button class="ds-btn ds-btn--tertiary ds-btn--sm" type="button" @click="openPreloadModal">添加</button>
            </div>
            <div v-for="[time, pt] in preloadEntries" :key="time" class="preload-item">
              <span class="preload-item__time">{{ time }}</span>
              <label class="preload-item__field" :for="fieldId(`preload-${time}-pages`)">页
                <span class="ds-input shm-num-input">
                  <input :id="fieldId(`preload-${time}-pages`)" type="number" :value="pt.pages"
                    :disabled="src.shmConfigPending" @blur="onPreloadBlur(time, 'pages', $event)">
                </span>
              </label>
              <label class="preload-item__field" :for="fieldId(`preload-${time}-bytes`)">字节
                <span class="ds-input shm-num-input">
                  <input :id="fieldId(`preload-${time}-bytes`)" type="number" :value="pt.bytes"
                    :disabled="src.shmConfigPending" @blur="onPreloadBlur(time, 'bytes', $event)">
                </span>
              </label>
              <button
                class="ds-btn ds-btn--tertiary ds-btn--sm ds-btn--icon ds-btn--danger-icon preload-item__remove"
                type="button"
                :disabled="src.shmConfigPending"
                :title="`删除预加载点 ${time}`"
                :aria-label="`删除预加载点 ${time}`"
                @click="removePreloadPoint(time)"
              >
                <Icon name="Delete" :size="14" />
              </button>
            </div>
            <div v-if="preloadEntries.length === 0" class="card-hint">无预加载点</div>
          </div>
        </template>
      </div>

      <button
        class="ds-btn ds-btn--danger-subtle source-card__delete"
        type="button"
        :disabled="src.stopPending"
        @click="openSourceDeleteModal"
      >
        <span v-if="src.stopPending" class="ds-btn__spinner"></span>
        {{ src.stopPending ? '停止中…' : '删除此行情源' }}
      </button>
    </div>

    <!-- ===== Add Broker Modal ===== -->
    <Modal :open="brokerModalOpen" title="添加经纪商" @close="closeBrokerModal">
      <div class="dialog-form">
        <div class="dialog-row">
          <label class="dialog-row__label" :for="fieldId('add-broker-name')">名称</label>
          <div class="ds-input dialog-row__control">
            <input :id="fieldId('add-broker-name')" v-model="newBrokerName" type="text" placeholder="例如：上海中期（创建后不可修改）">
          </div>
        </div>
        <div class="dialog-row">
          <label class="dialog-row__label" :for="fieldId('add-broker-broker-id')">BrokerID</label>
          <div class="ds-input dialog-row__control">
            <input :id="fieldId('add-broker-broker-id')" v-model="newBrokerBrokerId" type="text" placeholder="经纪商编号">
          </div>
        </div>
        <div class="dialog-row">
          <label class="dialog-row__label" :for="fieldId('add-broker-account-id')">账户 ID</label>
          <div class="ds-input dialog-row__control">
            <input :id="fieldId('add-broker-account-id')" v-model="newBrokerAccountId" type="text" placeholder="账户 ID">
          </div>
        </div>
        <div class="dialog-row">
          <label class="dialog-row__label" :for="fieldId('add-broker-password')">密码</label>
          <div class="ds-input dialog-row__control">
            <input :id="fieldId('add-broker-password')" v-model="newBrokerPassword" type="password" placeholder="密码">
          </div>
        </div>
        <div class="dialog-row">
          <label class="dialog-row__label" :for="fieldId('add-broker-product-info')">ProductInfo</label>
          <div class="ds-input dialog-row__control">
            <input :id="fieldId('add-broker-product-info')" v-model="newBrokerProductInfo" type="text" placeholder="客户端产品信息（可选）">
          </div>
        </div>
      </div>
      <template #footer>
        <button class="ds-btn ds-btn--secondary" type="button" @click="closeBrokerModal">取消</button>
        <button class="ds-btn ds-btn--primary" type="button"
          :disabled="brokerSubmitting || !newBrokerName.trim()"
          @click="confirmAddBroker">
          <span v-if="brokerSubmitting" class="ds-btn__spinner"></span>
          {{ brokerSubmitting ? '添加中…' : '确认' }}
        </button>
      </template>
    </Modal>

    <!-- ===== Add Preload Point Modal ===== -->
    <Modal :open="preloadModalOpen" title="添加预加载点" @close="preloadModalOpen = false">
      <div class="dialog-form">
        <div class="dialog-row">
          <label class="dialog-row__label" :for="fieldId('preload-time')">时间</label>
          <div class="dialog-row__control"><TimePicker :id="fieldId('preload-time')" v-model="preloadTime" /></div>
        </div>
        <div class="dialog-row">
          <label class="dialog-row__label" :for="fieldId('preload-pages')">预加载页数</label>
          <div class="ds-input dialog-row__control">
            <input :id="fieldId('preload-pages')" v-model="preloadPages" type="number" placeholder="页数">
          </div>
        </div>
        <div class="dialog-row">
          <label class="dialog-row__label" :for="fieldId('preload-bytes')">预加载字节</label>
          <div class="ds-input dialog-row__control">
            <input :id="fieldId('preload-bytes')" v-model="preloadBytes" type="number" placeholder="字节数">
          </div>
        </div>
        <div v-if="preloadError" class="dialog-row__error">{{ preloadError }}</div>
      </div>
      <template #footer>
        <button class="ds-btn ds-btn--secondary" type="button" @click="preloadModalOpen = false">取消</button>
        <button class="ds-btn ds-btn--primary" type="button" @click="confirmAddPreload">添加</button>
      </template>
    </Modal>
    <!-- ===== Delete Source Confirmation Modal (#204: 二次确认) ===== -->
    <Modal :open="sourceDeleteModalOpen" title="确认删除行情源" @close="closeSourceDeleteModal">
      <div class="confirm-message">
        确认删除行情源 <code class="mono confirm-message__code">{{ src.display_name || src.source_name }}</code> 吗？
        <div class="confirm-message__hint">
          删除后将停止行情进程，并从自动启动配置中移除该行情源，此操作不可撤销。
          <template v-if="src.process_state === 'Running'">当前运行中，将先停止进程。</template>
        </div>
      </div>
      <template #footer>
        <button class="ds-btn ds-btn--secondary" type="button" :disabled="sourceDeleteSubmitting" @click="closeSourceDeleteModal">取消</button>
        <button
          class="ds-btn ds-btn--danger"
          type="button"
          :disabled="sourceDeleteSubmitting || src.removePending"
          @click="confirmDeleteSource"
        >
          <span v-if="sourceDeleteSubmitting" class="ds-btn__spinner"></span>
          {{ sourceDeleteSubmitting ? '删除中…' : '删除' }}
        </button>
      </template>
    </Modal>
  </div>
</template>

<style scoped>
.source-card { margin-bottom: var(--spacer-12); overflow: hidden; color: var(--text-default); min-width: 0; }
.source-card__header { display: flex; align-items: center; gap: var(--spacer-12); padding: var(--spacer-16) var(--spacer-20); cursor: pointer; flex-wrap: nowrap; overflow-x: auto; }
.source-card__header:hover { background: var(--bg-overlay-l1); }
.source-card__chevron { transition: transform 0.2s ease; flex-shrink: 0; width: var(--icon-size-16); height: var(--icon-size-16); color: var(--icon-tertiary); }
.source-card__chevron.is-expanded { transform: rotate(90deg); }
.source-card__body { padding: 0 var(--spacer-20) var(--spacer-20); overflow-x: auto; }
.source-card__body.is-open { display: block; }

.source-card__info { display: flex; flex-direction: column; gap: var(--spacer-1); flex-shrink: 0; }
.source-card__info-name { font-weight: var(--font-weight-medium); color: var(--text-secondary); white-space: nowrap; }
.source-card__info-meta { font-size: var(--font-size-10); color: var(--text-tertiary); white-space: nowrap; }
/* 自动登录状态配色（原模板三元 :style，两条声明都是静态值，仅选中哪条由实例状态决定） */
.source-card__info-meta--auto-on { color: var(--status-success-default); }
.source-card__info-meta--auto-off { color: var(--status-alert-on-surface); }
.source-card__info-sub { font-size: var(--font-size-10); white-space: nowrap; }
.source-card__info-sub--ok { color: var(--text-tertiary); }
.source-card__info-sub--warn { color: var(--status-error-default); }
.source-card__meta-row { display: flex; align-items: center; gap: var(--spacer-12); flex-shrink: 1; flex-wrap: wrap; row-gap: var(--spacer-2); }

/* 尾部 LoginPanel/ScheduleManager 为独立子组件, 本组件内最后一个 .card-section 是高级段, 去掉底边框 */
.card-section { padding-bottom: var(--spacer-12); border-bottom: 1px solid var(--border-neutral-l1); margin-bottom: var(--spacer-12); }
.card-section:last-of-type { border-bottom: none; margin-bottom: 0; padding-bottom: 0; }
.card-section__row { display: flex; align-items: center; justify-content: space-between; gap: var(--spacer-12); margin-bottom: var(--spacer-8); }
/* 分组标题行（原内联 display:flex; align-items:center; gap:var(--spacer-8)） */
.card-section__title-group { display: flex; align-items: center; gap: var(--spacer-8); }
/* 分组行上方留白（原内联静态 style="margin-top: …"） */
.card-section__row--top-12 { margin-top: var(--spacer-12); }
.card-section__row--top-8 { margin-top: var(--spacer-8); }
.card-section__title { font-size: var(--body-sm-font-size); font-weight: var(--font-weight-medium); color: var(--text-default); }
.card-section__body { margin-top: var(--spacer-4); }
.card-hint { font-size: var(--body-sm-font-size); color: var(--text-tertiary); padding: var(--spacer-4) 0; }

/* 网关信息只读行 */
.gateway-info { display: flex; flex-wrap: wrap; gap: var(--spacer-4) var(--spacer-16); }
.gateway-info__item { font-size: var(--body-sm-font-size); color: var(--text-tertiary); white-space: nowrap; }
.gateway-info__item span { color: var(--text-secondary); font-variant-numeric: tabular-nums; }

/* 订阅参数网格 */
.sub-params { display: grid; grid-template-columns: repeat(auto-fit, minmax(180px, 1fr)); gap: var(--spacer-8) var(--spacer-16); }
.sub-params__field { display: flex; align-items: center; gap: var(--spacer-8); }
.sub-params__field label { font-size: var(--body-sm-font-size); color: var(--text-tertiary); flex-shrink: 0; }
.sub-params__field .ds-input { flex: 1; min-width: 0; }
.sub-params__field .ds-input input { font-family: var(--code-editor-font-family); font-variant-numeric: tabular-nums; }

/* 高级段: SHM 数字输入（内联紧凑字段）——皮肤与交互由共享 .ds-input 接管，本地只留几何/排版 hook */
.shm-num-input {
  display: inline-flex;
  vertical-align: middle;
  width: 72px;
  /* 桌面外高保持旧裸 input 实测的 18px（#1376 审查 B1）：1px 边框×2 + 1px 内边距×2 + normal 行高 */
  height: 18px;
  min-height: 18px;
  padding: var(--spacer-1) var(--spacer-4);
  border-radius: var(--radius-4);
  font-family: var(--code-editor-font-family);
  font-variant-numeric: tabular-nums;
  font-size: var(--body-sm-font-size);
  line-height: normal;
}
.preload-list { margin-top: var(--spacer-4); }
.preload-item { display: flex; align-items: center; gap: var(--spacer-8); height: 30px; padding: 0 var(--spacer-4); border-radius: var(--radius-6); }
.preload-item:hover { background: var(--bg-overlay-l1); }
.preload-item__time { font-family: var(--code-editor-font-family); font-variant-numeric: tabular-nums; font-size: var(--body-base-font-size); color: var(--text-default); min-width: 44px; }
.preload-item__field { display: inline-flex; align-items: center; gap: var(--spacer-4); font-size: var(--body-xs-font-size); color: var(--text-tertiary); }

/* 对话框错误提示（scoped 不跨组件, 本组件 Modal 自带） */
.dialog-row__error {
  font-size: var(--body-sm-font-size);
  color: var(--status-error-default);
  padding-left: var(--form-label-col-width); /* 与 control 列对齐 (label 宽度 + gap) */
}

.dialog-form { display: flex; flex-direction: column; gap: var(--spacer-12); }
.dialog-row { display: flex; align-items: center; gap: var(--spacer-12); }
.dialog-row__label { font-size: var(--body-sm-font-size); color: var(--text-tertiary); font-weight: var(--font-weight-medium); flex-shrink: 0; width: 110px; white-space: nowrap; }
.dialog-row__control { flex: 1; min-width: 0; }

/* Spinner: 复用全局 components.css 的 .ds-btn__spinner（P4 T4 去重复，统一 14px） */

/* ── #346：模板静态内联样式归位（只搬运不改值）── */
/* 预加载点删除按钮推到行尾（原内联 style="margin-left: auto"） */
.preload-item__remove { margin-left: auto; }

/* 卡片底部「删除此行情源」整行按钮（原内联 :style 三元组） */
.source-card__delete {
  width: 100%;
  margin-top: var(--spacer-16);
  justify-content: center;
}

/* 删除确认框正文（原内联 :style 静态声明） */
.confirm-message { color: var(--text-default); }
.confirm-message__code { font-weight: var(--font-weight-medium); }
.confirm-message__hint {
  margin-top: var(--spacer-8);
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
}

@media (max-width: 767.98px) {
  .source-card__header { gap: var(--spacer-8); padding: var(--spacer-12); }
  .source-card__body { padding: 0 var(--spacer-12) var(--spacer-12); }
  .card-section__row { flex-wrap: wrap; }
}

@media (pointer: coarse) {
  .shm-num-input { min-height: 44px; height: auto; }
}
</style>
