# ADR 0098: 通知来源收口（异步失败必走 NOTIFY_UI、ORDER_REPORT 只做数据）与折叠 `recent` 明细

## Status

Accepted（2026-12-30，spec #1302 设计会话；用户逐条拍板）。部分取代 [ADR 0093](0093-ctp-order-reject-always-toast.md) 决策 4（本地拒单不进 `NOTIFY_UI`）与 [ADR 0080](0080-notify-presentation-popup-only-toast.md) 决策 3 的白名单范围（新增下单失败补齐类别及 popup 原则）；补充 [ADR 0064](0064-notify-dedup-single-time-threshold.md)（折叠条目增加有界 `recent`，冷却/指纹/上限语义不变）。ADR 0080 决策 1/2、ADR 0093 决策 1/2/3 与 `## Amend (#1225)` 的账户阶段门保留。

## Context

- 下单拒单出现双 toast：后端 `NOTIFY_UI` 一条（带账户/合约/订单引用/错误码原文），前端又由 `ORDER_REPORT(Rejected)` 的 `remark` 现拼一条「委托被拒：…」本地瞬态 toast；措辞/级别不一致，且冷却折叠后后端不再弹 toast。
- 大量 td 下单失败路径（`ReqOrderInsert` 返回非 0 整笔或部分 leg、部分 leg 发送/映射失败、风控拦截、本地拒单、无会话等）只写日志或只推 `ORDER_REPORT` / 风险帧，不进消息中心；操作员不翻日志找不到。
- 折叠只保留首条 `message` 与 `count`，`×13` 可能展示过期的合约/订单引用，无法看到最近实际发生的事件。
- `OnRspError` 未匹配请求与 `OnRtnOrder.StatusMsg` 缺少可检索样本，仓促发通知可能误报；#1225 的登录重放抑制必须保持，不能因补齐通知重开登录链阶段门。

## Decision

1. **消息来源规则**：后端主动推送 / 异步发生的业务失败一律经 `NOTIFY_UI`（必进消息中心；`popup` 只决定是否常驻 toast）。`ORDER_REPORT` 是数据面，只更新委托状态与关闭下单板等待态，不再驱动前端 toast；删除下单板由 `ORDER_REPORT(Rejected)` 派生的「委托被拒」本地 toast；纯前端校验、提交请求失败与等待超时等本地即时反馈保留。前端不得再从 `remark` 现拼后端失败提示。
2. **保留既有拒单口径**：ADR 0093 的 CTP 下单拒单（`OnRspOrderInsert` / `OnErrRtnOrderInsert`，`ErrorID != 0` 且账户 `Ready` → `WARNING` + `popup=true`）与 Amend #1225 的账户阶段门全部不变：登录链未 `Ready` 期间的拒单 / 撤单错误不产生通知，只留日志与委托处理；撤单被拒维持 `popup=false`。
3. **补齐下单失败通知缺口**（实现票 #1310）：`ReqOrderInsert` 返回非 0（整笔与部分 leg）、部分 leg 发送 / 映射失败、风控拦截（接线既有 `TD_RISK_REJECT` 或统一出口，一条、不重复）、本地拒单（不支持的枚举、未知合约、暂停交易、规划 / 映射失败、无会话等）都至少产生一条 `NOTIFY_UI`，带可得定位字段（账户展示名 / 账户 ID、合约、订单引用 / 订单编号、错误码 / 原因，能得则得）；定位不到本地委托时不伪造 `ORDER_REPORT` 委托回报行、不伪造订单。
4. **popup 原则**：柜台 / 交易所拒单与 `ReqOrderInsert` 发送失败（含部分 leg）、风控拦截、最终没发出 / 被拒的业务结果可 `popup=true`；本地输入 / 状态校验类（未知合约、暂停交易、字段不支持、规划 / 映射失败等）默认 `popup=false` 只进消息中心。每个产生侧显式声明（沿用 `/*popup=*/true` 标记与白名单登记），具体逐站点在 #1310 落地并同步契约白名单计数。
5. **实盘取证项**：`OnRspError` 未匹配请求与 `OnRtnOrder.StatusMsg` 本轮只补可检索的 WARN / ERROR 诊断日志与样本，不立即发通知；实盘确认存在可捕获的错误原因后再评估是否补通知。
6. **折叠最近明细**：`NOTIFY_UI` payload（缓存 / WS / REST 同形）增加**可选** `recent` 数组，有界上限 **20**；每项 `{timestamp, message}`（`timestamp` 为该次事件 Unix 秒、`message` 为该次原始正文，可预留可选扩展字段但不强制结构化业务字段）。由 dzweb 折叠漏斗写入并维护：首条 `message` 始终保持首条事件正文；每次同指纹折叠追加 `{timestamp, message}`，只保留最近 20 条（丢弃最旧），按发生时间升序排列；`count` 继续累计真实折叠次数（可大于 `recent.length`），顶层 `timestamp` 更新为最近一次事件时间。未折叠条目 `recent` 可为缺省；一旦 `count > 1` 则必须填写 `recent`。`foldKey` / 指纹、冷却、缓存配额与 `popup` 语义均不变；本轮不改指纹、不引入显式去重键。
7. **折叠展示**：消息中心与仪表盘消息面板主展示取 `recent` 最新一条 + `×count`；`recent` 缺失（旧数据 / 未折叠）回落顶层 `message`；可展开查看最近 N 条；`count > recent.length` 时显示「最近 N 条，共 count 次」；`count > 1` 仍不重复弹 toast。REST / WS / 生成类型与前端不保留两套解析。

**为什么不用另一种方案**：

- **不保留 `ORDER_REPORT` 派生的本地 toast**：双 toast 措辞与级别不一致，且折叠冷却后本地 toast 仍会弹，消息来源无法单一；后端成功/失败的业务提示都应可查、可折叠。
- **不把补齐的本地拒单继续只放日志 / 委托表**：操作员明确要求「除了日志还要 notifyui」；本地拒单同样是业务失败，冷却与折叠足够控制噪音。
- **不把产生侧显式 popup 改成按级别或集中配置表**：同一 source 下事件是否需要打断不同；显式 `/*popup=*/` 标记可单条 grep 审查（ADR 0080）。
- **不对 `OnRspError` / `StatusMsg` 立即发通知**：未匹配请求可能是重复/过期回报，`StatusMsg` 语义未实盘确认；先留可检索证据，避免误报后再收窄。
- **不把折叠历史做成无界或分页存储**：通知中心是内存环形缓存（默认 100 条），无界会放大内存与广播负载；有界 20 条足以反映最近事件，完整历史由结构化日志承担。
- **不改指纹 / 冷却，不引入 `dedup_key`**：本轮只补明细；归一化指纹及折叠行为已在线上运行，改动会同时影响冷却、配额与历史条目连续性，待实盘误合并样本后再评估。
- **不在前端单独维护合并明细**：dzweb 是唯一折叠漏斗；REST 基线与 WS 增量必须同形，否则重连后会丢 `recent` 或重算 `count`。

## Consequences

- 正面：下单失败单一来源、消息中心可查；折叠条目显示最新真实文案；通知载荷向后兼容（`recent` 可选，旧缓存 / 旧前端可回落首条）。
- 负面：`NOTIFY_UI` 载荷略增（最多 20 条短消息）；补齐通知后消息中心条目增多，依赖冷却/折叠与 popup 原则控制噪音；白名单站点数在 #1310 落地时更新。
- 文档：契约 `notify-ui`（`recent`、折叠规则、补齐范围与 popup 原则、白名单表说明）、`webui-ws`（`notify_ui` 载荷）、`rest` §2.6 / §4（消息中心展示、下单板不再派生 toast、手工下单说明）；`DESIGN.md`（下单板反馈段落、消息折叠展示）；`GLOSSARY.md`（UI 通知 / 即时提示 / 通知去重）；`docs/components/dzweb.md`（`NotifyCache` / `NotifyDomainService` / 前端通知展示）。
- 实现票：#1310（补齐失败通知与诊断日志）、#1311（收口 `ORDER_REPORT` 与删除下单板派生 toast）、#1312（`recent` 折叠明细与前端展示）。
- 测试接缝：`notify_cache_test`、`notify_domain_service_test`、`notify_controller_test`（新增）、`td_place_order_validation_test` / `td_order_report_test` / `td_api_assembly_test`、前端 `notify.spec` / `NotifyDrawer.spec` / `AppNotifyPopup.spec` / `wsHandlersNotifyUi.spec` / `OrderTicketPanel.spec`；真实双 toast 与折叠展开为真栈验收（⏳）。

## Amend (#1310)

**落地口径（#1310 实现票，2026-12-31；不改本 ADR 原文）**：

- **通知出口拆分**：既有 `OrderManager::notify_order_rejected`（WARN、含 `## Amend (#1225)` 的 `Ready` 阶段门）原样保留，只服务四类 CTP 拒单 / 撤单回调（`OnRspOrderInsert` / `OnErrRtnOrderInsert` / `OnRspOrderAction` / `OnErrRtnOrderAction`）；新增 `OrderManager::notify_order_failed`（WARN、**不设**账户阶段门）服务 #1310 补齐路径（本地拒单 / 整笔发送失败 / 部分 leg 发送失败 / 风控拦截 / 无会话）。#1225 阶段门未重开。
- **补齐站点与 popup 分类**（白名单 22 → 25，新增表 C；逐站点登记见契约 notify-ui「toast 白名单」表 C）：
  - `/*popup=*/true` 3 处：风控拦截（`reject_order(req, "风控拒绝: ...", /*popup=*/true)`，仍写 `DZ_FRAME_TD_RISK_REJECT`，通知只经统一出口发一次、不重复）、整笔 `ReqOrderInsert` 返回非 0（`reject_order(req, "CTP 下单失败: ret=...", /*popup=*/true, <失败 leg OrderRef>, "委托发送失败：接口返回 <ret>")`——remark 保留既有机器文本，通知正文按契约文案规范用中文自然句）、部分 leg 发送失败（`notify_order_failed(..., /*popup=*/true)`）；
  - 默认 `popup=false`（显式 `/*popup=*/false`，不进正向计数）：不支持的枚举、未就绪、暂停交易、未知合约、规划失败 / 空规划、`api_` 未初始化、整笔与部分 leg 映射失败；无会话路径由 `TdApi::on_order_req` 发 `notify_ui_.warn(..., /*popup=*/false, account_id)`（显式带 `account_id`、原因「账户未连接」）。
- **统一出口与消息字段**：`reject_order(req, reason, popup, order_ref = {}, notification_reason = {})` 在既有 `ORDER_REPORT(REJECTED)` + 落库（try/catch）之后发恰好一条通知；新增纯函数 `order_failed_message(display_name, account_id, instrument_id, order_id, order_ref, reason)`，正文「下单失败：账户 <展示名>[（<账户ID>）] 合约 <合约> 订单号 <id> 订单引用 <ref>：<原因>」（可得则得）；未就绪与整笔发送失败的通知原因用用户可读中文（「交易未就绪」/「委托发送失败：接口返回 <ret>」），remark 保留既有机器文本，不把英文状态枚举 / `key=value` 带进通知正文（notify-ui 文案规范）；既有 `order_rejected_message` 与 CTP 拒单文案逐字不变；级别统一 `WARNING`。
- **不伪造行**：查不到本地委托的 CTP 拒单仍不写 `ORDER_REPORT` / 订单行；部分 leg 发送 / 映射失败不推整笔 `REJECTED` 帧（既有语义），只发一条通知；本地拒单 / 无会话的 `REJECTED` 行是既有语义。部分 leg 映射失败分支为防御路径（公开 `place_order` 前置枚举闸门与 `to_input_order_field` 判定集相同），其通知与部分发送失败共用出口形态，文案由纯函数单测覆盖，不为测试开后门。
- **诊断日志**（决策 5 落地，本轮仍不发通知）：`OnRspError` 未匹配记 WARN `td rsp error unmatched`（`account` / `state` / `request_id` / `error_id` / `error`）；`OnRspError` 旧代际迟到记 WARN `td rsp error stale generation`（同字段）；`OnRtnOrder.StatusMsg` 非空记 WARN `td rtn order status msg`（`account` / `order_id` / `order_ref` / `status` / `detail`）；三者均不产生 `NOTIFY_UI`。
- **契约与组件文档同步**：notify-ui（表 C、计数 25、补齐说明与实盘取证项改为已落地）、td-risk-reject（#1310 已落地措辞）、td-order（核对 AUTO fail-closed 与无会话拒单通知表述，已与契约一致、无需改动）、dztd_ctp（补齐通知、暂停 / 风控 / 无会话、诊断日志）。白名单增删仍由用户决定。

## Amend (#1311)

**落地口径（#1311 实现票，2026-12-31；不改本 ADR 原文）**：

- **删除下单板派生 toast**：`OrderTicketPanel.vue` 的 `settleWithReport` 只清除等待定时器与 `pendingOrderId`，不再读取 `ORDER_REPORT(Rejected)` 的 `remark`、不再调用本地 `toast.error`；纯前端校验、提交请求失败（`orderTicketPlaceErrorText`）与等待超时（`ORDER_TICKET_REPORT_TIMEOUT_TEXT`）本地反馈保留；下单板提交回执仍是常驻行内文本（ADR 0080 决策 4）。`NOTIFY_UI` 路径（`notify` store / 常驻 toast / 消息中心）未改。
- **统一收口 `remark` 现拼提示**：删除 `orderTicket.ts` 的 `orderTicketRejectedText`；改价对话框的新单被拒状态（`orderReprice.ts` 的 `reported_rejected`）只保留新委托编号并如实显示「新单被拒」（契约 webui-ws §5 第 19 条），不再携带或拼入 `remark` 原因（契约 webui-ws §5 第 28 条 / 契约 UI 通知「来源规则」，ADR 决策 1）；`useOrderReprice.ts` 只按 `Rejected` 状态转移。失败原因统一由 `NOTIFY_UI` 进入消息中心（`popup` 决定是否常驻 toast）。
- **测试**：`OrderTicketPanel.spec` 断言 `td_order_report`（含拒单、超时后迟到拒单）不自行 toast、`NOTIFY_UI` 已弹一条时 `ORDER_REPORT` 不追加（无双 toast）；`orderReprice.spec` / `CancelOrderDialog.reprice.spec` 断言新单被拒不把 `remark` 拼进界面；`orderTicket.spec` 移除 `orderTicketRejectedText` 用例；通知中心 / 常驻 toast / 抽屉既有测试保持通过。真实 dzweb 栈 / 浏览器端到端验收（隔离验证栈 + 真实浏览器，真实 CTP `OnRspOrderInsert` 拒单只出现一条 `NOTIFY_UI` 常驻 toast、无「委托被拒」派生 toast；网关风控 `popup=true` 拒单同样仅一条）已实测通过。
- **文档**：`docs/components/dzweb.md` 来源收口标为已落地并同步改价对话框口径；`DESIGN.md` 下单板反馈段落校正提交回执为常驻行内文本、补改价对话框不拼 `remark`。契约 `notify-ui` / `rest` / `webui-ws` 在 #1303 已落盘的口径与本票实现一致，无需再改。

## Amend (#1312)

**落地口径（#1312 实现票，2026-12-31；不改本 ADR 原文）**：

- **缓存折叠漏斗（`NotifyCache`）**：新增 `kRecentMax = 20`；`try_fold` 命中冷却内折叠时，首次以折叠前条目的顶层 `timestamp` + 顶层 `message` 作为 `recent` 首项，再追加本次 `{timestamp: now_sec, message: 本次原始 message}`，按发生时间**稳定升序**（同秒旧在前、新在末；乱序到达按 `timestamp` 插入），超过 20 条从最旧端丢弃；顶层 `message` 始终是首条事件正文（不改写）、顶层 `timestamp` 更新为最近事件时间（乱序到达取较新值不回退）、`count` 继续累计真实次数；`count > 1` 必有 `recent`、`count > recent.length` 为合法状态；冷却/指纹/配额/开关语义不变。未折叠条目（含冷却后新 epoch）无 `recent`、`count` 恒为 1；`add` 剥离发送侧误填的 `recent` 并归一化 `count`，保证 `recent` 只由折叠漏斗写入且 `count > 1` 必有 `recent`。
- **WS / REST 同形**：`NotifyDomainService` 命中折叠时广播缓存折叠后的条目（含 `recent`）、未命中时广播 `add` 补齐后的条目（无 `recent`），广播与缓存条目逐字段一致；`GET /api/notifications` 返回缓存条目（含可选 `recent`），保持缓存写入顺序（旧→新），`notify_cache_ == nullptr` 仍 200 空数组。
- **前端**：`NotifyUiPayload` / `NotifyRecentEntry` 由 schema 生成类型单源提供（`npm run gen:types` 幂等）；notify store 的 `NotifyItem.recent` 与顶层 `timestamp` 同口径为毫秒（payload Unix 秒 ×1000，防御解析过滤非法项/空数组按缺省），`push` 折叠命中就地更新 `count`/`timestamp`/`recent` 且不重弹 toast，`applyBaseline` / `mergeBaseline`（精确 epoch 与折叠候选）同步 `recent`，`foldKey` 与基线对齐仍用顶层首条 `message`；旧基线/旧条目无 `recent` 不覆盖本地已有 `recent`；`wsHandlers` 的 `notify_ui` 透传 `recent`。
- **前端展示**：消息中心与仪表盘消息面板共用 `composables/notifyRecent.ts` 纯函数；主展示取 `recent` 末项 + `×count`，无 `recent`（旧数据 / 未折叠）回落顶层 `message` 且不渲染展开入口；有 `recent` 可展开/收起查看最近 N 条（明细**最新在前**，每条显示时间 + 原始 `message`，抽屉绝对时间 / 面板相对时间）；`count > recent.length` 在展开入口旁显示「最近 N 条，共 count 次」；`count > 1` 不重复弹 toast。
- **测试**：后端 `notify_cache_test`（初始 / 追加 / 升序同秒 / 上限 20 丢最旧 / 顶层 `message` 不变 / 冷却后新 epoch / 跨 account 不串 / 未折叠无 `recent` 且剥离伪造 / `count > recent.length`）、`notify_domain_service_test`（广播与缓存逐字段一致）、新增 `notify_controller_test`（载荷字段 / 缓存顺序 / `recent` 升序 / 空缓存与禁用写入边界）；前端 `notify.spec` / `NotifyDrawer.spec` / `DashboardView.spec` / `notifyRecent.spec` / `wsHandlersNotifyUi.spec` / `wsDiscriminated.spec` / `AppNotifyPopup.spec`。真实栈与浏览器验收（WS/REST `recent` 展示、展开、旧数据兼容）已执行，证据见交接收尾记录。
- **文档**：契约 `notify-ui` / `rest` / `webui-ws`（含 §2.2 与 §5 第 28 条）补充缓存顺序、展开明细最新在前、无 `recent` 不渲染展开入口与摘要位置口径；`docs/components/dzweb.md` 标为已落地并登记新测试与共享纯函数。
