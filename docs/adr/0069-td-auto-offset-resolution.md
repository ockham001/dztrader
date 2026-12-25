# ADR 0069: AUTO 开平解析——三元素顺序表，必须非空且以开仓结尾

## Status

Accepted（2026-12-03，来自 #575；用户 2026-12-02 逐条拍板）

Supersedes [ADR 0008](0008-td-position-model.md) 决策 5 末句「`DZ_POSITION_EFFECT_AUTO` 先 fail-closed 显式拒绝」及 Consequences 中「AUTO 行为变更」一条（AUTO 由显式拒绝改为按配置解析）——本次实现该能力，硬拒改为按配置解析。

## Context

策略只表达「买/卖多少手」，不知道自己今仓几手、昨仓几手、目标交易所是否需要区分今昨——这些只有 td 知道。今天 `DZ_POSITION_EFFECT_AUTO` 在 `place_order` 入口被硬拒（`td_account_session.cpp:1168`），策略只能自己猜开平标志，猜错就是错单。

`OffsetConverter` 已实现 SHFE 平今/平昨拆分（`td_offset_converter.cpp`，48 个单测里 14 个是 SHFE 拆分类）但**全仓零生产调用**。能力早就在，缺的是「什么顺序」这个决策来源。

用户对这个顺序的定位（2026-12-02）明确：它表达**交易意图**，不是风控——「下单顺序那个我还是很看重的，下单顺序不属于风控」。两类典型用途：股指这类平今手续费高的品种不愿平今（`平昨-开仓`）；净头寸交易为降保证金占用愿平完再反向建仓（`平今-平昨-开仓`）。

## Decision

1. **三种元素**：`平今`（`CloseToday`）/ `平昨`（`CloseYesterday`）/ `开仓`（`Open`，同方向）。

   **为什么没有独立的「锁仓」元素**：在「同一方向」约束下（全是买入或全是卖出），「开仓」与「锁仓」在报文上是同一笔操作（都填 `THOST_FTDC_OF_Open`），区别只在调用方意图；意图不影响报文，所以不需要两个枚举值。用户原话：「你的开仓和锁仓，我没看懂啥意思……auto，都是一个方向」。

2. **四种合法配置，穷举完毕**：

   ```
   [平今, 平昨, 开仓]
   [平昨, 平今, 开仓]
   [平昨, 开仓]
   [平今, 开仓]
   ```

3. **配置校验（写入时执行，不留到运行时）**：表**非空**且**以 `开仓` 结尾**；`开仓` 之前只能是 `{}`、`{平今}`、`{平昨}`、`{平今, 平昨}`、`{平昨, 平今}` 五种；不允许重复；不允许 `开仓` 出现在非末尾（`[开仓, 平今]` 非法）。任一失败 = 整次配置 op 不生效。

   用户两次确认这一条，第二次是纠正漂移：「我后面改了，**必须非空且以 Open 结尾**」。

4. **出厂默认 `[平昨, 平今, 开仓]`。**

   **默认值方向的选择依据**：交易所的实际持仓扣减规则是「先开先平」→ 先平昨（官方算例用中金所合约：昨仓 5、今仓 5，平 6 手则先平昨 5 后平今 1）。默认与交易所一致最不容易产生意外。股指等平今显著更贵的品种用品种层覆盖成 `[平昨, 开仓]` 即可——这正是用户举的覆盖例子。

5. **AUTO 没有启用开关，且这不需要开关。**

   用户对这个问题的定论（2026-12-02）：

   > 这个 auto 就是必须存在的不可以关闭等处理，因为这个是涉及到 auto 订单的，关掉之后，这些 auto 的单子根本没法成交，如果用户不打算用 auto 这种功能，那么它可以在策略层面显式地指定非 auto 模式的下单方式，也就是说，这个 auto 管的是 auto 模式的单子，关掉没有意义

   即**开关在语义上不成立**：AUTO 管的正是「调用方声明了 AUTO 的委托」。关掉它，这些委托只能被拒（无法执行），等于把一个功能变成恒失败路径，并造出「配了但不知道为什么 AUTO 单全被拒」的诊断黑洞。不想用 AUTO 的调用方在策略层发显式开平标志即可（`Open` / `Close` / `CloseToday` / `CloseYesterday`），AUTO 规则完全不介入。要「让调用方无法发 AUTO」属策略层权限问题，不是运行期配置项。

6. **交易所能力判定用预计算的布尔，不用运行时判断**：合约装载时算一次 `split_today_yd = (ExchangeID ∈ {SHFE, INE})`，下单路径零次交易所判断。判据用**白名单**而非「排除其余」：未识别的交易所按不支持处理并记 ERROR。

   **不用 `CThostFtdcInstrumentField.PositionDateType`**：它不在 CTP 文档标注「同交易所、每日更新」的那 10 个字段里，属**柜台设置值**，拿它做下单正确性判据等于把交易所语义押在某家期货公司的柜台配置上。它只作日志/诊断记录。

7. **运行时塌缩**：`split_today_yd == false` 时，四种配置**全部塌缩成 `[Close, Open]`**。不在配置期按合约校验，否则全局层无法给所有品种写同一条配置。

   塌缩是必须的，不是优化：非 SHFE 合约收不到 `CloseToday`/`CloseYesterday`，发过去会被 CTP **静默转成普通平仓**（报文返回 0、回报成功、语义已变），白占报单流控并丢失意图。

8. **多 leg 的柜台标识完全独立**：每笔 leg 独立 `OrderRef`（CTP 要求会话内唯一、递增、纯数字）、独立 `RequestID`（见 0067 决策 3）。

9. **持仓不足时开仓补足，不存在「部分平仓后拒单」分支**。因为表必须以 `开仓` 结尾，未平完的量总有开仓接住：卖 10 手、可平 3 手 → 平 3 手 + 开 7 手（净头寸反转）。这正是净头寸交易的语义。

10. **市价单同样按此拆单，每笔 leg 都是市价单**。与限价单走同一套解析规则，不为价格类型开特例分支。

    **代价必须写进契约，不能假装没有**：N 笔独立市价委托的成交价可能差异较大（冲击成本放大）；且 **FOK 语义在拆单后失效**——FOK 是「全部成交否则撤销」，拆成 N 笔后每笔独立 FOK，整体可能只部分成交。

11. **fail-closed 白名单覆盖特殊合约**。以下情形 `AUTO` **本地拒单**，不退化为任何猜测行为：
    - **组合/套利合约**（`DZ_PRODUCT_SPREAD`）：不参与持仓统计（ADR 0049 决策 6），可用量恒为 0，拆单会得出「全部开仓」的错误结论；且套利指令的开平标志是两位格式，与单腿语义不同。
    - **期权合约**：合约乘数与保证金模型不同于期货，`split_today_yd` 的判定未在该维度验证。
    - **TAS 合约**：报单字段组合与普通合约不同，未经验证前不自动拆。
    - **未识别产品类型**：不猜。

    **为什么 fail-closed 而非尽力而为**：这些场景下猜错的方向是把平仓变成开仓，凭空放大敞口——正是 AUTO 要解决的问题本身。

12. **策略显式指定开平标志时，AUTO 规则完全不介入**。显式 `CloseToday` 发到不支持今昨的合约上仍原样发送（柜台权威语义），但记 WARN 留痕。标准模式与 AUTO 共存是用户已知并接受的。

## Alternatives

- **允许表尾不写开仓**（`[平今, 平昨]`，持仓不足时尽量平 + 拒单说明剩余量）：用户曾这样提，随后**自己改掉了**——「开仓放最后，可以放，可以不放」→「必须非空且以 Open 结尾」。不写开仓会引入「部分平 + 部分拒」这条第三种结局，它与「净头寸交易」的语义直接冲突，且让「平仓不足」从一个可穷举的路径变成需要单独定义拒单文案与回报口径的分支。**否决**。
- **加独立 `锁仓` 元素**：报文与 `开仓` 完全相同（见决策 1）。**否决**。
- **引入 AUTO 启用开关**：见决策 5，开关在语义上不成立。**否决**。
- **配置期按合约校验顺序表合法性**（而非运行时塌缩）：全局层无法给「所有品种」写同一条配置——SHFE 和 DCE 要写两条不同的表。**否决**。
- **用 `PositionDateType` 做判据**：见决策 6，柜台设置值不可作交易判据。**否决**。

## Consequences

- **报单流控暴露面 ×N**：一笔 AUTO 单最多占 3 次报单配额。连发 3 笔是否触发柜台「频繁报单」限制，文档未定义，需实盘确认。接受。
- **`rest.md` §2.9.12 那句「td 侧当前硬拒 AUTO」必须改成条件式表述**（仅当合约类型被 fail-closed 覆盖或配置非法时拒绝），不能直接删——删掉会让读者以为任何合约都能 AUTO。
- **`DZ_POSITION_EFFECT_AUTO` 的注释要改**：`data_type.h:210` 现写「td 收到 AUTO 委托直接拒单」，改为指向本 ADR 的解析规则。
- **`OffsetConverter` 必须删除，其测试场景迁移到新解析器**（2026-12-02 拍板）。现状 `OffsetConverter`（`td_offset_converter.cpp`，92 行）+ `OffsetConvertMode`（`None`/`Shfe`/`Lock`/`Net`）是一套写完、有 48 个单测、但**零生产调用**的实现；AUTO 顺序表是第二套拆单实现。按仓规「同一能力不允许两套实现并存超过一个提交周期」，处置如下：

  **删除**：`td_offset_converter.{h,cpp}`、`OffsetConvertMode`、`OffsetConverterLockTest` / `OffsetConverterNoneTest` / `OffsetConverterNetTest` 三组共 15 个用例（它们测的是被删掉的模式）。

  **为什么不是改造它**：它的四种能力全部失效——`None` 与 `Net` 行为完全相同（只是语义标记）；`Lock` 对应同时删除的 `enable_lock_mode`（见 0068 决策 10）；`Shfe` 的判据是编译期写死的交易所枚举，而新设计要读 `InstrumentBrief.split_today_yd`。更关键的是它的**拆分顺序写死为「先平今」**（`td_offset_converter.cpp:67`/`:75` 两段顺序执行），与本 ADR 决策 4 的默认 `[平昨, 平今, 开仓]` **方向相反**；且持仓不足时只返回已拆出的部分、发不出 `Open` 腿（`:83` 注释自认「need > 0 表示持仓不足, 返回部分子订单」）。改造成本 ≥ 重写。

  **保留**：`PositionHolding` 的四个可用量函数（`long_available_today` / `short_available_today` / `long_available_yesterday` / `short_available_yesterday`，`td_position.h:116-119`）与 `PositionHoldingTest` 的 17 个用例——「可用量 = 持仓 − 冻结」的算法在新解析器里继续用。

  **迁移**：`OffsetConverterShfeTest` 的 14 个用例按新顺序与补开仓语义重写为新解析器的测试。其中 `CloseLongSplitTodayAndYesterday` 等断言的 `result[0] == CLOSE_TODAY` 必须改为按配置顺序断言——**这些断言现在钉住的正是与默认配置相反的行为**，照搬会得到一份「测试全绿但生产顺序反了」的假绿。`ParseExchangeIdTest` 的 2 个用例随 `parse_exchange_id` 保留位置一并保留。

  **验收判据**：`git grep OffsetConverter` 与 `git grep OffsetConvertMode` 在实现提交后零命中（含注释）；新解析器的测试覆盖「四种顺序 × 有今/有昨/两者都有/都不足」的组合，且至少一个用例断言默认配置下**先平昨**。
- **`CtpProcessExt::enable_lock_mode` 随之删除**（其 `Lock` 模式与顺序表尾部 `Open` 报文相同，见 0068 决策 10）。
- **`'2'`（`PartTradedNotQueueing`）的终态性仍未验证，本 ADR 不做假设**。CTP 文档从未声明它是终态；其自身 FAK 序列终点是 `'5'`。现状映射为非终态（多冻 = fail-safe，挡下单）；改判为终态则提前释放冻结（超平）。**验证前不动**。

  **已取证的旁证（不改结论，只登记）**：①`'2'` 与 `'4'`（`NoTradeNotQueueing`）在语义上对称——都是「不在队列中」，区别只是有无成交；本仓把 `'4'` 映射为终态 `CANCELLED`（`td_ctp_mapping.cpp:117`），却把 `'2'` 映射为非终态（`:113`），这个不对称本身可疑。②券商定制版 vnpy（`vnpy_rohon` 网关 `STATUS_ROHON2VT`）把 `'2'` 映射为 `Status.CANCELLED`；社区版 `vnpy_ctp` 的 `STATUS_CTP2VT` **根本不含 `'2'`/`'4'`**，遇到即丢弃回报。③本机开发库 `20261201` 有 8 笔委托最终停在 `status='2'`（`rb2701`/`IF2612`/`m2701`/`MA701` 均有，全部 `volume_traded=0`），说明 `'2'` 确实会作为末帧出现，且不限 SHFE。

  **这些证据仍不足以下改判结论**：样本全部是限价单（`price_type` 库内只有单一值 `'0'`，无任何 FAK/FOK 历史），无法证明 FAK 部分成交的末帧就是 `'2'`。验证方法见 0067 Consequences；验证前保持现状（多冻是 fail-safe 方向）。
- **非 SHFE 的平仓今昨扣减方向仍待实盘验证**（现状 `td_position.cpp:46` 是非 SHFE 先扣今、溢出到昨，与官方「先开先平」方向相反）。影响面：`split_today_yd == false` 时 AUTO 已塌缩成 `Close`，不区分今昨，所以**对下单行为零影响**，只影响本地今昨显示与「可平今/可平昨」算法。ADR 0049 已将该近似登记为已知限制；本轮**不因这条未验证项阻塞任何实现**，验证结果只决定一个 switch 分支，落在对应票的验收标准里写「先验证再改」。
- **AUTO 父单的 `position_effect` 对外保留用户传入的 `AUTO`**，leg 的真实开平只在 `orders.ext` 的 leg 数组里可见（见 0067 决策 4）。契约需明确这一点。
- **未配置顺序表的账户不会拒 AUTO**（出厂默认恒有效），所以不存在「升级后原本能跑的单开始被拒」这类回归——但反过来，**AUTO 从「全部拒单」变成「真的下单」**，任何此前依赖「AUTO 必被拒」的测试或流程会失效，需同批排查。

## References

- 帧契约：[td-order](../frame_contracts/td-order.md)、[td-config](../frame_contracts/td-config.md)、[rest](../frame_contracts/rest.md) §2.9.12
- 相关 ADR：[0008](0008-td-position-model.md)（被本 ADR supersede 决策 5 末句）、[0049](0049-position-pure-incremental-no-periodic-query.md)（持仓模型与已知限制）、[0067](0067-td-parent-order-aggregation.md)（父单聚合）、[0068](0068-trading-rules-tiered-config.md)（三层配置）、[0070](0070-td-compliance-risk-control.md)（合规风控；AUTO 拆单使报单笔数按 leg 计成为必要）
- 落地：[#574](https://github.com/ockham001/dztrader/issues/574)

## Amend（#1165，2026-12-25，实盘验证）：非 SHFE 平仓扣减方向已结案

**Consequences 中「非 SHFE 的平仓今昨扣减方向仍待实盘验证」结案。** 实盘只读取证（见 [ADR 0049 Amend](0049-position-pure-incremental-no-periodic-query.md)）确认非 SHFE/INE 普通平仓按先开先平扣减，昨仓先于今仓；非 SHFE/INE 的 `CloseToday`/`CloseYesterday` 等同普通 `Close`。`split_today_yd == false` 时 AUTO 仍塌缩为 `Close`，下单行为不变；修正的是本地今昨归属与冻结分桶（SHFE/INE 的普通 `Close` 冻结同时改为只占昨仓）。无需按交易所增加 switch。原文 Consequences 中 `td_position.cpp:46` 的行号引用已随本次改动失效，语义以 ADR 0049 Amend 为准。
