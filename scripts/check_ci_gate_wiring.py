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

## 用法

    python3 scripts/check_ci_gate_wiring.py            # 扫真实树
    python3 scripts/check_ci_gate_wiring.py --selftest  # 内置自测（不读真实文件）

退出码：0=一致, 1=有不一致, 2=环境错误（缺文件 / YAML 解析失败）。
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
CI_YML = ".github/workflows/ci.yml"
RULESET_JSON = ".github/rulesets/main-protection.json"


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

    return {
        "jobs": jobs,
        "gate_needs": needs,
        "gate_name": gate_name,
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


def check(root: Path) -> list[str]:
    """返回 findings（人可读）；空列表 = 全部一致。"""
    findings: list[str] = []

    ci = parse_ci(_load_ci_text(root / CI_YML))
    ruleset = _load_ruleset(root / RULESET_JSON)
    gated = _gated_jobs_from_script(root / "scripts" / "ci_gate.py")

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

    return findings


# ---------------------------------------------------------------------------
# selftest：用**真实的 workflow 文本片段**驱动 parse_ci + check 的各个分支。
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


def _findings(ci_text: str, ruleset: dict, gated: tuple[str, ...] = ("scope", "windows", "linux")) -> list[str]:
    """复刻 check() 的纯逻辑（不做文件 IO），便于注入不同 fixture。"""
    ci = parse_ci(ci_text)
    out: list[str] = []

    if "ci-gate" not in ci["jobs"]:
        return ["no ci-gate"]
    needs = ci["gate_needs"]
    if not needs:
        out.append("needs missing")
    elif set(needs) != set(gated):
        out.append("needs mismatch")
    for job in needs:
        if job not in ci["jobs"]:
            out.append("unknown need")
    gate_name = ci["gate_name"] or ""
    if not gate_name:
        out.append("no name")
    contexts = _required_check_contexts(ruleset)
    if not contexts:
        out.append("no required rule")
    elif gate_name and set(contexts) != {gate_name}:
        out.append("context mismatch")
    if not ci["pull_request_present"]:
        out.append("no pull_request")
    elif ci["pull_request_has_path_filter"]:
        out.append("path filter")
    return out


def _selftest() -> int:
    failures: list[str] = []
    count = 0

    def expect(name: str, cond: bool, detail: str = "") -> None:
        nonlocal count
        count += 1
        if not cond:
            failures.append(f"{name}{': ' + detail if detail else ''}")

    # 正例：完全一致 → 无 finding
    clean = _findings(_ci_text(), _ruleset())
    expect("clean config has no findings", clean == [], str(clean))

    # W1: needs 与 GATED_JOBS 不一致
    expect(
        "W1: needs drift",
        "needs mismatch" in _findings(_ci_text(needs="[scope, linux]"), _ruleset()),
    )

    # W2: needs 引用了不存在的 job
    expect(
        "W2: unknown need",
        "unknown need" in _findings(_ci_text(needs="[scope, windows, linux, ghost]"), _ruleset(), ("scope", "windows", "linux", "ghost")),
    )

    # W3: ci-gate 无 name
    expect("W3: missing name", "no name" in _findings(_ci_text(gate_name=""), _ruleset(contexts=())))

    # W4: context 与 name 不一致
    expect(
        "W4: context mismatch",
        "context mismatch" in _findings(_ci_text(), _ruleset(contexts=("CI Gate (Required)",))),
    )

    # W4b: ruleset 要求了不止一个 context
    expect(
        "W4b: multiple contexts is a mismatch",
        "context mismatch" in _findings(_ci_text(), _ruleset(contexts=("CI gate (required)", "Linux (GCC Release)"))),
    )

    # W5: 没有 required_status_checks 规则（#596 之前的形态）
    expect("W5: no required rule", "no required rule" in _findings(_ci_text(), {"rules": []}))

    # W6: pull_request 带 paths-ignore
    expect(
        "W6: paths-ignore on pull_request",
        "path filter" in _findings(_ci_text(pr_body="    paths-ignore: [\"docs/**\"]"), _ruleset()),
    )
    # W6b: paths（正向白名单）同样算 filter
    expect(
        "W6b: paths on pull_request",
        "path filter" in _findings(_ci_text(pr_body="    paths: [\"src/**\"]"), _ruleset()),
    )
    # W6c: pull_request 无子键（全触发）不算 filter
    expect("W6c: no filter is fine", _findings(_ci_text(pr_body=""), _ruleset()) == [])

    # W6d: 完全没有 pull_request 触发
    no_pr = "name: CI\non:\n  push:\n    branches: [main]\njobs:\n  ci-gate:\n    name: X\n    needs: [scope]\n"
    expect("W6d: no pull_request trigger", "no pull_request" in _findings(no_pr, _ruleset(contexts=("X",)), ("scope",)))

    # parse_ci 的解析面：flow style needs / block style needs 都要认得
    parsed_flow = parse_ci(_ci_text(needs="[scope, windows, linux]"))
    expect("parse: flow-style needs", parsed_flow["gate_needs"] == ["scope", "windows", "linux"], str(parsed_flow["gate_needs"]))

    parsed_block = parse_ci(
        "name: CI\non:\n  pull_request:\njobs:\n  a:\n    x: 1\n  ci-gate:\n    name: G\n    needs:\n      - a\n    if: always()\n"
    )
    expect("parse: block-style needs", parsed_block["gate_needs"] == ["a"], str(parsed_block["gate_needs"]))

    expect("parse: gate name", parse_ci(_ci_text(gate_name="My Gate"))["gate_name"] == "My Gate")

    # parse_ci 对「找不到 jobs」必须炸（不能静默返回空）
    try:
        parse_ci("name: X\non:\n  push:\n")
        expect("parse: raises on no jobs", False, "no RuntimeError")
    except RuntimeError:
        expect("parse: raises on no jobs", True)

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
    print("ci-gate wiring: OK (script matrix == workflow needs == ruleset required context; PR trigger unfiltered)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
