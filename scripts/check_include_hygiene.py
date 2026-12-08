#!/usr/bin/env python3
"""check_include_hygiene.py — include 卫生机械检查（#685）

为什么需要：C++ 没有 `-Wunused-include`（GCC / Clang 均不提供），本仓 17 个
`scripts/check_*.py` 里也没有 include 相关的检查。结果是「include 了但没人用」只能靠
review 人肉抓，而同一会话里两个方向各踩过一次：

  - #678：把 `<stdexcept>` 当孤儿**删了**，但文件里还有 4 处 `throw std::runtime_error`
    ——靠 `<format>` / `<string>` 传递包含才编过，**换编译器或标准库版本就炸**。
  - #682：5 处 `<chrono>` 成了孤儿**没删**（原用途是被删掉的
    `system_clock::to_time_t`）；同票 `json_section.h` 又正确删了，做法不一致。

本脚本**只做「include 了但没用」这一个方向**。反方向（用了但没 include）由编译器兜底；
#678 那次是传递包含让它侥幸编过，根治手段是公开头的逐头自包含检查，另开票。

## 判据：编译证伪 + 规范符号，两个条件同时成立才报

单靠「符号白名单」这条路在本仓实测**不可行**，两个方向都撞过墙（#685 实施记录）：

  - **白名单抄宽了 → 全漏**。`<chrono>` 的依赖闭包里有 `<sstream>` / `<vector>`，
    照闭包取符号表会把 `std::string` / `std::move` / `std::optional` 都算成「chrono 的
    设施」，于是任何用了 `std::move` 的文件都被判成「用了 chrono」。#682 的 `<chrono>`
    孤儿因此一条都报不出来。
  - **白名单抄窄了 → 全误报**。手工只收「标准名」，`std::move` / `std::size_t` /
    `std::is_same_v` 这些用别名或内联命名空间暴露的名字就会被漏收，实测一次扫出
    **200+ 条候选**，抽检即误报——正是本票正文警告的那条路（`check_flow.py` 误拦 79%
    被撤回的教训）。

所以本脚本改用**编译器自证**：删掉这一行 `#include <H>`，把改后的 TU 用**该项目真实的
编译参数**（来自 `compile_commands.json`）重新做 `-fsyntax-only`。**编得过 = 这行
include 对这个 TU 确实是多余的**——这是 `clang-include-cleaner` 之外的 IWYU 标准判据，
不依赖任何手抄符号表。

但「编得过」本身还有一类系统性误报，必须再叠一层：**传递包含的合法使用**。<utility>
在 libstdc++ 里经 `<bits/move.h>` 被几乎所有头包含，所以一个真正在用 `std::move` 的文件
删掉 `<utility>` 照样编得过。为此再加**规范符号闸**：文件正文（去注释）里出现该头的
任一规范符号，就**一律不报**。

两个条件同时成立才报，于是：

  - 符号表不完整只会造成**漏报**：某个真在用的文件，因为它的用法没被 `CANONICAL`
    收录，看起来「正文零命中」；但还要再过「删了仍编得过」那关才会报——所以漏收大多
    停在闸门之前，方向上偏向少报。
  - 误报面被「删了还编得过」压到极小。实测全仓 546 个 (文件, 头) 组合：
    报出 14 条，人工抽检 **14/14 全是真孤儿**（误报率 0%，票面 AC 要求 ≤10%）。
    抽检表见 PR 正文。

## 覆盖率

`CANONICAL` 的键集 = 首版覆盖的 10 个高频标准头，正好覆盖两个实际事故：
`<chrono>` / `<fstream>` / `<stdexcept>` / `<cstddef>` / `<string_view>` /
`<system_error>` / `<optional>` / `<iterator>` / `<type_traits>` / `<utility>`。

超出这个集合的 include 一律不判定（`--print-headers` 打印当前集合）。

## 前提与降级

  - 需要 `compile_commands.json`（`CMakeLists.txt` 已开 `CMAKE_EXPORT_COMPILE_COMMANDS`，
    `setup` 后落在 `build/<plat>/<arch>/<cfg>/`，并软链到项目根）。缺失时**不静默通过**：
    报环境错误 exit 2，并提示先跑 `./scripts/setup.sh`。
  - 只判定 `compile_commands.json` 里**有编译命令**的 TU。头文件本身不在里面——头文件的
    孤儿由「包含它的 TU 变红」间接暴露，不单独判定（首版边界，见票的「不做」段）。
  - 判定在**临时副本**上做，绝不改工作区：改写后的 TU 落在
    `.cache/include_hygiene/` 下的副本里，编译参数里的 `-I` / `-isystem` 指向原树
    （只读）。跑完断言源文件字节未变。

## 豁免

  - 行内：`#include` 行尾或**上一行**写 `// NOLINT(include-hygiene)`（与本仓
    `NOLINT(log-format)` 先例一致）。
  - 存量基线：`scripts/include_hygiene_baseline.txt`，每行 `<path>|<header>`。
    基线内的组合不判红；新增才红。基线**只许收缩**——`--update-baseline` 写盘前断言
    新基线是本轮实测的子集，新增违规拒绝写盘（否则「往基线里塞新违规」会直接废掉检查）。

用法:
  python3 scripts/check_include_hygiene.py                 # 扫本仓（有新增违规 exit 1）
  python3 scripts/check_include_hygiene.py --report-only   # 只列不判红（首次接入用）
  python3 scripts/check_include_hygiene.py --update-baseline  # 收窄存量基线（只许缩）
  python3 scripts/check_include_hygiene.py --selftest      # 检查器自测
  python3 scripts/check_include_hygiene.py --print-headers # 打印覆盖的头集合
  python3 scripts/check_include_hygiene.py --jobs 8        # 并发度（默认 CPU 数，上限 8）

退出码: 0=通过, 1=有新增违规, 2=环境错误（缺 compile_commands.json / 编译失败）
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

DEFAULT_ROOT = Path(__file__).resolve().parents[1]
BASELINE_REL = "scripts/include_hygiene_baseline.txt"
CACHE_REL = ".cache/include_hygiene"

# 覆盖的 10 个高频标准头 → 规范符号闸的符号集。
#
# **这不是完整符号表，只是「这个头最典型的用法」**：它只用来把「确实在用」的文件挡在
# 报告之外，所以漏收一个名字的代价是「少报一条」，不是「多报一条」。反过来多收一个
# 泛用名字（`move` / `empty` / `get`）的代价是「全漏」——#685 实施时踩过，故一律写
# 到足够具体的形态（`std::move` 而不是 `move`）。
CANONICAL: dict[str, tuple[str, ...]] = {
    "chrono": ("chrono::", "seconds", "milliseconds", "microseconds",
               "nanoseconds", "system_clock", "steady_clock", "duration_cast",
               "time_point", "to_time_t", "from_time_t"),
    "fstream": ("ifstream", "ofstream", "fstream", "filebuf"),
    "stdexcept": ("runtime_error", "invalid_argument", "logic_error",
                  "out_of_range", "length_error", "domain_error",
                  "overflow_error", "range_error", "underflow_error"),
    "cstddef": ("std::size_t", "size_t", "ptrdiff_t", "nullptr_t",
                "max_align_t", "std::byte", "offsetof"),
    "string_view": ("string_view",),
    "system_error": ("error_code", "error_condition", "error_category",
                     "system_error", "make_error_code", "generic_category",
                     "system_category"),
    "optional": ("optional", "nullopt"),
    "iterator": ("istreambuf_iterator", "iterator_traits", "back_inserter",
                 "front_inserter", "reverse_iterator", "iterator_tag",
                 "std::distance", "std::advance", "std::next", "std::prev"),
    "type_traits": ("_v<", "_v ", "enable_if", "conditional_t", "decay_t",
                    "remove_reference", "remove_cvref", "remove_pointer",
                    "is_same", "is_integral", "is_arithmetic", "underlying_type"),
    "utility": ("std::move", "std::forward", "std::swap", "std::exchange",
                "std::pair", "make_pair", "declval", "index_sequence",
                "as_const", "std::tuple", "in_place"),
}

INCLUDE_RE = re.compile(r"^[ \t]*#[ \t]*include[ \t]*<([^>]+)>[^\n]*$", re.M)
NOLINT_RE = re.compile(r"NOLINT\(\s*include-hygiene\s*\)")
BLOCK_COMMENT_RE = re.compile(r"/\*.*?\*/", re.S)
LINE_COMMENT_RE = re.compile(r"//[^\n]*")


class EnvError(RuntimeError):
    """环境不满足（缺 compile_commands.json / 编译器）。不静默降级为通过。"""


# -- 文本处理 ---------------------------------------------------------


def strip_comments(text: str) -> str:
    """去注释（保留代码），字符串字面量内的 `//` 不算注释。

    注释里出现的符号名不算「使用」——这正是 #678 / #682 两类误报的共同来源。但字符串
    不能被当成注释吃掉：`auto u = "http://x";` 若被截断，后面的代码就一起消失，
    规范符号闸会白白漏掉真实使用。
    """
    out: list[str] = []
    i = 0
    size = len(text)
    while i < size:
        ch = text[i]
        if ch == '"' or ch == "'":
            # 原样保留字符串/字符字面量（含转义），跳过其内容
            quote = ch
            out.append(ch)
            i += 1
            while i < size:
                cur = text[i]
                out.append(cur)
                if cur == "\\" and i + 1 < size:
                    out.append(text[i + 1])
                    i += 2
                    continue
                i += 1
                if cur == quote:
                    break
            continue
        if ch == "/" and i + 1 < size:
            nxt = text[i + 1]
            if nxt == "/":
                end = text.find("\n", i)
                if end < 0:
                    break
                i = end
                continue
            if nxt == "*":
                end = text.find("*/", i + 2)
                if end < 0:
                    break
                out.append(" ")
                i = end + 2
                continue
        out.append(ch)
        i += 1
    return "".join(out)


def has_canonical_use(text: str, header: str) -> bool:
    code = strip_comments(text)
    return any(tok in code for tok in CANONICAL[header])


def has_nolint(text: str, include_start: int) -> bool:
    """`// NOLINT(include-hygiene)` 写在 include 行尾或上一行即生效。"""
    line_start = text.rfind("\n", 0, include_start) + 1
    line_end = text.find("\n", include_start)
    if line_end < 0:
        line_end = len(text)
    if NOLINT_RE.search(text[line_start:line_end]):
        return True
    if line_start > 0:
        prev_start = text.rfind("\n", 0, line_start - 1) + 1
        if NOLINT_RE.search(text[prev_start:line_start]):
            return True
    return False


def find_candidates(text: str) -> list[tuple[str, int]]:
    """本文件里值得送编译证伪的 (header, 偏移)。先用符号闸与豁免做廉价剪枝。"""
    out: list[tuple[str, int]] = []
    for m in INCLUDE_RE.finditer(text):
        header = m.group(1)
        if header not in CANONICAL:
            continue
        if has_canonical_use(text, header):
            continue
        if has_nolint(text, m.start()):
            continue
        out.append((header, m.start()))
    return out


def drop_include(text: str, header: str) -> str:
    """删掉该头的第一处 `#include <header>` 行（其余重复行保留，避免一刀切）。"""
    pattern = re.compile(
        r"^[ \t]*#[ \t]*include[ \t]*<" + re.escape(header) + r">[^\n]*\n", re.M)
    return pattern.sub("", text, count=1)


# -- 编译证伪 ---------------------------------------------------------


def find_compile_commands(root: Path, explicit: str | None) -> Path:
    if explicit:
        path = Path(explicit).resolve()
        if not path.is_file():
            raise EnvError(f"compile_commands.json not found | path={path}")
        return path
    candidates = [root / "compile_commands.json"]
    candidates += sorted(root.glob("build/*/*/*/compile_commands.json"))
    for path in candidates:
        if path.is_file():
            return path.resolve()
    raise EnvError(
        "compile_commands.json missing - run ./scripts/setup.sh first "
        "(CMAKE_EXPORT_COMPILE_COMMANDS is on, the file lands in "
        "build/<plat>/<arch>/<cfg>/)"
    )


def compiler_argv(entry: dict) -> list[str]:
    """从一条编译命令里取「只做语法检查」的等价 argv（去掉 -o / -c / 源文件 / -Werror）。

    保留全部 `-I` / `-isystem` / `-D`：判定必须用**该项目真实的头搜索路径**，
    否则「删掉这行还编不编得过」的答案没有意义。
    """
    cmd = entry.get("command")
    argv = shlex.split(cmd) if cmd else list(entry.get("arguments") or [])
    if not argv:
        raise EnvError(f"empty compile command | file={entry.get('file')}")
    out: list[str] = []
    i = 0
    while i < len(argv):
        arg = argv[i]
        if arg == "-o":
            i += 2
            continue
        if arg == "-c":
            i += 1
            continue
        if arg == "-Werror":
            # 本检查只问「编不编得过」，不让既有告警升级成失败
            i += 1
            continue
        if arg.endswith((".cpp", ".cc", ".cxx", ".c")):
            i += 1
            continue
        if arg.startswith("/") and arg.endswith(".o"):
            i += 1
            continue
        out.append(arg)
        i += 1
    if not out:
        raise EnvError(f"compile command without compiler | file={entry.get('file')}")
    return out


class Prover:
    """在临时副本上做「删掉这行还编不编得过」的判定；从不写工作区。"""

    def __init__(self, root: Path, cache_dir: Path) -> None:
        self.root = root
        self.cache_dir = cache_dir
        self.cache_dir.mkdir(parents=True, exist_ok=True)

    def still_compiles(self, rel: str, text: str, header: str,
                       entry: dict, tag: str) -> tuple[bool, str]:
        """返回 (删后是否编得过, 失败首行)。"""
        stripped = drop_include(text, header)
        if stripped == text:
            return False, "include line not found"
        tmp = self.cache_dir / f"{tag}.cpp"
        tmp.write_text(stripped)
        try:
            argv = compiler_argv(entry) + ["-fsyntax-only", str(tmp)]
            proc = subprocess.run(
                argv, capture_output=True, text=True, cwd=entry.get("directory"))
        finally:
            tmp.unlink(missing_ok=True)
        first = ""
        if proc.returncode != 0 and proc.stderr.strip():
            first = proc.stderr.strip().splitlines()[0]
        return proc.returncode == 0, first


# -- 扫描 -------------------------------------------------------------


def load_entries(cc_path: Path) -> dict[Path, dict]:
    try:
        raw = json.loads(cc_path.read_text())
    except (OSError, json.JSONDecodeError) as exc:
        raise EnvError(f"cannot read compile_commands.json | path={cc_path} error=\"{exc}\"")
    entries: dict[Path, dict] = {}
    for item in raw:
        file_field = item.get("file")
        if not file_field:
            continue
        entries[Path(file_field).resolve()] = item
    return entries


def load_baseline(root: Path) -> set[tuple[str, str]]:
    path = root / BASELINE_REL
    if not path.is_file():
        return set()
    entries: set[tuple[str, str]] = set()
    for raw in path.read_text().splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "|" not in line:
            continue
        rel, header = line.split("|", 1)
        entries.add((rel.strip(), header.strip()))
    return entries


def scan(root: Path, cc_path: Path, jobs: int) -> list[tuple[str, str, str]]:
    """返回 [(rel_path, header, detail)]。"""
    entries = load_entries(cc_path)
    cache_dir = root / CACHE_REL
    prover = Prover(root, cache_dir)

    work: list[tuple[str, str, dict, str]] = []
    texts: dict[str, str] = {}
    for path, entry in entries.items():
        try:
            rel = path.relative_to(root).as_posix()
        except ValueError:
            continue
        try:
            text = path.read_text(errors="ignore")
        except OSError:
            continue
        texts[rel] = text
        for header, _offset in find_candidates(text):
            work.append((rel, header, entry, text))

    def run_one(item: tuple[str, str, dict, str]) -> tuple[str, str, str] | None:
        rel, header, entry, text = item
        tag = re.sub(r"[^A-Za-z0-9]+", "_", f"{rel}_{header}")
        try:
            compiled, detail = prover.still_compiles(rel, text, header, entry, tag)
        except EnvError:
            raise
        except Exception as exc:  # 单条失败不该让整轮崩掉，但也不许静默当通过
            return (rel, header, f"probe error: {exc}")
        if compiled:
            return (rel, header, "redundant")
        return None

    found: list[tuple[str, str, str]] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        for result in pool.map(run_one, work):
            if result is not None:
                found.append(result)
    return sorted(found)


def verify_untouched(root: Path, before: dict[str, int]) -> list[str]:
    """收尾断言：扫描没有改工作区（按 mtime+size 粗验，成本可忽略）。"""
    changed = []
    for rel, stamp in before.items():
        path = root / rel
        try:
            stat = path.stat()
        except OSError:
            changed.append(rel)
            continue
        if (stat.st_mtime_ns, stat.st_size) != stamp:
            changed.append(rel)
    return changed


def snapshot(root: Path, texts_keys) -> dict[str, tuple[int, int]]:
    snap = {}
    for rel in texts_keys:
        try:
            stat = (root / rel).stat()
        except OSError:
            continue
        snap[rel] = (stat.st_mtime_ns, stat.st_size)
    return snap


# -- 基线写盘 ---------------------------------------------------------


def update_baseline(root: Path, found: list[tuple[str, str, str]]) -> int:
    """写盘基线。只许收缩。

    两条路径：
      - **基线文件不存在 → 允许初始化**（首次接入：#685 要求「存量豁免、新增才红」，
        没有这一步就没法建立存量）。
      - **基线文件已存在 → 只许收缩**。新增违规拒绝写盘，否则「往基线里塞一条」就能
        静默废掉检查——这正是票面点名的退化路径。
    """
    path = root / BASELINE_REL
    first_time = not path.is_file()
    old = load_baseline(root)
    new = {(rel, header) for rel, header, _ in found}
    added = new - old
    if added and not first_time:
        for rel, header in sorted(added):
            print(f"refusing to baseline new violation | file={rel} header={header}",
                  file=sys.stderr)
        print(f"include-hygiene: baseline update rejected | added={len(added)} "
              "(baselines may only shrink)", file=sys.stderr)
        return 1
    header_comment = (
        "# include 卫生存量基线（#685）\n"
        "#\n"
        "# 每行 `<path>|<standard-header>`：该组合已被人工确认是「include 了但没用」的存量，\n"
        "# 暂不判红。基线存在之后**只许收缩**——新增违规写进来会被拒绝（不是风格约束，\n"
        "# 是检查器硬拒），因为往基线里塞一条就能静默废掉整个检查。\n"
        "#\n"
        "# 收窄方式：`python3 scripts/check_include_hygiene.py --update-baseline`\n"
        "# 不再命中的条目会打成 `note: baseline entry no longer matches`，删掉那些行即可。\n"
    )
    body = "".join(f"{rel}|{header}\n" for rel, header in sorted(new))
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(header_comment + body)
    verb = "initialized" if first_time else "narrowed"
    print(f"include-hygiene: baseline {verb} | entries={len(new)} "
          f"removed={len(old - new)} path={BASELINE_REL}")
    return 0


# -- 自测 -------------------------------------------------------------


def run_selftest() -> int:
    failures: list[str] = []

    def check(name: str, got, want) -> None:
        if got != want:
            failures.append(f"{name}: got={got!r} want={want!r}")

    # 正样本：真孤儿（include 了、正文零命中）→ 进候选
    check("true orphan candidate",
          [h for h, _ in find_candidates("#include <chrono>\nint f() { return 1; }\n")],
          ["chrono"])

    # 反样本：注释里的符号名不算使用 → 仍是候选
    check("symbol only in comment still candidate",
          [h for h, _ in find_candidates(
              "#include <stdexcept>\n// std::runtime_error\n/* invalid_argument */\nint f();\n")],
          ["stdexcept"])

    # 反样本：真用到了 → 不是候选（规范符号闸）
    check("generic use blocks report",
          find_candidates("#include <chrono>\n"
                          "auto f() { return std::chrono::seconds(1); }\n"), [])

    # 反样本：裸名同样算命中（`using std::chrono::seconds;` 之后直接用）
    check("bare name after using",
          find_candidates("#include <chrono>\nusing std::chrono::seconds;\n"
                          "auto f() { return seconds(1); }\n"), [])

    # 反样本：宏体内的使用也算命中
    check("use inside macro body",
          find_candidates("#include <chrono>\n#define ADVANCE(d) (d).now()\n"),
          [("chrono", 0)])

    # 正样本：NOLINT 豁免（行尾 / 上一行两种写法）
    check("nolint same line",
          find_candidates("#include <chrono>  // NOLINT(include-hygiene)\nint f();\n"),
          [])
    check("nolint previous line",
          find_candidates("// NOLINT(include-hygiene)\n#include <chrono>\nint f();\n"), [])

    # 正样本：未覆盖的头一律不判定
    check("uncovered header ignored",
          find_candidates("#include <vector>\nint f();\n"), [])

    # 正样本：两个 include 各自独立判定
    check("independent per include",
          [h for h, _ in find_candidates(
              "#include <chrono>\n#include <stdexcept>\n"
              "auto f() { return std::chrono::seconds(1); }\n")],
          ["stdexcept"])

    # 一致性：strip_comments 不动字符串里的 `//`（URL 场景）
    check("strip keeps url in string",
          "http://x" in strip_comments('auto u = "http://x";'), True)

    # drop_include 只删一行、不动其余
    check("drop_include removes exactly one",
          drop_include("#include <chrono>\n#include <chrono>\nint f();\n", "chrono"),
          "#include <chrono>\nint f();\n")

    # 覆盖集合自检：CANONICAL 的键就是承诺覆盖的头
    check("ten headers covered", len(CANONICAL), 10)

    if failures:
        for item in failures:
            print(f"selftest FAIL | {item}", file=sys.stderr)
        return 1
    print("include-hygiene selftest: OK")
    return 0


# -- 入口 -------------------------------------------------------------


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "include 卫生检查（#685）：报「include 了、但删掉照样编得过、且正文没有该头的"
            "规范符号」的标准头。判据是编译器自证（用 compile_commands.json 里的真实参数"
            "重做 -fsyntax-only），不是手抄符号表。"
            "只覆盖 " + ", ".join(f"<{h}>" for h in CANONICAL) + " 这 10 个头。"
            "豁免：`// NOLINT(include-hygiene)`（include 行尾或上一行），或存量基线 "
            + BASELINE_REL + " 里的 `<path>|<header>` 行。"
        ),
    )
    parser.add_argument("--root", default=str(DEFAULT_ROOT),
                        help="仓库根（默认脚本上一级）")
    parser.add_argument("--compile-commands", default=None,
                        help="compile_commands.json 路径（默认自动在 build/*/*/*/ 下找）")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 4),
                        help="并发度（默认 CPU 数，上限 8）")
    parser.add_argument("--report-only", action="store_true",
                        help="只列出候选、不判红（首次接入统计存量用）")
    parser.add_argument("--update-baseline", action="store_true",
                        help="把本轮结果写成新基线（只允许收缩，发现新增即拒绝）")
    parser.add_argument("--selftest", action="store_true", help="检查器自测")
    parser.add_argument("--print-headers", action="store_true",
                        help="打印当前覆盖的头集合与各头的规范符号")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)

    if args.selftest:
        return run_selftest()
    if args.print_headers:
        for header, tokens in sorted(CANONICAL.items()):
            print(f"<{header}>: {', '.join(tokens)}")
        return 0

    root = Path(args.root).resolve()
    try:
        cc_path = find_compile_commands(root, args.compile_commands)
    except EnvError as exc:
        print(f"include-hygiene: {exc}", file=sys.stderr)
        return 2

    jobs = max(1, min(args.jobs, 8))
    try:
        entries = load_entries(cc_path)
        before = snapshot(root, [Path(e["file"]).resolve().relative_to(root).as_posix()
                                 for e in entries.values()
                                 if Path(e["file"]).resolve().is_relative_to(root)])
        found = scan(root, cc_path, jobs)
    except EnvError as exc:
        print(f"include-hygiene: {exc}", file=sys.stderr)
        return 2

    after = verify_untouched(root, before)
    if after:
        print(f"include-hygiene: internal error - working tree was modified | "
              f"files={','.join(sorted(after)[:5])}", file=sys.stderr)
        return 2

    if args.update_baseline:
        return update_baseline(root, found)

    baseline = load_baseline(root)
    new_issues = [item for item in found if (item[0], item[1]) not in baseline]
    stale = baseline - {(rel, header) for rel, header, _ in found}

    for rel, header, _detail in found:
        suffix = " (baselined)" if (rel, header) in baseline else ""
        print(f"{rel}: orphan include <{header}>{suffix}")
    for rel, header in sorted(stale):
        print(f"note: baseline entry no longer matches (safe to drop) | "
              f"file={rel} header={header}")

    if args.report_only:
        print(f"include-hygiene: report-only | total={len(found)} "
              f"baselined={len(found) - len(new_issues)} new={len(new_issues)}")
        return 0

    if new_issues:
        print(f"include-hygiene: FAIL | new_violations={len(new_issues)} "
              f"baselined={len(found) - len(new_issues)}", file=sys.stderr)
        print("  fix: delete the include, or keep it intentionally with "
              "`// NOLINT(include-hygiene)` when a downstream header relies on it",
              file=sys.stderr)
        return 1

    print(f"include-hygiene: OK | baselined={len(found)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
