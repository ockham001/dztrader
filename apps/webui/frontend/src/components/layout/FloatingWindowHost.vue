<script setup lang="ts">
/**
 * 浮窗宿主（#552）：把浮窗挂到**应用壳层之外**，使它跨路由常驻。
 *
 * ## 为什么是独立宿主组件，而不是让入口直接用 `FloatingWindow`
 *
 * 入口（侧栏底部按钮）在 `Sidebar.vue` 里，属于壳层内部——路由切换时壳层不重建，但它
 * 仍在 `#app` 内、受 `overflow` / 层叠上下文影响。浮窗必须脱离这些：宿主挂在 `App.vue`
 * 顶层（与 `ToastContainer` 同层），内部再 `Teleport to="body"`。
 *
 * ## 内容由后续票填
 *
 * 本票只交付「能开、能拖、能关、跨页面存活」这一层。票面允许用占位内容验证行为；
 * 下单板（#554）与本组件解耦——它只需往默认 slot 里塞表单，不必改浮窗本身。
 */
import FloatingWindow from '@/components/shared/FloatingWindow.vue'
import { useFloatingWindow } from '@/composables/useFloatingWindow'
import Icon from '@/components/shared/Icon.vue'

const floating = useFloatingWindow()

/** 占位标题：下单板接入后由入口传入（#554） */
const TITLE = '浮窗'
</script>

<template>
  <FloatingWindow :open="floating.isOpen.value" :title="TITLE" @update:open="floating.close()">
    <!-- 占位内容：验证「跨路由切换内容不丢」需要它有自己的内部状态（路由切换不重建宿主，
         因此这里的输入框内容应当保留）。#554 会把它替换为下单板表单。 -->
    <div class="floating-host__placeholder" data-test="floating-window-placeholder">
      <p class="floating-host__hint">
        拖动标题栏可移动；按 Esc 关闭最上层浮层。
      </p>
      <label class="floating-host__field">
        <span class="floating-host__label">占位输入（切换页面后内容应保留）</span>
        <span class="ds-input floating-host__input">
          <input type="text" data-test="floating-window-probe" placeholder="在此输入…">
        </span>
      </label>
      <div class="floating-host__note">
        <Icon name="Tips" :size="14" />
        <span>浮窗在窄屏上会变为底部面板。</span>
      </div>
    </div>
  </FloatingWindow>
</template>

<style scoped>
.floating-host__placeholder {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
}

.floating-host__hint {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.floating-host__field {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
}

.floating-host__label {
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.floating-host__input {
  width: 100%;
}

.floating-host__note {
  display: flex;
  align-items: center;
  gap: var(--spacer-4);
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}
</style>
