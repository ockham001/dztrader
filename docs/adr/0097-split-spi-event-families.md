# ADR 0097: SPI 事件族按行情源与交易接口拆分，common 只保留进程内事件队列

## Status

Accepted（2026-12-30，C2 事件族拆分设计问答；用户逐条拍板）。

## Context

行情源（md）与交易接口（td）的 CTP SPI 回调都经进程内事件队列交给主循环，但两者共用一个 `EventType` 枚举与一个 `Event` 载体：md 占 0–13，td 占 100–141，`OnFrontConnected` / `OnFrontDisconnected`（值 1/2）在两侧复用同一枚举值却对应不同载荷（行情源侧无 `account_id`，交易接口侧带 `account_id`）。释放因此分叉成 `Event::delete_data`（只处理 md 类型）与 `td_delete_event_data`（处理 td 类型 + 值 1/2），入口靠 `type >= 100 || type == 1/2` 手工路由。

现有调用路径都路由正确，不存在当下误释放；但结构上允许对值 1/2 调用错误的释放函数：交易接口侧的 `OnTdFrontConnectedField` 会被按 `OnFrontConnectedField*` 删除，属类型不匹配的 UB 与泄漏。新增事件也同时触碰共享枚举、释放与 dispatch，`100+` 区间与 1/2 特例只靠注释和人工释放测试维持（该人工清单已经漏掉 `OnRspQrySettlementInfo`）。

## Decision

1. **事件族按进程域各自拥有**：行情源侧拥有 `MdEventType`、`MdEvent`、md 的 *Field 与释放；交易接口侧拥有 `TdEventType`、`TdEvent`、td 的 *Field 与释放；两侧释放分别归属各自事件类型，不再有跨端释放函数与 `type >= 100` / `type == 1/2` 路由（`AccountSession::delete_event` 移除）。值 1/2 在两侧各自枚举中保留，两个枚举类型互不兼容。
2. **common 只保留泛型事件队列**：`apps/ctp/common/ctp_events.h` 改为 `common/event_queue.h`，只提供 `EventQueue<EventT, QueueImpl>` 的 push / wait / pop；md 的 SPSC 与 td 的 MPMC 别名回到各自事件头（`MdSpscQueue` / `TdMpmcQueue`）。`common` 不再包含 CTP 头、Field 或释放逻辑。
3. **编号、布局与命名保持现状**：`MdEventType` 保留 0–13；`TdEventType` 保留 0（Unknown）、1/2 与 100–141；`Event` 节点仍是 `{void* data, 枚举 : int16_t}` 的 16 字节、一次 new / 一次 delete、无 deleter 指针；枚举成员名与 Field 名保留（含 `OnRspTdUserLogin`、`OnRspErrorTd`、`OnTdFrontConnectedField`），`magic_enum::enum_name` 日志文本不变；命名归一留作后续独立清理。
4. **释放测试补漏并加覆盖校验**：保留逐类型“恰好释放一次”用例并补 `OnRspQrySettlementInfo`；新增按 `magic_enum::enum_names` 核对的覆盖校验，枚举新增成员未加入释放用例即测试失败。编译期穷尽检查（`-Wswitch-enum` 或去 default）另开票，不混入本决策。

**为什么不用“共享枚举 + 只给交易接口前连/断连事件换独立编号”**：要改既有编号（编号只增不改），且共享枚举、`100+` 阈值与两套释放仍在，新增事件仍须改 common。**为什么不给 `Event` 加 deleter 指针**：节点由 16 字节涨到 24 字节，且每次 push/pop 多一次函数指针拷贝，落在交易接口订单/成交回报的入队路径上。**为什么不用 `std::variant` 承载载荷**：节点随最大载荷放大、每次入队/出队带 move/copy 成本，会替换现有低开销指针路径。**为什么不保留一份跨端释放兜底**：两份实现并存违反收敛纪律，删掉它才能让错误调用在类型上不可表达。

## Consequences

- 正面：两域事件各自自洽，新增事件只改本域；同值跨载荷的歧义消失；交易接口侧不再经 common 头拉入行情 API 头；热路径不变（节点 16 字节、每事件一次 new/delete、释放 switch 规模不变）。
- 负面/成本：一次性机械重构面约 231 处 `EventType` 引用（md 19 / td 131 / common 14 / tests 67）、23 个源文件；`apps/ctp/md/` 改动受生产锁门禁，需事先确认并写 md-lock 标记。当前态文档 `docs/components/dztd_ctp.md` 与 `docs/frame_contracts/td-account-ops.md` 的 `EventType` 编号说明同步改为 `TdEventType`；已 Accepted 的 ADR 0092 保持原文。
- 测试：`td_events_test` 的数值断言保留；补 `OnRspQrySettlementInfo` 与自动覆盖校验，防止后续新增枚举漏释放用例。

## Amend (#1293)

**Decision 4 的测试落地由 #1293 交付**：`td_events_test` 补 `OnRspQrySettlementInfo` 的“恰好释放一次”用例；新增镜像 `md_events_test` 目标（`dzmd_ctp_md_events_test`）覆盖全部可入队行情源事件与 `Unknown`，只依赖事件头、common/dzshm 头与 CTP 厂商头，不链 CTP 运行库/假 CTP 库、不依赖生产 `MdApi` 源码。两侧事件测试均以 `magic_enum::enum_names` 全集做枚举覆盖校验，并显式归类未入队/预留成员（交易接口 `Unknown`；行情源 `Unknown`、`OnRspQueryMulticastInstrument`、`OnRspSubForQuoteSp`、`OnRspUnsubForQuoteSp`、`OnRtnDepthMarketData`、`OnRtnForQuoteResp`），新增枚举成员未归类即测试失败。

本 Amend 只记录 Decision 4 的测试落地与显式归类清单，不改变 Decision 1–4 的决策内容；编译期穷尽检查仍按 Decision 4 另开票。

## Amend (#1296)

**Decision 4 的编译期穷尽检查由 #1296 落地**：`MdEvent::delete_data()` 与 `TdEvent::delete_data()` 的 `switch` 去掉 `default`，显式列出各自全部枚举成员（可入队成员释放对应 `*Field` 并返回；未入队/预留成员与 `Unknown` 不释放），`switch` 之后统一处理未命中任何 `case` 的非法枚举数值（不释放、置空 `data`、非空时记日志，行为与改动前一致）。新增 `MdEventType` / `TdEventType` 成员而释放分支未补时，GCC/Clang 的 `-Wswitch`（来自既有 `-Wall`）与 MSVC 的 C4062（`apps/ctp/CMakeLists.txt` 以 `/w44062` 按其默认 level 4 启用，Debug 仍仅告警）在 Release（`-Werror` / `/WX`）下编译失败，两侧一致；除 MSVC 的 `/w44062` 外不新增告警选项，不关闭既有 `-Wall -Wextra -Wpedantic -Wconversion`。

**为什么不用 `-Wswitch-enum`**：GCC/Clang 的 `-Wswitch-enum` 在保留 `default` 时也会对未列举成员报警，但它会波及仓内其它带 `default` 的 `switch`（目标级或全局开启都会引入无关告警面），且 MSVC 对应的 C4061 与去掉 `default` 后的 C4062 都默认关闭、仍需显式开关；去掉 `default` 只需补齐 `case`，GCC/Clang 不新增任何编译选项，MSVC 仅以 `/w44062` 对齐同一语义。本 Amend 不改变 Decision 1–4 的决策内容。

## Amend (#1297)

**Decision 3 的「命名归一留作后续独立清理」由 #1297 落地**：交易接口事件族中 `Td` 标记位置不一致的枚举成员与 Field 统一为「`Td` 紧随 `On`」约定——`On` + `Td` + CTP 回调名（Field 末尾加 `Field`）。原 `OnRspTdUserLogin` / `OnRspTdUserLoginField` 改为 `OnTdRspUserLogin` / `OnTdRspUserLoginField`，原 `OnRspErrorTd` / `OnRspErrorTdField` 改为 `OnTdRspError` / `OnTdRspErrorField`；`OnTdFrontConnectedField` / `OnTdFrontDisconnectedField` 已符合该约定不变。无 `Td` 标记的成员（含值 1/2 的 `OnFrontConnected` / `OnFrontDisconnected`）保持与 CTP 回调名和行情源侧一致；编号与值（`TdEventType` 0、1/2、100–141）、16 字节事件节点、`delete_data()` 释放 switch（去 `default` 的编译期穷尽检查保持）与回调行为均不变，不引入兼容别名层（旧名直接改，git 历史即回溯）。

**与行情源侧 Field 的冲突消解**：`dztrader::ctp` 平铺命名空间内行情源侧 `OnFrontConnectedField` / `OnFrontDisconnectedField` / `OnRspUserLoginField` / `OnRspErrorField` 保持不变；交易接口侧对应 Field 均带 `OnTd*` 形态（`OnTdFrontConnectedField` / `OnTdFrontDisconnectedField` / `OnTdRspUserLoginField` / `OnTdRspErrorField`），两域 Field 不重名、不引入 md/td 子命名空间。

**为什么 `Td` 置于 `On` 之后而非后缀**：本仓区分 td 域的既有命名惯例是 `Td` 前缀（`TdEventType` / `TdEvent` / `TdMpmcQueue` 等），且 `OnTdFrontConnectedField` / `OnTdFrontDisconnectedField` 已经采用「`On` 之后立刻 `Td`」形态；取该形态使改动只落在位置不一致的 4 个符号上，避免改动已一致的两个 Field，也避免 `...TdField` 后缀与 CTP 回调名尾部（如 `ByFutureManual`）混杂。

**`magic_enum::enum_name` 日志文本变化范围**：仅 `TdEventType` 值 101 与 121 的枚举名文本随改名变化（`OnRspTdUserLogin` → `OnTdRspUserLogin`、`OnRspErrorTd` → `OnTdRspError`）；它出现在打印 `magic_enum::enum_name(event.type)` 的日志站点（`apps/ctp/td/td_api.h` 的 dispatch 未知账户/异常日志、`apps/ctp/common/event_queue.h` 的 push 失败日志），以及测试 `apps/ctp/tests/td_events_test.cpp`（覆盖校验按 `magic_enum::enum_names` 全集动态比对，新增用例断言新枚举名文本）。其余事件类型的日志文本与全部日志整数编号不变；`delete_data()` 的未处理类型日志只对 `Unknown`/非法枚举值触发且文案不变；`apps/ctp/td/td_api.cpp` 的前置事件日志仅涉及值 1/2（名未改）。活跃契约与组件文档不引用被改名的 4 个符号，无需同步。本 Amend 不改变 Decision 1–4 的决策内容。
