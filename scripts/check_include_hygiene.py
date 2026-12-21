#!/usr/bin/env python3
"""check_include_hygiene.py — include 卫生机械检查（#685）

为什么需要：C++ 没有 `-Wunused-include`（GCC / Clang 均不提供），本仓的
`scripts/check_*.py` 里也没有任何管「include 了但没用」的检查（`check_msvc_hazards.py`
管的是 Windows 头**顺序**，`check_orphan_exports.py` 管的是导出符号，都不是这件事）。
结果是这件事只能靠 review 人肉抓，而同一会话里两个方向各踩过一次：

  - #678：把 `<stdexcept>` 当孤儿**删了**，但文件里还有 4 处 `throw std::runtime_error`
    ——靠 `<format>` / `<string>` 传递包含才编过，**换编译器或标准库版本就炸**。
  - #682：5 处 `<chrono>` 成了孤儿**没删**（原用途是被删掉的
    `system_clock::to_time_t`）；同票 `json_section.h` 又正确删了，做法不一致。

本脚本**只做「include 了但没用」这一个方向**。反方向（用了但没 include）由编译器兜底；
#678 那次是传递包含让它侥幸编过，公开头层面的机械检查（逐头自包含编译检查）已由 #688
落地在 `libs/strategy_api/CMakeLists.txt`（判据是「单独 include 该头可编译」）；内部头
没有等价检查，缺 include 仍只能靠编译器在无传递来源时报错。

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
  - 误报面被「删了还编得过」压到极小，但**不是零**：`CANONICAL` 的漏收会直接变成
    误报（这一点与「漏收只造成少报」相反，实施时踩过）。实测两轮：
    首轮 28 条里 4 条是误报（14.3%，超票面 10% 上限），全部是 `CANONICAL` 漏收了
    `std::errc`（`<system_error>`）与 `std::size`（`<iterator>`）这类由别名/内联命名空间
    暴露的符号，方向正是 #678 那一类（建议删掉仍在用的 include）。补齐后 24 条，
    **24/24 逐条核对全是真孤儿**（0%）。抽检表与两轮数据见 PR 正文。
    所以要新增/修改 `CANONICAL` 时，**补符号是降误报，删符号是增误报**；
    每条已知形态都应有对应的 selftest 样本（见 `run_selftest` 里的 errc / std::size 两条）。

**规范符号闸必须剥掉 `#include` 行**：`<optional>` / `<string_view>` / `<fstream>` /
`<system_error>` 的规范符号里有与头同名的串，若不剥，`#include <optional>` 这一行自己
就构成「用了 optional」，这四个头永远报不出孤儿——覆盖数看着是 10，实际只有 6。
`--selftest` 与 `scripts/tests/test_check_include_hygiene.py` 各有一条用例逐个头钉住这件事。

## 判据的边界：为什么问的是「多余」而不是「没人用」

删掉还能编过，严格说是「这行 include 对**本 TU** 多余」，不完全等于「没人用」：一个头
完全可能经传递包含仍然可用。本脚本把这类**一律不报**（规范符号闸）而不是报出来让人
逐个判断——宁可漏，不可误。票面正文对此有明确取舍：误报成本远高于漏报，漏报由
review-checklist §2.3 兜底，误报会让整个检查被禁掉（`check_flow.py` 误拦 79% 被撤回的
教训，AGENTS §五）。

## 覆盖率

`CANONICAL` 的键集 = 首版覆盖的 10 个高频标准头，正好覆盖两个实际事故：
`<chrono>` / `<fstream>` / `<stdexcept>` / `<cstddef>` / `<string_view>` /
`<system_error>` / `<optional>` / `<iterator>` / `<type_traits>` / `<utility>`。

超出这个集合的 include 一律不判定（`--print-headers` 打印当前集合）。

## 前提与降级

  - 需要 `compile_commands.json`（`CMakeLists.txt` 已开 `CMAKE_EXPORT_COMPILE_COMMANDS`，
    `setup` 后落在 `build/<plat>/<arch>/<cfg>/`，并拷一份到项目根给 clangd）。自动模式在
    根副本与 `build/*/*/*/compile_commands.json` 候选中取 mtime 最新的一份（同 mtime 时
    build 树 DB 优先），根副本陈旧不会遮蔽 build 树 DB 的新 TU（#1038）。
    **自动探测不到时打印 `SKIP` 并 exit 0，不判红**——CI 的 `linux` / `linux-pr` job 把
    `Repo preflight (C 段)`
    排在 `Setup (conan install + cmake configure)` **之前**，全新 checkout 两者都没有
    （均 gitignore），判红会让每张 PR 直接红。口径与同文件的 `check_build_info()` 一致
    （「CI 与本地都可能没有 install/……用 `|| true` 而不是 `|| return`」）。
    只有**显式**给了 `--compile-commands` 却指到不存在的文件时才 exit 2（那是配置错误，
    静默忽略会让人以为检查跑过了）。
  - 只判定 `compile_commands.json` 里**有编译命令**的 TU（本仓约 438 个）。头文件本身不在
    里面——头文件的孤儿由「包含它的 TU 变红」间接暴露，不单独判定（首版边界，见票的「不做」段）。
    所以统计口径是「该文件集里的 (TU, 头) 组合」，不是字面意义的「全仓所有文件」。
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
  python3 scripts/check_include_hygiene.py --files a.cpp b.cpp
                                                          # 只判给定 TU（pre-commit 用）
  python3 scripts/check_include_hygiene.py --report-only   # 只列不判红（首次接入用）
  python3 scripts/check_include_hygiene.py --update-baseline  # 收窄存量基线（只许缩）
  python3 scripts/check_include_hygiene.py --selftest      # 检查器自测
  python3 scripts/check_include_hygiene.py --print-headers # 打印覆盖的头集合
  python3 scripts/check_include_hygiene.py --jobs 8        # 并发度（默认 CPU 数，上限 8）

退出码: 0=通过（含自动探测不到编译数据库时的跳过）, 1=有新增违规, 2=环境/用法错误
        （显式 `--compile-commands` 指到不存在的文件 / 编译数据库读不出 / `--files`
        给定的路径在 root 外、不在编译数据库里、或不在磁盘上 / `--allow-missing-files`
        单独使用 / `--files` 与 `--update-baseline` 同用）

## `--files`：只判给定 TU（#711）

全仓扫描单步 17–20s（实测口径：Linux x86_64 / g++-13 / Release 编译库 / 1,192 条编译
命令 / `preflight --only "include hygiene"` 墙钟），进不了 pre-commit（目标 <10 秒）。但 staged
文件通常只有个位数，只判这些 TU 时绝大多数文件**零候选**（没有孤儿 include 的形态），
真正要编译证伪的 probe 只在有候选时才发生——所以干净 staged 上新增开销 <1s（实测脚本
自身约 0.1s），命中孤儿时 +1 个 TU 的 `-fsyntax-only`（约 1–3s）。

**判据零变化**：`--files` 只过滤 TU 集合，后续流程与全仓模式逐字相同（同一份
`find_candidates` / `Prover` / 基线 / NOLINT）。所以它报出的 finding 与全量扫描对同一
文件的结果**必须完全一致**（`scripts/tests/test_check_include_hygiene.py::FilesModeTest`
钉住这一点）。

**给定集合必须全部可判定，否则退化为 exit 2**，这是本模式的安全性质：
  - 路径不在 `compile_commands.json` 里（新建文件还没重新 configure，或写错了路径）→
    逐个打印 `no compile command`，**不判任何 TU**、exit 2。不给「部分结论」——否则
    「只判了 4/5 个文件」会显示成通过，而这正是本检查存在的理由（#698 的收尾才发现）。
  - 路径不在磁盘上（staged 删除 / 改名）→ 同样 exit 2。
  自动探测不到编译数据库时仍是 **SKIP + exit 0**（与全仓模式同口径，见上），因为
  pre-commit 在全新 clone 上找不到任何编译数据库候选（根副本与 `build/*/*/*/` 都缺）时
  不能拦提交。

`--files` 与 `--update-baseline` 互斥（exit 2）：在子集上写基线会把子集外的存量条目
全部删掉，「只许收缩」的子集断言反而会放行——那等于静默废掉其余文件的基线。

`--allow-missing-files`：把上面那条「有路径判不了就整体 exit 2」降级为「跳过并逐条打印
`not judged`，其余照判」。**只给 pre-commit 用**：staged 一个新 `.cpp`（还没重新
configure，`compile_commands.json` 里自然没有它）是极常见的形态，让 hook 因此拦提交就是
误拦；而「判据集合里没有它」本身不构成漏检——它还没进任何编译目标，收尾的整轮 preflight
会覆盖。CI 与手工调用**不加**这个 flag，保持「判不了就 exit 2、不静默通过」。
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import shlex
import subprocess
import sys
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
                     "system_category", "std::errc", "errc{}", "errc()"),
    "optional": ("optional", "nullopt"),
    "iterator": ("istreambuf_iterator", "iterator_traits", "back_inserter",
                 "front_inserter", "reverse_iterator", "iterator_tag",
                 "std::distance", "std::advance", "std::next", "std::prev",
                 # `<iterator>` 也是 `std::size` / `std::ssize` 的规范归属头
                 "std::size", "std::ssize", "ssize("),
    "type_traits": ("_v<", "_v ", "enable_if", "conditional_t", "decay_t",
                    "remove_reference", "remove_cvref", "remove_pointer",
                    "is_same", "is_integral", "is_arithmetic", "underlying_type"),
    "utility": ("std::move", "std::forward", "std::swap", "std::exchange",
                "std::pair", "make_pair", "declval", "index_sequence",
                "as_const", "std::tuple", "in_place"),
}

INCLUDE_RE = re.compile(r"^[ \t]*#[ \t]*include[ \t]*<([^>]+)>[^\n]*$", re.M)
NOLINT_RE = re.compile(r"NOLINT\(\s*include-hygiene\s*\)")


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
    """正文里是否用了该头的规范符号。

    **必须先剥掉 `#include` 行**：`"fstream"` / `"string_view"` / `"optional"` /
    `"system_error"` 这四个头的名字本身就是规范符号，若不剥，`#include <optional>`
    自己就构成了「用了 optional」，那四个头的闸门恒开、永远报不出孤儿（等效于没覆盖）。
    """
    code = INCLUDE_RE.sub("", strip_comments(text))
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


def find_compile_commands(root: Path, explicit: str | None) -> Path | None:
    """找编译数据库。**找不到时返回 None，不是错误。**

    CI 的 `linux` / `linux-pr` job 里 `Repo preflight (C 段)` 跑在 `Setup (conan install
    + cmake configure)` **之前**，全新 checkout 既没有 `build/` 也没有
    `compile_commands.json`（两者都 gitignore）。把它当失败条件会让每一张 PR 直接红——
    这与 `check_build_info()` 的既有口径一致（见 preflight.sh 里那段「CI 与本地都可能
    没有 install/……用 `|| true` 而不是 `|| return`」）。所以本函数区分三种情况：

      - 显式 `--compile-commands` 给了却不存在 → EnvError（用户明确要求了，不能忽略）；
      - 自动探测不到 → None（调用方按「跳过」处理，并打印为什么跳过）；
      - 探测到 → 路径。

    自动探测的候选有两类（#1038）：
      - `build/*/*/*/compile_commands.json`：CMake configure 的直接产物；
      - 仓库根 `compile_commands.json`：给 clangd 用的便利副本（`setup.sh` 与完整构建的
        `copy_compile_commands` ALL 目标会刷新它；只 configure 或 `--target` 局部构建则
        不会，此时它可能落后于 build 树 DB）。

    多个候选并存时取 **mtime 最新**的一份（mtime 相同则 build 树 DB 优先）：若固定优先
    根副本，只在 build 树 DB 里出现的新 TU 会因不在所选 DB 里而被全仓扫描静默跳过——
    #1009 的局部 preflight 就因此报过假绿。只选一份、不合并多个候选：Release / Debug /
    Asan 的 `-D` / `-O` 编译参数互不兼容，合并会把别的 config 的参数混进同一判定。
    显式 `--compile-commands` 严格按给定路径，不参与这套自动选择。
    """
    if explicit:
        path = Path(explicit).resolve()
        if not path.is_file():
            raise EnvError(f"compile_commands.json not found | path={path}")
        return path
    root_copy = root / "compile_commands.json"
    candidates = [root_copy] if root_copy.is_file() else []
    candidates += [p for p in sorted(root.glob("build/*/*/*/compile_commands.json"))
                   if p.is_file()]
    if not candidates:
        return None

    def rank(path: Path) -> tuple[int, int, str]:
        # mtime 相同（粗粒度时间戳 / 同刻拷贝）时 build 树 DB 胜出：它才是 CMake 的直接
        # 产物，根副本只是派生拷贝。路径字典序兜底保证选择确定性。
        return (path.stat().st_mtime_ns, int(path != root_copy), path.as_posix())

    return max(candidates, key=rank).resolve()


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

    def __init__(self, cache_dir: Path) -> None:
        self.cache_dir = cache_dir
        self.cache_dir.mkdir(parents=True, exist_ok=True)

    def still_compiles(self, text: str, header: str,
                       entry: dict, tag: str) -> bool:
        """删掉这行 include 后用真实参数重做语法检查，是否仍然编得过。"""
        stripped = drop_include(text, header)
        if stripped == text:
            return False
        tmp = self.cache_dir / f"{tag}.cpp"
        tmp.write_text(stripped)
        try:
            argv = compiler_argv(entry) + ["-fsyntax-only", str(tmp)]
            proc = subprocess.run(
                argv, capture_output=True, text=True, cwd=entry.get("directory"))
        finally:
            tmp.unlink(missing_ok=True)
        return proc.returncode == 0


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


def resolve_given_files(root: Path, raw_paths: list[str]) -> list[Path]:
    """把 `--files` 的路径规范成绝对路径。

    pre-commit 传的是 `git diff --cached --name-only` 的相对路径，手工调用时可能是绝对
    路径或带 `./` 前缀。一律先按 `--root` 解析（`Path.resolve()` 本身能处理绝对路径），
    不做存在性判断——缺少由 `select_entries` 统一报，报错文案里带上用户给的原样路径。
    """
    resolved: list[Path] = []
    for raw in raw_paths:
        path = Path(raw)
        if not path.is_absolute():
            path = root / path
        resolved.append(path.resolve())
    return resolved


def select_entries(root: Path, entries: dict[Path, dict], given: list[Path],
                   allow_missing: bool = False
                   ) -> tuple[dict[Path, dict], list[str], list[Path]]:
    """按 `--files` 过滤编译数据库，返回 (选中的条目, 致命问题, 跳过的路径)。

    **不静默通过**是本函数存在的理由（票面 AC 第三条）：staged 一个还没进构建的新文件
    时，静默 0 会让 pre-commit 显示「检查过了」而实际什么都没判。所以默认（CI / 手工
    调用）下：
      - 路径在 `--root` 之外 → 致命问题。`scan()` 只报 root 相对路径，root 外的 TU 会被
        它静默跳过；混进 `--files` 就等于「给了却什么都没判」（#711 审查实测：不拦时
        rc=0）。而 `--files` 的调用方（pre-commit / 手工）给的都是仓内路径。
      - 路径不在编译数据库里 → 致命问题（`no compile command`）；
      - 路径不在磁盘上（staged 删除/改名）→ 致命问题；
      - 编译数据库里有该条目、但文件读不出 → 也致命（判不了就是判不了）。
    调用方拿到非空致命问题必须 exit 2，**不给部分结论**。

    `allow_missing=True`（只有 pre-commit 传 `--allow-missing-files`）只把
    「不在编译数据库里」降级为「跳过 + 逐条说明」，其余三类仍致命：staged 一个新 `.cpp`
    而编译库还没刷新是常态，hook 不该因此拦提交；而 root 外路径、不存在路径、读不出
    都不是常态。
    """
    selected: dict[Path, dict] = {}
    errors: list[str] = []
    skipped: list[Path] = []
    for path in given:
        if not path.is_relative_to(root):
            errors.append(f"path outside --root cannot be judged | path={path} "
                          f"root={root}")
            continue
        if not path.is_file():
            errors.append(f"path not found on disk | path={path}")
            continue
        entry = entries.get(path)
        if entry is None:
            if allow_missing:
                skipped.append(path)
                continue
            errors.append(f"no compile command for path | path={path} "
                          "(new file? re-run ./scripts/setup.sh to refresh "
                          "compile_commands.json)")
            continue
        try:
            path.read_text(errors="ignore")
        except OSError as exc:
            errors.append(f"cannot read path | path={path} error=\"{exc}\"")
            continue
        selected[path] = entry
    return selected, errors, skipped


def scan(root: Path, entries: dict[Path, dict],
         jobs: int) -> list[tuple[str, str, str]]:
    """返回 [(rel_path, header, detail)]。`entries` 是待判定的 TU 集合。"""
    cache_dir = root / CACHE_REL
    prover = Prover(cache_dir)

    work: list[tuple[str, str, dict, str]] = []
    for path, entry in entries.items():
        try:
            rel = path.relative_to(root).as_posix()
        except ValueError:
            continue
        try:
            text = path.read_text(errors="ignore")
        except OSError:
            continue
        for header, _offset in find_candidates(text):
            work.append((rel, header, entry, text))

    def run_one(item: tuple[str, str, dict, str]) -> tuple[str, str, str] | None:
        rel, header, entry, text = item
        tag = re.sub(r"[^A-Za-z0-9]+", "_", f"{rel}_{header}")
        try:
            redundant = prover.still_compiles(text, header, entry, tag)
        except EnvError:
            raise
        except Exception as exc:  # 单条失败不该让整轮崩掉，但也不许静默当通过
            return (rel, header, f"probe error: {exc}")
        if redundant:
            return (rel, header, "redundant")
        return None

    found: list[tuple[str, str, str]] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        for result in pool.map(run_one, work):
            if result is not None:
                found.append(result)
    return sorted(found)


def verify_untouched(root: Path, before: dict[str, tuple[int, int]]) -> list[str]:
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

    # 反样本：宏体内的使用也算命中（宏体在别处展开，符号不在「正常语句」位置）。
    # 断言方向必须是「不报」——宏体里出现 `std::chrono::` 就是真在用它。
    check("use inside macro body",
          find_candidates("#include <chrono>\n"
                          "#define TICK() std::chrono::steady_clock::now()\n"), [])

    # 正样本：宏体里出现的是**别的东西**，不算 chrono 的使用 → 仍报
    check("macro body unrelated still reported",
          [h for h, _ in find_candidates(
              "#include <chrono>\n#define ADVANCE(d) (d).tick()\n")],
          ["chrono"])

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

    # **`CANONICAL` 漏收的代价是误报，不是漏报** —— 这条要钉住。
    # 实测踩过四例（首轮误报率审计抓出，14.3%）：`<system_error>` 的 `std::errc`、
    # `<iterator>` 的 `std::size`/`std::ssize` 都是该头的规范归属符号，但一开始没收录，
    # 于是「真在用却删了还能编过」的文件被判成孤儿。误报成本远高于漏报（#685 正文），
    # 所以每个已知的「别名/内联命名空间暴露」形态都要有样本。
    # 样本只含 `std::errc`、不含 `error_code` 一类已被收录的符号，否则本用例
    # 会被别的 token 满足而失去判别力（实测过：写成 `error_code{} != std::errc()`
    # 时删掉 `std::errc` 用例仍然绿）。
    check("system_error: std::errc counts as use",
          find_candidates("#include <system_error>\n"
                          "bool ok() { return code != std::errc(); }\n"),
          [])
    check("iterator: std::size counts as use",
          find_candidates("#include <iterator>\n"
                          "auto n(const int (&a)[3]) { return std::size(a); }\n"),
          [])

    # **每个头都必须真的可判定**：`<optional>` / `<string_view>` / `<fstream>` /
    # `<system_error>` 的规范符号里含与头同名的串，若 `has_canonical_use` 不剥掉
    # `#include` 行，这四个头的闸门恒开、永远报不出孤儿（等效于没覆盖）。
    # 这条用例锁住「10 个声明 = 10 个能报」，防止覆盖数虚高。
    for header in CANONICAL:
        bare = f"#include <{header}>\nint f();\n"
        check(f"bare include detectable: <{header}>",
              [h for h, _ in find_candidates(bare)], [header])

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
                        help="compile_commands.json 路径（默认在根副本与 "
                             "build/*/*/*/compile_commands.json 中取 mtime 最新的一份）")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 4),
                        help="并发度（默认 CPU 数，上限 8）")
    parser.add_argument("--files", nargs="+", default=None, metavar="PATH",
                        help="只判定给定 TU（相对 --root 或绝对路径）；判据与全仓模式一致。"
                             "任一路径不在编译数据库/磁盘上时 exit 2（不静默通过）")
    parser.add_argument("--allow-missing-files", action="store_true",
                        help="配合 --files：把「不在编译数据库里」降级为跳过并打印"
                             "（pre-commit 用；默认 exit 2）")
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
    if args.allow_missing_files and not args.files:
        print("include-hygiene: --allow-missing-files only applies together with "
              "--files", file=sys.stderr)
        return 2
    # `--files` 与 `--update-baseline` 互斥：在子集上写基线会把子集外的存量条目全删掉，
    # 「只许收缩」的子集断言反而放行——等于静默废掉其余文件的基线。
    if args.files and args.update_baseline:
        print("include-hygiene: --update-baseline cannot be combined with --files "
              "(a baseline written from a subset would drop every other entry)",
              file=sys.stderr)
        return 2

    try:
        cc_path = find_compile_commands(root, args.compile_commands)
    except EnvError as exc:
        print(f"include-hygiene: {exc}", file=sys.stderr)
        return 2

    if cc_path is None:
        # CI 的 preflight 跑在 setup 之前（见 find_compile_commands 注释）。没有编译数据库
        # 就**没有判据**——此时静默 pass 会让人误以为检查跑过了，所以显式说明跳过原因。
        # `--files` 沿用同一降级口径：pre-commit 在全新 clone 上找不到编译库时不能拦提交
        # （否则每个仓库的第一次提交都会被挡）。此时 hook 打印一次提示后放行。
        print("include-hygiene: SKIP - compile_commands.json not found "
              "(run ./scripts/setup.sh first; CI runs preflight before setup, "
              "so this step is a no-op there)")
        return 0

    jobs = max(1, min(args.jobs, 8))
    try:
        entries = load_entries(cc_path)
        if args.files:
            given = resolve_given_files(root, args.files)
            selected, errors, skipped = select_entries(
                root, entries, given, allow_missing=args.allow_missing_files)
            for path in skipped:
                # 走 stderr 是刻意的：这是「没判」的告警而不是结果。pre-commit 在成功时
                # 原样转发 stderr、只看 stdout 的结论行——hook 因此不必匹配本脚本的输出
                # 文本形态（那会变成一条改名即静默失效的隐式契约）。
                print(f"note: not judged (absent from compile database) | path={path}",
                      file=sys.stderr)
            if errors:
                for problem in errors:
                    print(f"include-hygiene: {problem}", file=sys.stderr)
                print(f"include-hygiene: cannot judge {len(errors)} of "
                      f"{len(given)} given file(s) - nothing was checked "
                      "(no silent pass)", file=sys.stderr)
                return 2
            if not selected:
                # 全部路径都在编译库之外（典型：全新文件的第一批提交）。没有可判定的 TU
                # ——在 `--allow-missing-files` 下这是正常的空集，其余模式已在上面报错。
                # 同 `not judged` 行：这是「没判」的告警，走 stderr 让 hook 原样转发。
                print(f"include-hygiene: SKIP - none of the {len(given)} given file(s) "
                      "has a compile command (run ./scripts/setup.sh to refresh "
                      "compile_commands.json)", file=sys.stderr)
                return 0
            scan_entries = selected
        else:
            scan_entries = entries
        before = snapshot(root, [Path(e["file"]).resolve().relative_to(root).as_posix()
                                 for e in scan_entries.values()
                                 if Path(e["file"]).resolve().is_relative_to(root)])
        found = scan(root, scan_entries, jobs)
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
    # 「基线条目不再命中」只在全仓模式报：子集扫描天然看不到其余文件的既有违规，
    # 拿子集算 stale 会把「没扫到」误报成「可以删掉」。
    stale = (baseline - {(rel, header) for rel, header, _ in found}
             if not args.files else set())

    for rel, header, _detail in found:
        suffix = " (baselined)" if (rel, header) in baseline else ""
        print(f"{rel}: orphan include <{header}>{suffix}")
    for rel, header in sorted(stale):
        print(f"note: baseline entry no longer matches (safe to drop) | "
              f"file={rel} header={header}")

    scope = f" files={len(scan_entries)}" if args.files else ""
    if args.report_only:
        print(f"include-hygiene: report-only{scope} | total={len(found)} "
              f"baselined={len(found) - len(new_issues)} new={len(new_issues)}")
        return 0

    if new_issues:
        print(f"include-hygiene: FAIL{scope} | new_violations={len(new_issues)} "
              f"baselined={len(found) - len(new_issues)}", file=sys.stderr)
        print("  fix: delete the include, or keep it intentionally with "
              "`// NOLINT(include-hygiene)` when a downstream header relies on it",
              file=sys.stderr)
        return 1

    print(f"include-hygiene: OK{scope} | baselined={len(found)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
