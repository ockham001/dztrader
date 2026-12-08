# ADR 0077: 配置落盘原语收敛为 SDK 公共头 `dztrader/io/atomic_file.h`

## Status

Accepted（2026-12-08）

Supersedes [ADR 0039](0039-sdk-config-file-atomic-write.md) Decision 2 的「两份实现不互引」部分（分层理由保留，但收敛路径改为「共用落盘原语，各自保留 document 组装」）。

## Context

- 全仓有 **8 处**「把 JSON 配置安全写盘」的实现：

  | 位置 | 角色 |
  |---|---|
  | `libs/core/include/dztrader/core/json_section.h` | 平台唯一共享实现（`save_json_section`），9 个调用方 |
  | `apps/sysmon/config.cpp` | 进程专属 `write_json_atomic` |
  | `apps/webui/settings_controller.cpp` | 进程专属 |
  | `libs/platform/src/auto_login.cpp` | 进程专属 |
  | `libs/platform/src/ctp_md_config.cpp` | 进程专属 |
  | `libs/platform/src/log_config.cpp` | 进程专属 |
  | `libs/platform/src/shm_config.cpp` | 进程专属 |
  | `libs/strategy_api/.../bar_strategy/config_file.h` | SDK 侧 |

  ADR 0076 已把它们统一到「纯标准库 `ofstream` + 显式 close 检查 + `filesystem::rename`」这一种标准，消除了「1 个 fsync 版 vs 7 个 stdlib 版」的分叉。但**同一种实现仍被复制了 8 遍**。

- 重复的不止是落盘序列，还有两段逐字相同的逻辑：
  - **损坏备份**：`.corrupt.<秒级时间戳>` + `rename`，在 `json_section.h` / `auto_login` / `ctp_md_config` / `log_config` / `shm_config` / `webui` 共 6 处出现；
  - **字节格式**：`document.dump(2)`（2 空格缩进、不追加结尾换行）在 8 处各写一次。

- 收敛的障碍是**分层**，不是技术：8 处都只用 `<fstream>` + `<filesystem>`，纯标准库完全够用（已实测一份 28 行的独立实现编译运行通过）。但共享实现放哪一层决定了它的归属——
  - 放 `libs/core`（平台内部）：SDK 侧用不了（SDK 公开头不能依赖内部库，ADR 0020/0039），结果是「7 合 1、SDK 留 1」，仍是两份；
  - 放 SDK 公开头：8 处能真合一，但这份代码成为对外承诺面。

- **技术上已具备前提**：`libs/core` 已 `PUBLIC strategy_api_headers`，因此 8 处消费方（`dzsysmon` / `dzweb` / `dzmaster` / `dzplatform` / `libs/core` 自身 / SDK）全部能看见 SDK 的 include 目录，**无需改任何 CMake 就能用 SDK 公开头**。这与 `docs/architecture.md`「依赖方向」的原话一致：*「策略接口是底层，头文件零内部依赖。所有内部模块头文件依赖策略接口层。」*

- 关于 nlohmann 依赖曾有一处误判需要修正：`nlohmann::json` 位于**带版本号的 inline namespace**（实测类型名 `nlohmann::json_abi_v3_12_0::basic_json`）。客户用自己的版本（如 3.11.2）时是 `json_abi_v3_11_2`，与本仓 3.12.0 **不会 ODR 冲突**；`dztrader/json.h` 的两个分支都指向 nlohmann（只有版本/来源之差，没有「换用别的 JSON 库」这种模式）。因此落盘原语的签名**可以**直接吃 `nlohmann::json`，无需退化成 `std::string_view` 的纯字节接口。

## Decision

1. **新建 SDK 公共头 `libs/strategy_api/include/dztrader/io/atomic_file.h`**，提供三件事：
   - `save_json_atomic(path, const nlohmann::json&)`：临时文件 → 写全 → 三步流状态检查（打开 / flush 后 / 显式 close 后）→ `rename` 原子替换 → 失败清理 tmp。**不创建父目录**、**不备份损坏文件**（这两项是策略差异，留给调用方决定）。
   - `backup_corrupt_file(path)`：`.corrupt.<秒级时间戳>` + `rename`，失败不抛（尽力而为）。
   - `read_json_object(path)`：读 + 解析 + 根必须是 object。

   签名直接依赖 `<dztrader/json.h>`，自动继承「内置单头 / `DZTRADER_JSON_EXTERNAL`」双模。

2. **落点选 `dztrader/io/`，不塞进 `bar_strategy/`**：`bar_strategy` 是策略框架的业务命名空间，而 sysmon / webui / master / platform 都要用这个原语。放进业务命名空间等于让监控进程依赖「策略框架」。`io` 是场景词，不绑业务。

3. **8 处消费方改为调用共享原语**（本 ADR 落地原语与首个消费方，其余由 #682 接入完成），各自只保留**自己的策略**——这些差异是真实语义差异，不合并：

   | 位置 | 保留的差异 |
   |---|---|
   | `config_file.h` | 整文件替换、不建父目录、损坏时拒绝 |
   | `json_section.h` | section 补丁、损坏时备份后继续 |
   | `sysmon/config.cpp` | **建父目录**（缺失自愈）、整文件写 |
   | `webui/settings_controller.cpp` | 损坏备份 + `spdlog::warn` 记 `ec.message()` |
   | `platform/{auto_login,ctp_md_config,log_config,shm_config}.cpp` | 备份后继续（`log_config` 记 `SPDLOG_ERROR`，其余静默） |
   | `apps/master/config.cpp`（原清单外，实施时发现） | 整文件替换 |

   **签名修订**：`try_backup_corrupt_file` 的返回类型从 `bool` 改为 `std::error_code`——`webui` 与 `log_config` 需要把 `ec.message()` 记进日志，`bool` 会丢掉原因。不需要原因的调用方 `(void)` 忽略。

4. **公开面纪律**：该头进入 `libs/strategy_api/include/` 即属对外承诺面（ADR 0020 决策 2）。已有 `public_header_coverage_test.cpp` 会强制它被某个 SDK-only 探针包含，等于免费获得下游等价编译的护栏；头注释需写明「供 SDK 与平台侧共用，语义变更按公开面流程走」。

**为什么不用另一个方案**：

- **放 `libs/core`（平台内部）**：能合掉 7 处，但 SDK 那 1 处必须自己再写一份，仍是「两份实现」，且回到 ADR 0039 承认的分叉状态。收敛目标落空。
- **抽成 `std::string_view` 纯字节接口（不依赖 nlohmann）**：能把头做成零 JSON 依赖，但每个调用方仍要各写 `doc.dump(2)`，且 `read_json_object` 无法提供——合并价值少了一半，重复仍然存在。既然 nlohmann 的版本隔离机制已确认不会冲突，这个保守化没有换来相应收益。
- **让 8 处全部改用 `json_section.h` 的 section 补丁模型**：`config_file.h` 是整文件替换（`ConfigStore` 持有完整 document 镜像），`sysmon` 是整文件写，改成 section 补丁会改变它们的写回语义与失败面，属于行为变更而非重构。

## Consequences

- 正面：落盘序列（含三步检查）、`.corrupt` 备份、`dump(2)` 格式、统一的错误消息，**从 8 份变成 1 份**。将来要收紧写盘语义（例如重新引入持久化、或加强 close 检查）只需改共享头一处。
- 正面：`dztrader/io/atomic_file.h` 是纯标准库实现，**不引入任何第三方或 OS 依赖**，不改变 ADR 0076 的「不做 fsync」结论。
- 负面：`atomic_file.h` 成为对外承诺面的一部分。缓解：它只是个 60 行左右的落盘原语，语义边界清晰；CI 已有双模探针与公开头覆盖检查。
- 负面：`libs/core` 对 `strategy_api_headers` 的 PUBLIC 依赖从「仅用 `DzDate` 等契约类型」扩大到「用 SDK 的实现型头」。方向未变（架构文档本就如此规定），但耦合面变大——若将来 SDK 公开面要裁剪，这个头会被牵连。
- **收敛状态（AGENTS §三.1）**：8 处已全部接入共享原语，收敛完成。`json_section.h` 的 9 个调用方签名不变（改动仅在其内部实现），既有测试（289 个 config 相关用例）全绿作为行为不变的证据。
- 测试责任：`atomic_file.h` 需要独立的单测（落在 `libs/strategy_api/tests/`，复用 `bar_strategy_config_file_test.cpp` 的失败路径手法，含 `/dev/full` 覆盖写入段）；`json_section.h` 与其 9 个调用方的既有测试是行为不变的回归证据。
