# ADR 0081: openctp TTS 兼容柜台——同源双目标共存，官方直连优先

## Status

Accepted（2026-12-10，设计会话；用户逐条拍板）

部分取代 [ADR 0002](0002-migrate-to-cmake-conan.md) 决策 4（CTP 以 IMPORTED target 封装）：厂商库无 SONAME 时的链接形态由本 ADR 决策 4 修正——不用 `IMPORTED_NO_SONAME`，改为裸文件名 `-l:` + RPATH，IMPORTED target 退化为只提供 include 的 INTERFACE 目标。

## Context

要接入 openctp 的 TTS 柜台（模拟交易环境），它提供「CTPAPI 兼容接口」：程序只替换
`thosttraderapi_se` 动态库即可接入，无需改代码。目标不是替代官方直连，而是**多一个可用的
模拟环境**（SimNow 之外），用于开发调试与回归。

接入前实测了三件事，它们共同决定了本 ADR 的全部决策。

**一、库版本必须与头文件同源，不能「6.7.13 编、6.7.11 跑」。** 我们 vendored 的是官方
**6.7.13**，而 openctp 最新兼容接口是 **6.7.11**（6.7.12 / 6.7.13 包不存在）。两者 ABI 不兼容，
且**错位方式很隐蔽**：

| 接口 | 6.7.13 | TTS 6.7.11 | 关系 |
|---|---|---|---|
| `CThostFtdcTraderApi` | 140 槽 | 133 槽 | 6.7.11 是**前缀**，安全 |
| `CThostFtdcTraderSpi` | 178 槽 | 164 槽 | ❌ **非前缀** |

因为 6.7.13 在 `OnRspAuthenticate` 之后**插入**了 `OnRtnPrivateSeqNo`（配套新增
`THOST_TERT_RESUME_FROM_SEQ_NO` 按序号续传），**其后全部回调整体右移一格**。实测复现（6.7.13
头编译 + TTS 库运行）：

```
ReqUserLogin ret=0
[MISMATCH] OnRtnPrivateSeqNo called with nSeqNo=612983092   ← OnRspUserLogin 落进了别人的槽位
RESULT: logged_in=0
```

**登录回调永不返回**，会话停在 Connecting 到超时，然后无限重连——无崩溃、无报错。换成 6.7.11
头重编后同一条链路立刻正常（`OnRspUserLogin` 正确收到柜台拒绝码 1005）。反向亦成立：6.7.11
头 + 官方 6.7.13 库 → 4097（openctp 文档所述现象）。

结构体侧则基本安全：502 个共有结构体中 17 个是 6.7.13 新增（短信验证、套利套保，
本项目零使用），6 个有字段差异且 5 个是**尾部**追加（布局前缀一致），仅有 1 个
（`CThostFtdcReqUserLoginSMField.SMSCode`）位于中间——grep 确认未使用。常量与错误码
（含 `INSUFFICIENT_MONEY = 31`）两侧一致。

**二、TTS 的协议层零改动。** openctp 的 TTS 包直接复用官方 6.7.11 头文件（归一化后与官方包
**逐字节相同**，`error.xml` SHA 亦相同），只替换二进制。所以「6.7.11 头」只有一份，不存在
官方版与 openctp 版的分裂。

**三、TTS 能完整承载我们的登录与交易链。** 7x24 环境实测（账号 21825）：连接 → 登录 → 结算
确认 → 合约查询（29142 条）→ 资金（1000 万）→ 持仓 → 结算单 → 报单（`a`→`3`）→ 撤单（`5`）
→ 成交（`0` + `OnRtnTrade`）。四个订单状态全部落在我们 `STATUS_CTP2VT` 的 switch 内。
仿真环境（21050）同样通过，返回 34233 条含股票（`BSE`/`SSE`/`SZSE`）的合约——openctp 扩展了
`ProductClass` / `ExchangeID` 枚举值，我们的 `product_class_from_ctp` 对未知值回落
`DZ_PRODUCT_UNKNOWN` 并计入 unknown-enum 统计，不崩。

**四、Linux 侧的厂商库加载形态本身是错的。** 厂商 `.so` **无 SONAME**，链接器把**绝对路径**
写进 `DT_NEEDED`：

```
NEEDED:  /data/projects/dztrader/third_party/ctp/linux/thosttraderapi_se.so
RUNPATH: $ORIGIN          ← 完全不起作用
```

实测把 `install/` 整个复制到别处运行，`LD_DEBUG=libs` 显示仍从 `third_party/` 加载——
部署包旁边那份 `.so` 是死重量，换机器即起不来。这是既存缺陷，不是本次引入。

## Decision

1. **同源双目标，不做运行时换库。** `dztd_ctp`（官方 6.7.13）与 `dztd_ctp_tts`（openctp TTS
   6.7.11）由**同一套 `apps/ctp/td/` 源码**编译成两个可执行目标，各自链接不同的柜台库与头文件
   目录。SPI 虚表差异在编译期就固化进 vtable，运行期无解——「一套二进制换库」这条路被事实
   否定，`dlopen` 同样是换库思路，不采用。

2. **官方直连优先，openctp 是辅助定位。** 任何决策冲突时以 `dztd_ctp` 的安全稳定为先：
   **不因兼容 openctp 而给主路径增加分支、牺牲性能、或引入额外抽象**。openctp 侧的能力缺口
   只允许在它自己的目标内处理，不得下沉到共用代码。

3. **网关命名 `dztd_ctp_tts`，后缀取柜台名而非厂商名。** 契约《td-config》§1 规定
   `interface_type` = 去掉 `dztd_` 后**第一个 `_` 之前**的部分；要得到 `ctp`，`ctp` 后必须紧接
   下划线。因此 `dztd_openctp` / `dztd_ctp_openctp` 之外的形态都会让前端 `isCtp` 判定失败、
   整个 CTP 字段区被 `v-if` 隐藏、UI 无法建账户。后缀取 `tts` 是因为接的是 TTS 柜台；
   将来接 XTP/QDP 即 `dztd_ctp_xtp` / `dztd_ctp_qdp`，命名体系一致。厂商名放 `display_name`。

4. **Linux 私有厂商库的加载形态：裸文件名 + RPATH（非 RUNPATH）。**
   - `DT_NEEDED` 记**裸文件名**：CMake 的 `IMPORTED_NO_SONAME` 在本项目**不可用**（它翻译成
     `-l<名>`，而厂商库无 `lib` 前缀 → `cannot find -lthosttraderapi_se`），改用
     `target_link_libraries(x PRIVATE "-l:thosttraderapi_se.so")`，IMPORTED target 退化为
     **只提供 include 目录**的 INTERFACE 目标。
   - 用 **RPATH**（`-Wl,--disable-new-dtags`）而非 CMake 默认的 RUNPATH。实测：`LD_LIBRARY_PATH`
     会**覆盖 RUNPATH**、不覆盖 RPATH。运维脚本里随手设的 `LD_LIBRARY_PATH` 若能静默替换
     我们以为链接的柜台库，失败形态是「连上了但行为不对」，比连不上更难排查。
   - 覆盖面：`dzmd_ctp` / `dztd_ctp` / `dztd_ctp_tts` / `dz_live_cli` 全部。

5. **部署布局按「一进程一目录」，只让变体住子目录。** `dztd_ctp_tts` 的产物路径为
   `install/<plat>/<arch>/Release/dztd_ctp_tts/dztd_ctp_tts`，旁边放它专用的一份
   `thosttraderapi_se.so`；`dztd_ctp` / `dzmd_ctp` / `dz_live_cli` 留在部署根目录。
   非对称是刻意的：根目录布局是生产形态，不为「整齐」去动它。`exe_scanner` 扫二级子目录时
   **按 stem 去重、根目录优先**，变体名不同故不会被吞；`start_dir` 取 exe 父目录、master 用
   `process_start_dir` 显式传递，`DZTRADER_HOME` 由 master 以**绝对路径**继承——两者的 cwd
   差异不影响 home 解析。

6. **`third_party/openctp/` 独立于 `third_party/ctp/`，两者无公用部分。** 目录形如
   `openctp/tts/{linux,windows}/`（柜台层 + 平台层，与 `ctp/` 同风格），版本记在
   `VENDORED.md` 而非路径。只取交易侧 7 个文件：
   `linux/thosttraderapi_se.so`、`windows/thosttraderapi_se.{dll,lib}`、4 个头文件。
   **头文件从 openctp 包取，不从官方 6.7.11 包取**——两者内容实测等价（归一化后逐字节相同），
   但「编译单元与运行时来自同一发布物」是 ABI 配套的最强保证，不依赖「两个包恰好一致」这一
   观察。**不含行情库**：openctp 不提供行情，`dzmd_ctp` 按文档直连实盘行情前置、继续用官方库。
   纳入 vendored 机械守卫，但只做**逐文件 SHA 对账**——不做 zip 同步、不做编码规范化
   （openctp 包本身是 UTF-8 + LF），升级时人手动替换并更新记录。

7. **`DZTRADER_HOME` 拒绝相对值。** `paths::home()` 对相对值用**当前工作目录**做
   `absolute()`；子目录布局下两个网点的 cwd 不同，同一个相对值会解析到**不同 home**，
   且不报任何错（shm / db / configs 全部错位）。改为非绝对即抛异常失败启动。仓内所有调用点
   （`run-dev.sh`、`CMakePresets.json`、测试）均传绝对路径，零影响。

**为什么不用「一套头文件 + 两个库按需加载」**：SPI 虚表不是运行期可协商的契约，`dlopen` 到
同一进程内两个同名库会让两份 vtable 各自独立装入（link map 互不顶替），只在调用方拿到正确
handle 时才对——比编译期隔离脆弱得多，且把「哪个库生效」变成运行期不可见状态。

**为什么不让 `dztd_ctp_tts` 用单独的默认自动登录排程**：自动登录排程本就是可配置项，
为辅助环境在 `default_auto_login.h` 里加「按网关名选默认值」的分支，正属决策 2 禁止的
「为兼容增加主路径分支」。`dztd_ctp` 连 SimNow 7x24 时同样靠 UI 配置解决，口径一致。

**为什么不复用 `scripts/vendor_ctp.py` 管 openctp**：该脚本的 R1–R5 全绑在 CTP 发布包的
「zip 同步 + GB18030 转 UTF-8 + 18 行清单回写」上，openctp 不需要这些；参数化它会把两条
互不相干的升级流程耦合进同一个脚本。

## Consequences

- 正面：openctp 可用而不污染主路径；两个网关各自加载自己的柜台库，物理隔离，不可能串；
  Linux 部署包从此**可换路径运行**（修掉既存缺陷）。
- 负面 / 已知代价：
  - `apps/ctp/td/` 的 td 编译**多付一次**（不同头文件 → ccache 不命中）。
  - `third_party/` 多一份 ~6MB 厂商二进制（linux `.so` 5.5MB + win `.dll/.lib` ~0.6MB）。
  - 两个目标的安全基线不一致：`dztd_ctp` 跟官方升级，`dztd_ctp_tts` 锁在 6.7.11，
    且**只能在 openctp 发布 6.7.13 兼容包后**才能跟上。
  - `RPATH` 是旧 dtags，偏离 CMake 默认值；换来的是不可被 `LD_LIBRARY_PATH` 劫持。
- 已知未处理（既存问题，非本 ADR 引入）：`scripts/install-artifacts.sh` 对 install 内**所有**
  ELF 跑 `objcopy --strip-debug`，因此也在改写厂商二进制（加了 `.gnu_debuglink`，SHA 变化），
  而 `THIRD_PARTY_NOTICES.md` 写的是「不修改厂商二进制」。功能无影响（动态符号 6070 → 6070），
  但承诺与实际不符，另开票处理。
- 契约：《td-config》§1 无需改动（`dztd_ctp_tts` 派生为 `ctp`，schema 复用）；
  WebUI 的「可用交易接口」列表因 `scan_all_exes` 扫二级子目录而**自动**出现该网关，无需改前端。
- 术语：`GLOSSARY.md` 新增「柜台」「兼容接口」「接口类型」。
- 许可：openctp 未提供任何明示授权文本（官网仅 `© openctp. All rights reserved.`；GitHub 的
  BSD-3 覆盖其自有代码，不覆盖 TTS 二进制）。处置**沿用官方 CTP 的先例**（2026-10-27 决策）：
  原样随附分发，如实登记于 `THIRD_PARTY_NOTICES.md`，不美化为「已获授权」。
- 实现票：由本 ADR 的 spec 拆出的子票承担（ADR 与 GLOSSARY 先独立落地，同 #732 先例）。

## References

- [ADR 0002](0002-migrate-to-cmake-conan.md) 决策 4：CTP 以 IMPORTED target 封装（本 ADR 决策 4 修正其链接形态）
- [ADR 0038](0038-version-strategy-and-sdk-artifact-naming.md)：SONAME / 动态库交付的既有口径
- [third_party/ctp/VENDORED.md](../../third_party/ctp/VENDORED.md)：vendored 机械事实与升级纪律
- [THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md)：厂商二进制的许可登记与再分发口径

## Amend (#766)

**决策 6 括号内「openctp 包本身是 UTF-8 + LF」经 #764 实测不成立**：发布包头文件实为 **GB18030 + CRLF**（`iconv -f GB18030` 可完整解码）。#766 落地时按 Lead 拍板 A 将 8 个 vendored 头文件（两平台各 4 份）规范化为 **UTF-8（无 BOM）+ LF**——MSVC `/utf-8 /W4 /WX` 对非 UTF-8 源文件报 **C4828**，Windows Release CI 必红。二进制不变，两平台头文件副本逐字节相同；逐文件 SHA 已按新字节更新于 [third_party/openctp/tts/VENDORED.md](../../third_party/openctp/tts/VENDORED.md)。

本 Amend 不改变决策 6 的其他口径：只做逐文件 SHA 对账、不做 zip 同步（`scripts/check_openctp_vendored.py` 仍只跑 R1–R3，转码是升级者手工步骤），头文件从 openctp 包取、不含行情库——全部照旧。

## Amend (#771)

**Consequences「已知未处理」所列的 install-artifacts 既存问题已修复。** `scripts/install-artifacts.sh` 不再对 install 树内**所有** ELF 跑 `objcopy`：脚本先取 `third_party/` 下文件的 SHA-256 集合（git 工作区含已跟踪与未忽略的新文件），install 树里的 ELF 若 SHA 命中即视为厂商二进制、原样跳过（新增厂商文件入库后自动生效，无人工文件名名单）；分离调试符号后对跳过的厂商文件重新算 SHA 并与 `third_party/` 源文件比对，任何变化即非 0 退出并报出文件路径——「不修改厂商二进制」由此有机械守卫，与 `THIRD_PARTY_NOTICES.md` 的表述一致。

实测（Linux x86_64 / GCC 13 / Release，2026-12-11，改动前后各跑一次 `./scripts/install-artifacts.sh`）：install 树中 `thostmduserapi_se.so`、`thosttraderapi_se.so`、`dztd_ctp_tts/thosttraderapi_se.so` 三个厂商二进制的 SHA-256 与 `third_party/` 对应源文件逐一相同，且均无 `.gnu_debuglink` 段；自产 ELF 仍 `--strip-debug` + debuglink、符号归档照常生成，摘要计数由改动前 `split=11` 变为 `split=8 vendor_kept=3`。反向验证：去掉「跳过厂商二进制」分支后跑同一脚本，守卫以非 0 退出并逐条报出被改写的厂商文件。

本 Amend 不改变决策 1–7 与 Consequences 的其他口径。

## Amend (#772)

**决策 3 中 `isCtp` 的事实论证与实现不符，更正如下；决策本体（网关命名 `dztd_ctp_tts`、后缀取柜台名）不变。**

前端判定（`apps/webui/frontend/src/components/trading/TdAccountFormModal.vue` 的 `isCtp`）与契约《td-config》§1 同规则：去掉 `dztd_` 前缀后取**第一个 `_` 之前**的一段作 `interface_type`，仅当它等于 `ctp` 时才渲染 CTP 字段区。据此：

- `dztd_ctp_tts` → tail `ctp_tts` → `ctp`，**通过**（决策 3 选该命名正是为此）；
- `dztd_ctp_openctp` → tail `ctp_openctp` → `ctp`，**通过**；
- `dztd_openctp` → tail `openctp`（不含 `_`）→ `openctp`，**失败**——CTP 字段区被 `v-if` 隐藏、UI 无法建账户。

决策 3 原文「`dztd_openctp` / `dztd_ctp_openctp` 之外的形态都会让前端 `isCtp` 判定失败」与上述实现不符：`dztd_openctp` 实际会失败，而 `dztd_ctp_tts` 这类 `ctp_` 前缀形态实际会通过。命名体系的结论不受影响——要派生 `ctp`，`ctp` 后必须紧接下划线，后缀取柜台名（`tts`）的决策照旧。

## Amend (#782)

**Amend (#766) 末段括号内「`scripts/check_openctp_vendored.py` 仍只跑 R1–R3」就当前状态不再成立（原文保留，ADR 不可变）。** #780 给该检查器新增 **R4 文本编码**规则：8 个 vendored `.h` 必须能按 UTF-8 解码、无 BOM、无 CR（3 个厂商二进制豁免，`VENDORED.md` 自身仍由 R3 管），三类违例（非法 UTF-8 / BOM / CR），`--selftest` 现 14 cases、coverage 含 `encoding`。规则口径真相源是 `scripts/check_openctp_vendored.py` 模块 docstring 与 [third_party/openctp/tts/VENDORED.md](../../third_party/openctp/tts/VENDORED.md) 的「校验规则（R1–R4）」。

本 Amend 不改变决策 1–7 与既有 Amend 的其他口径：不做 zip 同步、不做编码转换（R4 只校验，转码仍是升级者手工步骤）。
