# ADR 0076: SDK 配置写盘改用纯标准库 IO（撤掉 fsync 与平台分支）

## Status

Accepted（2026-12-08）

Supersedes [ADR 0039](0039-sdk-config-file-atomic-write.md) 的「文件 `fsync` 为硬要求 + 保留平台落盘原语」部分；ADR 0039 关于「不共用 `json_section.h`（SDK 公开头不能依赖内部库）」的分层结论继续有效。

## Context

- `libs/strategy_api/include/dztrader/bar_strategy/config_file.h` 曾是全仓唯一用 OS 原语写配置的头：3 个 OS 头（`<io.h>` / `<fcntl.h>` / `<unistd.h>`）、10 个平台/架构宏、一个 `#error` 平台守卫，加 8 个裸 OS 调用（`_wfopen_s` / `_fileno` / `_commit` / `fsync` / `open` / `close` / `O_RDONLY|O_DIRECTORY`）。
- 这份复杂度的唯一来源是 ADR 0039 引用的 issue #156 AC 措辞：「临时文件 + `fsync` + `rename`」。它是单张票的验收条款，不是架构评估结论。
- 平台侧 9 处配置写实现（`libs/core/.../json_section.h`、`apps/sysmon`、`apps/webui` ×2、`libs/platform/src/{auto_login,ctp_md_config,log_config,shm_config}.cpp`、`apps/ctp/td`）**全部**是纯标准库，**没有一处 `fsync`**。其中 8 处是 `std::ofstream` + `std::filesystem::rename`（tmp + 原子替换，显式 close 检查），`apps/webui/config.cpp` 只在**缺失生成默认配置**时直接 `ofstream` 写（不涉及替换既有文件，故无 tmp/rename）。全仓非 SDK 代码里的 `fsync` 只出现在 SQLite `synchronous=FULL`（数据库持久化，非配置文件）。
- 实测代价（本机机械盘 ext4，1KB 配置）：`fsync` 路径 **61.6 ms/次**，纯标准库 **0.12 ms/次**。且 `commit()` 与 `on_tick` 在同一 `pump_once` 线程上，一次 `param set` 会让行情回调阻塞 60 ms。
- 平台侧已经证明「原子性 + 写失败报错」不需要 `fsync`：`json_section.h` 用「**显式 `close()` 后再查流状态**」覆盖磁盘满/配额耗尽，避免截断文件被 `rename` 提升为正式配置。

## Decision

`config_file.h` 的落盘原语改为**纯标准库**，与平台侧同口径：

1. **写盘 = `std::ofstream` + `std::filesystem::rename`**，三段检查（打开 / flush 后 / 显式 close 后）都要查流状态。
2. **不做 `fsync`**：明确不承诺掉电持久性，只承诺「原子替换」与「写失败报错」。
3. **删除全部平台分支**：3 个 OS 头、10 个平台/架构宏、`#error` 平台守卫、`sync_parent_directory_best_effort` 一并移除。该头不再有任何 OS 依赖，凡有 C++20 标准库的 64 位平台皆可编译。
4. **`errno` 出错误消息**：`errno_clause(errno)` 换成 `stream_state_clause(std::ios_base::iostate)`；`rename` 失败仍走 `std::error_code`（标准库本来就给）。
5. **原子性依据**：`std::filesystem::rename` 在两平台上的语义都由标准规定为「目标存在则不可见地替换」（as if by the POSIX `rename`），不需要平台分支。

**为什么不用另一个方案**：

- **保留 `fsync`，把原语下沉到 `src/*.cpp`**：能把头弄干净且保住持久性，但 `config_file.h` 会从 header-only 变成「必须链接 SDK」，且与平台侧继续分叉——一份仓里两套标准。而且 `fsync` 买到的东西（掉电持久性）平台侧从来没有要求过，配置写坏了重编辑一次的代价可承受。
- **保留现状，加白名单门禁把 `config_file.h` 钉成唯一 OS 缝**：复杂度仍在，60 ms 行情停顿仍在，且「为什么 SDK 比平台严」没有技术解释。
- **共用 `json_section.h`**：ADR 0039 已否决且理由仍成立——SDK 公开头不能依赖内部库，也不该把外部 nlohmann 路径带进策略作者环境。**本 ADR 只统一「落盘原语」，不合并两份实现**：`config_file.h` 仍是整文件替换 + 不建父目录 + 拒绝损坏（平台侧是 section 补丁 + 建父目录 + 备份损坏），边界不同。

## Consequences

- 正面：`config_file.h` **自身**再无任何 OS 头 / 平台宏 / 平台守卫（平台约束仍来自它传递包含的 `data_type.h`：`DZ_API` 与 `DZ_PACK_TYPE` 需要编译器与位宽守卫，那里的守卫照旧生效）；`bar_strategy` 面不再被本头的 `#error` 锁死在 x86_64；配置写盘 61.6 ms → 0.12 ms，盘中命令不再阻塞行情回调；落盘原语与平台侧口径统一。
- 负面：**`ConfigStore::commit()` 返回后掉电可能丢配置**（`ofstream` 只到页缓存）。若将来确需掉电持久性，正确做法是把它做成平台级共享实现并全仓一起升，而不是只收紧 SDK。
- 负面：流失败的诊断粒度从 `errno=<n>`（可区分路径不存在 / 磁盘满 / 无权限）退化为符号化的流状态（`reason=badbit` / `badbit|failbit`）。这是标准库 `ofstream` 接口的固有限制；旧消息 `config sync failed` 这个 prose 一并消失（刷盘阶段已不存在，全仓 0 处引用）。
- **收敛方向（AGENTS §三.1）**：两份原子写**仍然并存**，但分歧面已从「`fsync` + 错误语义」收窄到十余行策略差异（整文件替换 vs section 补丁、建不建父目录、损坏时拒绝 vs 备份）。下一步收敛的入口是把「读整文件 → 换一个 section 或整文件 → 原子写回」抽成一份不依赖 nlohmann 来源的落盘原语，让两侧只保留自己的 document 组装逻辑；触及 `json_section.h` 的 8 个调用方时按 §三.1 例外先登记再动。
- 测试责任：`libs/strategy_api/tests/bar_strategy_config_file_test.cpp`（30 用例，5 条失败路径：tmp 被目录占住 / 父目录缺失 / 目标是目录 / **写入阶段 /dev/full（覆盖 flush 与显式 close 两段检查）** / commit 写失败状态不变）。
