<script setup lang="ts">
/**
 * 数据管理三块页共享的**页面内二级导航**（#846 / ADR 0083）。
 *
 * 三块内容各占一页（`/data` 数据浏览、`/data/providers` 提供商凭据、`/data/import`
 * 导入合约），页面之间靠本组件切换——它是一级导航（侧边栏）**之下**的层级，
 * 所以不需要、也不应该出现在侧边栏里（路由的 `meta.hideInNav` 守住这一点）。
 *
 * 三档形态（与父 spec #842「跨设备规则」一致：布局重排走 CSS @media，不新增断点）：
 * - 桌面（≥1024）：左侧竖向导航；
 * - 平板（768–1023）：同一套竖向导航，收窄；
 * - 手机（<768）：退化为**入口列表**——每一块一行、行末带箭头，点进去各自一整页
 *   （窄屏里不做横向 tab，那会挤成一行小字）。
 *
 * 页面把正文作为默认插槽交给本组件：导航栏与正文的左右（桌面）/ 上下（手机）排布
 * 只在这里定义一份，三块页各自不再重复这段布局（否则改一次要改三处）。
 * 平板/手机的布局差异纯 CSS：JavaScript 没有行为分支，不引入 useBreakpoint。
 */
import { RouterLink } from 'vue-router'
import Icon from '@/components/shared/Icon.vue'

interface SubNavItem {
  to: string
  label: string
}

/**
 * 一级条目「数据管理」下的三块内容；顺序即展示顺序。
 *
 * 首个入口的文案与该条目 / 页面标题 / 侧边栏条目同为「数据管理」——同一页面只有一个
 * UI 名字（「数据浏览」只是这个页面的职责描述，见 `DataView.vue` 头注释，不作导航文案；
 * review-checklist §2.5 术语口径：同一概念不出现两个名字）。
 */
const items: SubNavItem[] = [
  { to: '/data', label: '数据管理' },
  { to: '/data/providers', label: '提供商凭据' },
  { to: '/data/import', label: '导入合约' },
]
</script>

<template>
  <div class="data-subnav-layout">
    <nav class="data-subnav" aria-label="数据管理页面导航">
      <RouterLink
        v-for="item in items"
        :key="item.to"
        :to="item.to"
        class="data-subnav__item"
        data-test="data-subnav-item"
      >
        <span class="data-subnav__label">{{ item.label }}</span>
        <!-- 箭头只在手机形态出现（行 = 入口）；桌面/平板是竖向导航，箭头是噪音 -->
        <Icon class="data-subnav__arrow" name="arrow-right" :size="14" />
      </RouterLink>
    </nav>
    <div class="data-subnav__content">
      <slot />
    </div>
  </div>
</template>

<style scoped>
/* 导航栏 + 正文的排布（桌面：左栏 + 正文；手机：入口列表 + 正文） */
.data-subnav-layout {
  display: flex;
  flex: 1;
  gap: var(--spacer-24);
  min-height: 0;
}

/* 桌面/平板：左侧竖向导航（宽度由下面两档 @media 决定） */
.data-subnav {
  display: flex;
  flex-direction: column;
  flex: 0 0 176px;
  align-self: flex-start;
  gap: var(--spacer-2);
}

.data-subnav__item {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  min-height: 32px;
  padding: 0 var(--spacer-10);
  border-left: 2px solid transparent;
  border-radius: var(--radius-8);
  color: var(--text-secondary);
  font-size: var(--body-base-font-size);
  line-height: var(--body-base-line-height);
  text-decoration: none;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}

.data-subnav__item:hover {
  color: var(--text-default);
  background: var(--bg-base-secondary);
}

/* 当前所在块：颜色 + 左侧竖条（颜色之外的第二重信号，不依赖色觉）。
   RouterLink 默认给「精确命中」的链接加 router-link-active；三块页是同级独立路由，
   所以 /data/providers 不会把 /data 也点亮。 */
.data-subnav__item.router-link-active {
  color: var(--text-default);
  border-left-color: var(--border-brand);
  background: var(--bg-base-secondary);
}

/* 桌面/平板是竖向导航，不显示箭头 */
.data-subnav__arrow {
  display: none;
}

.data-subnav__content {
  display: flex;
  flex: 1;
  flex-direction: column;
  min-width: 0;
  min-height: 0;
}

/* 平板（md–lg）：同一套竖向导航，收窄——内容区因此变宽，不必缩字号 */
@media (min-width: 768px) and (max-width: 1023.98px) {
  .data-subnav {
    flex-basis: 144px;
  }
}

/* 手机（<md）：退化为入口列表——每块一行，行末带箭头 */
@media (max-width: 767.98px) {
  .data-subnav-layout {
    flex-direction: column;
    gap: var(--spacer-16);
  }

  .data-subnav {
    flex: 0 0 auto;
    width: 100%;
    gap: 0;
    border: 1px solid var(--border-neutral-l1);
    border-radius: var(--radius-8);
    overflow: hidden;
  }

  .data-subnav__item {
    /* 触摸目标 ≥44px（父 spec #842「触摸目标」规则） */
    min-height: 44px;
    padding: 0 var(--spacer-12);
    border-left: none;
    border-bottom: 1px solid var(--border-neutral-l1);
    border-radius: 0;
  }

  .data-subnav__item:last-child {
    border-bottom: none;
  }

  .data-subnav__arrow {
    display: inline-block;
    flex-shrink: 0;
  }
}
</style>
