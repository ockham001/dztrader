# 掘金量化 C++ SDK vendored 记录

`third_party/gm/` 是**计划随部署物分发**的厂商二进制与头文件（#819 接线后随 `install/` 安装）；
许可与再分发条件见根
[THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md) 的「掘金量化（myquant）C++ SDK（厂商二进制，未附许可文本）」一节。

本文件是 vendored **机械事实的唯一记录**（上游版本、两个发布包哈希、逐文件 SHA-256），由
`scripts/vendor_gm.py` 生成 / 校验；**版本与清单字段不允许手工维护**（防止记录与实际文件漂移），
与许可声明分开——法律文档不承载易失的机械细节。

## 上游与版本

| 项 | 内容 |
|---|---|
| 上游 | 掘金量化（myquant）https://www.myquant.cn/ ；C++ SDK 下载根 `https://gm3-sdk.oss-cn-shenzhen.aliyuncs.com/sdk/cpp/`（linux：`linux/64/<版本>.zip`；windows：`windows/32&64/<版本>.zip`） |
| 版本 | **3.9.10** |
| 发布包文件（linux x86_64） | `3.9.10.zip` |
| 发布包 SHA-256（linux x86_64） | `459900bb6b8b1b78ada330eb0747d2398997c4e4190731967db5a26b68b1cd96` |
| 发布包文件（windows x86_64） | `3.9.10.zip` |
| 发布包 SHA-256（windows x86_64） | `953a98e334799b79690d49c9a39ec9d2fa206c1c352e5f7481e30255319adb2d` |
| 入库位置 | `third_party/gm/{linux,windows}/` |

> 版本口径：以发布包与动态库为准（两者一致；`libgm3-c.so` 的 `get_version()` 实测返回 `3.9.10`）。
> 厂商另有**未随包更新**的旧版本标记，不作为入库版本：`error.h` 的 doxygen `@version v3.0.0`、
> Windows PE 版本资源 `FileVersion 3.0.0.0`。

## 入库取舍

只收录 **SDK 编译 / 运行所需载荷**，保留厂商包内的相对路径（`--sync` 即「平台目录 + 包内路径」原样映射）：

- linux 包：`include/`（4 个头文件）+ `lib/`（4 个动态库）→ `third_party/gm/linux/...`；
- windows 包：只取 `gmsdk/` 下的头文件与 `gmsdk/lib/win64/`（4 个头文件 + 5 个 64 位 DLL / 导入库）
  → `third_party/gm/windows/gmsdk/...`；
- **不取**（不是丢失，是取舍）：
  - `gmsdk/lib/win32/`——本仓只支持 64 位（Windows x86_64 / MSVC 和 Linux x86_64 / GCC，
    非此组合 `#error`），32 位二进制没有使用面；
  - `example/`（12 个 VS2013 样例工程，仅 Win32 配置，与链接无关）；
  - 两平台重复的头文件各留一份：发布包内两侧本就**逐字节相同**，规范化后仍相同是预期形态。

## 规范化规则

`--sync` 对两个发布包的处理（与 `scripts/vendor_gm.py` docstring 一一对应，不做其它修改）：

1. **二进制**（`*.so` / `*.dll` / `*.lib`）逐字节复制；
2. **头文件**（4 个 × 两平台各 4 份、共 8 个文件）`GB18030 → UTF-8`、`CRLF → LF`、**去 UTF-8 BOM**。
   厂商包内 `error.h` 是 UTF-8 + BOM，其余三个是 GBK + CRLF；规范化后两平台 4 个头文件
   **逐字节相同**，这是预期形态，不是误拷贝；
3. 按「平台目录 + 包内路径」把两个包各自写入 `third_party/gm/`（不删多余文件，多余由 R1 报）；
4. **回写本文件**：版本 / 两个发布包文件名与 SHA-256 / 17 行清单（对应「升级纪律」第 2 步）。

## 已知偏离（与发布包原始字节的差异）

1. **编码、行尾与 BOM**：全部头文件转 UTF-8、去 CRLF、去 BOM。复核方式（把
   `"<发布包文件>"` 换成发布包内同名文件的路径；`error.h` 在包内是 UTF-8，可直接比对，
   其余按 GB18030 解码）：

   ```bash
   iconv -f GB18030 -t UTF-8 "<发布包文件>" | tr -d '\r'
   ```

   输出应与 `third_party/gm/` 对应文件一致；二进制直接 `cmp`。
2. **未取的文件**见「入库取舍」：win32 二进制与样例不在入库范围。
3. **对 `/utf-8` 编译选项的隐性依赖**：仓库内头文件是无 BOM 的 UTF-8，`CMakeLists.txt` 全局
   `add_compile_options(/W4 /permissive- /utf-8)`（MSVC）。若未来移除 `/utf-8`，中文 Windows 上
   MSVC 会按系统代码页解释这些头文件（中文注释乱码 / C4828 告警，openctp #766 同形态）。
   **不要移除该选项，也不要给 vendored 头文件加 BOM。**
4. **文件权限位**：发布包未存 Unix 权限位；git 索引把全部 17 个文件记录为 `100644`（无 exec 位，
   工作区权限位由 umask 决定，不影响入库内容）。`libgm3-c.so` 不需要 exec 位（由进程 `dlopen`）。

## 文件清单（17）

<!-- vendor-gm:manifest:start -->
| 文件 | SHA-256 |
|---|---|
| `linux/include/error.h` | `49b75830b9c41d24b6fb215db84762a92f5ed0b74237d7002839ab77c6b0f7f8` |
| `linux/include/gmapi.h` | `668e6eeab7c6bfce4c3c0df84e342814dc973dcb946252e62faa19ef247a4c86` |
| `linux/include/gmdef.h` | `0894e98882a3688f2b3de49b3283b5205f65b754edf2e78c02689a440255c406` |
| `linux/include/strategy.h` | `194017777e5c401f979ec47c82f9c940300fc8272bff9ad72d1456cae7368371` |
| `linux/lib/libgm3-c.so` | `e693a35009449e6b85d0eeff0596d8a8220bc4ef5b66de8f0f9473f8ced49ca2` |
| `linux/lib/libnats.so` | `82e12e5ef914780536e76510019d6e0cf7776e92f37b79532b8e0f2997059200` |
| `linux/lib/libthostmduserapi_se.so` | `635a4a4fcc6a89e0b564305fa15486a5fa87cf98fbca2f0ef7f70046ece3856e` |
| `linux/lib/libthostmd_wrap.so` | `728b58ae7b1922e7b40706cc6bfe3b07965e3d8af078a968c8468060c77b0bac` |
| `windows/gmsdk/include/error.h` | `49b75830b9c41d24b6fb215db84762a92f5ed0b74237d7002839ab77c6b0f7f8` |
| `windows/gmsdk/include/gmapi.h` | `668e6eeab7c6bfce4c3c0df84e342814dc973dcb946252e62faa19ef247a4c86` |
| `windows/gmsdk/include/gmdef.h` | `0894e98882a3688f2b3de49b3283b5205f65b754edf2e78c02689a440255c406` |
| `windows/gmsdk/include/strategy.h` | `194017777e5c401f979ec47c82f9c940300fc8272bff9ad72d1456cae7368371` |
| `windows/gmsdk/lib/win64/gmsdk.dll` | `3026a5d06d4c92b205d5d53102fb93cb5caf895995ea02e723c58278553f39f6` |
| `windows/gmsdk/lib/win64/gmsdk.lib` | `31dbdd422bfba3491a26f33079b90ef22c99c31c9fe3b087ef9b643ad876807c` |
| `windows/gmsdk/lib/win64/nats.dll` | `b7ca7ce83dd5fa00763a630d4df21dc0924fa71edc9ee70f995c792413a9de99` |
| `windows/gmsdk/lib/win64/thostmduserapi_se.dll` | `61d2da778c3e5c61be837c64223bb65aa0087d602cf539cb87acbd0719d83e55` |
| `windows/gmsdk/lib/win64/thostmd_wrap.dll` | `6f8bbaa9b01749b5400bf9680f253449652da3f4698a6f6f1b5aee2ed11b4eb2` |
<!-- vendor-gm:manifest:end -->

## 校验规则（R1–R4）

`--check` 与 `--sync` 收尾都跑这套规则；`--selftest` 逐条注入已知违例验证检出能力。

| 规则 | 校验内容 |
|---|---|
| R1 | 仓库文件集合 = 清单条目 = 固定 17 个文件（多一个少一个都红） |
| R2 | 逐文件 SHA-256 与清单一致 |
| R3 | 头文件是 UTF-8、无 BOM、无 CRLF |
| R4 | 本文件的 `版本` / 两个 `发布包文件（…）` / 两个 `发布包 SHA-256（…）` 行格式合法，且清单区有 markers |

## 运行时形态（机械事实，供 #819 接线）

本票只做 vendor 入库，**不接 CMake**；以下是接线前必须知道的机械事实：

- `linux/lib/libgm3-c.so` 的 `NEEDED` 只有系统库（`libstdc++` / `libm` / `libgcc_s` / `libc` /
  `libpthread` / `libdl` / `ld-linux`）——boost / protobuf / grpc / openssl / sqlite / nats 全部静态链入；
- **伴生库以裸文件名加载**：`libgm3-c.so` 运行时 `dlopen` 裸名 `libnats.so` 与 `libthostmd_wrap.so`
  （其 `NEEDED` 不含这两个库）；`libthostmd_wrap.so` 自身以裸名 `NEEDED` `libthostmduserapi_se.so`，
  并带 `RPATH` `.`。所以 4 个 `.so` 必须落在运行时可被裸名解析的**同一目录**——厂商包把它们放在
  同一个 `lib/` 下，我们保留该相对位置；#819 接线时由 dzdp_gm 自己的 `$ORIGIN` / `LD_LIBRARY_PATH`
  指向该目录；
- `libgm3-c.so` 的 `RPATH` 含厂商开发机绝对路径（`/home/wjz/...`，所指目录不存在、无害）；
  **本票只登记不处理**——我们自己的二进制要用 `$ORIGIN` 相对路径才能找到它（#819）；
- windows `gmsdk/lib/win64/gmsdk.dll` 不 import 任何 VC++ 运行时（CRT / STL 静态链入），
  伴生 DLL 由 `LoadLibrary` 加载，同样要求运行时能按裸名解析（接线时把 `win64/` 加进 DLL 搜索路径）；
- 两平台二进制均为 x86_64；Linux 侧最高要求的符号版本是 `GLIBC_2.17` / `GLIBCXX_3.4.19`。

## 升级纪律

**触发条件**：维护者提供新的掘金 C++ SDK 发布包（两个 zip：linux + windows）时执行。AI 会话同样适用
——不需要额外口头说明，读本节与 [AGENTS.md](../../AGENTS.md) §六「按需查阅」的入口即可操作。

维护者 / AI 操作序列（在仓库根执行）：

```bash
# 1) 下载两个发布包，保持厂商原名 X.Y.Z.zip（两个包同名，分目录存放即可）：
#    https://gm3-sdk.oss-cn-shenzhen.aliyuncs.com/sdk/cpp/linux/64/<X.Y.Z>.zip
#    "https://gm3-sdk.oss-cn-shenzhen.aliyuncs.com/sdk/cpp/windows/32&64/<X.Y.Z>.zip"   # & 要引号

# 2) 版本升级时先改本文件「上游与版本」表的两行「发布包 SHA-256」——
#    --sync 先用包 SHA-256 与记录比对，防止拿错包
python3 scripts/vendor_gm.py --sync --linux-zip <linux 包> --windows-zip <windows 包>

# 若报 `vendor package sha256 mismatch (linux|windows): recorded=… actual=…`：
#   说明换了发布版本。把错误里的 actual 值写进对应平台的「发布包 SHA-256」行，再重跑上一条命令。
#   版本 / 包文件名 / 清单由 --sync 回写，不要手改。

# 3) 校验（必须绿）
python3 scripts/vendor_gm.py --check
```

期望输出：

- `--sync`：首行 `sync: release packages -> X.Y.Z (sha256 <linux sha> / <windows sha>)`，
  随后以 Markdown 表格行打印 17 个文件的相对路径与 SHA-256；
- `--check`：`OK: 17 vendor files match third_party/gm/VENDORED.md`，退出码 0。

硬约束：

1. 清单与版本字段**不许手工维护**（`--check` 的 R2 / R4 会拦）；
2. **版本、文件、本记录同一次提交**（与 nlohmann/json、CTP 的 vendored 纪律一致，见
   [third_party/ctp/VENDORED.md](../ctp/VENDORED.md)）；
3. 升级后跑 `./scripts/gate.sh preflight --c-only`——preflight 已接本脚本的 `--check`（#814），
   文件 / 记录漂移会在门禁与 CI 当场红。

## 校验

```bash
python3 scripts/vendor_gm.py --check      # R1–R4（只读，不需要发布包）
python3 scripts/vendor_gm.py --selftest   # 自测：注入已知违例 + 合成两个包跑 sync（不碰工作区）
```
