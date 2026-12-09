# dztrader

量化交易系统（CMake + Conan 2 + Ninja + GTest / C++20，Windows MSVC + Linux GCC 13）。
单人 + AI 协作。**项目简介、特性、4 命令工作流、命令详解、部署流程见 [README.md](README.md)** —— 本文只写 README 不会写、且写错代价很高的部分。

**`write`/`edit` 已有文件之前必须先 `read` 打开它一次**——这是宿主的硬性写守卫，不满足就报 `file has not been read` / `file changed since it was read`，无法靠 codegraph 绕过（codegraph 返回的是内容等价的 read，但不满足守卫）。这是本仓最高频的工具失败（三票复盘：#246 11 次、#260 5 次、#258 1 次），批量重写（python/sed）之后尤其要重读一次再改。

**查一个符号的调用方 / 影响面 / 跨文件调用链 → `codegraph_explore <符号>`**（MCP；shell 兜底 `codegraph explore "<符号>"`）：一次返回源码 + 调用方 + 影响面，比 grep 反复追快。算概念级的——找 `strategy_id` 的语义归属、找某状态在哪定义，也走这条。单次只问一个符号族，不堆自然语言长 query。#554 实测过一次代价：一票里 446 次 bash grep、0 次 codegraph，turn 1 有 13 次连续 grep 才找到目标。

**按字面特征全仓扫描 → `git grep`**：如「哪些文件含 `std::ofstream`」「哪里有 `.corrupt.`」「谁 include 了这个头」。codegraph 按**符号名**检索，这类按**字面串**找的它给不出结果。版本控制外的东西（`.cache/`、`build/`、运行产物）它扫不到，用 `read` 或显式指定路径的 `grep`；配置、JSON schema、宏、第三方头（`json.hpp` / `third_party/ctp` 词法噪声大）同样走 `git grep` 或 `read`。（#678–#683 三票会话复盘：1 次 codegraph vs 60+ 次 `git grep`，绝大多数是字面特征扫描。）

**读契约/大文档用 `python3 scripts/contract_slice.py <stem> §N`**（`--children` 含子节、`--outline` 列大纲；无编号小节按标题名切）——**不要 `sed -n '<行号>p' docs/frame_contracts/*.md`**：契约已 105 KB 级，行号每改一次就失效。同一规则**覆盖所有 >200 行的 `docs/` 文档**（`contract_slice.py docs/agents/ticket-closeout.md §8` 也成立）。（#640–#651 复盘实测：12 票共 637 次 `sed -n`、其中 20 次直接打在契约上，而 `contract_slice.py` 只有 35 次——规则原本只写在 §六、全文 89% 处，读不到。）



---

## 一、硬门禁

违反下面任何一条都属于返工，不是"风格建议"。

### 1. `apps/ctp/md/` 生产锁定

**该目录下所有文件的改动，必须先向我说明改动内容并取得确认，才能动手。**

这条规则的原始载体（一个锁定的说明文件）已在历史提交中删除；本条是全仓**权威**记录（`CONTRIBUTING.md` 的同类表述指向本节）。不要以"顺手改一下"绕过。已由 `.opencode/opencode.json` 权限机器化：编辑 `apps/ctp/md/` 会先要求确认。

**机器守卫（#480，全宿主生效）**：确认后写标记 `python3 scripts/md_lock_marker.py write <issue>`；`scripts/push-ticket.sh` 在 diff 触及 `apps/ctp/md/` 且该标记缺失时**拒绝推送**（exit 3，逃生口 `DZ_ALLOW_MD_LOCK=1`）。标记落在 `.cache/lock/<issue>-md-lock.done`（gitignore），语义是「用户已确认这次要改 md 目录」——不判 sha，因为确认通常发生在写代码之前。

### 2. `DZTRADER_HOME` 必须指向项目内

测试/调试期间**所有** `DZTRADER_HOME` 必须指向项目内目录，禁止落到真实 home：

- **测试**：`<项目根>/.cache/test_home`，由 `CMakePresets.json` 的 `test-base` 强制注入，无需手动设置；`test.sh` / `test.ps1` 每次运行前清空重建（避免上一轮残留 shm/DB 让无关测试失败）
- **手动运行任何 `dz*` 可执行文件**（`dztraderd` / `dzweb` / `dzmd_*` / `dztd_*` / `stg_*`）前**必须显式设置** `DZTRADER_HOME=<项目根>/.dztrader_dev`；**隔离验证栈**（多栈并行 / 不碰宿主会话）可用项目内 `<项目根>/.cache/verify_home`，recipe 见 [ticket-closeout](docs/agents/ticket-closeout.md) §8
- **禁止依赖系统级环境变量**。漏设会在真实 home 目录里创建 `shm/`、`db/`、`configs/`、`flow/`、`cache/`（`.gitignore` 专门锚了这五条路径，正是因为它们一定会出现），且难以清理

唯一豁免：在 `SetUp` 内自管临时目录的测试自行覆盖该变量，不受此限。

### 3. 编译期门禁

- GCC 侧常开 `-Wall -Wextra -Wpedantic -Wconversion`（`CMakeLists.txt`）
- **`-Werror` 仅在 Release 生效** —— Debug 下告警可见但不致命，Release 自动升为硬门禁
- `-Wconversion` 是有意开启的收窄转换检查。`std::chrono duration → int32_t` 等已知噪音面按各文件既有惯例用 `static_cast` 显式收窄，**不要**为了消告警关掉这个选项
- 单文件编译检查必须用 `/Fo` 输出到临时目录，或直接用 `clangd --check`。**禁止在项目根裸调 `cl`**（会产生 `.obj` / `vc140.pdb` 污染根目录）
- **MSVC-only 失败 Linux 编译器拦不到**（Windows 头顺序、`SPDLOG_DEBUG` 编译掉致 C4101 等）：`scripts/check_msvc_hazards.py` 已接入 preflight；改 Windows 分支前先读 [build-appendix](docs/agents/build-appendix.md) 的「Windows 编译陷阱」

### 4. 只能通过封装脚本驱动构建

日常迭代只用 `setup` / `build` / `run-dev` / `clean` 四个脚本（另有 `install-artifacts.sh` 供发版用），**命令与参数以 [README.md 的"快速开始"与"命令详解"](README.md) 为准**。

**只有一个日常构建档：Release。** 无参数即 Release；`Debug` / `asan` 是显式指定的本地档，不进门禁、禁止部署（见 [ADR 0037](docs/adr/0037-release-only-build-and-install-as-sole-artifact.md)）。**不存在「config 粘性」概念**——不要去找 `.dztrader_dev/.config`，它已被删除。

绕开脚本直接 `cmake --build --preset ...` 仍被权限 deny：脚本负责构建锁、ccache 环境与 install，直调会绕过锁（两个 ninja 写同一棵树产出不可信结果）。

**agent 侧构建/测试的唯一入口是 `./scripts/gate.sh build|test`**（日志落盘、退出码正确、分命令槽留证）。人类 4 命令工作流（`setup` / `build` / `run-dev` / `clean`）仍以 [README.md](README.md) 为准，其中 `build`/`test` 由 `gate.sh` 统一驱动。**不要 `./scripts/build.sh 2>&1 | tail -N`**——管道把退出码变成 `tail` 的，构建/测试失败会被记成 exit 0 造成假绿（#465 复盘实测：后台 job 显示 `completed, exit code: 0`，输出里却是 `ninja: build stopped: subcommand failed`）。判绿看 `gate: OK` 行或 `.cache/gate/last-status-<cmd>` 槽。

**内循环按改动面选口子，不要每轮全量**（#557 复盘：一张前端票 5 轮门禁白花 ~23 min；#656–#659 复盘：只 #658 一票的 7 次全量构建就白付 ~46 min）：

- 只改前端：`./scripts/gate.sh frontend`（~55s，前端五件套；收尾 `preflight` 已含同一份）。
- 改头文件 / 单模块：`./scripts/gate.sh build --target <target>`——target 名 = 模块前缀 + 测试源文件名去 `.cpp`（保留 `_test`），命名规则见 [ticket-closeout](docs/agents/ticket-closeout.md) §2；实测同一头文件改动全量构建 363–423 s/次，定向 3 个测试 target **4 s**。
- 只验某个 lib 的用例面：`./scripts/gate.sh test --test-name "<regex>"`（本仓 `gate test` 是 4815 个用例的全量；#640–#651 复盘实测：12 票跑了 38 次全量 `gate test`，其中 #646 只是 schema 声明搬迁、#640 只是单函数改名——两票的真实验证面只是三个 ctest 目录，全量每次白付 ~180 s）。
- 局部检查：`./scripts/gate.sh preflight --only "<step>"`（部分运行**不写**放行槽位，只供内循环；整轮 `preflight` 只在收尾跑）。

内循环之后**收尾仍必须整轮 `gate build` + `gate test` + `gate preflight`**。

三条容易漏的附带事实：

- **`clean` 会删掉 `build/` 与 `install/` 以及 `.dztrader_dev/`**，下次需重新 `setup`
- `run-dev.sh` 与 `run-dev.ps1` **都有** stop 能力（`--stop` / `-Stop`）
- 同一 worktree 的 build/test 共用一把锁；看到 `waiting for build lock` 是正常的串行等待

**`build/` 是中间产物，禁止直接运行。** 运行、部署、打包一律从 `install/<plat>/<arch>/Release/` 取（唯一产物源）。Debug 产物永不部署，`run-dev` 在 Debug 下会打印 `=== DEBUG BUILD - 仅本地调试，禁止部署生产 ===`。

**两条例外**：

- **（#514）** 宿主 dev 栈占用 `install/` 时，可按 [ticket-closeout](docs/agents/ticket-closeout.md) §8 的隔离验证栈 recipe 把 `build/` 产物暂存到 `.cache/verify_run/` 运行——仅本地实机验证，不部署、不作为交付产物。
- **（#561）验证工具可从 `build/` 直接取用**：`dz_live_cli`（实机帧注入）与 `scripts/smoke-live.sh` 是**验证工具**，不是可交付进程——刻意不 `install`，因为进 `install/` 就等于进了部署包。它们只从 `build/<plat>/<arch>/<cfg>/` 运行，配合隔离验证栈使用。判据：只读/只写本地验证栈的 SHM 与 DB，不参与生产运行。

### 5. 禁止直接 `npm run build`

改前端后必须走 `build` 脚本（底层 cmake target `dzweb_frontend`：`package-lock.json` 变化时才安装依赖（门控脚本 `scripts/npm-ci-if-needed.cmake`），随后 `vite build` → 复制到 `${DZ_OUTPUT_DIR}/web`）。

直接 `npm run build`（已由权限 deny）的产物只落在 `frontend/dist/`，而 `dzweb` 加载的是 `build/.../web/` —— **UI 不会更新**，且没有报错。

用户验证 UI **永远访问 8080**（`dzweb.exe` 的 drogon HTTP 服务器，托管静态文件 + `/api` + `/ws` + `/health`）。5173 只是 vite dev server，仅在需要前端 HMR 时作为例外。

### 6. 配置文件不提交模板

配置文件一律由进程在缺失时**自动生成默认配置**（参照 `dztraderd.json` / `webui.json` 先例）。**仓库不保留 `*.example` 模板文件。**

### 7. 帧契约与 UI 协议

`docs/frame_contracts/` 是帧协议与 frontend↔dzweb 协议的**唯一语义真相源**。**先读 [general.md](docs/frame_contracts/general.md)（总则）**，再按需读各主题契约（目录地图见 [frame_contracts/README.md](docs/frame_contracts/README.md)，文件无编号）。

跨契约引用格式为《帧契约：\<主题\>》§N。**禁止以行号引用契约。**

> **权限机器化的生效范围**：`.opencode/opencode.json` 里的 permissions / deny（`apps/ctp/md/` 改前确认、直调 cmake / `npm run build` deny 等）只在 **opencode** 会话生效；DSH 等其它 agent 宿主没有这层机器约束，依赖宿主 approval policy + 本文件自律。**规则强度不变**——"没被权限系统拦住"不等于可以破例。

---

## 二、架构不变量

这 7 条是**代码的前置条件**，无法从代码或 git 历史推导。改动前必须理解，违反会产出"能编译、测试也过、运行时静默出错"的东西。

1. **一个策略一个进程**，提供 c / c++ 接口（Python 绑定规划中，尚未实现）
2. **一个行情源一个进程**
3. **一个交易接口一个进程**，同接口多账户同进程
4. **主进程**负责启停子进程、管理共享内存
5. **前后端分离**，后台可无 UI 运行，前端支持 Qt 和 WebUI
6. **共享内存 = 内存文件映射，不是环形缓冲区。** 文件持续增长，定期删除旧文件，**单文件序号只增不减**。默认心智模型（共享内存 IPC → 环形队列）在这里是错的，不要"顺手优化"
7. **核心路径极致性能（30μs 目标），7×24 运行**

> 第 6 条曾因内存预热被误改（见 `docs/adr/0006-shm-no-memory-warming.md`）。

---

## 三、方案收敛（硬规则）

1. **同一能力不允许两套实现并存超过一个提交周期。** 举棋不定时：写 ADR 选一个，另一个**立即删除** —— git 历史就是后悔药，不留尸体
   - **例外：复用成本高时可新建，但必须当场登记收敛方向。** 判据：让旧实现可复用需要**触及 >2 个既有测试文件**或**改变既有对外行为**。此时允许新建实现，但必须在票正文里写明「两份实现的分工 + 收敛成一份的方向」，且**下一张动这块的票必须先收口**。不得只是"两份都留着"。实测例：#524 的 `TdAutoLoginPanel` 与 `marketSources/ScheduleManager`（后者绑死 `useMarketSourcesStore`，泛化会改行情侧 3 个测试文件）——收敛方向是把时段编辑器抽成无 store 依赖的纯展示组件（`props` + `emit`），两边各自接 store
2. **接口/协议只有一个真相源**（帧契约目录、类型头文件）。新实现**先改契约再改代码**（`general.md` §11.3 变更 checklist）
3. **删除旧方案前：全仓 grep 确认无引用。** 删除本身值得记录时，作为对应 ADR 的 Consequences
4. **收敛「N 处同型实现」时，清单先用 `git grep -l <特征>` 枚举出来，再写进票/ADR。** 人肉回忆清单必漏。实测三连（#678/#680/#682）：每次「其余 7 处／8 处」都在实施时发现还有第 9、10、11 处（`apps/master/config.cpp` 的 `remove_webui_section`、`master` 与 `webui` 的 `generate_default_config`），每漏一处就是一轮返工：改 ADR Amend + 重查 + 多一次审查轮次。判据：**先 grep 出全集 → 人工标注哪些在范围内（这才是判断）→ 把全集与标注一起写进正文**，而不是先写数字再撞见漏项。脚本替代不了人工分类（`std::ofstream` 3 个命中里 shm 页文件与锁文件都不算配置写），但能保证起点是全的
5. **发现文档与代码漂移：以代码/契约为准，当场修文档，随同一次提交**，不留"以后再说"

**仓库（含其 GitHub Issues）是唯一记忆。** 决策落 `docs/`（ADR / 契约 / 文档），设计与计划落 GitHub Issues（见「标准开发循环」）；不做工具私有 plans。工具目录只有 `.opencode/`；其他工具的历史产物归档到 `docs/plans/`（前缀 `legacy-tool-`）。

### ADR（架构决策记录）

**何时必须写**（任一条件满足）：

- 方向性改变：如"订阅请求由 master 转发改为策略直发行情进程"这类协议/拓扑变化
- 两套方案取舍：犹豫不决、或已并行实现过的能力
- 不可逆/高成本变更：删除模块、契约编号变更、帧布局变化、构建系统迁移

**写法**：`docs/adr/NNNN-<slug>.md`，编号**只增不回收**。模板 = Status / Context / Decision / Consequences，外加需要时的 Supersedes 段（参考 0002、0003 的实际结构）。Decision 必须写明**为什么不用另一个方案**；20 行内讲清，超过说明决策不聚焦。

**约束**：一经 **Accepted 不修改** —— 新的推翻写新 ADR，旧 ADR 加 Supersedes 引用。契约重编号的 old→new 映射见 ADR 0003。历史文档（`docs/specs/`、`docs/plans/`）不改。**唯一例外**：修正失效链接指向与错别字（随提交说明，不改决策内容）。

**机械守卫（#687）**：`preflight` 的 `adr immutability` 步（`scripts/check_adr_immutable.py`）对 base 上已存在的 `docs/adr/NNNN-*.md` 按二级标题切段——只有 `Status` 段不检查（Supersedes 引用写在那里），其余段**只拦删除行**，纯追加放行；文末**新增** `## Amend (#<issue>)` 属纯追加故放行，改**已存在的** Amend 段中的行同样会红。判据与豁免（文件内 `<!-- adr-immutable-exempt: <理由> -->` / `--allow-text-only`）只维护在脚本的模块注释里，这里不抄副本。变更一律写进文末新的 `## Amend (#<issue>)` 段（先例：ADR 0006 / 0010 / 0051 / 0077）。

---

## 四、代码约定

摘要。命名以**现有代码为准**（代码库自身一致遵循）。日志格式（`scripts/check_log_format.py`）与 clang-format 格式检查均已接入 CI（linux job）；本地预检命令见 [docs/development-checklist.md](docs/development-checklist.md) 的 C 段。构建与跨平台的外围细节见 [docs/agents/build-appendix.md](docs/agents/build-appendix.md)。

### 命名

- 文件名 snake_case；头 `.h`，源 `.cpp`
- 头文件保护 `DZTRADER_<路径>_<文件名>_H_`
- C 接口（`dz` 前缀，`DZ_API` 导出）：函数 `dz_`+snake_case；typedef/struct `Dz`+PascalCase；宏/常量 `DZ_`+UPPER_SNAKE_CASE
- C++（`dztrader` 命名空间内）：类/结构体/枚举类型名/模板参数 PascalCase；函数与变量 snake_case；**class 成员 snake_case + `_`**；常量 UPPER_SNAKE_CASE；unscoped 枚举值 = 类型前缀+PascalCase，`enum class` 枚举值 PascalCase
- Internal 命名空间：翻译单元内部用匿名命名空间；需跨 TU 共享时用 `<文件名>_internal`（≤3 级）—— **不要自造 `helpers` / `detail` 之类**
- **头文件引用**：项目内部、以及策略接口的**源文件** → `#include <dztrader/common.h>`；策略接口的**头文件** → `#include "common.h"`

### 日志与异常

- 注释风格：**doxygen**
- **所有**错误描述 / 异常消息 / 日志文本：**小写开头、无句号、全英文**
- 格式：`prose | k=v k=v`。key 全小写下划线分隔；值含空格/等号/引号用双引号（`error="disk full"`）；ID/数字/枚举不加引号（`order_id=12345`）。**自由文本 key 由 `check_log_format.py` 的 R6 强制**（`error`/`err`/`detail`/`msg`/`exception`/`what`/`text` 一律 `k="{}"`），扫描面含 `apps/` + `libs/` + `strategies/`（#215）；`reason`/`name`/`path`/`value`/`message` 等两类用法混用的 key 不在机械规则内，需人工判断（边界与证据见脚本 `FREE_TEXT_KEYS` 注释，#266/#215）
- **禁止单引号包裹占位符**：错 `"user '{}' fail"`，对 `"user fail | user={}"`
- **禁止多行 `===` banner**，必须合并为单行 `prose | k=v`。**禁止中文**（含函数名、变量名）
- 非性能路径用异常，日志作为最终输出。`Exception ──catch──→ LastError::set()`（C 接口边界，**无日志**）/ `──→ spdlog`（平台代码，无 LastError）
- 提交前跑 `./scripts/gate.sh preflight`（**覆盖清单的唯一真相源是脚本自身的 `run_step` 行：`./scripts/preflight.sh --help` 直接打印全部步骤名与数量**——查清单直调原脚本，经 gate 会被 tail 截断；文档不逐项手抄，#289 AC7；与 CI 同源）；**纯文档/脚本票加 `--c-only`**（与 CI 的 `ci_scope.py` fast 路径同口径：跳过前端五件套 ~50s；#492 纯文档票跑了 5 次 full preflight）；不要直调 `preflight.sh` 跑门禁再接 `| tail`（管道吞退出码，#495 实测假绿）；日志违规用 `// NOLINT(log-format)` 豁免

### 跨平台

仅 64 位，Windows x86_64 / MSVC 与 Linux x86_64 / GCC。策略接口（C API）不在此限制内。

非上述组合**必须 `#error`，禁止静默回退**（`((void)0)` 之类）。完整 `#if` 模板见 `docs/agents/build-appendix.md`。

---

## 五、工作方式

### 改动纪律（按此优先级）

1. **外科手术式改动。** 只碰必须碰的；不要"顺手改进"相邻代码、注释或格式；不要重构没坏的东西；匹配现有风格。**发现无关死代码只提示，不删除**；只清理**你自己**的改动造成的孤儿（多余的 import / 变量 / 函数）。判据：每一行改动都能直接追溯到用户这次的请求
2. **先说假设再动手。** 不假设、不掩饰困惑。多种解释时**全部列出**而不是默默选一个；有更简单的方案就直说；不清楚就停下来问
3. **发现文档与代码漂移：当场修文档**（见第三节收敛规则 5）
4. **源码改动优先 `edit`/`write`**：批量重写（python/sed）后必须重新读取再改；常规路径不要用 `sed -i` / heredoc 直接写 `libs/`、`docs/`
   - **动作级一条（#633 C4）**：批量替换（python `str.replace` / `sed -i`）**必须逐条 `assert old in s`**——命中不了要炸，不能静默 no-op。逐条 assert 写在同一处批量脚本里，别指望事后 `git diff` 发现。**review 定点修复（改 1–3 处、已知道具体位置）用 `edit` 工具**（失配会报错），不要用 python/sed。#627 实测：clang-format 早已把 TearDown 折成单行，python `replace` 两处 `old` 未命中且无 assert → 静默 no-op → 交付一轮假修复 → Windows CI 红 14 用例 + 多一轮排障

### 日常工作流（单人 + AI 协作）

1. **开工前必读**：本文 → [docs/README.md](docs/README.md)（文档地图与冲突裁决规则）→ 相关帧契约（先读 `general.md`）→ `.cache/handoff/` 里**含本票号的交接**（上一会话的环境事实与验证 recipe；其中的环境断言先复核再信，以 issue 为准）
2. **每票 1–2 个提交**（实现 + 审查收敛）：冻结审查后只 push 不 amend；提交前门禁绿。提交信息**中文**，前缀 `fix:` / `feat:` / `refactor:` / `docs:` / `test:` / `chore:` / `perf:` / `style:` / `build:` / `ci:`，标题 **≤72 字符**（`scripts/check_commit_subject.py` 强制；#468 实测 91 字符被拒、改写后重提）。**票号必须写进作用域**（`fix(#246): ...`），不要写 `fix: #246 ...`——后者是 GitHub 的 closing keyword 形态，PR 合并即提前关掉 issue，使关闭评论被静默丢弃（同脚本 R3 强制，见 [ticket-closeout](docs/agents/ticket-closeout.md) §6）
3. **push 前自检**：见 [docs/development-checklist.md](docs/development-checklist.md) 的 C 段（权威且更全 —— 含 `type-check` / `lint` / `lint:css` / 契约 Freshness 门禁）。同一波内 PR 开完即可继续下一票的只读准备，CI 结果在自然断点或波末统一收；**本票合并前、开新波前 CI 必须绿**；**CI 红先修红，不叠加新改动**
4. **大改动先写文档**：spec 设计 + plan 实施计划（checkbox 制），我确认后再实现
5. **收尾**：工作区保持干净（运行产物已 gitignore；临时诊断脚本要么通用化提交、要么删除）。每波改动结束 `git status` 干净 + `git log` 可读 + CI 绿

### 标准开发循环（mattpocock 技能链路）

**流程细节见 [docs/agents/dev-loop.md](docs/agents/dev-loop.md)**（7 步全序列、上下文纪律、备选入口、维护节奏）。本节只写 agent 必须当场判断的两件事。

**停点：`to-tickets` 拆完即停。** 本会话到此为止，实现各自开新会话跑 `implement`。理由见 dev-loop 的「上下文纪律」。

**为什么这条要单独强调**：主循环里 `grill-with-docs` / `to-spec` / `to-tickets` / `implement` / `retro` 五个技能的 `SKILL.md` 都是 `disable-model-invocation: true`——**只有用户敲斜杠命令才会加载，agent 无法自行调用**。用户没敲时，agent 的合法动作是**停下来告诉用户该敲哪个命令**，不是照着 read 出来的 SKILL.md 手工硬做完整条链路。

**曾经尝试过机器守卫，已撤回（#535）**：写过 `scripts/check_flow.py` 在 pre-push 上判定「改了实现类文件却没有该票的 spec/ADR 证据」，两轮审查实测**误拦 79% 的真实工单**（38 张实现票只放行 8 张）——因为本仓的 spec 在 GitHub issue 里，而 pre-push 是离线的，本地只剩 ADR（只覆盖有架构决策的票）和 `[spec]` commit 标记（本仓 0 次使用）。假告警会把 `DZ_ALLOW_FLOW=1` 逼成日常。**这条规则只能靠 agent 自律 + 本段的机制解释，没有机器兜底。**

### 组合变更的特别提醒

- **跨进程协议改动**：先改 `docs/frame_contracts/` 契约，再按 `general.md` §11.3 checklist 逐项同步（platform 头文件、帧号登记、dzweb 领域服务、前端、测试）。契约定稿后**实现以契约为准**
- **涉及 `apps/ctp/md`**：见第一节硬门禁 1，改前必须先问我
- **帧/契约编号一经发布只增不改**（ADR 0003）

### Worktree 与 Git 禁令

- worktree 由 `create_worktree` 建在 **`.agents/worktrees/<branch>`**（实际约定；`.worktrees/` 是历史路径，目录若存在同样受 `.gitignore` 保护）。手动建 worktree 时沿用 `.agents/worktrees/<branch>`：`git worktree add .agents/worktrees/<branch> -b <branch> main`（#316 AC5）
- **`create_worktree` 的 `name` 必须写完整分支名（含 `/`）**：`name: fix/issue-411-today-position` → 分支 `fix/issue-411-today-position`、目录 `.agents/worktrees/fix/issue-411-today-position`。工具描述的「hyphens」示例只保证目录能建出来；写成 flat 的 `fix-issue-411-today-position` 在 #411 时一路拖到 **pre-push** 才被拒（到收尾才发现）。现在 Linux 的 `setup.sh` 开头就会早检并打印修复命令（判定在 `scripts/check_branch_name.py`）；已建错用 `git branch -m fix/issue-<n>-<slug>` 改名（worktree 目录可不动）。
- worktree 内**需重新跑 `setup`**（conan 缓存按 git common dir 共享：`~/.conan2` 只读时 `setup.sh` 自动回退到**共享**仓库 `.cache/conan2`（跨 worktree 复用，播种加 flock），见 [build-appendix](docs/agents/build-appendix.md)）
- **前端依赖不能跨 worktree 共享**（与 conan 缓存相反）：worktree 里跑 `cd apps/webui/frontend && npm ci`（约 1 分钟）。**禁止 `ln -s` 指到主仓的 `node_modules`**——`npm ci` 会先删内容再重建，删的是**符号链接目标**里的东西，等于静默清空主工作区依赖（#471 实测 299 个包归零、破坏面跨会话）；`npm-ci-if-needed.cmake` 与 `preflight` 都会硬拒并提示本地安装
- **并行波（同一时间多个 ticket）必须一票一 worktree**；禁止在共享工作区同时改两条线。**同一时间只有一条线时不建 worktree**——直接 `git switch -c <branch>` 在当前工作区做：worktree 每个都是冷构建（≈17 min/个），#495/#496 串行却各建一个，多付 34 min（同波共享工作区的 #497 首构建仅 181s）
- **写作用域不重叠的票对应当并行**（#670）：上面两条约束的是「并行时怎么建 worktree / 上限几条」，本条回答「什么时候该拆成并行」。判据 = **两票的写作用域（`git diff --name-only` 预期集合）不相交**且**互不在 `blocked_by` 链上**——满足就在波次计划里标 `∥` 并各起一个 worktree；不满足就串行。**典型可并行**：纯文档票 ∥ 任何代码票（#640–#651 实测：12 票严格串行 16.8 h，其中 #651 纯文档票 1.7 h 完全可以被 #650 吸收）、两个不同 `libs/*` 的子票（#640 改 `libs/strategy_api` ∥ #641 改 `libs/marketstore` 无需互相等待）。**典型不可并行**：同一 lib 的表数组/版本常量改动（#645 降表 ∥ #646 迁声明会互相打架）、同一份契约的三处修订（#651 的三份契约必须一次改完，拆开就是改三遍）。判不准时的默认仍是串行——并行错一次（构建互踩 + 超时用例假红）比串行多花的墙钟更贵。
- **8 核机器同时最多 2 条实现线**（#633 C8）：本波 #623/#624/#625 在 60 s 内先后启动、3 条 gate/构建同时抢一台 8 核 / 15 GB 机器，冷首建实测 599–1844 s（AGENTS 基线 ~17 min，实测 1.5–1.8×）。>2 条除了拖慢构建，还会引入**绝对超时用例假红**——`wait_for(1000)` 这类 1 s 级等待在 `libs/` 下有 11 处（`libs/shm` 9 处、`libs/platform` 2 处），#624 实测 `PlatformFrameWriterTest.WriteExtJsonNotifiesSubscriber` 在一次全量 `gate test` 中偶发超时、隔离与复跑均绿。第 3 条以后排队，不要并行起第 3 个 worktree 构建
- **共享工作区只允许当前票的 WIP**：收尾最后一步 `git switch main && git pull --ff-only`，并让 `git status` 除**已登记的并行线**外干净；把工作区留在 feature 分支就结束会话 = 直接阻塞下一条线（本波 #91→#92）
- **跨会话（>1 个会话）不提交的文档批次**：开 `docs/*` 分支提交/推送，或移出共享工作区；不要让未提交 docs 长期占着 `git status`（本波 ADR 0026–0030 从 10-22 挂到 10-23）
- 分支名 `^(feat|fix|docs|test|chore|ci|refactor|perf|style|build)/issue-<n>-<slug>`（**两处守卫、两种粒度**：`setup.sh` 开头按完整约定早检，判定在 `scripts/check_branch_name.py`；`.githooks/pre-push` 只用 `^(feat|fix|…)/` 前缀白名单兜一道——类型集合两处同步，`setup` 的检查器有 unittest 钉住）；push 前跑 `./scripts/check-push-scope.sh <issue>`，确认 `@{u}..HEAD` 只含本票 commit
- **禁止裸 `git stash pop`**（#424 AC3）：stash 是 **repo 级、跨 worktree 共享**的，裸 pop 弹的是栈顶——可能是几天前另一条线的产物。先 `git stash list`，按 `stash@{n}` 的 message / 分支确认身份再 `git stash pop stash@{n}`；反向验证（拿旧版本跑一遍）优先 `git show <ref>:<path> > /tmp/...` 或临时 worktree，**不用 stash + checkout**。#411 实测：无条件 `git stash pop` 弹出了 2026-11-15 的 `fix/issue-322-dirty` stash（6 文件 +78/−20），污染了 worktree，收尾报告还把它写成「内容重复的 stash@{0}」。**串行波（无并行线）里不需要任何回滚机制**：整段时间只有本票 WIP，改错了直接 `edit` 改回、或 `git show HEAD:<path> > <path>` 取回原版；`git reset --hard` / `git stash` 在这里只会把「改回一个文件」升级成「动整个工作区」。#640–#651 实测：#642 出现过 `git reset --hard <sha>` + `git branch backup/pre-adr-rewrite` 的整套备份仪式、#642 还有一次 `git branch -D` 被沙箱拦——那一票从头到尾只有一条线，这些动作净收益为零。
- **被安全网 BLOCKED 的调用零副作用**（#424 AC3）：CC Safety Net 拦下的是**整条命令**（含 `&&` 前段），所以「前半段已经执行」是错觉——不要去清理它的假想副作用。#411 的 `git stash push … && git checkout <sha> -- …` 整条被拦，agent 却接着 pop 了 stash；正确动作是原样重跑（换成被允许的安全形态）或换路径，不是补救。
- 多终端可在不同 worktree 并行；**禁止同一 worktree 同时操作**
- 合并前确认共同祖先：`git merge-base main HEAD`，无则 cherry-pick
- **本地 git hooks 由 `setup` 自动安装**（`core.hooksPath=.githooks`；安装前 `setup` 会确认 `.githooks` 存在）：pre-commit 由 staged 文件触发——clang-format 校验 index 内容，staged `apps/`/`libs/` 的 C/C++ 翻译单元跑 `check_include_hygiene.py --files`（找不到编译数据库时打印提示后跳过、不阻断），日志格式与 docs links 为工作区全仓扫描；pre-push 拦直推 main、非快进、非白名单分支名与 tag，并按分支票号跑 `check-push-scope`；**按票型**拒绝「当前 HEAD 上失败的门禁」（读分命令槽 `.cache/gate/last-status-<cmd>`：代码票要 `build`+`test`、纯文档/脚本票要 `preflight`，`ledger` 永不参与放行；HEAD 不符/缺失只警告，逃生口 `DZ_ALLOW_RED_GATE=1`，判定实现在 `scripts/gate_status.py`）。hooks 是快速护栏，**不能替代** `preflight` 与 CI。
- **收尾与开票各只有一个入口**（#617；机器守卫 = `scripts/closeout.sh` / `scripts/issue-create.sh`）：
  - **收尾只允许 `./scripts/closeout.sh <issue> [--pr-body-file <path>] [--review-axes standards,spec]`**：一条命令串行「票级台账(R4/R6) → 合并授权解析 → 工作区/分支/PR 守卫 → 验证标记 → push → PR → arm auto-merge」，任一步失败立即中止并给补救文案；`--dry-run` 只打印动作、`--no-merge` 只到 PR；可重入（已有 PR 复用编号、已 arm 跳过、分支无新 commit 跳过 push）。它内部复用 `push-ticket.sh`（scope + 双轴标记 + md-lock + push）、`pr-create.sh`（标题/正文守卫）、`check_ledger.py --issue`（R4/R6 与授权）。**不要手工串这三步**——`git push` / `gh pr create` / `gh pr merge` 绕过任一道守卫正是 #297 / #495 / #574–#588 的违规成因；closeout 故障时才单独跑组件脚本，并在报告里写明原因。
  - **开票只允许 `./scripts/issue-create.sh`**：`gh issue create` 前校验正文有**非空 `## 拍板记录` + 至少一条 `- [ ]` AC**（与 R4 同口径），缺则拒绝并打印模板；`--label` / `--parent` / `--blocked-by` 原样透传。非实现类 issue（wayfinder 地图 / 票）用显式 `--no-guard` 跳过守卫（见 [issue-tracker](docs/agents/issue-tracker.md)「wayfinder」）。规则口径见 [triage-labels](docs/agents/triage-labels.md)「拍板闭环」。
  - **合并授权只有一种来源**：issue `## 拍板记录` 的 `- **合并授权**：auto|manual`。`auto`（CI 绿 + 双轴审查通过即合并关单）是**默认形态**，closeout 建完 PR 即 `gh pr merge --auto --squash`，GitHub 在 required check 全绿后自动 squash 合并、人不必守着（撤回 `--disable-auto`）；`manual`（「先不合并，PR 留给我审」）与 `--no-merge` 只建 PR、不 arm。仓库已开 `allow_auto_merge`（#617 实测 true）；未开时 closeout 以 exit 3 给可操作错误，不静默降级为人工等待。授权必须**建票时**写进正文——缺 R4 时**开工前问一次**（用户刚发 `/implement #NNN`，在线概率最高）或补写该段，**禁止拖到 PR 创建后再问**（#617 复盘：夜间四票空等 45.7 ks = 74% 墙钟）；开工检查用 `python3 scripts/check_ledger.py --issue <n>`。
  - **免逐次确认**：把本票 commit push 到符合命名约定的 feature 分支、`-u` 建上游、创建/更新 PR、重跑 CI。前置：本票门禁绿（代码票 `gate build/test`；纯文档票 docs links / `preflight --c-only`）、`check-push-scope` 通过、一轮 review 的修复合并为一次 push。
  - **分支清理（#633 C5，改前是错的）**：远端分支由仓库设置 **`delete_branch_on_merge=true` 在合并时自动删除**，所以合并后**没有**「删远端分支」这一步要做、也**不要**执行 `git push origin --delete <branch>`——本波 #624/#626 各 1 次该命令被 DSH 沙箱的 CC Safety Net 按 `git.push-delete` **BLOCKED**，纯白耗调用。正确动作只有一条：合并后 `git ls-remote --heads origin <branch>` **复核输出为空**即完成。本地分支用 `git branch -d`（**`-D` 被 `git.branch-force-delete` 硬拦**，squash 合并下 `-d` 又必然报 `not fully merged`，可行路径见 [ticket-closeout](docs/agents/ticket-closeout.md) §7 的 `update-ref` 备份 + 删 head）。
  - **仍需确认**：手工合并 PR 到 main（closeout auto-merge 是预授权形态、不在此列）、删除非本票分支、打 tag（opencode 会话里 `gh pr merge` / tag 为 ask；DSH 等宿主靠本规则人工确认）。

  - **main 的 required check 是 `CI gate (required)`（#596，已 apply）**：由 `ci.yml` 的 `ci-gate` job 上报，是唯一 required 上下文；判定规则在 `scripts/ci_gate.py`（矩阵 + `--selftest`），三处定义（脚本矩阵 / `ci-gate.needs` 与 `name` / ruleset 的 required context）由 `scripts/check_ci_gate_wiring.py` 在 preflight 里机械校验。它**不是**直接 required 上游 job——因为 GitHub 把 `skipped` 也算通过，直接 required 会让「job 被跳过」与「job 通过」不可区分。它判红时**不要用 admin 绕过**：红意味着某条验证面没跑成。
  - **禁止**：直推 main（pre-push + ruleset 双重拦截）、force push（pre-push 非快进拦截 + `.opencode` deny；ruleset 拒非快进）。应急逃生口 `DZ_ALLOW_MAIN_PUSH=1` / `DZ_ALLOW_FORCE_PUSH=1` / `DZ_SKIP_HOOKS=1` 只在真故障时用，用完在报告里写明；其中直推 main 的逃生口还需临时禁用 ruleset（`bypass_actors=[]`，admins 也无绕过）。

### 本机沙箱（DSH）

- **等 CI 只允许 `./scripts/wait-ci.sh`，禁止手写 `gh api actions/runs` / `gh pr checks` 轮询**（#618 复盘，实测代价见 [ticket-closeout](docs/agents/ticket-closeout.md) §8）。等待用后台作业跑 `./scripts/wait-ci.sh --pr <n>`（`job_output(wait=true)` 取结果；不要 `sleep` 轮询、不要 `gh run watch`）；**`--pr` 在 CI 绿后默认继续等到 PR 真合并**（#633 C3：已 MERGED → 报 MERGED；仍 OPEN 且 armed → 等一轮、未合并重 arm 一次再等；最终报 MERGED 或明确「仍未合并」提示。只想确认 CI 绿、合并之后手工处理时加 `--no-await-merge`（或 `WAIT_CI_AWAIT_MERGE=0`）退回旧行为）；单次快照用 `--status`（0 绿 / 1 红 / 2 错误 / 3 仍在跑，**`--status --pr` 另打一行 `merge_state=`**（OPEN/MERGED/CLOSED + armed + mergeStatus），不再需要裸 `gh pr view` 轮询）；**job 级信息用 `--status --jobs`**（逐 job 的 name/status/conclusion/耗时/当前 step/失败 step——不要再手写 `gh api runs/<id>/jobs`）；刚 push 完的竞态用 `--new-run`（按 head commit 取 **ci.yml** 的 run，不命中旧 run / 不误命中其它 workflow）。**CI 红用 `./scripts/ci-log.sh <run-id>` 定位**：artifact 证据覆盖的 job 走快路径，未覆盖的自动回退 job 日志（先给失败 step，再给失败用例段）；`--json` 供 agent 消费；**exit 0=绿 / 1=找到失败证据 / 2=参数或环境错误 / 3=inconclusive（查不到证据，不是成功）**。**不要** `gh run view --log` / `gh api jobs/logs`（Windows 日志可达数十 MB，#494 实测连续超时 ~25 min）。
- **判定 CI 红是 flaky 后要重跑，用 `./scripts/wait-ci.sh --rerun-failed <target>`**：裸 `gh run rerun --failed` 在 run 仍未结束时报 `cannot be rerun; This workflow is already running`（#557 实测，白等一轮）。该子命令把「等 run 结束 → 只重跑失败 job → 继续等结论」串成一条命令。**rerun 绿 = flaky 确认**：登记到 [flaky-tests](docs/agents/flaky-tests.md)（判定口径、登记格式与二次复发的处置只在该文件维护；#656 曾为一个无关的 Windows 用例白付两轮 31 min）。
- **flake 取证 / 单 job 重跑用 `--evidence` / `--rerun-job`，禁止手写 gh 轮询 + sleep**（#710，来源 #694 复盘）：`--evidence <pr|run> [--attempt N] [--json]` 是**只读**快照，一次输出可贴 issue/PR 的 Markdown 表（run/head/attempt、每 job 的 job databaseId/conclusion/起止/`ran`/失败 step + `gh run rerun <run> --job <id>` 命令）；`--rerun-job <job-name> --pr <n> [--times N]` 负责**重跑已绿 job**（`--rerun-failed` 只重跑失败 job，flake 确认/复现要重跑已绿 job），自己等 run 结束、取当前 attempt 的 job id、逐次记录结论（连续 N 次全绿 / 第 k 次红）。#694 实测手写 `gh run view`×7 + `gh api .../jobs` + `gh run rerun --job`×3 + `sleep`（13 次调用、1 次被 GitHub 拒、取证约 31min）——不要再走那条路。
- **`job_output(wait=true)` 有宿主侧等待上限**（上限值随宿主配置，以实际返回文案为准）：等可能超过 10 分钟的作业按分段循环等，**分段方法与「为什么必须分段」只在 [ticket-closeout](docs/agents/ticket-closeout.md) §8**（唯一详述处，此处不重复）；判断是否还值得等用 `wait-ci.sh --status`。
- **每个 bash 调用是独立 PID namespace**：跨调用 `ps`/`pgrep` 看不到宿主栈与兄弟调用的进程（为空 ≠ 没在跑）。验证栈用 `run_in_background` 作业持有生命周期、收尾 `job_kill`；杀本沙箱进程用 **`pgrep -x`**（`pgrep -f` 会命中自身命令行）。细节与隔离栈 recipe 见 [ticket-closeout](docs/agents/ticket-closeout.md) §8（唯一详述处）。
- **仓内搜索用 `git grep`**（只扫版本控制内的文件，天然跳过 `build/`、`install/`、`.cache/`）：`grep -rn --include=*` 全仓跑会扫到编译产物与缓存（#253 实测单次 131.8s、`find .cache` 94.2s）。要搜运行产物再显式指定 `.cache/` 路径。
- **改报单/撤单字段组合的票，收尾跑一次真柜台冒烟**：`./scripts/gate.sh smoke-live`（不在 CI/preflight；前置不满足 SKIP，`DZ_SMOKE_LIVE_STRICT=1` 硬失败）。单测只能证明「代码符合预期」，证明不了「柜台接受这个请求」——#559 的限价单组合缺陷存活数月而 CI 全绿。细节见 [ticket-closeout](docs/agents/ticket-closeout.md) §8。
- **门禁判绿看 `gate: OK` 行或分命令槽**，不要只看 shell 退出码（`wait-ci.sh` 例外：退出码即 CI 结论，别接管道）；管道口径见 [ticket-closeout](docs/agents/ticket-closeout.md) §2、槽位读法见 §8（各自唯一详述处）。
- **`/tmp` 不跨 bash 调用**：每次调用是独立命名空间，上一调用写的 `/tmp/xxx` 下一次读不到（#541 实测写两张 issue 正文到 `/tmp/*.md`，紧接着 `gh issue create --body-file` 报 `no such file`，只能整份重写 159 行）。**跨调用要用的临时文件一律写仓内 `.cache/` 子树**（gitignore、可跨调用、可跨会话）；`/tmp` 只用于「本次调用内用完即弃」。缓存回退、权限 preset、`.cache/handoff/` 约定见 [ticket-closeout](docs/agents/ticket-closeout.md) §2/§4/§8。

---

## 六、CodeGraph

仓库根存在 `.codegraph/` 才可用（没有索引就跳过；触达方式见本文开头）。**是否建索引由我决定，不要自行 `codegraph init`**

**`.agents/worktrees/` 内不要走 codegraph**：索引按**主工作区**建，worktree 下 codegraph 会提示 stale/查不到本分支（#465 复盘实测）；改用 Read/grep（见本文开头的读文件规则）。

**按节取契约用 `contract_slice.py`（触发规则见本文开头「读契约/大文档」那条）。**本节只记用法细节：`python3 scripts/contract_slice.py <stem> §N [--children]`；**无编号契约按标题名切：`contract_slice.py <stem> <标题名>`**（`docs/frame_contracts/` 25 份里 17 份没有编号小节，如 `md-config` / `md-status` / `process`；工具会剥编号前缀并给候选标题）；**列单份的大纲用 `--outline [<stem | docs 路径>]`**（值可省略，`<stem> --outline` 等价；`--list` 只列**全部**契约的编号标题，**不接受 stem**）；大文档同样可按节切与列大纲（`--outline docs/agents/ticket-closeout.md`、`ticket-closeout §1`、`docs/components/dzweb.md` 都接受）。

---

## 七、按需查阅

| 文档 | 内容 |
|---|---|
| [README.md](README.md) | 项目简介、特性、**4 命令工作流与命令详解**、调试流程、部署 |
| [docs/README.md](docs/README.md) | 文档地图：活跃真相源 / 架构参考分层与冲突裁决规则 |
| [docs/frame_contracts/](docs/frame_contracts/README.md) | 帧协议唯一语义真相源（先读 `general.md` 总则） |
| [docs/development-checklist.md](docs/development-checklist.md) | 新功能门禁清单（前端 / 后台 / 提交前 / 策略 SDK 四段） |
| [docs/unit-test-standard.md](docs/unit-test-standard.md) | 单元测试判据（有效性 / 覆盖 / 一致性 / 成本 / 基建），撰写与审查逐条对照 |
| [docs/architecture.md](docs/architecture.md) | 依赖方向、静态库策略、进程模型（蓝图级，细节以代码与契约为准） |
| [docs/components/](docs/components/) | 组件级设计（线程模型、通道、会话） |
| [docs/ui-trading.md](docs/ui-trading.md) | UI 系统与交易接口规划（蓝图级） |
| [docs/adr/](docs/adr/) | 架构决策记录，按编号追溯 |
| [GLOSSARY.md](GLOSSARY.md) | 领域术语表（`domain-modeling` 随改随更） |
| [docs/agents/](docs/agents/) | 技能配置（issue 载体 / 域文档规则 / 分诊标签）、**标准开发循环（dev-loop）**、构建外围细节（build-appendix）、每票收尾（ticket-closeout）、审查清单（review-checklist）、**派审查/验证 verifier 前必读的 prompt 模板与派发规则（verifier-prompt）**、CI flaky 登记（flaky-tests）、复盘取证（retro-evidence） |
| [third_party/ctp/VENDORED.md](third_party/ctp/VENDORED.md) | CTP 发布包 vendored 与升级流程（`scripts/vendor_ctp.py --sync/--check`）。**收到新的 CTP 发布包压缩包时，先读此文件并按「升级纪律」执行** |

`docs/specs/`、`docs/plans/`、`docs/superpowers/` 是**本地归档**（不在版本控制内）且**已冻结** —— 新设计与计划走 GitHub Issues；与现状冲突时以帧契约与代码为准，**不修改**。

---

## Agent skills

工程技能（mattpocock skills，全局安装于 `~/.agents/skills/`）按本仓配置工作：

- **Issue 载体**：GitHub Issues —— `gh` CLI、原生 sub-issue 与阻塞边；PR 不作为请求入口。见 [docs/agents/issue-tracker.md](docs/agents/issue-tracker.md)
- **分诊标签**：`needs-triage` / `needs-info` / `ready-for-agent` / `ready-for-human` / `wontfix`。见 [docs/agents/triage-labels.md](docs/agents/triage-labels.md)
- **域文档**：根 [GLOSSARY.md](GLOSSARY.md) + [docs/adr/](docs/adr/)（ADR 现行模板、编号只增、不引用本地归档）。见 [docs/agents/domain.md](docs/agents/domain.md)
