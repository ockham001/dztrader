# 第三方归属声明

本文件记录本项目分发物中第三方组件 / 参考实现的归属与许可声明。本项目自身代码以 [MIT License](LICENSE) 发布（Copyright (c) 2026 ockham）。

> 说明：[ADR 0024](docs/adr/0024-sysmon-psutil-as-reference-only.md) 中提到的 `NOTICE` 即本文件；落地文件名以本文件与[《帧契约：系统监控》](docs/frame_contracts/sysmon.md)为准。

## psutil（BSD-3-Clause）

| 项 | 内容 |
|---|---|
| 项目 | psutil —— 跨平台系统与进程信息库（Python / C） |
| 上游 | https://github.com/giampaolo/psutil |
| 许可 | BSD-3-Clause |
| 在本项目中的角色 | **规格与算法参考**，不是依赖，也不随本项目分发 |

### 借鉴内容

`dzsysmon` 的采集实现以 psutil 为参考来确定「该调哪个 OS API、必须处理哪些边界」，再用本项目 C++20 代码自行实现（[ADR 0024](docs/adr/0024-sysmon-psutil-as-reference-only.md)）：

- OS API 选择：Windows 的 `GetSystemTimes`、`NtQuerySystemInformation`、`GetPerformanceInfo`、`IOCTL_DISK_PERFORMANCE`、`GetIfEntry2`；Linux 的 `/proc/{stat,meminfo,vmstat,diskstats,net/dev,cpuinfo}` 等。
- 边界处理语义：32 位计数器回绕、`/proc` 字段在老内核缺失、`/proc/diskstats` 的历史行格式、Linux 内存「可用」口径（`MemAvailable`）及其失真情形、Windows 磁盘计数器需使能。
- 测试不变量：百分比落在合法区间、累计计数器单调不减、每核序列数等于逻辑核数、各核时间和与总量一致（防重复计数）、内存三量关系自洽。

采集实现文件在文件头注明「规格与算法参考 psutil（BSD-3）」，并指向本声明；本项目未翻译其代码，因此不逐函数标注对应关系。

### 不包含 psutil 代码

- **不翻译** psutil 的 C 代码，**不嵌入** CPython 运行时，**不引入** psutil 作为构建、链接或运行时依赖。
- 参考版本：发布版 `7.2.2` 与本地 `8.0.0` 开发快照（见 ADR 0024）。

### 许可全文（BSD-3-Clause）

以下为 psutil 的 BSD 3-Clause 许可原文与免责声明，按第 2 条要求在随附文档中复现：

```
BSD 3-Clause License

Copyright (c) 2009, Jay Loden, Dave Daeschler, Giampaolo Rodola
All rights reserved.

Redistribution and use in source and binary forms, with or without modification,
are permitted provided that the following conditions are met:

 * Redistributions of source code must retain the above copyright notice, this
   list of conditions and the following disclaimer.

 * Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

 * Neither the name of the psutil authors nor the names of its contributors
   may be used to endorse or promote products derived from this software without
   specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

### 不得背书（BSD-3 第 3 条）

- 不得以 psutil 作者或贡献者的名义推广本项目，或以任何方式暗示本项目与 psutil 存在隶属、合作或背书关系。
- 文档、UI 与发布物中**禁止**出现「基于 psutil 构建」「psutil 官方合作」等暗示背书的措辞。本项目对 psutil 的使用仅为设计参考（ADR 0024）。

## 上期技术 CTP 行情 / 交易 API（厂商二进制，未附许可文本）

| 项 | 内容 |
|---|---|
| 项目 | 上期技术综合交易平台（CTP）行情 API `thostmduserapi_se`、交易 API `thosttraderapi_se` |
| 厂商 | 上海期货信息技术有限公司（SFIT，上海期货交易所全资子公司） |
| 上游 | SimNow 平台（厂商官方仿真 / API 下载入口）https://www.simnow.com.cn/ ；接口文档 http://www.sfit.com.cn/5_2_DocumentDown.htm |
| 版本 | 见 [third_party/ctp/VENDORED.md](third_party/ctp/VENDORED.md)「上游与版本」（不在此重复，避免升级时漂移） |
| 许可 | **厂商未提供许可条款文本**：发布包内不含许可或使用协议；官方站点（SimNow）的下载与协议页面在本次核实中未能直接读取，未取得可引用的再分发授权（见「核实记录」）。CTP API 为闭源专有软件，其使用与分发受厂商及期货公司 / SimNow 各自协议约束 |
| 在本项目中的角色 | **运行时依赖**（非参考实现）：`apps/ctp` 以 IMPORTED 目标链接，二进制随 `install/` 部署物安装 |
| 本项目的分发方式 | **原样随附**：随本项目部署物一起分发，详见「再分发条件」 |

### 结论

**采用「原样随附分发」口径，不登记为「不可分发项」**，现有部署流程（随 `install/` 分发）不变。

口径依据与理由：

1. **项目所有者决策**（2026-10-27，`/implement #166` 会话；同日记入 issue #166 评论）：同意按
   社区先例采用可分发口径，不采用票内「无法确认 → 不可分发」的兜底；
2. CTP API 的既定用途就是被集成进交易终端、随终端软件交付给使用者——厂商通过 SimNow 与
   期货公司向开发者 / 终端厂商发放 API 包；
3. 发布包内不含禁止再分发条款，也未附需签署的许可文本；
4. 同类开源项目长期如此分发（见「社区先例」）；本项目不修改厂商二进制（install 分离调试符号时
   按 `third_party/` 下文件的 SHA-256 集合（git 工作区含已跟踪与未忽略的新文件）识别并原样
   跳过厂商二进制，分离前后对账，
   #771 机械守卫）、不单独售卖。

「对外正式分发前建议取得厂商书面确认」只是合规建议，**不改变**上述分发口径，也不需要构建 /
启动侧的任何限制。

### 入库文件

`third_party/ctp/{windows,linux}/` 共 18 个受版本控制的文件：

- 二进制：`thostmduserapi_se.{dll,lib}`、`thosttraderapi_se.{dll,lib}`（`windows/`），
  `thostmduserapi_se.so`、`thosttraderapi_se.so`（`linux/`）
- 头文件（编译期使用）与错误码表（文档性数据；两者均不入部署物）：`ThostFtdc{Md,Trader}Api.h`、
  `ThostFtdcUserApi{DataType,Struct}.h`、`error.dtd`、`error.xml`（两平台各一份）

### 来源可复核

全部文件来自厂商发布包（发布包文件 / 内部版本 / SHA-256 与逐文件哈希见
[third_party/ctp/VENDORED.md](third_party/ctp/VENDORED.md)；发布包不随仓库入库）：

- 6 个二进制与发布包**逐字节相同**（取 `*64_se_windows` / `*_linux64` 目录）；
- 文本文件只做编码与行尾归一：`GB18030 → UTF-8`、`CRLF → LF`；`error.xml` 的 XML 声明随之
  改为 `utf-8`（唯一内容偏离，避免解析器按 GB2312 解释 UTF-8 字节时中文乱码）；
- 机械步骤、逐文件 SHA-256、校验规则与升级纪律见上述 `VENDORED.md`（由
  `scripts/vendor_ctp.py` 生成 / 校验，`--check` 即「仓库文件 = 记录」）；
- 发布包内只有《隐私政策》《合规使用说明》两份看穿式终端采集库文档（见「随包文档（附注）」），
  没有 API 许可 / 再分发条款。

### 随包文档（附注）

发布包内另附（不在本仓库）：

- `PrivacyNotice/隐私政策_看穿式终端采集库-20250530.pdf`
- `PrivacyNotice/合规使用说明_看穿式终端采集库-20250530.pdf`

两份文档是**使用 CTP 接入实盘**时的合规要求（面向期货公司 / 终端厂商的看穿式终端信息采集
告知义务），与是否分发本项目无关；本项目不替代集成方履行该义务。列此仅为说明：厂商包内没有
API 许可文本，只有采集库合规文档。

### 再分发条件（本项目口径）

1. 只能随本项目部署物分发：厂商二进制不修改、不改名、不逆向，不单独出售或单独提供 CTP API。
2. 保留厂商版权信息：`ThostFtdc*Api.h` 的 `@company` 版权注释不变（头文件仅编译期使用，
   不入部署物）；厂商二进制不重命名以掩盖来源。
3. 不得以厂商（上海期货信息技术有限公司 / SimNow）名义推广本项目，或暗示隶属、合作、背书
   关系（同 psutil 节的「不得背书」要求）。
4. 分发对象自行遵守与厂商 / 期货公司 / SimNow 的协议；SimNow 仿真与实盘分别适用各注册 /
   开户协议。
5. 若厂商书面要求停止分发：改为「用户自备 CTP 动态库」，从 `third_party/ctp/` 移除厂商
   二进制并调整构建（应急预案，本票登记）。

**残余风险**：以上是工程判断与社区实践，**不是厂商书面授权**；本项目不就 CTP 二进制的合法性
与可用性作任何保证。跨组织、商业化等正式对外分发前建议取得厂商书面确认。

### 社区先例（事实陈述，不构成授权）

`vnpy_ctp`（MIT 的 CTP 封装）在 [GitHub 仓库](https://github.com/vnpy/vnpy_ctp)的
`vnpy_ctp/api/` 内直接入库 CTP 二进制（`thostmduserapi_se.dll` / `thosttraderapi_se.dll` /
`libs/*.lib` / `lib*.so`）；[PyPI 发布物](https://pypi.org/project/vnpy_ctp/)同样随包
（实测 6.7.11.4：sdist 12,580,717 字节含 6 个 CTP 二进制，win_amd64 wheel 3,600,801 字节含
`thostmduserapi_se.dll` / `thosttraderapi_se.dll`）；其 README 写明「接口中自带的是【穿透式
实盘、评测环境合并】的 dll 文件」。

### 核实记录

| 日期 | 内容 |
|---|---|
| 2026-10-27 | 比对 `third_party/ctp/` 全部 18 个文件与厂商发布包（SHA-256 见 `VENDORED.md`）：二进制逐字节一致，文本转码与行尾归一后一致（`error.xml` 声明属已知偏离）；包内无许可文件 |
| 2026-10-27 | 官方许可条文未取得：SimNow 站点有反爬验证（HTTP 202 挑战页），上期技术站点在核实环境不可达，未取得官方许可原文 |
| 2026-10-27 | 社区先例核实：`vnpy_ctp` 6.7.11.4 的 sdist / win_amd64 wheel 下载后核对文件列表，均含 CTP 二进制 |
| 2026-10-27 | 规范化流程固化（#178）：`scripts/vendor_ctp.py` + `third_party/ctp/VENDORED.md`（逐文件 SHA-256 / 升级纪律）；`error.xml` 声明改为 `utf-8`，`--check` / `--selftest` 通过 |

> 本口径的决策与证据记录同时见 issue #166（2026-10-27 评论）。

## openctp TTS CTPAPI 兼容接口（厂商二进制，未附许可文本）

| 项 | 内容 |
|---|---|
| 项目 | openctp TTS（TickTradingSystem）模拟柜台的 CTPAPI 兼容接口——交易 API `thosttraderapi_se` |
| 厂商 | openctp 开放平台（以 CTP 生态为依托的技术服务平台；TTS 柜台为其自研系统，非交易所 / 期货公司） |
| 上游 | 官网 http://www.openctp.cn/ ，下载页 http://www.openctp.cn/TTS-CTPAPI.html ，社区仓库 https://github.com/openctp/openctp |
| 版本 | 见 [third_party/openctp/tts/VENDORED.md](third_party/openctp/tts/VENDORED.md)「上游与版本」（不在此重复，避免升级时漂移） |
| 许可 | **openctp 未提供任何明示授权文本**：官网（http://www.openctp.cn/ ）仅页脚版权行 `© openctp. All rights reserved.`；GitHub 仓库的 BSD-3-Clause 许可只覆盖其自有代码、**不覆盖 TTS 二进制**；发布包内无 LICENSE / EULA（包检查记录见本节「核实记录」；许可决策见 [ADR 0081](docs/adr/0081-openctp-tts-compat-gateway.md) 的 `## Consequences`「许可」条）。未取得可引用的再分发授权 |
| 在本项目中的角色 | **运行时依赖**（非参考实现）：`apps/ctp` 的 `dztd_ctp_tts` 目标链接柜台封装目标（Windows `SHARED IMPORTED`；Linux `INTERFACE`：裸文件名 + RPATH，ADR 0081 决策 4），二进制随 `install/` 部署物安装 |
| 本项目的分发方式 | **原样随附**：随本项目部署物一起分发，详见「再分发条件」 |

### 结论

**沿用官方 CTP 的既有先例，采用「原样随附分发」口径，不登记为「不可分发项」**，现有部署流程（随
`install/` 分发）不变；同时**如实登记「未提供许可文本」，不美化为「已获授权」**。

口径依据与理由：

1. **既有先例**：2026-10-27 决策（见本节上方「上期技术 CTP 行情 / 交易 API」的「结论」）——同意
   按社区先例采用可分发口径，不采用「无法确认 → 不可分发」的兜底；
2. CTPAPI 兼容接口的既定用途就是替换同版本 CTP 动态库、接入对应柜台；openctp 通过官网公开下载
   向开发者发放 TTS 兼容包；
3. 发布包内不含禁止再分发条款，也未附需签署的许可文本；
4. 本项目不单独售卖，也不以 openctp 名义对外授权，不修改厂商二进制（头文件只做编码 / 行尾归一，
   见「来源可复核」）。「不修改厂商二进制」的机械守卫已由 #771 引入：`scripts/install-artifacts.sh`
   分离调试符号时按 `third_party/` 下文件的 SHA-256 集合（git 工作区含已跟踪与未忽略的新
   文件）识别并原样跳过厂商二进制，
   分离前后重新对账，变化即非 0 退出（见 ADR 0081 的 `## Amend (#771)`）。

「对外正式分发前建议取得 openctp 书面确认」只是合规建议，**不改变**上述分发口径，也不需要构建 /
启动侧的任何限制。

### 入库文件

`third_party/openctp/tts/{windows,linux}/` 共 11 个受版本控制的文件（只取交易侧，与
`third_party/ctp/` 同形态）：

- 二进制 3 个：`linux/thosttraderapi_se.so`；`windows/thosttraderapi_se.{dll,lib}`；
- 头文件 8 个（两平台副本，各 4 个）：`ThostFtdc{Trader,Md}Api.h`、
  `ThostFtdcUserApi{DataType,Struct}.h`——仅编译期使用，不入部署物；
- **不含行情库**（`thostmduserapi_se`）：openctp 不提供行情，行情侧继续用官方厂商库（ADR 0081
  决策 6）；也不取发布包内的 `win32/`、`mac64/`、`error.xml`、`error.dtd`。

### 来源可复核

全部文件来自 openctp 官方发布包（发布包版本 / SHA-256 与逐文件 SHA-256 见
[third_party/openctp/tts/VENDORED.md](third_party/openctp/tts/VENDORED.md)；发布包不随仓库入库）：

- 3 个二进制与发布包 `lin64/` / `win64/` 内对应文件**逐字节相同**；
- 8 个头文件（两平台副本逐字节相同）只做编码与行尾归一：`GB18030 → UTF-8`（无 BOM）、
  `CRLF → LF`（#766 拍板，修 MSVC `/utf-8 /W4 /WX` 的 C4828；可逆复核命令见 `VENDORED.md`
  「已知偏离 1」）；
- 机械步骤、校验规则（R1–R4）与升级纪律见上述 `VENDORED.md`（由
  `scripts/check_openctp_vendored.py --check` 校验）。

### 再分发条件（本项目口径）

1. 只能随本项目部署物分发：openctp 二进制不修改、不改名、不逆向，不单独出售或单独提供 TTS
   CTPAPI 兼容接口。
2. 保留版权信息：`ThostFtdc*Api.h` 的版权注释不变（头文件仅编译期使用，不入部署物）；二进制
   不重命名以掩盖来源。
3. 不得以 openctp 名义推广本项目，或暗示隶属、合作、背书关系（同 psutil / CTP 节的「不得背书」
   要求）。
4. 分发对象自行遵守与 openctp 的约定（模拟账号注册与使用、环境接入等）。
5. 若 openctp 书面要求停止分发：改为「用户自备 TTS 兼容库」，从 `third_party/openctp/tts/`
   移除二进制并调整构建（应急预案，本票登记）。

**残余风险**：以上是工程判断与既有先例的沿用，**不是 openctp 书面授权**；openctp 是社区技术
服务平台（非交易所 / 期货公司），授权链条弱于官方 CTP；本项目不就 TTS 二进制与兼容接口的合法性
与可用性作任何保证。跨组织、商业化等正式对外分发前建议取得 openctp 书面确认。

### 核实记录

| 日期 | 内容 |
|---|---|
| 2026-12-11 | 官网 http://www.openctp.cn/ ：首页仅见服务介绍，页脚版权行为 `© openctp. All rights reserved.`；无许可 / 使用协议文本 |
| 2026-12-11 | 下载页 http://www.openctp.cn/TTS-CTPAPI.html ：仅见 TTS 介绍、下载入口与模拟环境参数，无许可 / EULA / 再分发条款 |
| 2026-12-11 | GitHub 仓库 https://github.com/openctp/openctp ：`LICENSE` 为 BSD-3-Clause（Copyright (c) 2022, krenx），只覆盖其自有代码；`TTS-CTPAPI/` 目录仅 `readme.md`，无许可文件 |
| 2026-12-11 | 复核发布包 `tts.zip` 的 SHA-256 与 `VENDORED.md`「上游与版本」记录一致（哈希值不在本文件重复维护）；解包复核 23 个条目（18 个文件 + 5 个目录）、无 LICENSE / EULA / NOTICE；11 个入库文件逐文件 SHA-256 见 `VENDORED.md`，`check_openctp_vendored.py --check` 绿 |

## 掘金量化（myquant）C++ SDK（厂商二进制，未附许可文本）

| 项 | 内容 |
|---|---|
| 项目 | 掘金量化 C++ SDK（厂商工程名 `gmsdk`；Linux 主库 `libgm3-c.so`，Windows 主库 `gmsdk.dll`） |
| 厂商 | 掘金量化（myquant）——官网 https://www.myquant.cn/ ，支持邮箱 support@myquant.cn（取自厂商 Python 包元数据） |
| 上游 | 官网 https://www.myquant.cn/ ；C++ SDK 下载根 `https://gm3-sdk.oss-cn-shenzhen.aliyuncs.com/sdk/cpp/`（linux：`linux/64/`；windows：`windows/32&64/`） |
| 版本 | 见 [third_party/gm/VENDORED.md](third_party/gm/VENDORED.md)「上游与版本」（不在此重复，避免升级时漂移） |
| 许可 | **厂商未提供许可条款文本**：两个 C++ SDK 发布包内零许可 / 使用协议文件；厂商 Python 包元数据自称宽松许可（见「相反证据」），该声明只描述 Python 包、**不等于对 C++ SDK 二进制的再分发授权**，且包内同样无许可文件；**未取得可引用的再分发授权** |
| 在本项目中的角色 | **运行时依赖**（非参考实现）：`dzdp_gm`（#819 接线）以 IMPORTED 目标链接，**接线后**二进制随 `install/` 部署物安装；**本票只入库，未接构建** |
| 本项目的分发方式 | **原样随附**：#819 接线后随本项目部署物一起分发，详见「再分发条件」 |

### 结论

**沿用官方 CTP / openctp TTS 的既有先例，采用「原样随附分发」口径，不登记为「不可分发项」**，
现有部署流程不变（#819 接线后随 `install/` 分发）；同时**如实登记「未提供许可文本」，不美化为「已获授权」**。

口径依据与理由：

1. **既有先例**：2026-10-27 的 CTP 决策（见本节上方「上期技术 CTP 行情 / 交易 API」的「结论」）
   与 openctp TTS 的沿用——在无明示许可文本时按社区实践处置，不采用「无法确认 → 不可分发」的兜底；
2. 该 SDK 的既定用途就是被集成进交易终端 / 数据工具：厂商通过官网与公开对象存储（阿里云 OSS）
   向开发者直接发放，不需要登录或签署协议；
3. 发布包内不含禁止再分发条款，也未附需签署的许可文本；
4. 本项目不单独售卖、不修改厂商二进制（`scripts/install-artifacts.sh` 分离调试符号时按
   `third_party/` 下文件的 SHA-256 集合识别并原样跳过厂商二进制，分离前后对账，#771 机械守卫），
   入库时只做头文件编码 / 行尾归一（见「来源可复核」）。

「对外正式分发前建议取得厂商书面确认」只是合规建议，**不改变**上述分发口径，也不需要构建 /
启动侧的任何限制。

### 入库文件

`third_party/gm/` 共 17 个受版本控制的文件（外加 `VENDORED.md` 记录，不属厂商文件）：

- linux 包 8 个：动态库 `libgm3-c.so`（主库）、`libnats.so`、`libthostmduserapi_se.so`、
  `libthostmd_wrap.so`，头文件 `error.h` / `gmapi.h` / `gmdef.h` / `strategy.h`；
- windows 包 9 个：`gmsdk/lib/win64/` 下 `gmsdk.{dll,lib}`、`nats.dll`、`thostmduserapi_se.dll`、
  `thostmd_wrap.dll`，`gmsdk/include/` 下同样 4 个头文件（仅编译期使用，不入部署物）；
- **不取**（入库取舍，见 [third_party/gm/VENDORED.md](third_party/gm/VENDORED.md)「入库取舍」）：
  windows 包内 `gmsdk/lib/win32/`（本仓只支持 64 位，32 位二进制无使用面）、`example/`（12 个
  VS2013 样例工程）；两平台重复的头文件各留一份。

### 来源可复核

全部文件来自厂商发布包（发布包文件 / SHA-256 与逐文件 SHA-256 见
[third_party/gm/VENDORED.md](third_party/gm/VENDORED.md)；发布包不随仓库入库）：

- 9 个二进制与发布包**逐字节相同**（linux 取包根 `lib/`，windows 取 `gmsdk/lib/win64/`）；
- 8 个头文件（两平台副本逐字节相同）只做编码、行尾与 BOM 归一：厂商包内 `error.h` 是
  UTF-8 + BOM、其余三个是 GBK + CRLF，入库后统一为 UTF-8（无 BOM）+ LF（复核命令见
  `VENDORED.md`「已知偏离 1」）；
- 机械步骤、逐文件 SHA-256、校验规则（R1–R4）与升级纪律见上述 `VENDORED.md`（由
  `scripts/vendor_gm.py` 生成 / 校验，`--check` 即「仓库文件 = 记录」）。

### 相反证据（如实登记，不构成授权）

1. **厂商自称宽松许可，但只存在于 Python 包元数据**。PyPI `gm` 3.0.193 的 `license` 字段为
   `Apache 2.0`（METADATA `License: Apache 2.0`），但没有 `License-Expression`、没有 OSI
   classifier、也没有许可文件；该元数据描述的是 Python 包，**不对 C++ SDK 二进制的再分发
   条件作任何声明**。
2. **所有发布包内零许可文本**（两个 C++ SDK zip 与 Python wheel 均已解包核实）。这既是
   「没有书面禁止」的有利事实，也是**「没有书面允许」的不利事实**——不能据此认定已获授权。
   补充：C++ 头文件无任何版权声明行；厂商二进制里可见的 `Copyright` 串只有静态链入的第三方
   组件署名（zlib `Copyright 1995-2013 Mark Adler`、Dinkumware STL、OpenSSL 1.0.2u 版本串），
   那是**第三方组件的署名，不是厂商的许可授予**。
3. **最有力的实践信号：vnpy 唯独对掘金采用「用户自行安装」**。vnpy 对约十家厂商的 API 都
   随包分发二进制（PyPI sdist 实测：`vnpy_uft` 20,513,375 B、`vnpy_ctp` 12,580,717 B、
   `vnpy_tts` 7,873,842 B、`vnpy_rohon` 7,048,391 B、`vnpy_sopt` 6,391,281 B、
   `vnpy_hft` 3,896,663 B、`vnpy_mini` 3,316,082 B、`vnpy_sec` 2,845,175 B、
   `vnpy_ost` 2,298,825 B、`vnpy_ksgold` 2,063,891 B、`vnpy_femas` 1,626,508 B、
   `vnpy_emt` 687,209 B、`vnpy_esunny` 665,320 B；纯 Python 适配层对照 `vnpy_ib` 14,606 B /
   `vnpy_taos` 7,565 B，抽样解包 `vnpy_ctp` / `vnpy_esunny` / `vnpy_emt` 均含厂商 DLL/SO）；
   **唯独 `vnpy_gm` 的 sdist 只有 5,829 B**——纯 Python 适配层、不含任何二进制，并以
   `Requires-Dist: gm>=3.0.177` 声明依赖用户**自行安装**掘金官方包。若掘金 SDK 的再分发条件
   与 CTP 同级，社区没有理由单独对它例外——因此这条证据**指向「再分发条件不明」而非「允许再分发」**。
4. 结论：以上证据**不能**证明厂商允许再分发，只说明「无明示授权时业界如何处置」。本节的
   「原样随附」口径沿用既有先例与项目所有者决策，是**工程判断**，不是法律意见、也不是授权。

### 再分发条件（本项目口径）

1. 只能随本项目部署物分发：厂商二进制不修改、不改名、不逆向，不单独出售或单独提供该 SDK。
2. 保留厂商版权信息：头文件与厂商二进制保持原样（头文件仅做编码 / 行尾 / BOM 归一，仅编译期
   使用、不入部署物）；二进制不重命名以掩盖来源。
3. 不得以掘金量化名义推广本项目，或暗示隶属、合作、背书关系（同 psutil / CTP 节的「不得背书」
   要求）。
4. 分发对象自行遵守与掘金量化的约定（账号注册、终端使用、数据权限等）。
5. 若厂商书面要求停止分发：改为「用户自备掘金 C++ SDK」——从 `third_party/gm/` 移除厂商二进制，
   改为运行时按用户指定路径加载（应急预案，本票登记）。

**残余风险**：以上是**工程判断与社区实践**，**不是厂商书面授权**；本项目不就该 SDK 二进制的
合法性与可用性作任何保证。跨组织、商业化等正式对外分发前建议取得厂商书面确认。

### 核实记录

| 日期 | 内容 |
|---|---|
| 2026-12-12 | 两个发布包下载并核对字节数与 SHA-256（与 [third_party/gm/VENDORED.md](third_party/gm/VENDORED.md)「上游与版本」一致：linux `9,509,937` B、windows `10,429,976` B；哈希值不在本文件重复维护） |
| 2026-12-12 | 两包解包共 85 个文件（linux 8 + windows 77），按 `*licen*` / `*copying*` / `*eula*` / `*agreement*` / `*notice*` / `协议` / `授权` 扫描：**零命中**；头文件与样例源码无版权声明行 |
| 2026-12-12 | PyPI `gm` 3.0.193：`license` 字段 `Apache 2.0`、无 `License-Expression` / OSI classifier；wheel `gm-3.0.193-cp310-cp310-win32.whl`（5,744,029 B、109 个条目）解包后无任何许可文件 |
| 2026-12-12 | vnpy 同类项目 PyPI sdist 实测：13 家厂商包 0.66–20.5 MB（抽样解包含厂商二进制），`vnpy_gm` 5,829 B（无二进制；`Requires-Dist: gm>=3.0.177`），仅在 `gm_datafeed.py` 里 `from gm.api import …` / `from gm.enum import …` |
| 2026-12-12 | 入库 17 文件完成：#814 引入 `scripts/vendor_gm.py`（`--sync` / `--check` / `--selftest`）+ `third_party/gm/VENDORED.md`（R1–R4）；preflight 接入 `--check` |

## Material Icon Theme（MIT）

前端文件类型图标使用 Material Icon Theme 常用子集：策略文件工作区的文件树、编辑器标签页与预览共用
`apps/webui/frontend/src/components/strategy/strategyFileIcons.ts` 的单一扩展名映射；目录与其余单色 UI 图标不变。

- 上游：https://github.com/material-extensions/vscode-material-icon-theme（npm `material-icon-theme@5.42.0`）
- 许可：MIT（Copyright (c) 2025 Material Extensions）；全文随资产入库于
  `apps/webui/frontend/public/icons/material/LICENSE`
- 入库文件：`apps/webui/frontend/public/icons/material/` 下 15 个原样复制的 SVG（不修改）+ `LICENSE` + `VENDORED.md`
- 版本 / 发布物 SHA-256 / 升级纪律：见 `apps/webui/frontend/public/icons/material/VENDORED.md`
- 未引入 npm 运行时依赖：SVG 由 Vite 从 `public/` 直出（`/icons/material/<id>.svg`），无构建期或运行期远程请求

## 范围说明

- 本文件记录第三方内容与参考实现的归属与许可，覆盖三类：
  - **仅作规格参考、不随本项目分发**：psutil（`dzsysmon` 的参考实现）；
  - **随部署物分发**：上期技术 CTP API——`third_party/ctp/` 的厂商二进制（见「上期技术 CTP
    行情 / 交易 API」一节；头文件仅编译期使用，不入部署物）；openctp TTS CTPAPI 兼容接口——
    `third_party/openctp/tts/` 的厂商二进制（见「openctp TTS CTPAPI 兼容接口（厂商二进制，未附
    许可文本）」一节；头文件仅编译期使用，不入部署物）；掘金量化 C++ SDK——`third_party/gm/`
    的厂商二进制（见「掘金量化（myquant）C++ SDK」一节；头文件仅编译期使用，不入部署物；
    #819 接线后才真正进入 `install/`，本票只入库）；
  - **随源码入库**：nlohmann/json 官方单头（`libs/strategy_api/include/dztrader/third_party/nlohmann/json.hpp`，
    MIT）：其 SPDX 许可头随文件本身入库，版本 / SHA-256 / 升级纪律见同目录 `VENDORED.md`；
    **随 SDK 分发包**的许可声明与打包归 issue #7
    （[ADR 0026](docs/adr/0026-strategy-sdk-nlohmann-json.md) 决策 5）。
  - **随源码入库（前端静态资源）**：Material Icon Theme 常用子集（`apps/webui/frontend/public/icons/material/`，
    MIT）：15 个原样 SVG + `LICENSE` 全文 + `VENDORED.md`（版本 / 发布物 SHA-256 / 升级纪律），
    见「Material Icon Theme（MIT）」一节。
- 其他第三方依赖（Boost、Drogon、spdlog、SQLite、msgpack-cxx 等）以依赖包形式引入、不随源码
  入库，其许可与归属由各自上游 / 依赖包提供，不在本文件重复；本项目自身代码以 MIT 许可发布。
