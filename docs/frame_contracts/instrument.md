# 帧契约：合约信息

本契约规定合约信息的**查询化通路**。

合约静态数据**不再走帧推送**：`DZ_FRAME_TD_INSTRUMENT` 与 `DzInstrumentInfo`/`DzInstrumentLeg`/`DzInstrumentExt`/`DzInstrumentTickTier`
已全链路删除、帧号释放（ADR 0011）；静态数据一律经**交易库（`trade.db`）** `instruments` 表查询（`dz_db_query_instruments`）。
类型层真相源：`libs/tdstore/include/dztrader/tdstore/records.h`（`InstrumentRecord`）、
`libs/tdstore/include/dztrader/tdstore/schema_catalog.h`（`tdstore::schema_catalog`，交易库 schema v1）。总则见《帧契约：通用规则》。

**实现注记**：交易库文件名（`trade.db`）、schema v1 平台自有声明与 master 建库/重建已随 #244 落地（旧 v5 迁移链删除）；`dz_db_open_default` 懒打开、SDK DB 层私有化（`libs/strategy_api/src/db/`）与四类 `dz_db_query_*` 的 `date` 参数已随 #252 落地（当前平台侧不再依赖公共 DB 端口）。

## 1. 覆盖帧

本契约**无帧**：合约信息不走帧通路（历史帧 `DZ_FRAME_TD_INSTRUMENT`/`DZ_FRAME_TD_QUERY_INSTRUMENT` 均已删除、号释放，见 ADR 0011/0014）。

## 2. 语义 / 数据流 / 路由

**数据流**（无帧通路；数据在交易库，经 DB 查询）：

```
登录（含重连重登）:  td 全量查合约 ─→ tdstore 落库交易库 trade.db 的 instruments 表   （不再广播合约帧）
读数据:              策略 dz_db_query_instruments(db, instrument_id, fields)
                      └─ SDK 内部 DB 层 → tdstore 投影查询 → DzResultSet
```

- **前端入口**：无（无帧通路，无 REST/WS 入口）。

## 3. Payload

本契约无帧（无 payload）。

## 4. instruments 表字段（23 列 + 2 元数据）

真相源：`libs/tdstore/include/dztrader/tdstore/records.h`（`InstrumentRecord`）与
`libs/tdstore/include/dztrader/tdstore/schema_catalog.h`（schema v1 声明：`tdstore::schema_catalog`/`instruments_schema()`，库版本号（SQLite `PRAGMA` 的 user_version）为 1；**无迁移链**——版本不符即旧库改名重建、旧 dev 库直接丢弃，ADR 0041）。
下表 23 列 + 元数据 2 列 = 25 列，即 `fields` 白名单全集（§7）。

| 区 | 列 | SQLite 类型 | 哨兵 / 约束 | 来源与填值 |
|---|---|---|---|---|
| 身份 | `instrument_id` | TEXT PK | 非空 | CTP `InstrumentID`（平台唯一键） |
| | `exchange_id` | TEXT | | CTP `ExchangeID`（平台注册表值） |
| | `symbol` | TEXT | | CTP `InstrumentID`（场所原生码；可 ≠ `instrument_id`，§5） |
| | `name` | TEXT | | CTP `InstrumentName`（落库前 GBK→UTF-8） |
| 分类 | `product_class` | INTEGER | 0=`DZ_PRODUCT_UNKNOWN` 兜底 | CTP `ProductClass` → `DzProductClass`（§6） |
| | `product_code` | TEXT | | CTP `ProductID` |
| | `settle_cycle` | INTEGER | -1=不适用；0=T+0；1=T+1；2=T+2 | CTP 固定 -1（衍生品） |
| 货币 | `currency` | TEXT | 空=未知（**当前 CTP 恒为空**；「跟随账户本币」是接入多币种柜台后的语义，读端不得把空解析成 `"CNY"`——[ADR 0065](../adr/0065-account-currency-not-platform-config.md)） | CTP 空（`CThostFtdcInstrumentField` 无币种字段，不硬编码 `"CNY"`） |
| | `base_asset` | TEXT | 空=不适用 | CTP 空 |
| | `is_inverse` | INTEGER | 0=线性；1=反向 | CTP 固定 0 |
| 量价 | `volume_multiple` | REAL | >0 | CTP `VolumeMultiple` |
| | `volume_step` | REAL | `<=0` 视为 1 | CTP 固定 `1.0` |
| | `price_tick` | REAL | >0（写端义务） | CTP `PriceTick` |
| 下单量 | `min_limit_order_volume` | INTEGER | `<=0` 未提供 | CTP `MinLimitOrderVolume` |
| | `max_limit_order_volume` | INTEGER | `<=0` 无限制 | CTP `MaxLimitOrderVolume` |
| | `min_market_order_volume` | INTEGER | `<=0` 未提供 | CTP `MinMarketOrderVolume` |
| | `max_market_order_volume` | INTEGER | `<=0` 无限制 | CTP `MaxMarketOrderVolume` |
| 窗口 | `listed_date` | INTEGER（天） | 0=`DZ_DATE_NA` | CTP `OpenDate`；**不保证为交易日** |
| | `delisted_date` | INTEGER（天） | 0=`DZ_DATE_NA` | CTP `ExpireDate`；通常即最后交易日（核对项 §11） |
| 期权 | `option_type` | INTEGER | 0=非期权 | CTP `OptionsType` → `DZ_OPTION_CALL`(1)/`DZ_OPTION_PUT`(-1)/0 |
| | `option_strike` | REAL | | CTP `StrikePrice` |
| | `underlying_id` | TEXT | 空=无标的 | CTP `UnderlyingInstrID` |
| | `underlying_multiple` | REAL | `<=0`=NA | CTP `UnderlyingMultiple` |
| 元数据 | `update_day` | TEXT | `"YYYYMMDD"`；交易日未知时为 `"00000000"` | td 当前交易日（`DzDate` → `YYYYMMDD`） |
| | `updated_at` | INTEGER | epoch ms | 每次 upsert 推进（登录/重连全量查询的观测点） |

`updated_at` 为**墙钟毫秒**，**非严格单调**：同一毫秒或系统时钟回拨时可能相等/回退；仅供观测
（观测点，§10），**不作排序依据**（行序以 `instrument_id` 为准，§7）。

哨兵规则（写端义务；读端按哨兵判 NA/缺省）：

- **日期**：`listed_date`/`delisted_date` NA=0=`DZ_DATE_NA`（epoch day 0 = 1970-01-01 元旦，全球无开市，
  与真实业务日无碰撞；与 POD 零初始化语义重合）。期货/期权/权证/转债的 `delisted_date` 必填（不得 NA）；
  回测移仓**不得交易未上市合约**（`listed_date` 为 NA 时由策略自行保守处理）。两列均为**日期**，不保证是交易日。
- **下单量**：4 列 `<=0` 分别为"未提供"（min）/"无限制"（max）；不承载场所缺省推断。
- **`volume_step <= 0` 视为 1**（换算工具已收敛此哨兵，见 `libs/core/include/dztrader/instrument_util.h`）。
- **`settle_cycle`**：-1=不适用（衍生品），0=T+0；网关必须显式填值，不得依赖零初始化。历史 POD 零初始化陷阱
  已随合约结构体退役消除（`InstrumentRecord` 默认 -1、DB 列 `DEFAULT -1`）。
- **`currency`** 空=未知（**CTP 恒为空**，见下）；**`base_asset`** 空=不适用；`is_inverse` 0=线性、1=反向（反向合约币种取 `base_asset`）。
  **为什么空=未知而不是「跟随账户本币」**：该哨兵原本的语义是「跟随账户本币」，但平台不持有账户币种
  （[ADR 0065](../adr/0065-account-currency-not-platform-config.md)），资金行 / `trade.db` / 策略 SDK 均无币种字段，
  **当前没有可「跟随」的数据源**。因此 CTP 下该列恒为空，读端应视为**未知/不适用**
  （[PRODUCT.md](../../PRODUCT.md) 原则 2：宁可未知也不猜），**不得解析成 `"CNY"`**。
  等接入真实多币种柜台（外盘）时该哨兵才获得「账户本币」这一指称对象。CTP 写端不填值而不是替柜台猜
  （`CThostFtdcInstrumentField` 没有币种字段）。
- **`underlying_multiple <= 0`** = NA（语义核对项 §11）。
- 非承诺物理列 `settlement_method`/`option_exercise_style`/`option_series` **保留但不承诺、不可查询**（§8）；
  upsert SQL 不写这 3 列，`INSERT OR REPLACE` 的整行替换语义使其在**任意 upsert 后被重置为列默认值**
  （当前无消费方）。

## 5. 身份规则

`instrument_id` 是平台全局唯一键，订单/持仓/行情/合约等所有数据以它引用。三段式身份：

| 字段 | 语义 | 规则 |
|------|------|------|
| `instrument_id` | 平台唯一键 | CTP 合约用**裸交易所代码**（`rb2601`/`MA601`）；其他网关加**网关段前缀**（`IB.266004536`/`BNS.BTCUSDT`）保证跨网关唯一。唯一性由库表 PK 保证（同一 `instrument_id` 重复回报按覆盖语义 upsert）。 |
| `exchange_id` | 交易场所代码 | 平台注册表值（`SHFE`/`CME`/`BNS`/`BNF` 等），非展示字符串，参与路由与规则判定。 |
| `symbol` | 场所原生代码 | 网关对场所 API 发单/订阅时**原样透传**；仅展示与场所交互用。**`symbol ≠ instrument_id` 合法**（CZCE 手工消歧）；不做自动消歧流程。 |

- **禁止从 `instrument_id` 反向解析 `symbol`**：前缀仅为跨网关唯一性约定，非语法规则
  （品种前缀提取类逻辑仅适用于确认无歧义的裸码域，不得用于恢复 `symbol`）。
- `underlying_id`（期权/权证/可转债标的）必须是 `instruments` 表内有效行的 `instrument_id`
  （引用指数行合法，`DZ_PRODUCT_INDEX` 为非交易参考行）。

## 6. 数量语义与字典

平台单位全帧整数（`DzVolume` = int32 手数语义）：

- **平台单位**：期货/期权 = 手/张，证券 = 股，币圈 = `stepSize` 粒度。下单/持仓帧全部整数。
- **原生数量换算仅发生在网关边界**（网关把 `DzOrderReq.volume`（平台单位）换算为场所原生数量，反之把场所
  回报归一到平台单位），策略核心路径不做任何浮点换算。
- 换算基准为 `volume_step`（1 平台单位对应的原生数量；CTP 恒 1）。网关侧换算约定：`volume_step <= 0` 视为 1；
  原生→平台方向**向下取整到 step 网格**（浮点商误差容差 1e-9）。工具实现见 `libs/core/include/dztrader/instrument_util.h`。
- `volume_multiple`（价值乘数）**仅用于** PnL/名义价值浮点运算，不参与数量换算。

**`product_class` 字典**：取值域为 `DzProductClass`（`DZ_PRODUCT_*` 宏，`libs/strategy_api/include/dztrader/data_type.h`），
`UNKNOWN` 为兜底值——网关无法归类时填 `UNKNOWN`，**不得**以猜测的品种类型替代。CTP 映射
（`apps/ctp/td/td_ctp_mapping.cpp`）：`Futures`→`FUTURES`、`Options`/`SpotOption`→`OPTION`、`Combination`→`SPREAD`、
`Spot`→`SPOT`、`TAS`→`TAS`（单列：AUTO 拆单对它的拒单原因必须与「未识别」可区分，ADR 0069 决策 11）、
其余（EFP/MI 等）→`UNKNOWN`。

## 7. DB 查询语义（`dz_db_query_instruments`）

签名（`libs/strategy_api/include/dztrader/api.h`）：

```c
DzResultSet* dz_db_query_instruments(DzDatabase* db, const char* instrument_id, const char* fields);
```

`db` 为 `dz_db_open` 打开的交易库（`<DZTRADER_HOME>/db/trade.db`，ADR 0041；**只读打开**，库不存在时
打开失败、不自动建库）。`dz_db_open_default()` = 固定打开本地交易库、**首次调用懒打开并缓存进程级入口**
（每次调用返回独立只读 Session；`dz_db_open(path)` 保留显式 SQLite 路径语义，ADR 0044）。"懒"专指**默认查询
库入口**：`dz_init` 装载 ingest 水位时仍会按 ingest 的懒打开路径只读访问一次交易库（失败即降级不过滤），
这是 ingest 的既有语义，不是默认库入口提前打开。交易库固定本地
SQLite，`database.json` 不再承担交易数据后端选择（其交易段失效）。SDK 内部 ingest（水位装载/断档回补）在
库打开失败后按退避窗口（默认 1s）重试：窗口内视为库不可用（降级不过滤、不再发起连接），窗口过后重试。
查询走 SDK 私有 DB 层（`libs/strategy_api/src/db/`）→ `tdstore::query_instruments`，结果映射为
`DzResultSet`。列名/列序单源仍是 `libs/tdstore/include/dztrader/tdstore/schema_catalog.h`（平台自有声明），
SDK 侧只做投影（ADR 0044 决策 1）。

| 参数 | 语义 |
|------|------|
| `db` | NULL/无效句柄 → 返回 NULL，`dz_errcode()` = `DZ_EC_INVALID_PARAM` |
| `instrument_id` | NULL/`""` = 全部行；否则按 `instrument_id` **精确匹配**（无前缀/模糊匹配） |
| `fields` | NULL/`""` = 全部 25 个承诺列（**声明序**，见下）；否则逗号分隔列名，逐项去首尾空格/tab、空项跳过（`"a,,b"` 等价 `"a,b"`） |

返回语义：

- 返回列**顺序 = 请求顺序**；`fields` 为空时列序 = 白名单声明序（下表顺序）。
- 行序 = `instrument_id` **升序**（`ORDER BY instrument_id`）。
- 未知列名或**重复**列名 → 返回 NULL，`dz_errcode()` = `DZ_EC_INVALID_PARAM`（错误消息含具体列名）。
- 无匹配行 = 空结果集（非错误）：`dz_resultset_status` = 0、0 行，列元信息仍按请求填充（0 行可遍历列名/类型）。
- 列类型映射：TEXT→`DZ_COL_TYPE_STRING`、INTEGER→`DZ_COL_TYPE_INT64`、REAL→`DZ_COL_TYPE_FLOAT64`。
- 结果集由策略负责 `dz_resultset_close` 释放；遍历/取值 API 见 `api.h`。
- 仅投影 `instruments` 表承诺列；非承诺物理列（`settlement_method`/`option_exercise_style`/`option_series`）不可选。

**查询量级提示**：全表查询（`instrument_id` 为 NULL/空串）在万级行下约 10²ms / 10¹MB 量级（含全部 25 列）；
建议按 `instrument_id` 精确查询或仅请求必需 `fields`（合约表为登录期全量 upsert，行数随在役合约增长）。

`fields` 白名单（声明序，共 25；与 `tdstore::instrument_promised_fields()` 一致，`libs/strategy_api/src/td_instrument_query.h`——SDK 私有实现头，不属公开 include 面）：

`instrument_id`, `exchange_id`, `symbol`, `name`, `product_class`, `product_code`, `settle_cycle`, `currency`,
`base_asset`, `is_inverse`, `volume_multiple`, `volume_step`, `price_tick`, `min_limit_order_volume`,
`max_limit_order_volume`, `min_market_order_volume`, `max_market_order_volume`, `listed_date`, `delisted_date`,
`option_type`, `option_strike`, `underlying_id`, `underlying_multiple`, `update_day`, `updated_at`。

标准用法：

```c
DzResultSet* rs = dz_db_query_instruments(db, instrument_id, "symbol,price_tick,volume_step");
```

## 8. 不采纳字段（防反复）

| 字段 | 去向/理由 |
|------|-----------|
| StartDelivDate / EndDelivDate / DeliveryYear / DeliveryMonth | 投机平台不交割；可交易窗口由 `listed_date`/`delisted_date` 两列覆盖 |
| CreateDate、MaxMarginSideAlgorithm、CombinationType、ExchangeInstID | 无消费方 |
| InstLifePhase / IsTrading | 盘中动态数据，不入静态表 |
| PositionType / PositionDateType | 柜台设置值，**不作交易正确性判据**；今昨拆分能力由交易所白名单预计算成 `split_today_yd`（ADR 0069 决策 6） |
| LongMarginRatio / ShortMarginRatio | 费率数据，不入合约表（费率能力已删除，ADR 0013） |
| `settlement_method` / `option_exercise_style` / `option_series` | 物理列保留、不承诺、不可查询；任意 upsert 重置为默认值（当前无消费方）；对应功能落地时启用 |

## 9. 校验（仅写与总则不同的规则）

- **写端（td）义务**：`instrument_id` 唯一；`price_tick > 0`；`delisted_date` 期货/期权不得 NA；哨兵字段按
  §4 填值；`product_class` 无法归类时填 `UNKNOWN` 不猜测；`name` 落库前 GBK→UTF-8；每次 upsert 推进 `updated_at`。
- **读端（策略）义务**：合约数据一律经 `dz_db_query_instruments`（不解析任何合约结构体）。

## 10. 时序与触发

- **更新节奏**：合约数据只在**账户登录/重连**时全量查询并 upsert（见下条）；数据一律经
  `dz_db_query_instruments` 读取，完成观测点 = 目标行 `updated_at` 推进（重新查询可见）。
- **登录链路全量落库**：账户登录（含重连重登）在结算确认后全量 `ReqQryInstrument`，回报逐条经 tdstore upsert
  交易库（`insert or replace`，`updated_at` 每次推进）；查询完成或失败驱动账户状态机（契约 account-status）。
- **不响应** `QUERY_FULL_SNAPSHOT`（合约信息无快照协议；数据在库中随时可查）。

## 11. 已知边界与核对项

1. `symbol ≠ instrument_id` 合法（CZCE 手工消歧）；不做自动消歧流程。
2. **核对**：CTP `ExpireDate` 是否等于最后交易日（实盘抽查 rb/IF/IO/m/SR/si + 1 期权），例外写回本契约。
3. **核对**：`UnderlyingMultiple` 语义（CFFEX 指数期权 / 商品期权各一例）。
4. 平今昨拆分由 AUTO 顺序表在 td 内解析（ADR 0069）；旧的独立拆分实现已删除（#581），无并行能力。
5. SDK `.so` 分发形态的 PIC 缺口（独立待办）。
6. 旧 dev 库清理：旧 `db/td.db`（含旧 schema 与按 td 进程分库的旧文件）**直接丢弃**，无迁移链（ADR 0041）；
   交易库 `db/trade.db` 由主进程（master）建库/重建，子进程打开失败时等待重试或降级。
   清理旧网关库：`rm -f $DZTRADER_HOME/flow/*/*.db`（仅旧网关库 `.db`；`$DZTRADER_HOME/flow/<gw>/`
   下 CTP 流文件不动——不确定时先 `ls` 确认）。
7. 第 2、3 条在代码中以 `TODO(ctp-verify)` 标记（`grep -rn "TODO(ctp-verify)" apps libs`），完成后随结论一并移除。

## 12. 镜像

本契约无帧（历史帧 `DZ_FRAME_TD_INSTRUMENT`/`DZ_FRAME_TD_QUERY_INSTRUMENT` 均已释放，见 ADR 0011/0014），无镜像内容。

## 13. 运维约束

- **进程运行中禁止删除/替换/还原覆盖 `db/trade.db`**（`rm`、`mv` 覆盖、从备份 `cp` 回滚等）：写连接持有旧 inode
  继续写已被替换的文件，而新读者打开的是新路径文件，两侧看到不同数据（裂脑），无自动收敛机制。
  清库/还原/备份回滚必须停全部 td 与策略进程后操作。
- **建库与升级次序**：交易库 schema v1 **无迁移链**；版本不符/文件损坏时由 master 启动时把旧库改名保留并新建
  （旧 dev 库直接丢弃）。升级须先停全部 td 与策略进程，再启动新版本（master 先建库/重建，再启动 td 与策略）。
- **新旧 td 不得混跑**：schema v1 无兼容义务——旧版进程与新版进程对库版本号/表结构预期不同，混跑会产生
  不可信结果；升级必须先停旧进程再启新进程。
