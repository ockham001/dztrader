#!/usr/bin/env python3
"""ci_shard_matrix.py — 把 shards.json 转成 GitHub Actions 的 matrix（#608）

## 为什么需要

Linux PR 的 `Build` 占 job 的 74%（实测 run 47220375877：852s / 1152s）。分片把
「编译 + 链接」摊到多台免费 runner 上，是唯一能压这条路径的手段。

**扩 ccache 不是替代方案，已实测否决**：C++ 工作集结构性大于任何合理缓存上限
（本地 ccache 5.0/5.0 GiB 仍 99.88% 满、3510 次 cleanup；CI 1200M 也 100.5% 满、
196 次 cleanup）。任何有限 max-size 都会被 LRU 淘汰，命中率上不去。

## 为什么单独一个脚本，而不是在 yaml 里内联 python

matrix 错了 = **分片覆盖洞**（某片没跑 = 那些测试永远不跑而 CI 全绿），这是本仓
反复踩过的失效形态（#597 的 Windows 分片同理）。内联在 `run:` 里的 python 无法
单测，只能靠「跑一次 CI 看看」。抽成脚本后：

  - 三条分支（PR-full / PR-fast / 非 PR）各有断言；
  - 错误输入（shards.json 缺失、某片 targets 为空）必须显式失败，不能静默产出
    一个空 matrix（空 matrix 会让 job 直接不跑，等于全量验证消失）。

## 输出规则

| 事件 / mode | matrix | 语义 |
|---|---|---|
| 非 PR（main push / run_perf dispatch） | 1 项 `all` | 全量构建 + 全量测试；**唯一 ccache 写入方** |
| PR + full（或 `ci-full` 标签） | 4 项（来自 shards.json） | 各片只构建/测试自己目录；ccache 只读 |
| PR + fast | 1 项 `preflight-only` | 不 build/test/frontend，只跑 preflight（#289 快路径） |

**为什么非 PR 不分片**：分片后每片都要写一份 ccache，4 片 × 周轮换 2 份 = 8 份，
直接撑爆 10 GiB 配额。main push 不阻塞 PR，让它保持全量单 job 同时充当唯一写入方。

## 用法

    python3 scripts/ci_shard_matrix.py --shards build/linux/x86_64/Release/shards.json \\
        --event pull_request --mode full
    python3 scripts/ci_shard_matrix.py --selftest

退出码：0=成功, 2=用法/环境错误（找不到 shards.json / 结构不合法）。
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

def _entry(
    name: str,
    *,
    dirs: str = "",
    targets: str = "",
    build_all: bool,
    run_preflight: bool = True,
    run_tests: bool = True,
    run_frontend: bool = False,
) -> dict:
    return {
        "name": name,
        "dirs": dirs,
        "targets": targets,
        "build_all": build_all,
        "run_preflight": run_preflight,
        "run_tests": run_tests,
        "run_frontend": run_frontend,
    }


def build_matrix(
    shards: dict,
    *,
    event: str,
    mode: str | None,
    ci_full: bool = False,
) -> dict:
    """纯函数：给定分片定义与事件上下文，返回 GitHub matrix。"""
    # ---- 非 PR：单个全量片（唯一 ccache 写入方）----
    if event != "pull_request":
        return {"include": [_entry("all", build_all=True, run_frontend=True)]}

    if mode not in ("fast", "full"):
        raise ValueError(
            f"pull_request requires mode fast|full, got {mode!r} "
            "(the scope job always emits one; empty means the classifier did not run)"
        )

    # ---- PR + fast：不构建，只跑 preflight（#289 快路径）----
    if mode != "full" and not ci_full:
        return {
            "include": [
                _entry(
                    "preflight-only",
                    build_all=False,
                    run_preflight=True,
                    run_tests=False,
                    run_frontend=False,
                )
            ]
        }

    # ---- PR + full：按 shards.json 分片 ----
    raw = shards.get("shards")
    if not isinstance(raw, list) or not raw:
        raise ValueError("shards.json has no non-empty 'shards' array (run configure first)")

    include: list[dict] = []
    for s in raw:
        name = s.get("name")
        dirs = s.get("dirs")
        targets = s.get("targets")
        if not isinstance(name, str) or not name.strip():
            raise ValueError(f"shard entry has no non-empty name: {s!r}")
        if not isinstance(dirs, list) or not dirs:
            raise ValueError(f"shard {name!r} has no dirs")
        if not isinstance(targets, list) or not targets:
            # 空 targets 的片会「构建 0 个目标、跑 0 个测试」而 CI 全绿 ——
            # 正是分片要防的覆盖洞，必须显式失败。
            raise ValueError(
                f"shard {name!r} has no targets in shards.json — did dz_add_test() run? "
                "an empty shard would build nothing and still report success"
            )
        # 前端只在承载 webui 的片跑，其余片跳过（否则 4 片各跑一遍 npm ~59s × 4）。
        # 判据用 dirs 而非片名：片名是显示用的，改名不该改变行为。
        carries_webui = any(d == "apps/webui" or d.startswith("apps/webui/") for d in dirs)
        include.append(
            _entry(
                name,
                dirs=",".join(dirs),
                targets=" ".join(targets),
                build_all=False,
                run_preflight=False,
                run_frontend=carries_webui,
            )
        )

    # preflight 只在一个片跑：它是全仓静态检查（docs links / log format / commit
    # prefix 等），与分片目录无关，4 片各跑一遍纯粹是 4×24s 的浪费。
    # 挑**第一个**片跑（确定性：matrix 顺序来自 shards.json，稳定）。
    include[0]["run_preflight"] = True
    for e in include[1:]:
        e["run_preflight"] = False

    # 必须恰好有一个片跑前端：0 个 = 前端五件套永不执行；>1 个 = 重复执行。
    n_frontend = sum(1 for e in include if e["run_frontend"])
    if n_frontend != 1:
        raise ValueError(
            f"exactly one shard must carry apps/webui (the frontend suite), got {n_frontend}. "
            "shards.json should place apps/webui in its own shard"
        )
    return {"include": include}


def load_shards(path: Path) -> dict:
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except FileNotFoundError:
        raise RuntimeError(
            f"shards.json not found: {path} (configure must run before this step)"
        )
    except json.JSONDecodeError as exc:
        raise RuntimeError(f"shards.json is not valid JSON: {exc}")


# ---------------------------------------------------------------------------
# selftest：不读真实文件，用最小 fixture 驱动三条分支 + 错误路径。
# ---------------------------------------------------------------------------

_SHARDS_OK = {
    "test_source_dirs": ["apps/webui", "apps/ctp", "libs/core"],
    "shards": [
        {"name": "webui", "dirs": ["apps/webui"], "targets": ["dzweb_obj", "dzweb_frontend"]},
        {"name": "ctp-master", "dirs": ["apps/ctp"], "targets": ["dzmd_ctp"]},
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

    def raises(fn) -> bool:
        try:
            fn()
        except ValueError:
            return True
        except Exception:
            return False
        return False

    # --- 非 PR：单全量片 ---
    m = build_matrix(_SHARDS_OK, event="push", mode=None)
    expect("push => exactly 1 entry", len(m["include"]) == 1, str(len(m["include"])))
    e = m["include"][0]
    expect("push => name 'all'", e["name"] == "all")
    expect("push => build_all true", e["build_all"] is True)
    expect("push => run_tests true", e["run_tests"] is True)
    expect("push => run_frontend true", e["run_frontend"] is True)
    expect("push => no dirs/targets", e["dirs"] == "" and e["targets"] == "")

    m = build_matrix(_SHARDS_OK, event="workflow_dispatch", mode=None)
    expect("dispatch => 1 full entry", len(m["include"]) == 1 and m["include"][0]["build_all"])

    # --- PR + fast：只 preflight ---
    m = build_matrix(_SHARDS_OK, event="pull_request", mode="fast")
    e = m["include"][0]
    expect("fast => 1 entry", len(m["include"]) == 1)
    expect("fast => no build", e["build_all"] is False)
    expect("fast => no tests", e["run_tests"] is False)
    expect("fast => no frontend", e["run_frontend"] is False)
    expect("fast => preflight runs", e["run_preflight"] is True)

    # ci-full 标签在 fast 下强制全量（#289 逃生口）
    m = build_matrix(_SHARDS_OK, event="pull_request", mode="fast", ci_full=True)
    expect("fast + ci-full => sharded", len(m["include"]) == 2, str(len(m["include"])))

    # --- PR + full：分片 ---
    m = build_matrix(_SHARDS_OK, event="pull_request", mode="full")
    expect("full => 2 entries from fixture", len(m["include"]) == 2)
    names = [e["name"] for e in m["include"]]
    expect("full => shard names preserved", names == ["webui", "ctp-master"], str(names))
    webui = next(e for e in m["include"] if e["name"] == "webui")
    ctp = next(e for e in m["include"] if e["name"] == "ctp-master")
    expect("webui shard runs frontend", webui["run_frontend"] is True)
    expect("ctp shard skips frontend", ctp["run_frontend"] is False)
    expect("shards do not build_all", webui["build_all"] is False and ctp["build_all"] is False)
    # preflight 只跑一次：4 片各跑一遍 = 4×24s 纯浪费，且与分片目录无关。
    expect(
        "exactly one shard runs preflight",
        sum(1 for e in m["include"] if e["run_preflight"]) == 1,
        str([e["name"] for e in m["include"] if e["run_preflight"]]),
    )
    expect("dirs joined with comma", webui["dirs"] == "apps/webui", webui["dirs"])
    expect("targets joined with space", webui["targets"] == "dzweb_obj dzweb_frontend")

    # --- fast 不需要 shards.json（CLI 层已由 main 的特判保证；这里钉住 build_matrix）---
    # build_matrix 本身对 fast 不读 shards，传空 dict 必须仍然产出 preflight-only。
    expect(
        "fast works with empty shards dict (no shards.json needed)",
        build_matrix({}, event="pull_request", mode="fast")["include"][0]["name"] == "preflight-only",
    )

    # --- 错误路径必须显式失败 ---
    expect(
        "PR without mode raises",
        raises(lambda: build_matrix(_SHARDS_OK, event="pull_request", mode=None)),
    )
    expect(
        "empty shards raises",
        raises(lambda: build_matrix({"shards": []}, event="pull_request", mode="full")),
    )
    expect(
        "shard with empty targets raises (coverage hole)",
        raises(
            lambda: build_matrix(
                {"shards": [{"name": "a", "dirs": ["apps/webui"], "targets": []}]},
                event="pull_request",
                mode="full",
            )
        ),
    )
    expect(
        "shard without dirs raises",
        raises(
            lambda: build_matrix(
                {"shards": [{"name": "a", "dirs": [], "targets": ["t"]}]},
                event="pull_request",
                mode="full",
            )
        ),
    )
    expect(
        "no shard carrying webui raises (frontend would never run)",
        raises(
            lambda: build_matrix(
                {"shards": [{"name": "x", "dirs": ["libs/core"], "targets": ["t"]}]},
                event="pull_request",
                mode="full",
            )
        ),
    )
    expect(
        "two shards carrying webui raises (frontend would run twice)",
        raises(
            lambda: build_matrix(
                {
                    "shards": [
                        {"name": "a", "dirs": ["apps/webui"], "targets": ["t"]},
                        {"name": "b", "dirs": ["apps/webui/x"], "targets": ["t"]},
                    ]
                },
                event="pull_request",
                mode="full",
            )
        ),
    )

    if failures:
        print("ci_shard_matrix selftest: FAILED", file=sys.stderr)
        for f in failures:
            print(f"  - {f}", file=sys.stderr)
        return 1
    print(f"ci_shard_matrix selftest: OK ({count} assertions)")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="turn shards.json into a GitHub Actions matrix (#608)",
        epilog="exit codes: 0=ok, 2=usage/environment error",
    )
    parser.add_argument("--shards", help="path to shards.json (required unless --selftest)")
    parser.add_argument("--event", help="github.event_name")
    parser.add_argument("--mode", help="scope job's mode (fast|full), PR only")
    parser.add_argument("--ci-full", default="false", help="true when the PR has the ci-full label")
    parser.add_argument("--selftest", action="store_true", help="run the built-in selftest")
    args = parser.parse_args(argv)

    if args.selftest:
        return _selftest()

    if not args.shards or not args.event:
        print("error: --shards and --event are required", file=sys.stderr)
        return 2

    ci_full = str(args.ci_full).strip().lower() == "true"
    try:
        # PR + fast（无 ci-full）时 matrix 是固定的 `preflight-only`，**不需要**
        # shards.json。必须先判这一支再 load：否则 fast PR 上 configure 被跳过、
        # shards.json 不存在，会 exit 2 把 linux-plan 打红（#608 审查实测：
        # `--shards /nonexistent --mode fast` 曾返回 exit 2）。
        if args.event == "pull_request" and args.mode == "fast" and not ci_full:
            matrix = build_matrix({}, event=args.event, mode=args.mode, ci_full=False)
        else:
            matrix = build_matrix(
                load_shards(Path(args.shards)),
                event=args.event,
                mode=args.mode,
                ci_full=ci_full,
            )
    except (RuntimeError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    print(json.dumps(matrix, separators=(",", ":")))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
