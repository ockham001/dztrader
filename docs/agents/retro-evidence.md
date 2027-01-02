# 复盘取证（retro evidence）

`retro` 要读**主会话的原始日志**，而不是凭记忆或摘要。本文记录本仓库在 DSH 下的日志位置、格式与提取方法，省掉每次重新发现。

> **不要用 session_search 取会话历史**：本仓库会话库大到该工具在本机稳定 30 s 超时——2026-12-12 #786 波 retro 实测 3/3 次均 30 s 超时、零结果。直接按 §1 的磁盘路径 `zstd -dc` + `jq` / [retro_extract.py](../../scripts/retro_extract.py) 取证。

> 前提：会话日志在 workspace 的 `~/.dsh/sessions/` 下，**即使 UI 里删除了会话，文件通常仍在磁盘上**（UI 删除只是从列表隐藏）。

> **取证前先记录 `git rev-parse HEAD` + `git status`**：日志里的「当前态」结论（工作区干净、槽位绿、树一致）只在那个 sha 上成立。
> **存在并行写者时（已登记的并行线，或复盘自己只是只读取证），所有结论以该 sha 为界；repo 事实用 `git show <sha>:<path>` 取，不用工作区文件。** 这条不改变「共享工作区只留单线 / 并行波一票一 worktree」的既有纪律（[AGENTS.md](../../AGENTS.md) §五）。

---

## 1. 日志位置

```
~/.dsh/sessions/--<cwd 路径以 - 连接>--/session-<session-id>/session.v4.jsonl.zstd
```

本仓库（**从主仓根推导，主工作区与 worktree 内通用**）：

```bash
# git-common-dir 的父目录 = 主仓根（主工作区里 <repo>/.git → <repo>；worktree 里指向同一主仓）
MAIN_REPO="$(cd "$(git rev-parse --path-format=absolute --git-common-dir)/.." && pwd -P)"
BASE="$HOME/.dsh/sessions/--$(printf '%s' "$MAIN_REPO" | sed 's#^/##; s#/#-#g')--"
# 主仓示例：MAIN_REPO=/data/projects/dztrader → ~/.dsh/sessions/--data-projects-dztrader--
ls "$BASE"        # 每个目录一个会话（含主会话与子代理会话）
```

- **worktree 内不要按 `pwd -P` 推导**：worktree 的 `pwd -P` 是 `.agents/worktrees/<branch>`，推出的 `--data-projects-dztrader-.agents-worktrees-<branch>--` 通常不存在，`--session` 会报 `session file not found`（#1386 实测）；会话日志仍在主仓 cwd 的 `--data-projects-dztrader--` 下。用上面的主仓根公式（代码块里的 `git rev-parse --git-common-dir` 父目录）或直接给主仓绝对路径；若确有以 worktree cwd 启动的会话，`~/.dsh/sessions/` 下会另有一份 worktree 键目录，用 `ls ~/.dsh/sessions | grep <worktree 关键词>` 确认。
- **`--session <主仓会话文件>` 在 worktree 里可直接用；`--map --children <SID>` 在 worktree 键目录不存在时自动回退主仓根**：`retro_extract.py` 的会话根依次尝试 cwd、`git-common-dir` 的父目录、`--show-toplevel`，取首个有 `session-*` 的目录（worktree 内 cwd 键目录通常不存在，故落到主仓根；若上文所述 worktree 键目录存在，则以 cwd 的键目录为准）；`--map` / `--latest` / `--all` 走这个回退；`--session` 只认传入的路径、不会回退，故传主仓会话文件绝对路径（`$BASE/session-<id>/session.v4.jsonl.zstd` 或 `$BASE/<uuid>/session.v4.jsonl.zstd`，目录形态见下）。**不会自动回退的只有手拼的 `BASE` 与 `--session` 路径**——worktree 内一律用上面的主仓根公式或主仓绝对路径。
- **按主仓根现场推导，不要手抄旧路径**：仓库目录换过 cwd，旧 cwd 的会话目录（如 `--home-ockham-projects-dztrader--`）可能仍在磁盘上、与新目录并存；按旧绝对路径手抄不会报错，只会静默读到旧会话、漏掉当前目录的新会话。
- 同一 cwd 的会话共享一个父目录，**目录名两种形态并存，但前缀不是判据**——判据是 `session` 首事件的顶层字段（`origin` / `parentSession` / `delegationDepth`，见 §2；数量随会话增长而漂移，这里不写死）：

  | 目录名 | `session` 首事件 | 含义 |
  |---|---|---|
  | `session-<uuid>/` | 多数 `origin=null`、无 `parentSession`；少数 `origin=side`、带 `parentSession` | 主会话；`origin=side` 是侧会话（不是子代理） |
  | `<uuid>/` | `origin=subagent`、有 `parentSession`、`delegationDepth` 1 / 2 | 子代理会话（L1 / L2） |

  `retro_extract.py --all` 只 glob `session-*/`，因此会扫到主会话和 `origin=side` 的侧会话，**不扫**无前缀的子代理会话——这是有意为之，不是漏扫（子代理用 `--session` 指定会话文件提取，digest 头部会带 `label` / `parentSession`，见 §3）。
- 文件是 **zstd 压缩的 JSONL**（一行一个事件）：`zstd -dc "$BASE/session-<id>/session.v4.jsonl.zstd"`。不要用 `cat` 直接读；先 `zstd -dc` 再 `jq` / `grep`。
- 拼路径时目录名原样拼：`session-<uuid>/` 带前缀，`<uuid>/` 不带——漏写/多写 `session-` 会得到 `session file not found`。用 `ls "$BASE" | grep <uuid>` 确认形态，不要凭记忆拼。

## 2. 事件格式（jsonl.zstd）

首行是会话元数据；之后每行 `{"type": "...", "time": <ms>, "data": {...}}`。复盘常用事件：

| `type` | 关键字段 | 用途 |
|---|---|---|
| `session` | `id` / `createdAt` / `cwd` / `parentSession` / `origin` / `delegationDepth` | 会话元数据（**字段在事件顶层，不是 `.data` 下**；`parentSession` 可区分主会话/子代理，子代理 L1 / L2 的 `delegationDepth` 为 1 / 2） |
| `subagent/descriptor` | `data.label` | 子代理会话的派发描述（如「实现 #1245 脚本修复」「Spec 轴独立审查」）；子代理无 `session/title`，按票定位靠它 + `session.parentSession`（见 §3） |
| `session/title` | `data.title` | 会话标题（常用于把票号映射到主会话；子代理会话没有该事件） |
| `user/message` | `data.source.kind`（`user`/`subagent`/…）、`data.content[].text` | 人工消息 vs 子代理回报 |
| `assistant/message` | `data.message.content[]`（`text` / `tool-call`） | 助手文本与工具调用（`tool-call.arguments` 是 JSON 字符串） |
| `tool/result` | `data.message.content[].text`、`toolCallId` | 工具输出（bash 输出里含 `[exit code: N]`） |
| `job/settled` | `data.status` / `startedAt` / `finishedAt` | 后台作业耗时与成败（等 CI 的长作业都在这里） |
| `llm/retry` | `data.failure.code` / `message` | 模型重试（`TRANSPORT` / `TIMEOUT`，复盘 provider 稳定性用） |
| `step/start`、`turn/start` | — | 统计步骤/轮次 |

## 3. 按票号找到对应会话

### 主会话：`session/title` 与首条 human 消息

优先看 `session/title` 与首条 human 消息：

```bash
sid=<session-id>
f="$BASE/$sid/session.v4.jsonl.zstd"
zstd -dc "$f" | jq -r 'select(.type=="session/title") | .data.title'
zstd -dc "$f" | jq -r 'select(.type=="user/message" and .data.source.kind=="user") | .data.content[]? | select(.type=="text") | .text' | head -3
```

一次扫全部主会话的标题（子代理会话没有 `session/title`，循环对它们无输出）：

```bash
for d in "$BASE"/*/; do
  zstd -dc "$d/session.v4.jsonl.zstd" 2>/dev/null \
    | jq -r --arg id "$(basename "$d")" 'select(.type=="session/title") | "\($id)\t\(.data.title)"'
done
```

### 子代理会话：`parentSession` + `subagent/descriptor` 的 `data.label`

子代理会话（`origin=subagent`，L1 / L2）**既没有 `session/title`，也没有首条 human 消息**（`user/message` 的 `source.kind` 常见 `agent-instructions` / `agent-message` / `runtime-context` / `subagent-settled` 等，没有 `user`），上面的 title / human 配方对它们全部失效。按票定位改用：

- `session` 首事件**顶层**的 `parentSession`（不是 `.data.parentSession`——取错会全部得到 `-`）：L1 的 parent 是主会话（`session-<uuid>`），L2 的 parent 是 L1，`delegationDepth` 分别为 1 / 2；可再结合同层的 `createdAt` 排序。
- `subagent/descriptor` 事件的 `data.label`（派发时的描述，如「实现 #1245 脚本修复」「Spec 轴独立审查」）。

`scripts/retro_extract.py --map` 只读列出会话映射（不依赖 jq，覆盖 `$BASE/*/session.v4.jsonl.zstd`），输出每行 `<session-id>\tparent=<parent|->\tlabel=<label|->`（字段缺失/空/非字符串输出 `-`，字段内 `\t` `\r` `\n` 归一为空格）：

```bash
# 先按近时过滤：只扫最近 30 分钟有更新的会话（文件 mtime 窗口，含边界；过滤在解压前完成）
python3 scripts/retro_extract.py --map --since 30
```

- **先过滤再扫描**：本 cwd 有 2k+（2026-12-30 Linux x86_64 单次全量统计 2,262）个会话目录，旧版内联 shell 循环（全量 `zstd -dc` + `jq`，逐个会话一次）同机单次全量实测 **73s**、输出 >100 KB（取证见 2026-12-30 wave1 retro 报告 §2 C-1，属本机材料）；新入口 `--map --since 30` 同机实测 0.12s（只扫到 4 个近期会话）。`--since <minutes>` 只对 `session.v4.jsonl.zstd` 的 mtime `>= now - minutes*60`（含边界）的会话启动 zstd，元数据流式读到首个 `session` 事件与 `subagent/descriptor` 即停（通常前 2 个事件）；窗口外文件不启动 zstd、不读取。
- `--map` **不带过滤 = 全部会话**（输出字段与旧 §3 内联 shell 循环口径一致，但全量扫描可能较慢）；排序按会话文件 mtime 降序、mtime 相同按 session-id 升序。
- 输出口径：`parent` 取首个 `session` 事件顶层 `parentSession`（不是 `.data.parentSession`——取错会全部得到 `-`）；`label` 取 `subagent/descriptor` 的 `data.label`；缺失/空/非字符串为 `-`。`origin=side` 侧会话有 `parent` 但无 descriptor → `label=-`。
- `session-` 前缀目录：多数是主会话（`origin=null`、无 `parentSession`，输出 `parent=- label=-`，仍按上面的 title / human 配方定位）；**前缀不是判据**——实测有 `origin=side` 的 `session-` 前缀侧会话（如 `session-3781b608-c5e9-42ab-8515-c61fc97e001a`），带 `parentSession` 但无 `subagent/descriptor`（输出 `parent=session-7a601934-7fb2-40bc-926b-764465231b60 label=-`），它不是子代理。
- 无前缀目录：子代理会话（`origin=subagent`、`delegationDepth` 1 / 2、带 `subagent/descriptor`）：`parent=` 指向派发它的会话（L1 → 主会话，L2 → L1），`label=` 是派发描述。
- 判据是 `session` 首事件顶层字段：**子代理 = `origin=subagent`**（有 descriptor、`delegationDepth` 1 / 2）；`origin=null` 是主会话、`origin=side` 是侧会话，后两者都不是子代理。不要只看目录前缀，也不要只看 `parentSession` 非空。

真实例子（2026-12-28，`$BASE=~/.dsh/sessions/--data-projects-dztrader--/`）：

| 形态 | session-id | 定位证据 |
|---|---|---|
| 主会话 | `session-8f4b2ccd-d67b-40de-93fe-6c344c2ad179` | `session/title` 有值（如 `/implement /retro #1228到 #1240 按`），首条 human 消息为 `/implement /retro` + `#1228到 #1240`；`--map` 输出 `parent=- label=-` |
| L1 | `3409c06b-593f-4423-acf7-c473e7be650c` | `parent=session-8f4b2ccd-d67b-40de-93fe-6c344c2ad179`、`label=实现 #1245 脚本修复`（`delegationDepth=1`） |
| L2 | `97183462-fa56-409e-96f2-dffae7b5fae5` | `parent=033c3e95-9102-4047-a28f-18a8dfbc6980`、`label=Spec 轴独立审查`（`delegationDepth=2`）；其 parent 是 L1 `033c3e95…`（`label=实现 #1233 交易数据页`，`parent=session-8f4b2ccd…`） |

只看某个会话派生的全部子代理会话（L1 + L2，沿 `parentSession` 递归展开；只纳入有 descriptor label 的会话，`label=-` 的 `origin=side` 侧会话既不计入也不作为桥接节点；不含 `SID` 自己）：

```bash
MAIN=session-8f4b2ccd-d67b-40de-93fe-6c344c2ad179
python3 scripts/retro_extract.py --map --children "$MAIN"
```

- `--children` 的 SID 接受完整 session-id，或会话目录/文件路径（归一到目录名）；无后代时输出为空、退出 0。
- `--since` 与 `--children` 同给时，先在时间窗内扫描候选，再在窗口内递归——窗口外的中间节点会断开链。
- 不带 `--since` 时先全量扫描再按 parent 链递归（可能较慢）；`--since` 窗口同样按文件 mtime（含边界）过滤。

digest 头部自描述：`retro_extract.py` 对带 `parentSession` / descriptor 的会话在 `# retro digest` 头额外输出 `- label:` / `- parentSession:`（对应字段缺失时省略，主会话两者都无故输出不变），`--session` 也能直接对子代理会话出 digest。

## 4. 提取成时间线/摘要

提取器已沉淀为 [scripts/retro_extract.py](../../scripts/retro_extract.py)（只读、无 Python 第三方依赖，依赖 `zstd` CLI；2026-10-26 从临时脚本转正）：

```bash
# 先按 §1 定义 BASE（从主仓根推导，worktree 内同样适用）：
MAIN_REPO="$(cd "$(git rev-parse --path-format=absolute --git-common-dir)/.." && pwd -P)"
BASE="$HOME/.dsh/sessions/--$(printf '%s' "$MAIN_REPO" | sed 's#^/##; s#/#-#g')--"

# 本 cwd 最新 `session-*` 目录（主会话或 origin=side 侧会话，见 §1）
python3 scripts/retro_extract.py --latest
# 指定会话（复盘当前会话时传路径；当前会话的尾部事件在 turn 结束才落盘）
# 注意目录形态：主会话 `session-<uuid>/`、子代理 `<uuid>/`（§1；路径按实际目录名原样拼）
python3 scripts/retro_extract.py --session "$BASE/session-<session-id>/session.v4.jsonl.zstd"
# 最近 5 个 `session-*` 目录（主会话 + origin=side；不含无前缀子代理）批量出 digest
python3 scripts/retro_extract.py --all --recent 5
```

输出 `.cache/retro/<session-id>-digest.md`，已按复盘需要汇总：轮次墙钟、人工消息、审批（`approval/asked`）、工具失败（`isError`）、≥60s 长作业（`job/settled`）、子代理调用、工具计数、`llm/retry`。再按复盘候选（导航 / 自动检查 / 规范 / AGENTS / 工具经济 / 信息获取）归类。

### 4.1 墙钟分解（`--decompose`）

`--decompose` 只**追加** `## decompose` 小节，默认输出一字不改：

```bash
python3 scripts/retro_extract.py --latest --decompose
python3 scripts/retro_extract.py --session "$BASE/session-<session-id>/session.v4.jsonl.zstd" --decompose
```

口径：`turn_wall = model_gen + tool_exec + idle`，每个事件只计一次——`model_gen` 取该 step 内首个 `assistant/message − step/start`；`tool_exec` 按 `callId` 配对 `tool/call ↔ tool/result` 并取**区间并集**（同一 turn 内并行调用不重复叠加）。`ask_user_question` 阻塞与等待型工具（`wait_agent` / `job_output(wait=true)`）**是 `tool_exec` 的子集**，只单列次数与总时长，绝不再加进守恒等式；两个 turn 之间的人工停顿（轮间 idle）不属于任何 turn。

**数据源分工**：等待时长走 `tool/call ↔ tool/result` 的 callId 配对（工具自身真实阻塞区间），`job/settled` 事件只喂既有的「≥60 s 长作业」小节、不进四分类——两者口径不同（前者是 agent 视角的等待，后者是后台作业视角的生命周期），混用会把同一次等待算两遍。

**数据判据（下次别把 span 当耗时）**：会话的 `span = max(time) − min(time)` 包含轮间空档与人工应答，**不等于审查/执行耗时**——107 个带时间盒子会话的实测里，span 相对首轮墙钟会高估 **2.4×**。判据是**首轮墙钟**（`turn 1` 的 `turn_wall`）或 `--decompose` 的四分类，不是日志首尾差。

读契约按节切，不要再用 `sed -n` 按行号分页（改契约后行号即失效，`sysmon.md` 已 105 KB）；**同一规则覆盖所有 >200 行的 `docs/` 文档，以及体积大 / 长行多的文档**（`docs/agents/flaky-tests.md` 仅 95 行但约 73 KB 且无编号节；其中 70 KB 级长行**登记表**例外——按规则 3 用 `scripts/flaky_lookup.py` 紧凑检索，不按标题切 `登记表` 整表 dump）：

```bash
python3 scripts/contract_slice.py sysmon §2.9              # 切一节（默认不含子节）
python3 scripts/contract_slice.py sysmon §2.9 --children   # 含子节
python3 scripts/contract_slice.py --list                   # 全部契约的编号标题（替代 grep '^##'）
python3 scripts/contract_slice.py <stem> 规则              # docs 无编号节：按标题名切（--outline 先看标题）
```

未知契约/未知节号会 exit 1 并给候选（同父级下的兄弟节，而非全文件模糊匹配）；无编号小节按标题名切（全等 / 空白折叠 / 唯一前缀，`--outline` 列候选）；围栏代码块里的假标题不算节。

`flaky-tests.md` 规则 3 已指向登记表的紧凑检索入口 `scripts/flaky_lookup.py`：按测试名 / 测试文件 / 关键字过滤，每命中行一条 ≤240 字符摘要（表行号 / 测试名 / 平台 / 处置摘要），命中后按摘要行首的 `L<行号>` 用 `--full <行号>` 取整行原文：

```bash
python3 scripts/flaky_lookup.py '<测试名|测试文件|关键字>'   # 多个模式为 AND；每命中行一条 ≤240 字符摘要（无命中 stdout 为空、exit 1）
python3 scripts/flaky_lookup.py --full <行号>               # 取整行原文（不截断）
python3 scripts/flaky_lookup.py --help                     # 用法 / 输出格式 / 退出码
```

找「今天有哪些主会话」时按 mtime 看 `session-*/` 并抽查首条 human 消息（Linux `find -printf`；路径含空格也安全）：

```bash
while IFS= read -r f; do
  first=$(zstd -dc "$f" 2>/dev/null \
    | jq -r 'select(.type=="user/message" and .data.source.kind=="user") | ([.data.content[]? | select(.type=="text") | .text] | join(" "))' \
    | head -1)
  echo "$(basename "$(dirname "$f")") :: ${first:0:90}"
done < <(find "$BASE" -maxdepth 2 -path '*/session-*/session.v4.jsonl.zstd' -printf '%T@ %p\n' \
  | sort -rn | head -10 | cut -d' ' -f2-)
```

**注意**：`.cache/` 不在版本控制内，跨会话保留但可随时被 `rm -rf`；需要长期保留的结论写进 issue/ADR，不写进 `.cache/`。

### 4.2 digest 里的「预期红」与只读噪声（#424 AC5，口径 #676 / #1386 收窄，#1415 补残余枚举）

`## masked failures` 只收**交付面**的实红（`isError` 为 false、但输出里有 `rc=[1-9]` / `FAILED` / `FAIL:` / 行首 `error:`）。四类不算：

- **`--selftest` 命令整条跳过**：每个检查器都有「必须拒绝」的自测（`review_marker.py --selftest` 预期打印 `-> refuse -> rc=3`）。#413 的 digest 3/3 条全是这种预期输出——逐条排除本身就要花掉复盘的注意力。输出行以 `selftest` 开头的同样忽略。
- **只读命令的 `rc=[1-9]` / 行首 `error:` 不计**：`sed -n` / `cat` / `grep` / `file` / `git show` / `git diff` / `git rev-parse` / `contract_slice.py` / 只读 `check_ledger.py` / `flaky_lookup.py` 查询的输出是被引用的文本（#412 的一条就是 `sed` 读到 preflight 注释里的 `rc!=0`；#1409 收录 `flaky_lookup.py` 与 `git diff` / `git rev-parse` 等只读查询；#1415 补 `file` 只读查询、无脚本的 `python`/`python3 --version`（等价 `-V`，`-c`/`-m` 仍拒绝）与 shell 分组 `{ … }` 控制词）。#1284 起，常见**无害只读复合命令**同样整体豁免、不再产生 masked failure：`for …; do …; done` / `if …; then …; fi` 控制词（循环/分支体逐段判定，体里出现门禁/写命令仍整体非只读；#1415 起 shell 分组 `{ … }` 按同一逐段口径判定，组内写/门禁命令仍整体非只读）、`[` / `test` / `read` 内置命令、`||` / `&&` 每段只读、`python3 <script.py> --help` 与直接 `*.py --help`（拒绝 `python3 -c …` 与 `gate.sh` 等 shell 门禁脚本的 `--help`）、仅 `mkdir -p .cache` / `mkdir -p .cache/<子树>` 的脚手架、`git status` / `git log` / `git branch --show-current` 等只读状态查询（`git branch -d/-D/-m/-M/-c/-C/--delete/--move/--copy/--set-upstream-to/--unset-upstream/-f/--force` 等写形态仍非只读；#1409 只读 git 子命令另有 `diff` / `rev-parse` / `ls-files` / `ls-remote` / `merge-base` / `for-each-ref`；#1415 起 git 子命令判定先跳过公认全局只读选项 `-C <path>` / `-c <name>=<value>` / `--git-dir` / `--work-tree` / `--no-pager` / `--paginate`，`--output`、`fetch`、`worktree add/remove`、`push`、`branch` 写形态等仍非只读）、`flaky_lookup.py` 无命中 rc=1 与 `--full` 非法行 `error:` rc=2 也不产生 masked failure。写命令/门禁命令（`gate.sh build|test`）、读日志/CI artifact 的 `FAILED` / `FAIL:`、写文件重定向（`>` / `>>`，安全的 `2>/dev/null` / `2>&1` 除外）、`--selftest` / `DZ_EXPECT_RED=1` 口径不变。
- **读源码/文档的只读命令连 `FAILED` / `FAIL:` 也不计**（#676 复盘 #656–#659）：`sed -n … scripts/check_docs_links.py` 读到 `print(f"FAIL: ...")`、`cat docs/agents/retro-evidence.md` 读到本节的 `FAILED`，都不是失败——#657 digest 2 条、#659 digest 1 条全是这种。**但读日志/CI artifact 仍照常计入**（`.log` / `LastTest` / `Testing/Temporary` / `.cache/ci` / artifact 路径、`cat log.txt`）：那才是管道吞掉退出码时补捞实红的证据来源。
- **反向验证用 `DZ_EXPECT_RED=1` 标注**：拿旧代码跑一遍、确认新测试真的会红，是**有意取到的证据**，不是交付失败。命令前加 `DZ_EXPECT_RED=1`，条目仍进 digest 但带 `expected=expect-red`（#411 的「旧代码测试失败」就是这种）。不标注就只能靠人读 digest 判断。

**手写 CI 轮询指标的口径**（#676 收窄调用形态，#1386 再区分轮询与一次性查询）：只数 bash/shell 工具的 `command` 里**真实调用形态**（`gh run list|view` / `gh pr checks` / `gh api … actions/runs`），先剥掉引号内文本——URL（`…/actions/runs/<id>`）、AGENTS 引文、复盘自己 grep 指标名的命令都不再计入（旧口径下 #656 报 19 而实际 gh 端点调用 5 次、#659 报 1 而实际 0 次）。#1386 起只有带**轮询证据**的调用才进 `hand-written CI polling`：命令含循环（`for` / `while`）、`sleep`、`--watch`、`--log`（含 `--log-failed`），或同一条命令多次调用 CI 端点，或同一会话内反复调用（≥2 个 CI 端点命令，同命令 ≥2 次亦然）。**一次性元数据/快照查询不计**（典型 `gh run view <id> --json … --jq …`，以及无轮询证据的单次 `gh run list` / `gh pr checks`），只保留在 `command patterns` 的端点原始计数里；`gh api … actions/runs` 单次直接调用仍计（#618 的量化对象），走 `wait-ci.sh` / `ci-log.sh` 的调用从不计入。

### 4.3 判定命令独立、长输出保尾（#1393）

**判定命令与计数单独一条 bash 调用，不与大文档转储拼在一起。** 宿主 bash 的输出超长时只保留尾部——#1393 实测一条输出达 64 KB 后被截尾，位于头部的 `git grep -n -F '<字面串>' -- . | head` 结果从上下文消失（截断虽打印 spill 文件路径，但没读它）；同一条调用还拼了约 73 KB 的 `sed -n '1,110p' docs/agents/flaky-tests.md`，于是 base `525bb434` 的 10 行精确命中 / 13 行变体命中被写成「0 命中」，票面范围错、PR 多判 `full`（#1385 / PR #1387）。

```bash
# 字面量 grep 与计数各跑一条（git grep 只扫版本控制内文件；.cache/ / build/ 用 read 或显式路径）
git grep -n -F '<字面串>' -- .        # 逐行命中；不与 sed -n / cat / 大文档转储拼同一条 bash
git grep -c -F '<字面串>' -- .        # 每文件计数（只列命中文件）
git grep -l -F '<字面串>' -- .        # 命中文件清单
git grep -F '<字面串>' -- . | wc -l   # 总行数（0 也打印数字，适合写进结论）
```

- **「0 命中 / 全仓为空」必须附可复核命令 + 计数**：结论里贴命令与实际输出（如 `git grep -F '<字面串>' -- . | wc -l` → `0`）并写明查询范围（`-- .` 只含版本控制内文件）；不写裸「现为 0 命中」。`git grep` 无命中退出码为 1（不是命令失败）；「没看到输出」不等于 0（可能被截断、可能 spill 没读）。**工具输出被截断并给出 spill 路径时用 `read` 工具补读**——`/tmp/dsh-spill-*` 跨调用仍在、`read` 可读，bash 里 `ls` / `grep` 看不到不代表文件失效。
- **重要输出先控制行数或落 `.cache/`**：大文档不整份 dump，>200 行 / 长行文档按节 / 标题用 `contract_slice.py` 取；`flaky-tests.md` 登记表这类长行表按 `flaky-tests.md` 规则 3 的入口走 `scripts/flaky_lookup.py`（用法见 `--help`：每命中行 ≤240 字符摘要，`--full <行号>` 取整行原文）；长列表用 `git grep -l` / `wc -l` 计数替代逐行输出；确需全文就 `... > .cache/<票号>-grep.txt` 再用 `read` 读。

## 5. 其他取证源

- CI：`gh run list --limit N --json ...`；失败日志用 `./scripts/ci-log.sh <run-id>`（完整日志落 `.cache/ci/`）。
- issue/PR 时间线：`gh issue view <n> --json state,closedAt,comments`、`gh pr view <n> --json state,mergedAt,mergeCommit`——复盘「关单是否早于合并」这类问题必须用时间戳，不靠记忆。
- 会话里的临时产物（handoff、close 报告、审查缓存）一般在 `.cache/`；同样是 gitignored。
