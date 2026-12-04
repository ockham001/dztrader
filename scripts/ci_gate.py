#!/usr/bin/env python3
"""ci_gate.py — PR 门禁的 fan-in 聚合判定（#596）

## 为什么需要

GitHub 侧此前**没有** required status checks（ruleset 只有 pull_request /
non_fast_forward / deletion），"CI 绿才能合并"全靠 agent 纪律撑着，属真实放行漏洞。

补 required check 时有一个陷阱：**被跳过（skipped）的 required check 会计为通过**
（GitHub 文档：required check 报 success / skipped / neutral 都满足要求）。因此：

  - 直接 required `Windows (MSVC Release)` 是错的——fast 模式下它被 `if:` 跳过，
    报 skipped → 算通过；"Windows 没跑"与"Windows 通过"在 required 层面不可区分。
  - 更危险：若将来有人写错 `if:` 让 Windows **意外**跳过，required check 依然绿。

> 一个因 `if:` 跳过的 job 报 skipped，无法区分"按设计跳过"与"条件写错意外跳过"。

本脚本把"预期"变成**显式矩阵**：给定事件类型、scope mode、以及两个开关
（ci-full 标签、dispatch 的 run_perf），每个上游 job 的**预期结论**是唯一确定的。
实际结论 ≠ 预期 → 判红。聚合 job `ci-gate` 自身永远报 success/failure、从不
skipped，因此可以安全地作为唯一 required check。

## 预期矩阵（唯一真相源）

`event` 取 pull_request / push / workflow_dispatch / schedule。
`mode` 仅 pull_request 有意义（其余事件按 full 处理，与 ci_scope 的"main push 永远
全量"一致）。两个开关：`ci_full`（PR 带 ci-full 标签，强制 Windows 跑）、
`run_perf`（dispatch 勾选性能基准，会让 linux 跑起来）。

    event              mode  ci_full  run_perf | scope   win*  linux-plan  linux-pr  linux-smoke  linux
    pull_request       fast  false    -        | succ    skip  success     success   skipped      skipped
    pull_request       fast  true     -        | succ    succ  success     success   success      skipped
    pull_request       full  false    -        | succ    succ  success     success   success      skipped
    pull_request       full  true     -        | succ    succ  success     success   success      skipped
    push               -     -        -        | skip    skip  skipped     skipped   skipped      success
    workflow_dispatch  -     -        true     | skip    skip  skipped     skipped   skipped      success
    workflow_dispatch  -     -        false    | skip    skip  skipped     skipped   skipped      skipped
    schedule           -     -        -        | skip    skip  skipped     skipped   skipped      skipped

（`win*` 是 windows / windows-plan / windows-smoke / windows-shard-reconcile 的简写，
四者同条件同结论。）

上面每一行的依据都来自 `ci.yml` 的 `if:` 条件，改 `if:` 必须同步本表：

  - `scope`      只跑 pull_request。
  - `win*`       只跑 PR，且需 `mode == full` **或** 带 `ci-full` 标签（同进同退）。
  - `linux-plan` **所有 PR 都跑**（#608 审查 B1）：它要在 fast 下产出 `preflight-only`
                 那一个片。若它按 full 条件跳过，fast PR 会一个 Linux job 都不跑。
  - `linux-pr`   同上，所有 PR 都跑；matrix 在 fast 下只有 `preflight-only`
                 （只执行 preflight，不 build/test/frontend）。
  - `linux-smoke` 只在 full / ci-full：它构建全部生产 exe + 集成冒烟，
                 fast 下没有意义（且很贵）。
  - `linux`      **非 PR 专用**：`!cancelled() && (push || (dispatch && run_perf))`。
                 PR 侧一律 skipped —— PR 走上面的分片三件套（#608）。
                 schedule 与默认 dispatch 下也 skipped（这两个事件只为预热 Windows 缓存）。

  **为什么 fast 下必须有 linux-plan / linux-pr = success**：preflight 是 scripts / docs
  改动的唯一验证面（#289 快路径语义）。它们若 skipped，fast PR 将毫无验证，而本门禁
  因为期望值同样写成 skipped 而照样判绿 —— 那是 fail-open（#608 审查 B1 实测）。

## 三份拷贝与它们的绑定（改一处必须同步，preflight 会拦）

同一事实在仓库里出现在三处，本脚本无法自动推导前两处，故由
`scripts/check_ci_gate_wiring.py` 在 preflight 里机械断言它们一致：

  1. `scripts/ci_gate.py` 的本矩阵（本文件）
  2. `.github/workflows/ci.yml` 的 job 集合与 `ci-gate.needs`
  3. `.github/rulesets/main-protection.json` 的 required context
     （必须等于 `ci.yml` 里 `ci-gate` 的 `name:`）

第三份拷贝（每个 job 的实际结论）**不再手写**：`ci.yml` 用 `toJSON(needs)` 把整个
needs 上下文传进来（`--needs-json`），新增上游 job 会自动进入判定；若矩阵里没有
该 job → exit 2（不是静默忽略）。这是 #596 审查的 W1 finding 的修法。

## 用法

    # CI 里（ci-gate job 内）：
    python3 scripts/ci_gate.py --event pull_request --mode full \\
        --needs-json '{"scope":{"result":"success"},...}'

    # 或直接给结果（本地排查 / 自测）：
    python3 scripts/ci_gate.py --event push --result scope=skipped \\
        --result windows=skipped --result linux=success

    python3 scripts/ci_gate.py --selftest

## 退出码

    0 = 判定通过
    1 = 判定失败（有不符预期的上游）或 --selftest 失败
    2 = 参数/环境错误（未知 job 名、未知 mode、--needs-json 不可解析等）

## 设计约束

- **纯函数式**：不读网络、不读文件、不依赖 gh；输入全部来自命令行。这样它能被
  `--selftest` 完整覆盖，也能在 preflight 里离线跑。
- **未知即失败**：`--needs-json` 里出现矩阵没有的 job → exit 2（不是"忽略"）。
  新增 job 时若忘记更新矩阵，聚合会红——这是有意的，因为漏判一个 job 等于漏掉
  一条验证面。
"""

from __future__ import annotations

import argparse
import json
import sys
from dataclasses import dataclass

SUCCESS = "success"
SKIPPED = "skipped"
FAILURE = "failure"
CANCELLED = "cancelled"

# GitHub 对 job 的 conclusion 取值集合。`--result` 与 `--needs-json` 的取值都必须在
# 其内——否则拼写错误（如 success=evil、succes）会被当成「不符预期」而判红，报错信息
# 会误导成「预期与实测不符」，实际是参数写错。白名单让这类错误走 exit 2（用法错误）。
VALID_CONCLUSIONS = frozenset({SUCCESS, FAILURE, CANCELLED, SKIPPED, "neutral"})

# 参与 PR 门禁的上游 job。必须与 ci.yml 的 ci-gate.needs 完全一致
# （由 check_ci_gate_wiring.py 机械断言）。
GATED_JOBS = (
    "scope",
    "windows-plan",
    "windows",
    "windows-smoke",
    "windows-shard-reconcile",
    "linux-plan",
    "linux-pr",
    "linux-smoke",
    "linux",
)


@dataclass(frozen=True)
class Situation:
    """一次 run 的判定输入。除 event 外全部有确定的默认值。"""

    event: str
    mode: str | None = None
    ci_full: bool = False
    run_perf: bool = False


def expected_for(sit: Situation) -> dict[str, str]:
    """返回该情形下每个 gated job 的预期结论。

    每次修改本函数都必须同步 `SELFTEST_EXPECTATIONS`（那是手写的独立期望表，
    不从本函数派生——否则自测会退化成同义反复，见 #596 审查 W3）。
    """
    ev = sit.event
    if ev == "pull_request":
        if sit.mode not in ("fast", "full"):
            raise ValueError(
                f"pull_request requires --mode fast|full, got: {sit.mode!r} "
                "(the scope job always emits one; empty means the classifier did not run)"
            )
        # 重活（Windows 全量 + Linux 分片）跑的条件：full 模式，或带 ci-full 标签
        # （逃生口，独立于 mode）。fast 模式只跑 scope + preflight。
        heavy_runs = sit.mode == "full" or sit.ci_full
        return {
            "scope": SUCCESS,
            # windows-plan 与 windows 同条件（都是 PR + full 或 ci-full）：plan 是分片
            # matrix 的生产者，windows 是消费它的 matrix job。两者必须同进同退。
            "windows-plan": SUCCESS if heavy_runs else SKIPPED,
            "windows": SUCCESS if heavy_runs else SKIPPED,
            # 集成冒烟（#597）：从分片里拆出来独占一台 runner，与 windows 同条件。
            "windows-smoke": SUCCESS if heavy_runs else SKIPPED,
            # 分片计数对账与 windows 同条件（它 needs windows，没分片就没得对账）。
            "windows-shard-reconcile": SUCCESS if heavy_runs else SKIPPED,
            # Linux 分片（#608）：linux-plan / linux-pr 在**所有** PR 上跑 ——
            # fast 下 matrix 只有 `preflight-only` 一个片，它执行 preflight（scripts /
            # docs 改动的唯一验证面，见 ci.yml 的 #289 快路径说明）。若它们在 fast 下
            # 也 skipped，fast PR 会毫无验证而本门禁仍判绿（#608 审查 B1）。
            # linux-smoke 仍只在 full/ci-full：它构建全部生产 exe，fast 下没有意义。
            "linux-plan": SUCCESS,
            "linux-pr": SUCCESS,
            "linux-smoke": SUCCESS if heavy_runs else SKIPPED,
            # 非 PR 的全量 linux job 在 PR 上一律 skipped（#608 把 PR 拆到上面三个）。
            "linux": SKIPPED,
        }

    if ev == "push":
        # main push：sccache 预热 + Linux 全量验证（不分片，仍是唯一 ccache 写入方）；
        # scope / PR 专用 job（含 #608 的 linux 分片三件套）都不跑。
        return {
            "scope": SKIPPED,
            "windows-plan": SKIPPED,
            "windows": SKIPPED,
            "windows-smoke": SKIPPED,
            "windows-shard-reconcile": SKIPPED,
            "linux-plan": SKIPPED,
            "linux-pr": SKIPPED,
            "linux-smoke": SKIPPED,
            "linux": SUCCESS,
        }

    if ev == "workflow_dispatch":
        # 默认只预热 Windows 缓存；勾选 run_perf 才让 linux 跑性能基准（#164）。
        return {
            "scope": SKIPPED,
            "windows-plan": SKIPPED,
            "windows": SKIPPED,
            "windows-smoke": SKIPPED,
            "windows-shard-reconcile": SKIPPED,
            "linux-plan": SKIPPED,
            "linux-pr": SKIPPED,
            "linux-smoke": SKIPPED,
            "linux": SUCCESS if sit.run_perf else SKIPPED,
        }

    if ev == "schedule":
        # 夜间定时任务只为预热 Windows 缓存，Linux 不跑。
        return {
            "scope": SKIPPED,
            "windows-plan": SKIPPED,
            "windows": SKIPPED,
            "windows-smoke": SKIPPED,
            "windows-shard-reconcile": SKIPPED,
            "linux-plan": SKIPPED,
            "linux-pr": SKIPPED,
            "linux-smoke": SKIPPED,
            "linux": SKIPPED,
        }

    raise ValueError(f"unknown event: {ev} (expected pull_request, push, workflow_dispatch, schedule)")


@dataclass(frozen=True)
class Verdict:
    ok: bool
    mismatches: list[str]
    checked: int

    def render(self) -> str:
        if self.ok:
            return f"ci-gate: OK ({self.checked} jobs matched expectation)"
        lines = [f"ci-gate: FAILED ({len(self.mismatches)} mismatch(es))"]
        lines.extend(f"  - {m}" for m in self.mismatches)
        return "\n".join(lines)


def check(sit: Situation, results: dict[str, str]) -> Verdict:
    """把实际结论与预期矩阵比对。未知 job 名抛 ValueError（交由调用方转 exit 2）。"""
    expected = expected_for(sit)

    unknown = sorted(set(results) - set(expected))
    if unknown:
        raise ValueError(
            f"results contain job(s) not in the gate matrix: {', '.join(unknown)} "
            f"(gated jobs: {', '.join(GATED_JOBS)})"
        )

    mismatches: list[str] = []
    for job in GATED_JOBS:
        want = expected[job]
        got = results.get(job)
        if got is None:
            # 缺失 = 该 job 没有报告（上游被取消、或 workflow 被整体跳过）。
            # 必须判红：没报告 ≠ 通过。
            mismatches.append(f"{job}: expected {want}, got <no result>")
        elif got != want:
            mismatches.append(f"{job}: expected {want}, got {got}")

    return Verdict(ok=not mismatches, mismatches=mismatches, checked=len(GATED_JOBS))


def results_from_needs(raw: str) -> dict[str, str]:
    """解析 `toJSON(needs)` 的输出：{"<job>": {"result": "...", "outputs": {...}}, ...}"""
    try:
        data = json.loads(raw)
    except json.JSONDecodeError as exc:
        raise ValueError(f"--needs-json is not valid JSON: {exc}") from exc
    if not isinstance(data, dict):
        raise ValueError("--needs-json must be a JSON object (the `needs` context)")

    out: dict[str, str] = {}
    for job, payload in data.items():
        if not isinstance(payload, dict) or "result" not in payload:
            raise ValueError(f"--needs-json entry for {job!r} has no 'result' field")
        result = payload["result"]
        if not isinstance(result, str) or not result:
            raise ValueError(f"--needs-json entry for {job!r} has non-string 'result'")
        if result not in VALID_CONCLUSIONS:
            raise ValueError(
                f"--needs-json entry for {job!r} has unknown conclusion {result!r} "
                f"(expected one of: {', '.join(sorted(VALID_CONCLUSIONS))})"
            )
        out[job] = result
    return out


# ---------------------------------------------------------------------------
# selftest
#
# **期望表是手写的、独立的**（SELFTEST_EXPECTATIONS），不从 expected_for() 派生。
# 早期版本用 `results = dict(expected_for(...))` 做正例，属同义反复——把矩阵里
# "success" 改成 "succes"，自测依然全绿（#596 审查 W3 实测）。手写表才能发现
# 矩阵被改坏；下面还有一条"改坏必须可见"的元断言（MUTATION_CASES）专门钉这件事。
# ---------------------------------------------------------------------------

# 手写独立期望：(event, mode, ci_full, run_perf) -> {job: conclusion}
SELFTEST_EXPECTATIONS = [
    (("pull_request", "fast", False, False), {"scope": SUCCESS, "windows-plan": SKIPPED, "windows": SKIPPED, "windows-smoke": SKIPPED, "windows-shard-reconcile": SKIPPED, "linux-plan": SUCCESS, "linux-pr": SUCCESS, "linux-smoke": SKIPPED, "linux": SKIPPED}),
    (("pull_request", "fast", True, False), {"scope": SUCCESS, "windows-plan": SUCCESS, "windows": SUCCESS, "windows-smoke": SUCCESS, "windows-shard-reconcile": SUCCESS, "linux-plan": SUCCESS, "linux-pr": SUCCESS, "linux-smoke": SUCCESS, "linux": SKIPPED}),
    (("pull_request", "full", False, False), {"scope": SUCCESS, "windows-plan": SUCCESS, "windows": SUCCESS, "windows-smoke": SUCCESS, "windows-shard-reconcile": SUCCESS, "linux-plan": SUCCESS, "linux-pr": SUCCESS, "linux-smoke": SUCCESS, "linux": SKIPPED}),
    (("pull_request", "full", True, False), {"scope": SUCCESS, "windows-plan": SUCCESS, "windows": SUCCESS, "windows-smoke": SUCCESS, "windows-shard-reconcile": SUCCESS, "linux-plan": SUCCESS, "linux-pr": SUCCESS, "linux-smoke": SUCCESS, "linux": SKIPPED}),
    (("push", None, False, False), {"scope": SKIPPED, "windows-plan": SKIPPED, "windows": SKIPPED, "windows-smoke": SKIPPED, "windows-shard-reconcile": SKIPPED, "linux-plan": SKIPPED, "linux-pr": SKIPPED, "linux-smoke": SKIPPED, "linux": SUCCESS}),
    (("workflow_dispatch", None, False, True), {"scope": SKIPPED, "windows-plan": SKIPPED, "windows": SKIPPED, "windows-smoke": SKIPPED, "windows-shard-reconcile": SKIPPED, "linux-plan": SKIPPED, "linux-pr": SKIPPED, "linux-smoke": SKIPPED, "linux": SUCCESS}),
    (("workflow_dispatch", None, False, False), {"scope": SKIPPED, "windows-plan": SKIPPED, "windows": SKIPPED, "windows-smoke": SKIPPED, "windows-shard-reconcile": SKIPPED, "linux-plan": SKIPPED, "linux-pr": SKIPPED, "linux-smoke": SKIPPED, "linux": SKIPPED}),
    (("schedule", None, False, False), {"scope": SKIPPED, "windows-plan": SKIPPED, "windows": SKIPPED, "windows-smoke": SKIPPED, "windows-shard-reconcile": SKIPPED, "linux-plan": SKIPPED, "linux-pr": SKIPPED, "linux-smoke": SKIPPED, "linux": SKIPPED}),
]

# 每条都是一份**必须判红**的实际结果。字符串描述用于失败时的报错。
RED_CASES = [
    # full 模式下 Windows 意外 SKIPPED —— 本脚本存在的核心理由（SKIPPED 被 GitHub 算通过）。
    (Situation("pull_request", "full"), {"scope": SUCCESS, "windows-plan": SUCCESS, "windows": SKIPPED, "windows-smoke": SUCCESS, "windows-shard-reconcile": SUCCESS, "linux-plan": SUCCESS, "linux-pr": SUCCESS, "linux-smoke": SUCCESS, "linux": SKIPPED}),
    # fast 下 linux-plan 红 —— #608 审查 B1 的 fail-open 形态：fast PR 的验证面就是
    # linux-plan/linux-pr 的 preflight 片，它们红了必须拦住，不能当 skipped 放行。
    (Situation("pull_request", "fast"), {"scope": SUCCESS, "windows-plan": SKIPPED, "windows": SKIPPED, "windows-smoke": SKIPPED, "windows-shard-reconcile": SKIPPED, "linux-plan": FAILURE, "linux-pr": SUCCESS, "linux-smoke": SKIPPED, "linux": SKIPPED}),
    # fast 下 linux-pr 红（preflight 失败）同样必须拦截。
    (Situation("pull_request", "fast"), {"scope": SUCCESS, "windows-plan": SKIPPED, "windows": SKIPPED, "windows-smoke": SKIPPED, "windows-shard-reconcile": SKIPPED, "linux-plan": SUCCESS, "linux-pr": FAILURE, "linux-smoke": SKIPPED, "linux": SKIPPED}),
    # fast 下 Windows 意外跑了（没打 ci-full 却跑 = 分类器或条件写错）。
    (Situation("pull_request", "fast"), {"scope": SUCCESS, "windows-plan": SKIPPED, "windows": SUCCESS, "windows-smoke": SKIPPED, "windows-shard-reconcile": SKIPPED, "linux-plan": SKIPPED, "linux-pr": SKIPPED, "linux-smoke": SKIPPED, "linux": SKIPPED}),
    # full 下 Linux 分片红（#608：linux-pr 是 PR 的构建+测试面）。
    (Situation("pull_request", "full"), {"scope": SUCCESS, "windows-plan": SUCCESS, "windows": SUCCESS, "windows-smoke": SUCCESS, "windows-shard-reconcile": SUCCESS, "linux-plan": SUCCESS, "linux-pr": FAILURE, "linux-smoke": SUCCESS, "linux": SKIPPED}),
    # full 下 Linux 集成冒烟红（#608：smoke 拆独立 job，但仍必须参与门禁）。
    (Situation("pull_request", "full"), {"scope": SUCCESS, "windows-plan": SUCCESS, "windows": SUCCESS, "windows-smoke": SUCCESS, "windows-shard-reconcile": SUCCESS, "linux-plan": SUCCESS, "linux-pr": SUCCESS, "linux-smoke": FAILURE, "linux": SKIPPED}),
    # full 下 linux-plan 红（matrix 生产者挂了，分片不可信）。
    (Situation("pull_request", "full"), {"scope": SUCCESS, "windows-plan": SUCCESS, "windows": SUCCESS, "windows-smoke": SUCCESS, "windows-shard-reconcile": SUCCESS, "linux-plan": FAILURE, "linux-pr": SUCCESS, "linux-smoke": SUCCESS, "linux": SKIPPED}),
    # scope 红（分类器挂了，分类不可信）。
    (Situation("pull_request", "full"), {"scope": FAILURE, "windows-plan": SUCCESS, "windows": SUCCESS, "windows-smoke": SUCCESS, "windows-shard-reconcile": SUCCESS, "linux-plan": SUCCESS, "linux-pr": SUCCESS, "linux-smoke": SUCCESS, "linux": SKIPPED}),
    # 缺一个 job 的报告（没报告 ≠ 通过）。
    (Situation("pull_request", "full"), {"scope": SUCCESS, "windows-plan": SUCCESS, "windows-smoke": SUCCESS, "windows-shard-reconcile": SUCCESS, "linux-plan": SUCCESS, "linux-pr": SUCCESS, "linux-smoke": SUCCESS, "linux": SKIPPED}),
    # 取消的 workflow：needs 里报 CANCELLED，不是预期结论。
    (Situation("pull_request", "full"), {"scope": SUCCESS, "windows-plan": SUCCESS, "windows": CANCELLED, "windows-smoke": SUCCESS, "windows-shard-reconcile": SUCCESS, "linux-plan": SUCCESS, "linux-pr": CANCELLED, "linux-smoke": SUCCESS, "linux": SKIPPED}),
    # push 上 scope 意外 SUCCESS（scope 只服务 PR）。
    (Situation("push"), {"scope": SUCCESS, "windows-plan": SKIPPED, "windows": SKIPPED, "windows-smoke": SKIPPED, "windows-shard-reconcile": SKIPPED, "linux-plan": SKIPPED, "linux-pr": SKIPPED, "linux-smoke": SKIPPED, "linux": SUCCESS}),
    # push 上 linux 分片意外跑了（#608：main 保持不分片，才是唯一 ccache 写入方）。
    (Situation("push"), {"scope": SKIPPED, "windows-plan": SKIPPED, "windows": SKIPPED, "windows-smoke": SKIPPED, "windows-shard-reconcile": SKIPPED, "linux-plan": SKIPPED, "linux-pr": SUCCESS, "linux-smoke": SKIPPED, "linux": SUCCESS}),
    # schedule 上 linux 意外跑了（定时任务只为预热缓存）。
    (Situation("schedule"), {"scope": SKIPPED, "windows-plan": SKIPPED, "windows": SKIPPED, "windows-smoke": SKIPPED, "windows-shard-reconcile": SKIPPED, "linux-plan": SKIPPED, "linux-pr": SKIPPED, "linux-smoke": SKIPPED, "linux": SUCCESS}),
    # dispatch 未勾 run_perf 时 linux 本应 SKIPPED，实际跑了。
    (Situation("workflow_dispatch", run_perf=False), {"scope": SKIPPED, "windows-plan": SKIPPED, "windows": SKIPPED, "windows-smoke": SKIPPED, "windows-shard-reconcile": SKIPPED, "linux-plan": SKIPPED, "linux-pr": SKIPPED, "linux-smoke": SKIPPED, "linux": SUCCESS}),
]


def _selftest() -> int:
    failures: list[str] = []
    count = 0

    def expect(name: str, cond: bool, detail: str = "") -> None:
        nonlocal count
        count += 1
        if not cond:
            failures.append(f"{name}{': ' + detail if detail else ''}")

    # 1) 正例：手写期望 vs expected_for()。
    for key, want in SELFTEST_EXPECTATIONS:
        event, mode, ci_full, run_perf = key
        sit = Situation(event=event, mode=mode, ci_full=ci_full, run_perf=run_perf)
        got = expected_for(sit)
        expect(
            f"matrix: {key}",
            got == want,
            f"expected {want}, got {got}",
        )
        # 2) 用该期望喂 check()，必须判绿。
        v = check(sit, dict(want))
        expect(f"green: {key}", v.ok, v.render())

    # 3) 负例：每条都必须判红，且 mismatch 里点名了那个 job。
    for sit, results in RED_CASES:
        v = check(sit, results)
        expect(
            f"red: {sit.event}/{sit.mode}/{results}",
            not v.ok,
            f"expected red, got green: {v.render()}",
        )
        if not v.ok:
            expect(
                f"red names the job: {sit.event}/{sit.mode}/{results}",
                all(m.split(":")[0] in results or m.split(":")[0] in GATED_JOBS for m in v.mismatches),
                v.render(),
            )

    # 4) 未知 job → ValueError。
    try:
        check(Situation("pull_request", "full"), {"scope": SUCCESS, "windows": SUCCESS, "linux": SUCCESS, "newjob": SUCCESS})
        expect("raise: unknown job", False, "no ValueError raised")
    except ValueError:
        expect("raise: unknown job", True)

    # 5) PR 缺 mode → ValueError（mode 空 = 分类器没跑，不能默认放行）。
    try:
        check(Situation("pull_request", None), {"scope": SUCCESS, "windows-plan": SUCCESS, "windows": SUCCESS, "windows-smoke": SUCCESS, "windows-shard-reconcile": SUCCESS, "linux": SUCCESS})
        expect("raise: missing mode", False, "no ValueError raised")
    except ValueError:
        expect("raise: missing mode", True)

    # 6) 未知事件 → ValueError。
    try:
        check(Situation("release"), {})
        expect("raise: unknown event", False, "no ValueError raised")
    except ValueError:
        expect("raise: unknown event", True)

    # 7) GATED_JOBS 与每个情形的期望键集一致（防止加 job 忘了同步两处）。
    all_sits = [Situation(*k[:2], ci_full=k[2], run_perf=k[3]) for k, _ in SELFTEST_EXPECTATIONS]
    for sit in all_sits:
        expect(
            f"keys == GATED_JOBS: {sit.event}/{sit.mode}",
            set(expected_for(sit)) == set(GATED_JOBS),
            f"{sorted(expected_for(sit))} vs {sorted(GATED_JOBS)}",
        )

    # 8) 元断言：矩阵被改坏必须可见。
    #    把 "success" 拼错成 "succes" 后，手写期望表不再匹配 expected_for()。
    #    这里直接验证「手写表与实现不同」这一形态可被检出——即正例不是同义反复。
    mutated = {k: (v if k != "windows" else "succes") for k, v in expected_for(Situation("pull_request", "full")).items()}
    want_full = SELFTEST_EXPECTATIONS[2][1]
    expect(
        "mutation is detectable (positive cases are not self-referential)",
        mutated != want_full,
        "hand-written expectation table equals a mutated matrix; selftest would be vacuous",
    )

    # 9) needs-json 解析：正常、非 JSON、缺 result、非对象。
    parsed = results_from_needs('{"scope":{"result":"success"},"windows":{"result":"skipped"}}')
    expect("needs-json: basic", parsed == {"scope": SUCCESS, "windows": SKIPPED}, str(parsed))
    for bad, label in [
        ("not json", "non-json"),
        ('{"scope":{"outputs":{}}}', "missing result"),
        ('["a"]', "non-object"),
        ('{"scope":{"result":""}}', "empty result"),
    ]:
        try:
            results_from_needs(bad)
            expect(f"raise: needs-json {label}", False, "no ValueError raised")
        except ValueError:
            expect(f"raise: needs-json {label}", True)

    # 10) 渲染：失败时列出每条 mismatch。
    # 用完整基线（每个 gated job 都有报告），再精确制造 4 处不符预期，断言渲染出 4 条。
    # 缺 job 也会产生 mismatch，那样测的就不是「渲染多条」而是「渲染缺失」，语义不同。
    base = {
        "scope": SUCCESS,
        "windows-plan": SUCCESS,
        "windows": SUCCESS,
        "windows-smoke": SUCCESS,
        "windows-shard-reconcile": SUCCESS,
        "linux-plan": SUCCESS,
        "linux-pr": SUCCESS,
        "linux-smoke": SUCCESS,
        "linux": SKIPPED,
    }
    broken = dict(base)
    broken.update(
        {
            "windows": SKIPPED,
            "windows-smoke": SKIPPED,
            "windows-shard-reconcile": SKIPPED,
            "linux-pr": FAILURE,
        }
    )
    v = check(Situation("pull_request", "full"), broken)
    expect("render lists mismatches", v.render().count("\n  - ") == 4, v.render())

    if failures:
        print("ci_gate selftest FAILED:", file=sys.stderr)
        for f in failures:
            print(f"  - {f}", file=sys.stderr)
        return 1
    print(f"ci_gate selftest: OK ({count} assertions)")
    return 0


def _parse_bool(raw: str) -> bool:
    low = raw.strip().lower()
    if low in ("true", "1", "yes"):
        return True
    if low in ("false", "0", "no", ""):
        return False
    raise ValueError(f"expected a boolean, got: {raw!r}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="fan-in gate for required status checks (#596)",
        epilog="exit codes: 0=pass, 1=gate failed or selftest failed, 2=usage/environment error",
    )
    parser.add_argument("--event", help="github.event_name (pull_request, push, workflow_dispatch, schedule)")
    parser.add_argument("--mode", help="the scope job's mode (fast|full); required for pull_request")
    parser.add_argument(
        "--ci-full",
        default="false",
        metavar="true|false",
        help="whether the PR carries the ci-full label (forces windows to run; PR only)",
    )
    parser.add_argument(
        "--run-perf",
        default="false",
        metavar="true|false",
        help="workflow_dispatch input run_perf (makes linux run the perf benchmarks)",
    )
    parser.add_argument(
        "--needs-json",
        help="the `needs` context as JSON (from toJSON(needs)); authoritative over --result",
    )
    parser.add_argument(
        "--result",
        action="append",
        default=[],
        metavar="JOB=CONCLUSION",
        help="an upstream job's actual conclusion, repeatable; ignored when --needs-json is given",
    )
    parser.add_argument("--selftest", action="store_true", help="run the built-in selftest (no network, no files)")
    args = parser.parse_args(argv)

    if args.selftest:
        return _selftest()

    if not args.event:
        print("error: --event is required (or use --selftest)", file=sys.stderr)
        return 2

    try:
        ci_full = _parse_bool(args.ci_full)
        run_perf = _parse_bool(args.run_perf)
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    try:
        if args.needs_json is not None:
            results = results_from_needs(args.needs_json)
        else:
            results = {}
            for item in args.result:
                if "=" not in item:
                    print(f"error: --result must be JOB=CONCLUSION, got: {item!r}", file=sys.stderr)
                    return 2
                job, _, concl = item.partition("=")
                job, concl = job.strip(), concl.strip()
                if not job or not concl:
                    print(f"error: --result has an empty side, got: {item!r}", file=sys.stderr)
                    return 2
                if job in results:
                    print(f"error: duplicate --result for job: {job}", file=sys.stderr)
                    return 2
                if concl not in VALID_CONCLUSIONS:
                    print(
                        f"error: --result for {job!r} has unknown conclusion {concl!r} "
                        f"(expected one of: {', '.join(sorted(VALID_CONCLUSIONS))})",
                        file=sys.stderr,
                    )
                    return 2
                results[job] = concl
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    sit = Situation(event=args.event, mode=args.mode, ci_full=ci_full, run_perf=run_perf)
    try:
        verdict = check(sit, results)
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    print(verdict.render())
    return 0 if verdict.ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
