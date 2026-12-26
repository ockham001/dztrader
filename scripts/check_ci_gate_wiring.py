#!/usr/bin/env python3
"""check_ci_gate_wiring.py — ci-gate 三处拷贝的一致性守卫（#596）

## 为什么需要

`ci-gate` 是 main 的**唯一** required status check。它的正确性依赖三处定义彼此一致，
而这三处物理上分居三个文件、无法互相推导：

  1. `scripts/ci_gate.py` 的 `GATED_JOBS`（参与判定的上游 job 名）
  2. `.github/workflows/ci.yml` 的 `ci-gate.needs`（实际喂进 needs 上下文的 job）
     与 `ci-gate` 的 `name:`（GitHub 上报的 check 名）
  3. `.github/rulesets/main-protection.json` 的 required context
     （必须逐字等于 `ci-gate` 的 `name:`，否则 required check 永不 satisfy）

任何一处漂移的后果都是**全仓停摆级**：

  - (2) 与 (1) 不一致 → `ci_gate.py` 收到未登记的 job → exit 2 → 所有 PR 红；
    或漏掉一个 job → 该验证面被静默跳过（正是本票要堵的放行漏洞）。
  - (3) 与 (2) 的 name 不一致 → required check 永远等不到 → **所有 PR 永久 pending**，
    且 ruleset `bypass_actors: []`，admin 也无从绕过。

这类漂移人眼极难发现（三个文件、一处改名字），故做成确定性检查。

## 检查项

  W1  `ci_gate.py` 的 GATED_JOBS == `ci.yml` 的 `ci-gate.needs`（顺序无关）
  W2  `ci-gate.needs` 里的每个 job 都真实存在于 `ci.yml` 的 jobs 中
  W3  `ci.yml` 的 `ci-gate.name` 非空
  W4  ruleset 里 required_status_checks 的 context 集合 == {`ci-gate` 的 name}
  W5  ruleset 里 required_status_checks 规则存在且非空（本票的核心交付）
  W6  `ci.yml` 的 `pull_request` 触发**没有** path filter
      —— 被整体跳过的 workflow 不报 check，required 会永久 pending（#596 实测
      纯文档 PR #591 完全不触发 ci.yml）
  W7  `ci-gate` 的 `if:` 含 `always()`
      —— 最关键且唯一无运行时兜底的 fail-open 入口：上游失败时 needs 传播会把
      ci-gate 也 skip，而 skipped 的 required check 被 GitHub 算作通过，本票要堵的
      漏洞原样复活。ci_gate.py 的「实际 vs 预期」判据对此无能为力（它自己没跑）。
  W8  ci.yml 里的每个 job 要么在 `ci-gate.needs` 内，要么在 `ALLOWED_NON_GATED_JOBS`
      白名单里 —— 否则新增的验证 job 完全不进判定且所有守卫全绿（#596 复审 W-2
      实测的第二个 fail-open 入口）。
  W9  `scripts/ci-log.sh` 的聚合 job 名默认值（`CI_LOG_META_JOB`）== `ci-gate.name`
      —— ci-log 回退扫 job 日志时用它跳过聚合 job（它没有 artifact / 没有根因）。
      这是 ci-gate name 的**第 4 处**出现；改名漏改会让跳过逻辑静默失效（#618 审查）。
  W10 根目录全部 tracked `*.md` 都被 `ci.yml` 的 `on.push.paths-ignore` 与
      `docs.yml` 的 `on.push.paths` / `on.pull_request.paths` 覆盖（#1186）
      —— 缺少任一即意味着只改该根文档的 main push 会触发全量 CI（或漏跑 Docs
      workflow）。清单历史上漏过 `DESIGN.md` / `PRODUCT.md`（#1186 根因）。

## 用法

    python3 scripts/check_ci_gate_wiring.py            # 扫真实树
    python3 scripts/check_ci_gate_wiring.py --selftest  # 内置自测（不读真实文件）

退出码：0=一致, 1=有不一致, 2=环境错误（缺文件 / YAML 解析失败）。
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
CI_YML = ".github/workflows/ci.yml"
DOCS_YML = ".github/workflows/docs.yml"
RULESET_JSON = ".github/rulesets/main-protection.json"
CI_LOG_SH = "scripts/ci-log.sh"

# 存在于 ci.yml 但**有意不参与** PR 门禁的 job（W8）。
# 加 job 时必须在这里显式登记，或被纳入 ci_gate.GATED_JOBS —— 二选一，不能默默存在。
#
# windows-cache-warm：只在 push(main) / schedule / dispatch 上跑，是 sccache 预热，
# 不验证任何 PR 内容，因此不参与 PR 合并门禁。
ALLOWED_NON_GATED_JOBS = frozenset({"windows-cache-warm"})


def _load_ci_text(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8")
    except FileNotFoundError:
        raise RuntimeError(f"workflow not found: {path}")


def parse_ci(text: str) -> dict:
    """从 workflow 文本里取出本检查器需要的三件事，**只用标准库**。

    为什么不用 PyYAML：preflight 在 CI 的 `pip install conan` **之前**运行（见
    ci.yml 的 linux job 步骤顺序），而 ubuntu-24.04 runner 镜像是 `libyaml-dev`
    （C 库）而不是 Python 的 PyYAML。引入 PyYAML 会把一个新的依赖失败面塞进
    preflight——这本身就是「让 CI 绿这个信号失真」的一种。本检查只需要三个键，
    用按缩进的行扫描即可，代价远小于一个外部依赖。

    取的三件事：`jobs` 下的一级 job 名、`ci-gate` 的 `needs`/`name`、
    `on.pull_request` 是否带 paths/paths-ignore。

    局限（有意接受）：不做完整 YAML 解析，因此对「用 flow style 写 jobs / 多层
    merge key」等少见写法会退化——退化时**返回 None/findings 而不是猜**（见下）。
    """
    lines = text.splitlines()

    # 1) jobs 下的 job 名：`jobs:` 之后、缩进为 2 的 `  <name>:` 行
    jobs: list[str] = []
    in_jobs = False
    job_indent = None
    for raw in lines:
        if not raw.strip() or raw.lstrip().startswith("#"):
            continue
        stripped = raw.lstrip()
        indent = len(raw) - len(stripped)
        if not in_jobs:
            if stripped == "jobs:" and indent == 0:
                in_jobs = True
            continue
        # jobs 块内：缩进回到 0 表示块结束
        if indent == 0:
            break
        if job_indent is None:
            job_indent = indent
        if indent == job_indent and stripped.endswith(":") and not stripped.startswith("-"):
            jobs.append(stripped[:-1].strip().strip("'\""))

    if not jobs:
        raise RuntimeError("cannot locate any jobs in the workflow")

    # 2) ci-gate 的 needs 与 name
    def job_block(job: str) -> list[str]:
        out: list[str] = []
        inside = False
        base = None
        for raw in lines:
            if not raw.strip() or raw.lstrip().startswith("#"):
                continue
            stripped = raw.lstrip()
            indent = len(raw) - len(stripped)
            if not inside:
                if indent == 2 and stripped.strip() in (f"{job}:", f"'{job}':", f'"{job}":'):
                    inside = True
                    base = indent
                continue
            if indent <= base:
                break
            out.append(raw)
        return out

    gate_lines = job_block("ci-gate")
    if not gate_lines:
        raise RuntimeError("cannot locate the ci-gate job block")

    needs: list[str] = []
    gate_name: str | None = None
    collecting_needs = False
    for raw in gate_lines:
        stripped = raw.strip()
        if stripped.startswith("needs:"):
            rest = stripped[len("needs:"):].strip()
            if rest.startswith("["):
                needs = [x.strip().strip("'\"") for x in rest.strip("[]").split(",") if x.strip()]
                collecting_needs = False
            elif rest:
                needs = [rest.strip("'\"")]
                collecting_needs = False
            else:
                collecting_needs = True
            continue
        if collecting_needs:
            if stripped.startswith("- "):
                needs.append(stripped[2:].strip().strip("'\""))
                continue
            collecting_needs = False
        if stripped.startswith("name:") and gate_name is None:
            gate_name = stripped[len("name:"):].strip().strip("'\"")

    if not needs:
        raise RuntimeError("cannot parse ci-gate.needs from the workflow")

    # 3) on.pull_request 是否有 paths / paths-ignore
    #    `pull_request:` 之后到下一个同级或更浅缩进的键为止。
    pr_has_filter = False
    pr_found = False
    pr_indent = None
    collecting_pr = False
    for raw in lines:
        if not raw.strip() or raw.lstrip().startswith("#"):
            continue
        stripped = raw.lstrip()
        indent = len(raw) - len(stripped)
        if not collecting_pr:
            if stripped.strip() == "pull_request:":
                collecting_pr = True
                pr_found = True
                pr_indent = indent
                rest = stripped.split(":", 1)[1].strip()
                if rest.startswith("{"):
                    pr_has_filter = "paths" in rest
            continue
        if indent <= pr_indent:
            break
        if "paths" in stripped.split(":")[0]:
            pr_has_filter = True

    # 4) ci-gate 的 if 条件（必须含 always()，见 check() 的 W7）
    gate_if: str | None = None
    for raw in gate_lines:
        stripped = raw.strip()
        if stripped.startswith("if:"):
            gate_if = stripped[len("if:"):].strip()
            break
    if gate_if is None:
        # `if: >-` 折叠标量形态：取该键之后更深缩进的行拼起来
        for i, raw in enumerate(gate_lines):
            if raw.strip().startswith("if:"):
                rest = raw.strip()[len("if:"):].strip()
                if rest in ("|", ">", "|-", ">-", "|+", ">+"):
                    parts = [rest]
                    for follow in gate_lines[i + 1:]:
                        if follow.strip() and not follow.strip().startswith("#"):
                            parts.append(follow.strip())
                        elif parts:
                            break
                    gate_if = " ".join(parts)
                break

    return {
        "jobs": jobs,
        "gate_needs": needs,
        "gate_name": gate_name,
        "gate_if": gate_if,
        "pull_request_present": pr_found,
        "pull_request_has_path_filter": pr_has_filter,
    }


def _load_ruleset(path: Path) -> dict:
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except FileNotFoundError:
        raise RuntimeError(f"ruleset not found: {path}")
    except json.JSONDecodeError as exc:
        raise RuntimeError(f"ruleset is not valid JSON: {exc}")


def _gated_jobs_from_script(path: Path) -> tuple[str, ...]:
    """从 ci_gate.py 里取 GATED_JOBS，避免在检查器里再抄一份名单。

    用 importlib 直接执行模块取常量（不执行 main()）。先把模块注册进 sys.modules：
    dataclasses 在 Python 3.14 上处理 @dataclass 时需要 `sys.modules[cls.__module__]`
    存在，否则抛 AttributeError（NoneType has no __dict__）。
    """
    import importlib.util

    spec = importlib.util.spec_from_file_location("_ci_gate_probe", path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load: {path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    try:
        spec.loader.exec_module(module)
        jobs = getattr(module, "GATED_JOBS", None)
    finally:
        sys.modules.pop(spec.name, None)
    if not isinstance(jobs, tuple) or not jobs:
        raise RuntimeError(f"GATED_JOBS missing or empty in {path}")
    return jobs


def _required_check_contexts(ruleset: dict) -> list[str]:
    for rule in ruleset.get("rules") or []:
        if rule.get("type") != "required_status_checks":
            continue
        params = rule.get("parameters") or {}
        checks = params.get("required_status_checks") or []
        return [c.get("context", "") for c in checks if isinstance(c, dict)]
    return []


def evaluate(ci: dict, ruleset: dict, gated: tuple[str, ...]) -> list[str]:
    """纯函数：给定已解析的 ci.yml / ruleset / GATED_JOBS，返回 findings。

    **selftest 测的就是这个函数**（不是手工副本）：早期版本的 selftest 另写了一份
    `evaluate(parse_ci()` 复刻逻辑，于是 check() 被改坏（连"恒返回 []"这种）时全部守卫仍绿
    —— #596 复审 W-3 实测。把逻辑收在一个函数里，测试与生产跑同一份代码。
    """
    findings: list[str] = []

    jobs = ci["jobs"]
    if "ci-gate" not in jobs:
        return [f"{CI_YML}: no `ci-gate` job (the required check would never be reported)"]

    # W1: GATED_JOBS == ci-gate.needs
    needs = ci["gate_needs"]
    if not needs:
        findings.append(f"{CI_YML}: ci-gate.needs is missing or empty")
    elif set(needs) != set(gated):
        findings.append(
            f"ci-gate.needs {sorted(needs)} != GATED_JOBS in scripts/ci_gate.py {sorted(gated)} "
            "(one of them must be updated; a mismatch either reds every PR or silently skips a job)"
        )

    # W2: 每个 need 都真实存在
    for job in needs:
        if job not in jobs:
            findings.append(f"{CI_YML}: ci-gate.needs references unknown job {job!r}")

    # W3: ci-gate.name 非空
    gate_name = ci["gate_name"] or ""
    if not gate_name:
        findings.append(f"{CI_YML}: ci-gate has no `name:` (the check would be reported as 'ci-gate')")

    # W4/W5: ruleset 的 required context
    contexts = _required_check_contexts(ruleset)
    if not contexts:
        findings.append(
            f"{RULESET_JSON}: no required_status_checks rule "
            "(the whole point of #596: CI green must gate merges)"
        )
    elif gate_name and set(contexts) != {gate_name}:
        findings.append(
            f"{RULESET_JSON}: required contexts {contexts} != {{{gate_name!r}}} "
            f"(the context must equal {CI_YML}'s ci-gate name verbatim, "
            "otherwise the required check never satisfies and every PR hangs)"
        )

    # W6: pull_request 无 path filter
    if not ci["pull_request_present"]:
        findings.append(f"{CI_YML}: no `pull_request` trigger at all")
    elif ci["pull_request_has_path_filter"]:
        findings.append(
            f"{CI_YML}: pull_request has a path filter; a workflow skipped by path filters "
            "reports no check, so the required check stays pending and the PR can never merge (#596)"
        )

    # W7: ci-gate 必须带 always()
    #
    # 这是**最关键的 fail-open 入口**，也是唯一没有运行时兜底的一条：上游 job 失败时，
    # 默认的 needs 传播会把 ci-gate 也 skip；而 skipped 的 required check 被 GitHub
    # 算作通过 —— 正是 #596 要堵的漏洞原样复活。`ci_gate.py` 的判据是「实际 vs 预期」，
    # 但它自己根本没跑就无从判定，所以只能静态守卫。
    gate_if = (ci.get("gate_if") or "").strip()
    if "always()" not in gate_if:
        findings.append(
            f"{CI_YML}: ci-gate's `if:` does not contain always() "
            f"(got: {gate_if or '<missing>'!r}); without it an upstream failure skips ci-gate, "
            "and a skipped required check counts as passing (#596)"
        )

    # W8: 每个非门禁 job 都必须显式登记为「不参与门禁」
    #
    # needs ⊆ jobs 由 W2 保证，但反方向没人管：往 ci.yml 加一个验证 job 却忘了纳入
    # ci-gate.needs，它会**完全不进判定**（@toJSON(needs) 里没有它），且所有守卫全绿。
    # 这是 #596 复审 W-2 实测的第二个 fail-open 入口。允许清单必须显式写明是
    # 「有意不参与门禁」的 job，新增 job 时被迫做一次选择。
    non_gated = set(jobs) - set(needs) - {"ci-gate"}
    unexpected = sorted(non_gated - set(ALLOWED_NON_GATED_JOBS))
    if unexpected:
        findings.append(
            f"{CI_YML}: job(s) {unexpected} are neither in ci-gate.needs nor in "
            f"ALLOWED_NON_GATED_JOBS ({sorted(ALLOWED_NON_GATED_JOBS)}) — "
            "a validation job outside the gate is invisible to the required check (#596)"
        )

    return findings


def _meta_job_name_from_ci_log(text: str) -> str | None:
    """从 ci-log.sh 取聚合 job 名默认值（`META_JOB_NAME="${CI_LOG_META_JOB:-<name>}"`）。

    纯函数（文本进、值出），selftest 直接喂样本文本——与 `evaluate` 同一理由：测试与
    生产跑同一份解析逻辑，避免「自测另写一份」导致改坏后仍绿（#596 复审 W-3 教训）。
    """
    import re

    match = re.search(r'^META_JOB_NAME="\$\{CI_LOG_META_JOB:-(.+?)\}"', text, re.MULTILINE)
    return match.group(1) if match else None


def _parse_flow_list(rest: str) -> list[str]:
    """解析 flow style 列表（`paths-ignore: ["docs/**", "README.md"]`）。"""
    inner = rest[rest.find("[") + 1:rest.rfind("]")] if "]" in rest else rest[1:]
    return [item.strip().strip("'\"") for item in inner.split(",") if item.strip()]


def _parse_block_list(lines: list[str], start: int, key_indent: int) -> list[str]:
    """解析 key 之后的 block style 列表（`- "docs/**"`），到缩进回到 key 层为止。"""
    items: list[str] = []
    idx = start
    while idx < len(lines):
        raw = lines[idx]
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            idx += 1
            continue
        indent = len(raw) - len(raw.lstrip())
        if indent <= key_indent:
            break
        if not stripped.startswith("- "):
            break
        items.append(stripped[2:].strip().strip("'\""))
        idx += 1
    return items


def parse_on_path_lists(text: str) -> dict[str, list[str]]:
    """从 workflow 文本提取 `on.<event>.paths` / `paths-ignore` 清单（只用标准库）。

    返回以 `"<event>.<kind>"` 为键的 dict（存在才出现），例如 `push.paths-ignore` /
    `push.paths` / `pull_request.paths`。支持 block list、flow list 以及 docs.yml 的
    `paths: &docs_paths` / `paths: *docs_paths` anchor-alias 形态；解析不了的形态退回
    空清单，由 `evaluate_docs_only_paths` 判红（fail-closed），不静默放行。

    为什么仍用行扫描而不是 PyYAML：preflight 在 CI 的 `pip install conan` 之前运行，
    runner 没有 Python PyYAML（同 `parse_ci` 的注释）。
    """
    lines = text.splitlines()
    on_start = next(
        (i for i, raw in enumerate(lines) if raw.rstrip() == "on:" and not raw.startswith((" ", "\t"))),
        None,
    )
    if on_start is None:
        return {}

    triggers: dict[str, int] = {}
    block_end = len(lines)
    for idx in range(on_start + 1, len(lines)):
        raw = lines[idx]
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            continue
        indent = len(raw) - len(raw.lstrip())
        if indent == 0:
            block_end = idx
            break
        if indent == 2 and stripped.endswith(":"):
            triggers[stripped[:-1].strip().strip("'\"")] = idx

    result: dict[str, list[str]] = {}
    anchors: dict[str, list[str]] = {}
    aliases: list[tuple[str, str]] = []
    for event, start in triggers.items():
        for idx in range(start + 1, block_end):
            raw = lines[idx]
            stripped = raw.strip()
            if not stripped or stripped.startswith("#"):
                continue
            indent = len(raw) - len(raw.lstrip())
            if indent <= 2:
                break
            key_part, sep, rest = stripped.partition(":")
            key = key_part.strip()
            if not sep or key not in ("paths", "paths-ignore"):
                continue
            rest = rest.strip()
            full_key = f"{event}.{key}"
            if rest.startswith("&"):
                anchor = rest[1:].strip().split()[0] if rest[1:].strip() else ""
                items = _parse_block_list(lines, idx + 1, indent)
                if anchor:
                    anchors[anchor] = items
                result[full_key] = items
            elif rest.startswith("*"):
                aliases.append((full_key, rest[1:].strip()))
                result[full_key] = []
            elif rest.startswith("["):
                result[full_key] = _parse_flow_list(rest)
            elif rest == "":
                result[full_key] = _parse_block_list(lines, idx + 1, indent)
            else:
                result[full_key] = []
    for full_key, alias in aliases:
        result[full_key] = anchors.get(alias, [])
    return result


def root_tracked_markdown(root: Path) -> list[str]:
    """列出根目录下所有 tracked `*.md`（经 `git ls-files`，不含子目录）。"""
    try:
        out = subprocess.run(
            ["git", "-C", str(root), "ls-files", "-z", "--", "*.md"],
            capture_output=True,
        )
    except OSError as exc:
        raise RuntimeError(f"cannot run git ls-files under {root}: {exc}")
    if out.returncode != 0:
        raise RuntimeError(
            f"git ls-files failed under {root}: {out.stderr.decode('utf-8', 'replace').strip()}"
        )
    return sorted(p for p in out.stdout.decode("utf-8", "replace").split("\0") if p and "/" not in p)


def evaluate_docs_only_paths(
    root_markdown: list[str],
    ci_lists: dict[str, list[str]],
    docs_lists: dict[str, list[str]],
) -> list[str]:
    """纯函数：根目录 tracked `*.md` 必须被三份 docs-only 路径清单覆盖（#1186）。

    缺 `DESIGN.md` / `PRODUCT.md` 的后果不是少一个文档检查，而是纯文档 main push
    触发全量 CI（ci.yml push paths-ignore 漏项）或漏跑 Docs workflow（docs.yml paths
    漏项）。因此缺任一项即红，且三个清单逐份检查（docs.yml 的 pull_request 即使复用
    push 的 anchor 也独立核对一次结果）。
    """
    findings: list[str] = []
    checks = (
        ("ci.yml on.push.paths-ignore", ci_lists.get("push.paths-ignore")),
        ("docs.yml on.push.paths", docs_lists.get("push.paths")),
        ("docs.yml on.pull_request.paths", docs_lists.get("pull_request.paths")),
    )
    for label, patterns in checks:
        if patterns is None:
            findings.append(f"{label} is missing (cannot prove root tracked *.md are covered)")
            continue
        missing = sorted(md for md in root_markdown if md not in patterns)
        if missing:
            findings.append(
                f"{label} does not cover root tracked markdown {missing} "
                "(add them so docs-only changes skip full CI / trigger Docs workflow)"
            )
    return findings


def check(root: Path) -> list[str]:
    """IO 包装：读文件 → parse → evaluate。"""
    ci_text = _load_ci_text(root / CI_YML)
    ci = parse_ci(ci_text)
    ruleset = _load_ruleset(root / RULESET_JSON)
    gated = _gated_jobs_from_script(root / "scripts" / "ci_gate.py")
    findings = evaluate(ci, ruleset, gated)
    # W9：ci-log.sh 的聚合 job 名默认值必须与 ci-gate name 一致（第 4 处拷贝）。
    meta_name = _meta_job_name_from_ci_log(_load_ci_text(root / CI_LOG_SH))
    gate_name = ci["gate_name"] or ""
    if meta_name is None:
        findings.append(
            f"{CI_LOG_SH}: missing META_JOB_NAME default "
            "(the aggregate-job skip in ci-log would silently disable)"
        )
    elif gate_name and meta_name != gate_name:
        findings.append(
            f"{CI_LOG_SH}: META_JOB_NAME {meta_name!r} != {CI_YML} ci-gate name "
            f"{gate_name!r} (rename one without the other silently disables the "
            "aggregate-job skip in ci-log's job-log fallback)"
        )
    # W10：根目录 tracked *.md 必须被 ci.yml push paths-ignore 与 docs.yml paths 覆盖。
    docs_text = _load_ci_text(root / DOCS_YML)
    findings.extend(
        evaluate_docs_only_paths(
            root_tracked_markdown(root),
            parse_on_path_lists(ci_text),
            parse_on_path_lists(docs_text),
        )
    )
    return findings


# ---------------------------------------------------------------------------
# selftest：用**真实的 workflow 文本片段**驱动 parse_ci + evaluate 的各个分支。
#
# 为什么不注入假 dict：本检查器的风险恰恰在「解析真实 YAML 文本」，注入 dict 等于
# 跳过被测的那一段（#596 审查 W2 的教训：用被测实现的输出当期望 = 同义反复）。
# 下面每段 fixture 都是缩进真实的最小 workflow 文本。
# ---------------------------------------------------------------------------

_CI_TEMPLATE = """name: CI
on:
  push:
    branches: [main]
  pull_request:
{pr_body}
jobs:
  scope:
    runs-on: ubuntu-24.04
  windows:
    runs-on: windows-latest
  linux:
    runs-on: ubuntu-24.04
  ci-gate:
    name: {gate_name}
    needs: {needs}
    if: always()
    runs-on: ubuntu-24.04
"""


def _ci_text(*, needs: str = "[scope, windows, linux]", gate_name: str = "CI gate (required)", pr_body: str = "") -> str:
    return _CI_TEMPLATE.format(needs=needs, gate_name=gate_name, pr_body=pr_body)


def _ruleset(contexts: tuple[str, ...] = ("CI gate (required)",)) -> dict:
    return {
        "name": "main-protection",
        "rules": [
            {
                "type": "required_status_checks",
                "parameters": {
                    "required_status_checks": [{"context": c} for c in contexts],
                },
            },
        ],
    }


def _selftest() -> int:
    failures: list[str] = []
    count = 0

    def expect(name: str, cond: bool, detail: str = "") -> None:
        nonlocal count
        count += 1
        if not cond:
            failures.append(f"{name}{': ' + detail if detail else ''}")

    def findings_of(ci_text: str, ruleset: dict, gated: tuple[str, ...] = ("scope", "windows", "linux")) -> list[str]:
        """解析 fixture 文本后交给**生产函数** evaluate()，不另写一份复刻逻辑。"""
        return evaluate(parse_ci(ci_text), ruleset, gated)

    # 正例：完全一致 → 无 finding
    clean = findings_of(_ci_text(), _ruleset())
    expect("clean config has no findings", clean == [], str(clean))

    # W1: needs 与 GATED_JOBS 不一致
    expect(
        "W1: needs drift",
        any("GATED_JOBS in scripts/ci_gate.py" in f for f in findings_of(_ci_text(needs="[scope, linux]"), _ruleset())),
    )

    # W2: needs 引用了不存在的 job
    expect(
        "W2: unknown need",
        any("references unknown job" in f for f in findings_of(_ci_text(needs="[scope, windows, linux, ghost]"), _ruleset(), ("scope", "windows", "linux", "ghost"))),
    )

    # W3: ci-gate 无 name
    expect("W3: missing name", any("has no `name:`" in f for f in findings_of(_ci_text(gate_name=""), _ruleset(contexts=()))))

    # W4: context 与 name 不一致
    expect(
        "W4: context mismatch",
        any("required contexts" in f for f in findings_of(_ci_text(), _ruleset(contexts=("CI Gate (Required)",)))),
    )

    # W4b: ruleset 要求了不止一个 context
    expect(
        "W4b: multiple contexts is a mismatch",
        any("required contexts" in f for f in findings_of(_ci_text(), _ruleset(contexts=("CI gate (required)", "Linux (GCC Release)")))),
    )

    # W5: 没有 required_status_checks 规则（#596 之前的形态）
    expect("W5: no required rule", any("no required_status_checks rule" in f for f in findings_of(_ci_text(), {"rules": []})))

    # W6: pull_request 带 paths-ignore
    expect(
        "W6: paths-ignore on pull_request",
        any("pull_request has a path filter" in f for f in findings_of(_ci_text(pr_body='    paths-ignore: ["docs/**"]'), _ruleset())),
    )
    # W6b: paths（正向白名单）同样算 filter
    expect(
        "W6b: paths on pull_request",
        any("pull_request has a path filter" in f for f in findings_of(_ci_text(pr_body='    paths: ["src/**"]'), _ruleset())),
    )
    # W6c: pull_request 无子键（全触发）不算 filter
    expect("W6c: no filter is fine", findings_of(_ci_text(pr_body=""), _ruleset()) == [])

    # W6d: 完全没有 pull_request 触发
    no_pr = "name: CI\non:\n  push:\n    branches: [main]\njobs:\n  ci-gate:\n    name: X\n    needs: [scope]\n    if: always()\n"
    expect("W6d: no pull_request trigger", any("no `pull_request` trigger" in f for f in findings_of(no_pr, _ruleset(contexts=("X",)), ("scope",))))

    # W7: ci-gate 缺 always() —— 最关键且唯一无运行时兜底的 fail-open 入口
    no_always = "name: CI\non:\n  pull_request:\njobs:\n  scope:\n    x: 1\n  ci-gate:\n    name: G\n    needs: [scope]\n"
    expect(
        "W7: missing always()",
        any("always()" in f for f in findings_of(no_always, _ruleset(contexts=("G",)), ("scope",))),
        str(findings_of(no_always, _ruleset(contexts=("G",)), ("scope",))),
    )
    # W7 反向：有 always() 就不该报
    with_always = "name: CI\non:\n  pull_request:\njobs:\n  scope:\n    x: 1\n  ci-gate:\n    name: G\n    needs: [scope]\n    if: always()\n"
    expect(
        "W7: always() present is fine",
        not any("always()" in f for f in findings_of(with_always, _ruleset(contexts=("G",)), ("scope",))),
    )

    # W8: 存在既不在 needs、也不在白名单的 job
    extra_job = _ci_text() + "  new-verify:\n    runs-on: ubuntu-24.04\n"
    expect(
        "W8: ungated extra job",
        any("new-verify" in f for f in findings_of(extra_job, _ruleset())),
        str(findings_of(extra_job, _ruleset())),
    )
    # W8 反向：白名单里的 job 不算（_ci_text 不含 windows-cache-warm，故另造）
    allowed = _ci_text() + "  windows-cache-warm:\n    runs-on: windows-latest\n"
    expect(
        "W8: allowlisted job is fine",
        not any("windows-cache-warm" in f for f in findings_of(allowed, _ruleset())),
        str(findings_of(allowed, _ruleset())),
    )

    # parse_ci 的解析面：flow style / block style needs 都要认得
    parsed_flow = parse_ci(_ci_text(needs="[scope, windows, linux]"))
    expect("parse: flow-style needs", parsed_flow["gate_needs"] == ["scope", "windows", "linux"], str(parsed_flow["gate_needs"]))

    parsed_block = parse_ci(
        "name: CI\non:\n  pull_request:\njobs:\n  a:\n    x: 1\n  ci-gate:\n    name: G\n    needs:\n      - a\n    if: always()\n"
    )
    expect("parse: block-style needs", parsed_block["gate_needs"] == ["a"], str(parsed_block["gate_needs"]))

    expect("parse: gate name", parse_ci(_ci_text(gate_name="My Gate"))["gate_name"] == "My Gate")
    expect("parse: gate if", parse_ci(_ci_text())["gate_if"] == "always()", str(parse_ci(_ci_text())["gate_if"]))

    # parse_ci 对「找不到 jobs」必须炸（不能静默返回空）
    try:
        parse_ci("name: X\non:\n  push:\n")
        expect("parse: raises on no jobs", False, "no RuntimeError")
    except RuntimeError:
        expect("parse: raises on no jobs", True)

    # W9 的解析函数：ci-log.sh 只允许一种默认值形态；改名/删默认值都要能被解析出差异。
    expect(
        "W9: parse meta job name",
        _meta_job_name_from_ci_log(
            'MAX_BYTES=1\nMETA_JOB_NAME="${CI_LOG_META_JOB:-CI gate (required)}"\n'
        )
        == "CI gate (required)",
    )
    expect("W9: missing meta job name", _meta_job_name_from_ci_log("MAX_BYTES=1\n") is None)
    expect(
        "W9: parse a renamed meta job",
        _meta_job_name_from_ci_log('META_JOB_NAME="${CI_LOG_META_JOB:-My Gate}"\n')
        == "My Gate",
    )

    # W10：根目录 tracked *.md 必须被 ci.yml push paths-ignore 与 docs.yml paths 覆盖。
    # fixture 走真实 workflow 文本 + 生产解析/评估函数（不另写复刻逻辑）。
    root_md = ["AGENTS.md", "DESIGN.md", "PRODUCT.md"]

    def _block_items(items: list[str], indent: str = "      ") -> str:
        return "\n".join(f'{indent}- "{item}"' for item in items)

    def ci_paths_text(paths_ignore: list[str]) -> str:
        return (
            "name: CI\non:\n  push:\n    branches: [main]\n    paths-ignore:\n"
            + _block_items(paths_ignore)
            + "\n  pull_request:\njobs:\n  a:\n    runs-on: ubuntu-24.04\n"
        )

    def docs_paths_text(push: list[str], pr: list[str] | None = None) -> str:
        pr_body = "    paths: *docs_paths\n" if pr is None else "    paths:\n" + _block_items(pr) + "\n"
        return (
            "name: Docs\non:\n  push:\n    branches: [main]\n    paths: &docs_paths\n"
            + _block_items(push)
            + "\n  pull_request:\n"
            + pr_body
        )

    clean_ci = parse_on_path_lists(ci_paths_text(["AGENTS.md", "DESIGN.md", "PRODUCT.md"]))
    clean_docs = parse_on_path_lists(docs_paths_text(["docs/**", "AGENTS.md", "DESIGN.md", "PRODUCT.md"]))
    expect(
        "W10: parse ci push paths-ignore",
        clean_ci.get("push.paths-ignore") == ["AGENTS.md", "DESIGN.md", "PRODUCT.md"],
        str(clean_ci),
    )
    expect(
        "W10: parse docs push paths + pull_request alias",
        clean_docs.get("push.paths") == ["docs/**", "AGENTS.md", "DESIGN.md", "PRODUCT.md"]
        and clean_docs.get("pull_request.paths") == ["docs/**", "AGENTS.md", "DESIGN.md", "PRODUCT.md"],
        str(clean_docs),
    )
    expect(
        "W10: clean coverage has no findings",
        evaluate_docs_only_paths(root_md, clean_ci, clean_docs) == [],
        str(evaluate_docs_only_paths(root_md, clean_ci, clean_docs)),
    )

    ci_missing_design = parse_on_path_lists(ci_paths_text(["AGENTS.md", "PRODUCT.md"]))
    w10_ci_missing = evaluate_docs_only_paths(root_md, ci_missing_design, clean_docs)
    expect(
        "W10: missing DESIGN.md in ci push paths-ignore is red",
        any("DESIGN.md" in f and "ci.yml on.push.paths-ignore" in f for f in w10_ci_missing),
        str(w10_ci_missing),
    )

    docs_missing_product = parse_on_path_lists(
        docs_paths_text(["AGENTS.md", "DESIGN.md"], pr=["AGENTS.md", "DESIGN.md", "PRODUCT.md"])
    )
    w10_docs_missing = evaluate_docs_only_paths(root_md, clean_ci, docs_missing_product)
    expect(
        "W10: missing PRODUCT.md in docs push paths is red",
        any("PRODUCT.md" in f and "docs.yml on.push.paths" in f for f in w10_docs_missing),
        str(w10_docs_missing),
    )

    docs_pr_missing_design = parse_on_path_lists(
        docs_paths_text(["AGENTS.md", "DESIGN.md", "PRODUCT.md"], pr=["AGENTS.md", "PRODUCT.md"])
    )
    w10_pr_missing = evaluate_docs_only_paths(root_md, clean_ci, docs_pr_missing_design)
    expect(
        "W10: missing DESIGN.md in docs pull_request paths is red",
        any("DESIGN.md" in f and "docs.yml on.pull_request.paths" in f for f in w10_pr_missing),
        str(w10_pr_missing),
    )

    docs_bad_alias = parse_on_path_lists(
        docs_paths_text(["AGENTS.md", "DESIGN.md", "PRODUCT.md"]).replace("*docs_paths", "*unknown_anchor")
    )
    expect(
        "W10: unresolvable alias fails closed",
        any("on.pull_request.paths" in f for f in evaluate_docs_only_paths(root_md, clean_ci, docs_bad_alias)),
        str(docs_bad_alias),
    )
    expect(
        "W10: missing paths key is red",
        evaluate_docs_only_paths(root_md, {}, clean_docs) != [],
    )
    flow_lists = parse_on_path_lists('name: CI\non:\n  push:\n    paths-ignore: ["docs/**", "DESIGN.md"]\n')
    expect(
        "W10: flow-style paths-ignore",
        flow_lists.get("push.paths-ignore") == ["docs/**", "DESIGN.md"],
        str(flow_lists),
    )

    if failures:
        print("check_ci_gate_wiring selftest FAILED:", file=sys.stderr)
        for f in failures:
            print(f"  - {f}", file=sys.stderr)
        return 1
    print(f"check_ci_gate_wiring selftest: OK ({count} assertions)")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="assert the three copies of the ci-gate definition agree (#596)",
        epilog="exit codes: 0=consistent, 1=inconsistent, 2=environment error",
    )
    parser.add_argument("--selftest", action="store_true", help="run the built-in selftest (no real files)")
    parser.add_argument("--root", help="repository root (default: the script's parent repo)")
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
        print("ci-gate wiring: FAILED", file=sys.stderr)
        for f in findings:
            print(f"  - {f}", file=sys.stderr)
        return 1
    print(
        "ci-gate wiring: OK (script matrix == workflow needs == ruleset required context; "
        "PR trigger unfiltered; docs-only path lists cover all root tracked *.md)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
