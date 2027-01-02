#!/usr/bin/env python3
"""retro_extract.py — 把 DSH 会话日志提取成复盘 digest（只读）。

DSH 会话日志：`~/.dsh/sessions/--<cwd 转义>--/<session>/session.v4.jsonl.zstd`
（zstd 压缩 JSONL；详见 docs/agents/retro-evidence.md）。

产出 `.cache/retro/<session-id>-digest.md`，含：轮次墙钟、人工消息、审批、工具失败、
>=60s 长作业、子代理调用、工具计数、LLM 重试——按复盘候选归类前的原始证据。
子代理会话的 digest 头部额外输出 `label`（`subagent/descriptor` 的 `data.label`）与
`parentSession`（`session` 首事件顶层字段）；字段缺失时保持原输出（#1250）。

工具失败有两类来源（#284 复盘 AC8）：
  failures        `message.isError == true` 的工具结果（原有口径）。
  masked failures `isError == false`，但**输出文本**里已经有失败证据——典型是
                  `cmd; echo rc=$?` 把非零退出码吞掉，宿主看不到 isError。按行匹配
                  `rc=[1-9]` / `FAILED` / `FAIL:` / 行首 `error:`，同一 tool call 只记
                  第一条命中（附命中行前 160 字），最多 40 条，避免 digest 爆掉。
                  该小节与 `## failures` 分开，不改变原有小节与格式；`isError == true`
                  的结果不进本小节（已在 failures 里，避免同一事件记两次）。
  只读命令豁免（#316 AC6 / #424 AC5）`sed -n` / `cat` / `grep` / `git grep` / `git show` /
                  `git diff` / `git rev-parse` 等只读 git 查询 / `gh issue view` /
                  `contract_slice.py` / 只读 `check_ledger.py` / `flaky_lookup.py` 查询的
                  输出是被引用的**内容**（契约 payload 表、前端 TS 源码、preflight 脚本里的
                  `rc!=0` 注释），这些命令的行首 `error:` **与 `rc=[1-9]` 都不计**；
                  读源码/文档时 `FAILED` / `FAIL:` 也不计，读日志/CI artifact 时仍照常计入
                  （管道吞掉退出码时还要靠它们补捞实红）。
                  判定用命令文本，复合命令要求每一段都是只读/无害片段；常见无害复合形态
                  （#1284）同样豁免：`for …; do …; done` / `if …; then …; fi` 的控制词
                  （循环/分支体按普通段逐段判定，体里出现门禁/写命令仍整体非只读）、
                  `[` / `test` / `read` 内置命令、`||` / `&&` 每段只读、`*.py --help`
                  （拒绝 `python3 -c` 与 `gate.sh` 等 shell 门禁脚本的 `--help`）、仅
                  `mkdir -p .cache` 的脚手架，以及 `git status` / `git log` /
                  `git branch --show-current` 这类只读状态查询（#1409 扩展只读 git 子命令
                  `diff` / `rev-parse` / `ls-files` / `ls-remote` / `merge-base` /
                  `for-each-ref` 与只读脚本 `flaky_lookup.py`；#1415 补 `python3 --version`
                  （`-V`）、`file`、`{ … }` 分组与 git 全局只读选项
                  `-C` / `-c` / `--git-dir` / `--work-tree` / `--no-pager` / `--paginate`）。
  类型声明豁免（#316 AC6，与命令类型无关）`error: string | null`、`error: ok ? null : ...`
                  这类「声明形状」来自契约/源码内容，同样不计入；只认有限形状，
                  `error: boom` / `error: disk full` 仍是失败。
  预期红豁免（#424 AC5）`--selftest` 命令整条不进本小节——仓库里每个检查器都有「必须拒绝」
                  的自测（`review_marker.py --selftest` 预期打印 `-> refuse -> rc=3`，#413 的
                  digest 3/3 条全是这种预期输出）；按**命令段**判定，复合命令要求每一段都是
                  自测调用或无害片段（`x.py --selftest && gate.sh test` 的门禁段照常计入）。
                  输出行以 `selftest` 开头的同样忽略。
                  反向验证（拿旧代码跑一遍、确认新测试真的会红）在命令前加
                  `DZ_EXPECT_RED=1`：条目**保留**（那是有意取到的证据），但标
                  `expected=expect-red`，不会被读成交付失败（#411 的「旧代码测试失败」）。

用法:
  python3 scripts/retro_extract.py --latest                # 本 cwd 最新主会话
  python3 scripts/retro_extract.py --session <path.zstd>   # 指定会话文件
  python3 scripts/retro_extract.py --all --recent 5        # 最近 5 个主会话逐个出 digest
  python3 scripts/retro_extract.py --latest --out .cache/retro
  python3 scripts/retro_extract.py --latest --decompose    # 追加 turn 内墙钟分解小节
  python3 scripts/retro_extract.py --map                   # 全部会话映射（全量扫描，可能慢）
  python3 scripts/retro_extract.py --map --since 30        # 仅最近 30 分钟内有更新的会话
  python3 scripts/retro_extract.py --map --children <sid>  # 某会话的递归子代理后代

会话映射（--map，只读、只用标准库 + zstd CLI，不解压窗口外会话）:
  输出每行 `<session-id>\tparent=<parent|->\tlabel=<label|->`：`parent` 取首个
  `session` 事件顶层 `parentSession`（缺失/空为 `-`），`label` 取
  `subagent/descriptor` 的 `data.label`（缺失/空/非字符串为 `-`）；字段里的
  `\t` / `\r` / `\n` 归一为空格。按会话文件 mtime 降序排序，mtime 相同按会话目录名
  升序。--map 不带过滤 = 列出全部会话（等价旧 §3 内联 shell 循环口径；可能较慢）；
  --since <分钟> 只用 stat/mtime 过滤，`mtime >= now - N*60`（含边界）才解压读取；
  --children <session-id> 只输出该会话的递归后代（不含自己，沿 `parentSession`
  展开；只纳入 descriptor label 非 `-` 的会话，无 descriptor 的 side 会话不计入、
  也不作为桥接节点），SID 接受 session-id 或会话目录/文件路径；--since 与
  --children 同给时只在时间窗内候选里递归（窗口外的中间节点会断开链）。
  --since / --children 只允许与 --map 同用；参数非法由 argparse 报错 exit 2。

墙钟分解口径（--decompose，只追加 `## decompose` 小节，不改变原有输出）:
  turn_wall = model_gen + tool_exec + idle      守恒关系，每个事件只计一次
  model_gen   = Σ(该 step 内首个 assistant/message − step/start)，每个 step 计一次
  tool_exec   = Σ(tool/result − 对应 tool/call)，按 callId 配对、每个 callId 只计一次；
                同一 turn 内并行的多个调用按区间并集计（不重复叠加）
  idle        = turn_wall − model_gen − tool_exec（下界 0）
  ask 阻塞     = ask_user_question 的 result − call，**是 tool_exec 的子集**，单列不重复计入
 等待型工具   = wait_agent / `job_output(wait=true)` 的 result − call，同样是 tool_exec 的
                子集，单列次数与总时长；非阻塞的 `job_output(wait=false)` 不计入
  未闭合 turn（当前会话尾部，无 turn/end）若已有时间戳就列出 model/tool 秒数与
  ask/wait 子集计数并标注，但**不计入整会话合计**（wall 未知，无法做占比）。

依赖：Python 3.10+ 标准库 + `zstd` CLI（不引入 Python 第三方依赖）。
注意：当前会话在 turn 结束才落盘后续事件；复盘“已结束的会话”最完整。
退出码: 0=成功, 2=找不到会话/zstd/解析失败。
"""

from __future__ import annotations

import argparse
import collections
import json
import posixpath
import re
import shlex
import shutil
import subprocess
import sys
import time
from pathlib import Path

LONG_JOB_SEC = 60
SUBAGENT_TOOLS = ("subagent", "subagent_fork", "spawn_teammate", "workflow")
# 墙钟分解（--decompose，#309 AC9）：等待型工具是 tool_exec 的子集，单列次数与总时长。
# `job_output` 只有 `wait=true` 才是等待型（`wait=false` 是即时取结果，按普通工具计）。
ASK_TOOL_NAMES = frozenset({"ask_user_question"})
WAIT_TOOL_NAMES = frozenset({"wait_agent"})
BLOCKING_JOB_TOOL = "job_output"
_SAFE_CHAR_RE = re.compile(r"^[A-Za-z0-9._-]$")
# 自掩码实红（#284 AC8）：isError=false 但工具输出文本里已有失败证据。模式保持有限，
# 只认退出码与非零标记，不做自然语言判定；同一 tool call 只记第一条命中。
# **只对命令类工具生效**：`read` / `grep` / `diff` 的输出里出现 `FAILED`、`error:` 是
# 被查看的内容（日志、测试源码、CI 日志），不是本次调用的失败，否则 digest 全是误报
# （#289 审查 conformance 8）。
MASKED_FAILURE_LIMIT = 40
MASKED_FAILURE_TOOL_NAMES = frozenset({"bash", "shell", "job_output", "wait-ci"})
MASKED_FAILURE_RES = (
    # cmd; echo rc=$? 把非零退出码吞掉的形态
    ("rc!=0", re.compile(r"\brc=([1-9][0-9]*)\b")),
    ("FAILED", re.compile(r"\bFAILED\b")),
    ("FAIL:", re.compile(r"\bFAIL:")),
    ("error:", re.compile(r"^\s*error:")),  # 工具自己打印的 error 行（宿主未标 isError）
)

# 手写 CI 轮询指标（#618 AC：可选量化，供下一轮复盘对比「等 CI 只允许 wait-ci.sh」纪律）。
# 背景：CI 专题会话 10 turns / 56.4 ks 里手写轮询 91 条（`gh api runs/<id>/jobs`、
# `gh pr checks` + sleep），是 `wait-ci.sh` 12 次的 7 倍，9 个手写循环合计 109 分钟。
# 这里只统计**真实轮询调用**的次数——会话事件不足以可靠还原循环边界，重复次数已足以量化
# 纪律执行情况；digest 里与 wait-ci 次数并排打印，比值即指标。
#
# #676（复盘 #656–#659）收窄口径：旧实现用子串匹配整条 `arguments`（含 description / prompt），
# 于是 URL（`https://github.com/.../actions/runs/<id>`）、AGENTS 里被引用的规则原文、以及
# 「引用指标名」的分析命令全被算成轮询（#656 digest 报 19，实际 gh 端点调用 5 次；#659 报 1，
# 实为复盘自己 grep 指标名）。现在只认 bash/shell 工具的 `command`，先剥掉引号内文本，再按
# 真实调用形态（`gh run list|view` / `gh pr checks` / `gh api ... actions/runs`）匹配。
#
# #1386（2027-01-01 wave #1364 interim retro #1）再收窄：一次性元数据查询（典型
# `gh run view <id> --json ...`，无循环 / sleep / `--watch` / `--log`）不是「等 CI 的轮询」。
# 计入 `hand-written CI polling` 的调用须有轮询证据：命令含循环（`for` / `while`）/
# `sleep` / `--watch` / `--log`，或同一条命令多次调用 CI 端点，或同一会话内反复调用
# （≥2 个端点命令 / 同命令 ≥2 次）。一次性查询只保留在 `command patterns` 的端点原始统计。
# `gh api ... actions/runs` 是 #618 的量化对象，单次直接调用仍计（#1386 的「仍计」形态）。
HAND_POLL_RES = (
    ("gh run list", re.compile(r"(?<![/\w])gh\s+run\s+list\b")),
    ("gh run view", re.compile(r"(?<![/\w])gh\s+run\s+view\b")),
    ("gh pr checks", re.compile(r"(?<![/\w])gh\s+pr\s+checks\b")),
    ("gh api actions/runs", re.compile(r"(?<![/\w])gh\s+api\b[^\n]*\bactions/runs\b")),
)
HAND_POLL_TOOL_NAMES = frozenset({"bash", "shell"})
# 即使单次也计入的端点（issue #1386 明确列为「仍计」的直接 API 调用）。
_HAND_POLL_ALWAYS_KINDS = frozenset({"gh api actions/runs"})
# 轮询证据：循环 / sleep（`for` / `while` / `sleep` 词元）与 `--watch` / `--log` 旗标
# （`--log-failed` 同样算）。在剥掉引号文本后再判定，避免引文误命中。
_HAND_POLL_LOOP_RE = re.compile(r"\b(?:for|while)\b")
_HAND_POLL_SLEEP_RE = re.compile(r"\bsleep\b")
_HAND_POLL_WATCH_RE = re.compile(r"(?<![\w-])--watch(?![\w-])")
_HAND_POLL_LOG_RE = re.compile(r"(?<![\w-])--log(?:-failed)?(?![\w-])")
_QUOTED_TEXT_RE = re.compile(r'"[^"]*"|\'[^\']*\'')


def _hand_poll_stripped(command: str) -> str:
    return _QUOTED_TEXT_RE.sub("", command)


def hand_poll_endpoint_kinds(command: str) -> list[str]:
    """命令里真实出现的 CI 端点种类（去重、按声明顺序；引号内文本与 URL 不算）。

    这是 #676 的原始端点识别，`command patterns` 保留它，不随 #1386 的轮询判定变化。
    """
    if not command.strip():
        return []
    stripped = _hand_poll_stripped(command)
    return [label for label, pattern in HAND_POLL_RES if pattern.search(stripped)]


def hand_poll_occurrences(command: str) -> list[str]:
    """命令里每一次 CI 端点调用（按出现次数，每条一项）。"""
    stripped = _hand_poll_stripped(command)
    occurrences: list[str] = []
    for label, pattern in HAND_POLL_RES:
        occurrences.extend([label] * sum(1 for _ in pattern.finditer(stripped)))
    return occurrences


def hand_poll_kinds(command: str, *, session_repeat: bool = False) -> list[str]:
    """命令里计入 `hand-written CI polling` 的调用（按出现次数，每条一项）。

    一次性元数据查询（典型 `gh run view <id> --json ...`）不计，除非命令含轮询证据
    （循环 / sleep / `--watch` / `--log` / 同命令多次端点）或会话内重复调用
    （`session_repeat=True`，由 `extract` 按整会话的端点命令数 ≥2 判定）；`gh api ... actions/runs`
    单次也按旧口径计。
    """
    occurrences = hand_poll_occurrences(command)
    if not occurrences:
        return []
    if session_repeat:
        return occurrences
    stripped = _hand_poll_stripped(command)
    has_polling_shape = (
        len(occurrences) >= 2
        or _HAND_POLL_LOOP_RE.search(stripped)
        or _HAND_POLL_SLEEP_RE.search(stripped)
        or _HAND_POLL_WATCH_RE.search(stripped)
        or _HAND_POLL_LOG_RE.search(stripped)
    )
    if has_polling_shape:
        return occurrences
    return [label for label in occurrences if label in _HAND_POLL_ALWAYS_KINDS]

# 预期红（#424 AC5）：下列命令的「失败」是**设计内**的，不能算交付失败。
#   - `--selftest`：仓库里每个检查器都有「必须拒绝」的自测（`review_marker.py --selftest`
#     预期打印 `-> refuse -> rc=3`）。#413 的 digest 3/3 条 masked failure 全是这种
#     预期输出，读 digest 时要先花时间逐条排除，才有机会看到真红。
#   - `DZ_EXPECT_RED=1`：反向验证（拿旧代码跑一遍、确认新测试真的会红）的显式标注。
# `--selftest` 命令整条不进本小节；带 `DZ_EXPECT_RED=1` 的条目**保留**（那是有意取到的
# 证据），但打上 `expected=expect-red`，避免被读成交付失败（#411 的「旧代码测试失败」）。
SELFTEST_FLAG = "--selftest"
EXPECTED_RED_MARKER = "DZ_EXPECT_RED=1"
# 自测 harness 自己的输出行前缀（`selftest OK: ...` / `selftest failed: ...`）：不是失败证据。
SELFTEST_OUTPUT_PREFIX = "selftest"
# `expected_red_kind()` 的两种类别，最终写进 digest 的 `expected=` 字段。
EXPECTED_RED_SELFTEST = "selftest"
EXPECTED_RED_REVERSE = "expect-red"

# 只读命令豁免（#316 AC6 / #424 AC5）：`sed -n` / `cat` / `grep` / `git grep` / `gh issue view` /
# `git show` / `contract_slice.py` / 只读 `check_ledger.py` / `flaky_lookup.py` 查询的输出是
# **被引用的内容**（契约 payload 表、前端 TS 源码、preflight 脚本里写着 `rc!=0` 的注释行），
# 其中的行首 `error:` 与 `rc=[1-9]` 都不是本次调用的失败；读源码/文档时 `FAILED` / `FAIL:` 也不计，
# 读日志/CI artifact 时仍照常计入（管道会吞掉退出码，实红还要靠它们补捞）。判定用命令文本：
# 复合命令与管道要求**每一段**都属于只读集合或无害工具（cd / echo / head / tail / wc / ls ...）。
# #1284：无害只读复合命令同样豁免——`for …; do …; done` / `if …; then …; fi` 控制词（体段
# 逐段判定，体里出现门禁/写命令仍整体非只读）、`[` / `test` / `read` 内置命令、`||` / `&&`
# 每段只读、`*.py --help`（拒绝 `python3 -c` 与 `gate.sh` 等 shell 门禁脚本的 `--help`）、
# 仅 `mkdir -p .cache` 的脚手架，以及 `git status` / `git log` / `git branch --show-current`
# 这类只读状态查询。#1409：`flaky_lookup.py` 纳入只读脚本，只读 git 子命令扩展
# `diff` / `rev-parse` 与同类无写副作用查询（`ls-files` / `ls-remote` / `merge-base` /
# `for-each-ref`）；`--output`、`fetch`、`worktree add/remove` 等写形态仍非只读。
# #1415：补 retro-5 残余缺口——无脚本的 `python`/`python3 --version`（`-V`）只读（`-c`/`-m`
# 仍拒绝）、`file` 只读查询、shell 分组 `{`/`}` 按控制词逐段判定、git 子命令判定先跳过公认
# 的全局只读选项（`-C` / `-c` / `--git-dir` / `--work-tree` / `--no-pager` / `--paginate`）。
READ_ONLY_SEGMENT_HEADS = frozenset(
    {
        "cat", "grep", "rg", "head", "tail", "wc", "ls", "echo", "printf",
        "cd", "pwd", "sort", "uniq", "cut", "stat", "true", "read", "[", "test",
        "file",
    }
)
READ_ONLY_GIT_SUBCOMMANDS = frozenset(
    {
        "grep", "show", "status", "log",
        "diff", "rev-parse", "ls-files", "ls-remote", "merge-base", "for-each-ref",
    }
)
READ_ONLY_GH_SUBCOMMANDS = frozenset({"issue", "run", "pr"})
READ_ONLY_GH_ACTIONS = frozenset({"view", "list", "list-files", "download"})
_CONTRACT_SLICE_SCRIPT = "contract_slice.py"
_CHECK_LEDGER_SCRIPT = "check_ledger.py"
# #1409：`flaky_lookup.py` 是 flaky 登记表的只读检索入口（#1402）：无命中 rc=1 与
# `--full` 非法行 `error:` rc=2 都是预期输出，与 contract_slice.py / 只读 check_ledger.py 同口径。
_FLAKY_LOOKUP_SCRIPT = "flaky_lookup.py"
_READ_ONLY_SCRIPTS = frozenset(
    {_CONTRACT_SLICE_SCRIPT, _CHECK_LEDGER_SCRIPT, _FLAKY_LOOKUP_SCRIPT}
)
# 控制结构关键字（#1284 / #1415）：`for` 头部无害；`do` / `then` / `else` / `elif` / `if`
# 与 shell 分组 `{` 剥离后继续按普通段递归判定体命令；`done` / `fi` / `}` 只有不带其它参数
# （安全重定向已剥离）时豁免。组内写命令/门禁命令仍整体非只读。
_SHELL_PREFIX_KEYWORDS = frozenset({"do", "then", "else", "elif", "if", "{"})
_SHELL_CLOSING_KEYWORDS = frozenset({"done", "fi", "}"})
_SHELL_FOR_KEYWORD = "for"
# git 全局只读选项（#1415）：判定子命令前跳过公认无写副作用的全局选项；取值选项接受
# `-C <path>` / `-C<path>` / `-c <name>=<value>` / `--git-dir=<dir>` 等形态，未知全局选项
# 不跳过（保守判非只读）。
_GIT_GLOBAL_READ_ONLY_FLAGS = frozenset(
    {
        "--no-pager", "-P", "--paginate", "--no-optional-locks", "--bare",
        "--literal-pathspecs", "--glob-pathspecs", "--noglob-pathspecs",
        "--icase-pathspecs", "--no-replace-objects",
    }
)
_GIT_GLOBAL_READ_ONLY_VALUE_OPTS = frozenset({"-C", "-c", "--git-dir", "--work-tree"})
# `git branch` 的写形态（#1284）：出现任一即整段非只读；只放行显式列出的展示选项。
_GIT_BRANCH_WRITE_OPTS = frozenset(
    {
        "-d", "-D", "-m", "-M", "-c", "-C", "-f", "-u", "--force", "--delete",
        "--move", "--copy", "--set-upstream-to", "--unset-upstream",
        "--edit-description", "--create-reflog",
    }
)
_GIT_BRANCH_READ_ONLY_OPTS = frozenset(
    {
        "--show-current", "--list", "-l", "-a", "--all", "-r", "--remotes",
        "-v", "-vv", "--verbose", "--no-color", "--color", "--no-column",
        "--column", "--no-abbrev", "--abbrev", "-i", "--ignore-case",
    }
)
_SAFE_REDIRECT_RE = re.compile(r"^\d*>{1,2}(?:&\d+|/dev/null)$")
_SAFE_REDIRECT_OP_RE = re.compile(r"^\d*>{1,2}$")
_SAFE_REDIRECT_TARGET_RE = re.compile(r"^(?:&\d+|/dev/null)$")
_ASSIGNMENT_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*=")

# 类型声明豁免（#316 AC6，与命令类型无关）：`error: string | null`、`error: ok ? null : ...`
# 这类行是契约/源码里的类型声明，不是命令报错。只认三种有限形状，绝不放宽到任意
# `error:`——`error: boom` / `error: disk full` 仍然是失败。
_TYPE_UNION_ERROR_RE = re.compile(
    r"^\s*error:\s*[A-Za-z_$][\w.$<>\[\]{}]*\s*\|\s*(?:null|undefined)\b"
)
_TYPE_KEYWORD_ERROR_RE = re.compile(
    r"^\s*error:\s*(?:string|number|boolean|bigint|symbol|unknown|any|never|void|object|null"
    r"|undefined|Error|Record<[^>]*>|Array<[^>]*>|ReadonlyArray<[^>]*>|Map<[^>]*>|Set<[^>]*>|"
    r"Promise<[^>]*>)\s*(?:;|,|\)|\]|\}|//.*)?$"
)
_TYPE_TERNARY_ERROR_RE = re.compile(r"^\s*error:\s*[A-Za-z_$][\w.$]*\s*\?\s*[^?]*:")


def die(msg: str) -> None:
    print(f"error: {msg}", file=sys.stderr)
    sys.exit(2)


def _encode_project_key(cwd: str) -> str:
    """照抄 DSH projectKey：分隔符合并为一个 `-`，不安全码位转 `~XXXX`，去前导 `-`、截断 251。"""
    if not cwd:
        raise ValueError("cannot encode an empty project path")
    out: list[str] = []
    separator_run = False
    for ch in cwd:
        if ch in "/\\:":
            if not separator_run:
                out.append("-")
            separator_run = True
        elif ch != "~" and _SAFE_CHAR_RE.match(ch):
            out.append(ch)
            separator_run = False
        else:
            out.append(f"~{ord(ch):04X}")
            separator_run = False
    readable = "".join(out).lstrip("-") or "root"
    return f"--{readable[:251]}--"


def _session_root_for(base: Path) -> Path:
    return Path.home() / ".dsh" / "sessions" / _encode_project_key(str(base.resolve()))


def main_sessions(root: Path) -> list[Path]:
    if not root.is_dir():
        return []
    paths = [p for p in root.glob("session-*/session.v4.jsonl.zstd") if p.is_file()]
    return sorted(paths, key=lambda p: p.stat().st_mtime, reverse=True)


def sessions_root() -> Path:
    """会话按「启动时 cwd」分目录；worktree 内复盘时回退到主仓根（日志通常记在主仓下）。"""
    candidates = [Path.cwd()]
    result = subprocess.run(
        ["git", "rev-parse", "--path-format=absolute", "--git-common-dir"],
        capture_output=True,
        text=True,
    )
    if result.returncode == 0 and result.stdout.strip():
        candidates.append(Path(result.stdout.strip()).parent)  # <repo>/.git → <repo>
    result = subprocess.run(["git", "rev-parse", "--show-toplevel"], capture_output=True, text=True)
    if result.returncode == 0 and result.stdout.strip():
        candidates.append(Path(result.stdout.strip()))

    seen: set[Path] = set()
    for base in candidates:
        root = _session_root_for(base)
        if root in seen:
            continue
        seen.add(root)
        if main_sessions(root):
            return root
    return _session_root_for(candidates[0])


def load_events(path: Path) -> list[dict]:
    if not path.is_file():
        die(f"session file not found: {path}")
    try:
        result = subprocess.run(["zstd", "-dc", str(path)], capture_output=True)
    except FileNotFoundError:
        die("zstd CLI not found; install zstd to extract DSH session logs")
    if result.returncode != 0:
        die(f"zstd -dc failed: {result.stderr.decode('utf-8', 'replace').strip()}")
    events: list[dict] = []
    for line in result.stdout.decode("utf-8", "replace").splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            events.append(json.loads(line))
        except json.JSONDecodeError:
            continue
    if not events or events[0].get("type") != "session":
        die(f"cannot parse session log (expected session header): {path}")
    return events


_SESSION_FILE = "session.v4.jsonl.zstd"


def _normalize_tsv_field(value: object) -> str:
    """映射输出字段归一：非字符串/空 → `-`；`\\t` `\\r` `\\n` 变空格保证 TSV 行完整。"""
    if not isinstance(value, str):
        return "-"
    cleaned = value.replace("\t", " ").replace("\r", " ").replace("\n", " ").strip()
    return cleaned or "-"


def _read_session_metadata(path: Path) -> tuple[str, str] | None:
    """流式读单个会话的 `(parent, label)`；无 session 头、或在读完所需元数据前 zstd
    报错时返回 None（跳过该行）；所需元数据已读到后提前停止，不检查后续截断。

    只读到首个 `session` 事件与 `subagent/descriptor` 为止（通常前 2 行）：主会话
    （无 `parentSession`）首行即停；子代理通常第二行就是 descriptor。窗口外文件在
    调用方已按 mtime 过滤，不会启动 zstd。父会话为 `-` 时按旧 §3 配方不再找
    descriptor（`label=-`）。
    """
    try:
        proc = subprocess.Popen(
            ["zstd", "-dc", str(path)],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
        )
    except FileNotFoundError:
        die("zstd CLI not found; install zstd to extract DSH session logs")
    assert proc.stdout is not None
    parent = "-"
    label = "-"
    seen_session = False
    descriptor_seen = False
    stopped_early = False
    try:
        for raw in proc.stdout:
            line = raw.decode("utf-8", "replace").strip()
            if not line:
                continue
            try:
                event = json.loads(line)
            except json.JSONDecodeError:
                continue
            if not isinstance(event, dict):
                continue
            kind = event.get("type")
            if kind == "session" and not seen_session:
                parent = _normalize_tsv_field(event.get("parentSession"))
                seen_session = True
                if parent == "-" or descriptor_seen:
                    stopped_early = True
                    break
            elif kind == "subagent/descriptor" and not descriptor_seen:
                data = event.get("data")
                if isinstance(data, dict):
                    label = _normalize_tsv_field(data.get("label"))
                descriptor_seen = True
                if seen_session:
                    stopped_early = True
                    break
    finally:
        if stopped_early and proc.poll() is None:
            proc.kill()
        returncode = proc.wait()
        proc.stdout.close()
    if not stopped_early and returncode != 0:
        return None  # 读完所需元数据前 zstd 报错（损坏/截断）：跳过该行，不使整次 map 失败
    if not seen_session:
        return None
    return parent, label


def _normalize_session_id(raw: str) -> str:
    """`--children` 的 SID 归一：接受 session-id，或会话目录/文件路径 → 目录名。"""
    text = raw.strip()
    if not text:
        return ""
    path = Path(text)
    if path.name == _SESSION_FILE:
        return path.parent.name
    return path.name


def _children_rows(
    rows: list[tuple[str, str, str]], children: str
) -> list[tuple[str, str, str]]:
    """沿 `parentSession` 递归保留 `children` 的后代（不含自己，只走 label 非 `-` 的节点）。"""
    target = _normalize_session_id(children)
    by_parent: dict[str, list[tuple[str, str, str]]] = collections.defaultdict(list)
    for row in rows:
        by_parent[row[1]].append(row)
    keep: set[str] = set()
    visited: set[str] = {target}
    frontier = [target]
    while frontier:
        current = frontier.pop(0)
        for sid, _parent, label in by_parent.get(current, []):
            if sid in visited or label == "-":
                continue  # side / 无 descriptor 的会话不计入，也不作为桥接节点
            visited.add(sid)
            keep.add(sid)
            frontier.append(sid)
    return [row for row in rows if row[0] in keep]


def session_map(
    root: Path,
    *,
    since_minutes: int | None = None,
    children: str | None = None,
    now: float | None = None,
) -> list[str]:
    """只读会话映射，每行 `<session-id>\\tparent=<parent|->\\tlabel=<label|->`（#1284）。

    扫描 `root/*/session.v4.jsonl.zstd`，按会话文件 mtime 降序、mtime 相同按 session-id
    升序输出；`parent` 取首个 `session` 事件顶层 `parentSession`，`label` 取
    `subagent/descriptor` 的 `data.label`（缺失/空/非字符串 → `-`）。

    - `since_minutes`：只用 stat/mtime 过滤（`mtime >= now - N*60`，含边界），窗口外
      会话在解压前被排除（不启动 zstd）。`now` 默认 `time.time()`（测试传固定值）。
    - `children`：扫描后只保留该会话沿 `parentSession` 递归展开的后代（不含自己）；
      只纳入 label 非 `-` 的会话，无 descriptor 的 `origin=side` 会话不计入、也不桥接。
      SID 接受 session-id 或会话目录/文件路径。与 `since_minutes` 同给时只在时间窗
      候选内递归（窗口外的中间节点会断开链）。
    - 两者都不传：列出全部会话（全量扫描可能较慢）。单个文件无 session 头，或在读完
      所需元数据前 zstd 报错（损坏/截断），只跳过该行；已读到所需元数据后提前停止。
    """
    if shutil.which("zstd") is None:
        die("zstd CLI not found; install zstd to extract DSH session logs")
    if not root.is_dir():
        return []
    now_ts = time.time() if now is None else now
    cutoff = None if since_minutes is None else now_ts - since_minutes * 60.0
    entries: list[tuple[float, str, Path]] = []
    for session_file in root.glob(f"*/{_SESSION_FILE}"):
        if not session_file.is_file():
            continue
        try:
            mtime = session_file.stat().st_mtime
        except OSError:
            continue
        if cutoff is not None and mtime < cutoff:
            continue  # 窗口外：按 stat/mtime 排除，不启动 zstd
        entries.append((mtime, session_file.parent.name, session_file))
    entries.sort(key=lambda item: (-item[0], item[1]))
    rows: list[tuple[str, str, str]] = []
    for _mtime, sid, session_file in entries:
        metadata = _read_session_metadata(session_file)
        if metadata is None:
            continue
        parent, label = metadata
        rows.append((sid, parent, label))
    if children is not None:
        rows = _children_rows(rows, children)
    return [f"{sid}\tparent={parent}\tlabel={label}" for sid, parent, label in rows]


def content_text(content: list | None) -> str:
    return "\n".join(
        part.get("text", "")
        for part in (content or [])
        if isinstance(part, dict) and part.get("type") == "text"
    )


def _split_command_segments(command: str) -> list[str]:
    """按未加引号的控制符（`;` `&&` `||` `|` 换行 括号）切出命令段，引号内不切。"""
    segments: list[str] = []
    buf: list[str] = []
    quote = ""
    i, length = 0, len(command)
    while i < length:
        ch = command[i]
        if quote:
            buf.append(ch)
            if ch == "\\" and quote == '"' and i + 1 < length:
                i += 1
                buf.append(command[i])
            elif ch == quote:
                quote = ""
            i += 1
            continue
        if ch in "'\"":
            quote = ch
            buf.append(ch)
            i += 1
            continue
        if ch == "\\" and i + 1 < length:
            buf.extend((ch, command[i + 1]))
            i += 2
            continue
        for op in ("&&", "||"):
            if command.startswith(op, i):
                segments.append("".join(buf))
                buf = []
                i += 2
                break
        else:
            if ch in ";|\n()":
                segments.append("".join(buf))
                buf = []
            else:
                buf.append(ch)
            i += 1
    segments.append("".join(buf))
    return segments


def _has_write_redirect(segment: str) -> bool:
    """段里出现「真的写文件」重定向：`>` / `>>` 的目标不是 `&N` 或 `/dev/null`。

    `2>&1`（fd 复制）与 `2>/dev/null`（丢弃输出）都不产生文件写入，属无害形态；
    只看 `>` 之后的第一个词，避免把 `2>&1 | head` 之类误判成写文件。
    """
    quote = ""
    i, length = 0, len(segment)
    while i < length:
        ch = segment[i]
        if quote:
            if ch == quote:
                quote = ""
            i += 1
            continue
        if ch in "'\"":
            quote = ch
            i += 1
            continue
        if ch == ">":
            if i + 1 < length and segment[i + 1] == "&":
                i += 2  # fd 复制：2>&1 / >&2
                continue
            j = i + 1
            if j < length and segment[j] == ">":
                j += 1  # 追加：>>
            while j < length and segment[j].isspace():
                j += 1
            target: list[str] = []
            while j < length and not segment[j].isspace() and segment[j] not in ";|<>&":
                target.append(segment[j])
                j += 1
            name = "".join(target)
            if not (name.startswith("&") or name.startswith("/dev/null")):
                return True
            i = j
            continue
        i += 1
    return False


def _is_safe_redirect_token(token: str) -> bool:
    """单个 token 是否是安全重定向（`2>/dev/null` / `2>&1` 等，不产生文件写入）。"""
    return bool(_SAFE_REDIRECT_RE.match(token))


def _strip_safe_redirect_tokens(tokens: list[str]) -> list[str]:
    """剥掉已确认安全的重定向 token（兼容 `2>/dev/null` 与 `2> /dev/null` 两种写法）。"""
    cleaned: list[str] = []
    index = 0
    while index < len(tokens):
        token = tokens[index]
        if _is_safe_redirect_token(token):
            index += 1
            continue
        if (
            _SAFE_REDIRECT_OP_RE.match(token)
            and index + 1 < len(tokens)
            and _SAFE_REDIRECT_TARGET_RE.match(tokens[index + 1])
        ):
            index += 2
            continue
        cleaned.append(token)
        index += 1
    return cleaned


def _is_cache_target(target: str) -> bool:
    """`mkdir` 目标是否仅 `.cache` 或其子树（归一路径，拒绝 `.cache/../x` 与绝对路径）。"""
    normalized = posixpath.normpath(target)
    return normalized == ".cache" or normalized.startswith(".cache/")


def _mkdir_is_cache_scaffold(args: list[str]) -> bool:
    """只放行 `mkdir -p .cache` / `mkdir -p .cache/<sub>` 这类无害脚手架。"""
    parents = False
    targets: list[str] = []
    for arg in args:
        if arg.startswith("-") and arg != "-":
            if arg.startswith("--"):
                return False
            letters = arg[1:]
            if not letters or any(ch not in "pv" for ch in letters):
                return False
            if "p" in letters:
                parents = True
        else:
            targets.append(arg)
    return parents and bool(targets) and all(_is_cache_target(target) for target in targets)


def _git_branch_is_read_only(args: list[str]) -> bool:
    """`git branch` 只放行只读展示形态（`--show-current` 等），任何写选项/位置参数都拒绝。"""
    for arg in args:
        if arg.split("=", 1)[0] in _GIT_BRANCH_WRITE_OPTS:
            return False
    if not args:
        return True
    return all(arg in _GIT_BRANCH_READ_ONLY_OPTS for arg in args)


def _git_args_after_read_only_globals(args: list[str]) -> list[str] | None:
    """跳过公认的 git 全局只读选项，返回从子命令开始的参数（#1415）。

    识别 `-C <path>` / `-c <name>=<value>` / `--git-dir` / `--work-tree`（含 `--opt=value`
    与 `-C<path>` / `-c<name>=<value>` 粘连形态），以及 `--no-pager` / `--paginate` 等无值
    选项；取值选项缺值、或遇到未知的全局选项 token 返回 None（保守判非只读，避免把
    `--unknown diff` 一类误当只读子命令）。
    """
    index = 0
    while index < len(args):
        arg = args[index]
        if arg in _GIT_GLOBAL_READ_ONLY_FLAGS:
            index += 1
            continue
        if arg in _GIT_GLOBAL_READ_ONLY_VALUE_OPTS:
            if index + 1 >= len(args):
                return None
            index += 2
            continue
        if arg.startswith(("--git-dir=", "--work-tree=")):
            index += 1
            continue
        if (arg.startswith("-C") or arg.startswith("-c")) and len(arg) > 2:
            index += 1
            continue
        if arg.startswith("-"):
            return None  # 未知全局选项：保守判非只读（避免把 `--unknown diff` 当只读）
        break
    return args[index:]


def _python_is_version_query(args: list[str]) -> bool:
    """`python` / `python3` 无脚本的 `--version`（等价 `-V`）视为无害只读（#1415）。

    只认解释器自身选项：出现脚本/参数、`-c` / `-m` 与取值短选项 `-W` / `-X`（含组合与
    粘连形态）时返回 False——`python3 -c ...` / `python3 -m ...` 仍拒绝，
    `python3 script.py --version` 的 `--version` 属于脚本而不是解释器。
    """
    if "--version" not in args and "-V" not in args:
        return False
    for arg in args:
        if arg.startswith("--"):
            continue  # 长选项（`--version` 等）本身无副作用
        if not arg.startswith("-"):
            return False  # 有脚本 / 位置参数：不是解释器自身版本查询
        letters = arg[1:]
        if not letters or not letters.isalpha():
            return False  # 裸 `-` / `-W ignore` 一类保守拒绝
        if any(ch in letters for ch in ("c", "m", "W", "X")):
            return False  # `-c` / `-m` 与取值短选项 `-W` / `-X` 仍拒绝（含组合/粘连）
    return True


def _tokens_are_read_only(tokens: list[str]) -> bool:
    while len(tokens) > 1 and _ASSIGNMENT_RE.match(tokens[0]):
        tokens = tokens[1:]  # 去掉前置 VAR=value，只看真正的命令
    tokens = _strip_safe_redirect_tokens(tokens)
    if not tokens:
        return True
    head, args = tokens[0], tokens[1:]
    if head in _SHELL_PREFIX_KEYWORDS:
        # do / then / else / elif / if：体段在同一段内时继续递归判定（#1284）。
        return _tokens_are_read_only(args)
    if head in _SHELL_CLOSING_KEYWORDS:
        return not args  # done / fi 只允许裸结束词（安全重定向已在上面剥离）
    if head == _SHELL_FOR_KEYWORD:
        return True  # for 头部本身无害；循环体在后续段逐段判定
    if head in READ_ONLY_SEGMENT_HEADS:
        return True
    if head == "sed":
        # `sed -n` 是查看；`sed -i` / 无 `-n` 可能是编辑，一律不豁免。
        if any(arg.startswith(("--in-place", "-i")) for arg in args):
            return False
        return any(
            arg == "-n" or (arg.startswith("-") and not arg.startswith("--") and "n" in arg[1:])
            for arg in args
        )
    if head == "mkdir":
        return _mkdir_is_cache_scaffold(args)
    if head == "git":
        git_args = _git_args_after_read_only_globals(args)
        if not git_args:
            return False
        if git_args[0] == "branch":
            return _git_branch_is_read_only(git_args[1:])
        if git_args[0] in READ_ONLY_GIT_SUBCOMMANDS:
            if any(
                arg == "--output" or arg.startswith("--output=") for arg in args
            ):
                return False  # `git log/show --output=<file>` 会写文件，不豁免
            return True
        return False
    if head == "gh":
        return any(arg in READ_ONLY_GH_SUBCOMMANDS for arg in args[:2]) and any(
            arg in READ_ONLY_GH_ACTIONS for arg in args
        )
    # 只读查询脚本（`contract_slice.py` / 只读 `check_ledger.py` / `flaky_lookup.py`）
    # 只有作为解释器脚本或直接执行时才算只读；别让 `rm x contract_slice.py` 之类因为末位
    # 参数同名被误判（#1409）。
    script_name = Path(head).name
    if script_name in _READ_ONLY_SCRIPTS:
        return True
    if head in ("python", "python3") and args:
        if _python_is_version_query(args):
            return True
        python_script = Path(args[0]).name
        if python_script in _READ_ONLY_SCRIPTS:
            return True
        # `--help` 只豁免 `.py` 脚本；`python3 -c ...` 与 shell 门禁脚本不豁免（#1284）。
        return python_script.endswith(".py") and (
            "--help" in args[1:] or "-h" in args[1:]
        )
    if script_name.endswith(".py") and ("--help" in args or "-h" in args):
        return True
    return False


def _segment_is_read_only(segment: str) -> bool:
    """单个命令段是否只读/无害：头命令在只读集合内，且没有写重定向与就地修改。"""
    try:
        tokens = shlex.split(segment.strip(), posix=True)
    except ValueError:
        tokens = segment.split()
    return _tokens_are_read_only(tokens)


def is_read_only_command(command: str) -> bool:
    """命令文本是否整体只读（#316 AC6）：`sed -n` / `cat` / `grep` / `git grep` /
    `gh issue view` / `git show` / `git diff` / `git rev-parse` 等只读 git 查询 /
    `contract_slice.py` / 只读 `check_ledger.py` / `flaky_lookup.py` 查询，
    以及 cd / echo / head / tail 这类不产生「调用失败」的管道与复合命令片段。管道与
    `&&` / `||` / `;` 复合命令要求**每一段**都只读；控制结构（`for`/`do`/`done`、
    `if`/`then`/`fi`）的体段逐段判定；任何一段是门禁 / 构建 / 写文件就整体不算只读
    （#1284 只扩展常见无害只读复合形态，不放宽写命令与门禁命令）。

    空命令返回 False（无信息）：如 `job_output` 的 result 只带 job id，宁可保留原口径。
    """
    if not command.strip():
        return False
    for segment in _split_command_segments(command):
        if not segment.strip():
            continue
        if _has_write_redirect(segment):
            return False
        if not _segment_is_read_only(segment):
            return False
    return True


# 「读的是日志/CI artifact 而不是源码/文档」的判据（#676）：只读命令读到 `FAILED` / `FAIL:`
# 时，只有日志类目标才算「失败证据」——读 `scripts/check_docs_links.py` 里的
# `print(f"FAIL: ...")` 或 `docs/agents/retro-evidence.md` 里的 `FAILED` 只是内容。
# `cat log.txt` 是 #656 复盘里读 CI artifact 的形态（保留原口径），所以 `log.txt` 也算日志目标。
LOG_ARTIFACT_RE = re.compile(
    r"\.log\b|LastTest|Testing/Temporary|\.cache/ci\b|artifacts?/|log\.txt"
)


def _reads_log_artifacts(command: str) -> bool:
    return bool(LOG_ARTIFACT_RE.search(command))


def _is_type_declaration_error_line(line: str) -> bool:
    """`error:` 行是否是契约/源码里的类型声明（与命令类型无关，#316 AC6）。

    只认三种有限形状：`error: string | null`、`error: string`（裸类型标注）、
    `error: ok ? null : ...`。真正的报错行（`error: boom` / `error: disk full`）不匹配。
    """
    return bool(
        _TYPE_UNION_ERROR_RE.match(line)
        or _TYPE_KEYWORD_ERROR_RE.match(line)
        or _TYPE_TERNARY_ERROR_RE.match(line)
    )


def expected_red_kind(command: str) -> str | None:
    """命令是否「预期红」（#424 AC5）：返回 None / 'selftest' / 'expect-red'。

    - `--selftest`：命令就是检查器的自测，它的拒绝输出是**预期结果**（整条不进 masked
      failure，见 `masked_failure_line`）；
    - `DZ_EXPECT_RED=1`：反向验证（拿旧代码跑一遍，确认新测试会红）的显式标注，条目保留
      但在 digest 里标 `expected=expect-red`。

    `--selftest` 按**命令段**判定，不是整条字符串包含：`x.py --selftest && gate.sh test`
    里的门禁段仍可能真红，整条豁免会把它一起吞掉（#424 审查 finding）。判据 = 至少一段是
    自测调用，且其余各段都是无害片段（`echo rc=$?` 之类只读/管道工具）。
    """
    if EXPECTED_RED_MARKER in command:
        return EXPECTED_RED_REVERSE
    segments = [segment.strip() for segment in _split_command_segments(command) if segment.strip()]
    if not any(SELFTEST_FLAG in segment for segment in segments):
        return None
    if all(
        SELFTEST_FLAG in segment or _segment_is_read_only(segment) for segment in segments
    ):
        return EXPECTED_RED_SELFTEST
    return None


def masked_failure_line(text: str, command: str = "") -> tuple[str, str] | None:
    """在工具输出文本里找第一条失败证据，返回 (命中模式, 命中行) 或 None。

    只按行匹配有限模式（rc!=0 / FAILED / FAIL: / 行首 error:），不做语义判断：
    命令把非零退出码吞掉后 isError 仍为 false，这里补捞实红（#284 AC8）。
    调用方必须先用 `MASKED_FAILURE_TOOL_NAMES` 过滤工具类型——被 read/grep 出来的
    `FAILED` 文本是内容，不是本次调用的失败。

    `command` 是 tool call 的命令文本（默认空 = 旧口径），豁免都用它判定：

    - **预期红命令**（`expected_red_kind == 'selftest'`）整条返回 None（#424 AC5）；
    - **只读命令**（见 `is_read_only_command`）的行首 `error:` **与 `rc=[1-9]` 都不计**
      ——那是被引用的内容（#316 AC6 / #424 AC5）；
    - **读源码/文档的只读命令**（读的目标不是日志/CI artifact，见 `_reads_log_artifacts`）
      连 `FAILED` / `FAIL:` 也不计：`scripts/check_docs_links.py` 里写着 `print(f"FAIL: ...")`、
      `docs/agents/retro-evidence.md` 里写着 `FAILED`，读到它们不是本次调用的失败
      （#676 复盘 #656–#659 的 digest 假阳性）；**读日志（`.log` / `LastTest` / `.cache/ci`
      / artifact）仍照常计入**——那才是被管道吞掉退出码时补捞实红的证据来源。
    - 类型声明形状的 `error:` 行（见 `_is_type_declaration_error_line`）与命令无关，
      一律不计入（#316 AC6）。

    输出行以 `selftest` 开头时是自测 harness 自己的话（`selftest OK: ...`），同样忽略。
    """
    if expected_red_kind(command) == EXPECTED_RED_SELFTEST:
        return None
    read_only = is_read_only_command(command)
    content_read = read_only and not _reads_log_artifacts(command)
    for line in text.splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith(SELFTEST_OUTPUT_PREFIX):
            continue
        for label, pattern in MASKED_FAILURE_RES:
            if not pattern.search(line):
                continue
            if label == "error:" and (read_only or _is_type_declaration_error_line(line)):
                continue  # 内容/类型声明，不是本次调用的失败；同一行其它模式仍然生效
            if label == "rc!=0" and read_only:
                continue  # 只读输出里的 rc=1 是被引用的文本（#424 AC5）
            if label in ("FAILED", "FAIL:") and content_read:
                continue  # 读源码/文档读到的字面量是内容（#676）
            return label, stripped[:160].replace("\n", " ")
    return None


def blocking_tool_kind(name: str, args: dict) -> str | None:
    """等待型/ask 阻塞工具的类别；两者都是工具执行的子集，只单列、不重复计入墙钟。

    `job_output` 只有 `wait=true` 才是阻塞等待；`wait=false` 是即时取结果，按普通工具计。
    """
    if name in ASK_TOOL_NAMES:
        return "ask"
    if name in WAIT_TOOL_NAMES:
        return "wait"
    if name == BLOCKING_JOB_TOOL and bool(args.get("wait")):
        return "wait"
    return None


def union_seconds(intervals: list[tuple[int, int]]) -> float:
    """区间并集时长（秒）；同一时刻的多个并行调用只计一次，不重复叠加。"""
    total = 0
    cur_start = cur_end = None
    for start, end in sorted(intervals):
        if end <= start:
            continue
        if cur_start is None:
            cur_start, cur_end = start, end
        elif start > cur_end:
            total += cur_end - cur_start
            cur_start, cur_end = start, end
        else:
            cur_end = max(cur_end, end)
    if cur_start is not None:
        total += cur_end - cur_start
    return total / 1000.0


def _seconds(value: float) -> str:
    return f"{value:.0f}s"


def _share(value: float, wall: float) -> str:
    return f"{value / wall * 100.0:.0f}%" if wall > 0 else "n/a"


def decompose_section(events: list[dict]) -> list[str]:
    """turn 内四分类墙钟 + 等待型/ask 子集单列（口径见模块 docstring）。

    每个事件只计一次：model_gen 每 step 只取该 step 内首个 `assistant/message`；
    tool_exec 按 callId 配对并取区间并集。ask/wait 只单列，不参与守恒等式。
    尾部未闭合 turn（当前会话）单列 model/tool 秒数并标注，不计入整会话合计。
    """
    turn_start: dict[int, int] = {}
    turn_end: dict[int, int] = {}
    step_start: dict[tuple[int, int], int] = {}
    step_model_ms: dict[tuple[int, int], int] = {}
    call_info: dict[str, tuple[str, dict, int, int]] = {}
    result_ts: dict[str, int] = {}
    last_turn: int | None = None
    skipped_events = 0

    for event in events:
        kind = event.get("type")
        data = event.get("data") or {}
        ts = event.get("time")
        if not isinstance(ts, (int, float)):
            # 首行 `session` 元数据没有 time，不是异常；其它类型才计入 warning。
            if kind != "session":
                skipped_events += 1
            continue
        if kind == "turn/start":
            turn = data.get("turn")
            if not isinstance(turn, int):
                skipped_events += 1
                continue
            last_turn = turn
            turn_start.setdefault(turn, int(ts))
        elif kind == "turn/end":
            turn = data.get("turn", last_turn)
            if not isinstance(turn, int):
                skipped_events += 1
                continue
            turn_end.setdefault(turn, int(ts))
        elif kind == "step/start":
            key = (data.get("turn"), data.get("step"))
            if not isinstance(key[0], int) or not isinstance(key[1], int):
                skipped_events += 1
                continue
            step_start.setdefault(key, int(ts))
        elif kind == "assistant/message":
            key = (data.get("turn"), data.get("step"))
            if key in step_start and key not in step_model_ms:
                step_model_ms[key] = int(ts) - step_start[key]
        elif kind == "tool/call":
            call_id = data.get("callId") or ""
            turn = data.get("turn", last_turn)
            if not call_id or not isinstance(turn, int):
                skipped_events += 1
                continue
            try:
                args = json.loads(data.get("arguments") or "{}")
            except json.JSONDecodeError:
                args = {}
            if not isinstance(args, dict):
                args = {}
            # 同一 callId 只认第一次 call（重投/重放不重复计时）；result 同理取第一条。
            call_info.setdefault(call_id, (data.get("name") or "?", args, int(ts), turn))
        elif kind == "tool/result":
            call_id = (data.get("message") or {}).get("toolCallId") or ""
            if call_id:
                # 同一 callId 可能有多条 result（重投/重放）；只认第一条——取最后一条会把
                # 区间拉到会话尾部，单票实测能把「工具执行 40 min」虚报成 106 min。
                result_ts.setdefault(call_id, int(ts))

    paired = {
        call_id: (name, args, start, turn)
        for call_id, (name, args, start, turn) in call_info.items()
        if call_id in result_ts
    }
    unmatched_calls = len(call_info) - len(paired)

    wait_counts: collections.Counter[str] = collections.Counter()
    wait_label_totals: collections.Counter[str] = collections.Counter()
    wait_sum_ms = 0
    ask_counts: collections.Counter[str] = collections.Counter()
    ask_sum_ms = 0

    rows: list[tuple] = []
    for turn, start in sorted(turn_start.items()):
        end = turn_end.get(turn)
        wall_s = (end - start) / 1000.0 if end is not None else None
        model_s = sum(ms for (turn_no, _step), ms in step_model_ms.items() if turn_no == turn) / 1000.0
        tool_intervals: list[tuple[int, int]] = []
        wait_turn_durations: list[int] = []
        ask_turn_durations: list[int] = []
        for call_id, (name, args, call_start, call_turn) in paired.items():
            if call_turn != turn:
                continue
            interval = (call_start, result_ts[call_id])
            tool_intervals.append(interval)
            kind = blocking_tool_kind(name, args)
            duration_ms = interval[1] - interval[0]
            if kind == "ask":
                ask_turn_durations.append(duration_ms)
                ask_counts[name] += 1
                ask_sum_ms += duration_ms
            elif kind == "wait":
                wait_turn_durations.append(duration_ms)
                wait_counts[name] += 1
                wait_label_totals[name] += duration_ms
                wait_sum_ms += duration_ms
        tool_s = union_seconds(tool_intervals)
        # ask / wait 是本 turn 内各调用自身阻塞时长的合计（语义是「等了多久」）；
        # 它们同时已包含在上面 tool_s 的区间并集里，所以只单列、绝不再加进守恒等式。
        ask_s = sum(ask_turn_durations) / 1000.0
        wait_s = sum(wait_turn_durations) / 1000.0
        idle_s = None if wall_s is None else max(0.0, wall_s - model_s - tool_s)
        rows.append((turn, wall_s, model_s, tool_s, idle_s, ask_s, len(wait_turn_durations), wait_s))

    closed = [row for row in rows if row[1] is not None]
    open_rows = [row for row in rows if row[1] is None]
    total_wall = sum(row[1] for row in closed)
    total_model = sum(row[2] for row in closed)
    total_tool = sum(row[3] for row in closed)
    total_idle = sum(row[4] for row in closed)
    clamped = sum(1 for row in closed if row[1] - row[2] - row[3] < 0)

    out: list[str] = ["## decompose (turn wall clock)", ""]
    out.append(
        "- rule: turn_wall = model_gen + tool_exec + idle; "
        "ask / wait-type tools are subsets of tool_exec and not counted twice"
    )
    out.append(
        f"- session: closed_turns={len(closed)} open_turns={len(open_rows)} "
        f"wall={_seconds(total_wall)} model={_seconds(total_model)}({_share(total_model, total_wall)}) "
        f"tool={_seconds(total_tool)}({_share(total_tool, total_wall)}) "
        f"idle={_seconds(total_idle)}({_share(total_idle, total_wall)})"
    )
    if clamped:
        out.append(f"- warning: {clamped} turn(s) had model+tool > wall; idle clamped to 0s")
    if unmatched_calls:
        out.append(f"- warning: {unmatched_calls} tool call(s) had no result and are not counted")
    if skipped_events:
        out.append(f"- warning: {skipped_events} event(s) lacked a usable timestamp/turn and were skipped")
    for turn, wall_s, model_s, tool_s, idle_s, ask_s, wait_n, wait_s in rows:
        if wall_s is None:
            out.append(
                f"- turn {turn}: open turn (no turn/end) model={_seconds(model_s)} "
                f"tool={_seconds(tool_s)} ask={_seconds(ask_s)} wait={wait_n}calls/{_seconds(wait_s)}"
            )
            continue
        out.append(
            f"- turn {turn}: wall={_seconds(wall_s)} "
            f"model={_seconds(model_s)}({_share(model_s, wall_s)}) "
            f"tool={_seconds(tool_s)}({_share(tool_s, wall_s)}) "
            f"idle={_seconds(idle_s)}({_share(idle_s, wall_s)}) "
            f"ask={_seconds(ask_s)} wait={wait_n}calls/{_seconds(wait_s)}"
        )
    out.append("")
    out.append("## wait-type tools (subset of tool_exec)")
    out.append("")
    if not wait_counts:
        out.append("- none")
    else:
        for name, count in wait_counts.most_common():
            out.append(f"- {name}: calls={count} total={_seconds(wait_label_totals[name] / 1000.0)}")
        out.append(f"- total: calls={sum(wait_counts.values())} total={_seconds(wait_sum_ms / 1000.0)}")
    out.append("")
    out.append("## ask blocks (subset of tool_exec)")
    out.append("")
    if not ask_counts:
        out.append("- none")
    else:
        for name, count in ask_counts.most_common():
            out.append(f"- {name}: calls={count} total={_seconds(ask_sum_ms / 1000.0)}")
    out.append("")
    return out


def extract(path: Path, decompose: bool = False) -> str:
    events = load_events(path)
    tools: collections.Counter[str] = collections.Counter()
    calls: dict[str, tuple[str, str, int]] = {}
    human: list[tuple[int, str]] = []
    failures: list[tuple[int, str, str, str]] = []
    masked_failures: list[tuple[int, str, str, str, str, str | None]] = []
    long_jobs: list[tuple[int, str]] = []
    approvals: list[tuple[int, str, str]] = []
    subagents: list[tuple[int, str, str]] = []
    retries: collections.Counter[str] = collections.Counter()
    turns: list[list] = []
    patterns: collections.Counter[str] = collections.Counter()
    hand_poll_commands: list[str] = []

    for event in events:
        kind = event.get("type")
        data = event.get("data") or {}
        ts = event.get("time", 0)
        if kind == "tool/call":
            name = data.get("name", "?")
            tools[name] += 1
            try:
                args = json.loads(data.get("arguments") or "{}")
            except json.JSONDecodeError:
                args = {}
            command = args.get("command") or args.get("description") or args.get("prompt") or ""
            calls[data.get("callId", "")] = (name, command, ts)
            if name in SUBAGENT_TOOLS:
                subagents.append((ts, name, (args.get("description") or "")[:80]))
            lowered = command.lower()
            for key, needle in (
                ("gate", "gate.sh"),
                ("preflight", "preflight"),
                ("wait-ci", "wait-ci"),
                ("git push", "git push"),
                ("gh pr", "gh pr"),
                ("gh issue", "gh issue"),
                ("git worktree", "git worktree"),
            ):
                if needle in lowered:
                    patterns[key] += 1
            # 手写 CI 轮询（#676 只认 bash/shell 的 command + 真实 gh 端点形态，URL、AGENTS
            # 引文与复盘引用指标名的命令不算；#1386 只把有轮询证据/会话重复的调用计入指标，
            # 一次性元数据查询只留在 command patterns）。
            if name in HAND_POLL_TOOL_NAMES:
                poll_command = args.get("command") or ""
                for key in hand_poll_endpoint_kinds(poll_command):
                    patterns[key] += 1
                if hand_poll_occurrences(poll_command):
                    hand_poll_commands.append(poll_command)
        elif kind == "tool/result":
            message = data.get("message") or {}
            call_id = message.get("toolCallId", "")
            output = content_text(message.get("content"))
            if message.get("isError"):
                name, command, cts = calls.get(call_id, ("?", "", ts))
                failures.append(
                    (
                        cts,
                        name,
                        command[:220].replace("\n", " "),
                        output[:160].replace("\n", " "),
                    )
                )
            elif len(masked_failures) < MASKED_FAILURE_LIMIT:
                # isError 为 false 但输出里有失败证据（自掩码实红）；isError 的结果
                # 已进 failures，不重复记。只对命令类工具生效（见 MASKED_FAILURE_* 注释），
                # 并把命令文本传进去——只读命令的 `error:` / `rc=` 是被引用的内容
                # （#316 AC6），`--selftest` 的拒绝输出是预期结果、整条跳过（#424 AC5）。
                name, command, cts = calls.get(call_id, ("?", "", ts))
                hit = (
                    masked_failure_line(output, command)
                    if name in MASKED_FAILURE_TOOL_NAMES
                    else None
                )
                if hit is not None:
                    pattern, line = hit
                    masked_failures.append(
                        (
                            cts,
                            name,
                            command[:160].replace("\n", " "),
                            pattern,
                            line,
                            expected_red_kind(command),
                        )
                    )
        elif kind == "user/message":
            if (data.get("source") or {}).get("kind") == "user":
                human.append((ts, content_text(data.get("content"))[:300].replace("\n", " ")))
        elif kind == "job/settled":
            duration = (data.get("finishedAt") or 0) - (data.get("startedAt") or 0)
            if duration >= LONG_JOB_SEC * 1000:
                long_jobs.append((duration, data.get("label", "")[:160].replace("\n", " ")))
        elif kind == "approval/asked":
            approvals.append((ts, data.get("toolName", "?"), (data.get("reason") or "")[:160]))
        elif kind == "llm/retry":
            retries[(data.get("failure") or {}).get("code", "?")] += 1
        elif kind == "turn/start":
            turns.append([data.get("turn"), ts, None])
        elif kind == "turn/end" and turns:
            turns[-1][2] = ts

    out: list[str] = [f"# retro digest: {path.parent.name}", ""]
    # 会话元数据在首条 `session` 事件的顶层（`parentSession` 不在 `.data` 下）；子代理会话
    # 的 `label` 来自 `subagent/descriptor` 的 `data.label`，主会话没有这两个字段（#1250）。
    descriptor_event = next((event for event in events if event.get("type") == "subagent/descriptor"), {})
    parent_session = events[0].get("parentSession")
    descriptor_label = (descriptor_event.get("data") or {}).get("label")
    if isinstance(descriptor_label, str) and descriptor_label:
        out.append(f"- label: {descriptor_label}")
    if isinstance(parent_session, str) and parent_session:
        out.append(f"- parentSession: {parent_session}")
    out.append(
        f"- events={len(events)} tool_calls={sum(tools.values())} human_msgs={len(human)} "
        f"turns={len(turns)} approvals={len(approvals)} llm_retry={sum(retries.values())}"
    )
    out.append(f"- tools: {dict(tools.most_common())}")
    out.append(f"- command patterns: {dict(patterns)}")
    # #618：「等 CI 只允许 wait-ci.sh」的量化对照。比值 >1 说明手写轮询比唯一入口用得多，
    # 下一轮复盘据此判断纪律是否真的被执行（口径与假阳性修正见 HAND_POLL_RES 注释；
    # #1386 起只计有轮询证据的调用，同一会话 ≥2 个 CI 端点命令按反复调用计）。
    session_repeat = len(hand_poll_commands) >= 2
    hand_polls = sum(
        len(hand_poll_kinds(command, session_repeat=session_repeat))
        for command in hand_poll_commands
    )
    out.append(
        f"- hand-written CI polling: {hand_polls} (wait-ci calls: {patterns.get('wait-ci', 0)})"
    )
    out.append(f"- retries: {dict(retries)}")
    out.append("")
    out.append("## turns")
    out.append("")
    for number, start, end in turns:
        wall = (end - start) / 1000.0 if (start and end) else None
        out.append(f"- turn {number}: start={start} wall={wall:.0f}s" if wall else f"- turn {number}: start={start}")
    out.append("")
    out.append("## human messages")
    out.append("")
    for ts, text in human:
        out.append(f"- {ts}: {text}")
    out.append("")
    out.append("## approvals")
    out.append("")
    for ts, tool, reason in approvals:
        out.append(f"- {ts} [{tool}] {reason}")
    out.append("")
    out.append("## failures (isError tool results)")
    out.append("")
    for ts, name, command, error in failures:
        out.append(f"- {ts} [{name}] cmd={command}")
        out.append(f"  err={error}")
    out.append("")
    out.append("## masked failures (rc!=0 / FAIL in tool output)")
    out.append("")
    for ts, name, command, pattern, line, expected in masked_failures:
        # 预期红只做标注、不删除（#424 AC5）：反向验证取到的失败是真证据，只是不该被读成
        # 交付失败。#413 的 3/3 条预期输出由 `--selftest` 命令豁免，进不到这里。
        marker = f" expected={expected}" if expected else ""
        out.append(f"- {ts} [{name}] cmd={command} (match={pattern}{marker})")
        out.append(f"  hit={line}")
    out.append("")
    out.append("## long jobs (>=60s)")
    out.append("")
    for duration, label in sorted(long_jobs, reverse=True):
        out.append(f"- {duration / 1000.0:.0f}s {label}")
    out.append("")
    out.append("## subagent calls")
    out.append("")
    for ts, name, description in subagents:
        out.append(f"- {ts} [{name}] {description}")
    out.append("")
    if decompose:
        # 只追加小节，不改变上面任何既有小节的顺序与格式（#309 AC9）。
        out.extend(decompose_section(events))
    return "\n".join(out) + "\n"


def write_digest(path: Path, out_dir: Path, decompose: bool = False) -> Path:
    label = path.parent.name
    out_dir.mkdir(parents=True, exist_ok=True)
    target = out_dir / f"{label}-digest.md"
    target.write_text(extract(path, decompose=decompose), encoding="utf-8")
    print(target)
    return target


def _positive_minutes(value: str) -> int:
    """`--since` 的正整数分钟数参数（非法/非正 → argparse error exit 2）。"""
    try:
        minutes = int(value)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"invalid positive integer: {value!r}") from exc
    if minutes <= 0:
        raise argparse.ArgumentTypeError(f"must be a positive integer: {value!r}")
    return minutes


def main() -> int:
    parser = argparse.ArgumentParser(description="DSH 会话日志 → 复盘 digest（只读）")
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--session", type=Path, help="指定 session.v4.jsonl.zstd 路径")
    source.add_argument("--latest", action="store_true", help="本 cwd 最新主会话")
    source.add_argument("--all", action="store_true", help="本 cwd 最近 N 个主会话")
    source.add_argument(
        "--map",
        action="store_true",
        help=(
            "列出会话映射：每行 <session-id>\\tparent=<parent|->\\tlabel=<label|->"
            "（按文件 mtime 降序、session-id 升序；不带过滤=全部会话，可能较慢）"
        ),
    )
    parser.add_argument(
        "--since",
        type=_positive_minutes,
        default=None,
        metavar="MINUTES",
        help=(
            "仅与 --map 同用：只列 session.v4.jsonl.zstd 的 mtime >= now - MINUTES*60"
            "（含边界）的会话，过滤在解压前完成"
        ),
    )
    parser.add_argument(
        "--children",
        default=None,
        metavar="SESSION_ID",
        help=(
            "仅与 --map 同用：只输出该会话沿 parentSession 递归的后代（不含自己；"
            "只纳入 descriptor label 非 - 的会话。与 --since 同给时只在时间窗内递归）"
        ),
    )
    parser.add_argument("--recent", type=int, default=5, help="--all 时处理最近几个（默认 5）")
    parser.add_argument("--out", type=Path, default=Path(".cache/retro"), help="输出目录（默认 .cache/retro）")
    parser.add_argument(
        "--decompose",
        action="store_true",
        help="追加 turn 内墙钟分解（模型生成 / 工具执行 / idle，ask 与等待型工具单列）",
    )
    args = parser.parse_args()

    if args.since is not None and not args.map:
        parser.error("--since is only valid with --map")
    if args.children is not None and not args.map:
        parser.error("--children is only valid with --map")
    if args.map:
        for line in session_map(
            sessions_root(), since_minutes=args.since, children=args.children
        ):
            print(line)
        return 0

    if args.session:
        write_digest(args.session, args.out, decompose=args.decompose)
        return 0

    paths = main_sessions(sessions_root())
    if not paths:
        die(f"no DSH sessions under {sessions_root()}")
    for path in paths[: (1 if args.latest else args.recent)]:
        write_digest(path, args.out, decompose=args.decompose)
    return 0


if __name__ == "__main__":
    sys.exit(main())
