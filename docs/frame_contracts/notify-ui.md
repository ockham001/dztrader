# 帧契约：UI 通知

覆盖 `DZ_FRAME_NOTIFY_UI` 一个帧。单向通知（所有进程可见，dzweb 处理），无 RTN 配对。总则见《帧契约：通用规则》。

帧使用 `DzExtFrameHeader` 扩展头（无 `instance_id`），发送方身份在 payload 的 `source` 字段。

发送侧真相源：`libs/platform/include/dztrader/platform/notify_ui.h`（`NotifyUi`：`error` / `warn` / `info` 的 `popup` 默认值**统一为 false**，均可显式覆盖；ADR 0080 决策 2）。

---

## DZ_FRAME_NOTIFY_UI

**语义**：向 UI 推送通知消息
**数据流**：形态 6（总则 §4.2）——各进程 → dzweb → 前端；无前端入口；不进镜像，dzweb 转发 payload 并 WS 广播 `notify_ui`
**Payload**：JSON

| 字段 | 类型 | 说明 |
|------|------|------|
| `source` | string | 通知来源（进程名或策略 ID，总则 §5 身份边界） |
| `level` | string | 级别：`"info"`/`"warning"`/`"error"`（与《帧契约：日志》的 log level 规范全称一致） |
| `message` | string | 通知正文 |
| `timestamp` | time_t | Unix 秒级时间戳 |
| `popup` | bool | **唯一判据：是否出常驻 toast**（不自动消失、需用户手动关闭、不遮挡）；默认 false = 只进消息中心。见「前端义务」 |
| `account_id` | string | **可选**。账户维度（产生该通知的账户 ID）；缺失 = 与账户无关的进程级通知。非空时参与 dzweb 折叠指纹，避免不同账户的同类消息被折叠成一条（ADR 0080 决策 7） |
| `count` | int | 可选，默认 `1`。同一事件被去重折叠的次数；`1` 表示未折叠。**由 dzweb 填**（发送侧不填），见「dzweb 处理」 |

**时序**：无 RTN

**约束**：
- 纯通知：**不携带任何 pending 清除语义**——前端仅显示消息，不清除任何进行中的请求状态
- `source` 在 payload，不在帧头；dzweb 收到后直接转发 payload，不注入/改写 `source`（`count` 除外，它是 dzweb 的唯一写入字段；`account_id` 由发送侧写）
- 发送侧 fire-and-forget：写入失败仅记日志，无重试、无反馈
- **同一事件只有一个级别**：禁止同一事件既发 `warning` 又发 `error`。持续故障靠 `count` 折叠表达，不靠降级级别（ADR 0060 决策 2）
- 产生侧是**显式白名单**，不从日志级别自动桥接（ADR 0060 决策 1）。**toast 白名单同样由产生侧显式声明**（`popup=true`）：明细见下面「toast 白名单」表；其余通知 `popup=false`、只进消息中心

**dzweb 处理**：
- 收到后 WS 广播（消息名 `notify_ui`，见契约 webui-ws）
- 存入最近通知环形缓存（供前端查询历史通知，条数可配）；**不进镜像**（不在 snapshot 中）
- 解析失败仅记日志丢弃（防御性，不广播）
- **合并去重**（唯一漏斗，ADR 0060 决策 4）：指纹 = `source + level + account_id + 归一化文本`，归一化 = 抠掉订单号 / 时间戳 / 价格等动态值；`account_id` 缺失或空串时该段为空（与不含该维度时等价）。同一指纹在**冷却**内合并为一条并 `count++`、**不重复广播**，只就地更新该条的 `count` 与 `timestamp` 后广播一次；冷却内重复**更新最后发生时间**；同一指纹经**冷却**（`age >= cooldown`）后才允许作为新条目重新出现。**冷却时长可配**（`webui.json` 的 `notify.dedup_cooldown_sec`，默认 600s；`<= 0` 表示关闭去重）。**冷却必须大于产生侧的持续故障通知间隔**（td 持久化故障为每 5 分钟一次，契约 td-data-sync §4）——两者相等时每条通知都跨冷却被判成新条目，`count` 永远累加不起来（ADR 0061 / #530）。
  **只有一个时间参数**：历史实现另有一个「窗口」（`dedup_window_sec`），但它只参与 `<=0` 的开关判定、从未参与 `age` 比较，填任何值行为都相同；该参数已删除，折叠判据只有冷却（ADR 0064 / #539 M1）。
  **冷却的判据是 payload 自带的 `timestamp`（发送方产生事件的时间），不是 dzweb 收到的时间**——转发有延迟或积压时按收到时间判会把「同一事件跨冷却」误判进冷却内。`timestamp` 缺失或非整数时回退为 dzweb 当前时间。
  缓存上限（`notify.cache_size`）淘汰优先于冷却：某条被挤出缓存后，同指纹下次出现按**新事件**处理（`count` 从 1 重建）。
- 「已转发」轨迹日志用 DEBUG：转发不是独立事件，不得以 `warning` 形态再报一次（ADR 0060 决策 5）
- 广播的 payload 必须**含补齐后的 `count`**（未折叠时 `count=1`）：首条与折叠后的形状一致，REST 基线与 WS 增量同形，前端无需区分两条路径
- `account_id` 原样透传（不注入、不改写）：缓存条目与 REST 基线 / WS 增量同形

## toast 白名单（US33：可被单条 grep 看全）

白名单 = **16 处字面站点**（下表逐条）+ **1 处具名动态判据**。判据是「操作员需要第一时间知道，否则可能误判系统状态」（ADR 0080 决策 3）；白名单的增删由用户决定，本表随实现同步维护。

### 可审查的写法（唯一）

白名单站点一律写成 `/*popup=*/true` 标记形态（`true` 前放该注释），于是：

```
git grep -nE '/\*popup=\*/true' -- apps libs ':!*test*' ':!*spec*'
```

命中数**恰好等于**下表字面站点数（命令的 `-- apps libs` 路径限定了扫描面，文档里出现该标记不算站点）。**为什么必须标记**：`popup` 在生产代码里有四种形状（位置实参 / `/*popup=*/` 实参 / 指定初始化器 / JSON 字面量键），未标记时**没有任何单条 grep 能看全**——实测最宽模式 `popup[^;]*true` 只覆盖 12/16（4 处位置实参的 `true` 所在行根本没有 `popup` 字样），`popup=.*true` 只覆盖 5/16。标记把「是否打扰」写在 `true` 旁边，审计面才闭合。负向写法 `/*popup=*/false` 与「不写」**行为完全相同**（都只进消息中心）；它只是**显式豁免**，用于同一函数既有 true 又有 false 调用点的形状（如 `notify_order_rejected`），不要用 `/\*popup=\*/` 前缀模式去统计负向站点。

### 字面站点（16 处）

| # | 站点 | 依据 |
|---|---|---|
| 1 | `apps/ctp/td/td_state.cpp:126` 交易连接超时 | ADR 0080 决策 3「登录链失败」；ADR 0059 决策 1（失败停在该段） |
| 2 | `apps/ctp/td/td_state.cpp:161` 认证失败 | 同上 |
| 3 | `apps/ctp/td/td_state.cpp:209` 交易登录失败 | 同上 |
| 4 | `apps/ctp/td/td_state.cpp:268` 结算单确认失败 | 同上 |
| 5 | `apps/ctp/td/td_state.cpp:315` 合约加载失败 | 同上 |
| 6 | `apps/ctp/td/td_state.cpp:336` 持仓基准查询失败 | ADR 0080 决策 3「持仓基准查询失败」；ADR 0049 决策 3。**#790 起该 `popup` 由状态机 `on_position_query_failed` 的 `TdNotification` 携带**（会话侧 `push_notification` 只拼正文），A 审的字面标记因此从 `td_account_session.cpp` 移到状态机——站点仍是同一个业务事件，`popup=true` 语义未变 |
| 7 | `apps/ctp/td/td_login_finalize.cpp:25` 登录 flush 屏障超时 | ADR 0080 决策 3「持久化 flush 超时」；ADR 0042 决策 5 |
| 8 | `apps/ctp/td/td_order_manager.cpp` `OrderManager::emit_compliance_alerts`（`notify_` 调用 `/*popup=*/true`） td 合规预警 | ADR 0070 决策 8（阈值告警复用 `NOTIFY_UI`）+ TZQX-0004 留证物（可截图）；ADR 0080 决策 3 的既有 ADR 类 |
| 9 | `apps/ctp/td/td_order_manager.cpp` `OrderManager::request_cross_day_logout`（经 `push_notification` 推送 `/*popup=*/true`） 跨交易日主动登出 | ADR 0049 决策 5（会话不得跨交易日 → 主动登出）；ADR 0080 决策 3 的既有 ADR 类理由：登出是破坏性事件，不立刻知道会误判账户状态 |
| 10 | `apps/ctp/td/td_persist_writer.cpp:658` 交易库损坏后重建（首次失败） | ADR 0042 决策 4（「首次失败 ERROR 弹窗 1 次」）；ADR 0080 决策 3 的既有 ADR 类 |
| 11 | `apps/ctp/td/td_persist_writer.cpp:866` 持久化首次失败 | 同上 |
| 12 | `apps/ctp/td/td_persist_writer.cpp:873` 持久化持续失败（每 5 分钟 1 次） | 同上（ADR 0042 决策 4 的「持续失败」档） |
| 13 | `apps/sysmon/app.cpp:1099` sysmon 时钟 error 档 | ADR 0047（唯一例外）；ADR 0034 静默原则的唯一例外 |
| 14 | `apps/webui/td_account_registry.cpp:257` 跨网关重复账户 | ADR 0056；契约 td-config §5 要求 `NOTIFY_UI` 弹窗 |
| 15 | `apps/ctp/md/md_state.cpp:190` 行情登录失败 / 超时 | **ADR 0080 决策 3 的存量例外**：无可引 ADR，登记理由 = 「行情登录失败是用户主动动作的直接否定结果，不立刻知道会误判行情可用性」（本票 #751 登记，此前只有代码注释） |
| 16 | `apps/ctp/md/md_state.cpp:202` 行情被服务器登出 | **ADR 0080 决策 3 的存量例外**：同上；登出使行情静默失效，不立刻知道会把「数据停了」误判成「没行情」（本票 #751 登记） |

### 动态判据（1 处，**不在上面的 grep 结果里**）

| 符号 | 调用点 | 为什么 grep 看不到 |
|---|---|---|
| `is_insufficient_funds_reject`（定义：`apps/ctp/td/td_account_session_pure.cpp`） | `apps/ctp/td/td_order_manager.cpp` 的 `OrderManager::on_rsp_order_insert` / `on_err_rtn_order_insert`（`notify_order_rejected(msg, is_insufficient_funds_reject(...))`） | `popup` 的值是**运行时判据**（CTP `ErrorID == 31` 或 `ErrorMsg` 含「资金不足」），不是字面 `true`。站点写的是 `notify_order_rejected(msg, is_insufficient_funds_reject(...))`——**任何按字面 `true` 的 grep 都永远看不到这一处**。 |

这是 US33 的**结构性成因**，不是漏写：白名单的完整答案是「16 处字面条目 + 1 处具名动态判据」，**grep 命令 + `is_insufficient_funds_reject` 这个符号名合起来才是完整白名单**。只做 grep 计数会得出「16 = 16 全对」的自欺结论。ADR 0080 决策 3 明写「柜台『资金不足』类拒单（其余拒单保持不 toast）」——判据必须看错误码与原因文本两条（交易所可能不复用 CTP 码），因此「是否打扰」由值决定，不是由站点决定。

**前端义务**：
- **消息中心是必达面**：所有 `NOTIFY_UI` 一律进入消息中心（及未读计数），与 `popup` 取值无关
- `popup=true` 时必须出**常驻** toast（不自动消失，直到用户确认或关闭），**不得以全屏遮罩、居中模态等阻断操作的形态呈现**（ADR 0060 决策 3）
- `popup=false` 时**只进消息中心，不出任何 toast**（不再有「按级别短暂呈现」这条路径；ADR 0080 决策 1）
- 显示内容以 payload 为准，不得依赖缓存顺序重建状态
- `count > 1` 时应就地更新已有条目的计数，不得新增一条；`account_id` 相同的同类消息才可就地更新（不同账户的同类消息是不同条目）
- 折叠去重的唯一精算点是 dzweb（契约 webui-ws / rest 的基线 + 增量同形）：前端自定义折叠只能作为渲染层的同 identity 合并，不得改变 `count` 语义
