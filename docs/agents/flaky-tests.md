# Flaky 测试登记

CI 偶发红的处置记录。#656–#659 复盘（#676）发现的机制缺口：rerun 绿之后**没有登记处**，
同一个测试下次再红只能从头排查一遍——#656 就为一个与改动无关的 Windows 测试白付两轮
`--rerun-failed`（975 s + 868 s）。

## 规则

1. **判定 flaky 的唯一口径**：同一个 commit 上 CI 红，`./scripts/wait-ci.sh --rerun-failed <target>`
   重跑后绿。**一次红就开票是噪音**，只有 rerun 绿才登记。
2. 登记到下面的表：测试名（文件:用例）、平台/分片、症状、**两次 attempt 的 run/job 链接**、处置状态。
   `wait-ci.sh --rerun-failed` 成功时会打印指向本文件的提示。两次 attempt 的 run 链接与
   job databaseId 用 `./scripts/wait-ci.sh --evidence <run|pr> --attempt <n>`（#710）取证
   （job 链接按 `<run-url>/job/<databaseId>` 自拼）。
   - **登记载体：撞到它的那张票就是载体，登记行随该票的 PR 一起提交。** 即使 flake 与本票
     改动无关，这一行也**不算 scope creep、不占本票写作用域**——它是本文件的强制义务，不是
     可选项。`--rerun-failed` 的提示出现时就写，不要等「有合适的票」。
   - **本票已经收尾（PR 已合并）才发现**：由波末收口票或下一张动 `docs/` 的票补登记，
     在 issue/PR 里写明「补登记 #N 的 flake」即可；**不得以「无票据载体」跳过**。
   - **flake 已确认、PR 会先合并（auto-merge 竞速）**：`--rerun-failed` 重跑绿会立刻触发 auto-merge，
     「登记行随本票 PR 落地」来不及才是常态。**不要为了一行登记再重跑一轮 CI**（~15–20 min），改为：
     ① 在 `--rerun-failed` 打出登记提示的同一条消息里，把**登记行原文**贴到本票 issue 评论
     （表格列齐全；两次 attempt 的链接用 `--evidence --run <id> --attempt 1` 取证）；
     ② 立即开一张「波末补登记」票（`./scripts/issue-create.sh`，正文含 `## 拍板记录` + AC，写清只改本表）；
     ③ 波末由 [orchestration](orchestration.md) §6 checklist 第 1 条兜底核对。
     实测 #889 → #892 是 **10–11 min** 闭环（开票 → PR → 合并 → 关单），低于重跑一轮 CI，所以这是
     **正常路径**而不是「等波末再说」的借口：票必须当场开、评论必须当场贴，否则一行登记会拖成一张跨波
     空挂的票。
   - 证据（#790/#801，2026-12-12 retro）：#790 的 CI attempt 1 撞 `ClockE2ETest.StartupProbeFillsClockDomainAndPushesSnapshot`、rerun 绿=确认，但 L1 判定「本票收尾后无票据载体」未登记，直到下一波 #801 才补一行——多一张票 + 一个 PR 周期，只为一行登记。
3. **二次复发**（登记后再次出现）→ 开 `bug` 票修；修复前若要保交付，可让该用例
   `GTEST_SKIP()` 并写明票号。这是 [unit-test-standard](../unit-test-standard.md) §1.6「SKIP 只用于环境不满足」的**显式例外**：quarantine 必须带票号并登记在本表，不得用它掩盖未实现功能——**不要**静默删断言、也不要只把固定 `sleep` 放大。
4. **修复形态**：优先「poll 到判据成立即早退」的等待（参照
   `apps/master/tests/io_context_wait.h` 的 `run_io_until`），避免拿绝对时间赌 CI 机器负载。
5. 本表是**复盘与排障的索引**，不是门禁：不要求每次 CI 红都来登记（只有 rerun 绿才登记）；
   `gate preflight` 不检查本表格式。

## 登记表

| 测试 | 平台 / 分片 | 症状 | 证据（两次 attempt） | 处置 |
|---|---|---|---|---|
| `TdPersistWriterTest.MarketWriterRecoversWhenMasterRebuildsDatabase`（`apps/ctp/tests/td_persist_writer_test.cpp`） | Windows / `ctp-master` | 同一 commit 连续两次失败（634 ms / 681 ms），同 run 的 Linux `ctp-master` 分片与本地复跑均绿；与当时 #656 的 `date_time` 头改动无关（该用例只碰 tdstore 写入者） | run 47771334860：attempt 1 job 146470805063、attempt 2 job 146477739769（#656 / PR #672，2026-12-07） | 已开 `bug` 票修复：#694。首次登记时「`wait_flush` 等待窗口偏紧」的假设已被实抛点否定——根因见下行 |
| 同上一用例（二次复发） | Windows / `ctp-master` | 同一 commit attempt 1 失败（637 ms），attempt 2（rerun）同症状；同 run 的 Linux 分片与本地（Linux）复跑全绿。实抛点是测试体的 `std::filesystem::remove(market_db_path_)`：行情写入者对坏库按退避序列反复建连探测，每次探测短暂持有句柄，Windows 上删除撞上探测窗口即抛 sharing violation（SQLite 以无 `FILE_SHARE_DELETE` 方式打开；POSIX 允许 unlink 打开中的文件，故 Linux 无此语义） | run 48095977959：attempt 1 job 147584644817、attempt 2 job 147593801215（#688 / PR #693，2026-12-08；PR 号见 `git log d18b6f8b` 标题） | 已修：#694——删除改 poll-with-timeout（判据=删除成功，即 OS 确认无其他句柄；flaky-tests.md 规则 4），生产 persist writer 语义不变；修复后 Windows ctp-master 取证见 issue #694 关闭评论 |
| `BarStrategyFrameworkTest.ConfiguredRoundingAndMinOneReachExecution`（`libs/strategy_api/tests/bar_strategy_framework_test.cpp:2913`） | Windows / `sysmon-api` | 同一 commit attempt 1 失败（645 ms）：`bar_strategy_framework_test.cpp(2930)`（当时 commit 的行号）断言 `orders_.size() == 2` 实得 0——策略一笔委托都没发出去（非断言值偏差）；同 run 的 Linux `sysmon-api` 分片绿，且该 binary 不链接 #735 改动的 `libs/platform`（与本票改动无关） | run 48318542048（head `1984af6b`）：attempt 1 job 148358100725 红、attempt 2 job 148371677144（rerun）绿（#735 / PR #742，2026-12-09） | **已修：#879**（与下行同一根因）——启动窗口时序缺口：`wait_for_events(1)` 只证明 `on_init` 跑过，之后 `warmup_history_replay()` / `drain_buffered_ticks()` 才跑，而 `drain_buffered_ticks()` 把启动期已写入的 tick 在 `enter_live()` **之前**派发（执行门禁关闭 → 意图只做虚拟成交、订单帧 0）。修复只动 fixture 等待方式：新增 `wait_for_live()`（`status` 命令响应只能由 `on_start()` 返回后的事件泵产生，`on_start()` 末步即 `enter_live()`，响应自含 `live=1`），两个同族用例改为**先等 live 再写回调期 tick**；判据不放大、断言不删。确定性证据：新增 `TicksDrainedBeforeLiveSendNoOrders` 用假历史加载器把窗口撑开；复现口令——在 `BarStrategyManager::on_start()` 的 `create_instances()` 之后临时插 `std::this_thread::sleep_for(300ms)`（本地实验、未提交），修复前两例必红（`orders_` 0）、修复后同注入必绿。同族其余断言订单帧的用例共享同一启动窗口（本票未观测到 flake，未接入这一批，复发时按同一 helper 接）。修复提交 `4dde1367`，Windows 连续 3 次绿见 #879 关闭评论 |
| `BarStrategyFrameworkTest.OrderPriceIsClampedToLimitAndDiagnosed`（`libs/strategy_api/tests/bar_strategy_framework_test.cpp:3207`） | Windows / `sysmon-api` | 同一 run / 同一 job 的 attempt 1 失败（917 ms）：`bar_strategy_framework_test.cpp(3210)`（当时 commit 的行号）断言 `orders_.size() == 1` 实得 0——同族症状（无委托送出），非价格夹取逻辑错。**二次复发**（2026-12-14，同一 commit）形态完全相同：43 ms、`orders_` 0 | run 48318542048（head `1984af6b`）：attempt 1 job 148358100725 红、attempt 2 job 148371677144（rerun）绿（#735 / PR #742，2026-12-09）。二次复发 run 49257807757（head `1925e6f4`，#857 / PR #878）：attempt 1 job 151545986490 红、attempt 2 job 151554263251（rerun）绿 | **已修：#879**（根因与上行相同，同一 fixture 等待方式一并修复）——诊断见上行；修复后 Windows 连续 3 次绿见 #879 关闭评论 |
| `TdPersistWriterTest.InstrumentBatchPersistsEveryRow`（`apps/ctp/tests/td_persist_writer_test.cpp:913`） | Windows / `ctp-master` | attempt 1 失败（3584 ms）：`td_persist_writer_test.cpp(949)` 的**耗时断言** `EXPECT_LT(batch_elapsed, 3s)` 实得 **3152094100 ns**（3.15 s，超阈值 5%）——**这是机械阈值抖动，不是语义失败**：同用例的另三条语义断言（3 万行全在、首行列值不漂移、末行 `product_id`）全过。同 run 的 Linux `ctp-master` 与本地全量（5034/5034）均绿；#751 只在该文件加了 3 处 `/*popup=*/` 注释标记，**零行为变化** | run 48493574252（head `db34774c`）：attempt 1 job 148972071982 红、attempt 2 job 148979074011（rerun）绿（#751 / PR #758，2026-12-10） | rerun 绿 = flake 确认（规则 1）；登记观察。该用例的 3 s 阈值本身是**刻意取宽的**（注释写明「旧实现 ≈147s，实测本机 ≈0.15 s、余量 20 倍」），Windows CI 在高负载下越过 5% 属预期噪声面；若二次复发按规则 3 开 `bug` 票，方向是规则 4（改判据而非放大绝对时间），不是把 3 s 调大 |
| `ClockE2ETest.StartupProbeFillsClockDomainAndPushesSnapshot`（`apps/sysmon/tests/clock_e2e_test.cpp:441`） | Windows / `sysmon-api` | 同一 commit attempt 1 失败（492 ms）：`clock_e2e_test.cpp(469)` 断言 `EXPECT_NEAR(clock["offset_ms"], kFakeOffsetMs, kOffsetToleranceMs)`——**实测 6.96775 ms vs 期望 −50 ms，差 56.97 ms 超过容差 15 ms**（假 NTP 服务器返回 −50 ms 偏移；首轮探测读回 ~7 ms，形态是启动期假服务端响应被调度延迟后对称 RTT 假设失效，属时序噪声而非逻辑错误，未单独复现根因）。同 run 的 Linux `sysmon-api` 分片绿；attempt 2（rerun）绿 | run [48844732938](https://github.com/ockham001/dztrader/actions/runs/48844732938)（head `88206db5`）：attempt 1 job [150196828592](https://github.com/ockham001/dztrader/actions/runs/48844732938/job/150196828592) 红（失败 step `C++ Tests (shard)`）、attempt 2 job [150209538492](https://github.com/ockham001/dztrader/actions/runs/48844732938/job/150209538492)（rerun）绿（#790 / PR #797，2026-12-11） | rerun 绿 = flake 确认（规则 1）；登记观察，二次复发按规则 3 开 `bug` 票 |
| `ClockE2ETest.ManualTriggerRateLimitedWithinWindow`（`apps/sysmon/tests/clock_e2e_test.cpp:744`） | Linux / 本地全量 `gate test`（`ctest -j4`） | 本地全量中该用例 10.03 s 超时失败：`clock_e2e_test.cpp:757` 的 `first manual trigger must be accepted` 未在等待窗口内出现新探测快照（sysmon 时钟域 E2E：子进程 + 假 NTP + 1 s 周期快照；全量并行负载下首个手动触发帧的处理被推迟）。**与本票改动无关**：#821 只碰 `apps/dp`、`apps/webui`、`libs/marketstore` 与 `docs/`，不涉及 sysmon / shm / 时钟域代码。同 HEAD 定向重跑 3/3 Passed | attempt 1（本地）：`.cache/gate/test-20261213-062615-855.log` #5001（HEAD `320c2a74`，`ctest -j4` 全量）；rerun（本地定向）：`.cache/gate/test-20261213-062957-3.log` / `-062959-36.log` / `-063000-69.log` 3/3 Passed；全量复跑见 `.cache/gate/last-status-test` 槽（HEAD `320c2a74` + 本行 docs commit） | 本地 flake 登记观察（本地定向复跑绿；CI 复发时按规则 1 用 `wait-ci.sh --rerun-failed` 取证二次确认，二次复发按规则 3 开 `bug` 票） |
| `ProcessMutexTest.AbandonedMutexRecovery`（`libs/shm/tests/process_mutex_test.cpp:139`） | Linux / 本地全量 `gate test`（`libs-rest` 片） | 本地全量 `ctest -j4` 中 `wait_for_file(signal_file)` 超时（7.5 s，helper 子进程未及时落下信号文件），同 HEAD 定向重跑 3/3 Passed（含该用例）；与本票改动无关（本票只碰 apps/dp + 配置/暂存词表，不碰 libs/shm） | attempt 1：`gate test` 日志 `.cache/gate/test-20261213-015002-3.log` #232（HEAD `24f73091`，2026-12-13）；rerun：`.cache/gate/test-20261213-015453-3.log` 3/3 Passed（本地口径，无 CI run） | 本地 flake 登记观察（本地复跑绿；CI 复发时按规则 1 用 `wait-ci.sh --rerun-failed` 取证二次确认，二次复发按规则 3 开 `bug` 票） |
| （非测试）`Windows (sysmon-api)` 的 artifact 上传步骤 | Windows / `sysmon-api` | 同一 commit attempt 1 失败（563 s）：**测试步骤本身全绿**——该 job 两段 ctest `100% tests passed out of 346` / `out of 1261`（合计 1607 例），失败 step 是 `Upload shard count`，实抛 `##[error]The server is busy.`（GitHub artifact 存储瞬时错误，非用例失败）；同 run 其余 14 个 success job 全绿（`CI gate (required)` 的 failure 只是上游结论聚合），attempt 2（rerun）同 job 绿（458 s） | run [49181100356](https://github.com/ockham001/dztrader/actions/runs/49181100356)：attempt 1 job [151295288468](https://github.com/ockham001/dztrader/actions/runs/49181100356/job/151295288468) 红、attempt 2 job [151300553932](https://github.com/ockham001/dztrader/actions/runs/49181100356/job/151300553932)（rerun）绿（#853 / PR #868，2026-12-14） | rerun 绿 = flake 确认（规则 1）；**基建类瞬时错误**（GitHub 侧 artifact 服务），与本票前端改动无关；登记观察，二次复发按规则 3 开 `bug` 票——方向是给 `actions/upload-artifact` 加重试 / `continue-on-error`，但要先评估 shard 计数缺失对 `Windows shard reconcile` 的影响 |
| `ShmManagerTest.PreloadPointMatchWritesPreloadFrame`（`apps/master/tests/shm_manager_test.cpp:326`） | Linux / 本地全量 `gate test`（`ctest -j4`） | 本地全量中失败（1624 ms）：`shm_manager_test.cpp:357` 的 `EXPECT_TRUE(seen)` 失败，提示 `preload point 10:31 must broadcast PRELOAD_EVENT_SHM`。根因是**墙钟跨分钟竞态**：用例先读 `now_hhmm` 写进 `preload_points` 配置，`on_event_preload_points_tick()` 再读一次本地时间匹配；本次失败发生在 10:32:00.270，配置里是 10:31，两次读之间跨了分钟边界（`pages` / `bytes` 断言根本没执行到，不是语义失败）。与本票改动无关（#854 只碰前端 + docs，不涉及 master / shm） | attempt 1（本地）：`.cache/gate/test-20261214-103016-123.log` #2425（HEAD `e25ce210`，5460 例中 1 红）；rerun（本地定向）：`.cache/gate/test-20261214-103350-3.log` 1/1 Passed | 本地 flake 登记观察（定向复跑绿，规则 1 的本地口径；CI 复发时按规则 1 用 `wait-ci.sh --rerun-failed` 取证二次确认，二次复发按规则 3 开 `bug` 票——修复方向是规则 4：命中判定容忍跨分钟或改成 poll 到判据，不是放大固定 sleep） |
| `DataView（#698 数据管理页） > 数值框空串视为该列无过滤；非数字不发请求`（`apps/webui/frontend/src/views/__tests__/DataView.spec.ts`） | Linux / 本地前端全量 `gate frontend`（vitest 176 文件并行） | 本地前端全量 attempt 1 中该用例 **5000 ms 超时**（非断言失败）；失败时同一 worktree 还在跑冷构建（8 核机器 2 条实现线 + 冷构建），属绝对超时用例在并行负载下的假红（AGENTS §五「>2 条实现线会引入绝对超时用例假红」同型）。**与本票改动无关**：#850 只碰 `SyncSwitch` / `TdAutoLoginPanel` / `components.css` / `DESIGN.md`，DataView 零改动 | attempt 1（本地）：`.cache/gate/frontend-20261214-224421-3.log` = `Tests 1 failed \| 3238 passed`（该用例 `Test timed out in 5000ms`）；rerun（本地全量 gate，构建已结束）：`.cache/gate/frontend-20261214-225715-3.log` = `frontend-check: OK`；定向复跑 `npx vitest run src/views/__tests__/DataView.spec.ts` = 54/54 passed | 本地 flake 登记观察（负载型绝对超时必须等构建结束再跑；CI 复发时按规则 1 用 `wait-ci.sh --rerun-failed` 取证二次确认，二次复发按规则 3 开 `bug` 票——修复方向是规则 4：把 5 s 绝对超时改成 poll 到判据，不是放大固定值） |
| `PlatformFrameWriterTest.WriteExtInstJsonNotifiesSubscriber`（`libs/platform/tests/frame_writer_test.cpp:212`） | Linux / `libs-rest`（`C++ Tests (shard)`） | 同一 commit attempt 1 失败（1001 ms）：`frame_writer_test.cpp:212` 的 `sem.wait_for(1000)` 返回 false——等待窗口内未等到扩展字段 JSON 帧的订阅通知，属绝对时间等待在满载 CI 上的抖动（AGENTS §五已记录 #624 本地同型；与本票前端改动无关，同 run 的 `Linux (webui)` 绿） | 补登记 #889 的 flake：run [49365394595](https://github.com/ockham001/dztrader/actions/runs/49365394595)：attempt 1 job [151923993214](https://github.com/ockham001/dztrader/actions/runs/49365394595/job/151923993214) 红、attempt 2 job [151935991814](https://github.com/ockham001/dztrader/actions/runs/49365394595/job/151935991814)（rerun）绿（#889 / PR #891，2026-12-15） | rerun 绿 = flake 确认（规则 1）；登记观察，二次复发按规则 3 开 `bug` 票，修复方向是规则 4（poll 到判据成立即早退），不是放大 1 s 窗口 |

## 相关

- 重跑入口（红 → 只重跑失败 job）：[`scripts/wait-ci.sh`](../../scripts/wait-ci.sh) 的 `--rerun-failed`（等 run 结束 → 只重跑失败 job → 继续等）。
- **取证入口**（#710）：`wait-ci.sh --evidence <pr|run> [--attempt N] [--json]` —— 只读快照，输出可直接贴
  issue/PR 的 Markdown 表：run id/url、head sha、attempt、每 job 的 name / job databaseId / conclusion /
  起止时间 / `ran` / 失败 step，以及 `gh run rerun <run> --job <id>` 命令模板。`ran=yes` 表示该 job 在本
  attempt 真执行过（其余是沿用更早 attempt 的快照或 skipped）；它**只是取证形态，不是 flaky 判定口径**（判定见规则 1）。
- **单 job 重跑入口**（#710，已绿 job 也要重跑时——`--rerun-failed` 只重跑失败 job）：
  `wait-ci.sh --rerun-job <job-name> --pr <n> [--times N]` —— 等 run 结束 → 取**当前 attempt** 的 job
  databaseId → rerun → 等该 job 结论，逐次记录；N 次后输出「连续 N 次全绿 / 第 k 次红」。
  **不要手写 `gh run view` / `gh api .../jobs` / `gh run rerun --job` + `sleep`**（#694 实测手写 13 次、
  1 次被 GitHub 拒、取证约 31min）。
- 排障入口：[`scripts/ci-log.sh`](../../scripts/ci-log.sh)（artifact 快路径 + job 日志回退）。
- 测试判据：[unit-test-standard.md](../unit-test-standard.md)（有效性 / 覆盖 / 一致性 / 成本 / 基建）。
