# ADR 0091: 策略逻辑持仓镜像、后台持仓匹配与 system_alerts 出口

## Status

Accepted（2026-12-23，#1117 设计会话 + #1118 契约落盘；用户拍板）

## Context

WebUI 仪表盘持仓表的「策略净仓」「持仓差值」长期是占位；策略发出的 `DZ_FRAME_SET_LOGICAL_POSITION` 到达事件通道后无人消费。旧版实盘（改用共享内存之前）只在 Qt 客户端计算持仓匹配，无法复用到 WebUI。同时 MD/TD 的「登录窗口内未就绪」与 STG 的「策略持仓不匹配」没有统一告警出口，顶栏三枚服务徽章只有进程状态。

需要拍板四件事：策略逻辑持仓由谁镜像、增量如何到达 dzweb、匹配在何处按什么口径计算、告警经什么出口送达前端。既有约束：主进程是进程编排与事件通道读写的权威方，dzweb 只读查询交易库、不建持仓记录镜像（ADR 0043），帧协议只增不改（ADR 0003），帧值只写在帧类型头文件（《帧契约：通用规则》§3）。

## Decision

1. **新帧 `DZ_FRAME_RTN_LOGICAL_POSITIONS`（master 全量回帧）。** 归 32–63 UI 段同段下一个空闲号（帧号 36；落地后以帧类型头文件为唯一值真相源）；JSON ext 帧（`DzExtFrameHeader` 形态）、无 `instance_id`、仅 master 写出。payload 为全量逻辑持仓 `{"positions":[{"strategy_id","account_id","instrument_id","net_volume"}]}`，只含非零条目，空镜像为 `{"positions":[]}`。master 启动初始化完成与每次响应 `QUERY_FULL_SNAPSHOT`（`report_full_snapshot()`）时写出。既有 `DZ_FRAME_SET_LOGICAL_POSITION` 的帧号、结构、通配清零语义不变。（《帧契约：策略》`DZ_FRAME_RTN_LOGICAL_POSITIONS`；《帧契约：进程》；《帧契约：通用规则》§3）

2. **master 维护策略逻辑持仓镜像。** master 事件通道读取层消费原始 `DZ_FRAME_SET_LOGICAL_POSITION`（basic 帧；校验长度与 `strategy_id` 非空，空/非法 `strategy_id` 忽略），维护 `(strategy_id, account_id, instrument_id) → net_volume` 内存镜像：非空 `(account_id, instrument_id)` 绝对赋值（`net_volume == 0` 删除条目）；空 `account_id` 清除该策略全部条目；非空 `account_id` + 空 `instrument_id` 清除该策略该账户全部条目（通配时 `net_volume` 忽略、按契约固定 0）；策略进程停止/崩溃/移除时清除该策略全部条目。master **不重播**任何 `SET_LOGICAL_POSITION` 增量。读写逻辑与 dzweb 共用平台纯逻辑模块。（《帧契约：策略》「策略逻辑持仓镜像与同步」）

3. **dzweb 直收原始帧 + 启动全量同步屏障。** dzweb 直接消费原始 `DZ_FRAME_SET_LOGICAL_POSITION` 应用到本地逻辑持仓镜像，不经 master 重播，与 master 共用同一平台纯逻辑模块。dzweb 启动后在事件监听就绪时发既有 `QUERY_FULL_SNAPSHOT`；从启动到收到全量帧期间按到达顺序缓存 `SET_LOGICAL_POSITION` 而不生效；收到 `DZ_FRAME_RTN_LOGICAL_POSITIONS` 后整体替换镜像、按到达顺序重放缓存、退出同步态转实时；之后重复到达的全量帧幂等忽略。等待全量帧超时按 5 秒重试查询并继续保持缓冲；同步完成前逻辑持仓镜像标记未就绪（STG 持仓检查 `unknown`，不宣称匹配）。策略进程状态 `process_status` 非 Running 或策略条目被移除时清除该策略全部条目（同步完成后也执行一次清理）。**不做周期心跳、不持久化镜像、不改当前策略 SDK**；master 重启会连带重启策略与 dzweb，**策略启动后必须自行全量上报每个合约的逻辑持仓**（含无持仓合约的清零），这是策略开发者的义务（现有策略框架按现有能力执行，本次不强制改造）。（《帧契约：策略》「策略逻辑持仓镜像与同步」；《帧契约：进程》`QUERY_FULL_SNAPSHOT` 响应清单）

4. **dzweb 后台评估。** 持仓匹配与登录窗口检查全部在 dzweb 计算，前端只消费、不重算。触发源：委托/成交/持仓事件、账户登录状态、任一策略逻辑持仓变化、进程配置/状态变化（含策略增删启停崩溃与网关进程）、`auto_login`、MD 状态、TD 状态；任一触发重置同一个 5 秒滑动去抖，另有 30 秒周期兜底，启动后尽快完成首评。评估在 dzweb 单线程 IO 循环串行执行，定时器与时钟可注入。持仓从交易库只读直查（账户范围 = 仪表盘账户范围：注册表 ∪ 配置镜像 ∩ 已注册交易网关进程，含离线/未启用、排除已删除；按各账户锚点日），遵守 ADR 0043，不新增记录镜像。

5. **持仓匹配口径。** `actual_net = Σ Long.volume − Σ Short.volume`（`volume` 为持仓行总持仓，含冻结、不扣 `frozen_volume`）；`strategy_net = Σ_strategy L_i`（同一 `(account_id, instrument_id)` 所有策略上报 `net_volume` 之和）；`position_diff = strategy_net − actual_net`（正 = 需买、负 = 需卖、0 即匹配，无容差，沿用旧版实盘符号）。行纳入条件 = 任一实际持仓行 `volume > 0`（Long/Short/Unknown/Net）或任一策略在该键 `net_volume != 0`；锁仓多空相等净 0 且策略 0 仍纳入、判匹配、不标锁仓。`Unknown` 方向保守不匹配（`status="mismatched"`、`unknown_direction=true`，不折算 0）。账户锚点日无任何持仓与资金记录（无快照）时非零策略组合 `status="unknown"`，不冒充匹配。`Net` 行按行 `volume` 兼容计入。交易库不可读/查询失败 → `positions_ready=false`、STG `unknown`、不伪造 0 或匹配。（《帧契约：webui-ws》`system_alerts` 镜像域）

6. **登录窗口检查（MD/TD）。** 数据源为网关 `auto_login` 镜像（`enabled` + 生效 `schedules`）、登录会话/状态镜像、账户注册表（TD 启用账户）。仅当 `enabled=true` 且本地时间处于任一 `[login_time, logout_time)` 区间（含跨午夜 `[login_time, 24:00) ∪ [00:00, logout_time)`）才检查；从当前区间 `login_time` 起有 60 秒宽限，宽限后未就绪/区间内掉线 → warn；进入登录失败态立即 warn；区间外或 `enabled=false` 不告警；TD 仅检查启用账户；无可用排程/状态镜像或尚未评估 → unknown。检查只输出 `normal` / `warn` / `unknown`。

7. **`system_alerts` 出口与跃迁记录。** dzweb 计算镜像域 `system_alerts`（固定挂载实例 `dztraderd`），同时作为 WS 全量消息 `system_alerts` 广播并进入连接 `snapshot`；**不新增 REST 端点**，不改 `/api/td/positions` 行 schema。字段形状：`evaluated_at`（Unix 毫秒）、`positions_ready`（bool）、可选 `positions_reason`、`checks.{md,td,stg}` = `{level: "normal"|"warn"|"unknown", issues: [{key, level: "warn"|"unknown", text}]}`、`positions` = 每项 `{account_id, instrument_id, actual_net: int|null, strategy_net: int, position_diff: int|null, status: "matched"|"mismatched"|"unknown", unknown_direction?: bool}`，按 `(account_id, instrument_id)` 升序。`positions_ready=false` 时可为空数组，但不得被解读为全部匹配。每次全量评估产生完整替换载荷；相对最近已发布载荷（忽略 `evaluated_at`）内容变化时更新镜像并广播，无变化不重复广播，快照可恢复最近一份。前端 `system_alerts` store 消费 `snapshot` 的 `dztraderd.system_alerts` 与 `system_alerts` 增量做全量替换，重连由快照恢复；**前端不重算**。检查级别仅 `normal` / `warn` / `unknown`，顶栏与进程状态合并优先级 `danger > warn > unknown > normal`（首条 `system_alerts` 到达前后端检查不参与，保持既有进程聚合）。状态跃迁：检查键 `md` / `td` / `stg` 从非异常（`normal` / `unknown` / 未见）变为 `warn` 时，经既有 `notify_ui`（`source=dzweb`、`level=warning`、`popup=false`、当前 Unix 秒 `timestamp`、可读中文概述）写一条；连续 `warn` 不重复，恢复后再次进入 `warn` 可再写，`unknown` 跃迁不写，不弹 toast。（《帧契约：webui-ws》§2.1、§2.2、§4、§6）

## 为什么不用另一种方案

- **不让 master 重播或发双帧**：策略的 `SET_LOGICAL_POSITION` 已经向事件通道广播一次、对全部等待进程可见；master 重播会让每条变化产生两条帧并重复广播。dzweb 直收原始帧 + 启动同步屏障既不丢数据也不重复，且屏障依赖事件通道的有序追加与绝对赋值帧语义，不需要版本号。
- **不做周期心跳、不持久化镜像、不改当前策略 SDK**：master 重启连带重启策略与 dzweb，策略启动后自行全量上报即可收敛；心跳与持久化引入隐藏状态和历史重放，还要改策略框架/SDK。
- **不让浏览器计算匹配**：页面态隔离会让结果依赖页面是否打开，顶栏需要全局可用，且前端重算会与后台口径分叉。
- **不新增告警 REST 端点、不改 `/api/td/positions` 行 schema**：记录基线仍由 REST 直查、告警是 WS 镜像域，沿用既有镜像/快照语义；新增端点或改行 schema 会制造第二真相源或记录镜像。
- **不让 master 做匹配评估**：匹配需要交易库只读查询与账户/登录/进程镜像，这些都在 dzweb；master 保持进程编排与逻辑持仓的唯一权威。

## Consequences

- 正面：操作员可见实际净仓与策略净仓的偏差，顶栏获得 MD/TD/STG 统一告警（含登录窗口与持仓匹配）；增量帧只广播一次，无重复广播；匹配口径兼容旧版净仓符号并有意扩展显示范围（账户单边持仓、锁仓行、策略单边合成行纳入）。
- 负面/已知边界：策略启动上报全量逻辑持仓是开发义务，平台不自动心跳；离线账户用最后快照参与且不标「最后快照」；评估有 5 秒去抖延迟与 30 秒兜底上限；`unknown` 不冒充正常，交易库不可读时持仓列显示 `—`。
- 后续实现票：#1119–#1122（前端交互/列/仪表盘）、#1123（master 共享纯逻辑/镜像/回帧）、#1124（dzweb 原始帧/屏障）、#1125（system_alerts 镜像/调度/登录窗口）、#1126（匹配/STG）、#1127（顶栏 store/徽章/明细）、#1128（仪表盘真数据）、#1129（MD 假 CTP 库）。
