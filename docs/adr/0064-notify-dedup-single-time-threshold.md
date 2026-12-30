# ADR 0064: 通知去重只保留一个时间参数（删除死配置 `dedup_window_sec`）

## Status

Accepted（2026-11-29，来自 #539 M1 复审；**收敛** ADR 0060 决策 4 的「窗口 + 冷却」双阈值表述）

## Supersedes

[ADR 0060](0060-ui-notification-delivery-and-dedup.md) 决策 4 中「**同一指纹 60 秒窗口**内合并并
`count++`、**5 分钟冷却**后才允许作为新条目再次出现」的**双阈值结构**——本 ADR 收敛为**单一时间
阈值（冷却）**。折叠位置（dzweb 唯一漏斗）、指纹（source + level + 归一化文本）、广播形状
（补齐 `count`）、前端义务（`count>1` 就地更新）等决策不变。冷却默认值 600s 沿用 ADR 0061。

## Context

ADR 0060 决策 4 描述了**两个**时间阈值：窗口（同指纹在该窗口内合并）与冷却（窗口外、冷却内
仍合并；冷却后才重现）。契约 `notify-ui` 据此写成「窗口与冷却时长可配（`webui.json`，默认
60s / 600s）」，`WebuiConfig` 也如实暴露了 `notify_dedup_window_sec`。

但 `NotifyCache::try_fold` 的实际实现里，`dedup_window_sec_` 只出现在一处：

```cpp
if (max_size_ == 0 || dedup_window_sec_ <= 0) return std::nullopt;   // 仅作开关
...
if (dedup_cooldown_sec_ > 0 && age >= dedup_cooldown_sec_) return std::nullopt;  // 唯一时间判据
```

没有任何 `age` 与窗口的比较。后果是**配置项说谎**：用户在 `webui.json` 把
`dedup_window_sec` 从 60 改成 600，或改成任意正数，行为完全不变（只有 `<=0` 能关掉去重）。
`set_dedup()` 的注释写「配置热更新用」，但生产代码零调用方（只有一处测试），热更新路径根本不存在。

两个阈值在语义上也是冗余的：二者都在比较「同指纹距今多久」，差异只是「窗口内 / 窗口外冷却内」
两个命名分支——而**行为完全相同**（都合并计数并更新时间戳）。真正有区分意义的只有一个边界：
`age >= cooldown` 时作为新事件。

这是 YAGNI 的反面教材：留下一个用户可配、文档可查、代码可读却**没有任何效果**的参数，
比没有它更糟——它让「调这个参数」成为一条永远失败的操作路径。

## Decision

**删除 `dedup_window_sec` 参数与 `set_dedup()`，去重只保留冷却一个时间阈值。**

- `NotifyCache(size_t max_size, int dedup_cooldown_sec = 600)`；
- `dedup_cooldown_sec <= 0` 表示**关闭去重**（每条都作为新条目，不折叠）；
- `WebuiConfig` 删除 `notify_dedup_window_sec`，不再读、不再生成 `notify.dedup_window_sec`；
- 契约 `notify-ui` 的「dzweb 处理」段改写为单一冷却阈值，并注明该参数已删除；
- 旧 `webui.json` 里残留的 `dedup_window_sec` 键被 nlohmann 静默忽略，不需要迁移。

**为什么不用其他方案**：

- **(A) 让窗口真正参与判定**（窗口内 `count++`、窗口外冷却内不合并只更新时间戳）：会**改变
  既有行为**——同一故障在窗口边界外、冷却内原本合并成一条，改成两条；且 ADR 0060 明确把
  「窗口外冷却内仍合并」当作期望行为（避免边界抖出两条）。为一个没人需要的能力改行为，是把
  死配置换成活缺陷。
- **(B) 保留参数但文档改为「保留字段」**：用户仍会去改它，改动仍然无效，问题原样存在。
- **(C) 保留 `set_dedup()` 供「未来热更新」**：生产零调用方，`webui.json` 的 notify 段也不在
  热更新路径（`settings_controller` 只允许 `token_ttl_sec` / `notify_cache_size`）。删掉它比
  留一个死 API 更诚实；将来真要做热更新时再加，届时它会有调用方和测试。

## Consequences

- `webui.json` 少一个配置项。已部署实例的旧文件里多出的键被忽略，无需迁移脚本。
- 契约 `notify-ui` 的「窗口与冷却可配」改为「冷却可配」，判据描述从「窗口内 / 窗口外冷却内」
  两段合并为一段，边界统一为 `age >= cooldown`。
- ADR 0060 决策 4 的双阈值表述由本 ADR 收敛；0060/0061 的 **Decision 正文**不修改（ADR 一经
  Accepted 不修改），由两者的 Status 段 Superseded-in-part 列表反向指向本 ADR。
- **显式配 `dedup_cooldown_sec <= 0` 的语义变了，升级时需注意**：旧实现的开关在
  `dedup_window_sec`（`<=0` = 关去重），而 `dedup_cooldown_sec <= 0` 在当时意味着
  「不设冷却 = 永不作为新条目重现」（即**永远折叠**）；新实现把开关落在唯一参数上，
  `dedup_cooldown_sec <= 0` = **关闭去重**（每条都是新条目）。默认 600 不受影响，
  只有显式把冷却配成 0 的实例行为反转；这类配置本就与「持续故障必须能折叠」相悖，属
  修正而非回退。

## Amend (#1303)

折叠条目增加可选有界 `recent` 明细（[ADR 0098](0098-notification-source-and-recent.md) 决策 6）：dzweb 折叠漏斗在同指纹折叠时追加 `{timestamp, message}`，最多保留最近 20 条（丢弃最旧，按发生时间升序）；顶层 `message` 仍保留首条、`count` 继续累计真实次数、`timestamp` 更新为最近事件时间；未折叠条目 `recent` 可缺省，`count > 1` 时必须填写。**指纹、冷却（唯一时间参数）、缓存上限与折叠触发判据均不变**；`recent` 只扩展折叠条目的载荷，改变的是可观察明细而非去重语义。GLOSSARY「通知去重」与技术契约《帧契约：UI 通知》同步。
