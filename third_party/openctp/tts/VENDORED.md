# openctp TTS 发布包 vendored 记录

`third_party/openctp/tts/` 是**随部署物分发**的 openctp TTS 柜台（CTPAPI 兼容接口）二进制与
头文件；许可与再分发口径沿用官方 CTP 厂商二进制的先例——**原样随附、不修改、不单独分发**，
决策依据见 [ADR 0081](../../../docs/adr/0081-openctp-tts-compat-gateway.md) 的 `## Consequences`
「许可」条（openctp 未提供明示授权文本，GitHub 的 BSD-3 只覆盖其自有代码、不覆盖 TTS 二进制）。
许可与再分发条件的正式登记见
[THIRD_PARTY_NOTICES.md](../../../THIRD_PARTY_NOTICES.md) 的
「openctp TTS CTPAPI 兼容接口（厂商二进制，未附许可文本）」一节。

本文件是 vendored **机械事实的唯一记录**（上游版本、发布包哈希、逐文件 SHA-256），由
`scripts/check_openctp_vendored.py --check` 校验。机器守卫做**集合、逐文件 SHA、记录格式、
文本编码四类对账（R1–R4）**：不做 zip 同步、不代做编码转换——编码规范化是升级者手工步骤
（见「已知偏离 1」「升级纪律」）。与许可声明分开：法律文档不承载易失的机械细节。

## 上游与版本

| 项 | 内容 |
|---|---|
| 上游 | openctp 开放平台（TTS 模拟环境的 CTPAPI 兼容接口）http://www.openctp.cn/ ，下载页 http://www.openctp.cn/TTS-CTPAPI.html ，社区仓库 https://github.com/openctp/openctp |
| 版本 | **6.7.11** |
| 发布包内一级目录 | `tts_6.7.11/` |
| 发布包文件 | `tts.zip` |
| 发布包 SHA-256 | `f9d4aec4aa3b3d1ec9f0587d37a447f6bfe4158745226279cc078257faa3a6ee` |
| 入库位置 | `third_party/openctp/tts/{linux,windows}/` |

> 发布包文件名 `tts.zip` 是官网下载后的本地命名（下载页按版本给出压缩包，包内一级目录为
> `tts_6.7.11/`）；复核来源时以「发布包 SHA-256」为准。

## 入库取舍

- **只取交易侧**：`linux/thosttraderapi_se.so`、`windows/thosttraderapi_se.{dll,lib}`，
  以及 4 个头文件（`ThostFtdcTraderApi.h` / `ThostFtdcMdApi.h` / `ThostFtdcUserApiStruct.h` /
  `ThostFtdcUserApiDataType.h`）两平台各存一份——共 **11 个文件**，与 `third_party/ctp/` 同形态。
- **不含行情库**（`thostmduserapi_se`）：openctp 不提供行情，行情侧继续用官方厂商库
  （ADR 0081 决策 6）。
- 不取 `win32/`、`mac64/`、`error.xml`、`error.dtd`：本仓只用 64 位 Linux / Windows，错误码表
  不参与编译与部署。
- **头文件取自本发布包**，不取官方 CTP 6.7.11 包：编译单元与运行时必须来自同一发布物，
  「同源」是 ABI 配套的最强保证，不依赖「两个包恰好一致」这一观察。
- **交易侧取用需要 11 个文件**：AC 原文首句写「7 个文件」而同一句括号要求「两平台各存一份」的
  4 个头文件——两处互相矛盾。以结构判据为准（同形态 / 两平台各存一份 = 8 头文件 + 3 二进制
  = 11）；`7` 是设计阶段按「3 + 4」数漏一份头文件的笔误。

## 已知偏离（与发布包原始字节的差异）

1. **编码与行尾**：发布包内 4 个头文件是 **GB18030 + CRLF**；入库后为 **UTF-8（无 BOM）+ LF**。
   行尾差异另有仓库层面的原因——仓库根 `.gitattributes` 对 `*.h` 强制 `eol=lf`，`git add` 的
   clean filter 会规范化掉 CRLF；编码差异来自 #766 的一次性转码（见下方「编码事实」）。复核
   方式（把 `<发布包文件>` 换成发布包内同名文件的路径，`<入库文件>` 换成 `linux/` 或
   `windows/` 下的同名文件；已对发布包实测）：

   ```bash
   iconv -f GB18030 -t UTF-8 "<发布包文件>" | sed 's/\r$//' | cmp - "third_party/openctp/tts/<入库文件>"
   ```

2. **两平台头文件逐字节相同**：发布包只在根目录提供一份 4 个头文件，入库时两平台各存一份，
   所以 `linux/*.h` 与 `windows/*.h` 逐字节相同——这是预期形态，不是误拷贝（与
   `third_party/ctp/` 同形态）。
3. **二进制**逐字节复制，与发布包内 `lin64/thosttraderapi_se.so`、`win64/thosttraderapi_se.{dll,lib}`
   完全一致，无任何偏离。

> **编码事实（#766 收口）**：发布包实测为 **GB18030 + CRLF**（`iconv -f GB18030` 可完整解码；
> `file` 报 ISO-8859 + CRLF），ADR 0081 决策 6 括号里的「openctp 包本身是 UTF-8 + LF」假设
> **不成立**。入库头文件按 **#766 Lead 拍板 A** 规范化为 **UTF-8（无 BOM）+ LF**，原因是 MSVC
> `/utf-8 /W4 /WX` 对非 UTF-8 源文件报 **C4828**，Windows Release CI 必红。两平台副本逐字节
> 相同；决策 6 的其余口径（不做 zip 同步、不做编码转换；文本编码现由 R4 机械校验）不变，ADR 侧的修正记录见
> [ADR 0081](../../../docs/adr/0081-openctp-tts-compat-gateway.md) 文末 `## Amend (#766)`。

## 文件清单（11）

<!-- vendor-openctp-tts:manifest:start -->
| 文件 | SHA-256 |
|---|---|
| `linux/ThostFtdcMdApi.h` | `01f88eee8fff335db79cc42a7276a26fa7ed1292ef543dbc7ea76c1444548718` |
| `linux/ThostFtdcTraderApi.h` | `7c103ec179716dacee6d6991291c96d42d943dbde6f15452875067c522d02507` |
| `linux/ThostFtdcUserApiDataType.h` | `314fa937100aad9918efb410cb9a71ffa7c25e25e8ce529e09a08551419eac33` |
| `linux/ThostFtdcUserApiStruct.h` | `92f0b70c3b84f0e2d7c32bc622f301e2289db9ad6b9d42267e5d7f31723f920d` |
| `linux/thosttraderapi_se.so` | `6f4b31f178be5433d12deb8533f9cb3876f5429e8bbd76ed0d4e64fadb1486ad` |
| `windows/ThostFtdcMdApi.h` | `01f88eee8fff335db79cc42a7276a26fa7ed1292ef543dbc7ea76c1444548718` |
| `windows/ThostFtdcTraderApi.h` | `7c103ec179716dacee6d6991291c96d42d943dbde6f15452875067c522d02507` |
| `windows/ThostFtdcUserApiDataType.h` | `314fa937100aad9918efb410cb9a71ffa7c25e25e8ce529e09a08551419eac33` |
| `windows/ThostFtdcUserApiStruct.h` | `92f0b70c3b84f0e2d7c32bc622f301e2289db9ad6b9d42267e5d7f31723f920d` |
| `windows/thosttraderapi_se.dll` | `b09a8088786f9c919b92bdbfc40344b1435a9f345704ea964ab0bb51ec1a6939` |
| `windows/thosttraderapi_se.lib` | `dbafc97e15c1b63c241dcf5c392e21087aef209a881bca17654d363dbb422be1` |
<!-- vendor-openctp-tts:manifest:end -->

## 校验规则（R1–R4）

`--check` 与 `--selftest` 都跑这套规则；`--selftest` 逐类注入已知违例验证检出能力。

| 规则 | 校验内容 |
|---|---|
| R1 | 仓库文件集合 = 清单条目 = 固定 11 个文件（多一个少一个都红；出现行情库 `thostmduserapi_se` 时给出明示错误） |
| R2 | 逐文件 SHA-256 与清单一致 |
| R3 | 本记录可机械解析字段格式合法：清单 markers、`版本` / `发布包文件` / `发布包 SHA-256` 行、清单行格式 |
| R4 | 文本编码：8 个 `.h` 必须能按 UTF-8 解码、无 BOM、无 CR（LF 行尾）；3 个厂商二进制（`.so` / `.dll` / `.lib`）豁免，`VENDORED.md` 自身由 R3 管 |

## 升级纪律

**触发条件**：维护者提供新的 openctp TTS 发布包时执行。AI 会话同样适用——不需要额外口头说明，
读本节与 [AGENTS.md](../../../AGENTS.md) §六「按需查阅」的入口即可操作。

本票**不做 zip 同步**：升级是「人工替换文件 + 人工更新记录」，校验器只负责证明记录与文件一致。

```bash
# 1) 先复核发布包 SHA-256，与「上游与版本」表比对（不同 = 换了发布版本）
sha256sum <新发布包>

# 2) 解包，按「入库取舍」取 11 个文件覆盖 third_party/openctp/tts/{linux,windows}/：
#    二进制逐字节复制；头文件按「已知偏离 1」去 CRLF 并转 UTF-8（无 BOM）。
#    不含行情库、win32、mac64、error.xml、error.dtd。

# 3) 重算 11 个文件哈希，更新本文件的「版本」/「发布包 SHA-256」与「文件清单」；
#    版本、文件、本记录必须同一次提交；同时同步 THIRD_PARTY_NOTICES.md openctp 条目
#    「入库文件」段的文件数与构成。若文件集合本身变化（增删平台或文件），
#    同步改 scripts/check_openctp_vendored.py 的 EXPECTED_FILES（R1 的期望侧真相）
#    与本文件「校验规则」里的「固定 11 个文件」措辞。

# 4) 校验（必须绿）
python3 scripts/check_openctp_vendored.py --selftest
python3 scripts/check_openctp_vendored.py --check
```

期望输出：

- `--selftest`：逐 case 打印 `selftest ok ...`，末行
  `selftest: 14 cases (coverage: missing, extra, sha-mismatch, bad-record, encoding)`，退出码 0；
- `--check`：`OK: 11 vendor files match third_party/openctp/tts/VENDORED.md`，退出码 0。

硬约束：

1. **没有 sync 生成器**：清单由升级者手工更新，`--check` 的 R1–R4 是唯一守卫，
   不许为了「让校验通过」去改清单——文件与清单不一致时先查文件；
2. **版本、文件、本记录同一次提交**（与 `third_party/ctp/VENDORED.md`、nlohmann/json 的
   vendored 纪律一致）；
3. 不修改、不改名厂商二进制；不 vendor 行情库；
4. 升级后跑 `./scripts/gate.sh preflight`（纯 vendored 升级不改代码，但文档链接与格式检查要绿）。

## 校验

```bash
python3 scripts/check_openctp_vendored.py --check            # R1–R4（只读，不需要发布包）
python3 scripts/check_openctp_vendored.py --selftest         # 临时目录注入各类违例（missing / extra / sha-mismatch / bad-record / encoding；不碰工作区）
python3 scripts/check_openctp_vendored.py --check --root <dir>  # 指定扫描根（单测 / 排障）
```
