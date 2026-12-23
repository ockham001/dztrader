# ADR 0085: td-ctp 单元测试改用假 CTP 库——链接期替身，生产只留一个 API 工厂缝

## Status

Accepted（2026-12-15，td-ctp 假 CTP 库设计会话；用户逐条拍板）

## Context

td-ctp 的 `AccountSession` 为了无柜台单测，在出站调用点加了 10 个 `std::function` 发送钩子（约 105 处测试使用）和约 30 个 `*_for_test` 入口；每个发送点形成“有钩子走钩子、否则走 `api_`”的双路径。钩子只能模拟发送返回码，覆盖不到 `open()`、注册和真实调用点，测试细节也污染生产接口。`TdSpi` 继承厂商 `CThostFtdcTraderSpi` 只做事件转发；现有测试对象里真正未定义的厂商符号只有 `CreateFtdcTraderApi` 与 `GetApiVersion` 两个。

用户拍板方向：td-ctp 先行试点测试专用假 CTP 库（链接期替换真实库），不做旧兼容，生产保持零运行时改动；试点不成立则整条回退。

## Decision

1. **测试替身采用链接期假 CTP 库。** 以真实厂商头为编译契约，新建测试专用静态库：实现 `CThostFtdcTraderApi` 全部 140 个纯虚方法（实际用到的 15 个手写，其余由脚本生成 stub），并定义 `CreateFtdcTraderApi` / `GetApiVersion`；相关测试 target 不再链接 `thosttraderapi_se`，生产 target 不动。**为什么不用窄端口接口**：需要在生产引入抽象并改约 17 个出站调用点。**为什么不复制/裁剪厂商头或用宏切换 `virtual`**：厂商头同时定义 SPI 基类，裁剪或宏切换会造成头文件分叉、ODR/vtable 不一致以及测试与生产语义分裂。
2. **生产只加一个最小装配缝。** `AccountSession` 保持单构造函数，末尾加可选 `TraderApiFactory = std::function<CThostFtdcTraderApi*()>`：空工厂走 `CreateFtdcTraderApi(flow_dir)`；非空工厂在构造期（测试不调用 `open()`）以及 `open()` 创建 API 时调用；工厂返回 `nullptr` 按创建失败抛错，**不回退真实库**。不用 API 指针注入（一次 `Release()` 后不可复用）或双构造函数。
3. **后台由测试端完成。** 假 CTP 库分为 API 记录壳与测试后端（默认 happy path + 故障注入 + 显式脚本）；测试夹具持有会话、假 CTP 库、后端与虚拟时钟，用泵推进响应，默认直接调用 `session.on_*`，不使用 sleep 或真实时间；另设 1–2 条经真实 `TdSpi → 事件队列 → TdApi` 的装配用例，不为 TdApi 增加测试入口。**分阶段落地**：#906 只迁撤单测试目标，测试后端先提供请求记录、返回码配置与撤单所需基础行为，并新增 2 条工厂缝用例在假 CTP 库路径直接验证构造期与 `open()` 两个创建点（不连柜台，真实 `open()`/`disconnect()` 装配链路由 #911 覆盖）；登录链、查询分页、回报、流控与显式脚本由 #907–#911 补齐。
4. **不保留旧兼容。** 10 个发送钩子、setter 与发送点双路径随迁移删除；时钟、超时、状态摆位类的最小 `*_for_test` 在试点中保留（假 CTP 库替代不了），其清理另行立项。
5. **试点范围与回退。** 仅官方 CTP 的 td-ctp（`dztd_ctp` 的 3 个 AccountSession 测试 target，既有约 225 个用例保持行为覆盖）；openctp TTS（[ADR 0081](0081-openctp-tts-compat-gateway.md)）与 md 不在试点内，生成器按头文件参数化。出现 Linux/Windows CI 不全绿、测试二进制仍依赖真实 CTP、既有用例大面积失真或无法在合理工作量内完成迁移，即整条回退。

## Consequences

- 生产正常路径的二进制与性能不变；`AccountSession` 仅多一个可选工厂参数/成员，只在连接建立时使用。
- 测试二进制不再依赖 `thosttraderapi_se` 动态库（Windows 也不再复制 DLL），且用例走真实出站调用点。
- 假 CTP 库要随 CTP 头升级维护：新增纯虚方法时假类会编译失败，按生成脚本重生成 stub；若后续纳入 openctp TTS，需按其 133 个方法的头单独生成。
- 假 CTP 库只验证我方对 CTP 的行为假设，不证明真实柜台、线程与流控语义；真机验证仍以 `smoke-live` 为入口。

## Amend (#1117)：官方 CTP MD 纳入链接期假 CTP 库测试模式

> 本段修订 Decision 5「md 不在试点内」的范围；既存段保持原文不改（Accepted ADR 不可变，见 `docs/agents/domain.md`「本仓 ADR 规则」）。原 Decision 5 其余内容（回退条件、既有官方 CTP td 试点结论）与其余 Decision 保持原文不改。

- **范围**：官方 CTP 行情（`dzmd_ctp`，`apps/ctp/md/`）纳入同一**链接期假 CTP 库**测试模式；openctp TTS 的 MD 仍不在本次范围。
- **假 `MdApi` 库**：以真实 `ThostFtdcMdApi.h` 为编译契约的测试专用静态库；手写实际使用的纯虚方法，其余纯虚方法由生成器生成 stub（`scripts/gen_fake_ctp_stubs.py --check` 扩展覆盖 MD 头），实现厂商头声明的静态 `CreateFtdcMdApi` / `GetApiVersion`（以头文件为准）并绑定测试后端。md 测试 target 不再链接 `thostmduserapi_se`，生产目标链接关系不变。
- **生产最小工厂缝**：`MdApi` 增加最小可选工厂缝：空工厂走真实 `CThostFtdcMdApi::CreateFtdcMdApi(flow_dir)`，非空走测试 API；工厂返回 `nullptr` 按创建失败处理，**不回退真实库**。
- **边界**：假 CTP 库只用于测试目标，只验证我方对 CTP 的行为假设，不证明真实柜台/线程/流控语义，真机仍走 `smoke-live`；改 `apps/ctp/md/` 仍受硬门禁（先列具体改动清单并取得用户确认 + md lock 标记）；实施票 #1129。
