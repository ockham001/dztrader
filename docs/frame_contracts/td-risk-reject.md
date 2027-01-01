# 帧契约：风控拒绝通知

本文件覆盖 `dztrader::FRAME_TD_RISK_REJECT` 一个帧。单向通知（td 风控门 → 事件通道广播，dzweb 处理），无 RTN 配对。总则见《帧契约：通用规则》。

帧使用 `dztrader::ExtFrameHeader` 扩展头（**无 `instance_id`**），接收方按 payload `account_id` 过滤（账户 ID = 柜台真实投资者代码，全局唯一，总则 §5）。

类型层真相源：`libs/platform/include/dztrader/platform/risk_reject.h`。

**实现状态（dzweb 侧未接线）**：td 侧自 #584 起在账户风控开关 `risk_control_enabled` 打开时真实产出本帧（此前 `RiskGate` 硬编码关闭，等于从未产出）；dzweb 无消费、无镜像 domain、无 WS 消息、前端无展示。

---

## dztrader::FRAME_TD_RISK_REJECT

**语义**：委托请求被本地风控门拒绝时通知 UI（撤单路径不接风控，本帧仅由委托触发；接线撤单风控时需同步扩展本契约）
**数据流**：形态 4（总则 §4.2）——td → dzweb；消费、镜像 domain、WS 消息均**未接线**
**Payload**：JSON

| 字段 | 类型 | 说明 |
|------|------|------|
| `account_id` | string | 被拒请求所属账户 |
| `rule_name` | string | 触发的规则名，当前取值 `price_tick` / `max_order_volume` / `max_order_value`（#584） |
| `reason` | string | 拒绝原因（展示文本，UTF-8） |
| `timestamp_ns` | int | Unix 纳秒时间戳；前端 JS 有效整数上限 2^53，dzweb 镜像/WS 转发需转 ms 或字符串 |

```json
{
  "account_id": "00001",
  "rule_name": "max_order_volume",
  "reason": "order volume 500 exceeds limit 100",
  "timestamp_ns": 1757500000000000000
}
```

**时序**：无 RTN。风控门拒绝后 td 走本地拒单路径：产生拒单终态的 `ORDER_REPORT`（契约 td-data-sync）并额外写本帧；用户可见通知按 ADR 0098 / 契约 notify-ui 走 `NOTIFY_UI`（#1310 已落地：由统一出口 `OrderManager::reject_order(..., /*popup=*/true)` 在既有 `ORDER_REPORT(REJECTED)` + 落库后发恰好一条 WARNING、`popup=true` 通知，一条不重复；本帧写入本身不发通知；逐站点登记见契约 notify-ui「toast 白名单」表 C C1）；**不向 CTP 发送**委托请求（设计 §8.2）

**镜像与前端义务**：本帧的 dzweb 镜像 domain、WS 消息与前端展示均未接线（见"实现状态"）；风控拒绝的用户可见通知按 ADR 0098 / 契约 notify-ui 走 `NOTIFY_UI`（#1310 已落地），帧本身不新建镜像/WS 展示

**约束**：
- 本帧不含 `order_id`/`instrument_id`，UI 无法关联具体被拒委托（当前语义；扩展需改 schema 与契约）
- 非策略可见：策略 SDK 直接丢弃（《帧契约：策略》拦截清单）
- 发送侧 fire-and-forget：写入失败仅记日志，无重试、无反馈
