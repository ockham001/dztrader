# dztrader

[![CI](https://github.com/ockham001/dztrader/actions/workflows/ci.yml/badge.svg)](https://github.com/ockham001/dztrader/actions/workflows/ci.yml)

> 高性能量化交易系统，微秒级延迟，7×24 稳定运行，多进程架构 + 共享内存 IPC

> [!NOTE]
> 项目处于积极开发中（pre-1.0），API 与配置格式可能变化。欢迎 Star/Issue，但暂不建议生产使用。

## 特性

- **微秒级延迟**：行情到策略目标延迟 < 30μs
- **多进程架构**：一策略一进程，崩溃隔离
- **共享内存 IPC**：零拷贝进程间通信
- **多接口架构**：已实现 CTP（行情 + 交易）；XTP 等 20+ 券商 API 为规划项
- **策略接口（`dz_*` C ABI + C++20 类型层）**：`dz_*` 函数（`DZ_API` 导出，导出白名单仅 `dz_*`）保持函数名/导出符号/调用约定不变；公开类型层只由 C++20 编译器消费（`dztrader` 命名空间、`enum class`、`Date`/`Time`，头文件 `types.h` / `structs.h` / `error_code.h` / `api.h` / `version.h`；纯 C 编译支持已撤销，ADR 0101）；C++ 提供 header-only 引擎（`run_strategy`/`StrategyBase`，见 `dztrader/strategy_engine.h`）；策略模板/脚手架后续按需补充
- **Python 绑定**：pybind11，规划中（尚未实现）
- **7×24 运行**：健壮的进程管理、崩溃恢复、过期数据保护
- **资源监控**：内部进程 `dzsysmon` 采集本机资源指标并经事件通道推送 WebUI；WebUI 资源监控页与顶栏 CPU / 内存 / 时钟偏差三枚图标徽章已接实时快照（已实现：通栏主机条（主机 / 系统 / 内核 / 已运行 + 右端「更新于」；停推改为「快照已停 N 秒」；CPU 型号与逻辑核数归 CPU 块）、CPU 块（#435：标题右侧 CPU 型号；总占用 / 负载 / 频率（全部有读数核的平均，数值与单位分两段、≥1000 MHz 用 GHz，Linux 可用时）/ 温度四数字，字号与间距对齐主机面板；固定 0–100% 的单序列使用率曲线（绘图区底色与卡片分层、网格线弱化）；每核使用率条形常驻（54px 高、3px 间距、最小格宽 40px）、按容器宽度自适应折行、逐核读数与频率在悬停/读屏文案里、按 70% / 90% 分档着色（不再标记「饱和」核）；温度值带归属（芯片 · 通道），逐传感器读数在悬停 / 读屏文案里；上下文切换 / 中断速率仅历史视图可查）、内存块（#445：通栏卡片——四数字（已用率 / 可用 / 缓存 / 交换，交换在 Windows 上叫「页面文件」）、15 分钟内存使用率曲线（固定 0–100%、面积填充、90% 告警阈值虚线；数据来自既有历史）、四段组成带 + 图例（逐段带百分比与字节）、告警阈值 / 距阈值小字、交换使用率细条；可用 / 空闲 / 阈值 / 余量等细节在悬停 / 读屏文案里；缓存 / 缓冲不可得时组成带退化为两段并注记；内存 / 交换历史仍可点数值跳转）、存储块（#450：四数字（卷 / 总容量 / 可用 / 空间不足）、按卷的容量条（`可用 X / 共 Y` + `可用%`，可用比例低于契约 `thresholds.volume_free_pct` 的卷标「空间不足」；读法对齐资源管理器）、磁盘 I/O 子区（每盘读/写速率、忙碌条、延迟、队列，只有当前值、无历史曲线）、共享内存（应用数据）一行（大小 / 页文件数 / 最旧文件年龄 + 既有 sparkline）、无容量 / 不可读挂载折叠一行）、网络块（#450：每网卡一行——接收 / 发送速率、累计收发字节、错误 / 丢弃；per-sec 为 null 写「不可用」、>0 才上 warn 色；保留 admin「显示全部网卡」开关；维度指标没有历史曲线）、时钟块（#450：四数字（偏差 / 误差界 / 来源 / 同步服务）+ 每台服务器表（采用台标「采用」、失败台标原因）+ 同步服务一行；自测 NTP 偏差与误差界、同步服务检测，偏差按配置阈值着色、误差界越界另给「测量质量」提示，admin 可「立即查询」触发一轮探测；未探测 / 全部失败 / 配置关闭三种空态各有明确文案，时钟无历史曲线（ADR 0047：只保留最近一轮）；顶栏资源区另有第三枚**时钟偏差图标徽章**（#452 / ADR 0054：`clock_time` 简单时钟图标 + 紧凑带符号整数毫秒 `+23ms`，无文字标签；偏差正常时数值绿色、超阈值只让数值变黄 / 变红，快照未到 / 尚未探测 / 全部失败显示 `—`，配置关闭整枚不渲染；精确偏差 / 误差界 / 来源 / stratum / 上次探测在悬停提示里，读屏名含「正常 / 偏大 / 过大」档位词））；数值单位与精度统一（字节用 B/KiB/MiB/GiB/TiB，百分比/负载/延迟/温度/计数各有固定小数位，时钟偏差与误差界用带符号 1 位毫秒；顶栏 CPU / 内存徽章刻意用整数百分比、时钟偏差徽章用整数毫秒以适配常驻窄条，见组件文档）；存储块底部的共享内存（应用数据）一行旁有内联趋势小图（唯一带 sparkline 的标量）；CPU 使用率与内存使用率各是块内的固定 0–100% 宽图（#435 / #445，面积填充 + 网格线；内存图另有 90% 告警阈值虚线）；交换只有数字格 + 细条、无趋势（历史库 REST 补齐最近 15 分钟 + 实时快照推进，末点即当前值；实际覆盖不足 15 分钟时按实际覆盖标注，补拉降级保留上一轮并标未刷新；历史不可用时静默不显示；负载只保留数字与 5 / 15 分小字，无迷你趋势），点击数值或趋势图直接进入该指标的历史视图；温度逐传感器读数在 CPU 块内通过悬停 / 读屏文案可达（#435 验收收敛，无折叠按钮），顶栏资源区**只保留 CPU → 内存 → 时钟偏差三枚「图标 + 数值」常驻徽章**（任何宽度都可见、无文字标签、无卷徽章、无独立 `NTP` 文字徽章、无日期时间 / 墙钟、无按宽度自适应折叠、无 `<lg` 单状态图标；#452 / ADR 0054；MD / TD / STG 服务徽章仍常驻）、卷按固定顺序排列的规则仍适用于监控页存储块（挂载深度升序，系统盘恒在最前，不随使用率换位；ADR 0048 §2）；监控页实时视图为「页头 + 通栏主机条 + 单列通栏网格」，五块按 CPU → 内存 → 存储 → 网络 → 时钟排列，块与块不并排（高度随条目数变化的块并排会留空洞）；旧「指标台账」（#363）已随三块落地整体删除，页面不再有台账；卡片只留色调差（`border-color: transparent`，不改全局 `ds-card`）；三块行内 ≥1280 全列；1024–1279 收次要列（盘延迟 / 队列、网卡累计、时钟 RTT / stratum 进行 title）；<1024 行内次要列收成第二行；<768 每卷 / 每盘 / 每网卡堆叠（名称 + 主数值第一行、条 + 次要第二行）；历史曲线可查（实时 / 历史视图切换，标量指标的时间范围与粒度选择、min / max 包络、缺口与时钟跳变标记；每核 / 每卷 / 每盘 / 每网卡等维度历史经 REST 端点可查，UI 选择器随后续票）；阈值越限（内存 / 交换 / 全部卷剩余空间 / CPU 饱和）只写日志并按间隔重记、不弹窗（进入 `warning`、重记与恢复 `info`），UI 上以使用率色标表达（监控页内存 / 交换与顶栏徽章共用同一组 70% / 90% 阈值；卷容量条 normal 成功绿、按 70% / 90% 展示分档变橙 / 红（与 `useResourceLevel` 的资源分档同源）；「空间不足」chip 按契约 `volume_free_pct` 判，两套数字不互相推导），时钟偏差的 error 档是唯一弹窗例外（ADR 0047）；运行期配置可就地修改（监控页「配置」区展示当前生效配置，admin 可改采样 / 记录 / 推送间隔、阈值与日志重记间隔、指标大类开关、历史开关与保留、磁盘设备范围、虚拟网卡开关、时钟探测服务器与阈值等，不重启进程）
- **跨平台**：Windows（MSVC 2022）和 Linux（GCC 13）
- **前端**：WebUI 已实现（Vue3 + dzweb）；Qt 为规划项
- **C++20**：Concepts、Ranges、Format

## 界面预览

| 登录 | 仪表盘 | 日志 |
|---|---|---|
| ![登录](docs/images/screenshot-login.png) | ![仪表盘](docs/images/screenshot-dashboard.png) | ![日志](docs/images/screenshot-logs.png) |

> 仪表盘截图为早期原型（含当时尚未接入真实链路的演示面板与演示标签）。当前「行情」「持仓」「资金」「委托」「消息」「策略」面板均已接入真实链路，页面不再有「演示数据」横幅或「演示」标签（委托 #523、持仓 #249、资金 #250、消息 ADR 0060、策略 #1007）。

## 前置条件

| 依赖 | 版本 | 用途 |
| ------- | ------------------- | ----------- |
| CMake | 3.28+ | 构建系统 |
| Conan | 2.x | 包管理器 |
| Ninja | 任意 | 构建生成器（Windows + Linux 统一） |
| Visual Studio | 2022 | Windows MSVC 编译器（需 C++ 桌面开发工作负载，含 vcvarsall） |
| GCC | 13（需 `/usr/bin/gcc-13`） | Linux 编译器。`profiles/linux-gcc` 用 `tools.build:compiler_executables` 把编译器钉死在该路径，以保证 conan 源码包的 `package_id` 与 CI 的 gcc-13 预编译包一致 —— 换成别的版本会混链 |
| Python | 3.9+ | pybind11 绑定（规划中，当前构建不需要） |
| Node.js | 18+ | 前端构建（仅开发期，运行时不需要） |

## 快速开始（4 命令工作流）

**唯一入口**，覆盖编译、调试、停止、清理。日常迭代只需要这几个命令。
**只有一个构建档：Release**（构建/运行/部署同一份二进制）。

```bash
# Windows (PowerShell)
.\scripts\setup.ps1                    # 1. 装依赖 + configure（首次/改依赖时跑）
.\scripts\build.ps1                    # 2. 构建（C++ + 前端 + dist 复制，一次搞定）
.\scripts\run-dev.ps1                  # 3. build + install + 启动 master + 子进程
.\scripts\run-dev.ps1 -Stop            # 4. 停止（只停目标 DZTRADER_HOME 的 dev 栈；-All 全局）
.\scripts\clean.ps1                    # （可选）清理 build/ + install/，保留 conan cache

# Linux (Bash)
./scripts/setup.sh                     # 1. 装依赖 + configure
./scripts/build.sh                     # 2. 构建
./scripts/run-dev.sh                   # 3. build + install + 启动 master + 子进程
./scripts/run-dev.sh --stop            # 4. 停止（只停目标 DZTRADER_HOME 的 dev 栈；--all 全局）
./scripts/clean.sh                     # （可选）清理
# 浏览器访问 http://localhost:8080
```

### build / install / run 三层

| 目录 | 角色 |
|---|---|
| `build/<plat>/<arch>/Release/` | 中间产物。**不要直接运行**，会被下次构建重链 |
| `install/<plat>/<arch>/Release/` | **唯一产物源**。运行、部署、打包都从这里取（约 66MB） |
| `install/<plat>/<arch>/Release/BUILD_INFO` | 构建身份：`commit` / `dirty` / `built_at` / `version` / `config`（#515） |
| `install/<plat>/<arch>/Release-debug-symbols/` | 调试符号（约 345MB），不进部署包，崩溃分析用 |

`run-dev` 会自动 `build` → `install` → 从 `install/` 启动。

`BUILD_INFO` 让「`install/` 里是哪一版」可验证：`run-dev` 启动前拿它和当前 HEAD 比对，
不一致（或缺失）时打 warning 并给出重建命令，**不阻断启动**。

```bash
# 手工核对（也可用 --no-build 启动时看 run-dev 打印的那一行）
python3 scripts/check_build_info.py check --info install/linux/x86_64/Release/BUILD_INFO
cat install/linux/x86_64/Release/BUILD_INFO
```

### 切换构建档

无参数即 Release。其他档**显式指定**（不存在「记住上次选择」的粘性文件）：

- `.\scripts\setup.ps1 -Config Debug` / `./scripts/setup.sh debug` — Debug，**仅本地**，不进门禁、禁止部署。
  注意：切到 Debug 会触发 14 个依赖源码编译（ConanCenter 只有 Release 二进制）。
- `cmake --preset linux-asan` — ASan + UBSan，只从 build 树运行，永不 install。

### 并发安全

`build` / `test` 脚本自带构建锁（同一 worktree 串行），人类与 AI 同时操作不会交错写同一棵
Ninja 树。`test` 与 `build` 共用同一把锁。并行跑多个服务栈时用 `DZTRADER_HOME` 隔离：

```bash
DZTRADER_HOME="$PWD/.cache/home-b" ./scripts/run-dev.sh
```

### 调试符号

Release 带 `-g`（不改变代码生成、不影响性能基线）。部署包经过 strip 分离符号，
崩溃时用符号归档解析：

```bash
addr2line -e install/linux/x86_64/Release-debug-symbols/dztraderd.debug -f -C 0x<addr>
```

Windows 侧的 `.pdb` 不进部署包，由 tag 流水线单独归档。

### 命令详解

**setup** — `.\scripts\setup.ps1 [-Config Release|Debug] [-SkipConfigure]`
- 跑 conan install（装/编译依赖）+ cmake configure（生成 build.ninja）
- 首次/改 conanfile.py/改 CMakeLists.txt 配置层时跑
- 会校验 ccache launcher 确实写进了 CMakeCache（否则报错，避免静默裸编）
- Debug 时打印黄色警告

**build** — `.\scripts\build.ps1 [-Config Release|Debug] [-Target <name>]`
- config 默认 Release；要其他档显式 `-Config`
- 构建 C++ + 前端（vite build）+ 复制 dist 到 `build/.../web/`
- 改任何代码（前端或后端）后跑这个，**禁止** `npm run build`
- `-Target dzmd_ctp` 只构建指定 target

**run-dev** — `.\scripts\run-dev.ps1 [-Stop [-All]] [-NoBuild] [-Config Release|Debug]`
- 默认含 build（先增量 build 再启动）
- 自动把 `DZTRADER_HOME` 设为 `<仓库根>/.dztrader_dev` 的绝对路径（避免污染生产配置）
- 启动 master（读 `$DZTRADER_HOME/configs/dztraderd.json`，缺失时自动生成默认配置；按其中 md/td/internal 段自动拉起 dzweb + 网关 + 内部进程等子进程）
- `-Stop`：只停 `DZTRADER_HOME` 等于目标 home 的 dev 栈（Windows 以 CIM
  `Win32_Process.CommandLine` 里 master 的显式配置路径 `<目标 home>\configs\dztraderd.json`
  证明归属）；`.cache\verify_run` 隔离栈与其它 worktree 不动，无法证明归属的进程只提示不杀；
  随后以目标 home 运行 `dztraderd --cleanup-orphans`（只操作目标 home 的 `children.db`）
- `-All`：仅与 `-Stop` 同用；**警告**：旧全局按名强杀所有 `dztraderd` 的逃生口（不分
  home/路径，会停隔离栈与其它 worktree，慎用）
- `-NoBuild`：跳过 build/install 直接启动（快，但可能跑旧代码）
- 启动前预检按 home 归类：只停目标 home 的 master；检测到他栈或无法证明归属的 master
  只提示、不停，继续 build（install 不能在运行中替换文件）
- 启动前比对 `install/.../BUILD_INFO` 与当前 HEAD，不一致时打 warning（含两侧 commit 与
  构建时间），**不阻断启动**；这一行也是「启动栈含新二进制」的取证（#515）
- Debug 时打印 `=== DEBUG BUILD - 仅本地调试，禁止部署生产 ===`

**clean** — `.\scripts\clean.ps1 [-IncludeNodeModules]`
- 删 `build/` + `install/` + `apps/webui/frontend/dist/` + `.dztrader_dev/` + `compile_commands.json`
- 保留 `~/.conan2/`（conan cache，下次 setup 不重编依赖，省 20 分钟）
- `-IncludeNodeModules`：连 `frontend/node_modules/` 一起删

### 调试 Debug 流程

```bash
.\scripts\setup.ps1 -Config Debug      # 配置 Debug（会触发 14 个依赖源码编译）
.\scripts\run-dev.ps1 -Config Debug    # build + install + 启动 Debug
# 改代码...
.\scripts\run-dev.ps1 -Config Debug    # 再跑一次
.\scripts\run-dev.ps1 -Stop -Config Debug   # 停止

# 切回 Release（无参数即 Release）
.\scripts\setup.ps1
.\scripts\run-dev.ps1
```

Debug 的定位是「仅本地、按需」：不进门禁、不进 CI、可能随时间腐烂
（7 处 `#ifndef NDEBUG` 分支在 Release-only 下不参与编译）。
需要运行时检查时优先用 `linux-asan` / `win-asan` preset。

### 防止 Debug 部署到生产

结构上已经很难发生：

1. **只有一个日常档**：无参数即 Release，不存在「忘了切回来」的状态
2. **路径分离**：Debug 产物在 `install/.../Debug/`，Release 在 `install/.../Release/`
3. **Debug 警告**：`run-dev` 启动 Debug 时打印黄色 `=== DEBUG BUILD ===`

**部署到生产**：永远从 `install/<plat>/<arch>/Release/` 取（该目录是唯一产物源）。

## 策略示例（stg_demo）

`stg_demo`（`strategies/demo/`）是**常驻示例策略**：由 master 按策略生命周期托管启动（绑定行情源就绪后拉起），启动输出中文就绪横幅；全部交互经 `UI_INPUT` 文本命令驱动，结果以 `OUTPUT_UI` 中文自然句文本行返回（`help` 为命令行风格的帮助列表）。不解析命令行参数、不做终端交互；回报/成交/持仓/资金/账户状态异步转成中文文本行。

| 命令 | 说明 |
|---|---|
| `help` / `info` | 命令列表 / 策略身份、行情源、SDK 版本与策略目录 |
| `md add <合约...>` / `md del <合约...>` | 增量订阅 / 退订（退订同时清空该合约 tick 缓存） |
| `md list` / `md dump [n]` | 当前订阅集合 / 最近 tick（每合约缓存上限 100 条、每合约时间正序，`n` 限制每合约条数） |
| `order <账户> <合约> <价格> <手数> [买\|卖]` | 下限价开仓单并输出委托号；方向接受「买」「卖」，省略默认「买」，兼容 `long` / `short` 别名；回报以 `委托回报：` 行回显（空账户为拒单） |
| `cancel <账户> <订单ID>` / `account [账户]` | 发送撤单请求 / 查询账户登录状态 |
| `quit` | 策略自主退出（exit 0），`on_stop` 输出 `策略已停止：` 收尾行 |

输出示例：

```
委托回报：账户 CTP001 合约 IF2606 卖出限价 100.500，0/2 手已拒单（委托号 12）
成交回报：账户 CTP001 合约 IF2606 卖出开仓 1 手，成交价 100.500（成交号 T0001，委托号 12）
账户 CTP001 资金：权益 12,345.00，可用 12,245.00，冻结 0.00，保证金 100.00，手续费 0.00
```

错误与其它异步推送同为中文自然句。

运行前提：master（`dztraderd`）已启动且 `DZTRADER_HOME` 一致；在 `dztraderd.json` 的 `strategy` 段注册（策略 ID 与 `kind` 由入口 `exe` 文件名派生，不写 `name`/`kind`；`md_source` 必填、无 `args`）：

```json
{"exe": "<绝对路径>/stg_demo", "md_source": "dzmd_ctp"}
```

示例策略本体（`stg_demo.cpp` + `stg_demo_strategy.*`）只 include 策略 SDK 公开头文件、链接**自包含动态库** `dztrader`（Linux `libdztrader.so` / Windows `dztrader.dll`；带 SONAME 版本化，见 ADR 0038），不定义静态链接宏 `DZ_API_COMPILE_STATIC`、不接触任何第三方库，也不依赖网关/WebUI 内部库；运行时动态库与策略可执行位于同一目录（Linux `$ORIGIN` rpath，Windows 加载器搜索 exe 所在目录）。UI 输入/输出的端到端验证见 `strategies/demo/tests/stg_demo_test.cpp`（帧边界进程内测试，测试侧额外链接内部库作探针）与冒烟测试。

策略初始化失败（`dz_init` 失败）时还没有 UI 会话，`on_error` 无法写 `OUTPUT_UI`；该分支的诊断写 stderr（`std::cerr`，由 master 捕获转发进日志），进程以非零码退出。

## 安装与部署

### 本机安装

```bash
# Windows
cmake --install build/windows/x86_64/Release

# Linux（推荐：自动分离调试符号，部署包 ~66MB 而非 ~400MB）
./scripts/install-artifacts.sh
```

安装到 `install/<plat>/<arch>/Release/`，与 build 同结构但无中间产物、不含测试。
Linux 下 `install-artifacts.sh` 额外把调试符号抽到
`install/<plat>/<arch>/Release-debug-symbols/`（不进部署包）。

> **部署物含第三方柜台动态库**：`thostmduserapi_se` / `thosttraderapi_se`（Windows 的 `.dll`、
> Linux 的 `.so`）随 `dzmd_ctp` / `dztd_ctp` 安装在部署根目录；`dztd_ctp_tts`（openctp TTS
> 兼容柜台）按「一进程一目录」住子目录 `install/<plat>/<arch>/Release/dztd_ctp_tts/`，其专用的
> 一份 `thosttraderapi_se` 与该 exe 同目录（见 [ADR 0081](docs/adr/0081-openctp-tts-compat-gateway.md)
> 决策 5）。`.lib` 仅编译期链接用，不入部署物。CTP 官方库由上海期货信息技术有限公司提供、
> 不属于本项目；归属、许可与再分发条件见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) 的
> CTP 一节。

### 部署到其他电脑（Windows）

复制 `install/windows/x86_64/Release/` 整个目录到目标 Windows x64 机即可运行。
**不需要 npm/Node.js**，不需要 vcredist，不需要 nginx/apache：
- 静态 CRT（MT）→ 无运行时依赖
- boost/drogon/spdlog/sqlite 等静态链接进 exe
- dzweb.exe 自带 HTTP 服务器（drogon），托管 web/ 静态文件

目标机需要：
- Windows 10+ x64
- 数据目录（DZTRADER_HOME 或默认 ~/.dztrader/），内含 configs/

### 部署到其他电脑（Linux）

复制 `install/linux/x86_64/Release/` 整个目录到目标 Linux x64 机。
glibc 版本需 ≥ 构建机（或同等）。

**符号文件不进部署包**：崩溃时用 `Release-debug-symbols/` 里的同名 `.debug`
解析（`addr2line -e <symbols>/dztraderd.debug -f -C 0x<addr>`）。

### 管理面暴露面（默认监听 `0.0.0.0`，无 TLS）

`dzweb` 的默认配置是 `server.listen = "0.0.0.0"`、`server.port = 8080`（`$DZTRADER_HOME/configs/webui.json`）：
**启动即对全部网卡开放**，这是有意为之的局域网用法（多机盯盘）。相应地要知道：

- **无 TLS**：只有 `addListener`，没有证书配置；口令、访问令牌、刷新令牌、全部 REST/WS 流量都是明文
- **访问令牌与刷新令牌存浏览器 `localStorage`**（XSS 可读；双令牌与前端静默刷新已落地，#1181 / #1182，ADR 0094，见 [docs/components/dzweb.md](docs/components/dzweb.md) 的「登录态续期与刷新令牌」节）；默认管理员口令是 `88888888`，首次登录会
  **强制改密**（口令最小长度 12；改密 / 禁用 / 降权 / 登出后既有访问令牌、WS 会话与刷新令牌立即失效）
- **非回环监听时启动日志会打一条 WARN**，说明管理面暴露在网络上；它只是提醒，不改变监听
  行为、退出码与 `/health`。该行受 `log.level` 约束（设为 `error` 时不打）；日志原文与判定
  规则见 [docs/components/dzweb.md](docs/components/dzweb.md) 的「监听与暴露面」节
- 缓解措施按场景选：仅本机使用 → `listen` 改 `"127.0.0.1"`；跨机使用 → 内网隔离 +
  强口令（口令强度、会话吊销与强制改密的完整口径见
  [docs/components/dzweb.md](docs/components/dzweb.md) 的「口令与会话」节）+ 前置反向代理做
  TLS。`listen` 只能在配置文件里改，重启生效（运行期不可热改）

> ⚠️ `listen` 只接受 **IP 字面量**（drogon 的限制）：写 `localhost` 之类的主机名会让
> `dzweb` 启动即 FATAL 退出（`Failed to parse IP address`），不是"静默不生效"。

### 版本号

版本遵循 [SemVer 2.0.0](https://semver.org/)：`MAJOR.MINOR.PATCH`，预发布加后缀（`0.2.0-rc1`）。

- **`0.x` 阶段不承诺 ABI 稳定性**（含策略 SDK 的 C ABI）；兼容承诺从 `1.0.0` 起
- 单一真相源：根 `CMakeLists.txt` 的 `project(VERSION)`；`conanfile.py` 从中读取
- 预发布标识由发布流水线从 tag 注入（`DZ_PRERELEASE`），本地构建恒为正式串
- 策略 SDK 的 SONAME 为 `libdztrader.so.<MAJOR>`，ABI 破坏时文件名变化、加载器可拦截
- 编译期常量：`dztrader::VERSION_MAJOR` / `VERSION_MINOR` / `VERSION_PATCH` / `VERSION_PRERELEASE` / `VERSION_STRING`（`dztrader/version.h`，CMake 从 `version.h.in` 生成）
- 运行时查询：`dz_version_string()` 返回完整 SemVer；数值比较用 `dz_version_major/minor/patch`

决策记录见 [ADR 0038](docs/adr/0038-version-strategy-and-sdk-artifact-naming.md)。

**注意**：td 网关（dztd_ctp 等）与策略 SDK 必须同版本**整包**升级并重启 master——混布旧/新版本时 `payload_size_matches` 防御会静默丢弃 TD 数据帧（见 `docs/frame_contracts/td-data-sync.md`）。

## 常见问题

### npm not found / 前端未构建

前端构建需要 Node.js 18+。装好 Node 后重跑 `.\scripts\build.ps1`。
若 cmake configure 时报 "npm not found - frontend will not be built"，说明 npm 不在 PATH。

### 访问 5173 没反应 / 端口对不上

- **8080**：dzweb.exe 监听，生产/集成模式，永远访问这里
- **5173**：vite dev server 监听，仅 dev 模式（`cd apps/webui/frontend && npm run dev`）启用 HMR 热重载
- 用户验证 UI **永远访问 http://localhost:8080**

### 8080 端口被占用

检查 dzweb 进程：
- Windows: `Get-Process dzweb`
- Linux: `pgrep dzweb`

杀掉后重新 `run-dev.ps1`。若仍被占用，检查其他占用 8080 的程序。

### 改了前端但浏览器看不到变化

确认用的是 `build.ps1`（或 `build.sh`），**不是** `npm run build`。
直接 `npm run build` 的产物只在 `frontend/dist/`，dzweb 加载的是 `build/.../web/`
（再经 `install` 到 `install/.../web/`）。

### 构建时报 "waiting for build lock"

同一 worktree 里已有 build/test 或前端五件套（`gate frontend`、`preflight` 前端阶段）在跑
（可能是 AI 的会话）。等它结束即可 ——
这是特性不是故障：两个 ninja 写同一棵构建树会产出不可信的结果。
不同 worktree 各有各的锁，互不影响。

### DZTRADER_HOME 是什么

数据目录（配置、共享内存、日志）。**该变量的值必须是绝对路径**——相对值会在启动时被拒绝
（多进程布局下同一个相对值会按各自 cwd 解析到不同目录，故不猜基准目录）。
- `run-dev` 脚本默认指向项目内 `.dztrader_dev` 的绝对路径（调试用，避免污染生产）
- **已设置则尊重调用方**：`DZTRADER_HOME="$PWD/.cache/home-b" ./scripts/run-dev.sh`
  可并行跑第二个栈
- 停栈作用域：`run-dev.sh --stop` / `run-dev.ps1 -Stop` 默认只停 `DZTRADER_HOME` 等于目标 home
  的 dev 栈；隔离验证栈（`.cache/verify_home`）与其它 worktree 的栈不受影响；确需全局按名停栈用
  `--stop --all` / `-Stop -All`（会停所有同名 dev 栈，慎用）
- 未设置且不经过脚本时默认 `~/.dztrader/`
- 部署到其他电脑时，目标机需要设置此环境变量（绝对路径）或用默认路径

## 贡献

欢迎贡献代码。请阅读 [CONTRIBUTING.md](CONTRIBUTING.md) 了解贡献指南。

## 文档地图

| 入口 | 内容 |
|---|---|
| [docs/README.md](docs/README.md) | **文档总入口**：活跃真相源 / 架构参考分层、冲突裁决规则 |
| [docs/frame_contracts/](docs/frame_contracts/README.md) | 帧协议与 frontend↔dzweb 协议的唯一语义真相源（先读 [general.md](docs/frame_contracts/general.md) 总则） |
| [docs/architecture.md](docs/architecture.md) | 进程模型、依赖方向、IPC 通道、策略接口约束（蓝图级，细节以代码与契约为准） |
| [docs/components/](docs/components/) | 组件级设计（线程模型、通道、会话），按组件一档 |
| [docs/adr/](docs/adr/) | 架构决策记录，按编号追溯 |
| [docs/development-checklist.md](docs/development-checklist.md) | 新功能开发门禁清单（前端 / 后台 / 提交前 / 策略 SDK 四段） |
| [GLOSSARY.md](GLOSSARY.md) | 领域术语表 |

## 许可证

MIT License。详见 [LICENSE](LICENSE)。

## 免责声明

本软件仅供教育和研究目的。交易涉及重大财务风险。作者不对任何交易损失负责。使用风险自负。
