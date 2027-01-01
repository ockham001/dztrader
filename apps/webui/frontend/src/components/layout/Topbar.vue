<script setup lang="ts">
import { computed, nextTick, onMounted, ref } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import ThemeDropdown from './ThemeDropdown.vue'
import TopbarMetricBadge from './TopbarMetricBadge.vue'
import TopbarServiceDetail from './TopbarServiceDetail.vue'
import NotifyDrawer from '@/components/shared/NotifyDrawer.vue'
import { UNAVAILABLE_TEXT, formatAge } from '@/composables/format'
import { processCategory } from '@/composables/processNaming'
import { clockProbeAgeSec, resolveClockThresholds } from '@/composables/sysmonClock'
import { ntpBadgeModel, type NtpBadgeModel } from '@/composables/topbarNtp'
import {
  resourceLevel,
  resourceLevelClass,
  type ResourceLevel,
} from '@/composables/useResourceLevel'
import { useWebSocket } from '@/composables/wsClient'
import { useProcessStore } from '@/stores/process'
import { useSystemAlertsStore } from '@/stores/systemAlerts'
import { useSysmonStore } from '@/stores/sysmon'
import { useNotifyStore } from '@/stores/notify'
import {
  buildServiceDetail,
  TOPBAR_SERVICE_DEFINITIONS,
  type ServiceDetailModel,
  type ServiceId,
} from './topbarServiceState'

const emit = defineEmits<{ toggleMobile: [] }>()

// #1305：移动抽屉关闭时 AppShell 通过 focusMenuToggle 把焦点归还到这里（顶栏汉堡按钮）
const mobileTriggerRef = ref<HTMLButtonElement | null>(null)

// 消息中心入口（ADR 0060 决策 6）：未读徽标 + 点击打开「查看全部」抽屉。
// 未读数纯前端内存（已读不是运维刚需，不为它加后端字段）。
const notifyStore = useNotifyStore()
const notifyDrawerOpen = ref(false)

// WebSocket connection status
const { connectionState } = useWebSocket()

const connStatus = computed<{ text: string; dotClass: string }>(() => {
  switch (connectionState.value) {
    case 'connected':
      return { text: '已连接', dotClass: 'topbar__conn-dot--success' }
    case 'connecting':
      return { text: '连接中...', dotClass: 'topbar__conn-dot--warning' }
    case 'reconnecting':
      return { text: '重连中...', dotClass: 'topbar__conn-dot--warning' }
    case 'failed':
      return { text: '连接失败', dotClass: 'topbar__conn-dot--error' }
    case 'disconnected':
    default:
      return { text: '已断开', dotClass: 'topbar__conn-dot--error' }
  }
})

// 顶栏资源区（#452 / ADR 0054）：三枚「图标 + 数值」常驻徽章 —— CPU → 内存 → 时钟偏差。
// 数据源：契约 sysmon 实时快照（固定实例 dzsysmon），首次挂载经 REST 补拉镜像，之后只由 WS
// 推送刷新 —— 刷新基线由发送方 realtime.push_interval_sec（默认 5s）决定，前端不轮询、不改 WS 契约。
//
// 为什么全部用图标 + 数值（没有文字标签、没有卷徽章、没有墙钟/日期时间、没有折叠）：
// - 32px 状态条只够扫读：图标 + 数值比「NTP」「MEM」文字标签省宽，且语言中立；
// - 不给 `NTP` 一个文字标签：它是协议名而不是用户概念，这里回答的是「本机时钟偏了多少」；
// - 不显示当前时间：顶栏不需要日期时间，也就不需要每秒定时器（秒级重渲染的成本不值）；
// - 任何宽度都常驻：宽度紧时只由 layout.css 的断点规则收紧间距，组件不读视口宽度
//   （无 JS 行为分支、不用容器查询、没有 overflow 浮层）。
const sysmon = useSysmonStore()
onMounted(() => { void sysmon.init() })

/** 三枚资源徽章的图标名：与 `public/icons/builtin/<name>.svg` **精确同名**（大小写敏感）。
 * 集中成一张表而不是写死在模板里：`iconNames.spec` 的动态来源提取器按这张表机器校验图标
 * 文件存在（`TopbarMetricBadge` 内部的图标名是动态用法，必须可静态求值）。 */
const RESOURCE_ICONS: Record<'cpu' | 'mem' | 'ntp', string> = {
  cpu: 'CPU',
  mem: 'memory-module',
  ntp: 'clock_time',
}

/** 单枚指标徽章的展示模型（CPU / 内存同构：读数 + 状态等级 + 悬停说明 + 读屏名） */
interface ResourceBadgeModel {
  value: string
  level: ResourceLevel | null
  title: string
  ariaLabel: string
}

const cpuItem = computed<ResourceBadgeModel>(() => {
  const entry = sysmon.availabilityOf('cpu.total')
  if (!sysmon.snapshot) {
    // 快照尚未到达：显示等待态，不得用假数字占位
    return {
      value: '—',
      level: null,
      title: 'CPU 使用率（等待 dzsysmon 快照）',
      ariaLabel: 'CPU 使用率等待快照',
    }
  }
  const ratio = sysmon.cpuUsageRatio
  if (!entry || !entry.available || ratio === null) {
    // 不可用/首次采样：按契约显示不可用，不得用 0 冒充（契约 sysmon §2.7）
    return {
      value: UNAVAILABLE_TEXT,
      level: null,
      title: entry?.reason ? `CPU 使用率不可用: ${entry.reason}` : 'CPU 使用率不可用',
      ariaLabel: 'CPU 使用率不可用',
    }
  }
  // 顶栏徽章是横向窄条，刻意用整数百分比（监控页用共享模块的 1 位小数）：同一数值在两处
  // 精度不同是**有意的取舍**，不是格式化漂移。定档仍与监控页共用 resourceLevel，但顶栏只在
  // warn / danger 着色（normal 与服务徽章文字同色，#452 用户拍板「颜色统一」）。
  const percent = Math.round(ratio * 100)
  // 状态色与监控页共用 resourceLevel（含边界），不在此处各自比较阈值
  return {
    value: `${percent}%`,
    level: resourceLevel(ratio),
    title: `CPU 使用率 ${percent}%`,
    ariaLabel: `CPU 使用率 ${percent}%`,
  }
})

// 内存徽章与 CPU 徽章同构：等待 / 不可用 / 百分比 + 阈值状态色；比率取自 store 净化后的
// memoryInfo（可用性由 availability.metrics.memory 承载），0 不是合法占位（契约 sysmon §2.4）。
const memItem = computed<ResourceBadgeModel>(() => {
  const entry = sysmon.availabilityOf('memory')
  if (!sysmon.snapshot) {
    return {
      value: '—',
      level: null,
      title: '内存使用率（等待 dzsysmon 快照）',
      ariaLabel: '内存使用率等待快照',
    }
  }
  const ratio = sysmon.memoryInfo?.used_ratio ?? null
  if (!entry || !entry.available || ratio === null) {
    return {
      value: UNAVAILABLE_TEXT,
      level: null,
      title: entry?.reason ? `内存使用率不可用: ${entry.reason}` : '内存使用率不可用',
      ariaLabel: '内存使用率不可用',
    }
  }
  // 整数百分比：与 CPU 徽章同一取舍（窄条优先，见上）
  const percent = Math.round(ratio * 100)
  return {
    value: `${percent}%`,
    level: resourceLevel(ratio),
    title: `内存使用率 ${percent}%`,
    ariaLabel: `内存使用率 ${percent}%`,
  }
})

/**
 * 时钟偏差徽章（契约 sysmon §2.9「顶栏徽章」条）：展示口径全部在
 * `composables/topbarNtp.ntpBadgeModel`（纯函数、可单测）——四态、阈值定档、数值文本、
 * title / aria 文案都在那里；`null` 表示该域被配置关闭 → **整枚徽章不渲染**。
 *
 * 上次探测的相对时间与监控页时钟块同口径：基准取快照 `timestamp`（与服务端
 * `last_probe_unix_ms` 同一时间轴），**不用本机墙钟**——两台机器时钟不一致时相对时间会失真。
 */
const ntpItem = computed<NtpBadgeModel | null>(() => {
  const snapshotTs = sysmon.snapshot?.timestamp
  const probeAgeSec = sysmon.clock && typeof snapshotTs === 'number'
    ? clockProbeAgeSec(sysmon.clock.last_probe_unix_ms, snapshotTs)
    : null
  return ntpBadgeModel(
    sysmon.clock,
    resolveClockThresholds(sysmon.config?.clock),
    sysmon.snapshot !== null,
    probeAgeSec === null ? null : formatAge(probeAgeSec),
  )
})

// 顶栏服务状态徽章（#199 + #1127）：在既有进程状态即时聚合之上，首条 system_alerts 到达后
// 合并后端检查（MD=checks.md / TD=checks.td / STG=checks.stg），优先级
// danger > warn > unknown > normal；unknown 不得被 normal 冒充。
// 数据源：WS process_status 增量 + 建连 snapshot 全量 → stores/process.ts 的 statuses 镜像；
// system_alerts 的 snapshot 域与同名全量 WS 消息 → stores/systemAlerts.ts（前端不重算）。
// 进程类别由 composables/processNaming.ts 唯一判定（日志页进程类型推导共用同一规则）；
// 策略条目以 process_config 的 `category == "strategy"` 为唯一判据（#1005），
// MD / TD 仍按契约命名规则，不按前缀猜测策略。
// **服务徽章永不折叠**（ADR 0054 继承 ADR 0048 的这条约束）：它们是盯盘最关键的三个信号，
// 且数量固定。镜像未到达 / 该类别无进程 = 中性「未知」，不得默认绿。
const processStore = useProcessStore()
const systemAlerts = useSystemAlertsStore()

const serviceBadges = computed<ServiceDetailModel[]>(() => {
  const statuses = Object.values(processStore.statuses)
  return TOPBAR_SERVICE_DEFINITIONS.map((def) => {
    const matched = statuses
      .filter(status => processCategory(status.name, processStore.configs[status.name]) === def.category)
      .map(status => ({ name: status.name, state: status.state, message: status.message ?? null }))
    return buildServiceDetail(def, matched, statuses.length > 0, systemAlerts.payload)
  })
})

// 统一明细面板（#1127）：三枚徽章共用一个面板实例，按所选服务展示当前详情。
const detailOpen = ref(false)
const detailServiceId = ref<ServiceId | null>(null)
const detailTrigger = ref<HTMLElement | null>(null)
const selectedService = computed<ServiceDetailModel | null>(() =>
  serviceBadges.value.find(badge => badge.id === detailServiceId.value) ?? null,
)

/** 打开所选服务的明细面板；先把焦点落到触发徽章，保证 Modal 关闭时焦点能原路还原。
 * 无论点击 / 触摸（原生 button 的 click）还是键盘 Enter / Space 都走这一条入口。 */
function openServiceDetail(id: ServiceId, event?: Event): void {
  const trigger = event?.currentTarget
  if (trigger instanceof HTMLElement) {
    trigger.focus()
    detailTrigger.value = trigger
  }
  detailServiceId.value = id
  detailOpen.value = true
}

function closeServiceDetail(): void {
  detailOpen.value = false
  const trigger = detailTrigger.value
  detailTrigger.value = null
  if (trigger?.isConnected) {
    void nextTick(() => { trigger.focus() })
  }
}

// 供 AppShell 在关闭移动抽屉后归还焦点（#1305）：只暴露聚焦入口，不改按钮 DOM / 语义
defineExpose({ focusMenuToggle: () => { mobileTriggerRef.value?.focus() } })
</script>

<template>
  <header class="topbar" aria-label="全局状态栏">
    <!-- #380：壳层顶栏是全站唯一的 banner 地标，必须是有名字的那一个：
         读屏的「跳到 banner」若不命名，只会报一个无名的 banner，用户不知道落在哪里。
         `aria-label` 而非 `aria-labelledby`：顶栏里没有能当标题的元素（全是状态徽章与资源指标徽章）。
         注：注释必须写在根元素**内部** —— 写在 <template> 顶层会让组件变成多根（注释也占一个
         根节点），$el 退化成包裹用的 div，app-shell 里那层 header 语义就丢了。 -->
    <div class="topbar__left">
      <button type="button"
        ref="mobileTriggerRef"
        class="topbar__hamburger"
        aria-label="打开导航菜单"
        @click="emit('toggleMobile')"
      >
        <Icon name="menu" :size="20" />
      </button>

      <!-- 资源区（#452 / ADR 0054）：服务徽章 + 分隔线 + 三枚「图标 + 数值」常驻徽章
           （CPU → 内存 → 时钟偏差）。任何宽度都不折叠、不收起：宽度紧时只由 layout.css 的
           断点规则收紧间距，组件不读视口宽度（无 JS 行为分支、不用容器查询）。 -->
      <!-- 图标名与 `public/icons/builtin/<name>.svg` 精确同名（iconNames.spec 校验）：
           CPU / memory-module / clock_time 都是既有资源图标；时钟偏差用最简表盘（用户 2026-11-23 拍板「就一个时钟」），
           表达「时钟同步/偏差」而不是当前时间）。 -->
      <div class="topbar__resources" id="topbarResources">
        <!-- 服务状态徽章（#199 / #1127 / ADR 0048）：**永不折叠**。进程聚合 + 后端 system_alerts
             检查合并为统一四态（normal 勾 / warn 警告三角 / danger 叉 / unknown 中性横线），
             颜色由状态类给出、**无闪烁动画**；每枚徽章是可聚焦可激活的 button（click / 触摸 /
             Enter / Space），点击打开统一明细面板，保持既有 dom-id 锚点与可访问名。 -->
        <button
          v-for="badge in serviceBadges"
          :key="badge.id"
          type="button"
          class="topbar__resource topbar__resource--svc"
          :class="resourceLevelClass(badge.level)"
          :id="badge.id"
          :data-level="badge.level"
          :title="badge.title"
          :aria-label="badge.ariaLabel"
          aria-haspopup="dialog"
          :aria-expanded="detailOpen && detailServiceId === badge.id"
          @click="openServiceDetail(badge.id, $event)"
          @keydown.enter.prevent="openServiceDetail(badge.id, $event)"
          @keydown.space.prevent="openServiceDetail(badge.id, $event)"
        >
          <span class="res-label">{{ badge.label }}</span>
          <span class="res-icon" :data-icon-level="badge.level" aria-hidden="true">
            <svg v-if="badge.level === 'normal'" width="10" height="10" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="3" stroke-linecap="round" stroke-linejoin="round"><polyline points="20 6 9 17 4 12"/></svg>
            <svg v-else-if="badge.level === 'warn'" width="10" height="10" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round"><path d="M10.29 3.86 1.82 18a2 2 0 0 0 1.71 3h16.94a2 2 0 0 0 1.71-3L13.71 3.86a2 2 0 0 0-3.42 0z"/><line x1="12" y1="9" x2="12" y2="13"/><line x1="12" y1="17" x2="12.01" y2="17"/></svg>
            <svg v-else-if="badge.level === 'danger'" width="10" height="10" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round"><circle cx="12" cy="12" r="10"/><line x1="15" y1="9" x2="9" y2="15"/><line x1="9" y1="9" x2="15" y2="15"/></svg>
            <svg v-else width="10" height="10" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round"><circle cx="12" cy="12" r="10"/><line x1="8" y1="12" x2="16" y2="12"/></svg>
          </span>
        </button>
        <span class="topbar__resource-divider"></span>

        <TopbarMetricBadge
          kind="cpu"
          :icon="RESOURCE_ICONS.cpu"
          :value="cpuItem.value"
          :level="cpuItem.level"
          :title="cpuItem.title"
          :accessible-name="cpuItem.ariaLabel"
          dom-id="resCpu"
        />
        <TopbarMetricBadge
          kind="mem"
          :icon="RESOURCE_ICONS.mem"
          :value="memItem.value"
          :level="memItem.level"
          :title="memItem.title"
          :accessible-name="memItem.ariaLabel"
          dom-id="resMem"
        />
        <!-- 配置关闭（clock = null）时整枚不渲染（不放 0 或空壳） -->
        <TopbarMetricBadge
          v-if="ntpItem"
          kind="ntp"
          :icon="RESOURCE_ICONS.ntp"
          :value="ntpItem.value"
          :level="ntpItem.level"
          :title="ntpItem.title"
          :accessible-name="ntpItem.ariaLabel"
          dom-id="resNtp"
        />
      </div>
    </div>

    <div class="topbar__right">
      <!-- 消息中心入口（ADR 0060 决策 6）：未读时显示计数徽标 -->
      <button
        type="button"
        class="topbar__notify"
        :aria-label="notifyStore.unreadCount > 0
          ? `消息中心，${notifyStore.unreadCount} 条未读`
          : '消息中心'"
        data-test="topbar-notify"
        @click="notifyDrawerOpen = true"
      >
        <Icon name="Tips" :size="16" />
        <span
          v-if="notifyStore.unreadCount > 0"
          class="topbar__notify-badge"
          data-test="topbar-notify-badge"
        >{{ notifyStore.unreadCount > 99 ? '99+' : notifyStore.unreadCount }}</span>
      </button>
      <span class="topbar__conn">
        <span class="topbar__conn-dot" :class="connStatus.dotClass"></span>
        <span>{{ connStatus.text }}</span>
      </span>
      <ThemeDropdown />
    </div>
    <!-- Teleport 到 body（#530 B1）：抽屉内含 Modal 的 `position: fixed` 遮罩，而 topbar 是
         `position: sticky; z-index: 90` 且 `@supports` 下有 `backdrop-filter` —— 后者会让 topbar
         成为 fixed 后代的包含块，内联渲染会把遮罩限制成 32px 高的顶栏条；z-index 也会被困在
         90 层（侧栏 300 会盖住）。Teleport 后遮罩回到视口顶层坐标系，与业务 Modal 同级。 -->
    <Teleport to="body">
      <NotifyDrawer :open="notifyDrawerOpen" @close="notifyDrawerOpen = false" />
      <!-- 统一明细面板（#1127）：按所选服务列出进程状态与后端检查 issues；
           遮罩由共享 Modal 自己 Teleport 到 body 并处理 Esc / 焦点还原。 -->
      <TopbarServiceDetail :open="detailOpen" :detail="selectedService" @close="closeServiceDetail" />
    </Teleport>
  </header>
</template>

<style scoped>
.topbar__notify {
  position: relative;
  display: inline-flex;
  align-items: center;
  justify-content: center;
  width: 28px;
  height: 28px;
  padding: 0;
  border: 1px solid transparent;
  border-radius: var(--radius-8);
  background: transparent;
  color: var(--icon-secondary);
  cursor: pointer;
  transition: background 120ms ease, color 120ms ease;
}

.topbar__notify:hover {
  background: var(--bg-overlay-l2);
  color: var(--icon-default);
}

/* #332：这两枚图标按钮贴着视口顶（28px 按钮居中在 32px 顶栏里，上沿距视口 1.5px），
   全站外环需要 4px 净空（2px offset + 2px 环宽），上半圈会被 `.app-shell__workspace`
   的 overflow 切掉——真机上表现为一个开口的「[」形，比没有环更难看。
   故这里单独把环内缩：offset 取 -环宽，环画在按钮内侧。内缩在这里**没有对比度代价**
   —— 按钮背景是 transparent，环的观测底就是顶栏底色（浅色 #FFFFFF 上 18.90:1、
   深色 #151517 上 17.45:1），不像 `.ds-btn--primary` 那样压在深色填充上。
   顶栏的刻意内缩例外共三处（本按钮、layout.css 的 `.topbar__theme` 与
   `.topbar__resource--svc` 服务徽章按钮，后两者背景同样是透明的）；
   `focusRing.spec.ts` 把清单逐条 pin 住，新增会让该条变红。 */
.topbar__notify:focus-visible {
  outline-offset: calc(-1 * var(--spacer-2));
}

/* 未读徽标：右上角数字，红底白字（错误色，因为「有未读」是需处理信号） */
.topbar__notify-badge {
  position: absolute;
  top: 0;
  right: 0;
  min-width: 14px;
  height: 14px;
  padding: 0 var(--spacer-4);
  border-radius: var(--radius-full);
  background: var(--status-error-default);
  color: var(--text-inverse);
  font-size: var(--font-size-10);
  line-height: var(--body-xs-line-height);
  text-align: center;
  font-variant-numeric: tabular-nums;
}

.topbar__conn-dot {
  width: 6px;
  height: 6px;
  border-radius: 50%;
  display: inline-block;
}

.topbar__conn-dot--success {
  background: var(--status-success-default);
}

.topbar__conn-dot--warning {
  background: var(--status-warning-default);
}

.topbar__conn-dot--error {
  background: var(--status-error-default);
}
</style>
