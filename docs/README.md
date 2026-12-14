# 文档地图

本目录按"活跃真相源 / 架构参考"分层。开发时先看活跃真相源。

## 活跃真相源（与代码同步维护，以它们为准）

| 文档 | 内容 |
|------|------|
| [frame_contracts/](frame_contracts/README.md) | **帧协议与 frontend↔dzweb 协议的唯一语义真相源**（无编号；**先读 [general](frame_contracts/general.md) 总则**）。开发 IPC/UI 联动前必读 |
| [development-checklist.md](development-checklist.md) | **新功能开发门禁清单**（P6）：A 前端/B 后台/C 提交前/D 策略 SDK 四段，每项映射到自动化检查 |
| [unit-test-standard.md](unit-test-standard.md) | **单元测试判据的唯一来源**：有效性/覆盖/一致性/成本/基建五组条目，供撰写与审查逐条对照 |
| [compliance/](compliance/) | **合规验收对应清单**：外部测评文件（如 `T/ZQX 0004—2025` 程序化交易系统功能测试）的每条留证物 → 本系统「在哪个界面、怎么操作、截什么图」。验收以外部表单为准，架构决策仍在 `adr/` |
| 仓库根 [PRODUCT.md](../PRODUCT.md) | **产品真值与产品原则的唯一来源**（用户 / 场景 / 定位 / 约束 / 品牌承诺）。**不重复架构**——硬门禁指向根 `AGENTS.md`，帧协议指向 `frame_contracts/`，决策指向 `adr/` |
| 仓库根 [DESIGN.md](../DESIGN.md) | **视觉系统的唯一来源**（色 / 字阶 / 间距 / 圆角 / 组件 / 具名规则），机器可读 token 在 YAML frontmatter，扩展在 `.impeccable/design.json`。实现真相源仍是 `apps/webui/frontend/src/assets/css/design-tokens.css` 与 `theme.css`，二者冲突以 token 文件为准 |
| 仓库根 `README.md` | 构建/运行/部署指南 |
| 仓库根 [GLOSSARY.md](../GLOSSARY.md) | **领域术语表**（`domain-modeling` 随改随更；用法见 [agents/domain.md](agents/domain.md)） |
| [third_party/ctp/VENDORED.md](../third_party/ctp/VENDORED.md) | CTP 发布包 vendored 与升级流程（`scripts/vendor_ctp.py --sync/--check`）。**收到新的 CTP 发布包压缩包时，先读此文件的「升级纪律」再动手** |
| [third_party/openctp/tts/VENDORED.md](../third_party/openctp/tts/VENDORED.md) | openctp TTS 柜台（CTPAPI 兼容接口 6.7.11）vendored 机械事实与升级纪律（`scripts/check_openctp_vendored.py --check`，无 sync 脚本）。**收到新的 openctp TTS 发布包时，先读此文件的「升级纪律」再动手** |
| [third_party/gm/VENDORED.md](../third_party/gm/VENDORED.md) | 掘金量化 C++ SDK vendored 机械事实与升级纪律（`scripts/vendor_gm.py --sync/--check`）。**收到新的掘金 C++ SDK 发布包时，先读此文件的「升级纪律」再动手** |

## 架构参考（蓝图级，方向性）

| 文档 | 内容 | 与现状的关系 |
|------|------|--------------|
| [architecture.md](architecture.md) | 进程模型、依赖方向、静态库、IPC 通道、策略接口约束 | 早期蓝图，方向有效；细节以代码为准（如订阅请求已由"master 转发"改为策略直发行情进程，见《帧契约：md-subscription》） |
| [ui-trading.md](ui-trading.md) | UI 系统与交易接口规划 | 蓝图（Qt 后端、部分接口为规划项）；现状实现为 WebUI（Vue3 + dzweb），交易接口开发顺序以实际为准 |
| [components/](components/) | 组件级架构设计（线程模型、通道、会话、设计原则） | 与代码同步维护；按组件一档，如 [dzmd_ctp.md](components/dzmd_ctp.md)、[dzdp_gm.md](components/dzdp_gm.md)（掘金数据提供商：真机探针结论 #817 + `fetch` 实现契约与真机验证 #819）、[dzsysmon.md](components/dzsysmon.md) |
| [adr/](adr/) | 架构决策记录 | 按编号追溯决策。系统监控时钟偏差监控（自测 NTP 偏差 + 同步服务检测）见 [ADR 0047](adr/0047-sysmon-clock-self-probe.md)（自测而非读守护进程、只读不校时、error 档是 ADR 0034 静默原则的唯一例外、不进历史库） |

## 代理约定（工具无关）

编码 agent 的项目约定。`AGENTS.md` 是**根入口**，任何支持 [AGENTS.md](https://agents.md/) 约定的工具都能自动发现它（Claude Code / OpenCode / Codex / Cursor / …）。

| 文档 | 内容 |
|------|------|
| 仓库根 [AGENTS.md](../AGENTS.md) | 硬门禁（md 生产锁定、`DZTRADER_HOME`、编译期门禁、4 命令工作流、禁 `npm run build`）、架构不变量、方案收敛规则、代码约定、工作方式 |
| [agents/build-appendix.md](agents/build-appendix.md) | 构建外围细节：工具链、MSVC 激活、clangd、预设、输出布局、单测约定、**性能基准与基线记录**、install、conan、前端机制、部署产物分析、跨平台 `#error` 模板、沙箱缓存/临时目录 |
| [agents/issue-tracker.md](agents/issue-tracker.md) | issue 载体（GitHub）：`gh` 操作、原生 sub-issue 与阻塞边、关闭纪律、拆票规则、ADR 决策引用规范、wayfinder 操作、台账检查 |
| [agents/triage-labels.md](agents/triage-labels.md) | 分诊五标签的角色↔实际标签映射，以及「拍板闭环」（`ready-for-agent` 的前置条件与 `## 拍板记录` 模板） |
| [agents/domain.md](agents/domain.md) | 域文档规则：技能的域文档消费约定 + 本仓 ADR 现行模板与编号规则 |
| [agents/ticket-closeout.md](agents/ticket-closeout.md) | 每票收尾流程：冻结审查 / 门禁 / push scope / PR 与合并 / CI 等待 / 关 issue / 清理与工作区交还 |
| [agents/verifier-prompt.md](agents/verifier-prompt.md) | **派审查/验证 verifier 前必读**（触发型，不是按需）：verifier prompt 骨架：Standards / Spec / 只读验证三个可复制块、按 diff 规模选档、成本封套、为什么必须写步骤序；顶部有「派发前 checklist」（DSH 用 fresh `subagent` 非 fork、五份必带标准源、验证轮一个 verifier 覆盖两轴） |
| [agents/orchestration.md](agents/orchestration.md) | **一轮多票 / 多子代理编排**：三层角色（Lead 只编排不写码 / 单票负责人是唯一写者 / L2 分 `reviewer/verifier` 只读与 `implementer` 写两类）、派发前 checklist（含工作区归属检查）、可直接粘贴的单票负责人 prompt 模板与 worktree / spec 母票收口变体、L2 派发指针（模板与档位在 verifier-prompt） |
| [agents/flaky-tests.md](agents/flaky-tests.md) | CI flaky 测试登记表与处置规则（rerun 绿即登记、二次复发开 bug 票、修复优先 poll-with-timeout 而非放大 sleep） |
| [agents/review-checklist.md](agents/review-checklist.md) | 审查清单：AC 逐条核对 + 高频 finding 分类（注释漂移 / 恒真弱断言 / 删除不彻底 / 同一事实两处定义 / 术语口径 / 诊断消息形态 / 共用 helper 改动 / 数值断言口径 §2.9），每类附本波实例 |
| [agents/retro-evidence.md](agents/retro-evidence.md) | 复盘取证：本项目 DSH 会话日志位置、事件格式、按票号映射会话与提取命令 |
| [agents/dev-loop.md](agents/dev-loop.md) | 标准开发循环：七步全序列（设计定稿 → 立 spec → 拆票 → 实现 → 审查 → 收尾 → 交接）、**停点边界表**（设计→spec→拆票三个边界各等哪个斜杠命令）、**改动前确认工作区归属**的开工前置、上下文纪律、停点被跳过的根因与机制（5 个技能不可自调用、#535 守卫为何撤回）、备选入口、维护节奏（含技能升级后如何同步派生文档） |

与 [development-checklist.md](development-checklist.md) 的分工：checklist 是**门禁清单的权威来源**（前端/后台/提交前三段），AGENTS.md 是硬门禁与工作方式的权威来源。

## 冲突裁决规则

1. 帧协议/WS/REST → `frame_contracts/`（当前版本）
2. 代码与契约冲突时，契约是语义真相源；修实现需走对应模块流程
3. 硬门禁与工作方式 → 根 `AGENTS.md`；门禁清单细节 → `development-checklist.md`；测试判据 → `unit-test-standard.md`
4. 架构参考（architecture.md / ui-trading.md / components/）为蓝图级：与代码和契约冲突时以后者为准
5. 本地历史归档（docs/plans|specs|superpowers，不在版本控制内）：与现状冲突时以契约与代码为准，归档内容不修改
