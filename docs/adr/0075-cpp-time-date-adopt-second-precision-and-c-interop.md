# ADR 0075: C++ 基本类型 `Time`/`Date` 降到秒精度并与 C 层 `DzTime`/`DzDate` 零开销互转

## Status

Accepted（2026-12-06，来自设计会话；用户逐条拍板 Q1–Q19，spec [#655](https://github.com/ockham001/dztrader/issues/655)；本文由 [#657](https://github.com/ockham001/dztrader/issues/657) 落地）

**不 supersede 任何既有决策**：本 ADR 只改 C++ 基本类型的存储与互转能力，[ADR 0031](0031-tick-bar-synthesis-component.md) 决策 2 的「交易日内秒」（18:00 锚点，`tsec`）是独立坐标，不受影响；[ADR 0020](0020-strategy-sdk-dynamic-delivery-and-public-surface.md) 决策 2 的「公开面三不变量」（公共头零第三方）仍然成立。

实现票（可追溯）：[#656](https://github.com/ockham001/dztrader/issues/656)（存储降秒、移除亚秒 API）、[#658](https://github.com/ockham001/dztrader/issues/658)（双向隐式互转与从严护栏）、[#659](https://github.com/ockham001/dztrader/issues/659)（格式化/解析对比基准，report-only）。

**阅读口径**：本 ADR 定的是**目标状态**，不是某一时刻的 `main`。决策 1、6、7、8 已随 #656 落地；决策 2、3、4、5、9 的互转与护栏随 #658 落地。在 #658 合并前，去 `main` 上核对时会看到 §2–§5、§9 描述的转换运算符与断言尚不存在——这是排期事实，不是文档漂移。

## Context

本仓存在两套日期时间表示，定位不同但底层语义重复：

- **C 层（shm 数据类型）**：`data_type.h` 中 `typedef int32_t DzDate`（距纪元天数）、`typedef int32_t DzTime`（距午夜秒数）、`typedef int32_t DzSubseconds`（微秒 0..999999）。纯 C 风格，只承载数据，不做计算。`DzTick` / `DzOrderReport` / `DzTradeReport` 等 shm 结构用它们做字段（`struct.h`）。
- **C++ 层（SDK 公开基本类型）**：`date_time/date.h` 的 `Date` 与 `date_time/time.h` 的 `Time`，以及通用日期时间库 `DateTime`。

两套类型目前**无法互转**，且 `Time` 与 `DzTime` **底层值不一致**：

- `Date` 存 `int32_t duration_` = 距纪元**天数** —— 与 `DzDate` 逐位一致，只缺互转。
- `Time` 存 `int32_t duration_` = 距午夜**毫秒** —— 与 `DzTime`（秒）**差 1000 倍**。

这个不一致有实际代价。`Time` 的非测试消费者只有 `DateTime` 自己（构造、`time()` 访问器、`action_day_to_trading_day(Date, Time)` 与 `trading_day_to_action_day(Date, Time)` 取 `.hour()`），业务代码零使用；但 `Time` ↔ `DzTime` 的换算无处安放，任何需要「C++ 侧算好时间、写进 shm」的路径都只能手写 `* 1000` / `/ 1000`，且没有类型保护。

用户对两个类型的定位（2026-12-06）：`DzDate`/`DzTime` 是 shm 的底层纯 C 载体，基本不参与计算；`Date`/`Time` 是 C++ 侧通用基本类型，**将来 K 线生成的时间、日期字段也用它们**（K 线以秒级精度为主）。`DateTime` 是通用日期时间库，承担高精度（纳秒）能力，不因基本类型降到秒而显得「只能到秒」。

约束（仓内既有纪律）：

- ADR 0020 定 `date_time/*` 为「C++ 可选高级封装层」，公开面三不变量之一为**头文件零第三方、C 层纯 C 可编译**。C++ 层依赖 C 层（`data_type.h` 纯 C、零第三方）不违反该不变量。
- 核心路径 30µs 目标、7×24 运行（AGENTS §二）；`Time`/`Date` 作为基本类型会被写进热路径，互转不得有运行时开销。
- ADR 0031 决策 2 的「交易日内秒」`tsec = (DzTime + 21600) % 86400` 是**独立坐标**，本 ADR 不改它。

## Decision

### 1. `Time` 存储改为「距午夜秒数」

`Time` 私有成员由 `int32_t duration_`（毫秒）改为 `int32_t secs_`（0..86399，语义同 `DzTime`）；`Date` 存储不变（距纪元天数），仅补互转。至此两者与对应 C 类型逐位一致。

### 2. 与 `DzTime`/`DzDate` 双向隐式互转

```cpp
constexpr Time(DzTime secs) noexcept;        // 隐式：shm -> C++
constexpr operator DzTime() const noexcept;  // 隐式：C++ -> shm
```

`Date` 同构（`Date(DzDate)` / `operator DzDate()`）。这是「默认赋值 / 比较 / 传参零摩擦」的唯一实现方式：唯一互转伙伴是对应 C 类型，不存在单位歧义。代价见 Consequences 残留风险。

`Time` 与 `Date` **互相不互转、不可比较**。这条**不是白给的**：`Date` 必须声明自己的 `Date`-对-`Date` 比较运算符，否则 `Time == Date` 会借道两者各自的 `operator int32_t` 落到内建 `int == int` 上而编译通过。实现须用 `static_assert` 钉住。

### 3. 混合比较恰好两个 friend 重载

双向隐式会让 `t == dz` 在内建 `int==int` 与 `Time==Time` 之间二义。定点加：

```cpp
friend constexpr bool operator==(const Time&, DzTime) noexcept;
friend constexpr std::strong_ordering operator<=>(const Time&, DzTime) noexcept;
```

两个即可覆盖全部 7 个比较运算符 × 两个方向（14 种形态，`== != < <= > >= <=>`）——反向 `dz < t` 由 `<=>` 重写规则自动反转，不需额外重载。`Date` 同构。

### 4. 裸整数算术编译期拒绝

双向隐式下 `t + 5` 会静默退化成裸 `int` 加法、绕过日内回卷——这是最危险的一类静默错误。用 concept 约束的 deleted 模板一条封掉两侧（`+ - * / % << >> & | ^`，含反向操作数）。`Date` 同构（封 `Date ± DzDate`，保留 `Date ± days/months/years`）。

### 5. duration 算术收窄到秒级及以上

`Time ± duration` 只接受 `seconds` / `minutes` / `hours`（用 `details::WholeSecondDuration` 约束 `+ - += -=` 四个运算符，四个都在约束层拒绝，不能只约束一个再在函数体里硬错）；`milliseconds` 及更细编译期拒绝——秒精度类型加半秒只能靠静默取整。需要亚秒请用 `DateTime`。

### 6. 亚秒 API 删除，格式化样式能力保留

删除 `millisec()`、`subsecond()`、`add_millisecs()`、`from_millisecs_since_midnight()`、`millisecs_to()`、`Time(h,m,s,ms)` 第 4 参、`Time::to_string` 的 `fraction` 形参与 `DEFAULT_FRACTION`；`millisecs_since_midnight()` **更名**为 `seconds_since_midnight()`（不提供旧名别名——一个概念两个名字正是收敛规则要消灭的），`time_since_midnight()` 的默认 duration 改为 `std::chrono::seconds`；`from_string` 遇小数部分改为抛 `std::invalid_argument`（不静默截断）。

**12 个格式符全部保留**（`%Y %y %m %u %d %H %M %S %F %D %R %T`）与任意字面量/分隔符组合。关键事实：`fraction` 只控制 `%S`/`%T` 后的小数位、**不控制样式**，故 `Time` 的 `%H%M%S` → `093015`、`at %H-%M-%S` → `at 09-30-15`、`Date` 的 `%Y%m%d` → `20260727` 均由格式串组合提供，降为秒后**零损失**。`Date::to_string` 无此参数不受影响；`DateTime::to_string` 的 `fraction` 参数保留（通用库仍需亚秒格式）。

### 7. `DateTime` 保持纳秒精度，`time()` 用 `floor` 截断

`DateTime` 的存储、全部精度访问器、亚秒格式化能力**完全不动**。`time()` 返回秒精度必然截断，口径定为 **`std::chrono::floor`（向负无穷）**，与既有 7 个精度访问器统一；`time()` 原用 `duration_cast` 是唯一例外。doxygen 注明亚秒被丢弃、需要时改用 `hh_mm_ss()` / `subseconds()`。

### 8. 裸 `int32_t` 构造不校验，校验收归命名工厂

shm 读出的哨兵（`parse_ctp_time` 的 `-1`）必须能在构造时不抛异常，故裸构造**不校验且 `noexcept`**；校验职责归唯一入口 `Time::from_seconds_since_midnight()`（越界抛 `std::invalid_argument`）。`Date` 由既有 `from_*` 工厂承担校验。

### 9. 零开销是编译期硬约束

两个头内加编译期断言，把「无运行时开销」从口头承诺变成机器证明：

```cpp
static_assert(sizeof(Time) == sizeof(DzTime));
static_assert(alignof(Time) == alignof(DzTime));
static_assert(std::is_trivially_copyable_v<Time> && std::is_standard_layout_v<Time>);
static_assert(std::is_convertible_v<DzTime, Time> && std::is_convertible_v<Time, DzTime>);
```

`Date` 同构。将来谁给 `Time` 加成员或虚函数会立刻编译失败，而不是在 shm 热路径上悄悄退化。

### 10. 头文件依赖：C++ 层单向依赖 C 层

`date_time/time.h`、`date_time/date.h` 新增 `#include <dztrader/data_type.h>`。方向是 C++ 层 → C 层，`data_type.h` 纯 C、零第三方，不违反 ADR 0020 的三不变量，也不构成 include 环。

### 11. 定位与边界

`Date`/`Time` = C++ 基本类型（将来 K 线的时间/日期字段用它，本 ADR 只定类型、**不改 K 线生成逻辑**）；`DzDate`/`DzTime` = shm 底层纯 C 载体；`DateTime` = 通用库、高精度（纳秒）。**不改**：`TradingTime` / `Bar::begin_sec` 的「交易日内秒」（18:00 锚点，ADR 0031 决策 2）、`DzSubseconds` 语义（微秒）、`DateTime` 精度、C ABI。

`Date`/`Time` 不在 C API 公开面，故本变更不动 C ABI。取证：`api.h` 里 `\bDzDate\b` 出现 6 次（交易日参数）、`\bDzTime\b` 出现 **0** 次（`DzTime` 仅经 `#include "data_type.h"` 间接可见），两个 C++ 类名不在其中。

## Alternatives

- **继续让 `Time` 存毫秒**：`Time` 的定位是「秒级足矣」的基本类型（K 线以秒为主），毫秒存储逼着每个跨层调用点手写 `* 1000` / `/ 1000`，且没有编译期保护；同时拖着一个完整亚秒 API 面（`millisec()` / `add_millisecs()` / 带小数位的解析与格式化），让「它到底存秒还是毫秒」在读代码时始终要停下来确认。**否决**。
- **用 `std::chrono::duration` 直接当公开类型**（如 `using Time = std::chrono::seconds`）：chrono 到整数、到 `DzTime` 的转换**双向都不隐式**（C++20 实测：`std::chrono::seconds s = 5;` 与 `int i = std::chrono::seconds{5};` 均编译失败），与「C++ 侧默认赋值、比较、传参零摩擦」的目标冲突；且 `sizeof` 由标准库实现的 rep 宽度决定，**无法保证**与 `DzTime` 一致（零开销与 ABI 兼容都失去机器保证）。`std::chrono` 仍是 `Time` 的**算术搭档**（`+/-` 接受秒级 duration），但不作为存储与 ABI 载体。**否决**。
- **互转单向隐式**（只允许 `DzTime → Time` 隐式，反向要求显式 cast）：写 shm 的路径仍要每次写 cast，「直接赋回 shm 字段」这条用户故事不成立。而单向隐式同样无法消除真值化（`if (t)` 依赖的是 `operator bool`/整型转换，与方向无关），保守不换来安全。**否决**。
- **`DateTime::time()` 用 `round`**：`12:30:45.9` 报 `12:30:46`，把尚未开始的下一秒宣称已到——对「未来时刻比较 / 超时判定」是错误语义；且 ties-to-even 让 `45.5→46` 而 `46.5→46`，不可预测。**否决**。
- **`DateTime::time()` 用 `duration_cast`（保持原状）**：对负值向零截断，`-1ns → 0` 会把哨兵抹成纪元这个合法值；虽然当前 `duration_since_midnight()` 恒非负、真实路径踩不到，但与既有 7 个访问器的 `floor` 口径不一致本身就是漂移源。**否决**。
- **逐个写具体 deleted 重载封裸整数算术**：20+ 条声明，且 `int64_t`/`uint32_t` 等实参仍会漏。**否决**，改用 concept 约束的模板。

## Consequences

### 破坏性变更

`Time` 的单参构造语义从「距午夜毫秒」变为「距午夜秒」，且失去全部亚秒成员。`Time{5415500}` 在旧语义下是 `01:30:15.500`，新语义下越界。本仓非测试代码对 `Time` 的依赖仅 `DateTime` 内部，业务代码零使用，迁移面可控（测试 `time_test.cpp` / `date_time_test.cpp` 需重写亚秒相关用例）。SDK 对外是语义破坏，需在版本说明中标注。

### 已知残留风险（无法用类型系统消灭）

1. **`std::chrono::milliseconds{t}` 静默得到错误单位**：实测 `std::chrono::milliseconds{Time{34215}}` 得到 `34215`（被当作毫秒），因 `duration` 的转换构造函数走非模板路径，delete 模板匹配不到。**无法封锁**，只能靠 code review 与命名约定（取日内时间用 `seconds_since_midnight()`）。
2. **真值化与窄化**：`if (t)`、`int i = t;`、`printf("%d", t)` 合法（双向隐式的固有代价，与「默认赋值」互斥，不额外加防护）。
3. **`Time` 与 `Date` 混用可被隐式送到需要 `int32_t` 的接口**：两者的 `operator int32_t` 会接受任何形参，类型安全只在「`Time` vs `Date` 直接互转/比较」时生效。

### 性能护栏

格式化/解析的对比基准以 **report-only** 形式进 `perf` 标签（不进默认 fast 门禁），与仓内既有 perf 基准（`libs/strategy_api` 的 `BarPerfBench` 与 5 个 `bench_*`、`libs/shm` 的 `PerfBench`、`apps/webui` 的 `bench_td_read_path`）同口径（`docs/unit-test-standard.md` 判据 4.3：单测门禁内不混入无阈值基准项）。实测参考值（`-O2`、RDTSC、10 万元素 × 50 轮中位数）：格式化 `%H%M%S` 188 vs `std::vformat` 367 cycles（1.95×）、解析 `%H%M%S` 89 vs `std::chrono::parse` 647（7.2×）。差异来源是我们只支持 12 个固定格式符、不处理 locale/`std::tm`/流状态。

### 测试与文档

- 布局/往返（`bit_cast` 双向等价、`memcmp` 与裸 `DzTime`/`DzDate` 字节一致）作为可回归的机器证据进单测。
- 「应当编译失败」的拒绝项用 `static_assert` + detection idiom 固化成普通用例，不靠「不写测试」维持——这类保证不会随重构悄悄失效。
- 前瞻性用例：把 `Time`/`Date` 塞进 mimic **`DzTick` 帧**字段布局的结构，验证与裸 C 类型互替无差异，为将来 shm 帧与 K 线字段的类型切换提供保障。（更正：原文写的「mimic `Bar`」不成立——`Bar` 的时间字段是 `begin_sec`/`last_tick_sec`，语义为交易日内秒，属决策 §11 与 ADR 0031 决策 2 的独立坐标，`Bar` 没有 `DzTime` 字段可换。此处只改这个事实性举例，决策内容不变；同 `docs/unit-test-standard.md §5.4` 的登记口径。）
- `GLOSSARY.md` 补「墙钟秒」条目，并钉死与「交易日内秒」的边界（`Time` = 墙钟秒，`begin_sec` = 交易日内秒，两者是不同坐标，不得混用）。

## References

- 被保留的独立坐标：[ADR 0031](0031-tick-bar-synthesis-component.md) 决策 2（交易日内秒，18:00 锚点）
- 公开面三不变量（本 ADR 不违反）：[ADR 0020](0020-strategy-sdk-dynamic-delivery-and-public-surface.md) 决策 2
- 实现票：[#656](https://github.com/ockham001/dztrader/issues/656)、[#658](https://github.com/ockham001/dztrader/issues/658)、[#659](https://github.com/ockham001/dztrader/issues/659)
- 代码：`libs/strategy_api/include/dztrader/date_time/time.h`、`libs/strategy_api/include/dztrader/date_time/date.h`、`libs/strategy_api/include/dztrader/date_time/date_time.h`、`libs/strategy_api/include/dztrader/data_type.h`

**「实测」的取证口径**：本 ADR 引用的实测值取自在 #656 分支（`afff2c01` 及其前置提交）上、由 [#655](https://github.com/ockham001/dztrader/issues/655) 会话原型得到的编译期与 RDTSC 观察；它们不是 CI 门禁项，故不随 main 自动复核。格式化/解析的对比数值由 [#659](https://github.com/ockham001/dztrader/issues/659) 落成可重跑的 `perf` 基准后即为可复核证据；编译期保证（§9 的 `static_assert` 与「应当编译失败」项）随实现进入源码后由编译器与单测持续复核，这是比文字记录更强的约束。若后续票改动了文中点名的符号（如 `details::WholeSecondDuration`、`from_seconds_since_midnight`），以代码为准并在此处补注，不改决策内容。

**落地补注（#658）**：决策 4 对 `Date` 只写了「封 `Date ± DzDate`」，实现按「同构 = 同一组算子」把 `+ - * / % << >> & | ^` 与一元 `- + ~` 一并封死（与 `Time` 同一份 concept 约束模板）。理由是只封 `±` 会留下 `d * 2`、`d & 7` 这类同型静默退化，与本决策的意图（`静默退化成裸 int 是最危险的一类 bug`）相悖；决策内容不变，仅记录实际覆盖面。
