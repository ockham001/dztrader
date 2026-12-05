#!/usr/bin/env python3
"""check_ci_shards.py — CI 分片的覆盖洞守卫（#597）

## 为什么需要

Windows job 按模块并行分片（#597）把墙钟从 ~19min 压到 ~9min。但分片引入一个比慢
更严重的风险：**漏掉一个目录 = 那些测试永不运行，而 CI 依然是绿的**。

`cmake/DzShards.cmake` 已在 configure 期做了第一道校验（覆盖完整性 + 分片根互斥）。
本脚本是第二道，补 configure 期做不到的三件事：

  1. **消费端一致性**：`ci.yml` 的 matrix 是否真的从 `shards.json` 读，而不是手抄
     目录名。手抄必然漂移（#289/#596 的教训）。
  2. **shards.json 的存在性与结构**：configure 是否真的产出、字段是否完整。
  3. **分片根互斥的独立复核**：configure 期已经查过，但那是在 CMake 里；这里是
     同一事实的第二视角，防止 CMake 那段逻辑被改坏后无人发现。

## 检查项

  S1  `shards.json` 存在、是合法 JSON、含 `shards` 数组且非空
  S2  每片有非空 `name` 与 `dirs`；片名不重复
  S3  目录不重复（一个目录只属于一片）
  S4  分片根之间无父子关系 —— 否则 ctest 的 `subdirs()` transclude 会让子树跑两遍
  S5  `ci.yml` 的 windows job 用 `fromJSON(...shards...)` 消费，而不是手抄目录名
  S6  `ci.yml` 里没有出现具体的分片目录名字面量（防止「顺手加一行」绕过 matrix）
  S9  `ci.yml` 的 windows job 里 `Record shard test count` 步骤必须排在
      `C++ Tests (shard)` **之前**（`ctest -N` 会重写该 build 目录的
      `Testing/Temporary/LastTest.log`；跑在测试之后就把它覆盖成只剩 Start/End 的
      空壳，`Upload test log on failure` 传上去的失败证据因此消失，#633 C1）

S7/S8 在实现里分别是 `check_coverage`（覆盖率交叉验证）与
`check_shard_dirs_have_tests`（每片目录必须真有测试）；编号只增不改，新检查从 S9 起，
不复用已占用的编号。

## 用法

    python3 scripts/check_ci_shards.py                 # 扫真实树
    python3 scripts/check_ci_shards.py --selftest      # 内置自测（不读真实文件）
    python3 scripts/check_ci_shards.py --shards <path> # 指定 shards.json（默认构建树）

退出码：0=通过, 1=有 finding, 2=环境错误（文件缺失 / 无法解析）。
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
CI_YML = ".github/workflows/ci.yml"

# 构建树的可能位置（Linux 本地 / CI 上 windows job 的路径不同，但本脚本在 Linux preflight 跑）
DEFAULT_SHARDS_CANDIDATES = (
    "build/linux/x86_64/Release/shards.json",
    "build/linux/x86_64/Debug/shards.json",
)

# ci.yml 里「消费 shards.json」的标记。matrix 必须从它派生，不能手抄目录。
MATRIX_MARKER = "shards.json"

# 分片目录名在 ci.yml 里出现的形态（用于 S6：不该出现）。只匹配明显的路径字面量。
DIR_LITERAL_RE = re.compile(r"""["'](?:apps|libs|strategies)/[a-z0-9_]+(?:/[a-z0-9_]+)*["']""")

# S9：步骤序守卫（#633 C1）。两个步骤名是 ci.yml 里的字面量，改名必须同步这里——
# 名字找不到时 S9 报 finding 而不是静默通过。
WINDOWS_JOB = "windows"
STEP_RECORD_COUNT = "Record shard test count"
STEP_RUN_TESTS = "C++ Tests (shard)"


def _job_step_names(ci_text: str, job: str) -> list[str]:
    """取出某个 job 的 steps 里各 step 的 `name:` 值（按出现顺序）。

    只用标准库按缩进扫描，不引入 PyYAML（理由见 check_ci_gate_wiring.py 的
    parse_ci：preflight 跑在 `pip install conan` 之前，ubuntu runner 只有 libyaml-dev）。
    局限（有意接受）：只认 `- name: <plain>` 这一种写法；flow style / 引号包裹的
    step 名会取不到——取不到时 S9 报 finding，不猜。
    """
    lines = ci_text.splitlines()
    names: list[str] = []
    job_indent = None
    inside = False
    for raw in lines:
        if not raw.strip() or raw.lstrip().startswith("#"):
            continue
        stripped = raw.lstrip()
        indent = len(raw) - len(stripped)
        if not inside:
            if indent == 2 and stripped.strip() in (f"{job}:", f"'{job}':", f'"{job}":'):
                inside = True
                job_indent = indent
            continue
        # job 块结束：缩进回到 job 定义同级或更浅
        if indent <= job_indent:
            break
        if stripped.startswith("- name:"):
            names.append(stripped.split("- name:", 1)[1].strip().strip("'\""))
    return names


def load_shards(path: Path) -> dict:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except FileNotFoundError:
        raise RuntimeError(f"shards.json not found: {path} (run setup/configure first)")
    except json.JSONDecodeError as exc:
        raise RuntimeError(f"shards.json is not valid JSON: {exc}")

    shards = data.get("shards")
    if not isinstance(shards, list) or not shards:
        raise RuntimeError("shards.json has no non-empty 'shards' array")
    if not isinstance(data.get("test_source_dirs"), list):
        raise RuntimeError(
            "shards.json has no 'test_source_dirs' array — regenerate it via configure "
            "(it is what lets this checker detect a directory dropped from every shard)"
        )
    return data


def is_subdir_of(child: str, parent: str) -> bool:
    """`child` 是否是 `parent` 的子目录（用 / 边界，避免 libs/a 误配 libs/ab）。"""
    return child != parent and child.startswith(parent.rstrip("/") + "/")


def check_shards(shards: list[dict]) -> list[str]:
    """纯函数：结构 + 互斥校验。返回 findings。"""
    findings: list[str] = []

    # S2: 结构
    names: list[str] = []
    for i, s in enumerate(shards):
        if not isinstance(s, dict):
            findings.append(f"shard[{i}] is not an object")
            continue
        name = s.get("name")
        dirs = s.get("dirs")
        if not isinstance(name, str) or not name.strip():
            findings.append(f"shard[{i}] has no non-empty 'name'")
            continue
        if not isinstance(dirs, list) or not dirs:
            findings.append(f"shard '{name}' has no non-empty 'dirs'")
            continue
        if name in names:
            findings.append(f"duplicate shard name: '{name}'")
        names.append(name)

    # S3: 目录不重复
    seen: dict[str, str] = {}
    for s in shards:
        if not isinstance(s, dict):
            continue
        name = s.get("name", "?")
        for d in s.get("dirs") or []:
            if d in seen:
                findings.append(
                    f"directory '{d}' appears in more than one shard "
                    f"('{seen[d]}' and '{name}') — it would run twice"
                )
            else:
                seen[d] = name

    # S4: 分片根之间无父子关系
    roots = list(seen)
    for a in roots:
        for b in roots:
            if is_subdir_of(b, a):
                findings.append(
                    f"'{b}' (shard '{seen[b]}') is a subdirectory of '{a}' (shard '{seen[a]}'); "
                    "ctest transcludes subdirectories, so the tests under the child would run twice — "
                    "list only the parent"
                )

    return findings


def check_coverage(data: dict) -> list[str]:
    """S7：每个登记过测试的目录都必须被某个分片根**覆盖**（前缀语义）。

    这是本脚本最重要的一条，也是 configure 期校验的独立复核：`shards.json` 同时
    带着 `test_source_dirs`（CMake 在 dz_add_test 时累积的全集）与 `shards`，
    两者对照就能发现「某个目录被从所有分片里删掉」——那种情况 CI 会一直绿，而
    那些测试永远不跑。

    覆盖用**前缀**判定而非精确相等：ctest 的 CTestTestfile.cmake 会 subdirs()
    transclude 子目录（实测 ctest --test-dir libs/strategy_api 已含 src/db 的 140 个），
    所以把父目录列进分片就等于覆盖了整棵子树。
    """
    findings: list[str] = []
    roots = [d for s in data["shards"] if isinstance(s, dict) for d in (s.get("dirs") or [])]

    for d in data["test_source_dirs"]:
        covered = any(d == r or is_subdir_of(d, r) for r in roots)
        if not covered:
            findings.append(
                f"directory '{d}' registers test targets but is covered by no shard root — "
                "those tests would NEVER run in CI while it stays green"
            )
    return findings


def check_shard_dirs_have_tests(data: dict, build_root: Path) -> list[str]:
    """S8：每个分片目录在构建树里必须存在，且**至少有一个 ctest 用例**。

    #608 实测发现：ctest 对「目录存在但没有测试」返回 **exit 8**
    （`No tests were found!!!`），而分片测试是逐目录跑、任一目录非零即整片红。
    也就是说一个空目录能让整个分片永久红，而原因（该目录只是暂时没测试）与
    表现（测试失败）完全不同，排查成本很高。

    #597 在 Windows 侧踩过同一个坑：`libs/trading` 有目录但没有测试，被列入分片后
    `libs-rest` 片永久红，最后只能把它从定义里移除。本条把那个教训变成机械检查。

    只在构建树存在时检查（preflight 在 CI 里跑在 configure 之前，此时没有构建树，
    由调用方用 --allow-missing 跳过）。

    ⚠ **只能在「全量构建树」里跑**（#608 实测两轮打红）：S8 要对**每一个**分片目录
    枚举用例，而分片 job 只构建自己那一片 —— 其余目录的 `<target>_tests.cmake` 不存在
    （那是 POST_BUILD 产物），`ctest -N` 返回 0，S8 会把别的片全报成漏洞
    （run 47247997564：webui 片报出 sysmon-api/ctp-master/libs-rest 共 10 条）。
    正确位置是非 PR 的 `linux` job（全量构建）；PR 分片路径**不要**调本脚本。
    """
    findings: list[str] = []
    for s in data["shards"]:
        if not isinstance(s, dict):
            continue
        name = s.get("name", "?")
        for d in s.get("dirs") or []:
            ctestfile = build_root / d / "CTestTestfile.cmake"
            if not ctestfile.is_file():
                findings.append(
                    f"shard '{name}' lists '{d}' but {ctestfile} does not exist — "
                    "did configure run? ctest --test-dir on a non-test dir exits 8, "
                    "which would make the whole shard red"
                )
                continue
            try:
                out = subprocess.run(
                    ["ctest", "--preset", "linux-release", "--test-dir", str(build_root / d), "-N"],
                    capture_output=True,
                    text=True,
                    timeout=120,
                ).stdout
            except (OSError, subprocess.SubprocessError) as exc:
                findings.append(f"shard '{name}': cannot enumerate tests in '{d}': {exc}")
                continue
            n_tests = sum(1 for line in out.splitlines() if line.lstrip().startswith("Test #"))
            if n_tests == 0:
                findings.append(
                    f"shard '{name}' lists '{d}' but ctest finds 0 tests there — "
                    "ctest exits 8 on 'No tests were found', and the shard runs one "
                    "ctest per dir, so the whole shard would be permanently red. "
                    "Remove it from DZ_CI_SHARDS (see #597's libs/trading)"
                )
    return findings


def check_ci_consumption(ci_text: str, label: str | None = None) -> list[str]:
    """S5/S6：ci.yml 必须从 shards.json 派生 matrix，而不是手抄目录名。

    `label` 只影响报错文本（默认 CI_YML）；selftest 传假文本时必须一起传，
    否则报错会指向真实文件，误导排查。
    """
    where = label or CI_YML
    findings: list[str] = []

    # 只在 windows 相关区域检查，避免误伤其它 workflow 片段里的 legit 路径
    # （例如 build.sh 的路径、注释）。这里用「整个文件」做粗筛，因为 ci.yml 里
    # 正常不会出现分片目录的字面量；若出现，几乎一定是手抄。
    if MATRIX_MARKER not in ci_text:
        findings.append(
            f"{where}: does not reference '{MATRIX_MARKER}'; "
            "the windows matrix must be derived from it (fromJSON), not hand-written"
        )

    literals = sorted(set(DIR_LITERAL_RE.findall(ci_text)))
    if literals:
        findings.append(
            f"{where}: contains hard-coded module path literal(s): {literals} — "
            "shard dirs must come from shards.json; hand-copying drifts silently"
        )

    return findings


def check_step_order(ci_text: str, label: str | None = None) -> list[str]:
    """S9：windows job 里 `Record shard test count` 必须排在 `C++ Tests (shard)` 之前。

    #633 C1 的机械守卫。成因不是风格问题而是**证据被覆盖**：`ctest -N` 会在该 build
    目录的 `Testing/Temporary/` 下重写 `LastTest.log`（本机复现：正常日志被覆盖成只剩
    Start/End 两行的 121 B）。count 步若跑在测试之后，`Upload test log on failure`
    传上去的就是这个空壳，`ci-log.sh` 只看到 `inconclusive`（#633 实际踩到 170 B
    artifact，取证花了 24 min）。`ctest -N` 只列用例名、不依赖测试结果，所以正确形态
    是它在前、`if: always()` 保留。

    只用标准库按缩进扫描（与 check_ci_gate_wiring.py 同一取舍：preflight 在
    `pip install conan` 之前跑，不引入 PyYAML 这个新依赖失败面）。
    `label` 只影响报错文本（默认 CI_YML）。
    """
    where = label or CI_YML
    findings: list[str] = []
    steps = _job_step_names(ci_text, WINDOWS_JOB)

    if not steps:
        findings.append(
            f"{where}: cannot locate the steps of job '{WINDOWS_JOB}' — "
            "S9 cannot verify that the shard-count step runs before the tests"
        )
        return findings

    for name in (STEP_RECORD_COUNT, STEP_RUN_TESTS):
        if name not in steps:
            findings.append(
                f"{where}: job '{WINDOWS_JOB}' has no step named {name!r} — "
                "S9 cannot verify the step order (renamed step? update this guard too)"
            )
    if findings:
        return findings

    count_at = steps.index(STEP_RECORD_COUNT)
    tests_at = steps.index(STEP_RUN_TESTS)
    if count_at > tests_at:
        findings.append(
            f"{where}: job '{WINDOWS_JOB}' runs {STEP_RECORD_COUNT!r} (step #{count_at + 1}) "
            f"AFTER {STEP_RUN_TESTS!r} (step #{tests_at + 1}) — 'ctest -N' rewrites "
            "Testing/Temporary/LastTest.log, so it overwrites the failure evidence that "
            "'Upload test log on failure' uploads (170 B empty shell, #633 C1); move the "
            "count step before the tests"
        )
    return findings


def _selftest() -> int:
    failures: list[str] = []
    count = 0

    def expect(name: str, cond: bool, detail: str = "") -> None:
        nonlocal count
        count += 1
        if not cond:
            failures.append(f"{name}{': ' + detail if detail else ''}")

    good = [
        {"name": "webui", "dirs": ["apps/webui"]},
        {"name": "sysmon-api", "dirs": ["apps/sysmon", "libs/strategy_api"]},
        {"name": "ctp", "dirs": ["apps/ctp"]},
    ]
    expect("clean shards pass", check_shards(good) == [], str(check_shards(good)))

    # 结构类
    expect("S2: missing name", any("no non-empty 'name'" in f for f in check_shards([{"dirs": ["a"]}])))
    expect("S2: empty dirs", any("no non-empty 'dirs'" in f for f in check_shards([{"name": "x", "dirs": []}])))
    expect(
        "S2: duplicate name",
        any("duplicate shard name" in f for f in check_shards([{"name": "a", "dirs": ["x"]}, {"name": "a", "dirs": ["y"]}])),
    )

    # S3: 目录重复
    dup = [{"name": "a", "dirs": ["apps/webui"]}, {"name": "b", "dirs": ["apps/webui"]}]
    expect("S3: duplicate dir", any("more than one shard" in f for f in check_shards(dup)), str(check_shards(dup)))

    # S4: 父子关系（本票的核心风险）
    parent_child = [{"name": "a", "dirs": ["libs/strategy_api"]}, {"name": "b", "dirs": ["libs/strategy_api/src/db"]}]
    expect(
        "S4: parent+child",
        any("subdirectory of" in f for f in check_shards(parent_child)),
        str(check_shards(parent_child)),
    )
    # S4 反向：并列的兄弟目录不算父子
    siblings = [{"name": "a", "dirs": ["libs/core"]}, {"name": "b", "dirs": ["libs/shm"]}]
    expect("S4: siblings ok", check_shards(siblings) == [], str(check_shards(siblings)))
    # S4 边界：libs/a 与 libs/ab 不是父子（前缀必须带 /）
    tricky = [{"name": "a", "dirs": ["libs/a"]}, {"name": "b", "dirs": ["libs/ab"]}]
    expect("S4: prefix boundary", check_shards(tricky) == [], str(check_shards(tricky)))

    # is_subdir_of 单元
    expect("is_subdir_of basic", is_subdir_of("libs/x/y", "libs/x"))
    expect("is_subdir_of boundary", not is_subdir_of("libs/xy", "libs/x"))
    expect("is_subdir_of self", not is_subdir_of("libs/x", "libs/x"))

    # S7: 覆盖率交叉验证（本脚本最重要的一条）
    base = {
        "test_source_dirs": ["apps/webui", "libs/strategy_api", "libs/strategy_api/src/db", "libs/core"],
        "shards": [
            {"name": "webui", "dirs": ["apps/webui"]},
            {"name": "api", "dirs": ["libs/strategy_api"]},
            {"name": "core", "dirs": ["libs/core"]},
        ],
    }
    expect("S7: full coverage passes", check_coverage(base) == [], str(check_coverage(base)))
    # 子目录被父目录覆盖 → 不算漏（ctest transclude）
    expect(
        "S7: subdir covered by parent",
        check_coverage(base) == [],
    )
    # 删掉一个分片 → 其目录变成未覆盖
    dropped = {"test_source_dirs": base["test_source_dirs"],
               "shards": [s2 for s2 in base["shards"] if s2["name"] != "core"]}
    expect(
        "S7: dropped shard is detected",
        any("libs/core" in f for f in check_coverage(dropped)),
        str(check_coverage(dropped)),
    )
    # 新增登记目录但没进任何分片 → 检出
    newdir = {"test_source_dirs": base["test_source_dirs"] + ["apps/newmod"],
              "shards": base["shards"]}
    expect(
        "S7: unassigned new dir is detected",
        any("apps/newmod" in f for f in check_coverage(newdir)),
        str(check_coverage(newdir)),
    )

    # S5/S6: ci.yml 消费
    ok_ci = "windows:\n  strategy:\n    matrix: ${{ fromJSON(needs.plan.outputs.shards) }}  # from shards.json\n"
    expect("S5: marker present", check_ci_consumption(ok_ci, "<selftest>") == [], str(check_ci_consumption(ok_ci, "<selftest>")))
    expect(
        "S5: marker missing",
        any("does not reference" in f for f in check_ci_consumption("windows:\n  runs-on: windows-latest\n", "<selftest>")),
    )
    expect(
        "S6: hard-coded dir literal",
        any("hard-coded module path" in f for f in check_ci_consumption('run: build --dir "apps/webui"', "<selftest>")),
    )

    # S9: 步骤序（#633 C1）。双向验证：正确顺序 → 无 finding；颠倒 → 必须报 red。
    # 夹具照 ci.yml 的真实形态切（windows job 定义 + 两个 step，step 用 `- name:` 行）。
    def _win_job(steps: list[str]) -> str:
        body = "\n".join(f"      - name: {s}\n        run: echo {i}" for i, s in enumerate(steps))
        return f"jobs:\n  {WINDOWS_JOB}:\n    name: Windows (${{{{ matrix.name }}}})\n    steps:\n{body}\n"

    order_ok = _win_job([STEP_RECORD_COUNT, STEP_RUN_TESTS, "Upload shard count"])
    expect(
        "S9: count step before tests passes",
        check_step_order(order_ok, "<selftest>") == [],
        str(check_step_order(order_ok, "<selftest>")),
    )
    order_bad = _win_job([STEP_RUN_TESTS, STEP_RECORD_COUNT, "Upload shard count"])
    expect(
        "S9: count step after tests is rejected",
        any("AFTER" in f for f in check_step_order(order_bad, "<selftest>")),
        str(check_step_order(order_bad, "<selftest>")),
    )
    # 步骤被改名（找不到名字）也必须报 finding，不能静默通过 —— 否则改名就绕过守卫。
    expect(
        "S9: renamed step is reported",
        any("has no step named" in f for f in check_step_order(_win_job(["Upload shard count"]), "<selftest>")),
    )
    expect(
        "S9: missing windows job is reported",
        any("cannot locate the steps" in f for f in check_step_order("jobs:\n  linux:\n    steps: []\n", "<selftest>")),
    )
    # 只在 windows job 内检查：linux job 里同名步骤的先后不影响本守卫。
    linux_only = "jobs:\n  windows:\n    steps:\n      - name: Record shard test count\n      - name: C++ Tests (shard)\n  linux:\n    steps:\n      - name: C++ Tests (shard)\n      - name: Record shard test count\n"
    expect(
        "S9: only the windows job is inspected",
        check_step_order(linux_only, "<selftest>") == [],
        str(check_step_order(linux_only, "<selftest>")),
    )

    if failures:
        print("check_ci_shards selftest FAILED:", file=sys.stderr)
        for f in failures:
            print(f"  - {f}", file=sys.stderr)
        return 1
    print(f"check_ci_shards selftest: OK ({count} assertions)")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="guard against CI shard coverage holes (#597)",
        epilog="exit codes: 0=pass, 1=findings, 2=environment error",
    )
    parser.add_argument("--shards", help="path to shards.json (default: the build tree)")
    parser.add_argument("--ci", help="path to ci.yml (default: the repo's)")
    parser.add_argument("--selftest", action="store_true", help="run the built-in selftest")
    parser.add_argument(
        "--allow-missing",
        action="store_true",
        help="skip the coverage check when shards.json is absent (for offline preflight, "
        "which runs BEFORE setup/configure in CI); the CI-specific step runs it after configure "
        "without this flag, so the guard is never silently lost",
    )
    parser.add_argument(
        "--no-shard-dir-tests",
        action="store_true",
        help="skip S8 (enumerating tests per shard dir via ctest) — for environments "
        "without ctest or when the build tree is stale",
    )
    parser.add_argument("--root", help="repository root (default: the script's repo)")
    args = parser.parse_args(argv)

    if args.selftest:
        return _selftest()

    root = Path(args.root).resolve() if args.root else REPO_ROOT

    if args.shards:
        shards_path = Path(args.shards)
    else:
        shards_path = next((root / c for c in DEFAULT_SHARDS_CANDIDATES if (root / c).exists()), None)
        if shards_path is None:
            if args.allow_missing:
                # preflight 在 CI 里跑在 setup/configure **之前**，此时没有 shards.json。
                # 这一支不是"静默跳过"：它明确打印 SKIP 与原因，且 CI 的 linux job 在
                # setup 之后另有一步不带 --allow-missing 的调用（覆盖检查在那里生效）。
                print(
                    "ci shards: SKIP (no shards.json yet — configure has not run; "
                    "the CI step after setup enforces this check)",
                    file=sys.stderr,
                )
                return 0
            print(
                "error: shards.json not found in the build tree; run setup/configure first "
                f"(looked for: {', '.join(DEFAULT_SHARDS_CANDIDATES)})",
                file=sys.stderr,
            )
            return 2

    try:
        data = load_shards(shards_path)
    except RuntimeError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    findings = check_shards(data["shards"])
    findings += check_coverage(data)
    # S8：每个分片目录必须真的含测试。只在构建树可定位时检查（--shards 显式给了
    # 路径时，用它的二级父目录作为构建根：<build>/shards.json -> <build>）。
    # 无 ctest 可执行文件的离线环境（本地缺 conan / 纯静态扫描）跳过这一步并明说，
    # 不静默——静默会让这道守卫在需要它时恰好不存在。
    if args.no_shard_dir_tests:
        print(
            "ci shards: SKIP S8 (shard-dir test enumeration disabled via "
            "--no-shard-dir-tests)",
            file=sys.stderr,
        )
    elif shutil.which("ctest") is None:
        print(
            "ci shards: SKIP S8 (ctest not on PATH; cannot enumerate tests per shard dir)",
            file=sys.stderr,
        )
    else:
        findings += check_shard_dirs_have_tests(data, shards_path.parent)

    ci_path = Path(args.ci) if args.ci else root / CI_YML
    try:
        ci_text = ci_path.read_text(encoding="utf-8")
    except FileNotFoundError:
        print(f"error: workflow not found: {ci_path}", file=sys.stderr)
        return 2
    findings += check_ci_consumption(ci_text)
    findings += check_step_order(ci_text)

    if findings:
        print("ci shards: FAILED", file=sys.stderr)
        for f in findings:
            print(f"  - {f}", file=sys.stderr)
        return 1

    total_dirs = sum(len(s["dirs"]) for s in data["shards"])
    print(
        f"ci shards: OK ({len(data['shards'])} shards, {total_dirs} coverage roots, "
        f"{len(data['test_source_dirs'])} test dirs all covered, matrix derived from shards.json)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
