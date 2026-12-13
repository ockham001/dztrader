# ADR 0083: 二级导航与一级导航分离——子路由用 `meta.hideInNav` 退出侧边栏派生

## Status

Accepted（2026-12-14，来自 #842 设计会话；用户逐条拍板 2026-12-13/14）

实现票 [#846](https://github.com/ockham001/dztrader/issues/846) 随同落地。

## Context

一级导航（侧边栏）当初有一处硬约束：「导航项不能从模板里手写，必须从路由表派生」。`routes.ts` 因此把两件事收在同一份数据上——`appRoutes` 是 vue-router 的路由表，`navItems` 由它派生：**非 `public`、带 `meta.title` 的路由自动进侧边栏**（`meta.wip` / `meta.requiresAdmin` 再分别透传成「开发中」标签与管理员可见）。收益是路由与导航不会漂移：新增页面只改一行路由，侧边栏自己长出来；改标题、改顺序都只有一个落点。

#842 把「数据管理」从「三块内容堆一页」改成「一页一件事」：`/data` 只留数据浏览器，`/data/providers`（提供商凭据）与 `/data/import`（导入合约）各自整页。三块页共享一个**页面内**二级导航（桌面左侧竖向 / 平板收窄 / 手机入口列表）。

问题出在「子页也需要 `meta.title`」：它决定浏览器 / 文档标题，是路由的固有属性，不能为了不进侧边栏就不写。而按原派生规则，两个子页会各长出一个侧边栏条目——侧边栏从 11 条变 13 条，且「数据管理」与它的两个子页并列出现，一级导航的语义就散了。

备选方案与取舍：

- **在 Sidebar 维护排除清单**：等于给「哪些路由进导航」留第二份真相源，必然与路由表漂移（新增子页忘登记 = 侧边栏被撑爆；改名 = 清单失效）；而且「子页」是路由结构的概念，展示层不该知道它。
- **改成嵌套 `children` 路由**：`navItems` 只遍历顶层即可天然过滤。但 `/data` 得先变成只负责 `<router-view>` 的壳组件，`meta.title` / 权限 / 面包屑的归属要重新分；侧栏高亮与现有路由断言（`routes.spec.ts`）的语义也一起变——为「不进导航」这一个诉求改动过大的既有行为面。
- **子页不写 `meta.title`**：浏览器标题与文档标题丢失，不可接受。

## Decision

1. **`AppRouteMeta` 增加 `hideInNav?: boolean`；`navItems` 派生 filter 追加 `!r.meta.hideInNav`。**
   标记随路由定义走，路由表仍是「导航有哪些条目」的唯一真相源；Sidebar 不新增任何子页知识，也不需要改动。
   **为什么不用排除清单**：见 Context 第一条——清单与路由表是同一事实的两处定义，漂移不可机械发现。

2. **子页保持扁平兄弟路由，不改 `children`。**
   `/data`、`/data/providers`、`/data/import` 三条同级；三块页各自精确高亮自己的二级导航项（互不误点亮），也不需要为一个只做 `<router-view>` 的壳组件承担额外状态。
   **为什么不用嵌套路由**：见 Context 第二条——为「不进导航」改路由结构会连带改变标题 / 权限 / 高亮的既有语义，收益与改动面倒挂。

3. **标记与派生的一致性是路由表的机器不变量，由 `routes.spec.ts` 以两份「固定清单」为基准钉住。**
   一是全量断言 `navItems` 的条目与顺序恰好等于测试里固定的 `PRIMARY_NAV_PATHS`（一级导航表面被锁死，本票不得重排侧边栏）；二是「带 `meta.title` 的非 public 路由，若不在该清单里就必须标 `hideInNav`」。基准取固定清单而不是派生的 `navItems`——否则「漏标」在派生规则下恒被吸收成侧边栏条目，断言永远为真、抓不到正是本 ADR 要防的形态（`navItems` 的定义本身就含 `!hideInNav`）。

4. **本 ADR 只管「子路由不参与一级导航派生」这一机制；二级导航的形态不是 ADR 内容。**
   桌面左侧竖向、平板收窄、`<768` 入口列表是 #846 的页面内 UI 决策（父 spec #842「数据管理页的分层」与「跨设备规则」），改用另一种二级导航形态不需要新 ADR。

## Consequences

**正面**：

- 路由表仍是一处定义、两处消费；新增子页只加一行 `hideInNav`，侧边栏不会被动长条目。
- 漏标会被路由表断言当场拦下（基准是测试里固定的一级导航清单，不是派生结果），不依赖审查者的记性；Sidebar 保持零改动。
- 三块页共享同一个页面内二级导航组件，导航栏与正文的左右 / 上下排布只定义一份，不随页面数量增长而重复。

**负面 / 边界**：

- `hideInNav` 是**显式登记**：新增带标题的路由必须明确回答「它占不占一级导航」。这是有意的摩擦——比起漏标后侧边栏被悄悄撑大，加路由时多想一步是更小的代价。
- 一级导航与二级导航的层级关系不在路由表里表达（没有父子字段）：若将来需要「面包屑」或「父条目高亮」，要单独引入层级元数据，不能从扁平路径硬推——那属于新决策，本 ADR 不为它背书。
- 二级导航不进入 URL 之外的状态：当前块由路由路径决定，刷新 / 直接访问子页都能正确高亮（三块页是真实路由，不是页内 tab）。

## References

- 本票：[#846](https://github.com/ockham001/dztrader/issues/846)（数据管理页骨架：滚动修复 + 拆路由 + 二级导航）
- 上游 spec：[#842](https://github.com/ockham001/dztrader/issues/842)（WebUI 交互收敛；「数据管理页的分层」「跨设备规则」）
- 实现：`apps/webui/frontend/src/router/routes.ts`（`AppRouteMeta.hideInNav` + `navItems` filter）、`apps/webui/frontend/src/router/__tests__/routes.spec.ts`（决策 3 的三类断言）、`apps/webui/frontend/src/components/data/DataSubNav.vue`（三块页共享的二级导航）
- 派生规则的由来：`apps/webui/frontend/src/router/routes.ts` 文件头注释（「Sidebar NAV_ITEMS 与 router 路由表双份维护治理」）
- 导航相关既有守卫：[#207](https://github.com/ockham001/dztrader/issues/207)（「开发中」标签派生）、[#737](https://github.com/ockham001/dztrader/issues/737)（删路由即删导航项）
