# ADR 0065: 账户币种不属平台配置——删除 `currency_id` 与 `SetAccountCurrency`

## Status

Accepted（2026-11-30，来自 #446；用户表态 2026-11-23「就算区分币种，也应该根据账户自己来，
而不是外部设置」）

## Context

`AccountConfig.currency_id`（契约 td-config §2.2 通用层字段）是在编辑账户表单里手工填的
币种，默认 `"CNY"`。核查它的**全部消费者**：

| 消费者 | 实际情况 |
|---|---|
| 资金 / 持仓行（契约 rest §2.9.4）与委托 / 成交行（§2.9.3） | **无币种字段**，也没有任何换算逻辑 |
| `trade.db` schema | **无** `trading_accounts.currency` 列 |
| 策略 SDK（`libs/strategy_api`） | `DzTradingAccount` 无币种字段 |
| 账户列表行 meta 展示 | 只显示 `CNY` 常量，PR #443（#439）已移除 |

即：这个配置项**没有任何功能效果**——改它不会改变任何数字的含义。而柜台的权威币种其实
是存在的：`CThostFtdcTradingAccountField.CurrencyID`（资金账户查询回报自带），但
`apps/ctp/td/td_ctp_mapping.cpp` 的 `to_dz_trading_account()` 不映射它，数据被丢弃。

参照实现（vnpy 32 个仓库，`/home/ockham/projects/vnpy/repos`）的处理可以提供独立佐证：
vnpy 的 `AccountData` 无币种字段（`vnpy/trader/object.py:201`）、`ContractData` 无币种字段、
账户/委托/成交/持仓从不落库、全仓零汇率换算；`Currency` 枚举（`vnpy/trader/constant.py:142`）
是**死代码**（唯一引用 `vnpy_ib/ib_gateway.py:143` 的 `CURRENCY_VT2IB` 字典本身零引用）；
CTP/femas/rohon/xtp/tap/esunny 六个国内网关在资金回报里**全部丢弃** `CurrencyID`；
只有 IB 处理多币种，而它的办法是把币种拼进 `accountid`（`f"{accountName}.{currency}"`），
一个币种一行 `AccountData`——**零数据模型变更**。即：连最需要多币种的 vnpy 都没把币种建成
平台字段。

## Decision

**删除 `currency_id` 与 `SetAccountCurrency` op，平台不持有账户币种。**

- `AccountConfig` 删 `currency_id`；`TdConfigOp::SetAccountCurrency` 从枚举删，`apply_config_op`
  / 日志文案 / `requires_idle` 的 case 一并删（只有一份实现，不留双写路径）；
- `AddAccount` / `UpdateAccount` 不再读该键；旧配置与旧请求里残留的键按《帧契约：通用规则》§8
  「未知字段忽略」丢弃，无需迁移脚本——启动只解码不写回，下一次配置 op 落盘时消失；
- 前端删完整链路（schema → `generated.ts` → `api.ts` → store → 表单/卡片）；
- 契约修订：td-config §1/§2.1/§2.2/§2.4、rest §2.9.7、dztd_ctp 组件文档；
- **不**做：不映射 `CurrencyID`、不加帧字段、不加 `trade.db` 列、不展示币种。未知就是未知
  （[PRODUCT.md](../../PRODUCT.md) 原则 2），不展示比展示一个编造的 `CNY` 更诚实。

**同时修正同源硬编码**：`to_instrument_record()` 原把 `instruments.currency` 硬写 `"CNY"`，是替柜台猜；
改为留空，并在契约 instrument §4 写明「CTP 下空 = **未知**，读端不得解析成 `CNY`」（哨兵当前无数据源）。

**为什么不用其他方案**：

- **(A) 完整做「柜台回报推导币种」**：需 `kTdSchemaVersion` 1→2（旧 dev 库全丢）、契约改四处、前端加展示，
  而**没有外币账户、无法造真实多币种回报验证**。只能靠猜验证的数据通路比没有更危险（[ADR 0064](0064-notify-dedup-single-time-threshold.md)：无效果的配置比没有更糟）。
- **(B) 保留 `currency_id` 作人工指认兜底**：用户明确不要人工配置，且它无消费者。
- **(C) 只删前端、保留协议字段**（PR #443 的最小处置）：协议仍默认写 `"CNY"`，下一个人会以为它是真实币种。
- **(D) 现在不动**：`DzTradingAccount` 的 `char reserved[4]` 与 CTP `TThostFtdcCurrencyIDType` 等宽，
  真要做时零帧布局变更——所以不做也不欠技术债。

## Consequences

- `td` 配置文件少一个字段；旧文件里的 `currency_id` 被忽略（总则 §8），在下一次配置 op 落盘
  （全量 `save()`）时消失——启动只解码不写回，陈旧键在文件里无害保留。
  与 ADR 0056 删除 `ext.user_id` 不同，这里**不做**「发现即致命退出」——删除币种不会让
  任何账户登录失败，硬拒只会让升级变成一次手工改配置。
- `TD_REQ_MODIFY_CONFIG` 的 `SetAccountCurrency` op 消失：它从无生产方（前端从不发，
  dzweb 也没有对应端点），因此没有调用方需要迁移。
- 前端多币种展示能力归零；账户页不再出现币种。将来做外盘时按 `reserved[4]` 方案重新提案。
- `instruments.currency` 的 CTP 值由 `"CNY"` 变为 `""`。
  但**该哨兵的「跟随账户本币」语义当前无数据源**：本 ADR 同时确立平台不持有账户币种，资金行 /
  `trade.db` / 策略 SDK 都没有币种字段，所以 `""` 在 CTP 期间的实际含义是**未知/不适用**。
  契约 §4 已按此写清（表格与正文均改为「空=未知」，读端禁止解析成 `"CNY"`）；等接入真实多币种
  柜台时该哨兵才获得「账户本币」这一指称对象。本仓 `strategies/` 无该列消费者。
- `td-account-ops` 的 `TransferReq.currency_id` / `PasswordUpdateReq.currency_id`
  **不删**：它们属于未接线场景（无生产者），语义是「CTP 出入金 / 改密请求自带的币种参数」，
  不是平台对账户币种的配置，与 ADR 决策不冲突。
