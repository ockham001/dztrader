# ADR 0093: CTP 下单拒单一律发常驻 toast，不做错误码分类

## Status

Accepted（2026-12-26，设计会话；用户逐条拍板）。部分取代 [ADR 0080](0080-notify-presentation-popup-only-toast.md) 决策 3 的「柜台『资金不足』类拒单（其余拒单保持不 toast）」一句；ADR 0080 决策 1（消息中心必达面 + toast 可选增强面）、决策 2（`popup` 即是否出 toast）与 ADR 0060 决策 1/2/4/5 保留。

## Context

ADR 0080 决策 3 的 toast 白名单只收「柜台资金不足类拒单」，由动态判据 `is_insufficient_funds_reject`（CTP ErrorID 31 或 ErrorMsg 含「资金不足」）决定 `popup`。用户实机看到日志 `td err rtn order insert | account=116949 error_id=50 error_msg="CTP:平今仓位不足"` 及随后的 `order_ref not found` warning：`OrderManager::on_err_rtn_order_insert`（以及 `on_rsp_order_insert`）在按本会话坐标查不到本地委托时早退，既不写委托回报也不发通知——该拒单在委托表、消息中心、toast 三处都不存在，只剩日志。能定位本地委托的路径虽发通知，平今/平昨仓位不足等交易所拒单按白名单只进消息中心、不出 toast。

用户要求「这种除了日志还要 notifyui」，并明确**不要按错误码 switch 区分/翻译，直接把 CTP 的 ErrorID 与 ErrorMsg 原文放进通知**。

## Decision

1. **下单拒单一律通知 UI，且一律 `popup=true`（常驻 toast）**：`OnRspOrderInsert` / `OnErrRtnOrderInsert` 只要 `ErrorID != 0`，必须产生一条 `NOTIFY_UI`（消息中心必达 + 常驻 toast）；不再按错误码/文本判断是否弹 toast，`is_insufficient_funds_reject` 动态判据与 ADR 0080 的「其余拒单保持不 toast」取消。撤单被拒（`OnRspOrderAction` / `OnErrRtnOrderAction`）维持 `popup=false`（只进消息中心）。
2. **通知正文原样回传 CTP 错误码与错误字符串**：不做错误码 → 分类/中文转译，文案带账户展示名、合约、订单引用、`ErrorID` 与 `ErrorMsg` 原文；payload 的 `account_id` 照旧写入（消息中心元信息显示账户）。交易所拒单可带自有 `ErrorMsg` 文本（不一定复用 CTP error.xml 的码），原样展示是唯一忠实口径。
3. **任何 CTP 报单拒单回报都不只剩日志**：`on_rsp_order_insert` / `on_err_rtn_order_insert` 先按与 `on_rtn_order` 相同口径定位本地委托（当前会话键查不到时，在唯一匹配时回落到 `find_by_order_ref_unique`）；定位成功照旧写 `ORDER_REPORT(Rejected)`（委托表可见）；定位失败或 `input_order` 缺失时**仍发通知**（用可得的账户、错误码、原文），**不伪造委托回报行**。
4. **本地拒单不在本条范围**：平台本地校验/风控/无会话/发送失败的拒单继续走既有 `ORDER_REPORT(Rejected)`（委托表与下单板提示），不因此新增 `NOTIFY_UI`。内部告警（`order_ref not found`、`no input_order`）只写日志，不把内部 warning 文案发给用户。

**为什么不用原来的动态判据继续收窄**：用户明确不要错误码 switch；交易所可能只给自有文本，按码/文本判定既易漏又需维护；下单被拒是操作员必须知道的业务结果。**为什么不把查不到的拒单也造委托行**：定位不到本地委托时没有本地 `order_id`，伪造行会污染委托表与策略回报语义。**为什么撤单被拒不弹 toast**：撤单是用户主动动作，操作员当场能看到失败结果，不会误判账户状态。

## Consequences

- 正面：任何 CTP 下单拒单都不再只留在日志；提示直接保留 CTP 原始错误码与文本，无需维护错误码分类表。
- 负面：策略试探/套利的高频拒单现在也会弹常驻 toast；靠 dzweb 的冷却折叠（ADR 0060/0064）与常驻配额（ADR 0063）限制屏上噪音，若实机仍嫌吵，后续由用户决定收窄白名单。
- 文档：`docs/frame_contracts/notify-ui.md` 的 toast 白名单表（去掉动态判据 `is_insufficient_funds_reject`，登记全部下单拒单字面站点、撤单被拒 `popup=false`）；`docs/frame_contracts/rest.md` §2.9/§4 拒单说明；`GLOSSARY.md`「常驻通知」示例。代码在后续实现票更新（白名单标记 `/*popup=*/true`、判据与测试删除）。
- 术语：「UI 通知」「常驻通知」定义不变，仅示例与白名单口径更新。

## Amend (#1225)

**登录重放期（账户未到 `Ready`）的拒单不产生 UI 通知**（2026-12-28 设计会话拍板，#1225）。决策 1 与决策 3 的「一律通知」增加例外：在拒单通知的统一出口判断账户会话状态，非 `Ready`（登录链各中间态、断线后的 Idle / Connecting、登录失败态等）时不发 `NOTIFY_UI`——既不进消息中心也不弹 toast，只保留既有 ERROR/WARN 日志与委托处理（能定位本地委托时照旧写 `Rejected` 委托回报、释放预冻结、落库/推帧；查不到本地委托时仍只留 WARN 日志、不造委托行）。进入 `Ready` 之后全部实时分支维持决策 1/2/3：下单拒单一律 `WARNING` + `popup=true`，实时查不到本地委托仍通知，撤单被拒 `popup=false`。

**为什么**：CTP 每次重新登录会重放当前交易日的私有流回报（含 `OnErrRtnOrderInsert`），该回报在登录尚未就绪阶段到达；旧实现无阶段判断，于是每次重登都把已发生过的拒单当新事件发通知并刷新 dzweb 折叠计数（实机 2026-12-28 两次登录重放同一 `order_ref=27` 的周五夜盘拒单）。**不做**：不追溯清理消息中心旧条目、不改 dzweb 折叠/冷却、不判断事件来源或会话归属（若重放迟到至 `Ready` 后到达，按实时事件处理）。改判据只针对拒单通知，不动委托写入/重放过滤；《帧契约：UI 通知》《帧契约：REST API》与 `dztd_ctp` 组件文档随 #1226 实现票同步。

## Amend (#1303)

**决策 4 由 [ADR 0098](0098-notification-source-and-recent.md) 部分取代**：平台本地拒单（`ReqOrderInsert` 返回非 0 整笔/部分 leg、部分 leg 发送/映射失败、风控拦截、本地校验 / 无会话等）不再是「不新增 `NOTIFY_UI`」——至少产生一条 `NOTIFY_UI` 并在消息中心可查；本地输入 / 状态校验类默认 `popup=false`，发送失败 / 风控 / 最终未发出等业务结果可 `popup=true`；定位不到本地委托时仍不伪造 `ORDER_REPORT` 委托行。决策 1–3 与 `## Amend (#1225)` 的账户阶段门（非 `Ready` 拒单不通知）全部保留；`OnRspError` 未匹配请求与 `OnRtnOrder.StatusMsg` 本轮只加诊断日志，不立即发通知。
