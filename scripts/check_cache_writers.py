#!/usr/bin/env python3
"""check_cache_writers.py — GitHub Actions 缓存「写入门」守卫（#606）

## 为什么需要

`actions/cache@v4` **没有只读开关**：只要主 key 未命中，它就会往**当前 ref** 写一份。
缓存按 ref 作用域（官方文档 "Cache scopes"：key + version + branch），于是：

  PR run（ref = `refs/pull/N/merge`）写入的缓存，在 PR 合并、ref 被删除后，
  **永远无法再被任何 run 命中** —— 它不是「过期」，而是「从未可用」。

这不是理论风险。2026-12-03 实测（#606）：

  conan2-Windows-29f4110d…  586MB  refs/pull/476/merge  last_accessed_at == created_at
  conan2-Linux-f3fd4a59…    346MB  refs/pull/476/merge  last_accessed_at == created_at

932MB 死缓存躺在 10GiB 配额里（当时整体用量 8.15GiB = 81%）。而配额是按仓库共享的
——死缓存会挤掉真正有用的条目（LRU 淘汰不看 ref 死活）。

Tag ref（`refs/tags/vX`）同理：tag 上写的缓存 main 和 PR 都 restore 不到。

## 判据（只允许「默认分支及其他长效 ref」写缓存）

一条缓存写入步骤合法，当且仅当它**不可能在 PR / tag run 上执行**。本脚本静态判定：

  P1  每个 `uses: actions/cache@v4` 步骤，其 job 的 `if:` 必须排除 PR 与 tag；
      或该步骤自身的 `if:` 排除 PR 与 tag。
  P2  写入步骤不得出现在「只由 pull_request / tag 触发」的 workflow 里
      （例如 release.yml 由 tags 触发 —— 其中任何写入都是孤儿）。

「排除 PR/tag」的判定是保守的**白名单**：只认能证明安全的形态（见 SAFE_PREDICATES），
其余一律报 finding。宁可误报让人显式确认，也不要漏报让死缓存重新长出来——误报的代价
是看一眼注释，漏报的代价是配额被无声吃掉。

## 为什么不用 PyYAML

与 `check_ci_gate_wiring.py` 同理：preflight 在 CI 的 `pip install conan` **之前**运行，
ubuntu-24.04 runner 没有 Python 的 PyYAML。引入它会给 preflight 增加一个新的依赖
失败面。本检查只需要「按缩进的步骤扫描」，标准库足够。

## 用法

    python3 scripts/check_cache_writers.py            # 扫真实树
    python3 scripts/check_cache_writers.py --selftest  # 内置自测（不读真实文件）

退出码：0=通过, 1=有 finding, 2=环境错误。
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
WORKFLOW_DIR = ".github/workflows"

# 唯一会被认为「会写缓存」的 action 形态。`actions/cache/restore` 与
# `actions/cache/save` 是拆分子 action：restore 不写，save 会写（但它是显式写入，
# 需要与 restore 配合并自行判 cache-hit，故同样纳入判定）。
WRITE_ACTION_RE = re.compile(r"^\s*uses:\s*actions/cache@", re.MULTILINE)
SAVE_ACTION_RE = re.compile(r"^\s*uses:\s*actions/cache/save@", re.MULTILINE)

# 「这个 if: 条件能证明该步骤不会在 PR / tag 上跑」的形态白名单。
#
# 每个 predicate 接收小写化的 if 文本，返回 True = 可证明安全。刻意保守：
#   - 认 `github.event_name != 'pull_request'`（linux 的写法）
#   - 认 `github.event_name == 'schedule'` / `'workflow_dispatch'`（ref 是默认分支）
#   - **不**在这里认 `== 'push'`：它只在 `push: branches: [main]` 时才安全，
#     而 branches 过滤在 workflow 的 `on:` 里、不在 if 文本里。故 push 形态由
#     `_push_guarded_to_default_branch()` 单独判定（见 check_workflow）。
# 不认 `always()`、`success()`、空条件 —— 它们无法排除 PR。
SAFE_PREDICATES = (
    # 排除 PR：linux 的 `if: github.event_name != 'pull_request'`
    lambda t: "event_name != 'pull_request'" in t,
    lambda t: 'event_name != "pull_request"' in t,
    # 只在 schedule / dispatch 上（这两类事件的 ref 是默认分支）
    lambda t: "event_name == 'schedule'" in t and "pull_request" not in t,
    lambda t: "event_name == 'workflow_dispatch'" in t and "pull_request" not in t,
)


def _mentions_push_only(text: str | None) -> bool:
    """if 是否被限定为「只在 push 上」（且未同时允许 pull_request）。"""
    if not text:
        return False
    t = " ".join(text.split()).lower()
    has_push_eq = "event_name == 'push'" in t or 'event_name == "push"' in t
    return has_push_eq and "pull_request" not in t


def _push_guarded_to_default_branch(wf: dict) -> bool:
    """push 触发是否被限定到默认分支（branches: [main]）。

    这是 `_mentions_push_only()` 成立的前提：`event_name == 'push'` 本身不能证明
    ref 是 main —— 若 `on.push` 没限定 branches，任何 feature 分支的 push 也会写缓存，
    那份缓存 main/PR 都 restore 不到，同样是浪费配额（只是不像 PR ref 那样立刻失效）。
    """
    branches = wf.get("push_branches")
    return bool(branches) and "main" in [b.strip() for b in branches]


def _indent(raw: str) -> int:
    return len(raw) - len(raw.lstrip())


def _dispatch_can_trigger(wf: dict) -> bool:
    """本 workflow 是否可能由 workflow_dispatch 触发。

    `workflow_dispatch` 能被**任意分支**触发（GitHub 允许选 ref），因此「写缓存」
    在 dispatch 可达时必须额外限定 `github.ref == 'refs/heads/main'`，否则手动在
    feature 分支上跑一次就会写出一份 main/PR 都 restore 不到的孤儿（#610）。
    """
    return "workflow_dispatch" in wf.get("triggers", set())


def _mentions_main_ref(text: str | None) -> bool:
    """if 条件里是否显式限定了 main ref。

    ⚠ 只做整体子串检测是**不够**的（#610 审查 B3）：形如
        `A == 'schedule' || event_name == 'workflow_dispatch' || (push && ref == main)`
    整体含 `refs/heads/main`，但 `workflow_dispatch` 那个子句**没有**限定 ref，
    dispatch 在 feature 分支上跑仍会写孤儿。故这里按 `||` 切子句：只要提到
    `workflow_dispatch` 的子句存在，它自己就必须带 ref 限定。
    """
    if not text:
        return False
    t = " ".join(text.split()).lower()
    if "refs/heads/main" not in t:
        return False
    # 逐子句检查：提到 workflow_dispatch 的子句必须自带 ref 限定
    for clause in re.split(r"\|\|", t):
        if "workflow_dispatch" in clause and "refs/heads/main" not in clause:
            return False
    return True


def _strip_comment(raw: str) -> str:
    """去掉行尾注释（# 前有空白才算注释；避免误伤 '#'606'' 之类）。"""
    m = re.search(r"\s+#", raw)
    return raw[: m.start()] if m else raw


def parse_workflow(text: str) -> dict:
    """把 workflow 文本解析成本检查需要的最小结构。

    返回：
      {
        "triggers": {"pull_request": bool, "tags": bool, "push": bool, ...},
        "push_branches": [..] | None,     # None = push 未限定分支
        "jobs": {job_name: {"if": str|None, "steps": [{"uses": str, "if": str|None, "line": int}]}},
      }
    """
    lines = text.splitlines()
    out: dict = {"triggers": set(), "push_branches": None, "jobs": {}, "env": {}}

    # ---- on: 触发 ----
    in_on = False
    on_indent = None
    in_push = False
    for raw in lines:
        stripped = _strip_comment(raw).rstrip()
        if not stripped.strip():
            continue
        ind = _indent(stripped)
        s = stripped.strip()
        if ind == 0 and s.startswith("on:"):
            rest = s[3:].strip()
            in_on = True
            on_indent = ind
            if rest.startswith("["):
                for t in rest.strip("[]").split(","):
                    if t.strip():
                        out["triggers"].add(t.strip().strip("'\""))
            continue
        if in_on:
            if ind <= on_indent and not s.startswith("-"):
                in_on = False
                in_push = False
            else:
                if ind == on_indent + 2 and s.endswith(":"):
                    name = s[:-1].strip().strip("'\"")
                    out["triggers"].add(name)
                    in_push = name == "push"
                    continue
                if in_push and "tags:" in s:
                    out["triggers"].add("__tags__")
                if in_push and s.startswith("branches:"):
                    rest = s[len("branches:"):].strip()
                    if rest.startswith("["):
                        out["push_branches"] = [
                            x.strip().strip("'\"") for x in rest.strip("[]").split(",") if x.strip()
                        ]
                    else:
                        out["push_branches"] = []  # 多行形态：保守视为未限定
                continue

    # ---- jobs: 每个 job 的 if 与步骤 ----
    in_jobs = False
    job_indent = None
    cur = None
    collecting_env = False
    env_base = -1
    for idx, raw in enumerate(lines, 1):
        clean = _strip_comment(raw).rstrip()
        if not clean.strip():
            continue
        ind = _indent(clean)
        s = clean.strip()
        if not in_jobs:
            if s == "jobs:" and ind == 0:
                in_jobs = True
            continue
        if ind == 0:
            break
        if job_indent is None:
            job_indent = ind
        if ind == job_indent and s.endswith(":") and not s.startswith("-"):
            cur = s[:-1].strip().strip("'\"")
            out["jobs"][cur] = {"if": None, "steps": [], "env": {}}
            continue
        if cur is None:
            continue
        # env: 捕获（用于判定 SCCACHE_GHA_RW_MODE 这类「默认会写」的开关）。
        # 顶层 env 与 job 级 env 都要看：release.yml 把 SCCACHE_* 放在 job 的 env 下。
        if ind == job_indent + 2 and s == "env:":
            collecting_env = True
            env_base = ind
            continue
        if collecting_env:
            if ind > env_base and ":" in s:
                k, _, v = s.partition(":")
                out["jobs"][cur]["env"][k.strip()] = v.strip()
                continue
            collecting_env = False
        if ind == job_indent + 2 and s.startswith("if:"):
            rest = s[len("if:"):].strip()
            # 多行折叠标量（`if: >-` / `if: |`）:条件在后续更深缩进的行里，
            # 必须收集，否则只看到 '>-' 字面量 —— 会把合法的 main-only 守卫误判成
            # 未防护（#606 实测：windows-cache-warm 的 if 就是这种形态）。
            if rest in (">-", ">", "|", "|-", ">+", "|+"):
                parts: list[str] = []
                j = idx  # idx 是 1-based 当前行号；lines[j] 即下一行
                base = None
                while j < len(lines):
                    nxt = _strip_comment(lines[j]).rstrip()
                    if not nxt.strip():
                        j += 1
                        continue
                    nind = _indent(nxt)
                    if base is None:
                        if nind <= ind:
                            break
                        base = nind
                    if nind < base:
                        break
                    parts.append(nxt.strip())
                    j += 1
                out["jobs"][cur]["if"] = " ".join(parts)
            else:
                out["jobs"][cur]["if"] = rest
            continue
        if s.startswith("- name:") or s.startswith("- uses:"):
            # 内联写法 `- uses: actions/cache@v4` 的 uses 就写在起始行上，
            # 必须在这里直接取值 —— 否则 uses 永远是 None，整个守卫对该写法失效
            # （#606 复审实测的盲区）。
            inline_uses = s[len("- uses:"):].strip() if s.startswith("- uses:") else None
            out["jobs"][cur]["steps"].append(
                {"uses": inline_uses, "if": None, "key": None, "save": None, "line": idx}
            )
            continue
        if not out["jobs"][cur]["steps"]:
            continue
        step = out["jobs"][cur]["steps"][-1]
        if s.startswith("uses:") and step["uses"] is None:
            step["uses"] = s[len("uses:"):].strip()
        elif s.startswith("if:") and step["if"] is None:
            step["if"] = s[len("if:"):].strip()
        elif s.startswith("key:") and step["key"] is None:
            step["key"] = s[len("key:"):].strip()
        elif s.startswith("save:") and step["save"] is None:
            step["save"] = s[len("save:"):].strip()

    return out


def _is_safe_if(text: str | None) -> bool:
    """该 if 能否证明「不会在 PR / tag 上执行」。"""
    if not text:
        return False
    t = " ".join(text.split()).lower()
    return any(p(t) for p in SAFE_PREDICATES)


def check_workflow(name: str, wf: dict) -> list[str]:
    findings: list[str] = []
    triggers = wf["triggers"]

    # P2: 只由 pull_request / tag 触发的 workflow 里不许有任何写入。
    #     release.yml 由 tags 触发 —— 其中的写入 100% 是孤儿。
    #
    # ⚠ tag 判定不能用 `"push" not in triggers`：`__tags__` 只在 push 块内被添加，
    #   所以 `"__tags__" in triggers` 时 `"push" in triggers` 必然也为真 —— 那样写
    #   条件恒假、整条 P2 的 tag 半边永不生效（#606 复审 B2 实测：tag-only workflow
    #   用脚本自己推荐的 `!= 'pull_request'` 门控写缓存，会被判绿放行）。
    # 正确的判据：push 触发里**写了 tags:** 且**没有** branches 过滤 —— 这种 push
    # 只由 tag 驱动，其 ref 是 refs/tags/*，写入必然无法被 main/PR 复用。
    only_pr = triggers == {"pull_request"}
    pushes_tags = "__tags__" in triggers
    tag_only = pushes_tags and not wf["push_branches"]

    wf_env = wf.get("env") or {}
    for job, spec in wf["jobs"].items():
        job_if = spec["if"]
        job_env = spec.get("env") or {}
        for step in spec["steps"]:
            uses = (step["uses"] or "").strip()
            # 三类缓存工具统一判定（actions/cache、ccache-action、sccache-action）
            if not _step_writes_cache(uses, step, job_env, wf_env):
                continue
            where = f"{WORKFLOW_DIR}/{name}:{step['line']} (job '{job}')"

            # 显式 save 也必须在非 PR/tag 上
            if only_pr:
                findings.append(
                    f"{where}: workflow is triggered ONLY by pull_request but writes a cache — "
                    "PR-ref caches are orphaned the moment the PR ref is deleted (#606)"
                )
                continue
            if tag_only:
                findings.append(
                    f"{where}: workflow is triggered ONLY by tags but writes a cache — "
                    "tag-ref caches can never be restored by main or any PR (#606)"
                )
                continue

            # P1: job 或 step 的 if 必须能排除 PR/tag。
            #   - 一般形态由 SAFE_PREDICATES 判定（!= pull_request / schedule / dispatch）；
            #   - `== 'push'` 形态额外要求 on.push 被限定到 main（_push_guarded_to_default_branch），
            #     否则 feature 分支 push 写的缓存 main/PR 都用不到。
            # 门控来源有三处（#610 审查 B2）：步骤 if、job if、action 的 save: 输入。
            # ccache-action 的 PR 排除写在 `save:` 上，不看它就会把合法的只读当写入。
            step_if = step["if"]
            save_in = step.get("save")
            guarded_by_if = (
                _is_safe_if(step_if) or _is_safe_if(job_if) or _is_safe_if(save_in)
            )
            push_ok = (
                _mentions_push_only(step_if)
                or _mentions_push_only(job_if)
                or _mentions_push_only(save_in)
            ) and _push_guarded_to_default_branch(wf)
            if guarded_by_if or push_ok:
                # ---- P4 (#610)：dispatch 可达时，仅有「非 PR」还不够 ----
                # `event_name != 'pull_request'` 在 feature 分支的 dispatch 上同样成立，
                # 会写出 main/PR 都 restore 不到的缓存。必须显式限定 main ref。
                # 三个来源都算数：步骤 if、job if、以及 action 的 save: 输入
                # （ccache-action 的写入开关是 `save:`，不是 `if:` —— #610 审查 B2）。
                if _dispatch_can_trigger(wf) and not (
                    _mentions_main_ref(step["if"])
                    or _mentions_main_ref(job_if)
                    or _mentions_main_ref(step.get("save"))
                ):
                    findings.append(
                        f"{where}: this write only excludes pull_request, but the workflow "
                        "is reachable via workflow_dispatch (which can run on ANY branch) — "
                        "a dispatch on a feature branch would write an orphan cache no "
                        "branch can restore (#610). Add `github.ref == 'refs/heads/main'` "
                        "to the condition"
                    )
                continue
            findings.append(
                f"{where}: cache write is not guarded against pull_request/tag refs "
                f"(job if={job_if!r}, step if={step['if']!r}) — "
                "a PR/tag run would write a cache scoped to a ref that disappears, "
                "leaving permanently unusable entries in the 10GiB quota (#606). "
                "Use actions/cache/restore for PR/tag, or gate the write with "
                "`github.event_name != 'pull_request'`"
            )
    return findings


def _step_writes_cache(uses: str, step: dict, job_env: dict, wf_env: dict) -> bool:
    """该 step 是否会往当前 ref 写缓存。

    覆盖仓库实际在用的三类缓存工具（#606 复审 B1/B2 指出：只认 actions/cache
    会漏掉 ccache 与 sccache，而它们在 release.yml 的 tag 构建里都在写）：
      1. actions/cache@v4        —— 命中即不写，未命中就写
      2. actions/cache/save@v4   —— 显式写
      3. hendrikmuhs/ccache-action —— 由 `save:` 输入决定（默认 true）
      4. mozilla-actions/sccache-action —— 由 SCCACHE_GHA_ENABLED 决定，
         且 sccache 的 GHA 后端**默认 read-write**，必须显式
         SCCACHE_GHA_RW_MODE=READ_ONLY 才不写
    """
    u = (uses or "").strip().strip('"').strip("'")

    if u.startswith("actions/cache/save@"):
        return True
    if u.startswith("actions/cache@"):
        return True
    # ⚠ 顺序要紧：`mozilla-actions/sccache-action@` 里含子串 `ccache-action@`，
    #   先判 ccache 会把 sccache 误吞进 ccache 分支（#606 复审实测的 bug）。
    if "sccache-action@" in u:
        # sccache 本身是启动器，真正写缓存的是编译期；写入与否由 env 决定。
        env = {}
        env.update(wf_env or {})
        env.update(job_env or {})
        rw = str(env.get("SCCACHE_GHA_RW_MODE", "")).strip().strip('"').strip("'").upper()
        enabled = str(env.get("SCCACHE_GHA_ENABLED", "")).strip().strip('"').strip("'").lower()
        # 没启用 GHA 后端 = 不写；显式 READ_ONLY = 不写；否则默认 read-write
        if enabled != "true":
            return False
        return rw != "READ_ONLY"
    if "ccache-action@" in u:
        save = (step.get("save") or "").strip()
        low = save.lower()
        # 显式 false = 只读
        if low == "false":
            return False
        # 表达式形态（如 `${{ github.event_name != 'pull_request' }}`）：
        # **一律视为「会写」**，让 P1/P4 去检查它的门控是否足够。
        #
        # 早先这里把「含 pull_request 且含 !=」的表达式判成只读（认为是「排除 PR」），
        # 那是错的（#610 审查 B2）：`!= 'pull_request'` 只排除 PR，不排除
        # workflow_dispatch 在 feature 分支上跑 —— 它依然会写，只是写在不该写的 ref 上。
        # 判成只读会让该步骤完全绕过 P4，正是本票要防的回归。
        if save.startswith("${{"):
            return True
        # 无 save: 或 true => action 默认会写
        return True
    return False


def _collect_cache_steps(wf: dict) -> list[dict]:
    """抽出所有缓存步骤（含 restore / save / 组合 cache），带 key 模板。"""
    out: list[dict] = []
    wf_env = wf.get("env") or {}
    for job, spec in wf["jobs"].items():
        job_env = spec.get("env") or {}
        for step in spec["steps"]:
            uses = (step["uses"] or "").strip()
            if not any(
                k in uses for k in ("actions/cache", "ccache-action", "sccache-action")
            ):
                continue
            is_write = _step_writes_cache(uses, step, job_env, wf_env)
            is_restore = ("actions/cache/restore@" in uses) or (
                not is_write and ("ccache-action" in uses or "sccache-action" in uses)
            )
            out.append(
                {
                    "job": job,
                    "key": step.get("key"),
                    "restore_only": is_restore and not is_write,
                    "write": is_write,
                    "line": step["line"],
                    "uses": uses,
                }
            )
    return out


def check_key_alignment(named_steps: list[tuple[str, dict]]) -> list[str]:
    """P3: 每个只读步骤的 key 必须是**某个写入步骤**用过的 key 模板之一。

    为什么需要：只读步骤（restore）如果 key 与写入方不一致，它永远命中不到任何东西
    —— 而且**不报错**，只是悄悄退回冷启动。#606 实测过一次：把 release.yml 的
    `hashFiles('conanfile.py', 'profiles/linux-gcc')` 误写成
    `hashFiles('conanfile.py', 'linux-gcc')`（少了 profiles/ 前缀），
    缓存 key 全变，发版构建永远冷跑，CI 全绿。

    判定用**归一化后的字符串相等**（去掉空白差异）。key 是 `${{ ... }}` 模板，
    静态比较是安全的：本仓的 key 都是纯模板、不含运行时分支。
    """
    findings: list[str] = []
    write_keys: set[str] = set()
    for _name, st in named_steps:
        if st["write"] and st["key"]:
            write_keys.add(" ".join(st["key"].split()))
    if not write_keys:
        return findings  # 没有写入方（例如纯只读仓）——P1/P2 已负责报「没人写」

    for name, st in named_steps:
        if not st["restore_only"] or not st["key"]:
            continue
        # P3 只适用于 actions/cache*：它们的 key 是精确匹配的主键。
        # ccache-action / sccache-action 走 `restore-keys` 前缀匹配，key 本身
        # 每个 job 都不同（ccache 还带周期轮换），精确对齐不是它们的不变量。
        if "actions/cache" not in (st.get("uses") or ""):
            continue
        k = " ".join(st["key"].split())
        if k in write_keys:
            continue
        findings.append(
            f"{WORKFLOW_DIR}/{name}:{st['line']} (job '{st['job']}'): restore key does not match "
            f"any cache-write key in the repo:\n"
            f"        restore key: {k}\n"
            f"        write keys: {sorted(write_keys)}\n"
            "      a restore whose key never matches a writer silently degrades to a cold "
            "cache — no error, just slower CI (#606 caught exactly this: a dropped "
            "'profiles/' prefix in hashFiles())"
        )
    return findings


def check_expression_scalars(name: str, text: str) -> list[str]:
    """P5：表达式类折叠标量（`if: >-` / `if: |`）里不得写注释行。

    #610 审查 B1 是我真实犯过的错：往
        if: >-
          # 注释
          github.event_name == 'schedule' || ...
    里塞了注释。YAML 的块标量把 `#` 当**字面文本**，于是表达式变成以 '#' 开头 —
    GitHub 无法解析，**整个 workflow 加载失败**。

    而本仓所有门禁都看不见它：PyYAML 能正常解析折叠标量（它不校验表达式语法），
    preflight / unittest / 三个守卫全绿。这道检查把它机械化。

    只检查 `if:` / `while:` 这类**表达式**标量；`run: |` 里的 `#` 是合法的 shell
    注释，不能碰。
    """
    findings: list[str] = []
    lines = text.splitlines()
    i = 0
    while i < len(lines):
        m = re.match(r"^(\s*)(if|while):\s*[>|][+-]?\s*$", lines[i])
        if not m:
            i += 1
            continue
        base = len(m.group(1))
        key = m.group(2)
        j = i + 1
        while j < len(lines):
            nxt = lines[j]
            if not nxt.strip():
                j += 1
                continue
            ind = len(nxt) - len(nxt.lstrip())
            if ind <= base:
                break
            if nxt.lstrip().startswith("#"):
                findings.append(
                    f"{WORKFLOW_DIR}/{name}:{j + 1}: comment inside the `{key}:` folded "
                    "scalar — YAML treats '#' there as literal text, so the expression "
                    "starts with '#' and GitHub cannot parse it; the whole workflow "
                    "fails to load and no local gate can see it (#610). Move the "
                    "comment above the `if:` key"
                )
            j += 1
        i = j
    return findings


def check(root: Path) -> list[str]:
    wf_dir = root / WORKFLOW_DIR
    if not wf_dir.is_dir():
        raise RuntimeError(f"workflow directory not found: {wf_dir}")
    findings: list[str] = []
    named_steps: list[tuple[str, dict]] = []
    for path in sorted(wf_dir.glob("*.yml")) + sorted(wf_dir.glob("*.yaml")):
        text = path.read_text(encoding="utf-8")
        wf = parse_workflow(text)
        findings += check_workflow(path.name, wf)
        findings += check_expression_scalars(path.name, text)
        named_steps += [(path.name, st) for st in _collect_cache_steps(wf)]
    findings += check_key_alignment(named_steps)
    return findings


# ---------------------------------------------------------------------------
# selftest：用**真实缩进的 workflow 文本**驱动 parse + check（不读真实文件）。
# 与 check_ci_gate_wiring.py 同理：被测的是「解析真实 YAML 文本」，注入 dict 会跳过
# 关键那一段。
# ---------------------------------------------------------------------------

_GOOD_PR_READONLY = """name: CI
on:
  push:
    branches: [main]
  pull_request:
jobs:
  build:
    runs-on: ubuntu-24.04
    steps:
      - name: Restore only
        uses: actions/cache/restore@v4
        with:
          key: k
"""

_BAD_PR_WRITE = """name: CI
on:
  pull_request:
jobs:
  build:
    runs-on: ubuntu-24.04
    steps:
      - name: Cache it
        uses: actions/cache@v4
        with:
          key: k
"""

_GOOD_MAIN_ONLY = """name: CI
on:
  push:
    branches: [main]
  pull_request:
jobs:
  warm:
    if: >-
      github.event_name == 'schedule' ||
      (github.event_name == 'push' && github.ref == 'refs/heads/main')
    runs-on: ubuntu-24.04
    steps:
      - name: Cache it
        uses: actions/cache@v4
"""

# 反例：同一个 warm job，但删掉 job 级 if ⇒ PR 也会执行它 ⇒ 必须判红。
_BAD_MAIN_ONLY_NO_IF = """name: CI
on:
  push:
    branches: [main]
  pull_request:
jobs:
  warm:
    runs-on: ubuntu-24.04
    steps:
      - name: Cache it
        uses: actions/cache@v4
"""

# `event_name == 'push'` 的门控只有在 on.push 限定 main 时才安全（见
# _push_guarded_to_default_branch）。这两个 fixture 锁住该前提。
_PUSH_NO_BRANCH_FILTER = """name: CI
on:
  push:
  pull_request:
jobs:
  warm:
    runs-on: ubuntu-24.04
    steps:
      - name: Cache it
        uses: actions/cache@v4
        if: github.event_name == 'push'
"""

_PUSH_MAIN_FILTER = """name: CI
on:
  push:
    branches: [main]
  pull_request:
jobs:
  warm:
    runs-on: ubuntu-24.04
    steps:
      - name: Cache it
        uses: actions/cache@v4
        if: github.event_name == 'push'
"""

_GOOD_NOT_PR_JOBIF = """name: CI
on:
  push:
    branches: [main]
  pull_request:
jobs:
  linux:
    if: >-
      !cancelled() &&
      (github.event_name == 'push' || github.event_name == 'pull_request')
    runs-on: ubuntu-24.04
    steps:
      - name: Cache it
        uses: actions/cache@v4
        if: github.event_name != 'pull_request'
"""

_GOOD_WARM_SCHEDULE = """name: CI
on:
  push:
    branches: [main]
  pull_request:
jobs:
  warm:
    if: github.event_name == 'schedule'
    runs-on: ubuntu-24.04
    steps:
      - name: Cache it
        uses: actions/cache@v4
"""

_BAD_TAG_WRITE = """name: Release
on:
  push:
    tags:
      - "v*"
jobs:
  build:
    runs-on: ubuntu-24.04
    steps:
      - name: Cache it
        uses: actions/cache@v4
"""

_GOOD_SAVE_GATED = """name: CI
on:
  push:
    branches: [main]
jobs:
  linux:
    runs-on: ubuntu-24.04
    steps:
      - name: Restore
        uses: actions/cache/restore@v4
      - name: Save
        uses: actions/cache/save@v4
        if: github.event_name == 'push'
"""

# P3 fixture：写入方与只读方的 key 必须一致。
_KEY_ALIGNED = """name: CI
on:
  push:
    branches: [main]
jobs:
  warm:
    runs-on: ubuntu-24.04
    steps:
      - name: Cache
        uses: actions/cache@v4
        with:
          key: conan2-${{ hashFiles('conanfile.py', 'profiles/linux-gcc') }}
"""

_RESTORE_MISALIGNED = """name: Release
on:
  push:
    tags:
      - "v*"
jobs:
  build:
    runs-on: ubuntu-24.04
    steps:
      - name: Restore
        uses: actions/cache/restore@v4
        with:
          key: conan2-${{ hashFiles('conanfile.py', 'linux-gcc') }}
"""


# P4 fixtures (#610): dispatch 可达 + 写缓存
_DISPATCH_WF_WRITE_BAD = """name: CI
on:
  push:
    branches: [main]
  workflow_dispatch:
jobs:
  warm:
    runs-on: ubuntu-24.04
    steps:
      - name: Cache
        uses: actions/cache@v4
        if: github.event_name != 'pull_request'
"""

_DISPATCH_WF_WRITE_OK = """name: CI
on:
  push:
    branches: [main]
  workflow_dispatch:
jobs:
  warm:
    runs-on: ubuntu-24.04
    steps:
      - name: Cache
        uses: actions/cache@v4
        if: github.event_name != 'pull_request' && github.ref == 'refs/heads/main'
"""


# B2/B3 回归 fixtures（#610 审查）
# B2：写开关在 save: 上，不在 if: 上 —— P4 必须看 save。
_DISPATCH_CCACHE_SAVE_BAD = """name: CI
on:
  push:
    branches: [main]
  workflow_dispatch:
jobs:
  linux:
    runs-on: ubuntu-24.04
    steps:
      - name: ccache
        uses: hendrikmuhs/ccache-action@v1.2
        with:
          save: ${{ github.event_name != 'pull_request' }}
"""

_DISPATCH_CCACHE_SAVE_OK = _DISPATCH_CCACHE_SAVE_BAD.replace(
    "github.event_name != 'pull_request' }}",
    "github.event_name != 'pull_request' && github.ref == 'refs/heads/main' }}",
)

# B3：混合 || —— dispatch 子句自己必须带 ref，不能靠别的子句里的 ref 蒙混过关。
_DISPATCH_MIXED_OR_BAD = """name: CI
on:
  push:
    branches: [main]
  workflow_dispatch:
jobs:
  warm:
    if: >-
      github.event_name == 'schedule' ||
      github.event_name == 'workflow_dispatch' ||
      (github.event_name == 'push' && github.ref == 'refs/heads/main')
    runs-on: ubuntu-24.04
    steps:
      - name: Cache
        uses: actions/cache@v4
"""

_DISPATCH_MIXED_OR_OK = """name: CI
on:
  push:
    branches: [main]
  workflow_dispatch:
jobs:
  warm:
    if: >-
      github.event_name == 'schedule' ||
      (github.event_name == 'workflow_dispatch' && github.ref == 'refs/heads/main') ||
      (github.event_name == 'push' && github.ref == 'refs/heads/main')
    runs-on: ubuntu-24.04
    steps:
      - name: Cache
        uses: actions/cache@v4
"""


def _selftest() -> int:
    failures: list[str] = []
    count = 0

    def expect(name: str, cond: bool, detail: str = "") -> None:
        nonlocal count
        count += 1
        if not cond:
            failures.append(f"{name}{': ' + detail if detail else ''}")

    # --- parse 层 ---
    wf = parse_workflow(_GOOD_PR_READONLY)
    expect("parse triggers pull_request", "pull_request" in wf["triggers"])
    expect("parse push_branches [main]", wf["push_branches"] == ["main"], str(wf["push_branches"]))
    expect("parse one job", list(wf["jobs"]) == ["build"], str(list(wf["jobs"])))
    expect("parse one step", len(wf["jobs"]["build"]["steps"]) == 1)
    expect(
        "parse step uses",
        wf["jobs"]["build"]["steps"][0]["uses"] == "actions/cache/restore@v4",
        str(wf["jobs"]["build"]["steps"][0]),
    )

    wf2 = parse_workflow(_BAD_TAG_WRITE)
    expect("parse tag trigger", "__tags__" in wf2["triggers"], str(wf2["triggers"]))

    # --- 判定层 ---
    expect("readonly PR workflow is clean", check_workflow("a.yml", wf) == [])
    expect("PR-writing workflow is flagged", len(check_workflow("b.yml", parse_workflow(_BAD_PR_WRITE))) == 1)
    expect("main-only write is clean", check_workflow("c.yml", parse_workflow(_GOOD_MAIN_ONLY)) == [])
    expect(
        "linux-style step if (event_name != pull_request) is clean",
        check_workflow("d.yml", parse_workflow(_GOOD_NOT_PR_JOBIF)) == [],
        str(check_workflow("e.yml", parse_workflow(_GOOD_NOT_PR_JOBIF))),
    )
    expect(
        "warm job gated to schedule is clean",
        check_workflow("e.yml", parse_workflow(_GOOD_WARM_SCHEDULE)) == [],
        str(check_workflow("e.yml", parse_workflow(_GOOD_WARM_SCHEDULE))),
    )
    expect(
        "same warm job WITHOUT the if flips RED",
        len(check_workflow("e2.yml", parse_workflow(_BAD_MAIN_ONLY_NO_IF))) == 1,
        "missing job-level if was not detected",
    )

    # `event_name == 'push'` 只在 on.push 限定 main 时才安全。这两个用例锁住该前提：
    # 否则 feature 分支 push 写的缓存 main/PR 都 restore 不到，仍是配额浪费。
    expect(
        "push-gated write on unfiltered push is RED",
        len(check_workflow("p1.yml", parse_workflow(_PUSH_NO_BRANCH_FILTER))) == 1,
        "unfiltered push was wrongly accepted",
    )
    expect(
        "push-gated write on branches:[main] is clean",
        check_workflow("p2.yml", parse_workflow(_PUSH_MAIN_FILTER)) == [],
        str(check_workflow("p2.yml", parse_workflow(_PUSH_MAIN_FILTER))),
    )
    expect("tag-only write is flagged", len(check_workflow("f.yml", parse_workflow(_BAD_TAG_WRITE))) == 1)
    expect(
        "explicit save gated by push is clean",
        check_workflow("g.yml", parse_workflow(_GOOD_SAVE_GATED)) == [],
        str(check_workflow("g.yml", parse_workflow(_GOOD_SAVE_GATED))),
    )

    # --- 反向断言：把已知安全的写法故意破坏，必须变红（防止判定退化成恒真） ---
    broken_not_pr = _GOOD_NOT_PR_JOBIF.replace(
        "        if: github.event_name != 'pull_request'\n", ""
    )
    expect(
        "removing the != pull_request guard flips it RED",
        len(check_workflow("h.yml", parse_workflow(broken_not_pr))) == 1,
        "guard removal was not detected",
    )
    broken_restore = _GOOD_PR_READONLY.replace("actions/cache/restore@v4", "actions/cache@v4")
    expect(
        "changing restore back to cache@v4 flips it RED",
        len(check_workflow("i.yml", parse_workflow(broken_restore))) == 1,
        "write re-introduction was not detected",
    )

    # --- P3: key 对齐 ---
    # 用一个「写入方 + 只读方 key 一致」的合成仓库，断言不报；再把只读方的 key
    # 改坏（模拟 #606 真实发生过的 'profiles/' 前缀丢失），必须报。
    wf_w = parse_workflow(_KEY_ALIGNED)
    steps_ok = [("warm.yml", st) for st in _collect_cache_steps(wf_w)]
    expect("aligned restore key is accepted", check_key_alignment(steps_ok) == [])

    # 非法：只读方的 key 少了 'profiles/' 前缀（#606 真实 bug）
    wf_bad = parse_workflow(_RESTORE_MISALIGNED)
    steps_bad = [("warm.yml", st) for st in _collect_cache_steps(wf_w)] + [
        ("release.yml", st) for st in _collect_cache_steps(wf_bad)
    ]
    bad = check_key_alignment(steps_bad)
    expect("misaligned restore key is flagged", len(bad) == 1, str(bad))
    expect(
        "finding names the restore key",
        bool(bad) and "profiles/linux-gcc" in bad[0],
        bad[0] if bad else "no finding",
    )

    # 无写入方时不报 key 对齐（P1/P2 负责「没人写」的情形），避免重复噪音
    only_restore = [("r.yml", st) for st in _collect_cache_steps(parse_workflow(_RESTORE_MISALIGNED))]
    expect("no writer => key alignment stays silent", check_key_alignment(only_restore) == [])

    # --- ccache / sccache 覆盖（#606 复审 B1/B2：只认 actions/cache 会漏掉这两类）---
    # 判定写不写的核心是 _step_writes_cache，这里直接对它做单元断言。
    def writes(uses, save=None, env=None):
        return _step_writes_cache(uses, {"save": save}, env or {}, {})

    expect("actions/cache@v4 writes", writes("actions/cache@v4") is True)
    expect("actions/cache/restore@v4 does NOT write", writes("actions/cache/restore@v4") is False)
    expect("actions/cache/save@v4 writes", writes("actions/cache/save@v4") is True)
    expect("ccache save:false does NOT write", writes("hendrikmuhs/ccache-action@v1.2", "false") is False)
    expect("ccache save:true writes", writes("hendrikmuhs/ccache-action@v1.2", "true") is True)
    expect("ccache default (no save) writes", writes("hendrikmuhs/ccache-action@v1.2") is True)
    # #610 审查 B2：save 表达式**不能**因为「排除 PR」就判成只读 —— 它依然会写，
    # 只是不在 PR 上写；`!= 'pull_request'` 不排除 workflow_dispatch 在 feature 分支
    # 上跑。判成只读会让该步骤绕过 P4，正是本票要防的回归。
    expect(
        "ccache save expr is still a WRITE (must be gated by P4)",
        writes("hendrikmuhs/ccache-action@v1.2", "${{ github.event_name != 'pull_request' }}") is True,
    )
    expect(
        "sccache with READ_ONLY does NOT write",
        writes("mozilla-actions/sccache-action@v0.0.11", None,
               {"SCCACHE_GHA_ENABLED": '"true"', "SCCACHE_GHA_RW_MODE": '"READ_ONLY"'}) is False,
    )
    expect(
        "sccache default (no RW_MODE) writes",
        writes("mozilla-actions/sccache-action@v0.0.11", None,
               {"SCCACHE_GHA_ENABLED": '"true"'}) is True,
    )
    expect(
        "sccache without GHA_ENABLED does NOT write",
        writes("mozilla-actions/sccache-action@v0.0.11", None, {}) is False,
    )
    # 子串陷阱回归：'sccache-action@' 含 'ccache-action@'，顺序错了会走错分支
    expect(
        "sccache is not misclassified as ccache (substring trap)",
        writes("mozilla-actions/sccache-action@v0.0.11", "true") is False,
        "sccache treated as ccache => wrongly assumed write",
    )

    # --- P4 (#610)：dispatch 可达时，仅「非 PR」不够，必须限定 main ref ---
    expect(
        "_mentions_main_ref detects the guard",
        _mentions_main_ref("github.event_name != 'pull_request' && github.ref == 'refs/heads/main'"),
    )
    expect("_mentions_main_ref rejects bare non-PR", not _mentions_main_ref("github.event_name != 'pull_request'"))
    expect(
        "dispatch-reachable workflow is detected",
        _dispatch_can_trigger(parse_workflow(_DISPATCH_WF_WRITE_BAD)),
    )
    expect(
        "non-PR write WITHOUT main ref in dispatch-reachable wf is RED",
        len(check_workflow("p4a.yml", parse_workflow(_DISPATCH_WF_WRITE_BAD))) == 1,
        str(check_workflow("p4a.yml", parse_workflow(_DISPATCH_WF_WRITE_BAD))),
    )
    expect(
        "same write WITH main ref is clean",
        check_workflow("p4b.yml", parse_workflow(_DISPATCH_WF_WRITE_OK)) == [],
        str(check_workflow("p4b.yml", parse_workflow(_DISPATCH_WF_WRITE_OK))),
    )

    # --- B2：写开关在 save: 上的形态必须被 P4 检查 ---
    expect(
        "B2: ccache save expr without main ref is RED",
        len(check_workflow("b2a.yml", parse_workflow(_DISPATCH_CCACHE_SAVE_BAD))) == 1,
        str(check_workflow("b2a.yml", parse_workflow(_DISPATCH_CCACHE_SAVE_BAD))),
    )
    expect(
        "B2: ccache save expr WITH main ref is clean",
        check_workflow("b2b.yml", parse_workflow(_DISPATCH_CCACHE_SAVE_OK)) == [],
        str(check_workflow("b2b.yml", parse_workflow(_DISPATCH_CCACHE_SAVE_OK))),
    )

    # --- B3：混合 || 的 dispatch 子句必须自带 ref ---
    expect(
        "B3: mixed-|| with unguarded dispatch clause is RED",
        len(check_workflow("b3a.yml", parse_workflow(_DISPATCH_MIXED_OR_BAD))) == 1,
        str(check_workflow("b3a.yml", parse_workflow(_DISPATCH_MIXED_OR_BAD))),
    )
    expect(
        "B3: mixed-|| with guarded dispatch clause is clean",
        check_workflow("b3b.yml", parse_workflow(_DISPATCH_MIXED_OR_OK)) == [],
        str(check_workflow("b3b.yml", parse_workflow(_DISPATCH_MIXED_OR_OK))),
    )

    # --- P5 (#610 B1)：表达式折叠标量里不能有注释 ---
    _BAD_SCALAR = """name: CI
on:
  push:
    branches: [main]
jobs:
  j:
    if: >-
      # 非法注释
      github.event_name == 'push'
    runs-on: ubuntu-24.04
    steps:
      - run: echo hi
"""
    _OK_SCALAR = _BAD_SCALAR.replace(
        "      # 非法注释\n      github.event_name == 'push'",
        "      github.event_name == 'push'",
    )
    _RUN_SCALAR = """name: CI
on:
  push:
    branches: [main]
jobs:
  j:
    runs-on: ubuntu-24.04
    steps:
      - run: |
          # 这是合法的 shell 注释，不是表达式
          echo hi
"""
    expect(
        "P5: comment inside if: folded scalar is RED",
        len(check_expression_scalars("a.yml", _BAD_SCALAR)) == 1,
        str(check_expression_scalars("a.yml", _BAD_SCALAR)),
    )
    expect(
        "P5: clean folded scalar is OK",
        check_expression_scalars("b.yml", _OK_SCALAR) == [],
        str(check_expression_scalars("b.yml", _OK_SCALAR)),
    )
    expect(
        "P5: '#' inside run: | is a legit shell comment (not flagged)",
        check_expression_scalars("c.yml", _RUN_SCALAR) == [],
        str(check_expression_scalars("c.yml", _RUN_SCALAR)),
    )

    if failures:
        print("check_cache_writers selftest: FAILED", file=sys.stderr)
        for f in failures:
            print(f"  - {f}", file=sys.stderr)
        return 1
    print(f"check_cache_writers selftest: OK ({count} assertions)")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="guard against PR/tag-scoped cache writes (#606)",
        epilog="exit codes: 0=pass, 1=findings, 2=environment error",
    )
    parser.add_argument("--selftest", action="store_true", help="run the built-in selftest")
    parser.add_argument("--root", help="repository root (default: the script's repo)")
    args = parser.parse_args(argv)

    if args.selftest:
        return _selftest()

    root = Path(args.root).resolve() if args.root else REPO_ROOT
    try:
        findings = check(root)
    except RuntimeError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    if findings:
        print("cache writers: FAILED", file=sys.stderr)
        for f in findings:
            print(f"  - {f}", file=sys.stderr)
        return 1
    print(
        "cache writers: OK (all cache writes are gated to non-PR/non-tag refs; "
        "PR and release workflows are restore-only)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
