# 帧契约：UI 通知

覆盖 `dztrader::FRAME_NOTIFY_UI` 一个帧。单向通知（所有进程可见，dzweb 处理），无 RTN 配对。总则见《帧契约：通用规则》。

帧使用 `dztrader::ExtFrameHeader` 扩展头（无 `instance_id`），发送方身份在 payload 的 `source` 字段。

发送侧真相源：`libs/platform/include/dztrader/platform/notify_ui.h`（`NotifyUi`：`error` / `warn` / `info` 的 `popup` 默认值**统一为 false**，均可显式覆盖；ADR 0080 决策 2）。

---

## dztrader::FRAME_NOTIFY_UI

**语义**：向 UI 推送通知消息
**数据流**：形态 6（总则 §4.2）——各进程 → dzweb → 前端；无前端入口；不进镜像，dzweb 转发 payload 并 WS 广播 `notify_ui`
**Payload**：JSON

| 字段 | 类型 | 说明 |
|------|------|------|
| `source` | string | 通知来源（进程名或策略 ID，总则 §5 身份边界） |
| `level` | string | 级别：`"info"`/`"warning"`/`"error"`（与《帧契约：日志》的 log level 规范全称一致） |
| `message` | string | 通知正文；折叠条目的顶层 `message` 保持首条事件正文（主展示取 `recent` 最新一条，见「前端义务」） |
| `timestamp` | time_t | Unix 秒级时间戳；折叠条目的顶层 `timestamp` 更新为最近一次事件时间 |
| `popup` | bool | **唯一判据：是否出常驻 toast**（不自动消失、需用户手动关闭、不遮挡）；默认 false = 只进消息中心。见「前端义务」 |
| `account_id` | string | **可选**。账户维度（产生该通知的账户 ID）；缺失 = 与账户无关的进程级通知。非空时参与 dzweb 折叠指纹，避免不同账户的同类消息被折叠成一条（ADR 0080 决策 7） |
| `count` | int | 可选，默认 `1`。同一事件被去重折叠的次数；`1` 表示未折叠，可大于 `recent.length`（更早事件已按上限丢弃）。**由 dzweb 填**（发送侧不填），见「dzweb 处理」 |
| `recent` | array\<object\> | **可选**。折叠明细，最多 **20** 项，按发生时间**升序**（最旧在前、最新在末）；每项 `{ "timestamp": <Unix 秒 int>, "message": <该次原始 message string> }`（可预留可选扩展字段，不强制结构化业务字段）。**由 dzweb 折叠漏斗填写**（发送侧不填）；未折叠条目可缺省；`count > 1` 时必须存在。`count` 可大于 `recent.length`，见「dzweb 处理」/「前端义务」（ADR 0098 决策 6；#1312 已落地） |

**时序**：无 RTN

**约束**：
- 纯通知：**不携带任何 pending 清除语义**——前端仅显示消息，不清除任何进行中的请求状态
- `source` 在 payload，不在帧头；dzweb 收到后直接转发 payload，不注入/改写 `source`（`count` 与折叠时的 `recent` 除外，它们是 dzweb 折叠漏斗的写入字段；`account_id` 由发送侧写）
- 发送侧 fire-and-forget：写入失败仅记日志，无重试、无反馈
- **同一事件只有一个级别**：禁止同一事件既发 `warning` 又发 `error`。持续故障靠 `count` 折叠表达，不靠降级级别（ADR 0060 决策 2）
- 产生侧是**显式白名单**，不从日志级别自动桥接（ADR 0060 决策 1）。**toast 白名单同样由产生侧显式声明**（`popup=true`）：明细见下面「toast 白名单」表；其余通知 `popup=false`、只进消息中心
- **拒单通知的账户阶段门（#1226 / ADR 0093 Amend #1225；ADR 0098 决策 2 保留）**：只有账户当前处于 `Ready` 后收到的 CTP 拒单回调才产生通知；登录链未 `Ready` 期间（`Confirming` / `LoadingInstruments` / `QueryingSettlement` 等中间态、断线后的 `Disconnected` / `Idle` / `Connecting`、登录失败态等）的四类拒单回调（`OnRspOrderInsert` / `OnErrRtnOrderInsert` / `OnRspOrderAction` / `OnErrRtnOrderAction`，`ErrorID != 0`）**不产生 `NOTIFY_UI`**，只留既有 ERROR/WARN 日志与委托回报处理。判据只看账户当前状态是否为 `Ready`，不追溯事件来源（重放迟到至 `Ready` 后到达则按实时事件处理）

## 消息来源与下单失败补齐（ADR 0098；实现票 #1310 / #1311）

**来源规则（决策 1）**：后端主动推送 / 异步发生的业务失败一律经 `NOTIFY_UI`（必进消息中心；`popup` 只决定是否常驻 toast）。`ORDER_REPORT` 是**数据面**，只更新委托状态与关闭下单板等待态，不再驱动前端 toast；下单板不得由 `ORDER_REPORT(Rejected)` 的 `remark` 派生本地「委托被拒」toast，前端不得再从 `remark` 拼后端失败提示。纯前端校验、请求-响应失败与等待态超时等本地即时反馈保留。

**补齐范围（决策 3，#1310 已落地）**：以下此前后端只写日志 / 只推 `ORDER_REPORT` / 只走风险帧的下单失败，都至少产生一条 `NOTIFY_UI`（WARNING，须带可得定位字段：账户展示名 / 账户 ID、合约、订单引用 / 订单编号、错误码 / 原因，能得则得）。会话内本地拒单 / 整笔发送失败经统一出口 `OrderManager::reject_order(..., popup)` 在既有 `ORDER_REPORT(REJECTED)` + 落库之后发恰好一条通知；补齐路径经 `OrderManager::notify_order_failed`（WARN，不设账户阶段门）出口，无会话路径由 `TdApi::on_order_req` 发一条同口径 WARN（显式带 `account_id`、`popup=false`）；部分 leg 失败只在分支处发一条通知、不推整笔拒单帧：

- `ReqOrderInsert` 返回非 0（整笔与部分 leg）；
- 部分 leg 发送 / 映射失败；
- 风控拦截（仍写既有 `dztrader::FRAME_TD_RISK_REJECT` 帧，通知仅由统一出口发一条，**一条、不重复**）；
- 本地拒单：不支持的枚举、未就绪、未知合约、暂停交易、字段不支持、规划 / 映射失败、`api_` 未初始化、无会话等。

**popup 原则（决策 4）**：柜台 / 交易所拒单、`ReqOrderInsert` 发送失败（含部分 leg）、风控拦截、最终没发出 / 被拒的业务结果可 `popup=true`；本地输入 / 状态校验类（未知合约、暂停交易、字段不支持、规划 / 映射失败等）默认 `popup=false`，只进消息中心。每个产生侧显式声明（沿用 `/*popup=*/true` 标记与白名单逐站点登记，见「toast 白名单」）；逐站点已按此原则显式声明并登记在表 C（当前树计数 25 = 表 A 16 + 表 B 6 + 表 C 3）；默认 `popup=false` 的本地校验 / 状态类与无会话路径显式写 `/*popup=*/false`，不参与正向计数。

**不伪造委托**：定位不到本地委托时**不伪造 `ORDER_REPORT` 委托回报行、不伪造订单**（与 B1/B2/B4/B5 既有口径一致）；部分 leg 失败不推整笔 `REJECTED` 帧；本地拒单 / 无会话的 `REJECTED` 行是既有语义。内部告警（`order_ref not found` / `no input_order` / `no rsp_info`）只写日志。

**保留的账户阶段门**：ADR 0093 决策 1/2/3 与 `## Amend (#1225)` 的账户阶段门全部保留——登录链未 `Ready` 期间的 CTP 拒单 / 撤单回调（四类回调，`ErrorID != 0`）不产生 `NOTIFY_UI`，只留日志与委托回报；其它通知（含本地拒单补齐）不在此阶段门范围；#1303 / #1310 不重开该门（ADR 0098 决策 2）。既有 `OrderManager::notify_order_rejected`（含 #1225 非 `Ready` 抑制）原样保留，只服务四类 CTP 拒单 / 撤单回调；补齐路径的 `OrderManager::notify_order_failed` 不设账户阶段门。撤单被拒维持 `popup=false` 只进消息中心。

**实盘取证项（决策 5）**：`OnRspError` 未匹配请求与 `OnRtnOrder.StatusMsg` 已补可检索诊断日志（#1310 已落地），**不产生 `NOTIFY_UI`**：未匹配 `OnRspError` 记 WARN `td rsp error unmatched`（含 `account` / `state` / `request_id` / `error_id` / `error`）；`OnRspError` 旧代际迟到记 WARN `td rsp error stale generation`（同字段）；`OnRtnOrder.StatusMsg` 非空记 WARN `td rtn order status msg`（含 `account` / `order_id` / `order_ref` / `status` / `detail`）。待实盘确认存在可捕获的错误原因后再评估是否补通知。

**取代关系**：ADR 0098 部分取代 ADR 0093 决策 4（平台本地拒单不再是「不新增 `NOTIFY_UI`」）与 ADR 0080 决策 3 的白名单范围（新增下单失败补齐类别及 popup 原则）；ADR 0080 决策 1/2、ADR 0093 决策 1/2/3 与 #1225 阶段门保留。本轮不改现有归一化指纹、不引入显式去重键。

**dzweb 处理**：
- 收到后 WS 广播（消息名 `notify_ui`，见契约 webui-ws）
- 存入最近通知环形缓存（供前端查询历史通知，条数可配）；**不进镜像**（不在 snapshot 中）
- 解析失败仅记日志丢弃（防御性，不广播）
- **合并去重**（唯一漏斗，ADR 0060 决策 4；折叠明细 ADR 0098 决策 6，#1312 已落地）：指纹 = `source + level + account_id + 归一化文本`，归一化 = 抠掉订单号 / 时间戳 / 价格等动态值；`account_id` 缺失或空串时该段为空（与不含该维度时等价）。同一指纹在**冷却**内合并为一条并 `count++`、把本次 `{timestamp, message}` 追加进 `recent`（按发生时间升序、只保留最近 20 条并丢弃最旧）、把顶层 `timestamp` 更新为最近一次事件时间、**不重复广播**，只就地更新后广播一次；顶层 `message` 始终保持首条事件正文（`foldKey` / 基线合并沿用首条对齐）；`count` 可大于 `recent.length`；`recent` 只由 dzweb 折叠漏斗写入（发送侧不填），未折叠条目可缺省、`count > 1` 时必须存在；冷却内重复**更新最后发生时间**；同一指纹经**冷却**（`age >= cooldown`）后才允许作为新条目重新出现。**冷却时长可配**（`webui.json` 的 `notify.dedup_cooldown_sec`，默认 600s；`<= 0` 表示关闭去重）。**冷却必须大于产生侧的持续故障通知间隔**（td 持久化故障为每 5 分钟一次，契约 td-data-sync §4）——两者相等时每条通知都跨冷却被判成新条目，`count` 永远累加不起来（ADR 0061 / #530）。
  **只有一个时间参数**：历史实现另有一个「窗口」（`dedup_window_sec`），但它只参与 `<=0` 的开关判定、从未参与 `age` 比较，填任何值行为都相同；该参数已删除，折叠判据只有冷却（ADR 0064 / #539 M1）。
  **冷却的判据是 payload 自带的 `timestamp`（发送方产生事件的时间），不是 dzweb 收到的时间**——转发有延迟或积压时按收到时间判会把「同一事件跨冷却」误判进冷却内。`timestamp` 缺失或非整数时回退为 dzweb 当前时间。
  缓存上限（`notify.cache_size`）淘汰优先于冷却：某条被挤出缓存后，同指纹下次出现按**新事件**处理（`count` 从 1 重建）。
- 「已转发」轨迹日志用 DEBUG：转发不是独立事件，不得以 `warning` 形态再报一次（ADR 0060 决策 5）
- 广播的 payload 必须**含补齐后的 `count`**（未折叠时 `count=1`）与折叠时的 `recent`（未折叠条目可缺省；`count > 1` 时必须存在）：首条与折叠后的形状一致，REST 基线与 WS 增量同形（含可选 `recent`），前端无需区分两条路径、不保留两套解析
- `account_id` 原样透传（不注入、不改写）：缓存条目与 REST 基线 / WS 增量同形

## 文案规范

面向交易员 / 盯盘员的所有用户可见通知正文（`message`）与后台检查展示文本（`system_alerts` 的 `issues[].text`，契约 webui-ws §2.6）遵守同一口径：

- **中文自然句、结论先行**：优先中文可读的自然句；先说明问题类别与对象，再给必要标识；不写 `key=value`、`state=` 等机器结构，不直接暴露英文状态枚举、函数 / 字段 / 配置字段名、内部进程名（如网关进程名）与 `GLOSSARY.md` 的避免词。
- **术语按 `GLOSSARY.md`**：交易接口、行情源、交易账户、账户名称、会话区间、登录宽限期、持仓匹配、持仓差值、策略净仓等；用户可见通知不使用「交易网关」「行情网关」等避免词。
- **同类聚合**：同一次检查 / 同一次事件的多条同类问题合并为一条（列账户 / 合约标识与数量），不逐项展开进度、阶段、实际 / 策略数字；检查通知仍只在首次从非 `warn` 转入 `warn`（或恢复后再次进入）时发一条，连续 `warn` 不重复、`unknown` 不通知；摘要不带引导语（如 `交易账户登录未就绪：<账户 ID 列表> 已超过登录宽限期`、`策略持仓不匹配：账户 <账户 ID 列表> 共 <N> 个合约`）。
- **细节落点**：详细排障细节由顶栏状态明细（`issues[].text` 保留账户 ID、合约、状态中文名、进度当前 / 总、差值、失败原因等）、对应页面与结构化日志承载；通知正文不承担逐项明细。检查首次转入 `warn` 另写结构化 WARN 日志（英文 `prose | k=v`，含全部 `warn` 级 issue 细节）；`issues[].key` / `level` 与载荷结构不变。
- **原始错误保留**：柜台 / 交易所原始 `ErrorID` 与 `ErrorMsg` 保留原文，不翻译、不分类、不改写。
- **边界不变**：通知级别、`popup` 即时提示规则、去重与冷却、缓存容量与消息中心呈现形态均不变（ADR 0080 / ADR 0064 / ADR 0093）；不追溯改写旧历史条目；`bar_strategy` 的宿主命令输出与通知不改。

## toast 白名单（US33：可被单条 grep 看全）

白名单 = **当前树 25 处字面站点**（表 A 16 处 + 表 B 下单拒单 6 处：两函数 × 三条分支 + 表 C 下单失败补齐 3 处，逐条登记）+ **显式豁免**（表 B 末行撤单被拒 `/*popup=*/false` 与表 C 默认 `popup=false` 的本地校验 / 状态类 / 无会话站点，均不参与正向计数）。判据是「操作员需要第一时间知道，否则可能误判系统状态」（ADR 0080 决策 3；CTP 下单拒单一律 `popup=true`、不按错误码/原因文本区分，部分取代 ADR 0080 决策 3 的「资金不足类拒单」一句，见 ADR 0093）；白名单的增删仍由用户决定，本表随实现同步维护。

> **#1310 补齐站点说明**：ADR 0098 补齐的下单失败 / 风控 / 本地拒单通知已落地（#1310），逐站点登记在表 C：`popup=true`（3 处）写成 `/*popup=*/true` 形态并进入正向计数（风控拦截、整笔 `ReqOrderInsert` 返回非 0、部分 leg 发送失败）；默认 `popup=false`（显式 `/*popup=*/false`）的本地校验 / 状态类站点（不支持的枚举、未就绪、暂停交易、未知合约、规划失败 / 空规划、`api_` 未初始化、整笔与部分 leg 映射失败）与无会话路径只进消息中心、不进入正向计数。补齐路径经 `OrderManager::notify_order_failed`（WARN，不设账户阶段门）出口，每条失败一条、不重复；实盘取证项（`OnRspError` / `StatusMsg`）只记诊断 WARN 日志、不发通知。

### 可审查的写法（唯一）

白名单站点一律写成 `/*popup=*/true` 标记形态（`true` 前放该注释），于是：

```
git grep -nE '/\*popup=\*/true' -- apps libs ':!*test*' ':!*spec*'
```

命中数**恰好等于字面站点总数**（表 A 16 处 + 表 B 下单拒单 6 处 + 表 C 3 处 = 25；计数口径见表 C 末段；命令的 `-- apps libs` 路径限定了扫描面，文档里出现该标记不算站点）。**为什么必须标记**：`popup` 在生产代码里有四种形状（位置实参 / `/*popup=*/` 实参 / 指定初始化器 / JSON 字面量键），未标记时**没有任何单条 grep 能看全**——即使按最宽模式 `popup[^;]*true` 也会漏掉位置实参（其 `true` 所在行根本没有 `popup` 字样），`popup=.*true` 只覆盖行内含 `popup` 的少数站点。标记把「是否打扰」写在 `true` 旁边，审计面才闭合。负向写法 `/*popup=*/false` 与「不写」**行为完全相同**（都只进消息中心）；它只是**显式豁免**，用于同一函数既有 true 又有 false 调用点的形状——ADR 0093 即由 `notify_order_rejected` 承担：撤单被拒站点 `OrderManager::on_rsp_order_action` / `on_err_rtn_order_action` 调用 `notify_order_rejected(..., /*popup=*/false)`（只进消息中心），下单拒单站点一律字面 `/*popup=*/true`。不要用 `/\*popup=\*/` 前缀模式去统计负向站点。补齐范围（#1310）的 `popup=true` 站点沿用同一 `/*popup=*/true` 标记形态并逐站点登记入表 C；默认 `popup=false` 的本地校验 / 状态类与无会话站点不参与正向计数。

### 表 A：既有字面站点（当前 16 处）

| # | 站点 | 依据 |
|---|---|---|
| 1 | `apps/ctp/td/td_state.cpp:126` 交易连接超时 | ADR 0080 决策 3「登录链失败」；ADR 0059 决策 1（失败停在该段） |
| 2 | `apps/ctp/td/td_state.cpp:161` 认证失败 | 同上 |
| 3 | `apps/ctp/td/td_state.cpp:209` 交易登录失败 | 同上 |
| 4 | `apps/ctp/td/td_state.cpp:268` 结算单确认失败 | 同上 |
| 5 | `apps/ctp/td/td_state.cpp:316` 合约加载失败 | 同上 |
| 6 | `apps/ctp/td/td_state.cpp:337` 持仓基准查询失败 | ADR 0080 决策 3「持仓基准查询失败」；ADR 0049 决策 3。**#790 起该 `popup` 由状态机 `on_position_query_failed` 的 `TdNotification` 携带**（会话侧 `push_notification` 只拼正文），A 审的字面标记因此从 `td_account_session.cpp` 移到状态机——站点仍是同一个业务事件，`popup=true` 语义未变 |
| 7 | `apps/ctp/td/td_login_finalize.cpp:24` 登录 flush 屏障超时 | ADR 0080 决策 3「持久化 flush 超时」；ADR 0042 决策 5 |
| 8 | `apps/ctp/td/td_order_manager.cpp` `OrderManager::emit_compliance_alerts`（`notify_` 调用 `/*popup=*/true`） td 合规预警 | ADR 0070 决策 8（阈值告警复用 `NOTIFY_UI`）+ TZQX-0004 留证物（可截图）；ADR 0080 决策 3 的既有 ADR 类 |
| 9 | `apps/ctp/td/td_order_manager.cpp` `OrderManager::request_cross_day_logout`（经 `push_notification` 推送 `/*popup=*/true`） 跨交易日主动登出 | ADR 0049 决策 5（会话不得跨交易日 → 主动登出）；ADR 0080 决策 3 的既有 ADR 类理由：登出是破坏性事件，不立刻知道会误判账户状态 |
| 10 | `apps/ctp/td/td_persist_writer.cpp:684` 交易库损坏后重建（首次失败） | ADR 0042 决策 4（「首次失败 ERROR 弹窗 1 次」）；ADR 0080 决策 3 的既有 ADR 类 |
| 11 | `apps/ctp/td/td_persist_writer.cpp:898` 持久化首次失败 | 同上 |
| 12 | `apps/ctp/td/td_persist_writer.cpp:905` 持久化持续失败（每 5 分钟 1 次） | 同上（ADR 0042 决策 4 的「持续失败」档） |
| 13 | `apps/sysmon/app.cpp:1099` sysmon 时钟 error 档 | ADR 0047（唯一例外）；ADR 0034 静默原则的唯一例外 |
| 14 | `apps/webui/td_account_registry.cpp:257` 跨网关重复账户 | ADR 0056；契约 td-config §5 要求 `NOTIFY_UI` 弹窗 |
| 15 | `apps/ctp/md/md_state.cpp:209` 行情登录失败 / 超时 | **ADR 0080 决策 3 的存量例外**：无可引 ADR，登记理由 = 「行情登录失败是用户主动动作的直接否定结果，不立刻知道会误判行情可用性」（本票 #751 登记，此前只有代码注释） |
| 16 | `apps/ctp/md/md_state.cpp:221` 行情被服务器登出 | **ADR 0080 决策 3 的存量例外**：同上；登出使行情静默失效，不立刻知道会把「数据停了」误判成「没行情」（本票 #751 登记） |

### 表 B：下单拒单与撤单被拒站点（ADR 0093）

ADR 0093 起，**账户 `Ready` 后收到的所有 CTP 下单拒单一律 `popup=true`**（消息中心必达 + 常驻 toast），不按错误码或原因文本区分；撤单被拒维持 `popup=false`（只进消息中心）。**账户阶段门（#1226）**：只有账户处于 `Ready` 后收到的拒单才产生通知；登录链未 `Ready` 期间的拒单 / 撤单错误（四类回调且 `ErrorID != 0`）不产生 `NOTIFY_UI`，只留日志与委托回报（能定位本地委托的下单拒单照旧写 `Rejected` 委托行、释放预冻结、按既有路径推帧落库；查不到本地委托或缺失 `input_order` 仍只记既有 WARN / ERROR、不造委托行）。站点按函数与分支登记（下单拒单通知站点均以字面 `/*popup=*/true` 标记，进入上面的 grep 结果）：

| 站点（函数 / 分支） | 路径与语义 | `popup` | 进入字面 grep |
|---|---|---|---|
| B1 `OrderManager::on_rsp_order_insert` · `input_order` 缺失（`apps/ctp/td/td_order_manager.cpp`） | 仅账户 `Ready` 时：`OnRspOrderInsert` 同步拒单在 `rsp_info` 存在且 `ErrorID != 0` 时仍发通知（不填合约/订单引用）、不写委托回报；`rsp_info` 缺失或 `ErrorID == 0` 不发通知；未 `Ready` 时整个分支不发通知（日志照旧） | `true` | 进入（1 处） |
| B2 `OrderManager::on_rsp_order_insert` · 定位失败（无匹配 / 多义） | 仅账户 `Ready` 时：查不到本地委托发通知（带可得合约/订单引用）、不写委托回报、不释放预冻结；`rsp_info` 缺失或 `ErrorID == 0` 不发通知；未 `Ready` 时只留日志、不通知 | `true` | 进入（1 处） |
| B3 `OrderManager::on_rsp_order_insert` · 定位成功 | 仅账户 `Ready` 时：当前会话坐标或跨会话唯一匹配回落命中，照旧写 `ORDER_REPORT(Rejected)` 并额外 `notify_order_rejected(..., /*popup=*/true)`；未 `Ready` 时照旧写委托回报、释放预冻结、推帧落库，但不发通知 | `true` | 进入（1 处） |
| B4 `OrderManager::on_err_rtn_order_insert` · `input_order` 缺失（同上） | 仅账户 `Ready` 时：`OnErrRtnOrderInsert` 交易所异步拒单（`ErrorID != 0`）仍发通知（不填合约/订单引用）、不写委托回报；未 `Ready` 时只留日志、不通知 | `true` | 进入（1 处） |
| B5 `OrderManager::on_err_rtn_order_insert` · 定位失败（无匹配 / 多义） | 仅账户 `Ready` 时：查不到本地委托（含唯一匹配失败）发通知、不写委托回报、不释放预冻结；未 `Ready` 时只留日志、不通知 | `true` | 进入（1 处） |
| B6 `OrderManager::on_err_rtn_order_insert` · 定位成功 | 仅账户 `Ready` 时：当前会话坐标或跨会话唯一匹配回落命中，照旧写 `ORDER_REPORT(Rejected)` 并额外 `notify_order_rejected(..., /*popup=*/true)`；未 `Ready` 时照旧写委托回报、释放预冻结、推帧落库，但不发通知 | `true` | 进入（1 处） |
| B7 `OrderManager::on_rsp_order_action` / `OrderManager::on_err_rtn_order_action`（同上） | 仅账户 `Ready` 时：`OnRspOrderAction` / `OnErrRtnOrderAction` 撤单被拒（`ErrorID != 0`）调 `notify_order_rejected(..., /*popup=*/false)`，只进消息中心；未 `Ready` 时只留日志、不通知 | `false` | 显式豁免，不参与 |

### 表 C：下单失败补齐站点（#1310，ADR 0098）

ADR 0098 决策 3/4 补齐的下单失败通知（WARN），站点按函数与分支登记（`popup=true` 站点均以字面 `/*popup=*/true` 标记，进入上面的 grep 结果；`popup=false` 站点显式写 `/*popup=*/false`，不参与正向计数）：

| 站点（函数 / 分支） | 路径与语义 | `popup` | 进入字面 grep |
|---|---|---|---|
| C1 `OrderManager::place_order` · 风控拦截（`apps/ctp/td/td_order_manager.cpp`） | `check_order_risk` 命中后经统一出口 `reject_order(req, "风控拒绝: <规则原因>", /*popup=*/true)`：写既有 `ORDER_REPORT(REJECTED)` 并落库与 `dztrader::FRAME_TD_RISK_REJECT` 帧；通知仅由该统一出口发一条（`notify_order_failed`，WARN），不重复 | `true` | 进入（1 处） |
| C2 `OrderManager::place_order` · 整笔 `ReqOrderInsert` 返回非 0（`sent_legs == 0`） | 回滚父单映射后经 `reject_order(req, "CTP 下单失败: ret=<ret>", /*popup=*/true, <失败 leg OrderRef>, "委托发送失败：接口返回 <ret>")`：写既有 `ORDER_REPORT(REJECTED)` + 落库（remark / ext 保留既有 `CTP 下单失败: ret=<ret>` 机读形态）；一条 WARN 通知（含账户展示名 / 账户 ID、合约、订单号、失败的订单引用与用户可读原因「委托发送失败：接口返回 <ret>」，不把 `ret=` / 英文状态枚举带进正文） | `true` | 进入（1 处） |
| C3 `OrderManager::place_order` · 部分 leg 发送失败（`sent_legs > 0`，`ReqOrderInsert` 返回非 0） | 不推整笔拒单帧（既有行为，已发出 leg 照常聚合）；在分支处经 `notify_order_failed(..., /*popup=*/true)` 发一条 WARN 通知（含账户展示名 / 账户 ID、合约、订单号、失败的订单引用、已发出 / 计划笔数与 `接口返回 <ret>`） | `true` | 进入（1 处） |

**默认 `popup=false` 的补齐站点（显式 `/*popup=*/false`，不进入正向计数）**：`OrderManager::reject_order` 统一出口覆盖的本地输入 / 状态校验类拒单——不支持的枚举（价格类型 / 开平 / 方向）、未就绪（通知原因为用户可读「交易未就绪」，remark 保留既有 `交易未就绪: <状态名>` 机读形态）、暂停交易、未知合约、规划失败 / 空规划、`api_` 未初始化、整笔映射失败（`无法映射为柜台委托`）——均写既有 `ORDER_REPORT(REJECTED)` + 落库并发一条 WARN 通知（通知正文用用户可读中文原因，不把 `state=` / `ret=` / 英文状态枚举带进正文，见「文案规范」）；部分 leg 映射失败（不发整笔拒单帧，分支处一条通知，`popup=false`，原因「部分委托无法映射为柜台委托（已发出 N 笔 / 计划 M 笔）」）；无会话路径（`TdApi::on_order_req`，既有 `ORDER_REPORT(REJECTED)` + 落库外由 `notify_ui_.warn(..., /*popup=*/false, account_id)` 发一条 WARN，显式带 `account_id`、原因「账户未连接」）。映射失败分支为防御路径（公开 `place_order` 前置枚举闸门与 `to_input_order_field` 判定集相同，不可由公开接口触发），其通知与部分发送失败共用同一出口形态，文案由纯函数 `order_failed_message` 单测覆盖。

**计数口径**：当前树 `git grep -nE '/\*popup=\*/true' -- apps libs ':!*test*' ':!*spec*'` 命中 **25** = 表 A（16）+ 表 B 下单拒单字面站点（6 = 两函数 × 三条分支）+ 表 C 下单失败补齐字面站点（3）；撤单被拒站点与表 C 默认 `popup=false` 站点是 `/*popup=*/false` 显式豁免，不参与正向计数。补齐站点仍以 `/*popup=*/true` 标记形态逐站点登记。

边界（ADR 0098 部分取代 ADR 0093 决策 4）：平台本地拒单（`ReqOrderInsert` 返回非 0 整笔 / 部分 leg、部分 leg 发送 / 映射失败、风控拦截、本地校验 / 无会话 / 发送失败等）**至少产生一条 `NOTIFY_UI`**（见「消息来源与下单失败补齐」与 ADR 0098 决策 3）；本地输入 / 状态校验类默认 `popup=false` 只进消息中心，最终没发出 / 被拒的业务结果可 `popup=true`。内部告警（`order_ref not found` / `no input_order` / `no rsp_info`）只写日志。下单拒单通知的级别为 `WARNING`，消息中心必达并出常驻 toast；撤单被拒级别同为 `WARNING`、只进消息中心。以上表 B 拒单通知均受账户阶段门约束：只有账户当前处于 `Ready` 后收到的拒单回调才产生通知；未 `Ready` 期间只留日志与委托回报（#1226 / ADR 0093 Amend #1225，ADR 0098 决策 2 保留）。表 C 补齐路径不受该阶段门约束（ADR 0098 决策 2）。

**前端义务**：
- **消息中心是必达面**：所有 `NOTIFY_UI` 一律进入消息中心（及未读计数），与 `popup` 取值无关
- `popup=true` 时必须出**常驻** toast（不自动消失，直到用户确认或关闭），**不得以全屏遮罩、居中模态等阻断操作的形态呈现**（ADR 0060 决策 3）
- `popup=false` 时**只进消息中心，不出任何 toast**（不再有「按级别短暂呈现」这条路径；ADR 0080 决策 1）
- 显示内容以 payload 为准，不得依赖缓存顺序重建状态
- `count > 1` 时应就地更新已有条目的计数与折叠明细（以服务端折叠结果为唯一来源，不自行累加），不得新增一条；`account_id` 相同的同类消息才可就地更新（不同账户的同类消息是不同条目）
- 折叠去重的唯一精算点是 dzweb（契约 webui-ws / rest 的基线 + 增量同形）：前端自定义折叠只能作为渲染层的同 identity 合并，不得改变 `count` 语义
- **重连后通知基线补拉（ADR 0096）**：WS 重连成功后前端重读 `GET /api/notifications`（契约 rest §2.6），把断线期间新产生的通知并入消息中心并标未读；本地已有通知保持原已读 / 未读状态（不因重拉被清空或全部置已读）；**不补发旧即时提示**（toast 仍只由实时通知触发，消息中心必达面与 `popup` 语义不变）；同一通知按既有去重 / 折叠结果合并（契约 webui-ws §5 第 26 条 / §6）
- **折叠最近明细展示（ADR 0098 决策 7）**：消息中心与仪表盘消息面板的主展示取 `recent` 最新一条（升序数组末项）+ `×count`；无 `recent`（旧数据 / 未折叠）时回落顶层 `message` 且不渲染展开入口；可展开查看最近 N 条（展开明细按**最新在前**显示每条 `timestamp` 与原始 `message`，时间格式沿用各面既有口径）；`count > recent.length` 时在展开入口旁显示「最近 N 条，共 count 次」；`count > 1` 仍**不重复弹 toast**（冷却内合并只就地更新）。顶层 `message` 保持首条正文、顶层 `timestamp` 为最近事件时间，仅作回落 / 数据字段；REST `/api/notifications` 与 WS `notify_ui` 同形（含 `recent`），前端不保留两套解析。
- **反馈来源边界（ADR 0098 决策 1）**：`ORDER_REPORT` 只更新委托状态与关闭下单板等待态，**不派生任何 toast**（删除下单板由 `ORDER_REPORT(Rejected)` 派生的「委托被拒」本地 toast，也不得从 `remark` 现拼提示）；后端异步失败以 `NOTIFY_UI` 进入消息中心，`popup` 仅决定是否常驻 toast；纯前端校验、请求-响应失败与等待态超时等本地即时反馈保留。
