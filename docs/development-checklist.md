# 新功能开发 Checklist（P6 持续门禁配套）

> **用途**：新增或改动功能（前端组件/store/composable、后端 controller/领域服务/契约、策略 SDK）时，
> 逐项对照。每一项都对应**已有的自动化检查**——不是人肉勾选，而是"做对了 CI 自然绿"。
> 提交时若某项对应的 CI 门禁未包含到你的改动，说明该改动可能越过了系统边界，需复核。
>
> 配套：仓库根 `AGENTS.md`（硬门禁与日常工作流）+ `docs/frame_contracts/README.md`（跨进程协议清单）。
> 本文 C 段是 **push 前验证清单的权威来源**，比 AGENTS.md 的摘要更全。

---

## A. 前端（`apps/webui/frontend`）

| # | 动作 | 对应的自动化门禁（机器强制） |
|---|------|------------------------------|
| A1 | 新增/修改组件或 store | `npm run type-check`（Vue/TS 类型）；`npm run lint`（eslint 0 警告） |
| A2 | 组件内写样式 | `npm run lint:css`：禁止裸色/字号/间距字面量（`dz/token-literal`）；**模板里的静态样式同样禁止**（`dz/no-inline-style-literal`：`:style="{…}"` 里除逐实例计算的值外一律提为语义类，静态 `style="…"` 属性同样拦截，理由充分的个案用 `<!-- dz-allow-inline-style: 理由 -->` 豁免）；禁止 domain 里重定义 `.ds-*`（`dz/no-ds-namespace`）；@media 宽度必须 ∈ 标准档（断点白名单，实际由 `breakpointWhitelist.spec.ts` 守）；`.css` 必须能被标准 CSS 解析器解析（语法错必红——`customSyntax` 只对 `**/*.vue` 生效；注释提前闭合由选择器类规则 + `themeTokens.spec.ts` 兜底） |
| A3 | 新增颜色/间距/圆角 | 先进 `design-tokens.css`/`theme.css` token，再引用 `var(--x)`；勿裸写。主题色 token 须三段对称（`.dark` 与 system token 集合相等且同值、`:root` 字面量 ⊆ 深色段、深色段 ⊆ `:root` 浅色基线、`var()` 别名目标三段均覆盖），由 `themeTokens.spec.ts` 守；**可读性**由 `tokenContrast.spec.ts` 守（显式声明的前景/背景 token 对须达各自最低对比度、`var(--x)` 不得悬空——新增会承载文字的 token 时要在该 spec 的 `CONTRAST_PAIRS` 加一行，不达标项进 `KNOWN_VIOLATIONS` 基线，基线外的缺陷与「修好却没删登记」都会红） |
| A4 | 新增响应式布局 | 用 Tailwind 档断点（640/768/1024/1280）写 CSS @media，或行为分支用 `useBreakpoint`；勿造野断点 |
| A5 | 新增操作（pending 流程） | 走领域 runner（`useOperation`）+ 在 `CLEAR_BY_RTN` 声明清理触点；勿手写分散清理 |
| A6 | 新增行情源类型 | 四件套：新建 `<Type>Card.vue`（复制 `MarketSourceCardTemplate`）+ `marketSourcesCardRegistry` 加一行（键小写）；store/api/view 免改 |
| A7 | 处理 WS 广播消息 | 类型经 `src/types/generated.ts`（schema 单源）+ 判别联合 `WsDataByType` 类型化；handler 勿用宽松 cast |
| A8 | 加测试 | 现有 spec 目录补充；改动后 `npm test` 全绿 |
| A9 | 新增可点击/可操作元素、对话框 | 无障碍规则门禁（`eslint-plugin-vuejs-accessibility` recommended，见 `eslint.config.js`）：`div` + `@click` 必须补键盘等效路径与 `role`/`tabindex`（键盘可达）、对话框必须有 `role="dialog"` + `aria-modal` + `aria-labelledby` 并走 `useFocusTrap`（焦点移入/框内循环/关闭还原，见 `src/composables/useFocusTrap.ts`）、需要锁背景滚动的走 `useScrollLock`（引用计数，见 `src/composables/useScrollLock.ts`）、图标按钮必须有 `aria-label`。**静态装饰性元素**（拖拽分隔条、点击遮罩）用 `role="presentation"` 或行内 `eslint-disable-next-line` 并写明理由。表单控件必须有**程序化关联的 label**：`<label for>` + 控件 `id`（多实例/弹窗/列表等会重复出现的字段用 `useFieldId()` 生成稳定 id，见 `src/composables/useFieldId.ts`；`v-for` 字段的 slug 必须拼循环键，不得用 index；单页面单实例可直接写静态 id），或控件嵌套在 label 内且 label 有可读文字；纯图形控件（`SyncSwitch`、无文字复选框）用 `aria-label`；仅 placeholder 的搜索框用 `aria-label`。`label-has-for` / `form-control-has-label` 自 #233 起为 `error`（`label-has-for` 口径 `some:['nesting','id']`） |
| A10 | 改布局 / 响应式 / 面板密度 | `npm test` 里的静态断言看不到**真实渲染**：改完跑 `./scripts/gate.sh smoke-ui`（五档视口 × 浅深两主题 × 全部路由，零依赖 CDP），确认无横向溢出、无「文字色 == 有效底色」。**移动视口默认启用触摸模拟**（#1134）：宽度 ≤390 的视口（含预设 `mobile390`）默认启用触摸模拟（`Emulation.setTouchEmulationEnabled`），使 `@media (pointer: coarse)` 规则（如 #1119 的表单字号地板、既有 44px 命中区与 coarse 下操作列显示等）在真实扫描中真正生效，桌面/平板不启用触摸模拟（`pointer: coarse` 为 false；真实桌面浏览器为 `pointer: fine`，本脚本的 headless Chromium 环境可能报 `pointer: none`）；`--touch` 覆盖该默认（取值 `auto` 仅移动视口 / `on` 全部启用 / `off` 全部关闭），`--json` 的 `results[].pointerCoarse` 可核对每个组合是否处于 coarse。前置不满足时 gate 打 `SKIPPED` 并**逐项列出缺什么**（node ≥ 22 / Chromium / 栈不可达 / 凭据），结论可审计；`DZ_SMOKE_UI_STRICT=1` 把缺前置变成失败。**不进 CI**（需浏览器 + 起栈），属本地验收脚本。前置：Node ≥ 22、已起 dev 栈、账户已改过密（`--help` 列全部选项与退出码）。未显式指定 `--chrome`/`CHROME_PATH` 时，`smoke-ui.sh` 先探 Playwright 缓存 Chromium、再探系统安装位置（Linux `$HOME/.cache/ms-playwright/chromium-*/chrome-linux/chrome`；Windows `%LOCALAPPDATA%\ms-playwright\chromium-*\chrome-win\chrome.exe`）；无系统 Chrome 时可配隔离验证栈：先 `./scripts/verify-stack.sh start`（打印 `base_url` / `user` / `pass`，`--help` 列全部选项与退出码），再显式用法：`./scripts/gate.sh smoke-ui --base http://127.0.0.1:8081 --user admin --pass <verify_home 配置的口令> --chrome <path>`（栈说明见 [ticket-closeout](agents/ticket-closeout.md) §8）。**「`gate: SKIPPED`」不等于「已检查」**：它只说明前置缺项、什么都没验，报告必须写清缺项与后续票，不得把 SKIP 当验收结论。**DSH 沙箱（`$HOME` 不可写）**：Chrome 的 crashpad handler 启动时要求可写 `HOME`，否则会以 `chrome_crashpad_handler: --database is required` 立即失败、CDP 端点永不监听；`viewport-smoke.mjs` 已自行处理——按 pid 在 `os.tmpdir()`（须可写）下建临时目录树作为可写 `HOME`/`TMPDIR`（POSIX；Windows 的 `TEMP`/`TMP` 同样指向该目录，profile 仍走显式 `--user-data-dir`），与 profile 同生命周期回收；显式传 `--disable-crash-reporter`/`--disable-breakpad` 并关闭 BFCache（避免连续导航偶发卡住 load 事件），捕获 Chrome stderr 并在启动超时/早退时带出首行与最近若干行，**无需手工设置 `HOME=`/`TMPDIR=`**。**`--keep-open` 残留（#1155）**：该选项正常结束时有意跳过清理，会保留 `os.tmpdir()/dz-viewport-smoke-<pid>`（含 profile），用完手工删；收到 SIGINT/SIGTERM/SIGHUP 时信号处理器会先关闭 Chrome 并删除该临时目录（退出码 130/143/129，见 `--help`）。 |

## B. 后台（`apps/webui` C++ / 契约）

| # | 动作 | 对应的自动化门禁 |
|---|------|------------------|
| B1 | 新增控制器/领域服务 | `ctest`（webui 套件）绿色；（后台门禁在 CI 的 C++ Tests 步骤） |
| B2 | 改帧/WS/REST 契约 | **先改 `docs/frame_contracts/`**（先读 `general.md` 总则），再按 `general.md` §11.3 逐项同步（platform 头文件、帧号登记、dzweb、前端、测试）；契约 Freshness 步骤防生成类型漂移。项目技能 `frame-contract-change`（`.opencode/skills/frame-contract-change/SKILL.md`）封装了此流程：opencode 会话可加载；DSH 等其它宿主按 `general.md` §11.3 手动执行（技能不可用不等于流程可省） |
| B3 | 改 WS payload 字段 | 改 schema → 跑 `npm run gen:types` → 前端类型自动更新；CI 校验 generated.ts 最新 |
| B4 | 新增角色/权限判断 | 对照 `ControlGuard` 共享守卫，避免 REST/WS 平行实现 |

## C. 提交前（每次 push）

- [ ] 本地 git hooks 已装：`git config --get core.hooksPath` 输出 `.githooks`（`setup` 自动安装）。pre-commit 由 staged 文件触发——clang-format 校验 index 内容，staged `apps/`/`libs/` 的 C/C++ 翻译单元跑 `check_include_hygiene.py --files`（找不到编译数据库时打印一次提示后跳过、不阻断），staged `apps/`/`libs/`/`strategies/` 跑日志格式、staged 代码（`apps/`/`libs/`/`strategies/`/`scripts/`/`cmake/`/`.github/` 与根构建/配置文件，以 `scripts/check_docs_links.py` 的 `SYMBOL_SCAN_ROOTS`/`SYMBOL_SCAN_ROOT_FILES` 为准）或文档（`docs/`、根文档与 `.opencode/skills/`）跑 docs links（两者均为工作区全仓扫描，覆盖路径与代码符号存在性，含 snake_case 调用/模板形、大写宏与 `PREFIX_*` 通配族；代码提交也会跑 docs links 以拦住删符号致文档悬空，纯代码提交实测约 5.5s（不含 clang-format/include hygiene）、目标 <10 秒）；staged/deleted `apps/`/`libs/` 的 C/C++ 或 `docs/unit-test-standard.md` 跑 `scripts/check_shared_test_headers.py`（工作区全仓扫描；R4/R6 违规阻断并给修复路径）；staged/deleted 路径除 `third_party/` 与检查器自身外（即任何会影响 tracked 文本的路径）跑 `scripts/check_glossary_avoid_terms.py`（工作区全仓扫描；GLOSSARY 避免词命中阻断并给修复路径）；**不能替代** `preflight`。pre-push 拦直推 main / 非快进 / 非白名单分支名；**门禁放行按票型读分命令槽**（代码票要 `build`+`test`、纯文档/脚本票要 `preflight`，`ledger` 永不参与；槽位缺失或 HEAD 不符只警告，当前 HEAD 上失败才拒绝，应急 `DZ_ALLOW_RED_GATE=1`。口径唯一详述处：[ticket-closeout](agents/ticket-closeout.md) §2）。
- [ ] `./scripts/preflight.sh` 全绿（**步骤清单的唯一真相源是脚本自身的 `run_step` 行，`./scripts/preflight.sh --help` 直接打印；此处不逐项手抄，#289 AC7**——CI linux job 复用同脚本的 C 段（`--c-only`））；首次需先 `./scripts/build.sh` 生成 `node_modules`
- [ ] `./scripts/build.sh --config release` 通过（agent 侧用 `./scripts/gate.sh build --config release`：同 build tree 串行 + ccache 环境 + 真实退出码；管道用法见 [ticket-closeout](agents/ticket-closeout.md) §2）
- [ ] `./scripts/test.sh` 全绿（后台 fast 门禁；含冒烟 smoke）；穷举/基准按需 `--label slow` / `--label perf`（Windows `-Label`）；agent 侧 `./scripts/gate.sh test`；**票内并行 / 构建树中间态时用 `--target`（build）/ `--test-name`（test）定向迭代，全量 build/test 等写作用域收敛后再跑**（见 [ticket-closeout](agents/ticket-closeout.md) §2）；**代码票收尾整轮用 `./scripts/gate.sh closing`（build→test→preflight 首败即停），纯文档/脚本票仍 `./scripts/gate.sh preflight --c-only`**
- [ ] 需要只读语法预检时：单个/若干 TU 用 `python3 scripts/check_syntax.py <files>`（不是门禁步骤、不替代 build/test/preflight；用法与退出码见脚本头注释）
- [ ] `git status` 干净，每票 1–2 个提交（实现 + 审查收敛；信息中文，`fix:/feat:/refactor:/docs:/test:/chore:/perf:/style:/build:/ci:` 前缀）
- [ ] 契约/生成物有改动时 CI 的 Freshness 步骤绿
- [ ] **UI/进程实测起栈后立即 `--stop`**（#316 AC7）：只用了 `./scripts/run-dev.sh`（含 `--no-build`）起过 dev 栈，就别让它挂在后台跑完整条收尾路径——#302 的 digest 里最长作业是 **11,992s（3.3h）** 的 dev 栈，比该票真实 CI（1,374s）大一个量级，让「长作业」成本被误记成等待成本。报告里引用的长作业要能**指名归属**（起栈 / 门禁 / CI），>1h 的作业在交付里说明原因。

> 收尾按 [agents/ticket-closeout.md](agents/ticket-closeout.md)：push 后建 PR → `./scripts/wait-ci.sh --pr <PR#>` **静默等 PR checks**（`<PR#>` 取 closeout 输出末尾 `PR:` 行的 PR 号，**不是 issue 号**）→ **合并 PR 后**再关 issue。等待只输出状态变化和失败摘要；查看进度用 `wait-ci.sh --status`，需要 job 级明细用 `--status --jobs`（不要再手写 `gh api runs/<id>/jobs` 轮询），刚 push 完担心命中旧 run 用 `--new-run`。失败用 `./scripts/ci-log.sh <run-id>` 只取错误行：artifact 证据覆盖的 job 走快路径，未覆盖的自动回退失败 job 日志（exit 3 = inconclusive，不是绿）。不要 `gh run watch` 全量输出，不要 `sleep` 轮询；修复性提交**立刻推**（PR concurrency 会取消旧 run，新 run 覆盖全量），但把同一次修复拆成多个 commit 反复推会连续取消/重起 ≈35–40 分钟的 run——修复合并为 1 个 commit 一次推（`check-push-scope.sh` 只对同 SHA / 无法解析 SHA 的 in-progress run 拦截）。

> 若某项门禁**当前未在你的改动上跑**（例如只改了一个 `.vue` 但改了全局样式），
> 请人工确认它确无跨层影响——机器门禁覆盖不到的正是这类"看似局部其实全局"的改动。

---

## D. 策略 SDK（`libs/strategy_api`）

| # | 动作 | 对应的自动化门禁 / 检查 |
|---|------|--------------------------|
| D1 | 改 `dz_*` C ABI / 公开头文件（C++20 类型层：`types.h`/`structs.h`/`error_code.h`） | `ctest` 全绿；`-Werror`（Release）/ `-Wconversion` 由构建脚本强制 |
| D2 | 改 `dz_next_event` 白名单/拦截、引擎回调或生命周期 | **先改 `docs/frame_contracts/strategy.md`**（白名单/拦截清单/引擎注释同步），再改代码与测试；`general.md` §11.3 checklist |
| D3 | 新增/修改 `DZ_API` 函数或 `dztrader::ErrorCode` 错误码 | 头文件 doxygen + `dz_errstr` 映射 + 至少一条测试（错误路径也要覆盖） |
| D4 | 改 C++ 引擎（`strategy_engine.h`/`strategy_base.h`） | 引擎测试套件（`StrategyEngineTest`）全绿；启动自检行/回调探测变更需同步注释与测试 |
| D5 | 策略 SDK 变更（无前端/契约联动时） | 仍须跑 C 段的本地预检：log-format / clang-format / test-portability / docs-links / JSON vendor version |
| D6 | 改内置第三方头（`dztrader/third_party/`，当前只有 nlohmann/json 单头） | **整文件替换**，不做局部补丁；`conanfile.py` 与单头版本**同一次提交**升级（ADR 0026 决策 6）；`scripts/check_json_vendor_version.py --selftest` + 无参校验三方一致（conanfile / 版本宏 / `VENDORED.md` 的版本与 SHA-256），已接入 preflight |
| D7 | 改 `dztrader/json.h`（JSON 取用入口）或增删内置头 | 双模编译检查 `ctest -R "json_probe"`（`json_sdk_probe_builtin` / `_external` 各编译并运行一次，**只链 SDK include 路径**）+ `aggregate_header_probe`（`<dztrader.h>` 不得引入内置单头）；两种模式都必须绿 |
| D8 | 新增/修改 `libs/strategy_api/include/` 公开头 | 构建期**逐头自包含编译检查**（`libs/strategy_api/CMakeLists.txt`）：每个公开头一个独立 TU，只链 `strategy_api_headers`（下游策略作者等价环境）；新增头由 glob 自动纳入。`public_header_coverage_test.cpp` 断言生成清单里的头都被探针包含，且清单与目录内容一致（#688） |
