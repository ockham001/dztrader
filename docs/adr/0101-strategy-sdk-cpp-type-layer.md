# ADR 0101: 策略 SDK 类型层 C++ 化——C 只保留 ABI 函数，类型层单一 C++ 真相源

## Status

Accepted（2026-12-31，来自 grill-with-docs 设计会话；用户逐条拍板 Q1–Q29）

修订 [ADR 0020](0020-strategy-sdk-dynamic-delivery-and-public-surface.md) 决策 2 的「C 层为纯 C（C11）可编译」与决策 3 的「C 层真支持纯 C、双入口分层」；修订 [ADR 0075](0075-cpp-time-date-adopt-second-precision-and-c-interop.md) 决策 2、3、8、10 以及决策 9 中「与 `DzDate`/`DzTime` 可互转」的断言部分。不改变 ADR 0038 的导出白名单（只导出 `dz_*`）与版本策略（0.x 不承诺 ABI 稳定）。

## Context

当前策略 SDK 的公开头分两层：C 层（`api.h` / `data_type.h` / `error.h` / `struct.h` / `version.h`）用 `typedef` + `int8_t/int32_t` 别名 + `#define DZ_*` 常量 + 断言宏描述全部类型与帧结构；C++ 层（`strategy_base.h` / `strategy_engine.h` / `date_time/*`）是可选高级封装。C 层最初为 ABI 兼容与纯 C 消费者设计，但实际状态是：

- **纯 C 承诺未兑现**：`struct.h` 依赖 `alignas`/`static_assert`，在 C17 下编不过；仓内没有 `.c` 编译单元，也没有 C 编译器检查（ADR 0020 的 Context 已记录）。
- **类型系统不拦错配**：`DzDirection`/`DzOrderStatus`/`DzPriceType` 等全是 `int8_t` 别名 + 宏常量，`dz_place_order` 参数顺序写反、状态与方向互相比较都能静默编译通过。
- **同一概念多份定义**：`api.h` 的 `DzTradingSession` / `DzAuctionKind` / `DzAuctionWindow` / `DzTradingSessionTable` 与 `bar/types.h` 的 `bar::*` 逐字段重复；`DzContext`/`DzDatabase`/`DzResultSet` 与内部 `db::Database`/`db::ResultSet` 重名。
- **实际消费者都是 C++**：策略示例、`StrategyBase`、引擎入口都是 C++；Python 绑定尚未实现。
- **不能碰的契约**：`dz_*` 导出符号（ADR 0038 白名单）、shm 结构字节布局、帧号（ADR 0003）、核心路径 30μs 目标与 7×24 运行。

用户在本次设计会话中逐条确认：方向是把**类型层**收敛为 C++20 单一真相源（命名空间 `dztrader`、`enum class`、普通 `struct` + 编译期布局断言、类型化 `Date`/`Time`、`ErrorCode` 枚举），而**函数层**只保留 `extern "C"` 的 `dz_*` ABI；性能第一、命名统一美观第二、尽量采用主流方案。

## Decision

1. **公开头 C++ only，C 只保留 ABI 函数。** 公开头由 C++20 编译器消费；撤销 ADR 0020 的「C 层纯 C 可编译」承诺与双入口分层，不保留 C 兼容头，也不维护供 FFI 用的 C 头（将来 Python 绑定走编译型扩展，不采用 ctypes）。ABI 承诺收敛为「`dz_*` 导出符号 + shm 结构字节布局 + 帧号」。**为什么不保留 C 层**：承诺今天没有兑现、没有消费者；保留它会迫使 shm 字段继续用 `int8_t` 别名和宏常量，正好挡住 `enum class` 的类型安全与统一命名。
2. **`dz_*` 函数层与调用约定不动。** 函数名、全局 `extern "C"`、导出白名单、`DZ_API` 不变；参数/返回保持原始标量（枚举参数退回底层宽度整数，如 `int8_t direction`、`int32_t date`、`const char*`、`int32_t dz_errcode()`）；`dz_next_md` / `dz_next_event` 返回类型由 `const void*` 改为 `const dztrader::FrameHeader*`（ABI 仍是指针，payload 由 `frame_type` 决定）。删除 C 兼容专用宏（`DZ_BEGIN_C_DECLS`/`DZ_END_C_DECLS`/`DZ_STATIC_ASSERT`/`DZ_SIZEOF*`/`DZ_PACK_TYPE_*`/`DZ_DECLARE_ALIGNED_STRUCT`），保留 `DZ_API`、include guard、调试断言宏。**为什么不改函数名/导出 C++ 符号**：`dz_*` 是唯一跨语言锚点，导出 C++ 修饰名会打破只导出 `dz_*` 的白名单并引入 C++ ABI 与编译器兼容面。
3. **类型层整体 C++ 命名并删除旧名。** 公开类型全部进 `dztrader` 命名空间、PascalCase（`Tick`/`OrderReport`/`Context`/`Database`/`ResultSet` 等）；`Dz*`/`DZ_*` 旧名删除、不设别名。闭集枚举改 `enum class : 原底层宽度`（10 个 `int8_t`、3 个 `int32_t`），枚举值 PascalCase、数值不变；缩写按 `Shm`/`Db` 规则（`ErrorCode::ShmCreateFailed`、`DbOpenFailed`）；`DZ_POSITION_EFFECT_CLOSE_YESTDAY` 修拼写为 `PositionEffect::CloseYesterday`。**为什么不用别名过渡**：头文件既然 C++ only，保留 `Dz*` 就是两套风格并存；别名会让一个概念有两个名字（收敛规则明令禁止），且 0.x 无兼容包时一次付清最便宜。
4. **`FrameType` 例外：保留 `int16_t` 别名 + 常量，不做 `enum class`。** `using FrameType = int16_t;`；策略可见帧（`types.h`，9 个）与平台内部帧（`core_data_type.h`）分别是各自头内 `namespace dztrader` 的 `inline constexpr FrameType FRAME_*`（`FRAME_TICK` 等）；`FrameHeader.frame_type` 仍为 `FrameType`。**为什么不用枚举**：`enum class` 不能跨头扩展，要么把平台内部帧塞进公开枚举（泄内部帧名、打破「帧号只写在两个头」的登记结构），要么策略枚举 + 平台 `static_cast` 常量（强转噪音、`switch` 覆盖不了内部帧）；常量零转换且两个登记表不变。
5. **头文件重命名与层次。** `data_type.h` → `types.h`（标量别名/枚举/常量/`TradingSession*` 共享类型）、`struct.h` → `structs.h`（shm 与帧结构体，include `date_time/date.h`/`time.h`）、`error.h` → `error_code.h`（`ErrorCode`）；`api.h` 只放 `extern "C"` 的 `dz_*` 声明，`version.h` 保留。`version.h` 的 `DZ_VERSION_*` 由 CMake 生成成 `inline constexpr dztrader::VERSION_*`（字符串用 `char[]`），`dz_version_*` 函数保留。**为什么还要改文件名**：内容与名字已不符（`data_type.h`/`struct.h` 是历史名），与头文件整体改动在同一批操作中完成，成本只是机械 include 替换。
6. **合并重复的共享类型。** `bar::TradingSession`/`AuctionKind`/`AuctionWindow`/`TradingSessionTable` 上提为 `dztrader::` 顶层类型并定义在 `types.h`（`bar/types.h` include 它），不保留 `bar::` 别名；删除 `api.h` 里的 C 副本 `DzTradingSession*`/`DzAuctionKind`；`DzTradingSessionStatus` → `TradingSessionQueryStatus : int32_t`（枚举值 `Loaded`/`Missing`/`Invalid`/`SourceUnavailable`）；`dz_db_query_trading_sessions` 的 `out` 参数改用 `TradingSessionTable*`（同布局 200 字节、仍 trivially copyable/standard layout，加断言）、返回仍 `int32_t`。`TradingSessionTable::MAX_SESSIONS/MAX_AUCTIONS` 取代 `DZ_MAX_TRADING_SESSIONS`/`DZ_MAX_AUCTION_WINDOWS`。`dztrader::Volume`/`LargeVolume` 现有别名成为规范定义（`using Volume = int32_t;` 等），删除 `DzVolume`/`DzLargeVolume`。
7. **结构体声明与布局契约。** shm/帧结构体用普通 `struct alignas(8)`，紧跟 `DZ_ASSERT_SHM_LAYOUT(Type)`：保留 pack(1) 影子结构比较（抓隐式 padding）、`sizeof % 8 == 0`、`alignof == 8`、trivially copyable、standard layout 断言；真实结构体不 packed，保留人工 `char reserved[N]`。字符串 ID 字段保持 `char[N]` 别名（`InstrumentId`/`AccountId`/...），不换 `std::array`/容器/包装类；结构体保持纯数据、不加成员函数（视图写自由函数，如现有 `instrument_id_of`）。布局与帧号字节不变。**为什么不换 `std::array`/成员函数**：`strcmp`/`printf`/`const char*` 调用点大量要改 `.data()`，收益仅语法糖；纯数据 POD 也让类型层与业务逻辑隔离。
8. **句柄命名与内部类去重。** `DzContext` → `dztrader::Context`、`DzDatabase` → `dztrader::Database`、`DzResultSet` → `dztrader::ResultSet`，保持不透明句柄 + `dz_*` 自由函数；内部 `db::Database` → `db::DatabaseBackend`、`db::ResultSet` → `db::QueryResult`。本次不做 C++ RAII/成员函数封装（另票）；不导出 C++ 修饰符号。**为什么不合并公开句柄与内部后端**：句柄负责策略视角（逐句柄懒打开、失败记忆），后端是线程安全共享的 `Session` 工厂，职责不同；C++ 封装是独立的 API 设计（所有权/错误模型），不该塞进类型迁移。
9. **`Date`/`Time` 进入数据类型层。** 删除 `DzDate`/`DzTime` 别名；shm/公开结构体字段（`Tick::date/time`、`Bar::date`、`OrderReport`/`TradeReport` 等）使用 `dztrader::Date`/`Time`；两类型保持 4 字节、4 对齐，不加 `alignas`，沿用现有 `sizeof`/`alignof`/trivially copyable/standard layout 断言。平台交易时间处理（`md_spi`、`td_ctp_mapping`、`td_report_filter`、`td_fund_operations`）迁到 `Date`/`Time`。`md_spi` 的 `days_since_epoch_` 改名 `trading_day_`、初值 `Date::INVALID`；tick 热路径保留整数算术后写 `Time{secs}`（零开销、无分支、无校验），**不调用**校验工厂。**为什么用 `Date`/`Time` 而不是保留裸 `int32_t`**：4 字节布局逐位兼容（ADR 0075 已用探针证明），不增加空间/指令；未来 bar/K 线、序列化、Python 绑定需要统一的类型化时间语义。
10. **`Date`/`Time` 无效值与显式转换。**
    - `Date::INVALID`（值 0）、`Time::INVALID`（值 -1）为类内类型化常量：类内 `static const` 声明 + 类外 `inline constexpr` 定义（自类型在类内不完整，G++ 实测不可类内初始化）；可在常量表达式使用、零运行时开销。`Date::is_valid()` 为 `days > 0`（1970-01-01 及以前无效；与现有 `date <= 0` 守卫等价）；`Time::is_valid()` 为 `0..86399`。**为什么 `Date::INVALID` 保持 0**：全零字节/零初始化 POD 必须等价于「未提供」，帧（如 `AccountStatus` Offline）、库中缺日期的行、既有测试都用 0；改成 `INT32_MIN` 会让零初始化结构体变成有效日期。
    - 删除 `operator int32_t()`/`operator DzDate`/`operator DzTime` 与 `Date`/`Time` 的隐式 `int32_t` 构造；改 `explicit constexpr Date(int32_t)`、`explicit constexpr Time(int32_t)`（不校验）；校验入口保留 `from_year_month_day`/`from_seconds_since_midnight`/`from_hh_mm_ss`/`from_string`；比较只允许同类型。C ABI 的 `int32_t date` 由调用方 `.days_since_epoch()` 显式转换。**为什么去掉双向隐式**：ADR 0075 已登记其残留风险（`if(t)`、`std::chrono::milliseconds{t}` 静默当毫秒、Date/Time/裸 int 混用），显式化零运行时成本且正好消灭这些风险。
    - `Time::INVALID = -1` 是**既有线上值**：`parse_ctp_time` 失败、`OrderReport.time`/`TradeReport.time`、转账/余额响应 JSON 的 `time`、`TransferSerialRecord.time`、REST 行、bar 守卫 `tick.time < 0 || > 86399`、`td_order_manager` 实时水位门都依赖它；迁移后数值与语义保留。bar builder/manager/`td_order_manager` 的原有数据守卫**保留**并改写为 `!is_valid()`（`DzTick` 是跨进程 SHM 原始字节；守卫的统计计数与 `validate_restore_bar` 抛异常有契约和测试固定；`md_spi` 改初值后本 SDK 不再产负日期，但防御仍留）。
    - `Date`/`Time` 只用于领域层（shm/公开结构体、bar、解析结果与映射）；JSON DTO（`TransferRsp.time` 等）、持久化记录（`TransferSerialRecord.time`）、REST 行、DB 列保持 `int32_t` 与 `-1` 契约，不写 nlohmann 的 `Time` 序列化。
11. **`DateTime` 不设无效值。** `DateTime` 永远有效、承载运算；`DateTime(Date, Time)`、`date()`、`time()` 以分量为有效值为前置条件，Release 不判断，Debug 加 `assert`（仿 `DZTRADER_SERIES_ASSERT`）；暂不考虑 `std::optional<DateTime>`。**为什么不用无效值**：`DateTime` 是 int64 纳秒标量，任何 Time 哨兵加到某个日期上都会落成前一天/后一天的真实时刻（`Date::INVALID + Time{0}` = 0ns、`Time::INVALID` = 前一秒），整数加法没有吸收哨兵；要无判断传播只能改 bitfield 编码，牺牲范围或字节数。`DateTime` 不在 shm 载荷里、无缺失态消费者，设计成纯计算类型最干净；`DateTime{0}.date()` 会得到 `Date::INVALID`（`Date::INVALID=0` 的必然后果）、`DateTime` 范围约 1677–2262（int64 ns）写入文档。**为什么 `DateTime::INVALID = -1s` 不行**：它紧邻合法纪元，`add_seconds(1)` 就会「复活」，且拆回分量后得到的是有效日期/时间而非无效分量。
12. **平台内部一并迁移，全仓不再保留旧 `Dz*` 名。** `core_struct.h` 的 4 个 shm 帧类型改 `dztrader::LogicalPosition`/`OrderReq`/`OrderCancelReq`/`AccountStatusReq`（普通 struct + `DZ_ASSERT_SHM_LAYOUT`）；`platform` 的 9 个 JSON payload 去掉冗余 `Dz` 前缀（`RiskReject`、`TransferReq/Rsp`、`PasswordUpdateReq/Rsp`、`BankBalanceReq/Rsp`、`BatchCancelReq/Rsp`）；`ctp::RiskReject` 改名 `ctp::RiskRejectInfo`（避免与 `platform::RiskReject` 混淆）；`order_status.h` 使用 `OrderStatus`；`LastError`/`Exception`/`copy_string` 使用 `ErrorCode`（日志侧 `static_cast<int32_t>` 保持数字输出）。`DZ_STRATEGY_ID_*` 移出 SDK 公开头到 `platform/strategy_identity.h`（`dztrader::platform::STRATEGY_ID_EXTERNAL/MANUAL/SYNC`，`inline constexpr char[]`），冻结断言迁 platform 测试。`DZ_TIMER_INVALID` → `dztrader::TIMER_INVALID`（`TimerId` 保持 `uint64_t` 别名）。**为什么 `TimerId` 不能改 `Time`**：定时器 id 是 SDK 分配的不透明标识（取消、`ScheduleEvent.timer_id` 用它），同一时刻可变多个定时器、延迟定时器没有 time-of-day，且 8 字节改 4 字节会改 `ScheduleEvent` 帧布局与 `dz_schedule_*` ABI。
13. **测试、文档与版本。** `public_surface_invariants_test` 改写为冻结新符号集 / `StrategyBase` 虚函数签名 / 帧号 / 帧结构字段表；保留策略 ID 的冻结段迁到 platform 测试；`public_header_coverage_test`、`c_interop_probe`、全部测试与模板的 include 更新；`docs/frame_contracts`（92 处 `Dz*` 名）、`docs/components/*`、`docs/architecture.md`、`GLOSSARY.md`、`README.md`、`AGENTS.md`（命名约定、架构不变量第 1 条、跨平台 C API 例外）同步更新；历史 ADR 不改。`CMakeLists.txt` 的版本从 `0.1.0` 升到 `0.2.0`（SemVer 0.x 破坏性变更升 minor；`SOVERSION` 仍为 0，ADR 0038 不变）。
14. **实施形态。** 一个 ADR + 一票一 PR；提交拆两笔：**语义提交**（类型/枚举/`ErrorCode`/`Date`-`Time`/结构体断言/类型合并/头文件改名/平台内部迁移）+ **纯机械重命名提交**（`Dz*`/`DZ_*`、文档引用、冻结测试表）；只对最终形态跑门禁（`./scripts/gate.sh closing`）。**为什么分两笔**：同一分支内才能保证 main 可编译，同时让评审分清行为/类型变化与纯改名。

## Consequences

- **破坏性（有意）**：公开头/源文件 API 全面改名，外部策略需重编并改源码（`Dz*`/`DZ_*` → `dztrader::*` / `enum class` 值 / `Date`/`Time` 显式转换）；0.x 不提供兼容别名。`dz_*` 符号、shm 结构字节布局、帧号值不变；旧二进制与 0.2.0 头文件的匹配仍以 ADR 0038 的「0.x 不承诺 ABI 稳定」为准。
- **性能**：编译期断言、`enum class`、显式值类型、`!is_valid()` 均无运行时开销；tick 写路径 `Time{secs}` 与旧 `int32_t` 赋值生成同宽度存储，不加分支、不加间接层；`DateTime` 不引入判断。`Date`/`Time` 的布局断言继续作为机器证据。
- **平台内部**：约 70 个文件涉及内部 `Dz*` 结构体/JSON payload/`ErrorCode`/`OrderStatus` 改名；全部纳入本次机械提交。`DzErrorCode` 别名删除，`LastError`/`Exception` 的错误码类型变为枚举，日志保持数字输出。
- **边界与限制（写入文档）**：`Date::INVALID = 0` 使 1970-01-01 视为未提供，`Date::from_year_month_day(1970,1,1)` / `Date::from_string("19700101")` 得到 `is_valid()==false` 的值；`Date::is_valid() == days > 0` 使 1970 年前日期在本仓无效；`DateTime{0}.date()` 得到 `Date::INVALID`；`DateTime(Date,Time)` 的范围/有效性是前置条件，Debug 才检查。
- **纯 C 支持正式撤销**：README 与 ADR 0020 中「C 可直接开发 / C 层纯 C 编译支持」的表述随实现更新；Python 绑定将来在 Cython/pybind11/nanobind 等编译型扩展上做。
- **测试面**：`public_surface_invariants_test` 的冻结表、`public_header_coverage_test` 头文件清单、`c_interop_probe`、日期时间测试（隐式转换用例改显式）、`td_ctp_mapping_test` 的 -1 哨兵断言、bar 守卫统计测试均需同步；全量 `./scripts/gate.sh closing` 收尾。

## References

- [ADR 0020: 策略 SDK 交付形态与公开面](0020-strategy-sdk-dynamic-delivery-and-public-surface.md)（本 ADR 修订其决策 2、3）
- [ADR 0038: 版本策略与策略 SDK 交付物命名](0038-version-strategy-and-sdk-artifact-naming.md)（导出白名单、版本策略不变）
- [ADR 0075: C++ 基本类型 `Time`/`Date` 降到秒精度并与 C 层 `DzTime`/`DzDate` 零开销互转](0075-cpp-time-date-adopt-second-precision-and-c-interop.md)（本 ADR 修订其决策 2、3、8、10 与决策 9 的可转换性断言）
- [ADR 0010: 帧号按接收域重新分配 + 帧值单一真相源](0010-frame-number-reallocation.md)（帧号值不变）
- [ADR 0031: tick→bar 合成组件](0031-tick-bar-synthesis-component.md)（`TradingSession*` 字段语义不变，仅上提命名空间）
- `docs/agents/domain.md`（本 ADR 规则）
