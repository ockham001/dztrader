<script setup lang="ts">
import { ref, reactive, watch, computed, onMounted } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import Modal from '@/components/shared/Modal.vue'
import TimePicker from '@/components/shared/TimePicker.vue'
import type { EventShmConfigPatch } from '@/api/settings'
import { formatBytes } from '@/composables/format'
import { useFieldId } from '@/composables/useFieldId'
import { useSettingsStore } from '@/stores/settings'
import { useToastStore } from '@/stores/toast'
import { useAuthStore } from '@/stores/auth'
import LogLevelControlTab from '@/components/logs/LogLevelControlTab.vue'

const store = useSettingsStore()
const toast = useToastStore()
const auth = useAuthStore()

// label↔控件配对（#233）：id 按组件实例前缀生成，避免同页多实例撞 id
const fieldId = useFieldId()

type SettingsTab = 'event' | 'webui' | 'master' | 'log'

/**
 * #847：系统设置对已登录用户开放（非管理员需要看到只读的「日志」页签，而不是被路由守卫
 * 静默重定向）。事件通道 / WebUI / 主进程是管理员配置面，非管理员不渲染；角色在会话中
 * 变化（admin → 普通用户）时回落到「日志」，避免继续停在无权访问的页签上。
 */
const tab = ref<SettingsTab>(auth.isAdmin ? 'event' : 'log')

watch(() => auth.isAdmin, (isAdmin) => {
  if (!isAdmin && tab.value !== 'log') tab.value = 'log'
})

onMounted(() => {
  // 两个 GET 端点服务端仅 admin（settings_controller.cpp），非管理员不发必然 403 的请求
  if (!auth.isAdmin) return
  store.loadMaster()
  store.loadWebui()
})

// ===== 事件通道 tab =====
// 每项修改即时下发主进程 (dzweb → SHM SET_EVENT_SHM_CONFIG → master 合并持久化),
// 对齐 CTP 行情通道: check_* 失焦单字段提交, preload_points 增删改即时提交, 无"保存配置"按钮。
// 前端不做范围校验: 修改多少就下发多少, 范围/类型由后端 validate() 严格校验,
// 非法值被拒后经 RTN_EVENT_SHM_CONFIG 回推旧值, WS 同步镜像回退 (唯一真相源在 master)。
type ShmCheckField = 'check_interval_min' | 'check_pages' | 'check_bytes'

// check_* 三字段失焦单字段提交: 仅值改变/可序列化时才下发
function onCheckBlur(field: ShmCheckField, event: Event): void {
  const raw = (event.target as HTMLInputElement).value.trim()
  if (raw === '') return
  const parsed = Number(raw)
  if (!Number.isFinite(parsed)) return  // 非数字无法序列化, 忽略
  const old = store.eventShmConfig?.[field]
  if (old !== undefined && parsed === old) return
  store.setEventShmConfig({ [field]: parsed } as EventShmConfigPatch)
}

// ===== 预加载点（对齐 CTP 行情通道: 行内编辑 + 添加/删除, 即时单操作提交）=====
const preloadEntries = computed(() =>
  Object.entries(store.eventShmConfig?.preload_points ?? {})
    .sort(([a], [b]) => a.localeCompare(b)))

// 行内 pages/bytes 失焦提交: 从镜像读当前值拼完整 value 下发（递归合并按 key 覆盖）
// 范围/类型由后端 validate() 校验, 非法值被拒后经 RTN 回推旧值同步
function onPreloadBlur(time: string, field: 'pages' | 'bytes', event: Event): void {
  const raw = (event.target as HTMLInputElement).value.trim()
  if (raw === '') return
  const parsed = Number(raw)
  if (!Number.isFinite(parsed)) return  // 非数字无法序列化, 忽略
  const cur = store.eventShmConfig?.preload_points[time]
  if (cur && parsed === cur[field]) return
  const next = { pages: cur?.pages ?? 0, bytes: cur?.bytes ?? 0, [field]: parsed }
  store.setEventShmConfig({ preload_points: { [time]: next } })
}

// 删除预加载点: 契约 shm 唯一合法 null 位置（preload_points 内 key 的 value=null）
function removePreloadPoint(time: string): void {
  store.setEventShmConfig({ preload_points: { [time]: null } })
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
  const ok = await store.setEventShmConfig({ preload_points: { [time]: { pages, bytes } } })
  // false = 防重入或下发失败, 保持 Modal 打开; 其余（成功/超时）关闭, 最终以 WS 回推为准
  if (ok !== false) preloadModalOpen.value = false
}

// ===== WebUI tab =====
const webuiForm = reactive({ token_ttl_sec: 3600, refresh_ttl_sec: 604800, notify_cache_size: 100 })
const webuiSaving = ref(false)

watch(() => store.webui, (w) => {
  if (!w) return
  webuiForm.token_ttl_sec = w.token_ttl_sec
  webuiForm.refresh_ttl_sec = w.refresh_ttl_sec
  webuiForm.notify_cache_size = w.notify_cache_size
}, { immediate: true })

/**
 * 是否有未保存改动（#207 C1）：与**生效镜像**逐字段按数值比较。
 * 无 dirty 时保存按钮禁用且不发请求——旧实现只按 `webuiSaving` 禁用，无改动也能点、
 * 会发一次 PUT 并提示「已保存」，与 SysmonConfigTab 的 dirty 判据不一致。
 * 镜像未到达（`store.webui === null`）时视为无改动（无从比较，保存也无意义）。
 */
const webuiDirty = computed(() => {
  const w = store.webui
  if (!w) return false
  return Number(webuiForm.token_ttl_sec) !== w.token_ttl_sec
    || Number(webuiForm.refresh_ttl_sec) !== w.refresh_ttl_sec
    || Number(webuiForm.notify_cache_size) !== w.notify_cache_size
})

/** 保存可用性：请求在途、镜像未到达、无改动 → 不可点（与 SysmonConfigTab 同形） */
const webuiSaveDisabled = computed(() => webuiSaving.value || !store.webui || !webuiDirty.value)

async function saveWebui(): Promise<void> {
  if (webuiSaveDisabled.value) return
  webuiSaving.value = true
  try {
    const ok = await store.setWebui({
      token_ttl_sec: Number(webuiForm.token_ttl_sec),
      refresh_ttl_sec: Number(webuiForm.refresh_ttl_sec),
      notify_cache_size: Number(webuiForm.notify_cache_size),
    })
    // 成功不弹 toast（ADR 0080 决策 4：保存成功是纯「请求已发出」，不构成系统状态；
    // 生效镜像刷新后表单 dirty 归零即是可见回执）。失败保留 toast.error。
    if (!ok) {
      toast.error('WebUI 配置保存失败')
    }
  } finally {
    webuiSaving.value = false
  }
}
</script>

<template>
  <div class="settings-view">
    <div class="page-header">
      <h1 class="page-title">系统设置</h1>
    </div>

    <div class="ds-tabs settings-view__tabs">
      <button v-if="auth.isAdmin" class="ds-tab" :class="{ 'is-active': tab === 'event' }" type="button" @click="tab = 'event'">事件通道</button>
      <button v-if="auth.isAdmin" class="ds-tab" :class="{ 'is-active': tab === 'webui' }" type="button" @click="tab = 'webui'">WebUI</button>
      <button v-if="auth.isAdmin" class="ds-tab" :class="{ 'is-active': tab === 'master' }" type="button" @click="tab = 'master'">主进程</button>
      <button class="ds-tab" :class="{ 'is-active': tab === 'log' }" type="button" @click="tab = 'log'">日志</button>
    </div>

    <!-- 事件通道 (契约 shm: page_size_mb 不可变; check_* 与 preload_points 可编辑, preload 内 null=删除) -->
    <div v-if="tab === 'event'" class="ds-card settings-view__card">
      <div class="ds-card__title">事件通道配置</div>
      <div v-if="store.eventShmConfig" class="settings-view__stack">
        <div class="cfg-row">
          <span class="cfg-label">页大小</span>
          <span>{{ store.eventShmConfig.page_size_mb }} MB</span>
          <span class="ds-tag ds-tag--warning">不可变，改配置文件重启生效</span>
        </div>
        <div class="cfg-row">
          <label class="cfg-label" :for="fieldId('check-interval-min')">周期检查间隔(分)</label>
          <div class="ds-input settings-view__num"><input :id="fieldId('check-interval-min')" type="number" :value="store.eventShmConfig.check_interval_min" :disabled="store.eventShmPending" @blur="onCheckBlur('check_interval_min', $event)"></div>
        </div>
        <div class="cfg-row">
          <label class="cfg-label" :for="fieldId('check-pages')">检查预载页数</label>
          <div class="ds-input settings-view__num"><input :id="fieldId('check-pages')" type="number" :value="store.eventShmConfig.check_pages" :disabled="store.eventShmPending" @blur="onCheckBlur('check_pages', $event)"></div>
        </div>
        <div class="cfg-row">
          <label class="cfg-label" :for="fieldId('check-bytes')">检查预载字节</label>
          <div class="ds-input settings-view__num"><input :id="fieldId('check-bytes')" type="number" :value="store.eventShmConfig.check_bytes" :disabled="store.eventShmPending" @blur="onCheckBlur('check_bytes', $event)"></div>
        </div>
        <div class="cfg-row">
          <span class="cfg-label">预加载点</span>
          <button class="ds-btn ds-btn--tertiary ds-btn--sm" type="button" :disabled="store.eventShmPending" @click="openPreloadModal">添加</button>
        </div>
        <div v-for="[time, pt] in preloadEntries" :key="time" class="cfg-row preload-row">
          <span class="cfg-label preload-time">{{ time }}</span>
          <label class="preload-field" :for="fieldId(`preload-${time}-pages`)">页
            <span class="ds-input shm-num-input">
              <input :id="fieldId(`preload-${time}-pages`)" type="number" :value="pt.pages"
                :disabled="store.eventShmPending" @blur="onPreloadBlur(time, 'pages', $event)">
            </span>
          </label>
          <label class="preload-field" :for="fieldId(`preload-${time}-bytes`)">字节
            <span class="ds-input shm-num-input">
              <input :id="fieldId(`preload-${time}-bytes`)" type="number" :value="pt.bytes"
                :disabled="store.eventShmPending" @blur="onPreloadBlur(time, 'bytes', $event)">
            </span>
          </label>
          <button
            class="ds-btn ds-btn--tertiary ds-btn--sm ds-btn--icon ds-btn--danger-icon settings-view__row-end"
            type="button"
            :disabled="store.eventShmPending"
            :title="`删除预加载点 ${time}`"
            :aria-label="`删除预加载点 ${time}`"
            @click="removePreloadPoint(time)"
          >
            <Icon name="Delete" :size="14" />
          </button>
        </div>
        <div v-if="preloadEntries.length === 0" class="cfg-row">
          <span class="cfg-label"></span>
          <span class="settings-view__empty">无预加载点</span>
        </div>
      </div>
      <div v-else class="settings-view__hint">等待 WebSocket 推送事件通道配置（dztraderd 未启动时不可见）</div>
    </div>

    <!-- WebUI (webui.json) -->
    <div v-if="tab === 'webui'" class="ds-card settings-view__card">
      <div class="ds-card__title">WebUI 配置</div>
      <div v-if="store.webui" class="settings-view__stack">
        <div class="cfg-row">
          <span class="cfg-label">监听地址</span>
          <span>{{ store.webui.server_listen }}:{{ store.webui.server_port }}</span>
          <span class="ds-tag ds-tag--warning">不可变，改配置文件重启生效</span>
        </div>
        <div class="cfg-row">
          <span class="cfg-label">JWT 密钥</span>
          <span>{{ store.webui.jwt_secret_set ? '已配置' : '未配置' }}</span>
          <span class="ds-tag ds-tag--warning">不可变，改配置文件重启生效</span>
        </div>
        <div class="cfg-row">
          <label class="cfg-label" :for="fieldId('webui-token-ttl-sec')">Token 有效期(秒)</label>
          <div class="ds-input settings-view__num"><input :id="fieldId('webui-token-ttl-sec')" v-model.number="webuiForm.token_ttl_sec" type="number" min="60" max="604800" :disabled="webuiSaving"></div>
        </div>
        <div class="cfg-row">
          <label class="cfg-label" :for="fieldId('webui-refresh-ttl-sec')">刷新令牌有效期(秒)</label>
          <div class="ds-input settings-view__num"><input :id="fieldId('webui-refresh-ttl-sec')" v-model.number="webuiForm.refresh_ttl_sec" type="number" min="3600" max="2592000" :disabled="webuiSaving"></div>
        </div>
        <div class="cfg-row">
          <label class="cfg-label" :for="fieldId('webui-notify-cache-size')">Notify 缓存条数</label>
          <div class="ds-input settings-view__num"><input :id="fieldId('webui-notify-cache-size')" v-model.number="webuiForm.notify_cache_size" type="number" min="0" max="1000000" :disabled="webuiSaving"></div>
          <span class="ds-tag ds-tag--warning">重启后生效</span>
        </div>
        <div class="cfg-row">
          <button
            class="ds-btn ds-btn--primary ds-btn--sm"
            type="button"
            data-test="webui-save"
            :disabled="webuiSaveDisabled"
            @click="saveWebui"
          >
            <span v-if="webuiSaving" class="ds-btn__spinner"></span>
            {{ webuiSaving ? '保存中...' : '保存配置' }}
          </button>
          <!-- #207 C1：无改动时禁用保存并明说原因（对齐 SysmonConfigTab 的「无改动」提示） -->
          <span v-if="!webuiDirty && !webuiSaving" class="webui-save-hint" data-test="webui-save-clean">无改动</span>
        </div>
      </div>
      <div v-else class="settings-view__hint">加载中...</div>
    </div>

    <!-- 主进程 (只读) -->
    <div v-if="tab === 'master'" class="ds-card settings-view__card">
      <div class="ds-card__title">主进程配置（dztraderd）</div>
      <div v-if="store.master" class="settings-view__stack">
        <div class="cfg-row">
          <span class="cfg-label">停止超时(秒)</span>
          <span>{{ store.master.single_stop_timeout_sec }}</span>
        </div>
        <div class="cfg-row">
          <span class="cfg-label">旧页保留页数</span>
          <span>{{ store.master.cleanup_max_page_count }}</span>
        </div>
        <div class="cfg-row">
          <span class="cfg-label">旧页保留时长(时)</span>
          <span>{{ store.master.cleanup_max_page_age_hours }}</span>
        </div>
        <div class="cfg-row">
          <span class="cfg-label">元数据文件大小</span>
          <span>{{ formatBytes(store.master.meta_file_size) }}</span>
        </div>
        <p class="settings-view__note">
          以上项当前仅支持人工修改 dztraderd.json 后重启 dztraderd 生效；UI 可编辑能力规划中。
        </p>
      </div>
      <div v-else class="settings-view__hint">加载中...</div>
    </div>

    <!-- 日志（#847：级别控制从日志页移入；逐进程改级别 + 逐行 Flush，无批量） -->
    <div v-if="tab === 'log'" class="ds-card settings-view__card settings-view__card--log">
      <div class="ds-card__title">日志级别控制</div>
      <LogLevelControlTab />
    </div>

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
  </div>
</template>

<style scoped>
.page-header {
  margin-bottom: var(--spacer-24);
}

/* 页面主标题（原内联 heading-xl 三元组 + 去默认 margin） */
.page-title {
  margin: 0;
  font-size: var(--heading-xl-font-size);
  line-height: var(--heading-xl-line-height);
  font-weight: var(--heading-xl-font-weight);
  color: var(--text-default);
}

/* 配置行: 标签(固定宽) + 值/输入, 水平居中 */
.cfg-row {
  display: flex;
  gap: var(--spacer-8);
  align-items: center;
}

.cfg-label {
  width: 180px;
  color: var(--text-secondary);
}

/* 预加载点行（对齐 CTP 行情通道: 行内数字输入 + 删除） */
.preload-row { min-height: 30px; }

.preload-time {
  width: 64px;
  color: var(--text-default);
  font-family: var(--code-editor-font-family);
  font-variant-numeric: tabular-nums;
}

.preload-field {
  display: inline-flex;
  align-items: center;
  gap: var(--spacer-4);
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

/* SHM 内联数值输入（#1376）：皮肤与交互由共享 .ds-input 接管，本地类只做几何/排版 hook
   （72px 紧凑数值字段、等宽数字）；触屏命中区见下方 coarse 覆盖。 */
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

/* 添加预加载点对话框 */
.dialog-form { display: flex; flex-direction: column; gap: var(--spacer-12); }
.dialog-row { display: flex; align-items: center; gap: var(--spacer-12); }
.dialog-row__label { font-size: var(--body-sm-font-size); color: var(--text-tertiary); font-weight: var(--font-weight-medium); flex-shrink: 0; width: 110px; white-space: nowrap; }
.dialog-row__control { flex: 1; min-width: 0; }
.dialog-row__error { font-size: var(--body-sm-font-size); color: var(--status-error-default); padding-left: var(--form-label-col-width); }

/* #207 C1：无改动提示（与 SysmonConfigTab 的「无改动」同一形态） */
.webui-save-hint { font-size: var(--body-sm-font-size); color: var(--text-tertiary); }

/* ── #346：模板静态内联样式归位（只搬运不改值）── */
.settings-view {
  flex: 1;
  overflow-y: auto;
  padding: var(--spacer-24);
}
.settings-view__tabs { margin-bottom: var(--spacer-16); }
/* 各 Tab 的配置卡片：内边距 + 阅读宽度上限（原内联 style="padding:…;max-width:640px"） */
.settings-view__card {
  padding: var(--spacer-16);
  max-width: 640px;
}
/* 日志页签是进程表格（四列），阅读宽度放宽以免横向滚动 */
.settings-view__card--log {
  max-width: 960px;
}
/* 配置项竖排容器（原内联 display:flex;flex-direction:column;gap:var(--spacer-12)） */
.settings-view__stack {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
}
/* 数字输入框固定宽度（原内联 style="width:120px" ×4） */
.settings-view__num { width: 120px; }
/* 行内推到最右（原内联 style="margin-left:auto"） */
.settings-view__row-end { margin-left: auto; }
/* 三级灰提示文案（原内联 color:var(--text-tertiary)） */
.settings-view__hint { color: var(--text-tertiary); }
.settings-view__empty {
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
}
.settings-view__note {
  margin: 0;
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
}

/* #1376：触屏（pointer: coarse）下紧凑数值字段恢复 44px 命中区。 */
@media (pointer: coarse) {
  .shm-num-input { min-height: 44px; height: auto; }
}
</style>
