#!/usr/bin/env python3
"""check_syntax.py — per-TU 只读语法检查助手（#1361）

为什么需要：#1336（大范围类型层迁移）派了 6 个并行 implementer，prompt 明确「不跑
构建/测试/preflight（L1 跑并回传错误）」，结果 4/6 个 implementer 各自基于
`compile_commands.json` 造了一份一次性 `-fsyntax-only` 脚本，重复解析编译数据库、
处理 `-I` / `-Werror` / 并发 / 失败摘要；共享 `.cache/1336/syntax_check.py` 路径还发生
过实际覆盖（#1336 retro 报告 `.cache/retro/2027-01-01-wave-1336-retro.md` 候选改进项 C-2）。
本脚本把这件事收成一个仓库级入口。

做什么：读取 `compile_commands.json`（自动探测逻辑与 `check_include_hygiene.py` 完全
一致，直接复用其 `find_compile_commands` / `load_entries`），对给定的 TU 用**记录的
真实编译参数**（保留 `-I` / `-D` / `-std` / `-Werror` / `-Wconversion` 等全部原参数）
追加 `-fsyntax-only` 执行；只剥离会产出文件或重复语义的参数（`-o <arg>`、`-c`、既有
`-fsyntax-only`，以及依赖输出参数 `-MD` / `-MMD` / `-MF <arg>` / `-MT <arg>` /
`-MQ <arg>` / `-M` / `-MM`）。并发可配（`--jobs`，默认 `min(8, CPU 数)`）。

输入解析：支持仓库相对路径（相对 `--root`）、root 内绝对路径、以及**裸文件名**
（按编译数据库条目 basename 匹配，要求恰好一个）。任何给定 FILE 不在磁盘上 / 不在
编译数据库 / 裸名歧义（列出候选相对路径）时，全部诊断走 stderr、**不编译任何 TU**、
stdout 不打印总结、exit 2——不给部分结论（与 `check_include_hygiene.py --files`
同一安全性质）。

只读保证：不写 `build/`、不写任何受版本控制文件、**不产出 `.o` 与临时文件**
（`-fsyntax-only` 不落盘；脚本自身不创建临时副本、不改任何已有文件）。编译器以
`entry["directory"]` 为 cwd 运行，`-I` / `-isystem` 指向原树（只读）。

用法:
  python3 scripts/check_syntax.py libs/strategy_api/src/api.cpp
  python3 scripts/check_syntax.py --jobs 4 libs/a.cpp apps/b_test.cpp
  python3 scripts/check_syntax.py --root <repo> \
      --compile-commands build/linux/x86_64/Release/compile_commands.json apps/b_test.cpp
  python3 scripts/check_syntax.py api.cpp        # 裸文件名（编译数据库里唯一匹配时）
  python3 scripts/check_syntax.py --help

退出码: 0=全部 TU 语法检查通过（stdout 一行 `syntax: OK | checked=N passed=N failed=0`）,
        1=有 TU 失败（stdout 逐行打印 `<relpath>: <首个 error 行>`，error 行截断到
        200 字符，最后一行 `syntax: FAIL | checked=N passed=N failed=M`）,
        2=环境/用法错误（无 FILE 参数 / `--jobs < 1` / compile_commands.json 自动探测
        不到或读不出 / 显式 `--compile-commands` 不存在 / 给定文件不存在、不在编译
        数据库、裸名歧义 / root 外路径 / 编译目录缺失）——诊断只走 stderr，stdout
        不出现 `checked=`

文档指针：`docs/agents/ticket-closeout.md` §2「内循环」、`docs/agents/orchestration.md`
§4 implementer 说明、`docs/development-checklist.md` C 段、`AGENTS.md` §一.4。
**不是门禁步骤、不替代 build/test/preflight**——放行证据仍只认整轮门禁；实现期间
临时脚本 / 临时材料仍放各自 `.cache/<票>/<成员>/`，不要共用同一个路径。
"""

from __future__ import annotations

import argparse
import concurrent.futures
import os
import shlex
import subprocess
import sys
from pathlib import Path

# 只读保证的一部分：导入 `check_include_hygiene` 时不在 scripts/ 下留 `__pycache__`。
sys.dont_write_bytecode = True
_SCRIPTS_DIR = str(Path(__file__).resolve().parent)
if _SCRIPTS_DIR not in sys.path:
    sys.path.insert(0, _SCRIPTS_DIR)

from check_include_hygiene import (  # noqa: E402
    EnvError,
    find_compile_commands,
    load_entries,
)

DEFAULT_ROOT = Path(__file__).resolve().parents[1]
MAX_ERROR_LINE = 200
_SOURCE_SUFFIXES = (".cpp", ".cc", ".cxx", ".c")

# 会写文件的参数（依赖输出 / 目标文件）与重复语义的参数：一律剥离。
_DROP_WITH_ARG = {"-o", "-MF", "-MT", "-MQ"}
_DROP_FLAGS = {"-c", "-fsyntax-only", "-MD", "-MMD", "-M", "-MM"}


class Resolved:
    """一条已解析的待检查 TU：相对路径、绝对路径、编译数据库条目。"""

    __slots__ = ("rel", "path", "entry")

    def __init__(self, rel: str, path: Path, entry: dict) -> None:
        self.rel = rel
        self.path = path
        self.entry = entry


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "per-TU 只读语法检查（#1361）：用 compile_commands.json 里记录的真实编译参数"
            "（保留 -I/-D/-std/-Werror/-Wconversion 等全部原参数）追加 -fsyntax-only 执行，"
            "只剥离 -o/-c/既有 -fsyntax-only 与依赖输出参数（-MD/-MMD/-MF/-MT/-MQ/-M/-MM）。"
            "只读助手，不是门禁步骤，不替代 build/test/preflight。"
        ),
    )
    parser.add_argument("--root", default=str(DEFAULT_ROOT),
                        help="仓库根（默认脚本上一级）")
    parser.add_argument("--compile-commands", default=None,
                        help="compile_commands.json 路径（默认在根副本与 "
                             "build/*/*/*/compile_commands.json 中取 mtime 最新的一份）")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 4),
                        help="并发度（默认 min(8, CPU 数)，可配；必须 >= 1）")
    parser.add_argument("files", nargs="+", metavar="FILE",
                        help="要检查的 TU：仓库相对路径、root 内绝对路径，或裸文件名"
                             "（按编译数据库条目 basename 唯一匹配）")
    return parser


def syntax_argv(entry: dict) -> list[str]:
    """从一条编译命令构造 `-fsyntax-only` 等价 argv，保留全部原参数。

    剥离的只有会产出文件 / 依赖文件 / 重复语义的参数（见 `_DROP_*`）。源文件参数
    **保留**（真实 DB 里它就是该 TU 的绝对路径）；若命令里没有源文件参数则补上
    `entry["file"]`（`arguments` 形态的极少见退化情况）。
    """
    command = entry.get("command")
    argv = shlex.split(command) if command else list(entry.get("arguments") or [])
    if not argv:
        raise EnvError(f"empty compile command | file={entry.get('file')}")
    out: list[str] = []
    i = 0
    while i < len(argv):
        arg = argv[i]
        if arg in _DROP_WITH_ARG:
            i += 2
            continue
        if arg in _DROP_FLAGS:
            i += 1
            continue
        if arg.startswith(("-MF", "-MT", "-MQ")) and len(arg) > 3:
            i += 1
            continue
        if arg.startswith("-o") and len(arg) > 2:
            i += 1
            continue
        out.append(arg)
        i += 1
    if not out:
        raise EnvError(f"compile command without compiler | file={entry.get('file')}")
    has_source = any(not arg.startswith("-") and arg.lower().endswith(_SOURCE_SUFFIXES)
                     for arg in out)
    if not has_source and entry.get("file"):
        out.append(str(entry["file"]))
    out.append("-fsyntax-only")
    return out


def resolve_inputs(root: Path, entries: dict[Path, dict], raw_inputs: list[str]
                   ) -> tuple[list[Resolved], list[str]]:
    """解析给定的 FILE 为 `(Resolved 列表, 致命问题列表)`。

    裸文件名（不含路径分隔符、非绝对路径）按编译数据库条目的 basename 匹配，要求
    恰好一个；仓库相对路径与 root 内绝对路径按归一后的路径匹配。**任何一项判不了
    都进 errors，调用方必须 exit 2 且不编译任何 TU**——不给部分结论。
    """
    selected: list[Resolved] = []
    errors: list[str] = []
    seen: set[Path] = set()
    for raw in raw_inputs:
        candidate = Path(raw)
        bare = "/" not in raw and "\\" not in raw and not candidate.is_absolute()
        if bare:
            matches = sorted((p for p in entries if p.name == raw),
                             key=lambda p: p.as_posix())
            if not matches:
                if (root / raw).exists():
                    errors.append(
                        f"no compile command for path | path={raw} "
                        "(new file? re-run ./scripts/setup.sh to refresh "
                        "compile_commands.json)")
                else:
                    errors.append(f"file not found | path={raw}")
                continue
            if len(matches) > 1:
                rels: list[str] = []
                for match in matches:
                    try:
                        rels.append(match.relative_to(root).as_posix())
                    except ValueError:
                        rels.append(match.as_posix())
                errors.append(
                    f"ambiguous bare filename | name={raw} "
                    f"candidates=\"{', '.join(rels)}\"")
                continue
            path = matches[0]
            if not path.is_relative_to(root):
                errors.append(
                    f"path outside --root cannot be checked | path={raw} root={root}")
                continue
            if not path.is_file():
                errors.append(f"file not found | path={raw} resolved={path}")
                continue
            entry = entries[path]
        else:
            path = candidate if candidate.is_absolute() else root / candidate
            path = path.resolve()
            if not path.is_relative_to(root):
                errors.append(
                    f"path outside --root cannot be checked | path={raw} root={root}")
                continue
            if not path.is_file():
                errors.append(f"file not found on disk | path={raw}")
                continue
            entry = entries.get(path)
            if entry is None:
                errors.append(
                    f"no compile command for path | path={raw} "
                    "(new file? re-run ./scripts/setup.sh to refresh "
                    "compile_commands.json)")
                continue
        if path in seen:
            continue
        seen.add(path)
        selected.append(Resolved(path.relative_to(root).as_posix(), path, entry))
    return selected, errors


def first_error_line(proc: subprocess.CompletedProcess) -> str:
    """取编译器输出里第一条含 `error:` 的行；没有则第一条非空行。"""
    lines: list[str] = []
    for stream in (proc.stderr, proc.stdout):
        if stream:
            lines.extend(line.strip() for line in stream.splitlines() if line.strip())
    for line in lines:
        if "error:" in line:
            return line
    if lines:
        return lines[0]
    return f"compiler exited with status {proc.returncode} (no diagnostic output)"


def truncate_error(line: str) -> str:
    return line if len(line) <= MAX_ERROR_LINE else line[:MAX_ERROR_LINE]


def run_one(rel: str, argv: list[str], directory: str
            ) -> tuple[str, bool, str]:
    """在 `entry["directory"]` 下跑一条 `-fsyntax-only`；返回 (rel, 是否通过, error 行)。"""
    try:
        proc = subprocess.run(argv, capture_output=True, text=True, errors="replace",
                              cwd=directory)
    except OSError as exc:
        raise EnvError(f"cannot run compiler | file={rel} error=\"{exc}\"")
    if proc.returncode == 0:
        return rel, True, ""
    return rel, False, truncate_error(first_error_line(proc))


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    if args.jobs < 1:
        print(f"syntax: --jobs must be >= 1 | jobs={args.jobs}", file=sys.stderr)
        return 2

    root = Path(args.root).resolve()
    if not root.is_dir():
        print(f"syntax: --root is not a directory | root={root}", file=sys.stderr)
        return 2

    try:
        cc_path = find_compile_commands(root, args.compile_commands)
        if cc_path is None:
            print("syntax: compile_commands.json not found under --root | "
                  f"root={root} (run ./scripts/setup.sh first)", file=sys.stderr)
            return 2
        try:
            entries = load_entries(cc_path)
        except EnvError:
            raise
        except (TypeError, AttributeError, ValueError) as exc:
            raise EnvError(
                f"cannot read compile_commands.json | path={cc_path} error=\"{exc}\"")
        selected, errors = resolve_inputs(root, entries, args.files)
        if errors:
            for problem in errors:
                print(f"syntax: {problem}", file=sys.stderr)
            print(f"syntax: cannot check {len(errors)} of {len(args.files)} given "
                  "file(s) - nothing was checked (no partial result)", file=sys.stderr)
            return 2
        work: list[tuple[str, list[str], str]] = []
        for item in selected:
            argv_one = syntax_argv(item.entry)
            directory = item.entry.get("directory")
            if not directory or not Path(directory).is_dir():
                raise EnvError(
                    f"compile directory not found | file={item.rel} "
                    f"directory={directory}")
            work.append((item.rel, argv_one, directory))
    except EnvError as exc:
        print(f"syntax: {exc}", file=sys.stderr)
        return 2

    results: list[tuple[str, bool, str]] = []
    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
            futures = [pool.submit(run_one, rel, argv_one, directory)
                       for rel, argv_one, directory in work]
            for future in futures:
                results.append(future.result())
    except EnvError as exc:
        print(f"syntax: {exc}", file=sys.stderr)
        return 2

    passed = sum(1 for _rel, ok, _err in results if ok)
    failed = len(results) - passed
    if failed:
        for rel, ok, error_line in results:
            if not ok:
                print(f"{rel}: {error_line}")
        print(f"syntax: FAIL | checked={len(results)} passed={passed} failed={failed}")
        return 1
    print(f"syntax: OK | checked={len(results)} passed={passed} failed=0")
    return 0


if __name__ == "__main__":
    sys.exit(main())
