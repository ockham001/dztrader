#!/usr/bin/env python3
r"""check_toast_whitelist.py — toast 白名单字面站点计数检查（#1329）

## 为什么需要

`docs/frame_contracts/notify-ui.md`「toast 白名单 / 可审查的写法 / 计数口径」把白名单定义成
单条可审计的 grep 不变量：当前树
`git grep -nE '/\*popup=\*/true' -- apps libs ':!*test*' ':!*spec*'`
命中数**恰好等于**契约声明的当前树计数（表 A + 表 B + 表 C）。
#1310 的文档 L2 实测发现：在 `apps/ctp/td/td_order_manager.h` 注释里写出字面
`/*popup=*/true` 会让计数 25 → 26，当时只靠人工预警才把注释改写成不含整串的概括写法
（如「`popup=true` 标记」之类）。
此前没有任何脚本或 preflight 步核对这个计数（retro `.cache/retro/2026-12-31-wave-1302-retro2.md` C-2）。

## 口径（与契约逐字同源）

- 统计命令：`git grep -nE '/\*popup=\*/true' -- apps libs ':!*test*' ':!*spec*'`
  （在仓库根执行，**含注释**——注释里写整串同样计数，必须报出来；`-- apps libs` 限定
  扫描面，文档里的标记不算站点；`test` / `spec` 路径排除）。
- 计数定义：grep 输出的**命中行数**（一行一条 `path:line:content`）。
- 契约计数来源：`docs/frame_contracts/notify-ui.md`，解码两个锚点，**两个都必须存在**：
  1. 主锚点：`当前树 N 处字面站点`（「toast 白名单」定义段，全文件）；
  2. 交叉锚点：`计数口径` 行上的 `命中 **N**`（「计数口径」段）。
  任一缺失，或两个锚点（或各自多次出现）给出的数字不一致 → 契约解析错误 exit 2
  （不静默放绿，也不回退到其它数字形态）。

## 输出与退出码

- 一致：单行 `OK: ...`，exit 0。
- 不一致：打印双方计数（`grep_hits=N contract_count=M`）与全部命中行，并提示
  「新增站点需同步契约表与计数；注释只能写 `popup=true` 标记之类，不能写整串」，exit 1。
- 解析/环境错误（契约文件缺失、锚点缺失或冲突、`git grep` 失败、`--root` 无效）：exit 2。

用法:
  python3 scripts/check_toast_whitelist.py                # 检查当前仓
  python3 scripts/check_toast_whitelist.py --root <dir>   # 指定仓库根（夹具/手工红绿）
  python3 scripts/check_toast_whitelist.py --selftest     # 自带夹具自测
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

DEFAULT_ROOT = Path(__file__).resolve().parents[1]

CONTRACT_REL = "docs/frame_contracts/notify-ui.md"
GREP_PATTERN = r"/\*popup=\*/true"
SCAN_PATHSPECS = ("apps", "libs", ":!*test*", ":!*spec*")
PRIMARY_ANCHOR_RE = re.compile(r"当前树\s*(\d+)\s*处字面站点")
SECONDARY_ANCHOR_RE = re.compile(r"计数口径[^\n]*?命中\s*\*\*(\d+)\*\*")


class CheckError(Exception):
    """契约解析或环境错误（exit 2）。"""


def read_contract_count(root: Path) -> int:
    """从契约读「当前树 N 处字面站点」与「计数口径 命中 **N**」并核对一致。"""
    path = root / CONTRACT_REL
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise CheckError(f"cannot read contract {CONTRACT_REL} under {root}: {exc}") from exc
    primary = [int(match.group(1)) for match in PRIMARY_ANCHOR_RE.finditer(text)]
    secondary = [int(match.group(1)) for match in SECONDARY_ANCHOR_RE.finditer(text)]
    if not primary:
        raise CheckError(
            f"contract anchor missing: '当前树 N 处字面站点' not found in {CONTRACT_REL}"
        )
    if not secondary:
        raise CheckError(
            f"contract anchor missing: '命中 **N**' on 计数口径 line not found in {CONTRACT_REL}"
        )
    if len(set(primary)) > 1:
        raise CheckError(
            "contract anchors inconsistent: '当前树 N 处字面站点' matches "
            f"{sorted(set(primary))} in {CONTRACT_REL}"
        )
    if len(set(secondary)) > 1:
        raise CheckError(
            "contract anchors inconsistent: '计数口径 ... 命中 **N**' matches "
            f"{sorted(set(secondary))} in {CONTRACT_REL}"
        )
    if primary[0] != secondary[0]:
        raise CheckError(
            "contract anchors inconsistent: '当前树 "
            f"{primary[0]} 处字面站点' vs '命中 **{secondary[0]}**' in {CONTRACT_REL}"
        )
    return primary[0]


def grep_hits(root: Path) -> list[str]:
    """按契约同口径执行 git grep，返回命中行（一行一条 path:line:content）。"""
    cmd = ["git", "grep", "-nE", GREP_PATTERN, "--", *SCAN_PATHSPECS]
    try:
        proc = subprocess.run(cmd, cwd=str(root), capture_output=True, text=True)
    except OSError as exc:
        raise CheckError(f"cannot run git grep under {root}: {exc}") from exc
    if proc.returncode == 0:
        return [line for line in proc.stdout.splitlines() if line]
    if proc.returncode == 1:
        # git grep 的 exit 1 是「0 命中」，不是错误；计数为 0 后由计数比较决定结论。
        return []
    detail = proc.stderr.strip() or "(no stderr)"
    raise CheckError(f"git grep failed rc={proc.returncode} under {root}: {detail}")


def _contract(
    declared: int,
    *,
    primary: bool = True,
    secondary: bool = True,
    secondary_declared: int | None = None,
) -> str:
    """最小 notify-ui 契约夹具：保留两个计数锚点的真实句式。"""
    secondary_value = declared if secondary_declared is None else secondary_declared
    lines = [
        "# DZ_FRAME_NOTIFY_UI（夹具）",
        "",
        "## toast 白名单（夹具）",
        "",
    ]
    if primary:
        lines.append(
            f"白名单 = **当前树 {declared} 处字面站点**（表 A 16 处 + 表 B 6 处 + "
            "表 C 3 处，逐条登记）。"
        )
    else:
        lines.append("白名单 = 表 A + 表 B + 表 C（逐条登记）。")
    lines.append("")
    if secondary:
        lines.append(
            f"**计数口径**：当前树 `git grep -nE '/\\*popup=\\*/true' -- apps libs "
            "':!*test*' ':!*spec*'` "
            f"命中 **{secondary_value}** = 表 A（16）+ 表 B（6）+ 表 C（3）。"
        )
    else:
        lines.append("**计数口径**：当前树 grep 命中见表 A/B/C。")
    return "\n".join(lines) + "\n"


def _sites(apps_count: int, libs_count: int) -> dict[str, str]:
    """生成字面站点夹具文件（分散在 apps/ 与 libs/，覆盖两个扫描根）。"""
    files: dict[str, str] = {}
    if apps_count:
        files["apps/ctp/td/td_state.cpp"] = "".join(
            f"        emit_notify({index}, /*popup=*/true);\n"
            for index in range(1, apps_count + 1)
        )
    if libs_count:
        files["libs/platform/notify.cpp"] = "".join(
            f"    notify({index}, /*popup=*/true);\n"
            for index in range(1, libs_count + 1)
        )
    return files


def _fixture(
    *,
    sites: int = 25,
    declared: int = 25,
    extra_files: dict[str, str] | None = None,
    contract_kwargs: dict[str, object] | None = None,
    include_contract: bool = True,
) -> dict[str, str]:
    apps_count = min(sites, 20)
    files: dict[str, str] = {}
    if include_contract:
        files[CONTRACT_REL] = _contract(declared, **(contract_kwargs or {}))
    files.update(_sites(apps_count, sites - apps_count))
    if extra_files:
        files.update(extra_files)
    return files


def _init_repo(base: Path, files: dict[str, str]) -> Path:
    """在 base 建最小 git 仓库并把 files 加入 index（供 selftest 用）。"""
    for rel, content in files.items():
        path = base / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
    subprocess.run(["git", "init", "-q"], cwd=base, check=True)
    subprocess.run(["git", "add", "-A"], cwd=base, check=True)
    return base


def _run_checker(root: Path) -> subprocess.CompletedProcess[str]:
    """以子进程跑本检查器，拿真实退出码与 stdout/stderr。"""
    return subprocess.run(
        [sys.executable, str(Path(__file__).resolve()), "--root", str(root)],
        capture_output=True,
        text=True,
    )


def selftest() -> int:
    """检查器自测：临时 git 仓库夹具，断言真实退出码与输出。

    覆盖：① 一致（25=25）单行 OK 绿 ② 注释多一处字面串 → 26≠25 exit 1 并打印命中行
    ③ 少一处站点 → 24≠25 exit 1 ④ 文档计数不符（树 25 / 契约 24）→ exit 1
    ⑤ 主锚点缺失 → exit 2 ⑥ 交叉锚点缺失 → exit 2 ⑦ 两个锚点冲突 → exit 2
    ⑧ test/spec 路径不计（夹具命中不进入计数）⑨ 契约文件缺失 → exit 2
    ⑩ `--root` 不存在 → exit 2 ⑪ 0 命中（git grep rc=1）→ 0≠25 exit 1
    ⑫ 主锚点重复且数字冲突 → exit 2 ⑬ 交叉锚点重复且数字冲突 → exit 2
    ⑭ 目录存在但不是 git 仓库（git grep rc>=2）→ exit 2。
    """
    failures: list[str] = []
    case_count = 0

    def check(
        name: str,
        files: dict[str, str],
        expected_rc: int,
        expect_contains: list[str] | None = None,
        expect_not_contains: list[str] | None = None,
        single_stdout_line: bool = False,
    ) -> None:
        nonlocal case_count
        case_count += 1
        with tempfile.TemporaryDirectory() as tmp:
            root = _init_repo(Path(tmp), files)
            proc = _run_checker(root)
            combined = proc.stdout + proc.stderr
            ok = proc.returncode == expected_rc
            if ok and expect_contains:
                ok = all(fragment in combined for fragment in expect_contains)
            if ok and expect_not_contains:
                ok = all(fragment not in combined for fragment in expect_not_contains)
            if ok and single_stdout_line:
                ok = len(proc.stdout.strip().splitlines()) == 1
            if not ok:
                failures.append(
                    f"case {case_count} ({name}): expected rc={expected_rc}, "
                    f"contains={expect_contains!r}, not_contains={expect_not_contains!r}, "
                    f"single_stdout_line={single_stdout_line}; got rc={proc.returncode}, "
                    f"stdout={proc.stdout.strip()!r}, stderr={proc.stderr.strip()!r}"
                )

    # ① 一致：25 处字面站点 = 契约 25，单行 OK、exit 0。
    check(
        "consistent 25 = 25",
        _fixture(),
        expected_rc=0,
        expect_contains=["OK:", "25"],
        expect_not_contains=["grep_hits=", "FAIL", "td_state.cpp:"],
        single_stdout_line=True,
    )

    # ② 注释多一处字面串（模拟 #1310 现场：td_order_manager.h 注释写出整串）→ 26≠25，exit 1。
    check(
        "comment literal adds one hit (26 != 25)",
        _fixture(
            extra_files={
                "apps/ctp/td/td_order_manager.h": (
                    "// 不要写 /*popup=*/true 字面串，只能写 popup=true 标记\n"
                ),
            },
        ),
        expected_rc=1,
        expect_contains=[
            "grep_hits=26",
            "contract_count=25",
            "td_order_manager.h:1:",
            "hint:",
        ],
        expect_not_contains=["OK:"],
    )

    # ③ 少一处站点（24 处但契约仍 25）→ exit 1。
    check(
        "one site missing (24 != 25)",
        _fixture(sites=24),
        expected_rc=1,
        expect_contains=["grep_hits=24", "contract_count=25", "td_state.cpp:20:"],
        expect_not_contains=["OK:"],
    )

    # ④ 文档计数不符：树 25 / 契约两锚点一致声明 24 → exit 1（不是解析错误）。
    check(
        "contract declares wrong count (25 != 24)",
        _fixture(declared=24),
        expected_rc=1,
        expect_contains=["grep_hits=25", "contract_count=24"],
        expect_not_contains=["OK:"],
    )

    # ⑤ 主锚点缺失 → 解析错误 exit 2（不静默放绿）。
    check(
        "primary anchor missing",
        _fixture(contract_kwargs={"primary": False}),
        expected_rc=2,
        expect_contains=["anchor missing", "当前树 N 处字面站点"],
        expect_not_contains=["OK:"],
    )

    # ⑥ 交叉锚点缺失 → 解析错误 exit 2。
    check(
        "secondary anchor missing",
        _fixture(contract_kwargs={"secondary": False}),
        expected_rc=2,
        expect_contains=["anchor missing", "命中 **N**"],
        expect_not_contains=["OK:"],
    )

    # ⑦ 两个锚点冲突（主 25 / 交叉 26）→ 解析错误 exit 2。
    check(
        "anchors conflict (25 vs 26)",
        _fixture(contract_kwargs={"secondary_declared": 26}),
        expected_rc=2,
        expect_contains=["inconsistent", "25", "26"],
        expect_not_contains=["OK:"],
    )

    # ⑧ 排除面：test / spec 路径里的字面串不进入计数 → 仍 25、exit 0。
    check(
        "test/spec paths excluded",
        _fixture(
            extra_files={
                "apps/ctp/td/td_order_manager_test.cpp": "    notify(/*popup=*/true);\n",
                "apps/ctp/tests/notification_helper.h": "    notify(/*popup=*/true);\n",
                "libs/platform/spec_fixture.h": "    notify(/*popup=*/true);\n",
                "libs/platform/my_spec.cpp": "    notify(/*popup=*/true);\n",
            },
        ),
        expected_rc=0,
        expect_contains=["OK:", "25"],
        expect_not_contains=[
            "grep_hits=",
            "td_order_manager_test.cpp:",
            "spec_fixture.h:",
            "notification_helper.h:",
        ],
        single_stdout_line=True,
    )

    # ⑨ 契约文件缺失 → 环境错误 exit 2。
    check(
        "contract file missing",
        _fixture(include_contract=False),
        expected_rc=2,
        expect_contains=["contract"],
        expect_not_contains=["OK:"],
    )

    # ⑩ --root 不存在 → exit 2。
    case_count += 1
    with tempfile.TemporaryDirectory() as tmp:
        missing = Path(tmp) / "does-not-exist"
        proc = subprocess.run(
            [sys.executable, str(Path(__file__).resolve()), "--root", str(missing)],
            capture_output=True,
            text=True,
        )
        if proc.returncode != 2 or "root is not a directory" not in proc.stderr:
            failures.append(
                f"case {case_count} (missing --root): expected rc=2 with root error; "
                f"got rc={proc.returncode}, stdout={proc.stdout.strip()!r}, "
                f"stderr={proc.stderr.strip()!r}"
            )

    # ⑪ git grep 0 命中（rc=1 不是错误）→ 0≠25 计数不一致 exit 1。
    check(
        "zero hits (git grep rc=1) is a count mismatch",
        _fixture(sites=0),
        expected_rc=1,
        expect_contains=["grep_hits=0", "contract_count=25"],
        expect_not_contains=["OK:"],
    )

    # ⑫ 主锚点重复出现且数字冲突（25 vs 26）→ 解析错误 exit 2。
    dup_primary = _contract(25).replace(
        "白名单 = **当前树 25 处字面站点**",
        "白名单 = **当前树 25 处字面站点**\n\n旧记录：**当前树 26 处字面站点**",
    )
    check(
        "duplicate primary anchors conflict (25 vs 26)",
        {CONTRACT_REL: dup_primary, **_sites(20, 5)},
        expected_rc=2,
        expect_contains=["inconsistent", "当前树 N 处字面站点", "[25, 26]"],
        expect_not_contains=["OK:"],
    )

    # ⑬ 交叉锚点重复出现且数字冲突（25 vs 26）→ 解析错误 exit 2。
    dup_secondary = _contract(25) + "\n**计数口径**：旧记录命中 **26**。\n"
    check(
        "duplicate secondary anchors conflict (25 vs 26)",
        {CONTRACT_REL: dup_secondary, **_sites(20, 5)},
        expected_rc=2,
        expect_contains=["inconsistent", "计数口径", "[25, 26]"],
        expect_not_contains=["OK:"],
    )

    # ⑭ 目录存在但不是 git 仓库（git grep rc>=2）→ 环境错误 exit 2。
    case_count += 1
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        contract_path = root / CONTRACT_REL
        contract_path.parent.mkdir(parents=True, exist_ok=True)
        contract_path.write_text(_contract(25), encoding="utf-8")
        proc = _run_checker(root)
        combined = proc.stdout + proc.stderr
        if proc.returncode != 2 or "git grep failed" not in combined:
            failures.append(
                f"case {case_count} (non-git root): expected rc=2 with git grep error; "
                f"got rc={proc.returncode}, stdout={proc.stdout.strip()!r}, "
                f"stderr={proc.stderr.strip()!r}"
            )

    if failures:
        for failure in failures:
            print(f"selftest FAIL: {failure}")
        return 1
    print(
        f"selftest OK: {case_count} cases (consistent 25=25 green / comment literal 26!=25 red "
        "with hit lines / one site missing 24!=25 red / contract count mismatch red / "
        "primary anchor missing exit 2 / secondary anchor missing exit 2 / anchor conflict "
        "exit 2 / test+spec paths excluded green / contract missing exit 2 / "
        "missing root exit 2 / zero hits 0!=25 red / duplicate primary anchor conflict exit 2 / "
        "duplicate secondary anchor conflict exit 2 / non-git root exit 2)"
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "--root",
        type=Path,
        default=DEFAULT_ROOT,
        help="仓库根目录（默认：脚本所在仓库）",
    )
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="检查器自测（临时 git 仓库夹具，不碰工作区）",
    )
    args = parser.parse_args(argv)

    if args.selftest:
        return selftest()

    root = args.root.resolve()
    if not root.is_dir():
        print(f"error: root is not a directory: {root}", file=sys.stderr)
        return 2
    try:
        declared = read_contract_count(root)
        hits = grep_hits(root)
    except CheckError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    if len(hits) == declared:
        print(f"OK: toast whitelist literal sites = {declared} (grep hits match contract count)")
        return 0
    print(
        f"FAIL: toast whitelist literal sites mismatch: grep_hits={len(hits)} "
        f"contract_count={declared} ({CONTRACT_REL})"
    )
    print(
        "hint: 新增 popup=true 站点须同步契约表 A/B/C 与计数（当前树 N 处字面站点 / 命中 **N**）；"
        "注释只能写「popup=true 标记」之类，不能写整串 /*popup=*/true"
    )
    for line in hits:
        print(line)
    return 1


if __name__ == "__main__":
    sys.exit(main())
